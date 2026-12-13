#include "../../src/event/policy.h"
#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

#define SEC UINT64_C(1000000000)
static struct event_policy state;

static void check(struct event_input i, enum event_action action, const char *reason)
{
    struct event_decision d = event_step(&state,i);
    assert(d.action == action);
    if (reason) assert(d.reason && !strcmp(d.reason,reason));
    printf("%llu,%u,%d,%d,%d,%d,%d,%d,%d,%s,%u,%u,%u\n",
           (unsigned long long)i.now_ns,state.phase,i.ready,i.writable,i.request,
           i.manual,i.due,i.key,d.action,d.reason ? d.reason : "-",
           state.ended,state.merged,state.suppressed);
}

int main(void)
{
    puts("now_ns,phase,ready,writable,request,manual,due,key,action,reason,ended,merged,suppressed");
    struct event_input i = {.now_ns=SEC,.writable=1,.request=1,.manual=1,
                            .post_ns=2*SEC,.idr_wait_ns=2*SEC};
    check(i,EVENT_REJECT,"preroll_gap");
    assert(state.gap_rejections==1);
    i.request=0; i.now_ns=4*SEC; i.ready=1;
    check(i,EVENT_NONE,NULL); /* no queued trigger */
    int streak=0;
    int results[]={1,1,0,1,1,1};
    i.manual=0;
    for (unsigned j=0;j<sizeof results/sizeof results[0];++j) {
        i.now_ns+=30000000;
        streak=event_streak(streak,results[j]);
        i.request=streak>=3;
        check(i,j==5 ? EVENT_OPEN : EVENT_NONE,NULL);
    }
    assert(event_streak(INT_MAX,1)==INT_MAX);
    assert(state.phase==EVENT_IDLE); /* admission has not happened yet */
    event_opened(&state,i.now_ns);
    i.now_ns=5*SEC; i.hit_ns=i.now_ns; i.new_episode=1;
    check(i,EVENT_MERGE,NULL);
    i.new_episode=0;
    check(i,EVENT_MERGE,NULL);
    assert(state.merged==1);
    i.request=0; i.due=1; i.now_ns=6*SEC;
    check(i,EVENT_REQUEST_IDR,"awaiting_idr");
    check(i,EVENT_NONE,NULL);
    i.key=1; i.now_ns=7*SEC;
    check(i,EVENT_ROTATE,"max_duration");
    assert(!state.ended && !state.idr_deadline_ns);
    i.now_ns++; /* same frame would qualify for rotation and departure */
    check(i,EVENT_END,"target_left");
    assert(!event_ended(&state,"target_left",i.now_ns,2,2));
    assert(!event_ended(&state,"target_left",i.now_ns,2,2) && state.ended==1);
    i.due=i.key=0; i.manual=i.request=1;
    i.now_ns=9*SEC;
    check(i,EVENT_REJECT,"cooldown");
    assert(state.suppressed==1);
    ++i.now_ns; i.request=0;
    check(i,EVENT_NONE,NULL);
    i.request=1;
    check(i,EVENT_OPEN,NULL);
    event_opened(&state,i.now_ns);
    i.now_ns+=SEC;
    check(i,EVENT_MERGE,NULL);
    i.request=0; i.now_ns+=2*SEC;
    check(i,EVENT_NONE,NULL);
    ++i.now_ns; i.due=i.key=1; i.writable=0;
    check(i,EVENT_END,"disk_low");
    assert(event_ended(&state,"disk_low",i.now_ns,2,2) && state.ended==2);
    assert(!state.cooldown_until_ns);
    i.request=1;
    check(i,EVENT_REJECT,"disk_low");
    i.writable=1; i.key=0;
    check(i,EVENT_OPEN,NULL);
    event_opened(&state,i.now_ns);
    i.request=0;
    check(i,EVENT_REQUEST_IDR,"awaiting_idr");
    i.now_ns+=2*SEC;
    check(i,EVENT_END,"idr_timeout");
    ++i.now_ns;
    i.unavailable=1;
    check(i,EVENT_END,"detection_unavailable");
    i.fault=1; i.writable=0;
    check(i,EVENT_END,"capture_fault");
    i.stop=1;
    check(i,EVENT_END,"sigterm");
    assert(!event_ended(&state,"sigterm",i.now_ns,2,0));
    check(i,EVENT_NONE,"sigterm");
    assert(!state.cooldown_until_ns && state.ended==3);
    puts("PASS three hits, negative, cooldown, same-frame priorities, manual extension, max events, IDR deadline");
    return 0;
}
