// Process death and cleanup tests. All paths are under a fresh private root.
#include "../../tools/camera_json.h"
#include "../../tools/camera_process.h"
#include "../../src/service/lease.h"
extern "C" {
#include "../../src/storage/segment_io.h"
}
#include <cassert>
#include <iostream>
#include <map>
#include <tuple>
using namespace camera;
namespace fs=std::filesystem;
static const std::string name="event_20261212-120000-01";
static std::string delivery, cleaner, sample;
static fs::path root;

static std::string read_file(const fs::path& p) {
    std::ifstream f(p,std::ios::binary);
    assert(f);
    return {std::istreambuf_iterator<char>(f),{}};
}
static void record(const fs::path& dir,const char *phase=nullptr) {
    int pid=fork();
    assert(pid>=0);
    if (!pid) {
        if (phase) setenv("TEST_COMMIT_POINT",phase,1);
        int fd=open(dir.c_str(),O_DIRECTORY|O_RDONLY|O_CLOEXEC);
        segment_slot slot{};
        slot.spec.event=1;
        slot.spec.pre=3;
        slot.spec.post=2;
        slot.epoch=1;
        slot.last_seq=3;
        strcpy(slot.reason,"target_left");
        auto path=dir/name;
        assert(path.string().size()<sizeof slot.spec.base);
        strcpy(slot.spec.base,path.c_str());
        segment_io io{};
        assert(fd>=0 && segment_open(&io,fd,&slot.spec)==0);
        for (unsigned i=0;i<=3;++i) {
            rec packet{};
            packet.data=reinterpret_cast<unsigned char*>(sample.data());
            packet.len=static_cast<int>(sample.size());
            packet.key=1;
            packet.seq=packet.driver_seq=i;
            packet.epoch=1;
            packet.media_ns=(i+1)*40000000ULL;
            packet.ts_ms=packet.cap_ms=(i+1)*40;
            assert(!rec_copy(&packet,packet.data));
            assert(segment_write(&io,&packet)==0);
        }
        assert(!segment_finish(&io,fd,&slot,0));
        close(fd);
        _exit(0);
    }
    int st;
    assert(waitpid(pid,&st,0)==pid && status_code(st)==(phase ? 86 : 0));
}
static Result invoke(std::vector<std::string> args,int expected,const char *phase=nullptr) {
    if (phase) setenv("TEST_COMMIT_POINT",phase,1);
    auto result=run(args,20);
    unsetenv("TEST_COMMIT_POINT");
    if (result.status!=expected)
        std::cerr<<args[0]<<" "<<args.back()<<" exit="<<result.status<<" "<<result.err<<result.out;
    assert(result.status==expected);
    return result;
}
static auto snapshot(const fs::path& dir) {
    std::map<std::string,std::tuple<ino_t,long,long,std::string>> result;
    for (const auto& f:fs::recursive_directory_iterator(dir)) {
        if (!f.is_regular_file()) continue;
        struct stat st{};
        assert(!lstat(f.path().c_str(),&st));
        result[f.path()]=std::make_tuple(st.st_ino,st.st_mtim.tv_sec,st.st_mtim.tv_nsec,read_file(f.path()));
    }
    return result;
}
static void twice(const fs::path& dir,bool protected_only) {
    auto before=snapshot(dir);
    invoke({delivery,"--plan",dir},protected_only?1:0);
    assert(snapshot(dir)==before);
    auto first=invoke({delivery,"--repair",dir},protected_only?1:0);
    auto after=snapshot(dir);
    if (protected_only) {
        assert(after==before && !fs::exists(dir/(name+".delivery.json")));
    } else {
        auto j=parse_json(read_file(dir/(name+".delivery.json")));
        assert(j.at("status").text=="complete" && j.at("video_frames").number()==4);
        assert(!store::has_work(dir/name));
    }
    auto second=invoke({delivery,"--repair",dir},protected_only?1:0);
    assert(snapshot(dir)==after && second.out.find("[delivery] complete ")==std::string::npos);
}
static void sweep(const fs::path& folder,const char *point=nullptr) {
    invoke({cleaner,folder},point ? 86 : 0,point);
}
static void retire_test(const char *phase,unsigned serial) {
    auto archive=root/"recordings";
    char run[32];
    snprintf(run,sizeof run,"run-%08u",serial);
    auto dir=archive/run;
    fs::create_directory(dir);
    std::ofstream(dir/retention::marker)<<"";
    record(dir);
    auto ext=[&](std::string e){return dir/(name+e);};
    invoke({delivery,ext(".json")},0);
    auto unchanged=[&] {
        auto before=snapshot(dir);
        sweep(archive);
        assert(snapshot(dir)==before && fs::exists(ext(".mp4")));
    };
    if (!serial) {
        std::ofstream(dir/".keep")<<"";
        unchanged();
        fs::remove(dir/".keep");
        std::ofstream(ext(".keep"))<<"";
        unchanged();
        fs::remove(ext(".keep"));
        std::ofstream(ext(".unknown"))<<"";
        unchanged();
        fs::remove(ext(".unknown"));
        fs::create_hard_link(ext(".mp4"),root/"alias");
        unchanged();
        fs::remove(root/"alias");
        fs::rename(ext(".mp4"),root/"real");
        fs::create_symlink(root/"real",ext(".mp4"));
        unchanged();
        fs::remove(ext(".mp4"));
        fs::rename(root/"real",ext(".mp4"));
        auto bytes=read_file(ext(".h264"));
        std::ofstream(ext(".h264"))<<"corrupt";
        unchanged();
        std::ofstream(ext(".h264"))<<bytes;
        auto receipt=read_file(ext(".delivery.json"));
        std::ofstream(ext(".delivery.json"))<<"{\"schema\":1,\"status\":\"failed\"}";
        unchanged();
        std::ofstream(ext(".delivery.json"))<<receipt;
        fs::rename(ext(".delivery.json"),ext(".retiring"));
        unchanged();
        fs::rename(ext(".retiring"),ext(".delivery.json"));
        std::ofstream(dir/".jobs"/(name+".raw"))<<"pending";
        unchanged();
        fs::remove(dir/".jobs"/(name+".raw"));
        {
            store::Lease lock(dir,name);
            unchanged();
            invoke({delivery,ext(".json")},75);
        }
        std::cout<<"PASS keep, unknown, hardlink, symlink, hash, failed, unproven retiring, pending, lease\n";
    }
    sweep(archive,phase);
    if (std::string(phase)=="retiring") {
        std::ofstream(ext(".keep"))<<"";
        unchanged();
        fs::remove(ext(".keep"));
        auto proof=dir/".jobs"/(name+".retire");
        auto saved=read_file(proof);
        std::ofstream(proof)<<"wrong";
        unchanged();
        std::ofstream(proof)<<saved;
    }
    sweep(archive);
    for (auto suffix:{".h264",".packets.csv",".json",".mp4",".delivery.json",".retiring"})
        assert(!fs::exists(ext(suffix)));
    auto after=snapshot(dir);
    sweep(archive);
    assert(snapshot(dir)==after);
    std::cout<<"PASS retire "<<phase<<"\n";
}
#include "../../src/service/backlog.h"
static void receipt_audit() {
    auto archive=root/"integrity"/"recordings";
    auto old=archive/"run-00000001",live=archive/"run-00000002";
    auto copy=root/"offline"/"run-00000001";
    fs::create_directories(old);
    fs::create_directory(live);
    fs::create_directories(copy);
    std::ofstream(old/retention::marker)<<"";
    std::ofstream(live/retention::marker)<<"";
    record(old);
    invoke({delivery,old/(name+".json")},0);
    for (auto ext:{".json",".delivery.json",".h264",".mp4",".packets.csv"})
        fs::copy_file(old/(name+ext),copy/(name+ext));
    auto offline=[&](const std::string& status) {
        auto before=snapshot(copy);
        auto out=invoke({delivery,"--audit-copy",copy},status=="verified"?0:1);
        assert(parse_json(out.out).at("status").text==status);
        assert(before==snapshot(copy) && !fs::exists(copy/".jobs"));
    };
    auto light=[&](unsigned bad,unsigned media,unsigned failed) {
        auto before=snapshot(old);
        auto b=service::scan(archive,live,true,{},"",false);
        assert(!b.count && !b.pending && !b.conflicts && !b.orphan);
        assert(b.invalid_receipts==bad && b.invalid_media==media && b.failed_receipts==failed);
        assert(before==snapshot(old));
    };
    auto receipt=name+".delivery.json",video=name+".mp4";
    auto report=read_file(copy/receipt),mp4=read_file(copy/video);
    auto set=[&](const std::string& leaf,const std::string& data) {
        for (auto dir:{old,copy}) std::ofstream(dir/leaf,std::ios::binary)<<data;
    };
    light(0,0,0);
    offline("verified");
    invoke({delivery,"--audit-copy",old},2);
    auto wrong=report;
    wrong.replace(wrong.find(name+".mp4"),name.size(),"another");
    for (auto broken:std::vector<std::string>{"","{","{}",wrong,std::string(65537,'X')}) {
        set(receipt,broken);
        light(1,0,0);
        offline("invalid_receipt");
    }
    assert(!service::scan(archive,old,true,{},"",false).invalid_receipts);
    assert(!service::scan(archive,live,true,{},"",false,false).invalid_receipts);
    {
        store::Lease busy(old,name);
        light(0,0,0);
    }
    std::ofstream(old/".jobs"/(name+".retire"))<<"test";
    light(0,0,0);
    fs::remove(old/".jobs"/(name+".retire"));
    std::ofstream(old/(name+".retiring"))<<"test";
    light(0,0,0);
    fs::remove(old/(name+".retiring"));
    auto failed=report;
    failed.replace(failed.find("\"complete\""),10,"\"failed\",\"error\":\"encode failed\"");
    set(receipt,failed);
    light(0,0,1);
    offline("failed");
    set(receipt,report);
    set(video,"");
    // A ticket and a structurally valid receipt cannot authorize a broken MP4.
    auto ticket=old/".jobs"/(name+".raw");
    std::ofstream(ticket)<<"test";
    auto blocked=service::scan(archive,live,true,{},"",false);
    assert(blocked.conflicts==1 && !blocked.count && !blocked.pending &&
           blocked.invalid_media==1 && !blocked.orphan);
    fs::remove(ticket);
    light(0,1,0);
    offline("invalid_media");
    auto changed=mp4;
    changed.back()^=1;
    set(video,changed);
    light(0,0,0); // Byte-for-byte comparison belongs to the offline path.
    offline("invalid_media");
    set(video,mp4);
    auto incorrect=report;
    auto at=incorrect.find("\"video_frames\":4");
    assert(at!=std::string::npos);
    incorrect[at+15]='5';
    set(receipt,incorrect);
    offline("invalid_media");
    set(receipt,report);
    std::ofstream(copy/(name+".retiring"))<<"test";
    invoke({delivery,"--audit-copy",copy},2);
    fs::remove(copy/(name+".retiring"));
    fs::remove(copy/video);
    fs::create_symlink(old/video,copy/video);
    invoke({delivery,"--audit-copy",copy},2);
    fs::remove(copy/video);
    fs::create_hard_link(old/video,copy/video);
    invoke({delivery,"--audit-copy",copy},2);
    fs::remove(copy/video);
    fs::copy_file(old/video,copy/video);
    offline("verified");
    std::cout<<"PASS receipt audit, failed, damaged, digest, packet count, closed copies, locks and retirement\n";
}

