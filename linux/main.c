#include "cast.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <libusb.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_AU (1024u * 1024u)
static libusb_device_handle *device;
static int net_fd = -1;
static unsigned char out_ep, in_ep, data[MAX_AU+1];
static int interface = -1;
static volatile sig_atomic_t interrupted;
static double last_io, usb_time;

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static void stop(int signum) { (void)signum; interrupted = 1; }
bool stopping(void) { return interrupted != 0; }

static bool bulk(unsigned char ep, void *bytes, unsigned size)
{
    int transferred = 0;
    int rc = libusb_bulk_transfer(device, ep, bytes, size, &transferred, 4000);
    if (rc || transferred != (int)size)
        fprintf(stderr, "USB %02x: %s (%d/%u)\n", ep, libusb_error_name(rc), transferred, size);
    return !rc && transferred == (int)size;
}

static bool sock_write_all(int fd, const void *buf, size_t len)
{
    const unsigned char *p = buf;
    while (len) {
        ssize_t n = send(fd, p, len, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += (size_t)n;
        len -= (size_t)n;
    }
    return true;
}

static bool sock_packet(const void *hdr, size_t hdr_len, const void *payload, size_t pay_len)
{
    struct iovec iov[2] = {
        {.iov_base = (void *)hdr, .iov_len = hdr_len},
        {.iov_base = (void *)payload, .iov_len = pay_len},
    };
    int cnt = pay_len ? 2 : 1;
    struct iovec *cur = iov;
    while (cnt > 0) {
        ssize_t n = writev(net_fd, cur, cnt);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            fprintf(stderr, "Wi-Fi 发送失败: %s\n", n < 0 ? strerror(errno) : "连接已关闭");
            return false;
        }
        size_t done = (size_t)n;
        while (cnt > 0 && done >= cur->iov_len) {
            done -= cur->iov_len;
            cur++;
            cnt--;
        }
        if (cnt > 0 && done > 0) {
            cur->iov_base = (unsigned char *)cur->iov_base + done;
            cur->iov_len -= done;
        }
    }
    return true;
}

