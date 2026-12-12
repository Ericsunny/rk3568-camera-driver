#include "session.h"
#include <errno.h>

int capture_take(struct capture_session *c, const struct v4l2_buffer *b, int strict_clock)
{
	if (c->fd < 0 || b->index >= (unsigned)c->nbufs || b->index >= 8 ||
	    !c->map[b->index] || (c->dmabuf && !c->input[b->index])) return -1;
	return frame_take(&c->slots[b->index], b, c->len[b->index], c->required, strict_clock);
}

int capture_requeue(struct capture_session *c, struct v4l2_buffer *b)
{
	unsigned i = b->index;
	if (c->fd < 0 || i >= (unsigned)c->nbufs || i >= 8 ||
	    c->slots[i].owner != USER_FRAME || c->slots[i].sequence != b->sequence) {
		errno = EINVAL;
		return -1;
	}
	if (c->dmabuf) {
		int fd = mpp_buffer_get_fd(c->input[i]);
		if (fd < 0) { errno = EBADF; return -1; }
		b->m.planes[0].m.fd = fd;
		b->m.planes[0].length = c->len[i];
	}
	if (c->io(c->fd, VIDIOC_QBUF, b) < 0) return -1;
	c->slots[i].owner = DRIVER;
	return 0;
}
