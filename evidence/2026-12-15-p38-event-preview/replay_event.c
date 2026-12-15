/* N5 acceptance fixture only. Reuse the published policy, ring and writer.
 * No camera or NPU. Supports a private supervisor. Detection records and encoded
 * bytes are real. The per-frame tick and missing driver IDs are modelled. */
#define _GNU_SOURCE
#include "src/event/policy.h"
#include "src/detect/result_match.h"
#include "src/storage/segment_writer.h"
#include "src/health/channel.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s, errno=%d\n", \
    __LINE__, #x, errno); exit(1); } } while (0)
static struct preroll ring;
static struct segment_writer writer;
static const uint64_t origin = UINT64_C(3342896126000);
struct result { unsigned gen, drv, hit, epoch, seq; uint64_t stamp, applied; };
static struct result samples[91];

static uint64_t mono(void)
{
    struct timespec t;
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &t));
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

int main(int argc, char **argv)
{
    struct progress_channel channel = {0};
    CHECK(!channel_open(&channel));
    CHECK(argc == 5 || ((argc == 7 || argc == 9) &&
          !strcmp(argv[5],"--disk-min-mb") && !strcmp(argv[6],"128")));
    setvbuf(stdout, NULL, _IOLBF, 0);
    umask(0077);
    FILE *video = fopen(argv[1], "rb"), *index = fopen(argv[2], "r");
    FILE *trace = fopen(argv[3], "r");
    CHECK(video && index && trace);
    char line[512];
    unsigned n = 0;
    while (fgets(line, sizeof line, trace)) {
        if (strncmp(line, "N5,", 3)) continue;
        CHECK(n < 91);
        struct result *r = &samples[n];
        CHECK(sscanf(line, "N5,%*u,%u,%u,%" SCNu64 ",%u,%*u,%" SCNu64 ",%u,%u,",
                     &r->gen, &r->drv, &r->stamp, &r->hit, &r->applied, &r->epoch, &r->seq) == 7);
        CHECK(r->epoch == 1 && r->gen == 1 && r->seq == 10109 + n*2 &&
              r->drv == r->seq + 2 && r->hit <= 1 && r->applied >= r->stamp &&
              r->applied - r->stamp <= MATCH_AGE_NS);
        ++n;
    }
    CHECK(n == 91 && feof(trace) && fgets(line, sizeof line, index));
    if (!channel.active) CHECK(!mkdir(argv[4], 0700));
    int dir = open(argv[4], O_RDONLY|O_CLOEXEC|O_DIRECTORY|O_NOFOLLOW);
    struct statvfs fs;
    CHECK(dir >= 0 && !fstatvfs(dir, &fs));
    CHECK(fs.f_bavail * fs.f_frsize > 128u*1024*1024);
    CHECK(!sw_start(&writer, dir, SW_BYTES, SW_PACKETS));
    struct progress_sample *stat = &channel.latest;
    stat->epoch=stat->generation=1;
    stat->free_mb=(long)(fs.f_bavail * fs.f_frsize / 1048576);
    channel_publish(&channel,mono(),STARTING);
    struct event_policy policy = {0};
    unsigned count = 0, j = 0, matches = 0;
    int streak = 0;
    uint64_t start = mono(), first = 0, last_hit = 0;
    while (fgets(line, sizeof line, index)) {
        struct rec p = {.epoch = 1};
        double ms, cap;
        CHECK(sscanf(line, "%u,%u,%lf,%lf,%d,%d", &p.seq,&p.pkt,&ms,&cap,&p.len,&p.key) == 6);
        CHECK(count < 226 && p.seq == 10065 + count && !p.pkt && p.len > 0 &&
              p.len < 1048576 && ms == cap && ms > 335000 && ms < 344000);
        p.media_ns = (uint64_t)(ms * 1000 + .5) * 1000;
        p.driver_seq = p.seq + 2;
        if (!count) first = p.media_ns;
        uint64_t until = start + p.media_ns - first;
        struct timespec when = {until / 1000000000, until % 1000000000};
        int rc;
        do { rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &when, NULL); } while (rc == EINTR);
        CHECK(!rc);
        p.data = malloc(p.len);
        CHECK(p.data && fread(p.data, 1, p.len, video) == (size_t)p.len);
        CHECK(!preroll_push(&ring, p, SW_BYTES, 30));
        struct rec *tail = preroll_at(&ring, ring.count-1);
        CHECK(tail && !ring.gaps);
        channel_control(&channel);
        CHECK(!stat->admission);
        if (policy.phase == EVENT_RECORDING) CHECK(!sw_append(&writer, 7, 0, tail));
        /* Keep replay time independent of scheduler jitter and file I/O. */
        uint64_t now = origin + p.media_ns + 21000000;
        struct confirmation pending = {0}, confirmed = {0};
        while (j < n && samples[j].applied <= now) {
            struct result s = samples[j++];
            const struct rec *src = preroll_at(&ring, (int)s.seq - 10065);
            CHECK(src && origin + src->media_ns == s.stamp && src->driver_seq == s.drv);
            ++matches;
            stat->positive+=s.hit;
            streak = event_streak(streak, s.hit);
            if (s.hit) last_hit = s.applied;
            if (streak >= 3) pending = (struct confirmation){
                s.epoch, s.gen, s.seq, s.drv, s.stamp, s.applied, streak == 3};
        }
        int request = consume_confirmation(&pending,1,1,now,MATCH_AGE_NS,&confirmed);
        int from = preroll_start(&ring, 3, NULL);
        struct event_decision d = event_step(&policy, (struct event_input){
            .now_ns=now, .hit_ns=last_hit, .post_ns=2000000000, .writable=1,
            .ready=from>=0, .request=request, .new_episode=confirmed.episode});
        if (d.action == EVENT_OPEN) {
            CHECK(p.seq == 10160 && confirmed.seq == 10159 && from == 0);
            struct segment_spec spec = {.base="event-N5-07", .event=7,
                .trigger=p.seq, .trigger_ms=tail->ts_ms, .source_seq=confirmed.seq,
                .source_epoch=confirmed.epoch, .generation=confirmed.generation,
                .applied_ns=confirmed.accepted, .driver_clock=1, .pre=3, .post=2,
                .free_mb=(long)(fs.f_bavail * fs.f_frsize / 1048576)};
            CHECK(!sw_begin(&writer, &spec, &ring, from, 0, 0));
            stat->event=7;
            stat->admitted++;
            stat->trigger_seq=confirmed.seq;
            event_opened(&policy, now);
            printf("open source=%u trigger=%u pre_seq=%u monotonic=%" PRIu64 "\n",
                   confirmed.seq,p.seq,preroll_at(&ring,from)->seq,mono());
        } else if (d.action == EVENT_END) {
            printf("end seq=%u reason=%s model_post_ns=%" PRIu64 "\n",p.seq,d.reason,now-last_hit);
            CHECK(p.seq == 10290 && !strcmp(d.reason,"target_left"));
            CHECK(!sw_seal(&writer,d.reason,policy.merged));
            event_ended(&policy,d.reason,now,2,0);
        } else CHECK(d.action == EVENT_NONE || d.action == EVENT_MERGE);
        ++count;
        /* Replay progress, not sensor timing. Do not invent live NPU ages. */
        stat->completed=count;
        stat->driver_seq=tail->driver_seq;
        stat->received=stat->accepted=matches;
        stat->preroll_ready=from>=0;
        stat->streak=streak;
        CHECK(!pthread_mutex_lock(&writer.lock));
        stat->queue_bytes=writer.bytes;
        stat->queue_peak=writer.peak_bytes;
        stat->busy=writer.count!=0;
        stat->writer_progress=writer.progress;
        stat->opened=writer.opened;
        CHECK(!pthread_mutex_unlock(&writer.lock));
        stat->dq_ns=stat->complete_ns=mono();
        channel_publish(&channel,mono(),CAPTURING);
    }
    struct segment_ack ack = {0};
    for (int i=0; i<3000 && !sw_collect(&writer,&ack); ++i) usleep(1000);
    printf("ack opened=%d phase=%d error=%d frames=%u results=%u time=%" PRIu64 "\n",
           ack.opened,ack.phase,ack.error,count,matches,mono());
    CHECK(ack.opened && ack.phase==SW_SEALED && !ack.error && ack.event==7 && !ack.segment);
    CHECK(!sw_shutdown(&writer,3000) && writer.sealed==1 && !writer.failed && !writer.refused);
    stat->queue_bytes=stat->busy=0;
    stat->opened=writer.opened;
    stat->sealed=writer.sealed;
    stat->writer_progress=writer.progress;
    stat->seal_ns=writer.seal_ns;
    printf("sealed=1 failed=0 refused=0 peak_bytes=%zu peak_packets=%zu\n",writer.peak_bytes,writer.peak_count);
    sw_destroy(&writer);
    CHECK(feof(index) && fgetc(video)==EOF && feof(video) && count==226);
    CHECK(policy.phase==EVENT_COOLDOWN && policy.ended==1);
    /* A late result can belong to this clip without having been available
     * at the last decision. Validate its origin, never apply it retroactively. */
    CHECK(matches==90 && j+1==n);
    const struct result *late = &samples[j];
    const struct rec *src = preroll_at(&ring, (int)late->seq-10065);
    uint64_t end = origin + preroll_at(&ring,ring.count-1)->media_ns + 21000000;
    CHECK(src && src->driver_seq==late->drv && origin+src->media_ns==late->stamp);
    CHECK(late->applied>end && !late->hit);
    printf("outside_window seq=%u negative=1 late_ns=%" PRIu64 "\n",late->seq,late->applied-end);
    /* Optional post-event media from the same archive. No new detections.
     * OSD timestamps have only ms precision. Never append these to the clip. */
    if (argc==9) {
        FILE *more=fopen(argv[7],"rb"), *clock=fopen(argv[8],"r");
        CHECK(more && clock);
        channel.next_ns=0;
        stat->event=0;
        for (unsigned i=0; i<200; ++i) {
            struct rec p={.epoch=1};
            unsigned ms;
            CHECK(fgets(line,sizeof line,clock));
            CHECK(sscanf(line,"%u,%u,%d,%d",&p.seq,&ms,&p.len,&p.key)==4);
            CHECK(p.seq==10291+i && ms>=343300 && ms<350000 && p.len>0 && p.len<1048576);
            p.media_ns=(uint64_t)ms*1000000;
            p.driver_seq=p.seq+2;
            uint64_t until=start+p.media_ns-first;
            struct timespec when={until/1000000000,until%1000000000};
            int rc;
            do {rc=clock_nanosleep(CLOCK_MONOTONIC,TIMER_ABSTIME,&when,NULL);} while (rc==EINTR);
            CHECK(!rc);
            p.data=malloc(p.len);
            CHECK(p.data && fread(p.data,1,p.len,more)==(size_t)p.len);
            CHECK(!preroll_push(&ring,p,SW_BYTES,30) && !ring.gaps);
            channel_control(&channel);
            int ready=preroll_start(&ring,3,NULL)>=0;
            struct event_decision step=event_step(&policy,(struct event_input){
                .now_ns=origin+p.media_ns+21000000, .ready=ready, .writable=1, .unavailable=1});
            CHECK(ready && step.action==EVENT_NONE);
            stat->completed=++count;
            stat->driver_seq=p.driver_seq;
            stat->dq_ns=stat->complete_ns=mono();
            channel_publish(&channel,mono(),CAPTURING);
        }
        CHECK(fgetc(more)==EOF && feof(more) && fgetc(clock)==EOF && feof(clock));
        CHECK(policy.phase==EVENT_IDLE && policy.ended==1 && count==426);
        fclose(more); fclose(clock);
        printf("post_event_frames=200 final_policy=idle sealed=1\n");
    }
    channel_publish(&channel,mono(),DRAINING);
    preroll_clear(&ring);
    fclose(video); fclose(trace); fclose(index); close(dir);
    return 0;
}
