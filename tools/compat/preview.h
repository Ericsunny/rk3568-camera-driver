#pragma once
#include "../../src/health/preview_live.h"
#include "../../src/health/evrec_memstats.h"
#include "../../src/resource/unique.h"
#include "../rkcammon_rtsp.h"
#include <dirent.h>

namespace rk_preview {
inline bool snapshot(int fd,preview_live& v) {
    for (int n=0;n<4;++n) {
        uint64_t a,b;
        if (pread(fd,&a,sizeof a,0)!=sizeof a || pread(fd,&v,sizeof v,0)!=sizeof v ||
            pread(fd,&b,sizeof b,0)!=sizeof b) return false;
        if (a==b && a==v.seq && !(a&1) && v.version==1 && v.count<=PREVIEW_SLOTS &&
            v.sampled_ns && evw_ns()-v.sampled_ns<2000000000ull) return true;
    }
    return false;
}
inline std::string sample(int pid,rk_rtsp::Reader& legacy,uint64_t birth) {
    const std::string proc="/proc/"+std::to_string(pid);
    camera::UniqueFd fd;
    if (DIR *dir=opendir((proc+"/fd").c_str())) {
        while (auto *e=readdir(dir)) {
            char name[96];
            auto len=readlinkat(dirfd(dir),e->d_name,name,sizeof name);
            if (len<1 || std::string(name,len)!="/memfd:" PREVIEW_MEMFD " (deleted)") continue;
            fd.reset(openat(dirfd(dir),e->d_name,O_RDONLY|O_CLOEXEC|O_NONBLOCK));
            break;
        }
        closedir(dir);
    }
    if (fd.get()<0) return legacy.sample(pid,birth);
    preview_live v{};
    struct stat st{};
    if (fstat(fd.get(),&st) || !S_ISREG(st.st_mode) || st.st_size!=sizeof v || !snapshot(fd.get(),v))
        return "RTSP       n/a (stale or incomplete preview)\n";
    rk_rtsp::Queues queues;
    if (v.count) for (const char *path:{"/net/tcp","/net/tcp6"}) {
        std::ifstream input(proc+path);
        rk_rtsp::tcp_rows(input,queues);
    }
    std::ostringstream out;
    out<<"RTSP       "<<v.count<<" clients\n";
    for (unsigned i=0;i<v.count;++i) {
        const auto& c=v.client[i];
        out<<"  fd "<<c.fd;
        auto inode=rk_rtsp::inode_for(proc,c.fd);
        if (!inode) { out<<"  n/a (connection changed)\n"; continue; }
        if (!c.playing) out<<" SETUP";
        else {
            out<<" PLAY  ring ";
            if (c.outside) out<<"outside ring";
            else out<<c.packets<<" frames / "<<std::fixed<<std::setprecision(1)<<c.ticks/90.<<" ms";
            out<<"  skip "<<c.skip<<"  evict "<<c.evict;
        }
        auto it=queues.find(inode);
        out<<"  TCP Send-Q "<<(it==queues.end()?"n/a":std::to_string(it->second)+" B")<<"\n";
    }
    return out.str();
}
}
