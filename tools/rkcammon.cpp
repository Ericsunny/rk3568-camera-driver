// Terminal monitor for the RK3568 entrance camera service.
#include "rkcammon_journal.h"
#include "rkcammon_rtsp.h"
#include "rkcammon_timing.h"
#include <algorithm>
#include <cctype>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <glob.h>
#include <iomanip>
#include <iostream>
#include <map>
#include <sstream>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <time.h>
#include <vector>

using std::string;
using U64 = unsigned long long;
static const string na = "n/a";
static volatile sig_atomic_t stopped;
static void stop(int) { stopped = 1; }

static double monotonic() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static string fixed(double value, int digits = 1) {
    std::ostringstream out;
    out << std::fixed << std::setprecision(digits) << value;
    return out.str();
}

static string measure(double value, const string &unit) { return value >= 0 ? fixed(value) + unit : na; }

static string first_line(const string &path) {
    std::ifstream in(path);
    string line;
    std::getline(in, line);
    return line;
}

static std::vector<string> paths(const string &pattern) {
    glob_t matches{};
    std::vector<string> result;
    if (glob(pattern.c_str(), 0, nullptr, &matches) == 0)
        for (size_t i = 0; i < matches.gl_pathc; ++i) result.emplace_back(matches.gl_pathv[i]);
    globfree(&matches);
    return result;
}

struct Cpu { U64 busy = 0, total = 0; };
using Cpus = std::map<string, Cpu>;
static Cpus read_cpus() {
    Cpus result;
    std::ifstream in("/proc/stat");
    string line;
    while (std::getline(in, line) && line.compare(0, 3, "cpu") == 0) {
        std::istringstream row(line);
        string name;
        U64 user, nice, system, idle, wait = 0, irq = 0, softirq = 0, steal = 0;
        if (!(row >> name >> user >> nice >> system >> idle)) continue;
        row >> wait >> irq >> softirq >> steal;
        U64 busy = user + nice + system + irq + softirq + steal;
        result[name] = {busy, busy + idle + wait}; // guest ticks are included in user/nice.
    }
    return result;
}

struct Process {
    int pid = 0;
    U64 start = 0, ticks = 0;
    long rss_pages = -1;
    string side_csv;
    bool same(const Process &other) const { return pid && pid == other.pid && start == other.start; }
};
struct Service { Process recorder, worker; };

static bool read_process(int pid, Process &p) {
    string stat = first_line("/proc/" + std::to_string(pid) + "/stat");
    size_t close = stat.rfind(')');
    if (close == string::npos) return false;
    std::istringstream fields(stat.substr(close + 1));
    string unused;
    U64 user = 0, system = 0;
    for (int field = 3; field <= 24; ++field) {
        switch (field) {
        case 14: fields >> user; break;
        case 15: fields >> system; break;
        case 22: fields >> p.start; break;
        case 24: fields >> p.rss_pages; break;
        default: fields >> unused;
        }
    }
    if (!fields) return false;
    p.pid = pid;
    p.ticks = user + system;
    return true;
}

static Service read_service(const string &unit) {
    Service service;
    for (const char *base : {"/sys/fs/cgroup/system.slice/", "/sys/fs/cgroup/systemd/system.slice/"}) {
        std::ifstream members(string(base) + unit + "/cgroup.procs");
        if (!members) continue;
        int pid;
        while (members >> pid) {
            string proc = "/proc/" + std::to_string(pid);
            std::ifstream cmd(proc + "/cmdline");
            string exe, arg;
            if (!std::getline(cmd, exe, '\0') || exe.substr(exe.rfind('/') + 1) != "evrec") continue;
            Process p;
            if (!read_process(pid, p)) continue;
            std::getline(cmd, arg, '\0');
            if (arg == "--selfpath-worker") {
                service.worker = p;
                continue;
            }
            do {
                if (arg == "--frame-metrics" && std::getline(cmd, arg, '\0') && !arg.empty())
                    p.side_csv = proc + (arg[0] == '/' ? "/root" : "/cwd/") + arg + ".side.csv";
            } while (std::getline(cmd, arg, '\0'));
            service.recorder = p;
        }
        break;
    }
    return service;
}

