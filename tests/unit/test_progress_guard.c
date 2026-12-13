#include "progress_guard.h"
#include <assert.h>
#include <inttypes.h>
#include <stdio.h>

#define MS(n) ((uint64_t)(n) * UINT64_C(1000000))

/* A wakeup is not a frame. These timelines never sleep or read the clock. */
static void stalled(const char *name, int steady, int step_ms)
{
    struct progress_guard g;
    uint64_t now = MS(5000);
    int wait_ms = 0, calls = 0;
    progress_guard_init(&g);
    progress_guard_on_streamon(&g, now);
    if (steady) {
        now += MS(40);
        progress_guard_on_dq(&g, now);
        progress_guard_on_complete(&g, now + MS(3));
    }
    const uint64_t start = now;
    while (progress_guard_check(&g, now, 0, &wait_ms) == PROGRESS_OK) {
        assert(wait_ms > 0 && wait_ms <= 200 && ++calls <= 3000);
        now += MS(wait_ms < step_ms ? wait_ms : step_ms);
    }
    assert(progress_guard_check(&g, now, 0, &wait_ms) ==
           (steady ? PROGRESS_STALLED : PROGRESS_FIRST_TIMEOUT));
    assert(wait_ms == 0 && now - start == MS(steady ? 1000 : 3000));
    assert(progress_guard_check(&g, now, 1, &wait_ms) == PROGRESS_STOP);
    printf("%s,%" PRIu64 ",%d,%s\n", name, (now - start) / MS(1), calls,
           steady ? "stalled" : "first_timeout");
}

int main(void)
{
    struct progress_guard g;
    int timeout;
    puts("scenario,elapsed_ms,wakeups,result");
    stalled("first", 0, 200);
    stalled("steady", 1, 200);
    stalled("side_only", 1, 17);
    stalled("eintr", 0, 7);
    stalled("eagain", 1, 1);
    progress_guard_init(&g);
    progress_guard_on_streamon(&g, 0);
    assert(progress_guard_check(&g, MS(3000) - 1, 0, &timeout) == PROGRESS_OK && timeout == 1);
    progress_guard_on_dq(&g, MS(2999));
    assert(progress_guard_check(&g, MS(3998), 0, &timeout) == PROGRESS_OK && timeout == 1);
    progress_guard_on_complete(&g, MS(3998));
    assert(progress_guard_check(&g, MS(3999), 0, &timeout) == PROGRESS_STALLED);
    progress_guard_on_streamon(&g, MS(4000));
    assert(g.last_complete_ns == 0 && !g.have_dq && !g.completed);
    assert(progress_guard_check(&g, MS(6999), 0, &timeout) == PROGRESS_OK && timeout == 1);
    for (unsigned i = 1; i <= 600; ++i) {
        uint64_t now = MS(4000 + 67 * i);
        assert(progress_guard_check(&g, now, 0, &timeout) == PROGRESS_OK);
        progress_guard_on_dq(&g, now);
        assert(g.completed == (i <= 30 ? i - 1 : 30));
        assert(progress_guard_on_complete(&g, now + MS(2)) == (i == 30));
    }
    assert(g.last_complete_ns == MS(44202));
    puts("healthy,40200,600,stable_once");
    /* A failed QBUF after DQ 30 must leave the fault budget spent. */
    progress_guard_on_streamon(&g, MS(45000));
    for (unsigned i = 1; i <= 30; ++i) {
        progress_guard_on_dq(&g, MS(45000 + 33 * i));
        if (i < 30) assert(!progress_guard_on_complete(&g, MS(45001 + 33 * i)));
    }
    assert(g.completed == 29);
    puts("qbuf30_failed,990,30,budget_retained");
    return 0;
}
