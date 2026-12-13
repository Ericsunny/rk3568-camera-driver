#pragma once
#include <stdint.h>

#define MATCH_SLOTS 16u
#define MATCH_AGE_NS UINT64_C(200000000)
#define MATCH_FAULT_NS UINT64_C(2000000000)

struct main_sample {
    uint32_t epoch, seq, driver_seq;
    uint64_t stamp_ns;
};
struct result_key {
    uint32_t generation, driver_seq;
    uint64_t stamp_ns;
};
enum match_result {
    MATCH_ACCEPT, MATCH_GENERATION, MATCH_AGE, MATCH_ORDER, MATCH_UNMATCHED,
    MATCH_TIMESTAMP, MATCH_CLOCK, MATCH_DEFER, MATCH_COUNT
};
enum detect_health { DETECT_LOADING, DETECT_OK, DETECT_INVALID, DETECT_NO_CLOCK, DETECT_SILENT };
struct result_window {
    struct main_sample samples[MATCH_SLOTS];
    uint32_t latest, epoch, generation, last_driver;
    uint64_t started_ns, first_message_ns, received_ns, accepted_ns;
    /* Timestamps of the accepted packet only, never of a later reject. */
    uint64_t accepted_source_ns, accepted_ready_ns;
    uint64_t totals[MATCH_COUNT], received_total, positive_total;
    int have_main, have_last, have_message;
};
struct match_decision {
    enum match_result result;
    struct main_sample source;
    int restart_streak;
};

/* Recorder-thread only. Clock arguments are monotonic nanoseconds. The
 * caller retains at most one deferred message and retries without rx(). */
void match_begin(struct result_window *w, uint32_t generation, uint64_t now);
void match_main(struct result_window *w, struct main_sample sample);
void match_rx(struct result_window *w, uint64_t now);
struct match_decision match_result_for(struct result_window *w, struct result_key key,
                                       int positive, int allow_defer, uint64_t now);
int match_fresh(const struct result_window *w, uint64_t now);
enum detect_health match_health(const struct result_window *w, uint64_t now);
const char *match_reason(enum match_result code);
