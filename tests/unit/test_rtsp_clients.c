/* Real TCP, one deliberately stalled reader and one FFmpeg decoder.
 * Keep the caller's Annex B frame alive and check it remains untouched. */
#include "../../tools/rtsp_hub.c"
#include <assert.h>
#include <spawn.h>
#include <sys/wait.h>

/* The fast client uses channel 0. Only its sender writes these counters.
 * Main reads them after joining all clients. */
static unsigned markers, wraps;
static uint32_t last_tick;
ssize_t __real_send(int, const void *, size_t, int);
ssize_t __wrap_send(int fd, const void *data, size_t size, int flags)
{
    const uint8_t *p = data;
    ssize_t sent = __real_send(fd, data, size, flags);
    if (sent >= 16 && p[0] == '$' && p[1] == 0 && p[4] == 0x80 && p[5] == 0xe0) {
        uint32_t tick;
        memcpy(&tick, p + 8, sizeof(tick));
        tick = ntohl(tick);
        if (markers) {
            assert((uint32_t)(tick - last_tick) == 3000);
            if (tick < last_tick) ++wraps;
        }
        if (tick < 6000 || tick >= UINT32_MAX - 6000)
            fprintf(stderr, "marker=%u tick=%u\n", markers, tick);
        last_tick = tick;
        ++markers;
    }
    return sent;
}

static void control(int fd, const char *request)
{
    char response[1024] = {0};
    assert(send(fd, request, strlen(request), MSG_NOSIGNAL) == (ssize_t)strlen(request));
    for (size_t i = 0; i + 1 < sizeof(response); ++i) {
        assert(recv(fd, &response[i], 1, 0) == 1);
        if (strstr(response, "\r\n\r\n")) {
            assert(strstr(response, "200 OK"));
            return;
        }
    }
    abort();
}

