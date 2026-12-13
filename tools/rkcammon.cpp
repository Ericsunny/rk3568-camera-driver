// Terminal monitor for the RK3568 entrance camera service.
#include "rkcammon_journal.h"
#include "compat/rkcammon_memmon.h"
#include "compat/preview.h"
#include "rkcammon_rtsp.h"
#include "rkcammon_timing.h"
#include "../src/health/result_age.h"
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
struct Service { Process recorder, worker; int supervisor=0; };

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
            if (!std::getline(cmd, exe, '\0')) continue;
            string name=exe.substr(exe.rfind('/')+1);
            if (name=="camera_service") { service.supervisor=pid; continue; }
            if (name!="evrec") continue;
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

static uint64_t monitor_ns() {
    timespec t{};
    if (clock_gettime(CLOCK_MONOTONIC,&t)) return 0;
    return uint64_t(t.tv_sec)*1000000000u+t.tv_nsec;
}

static string result_line(const Service& service) {
    status_v2::Snapshot s{};
    if (service.supervisor<=0 || !status_v2::read_local(service.supervisor,s))
        return detection_age(service.recorder.side_csv,monotonic());
    if (s.recorder!=service.recorder.pid) return "n/a (recorder changed)";
    result_age::Sample a{};
    string count="  stale "+std::to_string(result_age::stale_count(s.frame));
    if (!result_age::read(s,monitor_ns(),a)) return "n/a (no recent accepted result)"+count;
    return "src->ready "+fixed(a.to_ready/1e6,2)+" ms  src->accept "+fixed(a.to_accept/1e6,2)+
           " ms  ready->accept "+fixed(a.delivery/1e6,2)+" ms"+count;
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
    out << "\nResult age " << result_line(s.service) << '\n';
}

