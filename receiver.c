#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/usb/ch9.h>
#include <linux/usb/functionfs.h>
#include <pthread.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>
#include "controls.h"
#include "media_ui.h"
#include <signal.h>
#include "transport_scripts.h"
#include "hal_display.h"
#include "waiting.h"
#include "managed.h"
#include <srgnvdec/stream.h>

#define MAX_AU (1024 * 1024)
#define VIDEO HAL_DISPLAY_LAYER_VIDEO
#define WIFI_STREAM "/dev/epass-bmc-stream"
static hal_display_t drm;
static struct srgnvdec_stream *stream;
static struct vdec_frame *current, *retiring;
static uint32_t fbs[VDEC_PP_MAX_FRAMES], handles[VDEC_PP_MAX_FRAMES];
static atomic_uint presented;
static unsigned char payload[MAX_AU];
static pthread_mutex_t flip_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t flip_changed = PTHREAD_COND_INITIALIZER;
static uint32_t next_fb;
static bool flip_failed, finish_flips;
static uint64_t decode_ns, commit_ns;
static atomic_bool video_ready, rx_done;
static atomic_uint activity_ms;
static int ep_out, ep_in;

static uint64_t monotonic_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static void *flip_loop(void *unused)
{
    (void)unused;
    pthread_mutex_lock(&flip_lock);
    for (;;) {
        while (!next_fb && !finish_flips)
            pthread_cond_wait(&flip_changed, &flip_lock);
        if (!next_fb) break;
        hal_buffer_t buffer = {.fb_id = next_fb};
        pthread_mutex_unlock(&flip_lock);
        uint64_t start = monotonic_ns();
        int rc = hal_display_mount_layer_rect(&drm, VIDEO, 0, 0, &buffer, 720, 1280, 720, 1280);
        if (rc == 0) atomic_store(&video_ready, true);
        pthread_mutex_lock(&flip_lock);
        commit_ns += monotonic_ns() - start;
        if (rc < 0) flip_failed = true;
        else presented++;
        next_fb = 0;
        pthread_cond_broadcast(&flip_changed);
    }
    pthread_mutex_unlock(&flip_lock);
    return NULL;
}

static bool wait_flip(void)
{
    pthread_mutex_lock(&flip_lock);
    while (next_fb) pthread_cond_wait(&flip_changed, &flip_lock);
    bool ok = !flip_failed;
    pthread_mutex_unlock(&flip_lock);
    return ok;
}

struct __attribute__((packed)) interface_set {
    struct usb_interface_descriptor interface;
    struct usb_endpoint_descriptor_no_audio out, in;
};

static struct interface_set descriptors(unsigned int packet)
{
    struct interface_set d = {
        .interface = { .bLength = USB_DT_INTERFACE_SIZE, .bDescriptorType = USB_DT_INTERFACE,
            .bNumEndpoints = 2, .bInterfaceClass = USB_CLASS_VENDOR_SPEC,
            .bInterfaceSubClass = 0x45, .bInterfaceProtocol = 1 },
        .out = { .bLength = USB_DT_ENDPOINT_SIZE, .bDescriptorType = USB_DT_ENDPOINT,
            .bEndpointAddress = 1, .bmAttributes = USB_ENDPOINT_XFER_BULK,
            .wMaxPacketSize = htole16(packet) },
    };
    d.in = d.out;
    d.in.bEndpointAddress = USB_DIR_IN | 2;
    return d;
}