static void recovery_tests() {
    for (auto trial:{"empty","held","archived-empty","archived-hold","missing-raw","missing-output",
                     "wrong-hash","bad-receipt","retiring","busy","archive-collision","foreign-hold"}) {
        std::string mode=trial;
        auto dir=root/("recovery-"+mode);
        fs::create_directory(dir);
        auto meta=dir/(name+".json"),receipt=dir/(name+".delivery.json"),jobs=dir/".jobs";
        auto hold=jobs/(name+".hold");
        bool held=mode=="held" || mode=="archived-hold" || mode=="foreign-hold";
        record(dir);
        if (held) {
            std::ofstream(hold)<<(mode=="foreign-hold"?"other\n":
                "delivery stopped after retry budget or validation error\n");
        } else {
            invoke({delivery,meta},86,"mp4");
            std::ofstream(receipt)<<(mode=="bad-receipt"?"{":"");
        }
        if (mode=="missing-raw") fs::remove(jobs/(name+".raw"));
        if (mode=="missing-output") fs::remove(jobs/(name+".output"));
        if (mode=="wrong-hash") std::ofstream(dir/(name+".mp4"))<<"bad";
        if (mode=="retiring") std::ofstream(jobs/(name+".retire"))<<"retire";
        if (mode=="archive-collision") std::ofstream(jobs/(name+".failure-empty"))<<"earlier";
        auto before=snapshot(dir);
        auto recover=std::vector<std::string>{delivery,"--recover",meta};
        if (mode=="busy") {
            store::Lease guard(dir,name);
            invoke(recover,75);
            assert(snapshot(dir)==before);
        } else if (mode=="empty" || mode=="held" || mode.rfind("archived-",0)==0) {
            invoke({delivery,"--repair",dir},1);
            assert(snapshot(dir)==before);
            if (mode.rfind("archived-",0)==0) invoke(recover,86,trial);
            invoke(recover,0);
            auto saved=snapshot(dir);
            auto evidence=jobs/(name+(held?".failure-hold":".failure-empty"));
            assert(before.at(held?hold:receipt)==saved.at(evidence));
            assert(parse_json(read_file(receipt)).at("status").text=="complete");
            assert(!fs::exists(hold) && !fs::exists(jobs/(name+".raw")) &&
                   !fs::exists(jobs/(name+".output")));
            invoke(recover,0);
            assert(saved==snapshot(dir));
        } else {
            invoke(recover,1);
            assert(snapshot(dir)==before);
        }
        std::cout<<"PASS recovery "<<mode<<"\n";
    }
}