static void print_status(const status_v2::Snapshot& s, const string& host = {}) {
    const auto& p=s.frame;
    Process process;
    long rss=-1, fds=-1, temp=LONG_MIN;
    if (s.recorder>0 && read_process(s.recorder,process)) {
        long page=sysconf(_SC_PAGESIZE);
        if (page>0 && process.rss_pages>=0) rss=process.rss_pages*(page/1024);
        auto list=paths("/proc/"+std::to_string(s.recorder)+"/fd/[0-9]*");
        if (!list.empty()) fds=static_cast<long>(list.size());
    }
    for (const auto& zone:paths("/sys/class/thermal/thermal_zone[0-9]*")) {
        long mc;
        if (std::ifstream(zone+"/temp")>>mc) temp=std::max(temp,mc);
    }
    std::ostringstream o;
    o<<"{";
    o<<"\"schema_version\":"<<s.schema_version;
    o<<",\"owner\":"<<s.owner;
    o<<",\"recorder\":"<<s.recorder;
    o<<",\"instance\":"<<s.instance;
    o<<",\"now_ns\":"<<s.now_ns;
    o<<",\"pending\":"<<s.pending;
    o<<",\"pending_bytes\":"<<s.pending_bytes;
    o<<",\"oldest_s\":"<<s.oldest_s;
    o<<",\"conflicts\":"<<s.conflicts;
    o<<",\"queued\":"<<s.queued;
    o<<",\"peak\":"<<s.peak;
    o<<",\"delivered\":"<<s.delivered;
    o<<",\"errors\":"<<s.errors;
    o<<",\"retries\":"<<s.retries;
    o<<",\"closing\":"<<s.closing;
    o<<",\"admission\":"<<s.admission;
    o<<",\"blocked_ms\":"<<(s.blocked_since_ns && s.now_ns>=s.blocked_since_ns ? (s.now_ns-s.blocked_since_ns)/1000000 : 0);
    o<<",\"orphans\":"<<s.orphans<<",\"orphan_bytes\":"<<s.orphan_bytes<<",\"orphan_oldest_s\":"<<s.orphan_oldest_s;
    o<<",\"scanning\":"<<s.scanning;
    o<<",\"rss_kib\":"<<rss<<",\"fds\":"<<fds<<",\"max_temp_mc\":"
     <<(temp==LONG_MIN ? "null" : std::to_string(temp));
    o<<",\"frame\":{";
    o<<"\"serial\":"<<p.serial;
    o<<",\"sent_ns\":"<<p.sent_ns;
    o<<",\"completed\":"<<p.completed;
    o<<",\"dq_ns\":"<<p.dq_ns;
    o<<",\"complete_ns\":"<<p.complete_ns;
    o<<",\"phase\":"<<p.phase;
    o<<",\"epoch\":"<<p.epoch;
    o<<",\"driver_seq\":"<<p.driver_seq;
    o<<",\"recovery_count\":"<<p.recovery_count;
    o<<",\"gaps\":"<<p.gaps;
    o<<",\"writer_progress\":"<<p.writer_progress;
    o<<",\"queue_bytes\":"<<p.queue_bytes;
    o<<",\"queue_peak\":"<<p.queue_peak;
    o<<",\"sealed\":"<<p.sealed;
    o<<",\"failed\":"<<p.failed;
    o<<",\"busy\":"<<p.busy;
    o<<",\"generation\":"<<p.generation;
    o<<",\"health\":"<<p.health;
    o<<",\"streak\":"<<p.streak;
    o<<",\"received\":"<<p.received;
    o<<",\"accepted\":"<<p.accepted;
    o<<",\"positive\":"<<p.positive;
    o<<",\"valid_ns\":"<<p.valid_ns;
    result_age::Sample age{};
    o<<",\"stale\":"<<result_age::stale_count(p);
    o<<",\"result_age\":";
    if (result_age::read(s,monitor_ns(),age))
        o<<"{\"source_ns\":"<<p.result_source_ns<<",\"ready_ns\":"<<p.result_ready_ns
         <<",\"accept_ns\":"<<p.valid_ns<<",\"src_to_ready_ns\":"<<age.to_ready
         <<",\"src_to_accept_ns\":"<<age.to_accept<<",\"ready_to_accept_ns\":"<<age.delivery<<"}";
    else o<<"null";
    o<<",\"event\":"<<p.event;
    o<<",\"segment\":"<<p.segment;
    o<<",\"trigger_seq\":"<<p.trigger_seq;
    o<<",\"admission\":"<<p.admission;
    o<<",\"cooldown\":"<<(p.cooldown_until_ns>s.now_ns ? 1 : 0)<<",\"throttled\":"<<p.throttled;
    o<<",\"open_reject\":[";
    for (unsigned i=0;i<BLOCK_COUNT;++i) o<<(i?",":"")<<p.open_reject[i];
    o<<"]";
    o<<",\"free_mb\":"<<p.free_mb;
    o<<",\"preroll_ready\":"<<p.preroll_ready;
    o<<",\"admitted\":"<<p.admitted;
    o<<",\"opened\":"<<p.opened;
    o<<",\"refused\":"<<p.refused;
    o<<",\"first_us\":"<<p.first_us;
    o<<",\"last_us\":"<<p.last_us;
    o<<",\"seal_ns\":"<<p.seal_ns;
    o<<",\"preview_stop_ns\":"<<p.preview_stop_ns;
    o<<",\"skipped\":"<<p.skipped;
    o<<",\"lag_packets\":"<<p.lag_packets;
    o<<",\"volume_sample_ms\":"<<p.volume_sample_ms;
    o<<",\"preview_ns\":"<<p.preview_ns;
    o<<",\"writer_ns\":"<<p.writer_ns;
    o<<",\"clients\":"<<p.clients;
    o<<",\"preview_alloc_failures\":"<<p.preview_alloc_failures;
    o<<",\"trigger_kind\":"<<p.trigger_kind;
    o<<",\"volume_state\":"<<p.volume_state;
    o<<",\"encoder_failures\":"<<p.encoder_failures;
    o<<",\"return_failures\":"<<p.return_failures;
    o<<",\"packet_alloc_failures\":"<<p.packet_alloc_failures;
    o<<",\"reject\":[";
    for (unsigned i=0;i<6;++i) o<<(i?",":"")<<p.reject[i];
    o<<"]}";
    if (!host.empty()) o<<",\"host\":"<<host;
    std::cout<<o.str()<<"}\n"<<std::flush;
}

