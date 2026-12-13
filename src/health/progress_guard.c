#include "progress_guard.h"

#define NS_PER_MS UINT64_C(1000000)
#define FIRST_LIMIT (3000 * NS_PER_MS)
#define STEADY_LIMIT (1000 * NS_PER_MS)
#define STABLE_FRAMES 30

void progress_guard_init(struct progress_guard *g)
{
    *g = (struct progress_guard){0};
}

void progress_guard_on_streamon(struct progress_guard *g, uint64_t now)
{
    *g = (struct progress_guard){ .stream_on_ns = now };
}

void progress_guard_on_dq(struct progress_guard *g, uint64_t now)
{
    g->last_valid_dq_ns = now;
    g->have_dq = 1;
}

int progress_guard_on_complete(struct progress_guard *g, uint64_t now)
{
    g->last_complete_ns = now;
    return g->completed < STABLE_FRAMES && ++g->completed == STABLE_FRAMES;
}

enum progress_status progress_guard_check(const struct progress_guard *g,
                                         uint64_t now, int stop, int *wait_ms)
{
    uint64_t base = g->have_dq ? g->last_valid_dq_ns : g->stream_on_ns;
    uint64_t limit = g->have_dq ? STEADY_LIMIT : FIRST_LIMIT;
    uint64_t elapsed = now - base;

    *wait_ms = 0;
    if (stop)
        return PROGRESS_STOP;
    if (elapsed >= limit)
        return g->have_dq ? PROGRESS_STALLED : PROGRESS_FIRST_TIMEOUT;
    /* Round up the fractional millisecond to avoid a zero-time spin. */
    uint64_t left = (limit - elapsed + NS_PER_MS - 1) / NS_PER_MS;
    *wait_ms = left < 200 ? (int)left : 200;
    return PROGRESS_OK;
}
