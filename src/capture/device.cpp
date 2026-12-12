#include "session.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "../resource/unique.h"
#include <memory>
#include <new>

// The C frame path sees borrowed views. This owner also handles partially
// initialized sessions. Stop DMA before releasing the pool, never close MPP fds.
struct capture_device {
    capture_session& view;
    camera::UniqueFd fd;
    camera::Mapping maps[8];
    explicit capture_device(capture_session& session) noexcept : view(session) {}
    capture_device(const capture_device&) = delete;
    capture_device& operator=(const capture_device&) = delete;
    ~capture_device() {
        if (fd.get()>=0) {
            auto type=V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
            view.io(fd.get(),VIDIOC_STREAMOFF,&type);
            for (auto& mapping : maps) mapping.reset();
            v4l2_requestbuffers release{};
            release.type=type;
            release.memory=view.dmabuf ? V4L2_MEMORY_DMABUF : V4L2_MEMORY_MMAP;
            view.io(fd.get(),VIDIOC_REQBUFS,&release);
            fd.reset();
        }
        for (auto& input : view.input)
            if (input) mpp_buffer_put(input);
        if (view.group) mpp_buffer_group_put(view.group);
        view={};
        view.fd=-1;
    }
};

void capture_close(capture_session *c)
{
    if (c) delete c->device;
}

int capture_open(struct capture_session *c, const char *dev, int w, int h, int nbufs,
		 int dmabuf, int verbose, capture_ioctl io)
{
	struct v4l2_format f;
	struct v4l2_requestbuffers rb;
	unsigned i;

	if (!c || !io || c->device || c->fd >= 0 || nbufs < 1 || nbufs > 8 || w <= 0 || h <= 0) return -1;
	*c = {};
	c->fd = -1;
	c->dmabuf = dmabuf;
	c->io = io;
	std::unique_ptr<capture_device> device(new(std::nothrow) capture_device(*c));
	if (!device) return -1;
	device->fd.reset(open(dev, O_RDWR | O_NONBLOCK | O_CLOEXEC));
	c->fd = device->fd.get();
	if (c->fd < 0) {
		perror("open");
		return -1;
	}
	memset(&f, 0, sizeof(f));
	f.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	f.fmt.pix_mp.width = w;
	f.fmt.pix_mp.height = h;
	f.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
	f.fmt.pix_mp.field = V4L2_FIELD_NONE;
	if (c->io(c->fd, VIDIOC_S_FMT, &f) < 0) {
		perror("S_FMT");
		return -1;
	}
	c->w = f.fmt.pix_mp.width;
	c->h = f.fmt.pix_mp.height;
	c->stride = f.fmt.pix_mp.plane_fmt[0].bytesperline;
	if (nv12_layout(&f.fmt.pix_mp, &c->required)) {
		fprintf(stderr, "invalid single plane NV12 layout\n");
		return -1;
	}
	if (verbose)
		printf(">>> S_FMT 回填 %ux%u stride=%u sizeimage=%u\n", c->w, c->h,
		       c->stride, f.fmt.pix_mp.plane_fmt[0].sizeimage);

	memset(&rb, 0, sizeof(rb));
	rb.count = nbufs;
	rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	rb.memory = c->dmabuf ? V4L2_MEMORY_DMABUF : V4L2_MEMORY_MMAP;
	if (c->io(c->fd, VIDIOC_REQBUFS, &rb) < 0) {
		perror("REQBUFS");
		return -1;
	}
	if (!rb.count || rb.count > sizeof(c->map) / sizeof(c->map[0])) {
		fprintf(stderr, "REQBUFS 返回不支持的数量 %u\n", rb.count);
		return -1;
	}
	c->nbufs = rb.count;
	if (c->dmabuf &&
	    (mpp_buffer_group_get_internal(&c->group, MPP_BUFFER_TYPE_ION) != MPP_OK || !c->group)) {
		fprintf(stderr, "MPP 采集缓冲池分配失败\n");
		return -1;
	}
	for (i = 0; i < rb.count; i++) {
		struct v4l2_buffer b;
		struct v4l2_plane pl;

		memset(&pl, 0, sizeof(pl));
		memset(&b, 0, sizeof(b));
		b.type = rb.type;
		b.memory = rb.memory;
		b.index = i;
		b.length = 1;
		b.m.planes = &pl;
		if (c->io(c->fd, VIDIOC_QUERYBUF, &b) < 0) {
			perror("QUERYBUF");
			return -1;
		}
		c->len[i] = pl.length;
		if (b.length != 1 || b.index != (unsigned)i || c->len[i] < c->required) {
			fprintf(stderr, "采集 buffer %u 长度不足\n", i);
			return -1;
		}
		if (c->dmabuf) {
			/* QUERYBUF includes the BSP's allocation-height padding. */
			if (mpp_buffer_get(c->group, &c->input[i], c->len[i]) != MPP_OK ||
			    !c->input[i] || mpp_buffer_get_size(c->input[i]) < c->len[i] ||
			    !(c->map[i] = mpp_buffer_get_ptr(c->input[i])) ||
			    (pl.m.fd = mpp_buffer_get_fd(c->input[i])) < 0) {
				fprintf(stderr, "共享采集缓冲 %u 分配失败\n", i);
				return -1;
			}
		} else {
			device->maps[i] = camera::Mapping(mmap(nullptr, pl.length, PROT_READ | PROT_WRITE,
					  MAP_SHARED, c->fd, pl.m.mem_offset), pl.length);
			c->map[i] = device->maps[i].get();
			if (c->map[i] == MAP_FAILED) {
				perror("mmap");
				return -1;
			}
		}
		if (c->io(c->fd, VIDIOC_QBUF, &b) < 0) {
			perror("QBUF");
			return -1;
		}
	}
	{
		auto t = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;

		if (c->io(c->fd, VIDIOC_STREAMON, &t) < 0) {
			perror("STREAMON");
			return -1;
		}
	}
	c->device = device.release();
	return 0;
}
