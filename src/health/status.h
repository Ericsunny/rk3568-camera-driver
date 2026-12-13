#pragma once
#include "channel.h"
#include "../resource/unique.h"
#include <cstddef>
#include <cstdio>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

// Linux local ABI only. One immutable snapshot per connection, no requests.
// A mismatched schema, length, process or uid must never be interpreted.
namespace status_v2 {
constexpr uint32_t schema=3;
struct Snapshot {
    uint32_t schema_version, length;
    int32_t owner, recorder;
    uint64_t instance, now_ns, pending, pending_bytes, oldest_s, conflicts;
    uint32_t queued, peak, delivered, errors, retries, closing, admission, scanning;
    progress_sample frame;
    uint64_t blocked_since_ns=0,orphans=0,orphan_bytes=0,orphan_oldest_s=0;
};
inline socklen_t address(sockaddr_un& a, pid_t owner, unsigned version=schema) {
    a.sun_family=AF_UNIX;
    int n=snprintf(a.sun_path+1,sizeof a.sun_path-1,"entrance.status.v%u.%u.%d",version,
                   static_cast<unsigned>(geteuid()),owner);
    return offsetof(sockaddr_un,sun_path)+1+n;
}
inline bool peer(int fd, pid_t expected=0) {
    ucred who{};
    socklen_t len=sizeof who;
    return !getsockopt(fd,SOL_SOCKET,SO_PEERCRED,&who,&len) && len==sizeof who &&
           who.uid==geteuid() && (!expected || who.pid==expected);
}
inline int endpoint() {
    return socket(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC|SOCK_NONBLOCK,0);
}
// Serve old readers an exact v1 prefix on their original address. Never send
// an extended packet to a client relying on MSG_TRUNC and strict size checks.
constexpr size_t v1_frame=offsetof(progress_sample,result_source_ns);
constexpr size_t v1_size=offsetof(Snapshot,frame)+v1_frame;
static_assert(v1_frame==368 && v1_size==464, "S20B wire layout changed");
// v4 extends the supervisor packet only. The recorder still sends v3 frames.
struct Archive {
    uint64_t audited_ns=0, invalid_receipts=0, invalid_media=0, failed_receipts=0, holds=0;
};
struct Extended { Snapshot base; Archive archive; };
static_assert(offsetof(Extended,archive)==576 && sizeof(Extended)==616,"archive status ABI");
struct Publisher {
    camera::UniqueFd current, previous, legacy, extended;
    static constexpr size_t v2_size=offsetof(Snapshot,frame)+offsetof(progress_sample,open_reject);
    static_assert(v2_size==480 && sizeof(Snapshot)==576, "status compatibility");
    static bool bind_local(camera::UniqueFd& socket,unsigned version) {
        sockaddr_un a{};
        auto len=address(a,getpid(),version);
        socket.reset(endpoint());
        int fd=socket.get();
        if (fd<0) return false;
        if (!bind(fd,reinterpret_cast<sockaddr*>(&a),len) && !listen(fd,8)) return true;
        socket.reset();
        return false;
    }
    bool open_local() {
        if (!bind_local(current,schema)) return false;
        if (!bind_local(previous,2) || !bind_local(legacy,1)) return false;
        if (!bind_local(extended,4)) extended.reset();
        return true;
    }
    static void serve(int fd,const Snapshot& value,unsigned compat,const Archive* extra=nullptr) {
        for (int i=0;fd>=0 && i<4;++i) {
            int client=accept4(fd,nullptr,nullptr,SOCK_CLOEXEC|SOCK_NONBLOCK);
            if (client<0) break;
            if (peer(client)) {
                if (extra) {
                    Extended v4{value,*extra};
                    v4.base.schema_version=4;
                    v4.base.length=sizeof v4;
                    (void)send(client,&v4,sizeof v4,MSG_DONTWAIT|MSG_NOSIGNAL);
                } else if (compat) {
                    Snapshot old=value;
                    old.schema_version=compat;
                    old.length=compat==1 ? v1_size : v2_size;
                    if (old.frame.serial) {
                        old.frame.version=compat;
                        old.frame.size=old.length-offsetof(Snapshot,frame);
                    }
                    (void)send(client,&old,old.length,MSG_DONTWAIT|MSG_NOSIGNAL);
                } else (void)send(client,&value,sizeof value,MSG_DONTWAIT|MSG_NOSIGNAL);
            }
            close(client);
        }
    }
    void publish(const Snapshot& value,const Archive& archive={}) {
        serve(current.get(),value,false);
        serve(previous.get(),value,2);
        serve(legacy.get(),value,1);
        serve(extended.get(),value,0,&archive);
    }
};
inline bool valid(const Snapshot& s, pid_t pid) {
    const auto& p=s.frame;
    return s.schema_version==schema && s.length==sizeof s && s.owner==pid &&
           s.instance && s.now_ns && (s.recorder>0 || (s.closing && s.recorder==-1)) &&
           (p.serial ? p.version==PROGRESS_VERSION && p.size==sizeof p &&
            p.instance==s.instance && p.sent_ns<=s.now_ns && p.phase>=STARTING &&
            p.phase<=DRAINING : !p.instance);
}
inline bool read_local(pid_t owner, Snapshot& s) {
    sockaddr_un a{};
    auto len=address(a,owner);
    int fd=endpoint();
    if (fd<0) return false;
    pollfd input{fd,POLLIN,0};
    bool ok=!connect(fd,reinterpret_cast<sockaddr*>(&a),len) && peer(fd,owner) &&
            poll(&input,1,600)>0 && recv(fd,&s,sizeof s,MSG_TRUNC)==sizeof s && valid(s,owner);
    close(fd);
    return ok;
}
}
