// Optional, scoped tracing for the RK3568 RGA2 driver and the evrec worker.
#pragma once
#include "rkcammon_phases.h"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <elf.h>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <poll.h>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace rk_timing {
using std::string;

struct Durations {
    double sum = 0, maximum = 0;
    unsigned count = 0;
    void add(double seconds) {
        sum += seconds;
        maximum = std::max(maximum, seconds);
        ++count;
    }
};

struct Window {
    Durations detect, infer;
    SplitTotals split;
    double rga_percent = -1;
    unsigned jobs = 0;
    bool valid = false;
};

class Events {
    double boundary_ = -1, rga_ = -1, prep_ = -1, infer_ = -1, busy_ = 0;
    bool gap_ = false, rga_gap_ = false, seen_job_ = false;
    Window w_;
    DetectionCall call_;
    int worker_ = 0;
    bool sched_ = false, driver_ = false;
public:
    void configure_split(int worker, bool sched, bool driver) {
        worker_ = worker;
        sched_ = sched;
        driver_ = driver;
    }
    void lost() {
        gap_ = true;
        rga_ = prep_ = infer_ = -1;
        call_ = {};
    }
    void event(double time, const string &name, int tid = -1) {
        if (worker_ > 0) call_.record(time, name, tid, worker_, sched_, driver_, w_.split);
        if (name == "rga2_dma_flush_range <-rga2_try_set_reg") {
            if (rga_ >= 0) rga_gap_ = true;
            rga_ = time;
        } else if (name.compare(0, 10, "rga2_irq <") == 0) {
            if (rga_ >= 0 && time >= rga_) {
                busy_ += time - rga_;
                ++w_.jobs;
                seen_job_ = true;
            } else rga_gap_ = true;
            rga_ = -1;
        } else if (name.compare(0, 8, "prep_in:") == 0) {
            prep_ = time;
            infer_ = -1;
        } else if (name.compare(0, 9, "infer_in:") == 0) {
            infer_ = time;
        } else if (name.compare(0, 10, "infer_out:") == 0) {
            if (infer_ >= 0 && time >= infer_) {
                w_.infer.add(time - infer_);
                if (prep_ >= 0 && prep_ <= infer_) w_.detect.add(time - prep_);
            }
            prep_ = infer_ = -1;
        }
    }
    Window finish(double end) {
        if (rga_ >= 0 && end >= rga_) {
            busy_ += end - rga_;
            rga_ = end;
        }
        double span = end - boundary_;
        w_.valid = boundary_ >= 0 && span > 0 && !gap_;
        if (w_.valid && seen_job_ && !rga_gap_ && busy_ >= 0 && busy_ <= span + 1e-8)
            w_.rga_percent = std::min(100.0, busy_ * 100 / span);
        Window result = w_;
        w_ = {};
        boundary_ = end;
        busy_ = 0;
        gap_ = rga_gap_ = false;
        return result;
    }
};

