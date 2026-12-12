// Exercise the real PID probe across exec. The camera, state and FFmpeg are fixtures.
#include "../../src/health/readiness.h"
#include <cassert>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sys/wait.h>

namespace fs=std::filesystem;
static uint64_t now_ns() {
    timespec t{};
    assert(clock_gettime(CLOCK_MONOTONIC,&t)==0);
    return t.tv_sec*1000000000ULL+t.tv_nsec;
}
static int supervise(pid_t probe) {
    status_v2::Publisher publisher;
    assert(publisher.open_local());
    status_v2::Snapshot s{};
    s.schema_version=status_v2::schema;
    s.length=sizeof s;
    s.owner=getpid();
    s.recorder=getpid();
    s.instance=42;
    auto& f=s.frame;
    f.version=PROGRESS_VERSION;
    f.size=sizeof f;
    f.instance=s.instance;
    f.phase=CAPTURING;
    f.preroll_ready=f.epoch=f.generation=1;
    f.health=DETECT_OK;
    f.volume_state=VOL_READY;
    f.free_mb=2000;
    for (int i=0;i<500;i++) {
        int status=0;
        int done=waitpid(probe,&status,WNOHANG);
        if (done==probe) return WIFEXITED(status)?WEXITSTATUS(status):2;
        assert(done==0);
        s.now_ns=f.complete_ns=f.valid_ns=f.sent_ns=now_ns();
        f.volume_sample_ms=s.now_ns/1000000;
        ++f.completed;
        ++f.accepted;
        ++f.serial;
        publisher.publish(s);
        usleep(10000);
    }
    return 3;
}
int main(int argc,char **argv) {
    const auto name=fs::path(argv[0]).filename();
    if (name=="ffmpeg") {
        usleep(50000);
        std::ofstream out(argv[argc-1]);
        for (int i=0;i<31;++i) out<<"0, 0, "<<i*3000<<", 0, 0, frame\n";
        return out.good()?0:1;
    }
    if (name=="camera_service") return supervise(std::stoi(argv[1]));
    if (name=="camera_demo") {
        std::string owner=std::to_string(getpid());
        pid_t probe=fork();
        assert(probe>=0);
        if (!probe) {
            execl("./camera_ready","camera_ready",owner.c_str(),(char*)nullptr);
            _exit(126);
        }
        // The old probe exited immediately on seeing the launcher.
        usleep(350000);
        int status=0;
        assert(waitpid(probe,&status,WNOHANG)==0);
        execl("./camera_service","camera_service",std::to_string(probe).c_str(),(char*)nullptr);
        return 4;
    }
    assert(argc==2);
    char path[]="/tmp/ready-exec-XXXXXX";
    assert(mkdtemp(path));
    fs::path dir(path);
    for (auto file:{"ffmpeg","camera_service","camera_demo"})
        fs::copy_file("/proc/self/exe",dir/file);
    fs::copy_file(argv[1],dir/"camera_ready");
    auto run=[&](bool launch) {
        std::string owner=std::to_string(getpid());
        auto child=fork();
        assert(child>=0);
        if (!child) {
            if (chdir(path) || setenv("PATH",path,1)) _exit(125);
            if (launch) execl("./camera_demo","camera_demo",(char*)nullptr);
            else execl("./camera_ready","camera_ready",owner.c_str(),(char*)nullptr);
            _exit(126);
        }
        int status=0;
        assert(waitpid(child,&status,0)==child && WIFEXITED(status));
        return WEXITSTATUS(status);
    };
    int wrong=run(false), same=run(true);
    fs::remove_all(dir);
    assert(wrong==1 && same==0);
    std::cout<<"PASS readiness across same-PID exec, unrelated executable rejected\n";
}
