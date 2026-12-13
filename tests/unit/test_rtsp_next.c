/* Actual hub with linker barriers at the two sides of the lost-wakeup race. */
#include "../../tools/rtsp_hub.c"
#include <assert.h>

enum schedule { FREE, BEFORE_LOCK, AT_WAIT };
static enum schedule schedule;
static pthread_barrier_t gate;
static _Thread_local int after_play;
static _Thread_local int paused;
static atomic_int running;

ssize_t __real_send(int, const void *, size_t, int);
int __real_pthread_mutex_lock(pthread_mutex_t *);
int __real_pthread_cond_wait(pthread_cond_t *, pthread_mutex_t *);

ssize_t __wrap_send(int fd, const void *buf, size_t size, int flags)
{
    ssize_t n = __real_send(fd, buf, size, flags);
    if (schedule == BEFORE_LOCK && n > 0 && memmem(buf, n, "RTP-Info:", 9))
        after_play = 1;
    return n;
}

int __wrap_pthread_mutex_lock(pthread_mutex_t *lock)
{
    if (after_play && lock == &g_rtsp_lock) {
        after_play = 0;
        pthread_barrier_wait(&gate); /* outer stop check has already passed */
        pthread_barrier_wait(&gate); /* release only after both broadcasts */
    }
    return __real_pthread_mutex_lock(lock);
}

int __wrap_pthread_cond_wait(pthread_cond_t *cond, pthread_mutex_t *lock)
{
    if (cond == &g_pkb_cond) {
        assert(lock == &g_pkb_lock && !g_pkb_stop_local);
        if (schedule == AT_WAIT && !paused++)
            pthread_barrier_wait(&gate); /* stop must take the ring lock next */
    }
    return __real_pthread_cond_wait(cond, lock);
}

static const uint8_t sample[] = {0,0,0,1,0x67,0x42,0,0x1e,1, 0,0,1,0x68,1, 0,0,1,0x65,1};

static int connect_local(void)
{
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(g_rtsp_port)};
    assert(inet_pton(AF_INET, "127.0.0.1", &to.sin_addr) == 1);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0 && connect(fd, (struct sockaddr *)&to, sizeof(to)) == 0);
    struct timeval tv = {.tv_sec = 3};
    assert(!setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)));
    return fd;
}

static void request(int fd, const char *verb, const char *expected)
{
    char buf[4096];
    int n = snprintf(buf, sizeof(buf), "%s rtsp://untrusted.example/live RTSP/1.0\r\n"
                     "CSeq: 1\r\nTransport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n", verb);
    assert(send(fd, buf, n, MSG_NOSIGNAL) == n);
    size_t used = 0;
    do {
        ssize_t got = recv(fd, buf + used, sizeof(buf) - 1 - used, 0);
        assert(got > 0);
        used += got;
        buf[used] = 0;
    } while (!strstr(buf, "\r\n\r\n"));
    char *content = strstr(buf, "Content-Length:");
    if (content) {
        size_t length = strtoul(content + strlen("Content-Length:"), NULL, 10);
        size_t header = (size_t)(strstr(buf, "\r\n\r\n") - buf) + 4;
        assert(length < sizeof(buf) - header);
        if (used < header + length) {
            size_t left = header + length - used;
            assert(recv(fd, buf + used, left, MSG_WAITALL) == (ssize_t)left);
            buf[used + left] = 0;
        }
    }
    assert(strstr(buf, "200 OK") && strstr(buf, expected) && !strstr(buf, "untrusted"));
}

static void shutdown_cases(void)
{
    int before = rtsp_count_fds();
    assert(!pthread_barrier_init(&gate, NULL, 2));
    for (int i = 0; i < 1000; i++) {
        schedule = i % 2 == 0 ? BEFORE_LOCK : AT_WAIT;
        assert(!pkb_start(2) && !rtsp_start(0));
        if (schedule == AT_WAIT)
            pkb_push(sample, sizeof(sample), 1, 1, 0);
        int fd = connect_local();
        request(fd, "SETUP", "interleaved=0-1");
        request(fd, "PLAY", "url=rtsp://127.0.0.1:");
        pthread_barrier_wait(&gate);
        if (schedule == BEFORE_LOCK) {
            pkb_set_stop();
            g_rtsp_stopping = 1;
            pkb_set_stop();
            pthread_barrier_wait(&gate);
        }
        rtsp_stop();
        pkb_stop();
        close(fd);
        assert(!g_rtsp_accept_started && g_rtsp_lfd == -1);
        for (int j = 0; j < RTSP_CLI_MAX; j++) assert(!g_cli[j].used);
    }
    schedule = FREE;
    assert(!pthread_barrier_destroy(&gate));
    assert(rtsp_count_fds() == before);
    fprintf(stderr, "PASS 500 empty late-lock and 500 caught-up wait shutdowns, fd delta 0\n");
}

