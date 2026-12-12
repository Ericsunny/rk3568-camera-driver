#include "preroll.h"
#include <stdlib.h>

const char *preroll_reason(enum gap_reason gap)
{
    switch (gap) {
    case PRE_EPOCH: return "epoch";
    case PRE_SEQUENCE: return "sequence";
    case PRE_TIME: return "timestamp";
    case PRE_PACKET: return "packet";
    case PRE_CONTIGUOUS: return "duration_or_idr";
    }
    return "unknown";
}

static int index_at(const struct preroll *h, int i)
{
    return (h->head + i) % PREROLL_CAPACITY;
}

struct rec *preroll_at(struct preroll *h, int i)
{
    if (i < 0 || i >= h->count) return NULL;
    return &h->slots[index_at(h, i)];
}

static enum gap_reason transition(const struct rec *a, const struct rec *b, unsigned fps)
{
    if (a->epoch != b->epoch) return PRE_EPOCH;
    if (a->seq == b->seq) {
        if (b->driver_seq != a->driver_seq || b->pkt != a->pkt + 1 ||
            b->media_ns != a->media_ns) return PRE_PACKET;
        return PRE_CONTIGUOUS;
    }
    if (b->pkt) return PRE_PACKET;
    if (b->driver_seq != (uint32_t)(a->driver_seq + 1) || b->seq != a->seq + 1)
        return PRE_SEQUENCE;
    if (b->media_ns <= a->media_ns || b->media_ns - a->media_ns > UINT64_C(3000000000)/fps)
        return PRE_TIME;
    return PRE_CONTIGUOUS;
}

static void evict(struct preroll *h)
{
    struct rec *r = &h->slots[h->head];
    h->bytes -= (size_t)r->len;
    free(r->data);
    r->data = NULL;
    h->head = index_at(h, 1);
    --h->count;
}

int preroll_push(struct preroll *h, struct rec packet, size_t limit, unsigned fps)
{
    if (!packet.data || packet.len <= 0 || (size_t)packet.len > limit || !fps) return -1;
    const struct rec *last = preroll_at(h, h->count - 1);
    packet.gap = last ? transition(last, &packet, fps) : PRE_CONTIGUOUS;
    if (packet.gap != PRE_CONTIGUOUS) ++h->gaps;
    while (h->count && (h->count == PREROLL_CAPACITY || h->bytes > limit - (size_t)packet.len))
        evict(h);
    packet.cap_ms = packet.ts_ms = (double)packet.media_ns / 1000000.0;
    h->slots[index_at(h,h->count)] = packet;
    ++h->count;
    h->bytes += (size_t)packet.len;
    return 0;
}

int preroll_start(const struct preroll *h, unsigned seconds, enum gap_reason *gap)
{
    if (gap) *gap = PRE_CONTIGUOUS;
    if (!h->count) return -1;
    uint64_t end = h->slots[index_at(h,h->count - 1)].media_ns;
    uint64_t required = (uint64_t)seconds * 1000000000;
    for (int i=h->count - 1; i>=0; --i) {
        const struct rec *r = &h->slots[index_at(h,i)];
        /* A gap before the selected key does not invalidate its suffix. */
        if (r->key && end >= r->media_ns && end-r->media_ns >= required) return i;
        if (r->gap != PRE_CONTIGUOUS) {
            if (gap) *gap = r->gap;
            break;
        }
    }
    return -1;
}

void preroll_clear(struct preroll *h)
{
    while (h->count) evict(h);
    h->head = 0;
}
