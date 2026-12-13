#pragma once
#include <stdint.h>
#define PREVIEW_MEMFD "rkcam-preview-v1"
enum { PREVIEW_SLOTS=10 };
struct preview_client {
    int32_t fd, playing, outside;
    uint32_t ssrc;
    uint64_t skip, evict, packets, ticks;
};
// Same-build LP64 diagnostics. No pointers, frame data, or session tokens.
struct preview_live {
    uint64_t seq, version, sampled_ns, count;
    struct preview_client client[PREVIEW_SLOTS];
};
