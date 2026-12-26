// SPDX-License-Identifier: GPL-2.0
// Single capture thread. Production owns open, mmap, stream and teardown.
#include "session.h"
#include <cerrno>
#include <initializer_list>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

namespace {
constexpr auto type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
enum Fault { Clean, Flag, Queue, Start, Fatal, Wrap, WrongDriver, WrongFmt, Initial, Late };
const char *names[] = {"clean","flag","queue","start","fatal","wrap","wrong-driver","wrong-fmt","initial","late"};
struct Trial {
    Fault wanted, observed;
    bool fake, trusted, streaming, injected, wrapped;
    int input, queued, delivered;
    unsigned long long drops;
    unsigned retries;
    unsigned dq, epoch;
    uint32_t previous;
    v4l2_format format;
} t;

int fail(int err) { errno = err; return -1; }

int mock(unsigned long op, void *arg) {
    if (op == VIDIOC_QUERYCAP) {
        auto *cap = static_cast<v4l2_capability *>(arg);
        strcpy(reinterpret_cast<char *>(cap->driver), t.wanted == WrongDriver ? "isp" : "vivid");
        cap->capabilities = V4L2_CAP_VIDEO_CAPTURE_MPLANE | V4L2_CAP_STREAMING;
    } else if (op == VIDIOC_ENUM_FMT) {
        auto *desc = static_cast<v4l2_fmtdesc *>(arg);
        if (desc->index) return fail(EINVAL);
        desc->pixelformat = V4L2_PIX_FMT_NV12;
    } else if (op == VIDIOC_S_FMT) {
        auto *fmt = static_cast<v4l2_format *>(arg);
        auto &f = fmt->fmt.pix_mp;
        f.num_planes = 1;
        f.plane_fmt[0].bytesperline = f.width + 16;
        f.plane_fmt[0].sizeimage = (f.width + 16) * f.height * 3 / 2;
        t.format = *fmt;
    } else if (op == VIDIOC_G_FMT) {
        auto *fmt = static_cast<v4l2_format *>(arg);
        *fmt = t.format;
        if (t.wanted == WrongFmt) fmt->fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12M;
    } else if (op == VIDIOC_QUERYBUF) {
        auto *b = static_cast<v4l2_buffer *>(arg);
        b->m.planes->length = 4 << 20;
        b->m.planes->m.mem_offset = b->index * (4 << 20);
    } else if (op == VIDIOC_QBUF) {
        if ((t.injected && t.wanted == Queue) || (t.wanted == Initial && t.queued == 1))
            return fail(EIO);
    } else if (op == VIDIOC_STREAMON && t.wanted == Start) {
        return fail(EIO);
    } else if (op == VIDIOC_DQBUF) {
        if (t.wanted == Late && !t.retries) return fail(EAGAIN);
        if (t.wanted == Fatal) return fail(EIO);
        auto *b = static_cast<v4l2_buffer *>(arg);
        b->index = t.dq % 4;
        b->flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
        b->timestamp.tv_sec = 1;
        b->sequence = UINT32_MAX - 1 + t.dq;
        b->m.planes->length = 4 << 20;
        b->m.planes->bytesused = t.format.fmt.pix_mp.plane_fmt[0].sizeimage;
        if (t.wanted == Flag) b->flags |= V4L2_BUF_FLAG_ERROR;
    } else if (op != VIDIOC_REQBUFS && op != VIDIOC_STREAMOFF && op != VIDIOC_STREAMON) {
        return fail(ENOTTY);
    }
    return 0;
}

int raw(int fd, unsigned long op, void *arg) {
    if (t.fake) return mock(op, arg);
    int rc;
    do { rc = ioctl(fd, op, arg); } while (rc < 0 && errno == EINTR);
    return rc;
}

bool inject(int fd, const char *name, int value = 1) {
    if (!t.fake) {
        v4l2_queryctrl q{};
        for (int i = 0; i < 1024; ++i) {
            q.id |= V4L2_CTRL_FLAG_NEXT_CTRL;
            if (raw(fd, VIDIOC_QUERYCTRL, &q)) return false;
            if (!strcmp(reinterpret_cast<char *>(q.name), name)) {
                v4l2_control c{q.id, value};
                if (raw(fd, VIDIOC_S_CTRL, &c)) return false;
                t.injected = true;
                return true;
            }
        }
        return false;
    }
    t.injected = true;
    return true;
}

// capture_open calls S_FMT first. Guard even its destructor's STREAMOFF
// and REQBUFS(0) when the actual opened fd fails identity verification.
int dispatch(int fd, unsigned long op, void *arg) {
    if (!t.trusted) {
        if (op != VIDIOC_S_FMT) return fail(EPERM);
        v4l2_capability cap{};
        if (raw(fd, VIDIOC_QUERYCAP, &cap)) return -1;
        auto caps = cap.capabilities & V4L2_CAP_DEVICE_CAPS ? cap.device_caps : cap.capabilities;
        if (memcmp(cap.driver, "vivid", 6) || !(caps & V4L2_CAP_VIDEO_CAPTURE_MPLANE) ||
            !(caps & V4L2_CAP_STREAMING)) {
            t.observed = WrongDriver;
            return fail(ENODEV);
        }
        if (t.input >= 0 && raw(fd, VIDIOC_S_INPUT, &t.input)) return -1;
        v4l2_fmtdesc desc{};
        desc.type = type;
        while (desc.index < 256 && !raw(fd, VIDIOC_ENUM_FMT, &desc)) {
            if (desc.pixelformat == V4L2_PIX_FMT_NV12) break;
            ++desc.index;
        }
        if (desc.pixelformat != V4L2_PIX_FMT_NV12) return fail(ENOTSUP);
        t.trusted = true;
    }
    if (op == VIDIOC_S_FMT) {
        auto &fmt = *static_cast<v4l2_format *>(arg);
        unsigned w = fmt.fmt.pix_mp.width, h = fmt.fmt.pix_mp.height;
        if (raw(fd, op, arg)) return -1;
        v4l2_format got{};
        got.type = type;
        if (raw(fd, VIDIOC_G_FMT, &got)) return -1;
        const auto &p = got.fmt.pix_mp;
        size_t size;
        printf("geometry requested=%ux%u actual=%ux%u fourcc=%08x planes=%u stride=%u sizeimage=%u\n",
               w,h,p.width,p.height,p.pixelformat,p.num_planes,p.plane_fmt[0].bytesperline,
               p.plane_fmt[0].sizeimage);
        if (got.type != type || p.width != w || p.height != h || nv12_layout(&p,&size) ||
            fmt.fmt.pix_mp.width != w || fmt.fmt.pix_mp.height != h ||
            fmt.fmt.pix_mp.pixelformat != p.pixelformat || fmt.fmt.pix_mp.num_planes != 1 ||
            fmt.fmt.pix_mp.plane_fmt[0].bytesperline != p.plane_fmt[0].bytesperline ||
            fmt.fmt.pix_mp.plane_fmt[0].sizeimage != p.plane_fmt[0].sizeimage) {
            t.observed = WrongFmt;
            return fail(ENOTSUP);
        }
        return 0;
    }
    if (op == VIDIOC_STREAMON && t.wanted == Start && !inject(fd,"Inject VIDIOC_STREAMON Error"))
        return fail(ENOTSUP);
    if (op == VIDIOC_STREAMON && !t.fake && t.wanted != Start && !inject(fd,"Wrap Sequence Number",t.wanted == Wrap)
        && t.wanted == Wrap) return fail(ENOTSUP);
    int rc = raw(fd,op,arg);
    if (op == VIDIOC_STREAMON) {
        t.streaming = !rc;
        if (rc && t.injected && t.wanted == Start) t.observed = Start;
    }
    if (op == VIDIOC_STREAMOFF && !rc) t.streaming = false;
    if (op == VIDIOC_QBUF) {
        if (!rc) ++t.queued;
        else if (!t.streaming) t.observed = Initial;
    }
    return rc;
}

bool give_back(capture_session &c, v4l2_buffer &b, unsigned epoch) {
    return epoch == t.epoch && !capture_requeue(&c,&b);
}

bool stream(capture_session &c) {
    if (t.wanted == Fatal && !inject(c.fd,"Inject Fatal Streaming Error")) return false;
    if (t.wanted == Flag && !inject(c.fd,"Inject V4L2_BUF_FLAG_ERROR")) return false;
    for (int tries = 0; tries < 300; ++tries) {
        pollfd p{c.fd,POLLIN,0};
        if (!t.fake && poll(&p,1,2000) <= 0) return false;
        v4l2_plane plane{};
        v4l2_buffer b{};
        b.type = type;
        b.memory = V4L2_MEMORY_MMAP;
        b.length = 1;
        b.m.planes = &plane;
        if (raw(c.fd,VIDIOC_DQBUF,&b)) {
            if (errno == EAGAIN) { ++t.retries; continue; }
            if (t.wanted == Fatal && t.injected && errno == EIO) t.observed = Fatal;
            return false;
        }
        if (capture_take(&c,&b,1)) {
            if ((b.flags & V4L2_BUF_FLAG_ERROR) && t.wanted == Flag && t.injected)
                t.observed = Flag; // teardown, never delivered
            return false;
        }
        if (t.wanted == Wrap && (!t.dq || !b.sequence)) printf("seq=%u\n",b.sequence);
        if (t.dq++) {
            uint32_t delta = b.sequence - t.previous;
            if (!delta || delta > 0x7fffffff) return false;
            if (t.previous == UINT32_MAX && b.sequence == 0) t.wrapped = true;
            t.drops += delta - 1;
        }
        t.previous = b.sequence;
        ++t.delivered;
        if (give_back(c,b,t.epoch-1) || c.slots[b.index].owner != USER_FRAME) return false;
        if (t.wanted == Queue && !inject(c.fd,"Inject VIDIOC_QBUF Error")) return false;
        if (!give_back(c,b,t.epoch)) {
            if (t.wanted == Queue && t.injected && c.slots[b.index].owner == USER_FRAME)
                t.observed = Queue;
            return false;
        }
        if (t.wanted == Queue) return false;
        if (t.delivered >= 6 && (t.wanted != Wrap || t.wrapped)) return true;
    }
    return false;
}

bool run(const char *path, int w, int h, int input, Fault fault, bool fake) {
    unsigned epoch = t.epoch + 1;
    t = {};
    t.epoch = epoch;
    t.input = input;
    t.fake = fake;
    t.wanted = fault;
    capture_session c{};
    c.fd = -1;
    bool opened = !capture_open(&c,path,w,h,4,0,0,dispatch);
    int buffers = c.nbufs;
    bool ok = opened && stream(c);
    if (opened) capture_close(&c);
    bool expected = fault == Clean || fault == Wrap || fault == Late;
    bool pass = (expected ? ok : !ok && t.observed == fault) &&
                (fault != Late || t.retries == 1) && !t.streaming && c.fd == -1 && !c.device && !c.map[0];
    printf("epoch=%u case=%s buffers=%d delivered=%d gaps=%llu wrap=%d observed=%s pass=%d\n",
           epoch,names[fault],buffers,t.delivered,t.drops,t.wrapped,names[t.observed],pass);
    return pass;
}

bool vivid_node(const char *path) {
    struct stat st{};
    if (strncmp(path,"/dev/video",10) || !path[10] ||
        strspn(path+10,"0123456789") != strlen(path+10) ||
        lstat(path,&st) || !S_ISCHR(st.st_mode) || major(st.st_rdev) != 81) return false;
    char name[96];
    snprintf(name,sizeof(name),"/sys/dev/char/81:%u/name",minor(st.st_rdev));
    FILE *f = fopen(name,"r");
    if (!f) return false;
    bool valid = fgets(name,sizeof(name),f) && !strncmp(name,"vivid",5);
    fclose(f);
    return valid;
}
}

