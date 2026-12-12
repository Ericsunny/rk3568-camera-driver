#pragma once
#include <stdint.h>
#include <string.h>

/* Candidate-only policies. "latest15" samples one phase of a 30 Hz source.
 * "contiguous" in evrec selects a tensor scan layout, not a frame cadence. */
enum side_mode { SIDE_FIFO, SIDE_HALF, SIDE_LATEST, SIDE_BUDGET, SIDE_INVALID };
static inline const char *side_name(enum side_mode policy)
{
    switch (policy) {
    case SIDE_FIFO: return "fifo";
    case SIDE_HALF: return "latest15";
    case SIDE_LATEST: return "latest";
    case SIDE_BUDGET: return "deadline100";
    default: return "invalid";
    }
}
static inline enum side_mode side_parse(const char *value)
{
    if (!value) return SIDE_FIFO;
    for (int i=0;i<SIDE_INVALID;++i)
        if (!strcmp(value,side_name((enum side_mode)i))) return (enum side_mode)i;
    return SIDE_INVALID;
}

#define SIDE_BUDGET_NS UINT64_C(100000000)
#define SIDE_MAX_GAP_NS UINT64_C(100000000)
struct side_cadence {
    uint64_t stamp, serial, breaks;
    uint32_t seq, epoch;
};

/* Only the worker's explicit, accounted skips may bridge a sequence gap.
 * An IPC loss or rejected result breaks the chain even at a legal stride. */
static inline int side_continues(const struct side_cadence *prev, enum side_mode mode,
                                 uint32_t seq, uint32_t epoch, uint64_t stamp,
                                 uint64_t serial, uint64_t skipped, uint64_t breaks)
{
    uint32_t step=seq-prev->seq;
    if (!prev->stamp || prev->epoch!=epoch || stamp<=prev->stamp ||
        stamp-prev->stamp>SIDE_MAX_GAP_NS || serial!=prev->serial+1 ||
        breaks!=prev->breaks || !step || step>3 || skipped!=step-1) return 0;
    if (mode==SIDE_HALF) return step==2;
    return mode==SIDE_LATEST || mode==SIDE_BUDGET;
}
