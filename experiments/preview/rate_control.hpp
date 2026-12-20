#pragma once
#include "feedback.h"
#include "policy.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace preview_lab {
// Data arrives over a private socketpair, not from the RTSP client directly.
inline void require_valid(bool ok) {
    if (!ok)
        std::abort();
}
struct Profile {
    int kb, qp;
};
struct Controller {
    bool present[4] = {true, true, true, true};
    struct Client {
        int tier = 2, candidate = -1, votes = 0, last = -1, rate = 0, age = 0;
        long when = 0;
    } peer[4];
    void observe(Feedback r) {
        require_valid(r.id >= 0 && r.id < 4);
        Client &c = peer[r.id];
        require_valid(r.frame > c.last);
        c.last = r.frame;
        c.age = r.age_ms;
        if (!r.kbps)
            return;
        c.rate = r.kbps;
        int tier = c.rate < 525 ? 0 : c.rate < 690 ? 1 : c.rate < 980 ? 2 : c.rate < 1750 ? 3 : 4;
        if (tier < c.tier) {
            c.tier = tier;
            c.votes = 0;
            return;
        }
        if (tier == c.tier) {
            c.votes = 0;
            return;
        }
        if (c.age > 180) {
            c.votes = 0;
            return;
        }
        if (!c.votes || tier < c.candidate) {
            c.when = r.done_us;
            c.votes = 0;
            c.candidate = tier;
        }
        long dwell = c.candidate == 4 ? 2000000 : 350000;
        if (++c.votes >= 2 && r.done_us - c.when >= dwell) {
            c.tier = c.candidate;
            c.votes = 0;
        }
    }
    Profile pick() {
        int k = 4;
        for (int s = 0; s < 4; s++)
            if (present[s])
                k = std::min(k, peer[s].tier);
        const int kb[] = {440, 600, 800, 800, 800};
        const int cap[] = {36, 32, 32, 32, 8};
        return {kb[k], cap[k]};
    }
};
// One instance per low encoder, independent of transport and MPP.
struct RateControl {
    Controller ctl;
    bool rescue = false, want = false, isKey = false;
    Profile prev{800, 8};
    // IDR budget in interleaved RTP bytes. No access to receiver schedule.
    int key_qp[2048] = {}, last_key = -1, last_wire = 0, estimate = 0, budget = 0;
    void feedback(Feedback r) {
        if (r.id == -1) {
            want = true;
            rescue = rescue || r.frame == Q;
            return;
        }
        if (r.age_ms < 0) {
            require_valid(r.id >= 0 && r.id < 4);
            ctl.present[r.id] = r.age_ms == -1;
            return;
        }
        ctl.observe(r);
        if (r.idr_wire && r.frame > last_key) {
            require_valid(r.frame >= 0 && r.frame < 2048);
            last_key = r.frame;
            last_wire = r.idr_wire;
        }
    }
    int strongAt = -1, limit = 12000, lastP = 48, pMax = 48;
    Profile choose(int i) {
        Profile g = ctl.pick();
        int slower = 8000;
        for (int s = 0; s < 4; s++)
            if (ctl.present[s])
                slower = std::min(slower, ctl.peer[s].rate);
        estimate = slower > 0 ? slower : 600;
        bool strong = true;
        for (int s = 0; s < 4; s++)
            if (ctl.present[s])
                strong = strong && ctl.peer[s].tier == 4;
        if (!strong)
            strongAt = -1;
        else if (strongAt < 0)
            strongAt = i;
        limit = 12000;

        int rate = std::min(estimate, limit / 20);
        // 250 ms gap target minus frame period (67 ms) and 23 ms margin.
        budget = rate * 160 / 8;

        int floor = std::max(g.qp, 16);
        if (!isKey)
            return {g.kb, std::max(floor, prev.qp)};
        int qp = 32;
        if (last_key >= 0) {
            // Last complete IDR may be older than the previous GOP.
            double ratio = double(last_wire) / budget;
            int delta = int(std::lround(6 * std::log2(ratio)));
            if (ratio > 1.0)
                delta = std::max(1, delta);
            else if (ratio >= 0.84)
                delta = 0;
            qp = key_qp[last_key] + std::clamp(delta, -3, 7);
        }
        return {g.kb, std::clamp(qp, floor, 42)};
    }

    Profile plan(int index, bool force) {
        require_valid(index >= 0 && index < 2048);
        isKey = force;
        auto target = choose(index);
        target.qp = emergency_qp(target.qp, rescue, isKey);
        if (isKey)
            rescue = want = false;
        key_qp[index] = target.qp;
        return target;
    }
};
} // namespace preview_lab
