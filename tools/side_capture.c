/* Finite OV8858 capture beside the running entrance service. The resolver
 * supplies the device. Check the ISP instance before changing any format. */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

enum { WIDTH = 1280, HEIGHT = 960, SLOTS = 4 };
static volatile sig_atomic_t stopping;
static void stop(int sig) { stopping = sig; }

struct slot { void *address; size_t length; };
struct capture {
	int fd, changed, allocated, streaming;
	unsigned count, stride;
	struct v4l2_format previous;
	struct slot slots[SLOTS];
};

static int checked(int fd, unsigned long cmd, void *arg, const char *name)
{
	int rc;
	do { rc = ioctl(fd, cmd, arg); } while (rc < 0 && errno == EINTR);
	if (rc < 0) perror(name);
	return rc;
}

static struct v4l2_buffer buffer(unsigned index, struct v4l2_plane *plane)
{
	return (struct v4l2_buffer){ .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE,
		.memory = V4L2_MEMORY_MMAP, .index = index, .length = 1, .m.planes = plane };
}

static int prepare(struct capture *c)
{
	struct v4l2_capability caps = {0};
	if (checked(c->fd, VIDIOC_QUERYCAP, &caps, "QUERYCAP") < 0) return -1;
	if (strcmp((char *)caps.bus_info, "platform:rkisp-vir1") ||
	    strcmp((char *)caps.card, "rkisp_mainpath")) {
		fprintf(stderr, "expected RK3568 vir1 mainpath, got %s / %s\n", caps.bus_info, caps.card);
		return -1;
	}
	c->previous.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	if (checked(c->fd, VIDIOC_G_FMT, &c->previous, "G_FMT") < 0) return -1;
	struct v4l2_format fmt = { .type = c->previous.type };
	struct v4l2_pix_format_mplane *pix = &fmt.fmt.pix_mp;
	pix->width = WIDTH;
	pix->height = HEIGHT;
	pix->pixelformat = V4L2_PIX_FMT_NV12;
	pix->field = V4L2_FIELD_NONE;
	if (checked(c->fd, VIDIOC_S_FMT, &fmt, "S_FMT") < 0) return -1;
	c->changed = 1;
	c->stride = pix->plane_fmt[0].bytesperline;
	if (pix->width != WIDTH || pix->height != HEIGHT ||
	    pix->pixelformat != V4L2_PIX_FMT_NV12 || pix->num_planes != 1 ||
	    c->stride < WIDTH || (uint64_t)c->stride * HEIGHT * 3 / 2 > pix->plane_fmt[0].sizeimage) {
		fprintf(stderr, "driver returned incompatible NV12 layout\n");
		return -1;
	}
	printf("format=NV12 width=%u height=%u stride=%u sizeimage=%u\n",
		pix->width, pix->height, c->stride, pix->plane_fmt[0].sizeimage);
	struct v4l2_requestbuffers req = { .type = fmt.type, .memory = V4L2_MEMORY_MMAP,
		.count = SLOTS };
	if (checked(c->fd, VIDIOC_REQBUFS, &req, "REQBUFS") < 0) return -1;
	c->allocated = 1;
	if (!req.count || req.count > SLOTS) {
		fprintf(stderr, "unexpected buffer count %u\n", req.count);
		return -1;
	}
	c->count = req.count;
	for (unsigned i = 0; i < c->count; ++i) {
		struct v4l2_plane plane = {0};
		struct v4l2_buffer b = buffer(i, &plane);
		if (checked(c->fd, VIDIOC_QUERYBUF, &b, "QUERYBUF") < 0) return -1;
		struct slot *s = &c->slots[i];
		s->length = plane.length;
		s->address = mmap(NULL, s->length, PROT_READ | PROT_WRITE, MAP_SHARED, c->fd, plane.m.mem_offset);
		if (s->address == MAP_FAILED) { perror("mmap"); return -1; }
		if (checked(c->fd, VIDIOC_QBUF, &b, "initial QBUF") < 0) return -1;
	}
	if (stopping || checked(c->fd, VIDIOC_STREAMON, &fmt.type, "STREAMON") < 0) return -1;
	c->streaming = 1;
	return 0;
}