// Resolve from this process's actual ELF. Uprobes take a file offset, not st_value.
using Offsets = std::map<string, uint64_t>;
static bool symbol_offsets(const string &exe, Offsets &wanted) {
    std::ifstream f(exe, std::ios::binary | std::ios::ate);
    auto length = f.tellg();
    if (length <= 0) return false;
    auto get = [&](uint64_t off, void *to, size_t bytes) {
        if (off > uint64_t(length) || bytes > uint64_t(length) - off) return false;
        f.seekg(off);
        return bool(f.read(static_cast<char *>(to), bytes));
    };
    Elf64_Ehdr eh{};
    if (!get(0, &eh, sizeof(eh)) || std::memcmp(eh.e_ident, ELFMAG, SELFMAG) ||
        eh.e_ident[EI_CLASS] != ELFCLASS64 || eh.e_ident[EI_DATA] != ELFDATA2LSB ||
        eh.e_machine != EM_AARCH64 || eh.e_shentsize != sizeof(Elf64_Shdr)) return false;
    std::vector<Elf64_Shdr> sh(eh.e_shnum);
    if (sh.empty() || !get(eh.e_shoff, sh.data(), sh.size() * sizeof(sh[0]))) return false;
    for (const auto &table : sh) {
        if ((table.sh_type != SHT_SYMTAB && table.sh_type != SHT_DYNSYM) || table.sh_link >= sh.size() ||
            table.sh_entsize != sizeof(Elf64_Sym) || table.sh_size > (16u << 20) ||
            table.sh_size % sizeof(Elf64_Sym)) continue;
        const auto &str = sh[table.sh_link];
        if (str.sh_type != SHT_STRTAB || !str.sh_size || str.sh_size > (16u << 20)) continue;
        std::vector<char> names(str.sh_size + 1);
        std::vector<Elf64_Sym> symbols(table.sh_size / sizeof(Elf64_Sym));
        if (!get(str.sh_offset, names.data(), str.sh_size) ||
            !get(table.sh_offset, symbols.data(), table.sh_size)) return false;
        for (const auto &sym : symbols) {
            if (ELF64_ST_TYPE(sym.st_info) != STT_FUNC || sym.st_shndx >= sh.size() ||
                sym.st_name >= str.sh_size) continue;
            const auto &code = sh[sym.st_shndx];
            if (!(code.sh_flags & SHF_EXECINSTR) || code.sh_type != SHT_PROGBITS ||
                sym.st_value < code.sh_addr || sym.st_value - code.sh_addr >= code.sh_size) continue;
            uint64_t off = code.sh_offset + (sym.st_value - code.sh_addr);
            if (off >= uint64_t(length)) continue;
            const char *name = names.data() + sym.st_name;
            auto entry = wanted.find(name);
            if (entry != wanted.end()) entry->second = off;
        }
    }
    return true;
}

static string runtime_image(int pid) {
    string proc = "/proc/" + std::to_string(pid), line;
    std::ifstream maps(proc + "/maps");
    while (std::getline(maps, line)) {
        std::istringstream fields(line);
        string range, mode, offset, device, path;
        unsigned long long inode;
        if (!(fields >> range >> mode >> offset >> device >> inode) || mode.size() < 3 || mode[2] != 'x') continue;
        std::getline(fields >> std::ws, path);
        if (path.empty() || path.front() != '/') continue;
        string name = path.substr(path.rfind('/') + 1);
        if (name.size() >= 10 && name.compare(name.size() - 10, 10, " (deleted)") == 0)
            name.resize(name.size() - 10);
        if (name != "librknnrt.so" && name.find("librknnrt.so.") != 0) continue;
        unsigned dev_major, dev_minor;
        if (std::sscanf(device.c_str(), "%x:%x", &dev_major, &dev_minor) != 2) continue;
        for (const auto &file : {proc + "/root" + path, proc + "/map_files/" + range}) {
            struct stat st{};
            if (stat(file.c_str(), &st) == 0 && st.st_ino == inode &&
                major(st.st_dev) == dev_major && minor(st.st_dev) == dev_minor) return file;
        }
    }
    return {};
}

static bool put(const string &path, const string &line, bool append = false) {
    int fd = open(path.c_str(), O_WRONLY | O_CLOEXEC | (append ? O_APPEND : O_TRUNC));
    if (fd < 0) return false;
    string data = line + "\n";
    ssize_t written;
    do { written = write(fd, data.data(), data.size()); } while (written < 0 && errno == EINTR);
    close(fd);
    return written == static_cast<ssize_t>(data.size());
}