static int setup(int ep0)
{
    /* FunctionFS 接收窄字符串，composite 层在回答 Windows 时转换为 UTF-16。 */
    struct __attribute__((packed)) guid_property {
        struct usb_ext_prop_desc prop;
        char name[sizeof("DeviceInterfaceGUID")];
        uint32_t value_length;
        char value[sizeof("{C855816B-9879-492B-9E97-C17B631733D4}")];
    };
    struct __attribute__((packed)) {
        struct usb_functionfs_descs_head_v2 head;
        uint32_t fs_count, hs_count, os_count;
        struct interface_set fs, hs;
        struct usb_os_desc_header compat_header;
        struct usb_ext_compat_desc compat;
        struct usb_os_desc_header property_header;
        struct guid_property guid;
    } d = {
        .head = { htole32(FUNCTIONFS_DESCRIPTORS_MAGIC_V2), htole32(sizeof(d)),
            htole32(FUNCTIONFS_HAS_FS_DESC | FUNCTIONFS_HAS_HS_DESC | FUNCTIONFS_HAS_MS_OS_DESC) },
        .fs_count = htole32(3), .hs_count = htole32(3), .os_count = htole32(2),
        .fs = descriptors(64), .hs = descriptors(512),
        .compat_header = { .dwLength = htole32(sizeof(d.compat_header) + sizeof(d.compat)),
            .bcdVersion = htole16(0x100), .wIndex = htole16(4), .bCount = 1 },
        .compat = { .Reserved1 = 1, .CompatibleID = "WINUSB" },
        .property_header = { .dwLength = htole32(sizeof(d.property_header) + sizeof(d.guid)),
            .bcdVersion = htole16(0x100), .wIndex = htole16(5), .wCount = htole16(1) },
        .guid = { .prop = { .dwSize = htole32(sizeof(d.guid)), .dwPropertyDataType = htole32(1),
                            .wPropertyNameLength = htole16(sizeof(d.guid.name)) },
                  .name = "DeviceInterfaceGUID", .value_length = htole32(sizeof(d.guid.value)),
                  .value = "{C855816B-9879-492B-9E97-C17B631733D4}" },
    };
    struct usb_functionfs_strings_head strings = {
        .magic = htole32(FUNCTIONFS_STRINGS_MAGIC), .length = htole32(sizeof(strings)),
    };
    return write(ep0, &d, sizeof(d)) == sizeof(d) &&
           write(ep0, &strings, sizeof(strings)) == sizeof(strings) ? 0 : -1;
}

static int configure(unsigned int size)
{
    struct srgnvdec_stream_config config = {.output_buffers = 2, .output_buffer_size = MAX_AU};
    struct vdec_transform identity = {0};
    if (stream || srgnvdec_stream_open_hevc_live(&stream, payload, size) < 0)
        return -1;
    const struct srgnvdec_stream_info *info = srgnvdec_stream_get_info(stream);
    if (info->display_width != 720 || info->display_height != 1280 ||
        info->coded_width > 768 || info->coded_height > 1280 ||
        info->capture_buffers > 12 || info->reorder_depth)
        return -1;
    config.capture_buffers = info->capture_buffers;
    if (srgnvdec_stream_start(stream, &config) < 0 ||
        srgnvdec_stream_attach_pp(stream, &identity, 0) < 0)
        return -1;
    struct vdec_out_geom geom;
    srgnvdec_stream_output_geom(stream, &geom);
    for (unsigned int i = 0; i < srgnvdec_stream_output_count(stream); i++)
        if (hal_display_import_dmabuf_fb(&drm, srgnvdec_stream_output_dmabuf(stream, i),
            geom.width, geom.height, geom.bytesperline, geom.uv_offset, &fbs[i], &handles[i]) < 0)
            return -1;
    return 0;
}

static int display(unsigned int size)
{
    uint64_t start = monotonic_ns();
    if (!stream || srgnvdec_stream_decode_hevc_au(stream, payload, size) != SRGNVDEC_STREAM_OK)
        return -1;
    decode_ns += monotonic_ns() - start;
    int slot = srgnvdec_stream_next_output(stream, false);
    if (slot < 0)
        return -1;
    struct vdec_frame *frame = srgnvdec_stream_frame_acquire(stream, slot);
    if (!frame)
        return -1;
    if (!wait_flip()) {
        srgnvdec_stream_frame_release(stream, frame);
        return -1;
    }
    /* commit 完成前旧缓冲仍可能被扫描。借还 DPB 帧只在解码线程进行。 */
    srgnvdec_stream_frame_release(stream, retiring);
    retiring = current;
    current = frame;
    pthread_mutex_lock(&flip_lock);
    next_fb = fbs[frame->slot];
    pthread_cond_signal(&flip_changed);
    pthread_mutex_unlock(&flip_lock);
    return 0;
}

/* 只允许在端点 I/O 期间取消线程；解码器和帧缓冲始终在完整的一帧边界交还。 */
static ssize_t endpoint_io(bool send, void *data, size_t size)
{
    pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL);
    ssize_t n = send ? write(ep_in, data, size) : read(ep_out, data, size);
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);
    return n;
}

