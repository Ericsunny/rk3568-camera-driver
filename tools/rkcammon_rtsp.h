// Read-only adapter for the deployed entrance30 recorder. No frame payload is read.
#pragma once
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <map>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

namespace rk_rtsp {
// LP64 offsets verified against the release source and the executable's symbols.
// The note at 0x254 is specific to this PIE. Reject every other image.
constexpr unsigned char note[] = {4,0,0,0,20,0,0,0,3,0,0,0,'G','N','U',0,
    0xd2,0x88,0xca,0x83,0x22,0x08,0x99,0x95,0x56,0x99,0xae,0x5a,0xc8,0x59,0xae,0x1a,0xfb,0x63,0xd4,0xb2};
constexpr size_t clients_address = 0x463018, bounds_address = 0x463678, slots = 10;
struct Client {
    int32_t used, playing, done;
    char reserved1[12];
    int32_t fd;
    char reserved2[40];
    uint32_t ssrc;
    uint64_t cursor;
    char reserved3[40];
    uint64_t skip, evict;
    char reserved4[16];
    bool live() const { return used == 1 && !done && fd >= 0; }
    bool same(const Client &o) const {
        return live() && o.live() && fd == o.fd && playing == o.playing && ssrc == o.ssrc;
    }
};
struct Entry { char reserved[20]; uint32_t ts90; uint64_t tag; };
struct Ring { uint64_t oldest, next; std::array<Entry,64> entries; };
static_assert(sizeof(Client)==152 && offsetof(Client,skip)==120 && sizeof(Entry)==32, "RTSP ABI");
using Clients = std::array<Client,slots>;
using Queues = std::map<uint64_t,uint32_t>;

inline void tcp_rows(std::istream &in, Queues &result) {
    std::string line;
    while (std::getline(in,line)) {
        unsigned tx;
        unsigned long long inode;
        if (std::sscanf(line.c_str(), " %*u: %*s %*s 01 %x:%*x %*s %*s %*u %*u %llu",
                        &tx, &inode) == 2 && inode) result[inode] = tx;
    }
}
inline uint64_t inode_for(const std::string &proc, int fd) {
    struct stat st{};
    return stat((proc+"/fd/"+std::to_string(fd)).c_str(),&st)==0 && S_ISSOCK(st.st_mode)
        ? st.st_ino : 0;
}
inline std::string lag(const Ring &r, uint64_t cursor) {
    if (r.oldest > r.next || r.next-r.oldest > r.entries.size() || cursor > r.next) return "n/a";
    if (cursor < r.oldest) return "outside ring";
    if (cursor == r.next) return "0 frames / 0 ms";
    const auto &cur=r.entries[cursor % r.entries.size()];
    const auto &last=r.entries[(r.next-1) % r.entries.size()];
    if (cur.tag != cursor || last.tag != r.next-1) return "n/a";
    std::ostringstream out;
    out << r.next-cursor << " frames / " << std::fixed << std::setprecision(1)
        << static_cast<uint32_t>(last.ts90-cur.ts90)/90.0 << " ms";
    return out.str();
}

class Reader {
    int mem = -1;
    uint64_t base = 0, start = 0;
    int recorder = -1;
    std::string proc, error;
    bool read_at(size_t addr, void *data, size_t bytes) const {
        return pread(mem,data,bytes,static_cast<off_t>(base+addr))==static_cast<ssize_t>(bytes);
    }
    void attach(int pid, uint64_t birth) {
        if (mem>=0) close(mem);
        mem=-1;
        recorder=pid;
        start=birth;
        proc="/proc/"+std::to_string(pid);
        error="recorder unavailable";
        if (!pid) return;
        std::string exe=proc+"/exe";
        unsigned char observed[sizeof(note)];
        std::ifstream image(exe,std::ios::binary);
        error="recorder image unavailable";
        if (!image.seekg(0x254).read(reinterpret_cast<char *>(observed),sizeof(observed))) return;
        error="unsupported recorder build";
        if (std::memcmp(note,observed,sizeof(note))) return;
        error="recorder mapping unavailable";
        struct stat st{};
        if (stat(exe.c_str(),&st)<0) return;
        std::ifstream maps(proc+"/maps");
        std::string line;
        while (std::getline(maps,line)) {
            unsigned long long addr, offset, inode;
            unsigned dev_major,dev_minor;
            char perms[5]{};
            if (std::sscanf(line.c_str(),"%llx-%*[^ ] %4s %llx %x:%x %llu",
                            &addr,perms,&offset,&dev_major,&dev_minor,&inode)!=6 ||
                offset || std::strcmp(perms,"r-xp") || inode!=st.st_ino ||
                makedev(dev_major,dev_minor)!=st.st_dev) continue;
            base=addr;
            mem=open((proc+"/mem").c_str(),O_RDONLY|O_CLOEXEC);
            error="recorder statistics inaccessible";
            return;
        }
    }
public:
    Reader() = default;
    Reader(const Reader &) = delete;
    Reader &operator=(const Reader &) = delete;
    ~Reader() { if (mem>=0) close(mem); }
    std::string sample(int pid, uint64_t birth) {
        if (pid!=recorder || birth!=start) attach(pid,birth);
        if (mem<0) return "RTSP       n/a ("+error+")\n";
        Clients first{}, last{};
        if (!read_at(clients_address,&first,sizeof(first))) return "RTSP       n/a (recorder changed)\n";
        std::array<uint64_t,slots> inodes{};
        size_t count=0;
        for (size_t i=0;i<slots;++i) if (first[i].live()) {
            ++count;
            inodes[i]=inode_for(proc,first[i].fd);
        }
        if (!count) return "RTSP       0 clients\n";
        Queues queues;
        for (const char *file : {"/net/tcp","/net/tcp6"}) {
            std::ifstream table(proc+file);
            tcp_rows(table,queues);
        }
        Ring ring{};
        uint64_t bounds[2]{};
        // Snapshot the cursor and verify the producer did not change the ring meanwhile.
        bool ring_ok=read_at(bounds_address,&ring,sizeof(ring));
        if (!read_at(clients_address,&last,sizeof(last))) return "RTSP       n/a (recorder changed)\n";
        ring_ok=ring_ok && read_at(bounds_address,bounds,sizeof(bounds)) &&
                bounds[0]==ring.oldest && bounds[1]==ring.next;
        std::ostringstream out;
        out << "RTSP       " << count << (count==1 ? " client\n" : " clients\n");
        for (size_t i=0;i<slots;++i) {
            if (!first[i].live()) continue;
            const auto &c=last[i];
            out << "  c" << i;
            if (!first[i].same(c) || !inodes[i] || inode_for(proc,c.fd)!=inodes[i]) {
                out << "  n/a (connection changed or inaccessible)\n";
                continue;
            }
            if (c.playing)
                out << " PLAY  ring " << (ring_ok ? lag(ring,c.cursor) : "n/a")
                    << "  skip " << c.skip << "  evict " << c.evict;
            else out << " SETUP  ring n/a  skip n/a  evict n/a";
            auto q=queues.find(inodes[i]);
            out << "  TCP Send-Q " << (q==queues.end() ? "n/a" : std::to_string(q->second)+" B") << '\n';
        }
        return out.str();
    }
};
}
