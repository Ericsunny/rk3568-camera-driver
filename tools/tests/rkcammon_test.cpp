// Regression cases for interpreting the current recorder's counters and timestamps.
#define main rkcammon_main
#include "../rkcammon.cpp"
#undef main
#include <cassert>

static void split_tests() {
    rk_timing::Events events;
    auto frame = [&](bool sched, bool driver, bool wake, bool drop, int result) {
        events = {};
        events.configure_split(42, sched, driver);
        events.finish(0);
        events.event(.001, "infer_in:");
        events.event(.002, "run_in:");
        events.event(.004, "rknpu_submit_ioctl <-entry", 99);
        events.event(.005, "rknpu_submit_ioctl <-entry", 42);
        events.event(.006, "sched_switch: prev_state=D ==>", 42);
        if (wake) events.event(.042, "sched_wakeup:", 0);
        events.event(.044, "sched_switch: prev_state=R ==>", 0);
        events.event(.045, "sys_exit:", 42);
        events.event(.046, "run_out: (rknn) ret=0");
        events.event(.047, "get_in:");
        // A refresh can occur between entry and return of one call.
        assert(events.finish(.0471).split.calls == 0);
        events.event(.048, "rknpu_submit_ioctl <-entry", 42);
        events.event(.049, "sched_switch: prev_state=S ==>", 42);
        events.event(.050, "sched_wakeup:", 1);
        events.event(.051, "sched_switch: prev_state=R ==>", 1);
        events.event(.052, "sys_exit:", 42);
        events.event(.053, "get_out: (rknn) ret=0");
        events.event(.054, "sched_switch: prev_state=R ==>", 42);
        if (drop) events.lost();
        events.event(.056, "sched_switch: prev_state=R ==>", 1);
        events.event(.057, "release_in:");
        events.event(.060, "infer_out: (worker) ret=" + std::to_string(result));
        return events.finish(1);
    };
    auto p = frame(true, true, true, false, 0).split;
    auto equal = [](double x, double y) { return std::abs(x - y) < 1e-8; };
    assert(p.calls == 1 && p.wait_calls == 1 && p.cpu_calls == 1);
    assert(equal(p.run, .044) && equal(p.get, .006) && equal(p.post, .004) && equal(p.other, .005));
    assert(equal(p.run_sleep, .036) && equal(p.get_sleep, .001) && equal(p.post_cpu, .002));
    p = frame(false, false, true, false, 0).split;
    assert(p.calls == 1 && !p.cpu_calls && !p.wait_calls);
    p = frame(true, true, false, false, 0).split;
    assert(p.calls == 1 && p.cpu_calls == 1 && !p.wait_calls);
    assert(frame(true, true, true, false, -1).split.calls == 0);
    auto gap = frame(true, true, true, true, 0);
    assert(!gap.valid && !gap.split.calls);
    std::cout << "PASS: RKNN run/get waits, wake-to-run exclusion, post preemption, partial hooks, failed and lost calls\n";
}