struct IspPath { U64 frame = 0, loss = 0; };
using Isp = std::map<string, IspPath>;
static Isp read_isp() {
    Isp result;
    std::ifstream in("/proc/rkisp-vir0");
    string line;
    while (std::getline(in, line)) {
        std::istringstream fields(line);
        string kind, name;
        fields >> kind >> name;
        if (kind != "Output" || (name != "rkisp_mainpath" && name != "rkisp_selfpath")) continue;
        size_t f = line.find("(frame:"), l = line.find("frameloss:");
        IspPath p;
        if (f != string::npos && l != string::npos &&
            std::sscanf(line.c_str() + f, "(frame:%llu", &p.frame) == 1 &&
            std::sscanf(line.c_str() + l, "frameloss:%llu", &p.loss) == 1) {
            result[name] = p;
        }
    }
    return result;
}

static string rga_load() {
    for (const char *path : {"/sys/kernel/debug/rkrga/load", "/proc/rkrga/load"}) {
        std::ifstream in(path);
        string line, scheduler, result;
        while (std::getline(in, line)) {
            if (line.find("scheduler[") == 0) scheduler = line;
            auto pos = line.find("load =");
            if (pos == string::npos) continue;
            std::istringstream value(line.substr(pos + 6));
            int load;
            if (value >> load && load >= 0 && load <= 100) {
                if (!result.empty()) result += "  ";
                result += scheduler + " " + std::to_string(load) + "%";
            }
        }
        if (!result.empty()) return result;
    }
    return {};
}

static string temperatures() {
    string result;
    for (const auto &zone : paths("/sys/class/thermal/thermal_zone[0-9]*")) {
        long mc;
        if (!(std::ifstream(zone + "/temp") >> mc)) continue;
        string type = first_line(zone + "/type");
        if (type.empty()) type = zone.substr(zone.rfind('/') + 1);
        if (!result.empty()) result += "  ";
        result += type + " " + fixed(mc / 1000.0) + " C";
    }
    return result.empty() ? na : result;
}

// The recorder line-buffers side.csv. Read only the tail of its current trace.
static string detection_age(const string &path, double now) {
    if (path.empty()) return "n/a (frame trace off)";
    int fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return "n/a (trace unreadable)";
    char buf[8192];
    struct stat st{};
    ssize_t len = -1;
    off_t offset = 0;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
        offset = std::max<off_t>(0, st.st_size - static_cast<off_t>(sizeof(buf)));
        len = pread(fd, buf, sizeof(buf), offset);
    }
    close(fd);
    if (len <= 0) return na;
    string tail(buf, static_cast<size_t>(len));
    size_t end = tail.rfind('\n');
    if (end == string::npos) return na;
    std::istringstream lines(tail.substr(0, end));
    string line, answer = "n/a (no recent accepted result)";
    if (offset) std::getline(lines, line); // first line may be partial
    while (std::getline(lines, line)) {
        unsigned gen, packet, seq, epoch, frame;
        U64 source, apply, ready;
        int hit;
        double score;
        char status[24];
        if (std::sscanf(line.c_str(), "%u,%u,%u,%llu,%u,%u,%llu,%d,%lf,%23[^,],%llu",
                        &gen, &packet, &seq, &source, &epoch, &frame, &apply, &hit,
                        &score, status, &ready) != 11 || std::strcmp(status, "accepted") ||
            gen != packet || !source || source > ready || ready > apply) continue;
        double age = now - apply * 1e-9;
        if (age < -0.05 || age > 2) continue;
        answer = "src->ready " + fixed((ready - source) / 1e6) +
                 " ms  src->accept " + fixed((apply - source) / 1e6) + " ms";
    }
    return answer;
}

static string process_row(const Process &p, const Process &old, double dt, long hz, long page) {
    if (!p.pid) return na;
    double cpu = -1;
    if (p.same(old) && p.ticks >= old.ticks && dt > 0 && hz > 0)
        cpu = 100.0 * (p.ticks - old.ticks) / hz / dt;
    return "pid " + std::to_string(p.pid) + "  cpu " + measure(cpu, "%") + "  rss " +
           (page > 0 && p.rss_pages >= 0 ? fixed(p.rss_pages * (page / 1048576.0)) : na) + " MiB";
}

struct Sample {
    Service service;
    Cpus cpus;
    Isp isp;
    double time = 0;
};

