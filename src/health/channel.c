#include "channel.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

int channel_open(struct progress_channel *c)
{
    const char *id=getenv("ENTRANCE_PROGRESS_ID");
    if (!id) return 0;
    char *end;
    errno=0;
    uint64_t instance=strtoull(id,&end,10);
    int type=0, flags=fcntl(PROGRESS_FD,F_GETFL);
    socklen_t n=sizeof type;
    if (!instance || *end || errno || flags<0 || !(flags&O_NONBLOCK) ||
        getsockopt(PROGRESS_FD,SOL_SOCKET,SO_TYPE,&type,&n) || type!=SOCK_SEQPACKET ||
        fcntl(PROGRESS_FD,F_SETFD,FD_CLOEXEC)) return -1;
    c->active=1;
    c->latest.instance=instance;
    c->latest.version=PROGRESS_VERSION;
    c->latest.size=sizeof c->latest;
    return 0;
}

void channel_control(struct progress_channel *c)
{
    if (!c->active) return;
    for (int i=0;i<8;++i) {
        struct admission a;
        ssize_t n=recv(PROGRESS_FD,&a,sizeof a,MSG_DONTWAIT|MSG_TRUNC);
        if (n<=0) break;
        if (n==sizeof a && a.version==PROGRESS_VERSION && a.instance==c->latest.instance)
            c->latest.admission=a.flags;
    }
}

void channel_publish(struct progress_channel *c,uint64_t now,unsigned stage)
{
    if (!c->active) return;
    if (now>=c->next_ns || stage!=c->latest.phase || c->pending) {
        c->latest.phase=stage;
        c->latest.sent_ns=now;
        ++c->latest.serial;
        ssize_t n=send(PROGRESS_FD,&c->latest,sizeof c->latest,MSG_NOSIGNAL|MSG_DONTWAIT);
        c->pending=n<0 && (errno==EAGAIN || errno==EINTR);
        c->next_ns=now+500000000;
    }
}

int channel_valid(const struct progress_sample *old,const struct progress_sample *m,
                  uint64_t instance,uint64_t now)
{
    return m->size==sizeof *m && m->version==PROGRESS_VERSION && m->instance==instance &&
           m->serial>old->serial && m->phase>=STARTING && m->phase<=DRAINING &&
           m->sent_ns>=old->sent_ns && m->sent_ns<=now && m->epoch>=old->epoch &&
           m->completed>=old->completed && m->complete_ns>=old->complete_ns &&
           m->complete_ns<=m->sent_ns && m->dq_ns<=m->sent_ns &&
           (m->completed==old->completed ? m->complete_ns==old->complete_ns :
                                            m->complete_ns>old->complete_ns);
}
