/* Exercise the real Linux encoder on synthetic test frames. No display or USB session required. */
#define main cast_main
#include "../linux/main.c"
#undef main
#include <assert.h>

static void run(bool suspend, bool force)
{
    const struct options options = {
        .source = "test", .encoder = "cpu", .bitrate = 1000, .direction = "identity",
    };
    int stream[2];
    pid_t child = encoder(&options, -1, 0, false, stream);
    assert(child > 0);
    struct pollfd ready = { .fd = stream[0], .events = POLLIN };
    assert(poll(&ready, 1, 10000) == 1);
    char frame[4096];
    assert(read(stream[0], frame, sizeof(frame)) > 0);
    if (suspend) {
        int status;
        assert(!kill(child, SIGSTOP));
        assert(waitpid(child, &status, WUNTRACED) == child && WIFSTOPPED(status));
    }
    close(stream[0]);
    double start = now();
    assert(stop_encoder(child, force));
    double elapsed = now() - start;
    assert(waitpid(child, NULL, WNOHANG) < 0 && errno == ECHILD);
    if (suspend && !force) assert(elapsed >= 0.49);
    assert(elapsed < 1.5);
    printf("real GStreamer child stopped=%d force=%d reaped in %.3fs\n", suspend, force, elapsed);
}

int main(void)
{
    run(false, false);
    run(true, false);
    run(true, true);
    return 0;
}
