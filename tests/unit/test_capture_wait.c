/* Linux SDK headers only. Link the recorder's real wait and recovery paths
 * with a simulated clock, two poll fds, mmap on /dev/zero and ioctl doubles.
 * Unused vendor functions are discarded at link time. */
#define main recorder_main
#include "../../tools/evrec.c"
#undef main
#include <assert.h>
#include <stdarg.h>

enum scenario { SILENT, SIDE, INTERRUPTED, AGAIN, ERROR, NORMAL, STOP };
static enum scenario mode;
static uint64_t ns;
static int polls, dqs, opens, starts, fail_idr, notified, fail_qbuf, fail_dq;
static unsigned stride = 1920;
static unsigned queues, streamoffs;

int __wrap_clock_gettime(clockid_t clock, struct timespec *ts)
{
    assert(clock == CLOCK_MONOTONIC);
    ts->tv_sec = ns / 1000000000;
    ts->tv_nsec = ns % 1000000000;
    return 0;
}

int __wrap_poll(struct pollfd *fds, nfds_t count, int wait_ms)
{
    assert(count == 2 && wait_ms > 0 && wait_ms <= 200 && ++polls < 1000);
    ns += (uint64_t)(mode == SILENT || wait_ms < 17 ? wait_ms : 17) * 1000000;
    switch (mode) {
    case SILENT: return 0;
    case SIDE: fds[1].revents = POLLIN; return 1;
    case INTERRUPTED: errno = EINTR; return -1;
    case STOP: g_stop = 1; /* fall through */
    case ERROR: fds[0].revents = POLLERR; return 1;
    default: fds[0].revents = POLLIN; return 1;
    }
}

int __wrap_ioctl(int fd, unsigned long request, ...)
{
    va_list ap;
    va_start(ap, request);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    assert(fd == cap.fd);
    switch (request) {
    case VIDIOC_S_FMT: {
        struct v4l2_pix_format_mplane *p = &((struct v4l2_format *)arg)->fmt.pix_mp;
        ++opens;
        p->num_planes = 1;
        p->plane_fmt[0].bytesperline = stride;
        p->plane_fmt[0].sizeimage = stride * 1080 * 3 / 2;
        return 0;
    }
    case VIDIOC_QUERYBUF:
        ((struct v4l2_buffer *)arg)->m.planes->length = stride * 1080 * 3 / 2;
        return 0;
    case VIDIOC_STREAMON: ++starts; return 0;
    case VIDIOC_STREAMOFF: ++streamoffs; return 0;
    case VIDIOC_REQBUFS: return 0;
    case VIDIOC_QBUF:
        ++queues;
        if (fail_qbuf) { errno = EIO; return -1; }
        return 0;
    case VIDIOC_DQBUF:
        ++dqs;
        if (fail_dq) { errno = EIO; return -1; }
        if (mode == AGAIN) { errno = EAGAIN; return -1; }
        return 0;
    default: abort();
    }
}

static MPP_RET request_idr(MppCtx ctx, MpiCmd cmd, MppParam param)
{
    assert(!ctx && !param && cmd == MPP_ENC_SET_IDR_FRAME);
    return fail_idr ? MPP_NOK : MPP_OK;
}
static MPP_RET drain(MppCtx ctx, MppPacket *p) { assert(!ctx && !*p); return MPP_OK; }
void rtsp_hub_notify_recover(void) { ++notified; }

/* The tests use mmap only. Unexpected entry into the MPP pool fails. */
MPP_RET mpp_packet_deinit(MppPacket *p) { abort(); }
MPP_RET mpp_buffer_group_get(MppBufferGroup *g, MppBufferType t, MppBufferMode m,
                             const char *tag, const char *caller) { abort(); }
MPP_RET mpp_buffer_group_put(MppBufferGroup g) { abort(); }
MPP_RET mpp_buffer_get_with_tag(MppBufferGroup g, MppBuffer *b, size_t n,
                                const char *tag, const char *caller) { abort(); }
MPP_RET mpp_buffer_put_with_caller(MppBuffer b, const char *caller) { abort(); }
void *mpp_buffer_get_ptr_with_caller(MppBuffer b, const char *caller) { abort(); }
int mpp_buffer_get_fd_with_caller(MppBuffer b, const char *caller) { abort(); }
size_t mpp_buffer_get_size_with_caller(MppBuffer b, const char *caller) { abort(); }

static void timeline(enum scenario s, int first, enum main_wait expected, unsigned ms)
{
    int side_due;
    enum main_wait result;
    struct v4l2_buffer b = {0};
    mode = s;
    ns = polls = dqs = g_stop = 0;
    progress_guard_on_streamon(&g_progress, ns);
    if (!first) progress_guard_on_dq(&g_progress, ns);
    for (;;) {
        struct pollfd fds[2] = {{7, POLLIN, 0}, {8, POLLIN, 0}};
        result = wait_capture(fds, 2, &side_due);
        if (result == WAIT_AGAIN) {
            assert(side_due == (s == SILENT || s == SIDE));
            continue;
        }
        if (result == WAIT_READY && capture_dq(&b) < 0) {
            assert(errno == EAGAIN);
            continue;
        }
        break;
    }
    assert(result == expected && ns == (uint64_t)ms * 1000000);
    if (s == AGAIN) assert(dqs == polls - 1);
    else assert(dqs == (s == NORMAL));
    printf("case=%d ms=%u polls=%d dq=%d result=%d\n", s, ms, polls, dqs, result);
}