static bool read_exact(void *data, size_t size)
{
    unsigned char *out = data;
    while (size) {
        ssize_t n = endpoint_io(false, out, size);
        if (n <= 0) return false;
        out += (size_t)n;
        size -= (size_t)n;
    }
    return true;
}

static int receive(void)
{
    for (;;) {
        struct { char tag[4]; uint32_t length; } header;
        if (!read_exact(&header, sizeof(header)))
            return -1;
        unsigned int size = le32toh(header.length);
        if (stream || size)
            atomic_store(&activity_ms, (unsigned)(monotonic_ns() / 1000000));
        if (!memcmp(header.tag, "PING", 4) && !size) {
            continue;
        }
        if (!memcmp(header.tag, "END1", 4) && !size) {
            if (!wait_flip()) return -1;
            uint32_t count = htole32(presented);
            return endpoint_io(true, &count, sizeof(count)) == sizeof(count) ? 0 : -1;
        }
        int config = !memcmp(header.tag, "CFG1", 4);
        if ((!config && memcmp(header.tag, "HEV1", 4)) || !size || size > MAX_AU)
            return -1;
        for (unsigned int pos = 0; pos < size;) {
            unsigned int chunk = size - pos;
            if (chunk > 16384) chunk = 16384;
            if (!read_exact(payload + pos, chunk)) return -1;
            pos += chunk;
        }
        if ((config ? configure(size) : display(size)) < 0) {
            fprintf(stderr, "display: %.4s failed\n", header.tag);
            return -1;
        }
    }
}

static void *read_session(void *unused)
{
    (void)unused;
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);
    receive();
    atomic_store(&rx_done, true);
    return NULL;
}

static void close_session(pthread_t rx)
{
    pthread_cancel(rx);
    pthread_join(rx, NULL);
    wait_flip();
    if (current) hal_display_disable_layer_sync(&drm, VIDEO);
    if (current) srgnvdec_stream_frame_release(stream, current);
    if (retiring) srgnvdec_stream_frame_release(stream, retiring);
    for (unsigned i = 0; i < VDEC_PP_MAX_FRAMES; i++)
        if (fbs[i]) hal_display_rm_fb(&drm, fbs[i], handles[i]);
    srgnvdec_stream_close(stream);
    if (presented) fprintf(stderr, "USB display: presented %u frames\n", presented);
    memset(fbs, 0, sizeof(fbs));
    stream = NULL;
    current = retiring = NULL;
    presented = 0;
    decode_ns = commit_ns = 0;
    flip_failed = false;
    atomic_store(&video_ready, false);
    atomic_store(&activity_ms, 0);
}

static int write_usb_control(const char *path, const char *value)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    size_t size = strlen(value);
    ssize_t written = write(fd, value, size);
    int error = written < 0 ? errno : EIO;
    close(fd);
    if (written == (ssize_t)size) return 0;
    errno = error;
    return -1;
}

