#pragma once
#include "lease.h"
#include "../resource/unique.h"
#include "../../tools/camera_json.h"
#include <cstdint>
#include <string>
#include <vector>

// A receipt without a journal is not a queued job. Bound this check to two
// small records and file metadata. Only the offline reader hashes payloads.
namespace audit {
namespace fs=std::filesystem;
struct Finding {
    std::string status;
    std::string detail;
};
inline void check(bool ok,const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}
inline struct stat member(const fs::path& path,dev_t device) {
    struct stat st{};
    check(!lstat(path.c_str(),&st) && S_ISREG(st.st_mode) && st.st_nlink==1 &&
          st.st_uid==geteuid() && st.st_dev==device && !(st.st_mode&0022),
          "missing or untrusted member");
    return st;
}
inline camera::Json record(const fs::path& file,dev_t device) {
    auto st=member(file,device);
    check(st.st_size>0 && st.st_size<=65536,"empty or oversized JSON");
    camera::UniqueFd fd(open(file.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK));
    struct stat pinned{};
    check(fd.get()>=0 && !fstat(fd.get(),&pinned) && pinned.st_dev==device &&
          pinned.st_ino==st.st_ino && pinned.st_size==st.st_size,"record changed");
    std::string data(st.st_size,'\0');
    size_t used=0;
    while (used<data.size()) {
        auto n=read(fd.get(),data.data()+used,data.size()-used);
        if (n<0 && errno==EINTR) continue;
        check(n>0,"short JSON read");
        used+=n;
    }
    char extra;
    check(read(fd.get(),&extra,1)==0,"record changed");
    return camera::parse_json(data);
}
inline const std::string& text(const camera::Json& j,const char* key) {
    const auto& v=j.at(key);
    check(v.type==camera::Json::String,"expected string");
    return v.text;
}
inline unsigned integer(const camera::Json& j,const char* key) {
    const auto& v=j.at(key);
    check(v.type==camera::Json::Number && v.text.find_first_not_of("0123456789")==v.text.npos &&
          v.number()<=UINT32_MAX,"expected unsigned integer");
    return static_cast<unsigned>(v.number());
}

inline Finding inspect(const fs::path& dir,const std::string& stem,dev_t device,
                       const std::vector<fs::path>& paths) {
    const auto file=[&](const char *ext){return dir/(stem+ext);};
    auto receipt=file(".delivery.json");
    if (!store::exists_at(receipt)) return {"orphan","no receipt"};
    const char* issue="invalid_receipt";
    try {
        auto j=record(receipt,device);
        check(integer(j,"schema")==1 && text(j,"source_json")==stem+".json" &&
              text(j,"source_video")==stem+".h264" && text(j,"output_video")==stem+".mp4",
              "receipt identity mismatch");
        if (text(j,"status")=="failed") {
            check(!text(j,"error").empty(),"missing failure reason");
            return {"failed","explicit failure"};
        }
        check(text(j,"status")=="complete" && integer(j,"video_frames")>=2,
              "invalid status or frame count");
        for (auto key:{"metadata_sha256","source_sha256","packet_log_sha256","output_sha256"}) {
            auto& hash=text(j,key);
            check(hash.size()==64 && hash.find_first_not_of("0123456789abcdef")==hash.npos,
                  "malformed SHA-256");
        }
        auto event=integer(j,"event_id"), segment=integer(j,"segment_index");
        issue="invalid_media";
        for (auto& p:paths) {
            auto ext=p.filename().string().substr(stem.size());
            check(ext==".json" || ext==".h264" || ext==".packets.csv" || ext==".mp4" ||
                  ext==".delivery.json" || ext==".keep","unexpected member");
            if (ext==".keep") member(p,device);
        }
        auto meta=record(file(".json"),device);
        check(integer(meta,"schema")==2 && meta.at("write_error").type==camera::Json::Bool &&
              !meta.at("write_error").boolean && fs::path(text(meta,"file")).filename()==stem+".h264" &&
              integer(meta,"event_id")==event && integer(meta,"segment_index")==segment,
              "metadata mismatch");
        auto bytes=integer(meta,"bytes");
        check(bytes && member(file(".h264"),device).st_size==bytes &&
              member(file(".packets.csv"),device).st_size>0 &&
              member(file(".mp4"),device).st_size>0,"empty or inconsistent payload");
        return {"present","content not hashed"};
    } catch (const std::runtime_error& e) { return {issue,e.what()}; }
}
} // namespace audit