int main(int argc,char **argv) {
    if (argc == 2 && !strcmp(argv[1],"--selftest")) {
        FILE *backing = tmpfile();
        if (!backing || ftruncate(fileno(backing),16 << 20)) return 1;
        char path[64];
        snprintf(path,sizeof(path),"/proc/self/fd/%d",fileno(backing));
        for (int i = 0; i <= Late; ++i)
            if (!run(path,640,360,-1,Fault(i),true) || !run(path,1920,1080,-1,Clean,true))
                return 1;
        fclose(backing);
        return 0;
    }
    if (argc != 4 || strcmp(argv[1],"--vivid") || !vivid_node(argv[2]) ||
        strlen(argv[3]) != 1 || !strchr("0123",argv[3][0])) {
        fprintf(stderr,"usage: vivid-lab --selftest | --vivid /dev/videoN INPUT(0..3), vivid only\n");
        return 2;
    }
    int failures = 0;
    for (int i : {0,1}) {
        failures += !run(argv[2],i ? 1920:640,i ? 1080:360,argv[3][0]-'0',Clean,false);
    }
    if (failures < 2) {
        for (Fault f : {Flag, Queue, Start, Fatal, Wrap}) {
            failures += !run(argv[2],640,360,argv[3][0]-'0',f,false);
            failures += !run(argv[2],640,360,argv[3][0]-'0',Clean,false);
        }
    }
    return failures ? 1 : 0;
}
