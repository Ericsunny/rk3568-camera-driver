#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Local, same-build SOCK_SEQPACKET protocol. A counter is cumulative over a
 * recorder instance, except the sidepath fields which reset on generation. */
enum { PROGRESS_VERSION=3, PROGRESS_FD=4, ADMISSION_BACKLOG=1, ADMISSION_WRITER=2 };
enum open_reason { BLOCK_BACKLOG, BLOCK_WRITER, BLOCK_SPACE, BLOCK_PREROLL, BLOCK_COOLDOWN, BLOCK_CAPACITY, BLOCK_COUNT };
enum recorder_phase { STARTING=1, CAPTURING, REOPENING, DRAINING };
struct progress_sample {
    uint32_t version, size;
    uint64_t instance, serial, sent_ns, completed, dq_ns, complete_ns;
    uint32_t phase, epoch, driver_seq, recovery_count;
    uint64_t gaps, writer_progress, queue_bytes, queue_peak, sealed, failed;
    uint32_t busy, generation, health, streak;
    uint64_t received, accepted, positive, valid_ns, reject[6];
    uint32_t event, segment, trigger_seq, admission;
    int64_t free_mb;
    uint64_t admitted, opened, refused, first_us, last_us, seal_ns, preview_stop_ns;
    uint64_t skipped, lag_packets, volume_sample_ms, preview_ns, writer_ns;
    uint32_t clients, preview_alloc_failures, trigger_kind, volume_state;
    uint32_t encoder_failures, return_failures, packet_alloc_failures, preroll_ready;
    /* Append only. Everything above this boundary is the S20B v1 wire prefix. */
    uint64_t result_source_ns, result_ready_ns;
    /* v3 extension. Counters count reasons, both admission bits can apply. */
    uint64_t open_reject[BLOCK_COUNT], cooldown_until_ns, throttled;
};
struct admission {
    uint64_t instance;
    uint32_t version, flags;
};
/* Only the recorder thread touches this state. If the socket fills, retain
 * just the latest sample. The environment is absent on direct CLI runs. */
struct progress_channel {
    struct progress_sample latest;
    uint64_t next_ns;
    int active, pending;
};
int channel_open(struct progress_channel *c);
void channel_control(struct progress_channel *c);
void channel_publish(struct progress_channel *c, uint64_t now, unsigned stage);
int channel_valid(const struct progress_sample *old, const struct progress_sample *msg,
                  uint64_t instance, uint64_t now);
#ifdef __cplusplus
}
#endif
