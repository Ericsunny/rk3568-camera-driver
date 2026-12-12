#pragma once
#include "../../src/health/evrec_memstats.h"
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <iomanip>
#include <sstream>
#include <string>

namespace rk_memmon {
class Reader {
    int pid = 0, fd = -1;
    uint64_t birth = 0, retry_ns = 0;
    uint64_t previous_gen = 0, previous_ns = 0, previous_in = 0, previous_out = 0;
    static int find_queue(const std::string &proc) {
        DIR *dir = opendir((proc + "/fd").c_str());
        if (!dir) return -1;
        int found = -1;
        while (dirent *ent = readdir(dir)) {
            char name[96];
            ssize_t n = readlinkat(dirfd(dir), ent->d_name, name, sizeof(name));
            if (n <= 0 || std::string(name, n) != "/memfd:" EVW_MEMFD " (deleted)") continue;
            found = openat(dirfd(dir), ent->d_name, O_RDONLY | O_CLOEXEC);
            struct stat st{};
            if (found >= 0 && !fstat(found, &st) && st.st_size == sizeof(evw_live)) break;
            if (found >= 0) close(found);
            found = -1;
        }
        closedir(dir);
        return found;
    }
    bool snapshot(evw_live &s) const {
        for (int attempt = 0; attempt < 4; ++attempt) {
            uint64_t before, after;
            if (pread(fd,&before,sizeof(before),0) != sizeof(before) ||
                pread(fd,&s,sizeof(s),0) != sizeof(s) ||
                pread(fd,&after,sizeof(after),0) != sizeof(after)) return false;
            if (!(before & 1) && before == s.seq && before == after && s.version == 1) return true;
        }
        return false;
    }
public:
    ~Reader() { if (fd >= 0) close(fd); }
    std::string sample(int recorder, uint64_t start) {
        if (recorder != pid || start != birth) {
            if (fd >= 0) close(fd);
            fd = -1;
            pid = recorder;
            birth = start;
            retry_ns = 0;
            previous_gen = previous_ns = 0;
        }
        if (!pid) return "Event queue  n/a (no recorder)\n";
        std::string proc = "/proc/" + std::to_string(pid);
        if (fd < 0 && evw_ns() >= retry_ns) {
            fd = find_queue(proc);
            retry_ns = evw_ns() + 5000000000ULL;
        }
        if (fd < 0) return "Event queue  n/a (recorder telemetry unavailable)\n";
        evw_live s{};
        if (!snapshot(s)) return "Event queue  n/a (unstable snapshot)\n";
        if (s.phase == EVW_IDLE) return "Event queue  idle (no event yet)\n";
        const char *phase[] = {"idle","writing","draining","drained","failed"};
        if (s.phase >= sizeof(phase)/sizeof(*phase)) return "Event queue  n/a (phase)\n";
        evw_kernel_stats k = s.last;
        bool have = s.saved;
        if (s.kernel_fd >= 0) {
            auto path = proc + "/fdinfo/" + std::to_string(s.kernel_fd);
            have = evw_read_kernel(path.c_str(), &k);
            evw_live check{};
            if (!snapshot(check) || s.generation != check.generation || s.tid != check.tid)
                return "Event queue  n/a (writer changed)\n";
            if (check.saved) { k = check.last; have = true; }
        }
        const auto now = evw_ns();
        auto age = [now](uint64_t t) { return t && t < now ? (now-t)/1e6 : 0.0; };
        std::ostringstream out;
        out << std::fixed << std::setprecision(2)
            << "Event queue  " << phase[s.phase] << " tid=" << s.tid << " gen_ns=" << s.generation
            << " waiting=" << s.waiting << " bytes=" << s.waiting_bytes << " peak_B=" << s.peak
            << " oldest_ms=" << age(s.oldest_ns) << " in_B=" << s.in_bytes << " done_B=" << s.out_bytes
            << " max_wait_ms=" << s.max_wait_ns/1e6 << " max_wait_enqueue_ns=" << s.max_wait_enqueue_ns
            << " capacity_B=" << s.byte_limit << " capacity_pkts=" << s.packet_limit
            << " full_rejects=" << s.capacity_rejects << " writer_failed=" << s.errors;
        if (s.generation == previous_gen && now > previous_ns &&
            s.in_bytes >= previous_in && s.out_bytes >= previous_out) {
            double dt = (now-previous_ns)/1e9;
            out << " in_KiB/s=" << (s.in_bytes-previous_in)/1024.0/dt
                << " done_KiB/s=" << (s.out_bytes-previous_out)/1024.0/dt;
        }
        previous_gen = s.generation;
        previous_ns = now;
        previous_in = s.in_bytes;
        previous_out = s.out_bytes;
        out << '\n' << "Event writer  consume_ms=" << age(s.consume_start)
            << " fwrite_active_ms=" << age(s.io_start) << " fwrite_max_ms=" << s.io_max_ns/1e6
            << " write_start_ns=" << s.io_start << " max_write_start_ns=" << s.io_max_start
            << " oldest_enqueue_ns=" << s.oldest_ns << '\n';
        if (s.io_start && s.waiting && s.oldest_ns >= s.io_start)
            out << "Event order  video fwrite already active "
                << (s.oldest_ns-s.io_start)/1e6 << " ms before oldest waiting packet\n";
        if (!have || k.tid != s.tid) out << "Writer memory  n/a (kernel observer unavailable)\n";
        else out << "Writer memory  reclaim_n=" << k.reclaim_count << " memcg_n=" << k.memcg_count
                 << " first_reclaim_ns=" << k.first_reclaim << " total_ms=" << k.reclaim_ns/1e6
                 << " max_ms=" << k.reclaim_max_ns/1e6 << " pages=" << k.pages
                 << " active_ms=" << age(k.reclaim_start) << " unpaired=" << k.unpaired
                 << " dirty_checks=" << k.decisions << " throttle_n=" << k.positive
                 << " requested_ms=" << k.requested_ms << " first_throttle_ns=" << k.first_positive << '\n';
        return out.str();
    }
};
}
