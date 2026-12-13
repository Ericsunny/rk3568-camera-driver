#define _GNU_SOURCE
#include "worker.h"
#include "../config/recorder_options.h"
#include <dirent.h>
#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <unistd.h>

struct sample {
    struct v4l2_buffer b;
    struct v4l2_plane plane;
    uint64_t driver_ns, dq_ns;
};
struct sampler {
    enum side_mode mode;
    uint32_t last, phase, generation;
    int have_phase;
    uint64_t dq, q, breaks, skipped;
};

/* Always use two separate plane descriptors. A new DQ must not overwrite
 * the descriptor needed to return the previous slot. */
static int take(struct capture_session *c,struct sampler *s,struct sample *a)
{
    *a=(struct sample){0};
    a->b=(struct v4l2_buffer){.type=V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE,
        .memory=V4L2_MEMORY_DMABUF,.length=1,.m.planes=&a->plane};
    if (c->io(c->fd,VIDIOC_DQBUF,&a->b)) return errno==EAGAIN ? 0 : -1;
    a->dq_ns=ep_now();
    if (capture_take(c,&a->b,1)) return -1;
    a->driver_ns=(uint64_t)a->b.timestamp.tv_sec*1000000000 + a->b.timestamp.tv_usec*1000ULL;
    if (s->dq && a->b.sequence!=s->last+1u) ++s->breaks;
    s->last=a->b.sequence;
    ++s->dq;
    return 1;
}

static int skip(struct capture_session *c,struct sampler *s,struct sample *a)
{
    if (capture_requeue(c,&a->b)) return -1;
    ++s->q;
    ++s->skipped;
    return 0;
}

/* Return 1 with exactly one owned input, 0 with none, or -1 for session
 * teardown. Bound a drain even if the ISP refills each released slot. */
static int select_frame(struct capture_session *c,struct sampler *s,struct sample pair[2],
                        struct sample **selected)
{
    struct sample *a=pair;
    int rc=take(c,s,a);
    if (rc<=0) return rc;
    if (s->mode==SIDE_LATEST || s->mode==SIDE_HALF) {
        for (int i=1;i<c->nbufs;++i) {
            struct sample *next=&pair[i&1];
            rc=take(c,s,next);
            if (rc<0) return -1;
            if (!rc) break;
            if (skip(c,s,a)) return -1;
            a=next;
        }
        if (s->mode==SIDE_HALF) {
            if (!s->have_phase) {
                s->phase=a->b.sequence&1u;
                s->have_phase=1;
                fprintf(stderr,"latest15 gen=%u phase=%u\n",s->generation,s->phase);
            }
            if ((a->b.sequence&1u)!=s->phase) return skip(c,s,a);
        }
    } else if (s->mode==SIDE_BUDGET && a->dq_ns>=a->driver_ns &&
               a->dq_ns-a->driver_ns>SIDE_BUDGET_NS) {
        return skip(c,s,a);
    }
    *selected=a;
    return 1;
}

int selfpath_worker(char **av, const struct worker_ops *ops)
{
    struct sampler sampler={.mode=side_parse(av[9])};
    if (sampler.mode==SIDE_INVALID) return 1;
    if (!recorder_uint(av[2],1,INT_MAX) || !recorder_uint(av[7],1,INT_MAX) ||
        !recorder_number("--det-score",av[5]) || !recorder_number("--obj-thresh",av[6]) ||
        (strcmp(av[8],"contiguous") && strcmp(av[8],"reference"))) return 1;
    unsigned generation = (unsigned)strtoul(av[2],NULL,10);
    sampler.generation=generation;
    pid_t parent = (pid_t)strtol(av[7],NULL,10);
    if (prctl(PR_SET_PDEATHSIG,SIGTERM) || getppid()!=parent) return 1;
    DIR *dir=opendir("/proc/self/fd");
    if (!dir) return 1;
    struct dirent *entry;
    while ((entry=readdir(dir))) {
        int fd=atoi(entry->d_name);
        if (fd>3 && fd!=dirfd(dir)) close(fd);
    }
    closedir(dir);
    struct side_config cfg={.device=av[3],.model=av[4],.score=strtof(av[5],NULL),
        .object_threshold=strtof(av[6],NULL),.contiguous=!strcmp(av[8],"contiguous")};
    struct capture_session c={.fd=-1};
    const char *scan=av[8];
#if defined(__aarch64__) && defined(__ARM_NEON)
    if (cfg.contiguous) scan="neon";
#endif
    fprintf(stderr,"selfpath worker scan=%s policy=%s\n",scan,side_name(sampler.mode));
    uint64_t serial=0,lost=0;
    if (ops->init(&cfg) || capture_open(&c,cfg.device,640,360,4,1,0,ops->io)) return 1;
    while (c.w==640 && c.h==360) {
        struct pollfd p={.fd=c.fd,.events=POLLIN};
        struct sample pair[2], *a=NULL;
        if (poll(&p,1,1000)!=1 || !(p.revents&POLLIN) || (p.revents&(POLLERR|POLLHUP|POLLNVAL))) break;
        int rc=select_frame(&c,&sampler,pair,&a);
        if (rc<0) break;
        if (!rc) continue;
        struct side_packet msg={.generation=generation,.driver_seq=a->b.sequence,
            .driver_ns=a->driver_ns,.dq_ns=a->dq_ns,.skipped=sampler.skipped,.breaks=sampler.breaks,
            .dq_total=sampler.dq,.serial=++serial,.send_lost=lost};
        sampler.skipped=0;
        unsigned index=a->b.index;
        int fd=mpp_buffer_get_fd(c.input[index]);
        if (fd<0 || ops->scale(c.map[index],c.w,c.h,c.stride,fd)) break;
        msg.scale_ns=ep_now();
        if (capture_requeue(&c,&a->b)) break;
        msg.q_total=++sampler.q;
        msg.qbuf_ns=ep_now();
        if (ops->infer(&msg.detection)) break;
        msg.ready_ns=ep_now();
        struct timespec cpu;
        if (!clock_gettime(CLOCK_PROCESS_CPUTIME_ID,&cpu))
            msg.cpu_ns=(uint64_t)cpu.tv_sec*1000000000+cpu.tv_nsec;
        ssize_t sent=send(3,&msg,sizeof(msg),MSG_NOSIGNAL|MSG_DONTWAIT);
        if (sent<0 && errno==EAGAIN) ++lost;
        else if (sent!=sizeof(msg)) break;
    }
    capture_close(&c);
    return 1;
}
