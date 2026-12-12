#define _GNU_SOURCE
#include "../../src/detect/selfpath.h"
#include "../../src/event/policy.h"
#include <assert.h>
#include <poll.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define MS UINT64_C(1000000)
static uint64_t now=UINT64_C(11000000000);
static struct side_session side={.fd=-1};
static unsigned frames,streak,events,valid,negative;
static struct event_policy policy;

int __wrap_clock_gettime(clockid_t id, struct timespec *t)
{
    assert(id==CLOCK_MONOTONIC);
    t->tv_sec=now/1000000000;
    t->tv_nsec=now%1000000000;
    return 0;
}

static void reset(void) { streak=0; }
static void accept_result(const struct ep_detection *d,const struct main_sample *s,uint64_t at)
{
    assert(s->epoch==7 && at==now);
    ++valid;
    if (!d->hit) ++negative;
    streak=event_streak(streak,d->hit);
    struct event_decision e=event_step(&policy,(struct event_input){
        .now_ns=at,.hit_ns=d->hit ? at : 0,.request=streak>=3,.ready=1,.writable=1});
    if (e.action==EVENT_OPEN) { event_opened(&policy,at); ++events; }
}
static const struct side_config cfg={"/dev/zero","fake-model",0.45f,0.25f,1,1,accept_result,reset};

/* The same executable is re-entered on fd 3 through production posix_spawn.
 * Echo controlled results only. No camera or SDK involved. */
static int echo_worker(void)
{
    for (;;) {
        struct pollfd p={.fd=3,.events=POLLIN};
        if (poll(&p,1,5000)!=1) return 2;
        struct side_packet m;
        ssize_t n=recv(3,&m,sizeof(m),0);
        if (!n) return 0;
        if (n!=sizeof(m)) return 3;
        if (!m.generation) return 19;
        if (send(3,&m,sizeof(m),MSG_NOSIGNAL)!=sizeof(m)) return 4;
    }
}

static void tick(void) { selfpath_tick(&side,&cfg); }
static void sample(unsigned driver, uint64_t stamp)
{
    match_main(&side.match,(struct main_sample){7,++frames,driver,stamp});
}
static uint64_t serial, skips, breaks;
static void deliver(unsigned gen,unsigned driver,uint64_t stamp,int hit)
{
    struct side_packet m={.generation=gen,.driver_seq=driver,.driver_ns=stamp,
                          .ready_ns=now,.detection={.hit=hit},.serial=++serial,.skipped=skips,.breaks=breaks};
    assert(!side.pending && send(side.fd,&m,sizeof(m),MSG_NOSIGNAL)==sizeof(m));
    struct pollfd p={.fd=side.fd,.events=POLLIN};
    assert(poll(&p,1,2500)==1);
    tick();
}
static void check_policy(enum side_mode mode)
{
    side=(struct side_session){.fd=-1,.mode=mode};
    policy=(struct event_policy){0};
    serial=skips=breaks=events=streak=0;
    tick();
    assert(side.pid>0);
    unsigned seq=UINT32_MAX-1;
    for (unsigned i=0;i<3;++i) {
        skips=i && (mode==SIDE_HALF || i==1);
        seq+=1+(unsigned)skips;
        now+=33*MS*(1+skips);
        sample(seq,now); deliver(1,seq,now,1);
        assert(streak==i+1);
    }
    assert(events==1);
    /* No IPC record for an inference, then a hardware gap. Neither is
     * an intentional sampling decision. */
    skips=1; ++serial; seq+=2; now+=66*MS;
    sample(seq,now); deliver(1,seq,now,1); assert(streak==1);
    ++breaks; seq+=2; now+=66*MS;
    sample(seq,now); deliver(1,seq,now,1); assert(streak==1);
    seq+=2; now+=101*MS;
    sample(seq,now); deliver(1,seq,now,1); assert(streak==1);
    seq+=2; now+=66*MS;
    sample(seq,now); deliver(1,seq,now,0); assert(!streak);
    seq+=2; now+=66*MS;
    sample(seq,now); deliver(1,seq,now,1); assert(streak==1);
    deliver(1,seq,now-201*MS,1); assert(!streak);
    seq+=2; now+=66*MS;
    sample(seq,now); deliver(1,seq,now,1); assert(streak==1);
    skips=0; seq+=2; now+=66*MS;
    sample(seq,now); deliver(1,seq,now,1); assert(streak==1);
    deliver(2,seq,now,1); assert(!streak);
    assert(!selfpath_stop(&side,&cfg) && !side.pid);
    printf("PASS %s sampled 3 hits, wrap, loss, break, age, generation, negative and unaccounted skip\n",side_name(mode));
}
static void reap(void)
{
    for (int i=0;i<100 && side.pid;++i) { tick(); usleep(1000); }
    assert(!side.pid && side.fd==-1 && !side.online && !side.pending && !streak);
}