int main(int argc, char **argv)
{
    assert(argc == 3 || argc == 4);
    int gst = argc == 4 && !strcmp(argv[3], "--gst-max");
    int debug = argc == 4 && !strcmp(argv[3], "--debug-max");
    assert(argc == 3 || gst || debug || !strcmp(argv[3], "--hit-uint32-max"));
    FILE *in = fopen(argv[1], "rb");
    assert(in && !fseek(in, 0, SEEK_END));
    long n = ftell(in);
    assert(n >= 16384 && n <= 1048576);
    rewind(in);
    uint8_t *frame = malloc(n), *original = malloc(n);
    assert(frame && original && fread(frame, 1, n, in) == (size_t)n);
    fclose(in);
    memcpy(original, frame, n);
    assert(!setenv("RTSP_BIND_IPV4", "127.0.0.1", 1));
    unsetenv("RTSP_PUBLISH_IPV4");
    rtsp_hub_set_deadline(1);
    rtsp_hub_set_max_clients(2);
    rtsp_hub_set_ring_mb(2);
    rtsp_hub_set_ts_offset(UINT32_MAX - (argc == 4 ? 120000 : 120001));
    assert(!pkb_start(30) && !rtsp_start(0));
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0), small = 4096;
    struct sockaddr_in peer = {.sin_family = AF_INET, .sin_port = htons(g_rtsp_port),
                              .sin_addr = {.s_addr = htonl(INADDR_LOOPBACK)}};
    assert(fd >= 0 && !setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &small, sizeof(small)));
    assert(!connect(fd, (struct sockaddr *)&peer, sizeof(peer)));
    control(fd, "SETUP /live/trackID=0 RTSP/1.0\r\nCSeq: 1\r\n"
                "Transport: RTP/AVP/TCP;unicast;interleaved=2-3\r\n\r\n");
    control(fd, "PLAY /live RTSP/1.0\r\nCSeq: 2\r\n\r\n");
    /* No more reads on fd. FFmpeg independently negotiates the second slot. */
    char url[128];
    snprintf(url, sizeof(url), "rtsp://127.0.0.1:%d/live", g_rtsp_port);
    char *cmd[] = {"ffmpeg","-nostdin","-v",debug?"info":"error","-xerror","-y","-rtsp_transport","tcp",
                   "-analyzeduration","0","-probesize","32768","-threads","1","-i",url,
                   "-frames:v","90","-filter_threads","1","-vf","scale=16:16","-vsync","0",
                   "-enc_time_base","1:90000","-f","framemd5",debug?"-debug_ts":argv[2],
                   debug?argv[2]:NULL,NULL};
    char location[160], output[4096];
    snprintf(location, sizeof location, "location=%s", url);
    assert(snprintf(output, sizeof output, "location=%s", argv[2]) < (int)sizeof output);
    char *gst_cmd[] = {"gst-launch-1.0","-e","-v","rtspsrc",location,"protocols=tcp",
                       "buffer-mode=none","latency=100","!","rtph264depay","!",
                       "video/x-h264,stream-format=byte-stream,alignment=au","!",
                       "identity","silent=false","!","filesink",output,NULL};
    char **receiver = gst ? gst_cmd : cmd;
    pid_t decoder;
    FILE *trace = NULL;
    posix_spawn_file_actions_t actions;
    assert(!posix_spawn_file_actions_init(&actions));
    if (gst) {
        trace = tmpfile();
        assert(trace && !setenv("LC_ALL","C",1));
        assert(!posix_spawn_file_actions_adddup2(&actions, fileno(trace), STDOUT_FILENO));
    }
    assert(!posix_spawnp(&decoder, receiver[0], &actions, NULL, receiver, environ));
    assert(!posix_spawn_file_actions_destroy(&actions));
    int status = 0, joined = 0, peak = 0;
    unsigned long max_bytes = 0;
    for (int i = 0; i < 240; ++i) {
        /* First representable ns at or after the exact 3000-tick boundary.
         * Rounding to nearest ns instead produces 2999/3000/3001 deltas. */
        pkb_push(frame, (int)n, i, 1, ((uint64_t)i * 1000000000 + 29) / 30);
        pthread_mutex_lock(&g_rtsp_lock);
        int clients = count_playing_locked();
        pthread_mutex_unlock(&g_rtsp_lock);
        if (clients > peak) peak = clients;
        if (g_pkb_bytes > max_bytes) max_bytes = g_pkb_bytes;
        assert(g_pkb_bytes <= 2u * 1024 * 1024 && !memcmp(original, frame, n));
        if (waitpid(decoder, &status, WNOHANG) == decoder) { joined = 1; break; }
        if (gst && i == 110) assert(!kill(decoder, SIGINT)); /* -e drains and sends EOS */
        usleep(33333);
    }
    if (!joined) {
        kill(decoder, SIGKILL);
        waitpid(decoder, &status, 0);
    }
    rtsp_stop();
    pkb_stop();
    close(fd);
    free(frame);
    free(original);
    assert(joined && WIFEXITED(status) && peak == 2);
    fprintf(stderr, "wire markers=%u wraps=%u step=3000\n", markers, wraps);
    assert(markers >= 90 && wraps == 1);
    if (gst) {
        /* gst-launch 1.16 returns 2 on a requested interrupt, even for a
         * successful EOS. Require EOS and every depayloaded timestamp too. */
        int eos = 0, count = 0;
        long long prior = 0;
        char row[4096];
        rewind(trace);
        while (fgets(row, sizeof row, trace)) {
            if (strstr(row, "Got EOS from element")) eos = 1;
            if (!strstr(row, " = chain ")) continue;
            char *at = strstr(row, "pts: ");
            int sec, ns;
            assert(at && sscanf(at, "pts: 0:00:%d.%d,", &sec, &ns) == 2);
            long long now = sec * 1000000000LL + ns;
            if (count) assert(now-prior==33333333 || now-prior==33333334);
            printf("au=%d pts_ns=%lld\n",count++,now);
            prior = now;
        }
        fclose(trace);
        assert(eos && count >= 90 && (!WEXITSTATUS(status) || WEXITSTATUS(status)==2));
        printf("PASS gst exit=%d eos=%d access_units=%d\n",WEXITSTATUS(status),eos,count);
        return 0;
    }
    assert(!WEXITSTATUS(status));
    FILE *decoded = fopen(argv[2], "r");
    char line[512];
    int rows = 0, bad_steps = 0;
    long long previous = 0, pts;
    assert(decoded);
    while (fgets(line, sizeof(line), decoded)) {
        if (line[0] == '#') continue;
        assert(sscanf(line, "%*d,%*d,%lld,", &pts) == 1);
        if (rows >= 2 && pts - previous != 3000) {
            fprintf(stderr, "decoded index=%d previous=%lld pts=%lld\n", rows, previous, pts);
            ++bad_steps;
        }
        previous = pts;
        rows++;
    }
    fclose(decoded);
    assert(rows == 90);
    if (bad_steps) return 1;
    printf("PASS clients=%d decoded=%d frame_bytes=%ld peak_bytes=%lu ticks=3000\n",
           peak, rows, n, max_bytes);
    return 0;
}
