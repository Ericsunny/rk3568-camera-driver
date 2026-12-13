#include "frame.h"
#include <limits.h>

int nv12_layout(const struct v4l2_pix_format_mplane *f, size_t *required)
{
    size_t stride = f->plane_fmt[0].bytesperline;
    if (f->pixelformat != V4L2_PIX_FMT_NV12 || f->num_planes != 1 ||
        !f->width || !f->height || (f->width & 1) || (f->height & 1) ||
        stride < f->width || stride > INT_MAX || f->height > INT_MAX ||
        stride > SIZE_MAX / f->height) return -1;
    size_t pixels = stride * f->height;
    if (pixels > SIZE_MAX / 3 || pixels * 3 / 2 > f->plane_fmt[0].sizeimage)
        return -1;
    *required = pixels * 3 / 2;
    return 0;
}

int frame_take(struct frame_slot *slot, const struct v4l2_buffer *b,
               size_t capacity, size_t required, int strict_clock)
{
    const struct v4l2_plane *p = b->m.planes;
    if (slot->owner != DRIVER || b->type != V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE ||
        b->length != 1 || !p || (b->flags & V4L2_BUF_FLAG_ERROR) ||
        !required || p->data_offset || p->bytesused < required ||
        p->bytesused > capacity || p->bytesused > p->length || p->length > capacity)
        return -1;
    if ((b->flags & V4L2_BUF_FLAG_TIMESTAMP_MASK) == V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC) {
        if (b->timestamp.tv_sec < 0 || b->timestamp.tv_usec < 0 ||
            b->timestamp.tv_usec >= 1000000 ||
            (uint64_t)b->timestamp.tv_sec > (UINT64_MAX - 999999000)/1000000000 ||
            (strict_clock && !b->timestamp.tv_sec && !b->timestamp.tv_usec)) return -1;
    } else if (strict_clock) return -1;
    slot->sequence = b->sequence;
    slot->owner = USER_FRAME;
    return 0;
}

int frame_handoff(struct frame_slot *slot, uint32_t sequence)
{
    if (slot->owner != USER_FRAME || slot->sequence != sequence) return -1;
    slot->owner = ENCODER;
    return 0;
}

int frame_returned(struct frame_slot *slot, uint32_t sequence)
{
    if (slot->owner != ENCODER || slot->sequence != sequence) return -1;
    slot->owner = USER_FRAME;
    return 0;
}
