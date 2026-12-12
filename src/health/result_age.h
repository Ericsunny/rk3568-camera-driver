#pragma once
#include "status.h"
#include "../detect/result_match.h"

// The 200 ms acceptance budget applies to the original frame. Snapshot
// delivery runs at 2 Hz and has its own freshness bound, as did the CSV view.
namespace result_age {
struct Sample {
    uint64_t to_ready, to_accept, delivery;
};
inline bool read(const status_v2::Snapshot& s, uint64_t now, Sample& out) {
    const auto& p=s.frame;
    out={};
    if (s.closing || !p.serial || p.phase!=CAPTURING || !p.epoch || !p.generation ||
        p.health!=DETECT_OK || !p.accepted || !p.result_source_ns ||
        p.result_source_ns>p.result_ready_ns || p.result_ready_ns>p.valid_ns ||
        p.valid_ns>p.sent_ns || p.sent_ns>s.now_ns || s.now_ns>now ||
        now-p.valid_ns>UINT64_C(2000000000) ||
        p.valid_ns-p.result_source_ns>MATCH_AGE_NS) return false;
    out={p.result_ready_ns-p.result_source_ns,p.valid_ns-p.result_source_ns,
         p.valid_ns-p.result_ready_ns};
    return true;
}
inline uint64_t stale_count(const progress_sample& p) {
    return p.reject[MATCH_AGE-MATCH_GENERATION];
}
}