int main(int argc,char **argv)
{
    if (argc==10 && !strcmp(argv[1],"--selfpath-worker")) return echo_worker();
    char dir[]="/tmp/side-metrics-XXXXXX", path[128];
    assert(mkdtemp(dir));
    snprintf(path,sizeof path,"%s/main",dir);
    assert(!selfpath_log(&side,path));
    struct side_session duplicate={0};
    assert(selfpath_log(&duplicate,path) && !duplicate.log);
    side.log_rows=SIDE_ROWS;
    tick();
    assert(side.pid>0 && side.generation==1);
    sample(10,now);
    deliver(1,10,now,0);
    assert(valid==1 && negative==1 && side.online && side.health==DETECT_OK);
    assert(side.match.accepted_ready_ns==now && side.match.accepted_source_ns==now);
    assert(side.log && side.log_files==2 && side.log_rows==1);
    side.log_rows=SIDE_ROWS;
    deliver(1,10,now,1);
    assert(side.log && side.log_files==3 && side.log_rows==1);
    side.log_rows=SIDE_ROWS;
    deliver(1,9,now-1,1);
    assert(!side.log && side.log_files==3);
    const char *files[]={"main.side.csv","main.side.1.csv","main.side.2.csv"};
    for (unsigned i=0;i<SIDE_FILES;++i) {
        snprintf(path,sizeof path,"%s/%s",dir,files[i]);
        assert(!unlink(path));
    }
    assert(!rmdir(dir));
    puts("PASS side CSV exclusive rotation, 3 x 4096 row limit");
    assert(side.match.totals[MATCH_ORDER]==2 && !streak);
    now+=33*MS;
    deliver(1,11,now,1);
    assert(side.pending && valid==1);
    tick();
    assert(side.pending && side.match.received_total==4);
    assert(side.match.accepted_ready_ns==now-33*MS);
    sample(11,now);
    now+=2*MS;
    tick();
    assert(!side.pending && streak==1 && valid==2);
    assert(side.match.accepted_source_ns==now-2*MS && side.match.accepted_ready_ns==now-2*MS &&
           side.match.accepted_ns==now);
    now+=33*MS;
    deliver(1,12,now,1);
    assert(side.pending);
    now+=201*MS;
    tick();
    assert(!side.pending && !side.online && !streak && side.match.totals[MATCH_AGE]==1);
    assert(side.match.accepted_ready_ns==now-(2+33+201)*MS);
    puts("PASS result timestamps: negative, defer, accept, stale reject");
    for (int i=0;i<50;++i) {
        now+=50*MS;
        sample(13+i,now);
        deliver(1,13+i,now-1,1);
    }
    assert(side.health==DETECT_INVALID && side.pid>0 && side.match.totals[MATCH_TIMESTAMP]==50);
    assert(valid==2 && !events && side.match.received_ns==now && frames==52);
    now+=33*MS;
    sample(63,now); deliver(1,63,now,0);
    assert(side.online && side.health==DETECT_OK && negative==2);
    for (int i=0;i<50;++i) {
        now+=50*MS;
        sample(64+i,now);
        deliver(1,64+i,now,0);
        assert(side.health==DETECT_OK && side.online && !streak);
    }
    deliver(0,0,0,0);
    reap();
    sample(114,now);
    now+=501*MS;
    tick();
    assert(side.pid>0 && side.generation==2 && !side.match.have_last);
    sample(115,now);
    deliver(1,115,now,1);
    deliver(2,115,now-201*MS,1);
    assert(!side.match.totals[MATCH_ACCEPT] && !events && !streak);
    deliver(2,115,now,1);
    now+=40*MS;
    sample(117,now); deliver(2,117,now,1);
    assert(streak==1 && !events);
    now+=40*MS;
    sample(118,now); deliver(2,118,now,1);
    assert(streak==2 && !events);
    now+=40*MS;
    sample(119,now); deliver(2,119,now,1);
    assert(streak==3 && events==1);
    now+=2000*MS;
    sample(120,now);
    tick();
    assert(side.health==DETECT_SILENT && side.fd==-1);
    reap();
    now+=501*MS;
    tick();
    assert(side.generation==3 && side.pid>0);
    assert(!selfpath_stop(&side,&cfg) && !side.pid && side.fd==-1);
    assert(waitpid(-1,NULL,WNOHANG)==-1 && errno==ECHILD);
    printf("PASS main_samples=%u negative=%u wrong_timestamp=50 accepted_old=0 false_events=0 "
           "recovered_events=%u generations=3 children=0\n",frames,negative,events);
    check_policy(SIDE_HALF);
    check_policy(SIDE_LATEST);
    check_policy(SIDE_BUDGET);
    return 0;
}
