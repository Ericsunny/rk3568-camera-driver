/* Recorder, matcher, ring and real writer under a controlled frame clock. */
#define main recorder_main
#include "../../tools/evrec.c"
#undef main
#include <assert.h>
static _Thread_local uint64_t simulated_ns;
int __real_clock_gettime(clockid_t, struct timespec *);
int __wrap_clock_gettime(clockid_t clock, struct timespec *out) {
    if (!simulated_ns || clock!=CLOCK_MONOTONIC) return __real_clock_gettime(clock,out);
    out->tv_sec=simulated_ns/1000000000;
    out->tv_nsec=simulated_ns%1000000000;
    return 0;
}
static uint64_t stamp(unsigned i) { return UINT64_C(10000000000)+i*UINT64_C(33333000); }
int main(int argc,char **argv) {
    assert(argc==3);
    const int mode=atoi(argv[2]), batch=mode!=0;
    struct confirmation src={7,1,104,104,stamp(104),stamp(105)}, out_req;
    for (int invalid=0; invalid<3; ++invalid) {
        struct confirmation pending=src;
        assert(!consume_confirmation(&pending,invalid==0?8:7,invalid==1?2:1,
                stamp(invalid==2?111:106),MATCH_AGE_NS,&out_req));
        assert(!pending.accepted);
    }
    FILE *fp=fopen(argv[1],"rb");
    assert(fp && !fseek(fp,0,SEEK_END));
    const long len=ftell(fp);
    assert(len>0 && len<1024*1024);
    static struct recorder_media state={.capture.fd=-1};
    media_io=&state;
    g_capture_epoch=7;
    g_side_dev="fixture"; g_detect=1; g_side_poll=1;
    g_pre_seconds=3; g_post_seconds=2; g_max_event_sec=30;
    g_ts_flags=1;
    t0_ms=10000;
    simulated_ns=stamp(0);
    char out[]="build/host-next/trigger-case-XXXXXX";
    assert(mkdtemp(out));
    assert(!volume_open(&g_volume,out,0) && disk_allow());
    assert(snprintf(g_out_base,sizeof g_out_base,"%s/event",out)>0);
    int sv[2];
    assert(!socketpair(AF_UNIX,SOCK_SEQPACKET|SOCK_NONBLOCK,0,sv));
    pid_t worker=fork();
    assert(worker>=0);
    if (!worker) { alarm(8); for (;;) pause(); }
    assert(!sw_start(&g_writer,g_volume.fd,SW_BYTES,SW_PACKETS));
    side=(struct side_session){.fd=sv[0],.generation=1,.mode=SIDE_HALF,.pid=worker};
    side_cfg=(struct side_config){.joint=1,.accept=side_apply,.reset=dp_reset_streak};
    struct event_runtime run={0};
    match_begin(&side.match,1,stamp(0));
    unsigned next=100;
    for (unsigned i=0;i<=108;i++) {
        struct rec p={.data=malloc(len),.len=(int)len,.key=1,.seq=i,.epoch=7,
                      .driver_seq=i,.media_ns=stamp(i)-stamp(0)};
        rewind(fp);
        assert(p.data && fread(p.data,1,len,fp)==(size_t)len);
        match_main(&side.match,(struct main_sample){7,i,i,stamp(i)});
        /* Frame 104 result becomes ready 3.334 ms after frame 106 starts.
         * If the encoder is busy until +56 ms, 106's result is ready too.
         * The sequence, timestamps and scores are identical in both runs. */
        simulated_ns=stamp(i)+UINT64_C(23000000);
        if (batch && i==106) simulated_ns=stamp(i)+UINT64_C(56000000);
        if (batch && i==107) simulated_ns=stamp(i)+UINT64_C(40000000);
        assert(!rec_copy(&p,p.data));
        assert(!push_recording_packet(p,30));
        while (next<=106) {
            const uint64_t ready=stamp(next)+(next==104?70000000:55000000);
            if (ready>simulated_ns) break;
            struct side_packet m={.generation=1,.driver_seq=next,.driver_ns=stamp(next),
                .ready_ns=ready,.serial=1+(next-100)/2,.skipped=next>100,
                .detection={.hit=next!=106,.score=next!=106?.91f:0}};
            if (next==106) {
                if (mode==5) ++m.generation;
                if (mode==6) --m.driver_ns;
                if (mode==7) ++m.breaks;
                if (mode==8) m.detection.hit=1;
            }
            assert(send(sv[1],&m,sizeof m,0)==sizeof m);
            next+=2;
        }
        if (mode==2 && (i==104 || i==105)) continue;
        if (mode==3 && i==106) g_policy.cooldown_until_ns=simulated_ns+1000000;
        if (mode==4 && i==106) monitor.latest.admission=ADMISSION_BACKLOG;
        side_tick();
        g_side_available=side.online;
        assert(event_tick(&run,i,mode==9 && i==106 ? 4 : 3,2,simulated_ns)==TICK_OK);
        monitor.latest.admission=0;
        assert(!g_confirmed.accepted);
    }
    assert(side.match.totals[MATCH_ACCEPT]==((mode==5||mode==6)?3:4));
    assert(side.match.positive_total==(mode==8?4:3));
    if (mode==5) assert(side.match.totals[MATCH_GENERATION]==1);
    if (mode==6) assert(side.match.totals[MATCH_TIMESTAMP]==1);
    if (mode==9) assert(monitor.latest.open_reject[BLOCK_PREROLL]==1);
    assert(run.pre_ready && !g_history.gaps);
    assert(!side_stop());
    close(sv[1]);
    fclose(fp);
    simulated_ns=0;
    if (ev_active()) assert(!sw_seal(&g_writer,"sigterm",g_ev_coalesced));
    assert(!sw_shutdown(&g_writer,5000));
    printf("case=%d opened=%llu sealed=%llu failed=%llu\n",mode,
        (unsigned long long)g_writer.opened,(unsigned long long)g_writer.sealed,
        (unsigned long long)g_writer.failed);
    int open=mode<3 || mode==8;
    int ok=g_writer.sealed==open && g_writer.opened==g_writer.sealed && !g_writer.failed;
    if (open) assert(g_event_trigger_source.driver_seq==104 && !g_policy.merged);
    if (mode==3) assert(g_policy.suppressed==1 && monitor.latest.open_reject[BLOCK_COOLDOWN]==1);
    if (mode==4) assert(monitor.latest.open_reject[BLOCK_BACKLOG]==1);
    struct ep_detection hit={.hit=1};
    struct main_sample sample={7,104,104,stamp(104)};
    g_streak=2;
    side_apply(&hit,&sample,stamp(105));
    assert(g_confirmed.accepted);
    dp_reset_streak();
    assert(!g_confirmed.accepted);
    sw_destroy(&g_writer);
    discard_preroll();
    assert(!volume_close(&g_volume));
    return ok?0:1;
}
