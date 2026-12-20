#pragma once
#include "src/encode/mpp_session.h"
#include <rockchip/mpp_meta.h>
#include <rga/im2d.h>
static int reported_qp = -1, force_p = -1;
#include <rga/RgaApi.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <time.h>
#include <unistd.h>
#include <algorithm>
static long now_ns() {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000L + t.tv_nsec;
}
#define MUST(x)                                                                                    \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "RC5 failed line %d %s\n", __LINE__, #x);                              \
            fflush(stderr);                                                                        \
            _Exit(7);                                                                              \
        }                                                                                          \
    } while (0)
static void configure(encoder_session &e, int i, int kb, int prop, int qp, int pmax = 48,
                      int pmin = 8, int imax = 48) {
    long s = now_ns();
    MppEncCfg cfg = nullptr;
    MUST(!mpp_enc_cfg_init(&cfg));
    MUST(!e.mpi->control(e.ctx, MPP_ENC_GET_CFG, cfg));
    int init = std::clamp(qp == 8 ? 26 : qp, pmin, pmax);
    int v[6] = {kb * 1000, kb * 1000 * 15 / 16, kb * 1000 * 17 / 16, prop, qp, imax};
    const char *keys[] = {"rc:bps_target", "rc:bps_min",  "rc:bps_max",
                          "rc:max_i_prop", "rc:qp_min_i", "rc:qp_max_i"};
    for (int j = 0; j < 6; j++) {
        if ((j == 3 && !prop) || (j >= 4 && !qp))
            continue;
        MUST(!mpp_enc_cfg_set_s32(cfg, keys[j], v[j]));
    }
    if (qp) {
        MUST(!mpp_enc_cfg_set_s32(cfg, "rc:qp_min", pmin));
        MUST(!mpp_enc_cfg_set_s32(cfg, "rc:qp_max", pmax));
        MUST(!mpp_enc_cfg_set_s32(cfg, "rc:qp_init", init));
        MUST(!mpp_enc_cfg_set_s32(cfg, "h264:qp_min", pmin));
        MUST(!mpp_enc_cfg_set_s32(cfg, "h264:qp_max", pmax));
        MUST(!mpp_enc_cfg_set_s32(cfg, "h264:qp_init", init));
        MUST(!mpp_enc_cfg_set_s32(cfg, "h264:qp_min_i", qp));
        MUST(!mpp_enc_cfg_set_s32(cfg, "h264:qp_max_i", imax));
    }
    MUST(!e.mpi->control(e.ctx, MPP_ENC_SET_CFG, cfg));
    MUST(!mpp_enc_cfg_deinit(cfg));
    cfg = nullptr;
    MUST(!mpp_enc_cfg_init(&cfg));
    MUST(!e.mpi->control(e.ctx, MPP_ENC_GET_CFG, cfg));
    fprintf(stderr, "CFG frame=%d requested=%d", i, kb);
    RK_S32 c = -1;
    for (auto k : {"h264:qp_min_i", "rc:qp_init", "rc:qp_min", "rc:qp_max"}) {
        MUST(!mpp_enc_cfg_get_s32(cfg, k, &c));
        fprintf(stderr, " %s=%d", k, c);
        if (!strcmp(k, "rc:qp_init"))
            MUST(c == init);
        if (!strcmp(k, "rc:qp_max"))
            MUST(c == pmax);
        if (!strcmp(k, "rc:qp_min"))
            MUST(c == pmin);
    }
    for (int j = 0; j < 6; j++) {
        RK_S32 a = -1;
        MUST(!mpp_enc_cfg_get_s32(cfg, keys[j], &a));
        fprintf(stderr, " %s=%d", keys[j], a);
        MUST(a == v[j]);
    }
    fprintf(stderr, " control_us=%ld\n", (now_ns() - s) / 1000);
    MUST(!mpp_enc_cfg_deinit(cfg));
}
static int encode_packet(encoder_session &e, MppBuffer b, int i, FILE *out, unsigned char *copy,
                         long &send, long &packet, long &ret) {
    MppFrame frame = nullptr;
    MppPacket p = nullptr;
    long pts = i * 1000000L / 15;
    MUST(!encoder_prepare(&e, b, pts, &frame));
    if (force_p >= 0)
        MUST(!mpp_meta_set_s32(mpp_frame_get_meta(frame), KEY_ENC_FRAME_QP, force_p));
    MUST(!encoder_submit(&e, frame));
    send = now_ns();
    MUST(!encoder_packet(&e, &p) && p);
    packet = now_ns();
    MUST(!encoder_return(&e, b, pts));
    ret = now_ns();
    RK_S32 value = -1;
    reported_qp = -1;
    if (mpp_packet_has_meta(p) &&
        mpp_meta_get_s32(mpp_packet_get_meta(p), KEY_ENC_AVERAGE_QP, &value) == MPP_OK)
        reported_qp = value;
    int n = mpp_packet_get_length(p);
    MUST(n > 0 && n <= 960 * 540 * 3 / 2);
    MUST(fwrite(mpp_packet_get_pos(p), n, 1, out) == 1);
    memcpy(copy, mpp_packet_get_pos(p), n);
    mpp_packet_deinit(&p);
    return n;
}
