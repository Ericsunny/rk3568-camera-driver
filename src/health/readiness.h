#pragma once
#include "status.h"
#include "../detect/result_match.h"
#include "../storage/volume.h"
#include <sstream>
#include <string>

namespace readiness {
using status_v2::Snapshot;
inline bool recent(uint64_t t, uint64_t now, uint64_t limit) {
    return t && t<=now && now-t<=limit;
}
inline bool usable(const Snapshot& s,pid_t owner,uint64_t now) {
    const auto& f=s.frame;
    return status_v2::valid(s,owner) && !s.closing && !s.admission && s.recorder>0 &&
        f.phase==CAPTURING && f.preroll_ready==1 && f.epoch && f.generation &&
        f.health==DETECT_OK && f.accepted && !f.admission && f.volume_state==VOL_READY &&
        f.complete_ns<=f.sent_ns && f.valid_ns<=f.sent_ns &&
        f.free_mb>=VOL_LIMIT_MB && recent(f.volume_sample_ms,now/1000000,2*VOL_INTERVAL_MS) &&
        recent(f.complete_ns,now,1500000000) && recent(f.valid_ns,now,1500000000) &&
        !f.encoder_failures && !f.return_failures && !f.packet_alloc_failures && !f.failed;
}
inline bool advancing(const Snapshot& a,const Snapshot& b) {
    return a.owner==b.owner && a.instance==b.instance && a.recorder==b.recorder &&
        a.frame.epoch==b.frame.epoch && a.frame.generation==b.frame.generation &&
        a.frame.gaps==b.frame.gaps && b.frame.completed>a.frame.completed &&
        b.frame.accepted>a.frame.accepted && b.frame.valid_ns>a.frame.valid_ns;
}
// FFmpeg 4.2 synthesizes the first timestamp. Verify the remaining 29 steps.
inline bool cadence(const std::string& text) {
    std::istringstream in(text);
    std::string row;
    int n=0;
    long long last=0;
    while (std::getline(in,row)) {
        if (row.empty() || row[0]=='#') continue;
        std::istringstream r(row);
        int index; char sep;
        long long dts,pts;
        if (!(r>>index>>sep) || index!=0 || sep!=',' || !(r>>dts>>sep) || sep!=',' ||
            !(r>>pts>>sep) || sep!=',' || pts < -10000000000LL || pts>10000000000LL) return false;
        if (n>=2 && (pts-last<2850 || pts-last>3150)) return false;
        last=pts;
        ++n;
    }
    return n==31;
}
}
