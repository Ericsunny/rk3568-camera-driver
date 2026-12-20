/* Decisions use only observed delivery times. The link trace lives in viewer.c. */
#pragma once
enum { P = 3, Q = 4, rescue_qp = 42, key_cooldown = 8 };
static inline int slow_run(int previous, int size, long gap_us) {
    return size >= 1100 && gap_us >= 12000 ? previous + 1 : 0;
}
static inline int abandon_hd(int mode, int slow, long elapsed_us, int measured_kbps) {
    if (slow >= (mode == Q ? 1 : 2))
        return 1;
    return elapsed_us >= 45000 &&
           ((measured_kbps > 0 && measured_kbps < 3500) || (!measured_kbps && elapsed_us > 60000));
}
static inline int same_source(long one, long other) {
    // 90 kHz RTP truncation is less than 12 us. Input is 30 Hz.
    return one - other >= -12 && one - other <= 12;
}
static inline int can_upgrade(long age_us, int kbps, long observed_us) {
    return age_us < 130000 && kbps >= 8000 && observed_us >= 350000;
}
static inline int emergency_qp(int standard, int requested, int is_key) {
    return requested && is_key && standard < rescue_qp ? rescue_qp : standard;
}