static void *writer(void *unused)
{
    (void)unused;
    uint8_t packet[sizeof(sample)];
    memcpy(packet, sample, sizeof(packet));
    unsigned i = 0;
    while (atomic_load(&running)) {
        packet[8] = packet[13] = (i & 1) ? 1 : 2;
        pkb_push(packet, sizeof(packet), i, 1, (uint64_t)i * 33333333);
        ++i;
    }
    return NULL;
}

static void snapshot_cases(void)
{
    pthread_t tid;
    uint8_t s[128], p[128];
    int sl, pl;
    assert(!setenv("RTSP_PUBLISH_IPV4", "192.0.2.9", 1));
    assert(!pkb_start(4) && !rtsp_start(0));
    pkb_push(sample, 9, 1, 0, 0); /* split SPS and PPS */
    rtsp_hub_get_ps(s, sizeof(s), p, sizeof(p), &sl, &pl);
    assert(!sl && !pl);
    pkb_push(sample + 9, 5, 1, 0, 0);
    rtsp_hub_get_ps(s, sizeof(s), p, sizeof(p), &sl, &pl);
    assert(sl == 5 && pl == 2 && s[4] == p[1]);
    int fd = connect_local();
    atomic_store(&running, 1);
    assert(!pthread_create(&tid, NULL, writer, NULL));
    for (int i = 0; i < 10000; i++) {
        rtsp_hub_get_ps(s, sizeof(s), p, sizeof(p), &sl, &pl);
        assert(sl == 5 && pl == 2 && s[4] == p[1]);
        if (i % 500 == 0) request(fd, "DESCRIBE", "Content-Base: rtsp://192.0.2.9:");
    }
    request(fd, "SETUP", "interleaved=0-1");
    request(fd, "PLAY", "url=rtsp://192.0.2.9:");
    atomic_store(&running, 0);
    pthread_join(tid, NULL);
    rtsp_stop();
    close(fd);
    pkb_stop();
    unsetenv("RTSP_PUBLISH_IPV4");
    fprintf(stderr, "PASS concurrent DESCRIBE, 10000 paired snapshots and controlled URLs\n");
}

static void bounds(void)
{
    const uint64_t wrap = UINT64_C(4294967296);
    assert(rtsp_ticks(33333333, 0) == 2999);
    assert(rtsp_ticks(33333334, 0) == 3000);
    assert(rtsp_ticks(66666667, 0) == 6000);
    for (uint64_t k = 1; k <= 2; k++) {
        uint64_t at = (wrap * k * 100000 + 8) / 9;
        assert(rtsp_ticks(at - 1, 0) == UINT32_MAX);
        assert(rtsp_ticks(at, 0) == 0);
        assert(rtsp_ticks(at + 100000000, 17) - rtsp_ticks(at, 17) == 9000);
    }
    assert(rtsp_ticks(UINT64_MAX, 0) == (uint32_t)((__uint128_t)UINT64_MAX * 90000 / 1000000000));
    assert(!pkb_start(4));
    rtsp_hub_set_ring_mb(1);
    uint8_t *data = calloc(1, 1 << 20);
    assert(data);
    pkb_push(data, 1 << 20, 1, 1, 1000000000);
    assert(g_pkb_bytes == (1 << 20));
    g_cli[0].used = 1;
    pkb_push(sample, (1 << 20) + 1, 2, 0, 0); /* must reject before reading */
    assert(!g_pkb_bytes && g_pkb_next_tag == g_pkb_oldest_tag && g_cli[0].need_key);
    memset(&g_cli[0], 0, sizeof(g_cli[0]));
    pkb_push(sample, sizeof(sample), 3, 1, 1000000000);
    assert(g_pkb[(g_pkb_next_tag - 1) % PKB_MAX].ts90 == 90000);
    free(data);
    pkb_stop();
    struct in_addr addr;
    assert(rtsp_ipv4("0.0.0.0", 0, &addr) < 0 && rtsp_ipv4("0.0.0.0", 1, &addr) == 0);
    assert(rtsp_ipv4("239.1.2.3", 0, &addr) < 0 && rtsp_ipv4("bad\r\n", 0, &addr) < 0);
    fprintf(stderr, "PASS two RTP wraps, exact byte limit, oversized rejection, IPv4 validation\n");
}

int main(void)
{
    assert(freopen("/dev/null", "w", stdout));
    assert(!setenv("RTSP_BIND_IPV4", "127.0.0.1", 1));
    unsetenv("RTSP_PUBLISH_IPV4");
    bounds();
    snapshot_cases();
    shutdown_cases();
    return 0;
}