// The web relay owns one SSH session, even when several browsers are open.
// No journal scraping or formatted terminal output on this path.
static string host_sample(const Sample& s, const Sample& old,
                          const rk_timing::Session& timing, const rk_timing::Window& win,
                          unsigned seconds_left) {
    std::ostringstream o;
    auto number=[](double n) { return n>=0 && std::isfinite(n) ? fixed(n,4) : "null"; };
    auto avg=[&](double sum,unsigned n) { return win.valid && n ? number(1000*sum/n) : "null"; };
    auto cpu=[&](const string& key) {
        auto a=old.cpus.find(key), b=s.cpus.find(key);
        if (a==old.cpus.end() || b==s.cpus.end() || a->second.total>=b->second.total ||
            a->second.busy>b->second.busy) return string("null");
        double value=100.*(b->second.busy-a->second.busy)/(b->second.total-a->second.total);
        return number(value<=100 ? value : -1);
    };
    o<<"{\"cpu\":"<<cpu("cpu")<<",\"cores\":[";
    for (int i=0;i<4;++i) o<<(i?",":"")<<cpu("cpu"+std::to_string(i));
    o<<"]";
    long total=-1, available=-1;
    std::ifstream mem("/proc/meminfo");
    string line;
    while (std::getline(mem,line)) {
        if (std::sscanf(line.c_str(),"MemTotal: %ld",&total)==1) continue;
        if (std::sscanf(line.c_str(),"MemAvailable: %ld",&available)==1) break;
    }
    int load=-1;
    if (std::sscanf(first_line("/sys/kernel/debug/rknpu/load").c_str(),"NPU load: %d",&load)!=1 ||
        load>100) load=-1;
    long freq=0;
    std::ifstream("/sys/class/devfreq/fde40000.npu/cur_freq")>>freq;
    o<<",\"total_kib\":"<<number(total)<<",\"available_kib\":"<<number(available)
     <<",\"npu\":"<<number(load)<<",\"npu_mhz\":"<<number(freq>0 ? freq/1e6 : -1);
    const long hz=sysconf(_SC_CLK_TCK), page=sysconf(_SC_PAGESIZE);
    const double dt=s.time-old.time;
    auto process=[&](const char* name,const Process& p,const Process& prev) {
        double busy=-1;
        if (p.same(prev) && hz>0 && dt>0 && p.ticks>=prev.ticks)
            busy=100.*(p.ticks-prev.ticks)/hz/dt;
        o<<",\""<<name<<"\":{\"pid\":"<<p.pid<<",\"cpu\":"<<number(busy)
         <<",\"rss_kib\":"<<number(page>0 ? p.rss_pages*(page/1024.) : -1)<<"}";
    };
    process("recorder",s.service.recorder,old.service.recorder);
    process("detector",s.service.worker,old.service.worker);
    for (const char *name:{"rkisp_mainpath","rkisp_selfpath"}) {
        auto a=old.isp.find(name), b=s.isp.find(name);
        o<<",\""<<name<<"\":";
        if (b==s.isp.end()) { o<<"null"; continue; }
        double fps=-1;
        if (a!=old.isp.end() && b->second.frame>=a->second.frame && b->second.loss>=a->second.loss &&
            s.service.recorder.same(old.service.recorder) && dt>0)
            fps=(b->second.frame-a->second.frame)/dt;
        o<<"{\"seq\":"<<b->second.frame<<",\"loss\":"<<b->second.loss<<",\"fps\":"<<number(fps)<<"}";
    }
    const auto& p=win.split;
    o<<",\"probe\":{\"left\":"<<seconds_left<<",\"attached\":"<<(timing.infer ? "true":"false")
     <<",\"rga\":"<<number(timing.rga && win.valid ? win.rga_percent : -1)
     <<",\"jobs\":"<<win.jobs<<",\"calls\":"<<p.calls
     <<",\"detect_ms\":"<<avg(win.detect.sum,win.detect.count)
     <<",\"infer_ms\":"<<avg(win.infer.sum,win.infer.count)
     <<",\"run_ms\":"<<avg(p.run,p.calls)<<",\"get_ms\":"<<avg(p.get,p.calls)
     <<",\"post_ms\":"<<avg(p.post,p.calls)<<",\"other_ms\":"<<avg(p.other,p.calls)
     <<",\"wait_ms\":"<<avg(p.run_sleep+p.get_sleep,p.wait_calls)
     <<",\"post_cpu_ms\":"<<avg(p.post_cpu,p.cpu_calls)<<"}}";
    return o.str();
}

