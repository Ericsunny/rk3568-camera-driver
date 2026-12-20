/* Real recorder ring -> queue -> file publication, unused SDK calls discarded. */
#define main recorder_main
#include "../../tools/evrec.c"
#undef main
#include <assert.h>

/* The writer must be able to finish asynchronously. Hold its first sync at
 * the rotation boundary until the new segment has accepted all its packets. */
static atomic_int delay_sync, in_sync, allow_sync;
int __real_fdatasync(int);
int __wrap_fdatasync(int fd)
{
    if (atomic_exchange(&delay_sync,0)) {
        in_sync=1;
        for (unsigned i=0;!allow_sync && i<3000;++i) usleep(1000);
        assert(allow_sync);
        usleep(500000);
        in_sync=0;
    }
    return __real_fdatasync(fd);
}

static void terminal(unsigned event,unsigned segment,int failed)
{
    struct segment_ack ack;
    for (int i=0;i<3000;++i) {
        if (!sw_collect(&g_writer,&ack)) { usleep(1000); continue; }
        assert(ack.event==event && ack.segment==segment);
        assert(ack.phase==(failed ? SW_FAILED : SW_SEALED));
        return;
    }
    assert(0);
}
static void opened(unsigned event)
{
    for (int i=0;i<3000;++i) {
        if (sw_opened(&g_writer,event,0)==1) return;
        usleep(1000);
    }
    assert(0);
}

static void event_frames(const char *sample)
{
    struct event_runtime run={0};
    FILE *f=sample ? fopen(sample,"rb") : NULL;
    long bytes=4;
    if (sample) {
        assert(f && !fseek(f,0,SEEK_END));
        bytes=ftell(f);
        assert(bytes>0 && bytes<1024*1024);
    }
    g_capture_epoch=1;
    g_ev_event_seq=3;
    g_max_event_sec=4;
    g_pre_seconds=3;
    g_post_seconds=2;
    g_max_events=1;
    uint64_t start=ep_now();
    uint64_t rotation_ns=0,appends_ns=0;
    run.preroll_unready_since=(double)start/1000000;
    for (unsigned i=0;i<=91;++i) {
        unsigned char *data=calloc(1,bytes);
        assert(data);
        if (f) {
            rewind(f);
            assert(fread(data,1,bytes,f)==(size_t)bytes && (h264_packet_flags(data,bytes)&8));
        }
        uint64_t at=i*UINT64_C(1000000000)/15;
        struct rec r={.data=data,.len=(int)bytes,.seq=i,.epoch=1,.driver_seq=i+10,.key=1,.media_ns=at};
        if (i==60) delay_sync=1;
        uint64_t t=ep_now();
        assert(!rec_copy(&r,r.data));
        assert(!push_recording_packet(r,15));
        g_trigger=i==0 || i==45 || i==60;
        assert(event_tick(&run,i,3,2,start+at)==(i==91 ? TICK_MAX : TICK_OK));
        assert(ev_active()==(i>=45 && i<91));
        if (i==60) {
            rotation_ns=ep_now()-t;
            assert(g_ev_event_id==4 && g_ev_segment==1 && !g_events);
            for (unsigned k=0;!in_sync && k<2000;++k) usleep(1000);
            assert(in_sync);
        }
        if (i>60) {
            assert(in_sync);
            appends_ns+=ep_now()-t;
        }
    }
    allow_sync=1;
    printf("PASS sync_delay_ms=500 rotate_us=%llu append_31_us=%llu queued_until_frame=91\n",
           (unsigned long long)(rotation_ns/1000),(unsigned long long)(appends_ns/1000));
    if (f) fclose(f);
    assert(g_policy.ended==1 && g_policy.merged==1 && g_policy.gap_rejections==1);
    discard_preroll();
    /* Serial detect must keep diagnosing even after 60s without usable
     * history. Exercise actual accepted results, including a negative. */
    g_detect=1;
    t0_ms=now_ms(CLOCK_MONOTONIC);
    run.pre_ready=0;
    run.preroll_unready_since=t0_ms-61000;
    for (unsigned i=0;i<6;++i) {
        struct ep_detection d={.hit=i!=2,.score=0.9f};
        npu_apply(&d);
        struct rec r={.data=calloc(1,4),.len=4,.seq=i,.epoch=1,.driver_seq=2*i,.key=1,
                      .media_ns=i*UINT64_C(75000000)};
        assert(!rec_copy(&r,r.data));
        assert(!push_recording_packet(r,15));
        assert(event_tick(&run,i,3,2,ep_now())==TICK_OK && !ev_active() && !g_trigger);
    }
    assert(g_policy.gap_rejections==2 && g_streak==3 && g_history.gaps==5);
    discard_preroll();
    puts("PASS 92 frames, 1 event, 2 segments, no deferred early request, serial gap refused after 60s");
}

