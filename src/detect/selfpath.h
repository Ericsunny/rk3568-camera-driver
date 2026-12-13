#pragma once
#include <stdio.h>
#include <sys/types.h>
#include "result_match.h"
#include "sampling.h"
#include "../../tools/evrec_pipeline.h"

/* Same-executable private protocol. Never pass addresses or device handles. */
struct side_packet {
    uint32_t generation, driver_seq;
    uint64_t driver_ns;
    struct ep_detection detection;
    uint64_t ready_ns;
    uint64_t dq_ns, scale_ns, qbuf_ns, cpu_ns;
    uint64_t serial, skipped, dq_total, q_total, breaks, send_lost;
};
struct side_session {
    int fd;
    pid_t pid;
    unsigned generation;
    int pending, online;
    struct side_packet pending_packet;
    uint64_t retry_at, retired_at;
    struct result_window match;
    enum detect_health health;
    enum match_result last_result;
    struct result_key last_key;
    FILE *log;
    const char *metrics_path;
    unsigned log_rows, log_files;
    enum side_mode mode;
    struct side_cadence prior;
};
#define SIDE_ROWS 4096u
#define SIDE_FILES 3u
int selfpath_log(struct side_session *s, const char *metrics_path);
struct side_config {
    const char *device, *model;
    float score, object_threshold;
    int contiguous, joint;
    void (*accept)(const struct ep_detection *, const struct main_sample *, uint64_t);
    void (*reset)(void);
};

/* One owner in the recorder thread. init with fd=-1. No blocking IPC in
 * tick. Stop waits at most 100 short polls and leaves an unreaped PID set. */
void selfpath_tick(struct side_session *s, const struct side_config *cfg);
int selfpath_stop(struct side_session *s, const struct side_config *cfg);
