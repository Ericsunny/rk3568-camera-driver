#include "../../src/event/preroll.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static struct preroll h;
static void push(unsigned epoch, unsigned seq, uint32_t driver, unsigned pkt, uint64_t ns, int key)
{
    struct rec r = {.data=malloc(1),.len=1,.epoch=epoch,.seq=seq,.driver_seq=driver,
                    .pkt=pkt,.media_ns=ns,.key=key};
    assert(!preroll_push(&h,r,8192,15));
}

static void replay(const char *path)
{
    FILE *file=fopen(path,"r");
    char row[1024];
    assert(file && fgets(row,sizeof row,file));
    unsigned epoch,seq,driver,count=0,best_count=0,ready=0,series=0;
    unsigned long long timestamp,begin=0,best=0;
    h.gaps=0;
    while (fgets(row,sizeof row,file)) {
        assert(sscanf(row,"%u,%u,%u,%*u,%*u,%llu,",&epoch,&seq,&driver,&timestamp)==4);
        /* Deliberately optimistic: every captured frame could be an IDR.
         * This bounds coverage without claiming anything about actual NALs. */
        push(epoch,seq,driver,0,timestamp,1);
        if (!count || preroll_at(&h,h.count-1)->gap) {
            begin=timestamp;
            series=0;
        }
        if (++series>best_count) best_count=series;
        if (timestamp-begin>best) best=timestamp-begin;
        if (preroll_start(&h,3,NULL)>=0) ++ready;
        ++count;
    }
    assert(!ferror(file) && !fclose(file) && count);
    printf("%s,%u,%llu,%u,%llu,%u\n",path,count,(unsigned long long)h.gaps,best_count,best,ready);
    preroll_clear(&h);
}

int main(int argc, char **argv)
{
    enum gap_reason reason;
    if (argc>1) {
        puts("source,frames,breaks,longest_frames,longest_ns,possible_3s_endpoints");
        for (int i=1;i<argc;i++) replay(argv[i]);
        return 0;
    }
    push(1,0,1,0,5200000000,1);
    push(1,1,2,0,10200000000,1);
    assert(preroll_start(&h,3,&reason)<0 && reason==PRE_TIME);
    assert(preroll_start(&h,0,NULL)==1);
    push(2,2,3,0,10233000000,0);
    assert(preroll_start(&h,3,&reason)<0 && reason==PRE_EPOCH);
    push(2,3,5,0,10266000000,0);
    assert(preroll_start(&h,3,&reason)<0 && reason==PRE_SEQUENCE);
    push(2,3,5,2,10266000000,0);
    assert(preroll_start(&h,3,&reason)<0 && reason==PRE_PACKET);
    preroll_clear(&h);
    h.gaps=0;
    for (unsigned i=0;i<=96;++i) {
        uint64_t at=7000000000ULL+i*1000000000ULL/30;
        push(3,i,UINT32_MAX-10+i,0,at,i%15==0);
        push(3,i,UINT32_MAX-10+i,1,at,0);
        if (i<90) assert(preroll_start(&h,3,NULL)<0);
    }
    assert(!h.gaps && !preroll_start(&h,3,NULL));
    assert(preroll_at(&h,0)->media_ns==7000000000ULL);
    assert(preroll_at(&h,h.count-1)->media_ns==10200000000ULL);
    struct rec too_big={.data=malloc(2),.len=2};
    assert(too_big.data && preroll_push(&h,too_big,1,15)<0 && h.count==194);
    free(too_big.data);
    preroll_clear(&h);
    for (unsigned i=0;i<5000;++i) push(1,i,i,0,i*33333333ULL,i%30==0);
    assert(h.count==PREROLL_CAPACITY && h.bytes==PREROLL_CAPACITY);
    assert(preroll_at(&h,0)->seq==5000-PREROLL_CAPACITY && preroll_start(&h,3,NULL)>=0);
    struct rec small={.data=malloc(2),.len=2,.seq=5000,.driver_seq=5000,.epoch=1,.media_ns=5000*33333333ULL};
    assert(!preroll_push(&h,small,3,15) && h.bytes==3 && h.count==2);
    preroll_clear(&h);
    assert(!h.bytes && !h.count && !h.head);
    puts("PASS time/epoch/driver/packet gaps, multi-packet frame, sequence wrap, 3.2 s from IDR, eviction");
    return 0;
}