static int collect(struct capture *c, unsigned target)
{
	unsigned last_sequence = 0;
	int64_t last_us = 0;
	struct pollfd p = { .fd = c->fd, .events = POLLIN };
	puts("ordinal,sequence,ts_us,bytesused,flags,y_min,y_max,y_grid_fnv1a");
	for (unsigned n = 0; n < target && !stopping; ) {
		int rc = poll(&p, 1, 1200);
		if (rc < 0 && errno == EINTR) continue;
		if (rc < 0) { perror("poll"); return -1; }
		if (!rc || !(p.revents & POLLIN) || (p.revents & (POLLERR | POLLHUP | POLLNVAL))) {
			fprintf(stderr, "frame timeout or poll error: revents=%#x\n", p.revents);
			return -1;
		}
		struct v4l2_plane plane = {0};
		struct v4l2_buffer b = buffer(0, &plane);
		if (checked(c->fd, VIDIOC_DQBUF, &b, "DQBUF") < 0) return -1;
		size_t image = (size_t)c->stride * HEIGHT * 3 / 2;
		if (b.index >= c->count || plane.bytesused > c->slots[b.index].length ||
		    plane.data_offset > plane.bytesused || image > plane.bytesused - plane.data_offset ||
		    (b.flags & V4L2_BUF_FLAG_ERROR)) {
			fprintf(stderr, "invalid frame sequence=%u slot=%u used=%u offset=%u flags=%#x\n",
				b.sequence, b.index, plane.bytesused, plane.data_offset, b.flags);
			return -1;
		}
		const unsigned char *y = (unsigned char *)c->slots[b.index].address + plane.data_offset;
		unsigned lo = 255, hi = 0;
		uint32_t hash = 2166136261u;
		for (unsigned row = 16; row < HEIGHT; row += 32) {
			for (unsigned col = 16; col < WIDTH; col += 32) {
				unsigned v = y[(size_t)row * c->stride + col];
				if (v < lo) lo = v;
				if (v > hi) hi = v;
				hash = (hash ^ v) * 16777619u;
			}
		}
		int64_t us = (int64_t)b.timestamp.tv_sec * 1000000 + b.timestamp.tv_usec;
		unsigned sequence = b.sequence, used = plane.bytesused, flags = b.flags;
		if (checked(c->fd, VIDIOC_QBUF, &b, "return QBUF") < 0) return -1;
		printf("%u,%u,%" PRId64 ",%u,%#x,%u,%u,%08" PRIx32 "\n",
			n + 1, sequence, us, used, flags, lo, hi, hash);
		if (n && (sequence != last_sequence + 1u || us <= last_us)) {
			fprintf(stderr, "side frame discontinuity after sequence=%u\n", last_sequence);
			return -1;
		}
		last_sequence = sequence;
		last_us = us;
		++n;
	}
	return stopping ? -1 : 0;
}

static int release(struct capture *c)
{
	int rc = 0;
	if (c->streaming && checked(c->fd, VIDIOC_STREAMOFF, &c->previous.type, "STREAMOFF") < 0)
		rc = -1;
	for (unsigned i = 0; i < c->count; ++i) {
		struct slot *s = &c->slots[i];
		if (s->address && s->address != MAP_FAILED && munmap(s->address, s->length) < 0) {
			perror("munmap"); rc = -1;
		}
	}
	struct v4l2_requestbuffers req = { .type = c->previous.type, .memory = V4L2_MEMORY_MMAP };
	if (c->allocated && checked(c->fd, VIDIOC_REQBUFS, &req, "release REQBUFS") < 0) rc = -1;
	if (c->changed && checked(c->fd, VIDIOC_S_FMT, &c->previous, "restore S_FMT") < 0) rc = -1;
	if (close(c->fd) < 0) { perror("close"); rc = -1; }
	return rc;
}

int main(int argc, char **argv)
{
	char *end;
	errno = 0;
	long count = argc == 3 ? strtol(argv[2], &end, 10) : 0;
	if (count < 1 || count > 100000 || errno || *end) {
		fprintf(stderr, "usage: side_capture OV8858_MAIN_DEVICE FRAME_COUNT (1..100000)\n");
		return 2;
	}
	struct sigaction sa = { .sa_handler = stop };
	sigemptyset(&sa.sa_mask);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);
	sigaction(SIGPIPE, &sa, NULL);
	setvbuf(stdout, NULL, _IOLBF, 0);
	struct capture c = { .fd = open(argv[1], O_RDWR | O_NONBLOCK | O_CLOEXEC) };
	if (c.fd < 0) { perror("open"); return 1; }
	int rc = prepare(&c);
	if (!rc) rc = collect(&c, (unsigned)count);
	if (release(&c) < 0 || ferror(stdout)) rc = -1;
	if (stopping) fprintf(stderr, "stopped by signal %d\n", (int)stopping);
	return rc || stopping ? 1 : 0;
}
