#include "../../src/detect/result_match.h"
#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#define MS UINT64_C(1000000)
static const uint64_t start=UINT64_C(12000000000);

static void boundaries(void)
{
    struct result_window w;
    match_begin(&w,7,start);
    assert(match_health(&w,start+3999*MS)==DETECT_LOADING);
    assert(match_health(&w,start+4000*MS)==DETECT_SILENT);
    match_rx(&w,start);
    struct result_key key={7,317,start};
    assert(match_result_for(&w,key,1,1,start).result==MATCH_DEFER);
    match_main(&w,(struct main_sample){1,42,317,start});
    assert(match_result_for(&w,(struct result_key){6,317,start},1,1,start).result==MATCH_GENERATION);
    assert(match_result_for(&w,(struct result_key){7,317,start-1},1,1,start).result==MATCH_TIMESTAMP);
    assert(match_result_for(&w,key,1,1,start-1).result==MATCH_AGE);
    assert(match_result_for(&w,key,1,1,start+200*MS+1).result==MATCH_AGE);
    assert(!w.have_last && !w.positive_total);
    struct match_decision d=match_result_for(&w,key,0,1,start+200*MS);
    assert(d.result==MATCH_ACCEPT && d.restart_streak && d.source.seq==42);
    assert(match_fresh(&w,start+400*MS) && !match_fresh(&w,start+400*MS+1));
    assert(match_result_for(&w,key,1,1,start+200*MS).result==MATCH_ORDER);
    match_main(&w,(struct main_sample){1,43,319,start+MS});
    assert(match_result_for(&w,(struct result_key){7,319,start+MS},0,1,start+200*MS).restart_streak);
    match_main(&w,(struct main_sample){2,0,320,start+2*MS});
    assert(match_result_for(&w,key,1,1,start+200*MS).result==MATCH_UNMATCHED);
    match_main(&w,(struct main_sample){2,1,321,0});
    assert(match_health(&w,start+200*MS)==DETECT_NO_CLOCK);
    assert(match_result_for(&w,(struct result_key){7,321,start},1,1,start).result==MATCH_CLOCK);
    assert(!w.positive_total);
    match_begin(&w,8,start);
    for (unsigned i=0;i<3;++i) {
        uint32_t seq=UINT32_MAX-1+i;
        match_main(&w,(struct main_sample){9,i,seq,start+i*MS});
        match_rx(&w,start+i*MS);
        d=match_result_for(&w,(struct result_key){8,seq,start+i*MS},1,1,start+i*MS);
        assert(d.result==MATCH_ACCEPT && d.restart_streak==!i);
    }
    assert(w.positive_total==3);
    puts("PASS pending, generation, timestamp, age 200ms inclusive, clock loss, epoch, gap, uint32 wrap");
}

/* Join independently recorded main DQ and side application times. No
 * assumption about being able to infer when a packet first hit the socket. */
static void replay(const char *path)
{
    char line[1024],side[1024];
    assert(snprintf(side,sizeof(side),"%s.side.csv",path)<(int)sizeof(side));
    FILE *f=fopen(path,"r"),*g=fopen(side,"r");
    assert(f && g && fgets(line,sizeof(line),f) && fgets(line,sizeof(line),g));
    unsigned frames=0, n=0, accepted=0, mismatch=0;
    struct main_sample main[4096];
    uint64_t dq[4096];
    while (fgets(line,sizeof(line),f)) {
        assert(frames<4096);
        struct main_sample *m=&main[frames];
        assert(sscanf(line,"%u,%u,%u,%*u,%*u,%" SCNu64 ",%" SCNu64,
                      &m->epoch,&m->seq,&m->driver_seq,&m->stamp_ns,&dq[frames])==5);
        ++frames;
    }
    struct result_window w;
    match_begin(&w,1,0);
    unsigned cursor=0;
    while (fgets(line,sizeof(line),g)) {
        unsigned gen,epoch,seq,hit;
        uint64_t at;
        struct result_key k;
        char expected[32];
        assert(sscanf(line,"%u,%u,%u,%" SCNu64 ",%u,%u,%" SCNu64 ",%u,%*[^,],%31[^,]",
                 &gen,&k.generation,&k.driver_seq,&k.stamp_ns,&epoch,&seq,&at,&hit,expected)==9);
        if (gen!=w.generation) match_begin(&w,gen,at);
        while (cursor<frames && dq[cursor]<=at) match_main(&w,main[cursor++]);
        match_rx(&w,at);
        struct match_decision d=match_result_for(&w,k,hit,1,at);
        ++n;
        mismatch+=strcmp(expected,match_reason(d.result))!=0;
        if (d.result==MATCH_ACCEPT) {
            assert(d.source.epoch==epoch && d.source.seq==seq);
            ++accepted;
        }
    }
    fclose(f);
    fclose(g);
    printf("replay=%s frames=%u results=%u accepted=%u age=%llu mismatches=%u\n",path,
           frames,n,accepted,(unsigned long long)w.totals[MATCH_AGE],mismatch);
    assert(n && accepted && !mismatch);
}

int main(int argc,char **argv)
{
    boundaries();
    for (int i=1;i<argc;++i) replay(argv[i]);
    return 0;
}
