#include "mpp_session.h"
#include <climits>
#include <cstdint>
#include <cstdio>

namespace {
// Commit only after every SDK call has succeeded. Until then partial MPP
// resources remain private, including configuration on control failures.
struct PendingEncoder {
    encoder_session state{};
    PendingEncoder() = default;
    PendingEncoder(const PendingEncoder&) = delete;
    PendingEncoder& operator=(const PendingEncoder&) = delete;
    ~PendingEncoder() { encoder_close(&state); }
    int commit(encoder_session& target) {
        target=state;
        state={};
        return 0;
    }
};
struct Config {
    MppEncCfg handle{};
    Config() = default;
    Config(const Config&) = delete;
    Config& operator=(const Config&) = delete;
    ~Config() { if (handle) mpp_enc_cfg_deinit(handle); }
};
}

int encoder_open(struct encoder_session *target, int w, int h, int stride, int kbps, int fps, int gop, int shared)
{
	PendingEncoder pending;
	auto *e = &pending.state;

	if (!target || target->ctx || w <= 0 || h <= 0 || stride < w || (w & 1) || (h & 1) ||
	    kbps < 1 || kbps > INT_MAX / 17000 || (size_t)stride > SIZE_MAX / 3 / (size_t)h)
		return -1;
	if (mpp_create(&e->ctx, &e->mpi) != MPP_OK || !e->ctx || !e->mpi ||
	    mpp_init(e->ctx, MPP_CTX_ENC, MPP_VIDEO_CodingAVC) != MPP_OK) {
		fprintf(stderr, "mpp init 失败\n");
		return -1;
	}
	{
		RK_S64 timeout_ms = 2000;

		/* One input buffer is reused: wait for output completion before
		 * overwriting it, with a finite failure bound. */
		if (e->mpi->control(e->ctx, MPP_SET_OUTPUT_TIMEOUT, &timeout_ms) != MPP_OK) {
			fprintf(stderr, "设置 MPP 输出超时失败\n");
			return -1;
		}
	}
	Config config;
	if (mpp_enc_cfg_init(&config.handle) != MPP_OK || !config.handle) {
		fprintf(stderr, "MPP 编码配置分配失败\n");
		return -1;
	}
	auto cfg = config.handle;
	if (mpp_enc_cfg_set_s32(cfg, "prep:width", w) != MPP_OK) return -1;
	if (mpp_enc_cfg_set_s32(cfg, "prep:height", h) != MPP_OK) return -1;
	if (mpp_enc_cfg_set_s32(cfg, "prep:hor_stride", stride) != MPP_OK) return -1;
	if (mpp_enc_cfg_set_s32(cfg, "prep:ver_stride", h) != MPP_OK) return -1;
	if (mpp_enc_cfg_set_s32(cfg, "prep:format", MPP_FMT_YUV420SP) != MPP_OK) return -1;
	if (mpp_enc_cfg_set_s32(cfg, "rc:mode", MPP_ENC_RC_MODE_CBR) != MPP_OK) return -1;
	if (mpp_enc_cfg_set_s32(cfg, "rc:bps_target", kbps * 1000) != MPP_OK) return -1;
	if (mpp_enc_cfg_set_s32(cfg, "rc:bps_max", kbps * 1000 * 17 / 16) != MPP_OK) return -1;
	if (mpp_enc_cfg_set_s32(cfg, "rc:bps_min", kbps * 1000 * 15 / 16) != MPP_OK) return -1;
	if (mpp_enc_cfg_set_s32(cfg, "rc:fps_in_flex", 0) != MPP_OK) return -1;
	if (mpp_enc_cfg_set_s32(cfg, "rc:fps_in_num", fps) != MPP_OK) return -1;
	if (mpp_enc_cfg_set_s32(cfg, "rc:fps_in_denorm", 1) != MPP_OK) return -1;
	if (mpp_enc_cfg_set_s32(cfg, "rc:fps_out_flex", 0) != MPP_OK) return -1;
	if (mpp_enc_cfg_set_s32(cfg, "rc:fps_out_num", fps) != MPP_OK) return -1;
	if (mpp_enc_cfg_set_s32(cfg, "rc:fps_out_denorm", 1) != MPP_OK) return -1;
	if (mpp_enc_cfg_set_s32(cfg, "rc:gop", gop) != MPP_OK) return -1;
	if (mpp_enc_cfg_set_s32(cfg, "codec:type", MPP_VIDEO_CodingAVC) != MPP_OK) return -1;
	if (mpp_enc_cfg_set_s32(cfg, "h264:profile", 100) != MPP_OK) return -1;
	if (mpp_enc_cfg_set_s32(cfg, "h264:level", 51) != MPP_OK) return -1;
	if (e->mpi->control(e->ctx, MPP_ENC_SET_CFG, cfg) != MPP_OK) {
		fprintf(stderr, "SET_CFG 失败\n");
		return -1;
	}
	{
		MppEncHeaderMode hm = MPP_ENC_HEADER_MODE_EACH_IDR;

		/* 不要在这里调 MPP_ENC_GET_HDR_SYNC: 这个 control 会把编码器
		 * 内部头标记为"已由 ctrl 交付"(added_by_ctrl), 于是首个 IDR
		 * 不再自动带 SPS/PPS; 用户侧若没接住(旧代码传 NULL), 头就丢
		 * 了, 要等第二个 IDR 才恢复(2026-10 板端实测)。
		 * EACH_IDR 模式下让编码器自己在首个 IDR 里带头即可: 启动后
		 * 第一帧(~70 ms)就能从码流扫描到参数集, 供 SDP/dump 使用。 */
		if (e->mpi->control(e->ctx, MPP_ENC_SET_HEADER_MODE, &hm) != MPP_OK) {
			fprintf(stderr, "设置 IDR 参数集模式失败\n");
			return -1;
		}
	}
	if (mpp_buffer_group_get_internal(&e->grp, MPP_BUFFER_TYPE_ION) != MPP_OK || !e->grp) {
		fprintf(stderr, "MPP buffer group 分配失败\n");
		return -1;
	}
	e->fsize = (size_t)stride * h * 3 / 2;
	e->width = w;
	e->height = h;
	e->stride = stride;
	if (shared) {
		if (mpp_buffer_get(e->grp, &e->task_packet_buffer, e->fsize) != MPP_OK ||
		    !e->task_packet_buffer ||
		    e->mpi->poll(e->ctx, MPP_PORT_INPUT, (MppPollType)2000) != MPP_OK ||
		    e->mpi->dequeue(e->ctx, MPP_PORT_INPUT, &e->input_task) != MPP_OK || !e->input_task) {
			fprintf(stderr, "MPP 共享输入任务初始化失败\n");
			return -1;
		}
		return pending.commit(*target);
	}
	if (mpp_buffer_get(e->grp, &e->fbuf, e->fsize) != MPP_OK || !e->fbuf) {
		fprintf(stderr, "buffer_get 失败\n");
		return -1;
	}
	return pending.commit(*target);
}
