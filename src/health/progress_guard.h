#ifndef ENTRANCE_PROGRESS_GUARD_H
#define ENTRANCE_PROGRESS_GUARD_H

#include <stdint.h>

/* One recorder thread, one main capture epoch. All times are monotonic ns.
 * No I/O, allocation, clock reads or ownership of capture slots here. */
struct progress_guard {
    uint64_t stream_on_ns, last_valid_dq_ns, last_complete_ns;
    unsigned have_dq, completed;
};
enum progress_status {
    PROGRESS_OK, PROGRESS_STOP, PROGRESS_FIRST_TIMEOUT, PROGRESS_STALLED
};

void progress_guard_init(struct progress_guard *g);
void progress_guard_on_streamon(struct progress_guard *g, uint64_t now);
void progress_guard_on_dq(struct progress_guard *g, uint64_t now);
/* Exactly one notification after each successful encoding and requeue.
 * Returns 1 once at completion 30, when the recovery budget can be reset. */
int progress_guard_on_complete(struct progress_guard *g, uint64_t now);
enum progress_status progress_guard_check(const struct progress_guard *g,
                                         uint64_t now, int stop, int *wait_ms);
#endif
