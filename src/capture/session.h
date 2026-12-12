#pragma once
#include "frame.h"
#include <rockchip/mpp_buffer.h>

typedef int (*capture_ioctl)(int, unsigned long, void *);
struct capture_session {
    int fd, nbufs, dmabuf;
    unsigned w, h, stride;
    size_t required;
    void *map[8];
    size_t len[8];
    MppBuffer input[8];
    MppBufferGroup group;
    struct frame_slot slots[8];
    capture_ioctl io;
    struct capture_device *device; /* owns fd and mappings; fields above are views */
};

/* One session per process, operated by its capture thread. Initialize fd=-1.
 * Open queues every negotiated slot. On failure all resources are unwound. */
#ifdef __cplusplus
extern "C" {
#endif
int capture_open(struct capture_session *c, const char *dev, int w, int h, int nbufs,
                 int dmabuf, int verbose, capture_ioctl io);
void capture_close(struct capture_session *c);
int capture_take(struct capture_session *c, const struct v4l2_buffer *b, int strict_clock);
int capture_requeue(struct capture_session *c, struct v4l2_buffer *b);
#ifdef __cplusplus
}
#endif
