#pragma once
#include <pthread.h>
#include <stdint.h>
#include <stddef.h>
#include "../event/preroll.h"
#include "../health/evrec_memstats.h"

#define SW_BYTES (64u << 20)
#define SW_PACKETS 4096u

struct segment_spec {
    char base[512];
    unsigned event, segment, trigger, source_seq, source_epoch, generation, skipped;
    uint64_t applied_ns;
    int pre, post, driver_clock, pipeline;
    double trigger_ms;
    long free_mb;
};
struct sw_node;
enum segment_phase { SW_FREE, SW_PENDING, SW_OPENED, SW_SEALED, SW_FAILED };
struct segment_slot {
    struct segment_spec spec;
    uint64_t ticket;
    enum segment_phase phase;
    int closing, error, opened;
    char reason[64];
    unsigned merged, last_seq, last_pkt, epoch;
    struct sw_node *head, *tail;
    struct evw_live stats;
};
struct segment_ack {
    unsigned event, segment;
    enum segment_phase phase;
    int error, opened;
    char reason[64];
};
struct segment_writer {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    pthread_t thread;
    struct segment_slot slot[2];
    struct evw_live *published;
    int stats_fd;
    int dirfd, active, stopping, exited, started, throttled;
    size_t bytes, count, max_bytes, max_count, peak_bytes, peak_count;
    uint64_t next_ticket, sealed, failed, refused;
    uint64_t progress, opened, seal_ns;
};

/* One recorder producer. The directory descriptor is borrowed until shutdown.
 * sw_begin copies a complete preroll range or admits nothing. Rotation seals
 * the old slot and admits the overlapping IDR in one critical section.
 * No file I/O or thread waits on begin, append, seal, abort or collect. */
int sw_start(struct segment_writer *w, int dirfd, size_t bytes, size_t packets);
int sw_begin(struct segment_writer *w, const struct segment_spec *spec,
             struct preroll *history, int from, int rotate, unsigned merged);
int sw_append(struct segment_writer *w, unsigned event, unsigned segment, const struct rec *p);
int sw_seal(struct segment_writer *w, const char *reason, unsigned merged);
void sw_abort(struct segment_writer *w, int error);
int sw_collect(struct segment_writer *w, struct segment_ack *ack);
int sw_opened(struct segment_writer *w, unsigned event, unsigned segment);
int sw_shutdown(struct segment_writer *w, unsigned timeout_ms);
void sw_destroy(struct segment_writer *w);
