#pragma once

#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <time.h>
#include <unistd.h>

#ifndef CAST_WIFI_LOCK
#define CAST_WIFI_LOCK "/run/epass-remote-disp.lock"
#endif
#ifndef CAST_WIFI_STATUS
#define CAST_WIFI_STATUS "/sys/class/power_supply/epass-bmc/wifi_status"
#endif

/* This is a one-use handoff on the existing lock, not a network credential. */
struct wifi_handoff {
    int64_t expires_ms;
    char epoch[9];
    char reserved[7];
};

static int lock_wifi(void)
{
    int fd = open(CAST_WIFI_LOCK, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd >= 0 && flock(fd, LOCK_EX | LOCK_NB)) {
        close(fd);
        fd = -1;
    }
    return fd;
}

static bool valid_epoch(const char *epoch)
{
    return strlen(epoch) == 8 && strspn(epoch, "0123456789abcdef") == 8 &&
           strcmp(epoch, "00000000");
}

static bool managed_ready(const char *epoch)
{
    if (!epoch) return true;
    FILE *file = fopen(CAST_WIFI_STATUS, "r");
    if (!file) return false;
    char line[1024];
    bool ok = fgets(line, sizeof(line), file) && strchr(line, '\n');
    fclose(file);
    if (!ok) return false;
    const char *key = "\"managed_epoch\":\"";
    const char *value = strstr(line, key);
    if (!value) return false;
    value += strlen(key);
    return !strncmp(value, epoch, 8) && value[8] == '"';
}

static bool read_handoff(int fd, struct wifi_handoff *handoff, int64_t now)
{
    return pread(fd, handoff, sizeof(*handoff), 0) == sizeof(*handoff) &&
           !handoff->epoch[8] && valid_epoch(handoff->epoch) &&
           handoff->expires_ms > now && handoff->expires_ms <= now + 6000;
}

static int64_t handoff_time(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0) return -1;
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int prepare_handoff(const char *epoch, bool cancel)
{
    if (!valid_epoch(epoch)) return 1;
    int fd = lock_wifi();
    if (fd < 0) return 1;
    int64_t now = handoff_time();
    struct wifi_handoff previous;
    bool pending = read_handoff(fd, &previous, now);
    bool ok = false;
    if (cancel) {
        if (pending && !strcmp(previous.epoch, epoch)) ok = !ftruncate(fd, 0);
    } else if (now >= 0 && !pending && managed_ready(epoch)) {
        struct wifi_handoff request = {.expires_ms = now + 6000};
        memcpy(request.epoch, epoch, sizeof(request.epoch));
        ok = !ftruncate(fd, 0) && pwrite(fd, &request, sizeof(request), 0) == sizeof(request);
    }
    close(fd);
    return ok ? 0 : 1;
}

static bool take_handoff(int fd, struct wifi_handoff *handoff)
{
    int64_t now = handoff_time();
    bool ok = now >= 0 && read_handoff(fd, handoff, now);
    return !ftruncate(fd, 0) && ok && managed_ready(handoff->epoch);
}