static void render(std::ostream &out, const Sample &s, const Sample &old, const CameraLog &log,
                   bool journal, const string &unit, const string &kernel, long hz, long page,
                   const string &native_rga, const rk_timing::Session &timing, const rk_timing::Window &window,
                   const string &rtsp) {
    double dt = s.time - old.time;
    out << "rkcammon | " << unit << " | " << kernel << " | mono " << fixed(s.time) << " s\n";
    out << "\nCPU busy";
    if (s.cpus.empty()) out << "  n/a";
    for (const auto &entry : s.cpus) {
        auto prev = old.cpus.find(entry.first);
        const Cpu &c = entry.second;
        double pct = -1;
        if (prev != old.cpus.end() && c.total > prev->second.total && c.busy >= prev->second.busy) {
            U64 busy = c.busy - prev->second.busy, total = c.total - prev->second.total;
            if (busy <= total) pct = 100.0 * busy / total;
        }
        out << "  " << (entry.first == "cpu" ? "all" : entry.first.substr(3)) << ' ' << measure(pct, "%");
    }
    out << "\nRecorder   " << process_row(s.service.recorder, old.service.recorder, dt, hz, page)
        << "\nDetector   " << process_row(s.service.worker, old.service.worker, dt, hz, page) << '\n';
    string npu = first_line("/sys/kernel/debug/rknpu/load");
    long freq;
    out << "NPU        " << (npu.empty() ? na : npu);
    if (std::ifstream("/sys/class/devfreq/fde40000.npu/cur_freq") >> freq)
        out << "  " << freq / 1000000 << " MHz";
    out << "\nRGA        ";
    if (!native_rga.empty()) out << native_rga;
    else if (timing.rga && window.rga_percent >= 0)
        out << fixed(window.rga_percent, 2) << "% driver busy est.  jobs " << window.jobs;
    else out << "n/a (no load counter; " << (timing.status == "collecting" ?
                 (timing.rga ? "waiting for paired RGA jobs" : "RGA2 hooks unavailable") : timing.status) << ')';
    out << "\nThermal    " << temperatures() << "\n\n";
    for (const char *path : {"rkisp_mainpath", "rkisp_selfpath"}) {
        out << path << "  ";
        auto curr = s.isp.find(path), prev = old.isp.find(path);
        if (curr == s.isp.end()) { out << "n/a\n"; continue; }
        const IspPath &b = curr->second;
        double fps = -1;
        if (prev != old.isp.end() && b.frame >= prev->second.frame &&
            b.loss >= prev->second.loss && s.service.recorder.same(old.service.recorder) && dt > 0)
            fps = (b.frame - prev->second.frame) / dt;
        out << "source " << measure(fps, " fps") << "  seq " << b.frame << "  driver loss " << b.loss << '\n';
    }
    auto recent = [&](double stamp) {
        return journal && stamp >= 0 && stamp <= s.time + 0.05 && s.time - stamp <= 12;
    };
    out << "H.264 ring input  " << measure(recent(log.ring_time) ? log.ring_rate : -1, " fps") << '\n';
    out << rtsp;
    out << "Detection  ";
    if (recent(log.detect_time)) {
        out << measure(log.detect_rate, " accepted/s") << "  hits " << log.hit << '/' << log.accepted
            << "  (log age " << fixed(std::max(0.0, s.time - log.detect_time)) << " s)";
    } else out << (journal ? "n/a (waiting for recent recorder stats)" : "n/a (journal unavailable)");
    out << "\nDetect ms  ";
    if (timing.infer && window.valid && window.infer.count) {
        if (timing.prep && window.detect.count)
            out << "prep->result avg " << fixed(1000 * window.detect.sum / window.detect.count)
                << " max " << fixed(1000 * window.detect.maximum) << " (n=" << window.detect.count << ")  ";
        out << "infer+post avg " << fixed(1000 * window.infer.sum / window.infer.count)
            << " (n=" << window.infer.count << ')';
    } else out << "n/a (" << (timing.infer ? "waiting for complete calls" :
                               timing.status == "collecting" ? "worker symbol/probe unavailable" : timing.status) << ')';
    if (timing.status != "basic mode") {
        const auto &p = window.split;
        auto mean_ms = [&](double sum, unsigned n) {
            return window.valid && n ? fixed(1000 * sum / n, 2) : string("n/a");
        };
        out << "\nRKNN ms    run " << mean_ms(p.run, p.calls) << "  get " << mean_ms(p.get, p.calls)
            << "  post wall " << mean_ms(p.post, p.calls) << "  other " << mean_ms(p.other, p.calls);
        if (window.valid && p.calls) out << "  (n=" << p.calls << ')';
        else out << (timing.split ? "  (waiting for complete calls)" : "  (split probes unavailable)");
        out << "\nNPU wait   " << mean_ms(p.run_sleep + p.get_sleep, p.wait_calls) << " ms"
            << "  (run " << mean_ms(p.run_sleep, p.wait_calls) << " + get " << mean_ms(p.get_sleep, p.wait_calls)
            << ", n=" << (window.valid ? p.wait_calls : 0) << ')';
        out << "\nCPU post   " << mean_ms(p.post_cpu, p.cpu_calls) << " ms on-CPU est."
            << "  (n=" << (window.valid ? p.cpu_calls : 0) << ')';
    }
    out << "\nResult age " << detection_age(s.service.recorder.side_csv, monotonic()) << '\n';
}

