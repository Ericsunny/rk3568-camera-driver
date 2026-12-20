// Private real-time RTSP test sink. Only this process has the impairment trace.
#define _GNU_SOURCE
#include "feedback.h"
#include "policy.h"
#include "tools/rtsp_hub.c"
#include <sys/statvfs.h>
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL line %d: %s errno=%d\n", __LINE__, #x, errno);                   \
            exit(2);                                                                               \
        }                                                                                          \
    } while (0)
enum { N = 2048, TICKS = 6000, US = 1000000 };
static int trace_id;
#include <sys/resource.h>
#include <sys/prctl.h>
#include <dirent.h>
static int64_t origin;
static _Atomic int done = -1;
static _Atomic int64_t stamps[N];
static int64_t now_us(void) {
    struct timespec t;
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &t));
    return t.tv_sec * 1000000LL + t.tv_nsec / 1000;
}
static void until(int64_t us) {
    struct timespec t = {us / US, (us % US) * 1000};
    int rc;
    do
        rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL);
    while (rc == EINTR);
    CHECK(!rc);
}
struct viewer {
    int s, fd;
    uint32_t ssrc;
    FILE *rx, *video;
    int count, missing;
    unsigned packets;
    int high;
    FILE *events;
};
static struct viewer v[4];
static void handshake(struct viewer *a, int s, int high) {
    int port = high ? 18617 : g_rtsp_port;
    a->high = high;
    a->packets = 0;
    a->s = s;
    a->fd = socket(AF_INET, SOCK_STREAM, 0);
    int size = 32768;
    struct timeval tv = {3, 0};
    CHECK(!setsockopt(a->fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof size));
    CHECK(!setsockopt(a->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv));
    socklen_t len = sizeof size;
    CHECK(!getsockopt(a->fd, SOL_SOCKET, SO_RCVBUF, &size, &len));
    struct sockaddr_in addr = {
        .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    CHECK(!connect(a->fd, (void *)&addr, sizeof addr));
    char req[512], rep[2048], session[32] = "";
    for (int k = 0; k < 2; k++) {
        int n = snprintf(
            req, sizeof req, "%s rtsp://127.0.0.1:%d/live%s RTSP/1.0\r\nCSeq: %d\r\n%s%s\r\n\r\n",
            k ? "PLAY" : "SETUP", port, k ? "" : "/trackID=0", k + 1,
            k ? "Session: " : "Transport: RTP/AVP/TCP;unicast;interleaved=0-1", session);
        CHECK(send(a->fd, req, n, MSG_NOSIGNAL) == n);
        size_t b = 0;
        do {
            CHECK(b + 1 < sizeof rep && recv(a->fd, rep + b, 1, 0) == 1);
            rep[++b] = 0;
        } while (!strstr(rep, "\r\n\r\n"));
        CHECK(!strncmp(rep, "RTSP/1.0 200", 12));
        if (!k) {
            char *name = strstr(rep, "Session: "), *id = strstr(rep, "ssrc=");
            CHECK(name && id && sscanf(name, "Session: %31s", session) == 1 &&
                  sscanf(id, "ssrc=%x", &a->ssrc) == 1 && a->ssrc);
        }
    }
    printf("slot=%d rcvbuf=%d ssrc=%08x\n", s, size, a->ssrc);
}
static unsigned u32(uint8_t *b) {
    uint32_t x;
    memcpy(&x, b, 4);
    return ntohl(x);
}

static long step2;
static long service(int s, long t, int n) {
    const long edge[3][6] = {{step2 - 14000000, 10000000, step2, 21000000, 1000000000L, 0},
                             {2000000, 6000000, 10000000, 18000000, 21000000, 1000000000L},
                             {3000000, 7000000, 12000000, 16000000, 20000000, 1000000000L}};
    static const int cap[3][6] = {{24000, 400, 24000, 400, 24000, 0},
                                  {2400, 600, 240, 2400, 600, 2400},
                                  {2400, 850, 520, 2400, 750, 2400}};
    long left = n * 8000L;
    for (int k = 0; k < 6; k++) {
        long e = edge[s - 1][k], b = cap[s - 1][k];
        if (t >= e)
            continue;
        if (left <= (e - t) * b)
            return t + (left + b - 1) / b;
        left -= (e - t) * b;
        t = e;
    }
    abort();
}
static void post(struct Feedback r) { CHECK(send(3, &r, sizeof r, MSG_NOSIGNAL) == sizeof r); }
static void notify(struct viewer *a, const char *why, int wire) {
    fprintf(a->events, "%ld,%s,%d,%u,%d\n", (long)(now_us() - origin), why, a->high, a->ssrc, wire);
}
static void hangup(struct viewer *a) {
    shutdown(a->fd, SHUT_RDWR);
    close(a->fd);
    a->fd = -1;
}
static void enroll(struct viewer *a, int action) {
    post((struct Feedback){.id = a->s, .age_ms = action});
}
static void *receive(void *arg) {
    struct viewer *a = arg, pending = {.fd = -1};
    int s = a->s;
    uint8_t buf[4096], *body = malloc(1024 * 1024);
    CHECK(body);
    long base = 0, previous = -1000000, high_since = -1, reset = -3000000;
    int slow = 0, gen = 0, old = 0, first = 1, stale = 0;
    notify(a, "start", 0);
    for (;;) {
        long t = now_us() - origin;
        if (t > 24000000 && atomic_load(&done) > 0)
            break;
        struct pollfd pf[2] = {{a->fd, POLLIN, 0}, {pending.fd, POLLIN, 0}};
        int pr = poll(pf, 2, 60);
        if (pr < 0 && errno == EINTR)
            continue;
        CHECK(pr >= 0);
        if (!pr) {
            if (atomic_load(&done) > 0)
                break;
            if (t > 27000000)
                break;
            continue;
        }
        if (pending.fd >= 0 && (pf[1].revents & POLLIN)) {
            notify(a, "up_ready", 0);
            hangup(a);
            enroll(a, -2);
            a->fd = pending.fd;
            pending.fd = -1;
            a->packets = 0;
            a->high = 1;
            a->ssrc = pending.ssrc;
            gen++;
            first = 1;
            notify(a, "up", 0);
        }
        int bytes = 0, au_wire = 0, fu = 0, first_n = 0, kb = 0, i = -1, partial = 0;
        long begin = 0, end = 0, source = 0, au_start = 0;
        uint32_t ts = 0;
        for (;;) {
            ssize_t z = recv(a->fd, buf, 4, MSG_WAITALL);
            CHECK(z == 4);
            int n = buf[2] * 256 + buf[3] + 4;
            CHECK(n >= 17 && n <= 4096);
            CHECK(recv(a->fd, buf + 4, n - 4, MSG_WAITALL) == n - 4);
            long last_packet = end;
            end = now_us() - origin;
            if (!au_wire)
                au_start = end;
            if (s) {
                if (!base || end - base > 2000)
                    base = end;
                base = service(s, base, n);
                if (base > end)
                    until(origin + base);
                end = now_us() - origin;
            }
            uint8_t *p = buf;
            CHECK(p[0] == '$' && p[1] == 0);
            CHECK(p[4] == 128 && (p[5] & 127) == 96 && u32(p + 12) == a->ssrc);
            CHECK((uint16_t)a->packets == (uint16_t)(p[6] * 256 + p[7]));
            a->packets++;
            if (!au_wire) {
                ts = u32(p + 8);
                begin = end;
                first_n = n;
                if (a->high) {
                    int32_t ticks = (int32_t)(ts - (uint32_t)(origin * 9 / 100));
                    source = (long)ticks * 100 / 9;
                } else {
                    CHECK(ts % TICKS == 0 && ts / TICKS < N);
                    i = ts / TICKS;
                    source = atomic_load(&stamps[i]) - origin;
                }
            }
            CHECK(ts == u32(p + 8) && bytes + n < 1024 * 1024);
            int type = p[16] & 31, off = 16;
            if (type != 28 || (p[17] & 128)) {
                CHECK(!fu);
                memcpy(body + bytes, "\0\0\0\1", 4);
                bytes += 4;
            }
            if (type == 28) {
                CHECK(n >= 19);
                if (p[17] & 128) {
                    fu = p[17] & 31;
                    body[bytes++] = (p[16] & 224) | fu;
                }
                CHECK(fu && (p[17] & 31) == fu);
                if (p[17] & 64)
                    fu = 0;
                off = 18;
            } else
                CHECK(!fu && type > 0 && type < 24);
            memcpy(body + bytes, p + off, n - off);
            bytes += n - off;
            au_wire += n;

            if (au_wire - first_n >= 3000 && end > begin)
                kb = (int)((au_wire - first_n) * 8000L / (end - begin));
            slow = slow_run(slow, n, last_packet ? end - last_packet : 0);
            if (p[5] & 128)
                break;
            if (s == 1 && a->high && abandon_hd(trace_id, slow, end - au_start, kb)) {
                partial = 1;
                break;
            }
        }
        if (s == 1 && a->high && (partial || (au_start >= 18000000 && au_start < 19000000)))
            fprintf(stderr, "probe mode=%d src=%ld start=%ld end=%ld partial=%d wire=%d\n",
                    trace_id, source, au_start, end, partial, au_wire);
        long age = end - source;
        if (!partial) {
            int key = !!rtsp_has_nal(body, bytes, 5);
            if (first)
                CHECK(key);
            if (key)
                CHECK(rtsp_has_nal(body, bytes, 7) && rtsp_has_nal(body, bytes, 8));
            if (!a->high) {
                CHECK(i == old + 1 || key);
                old = i;
                post((struct Feedback){s, i, kb > 8000 ? 8000 : kb, age / 1000, origin + end,
                                       key ? au_wire : 0});
            }
            // When a new HD connection and the old low stream have the same
            // camera stamp, keep the HD IDR. No look-ahead into the trace.
            if (trace_id == Q && pending.fd >= 0 && !a->high) {
                struct pollfd next = {pending.fd, POLLIN, 0};
                uint8_t header[16];
                if (poll(&next, 1, 6) > 0 && (next.revents & POLLIN) &&
                    recv(pending.fd, header, sizeof header, MSG_PEEK | MSG_DONTWAIT) ==
                        sizeof header &&
                    header[0] == 0x24 && header[1] == 0 && u32(header + 12) == pending.ssrc) {
                    int32_t ticks = (int32_t)(u32(header + 8) - (uint32_t)(origin * 9 / 100));
                    if (same_source((long)ticks * 100 / 9, source)) {
                        notify(a, "coalesce", au_wire);
                        continue;
                    }
                }
            }
            long forwarded = now_us() - origin;
            fprintf(a->rx, "%d,%ld,%ld,%ld,%d,%d,%d,%d,%u,%d,%d,%u,%u,%ld,%ld,%ld\n", i, source,
                    begin, end, bytes, au_wire, key, kb, a->packets, a->high, gen, ts, a->ssrc,
                    au_start, source - previous, forwarded);
            CHECK(fwrite(body, bytes, 1, a->video) == 1);
            if (first)
                notify(a, "first", au_wire);
            first = 0;
            previous = source;
            a->count++;
        }
        if (atomic_load(&done) > 0 && end >= 23930000)
            break;
        if (s == 1 && a->high && (partial || (kb > 0 && kb < 3500) || age > 190000)) {
            notify(a, partial ? "abandon" : "down", au_wire);
            hangup(a);
            handshake(a, s, 0);
            enroll(a, -1);
            post((struct Feedback){.id = -1, .frame = trace_id});
            gen++;
            first = 1;
            high_since = -1;
            reset = end;
            stale = 0;
            notify(a, "low", 0);
            continue;
        }
        if (!a->high) {
            stale = age > 250000 ? stale + 1 : 0;
            if (stale >= 2 && end - reset > 2200000 && end < 22700000 && pending.fd < 0) {
                notify(a, "resync", 0);
                hangup(a);
                handshake(a, s, 0);
                post((struct Feedback){.id = -1});
                gen++;
                first = 1;
                stale = 0;
                high_since = -1;
                reset = end;
                notify(a, "low", 0);
                continue;
            }
        }
        if (s == 1 && !a->high && pending.fd < 0 && kb) {
            if (kb >= 8000 && age < 130000) {
                if (high_since < 0)
                    high_since = end;
                else if (can_upgrade(age, kb, end - high_since) && end < 23400000) {
                    notify(a, "upgrade", 0);
                    handshake(&pending, s, 1);
                    high_since = -1;
                }
            } else
                high_since = -1;
        }
    }
    if (pending.fd >= 0)
        hangup(&pending);
    notify(a, "stop", 0);
    hangup(a);
    free(body);
    return NULL;
}
static FILE *open_log(const char *tag, const char *suffix) {
    char path[512];
    snprintf(path, sizeof path, "%s.%s", tag, suffix);
    FILE *f = fopen(path, "wbx");
    CHECK(f);
    return f;
}
int main(int argc, char **argv) {
    CHECK(argc == 3);
    CHECK(!prctl(PR_SET_PDEATHSIG, SIGTERM));
    DIR *dir = opendir("/proc/self/fd");
    CHECK(dir);
    for (struct dirent *e; (e = readdir(dir));) {
        int f = atoi(e->d_name);
        if (f > 3 && f != dirfd(dir))
            close(f);
    }
    closedir(dir);
    trace_id = atoi(argv[2]);
    CHECK(trace_id == P || trace_id == Q);
    signal(SIGPIPE, SIG_IGN);
    CHECK(!setenv("RTSP_BIND_IPV4", "127.0.0.1", 1));
    rtsp_hub_set_max_clients(6);
    CHECK(!pkb_start(120) && !rtsp_start(0));
    for (int s = 0; s < 4; s++) {
        struct viewer *a = &v[s];
        char name[64];
        snprintf(name, sizeof name, "c%d.csv", s);
        a->rx = open_log(argv[1], name);
        snprintf(name, sizeof name, "c%d.264", s);
        a->video = open_log(argv[1], name);
        fputs("i,source,begin,arrival,bytes,wire,idr,kbps,packets,high,gen,ts,ssrc,first_byte,"
              "delta,forwarded\n",
              a->rx);
        snprintf(name, sizeof name, "c%d.events", s);
        a->events = open_log(argv[1], name);
        fputs("at,action,high,ssrc,wire\n", a->events);
        handshake(a, s, s < 2);
    }
    for (int x = 0; x < 4; x++)
        for (int y = 0; y < x; y++)
            CHECK(v[x].ssrc != v[y].ssrc);
    pthread_mutex_lock(&g_rtsp_lock);
    int playing = count_playing_locked();
    pthread_mutex_unlock(&g_rtsp_lock);
    CHECK(playing == 2);
    fprintf(stderr, "PLAY tag=%s low=%d ns=%ld pid=%d\n", argv[1], playing, now_us() * 1000L,
            getpid());
    CHECK(send(3, "R", 1, MSG_NOSIGNAL) == 1);
    enroll(&v[0], -2);
    enroll(&v[1], -2);
    pthread_t th[4];
    int count = 0;
    uint8_t *m = malloc(1024 * 1024);
    CHECK(m);
    for (;;) {
        ssize_t n = recv(3, m, 1024 * 1024, 0);
        CHECK(n >= (ssize_t)sizeof(struct AccessUnit));
        struct AccessUnit h;
        memcpy(&h, m, sizeof h);
        if (!h.bytes)
            break;
        CHECK(count < N && h.frame == count && h.bytes + (int)sizeof h == n);
        if (!count) {
            origin = h.source_us;
            step2 = 18000000L + ((15 - (h.driver - 2) % 15) % 15) * 1000000L / 30 + 38000;
            fprintf(stderr, "TRACE origin=%ld driver=%d second=%ld\n", (long)origin, h.driver,
                    step2);
            for (int s = 0; s < 4; s++)
                CHECK(!pthread_create(&th[s], NULL, receive, &v[s]));
        }
        stamps[count] = h.source_us;
        unsigned char *p = m + sizeof h;
        int key = !!rtsp_has_nal(p, h.bytes, 5);
        if (!count)
            CHECK(key);
        pkb_push(p, h.bytes, count, key, ((uint64_t)count * 1000000000 + 14) / 15);
        count++;
    }
    CHECK(count > 0);
    atomic_store(&done, count);
    for (int s = 0; s < 4; s++)
        CHECK(!pthread_join(th[s], NULL));
    rtsp_stats_report();
    rtsp_hub_set_stop();
    rtsp_stop();
    pkb_stop();
    for (int s = 0; s < 4; s++) {
        CHECK(!fclose(v[s].rx) && !fclose(v[s].video));
        CHECK(!fclose(v[s].events));
        fprintf(stderr, "peer=%d n=%d\n", s, v[s].count);
        CHECK(v[s].count > 0);
    }
    struct rusage ru;
    CHECK(getrusage(RUSAGE_SELF, &ru) == 0);
    fprintf(stderr, "LEAVE tag=%s active=0 ns=%ld cpu_us=%ld cs=%ld\n", argv[1], now_us() * 1000L,
            ru.ru_utime.tv_sec * 1000000L + ru.ru_utime.tv_usec + ru.ru_stime.tv_sec * 1000000L +
                ru.ru_stime.tv_usec,
            ru.ru_nvcsw + ru.ru_nivcsw);
    return 0;
}
