// Candidate only. The source and the MP4 are independently decoded.
// A work record is immutable. Missing proof is never repaired by guessing.
#include "reconcile.h"
#include "lease.h"
#include "receipt.h"
#include "../storage/target.h"
#include "../../tools/camera_json.h"
#include "../../tools/camera_process.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <numeric>
#include <set>
#include <sstream>

namespace {
namespace fs=std::filesystem;
using namespace camera;
using store::exists_at;
using store::Lease;

void require(bool ok, const std::string& why) {
    if (!ok) throw std::runtime_error(why);
}
std::string read_small(const fs::path& path) {
    require(fs::file_size(path)<=65536,"oversize record");
    std::ifstream in(path,std::ios::binary);
    require(in.good(),"missing "+path.filename().string());
    std::string text((std::istreambuf_iterator<char>(in)),{});
    require(!in.bad() && text.size()<=65536,"unreadable record");
    return text;
}
std::string digest(const fs::path& p) {
    return file_digest(p.string(),60);
}
void trusted(const fs::path& p) {
    struct stat st{},root{};
    require(!lstat(p.c_str(),&st) && !stat(p.parent_path().c_str(),&root) &&
            S_ISREG(st.st_mode) && st.st_uid==geteuid() && st.st_nlink==1 &&
            !(st.st_mode&0022) && st.st_dev==root.st_dev, "untrusted "+p.filename().string());
}
void sync_file(const fs::path& p) {
    int fd=open(p.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
    require(fd>=0,"cannot sync "+p.filename().string());
    bool ok=fsync(fd)==0;
    require(!close(fd) && ok,"file sync failed");
}
unsigned number(const Json& object, const char *key) {
    return audit::integer(object,key);
}
std::string field(const Json& object,const char *key) {
    return audit::text(object,key);
}

std::string playback_rate(long frames,double span) {
    require(frames>=2 && frames<=UINT32_MAX && std::isfinite(span) &&
            span>=0.001 && span<1e12,"invalid frame count or time span");
    long long den=std::llround(span*1000.0), num=(frames-1)*1000000LL;
    require(den>0 && static_cast<double>(num)/den<=240,"invalid rate");
    auto divisor=std::gcd(num,den);
    den/=divisor; num/=divisor;
    return std::to_string(num)+(den==1?"":"/"+std::to_string(den));
}

// Media-only recovery of a closed legacy recording. No lease, journal,
// replacement receipt or other writes are allowed in the source directory.
int salvage(const fs::path& source,const fs::path& out) {
    const auto stem=source.stem().string();
    require(source.is_absolute() && source==fs::canonical(source) &&
            source.extension()==".h264" && journal_valid_name(stem.c_str()),"invalid source");
    auto dir=source.parent_path();
    auto csv=dir/(stem+".packets.csv");
    trusted(source);
    trusted(csv);
    require(!exists_at(dir/(stem+".part")) && !exists_at(dir/(stem+".retiring")),
            "active or retiring source");
    retention::private_dir(out);
    require(out!=dir && !retention::run_name(out) && !exists_at(out/retention::marker),
            "select a separate recovery directory");
    auto pinned=recording::pin(out,recording::Mode::Once);
    auto name=dir.filename().string()+"-"+stem;
    require(name.size()<=175 && name.find_first_not_of(
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")==name.npos,
        "invalid recovery name");
    auto temp=out/(name+".pending.mp4");
    auto video=out/(name+".salvaged.mp4");
    auto report=name+".salvage.json";
    require(!exists_at(temp) && !exists_at(video) && !exists_at(out/report),"output already exists");
    auto size=fs::file_size(source);
    require(size && size<=UINT32_MAX && fs::file_size(csv)<=4*1024*1024,"empty or oversized input");
    const auto raw_hash=digest(source), csv_hash=digest(csv);
    const auto span=inspect_packets(csv,size);
    const auto rate=playback_rate(span.frames,span.last-span.first);
    require(fs::space(out).available>size+256*retention::mib,"insufficient temporary space");
    require(frame_count("ffprobe",source)==span.frames,"source decode mismatch");
    recording::same_directory(pinned.get(),out);
    auto result=run({"ffmpeg","-nostdin","-v","error","-xerror","-n","-r",rate,
                     "-f","h264","-i",source.string(),"-map","0:v:0","-c:v","copy",
                     "-movflags","+faststart",temp.string()});
    require(!result.status && result.err.empty(),"cannot remux source: "+result.err);
    trusted(temp);
    require(frame_count("ffprobe",temp)==span.frames,"recovered decode mismatch");
    require(digest(source)==raw_hash && digest(csv)==csv_hash,"source changed during recovery");
    auto output_hash=digest(temp);
    auto info="{\"status\":\"media_only\",\"source\":"+json_quote(source.string())+
        ",\"frames\":"+std::to_string(span.frames)+",\"average_fps\":"+json_quote(rate)+
        ",\"source_sha256\":"+json_quote(raw_hash)+",\"packet_log_sha256\":"+json_quote(csv_hash)+
        ",\"output_sha256\":"+json_quote(output_hash)+"}\n";
    recording::same_directory(pinned.get(),out);
    sync_file(temp);
    require(!volume_publish(pinned.get(),temp.filename().c_str(),video.filename().c_str()) &&
            !fsync(pinned.get()),"cannot publish recovered video");
    require(!journal_put(pinned.get(),report.c_str(),info.c_str()),"cannot publish salvage record");
    std::cout<<"[salvage] media_only "<<video<<" frames="<<span.frames<<"\n";
    return 0;
}

struct Segment {
    fs::path dir;
    std::string name;
    fs::path file(const std::string& ext) const { return dir/(name+ext); }
    fs::path job(const std::string& ext) const { return dir/".jobs"/(name+ext); }
    bool has(const std::string& ext) const { return exists_at(file(ext)); }
    bool work(const std::string& ext) const { return exists_at(job(ext)); }
    static constexpr const char *tmp[3]={".part",".packets.part",".pending.json"};
    static constexpr const char *dest[3]={".h264",".packets.csv",".json"};
    std::array<std::string,3> hashes;
    unsigned event=0, index=0;
    Json metadata;
    Segment(const fs::path& path,std::string stem):dir(path),name(std::move(stem)) {
        require(journal_valid_name(name.c_str()),"unrecognized segment name");
    }
    void inventory(bool manual=false) const {
        static const std::set<std::string> allowed={".part",".packets.part",".pending.json",
            ".h264",".packets.csv",".json",".pending.mp4",".mp4",".delivery.json.part",
            ".delivery.json",".keep"};
        for (auto& e : fs::directory_iterator(dir)) {
            auto n=e.path().filename().string();
            if (n.rfind(name+".",0)!=0) continue;
            require(allowed.count(n.substr(name.size())),"unknown or retiring member "+n);
            trusted(e.path());
        }
        if (exists_at(dir/".jobs")) {
            for (auto& e:fs::directory_iterator(dir/".jobs")) {
                auto n=e.path().filename().string();
                if (n.rfind(name+".",0)!=0) continue;
                auto ext=n.substr(name.size());
                require(ext==".lock" || ext==".raw" || ext==".output" || (manual && ext==".hold") ||
                        ext.rfind(".failure-",0)==0,"unfinished or unknown work record "+n);
                trusted(e.path());
            }
        }
    }

    // Validate the whole set before changing the first name. A malicious or
    // stale duplicate of either name is a conflict even if hashes agree.
    void raw(Lease *lease) {
        bool prepared=work(".raw");
        require(prepared || has(".delivery.json"),"unproven raw files");
        if (prepared) {
            std::istringstream in(read_small(job(".raw")));
            std::string stage,base,extra;
            require((in>>stage>>base>>event>>index>>hashes[0]>>hashes[1]>>hashes[2]) &&
                    !(in>>extra) && stage=="PREPARED1" && base==name,"invalid raw intent");
        }
        std::array<bool,3> pending{};
        for (int i=0;i<3;++i) {
            pending[i]=has(tmp[i]);
            require(has(dest[i])!=pending[i] && (!pending[i] || prepared),"raw name conflict");
            auto sum=digest(file(pending[i]?tmp[i]:dest[i]));
            if (prepared) require(hashes[i]==sum,"raw hash mismatch");
            hashes[i]=sum;
        }
        require(!(pending[0] || pending[1] || pending[2]) ||
                (!has(".delivery.json") && !has(".mp4") && !has(".pending.mp4") && !work(".output")),
                "delivery ahead of raw commit");
        metadata=parse_json(read_small(file(pending[2]?tmp[2]:dest[2])));
        require(number(metadata,"schema")==2 && metadata.at("write_error").type==Json::Bool &&
                !metadata.at("write_error").boolean &&
                fs::path(field(metadata,"file")).filename()==name+".h264","invalid source schema");
        if (prepared) require(number(metadata,"event_id")==event &&
                number(metadata,"segment_index")==index,"raw identity mismatch");
        event=number(metadata,"event_id");
        index=number(metadata,"segment_index");
        auto ts=field(metadata,"timestamp_source");
        require(ts=="v4l2-monotonic" || ts=="dqbuf-monotonic","bad timestamp source");
        if (!lease) return;
        lease->check(dir);
        for (int i=0;i<3;++i) {
            if (i==2) retention::sync_dir(dir);
            if (pending[i]) lease->publish(name+tmp[i],name+dest[i]);
        }
        retention::sync_dir(dir);
    }

    std::string receipt(long frames,const std::string& rate,const std::string& output) const {
        return "{\"schema\":1,\"status\":\"complete\",\"source_json\":"+json_quote(name+".json")+
            ",\"source_video\":"+json_quote(name+".h264")+",\"output_video\":"+json_quote(name+".mp4")+
            ",\"source_sha256\":"+json_quote(hashes[0])+",\"packet_log_sha256\":"+json_quote(hashes[1])+
            ",\"metadata_sha256\":"+json_quote(hashes[2])+",\"output_sha256\":"+json_quote(output)+
            ",\"video_frames\":"+std::to_string(frames)+",\"playback_fps\":"+json_quote(rate)+
            ",\"event_id\":"+std::to_string(event)+",\"segment_index\":"+std::to_string(index)+
            ",\"close_reason\":"+json_quote(field(metadata,"close_reason"))+
            ",\"timing\":\"average-rate approximation; individual capture timestamps not preserved\"}\n";
    }

    void verify(const Json& report,const std::string& out_hash,long frames) const {
        require(number(report,"schema")==1 && field(report,"status")=="complete" &&
                field(report,"source_json")==name+".json" && field(report,"source_video")==name+".h264" &&
                field(report,"output_video")==name+".mp4" &&
                field(report,"source_sha256")==hashes[0] && field(report,"packet_log_sha256")==hashes[1] &&
                field(report,"metadata_sha256")==hashes[2] && field(report,"output_sha256")==out_hash &&
                number(report,"event_id")==event && number(report,"segment_index")==index &&
                number(report,"video_frames")==frames,"receipt mismatch");
    }

    long packets() const {
        auto bytes=number(metadata,"bytes");
        require(bytes && bytes==fs::file_size(file(".h264")),"size mismatch");
        return packet_frames(file(".packets.csv"),bytes,metadata.at("first_ts_ms").number(),
                             metadata.at("last_ts_ms").number());
    }
    void deliver(Lease& lease) {
        auto source=file(".h264"),pending=file(".pending.mp4"),out=file(".mp4");
        long frames=packets();
        require(frames>=2 && frame_count("ffprobe",source)==frames,"raw decode mismatch");
        double span=metadata.at("last_ts_ms").number()-metadata.at("first_ts_ms").number();
        const auto rate=playback_rate(frames,span);
        bool complete=has(".delivery.json"), intent=work(".output");
        bool final=has(".mp4"), partial=has(".pending.mp4");
        if (complete) require(final && !partial && !has(".delivery.json.part"),"inconsistent complete");
        else if (intent) require(final!=partial,"ambiguous output");
        else {
            require(!final && !partial && !has(".delivery.json.part"),"MP4 or receipt without intent");
            lease.check(dir);
            auto result=run({"ffmpeg","-nostdin","-hide_banner","-n","-r",rate,"-f","h264",
                "-i",source.string(),"-map","0:v:0","-c:v","copy","-movflags","+faststart",pending.string()});
            // Retry only before the output exists. An interrupted MP4 must
            // be reconciled against its intent, never blindly overwritten.
            if (result.status && !has(".pending.mp4") &&
                (result.status==75 || result.err.find("No space left on device")!=std::string::npos ||
                 result.err.find("Resource temporarily unavailable")!=std::string::npos ||
                 result.err.find("Input/output error")!=std::string::npos))
                throw store::Busy("temporary mux failure: "+result.err);
            require(!result.status,"ffmpeg failed: "+result.err);
        }
        auto output=final?out:pending;
        trusted(output);
        require(frame_count("ffprobe",output)==frames,"MP4 decode mismatch");
        auto sum=digest(output);
        std::string text=receipt(frames,rate,sum);
        if (intent) require(read_small(job(".output"))==text,"output intent mismatch");
        lease.check(dir);
        if (complete) {
            verify(parse_json(read_small(file(".delivery.json"))),sum,frames);
            retention::sync_dir(dir);
        } else {
            if (!intent) {
                sync_file(pending);
                retention::sync_dir(dir);
                commit_point("mp4-temp");
                lease.record(name+".output",text);
                commit_point("output-intent");
            }
            if (!final) lease.publish(name+".pending.mp4",name+".mp4");
            retention::sync_dir(dir);
            commit_point("mp4");
            auto part=file(".delivery.json.part");
            if (!has(".delivery.json.part")) {
                int rc=journal_put(lease.fd,(name+".delivery.json.part").c_str(),text.c_str());
                require(!rc,"cannot sync pending receipt");
            }
            require(read_small(part)==text,"receipt collision");
            sync_file(part);
            commit_point("receipt-temp");
            lease.check(dir);
            lease.publish(name+".delivery.json.part",name+".delivery.json");
            commit_point("complete");
        }
        if (work(".raw")) lease.clear(name+".raw");
        commit_point("clear-raw");
        if (work(".output")) lease.clear(name+".output");
        commit_point("clean");
        std::cout<<"[delivery] "<<(complete?"verified ":"complete ")<<name<<".json frames="<<frames<<"\n";
    }

    std::string media_option() const {
        if (!has(".h264") || !fs::file_size(file(".h264"))) {
            for (auto suffix:{".mp4",".part",".pending.mp4"})
                if (has(suffix) && fs::file_size(file(suffix))) return "review_partial";
            return "no_video";
        }
        try {
            require(has(".packets.csv") && !has(".part") && !has(".retiring") &&
                    fs::file_size(file(".packets.csv"))<=4*1024*1024 &&
                    fs::file_size(file(".h264"))<=UINT32_MAX,"incomplete");
            auto span=inspect_packets(file(".packets.csv"),fs::file_size(file(".h264")));
            playback_rate(span.frames,span.last-span.first);
            if (frame_count("ffprobe",file(".h264"))==span.frames) return "media_only";
        } catch (const std::runtime_error&) {}
        return "review_partial";
    }

    std::string classify(bool manual=false) {
        if (has(".retiring") || work(".retire")) return "retiring";
        inventory(manual);
        if (has(".delivery.json")) {
            auto report=parse_json(read_small(file(".delivery.json")));
            if (number(report,"schema")==1 && field(report,"status")=="failed") return "failed";
        }
        raw(nullptr);
        if (has(".delivery.json")) {
            require(has(".mp4") && !has(".pending.mp4") && !has(".delivery.json.part"),"incomplete receipt");
            auto count=packets();
            verify(parse_json(read_small(file(".delivery.json"))),digest(file(".mp4")),count);
            return work(".output") || work(".raw") ? "cleanup" : "complete";
        }
        if (work(".output")) {
            require(has(".mp4")!=has(".pending.mp4"),"ambiguous MP4");
            auto report=parse_json(read_small(job(".output")));
            verify(report,digest(file(has(".mp4")?".mp4":".pending.mp4")),packets());
            return "resume-output";
        }
        require(!has(".mp4") && !has(".pending.mp4") && !has(".delivery.json.part"),
                "unproven output");
        return has(".json") ? "deliver" : "resume-raw";
    }
    // A stopped job needs explicit operator action. Do not take a lease
    // (which may create files) on unjournaled or legacy recordings.
    void recover() {
        store::validate_run(dir);
        require(work(".lock"),"no existing journal lock");
        Lease lease(dir,name);
        require(!has(".retiring") && !work(".retire"),"retiring");
        inventory(true);
        bool held=work(".hold");
        bool empty=has(".delivery.json") && fs::file_size(file(".delivery.json"))==0;
        if (!empty && !held && !work(".raw") && !work(".output")) {
            require(classify()=="complete","no recoverable intent");
            std::cout<<"[recovery] already verified "<<name<<"\n";
            return;
        }
        require(work(".raw") || (!empty && !held && work(".output") && has(".delivery.json")),
                "raw proof missing");
        raw(nullptr);
        long frames=packets();
        require(frames>=2 && frame_count("ffprobe",file(".h264"))==frames,"invalid source");
        if (held) {
            require(read_small(job(".hold"))=="delivery stopped after retry budget or validation error\n",
                    "unknown hold reason");
        }
        require(!held || !work(".failure-hold"),"hold archive already exists");
        if (empty) {
            require(work(".output") && has(".mp4") && !has(".pending.mp4") &&
                    !has(".delivery.json.part"),"missing or ambiguous output proof");
        } else {
            // Reject failed records, collisions and unproven partial muxes.
            auto state=classify(true);
            require(state=="deliver" || state=="resume-output" || state=="cleanup",
                    "not an eligible retry");
        }
        if (work(".output")) {
            auto output=file(has(".mp4")?".mp4":".pending.mp4");
            auto rate=playback_rate(frames,metadata.at("last_ts_ms").number()-
                                    metadata.at("first_ts_ms").number());
            auto expected=receipt(frames,rate,digest(output));
            require(read_small(job(".output"))==expected && frame_count("ffprobe",output)==frames &&
                    (!has(".delivery.json.part") || read_small(file(".delivery.json.part"))==expected),
                    "output proof mismatch");
        }
        // Preserve the actual old inode. An existing history entry is never
        // overwritten. After a crash, the original intents still drive replay.
        auto archive=[&](int from,const std::string& suffix,const std::string& history) {
            lease.check(dir);
            auto leaf=name+suffix;
            require(journal_regular(from,leaf.c_str()) &&
                    !renameat2(from,leaf.c_str(),lease.state.jobs,(name+history).c_str(),RENAME_NOREPLACE)
                    && !fsync(lease.state.jobs) && !fsync(lease.fd),"cannot preserve recovery evidence");
        };
        if (empty) {
            archive(lease.fd,".delivery.json",".failure-empty");
            commit_point("archived-empty");
        }
        if (held) {
            archive(lease.state.jobs,".hold",".failure-hold");
            commit_point("archived-hold");
        }
        raw(&lease);
        deliver(lease);
    }

    void apply(bool retry=false) {
        Lease lease(dir,name);
        auto status=classify();
        if (status=="retiring") return;
        if (status=="failed") {
            require(retry && work(".raw") && !work(".output") && !has(".mp4") &&
                    !has(".pending.mp4") && !has(".delivery.json.part"),"failed record protected");
            raw(nullptr);
            auto report=file(".delivery.json");
            struct stat pinned{};
            require(!fstat(lease.fd,&pinned) &&
                    audit::inspect(dir,name,pinned.st_dev,{}).status=="failed",
                    "unverified failure identity");
            auto old=read_small(report);
            auto failure=name+".failure-"+digest(report);
            if (!work(failure.substr(name.size()))) lease.record(failure,old);
            require(read_small(dir/".jobs"/failure)==old,"failed receipt history mismatch");
            lease.check(dir);
            require(!unlinkat(lease.fd,report.filename().c_str(),0) && !fsync(lease.fd),"cannot archive failure");
        } else require(!retry,"no failed receipt to retry");
        raw(&lease);
        try {
            deliver(lease);
        } catch (const store::Busy&) {
            throw;
        } catch (const std::exception& failure) {
            // Only a verified, sealed source with no output in flight may
            // acquire a failed receipt. Conflicts are kept exactly as found.
            if (status=="deliver" && work(".raw") && !work(".output") &&
                !has(".delivery.json") && !has(".delivery.json.part") &&
                !has(".pending.mp4") && !has(".mp4")) {
                lease.check(dir);
                auto reason=std::string(failure.what()).substr(0,2048);
                auto text="{\"schema\":1,\"status\":\"failed\",\"source_json\":"+json_quote(name+".json")+
                    ",\"source_video\":"+json_quote(name+".h264")+",\"output_video\":"+json_quote(name+".mp4")+
                    ",\"error\":"+json_quote(reason)+"}\n";
                if (journal_put(lease.fd,(name+".delivery.json").c_str(),text.c_str()))
                    std::cerr<<"[delivery] failed receipt could not be committed\n";
            }
            throw;
        }
    }
};

// Deep checks are explicit and run only on event-only, closed copies.
// No lease acquisition, marker creation, repair or publication in this path.
int audit_copy(const fs::path& dir,bool assess) {
    retention::private_dir(dir);
    require(retention::run_name(dir) && dir.string().rfind("/var/lib/entrance-events/",0)!=0 &&
            !exists_at(dir/retention::marker) && !exists_at(dir/".jobs"),
            "expected an isolated run-NNNNNNNN copy without management files");
    struct stat before{};
    require(!lstat(dir.c_str(),&before),"cannot inspect copy");
    std::map<std::string,std::vector<fs::path>> groups;
    for (const auto& entry:fs::directory_iterator(dir)) {
        auto leaf=entry.path().filename().string();
        auto dot=leaf.find('.');
        auto stem=leaf.substr(0,dot);
        require(dot!=leaf.npos && journal_valid_name(stem.c_str()),"unexpected file in copy");
        require(leaf.substr(dot)!=".retiring" && leaf.substr(dot)!=".lock",
                "omit live or retiring groups from the offline copy");
        audit::member(entry.path(),before.st_dev);
        groups[stem].push_back(entry.path());
    }
    require(!groups.empty(),"no event files");
    int result=0;
    for (const auto& [stem,paths]:groups) {
        auto finding=audit::inspect(dir,stem,before.st_dev,paths);
        if (finding.status=="present") {
            try {
                Segment item(dir,stem);
                item.raw(nullptr);
                auto count=item.packets();
                auto j=audit::record(item.file(".delivery.json"),before.st_dev);
                item.verify(j,digest(item.file(".mp4")),count);
                finding={"verified","four hashes and packet ledger match"};
            } catch (const std::runtime_error& e) {
                finding={"invalid_media",e.what()};
            }
        }
        if (finding.status!="verified") result=1;
        std::cout<<"{\"run\":"<<json_quote(dir.filename().string())
                 <<",\"stem\":"<<json_quote(stem)<<",\"status\":"<<json_quote(finding.status)
                 <<",\"detail\":"<<json_quote(finding.detail);
        if (assess) {
            auto option=finding.status=="verified" ? "none" : Segment(dir,stem).media_option();
            std::cout<<",\"recovery\":"<<json_quote(option);
        }
        std::cout<<"}\n";
    }
    struct stat after{};
    require(!lstat(dir.c_str(),&after) && before.st_dev==after.st_dev &&
            before.st_ino==after.st_ino && before.st_ctim.tv_sec==after.st_ctim.tv_sec &&
            before.st_ctim.tv_nsec==after.st_ctim.tv_nsec,"copy changed during audit");
    std::cout.flush();
    require(std::cout.good(),"cannot write audit result");
    return result;
}

int reconcile(const fs::path& dir,bool repair) {
    store::validate_run(dir);
    std::set<std::string> names;
    auto collect=[&](const fs::path& folder) {
        for (auto& e:fs::directory_iterator(folder)) {
            auto n=e.path().filename().string();
            auto dot=n.find('.');
            auto stem=n.substr(0,dot);
            if (dot==n.npos || n.substr(dot)==".lock" || !journal_valid_name(stem.c_str())) continue;
            names.insert(stem);
        }
    };
    collect(dir);
    if (exists_at(dir/".jobs")) collect(dir/".jobs");
    std::vector<std::string> todo;
    int result=0;
    for (auto& n:names) {
        try {
            auto status=Segment(dir,n).classify();
            std::cout<<"[plan] "<<n<<" "<<status<<"\n";
            if (status!="retiring" && status!="failed") todo.push_back(n);
        } catch (const std::exception& e) {
            std::cerr<<"[protected] "<<n<<" "<<e.what()<<"\n";
            result=1;
        }
    }
    std::cout.flush();
    if (repair) for (auto& n:todo) {
        try { Segment(dir,n).apply(); }
        catch (const std::exception& e) {
            std::cerr<<"[protected] "<<n<<" "<<e.what()<<"\n";
            result=1;
        }
    }
    return result;
}
} // namespace

int delivery_main(int argc,char **argv) {
    // This executable has no other threads. ffmpeg inherits the same mask.
    umask(0077);
    try {
        std::string option=argc>1?argv[1]:"";
        if (option=="--audit-copy" || option=="--assess-copy") {
            if (argc!=3) return 2;
            try { return audit_copy(fs::absolute(argv[2]),option=="--assess-copy"); }
            catch (const std::exception& e) {
                std::cerr<<"[audit] "<<e.what()<<"\n";
                return 2;
            }
        }
        if (argc==4 && option=="--salvage") return salvage(argv[2],argv[3]);
        if (argc==3 && (option=="--plan" || option=="--repair"))
            return reconcile(fs::absolute(argv[2]),option=="--repair");
        if (argc!=2 && !(argc==3 && (option=="--retry" || option=="--recover"))) {
            std::cerr<<"usage: camera_delivery [--retry|--recover] EVENT.json | --audit-copy RUN | --assess-copy RUN | --plan RUN | --repair RUN | --salvage SOURCE.h264 PRIVATE_TMPFS_DIR\n";
            return 2;
        }
        auto path=fs::absolute(argv[argc-1]);
        require(path.extension()==".json","expected event metadata");
        Segment item(path.parent_path(),path.stem().string());
        if (option=="--recover") item.recover();
        else item.apply(argc==3);
        return 0;
    } catch (const store::Busy& e) {
        std::cerr<<"[delivery] "<<e.what()<<"\n";
        return 75;
    } catch (const std::exception& e) {
        std::cerr<<"[delivery] "<<e.what()<<"\n";
        return 1;
    }
}