static int supervise(int ep0, int hid, const char *link_control)
{
    cast_controls_t *controls = cast_controls_create(&drm, hid);
    if (!controls) return 1;
    hal_buffer_t waiting = {0};
    lv_init();
    if (show_waiting(&drm, &waiting) < 0)
        fprintf(stderr, "USB display: unable to show waiting screen\n");
    pthread_t rx;
    bool running = false, negotiated = false, reconnect = false;
    int rc = 0;
    unsigned disconnected_at = 0;
    for (;;) {
        struct pollfd p = {.fd = ep0, .events = POLLIN};
        int ready = poll(&p, 1, 25);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0 || (p.revents & (POLLERR | POLLHUP | POLLNVAL))) { rc = 1; break; }
        struct usb_functionfs_event event;
        bool reset = false, start = false, handshake = false;
        if (ready && read(ep0, &event, sizeof(event)) == sizeof(event)) {
            reset = event.type == FUNCTIONFS_DISABLE || event.type == FUNCTIONFS_UNBIND;
            start = event.type == FUNCTIONFS_ENABLE;
            if (event.type == FUNCTIONFS_SETUP) {
                if (event.u.setup.bRequestType == (USB_DIR_IN | USB_TYPE_VENDOR | USB_RECIP_INTERFACE) &&
                    event.u.setup.bRequest == 0x46 && event.u.setup.wValue == 0 &&
                    le16toh(event.u.setup.wLength) == 12) {
                    struct { char tag[4]; uint32_t frames, running; } status = {
                        "EPS1", htole32(atomic_load(&presented)),
                        htole32(running && !atomic_load(&rx_done))
                    };
                    if (write(ep0, &status, sizeof(status)) < 0 && errno != EIDRM)
                        perror("display status");
                } else {
                    handshake = event.u.setup.bRequestType == (USB_TYPE_VENDOR | USB_RECIP_INTERFACE) &&
                                event.u.setup.bRequest == 0x45 && !event.u.setup.wLength;
                    if (!handshake) {
                        ssize_t stall = event.u.setup.bRequestType & USB_DIR_IN ?
                                        read(ep0, NULL, 0) : write(ep0, NULL, 0);
                        if (stall < 0 && errno != EL2HLT && errno != EIDRM) perror("stall setup");
                    }
                    start = handshake;
                }
            }
        }
        unsigned last = atomic_load(&activity_ms);
        unsigned now = (unsigned)(monotonic_ns() / 1000000);
        if (running && (reset || start || atomic_load(&rx_done) || (last && now - last > 15000))) {
            close_session(rx);
            running = negotiated = false;
        }
        if (start) {
            atomic_store(&rx_done, false);
            running = pthread_create(&rx, NULL, read_session, NULL) == 0;
            if (!running) { rc = 1; break; }
            if (handshake && read(ep0, NULL, 0) < 0) perror("session setup");
            negotiated = handshake;
        }
        cast_action_t action = cast_controls_update(controls, atomic_load(&video_ready), reset || start, now);
        if (action == CAST_EXIT) break;
        if (action == CAST_DISCONNECT && running && (negotiated || atomic_load(&activity_ms))) {
            close_session(rx);
            running = negotiated = false;
            if (write_usb_control(link_control, "disconnect") < 0) {
                perror("disconnect USB display");
                rc = 1;
                break;
            }
            reconnect = true;
            disconnected_at = (unsigned)(monotonic_ns() / 1000000);
        }
        /* 让主机先识别设备拔出，板端保留已打开的 FunctionFS 和 HID。 */
        if (reconnect && (unsigned)(monotonic_ns() / 1000000) - disconnected_at >= 300) {
            if (write_usb_control(link_control, "connect") < 0) {
                perror("reconnect USB display");
                rc = 1;
                break;
            }
            reconnect = false;
        }
        bool idle = !atomic_load(&video_ready);
        if (idle != (waiting.fb_id != 0)) {
            if (idle) show_waiting(&drm, &waiting);
            else hide_panel(&drm, &waiting, HAL_DISPLAY_LAYER_UI);
            fprintf(stderr, "USB display: %s\n", idle ? "waiting" : "streaming");
        }
    }
    if (running) close_session(rx);
    cast_controls_destroy(controls);
    hide_panel(&drm, &waiting, HAL_DISPLAY_LAYER_UI);
    lv_deinit();
    return rc;
}

static uint32_t lv_ticks(void)
{
    return (uint32_t)(monotonic_ns() / 1000000);
}

static volatile sig_atomic_t wifi_exit;

static void leave_wifi(int sig)
{
    (void)sig;
    wifi_exit = 1;
}

static const char *mode_label(void *ctx, int index, char *buf, size_t size)
{
    (void)ctx;
    (void)buf;
    (void)size;
    static const char *const labels[] = {"使用已保存的 Wi-Fi", "创建临时热点", "退出无线副屏"};
    return labels[index];
}

typedef struct {
    hal_buffer_t buffers[2];
    hal_buffer_t *front;
    bool failed;
} wifi_menu_t;

static void flush_wifi_menu(lv_display_t *display, const lv_area_t *area, uint8_t *pixels)
{
    (void)area;
    /* 菜单、滑条动画和提示可能分区刷新。整帧画完并同步翻页后才能复用旧帧。 */
    if (lv_display_flush_is_last(display)) {
        wifi_menu_t *menu = lv_display_get_user_data(display);
        hal_buffer_t *frame = &menu->buffers[pixels == menu->buffers[1].vaddr];
        if (hal_display_mount_layer(&drm, HAL_DISPLAY_LAYER_UI, 0, 0, frame) < 0)
            menu->failed = true;
        else
            menu->front = frame;
    }
    lv_display_flush_ready(display);
}