static void inactive_run() {
    auto archive=root/"audit"/"recordings";
    auto old=archive/"run-00000001",live=archive/"run-00000002";
    fs::create_directories(old);
    fs::create_directory(live);
    std::ofstream(old/retention::marker)<<"";
    std::ofstream(live/retention::marker)<<"";
    record(old,"raw-files");
    uint64_t bytes=0;
    for (auto ext:{".part",".packets.part",".pending.json"}) bytes+=fs::file_size(old/(name+ext));
    auto before=snapshot(old);
    for (bool final:{false,true}) {
        auto b=service::scan(archive,live,true,{},"",final);
        assert(b.orphan==1 && b.orphan_bytes==bytes && !b.pending && !b.count && !b.conflicts);
    }
    assert(before==snapshot(old));
    assert(!service::scan(archive,old,true,{},"",false).orphan);
    assert(!service::scan(archive,live,true,{},"",false,false).orphan);
    {
        store::Lease busy(old,name);
        assert(!service::scan(archive,live,true,{},"",false).orphan);
    }
    std::ofstream(old/(name+".retiring"))<<"";
    assert(!service::scan(archive,live,true,{},"",false).orphan);
    std::cout<<"PASS inactive orphan group bytes="<<bytes<<std::endl;
}
int main(int argc,char **argv) {
    assert(argc==4);
    umask(0077);
    unsetenv("TEST_COMMIT_POINT");
    unsetenv("ENTRANCE_ARCHIVE_IDENTITY");
    char folder[]="/tmp/journal-check-XXXXXX";
    assert(mkdtemp(folder));
    root=folder;
    delivery=fs::absolute(argv[1]);
    cleaner=root/"camera_retention";
    fs::copy_file(argv[2],cleaner);
    sample=read_file(argv[3]);
    assert(!sample.empty());
    inactive_run();
    receipt_audit();
    recovery_tests();
    std::cout<<"fixture="<<root<<std::endl;
    for (auto phase:{"raw-files","prepared","video","index","payload-sync","metadata","sealed"}) {
        auto dir=root/phase;
        fs::create_directory(dir);
        record(dir,phase);
        twice(dir,std::string(phase)=="raw-files");
        std::cout<<"PASS raw "<<phase<<std::endl;
    }
    for (auto phase:{"mp4-temp","output-intent","mp4","receipt-temp","complete","clear-raw","clean"}) {
        auto dir=root/phase;
        fs::create_directory(dir);
        record(dir);
        invoke({delivery,dir/(name+".json")},86,phase);
        twice(dir,std::string(phase)=="mp4-temp");
        std::cout<<"PASS delivery "<<phase<<std::endl;
    }
    for (auto problem:{"raw-hash","output-hash","collision","unknown-schema","linked","unproven"}) {
        auto dir=root/problem;
        fs::create_directory(dir);
        record(dir,"video");
        std::string item=problem;
        if (item=="raw-hash") std::ofstream(dir/(name+".h264"))<<"changed";
        if (item=="output-hash") {
            invoke({delivery,dir/(name+".json")},86,"mp4");
            std::ofstream(dir/(name+".mp4"))<<"wrong";
        }
        if (item=="collision") std::ofstream(dir/(name+".json"))<<"existing";
        if (item=="unknown-schema") std::ofstream(dir/".jobs"/(name+".raw"))<<"PREPARED9";
        if (item=="linked") fs::create_hard_link(dir/(name+".h264"),dir/"hardlink");
        if (item=="unproven") fs::remove(dir/".jobs"/(name+".raw"));
        twice(dir,true);
        std::cout<<"PASS protect "<<problem<<std::endl;
    }
    auto retry=root/"retry";
    fs::create_directory(retry);
    record(retry);
    std::ofstream(retry/(name+".delivery.json"))<<"{\"schema\":1,\"status\":\"failed\",\"error\":\"old\"}";
    auto saved=snapshot(retry);
    invoke({delivery,"--repair",retry},0);
    assert(snapshot(retry)==saved);
    invoke({delivery,"--retry",retry/(name+".json")},1);
    assert(snapshot(retry)==saved);
    std::ofstream(retry/(name+".delivery.json"))<<"{\"schema\":1,\"status\":\"failed\",\"error\":\"old\","
        "\"source_json\":\""<<name<<".json\",\"source_video\":\""<<name<<".h264\","
        "\"output_video\":\""<<name<<".mp4\"}";
    invoke({delivery,"--retry",retry/(name+".json")},0);
    assert(store::has_work(retry/name));
    std::cout<<"PASS manual retry preserves history\n";
    auto broken=root/"broken";
    fs::create_directory(broken);
    std::string original=sample;
    sample.assign(128,'X');
    record(broken);
    sample=original;
    invoke({delivery,broken/(name+".json")},1);
    auto failed=parse_json(read_file(broken/(name+".delivery.json")));
    assert(failed.at("status").text=="failed" && !failed.at("error").text.empty());
    auto keep=snapshot(broken);
    invoke({delivery,"--repair",broken},0);
    assert(keep==snapshot(broken));
    std::cout<<"PASS invalid bitstream produces failed receipt without auto retry\n";
    fs::create_directory(root/"recordings");
    setenv("CAMERA_MAX_MIB","1",1);
    setenv("CAMERA_TARGET_MIB","0",1);
    setenv("ENTRANCE_VOLUME_MIN_MB","999999",1);
    unsigned serial=0;
    for (auto phase:{"retire-proof","retiring",".json",".h264",".mp4",".packets.csv"})
        retire_test(phase,serial++);
    std::cout<<"PASS 14 commit interruptions, 6 conflicts, 6 reclaim interruptions, repeat repair\n";
    fs::remove_all(root);
}