int main() {
    rk_rtsp::Ring ring{};
    ring.oldest=63;
    ring.next=65;
    ring.entries[63].tag=63;
    ring.entries[63].ts90=UINT32_MAX-899;
    ring.entries[0].tag=64;
    assert(rk_rtsp::lag(ring,63)=="2 frames / 10.0 ms");
    assert(rk_rtsp::lag(ring,64)=="1 frames / 0.0 ms");
    assert(rk_rtsp::lag(ring,65)=="0 frames / 0 ms");
    assert(rk_rtsp::lag(ring,62)=="outside ring");
    assert(rk_rtsp::lag(ring,66)=="n/a");
    ring.entries[0].tag=0;
    assert(rk_rtsp::lag(ring,63)=="n/a");
    rk_rtsp::Queues queues;
    std::istringstream tcp("1: AA:216A BB:1234 01 000000C0:0 00:0 0 0 0 402\n"
                           "2: AA:216A BB:1235 01 00000000:0 00:0 0 0 0 401\n"
                           "3: AA:216A 00:0000 0A 000000ff:0 00:0 0 0 0 403\n");
    rk_rtsp::tcp_rows(tcp,queues);
    assert(queues.size()==2 && queues.at(401)==0 && queues.at(402)==192);
    rk_rtsp::Client client{}, replacement{};
    client.used=replacement.used=client.playing=replacement.playing=1;
    client.ssrc=7;
    assert(!client.same(replacement));
    std::cout << "PASS: RTSP ring wrap, eviction, caught-up, socket inode queues, reused slot\n";
    split_tests();
    CameraLog log;
    log.parse("[  100.000000] board launch[43]: >>> 检测统计 75s: 命中 2/75 帧", 42);
    assert(log.detect_time < 0);
    log.parse("[  100.000000] board launch[42]: >>> 检测统计 75s: 命中 2/75 帧", 42);
    assert(log.accepted == 75 && log.hit == 2 && log.detect_rate < 0);
    log.parse("[  105.000000] board launch[42]: >>> 检测统计 80s: 命中 1/75 帧", 42);
    assert(log.detect_rate == 15);
    log.parse("[  115.000000] board launch[42]: >>> 检测统计 90s: 命中 0/75 帧", 42);
    assert(log.detect_rate < 0); // one window missing
    log.parse("[  120.000000] board launch[42]: rtsp-ring: in=1210 evict=1180", 42);
    log.parse("[  125.000000] board launch[42]: rtsp-ring: in=1360 evict=1330", 42);
    assert(log.ring_rate == 30);
    log.parse("[  130.000000] board launch[42]: rtsp-ring: in=5 evict=0", 42);
    assert(log.ring_rate < 0);

    char name[] = "/tmp/rkcammon-test-XXXXXX";
    int fd = mkstemp(name);
    assert(fd >= 0);
    close(fd);
    {
        std::ofstream trace(name);
        trace << "1,1,300,10000000000,1,300,10055000000,1,0.9,accepted,10050000000\n"
              << "1,1,302,10066000000,1,302,10100000000,1,0.9,unmatched,10090000000\n"
              << "1,1,304,10130000000,1,304,10195000000,1,0.9,accepted,10190000000";
    }
    assert(detection_age(name, 10.5) == "src->ready 50.0 ms  src->accept 55.0 ms");
    assert(detection_age(name, 13).find("n/a") == 0);
    assert(detection_age(name, 5).find("n/a") == 0);
    unlink(name);
    assert(detection_age(name, 10.5).find("n/a") == 0);
    Process before, after;
    assert(read_process(getpid(), before) && read_process(getpid(), after) && after.same(before));
    ++after.start;
    assert(!after.same(before)); // reused PID
    rk_timing::Events trace;
    assert(!trace.finish(100).valid);
    trace.event(100.1, "rga2_dma_flush_range <-rga2_set_mmu_info");
    trace.event(100.2, "rga2_dma_flush_range <-rga2_try_set_reg");
    trace.event(100.3, "rga2_irq <-__handle_irq_event_percpu");
    trace.event(100.5, "prep_in: (image)");
    trace.event(100.51, "infer_in: (image)");
    trace.event(100.55, "infer_out: (image)");
    trace.event(100.9, "rga2_dma_flush_range <-rga2_try_set_reg");
    auto window = trace.finish(101);
    assert(window.valid && window.jobs == 1 && std::fabs(window.rga_percent - 20) < 1e-8);
    assert(window.detect.count == 1 && std::fabs(window.detect.sum - 0.05) < 1e-8);
    assert(window.infer.count == 1 && std::fabs(window.infer.sum - 0.04) < 1e-8);
    trace.event(101.1, "rga2_irq <-__handle_irq_event_percpu");
    window = trace.finish(102);
    assert(window.valid && window.jobs == 1 && std::fabs(window.rga_percent - 10) < 1e-8);
    assert(trace.finish(103).rga_percent == 0);
    trace.event(103.1, "rga2_irq <-__handle_irq_event_percpu");
    assert(trace.finish(104).rga_percent < 0);
    trace.event(104.2, "infer_in: (image)");
    trace.lost();
    trace.event(104.3, "infer_out: (image)");
    window = trace.finish(105);
    assert(!window.valid && window.infer.count == 0 && window.rga_percent < 0);
    std::cout << "PASS: RGA caller pairing, cross-window clipping, missing IRQ partner, detection timing, lost events\n";
    std::cout << "PASS: journal PID and window, counter reset, result age, partial row, PID reuse\n";
}
