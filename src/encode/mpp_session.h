#pragma once
#include <stddef.h>
#include <rockchip/rk_mpi.h>
#include <rockchip/mpp_frame.h>
#include <rockchip/mpp_packet.h>
#include <rockchip/mpp_buffer.h>
#include <rockchip/mpp_task.h>
#include <rockchip/mpp_meta.h>

/* Single capture thread, one submitted input. If submission or return fails,
 * keep any outstanding input until encoder_close, before releasing capture. */
struct encoder_session {
    MppCtx ctx;
    MppApi *mpi;
    MppBufferGroup grp;
    MppBuffer fbuf, task_packet_buffer;
    size_t fsize;
    int width, height, stride;
    MppTask input_task, submitted_task, unused_tasks[32];
    unsigned unused_count;
    MppFrame shared_frame;
    MppPacket shared_packet;
    unsigned long long input_returned;
};

#ifdef __cplusplus
extern "C" {
#endif
int encoder_open(struct encoder_session *e, int w, int h, int stride, int kbps, int fps, int gop, int shared);
void encoder_close(struct encoder_session *e);
/* On success the caller owns the new frame until it submits the input. */
int encoder_prepare(const struct encoder_session *e, MppBuffer input, RK_S64 pts, MppFrame *frame);
MPP_RET encoder_submit(struct encoder_session *e, MppFrame frame);
MPP_RET encoder_packet(struct encoder_session *e, MppPacket *packet);
int encoder_return(struct encoder_session *e, MppBuffer buffer, RK_S64 pts);
#ifdef __cplusplus
}
#endif
