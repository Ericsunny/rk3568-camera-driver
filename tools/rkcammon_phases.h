// Per-call accounting, scoped to the detector thread. Durations are in seconds.
#pragma once
#include <algorithm>
#include <string>

namespace rk_timing {
struct SplitTotals {
    double run = 0, get = 0, post = 0, other = 0;
    double run_sleep = 0, get_sleep = 0, post_cpu = 0;
    unsigned calls = 0, wait_calls = 0, cpu_calls = 0;
};

class DetectionCall {
    enum Stage { idle, input, run, after_run, get, post, released } stage_ = idle;
    double begin_ = 0, run_in_ = 0, run_out_ = 0, get_in_ = 0, get_out_ = 0, release_ = 0;
    double asleep_ = -1, run_sleep_ = 0, get_sleep_ = 0;
    double off_ = -1, post_off_ = 0;
    bool in_submit_ = false, saw_submit_ = false, wait_ok_ = true, cpu_ok_ = true;

    static bool success(const std::string &line) {
        return line.size() >= 6 && line.compare(line.size() - 6, 6, " ret=0") == 0;
    }
    void end_submit() {
        if (asleep_ >= 0) wait_ok_ = false;
        in_submit_ = false;
        asleep_ = -1;
    }
    void finish(double t, SplitTotals &out, bool sched, bool driver) {
        if (release_ > t) return;
        double run = run_out_ - run_in_, get = get_out_ - get_in_, post = release_ - get_out_;
        double other = (run_in_ - begin_) + (get_in_ - run_out_) + (t - release_);
        if (std::min({run, get, post, other}) < 0) return;
        ++out.calls;
        out.run += run;
        out.get += get;
        out.post += post;
        out.other += other;
        if (sched && cpu_ok_ && off_ < 0 && post_off_ <= post + 1e-8) {
            ++out.cpu_calls;
            out.post_cpu += std::max(0.0, post - post_off_);
        }
        if (driver && saw_submit_ && wait_ok_ && run_sleep_ <= run + 1e-8 && get_sleep_ <= get + 1e-8) {
            ++out.wait_calls;
            out.run_sleep += run_sleep_;
            out.get_sleep += get_sleep_;
        }
    }
public:
    void record(double t, const std::string &line, int tid, int worker,
                bool sched, bool driver, SplitTotals &out) {
        auto is = [&](const char *prefix) { return line.rfind(prefix, 0) == 0; };
        if (is("infer_in:")) {
            *this = {};
            begin_ = t;
            stage_ = input;
        } else if (stage_ == idle) {
            return;
        } else if (is("run_in:")) {
            stage_ = stage_ == input && t >= begin_ ? run : idle;
            run_in_ = t;
        } else if (is("run_out:")) {
            if (in_submit_) wait_ok_ = false;
            end_submit();
            stage_ = stage_ == run && t >= run_in_ && success(line) ? after_run : idle;
            run_out_ = t;
        } else if (is("get_in:")) {
            stage_ = stage_ == after_run && t >= run_out_ ? get : idle;
            get_in_ = t;
        } else if (is("get_out:")) {
            if (in_submit_) wait_ok_ = false;
            end_submit();
            stage_ = stage_ == get && t >= get_in_ && success(line) ? post : idle;
            get_out_ = t;
        } else if (is("release_in:")) {
            stage_ = stage_ == post && t >= get_out_ ? released : idle;
            release_ = t;
        } else if (is("infer_out:")) {
            if (stage_ == released && success(line)) finish(t, out, sched, driver);
            *this = {};
        } else if (tid == worker && is("rknpu_submit_ioctl <") && (stage_ == run || stage_ == get)) {
            if (in_submit_) wait_ok_ = false;
            in_submit_ = saw_submit_ = true;
        } else if (is("sys_exit:") && in_submit_) {
            end_submit(); // kernel filter allows only this worker's ioctl exits
        } else if (is("sched_switch:")) {
            // Instance filter: either prev_pid or next_pid is the worker.
            // The event's common_pid is prev_pid even when the worker migrates.
            if (tid == worker) {
                if (stage_ == post) {
                    if (off_ >= 0) cpu_ok_ = false;
                    off_ = t;
                }
                if (in_submit_ && (line.find(" prev_state=D") != std::string::npos ||
                                   line.find(" prev_state=S") != std::string::npos)) {
                    if (asleep_ >= 0) wait_ok_ = false;
                    asleep_ = t;
                }
            } else {
                if (stage_ == post) {
                    if (off_ >= 0 && t >= off_) post_off_ += t - off_;
                    else cpu_ok_ = false;
                    off_ = -1;
                }
                if (asleep_ >= 0) { wait_ok_ = false; asleep_ = -1; }
            }
        } else if (is("sched_wakeup:") && in_submit_ && asleep_ >= 0) {
            if (t < asleep_) wait_ok_ = false;
            else (stage_ == run ? run_sleep_ : get_sleep_) += t - asleep_;
            asleep_ = -1;
        }
    }
};
} // namespace rk_timing
