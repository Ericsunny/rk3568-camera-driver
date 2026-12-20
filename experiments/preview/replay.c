/* Read complete access units only. Split a reference at each PLAY or replay at measured pace. */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <errno.h>
#define check(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "bad input or I/O at %d\n", __LINE__);                                 \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)
static long now(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t))
        abort();
    return t.tv_sec * 1000000L + t.tv_nsec / 1000;
}
int main(int argc, char **argv) {
    check(argc == 4 && (!strcmp(argv[1], "split") || !strcmp(argv[1], "pace")));
    int split = !strcmp(argv[1], "split");
    FILE *csv = fopen(argv[2], "r"), *in = fopen(argv[3], "rb"), *out = NULL;
    char line[600];
    static unsigned char buf[1 << 20];
    check(csv && in && fgets(line, sizeof line, csv));
    int current = -1, count = 0;
    long start = 0, prev = -1;
    while (fgets(line, sizeof line, csv)) {
        long arrival, source, t;
        int bytes, key, gen;
        int fields = sscanf(line, "%*d,%ld,%*d,%ld,%d,%*d,%d,%*d,%*u,%*d,%d,%*u,%*u,%*d,%*d,%ld",
                            &source, &arrival, &bytes, &key, &gen, &t);
        check(fields >= 5 && bytes > 0 && bytes < (int)sizeof buf && fread(buf, bytes, 1, in) == 1);
        if (fields == 5)
            t = arrival;
        check(t >= prev);
        prev = t;
        if (split) {
            if (current != gen) {
                check(key && gen == current + 1);
                current = gen;
                if (out)
                    check(!fclose(out));
                char name[80];
                snprintf(name, sizeof name, "part%d.h264", gen);
                out = fopen(name, "wbx");
                check(out);
            }
            check(fwrite(buf, bytes, 1, out) == 1);
        } else {
            if (!count)
                start = now() + 100000 - t;
            long deadline = start + t;
            struct timespec ts = {deadline / 1000000, deadline % 1000000 * 1000};
            int r;
            do
                r = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
            while (r == EINTR);
            check(!r && fwrite(buf, bytes, 1, stdout) == 1 && !fflush(stdout));
            fprintf(stderr, "%d,%ld,%ld,%ld\n", count, source, deadline, now());
        }
        count++;
    }
    if (out)
        check(!fclose(out));
    check(count && feof(csv) && fgetc(in) == EOF && feof(in));
    return 0;
}
