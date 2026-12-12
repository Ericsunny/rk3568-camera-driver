#pragma once
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include <linux/videodev2.h>

enum frame_owner { DRIVER, USER_FRAME, ENCODER };
struct frame_slot {
    enum frame_owner owner;
    uint32_t sequence;
};

/* NV12, single plane. A successful take is paired with one QBUF or
 * teardown. Failure after handoff never grants permission to QBUF. */
#ifdef __cplusplus
extern "C" {
#endif
int nv12_layout(const struct v4l2_pix_format_mplane *format, size_t *required);
int frame_take(struct frame_slot *slot, const struct v4l2_buffer *b,
               size_t capacity, size_t required, int strict_clock);
int frame_handoff(struct frame_slot *slot, uint32_t sequence);
int frame_returned(struct frame_slot *slot, uint32_t sequence);
#ifdef __cplusplus
}
#endif
