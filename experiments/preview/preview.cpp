// Independent #68 live experiment. The side worker owns the ISP buffer.
// No waits for network, encoding or a free preview slot on the capture path.
#include "preview.hpp"
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/prctl.h>
#include <linux/dma-buf.h>
#define BASE PREVIEW_DIR "/"
namespace {
constexpr long S = 1000000000L;
constexpr int COUNT = 360;
const char order[] = "PQQPQQQQ";
constexpr int windows = sizeof(order) - 1;
long origin_ns;
std::mutex mu;
std::condition_variable cv;
int active = -1, submitted = 0, waiting = -1;
bool busy[2];
MppBuffer slot[2];
FILE *feed, *marks;
struct Work {
    unsigned seq;
    long stamp, copy, posted;
    int idx;
} work;
void mark(int k, const char *action, int val) {
    fprintf(marks, "%d,%c,%ld,%s,%d\n", k, order[k], now_ns(), action, val);
}
void save_reference(int n, MppBuffer b, FILE *f) {
    // After MPP returns the private input. Excludes the original camera slot.
    if (n % 15 != 0 && n % 15 != 8)
        return;
    int fd = mpp_buffer_get_fd(b);
    dma_buf_sync s{DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
    MUST(!ioctl(fd, DMA_BUF_IOCTL_SYNC, &s));
    MUST(fwrite(mpp_buffer_get_ptr(b), 640 * 360, 1, f) == 1);
    s.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
    MUST(!ioctl(fd, DMA_BUF_IOCTL_SYNC, &s));
}
void preview() {
    MUST(!setpriority(PRIO_PROCESS, 0, 0));
    prctl(PR_SET_NAME, "mix-preview");
    for (int k = 0; k < windows; ++k) {
        long due = origin_ns + (k * 30 + 2) * S;
        timespec ts{due / S, due % S};
        int r;
        do
            r = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr);
        while (r == EINTR);
        MUST(!r);

        std::string tag = std::string(BASE "l") + std::to_string(k) + order[k];
        mark(k, "listen", 0);
        encoder_session enc{};
        MppBufferGroup g = nullptr;
        {
            // The sink starts the hub and four real readers. READY requires PLAY.
            Preview link(tag, order[k] == 'P' ? P : Q);
            mark(k, "play", 4);
            MUST(!encoder_open(&enc, 640, 360, 640, 800, 15, 15, 1));
            MUST(!mpp_buffer_group_get_internal(&g, MPP_BUFFER_TYPE_ION));
            for (auto &b : slot)
                MUST(!mpp_buffer_get(g, &b, 640 * 368 * 3 / 2) && mpp_buffer_get_ptr(b));
            FILE *f = fopen((tag + ".gray").c_str(), "wbx");
            MUST(f);
            {
                std::lock_guard<std::mutex> l(mu);
                MUST(!busy[0] && !busy[1] && waiting < 0);
                active = k;
                submitted = 0;
            }
            mark(k, "encoder", 1);
            for (int n = 0; n < COUNT; ++n) {
                std::unique_lock<std::mutex> l(mu);
                MUST(cv.wait_for(l, std::chrono::seconds(2), [] { return waiting >= 0; }));
                int i = waiting;
                Work info = work;
                waiting = -1;
                MUST(i >= 0 && i < 2 && busy[i] && info.idx == n);
                l.unlock();
                long send, packet, ret;
                link.driver = info.seq;
                link.encode(enc, slot[i], info.stamp / 1000, send, packet, ret);
                save_reference(n, slot[i], f);
                long end = now_ns();
                l.lock();
                busy[i] = false;
                l.unlock();
                if (n % 60 == 0)
                    mark(k, "frame", n);
                fprintf(feed, "%d,%d,%u,%d,%ld,%ld,%ld,%ld,%ld,%ld,%ld\n", k, n, info.seq, i,
                        info.stamp, info.copy, info.posted, send, packet, ret, end);
            }
            MUST(!fclose(f));
            {
                std::lock_guard<std::mutex> l(mu);
                active = -1;
            }
            mark(k, "drain", enc.input_returned);
        }
        mark(k, "last_leave", 0);
        MUST(enc.input_returned == COUNT);
        encoder_close(&enc);
        for (auto &b : slot) {
            mpp_buffer_put(b);
            b = nullptr;
        }
        mpp_buffer_group_put(g);
        mark(k, "closed", 0);
    }
}
FILE *note;
long copy0, copy1;
int result;
} // namespace
extern "C" void lab_init(unsigned gen) {
    MUST(gen == 1);
    feed = fopen(BASE "feed.csv", "wx");
    marks = fopen(BASE "marks.csv", "wx");
    note = fopen(BASE "choices.csv", "wx");
    MUST(feed && marks && note);
    for (auto f : {feed, marks, note})
        setvbuf(f, nullptr, _IOLBF, 0);
    fputs("k,i,seq,slot,stamp,copy,posted,send,packet,ret,end\n", feed);
    fputs("k,mode,ns,event,val\n", marks);
    fputs("k,seq,stamp,copy0,copy1,slot,real,pulse\n", note);
    FILE *z = fopen(BASE "start_ns", "wx");
    MUST(z);
    origin_ns = now_ns();
    fprintf(z, "%ld\n", origin_ns);
    fclose(z);
    std::thread(preview).detach();
}
extern "C" void lab_copy(int fd, int stride, unsigned seq, long stamp) {
    copy0 = copy1 = now_ns();
    result = -1;
    std::unique_lock<std::mutex> l(mu, std::try_to_lock);
    if (!l) {
        result = -2;
        return;
    }
    if (active < 0 || submitted >= COUNT)
        return;
    if (waiting >= 0 || (busy[0] && busy[1])) {
        result = -3;
        return;
    }
    if (copy0 - stamp > S / 15) {
        result = -4;
        return;
    }
    MUST(stride == 640);
    int i = busy[0] ? 1 : 0;
    busy[i] = true;
    l.unlock();
    auto src = wrapbuffer_fd_t(fd, 640, 360, 640, 360, RK_FORMAT_YCbCr_420_SP);
    auto dst =
        wrapbuffer_fd_t(mpp_buffer_get_fd(slot[i]), 640, 360, 640, 360, RK_FORMAT_YCbCr_420_SP);
    MUST(imcopy_t(src, dst, 1) == IM_STATUS_SUCCESS);
    l.lock();
    copy1 = now_ns();
    work = {seq, stamp, copy0, copy1, submitted++};
    waiting = i;
    result = i;
    l.unlock();
    cv.notify_one();
}
extern "C" int lab_pulse(unsigned seq, long stamp, int hit) {
    long d = stamp - origin_ns;
    int k = d / (30 * S);
    long t = d % (30 * S);
    int pulse = k >= 0 && k < windows && t >= 10 * S && t < 10500000000L;
    fprintf(note, "%d,%u,%ld,%ld,%ld,%d,%d,%d\n", k, seq, stamp, copy0, copy1, result, hit, pulse);
    return pulse;
}
