// One-shot health probe. Never changes the boot selector or controls a service.
#include "camera_process.h"
#include "../src/health/readiness.h"
#include <filesystem>
#include <fstream>
#include <sys/mman.h>
#include <iostream>
#include <climits>
#include <ctime>
using status_v2::Snapshot;

static uint64_t now_ns() {
    timespec ts{};
    if (clock_gettime(CLOCK_MONOTONIC,&ts)) throw std::runtime_error("clock");
    return uint64_t(ts.tv_sec)*1000000000+ts.tv_nsec;
}
static bool current(pid_t owner,Snapshot& s) {
    return status_v2::read_local(owner,s) && readiness::usable(s,owner,now_ns());
}
int main(int argc,char **argv) {
    try {
        if (argc==2 && std::string(argv[1])=="--source") {
            std::string version;
            std::getline(std::ifstream("/proc/sys/kernel/version"),version);
            if (version.rfind("#68 ",0)!=0) throw std::runtime_error("expected kernel #68");
            for (int waits=0; waits<80; ++waits) {
                if (camera::run({"fuser","/dev/video8"},2).status==0) {
                    execl("/opt/entrance/slot/source-check.py","source-check.py","30",(char*)nullptr);
                    throw std::runtime_error("cannot execute source check");
                }
                usleep(200000);
            }
            throw std::runtime_error("3A not ready");
        }
        const std::string pid=argc==2 ? argv[1] : "";
        if (pid.empty() || pid.find_first_not_of("0123456789")!=pid.npos ||
            std::stoll(pid)>INT_MAX || std::stoll(pid)<2)
            throw std::runtime_error("usage: camera_ready SUPERVISOR_PID | --source");
        const int owner=std::stoi(pid);
        auto bin=std::filesystem::canonical("/proc/self/exe").parent_path();
        // ExecStartPost can run during camera_demo's preflight. Only this
        // release's launcher may transition in place into its supervisor.
        uint64_t end=now_ns()+18000000000ULL;
        const auto exe="/proc/"+pid+"/exe";
        for (;;) {
            auto running=std::filesystem::canonical(exe);
            if (running==bin/"camera_service") break;
            if (running!=bin/"camera_demo") throw std::runtime_error("supervisor package mismatch");
            if (now_ns()>=end) throw std::runtime_error("launcher did not exec supervisor");
            usleep(50000);
        }
        Snapshot a{},b{};
        while (!current(owner,a)) {
            if (now_ns()>=end) throw std::runtime_error("no fresh capture, detection, preroll or storage");
            usleep(150000);
        }
        // File output isolates framemd5 from vendor libraries writing to stdout.
        camera::UniqueFd file(memfd_create("ready.frames",MFD_CLOEXEC));
        if (file.get()<0) throw std::runtime_error("cannot allocate frame log");
        auto path="/proc/"+std::to_string(getpid())+"/fd/"+std::to_string(file.get());
        auto r=camera::run({"ffmpeg","-nostdin","-y","-hide_banner","-loglevel","error","-xerror",
            "-err_detect","explode","-rtsp_transport","tcp","-probesize","32768","-analyzeduration","0",
            "-threads","1","-i","rtsp://127.0.0.1:8554/live","-an","-frames:v","31","-filter_threads","1",
            "-vf","scale=16:16","-threads:v","1","-vsync","0","-enc_time_base","1:90000","-f","framemd5",path},12);
        std::ifstream stream(path);
        std::string frames((std::istreambuf_iterator<char>(stream)),{});
        if (r.status || !readiness::cadence(frames)) throw std::runtime_error("RTSP cadence: "+r.err);
        if (!current(owner,b) || !readiness::advancing(a,b))
            throw std::runtime_error("stalled or replaced during decode");
        std::cout<<"ready owner="<<owner<<" instance="<<b.instance<<" recorder="<<b.recorder
                 <<" completed="<<b.frame.completed<<" accepted="<<b.frame.accepted
                 <<" preroll="<<b.frame.preroll_ready<<" free_mb="<<b.frame.free_mb<<" rtsp_frames=31\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr<<"[ready] "<<e.what()<<"\n";
        return 1;
    }
}
