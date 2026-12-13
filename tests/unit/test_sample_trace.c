/* Read-only replay. Preserve the real source times, acceptance, resets and
 * delivery times. Synthetic positives isolate the effect of sampling cadence
 * from detector accuracy. Never use the fraction as a human recall rate. */
#include "../../src/event/policy.h"
#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MS UINT64_C(1000000)
struct observation {
    uint64_t stamp, apply;
    int accepted, restart;
};
static struct observation rows[4096];
static uint64_t delay[8000];

static int compare(const void *a,const void *b)
{
    uint64_t x=*(const uint64_t*)a,y=*(const uint64_t*)b;
    return (x>y)-(x<y);
}

static void overlay(const char *path, uint64_t origin, unsigned n, unsigned length_ms)
{
    unsigned hits=0;
    for (unsigned i=0;i<8000;++i) {
        uint64_t start=origin+(3000+i)*MS;
        uint64_t end=start+length_ms*MS;
        struct event_policy p={.phase=EVENT_IDLE};
        int streak=0;
        for (unsigned j=0;j<n;++j) {
            const struct observation *r=&rows[j];
            if (r->stamp<start || !r->accepted) continue;
            if (r->stamp>=end) break;
            streak=event_streak(r->restart ? 0 : streak,1);
            struct event_decision d=event_step(&p,(struct event_input){
                .now_ns=r->apply,.hit_ns=r->apply,.request=streak>=3,.ready=1,.writable=1});
            if (d.action==EVENT_OPEN) {
                delay[hits++]=r->apply-start;
                break;
            }
        }
    }
    printf("%s,%u,8000,%u",path,length_ms,hits);
    if (hits) {
        qsort(delay,hits,sizeof delay[0],compare);
        printf(",%.3f,%.3f\n",delay[(hits-1)/2]/1e6,delay[(hits*95+99)/100-1]/1e6);
    } else puts(",,");
}

static void trace(const char *path)
{
    char line[1024],name[1024];
    uint64_t first;
    FILE *file=fopen(path,"r");
    assert(file && fgets(line,sizeof line,file) && fgets(line,sizeof line,file));
    assert(sscanf(line,"%*u,%*u,%*u,%*u,%*u,%" SCNu64,&first)==1);
    fclose(file);
    assert(snprintf(name,sizeof name,"%s.side.csv",path)<(int)sizeof name);
    file=fopen(name,"r");
    assert(file && fgets(line,sizeof line,file) && strstr(line,"send_lost,restart"));
    unsigned count=0;
    while (fgets(line,sizeof line,file)) {
        assert(count<4096);
        struct observation *r=&rows[count];
        char result[32];
        assert(sscanf(line,"%*u,%*u,%*u,%" SCNu64 ",%*u,%*u,%" SCNu64 ",%*u,%*[^,],%31[^,]",
                      &r->stamp,&r->apply,result)==3);
        char *tail=strrchr(line,',');
        assert(tail && sscanf(tail+1,"%d",&r->restart)==1);
        r->accepted=!strcmp(result,"accepted");
        assert(r->apply>=r->stamp && (!count || r->stamp>rows[count-1].stamp));
        assert(r->accepted || !strcmp(result,"age"));
        ++count;
    }
    fclose(file);
    assert(count && rows[count-1].stamp>first+13000*MS);
    const unsigned lengths[]={100,150,200,300,1000};
    for (unsigned i=0;i<sizeof lengths/sizeof lengths[0];++i)
        overlay(path,first,count,lengths[i]);
}

int main(int argc,char **argv)
{
    assert(argc>1);
    puts("trace,visible_ms,synthetic_starts,three_samples,decision_p50_ms,decision_p95_ms");
    for (int i=1;i<argc;++i) trace(argv[i]);
    return 0;
}