int main(int argc, char **argv)
{
    static struct recorder_media state = {.capture.fd=-1};
    media_io = &state;
    assert((argc == 2 || argc == 3) && !volume_open(&g_volume, argv[1], 0));
    assert(disk_allow());
    int n = snprintf(g_out_base, sizeof g_out_base, "%s/event", argv[1]);
    assert(n > 0 && event_prefix_ok(g_out_base));
    for (unsigned i=0; i<3; ++i) {
        unsigned char *data = malloc(4);
        assert(data);
        memcpy(data, "DATA", 4);
        struct rec packet = {.data=data,.len=4,.seq=i,.epoch=1,.driver_seq=i,.key=i==0,
                             .media_ns=1000000000+i*33000000};
        assert(!rec_copy(&packet,packet.data));
        assert(!push_recording_packet(packet,30));
    }
    assert(!sw_start(&g_writer,g_volume.fd,SW_BYTES,SW_PACKETS));
    struct segment_spec spec={.event=1,.trigger=2,.trigger_ms=1066};
    assert(snprintf(spec.base,sizeof spec.base,"%s/event-01",argv[1])<(int)sizeof spec.base);
    assert(!sw_begin(&g_writer,&spec,&g_history,0,0,0));
    assert(!sw_seal(&g_writer,"trigger\"\\\t\n",0));
    terminal(1,0,0);
    assert(!sw_begin(&g_writer,&spec,&g_history,0,0,0));
    terminal(1,0,1);
    spec.segment=1;
    assert(snprintf(spec.base,sizeof spec.base,"%s/event-01-s1",argv[1])<(int)sizeof spec.base);
    assert(!sw_begin(&g_writer,&spec,&g_history,0,0,0) && !sw_seal(&g_writer,"segment",0));
    terminal(1,1,0);
    spec.event=2;
    spec.segment=0;
    assert(snprintf(spec.base,sizeof spec.base,"%s/event-02",argv[1])<(int)sizeof spec.base);
    assert(!sw_begin(&g_writer,&spec,&g_history,0,0,0));
    opened(2);
    FILE *race=volume_create(g_volume.fd,"event-02.json");
    assert(race && fputs("keep",race)>=0 && !fclose(race));
    assert(!sw_seal(&g_writer,"end",0));
    terminal(2,0,1);
    spec.event=3;
    assert(snprintf(spec.base,sizeof spec.base,"%s/event-03",argv[1])<(int)sizeof spec.base);
    assert(!sw_begin(&g_writer,&spec,&g_history,0,0,0));
    terminal(3,0,1);
    discard_preroll();
    event_frames(argc==3 ? argv[2] : NULL);
    assert(!sw_shutdown(&g_writer,3000));
    assert(!in_sync);
    terminal(4,0,0);
    terminal(4,1,0);
    assert(g_writer.sealed==4 && g_writer.failed==3);
    sw_destroy(&g_writer);
    assert(!volume_close(&g_volume));
    return 0;
}