int main(int argc, char **argv) {
    string unit = "entrance30.service";
    int count = 0, interval = 1;
    bool live_timing = true;
    const char *usage = "Usage: rkcammon [--unit NAME.service] [--interval SEC] [--count N] [--basic]\n"
                        "Refresh every 1..60 seconds. Ctrl-C to stop. --count limits snapshots.\n"
                        "Live worker/RGA2 timing uses a private tracefs instance. --basic skips tracing.\n";
    for (int i = 1; i < argc; ++i) {
        string opt = argv[i];
        if (opt == "--help") { std::cout << usage; return 0; }
        if (opt == "--basic") { live_timing = false; continue; }
        if (++i >= argc) { std::cerr << usage; return 2; }
        string value = argv[i];
        if (opt == "--unit" && value.size() > 8 && value.size() <= 255 &&
            value.compare(value.size() - 8, 8, ".service") == 0 &&
            value.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789@_.-") == string::npos) {
            unit = value;
            continue;
        }
        char *end;
        errno = 0;
        long n = std::strtol(value.c_str(), &end, 10);
        if (*end || errno || n < 1 || n > INT_MAX) { std::cerr << usage; return 2; }
        if (opt == "--interval" && n <= 60) interval = static_cast<int>(n);
        else if (opt == "--count") count = static_cast<int>(n);
        else { std::cerr << usage; return 2; }
    }
    JournalReader reader(unit);
    std::signal(SIGPIPE, SIG_IGN); // let the reader reap journalctl if an output pipe closes
    std::signal(SIGINT, stop);
    std::signal(SIGTERM, stop);
    struct utsname os{};
    uname(&os);
    string kernel = string(os.release) + " " + string(os.version).substr(0, string(os.version).find(' '));
    long hz = sysconf(_SC_CLK_TCK), page = sysconf(_SC_PAGESIZE);
    bool tty = isatty(STDOUT_FILENO) && std::getenv("TERM") &&
               std::strcmp(std::getenv("TERM"), "dumb") != 0;
    Sample old;
    CameraLog log;
    rk_rtsp::Reader rtsp;
    rk_timing::Session timing;
    timing.status = live_timing ? "waiting for worker" : "basic mode";
    for (int remaining = count; !stopped;) {
        Sample s;
        s.service = read_service(unit);
        s.cpus = read_cpus();
        s.isp = read_isp();
        s.time = monotonic();
        if (!s.service.recorder.same(old.service.recorder)) log = {};
        bool journal = reader.drain(log, s.service.recorder.pid);
        string native_rga = rga_load();
        if (live_timing && s.service.worker.pid && !s.service.worker.same(old.service.worker)) {
            int pid = s.service.worker.pid;
            timing.start(pid, "/proc/" + std::to_string(pid) + "/exe", native_rga.empty());
            Process checked;
            if (!read_process(pid, checked) || !checked.same(s.service.worker)) {
                timing.close_session();
                timing.status = "worker changed";
            }
        } else if (live_timing && !s.service.worker.pid && old.service.worker.pid) {
            timing.close_session();
            timing.status = "waiting for worker";
        }
        auto window = timing.sample();
        std::ostringstream screen;
        render(screen, s, old, log, journal, unit, kernel, hz, page, native_rga, timing, window,
               rtsp.sample(s.service.recorder.pid, s.service.recorder.start));
        if (tty) std::cout << "\033[H\033[J";
        std::cout << screen.str() << (tty ? "" : "\n") << std::flush;
        if (!std::cout || (count && --remaining == 0)) break;
        old = std::move(s);
        for (int left = interval; left > 0 && !stopped;) {
            int seconds = timing.split ? 1 : left;
            timespec delay{seconds, 0};
            while (!stopped && nanosleep(&delay, &delay) < 0 && errno == EINTR) {}
            left -= seconds;
            if (left && !stopped) timing.drain();
        }
    }
    return std::cout ? 0 : 1;
}