static int choose_wifi(epnetwork_lease_t *lease, epnetwork_status_t *status)
{
    wifi_menu_t menu = {0};
    hal_input_t input;
    if (hal_input_init_slider(&input) <= 0) {
        hal_input_destroy(&input);
        return -1;
    }
    input.suppress_scroll_after_hold = true;
    lv_display_t *display = NULL;
    lv_font_t *font = NULL;
    media_ui_t ui = {0};
    media_picker_t picker = {0};
    int rc = -1;
    for (int i = 0; i < 2; ++i) {
        hal_buffer_t buffer = {0};
        if (allocate_waiting_panel(&drm, &buffer) < 0) goto done;
        menu.buffers[i] = buffer;
    }
    display = panel_display(&menu.buffers[0], &menu.buffers[1]);
    if (!display) goto done;
    lv_display_set_user_data(display, &menu);
    lv_display_set_flush_cb(display, flush_wifi_menu);
    lv_display_set_default(display);
    media_ui_init(&ui, menu.buffers[0].width);
    font = media_font(media_px(&ui, 17));
    if (!font) goto done;
    lv_obj_t *root = lv_screen_active();
    lv_obj_set_style_text_font(root, font, 0);
    lv_obj_t *title = lv_label_create(root);
    lv_label_set_text(title, "无线副屏   /   选择连接方式");
    lv_obj_set_style_text_color(title, ui.accent, 0);
    lv_obj_set_pos(title, media_px(&ui, 22), media_px(&ui, 86));
    lv_obj_t *message = lv_label_create(root);
    lv_obj_set_width(message, media_px(&ui, 312));
    lv_obj_set_pos(message, media_px(&ui, 22), media_px(&ui, 354));
    char ssid[33];
    bool saved = epnetwork_saved_name(ssid) == 0;
    int selected = saved ? 0 : 1;
    media_picker_init(&picker, &ui, root, font);
    bool redraw = true;
    rc = 0;
    while (!wifi_exit && !menu.failed) {
        if (redraw) {
            media_picker_show(&picker, &ui, 338, 166, 316, 3, selected, mode_label, NULL);
            if (!selected && saved) lv_label_set_text_fmt(message, "已保存  %s", ssid);
            else lv_label_set_text(message, !selected ? "请先到设置 → 连接与设备 → 无线网络配网。" :
                                   selected == 1 ? "退出副屏时自动关闭热点。" : "长按也可退出。");
            lv_refr_now(display);
            if (menu.failed) break;
            redraw = false;
        }
        media_action_t action = media_input(&ui, &input);
        if (action == MEDIA_HOLD || (action == MEDIA_TAP && selected == 2)) break;
        if (action == MEDIA_UP && selected > 0) { selected--; redraw = true; }
        if (action == MEDIA_DOWN && selected < 2) { selected++; redraw = true; }
        if (action == MEDIA_TAP && (selected || saved)) {
            lv_label_set_text(message, selected ? "正在创建热点…" : "正在连接 Wi-Fi…");
            lv_refr_now(display);
            if (menu.failed) break;
            int err = epnetwork_acquire_exclusive(lease, selected ? EPNETWORK_AP : EPNETWORK_STA, status);
            if (!err) { rc = 1; break; }
            lv_label_set_text(message, err == -EPERM ? "请先关闭飞行模式。" :
                              err == -EBUSY ? "Wi-Fi 正在使用，请先结束当前会话。" :
                              "连接失败，请重试或选择其他方式。");
        }
        lv_timer_handler();
        nanosleep(&(struct timespec){.tv_nsec = 12000000}, NULL);
    }
done:
    if (display) lv_display_delete(display);
    if (font) lv_freetype_font_delete(font);
    hal_input_destroy(&input);
    if (menu.front && hide_panel(&drm, menu.front, HAL_DISPLAY_LAYER_UI) < 0) rc = -1;
    for (int i = 0; i < 2; ++i)
        if (menu.buffers[i].fb_id && &menu.buffers[i] != menu.front)
            hal_display_free_buffer(&drm, HAL_DISPLAY_LAYER_UI, &menu.buffers[i]);
    return menu.failed ? -1 : rc;
}

