#define _GNU_SOURCE
#include "../../src/storage/segment_writer.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static atomic_int delayed, blocked, release_sync, short_write, fail_sync;
static _Thread_local int allocation;
void *__real_malloc(size_t);
void *__wrap_malloc(size_t n)
{
    if (allocation>0 && !--allocation) return NULL;
    return __real_malloc(n);
}
int __real_fdatasync(int);
int __wrap_fdatasync(int fd)
{
    if (atomic_exchange(&delayed,0)) {
        blocked=1;
        while (!release_sync) usleep(1000);
        usleep(500000);
        blocked=0;
    }
    int error=atomic_exchange(&fail_sync,0);
    if (error) { errno=error; return -1; }
    return __real_fdatasync(fd);
}
size_t __real_fwrite(const void *,size_t,size_t,FILE *);
size_t __wrap_fwrite(const void *p,size_t sz,size_t n,FILE *f)
{
    if (atomic_exchange(&short_write,0)) {
        errno=ENOSPC;
        return n-1;
    }
    return __real_fwrite(p,sz,n,f);
}

static uint64_t now(void)
{
    struct timespec t;
    assert(!clock_gettime(CLOCK_MONOTONIC,&t));
    return (uint64_t)t.tv_sec*1000000000+t.tv_nsec;
}
static struct segment_writer writer;
static struct preroll h;
static int directory;
static unsigned char data[]="payload";
static struct rec packet(unsigned n)
{
    struct rec r={.len=7,.data=data,.epoch=1,.seq=n,.driver_seq=n+11,
        .media_ns=n*UINT64_C(33333333),.ts_ms=n*33.333,.cap_ms=n*33.333,.key=1};
    assert(!rec_copy(&r,r.data));
    return r;
}
static void push(unsigned seq)
{
    struct rec p=packet(seq);
    p.data=(unsigned char *)strdup((char *)data);
    assert(!preroll_push(&h,p,65536,30));
}
static int begin(unsigned id,unsigned segment,int from)
{
    struct segment_spec s={.event=id,.segment=segment};
    snprintf(s.base,sizeof s.base,"event-%u-%u",id,segment);
    return sw_begin(&writer,&s,&h,from,segment!=0,2);
}
static void ack(unsigned id,unsigned seg,int expected)
{
    struct segment_ack a;
    for (int i=0;i<4000;++i) {
        if (!sw_collect(&writer,&a)) { usleep(1000); continue; }
        assert(a.event==id && a.segment==seg && a.error==expected);
        assert(a.phase==(expected ? SW_FAILED : SW_SEALED));
        char name[64];
        snprintf(name,sizeof name,"event-%u-%u.json",id,seg);
        assert((faccessat(directory,name,F_OK,0)==0)==!expected);
        printf("event=%u segment=%u opened=%d terminal=%s errno=%d\n",id,seg,a.opened,
               expected ? "failed" : "sealed",expected);
        return;
    }
    assert(0);
}
static void finish(void)
{
    assert(!sw_shutdown(&writer,3000));
    struct segment_ack a;
    assert(!sw_collect(&writer,&a));
    assert(!writer.bytes && !writer.count && writer.peak_bytes<=writer.max_bytes &&
           writer.peak_count<=writer.max_count);
    sw_destroy(&writer);
}