static int dashboard(const string& unit,int count) {
    std::signal(SIGHUP,stop);
    Sample old;
    rk_timing::Session timing;
    Process traced;
    double until=0;
    while (!stopped) {
        Sample s;
        s.service=read_service(unit);
        s.cpus=read_cpus();
        s.isp=read_isp();
        s.time=monotonic();
        status_v2::Snapshot view{};
        bool ok=s.service.supervisor>0 && s.service.recorder.pid>0 &&
            status_v2::read_local(s.service.supervisor,view) &&
            view.recorder==s.service.recorder.pid;
        if (traced.pid && (!ok || s.time>=until || !s.service.worker.same(traced))) {
            timing.close_session();
            traced={};
            until=0;
        }
        if (ok && s.service.worker.pid && s.time<until && !traced.pid) {
            traced=s.service.worker;
            timing.start(traced.pid,"/proc/"+std::to_string(traced.pid)+"/exe",rga_load().empty());
            Process current;
            if (!read_process(traced.pid,current) || !current.same(traced)) {
                timing.close_session();
                traced={};
                until=0;
            }
        }
        if (ok) {
            unsigned left=static_cast<unsigned>(std::ceil(std::max(0.,until-s.time)));
            print_status(view,host_sample(s,old,timing,timing.sample(),left));
        } else std::cout<<"{\"unavailable\":true}\n"<<std::flush;
        if (!std::cout || (count && !--count)) break;
        old=std::move(s);
        // Only '1' and '0' have meaning. No remote paths or shell commands.
        // Enforce a local limit even if the relay disappears during a trace.
        while (!stopped) {
            int ms=static_cast<int>(std::ceil((old.time+1-monotonic())*1000));
            if (ms<=0) break;
            pollfd control{STDIN_FILENO,POLLIN,0};
            int rc=poll(&control,1,ms);
            if (rc<0 && errno==EINTR) continue;
            if (rc<0) return 1;
            if (!rc) break;
            char buf[32];
            ssize_t n=read(STDIN_FILENO,buf,sizeof buf);
            if (n<=0) return 0;
            for (ssize_t i=0;i<n;++i) {
                if (buf[i]=='1' && until<=monotonic()) until=monotonic()+60;
                if (buf[i]=='0') until=0;
            }
        }
    }
    return std::cout ? 0 : 1;
}

static int watch_status(int pid,int interval,int count,status_v2::Snapshot value) {
    const auto instance=value.instance;
    while (!stopped) {
        print_status(value);
        if (!std::cout || (count && !--count)) break;
        timespec delay{interval,0};
        while (!stopped && nanosleep(&delay,&delay)<0 && errno==EINTR) {}
        if (!stopped && (!status_v2::read_local(pid,value) || value.instance!=instance)) {
            std::cerr<<"supervisor unavailable or replaced\n";
            return 1;
        }
    }
    return std::cout ? 0 : 1;
}

int main(int argc, char **argv) {
    string unit = "entrance30.service";
    int count = 0, interval = 1, supervisor=0;
    bool live_timing = true, legacy=false, stream=false;
    const char *usage = "Usage: rkcammon [--unit NAME.service | --supervisor PID] [--interval SEC] [--count N] [--basic] [--legacy]\n"
                        "Default and --legacy show the terminal panel, including result age and RTSP.\n"
                        "--supervisor PID prints v2 JSON snapshots without tracing or ELF.\n"
                        "--dashboard streams host and v2 metrics at 1 Hz until stdin closes.\n"
                        "Refresh every 1..60 seconds. Ctrl-C to stop. --count limits snapshots.\n"
                        "Live worker/RGA2 timing uses a private tracefs instance. --basic skips tracing.\n";
    for (int i = 1; i < argc; ++i) {
        string opt = argv[i];
        if (opt == "--help") { std::cout << usage; return 0; }
        if (opt == "--legacy") { legacy=true; continue; }
        if (opt == "--dashboard") { stream=true; continue; }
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
        else if (opt == "--supervisor") supervisor=static_cast<int>(n);
        else { std::cerr << usage; return 2; }
    }
    std::signal(SIGPIPE, SIG_IGN); // let the reader reap journalctl if an output pipe closes
    std::signal(SIGINT, stop);
    std::signal(SIGTERM, stop);
    if (legacy && supervisor) { std::cerr<<usage; return 2; }
    if (stream) {
        if (supervisor || legacy || interval!=1 || !live_timing) { std::cerr<<usage; return 2; }
        return dashboard(unit,count);
    }
    status_v2::Snapshot view{};
    if (supervisor && status_v2::read_local(supervisor,view))
        return watch_status(supervisor,interval,count,view);
    if (supervisor) {
        std::cerr<<"v2 supervisor status unavailable or invalid\n";
        return 1;
    }
    JournalReader reader(unit);
    struct utsname os{};
    uname(&os);
    string kernel = string(os.release) + " " + string(os.version).substr(0, string(os.version).find(' '));
    long hz = sysconf(_SC_CLK_TCK), page = sysconf(_SC_PAGESIZE);
    bool tty = isatty(STDOUT_FILENO) && std::getenv("TERM") &&
               std::strcmp(std::getenv("TERM"), "dumb") != 0;
    Sample old;
    CameraLog log;
    rk_rtsp::Reader rtsp;
    rk_memmon::Reader memory;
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
               rk_preview::sample(s.service.recorder.pid,rtsp,s.service.recorder.start));
        screen << memory.sample(s.service.recorder.pid,s.service.recorder.start);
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