static int open_wifi_stream(const char *epoch)
{
    if (!managed_ready(epoch)) return -1;
    ep_in = ep_out = open(WIFI_STREAM, O_RDWR | O_CLOEXEC);
    if (ep_out < 0) perror("open stream");
    else if (!managed_ready(epoch)) {
        close(ep_out);
        ep_in = ep_out = -1;
    }
    return ep_out;
}

static int supervise_stream(epnetwork_status_t status, const char *epoch)
{
    if (open_wifi_stream(epoch) < 0) return -1;
    cast_controls_t *controls = cast_controls_create(&drm, -1);
    if (!controls) { close(ep_out); return -1; }
    hal_buffer_t waiting = {0};
    char pair_code[EPNETWORK_PAIR_QR_MAX] = "";
    unsigned last_refresh = 0, issued_at = 0;
    pthread_t rx;
    bool running = false;
    int rc = CAST_EXIT;
    while (!wifi_exit) {
        if (!running) {
            atomic_store(&rx_done, false);
            running = pthread_create(&rx, NULL, read_session, NULL) == 0;
            if (!running) { rc = -1; break; }
        }
        struct timespec delay = {.tv_nsec = 20000000};
        nanosleep(&delay, NULL);

        unsigned last = atomic_load(&activity_ms);
        unsigned now = (unsigned)(monotonic_ns() / 1000000);
        bool reset = false;
        if (running && (atomic_load(&rx_done) || (last && now - last > 15000))) {
            close_session(rx);
            running = false;
            reset = true;
        }
        cast_action_t action = cast_controls_update(controls, atomic_load(&video_ready), reset, now);
        if (action == CAST_EXIT) { rc = action; break; }
        if (action == CAST_DISCONNECT) {
            if (running) {
                close_session(rx);
                running = false;
            }
            close(ep_out);
            if (open_wifi_stream(epoch) < 0) { rc = -1; break; }
        }
        if (action == CAST_REFRESH_CODE) *pair_code = 0;
        bool idle = !atomic_load(&video_ready);
        if (!idle) {
            if (waiting.fb_id) hide_panel(&drm, &waiting, HAL_DISPLAY_LAYER_UI);
            continue;
        }
        bool redraw = !waiting.fb_id || action == CAST_REFRESH_CODE;
        if (!redraw && now - last_refresh < 1500) continue;
        last_refresh = now;
        epnetwork_status_t current;
        if (!managed_ready(epoch)) break;
        if (epnetwork_display_status(&current) == 0) {
            if (current.state != EPNETWORK_READY || strcmp(current.token, status.token)) break;
            if (strcmp(current.url, status.url)) {
                status = current;
                *pair_code = 0;
                redraw = true;
            }
        } else if (epoch) break;
        if (!*pair_code || now - issued_at >= 1000u * EPNETWORK_PAIR_TICKET_SECONDS) {
            redraw |= *pair_code != 0;
            *pair_code = 0;
            if (epnetwork_pair_qr(pair_code, sizeof(pair_code)) >= 0) {
                issued_at = lv_ticks();
                redraw = true;
            }
        }
        if (redraw && show_wifi_waiting(&drm, &waiting, &status, pair_code) < 0) {
            rc = -1;
            break;
        }
    }
    if (running) close_session(rx);
    if (ep_out >= 0) close(ep_out);
    cast_controls_destroy(controls);
    hide_panel(&drm, &waiting, HAL_DISPLAY_LAYER_UI);
    return rc;
}

static int supervise_wifi(const char *epoch)
{
    lv_init();
    lv_tick_set_cb(lv_ticks);
    epnetwork_status_t status;
    signal(SIGTERM, leave_wifi);
    signal(SIGINT, leave_wifi);
    epnetwork_lease_t lease = {0};
    int action = epoch ? (epnetwork_display_status(&status) == 0 && status.state == EPNETWORK_READY &&
                          status.mode == EPNETWORK_AP && status.token[0] ? 1 : -1) :
                         choose_wifi(&lease, &status);
    if (action > 0 && !wifi_exit) action = supervise_stream(status, epoch);
    if (epnetwork_release(&lease) < 0) action = -1;
    lv_deinit();
    return action < 0;
}

