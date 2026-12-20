/* Run from an empty test directory. Only relative paths are accessed. */
#define _GNU_SOURCE
#define CAST_WIFI_LOCK "display.lock"
#define CAST_WIFI_STATUS "wifi_status"
#include "../managed.h"
#include <assert.h>

static void publish(const char *epoch)
{
    FILE *f = fopen(CAST_WIFI_STATUS, "w");
    assert(f);
    assert(fprintf(f, "{\"managed_epoch\":\"%s\"}\n", epoch) > 0);
    assert(!fclose(f));
}

static bool consume(void)
{
    struct wifi_handoff request;
    int fd = lock_wifi();
    assert(fd >= 0);
    bool ok = take_handoff(fd, &request);
    close(fd);
    return ok;
}

int main(void)
{
    const char *first = "00000004", *second = "00000006";
    assert(access(CAST_WIFI_LOCK, F_OK) && access(CAST_WIFI_STATUS, F_OK));
    assert(!consume() && prepare_handoff(first, false));
    publish("00000000");
    assert(prepare_handoff("00000000", false) && prepare_handoff(first, false));
    publish(first);
    assert(prepare_handoff("0000000Z", false) && prepare_handoff("4", false));
    assert(!prepare_handoff(first, false));
    assert(prepare_handoff(first, false));
    assert(consume() && !consume());
    assert(!prepare_handoff(first, false));
    publish(second);
    assert(!consume() && !consume());
    assert(prepare_handoff(first, false) && !prepare_handoff(second, false));
    assert(prepare_handoff(first, true) && consume());
    assert(!prepare_handoff(second, false));
    assert(!prepare_handoff(second, true) && !consume());
    assert(!prepare_handoff(second, false));
    int fd = lock_wifi();
    assert(fd >= 0);
    struct wifi_handoff request;
    assert(!read_handoff(fd, &request, handoff_time() + 6001));
    assert(lock_wifi() < 0);
    close(fd);
    assert(!unlink(CAST_WIFI_STATUS) && !unlink(CAST_WIFI_LOCK));
    puts("handoff: current network only, one use, stale, invalid, expired, cancellation and lock contention passed");
}
