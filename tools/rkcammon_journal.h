// Consume the existing recorder's service log without adding work to the frame path.
#pragma once

#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <fcntl.h>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

struct CameraLog {
    double detect_time = -1, ring_time = -1, detect_rate = -1, ring_rate = -1;
    unsigned hit = 0, accepted = 0, runtime = 0;
    unsigned long long ring_in = 0;

    void parse(const std::string &line, int recorder) {
        // short-monotonic: [  54.180811] host launch[1751]: payload
        double stamp;
        auto prefix = line.find("]: ");
        if (prefix == std::string::npos || recorder <= 0 ||
            std::sscanf(line.c_str(), "[ %lf]", &stamp) != 1 ||
            !std::isfinite(stamp) || stamp < 0) return;
        auto open = line.rfind('[', prefix);
        if (open == std::string::npos ||
            line.substr(open + 1, prefix - open - 1) != std::to_string(recorder)) return;
        const char *message = line.c_str() + prefix + 3;
        unsigned elapsed, hits, count;
        unsigned long long frames;
        if (std::sscanf(message, ">>> 检测统计 %us: 命中 %u/%u", &elapsed, &hits, &count) == 3 &&
            hits <= count && stamp > detect_time) {
            double dt = stamp - detect_time;
            // count covers only the latest logging window. Skip gaps and catch-up messages.
            detect_rate = detect_time >= 0 && dt >= 3 && dt <= 7 && elapsed > runtime &&
                          elapsed - runtime >= 3 && elapsed - runtime <= 7 ? count / dt : -1;
            detect_time = stamp;
            runtime = elapsed;
            hit = hits;
            accepted = count;
        } else if (std::sscanf(message, "rtsp-ring: in=%llu", &frames) == 1 && stamp > ring_time) {
            double dt = stamp - ring_time;
            ring_rate = ring_time >= 0 && dt >= 1 && dt <= 12 && frames >= ring_in
                      ? (frames - ring_in) / dt : -1;
            ring_time = stamp;
            ring_in = frames;
        }
    }
};

class JournalReader {
    pid_t child_ = -1;
    int fd_ = -1;
    std::string pending_;
public:
    explicit JournalReader(const std::string &unit) {
        int channel[2];
        if (pipe(channel) < 0) return;
        child_ = fork();
        if (child_ == 0) {
            close(channel[0]);
            if (dup2(channel[1], STDOUT_FILENO) < 0) _exit(126);
            close(channel[1]);
            int nullfd = open("/dev/null", O_WRONLY);
            if (nullfd >= 0) {
                dup2(nullfd, STDERR_FILENO);
                close(nullfd);
            }
            execlp("journalctl", "journalctl", "-b", "-u", unit.c_str(), "--no-pager",
                   "-o", "short-monotonic", "-n", "80", "-f", (char *)nullptr);
            _exit(127);
        }
        close(channel[1]);
        if (child_ > 0 && fcntl(channel[0], F_SETFL, O_NONBLOCK) == 0) fd_ = channel[0];
        else close(channel[0]);
    }
    JournalReader(const JournalReader &) = delete;
    JournalReader &operator=(const JournalReader &) = delete;
    ~JournalReader() {
        if (fd_ >= 0) close(fd_);
        if (child_ > 0) {
            kill(child_, SIGTERM);
            while (waitpid(child_, nullptr, 0) < 0 && errno == EINTR) {}
        }
    }
    bool drain(CameraLog &stats, int recorder) {
        char buf[4096];
        // Bound each refresh even if a different unit floods its journal.
        for (int n = 0; fd_ >= 0 && n < 16; ++n) {
            ssize_t size = read(fd_, buf, sizeof(buf));
            if (size < 0 && (errno == EAGAIN || errno == EINTR)) break;
            if (size <= 0) {
                close(fd_);
                fd_ = -1;
                break;
            }
            pending_.append(buf, static_cast<size_t>(size));
            size_t from = 0, end;
            while ((end = pending_.find('\n', from)) != std::string::npos) {
                stats.parse(pending_.substr(from, end - from), recorder);
                from = end + 1;
            }
            pending_.erase(0, from);
            if (pending_.size() > 16384) pending_.clear();
        }
        return fd_ >= 0;
    }
};
