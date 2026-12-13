#include "backlog.h"
#include "lease.h"
#include "receipt.h"
#include "../../tools/camera_json.h"
#include <algorithm>
#include <cstring>
#include <ctime>
#include <set>
#include <map>
#include <sys/file.h>
#include <iostream>
namespace service {
namespace fs=std::filesystem;
using store::exists_at;
static bool regular(const fs::path& file,struct stat& st,dev_t dev) {
    return !lstat(file.c_str(),&st) && S_ISREG(st.st_mode) && st.st_uid==geteuid() &&
           st.st_nlink==1 && !(st.st_mode&0022) && st.st_dev==dev;
}

Batch scan(const fs::path& root,const fs::path& live,bool managed,
           const std::deque<Job>& active,const std::string& cursor,bool final,bool audit) {
    Batch reply;
    const auto limit=capacity-active.size();
    std::set<std::string> batch;
    struct stat root_stat{};
    retention::private_dir(root);
    if (stat(root.c_str(),&root_stat)) throw std::runtime_error("cannot inspect storage");
    auto now=time(nullptr);
    for (const auto& j:active) if (j.tries>3) {
        auto base=root/j.key;
        auto stem=base.filename().string();
        store::Lease lease(base.parent_path(),stem);
        if (!exists_at(base.string()+".delivery.json") &&
            !exists_at(base.parent_path()/".jobs"/(stem+".hold")))
            lease.record(stem+".hold","delivery stopped after retry budget or validation error\n");
    }
    auto visit=[&](const fs::path& dir) {
        store::validate_run(dir);
        struct stat st{};
        if (stat(dir.c_str(),&st) || st.st_dev!=root_stat.st_dev)
            throw std::runtime_error("archive filesystem changed");
        auto jobs=dir/".jobs";
        if ((dir!=live && audit) || (dir==live && final)) {
            // A crash before journal_prepare leaves several files per stem.
            // Never enqueue or repair these files, even when the journal is absent.
            std::map<std::string,std::vector<fs::path>> groups;
            for (auto& e:fs::directory_iterator(dir)) {
                auto n=e.path().filename().string();
                auto stem=n.substr(0,n.find('.'));
                if (journal_valid_name(stem.c_str()) && n!=stem+".keep")
                    groups[stem].push_back(e.path());
            }
            for (auto& [stem,paths]:groups) {
                auto claimed=[&] {
                    return exists_at(jobs/(stem+".raw")) || exists_at(jobs/(stem+".output")) ||
                        exists_at(dir/(stem+".retiring")) || exists_at(jobs/(stem+".retire"));
                };
                if (claimed()) continue;
                // A read-only audit must not create a missing lease or journal.
                camera::UniqueFd lock;
                auto key=jobs/(stem+".lock");
                if (exists_at(key)) {
                    lock.reset(open(key.c_str(),O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC));
                    struct stat pinned{};
                    if (lock.get()<0 || fstat(lock.get(),&pinned) ||
                        !regular(key,st,root_stat.st_dev) || pinned.st_dev!=st.st_dev ||
                        pinned.st_ino!=st.st_ino) { ++reply.conflicts; continue; }
                    if (flock(lock.get(),LOCK_SH|LOCK_NB)) {
                        if (errno!=EWOULDBLOCK) ++reply.conflicts;
                        continue;
                    }
                }
                if (claimed()) continue;
                auto finding=audit::inspect(dir,stem,root_stat.st_dev,paths);
                if (claimed() || (lock.get()<0 && exists_at(key))) continue;
                if (finding.status!="orphan") {
                    if (finding.status=="present") continue;
                    if (finding.status=="invalid_receipt") ++reply.invalid_receipts;
                    else if (finding.status=="failed") ++reply.failed_receipts;
                    else ++reply.invalid_media;
                    std::cerr<<"[audit] "<<dir<<" stem="<<stem<<" "<<finding.status
                             <<" "<<finding.detail<<"\n";
                    continue;
                }
                bool found=false;
                for (const auto& path:paths) {
                    if (!regular(path,st,root_stat.st_dev)) {
                        if (exists_at(path)) ++reply.conflicts;
                        continue;
                    }
                    found=true;
                    reply.orphan_bytes+=std::min(uint64_t(st.st_size),UINT64_MAX-reply.orphan_bytes);
                    if (st.st_mtime>0 && st.st_mtime<now)
                        reply.orphan_oldest=std::max(reply.orphan_oldest,uint64_t(now-st.st_mtime));
                }
                if (found) {
                    ++reply.orphan;
                    std::cerr<<"[orphan] review with camera_delivery --plan "<<dir<<" stem="<<stem<<"\n";
                }
            }
        }
        if (!exists_at(jobs)) return;
        for (auto& e:fs::directory_iterator(jobs)) {
            auto n=e.path().filename().string();
            auto dot=n.find('.');
            if (dot==n.npos) continue;
            auto stem=n.substr(0,dot),suffix=n.substr(dot);
            if (suffix!=".raw" && suffix!=".output") continue;
            if (!journal_valid_name(stem.c_str())) { ++reply.conflicts; continue; }
            if (suffix==".output" && exists_at(jobs/(stem+".raw"))) continue;
            if (exists_at(dir/(stem+".retiring")) || exists_at(jobs/(stem+".retire"))) continue;
            auto path=dir/(stem+".json");
            bool complete=exists_at(dir/(stem+".delivery.json"));
            if (!exists_at(e.path())) continue; // concurrent commit cleanup
            bool valid=regular(e.path(),st,root_stat.st_dev) && st.st_size>0 && st.st_size<65536;
            auto stamp=st.st_mtime;
            // The raw intent can precede publication of metadata. A lease
            // distinguishes an active writer from a recoverable interruption.
            // A leftover journal may request post-commit cleanup. A bare
            // "complete" string does not establish that the payload exists.
            if (complete) {
                auto check=audit::inspect(dir,stem,root_stat.st_dev,{});
                if (check.status!="present") {
                    valid=false;
                    if (check.status=="failed") ++reply.failed_receipts;
                    if (check.status=="invalid_receipt") ++reply.invalid_receipts;
                    if (check.status=="invalid_media") ++reply.invalid_media;
                }
            }
            if (!complete) {
                ++reply.pending;
                for (auto ext:{".part",".h264",".packets.part",".packets.csv",".pending.mp4",".mp4"}) {
                    if (regular(dir/(stem+ext),st,root_stat.st_dev)) {
                        auto bytes=static_cast<uint64_t>(st.st_size);
                        reply.bytes+=std::min(bytes,UINT64_MAX-reply.bytes);
                    }
                }
                if (stamp>0 && stamp<now) reply.oldest_seconds=std::max(reply.oldest_seconds,uint64_t(now-stamp));
            }
            bool held=exists_at(jobs/(stem+".hold"));
            if (held) ++reply.holds;
            if (!valid || held) {
                if (exists_at(e.path())) ++reply.conflicts;
                continue;
            }
            auto key=managed ? dir.filename().string()+"/"+stem : stem;
            if (!limit || key<=cursor ||
                std::any_of(active.begin(),active.end(),[&](auto& j){return j.key==key;})) continue;
            if (batch.size()==limit && key>*batch.rbegin()) { reply.more=1; continue; }
            try {
                store::Lease check(dir,stem);
                if (!exists_at(e.path()) || exists_at(jobs/(stem+".retire")) ||
                    exists_at(dir/(stem+".retiring"))) continue;
                if (!exists_at(path)) path=dir/(stem+".pending.json");
                if (!regular(path,st,root_stat.st_dev) || st.st_size>65536) {
                    ++reply.conflicts; continue;
                }
                std::ifstream in(path);
                auto j=camera::parse_json(std::string(std::istreambuf_iterator<char>(in),{}));
                if (j.at("schema").number()!=2 || j.at("write_error").type!=camera::Json::Bool ||
                    j.at("write_error").boolean || fs::path(j.at("file").text).filename()!=stem+".h264")
                    throw std::runtime_error("invalid sealed segment");
            } catch (const store::Busy&) { continue; }
              catch (const std::exception&) { ++reply.conflicts; continue; }
            if (batch.size()==limit) { batch.erase(std::prev(batch.end())); reply.more=1; }
            batch.insert(key);
        }
    };
    if (!managed) visit(live);
    else for (auto& entry:fs::directory_iterator(root))
        if (retention::enrolled(entry.path())) visit(entry.path());
    for (auto& key:batch) {
        if (key.size()>=sizeof reply.keys[0]) throw std::runtime_error("invalid candidate key");
        std::memcpy(reply.keys[reply.count++],key.c_str(),key.size()+1);
    }
    return reply;
}
}