int main(int argc, char **argv)
{
#ifdef CAST_USB_PLUGIN
    const bool allow_wifi = false;
    const char *usage = "用法：usb_display --usb";
#else
    const bool allow_wifi = true;
    const char *usage = "用法：epass-remote-disp --usb | --wifi | --wifi-managed";
#endif
    if (allow_wifi && argc == 3 && !strcmp(argv[1], "--prepare-wifi")) return prepare_handoff(argv[2], false);
    if (allow_wifi && argc == 3 && !strcmp(argv[1], "--cancel-wifi")) return prepare_handoff(argv[2], true);
    if (argc == 2) {
        if (!strcmp(argv[1], "--help")) {
            puts(usage);
            return 0;
        }
        if (!strcmp(argv[1], "--usb")) {
#ifdef CAST_USB_PLUGIN
            /* Install locations include the SD card. argv[0] and the working
             * directory can both refer to the launcher instead of the app. */
            char binary[PATH_MAX];
            ssize_t n = readlink("/proc/self/exe", binary, sizeof(binary));
            if (n <= 0 || (size_t)n >= sizeof(binary) || binary[0] != '/') return 1;
            binary[n] = '\0';
            execl("/bin/sh", "sh", "-c", usb_script, argv[0], binary, CAST_DRIVER_IMAGE, "plugin", (char *)NULL);
#else
            execl("/bin/sh", "sh", "-c", usb_script, argv[0], CAST_BINARY, CAST_DRIVER_IMAGE, (char *)NULL);
#endif
            perror("start USB transport");
            return 1;
        }
    }
    bool managed = allow_wifi && argc == 2 && !strcmp(argv[1], "--wifi-managed");
    bool wifi_mode = managed || (allow_wifi && argc == 2 && !strcmp(argv[1], "--wifi"));
    if (!wifi_mode && (argc != 6 || strcmp(argv[1], "--usb-endpoints"))) {
        fprintf(stderr, "%s\n", usage);
        return 2;
    }
    char link_control[256] = {0};
    int lock = -1;
    struct wifi_handoff handoff;
    if (wifi_mode) {
        lock = lock_wifi();
        if (lock < 0 || (managed && !take_handoff(lock, &handoff))) return 1;
    }
    if (!wifi_mode) {
        /* The transport shell may already have died before prctl ran. */
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) < 0 || getppid() != atoi(argv[5])) return 1;
        int length = snprintf(link_control, sizeof(link_control), "/sys/class/udc/%s/soft_connect", argv[3]);
        if (length < 0 || length >= (int)sizeof(link_control)) return 2;
    }
    if (hal_display_init(&drm) < 0 ||
        hal_display_init_layer(&drm, VIDEO, 720, 1280, HAL_DISPLAY_LAYER_MODE_MB32_NV12) < 0)
        return 1;
    int ep0 = -1, hid = -1;
    if (!wifi_mode) {
        ep0 = open("/dev/ffs-display/ep0", O_RDWR);
        if (ep0 < 0 || setup(ep0) < 0) { perror("FunctionFS"); hal_display_destroy(&drm); return 1; }
        ep_out = open("/dev/ffs-display/ep1", O_RDONLY);
        ep_in = open("/dev/ffs-display/ep2", O_WRONLY);
        if (ep_out < 0 || ep_in < 0 || write_usb_control(argv[2], argv[3]) < 0) {
            perror("bind"); hal_display_destroy(&drm); return 1;
        }
        hid = open(argv[4], O_WRONLY | O_NONBLOCK | O_CLOEXEC);
        if (hid < 0) { perror("HID input"); hal_display_destroy(&drm); return 1; }
    }
    pthread_t worker;
    if (pthread_create(&worker, NULL, flip_loop, NULL)) return 1;
    int rc = wifi_mode ? supervise_wifi(managed ? handoff.epoch : NULL) : supervise(ep0, hid, link_control);
    if (hid >= 0) close(hid);
    if (lock >= 0) close(lock);
    pthread_mutex_lock(&flip_lock);
    finish_flips = true;
    pthread_cond_signal(&flip_changed);
    pthread_mutex_unlock(&flip_lock);
    pthread_join(worker, NULL);
    hal_display_destroy(&drm);
    return rc != 0;
}
