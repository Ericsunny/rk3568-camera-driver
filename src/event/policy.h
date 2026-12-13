#pragma once
#include <stdint.h>

enum event_phase { EVENT_WARMUP, EVENT_IDLE, EVENT_RECORDING, EVENT_COOLDOWN };
enum event_action { EVENT_NONE, EVENT_OPEN, EVENT_MERGE, EVENT_ROTATE, EVENT_END,
                    EVENT_REJECT, EVENT_REQUEST_IDR };
struct event_policy {
    enum event_phase phase;
    uint64_t last_hit_ns, cooldown_until_ns, idr_deadline_ns;
    unsigned ended, gap_rejections, suppressed, merged;
};
/* One unconsumed decision per main tick. A negative ends a streak, but
 * only a discontinuity or expiry invalidates an already qualified source. */
struct confirmation {
    uint32_t epoch, generation, seq, driver;
    uint64_t stamp, accepted;
    int episode;
};
static inline int consume_confirmation(struct confirmation *pending,
        unsigned epoch, unsigned generation, uint64_t now, uint64_t limit,
        struct confirmation *out)
{
    *out = *pending;
    *pending = (struct confirmation){0};
    return out->accepted && out->epoch == epoch && out->generation == generation &&
           out->stamp && out->stamp <= out->accepted && out->accepted <= now &&
           now - out->stamp <= limit;
}

struct event_input {
    uint64_t now_ns, hit_ns, post_ns, idr_wait_ns;
    int stop, fault, writable, ready, unavailable;
    int request, manual, new_episode, due, key;
};
struct event_decision {
    enum event_action action;
    const char *reason;
};

/* One owner, the recorder main thread. An OPEN is committed only after
 * admission. A ROTATE does not start or end a business event. */
int event_streak(int previous, int positive);
struct event_decision event_step(struct event_policy *p, struct event_input in);
void event_opened(struct event_policy *p, uint64_t now_ns);
int event_ended(struct event_policy *p, const char *reason, uint64_t now_ns,
                unsigned cooldown_s, unsigned maximum);