static void repeat_capture(void)
{
    const unsigned start_queues=queues, start_stops=streamoffs;
    int start_streams=starts;
    for (unsigned n=0;n<100;++n) {
        assert(!capture_open(&cap,"/dev/zero",1920,1080,8,0,0,xioctl));
        int fd=cap.fd;
        assert(fd>=0 && cap.nbufs==8);
        for (unsigned i=0;i<8;++i) {
            struct v4l2_plane plane={.length=cap.len[i],.bytesused=cap.required-1};
            struct v4l2_buffer b={.index=i,.sequence=n*8+i,.length=1,.m.planes=&plane,
                .type=V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE,.memory=V4L2_MEMORY_MMAP};
            unsigned before=queues;
            assert(capture_take(&cap,&b,0)<0 && capture_requeue(&cap,&b)<0);
            plane.bytesused++;
            plane.data_offset=1;
            assert(capture_take(&cap,&b,0)<0 && capture_requeue(&cap,&b)<0);
            plane.data_offset=0;
            assert(!capture_take(&cap,&b,0) && queues==before);
            assert(!capture_requeue(&cap,&b) && cap.slots[i].owner==DRIVER);
            assert(capture_requeue(&cap,&b)<0 && queues==before+1);
        }
        capture_close(&cap);
        capture_close(&cap);
        assert(cap.fd==-1 && !cap.nbufs && fcntl(fd,F_GETFD)<0 && errno==EBADF);
        for (unsigned i=0;i<8;++i) assert(!cap.map[i] && !cap.len[i] && !cap.input[i]);
    }
    assert(queues-start_queues==1600 && starts-start_streams==100 && streamoffs-start_stops==100);
    puts("PASS 100 mmap sessions, 800 initial queues, 800 returns, 0 extra ioctl, 100 closed fds");
}

int main(void)
{
    static struct recorder_media state = {.capture.fd=-1};
    media_io = &state;
    MppApi api = {.control = request_idr, .encode_get_packet = drain};
    g_mpi = &api;
    timeline(SILENT, 1, WAIT_FAULT, 3000);
    timeline(SILENT, 0, WAIT_FAULT, 1000);
    timeline(SIDE, 0, WAIT_FAULT, 1000);
    timeline(INTERRUPTED, 1, WAIT_FAULT, 3000);
    timeline(AGAIN, 0, WAIT_FAULT, 1000);
    timeline(ERROR, 0, WAIT_FAULT, 17);
    timeline(NORMAL, 0, WAIT_READY, 17);
    timeline(STOP, 1, WAIT_STOP, 17);

    g_recover = 1;
    g_fsize = 1920 * 1080 * 3 / 2;
    cap.stride = 1920;
    assert(link_recover("/dev/zero", 1920, 1080, 0) < 0 && !opens);
    g_stop = 0;
    g_shared_frame = (MppFrame)&api;
    assert(link_recover("/dev/zero", 1920, 1080, 0) < 0 && !opens);
    g_shared_frame = NULL;
    assert(link_recover("/dev/zero", 1920, 1080, 0) == 1);
    assert(opens == 1 && starts == 1 && notified == 1 && g_capture_epoch == 1);
    assert(!g_progress.have_dq && g_progress.stream_on_ns == ns);
    fail_dq = 1;
    struct v4l2_buffer b = {0};
    assert(capture_dq(&b) < 0 && errno == EIO);
    assert(link_recover("/dev/zero", 1920, 1080, 1) < 0 && opens == 1);
    fail_qbuf = 1;
    assert(link_recover("/dev/zero", 1920, 1080, 0) < 0 && cap.fd == -1 && starts == 1);
    fail_qbuf = 0;
    fail_idr = 1;
    assert(link_recover("/dev/zero", 1920, 1080, 0) < 0 && cap.fd == -1 && starts == 2);
    fail_idr = 0;
    stride = 2048;
    assert(link_recover("/dev/zero", 1920, 1080, 0) < 0 && cap.fd == -1 && starts == 3);
    assert(notified == 1 && opens == 4);
    g_history.head = PREROLL_CAPACITY - 1;
    g_history.count = g_history.bytes = 2;
    ring_at(0)->len = ring_at(1)->len = 1;
    ring_at(0)->data = malloc(1);
    ring_at(1)->data = malloc(1);
    discard_preroll();
    assert(!g_history.count && !g_history.head && !g_history.bytes);
    assert(!g_history.slots[0].data && !g_history.slots[PREROLL_CAPACITY-1].data);
    puts("PASS wait / stop / budget / QBUF / IDR / stride / preroll");
    repeat_capture();
    return 0;
}
