#include "policy.h"
#include <limits.h>
#include <string.h>

int event_streak(int previous, int positive)
{
    if (!positive) return 0;
    return previous == INT_MAX ? INT_MAX : previous + 1;
}

static struct event_decision decide(enum event_action action, const char *reason)
{
    return (struct event_decision){action,reason};
}

struct event_decision event_step(struct event_policy *p, struct event_input in)
{
    int recording = p->phase == EVENT_RECORDING;
    if (in.stop || in.fault)
        return decide(recording ? EVENT_END : EVENT_NONE, in.stop ? "sigterm" : "capture_fault");
    if (recording) {
        if (!in.writable) return decide(EVENT_END, "disk_low");
        if (in.manual && in.request) p->last_hit_ns = in.now_ns;
        if (in.hit_ns > p->last_hit_ns && in.hit_ns <= in.now_ns) p->last_hit_ns = in.hit_ns;
        if (in.now_ns > p->last_hit_ns && in.now_ns-p->last_hit_ns > in.post_ns)
            return decide(EVENT_END, in.unavailable ? "detection_unavailable" : "target_left");
        if (in.request && (in.manual || in.new_episode)) ++p->merged;
        if (p->idr_deadline_ns && in.now_ns >= p->idr_deadline_ns)
            return decide(EVENT_END, "idr_timeout");
        if (in.due && in.key) {
            p->idr_deadline_ns = 0;
            return decide(EVENT_ROTATE, "max_duration");
        }
        if (in.due && !p->idr_deadline_ns) {
            p->idr_deadline_ns = in.now_ns + in.idr_wait_ns;
            return decide(EVENT_REQUEST_IDR, "awaiting_idr");
        }
        return decide(in.request ? EVENT_MERGE : EVENT_NONE, NULL);
    }
    if (in.now_ns < p->cooldown_until_ns) {
        p->phase = EVENT_COOLDOWN;
        if (in.request && (in.manual || in.new_episode)) ++p->suppressed;
        return decide(in.request ? EVENT_REJECT : EVENT_NONE, "cooldown");
    }
    p->phase = in.ready ? EVENT_IDLE : EVENT_WARMUP;
    if (!in.request) return decide(EVENT_NONE, NULL);
    if (!in.writable) return decide(EVENT_REJECT, "disk_low");
    if (!in.ready) {
        ++p->gap_rejections;
        return decide(EVENT_REJECT, "preroll_gap");
    }
    return decide(EVENT_OPEN, NULL);
}

void event_opened(struct event_policy *p, uint64_t now)
{
    p->phase = EVENT_RECORDING;
    p->last_hit_ns = now;
    p->idr_deadline_ns = 0;
    p->merged = 0;
}

int event_ended(struct event_policy *p, const char *reason, uint64_t now,
                unsigned cooldown_s, unsigned maximum)
{
    if (p->phase != EVENT_RECORDING) return 0;
    ++p->ended;
    p->last_hit_ns = p->idr_deadline_ns = 0;
    p->cooldown_until_ns = cooldown_s && !strcmp(reason, "target_left") ?
                           now + (uint64_t)cooldown_s * 1000000000 : 0;
    p->phase = p->cooldown_until_ns ? EVENT_COOLDOWN : EVENT_IDLE;
    return maximum && p->ended >= maximum;
}