class Session {
    string root_, dir_, group_, pending_;
    int pipe_ = -1, lifetime_ = -1;
    pid_t guard_ = -1;
    Events events_;
    void cleanup() const {
        put(dir_ + "/tracing_on", "0");
        put(dir_ + "/current_tracer", "nop");
        if (access((dir_ + "/events/" + group_).c_str(), F_OK) == 0)
            put(dir_ + "/events/" + group_ + "/enable", "0");
        if (rmdir(dir_.c_str()) < 0 && errno != ENOENT)
            std::fprintf(stderr, "rkcammon: could not remove %s: %s\n", dir_.c_str(), strerror(errno));
        for (const char *name : {"prep_in", "infer_in", "infer_out", "run_in", "run_out",
                                 "get_in", "get_out", "release_in"}) {
            if (access((root_ + "/events/" + group_ + "/" + name).c_str(), F_OK) == 0 &&
                !put(root_ + "/uprobe_events", "-:" + group_ + "/" + name, true))
                std::fprintf(stderr, "rkcammon: could not remove probe %s/%s\n", group_.c_str(), name);
        }
    }
    bool prepare() {
        root_ = access("/sys/kernel/tracing/instances", F_OK) == 0 ?
                "/sys/kernel/tracing" : "/sys/kernel/debug/tracing";
        string pattern = root_ + "/instances/rkcammon_XXXXXX";
        if (!mkdtemp(&pattern[0])) return false;
        dir_ = pattern;
        group_ = dir_.substr(dir_.rfind('/') + 1);
        if (access((root_ + "/events/" + group_).c_str(), F_OK) == 0) {
            rmdir(dir_.c_str());
            return false;
        }
        // The guard holds no tracing descriptors. EOF also cleans up after SIGKILL
        // of the monitor. Each monitor owns its random instance and event group.
        int keep[2];
        if (pipe2(keep, O_CLOEXEC) < 0) { rmdir(dir_.c_str()); return false; }
        guard_ = fork();
        if (guard_ == 0) {
            setpgid(0, 0);
            close(keep[1]);
            char byte;
            while (read(keep[0], &byte, 1) < 0 && errno == EINTR) {}
            cleanup();
            _exit(0);
        }
        close(keep[0]);
        if (guard_ < 0) { close(keep[1]); rmdir(dir_.c_str()); return false; }
        lifetime_ = keep[1];
        return put(dir_ + "/tracing_on", "0") && put(dir_ + "/trace_clock", "mono") &&
               put(dir_ + "/buffer_size_kb", "128") && put(dir_ + "/options/context-info", "1") &&
               put(dir_ + "/options/sym-offset", "0") && put(dir_ + "/options/print-parent", "1");
    }
    bool probe(int pid, const string &exe, const char *name, uint64_t offset, bool ret, bool value = false) {
        if (!offset) return false;
        std::ostringstream spec;
        spec << (ret ? "r:" : "p:") << group_ << '/' << name << ' ' << exe << ":0x" << std::hex << offset;
        if (value) spec << " ret=$retval:s32";
        string base = dir_ + "/events/" + group_ + "/" + name;
        return put(root_ + "/uprobe_events", spec.str(), true) &&
               put(base + "/filter", "common_pid == " + std::to_string(pid)) && put(base + "/enable", "1");
    }
    bool filtered_event(const string &event, const string &filter) {
        string base = dir_ + "/events/" + event;
        return put(base + "/filter", filter) && put(base + "/enable", "1");
    }
    void start_split(int pid) {
        string image = runtime_image(pid);
        Offsets api{{"rknn_run", 0}, {"rknn_outputs_get", 0}, {"rknn_outputs_release", 0}};
        if (image.empty() || !symbol_offsets(image, api)) return;
        split = probe(pid, image, "run_in", api["rknn_run"], false) &&
                probe(pid, image, "run_out", api["rknn_run"], true, true) &&
                probe(pid, image, "get_in", api["rknn_outputs_get"], false) &&
                probe(pid, image, "get_out", api["rknn_outputs_get"], true, true) &&
                probe(pid, image, "release_in", api["rknn_outputs_release"], false);
        if (!split) return;
        string id = std::to_string(pid);
        bool sched = filtered_event("sched/sched_switch", "prev_pid == " + id + " || next_pid == " + id);
        bool driver = sched && filtered_event("sched/sched_wakeup", "pid == " + id) &&
                      filtered_event("raw_syscalls/sys_exit", "common_pid == " + id + " && id == " + std::to_string(SYS_ioctl)) &&
                      put(dir_ + "/set_ftrace_filter", "rknpu_submit_ioctl", rga) &&
                      (rga || put(dir_ + "/current_tracer", "function"));
        events_.configure_split(pid, sched, driver);
    }
public:
    bool rga = false, infer = false, prep = false, split = false;
    string status = "timing unavailable";
    Session() = default;
    Session(const Session &) = delete;
    Session &operator=(const Session &) = delete;
    ~Session() { close_session(); }
    void close_session() {
        if (pipe_ >= 0) close(pipe_);
        if (lifetime_ >= 0) close(lifetime_);
        if (guard_ > 0) while (waitpid(guard_, nullptr, 0) < 0 && errno == EINTR) {}
        pipe_ = lifetime_ = guard_ = -1;
        rga = infer = prep = split = false;
        pending_.clear();
        events_ = {};
    }
    void start(int pid, const string &exe_path, bool need_rga) {
        close_session();
        if (!prepare()) {
            status = "private tracefs unavailable";
            close_session();
            return;
        }
        if (need_rga)
            rga = put(dir_ + "/set_ftrace_filter", "rga2_dma_flush_range") &&
                  put(dir_ + "/set_ftrace_filter", "rga2_irq", true) &&
                  put(dir_ + "/current_tracer", "function");
        Offsets worker{{"npu_infer", 0}, {"rga_scale_to", 0}};
        if (pid > 0 && symbol_offsets(exe_path, worker)) {
            uint64_t net = worker["npu_infer"];
            if (probe(pid, exe_path, "infer_in", net, false)) {
                infer = probe(pid, exe_path, "infer_out", net, true, true);
                if (infer) start_split(pid);
                else infer = probe(pid, exe_path, "infer_out", net, true);
            }
            prep = infer && probe(pid, exe_path, "prep_in", worker["rga_scale_to"], false);
        }
        if ((rga || infer) && put(dir_ + "/tracing_on", "1"))
            pipe_ = open((dir_ + "/trace_pipe").c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (pipe_ < 0) {
            status = "trace hooks unavailable";
            close_session();
        } else status = "collecting";
    }
    Window sample() {
        if (pipe_ < 0) return {};
        // Delimit the sample on the same clock as all the kernel events. A marker id
        // prevents a delayed marker from a timed-out refresh publishing an old window.
        string token = "rkcammon_" + std::to_string(++serial_);
        if (!put(dir_ + "/trace_marker", token)) return {};
        return consume(token);
    }
    void drain() {
        if (pipe_ >= 0) consume({});
    }
private:
    Window consume(const string &token) {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(token.empty() ? 80 : 250);
        while (std::chrono::steady_clock::now() < deadline) {
            size_t offset = 0, end;
            while ((end = pending_.find('\n', offset)) != string::npos) {
                string line = pending_.substr(offset, end - offset);
                offset = end + 1;
                if (line.find("LOST") != string::npos) events_.lost();
                auto cpu = line.find(" [");
                if (cpu == string::npos) continue;
                auto sep = line.find(": ", cpu);
                if (sep == string::npos) continue;
                auto space = line.rfind(' ', sep);
                if (space == string::npos) continue;
                char *last;
                double t = std::strtod(line.c_str() + space + 1, &last);
                if (last != line.c_str() + sep || !std::isfinite(t)) continue;
                string name = line.substr(sep + 2);
                if (name.compare(0, 20, "tracing_mark_write: ") == 0) {
                    Window w = events_.finish(t);
                    if (name.substr(20) == token) {
                        pending_.erase(0, offset);
                        return w;
                    }
                } else {
                    auto pid_end = line.find_last_not_of(' ', cpu);
                    auto dash = line.rfind('-', pid_end);
                    int tid = -1;
                    if (dash != string::npos) {
                        long id = std::strtol(line.c_str() + dash + 1, &last, 10);
                        if (last == line.c_str() + pid_end + 1) tid = static_cast<int>(id);
                    }
                    events_.event(t, name, tid);
                }
            }
            pending_.erase(0, offset);
            char chunk[8192];
            ssize_t n = read(pipe_, chunk, sizeof(chunk));
            if (n > 0) { pending_.append(chunk, size_t(n)); continue; }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && errno == EAGAIN && token.empty()) return {};
            if (n == 0 || errno != EAGAIN) break;
            pollfd pfd{pipe_, POLLIN, 0};
            poll(&pfd, 1, 10);
        }
        events_.lost();
        return {};
    }
    unsigned long serial_ = 0;
};
} // namespace rk_timing
