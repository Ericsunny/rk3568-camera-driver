#pragma once
#include <stddef.h>
#include <stdint.h>
#include "../../tools/evrec_integrity.h"

enum gap_reason { PRE_CONTIGUOUS, PRE_EPOCH, PRE_SEQUENCE, PRE_TIME, PRE_PACKET };

struct rec {
    unsigned char *data;
    int len, key;
    unsigned seq, pkt, epoch;
    uint32_t driver_seq;
    uint64_t media_ns;
    double ts_ms, cap_ms; /* compatibility export only */
    enum gap_reason gap;
    struct ev_proof proof;
};

static inline struct ev_identity rec_id(const struct rec *r)
{
    struct ev_identity id = {r->epoch, r->seq, r->pkt, r->driver_seq, r->media_ns};
    return id;
}

static inline int rec_copy(struct rec *r, const void *src)
{
    if (r->len <= 0) return EINVAL;
    return ev_copy_bound(&r->proof, rec_id(r), r->data, src, (size_t)r->len);
}

enum { PREROLL_CAPACITY = 4096 };
struct preroll {
    struct rec slots[PREROLL_CAPACITY];
    int head, count;
    size_t bytes;
    uint64_t gaps;
};

/* Single capture thread. The ring owns data only on success. Borrowed
 * records are valid until the next push or clear. No device buffers. */
struct rec *preroll_at(struct preroll *h, int i);
int preroll_push(struct preroll *h, struct rec packet, size_t limit, unsigned fps);
int preroll_start(const struct preroll *h, unsigned seconds, enum gap_reason *gap);
void preroll_clear(struct preroll *h);
const char *preroll_reason(enum gap_reason gap);