int main(void)
{
    char dir[]="/tmp/segment-test-XXXXXX";
    assert(mkdtemp(dir));
    directory=open(dir,O_DIRECTORY|O_RDONLY|O_CLOEXEC);
    assert(directory>=0);
    for (unsigned i=0;i<=30;++i) push(i);
    assert(!sw_start(&writer,directory,SW_BYTES,32));
    assert(writer.published && writer.published->version==1 && writer.stats_fd>=0);
    assert(writer.published->phase==EVW_IDLE && writer.published->kernel_fd==-1);
    int monitor_fd=writer.stats_fd;
    assert((fcntl(monitor_fd,F_GET_SEALS)&(F_SEAL_GROW|F_SEAL_SHRINK))==(F_SEAL_GROW|F_SEAL_SHRINK));
    allocation=5;
    assert(begin(1,0,0)<0 && !writer.bytes && !writer.count && writer.active==-1);
    assert(!begin(1,0,0));
    delayed=1;
    assert(!begin(1,1,30));
    while (!blocked) usleep(1000);
    uint64_t t=now();
    for (unsigned i=31;i<46;++i) {
        struct rec p=packet(i);
        assert(!sw_append(&writer,1,1,&p));
        push(i);
    }
    assert(begin(1,2,45)<0 && !sw_seal(&writer,"slots_full",2));
    uint64_t producer=now()-t;
    assert(blocked && producer<UINT64_C(100000000));
    struct evw_live stats;
    assert(pread(monitor_fd,&stats,sizeof stats,0)==sizeof stats);
    assert(stats.phase==EVW_DRAINING && stats.in_bytes==31*7 && stats.out_bytes==31*7 &&
           stats.generation && stats.tid && !stats.waiting && !stats.consume_start && !(stats.seq&1));
    release_sync=1;
    ack(1,0,0);
    ack(1,1,0);
    assert(writer.published->phase==EVW_DONE && writer.published->generation>stats.generation &&
           writer.published->in_bytes==16*7 && writer.published->out_bytes==16*7 &&
           writer.published->kernel_fd==-1 && writer.published->io_max_start);
    uint64_t elapsed=now()-t;
    assert(elapsed>=UINT64_C(500000000));
    printf("PASS producer_us=%llu total_us=%llu refused_third=1 queued_during_sync=15\n",
           (unsigned long long)(producer/1000),(unsigned long long)(elapsed/1000));
    short_write=1;
    assert(!begin(2,0,45));
    (void)sw_seal(&writer,"short",0);
    ack(2,0,ENOSPC);
    assert(writer.published->phase==EVW_FAILED && writer.published->errors==1 &&
           !writer.published->out_bytes && !writer.published->io_start);
    fail_sync=EIO;
    assert(!begin(3,0,45) && !begin(3,1,45));
    ack(3,0,EIO);
    ack(3,1,ECANCELED);
    assert(!begin(4,0,45));
    struct rec p=packet(45);
    assert(sw_append(&writer,4,0,&p)<0);
    ack(4,0,EPROTO);
    assert(!begin(5,0,45));
    p=packet(46);
    assert(sw_append(&writer,5,1,&p)<0);
    ack(5,0,EPROTO);
    assert(!begin(6,0,45) && !sw_seal(&writer,"recovered",0));
    ack(6,0,0);
    assert(writer.published->phase==EVW_DONE && !writer.published->errors);
    finish();
    assert(fcntl(monitor_fd,F_GETFD)<0 && errno==EBADF);
    puts("PASS rkcam-evw-v1 sealed fd, two generations, short write, recovery, closed");

    assert(!sw_start(&writer,directory,SW_BYTES,2));
    assert(begin(7,0,0)<0 && !writer.count && !writer.bytes);
    assert(!begin(7,0,45));
    delayed=1;
    release_sync=0;
    assert(!begin(7,1,45));
    while (!blocked) usleep(1000);
    assert(!sw_append(&writer,7,1,&p));
    p=packet(47);
    assert(sw_append(&writer,7,1,&p)<0);
    assert(sw_shutdown(&writer,5)<0 && writer.started);
    release_sync=1;
    ack(7,0,0);
    ack(7,1,ENOBUFS);
    assert(writer.published->capacity_rejects==1);
    finish();

    assert(!sw_start(&writer,directory,1,SW_PACKETS));
    assert(begin(8,0,45)<0 && !writer.bytes);
    finish();
    preroll_clear(&h);
    close(directory);
    printf("PASS atomic batch rollback, short write, ENOSPC, EIO, duplicate, wrong segment, "
           "byte/packet limits, timeout retry, no extra ack. dir=%s\n",dir);
    return 0;
}