static bool sock_read_exact(int fd, void *buf, size_t len)
{
    unsigned char *p = buf;
    while (len) {
        ssize_t n = recv(fd, p, len, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += (size_t)n;
        len -= (size_t)n;
    }
    return true;
}

static bool packet(const char *tag, void *payload, unsigned size)
{
    unsigned char header[8];
    uint32_t length = htole32(size);
    memcpy(header, tag, 4);
    memcpy(header + 4, &length, 4);
    double start = now();
    bool ok = net_fd >= 0 ?
        sock_packet(header, sizeof(header), payload, size) :
        (bulk(out_ep, header, sizeof(header)) && (!size || bulk(out_ep, payload, size)));
    last_io = now();
    usb_time += last_io - start;
    return ok;
}

bool heartbeat(void) { return now()-last_io < 5 || packet("PING", NULL, 0); }

static bool request_access(libusb_device *usb)
{
    char node[48], acl[48];
    snprintf(node, sizeof(node), "/dev/bus/usb/%03u/%03u", libusb_get_bus_number(usb),
             libusb_get_device_address(usb));
    snprintf(acl, sizeof(acl), "u:%lu:rw", (unsigned long)getuid());
    pid_t pid = fork();
    if (!pid) {
        execl("/usr/bin/pkexec", "pkexec", "/usr/bin/setfacl", "-m", acl, "--", node, (char *)NULL);
        _exit(127);
    }
    if (pid < 0) return false;
    int status;
    while (waitpid(pid, &status, 0) < 0) if (errno != EINTR) return false;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static int display_interface(libusb_device *usb)
{
    struct libusb_device_descriptor desc;
    if (libusb_get_device_descriptor(usb, &desc) || desc.idVendor != 0x1d6b || desc.idProduct != 0x0205) return -1;
    struct libusb_config_descriptor *cfg;
    if (libusb_get_active_config_descriptor(usb, &cfg)) return -1;
    int number = -1;
    for (unsigned i = 0; i < cfg->bNumInterfaces; i++) {
        const struct libusb_interface_descriptor *d = cfg->interface[i].altsetting;
        if (d->bInterfaceClass != 255 || d->bInterfaceSubClass != 0x45 || d->bInterfaceProtocol != 1) continue;
        in_ep = out_ep = 0;
        for (unsigned j = 0; j < d->bNumEndpoints; j++) {
            const struct libusb_endpoint_descriptor *ep = &d->endpoint[j];
            if ((ep->bmAttributes & 3) != LIBUSB_TRANSFER_TYPE_BULK) continue;
            if (ep->bEndpointAddress & LIBUSB_ENDPOINT_IN) in_ep = ep->bEndpointAddress;
            else out_ep = ep->bEndpointAddress;
        }
        if (out_ep && in_ep) number = d->bInterfaceNumber;
        break;
    }
    libusb_free_config_descriptor(cfg);
    return number;
}

static bool open_display(void)
{
    libusb_device **list;
    ssize_t count = libusb_get_device_list(NULL, &list);
    if (count < 0) return false;
    for (ssize_t idx = 0; idx < count; idx++) {
        int number = display_interface(list[idx]);
        if (number < 0) continue;
        int rc = libusb_open(list[idx], &device);
        if (rc == LIBUSB_ERROR_ACCESS && request_access(list[idx]))
            rc = libusb_open(list[idx], &device);
        if (!rc) rc = libusb_claim_interface(device, number);
        if (!rc) interface = number;
        else fprintf(stderr, "打开副屏: %s\n", libusb_error_name(rc));
        break;
    }
    libusb_free_device_list(list, 1);
    if (interface < 0) { fprintf(stderr, "未找到可用的 USB 副屏接口\n"); return false; }
    if (libusb_set_interface_alt_setting(device, interface, 0)) return false;
    return libusb_control_transfer(device, LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_INTERFACE,
                                   0x45, 0, interface, NULL, 0, 4000) == 0;
}

static bool open_wifi_display(const char *url, const char *token)
{
    if (!token || !*token) {
        fprintf(stderr, "Wi-Fi 模式需要 --token 或环境变量 EPASS_WIFI_TOKEN\n");
        return false;
    }
    if (strncmp(url, "http://", 7) != 0) {
        fprintf(stderr, "URL 应为 http://设备IP[:端口]\n");
        return false;
    }
    const char *authority = url + 7;
    const char *slash = strchr(authority, '/');
    if (slash && slash[1] != '\0') {
        fprintf(stderr, "URL 应为 http://设备IP[:端口]\n");
        return false;
    }
    size_t auth_len = slash ? (size_t)(slash - authority) : strlen(authority);
    if (!auth_len || auth_len >= 128) return false;
    char host_port[128], host[128], port[16] = "80";
    memcpy(host_port, authority, auth_len);
    host_port[auth_len] = 0;
    char *colon = strrchr(host_port, ':');
    if (colon) {
        *colon = 0;
        snprintf(port, sizeof(port), "%s", colon + 1);
    }
    snprintf(host, sizeof(host), "%s", host_port);
    if (!host[0] || !port[0]) return false;

    struct addrinfo hints = {.ai_socktype = SOCK_STREAM, .ai_family = AF_UNSPEC}, *res = NULL;
    if (getaddrinfo(host, port, &hints, &res) != 0 || !res) {
        fprintf(stderr, "无法解析地址 %s:%s\n", host, port);
        return false;
    }
    int fd = -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
        if (fd < 0) continue;
        struct timeval tv = {.tv_sec = 8, .tv_usec = 0};
        const int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) {
        fprintf(stderr, "无法连接 %s:%s\n", host, port);
        return false;
    }

    char req[512];
    int req_len = snprintf(req, sizeof(req),
        "POST /v1/stream/display HTTP/1.1\r\n"
        "Host: %s\r\n"
        "Authorization: Bearer %s\r\n"
        "Content-Length: 0\r\n\r\n",
        host, token);
    if (req_len <= 0 || (size_t)req_len >= sizeof(req) || !sock_write_all(fd, req, (size_t)req_len)) {
        close(fd);
        return false;
    }

    char resp[1024];
    size_t used = 0;
    while (used + 1 < sizeof(resp)) {
        ssize_t n = recv(fd, resp + used, 1, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        used += 1;
        resp[used] = 0;
        if (used >= 4 && !memcmp(resp + used - 4, "\r\n\r\n", 4)) break;
    }
    if (used < 13 || strncmp(resp, "HTTP/1.1 101 ", 13) != 0) {
        char body[256] = {0};
        ssize_t bn = recv(fd, body, sizeof(body) - 1, MSG_DONTWAIT);
        if (bn > 0) body[bn] = 0;
        char *eol = strstr(resp, "\r\n");
        if (eol) *eol = 0;
        fprintf(stderr, "Wi-Fi 副屏未就绪: %s %s\n", used ? resp : "无响应", body);
        close(fd);
        return false;
    }
    net_fd = fd;
    return true;
}

struct options {
    const char *source, *encoder, *direction, *url, *token;
    unsigned limit, bitrate;
};

static bool wait_encoder(pid_t pid)
{
    double deadline = now() + 0.5;
    for (;;) {
        pid_t rc = waitpid(pid, NULL, WNOHANG);
        if (rc == pid || (rc < 0 && errno == ECHILD)) return true;
        if ((rc < 0 && errno != EINTR) || now() >= deadline) return false;
        usleep(10000);
    }
}

/* Even SIGKILL can be deferred while a driver is in uninterruptible sleep.
 * Bound both waits so the portal, socket and USB cleanup remains reachable. */
static bool stop_encoder(pid_t pid, bool force)
{
    if (!force) {
        kill(pid, SIGTERM);
        if (wait_encoder(pid)) return true;
    }
    kill(pid, SIGKILL);
    if (wait_encoder(pid)) return true;
    fprintf(stderr, "等待编码器退出超时，继续释放投屏资源。\n");
    return false;
}

/* 模拟 KWin 切换模式时只更新 CAPS、不重新查询 ALLOCATION 的输入。
 * 仅第二路屏蔽查询，让旧版 vapostproc 暴露沿用第一路上传尺寸的问题。
 * 发行版可能回移 GStreamer 8124136a，直接检测运行时行为。 */
static bool VaCanResize(int remote)
{
    pid_t pid = fork();
    if (pid < 0) return false;
    if (!pid) {
        close(remote);
        int fd = open("/dev/null", O_WRONLY);
        if (fd < 0 || dup2(fd, STDOUT_FILENO) < 0 || dup2(fd, STDERR_FILENO) < 0)
            _exit(127);
        if (fd > STDERR_FILENO) close(fd);
        execlp("gst-launch-1.0", "gst-launch-1.0", "-q",
               "concat", "name=c", "!", "vapostproc", "!",
               "video/x-raw(memory:VAMemory),format=NV12,width=128,height=128",
               "!", "fakesink", "sync=false",
               "videotestsrc", "num-buffers=1", "!",
               "video/x-raw,format=BGRA,width=256,height=128", "!", "c.",
               "videotestsrc", "num-buffers=2", "!",
               "video/x-raw,format=BGRA,width=128,height=256", "!",
               "identity", "drop-allocation=true", "!", "c.", (char *)NULL);
        _exit(127);
    }

    int status;
    double deadline = now() + 2;
    while (!stopping() && now() < deadline) {
        pid_t done = waitpid(pid, &status, WNOHANG);
        if (done == pid) return WIFEXITED(status) && WEXITSTATUS(status) == 0;
        if (done < 0 && errno != EINTR) return false;
        usleep(10000);
    }
    stop_encoder(pid, true);
    return false;
}

static pid_t encoder(const struct options *o, int remote, uint32_t node, bool kwin_virtual, int stream[2])
{
    bool va_compat = kwin_virtual && !strcmp(o->encoder, "va") && !VaCanResize(remote);
    if (va_compat)
        fprintf(stderr, "GStreamer 未通过 VA 分辨率切换检测，尝试 VA 兼容模式。\n");
    if (stopping()) return -1;

    /* 普通管道能塞进许多很小的桌面 P 帧。包模式每次写占一个槽，
     * 限到一页后，USB 背压会及时传回编码前的可丢帧队列。 */
    if (pipe2(stream, O_DIRECT | O_CLOEXEC)) return -1;
    if (fcntl(stream[1], F_SETPIPE_SZ, sysconf(_SC_PAGESIZE)) < 0) {
        close(stream[0]);
        close(stream[1]);
        return -1;
    }
    pid_t pid = fork();
    if (pid != 0) {
        close(stream[1]);
        if (pid < 0) close(stream[0]);
        return pid;
    }
    if (dup2(stream[1], STDOUT_FILENO) < 0) _exit(1);
    close(stream[0]);
    close(stream[1]);
    char source[384];
    if (remote >= 0)
        /* KWin 的共享节流器会推迟已经按 vblank 产生的画面；
         * 先接收 damage，再按源时间戳限到 60，避免编码重复更新。 */
        snprintf(source, sizeof(source),
                 "pipewiresrc fd=%d path=%u ! video/x-raw(ANY),framerate=[0/1,60/1],max-framerate=%s",
                 remote, node, kwin_virtual ?
                 "0/1 ! videorate drop-only=true skip-to-first=true ! video/x-raw(ANY),framerate=60/1" : "60/1");
    else if (!strcmp(o->source, "test"))
        strcpy(source, "videotestsrc pattern=ball is-live=true ! video/x-raw,width=720,height=1280,framerate=60/1");
    else
        strcpy(source, "ximagesrc use-damage=false ! video/x-raw,framerate=60/1");

    const char *convert, *raw, *encode;
    if (!strcmp(o->encoder, "va")) {
        convert = va_compat ?
            "identity drop-allocation=true ! vapostproc add-borders=true" :
            "vapostproc add-borders=true";
        raw = "video/x-raw(memory:VAMemory),format=NV12";
        encode = "vah265enc rate-control=vbr target-usage=7 b-frames=0 ref-frames=1 num-slices=1 key-int-max=60";
    } else {
        bool nv = !strcmp(o->encoder, "nv");
        convert = "videoflip";
        raw = nv ? "video/x-raw,format=NV12" : "video/x-raw,format=I420";
        encode = nv ? "nvh265enc gop-size=60 bframes=0 zerolatency=true num-slices=1" :
                      "x265enc speed-preset=ultrafast tune=zerolatency key-int-max=60 option-string=pools=2:frame-threads=1:bframes=0:slices=1";
    }
    char pipeline[1536];
    int length = snprintf(pipeline, sizeof(pipeline),
        "%s ! queue max-size-buffers=1 leaky=downstream ! %s video-direction=%s %s"
        "! %s,width=720,height=1280,pixel-aspect-ratio=1/1 ! %s bitrate=%u "
        "! h265parse ! video/x-h265,stream-format=hvc1,alignment=au "
        "! gdppay ! fdsink fd=1 sync=false",
        source, convert, o->direction, !strcmp(o->encoder,"va") ? "" : "! videoconvertscale ",
        raw, encode, o->bitrate);
    if (length < 0 || (size_t)length >= sizeof(pipeline)) _exit(1);
    char *args[80];
    args[0] = "gst-launch-1.0";
    args[1] = "-q";
    size_t n = 2;
    char *state;
    for (char *part = strtok_r(pipeline, " ", &state); part; part = strtok_r(NULL, " ", &state)) {
        if (n >= sizeof(args)/sizeof(args[0])-1) _exit(1);
        args[n++] = part;
    }
    args[n] = NULL;
    execvp(args[0], args);
    perror(args[0]);
    _exit(127);
}

struct reader {
    int fd;
    double deadline;
    unsigned char partial[PIPE_BUF];
    size_t offset, used;
    bool disconnected;
};

static bool read_all(struct reader *r, unsigned char *p, size_t len)
{
    while (len && !stopping()) {
        if (r->deadline && now() >= r->deadline) {
            fprintf(stderr, "等待编码首帧超时\n");
            return false;
        }
        if (r->offset < r->used) {
            size_t n = r->used - r->offset;
            if (n > len) n = len;
            memcpy(p, r->partial + r->offset, n);
            p += n;
            len -= n;
            r->offset += n;
            continue;
        }
        struct pollfd pollfd = {.fd=r->fd, .events=POLLIN};
        int ready = poll(&pollfd, 1, 500);
        if (portal_closed()) { interrupted = 1; return false; }
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0 || !heartbeat()) { r->disconnected = true; return false; }
        if (!ready) continue;
        /* 包模式短读会丢掉余下字节；GDP 头和负载可以在同一次 writev 中。 */
        bool buffered = len < sizeof(r->partial);
        ssize_t got = buffered ? read(r->fd, r->partial, sizeof(r->partial)) : read(r->fd, p, len);
        if (got <= 0) return false;
        if (buffered) {
            r->offset = 0;
            r->used = (size_t)got;
        } else {
            p += got;
            len -= (size_t)got;
        }
    }
    return len == 0;
}

static unsigned parse_config(unsigned char *config)
{
    const char *key = "codec_data=(buffer)";
    char *hex = strstr((char *)data, key);
    if (!hex) return 0;
    hex += strlen(key);
    unsigned n = 0;
    while (isxdigit((unsigned char)hex[0]) && isxdigit((unsigned char)hex[1])) {
        char byte[3] = {hex[0], hex[1], 0};
        config[n++] = strtoul(byte, NULL, 16);
        hex += 2;
    }
    return n >= 23 ? n : 0;
}

static int stream_video(int fd, const struct options *o)
{
    struct reader reader = {.fd=fd, .deadline=now()+5};
    static unsigned char config[MAX_AU/2];
    unsigned config_len = 0, limit = o->limit;
    unsigned sent = 0;
    double first = 0;
    while (!stopping() && (!limit || sent < limit)) {
        /* GDP 1.0 用固定的网络字节序头分隔 caps 事件与完整的访问单元。 */
        unsigned char header[62];
        if (!read_all(&reader, header, sizeof(header))) break;
        unsigned type = (unsigned)header[4]*256 + header[5];
        uint32_t len;
        memcpy(&len, header+6, sizeof(len));
        len = ntohl(len);
        if (header[0] != 1 || len > MAX_AU || !read_all(&reader, data, len)) break;
        if (type == 2 && !sent) {
            data[len] = 0;
            config_len = parse_config(config);
        } else if (type == 1) {
            if (!config_len || !len) break;
            if (!sent) {
                /* 等首帧完整到达，避免把失败后端的参数集发给接收器。 */
                if (!packet("CFG1", config, config_len)) return 1;
                reader.deadline = 0;
                first = now();
                usb_time = 0;
            }
            if (!packet("HEV1", data, len)) return 1;
            if (!sent) {
                const char *body = !strcmp(o->encoder, "va") ? "正在使用 VA-API 硬件编码" :
                    !strcmp(o->encoder, "nv") ? "正在使用 NVIDIA NVENC 硬件编码" :
                    "正在使用 CPU 软件编码（x265）";
                fprintf(stderr, "%s\n", body);
                notify_encoder(body);
            }
            sent++;
        }
    }
    if (!sent && !stopping() && !reader.disconnected) return -1;
    uint32_t shown = 0;
    if (!packet("END1", NULL, 0)) return 1;
    bool ack_ok = false;
    if (net_fd >= 0) {
        shutdown(net_fd, SHUT_WR);
        ack_ok = sock_read_exact(net_fd, &shown, sizeof(shown));
    } else {
        ack_ok = bulk(in_ep, &shown, sizeof(shown));
    }
    if (!ack_ok) return 1;
    shown = le32toh(shown);
    double elapsed = now() - first;
    fprintf(stderr, "编码并发送 %u 帧，设备翻页 %u 帧，%.2f fps，%s 写入含背压 %.2f ms/帧\n",
            sent, shown, sent ? shown / elapsed : 0, net_fd >= 0 ? "Wi-Fi" : "USB",
            sent ? usb_time * 1000 / sent : 0);
    return shown != sent || (!stopping() && (!limit || sent != limit));
}

static int usage(void)
{
    puts("epass-cast [--url http://IP[:PORT]] [--token TOKEN] [--bitrate KBPS] "
         "[--source virtual|monitor|x11|test] [--encoder auto|va|nv|cpu] "
         "[--rotate normal|left|right|inverted] [--frames N]");
    return 2;
}

int main(int argc, char **argv)
{
    struct options o = {
        .source = "virtual",
        .encoder = "auto",
        .direction = "identity",
        .url = getenv("EPASS_WIFI_URL"),
        .token = getenv("EPASS_WIFI_TOKEN"),
    };
    for (int i=1; i<argc; i++) {
        const char *arg=argv[i];
        if (!strcmp(arg,"--help")) { usage(); return 0; }
        if (++i >= argc) return usage();
        const char *val=argv[i];
        if (!strcmp(arg,"--source") && (!strcmp(val,"virtual") || !strcmp(val,"monitor") || !strcmp(val,"test") || !strcmp(val,"x11"))) o.source=val;
        else if (!strcmp(arg,"--encoder") && (!strcmp(val,"auto") || !strcmp(val,"va") || !strcmp(val,"nv") || !strcmp(val,"cpu"))) o.encoder=val;
        else if (!strcmp(arg,"--url")) o.url=val;
        else if (!strcmp(arg,"--token")) o.token=val;
        else if (!strcmp(arg,"--bitrate")) {
            char *end;
            unsigned long b=strtoul(val,&end,10);
            if (!*val || *end || *val=='-' || b<500 || b>50000) return usage();
            o.bitrate=(unsigned)b;
        } else if (!strcmp(arg,"--rotate")) {
            if (!strcmp(val,"left")) o.direction="90l";
            else if (!strcmp(val,"right")) o.direction="90r";
            else if (!strcmp(val,"inverted")) o.direction="180";
            else if (strcmp(val,"normal")) return usage();
            else o.direction="identity";
        } else if (!strcmp(arg,"--frames")) {
            char *end;
            unsigned long n=strtoul(val,&end,10);
            if (!*val || *end || *val=='-' || n>UINT32_MAX) return usage();
            o.limit=n;
        } else return usage();
    }
    if (!o.bitrate) o.bitrate = o.url ? 5500 : 16000;
    signal(SIGINT, stop);
    signal(SIGTERM, stop);
    signal(SIGPIPE, SIG_IGN);
    bool usb_inited = false;
    if (!o.url) {
        if (libusb_init(NULL)) return 1;
        usb_inited = true;
    }
    int rc = 1, remote = -1;
    if (!(o.url ? open_wifi_display(o.url, o.token) : open_display())) goto done;
    last_io = now();
    uint32_t node = 0;
    bool kwin_virtual = false;
    if (!strcmp(o.source,"virtual") || !strcmp(o.source,"monitor")) {
        remote = open_portal(!strcmp(o.source,"virtual"), o.direction[0]=='9', &node, &kwin_virtual);
        if (remote < 0) goto failed;
    }
    const char *backends[] = {"va", "nv", "cpu"};
    bool automatic = !strcmp(o.encoder, "auto");
    size_t count = automatic ? sizeof(backends)/sizeof(backends[0]) : 1;
    for (size_t i = 0; i < count && !stopping(); i++) {
        if (automatic) o.encoder = backends[i];
        if (portal_closed() || !heartbeat()) break;
        /* 同一共享会话内，每个新进程需要独立的 PipeWire 连接。 */
        if (i && remote >= 0) {
            close(remote);
            remote = open_remote();
            if (remote < 0) break;
        }
        int stream[2];
        fprintf(stderr, "尝试编码器 %s\n", o.encoder);
        pid_t pid = encoder(&o, remote, node, kwin_virtual, stream);
        if (pid < 0) { if (!stopping()) perror("encoder"); break; }
        rc = stream_video(stream[0], &o);
        close(stream[0]);
        if (!stop_encoder(pid, rc < 0)) {
            rc = 1;
            goto done;
        }
        if (rc >= 0) goto done;
        fprintf(stderr, "编码器 %s 未输出首帧\n", o.encoder);
    }
failed:
    rc = 1;
    if (packet("END1", NULL, 0)) {
        uint32_t ack;
        if (net_fd >= 0) { shutdown(net_fd, SHUT_WR); sock_read_exact(net_fd, &ack, 4); }
        else bulk(in_ep, &ack, 4);
    }
done:
    if (remote >= 0) close(remote);
    close_portal();
    if (net_fd >= 0) close(net_fd);
    if (interface >= 0) libusb_release_interface(device, interface);
    if (device) libusb_close(device);
    if (usb_inited) libusb_exit(NULL);
    return rc;
}
