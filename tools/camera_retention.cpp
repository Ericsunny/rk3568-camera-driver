// One online archive maintenance pass. No camera, encoder or delivery handles.
#include "camera_retention.h"
#include "camera_json.h"
#include "camera_process.h"
#ifdef ENTRANCE_NEXT
#include "../src/storage/volume.h"
#include "../src/config/recorder_options.h"
#include "../src/service/lease.h"
#include "../src/storage/target.h"
#endif
#include <algorithm>
#include <iostream>
#include <map>
#include <set>
#include <tuple>
#include <sys/statvfs.h>

namespace fs = std::filesystem;
using namespace retention;
static const std::set<std::string> final_files{
    ".json", ".h264", ".mp4", ".packets.csv", ".delivery.json"};
struct Event {
    fs::path base;
    unsigned long serial, segment;
    std::set<std::string> files;
    uintmax_t blocks = 0;
    bool regular = true;
    fs::path path(const std::string& suffix) const { return base.string() + suffix; }
};
static uintmax_t available(const fs::path& root) {
    struct statvfs v{};
    if (statvfs(root.c_str(), &v)) throw std::runtime_error("statvfs failed");
#ifdef ENTRANCE_NEXT
    const char *expected = getenv("ENTRANCE_ARCHIVE_IDENTITY");
    if ((expected && !volume_same(root.c_str(),expected)) || (v.f_flag & ST_RDONLY) ||
        !v.f_frsize || v.f_bavail > UINTMAX_MAX/v.f_frsize)
        throw std::runtime_error("archive unavailable");
#endif
    return uintmax_t(v.f_bavail) * v.f_frsize;
}
static bool present(const fs::path& path) { return fs::exists(fs::symlink_status(path)); }
static bool allowed(const Event& e) {
    return !present(e.base.parent_path() / ".keep") && !present(e.path(".keep"));
}
static bool verify(const Event& e, bool resuming = false) {
    if (!e.regular || !allowed(e)) return false;
    if (resuming) {
        auto remaining = e.files;
        remaining.erase(".retiring");
        if (remaining.count(".delivery.json") ||
            !std::includes(final_files.begin(),final_files.end(),remaining.begin(),remaining.end()))
            return false;
    } else if (e.files != final_files) return false;
    auto receipt = e.path(resuming ? ".retiring" : ".delivery.json");
#ifdef ENTRANCE_NEXT
    // Empty records contain no evidence of a completed delivery.
    if (!fs::file_size(receipt) || (e.files.count(".json") && !fs::file_size(e.path(".json"))))
        return false;
#endif
    if (fs::file_size(receipt) > 65536) return false;
    std::ifstream in(receipt);
    auto j = camera::parse_json(std::string(std::istreambuf_iterator<char>(in), {}));
    auto matches = [&](const char* key, const std::string& wanted) {
        const auto& v = j.at(key);
        return v.type == camera::Json::String && v.text == wanted;
    };
    if (!matches("status","complete") || j.at("schema").number() != 1 ||
        !matches("source_json",e.path(".json").filename().string()) ||
        !matches("source_video",e.path(".h264").filename().string()) ||
        !matches("output_video",e.path(".mp4").filename().string())) return false;
#ifdef ENTRANCE_NEXT
    if (j.at("event_id").number()!=e.serial || j.at("segment_index").number()!=e.segment ||
        j.at("video_frames").number()<2) return false;
    if (e.files.count(".json")) {
        if (fs::file_size(e.path(".json"))>65536) return false;
        std::ifstream meta(e.path(".json"));
        auto m=camera::parse_json(std::string(std::istreambuf_iterator<char>(meta),{}));
        if (m.at("schema").number()!=2 || m.at("event_id").number()!=e.serial ||
            m.at("segment_index").number()!=e.segment || m.at("write_error").type!=camera::Json::Bool ||
            m.at("write_error").boolean) return false;
    }
#endif
    for (auto [suffix, key] : {std::pair{".json","metadata_sha256"}, {".h264","source_sha256"},
                              {".mp4","output_sha256"}, {".packets.csv","packet_log_sha256"}}) {
#ifdef ENTRANCE_NEXT
        const auto& digest=j.at(key);
        if (digest.type!=camera::Json::String || digest.text.size()!=64 ||
            digest.text.find_first_not_of("0123456789abcdef")!=std::string::npos) return false;
#endif
        if (resuming && !e.files.count(suffix)) continue;
#ifdef ENTRANCE_NEXT
        if (!matches(key,camera::file_digest(e.path(suffix).string(),60))) return false;
#else
        auto sum = camera::checked({"sha256sum","--",e.path(suffix).string()}, 60);
        if (sum.size() < 64 || !matches(key,sum.substr(0,64))) return false;
#endif
    }
    return allowed(e);
}
// The durable receipt rename marks the event as retiring. Persist payload
// unlinks before removing the intent, so a restart can finish a partial reclaim.
#ifdef ENTRANCE_NEXT
// The receipt is an intent only with a second, durable record of the exact
// receipt selected under our lease. Never adopt a stray .retiring.
static bool retire(const Event& e, bool resume) {
    auto dir=e.base.parent_path();
    auto stem=e.base.filename().string();
    store::Lease lease(dir,stem);
    auto token=stem+".retire";
    auto proof=dir/".jobs"/token;
    if (store::has_work(e.base) || !verify(e,resume)) return false;
    auto receipt=e.path(resume?".retiring":".delivery.json");
    auto record="RETIRE1 "+stem+" "+camera::file_digest(receipt.string(),60)+"\n";
    auto check=[&]() {
        lease.check(dir);
        (void)available(dir.parent_path());
        if (!enrolled(dir) || !allowed(e) || store::has_work(e.base))
            throw std::runtime_error("protected or no longer enrolled");
        for (const auto& f:fs::directory_iterator(dir)) {
            auto n=f.path().filename().string();
            if (n.rfind(stem+".",0)!=0) continue;
            auto suffix=n.substr(stem.size());
            if ((!final_files.count(suffix) && suffix!=".retiring") ||
                !journal_regular(lease.fd,n.c_str()))
                throw std::runtime_error("changed member or unexpected file");
        }
    };
    check();
    if (store::exists_at(proof)) {
        if (!journal_regular(lease.state.jobs,token.c_str()) || fs::file_size(proof)!=record.size()) return false;
        std::ifstream file(proof);
        if (std::string(std::istreambuf_iterator<char>(file),{})!=record) return false;
    } else {
        if (resume) return false;
        lease.record(token,record);
        commit_point("retire-proof");
    }
    if (!resume) {
        check();
        lease.publish(stem+".delivery.json",stem+".retiring");
        commit_point("retiring");
    }
    if (store::exists_at(e.path(".delivery.json"))) return false;
    auto j=camera::parse_json([&] {
        std::ifstream f(e.path(".retiring"));
        return std::string(std::istreambuf_iterator<char>(f),{});
    }());
    for (auto [suffix,key] : {std::pair{".json","metadata_sha256"},{".h264","source_sha256"},
                              {".mp4","output_sha256"},{".packets.csv","packet_log_sha256"}}) {
        if (!store::exists_at(e.path(suffix))) continue;
        if (!e.files.count(suffix) || !journal_regular(lease.fd,(stem+suffix).c_str()) ||
            j.at(key).text!=camera::file_digest(e.path(suffix).string(),60)) return false;
        check();
        if (unlinkat(lease.fd,(stem+suffix).c_str(),0)) return false;
        commit_point(suffix);
    }
    sync_dir(dir);
    check();
    if (unlinkat(lease.fd,(stem+".retiring").c_str(),0)) return false;
    sync_dir(dir);
    lease.clear(token);
    return true;
}
#else
static void finish(const Event& e) {
    for (const char* ext : {".json",".h264",".mp4",".packets.csv"})
        fs::remove(e.path(ext));
    sync_dir(e.base.parent_path());
    fs::remove(e.path(".retiring"));
    sync_dir(e.base.parent_path());
}
#endif
static void sweep(const fs::path& root, const Policy& cfg) {
    static const std::regex name(R"(^(event_[0-9]{8}-[0-9]{6}-([0-9]{1,10})(?:-s([0-9]{1,10}))?)(\..+)$)");
    std::map<fs::path, Event> events;
    uintmax_t used = 0;
    struct stat volume{};
    if (stat(root.c_str(), &volume)) throw std::runtime_error("cannot stat archive root");
    for (const auto& dir : fs::directory_iterator(root)) {
        if (!enrolled(dir.path())) continue;
        private_dir(dir.path());
        struct stat run{};
        if (stat(dir.path().c_str(), &run) || run.st_dev != volume.st_dev)
            throw std::runtime_error("managed run must be on the archive filesystem");
        for (const auto& file : fs::directory_iterator(dir.path())) {
            struct stat st{};
            if (lstat(file.path().c_str(), &st)) {
                if (errno == ENOENT) continue; // delivery published a new name during enumeration
                throw std::runtime_error("cannot stat archive entry");
            }
            uintmax_t size = uintmax_t(st.st_blocks) * 512;
            used += size;
            std::smatch m;
            auto filename = file.path().filename().string();
            if (!std::regex_match(filename,m,name)) continue;
            auto base = dir.path() / m[1].str();
            auto& e = events[base];
            e.base = base;
            e.serial = std::stoul(m[2]);
            e.segment = m[3].matched ? std::stoul(m[3]) : 0;
            e.regular &= S_ISREG(st.st_mode) && st.st_nlink == 1 && st.st_dev == volume.st_dev;
#ifdef ENTRANCE_NEXT
            e.regular &= st.st_uid==geteuid() && !(st.st_mode&0022);
#endif
            e.files.insert(m[4]);
            e.blocks += size;
        }
    }
    std::vector<const Event*> order;
    for (const auto& item : events) order.push_back(&item.second);
#ifdef ENTRANCE_NEXT
    (void)available(root);
    const char *raw = getenv("ENTRANCE_VOLUME_MIN_MB");
    if (raw && !recorder_number("--disk-min-mb",raw)) throw std::runtime_error("invalid volume limits");
    unsigned minimum = raw ? std::stoul(raw) : VOL_LIMIT_MB;
    const auto trigger = VOL_RECLAIM(minimum)*mib, target = VOL_TARGET(minimum)*mib;
#else
    constexpr auto trigger = 1200*mib, target = 2100*mib;
#endif
    std::sort(order.begin(),order.end(),[](const Event* a,const Event* b) {
        return std::make_tuple(a->base.parent_path(),a->serial,a->segment) <
               std::make_tuple(b->base.parent_path(),b->serial,b->segment);
    });
    for (const auto* e : order) {
        if (!e->files.count(".retiring")) continue;
#ifdef ENTRANCE_NEXT
        try { if (!retire(*e,true)) continue; }
        catch (const std::exception& ex) { std::cerr << "[retention] protected " << ex.what() << '\n'; continue; }
#else
        try { if (!verify(*e,true)) continue; }
        catch (const std::exception& ex) { std::cerr << "[retention] resume " << ex.what() << '\n'; continue; }
        finish(*e);
#endif
        used -= e->blocks;
        std::cerr << "[retention] resumed " << e->base << '\n';
    }
    auto free_bytes = available(root);
    if (used < cfg.high*mib && free_bytes >= trigger) return;
    for (const auto* e : order) {
        if (used <= cfg.low*mib && free_bytes >= target) return;
        if (e->files.count(".retiring")) continue;
#ifdef ENTRANCE_NEXT
        try { if (!retire(*e,false)) continue; }
        catch (const std::exception& ex) { std::cerr << "[retention] protected " << ex.what() << '\n'; continue; }
#else
        bool verified = false;
        try { verified = verify(*e); }
        catch (const std::exception& ex) { std::cerr << "[retention] verify " << e->base << ' ' << ex.what() << '\n'; }
        if (!verified) continue;
        fs::rename(e->path(".delivery.json"),e->path(".retiring"));
        sync_dir(e->base.parent_path());
        finish(*e);
#endif
        used -= e->blocks;
        free_bytes = available(root);
        std::cerr << "[retention] reclaimed " << e->base << " allocated_bytes=" << e->blocks << '\n';
    }
    if (used > cfg.low*mib || available(root) < target)
        std::cerr << "[retention] target unmet; protected or unowned data remains, managed_bytes=" << used << '\n';
}
int main(int argc, char** argv) {
    if (argc != 2) return 2;
    try {
        fs::path root(argv[1]);
        private_dir(root);
#ifdef ENTRANCE_NEXT
        if (root!=fs::canonical("/proc/self/exe").parent_path()/"recordings" ||
            (root.string()+"/").rfind("/var/lib/entrance-events/",0)==0)
            throw std::runtime_error("candidate archive root required");
        auto pinned=recording::pin(root,recording::mode());
        (void)available(root);
        recording::same_directory(pinned.get(),root);
#endif
        int fd = retention::lock(root / ".camera-sweep.lock");
        errno = 0;
        if (nice(10) == -1 && errno) throw std::runtime_error("cannot lower cleaner priority");
        sweep(root, Policy{});
        close(fd);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "[retention] " << e.what() << '\n';
        return 1;
    }
}
