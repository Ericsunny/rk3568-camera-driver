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
#ifdef REPLAY_TS
#include <libavformat/avformat.h>
// Wrap unchanged Annex B access units with explicit monotonic delivery PTS.
static AVFormatContext *mux;
static int start_mux(void) {
    check(avformat_alloc_output_context2(&mux, NULL, "mpegts", "pipe:1") == 0 && mux);
    AVStream *st = avformat_new_stream(mux, NULL);
    check(st);
    st->time_base = (AVRational){1, 90000};
    st->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    st->codecpar->codec_id = AV_CODEC_ID_H264;
    st->codecpar->width = 1920;
    st->codecpar->height = 1080;
    mux->max_delay = 0;
    check(avio_open(&mux->pb, "pipe:1", AVIO_FLAG_WRITE) >= 0);
    check(avformat_write_header(mux, NULL) >= 0 && st->time_base.num == 1 &&
          st->time_base.den == 90000);
    return 0;
}
static int forward(unsigned char *p, int n, int key, long time_us) {
    static int64_t last = -1;
    AVPacket pkt;
    av_init_packet(&pkt);
    pkt.data = p;
    pkt.size = n;
    pkt.stream_index = 0;
    pkt.pts = pkt.dts = av_rescale(time_us, 90000, 1000000);
    check(pkt.dts > last);
    last = pkt.dts;
    if (key)
        pkt.flags |= AV_PKT_FLAG_KEY;
    check(av_write_frame(mux, &pkt) >= 0);
    avio_flush(mux->pb);
    check(!mux->pb->error);
    return 0;
}
#endif
int main(int argc, char **argv) {
    check(argc == 4 && (!strcmp(argv[1], "split") || !strcmp(argv[1], "pace")));
    int split = !strcmp(argv[1], "split");
#ifdef REPLAY_TS
    check(!split && !start_mux());
    FILE *clock_log = fopen("clock.csv", "wx");
    check(clock_log);
#endif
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
#ifdef REPLAY_TS
            struct timespec realtime;
            check(!r && !clock_gettime(CLOCK_REALTIME, &realtime));
            long mono = now(), wall = realtime.tv_sec * 1000000L + realtime.tv_nsec / 1000;
            check(!forward(buf, bytes, key, t));
            fprintf(clock_log, "%d,%ld,%ld,%ld\n", count, mono, wall, wall - mono);
#else
            check(!r && fwrite(buf, bytes, 1, stdout) == 1 && !fflush(stdout));
#endif
            fprintf(stderr, "%d,%ld,%ld,%ld\n", count, source, deadline, now());
        }
        count++;
    }
    if (out)
        check(!fclose(out));
#ifdef REPLAY_TS
    check(av_write_trailer(mux) >= 0 && !avio_closep(&mux->pb));
    avformat_free_context(mux);
    check(!fclose(clock_log));
#endif
    check(count && feof(csv) && fgetc(in) == EOF && feof(in));
    return 0;
}
