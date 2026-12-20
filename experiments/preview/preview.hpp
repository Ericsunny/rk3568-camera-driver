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
#include "rate_control.hpp"
extern char **environ;
static void check5() {
    struct statvfs st{};
    MUST(!statvfs("/tmp", &st) && st.f_bavail * st.f_frsize > 180UL * 1024 * 1024);
    auto f = fopen("/sys/class/thermal/thermal_zone0/temp", "r");
    int t = 0;
    MUST(f && fscanf(f, "%d", &t) == 1 && t < 75000);
    fclose(f);
}
// Private inheritance keeps policy state out of the transport API.
struct Preview final : private preview_lab::RateControl {
    int fd = -1;
    pid_t child = 0;
    FILE *csv, *out;
    unsigned char *buf = new unsigned char[1024 * 1024];
    int emitted = 0, driver = 0, last_idr = -15, forced = -30;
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
        auto target = plan(i, fire || i - last_idr >= 15);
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
