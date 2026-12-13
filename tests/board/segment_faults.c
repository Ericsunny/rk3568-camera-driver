/* Link into a disposable B07 evrec only, never into entrance-next.
 * --wrap=send,--wrap=fdatasync. No devices, files or processes are opened
 * here. The real worker still captures, releases its buffer and infers. */
#define _GNU_SOURCE
#include "../../src/detect/selfpath.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

ssize_t __real_send(int, const void *, size_t, int);
int __real_fdatasync(int);

static int mode(const char *name)
{
    const char *value = getenv("B07_FIXTURE");
    return value && !strcmp(value, name);
}

ssize_t __wrap_send(int fd, const void *data, size_t len, int flags)
{
    if (!mode("side") || fd != 3 || len != sizeof(struct side_packet))
        return __real_send(fd, data, len, flags);
    static uint64_t start;
    static unsigned n;
    struct side_packet msg = *(const struct side_packet *)data;
    if (!start) start = msg.ready_ns;
    ++n;
    uint64_t ms = (msg.ready_ns - start) / 1000000;
    msg.detection = (struct ep_detection){0};
    if (msg.generation == 1) {
        if (ms >= 4300) {
            fprintf(stderr, "fixture worker_exit ms=%llu n=%u\n", (unsigned long long)ms,n);
            errno = EPIPE; /* worker breaks, closes its session, then exits */
            return -1;
        }
        if (n == 1) {
            ssize_t rc = __real_send(fd, &msg, len, flags);
            if (rc != (ssize_t)len) return rc;
            msg.detection.hit = 1; /* duplicate the accepted negative */
        } else if (n > 4) {
            msg.detection.hit = 1;
            if (n % 3 == 0) msg.generation = 0;
            else if (n % 3 == 1) msg.driver_ns -= 500000000;
            else msg.driver_ns += 1;
        }
    } else if (msg.generation == 2 && n <= 9) {
        msg.detection.hit = 1;
        msg.detection.score = 0.99f;
    }
    return __real_send(fd, &msg, len, flags);
}

int __wrap_fdatasync(int fd)
{
    static unsigned calls;
    if (!mode("slow") && !mode("io")) return __real_fdatasync(fd);
    ++calls;
    /* The startup volume probe also syncs. Fail only the first raw file. */
    static int injected;
    char link[64], path[1024];
    snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    ssize_t size = readlink(link, path, sizeof path - 1);
    path[size < 0 ? 0 : size] = 0;
    if (!injected && mode("io") && size > 5 && !strcmp(path + size - 5, ".part") &&
        !strstr(path, ".packets.part")) {
        injected = 1;
        fprintf(stderr, "fixture sync_error ns=%llu errno=5\n", (unsigned long long)ep_now());
        errno = EIO;
        return -1;
    }
    /* Successful B07 segments sync video, CSV, then metadata. */
    if (mode("slow") && calls % 3 == 1) {
        struct timespec left = {0,500000000};
        uint64_t begin = ep_now();
        while (nanosleep(&left, &left) && errno == EINTR) {}
        fprintf(stderr, "fixture sync=%u start=%llu end=%llu\n", calls,
                (unsigned long long)begin, (unsigned long long)ep_now());
    }
    return __real_fdatasync(fd);
}
