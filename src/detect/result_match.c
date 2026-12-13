#include "result_match.h"
#include <string.h>

void match_begin(struct result_window *w, uint32_t generation, uint64_t now)
{
    *w = (struct result_window){.generation=generation, .started_ns=now};
}

void match_main(struct result_window *w, struct main_sample s)
{
    if (s.epoch != w->epoch) {
        memset(w->samples, 0, sizeof(w->samples));
        w->have_last = 0;
        w->accepted_ns = 0;
        w->accepted_source_ns = w->accepted_ready_ns = 0;
        w->epoch = s.epoch;
    }
    w->latest = s.driver_seq % MATCH_SLOTS;
    w->samples[w->latest] = s;
    w->have_main = 1;
}

void match_rx(struct result_window *w, uint64_t now)
{
    if (!w->have_message) w->first_message_ns = now;
    w->received_ns = now;
    w->have_message = 1;
    ++w->received_total;
}

int match_fresh(const struct result_window *w, uint64_t now)
{
    return w->have_last && w->have_main && w->samples[w->latest].stamp_ns &&
           now >= w->accepted_ns && now - w->accepted_ns <= MATCH_AGE_NS;
}

static int after(uint32_t a, uint32_t b)
{
    return a != b && a - b < UINT32_C(0x80000000);
}

struct match_decision match_result_for(struct result_window *w, struct result_key k,
                                       int positive, int allow_defer, uint64_t now)
{
    const struct main_sample *last = &w->samples[w->latest];
    struct match_decision d = {.source=w->samples[k.driver_seq % MATCH_SLOTS]};
    if (k.generation != w->generation) d.result = MATCH_GENERATION;
    else if (!k.stamp_ns || now < k.stamp_ns || now - k.stamp_ns > MATCH_AGE_NS)
        d.result = MATCH_AGE;
    else if (w->have_main && !last->stamp_ns) d.result = MATCH_CLOCK;
    else if (w->have_last && !after(k.driver_seq, w->last_driver)) d.result = MATCH_ORDER;
    else if (allow_defer && (!w->have_main ||
             (after(k.driver_seq, last->driver_seq) && k.stamp_ns > last->stamp_ns)))
        d.result = MATCH_DEFER;
    else if (!w->have_main || !d.source.stamp_ns || d.source.epoch != w->epoch ||
             d.source.driver_seq != k.driver_seq) d.result = MATCH_UNMATCHED;
    else if (k.stamp_ns != d.source.stamp_ns) d.result = MATCH_TIMESTAMP;
    else {
        d.result = MATCH_ACCEPT;
        d.restart_streak = !match_fresh(w, now) || k.driver_seq != w->last_driver + 1u;
        w->have_last = 1;
        w->last_driver = k.driver_seq;
        w->accepted_ns = now;
        w->accepted_source_ns = k.stamp_ns;
        w->accepted_ready_ns = 0;
        w->positive_total += !!positive;
    }
    if (d.result != MATCH_DEFER) ++w->totals[d.result];
    return d;
}

enum detect_health match_health(const struct result_window *w, uint64_t now)
{
    /* Loading gets one extra 2 s interval. Invalid traffic cannot keep
     * detection healthy. A gap in accepted results never restarts the ISP. */
    uint64_t rx = w->have_message ? w->received_ns : w->started_ns;
    uint64_t limit = w->have_message ? MATCH_FAULT_NS : 2 * MATCH_FAULT_NS;
    if (now >= rx && now - rx >= limit) return DETECT_SILENT;
    if (w->have_main && !w->samples[w->latest].stamp_ns) return DETECT_NO_CLOCK;
    if (!w->have_message) return DETECT_LOADING;
    uint64_t since = w->have_last ? w->accepted_ns : w->first_message_ns;
    if (now >= since && now - since >= MATCH_FAULT_NS) return DETECT_INVALID;
    return w->have_last ? DETECT_OK : DETECT_LOADING;
}

const char *match_reason(enum match_result code)
{
    static const char *const names[MATCH_COUNT] = {
        "accepted","generation","age","order","unmatched","timestamp","clock","pending"
    };
    return (unsigned)code < MATCH_COUNT ? names[code] : "invalid";
}
