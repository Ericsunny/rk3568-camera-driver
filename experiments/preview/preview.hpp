#pragma once
#include "rc_meta.hpp"
#include "feedback.h"
#include "policy.h"
#include <sys/socket.h>
#include <sys/wait.h>
#include <sys/statvfs.h>
#include <spawn.h>
#include <cerrno>
#include <string>
#include <cmath>
extern char **environ;
static void check5() {
    struct statvfs st{};
    MUST(!statvfs("/tmp", &st) && st.f_bavail * st.f_frsize > 180UL * 1024 * 1024);
    auto f = fopen("/sys/class/thermal/thermal_zone0/temp", "r");
    int t = 0;
    MUST(f && fscanf(f, "%d", &t) == 1 && t < 75000);
    fclose(f);
}
struct Profile {
    int kb, qp;
};
struct Controller {

    bool present[4] = {true, true, true, true};
    struct Client {
        int tier = 4, candidate = -1, votes = 0, last = -1, rate = 0, age = 0;
        long when = 0;
    } peer[4];
    Controller() {
        for (auto &x : peer)
            x.tier = 2;
    }
    void observe(Feedback r) {
        MUST(r.id >= 0 && r.id < 4);
        Client &c = peer[r.id];
        MUST(r.frame > c.last);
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
struct Preview {
    int fd = -1;
    pid_t child = 0;
    Controller ctl;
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
            MUST(r.id >= 0 && r.id < 4);
            ctl.present[r.id] = r.age_ms == -1;
            return;
        }
        ctl.observe(r);
        if (r.idr_wire && r.frame > last_key) {
            MUST(r.frame >= 0 && r.frame < 2048);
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
    FILE *csv, *out;
    unsigned char *buf = new unsigned char[1024 * 1024];
    int emitted = 0, driver = 0, last_idr = -15, forced = -30;
    bool rescue = false, want = false, isKey = false;
    Preview(std::string tag, int trace) {
        check5();
        csv = fopen((tag + ".ctrl.csv").c_str(), "wx");
        out = fopen((tag + ".src.264").c_str(), "wbx");
        MUST(csv && out);
        setvbuf(csv, nullptr, _IOLBF, 0);
        fputs("i,source_us,fast_ack,weak_ack,fast_rate,weak_rate,weak_age,kb,qp,change,cfg_us,send_"
              "ns,packet_ns,ret_ns,bytes,estimate,budget,last_key,last_wire,limit,pmax,strong_at,"
              "reported_qp,force_p,fast2_ack,fast2_rate,weak2_ack,weak2_rate,weak2_age\n",
              csv);
        int sv[2];
        MUST(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv));
        fd = sv[0];
        struct timeval tv{12, 0};
        MUST(!setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)));
        MUST(!setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)));
        posix_spawn_file_actions_t act;
        MUST(!posix_spawn_file_actions_init(&act));
        MUST(!posix_spawn_file_actions_adddup2(&act, sv[1], 3));
        if (sv[1] != 3)
            MUST(!posix_spawn_file_actions_addclose(&act, sv[1]));
        std::string t = std::to_string(trace);
        char name[] = PREVIEW_DIR "/viewer";
        char *av[] = {name, tag.data(), t.data(), nullptr};
        MUST(!posix_spawn(&child, name, &act, nullptr, av, environ));
        posix_spawn_file_actions_destroy(&act);
        close(sv[1]);
        char ok;
        MUST(recv(fd, &ok, 1, 0) == 1 && ok == 'R');
    }
    int encode(encoder_session &e, MppBuffer b, long source, long &s, long &p, long &r) {
        Feedback rep{};
        while (recv(fd, &rep, sizeof(rep), MSG_DONTWAIT) == sizeof(rep))
            feedback(rep);
        int i = emitted;
        if (i % 30 == 0)
            check5();
        bool fire = want && i - forced >= key_cooldown && i > 0 && i - last_idr < 15;
        isKey = fire || i - last_idr >= 15;
        if (isKey)
            want = false;
        auto target = choose(i);
        // Only the recovery key gets the emergency floor. Normal GOPs use J.
        target.qp = emergency_qp(target.qp, rescue, isKey);
        if (isKey)
            rescue = false;
        MUST(i < 2048);
        key_qp[i] = target.qp;
        bool change = prev.kb != target.kb || prev.qp != target.qp || lastP != pMax;
        long before = now_ns();
        if (change)
            configure(e, i, target.kb, target.qp == 8 ? 30 : 20, target.qp, pMax);
        lastP = pMax;
        long dt = (now_ns() - before) / 1000;
        prev = target;
        force_p = -1;
        if (fire) {
            auto rc = e.mpi->control(e.ctx, MPP_ENC_SET_IDR_FRAME, nullptr);
            fprintf(stderr, "force low i=%d rc=%d\n", i, (int)rc);
            MUST(rc == MPP_OK);
            forced = i;
        }
        int n = encode_packet(e, b, i, out, buf + sizeof(AccessUnit), s, p, r);
        auto d = buf + sizeof(AccessUnit);
        for (int j = 0; j + 4 < n; j++)
            if (!d[j] && !d[j + 1] && d[j + 2] == 1 && (d[j + 3] & 31) == 5) {
                last_idr = i;
                break;
            }
        AccessUnit h{i, n, driver, source};
        memcpy(buf, &h, sizeof h);
        MUST(send(fd, buf, sizeof h + n, MSG_NOSIGNAL) == (ssize_t)(sizeof h + n));
        fprintf(csv,
                "%d,%ld,%d,%d,%d,%d,%d,%d,%d,%d,%ld,%ld,%ld,%ld,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%"
                "d,%d,%d,%d\n",
                i, source, ctl.peer[0].last, ctl.peer[2].last, ctl.peer[0].rate, ctl.peer[2].rate,
                ctl.peer[2].age, target.kb, target.qp, change, dt, s, p, r, n, estimate, budget,
                last_key, last_wire, limit, pMax, strongAt, reported_qp, force_p, ctl.peer[1].last,
                ctl.peer[1].rate, ctl.peer[3].last, ctl.peer[3].rate, ctl.peer[3].age);
        ++emitted;
        return n;
    }
    ~Preview() {
        AccessUnit end{};
        MUST(send(fd, &end, sizeof end, MSG_NOSIGNAL) == sizeof end);
        Feedback rep{};
        while (recv(fd, &rep, sizeof rep, 0) == sizeof rep)
            feedback(rep);
        int status = -1;
        MUST(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
        MUST(emitted > 0);
        close(fd);
        delete[] buf;
        MUST(!fclose(csv) && !fclose(out));
    }
};
