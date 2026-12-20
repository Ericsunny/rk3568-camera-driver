/*
 * evrec.c —— 事件前后录像（.h264 + .json）
 *
 * 采集 /dev/video5 → MPP 硬编 H.264 → 环形缓冲（按字节上限）
 * 收到 SIGUSR1（或触发文件变化）后，继续录 post 秒，然后把
 * "最近一个 IDR 起的 pre 段 + post 段" 写成 .h264，并写同名 .json。
 *
 * 板载编译:
 *   gcc -O2 -o evrec evrec.c -lrockchip_mpp -lpthread
 * 用法:
 *   ./evrec -d /dev/video5 -w 1920 -h 1080 --pre 3 --post 2 \
 *           --ring-mb 64 -o /root/ev/ev1 --trigger /tmp/evrec.trigger
 * 触发:
 *   kill -USR1 $(pidof evrec)     或   echo 1 > /tmp/evrec.trigger
 *
 * 设计约束（判据）:
 *   1) 环形缓冲只能从 IDR 起算，dump 时丢弃起点之前的 P 帧；
 *   2) pre 由时长决定，但受 --ring-mb 字节上限约束，冲突时以字节为准；
 *   3) .json 逐包记录 seq(源帧序号)/pkt/ts/key, 1 包 = 1 解码帧时
 *      "解码帧数 == 记录数" 才算切片正确。
 */
#define _GNU_SOURCE
#if defined(HAVE_RGA) && !defined(HAVE_RKNN)
#error "evrec RGA-only builds are unsupported; enable HAVE_RKNN with HAVE_RGA"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <stdatomic.h>
#include <time.h>
#include <stdint.h>
#include <limits.h>
#include <pthread.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/statvfs.h>
#include <sys/uio.h>
#include <dirent.h>
#include "rtsp_hub.h"
#ifdef ENTRANCE_NEXT
#include "../src/storage/segment_writer.h"
#else
#include "evrec_writer.h"
#endif
#include "evrec_metrics.h"
#include "evrec_pipeline.h"
#ifdef ENTRANCE_NEXT
#include "../src/health/progress_guard.h"
#include "../src/health/channel.h"
static struct progress_channel monitor;
#include "../src/config/recorder_options.h"
#include "../src/storage/names.h"
#include "../src/storage/volume.h"
#include "../src/event/preroll.h"
#include "../src/event/policy.h"
static struct preroll g_history;
static struct event_policy g_policy;
static int g_new_episode;
#if defined(HAVE_RKNN) && defined(HAVE_RGA)
static struct confirmation g_confirmed;
#endif
static struct volume g_volume;
static struct progress_guard g_progress;
#endif
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <math.h>
#ifdef HAVE_RKNN
#include <rknn_api.h>
#endif
#ifdef HAVE_RGA
#include <rga/im2d.h>
#include <rga/rga.h>
#endif
#include <linux/videodev2.h>
#include <linux/dma-buf.h>
#include <rockchip/rk_mpi.h>
#include <rockchip/mpp_frame.h>
#include <rockchip/mpp_packet.h>
#include <rockchip/mpp_buffer.h>
#include <rockchip/mpp_task.h>
#include <rockchip/mpp_meta.h>

#ifndef ENTRANCE_NEXT
#define MAX_FRAMES 4096

struct rec {
	unsigned char *data;
	int len;
	double ts_ms;		/* 自启动 */
	/* 源帧序号: 只有 DQBUF 成功才 +1。一帧可能吐出多个编码包,
	 * 这些包共用同一个 seq, 用 pkt 区分帧内第几个包。 */
	unsigned seq;
	unsigned pkt;		/* 帧内包序号, 0 起; 与 seq 一起唯一标识一个包 */
	int key;
	double abs_ms;		/* 绝对 CLOCK_REALTIME, 写 json 用 */
	double cap_ms;		/* vb2 采集时间戳(自启动); MONOTONIC flag 时与 ts_ms 同零点 */
};

static struct rec ring[MAX_FRAMES];
static int ring_head, ring_cnt;
#endif
static unsigned g_pre_seq;      /* pre 窗口首帧的绝对 seq */
static unsigned long g_pushed;  /* 累计入环帧数(诊断) */
static int g_events, g_max_events;
#ifndef ENTRANCE_NEXT
static char g_outbuf[640];
#endif
#ifdef ENTRANCE_NEXT
static size_t ring_limit = 64u << 20;
#else
static size_t ring_bytes, ring_limit = 64u << 20;
#endif
static double t0_ms;
static volatile sig_atomic_t g_trigger;
static volatile sig_atomic_t g_stop;	/* SIGTERM: 优雅退出 */
static const char *g_trig_path;
static int g_osd;		/* --osd 烧 OSD; 默认关闭, 不加参数行为不变 */
static int g_detect_pipeline, g_pipeline_selfcheck;
static const char *g_side_dev;
static int g_side_contiguous;
static int g_side_poll;

static unsigned g_event_side_generation;
static int g_side_available;
static unsigned g_capture_epoch;
static struct ep_job g_dp_trigger_source, g_event_trigger_source;
static uint64_t g_dp_trigger_applied_ns, g_event_trigger_applied_ns;
static int g_input_dmabuf;       /* opt-in MPP-owned capture pool; no implicit fallback */
static int g_recover = 2;	/* --recover N: 链路故障重开设备次数(0=不恢复) */
/* --fault-sim dqbuf:N[,N...]: 第 N 次 DQBUF 强制失败(仅测试) */
static int g_fault_dqbuf[8];
static int g_fault_done[8];
static int g_fault_cnt;
static unsigned g_dqbuf_calls;
static struct evm_context g_frame_metrics;
static const char *g_frame_metrics_path;

static void frame_metrics_exit(void)
{
	if (evm_finish(&g_frame_metrics) < 0)
		fprintf(stderr, ">>> 帧观测写入失败\n");
}

/* 恢复后连续采到多少帧才算"链路稳定", 稳定后恢复计数复位 */
#define RECOVER_STABLE_FRAMES 30

static double now_ms(clockid_t c)
{
	struct timespec ts;

	clock_gettime(c, &ts);
	return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static void on_sig(int s)
{
	(void)s;
	g_trigger = 1;
}

/* 与 on_sig 分开: 退出信号绝不能顺带触发一次录像 */
static void on_term(int s)
{
	(void)s;
	g_stop = 1;
	rtsp_hub_set_stop();
}

/* ---------------- V4L2 ---------------- */
#ifdef ENTRANCE_NEXT
#include "../src/recorder/media.h"
// Non-owning access from callbacks. Each executable runs one recorder.
static struct recorder_media *media_io;
#define cap (media_io->capture)
#else
static struct {
	int fd, nbufs;
	unsigned w, h, stride;	/* stride 来自 S_FMT 回填, 不等于 width */
	void *map[8];
	size_t len[8];
	MppBuffer input[8];
	MppBufferGroup group;
} cap = { .fd = -1 };
#endif

static int xioctl(int fd, unsigned long req, void *arg)
{
	int r;

	do {
		r = ioctl(fd, req, arg);
		/* g_stop 只由 SIGTERM 置位; 置位后不再重试 EINTR,
		 * 让阻塞中的 DQBUF 真正返回, 主线程才能 join 发送线程并退出 */
	} while (r < 0 && errno == EINTR && !g_stop);
	return r;
}

/*
 * 只释放采集侧: STREAMOFF -> munmap -> REQBUFS(count=0) -> close.
 * MPP 编码器与 RTSP 服务端一律不动 —— 恢复链路时它们必须活下来,
 * 否则 RTSP 客户端会断开、编码参数集也要重建。
 */
#ifdef ENTRANCE_NEXT
static void cap_release(void) { capture_close(&cap); }

static int cap_open(const char *dev, int w, int h, int nbufs)
{
	if (capture_open(&cap, dev, w, h, nbufs, g_input_dmabuf, g_osd, xioctl))
		return -1;
	++g_capture_epoch;
	progress_guard_on_streamon(&g_progress, ep_now());
	evm_new_epoch(&g_frame_metrics);
	return 0;
}
#else
static void cap_release(void)
{
	enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	struct v4l2_requestbuffers rb;
	int i;

	if (cap.fd < 0)
		return;
	xioctl(cap.fd, VIDIOC_STREAMOFF, &t);
	for (i = 0; i < cap.nbufs; i++) {
		if (!g_input_dmabuf && cap.map[i] && cap.map[i] != MAP_FAILED)
			munmap(cap.map[i], cap.len[i]);
		cap.map[i] = NULL;
		cap.len[i] = 0;
	}
	memset(&rb, 0, sizeof(rb));
	rb.count = 0;		/* 释放 vb2 buffer */
	rb.type = t;
	rb.memory = g_input_dmabuf ? V4L2_MEMORY_DMABUF : V4L2_MEMORY_MMAP;
	xioctl(cap.fd, VIDIOC_REQBUFS, &rb);
	close(cap.fd);
	for (i = 0; i < 8; i++) {
		if (cap.input[i])
			mpp_buffer_put(cap.input[i]);
		cap.input[i] = NULL;
	}
	if (cap.group)
		mpp_buffer_group_put(cap.group);
	cap.group = NULL;
	cap.fd = -1;
	cap.nbufs = 0;
}

static int cap_open(const char *dev, int w, int h, int nbufs)
{
	struct v4l2_format f;
	struct v4l2_requestbuffers rb;
	int i;

	cap.fd = open(dev, O_RDWR | O_NONBLOCK);
	if (cap.fd < 0) {
		perror("open");
		return -1;
	}
	memset(&f, 0, sizeof(f));
	f.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	f.fmt.pix_mp.width = w;
	f.fmt.pix_mp.height = h;
	f.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
	f.fmt.pix_mp.field = V4L2_FIELD_NONE;
	if (xioctl(cap.fd, VIDIOC_S_FMT, &f) < 0) {
		perror("S_FMT");
		goto fail;
	}
	cap.w = f.fmt.pix_mp.width;
	cap.h = f.fmt.pix_mp.height;
	if (f.fmt.pix_mp.pixelformat != V4L2_PIX_FMT_NV12 ||
	    f.fmt.pix_mp.num_planes != 1 || !cap.w || !cap.h ||
	    (cap.w & 1) || (cap.h & 1)) {
		fprintf(stderr, "S_FMT 未返回可用的单平面 NV12\n");
		goto fail;
	}
	/* 1920x1080 实测 stride 可能不等于 1920: 必须用回填值算 Y 平面步长 */
	cap.stride = f.fmt.pix_mp.plane_fmt[0].bytesperline;
	if (cap.stride < cap.w ||
	    (size_t)f.fmt.pix_mp.plane_fmt[0].sizeimage < (size_t)cap.stride * cap.h * 3 / 2) {
		fprintf(stderr, "S_FMT 返回的 stride/sizeimage 不足\n");
		goto fail;
	}
	if (g_osd)
		printf(">>> S_FMT 回填 %ux%u stride=%u sizeimage=%u\n", cap.w, cap.h,
		       cap.stride, f.fmt.pix_mp.plane_fmt[0].sizeimage);

	memset(&rb, 0, sizeof(rb));
	rb.count = nbufs;
	rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	rb.memory = g_input_dmabuf ? V4L2_MEMORY_DMABUF : V4L2_MEMORY_MMAP;
	if (xioctl(cap.fd, VIDIOC_REQBUFS, &rb) < 0) {
		perror("REQBUFS");
		goto fail;
	}
	if (!rb.count || rb.count > sizeof(cap.map) / sizeof(cap.map[0])) {
		fprintf(stderr, "REQBUFS 返回不支持的数量 %u\n", rb.count);
		goto fail;
	}
	cap.nbufs = rb.count;
	if (g_input_dmabuf &&
	    mpp_buffer_group_get_internal(&cap.group, MPP_BUFFER_TYPE_ION) != MPP_OK) {
		fprintf(stderr, "MPP 采集缓冲池分配失败\n");
		goto fail;
	}
	for (i = 0; i < rb.count; i++) {
		struct v4l2_buffer b;
		struct v4l2_plane pl;
		struct v4l2_exportbuffer ex;

		memset(&pl, 0, sizeof(pl));
		memset(&b, 0, sizeof(b));
		b.type = rb.type;
		b.memory = rb.memory;
		b.index = i;
		b.length = 1;
		b.m.planes = &pl;
		if (xioctl(cap.fd, VIDIOC_QUERYBUF, &b) < 0) {
			perror("QUERYBUF");
			goto fail;
		}
		cap.len[i] = pl.length;
		if (cap.len[i] < (size_t)cap.stride * cap.h * 3 / 2) {
			fprintf(stderr, "采集 buffer %d 长度不足\n", i);
			goto fail;
		}
		if (g_input_dmabuf) {
			/* QUERYBUF includes the BSP's allocation-height padding. */
			if (mpp_buffer_get(cap.group, &cap.input[i], cap.len[i]) != MPP_OK ||
			    !cap.input[i] ||
			    !(cap.map[i] = mpp_buffer_get_ptr(cap.input[i])) ||
			    (pl.m.fd = mpp_buffer_get_fd(cap.input[i])) < 0) {
				fprintf(stderr, "共享采集缓冲 %d 分配失败\n", i);
				goto fail;
			}
		} else {
			cap.map[i] = mmap(NULL, pl.length, PROT_READ | PROT_WRITE,
					  MAP_SHARED, cap.fd, pl.m.mem_offset);
			if (cap.map[i] == MAP_FAILED) {
				perror("mmap");
				goto fail;
			}
		}
		if (xioctl(cap.fd, VIDIOC_QBUF, &b) < 0) {
			perror("QBUF");
			goto fail;
		}
		(void)ex;
	}
	{
		enum v4l2_buf_type t = rb.type;

		if (xioctl(cap.fd, VIDIOC_STREAMON, &t) < 0) {
			perror("STREAMON");
			goto fail;
		}
	}
	++g_capture_epoch;
	evm_new_epoch(&g_frame_metrics);
	return 0;
fail:
	/* 重开失败必须把半开的设备关掉, 否则恢复重试会 EBUSY/fd 泄漏 */
	cap_release();
	return -1;
}
#endif

/* ---------------- OSD: 源帧 seq + 相对时间(烧在 NV12 的 Y 平面) ---------------- */
/* 5x7 点阵, 每行 5 bit; 与 camd.c 同一份表(0-9 : . # t) */
static const unsigned char font5x7[14][7] = {
	{0x0E,0x11,0x13,0x15,0x19,0x11,0x0E},	/* 0 */
	{0x04,0x0C,0x04,0x04,0x04,0x04,0x0E},	/* 1 */
	{0x0E,0x11,0x01,0x02,0x04,0x08,0x1F},	/* 2 */
	{0x1F,0x02,0x04,0x02,0x01,0x11,0x0E},	/* 3 */
	{0x02,0x06,0x0A,0x12,0x1F,0x02,0x02},	/* 4 */
	{0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E},	/* 5 */
	{0x06,0x08,0x10,0x1E,0x11,0x11,0x0E},	/* 6 */
	{0x1F,0x01,0x02,0x04,0x08,0x08,0x08},	/* 7 */
	{0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E},	/* 8 */
	{0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C},	/* 9 */
	{0x00,0x0C,0x0C,0x00,0x0C,0x0C,0x00},	/* : */
	{0x00,0x00,0x00,0x00,0x0C,0x0C,0x00},	/* . */
	{0x0A,0x0A,0x1F,0x0A,0x1F,0x0A,0x0A},	/* # */
	{0x04,0x04,0x0E,0x04,0x04,0x05,0x02},	/* t */
};

static unsigned g_osd_seq;	/* 源帧序号, 与写进 .json 的 seq/frame_seq 同源 */
static double g_osd_ms;		/* 相对首帧的毫秒数, 与 .json 的 ts_ms 同口径 */
static int g_ts_flags = -1;	/* 首帧的 V4L2_BUF_FLAG_TIMESTAMP_*(<0=还没见过帧) */

/* NV12 的 Y 平面单字节写: 步长用 S_FMT 回填的 stride, 不是 width */
static void put_y_px(unsigned char *y_plane, int stride, int W, int H,
		     int x, int y, unsigned char v)
{
	if (x < 0 || y < 0 || x >= W || y >= H)
		return;
	y_plane[(size_t)y * stride + x] = v;
}

static int glyph_idx(char ch)
{
	if (ch >= '0' && ch <= '9')
		return ch - '0';
	if (ch == ':')
		return 10;
	if (ch == '.')
		return 11;
	if (ch == '#')
		return 12;
	if (ch == 't')
		return 13;
	return -1;
}

static void draw_text(unsigned char *y_plane, int stride, int W, int H,
		      int x, int y0, const char *s, int sc)
{
	for (; *s; s++) {
		int gi = glyph_idx(*s), r, cc;

		if (gi < 0) {		/* 空格: 只前进 */
			x += 4 * sc;
			continue;
		}
		for (r = 0; r < 7; r++) {
			for (cc = 0; cc < 5; cc++) {
				int on = (font5x7[gi][r] >> (4 - cc)) & 1;
				int dy, dx;

				for (dy = 0; dy < sc; dy++)
					for (dx = 0; dx < sc; dx++)
						put_y_px(y_plane, stride, W, H,
							 x + cc * sc + dx,
							 y0 + r * sc + dy,
							 on ? 255 : 0);
			}
		}
		x += 6 * sc;
	}
}

/* 左上角两行: "#<seq>" / "t mm:ss.mmm" (相对首帧) */
static void draw_osd(unsigned char *y_plane, int stride, int W, int H)
{
	char l1[32], l2[32];
	unsigned el = g_osd_ms > 0 ? (unsigned)(g_osd_ms + 0.5) : 0;
	int sec = (int)(el / 1000), ms = (int)(el % 1000);
	int x, y;

	snprintf(l1, sizeof(l1), "#%u", g_osd_seq);
	snprintf(l2, sizeof(l2), "t %02d:%02d.%03d", sec / 60, sec % 60, ms);
	/* 先铺黑底再画白字, 保证任何背景上都可读(与 camd 同) */
	for (y = 2; y < 2 + 2 * 9 * 2 + 4; y++)
		for (x = 2; x < 2 + 14 * 12 + 4; x++)
			put_y_px(y_plane, stride, W, H, x, y, 0);
	draw_text(y_plane, stride, W, H, 4, 4, l1, 2);
	draw_text(y_plane, stride, W, H, 4, 4 + 16, l2, 2);
}

/* ---------------- MPP ---------------- */
#ifdef ENTRANCE_NEXT
#define encoder (media_io->codec)
static unsigned long long g_input_copy_bytes;
/* Adapter for the shared legacy loop and the recovery hooks. Only the
 * session module owns MPP handles and the exact-return protocol. */
#define g_mpi encoder.mpi
#define g_ctx encoder.ctx
#define g_fsize encoder.fsize
#define g_fbuf encoder.fbuf
#define g_shared_frame encoder.shared_frame
#define g_submitted_task encoder.submitted_task
#define g_input_returned encoder.input_returned
#else
static MppCtx g_ctx;
static MppApi *g_mpi;
static MppBufferGroup g_grp;
static MppBuffer g_fbuf;
static size_t g_fsize;
static MppBuffer g_task_packet_buffer;
static MppTask g_input_task, g_submitted_task, g_unused_tasks[32];
static unsigned g_unused_count;
static MppFrame g_shared_frame;
static MppPacket g_shared_packet;
static unsigned long long g_input_copy_bytes, g_input_returned;
#endif

static int shared_cpu_sync(int fd, unsigned long long flags)
{
	struct dma_buf_sync sync = { .flags = flags };
	int ret, retries = 0;

	do {
		ret = ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
	} while (ret < 0 && (errno == EINTR || errno == EAGAIN) && !g_stop && ++retries < 4);
	return ret;
}

/* Task mode exposes the exact input returned by MPP; enqueue alone does not
 * authorize QBUF.  The capture buffer stays out of V4L2 until this round trip. */
#ifdef ENTRANCE_NEXT
static int enc_init(int w, int h, int stride, int kbps, int fps, int gop)
{
	return encoder_open(&encoder,w,h,stride,kbps,fps,gop,g_input_dmabuf);
}
static void enc_release(void) { encoder_close(&encoder); }
#define shared_submit(f) encoder_submit(&encoder,(f))
#define shared_get_packet(p) encoder_packet(&encoder,(p))
#else
static MPP_RET shared_submit(MppFrame frame)
{
	if (!g_input_task || g_submitted_task || g_shared_frame)
		return MPP_NOK;
	g_shared_frame = frame;
	if (mpp_packet_init_with_buffer(&g_shared_packet, g_task_packet_buffer) != MPP_OK ||
	    !g_shared_packet)
		return MPP_NOK;
	mpp_packet_set_length(g_shared_packet, 0);
	if (mpp_task_meta_set_frame(g_input_task, KEY_INPUT_FRAME, frame) != MPP_OK ||
	    mpp_task_meta_set_packet(g_input_task, KEY_OUTPUT_PACKET, g_shared_packet) != MPP_OK)
		return MPP_NOK;
	g_submitted_task = g_input_task;
	g_input_task = NULL;
	return g_mpi->enqueue(g_ctx, MPP_PORT_INPUT, g_submitted_task);
}

static MPP_RET shared_get_packet(MppPacket *packet)
{
	MppTask task = NULL;
	MppPacket returned = NULL;

	if (!g_submitted_task ||
	    g_mpi->poll(g_ctx, MPP_PORT_OUTPUT, (MppPollType)2000) != MPP_OK ||
	    g_mpi->dequeue(g_ctx, MPP_PORT_OUTPUT, &task) != MPP_OK || !task ||
	    mpp_task_meta_get_packet(task, KEY_OUTPUT_PACKET, &returned) != MPP_OK ||
	    !returned || returned != g_shared_packet)
		return MPP_NOK;
	/* This configuration does not enable split output. Fail explicitly if the
	 * task interface returns a partial frame rather than reusing its buffer. */
	if (mpp_packet_is_partition(returned) && !mpp_packet_is_eoi(returned))
		return MPP_NOK;
	if (g_mpi->enqueue(g_ctx, MPP_PORT_OUTPUT, task) != MPP_OK)
		return MPP_NOK;
	*packet = returned;
	g_shared_packet = NULL; /* caller now owns packet destruction */
	return MPP_OK;
}

static int shared_return_input(MppBuffer buffer, RK_S64 pts)
{
	int i;
	double deadline = now_ms(CLOCK_MONOTONIC) + 2000.0;

	for (i = 0; i < 32; i++) {
		MppTask task = NULL;
		MppFrame frame = NULL;
		double left_ms = deadline - now_ms(CLOCK_MONOTONIC);

		if (left_ms < 1 ||
		    g_mpi->poll(g_ctx, MPP_PORT_INPUT, (MppPollType)left_ms) != MPP_OK ||
		    g_mpi->dequeue(g_ctx, MPP_PORT_INPUT, &task) != MPP_OK || !task)
			return -1;
		if (task != g_submitted_task) {
			if (g_unused_count >= 32)
				return -1;
			g_unused_tasks[g_unused_count++] = task;
			continue;
		}
		if (mpp_task_meta_get_frame(task, KEY_INPUT_FRAME, &frame) != MPP_OK ||
		    !frame || frame != g_shared_frame || mpp_frame_get_pts(frame) != pts ||
		    mpp_frame_get_buffer(frame) != buffer)
			return -1;
		g_input_task = task;
		g_submitted_task = NULL;
		mpp_frame_deinit(&g_shared_frame);
		g_input_returned++;
		return 0;
	}
	return -1;
}

static int enc_init(int w, int h, int stride, int kbps, int fps, int gop)
{
	MppEncCfg cfg;

	if (mpp_create(&g_ctx, &g_mpi) != MPP_OK ||
	    mpp_init(g_ctx, MPP_CTX_ENC, MPP_VIDEO_CodingAVC) != MPP_OK) {
		fprintf(stderr, "mpp init 失败\n");
		return -1;
	}
	{
		RK_S64 timeout_ms = 2000;

		/* One input buffer is reused: wait for output completion before
		 * overwriting it, with a finite failure bound. */
		if (g_mpi->control(g_ctx, MPP_SET_OUTPUT_TIMEOUT, &timeout_ms) != MPP_OK) {
			fprintf(stderr, "设置 MPP 输出超时失败\n");
			return -1;
		}
	}
	if (mpp_enc_cfg_init(&cfg) != MPP_OK) {
		fprintf(stderr, "MPP 编码配置分配失败\n");
		return -1;
	}
	mpp_enc_cfg_set_s32(cfg, "prep:width", w);
	mpp_enc_cfg_set_s32(cfg, "prep:height", h);
	mpp_enc_cfg_set_s32(cfg, "prep:hor_stride", stride);
	mpp_enc_cfg_set_s32(cfg, "prep:ver_stride", h);
	mpp_enc_cfg_set_s32(cfg, "prep:format", MPP_FMT_YUV420SP);
	mpp_enc_cfg_set_s32(cfg, "rc:mode", MPP_ENC_RC_MODE_CBR);
	mpp_enc_cfg_set_s32(cfg, "rc:bps_target", kbps * 1000);
	mpp_enc_cfg_set_s32(cfg, "rc:bps_max", kbps * 1000 * 17 / 16);
	mpp_enc_cfg_set_s32(cfg, "rc:bps_min", kbps * 1000 * 15 / 16);
	mpp_enc_cfg_set_s32(cfg, "rc:fps_in_flex", 0);
	mpp_enc_cfg_set_s32(cfg, "rc:fps_in_num", fps);
	mpp_enc_cfg_set_s32(cfg, "rc:fps_in_denorm", 1);
	mpp_enc_cfg_set_s32(cfg, "rc:fps_out_flex", 0);
	mpp_enc_cfg_set_s32(cfg, "rc:fps_out_num", fps);
	mpp_enc_cfg_set_s32(cfg, "rc:fps_out_denorm", 1);
	mpp_enc_cfg_set_s32(cfg, "rc:gop", gop);
	mpp_enc_cfg_set_s32(cfg, "codec:type", MPP_VIDEO_CodingAVC);
	mpp_enc_cfg_set_s32(cfg, "h264:profile", 100);
	mpp_enc_cfg_set_s32(cfg, "h264:level", 51);
	if (g_mpi->control(g_ctx, MPP_ENC_SET_CFG, cfg) != MPP_OK) {
		fprintf(stderr, "SET_CFG 失败\n");
		mpp_enc_cfg_deinit(cfg);
		return -1;
	}
	mpp_enc_cfg_deinit(cfg);
	{
		MppEncHeaderMode hm = MPP_ENC_HEADER_MODE_EACH_IDR;

		/* 不要在这里调 MPP_ENC_GET_HDR_SYNC: 这个 control 会把编码器
		 * 内部头标记为"已由 ctrl 交付"(added_by_ctrl), 于是首个 IDR
		 * 不再自动带 SPS/PPS; 用户侧若没接住(旧代码传 NULL), 头就丢
		 * 了, 要等第二个 IDR 才恢复(2026-10 板端实测)。
		 * EACH_IDR 模式下让编码器自己在首个 IDR 里带头即可: 启动后
		 * 第一帧(~70 ms)就能从码流扫描到参数集, 供 SDP/dump 使用。 */
		if (g_mpi->control(g_ctx, MPP_ENC_SET_HEADER_MODE, &hm) != MPP_OK) {
			fprintf(stderr, "设置 IDR 参数集模式失败\n");
			return -1;
		}
	}
	if (mpp_buffer_group_get_internal(&g_grp, MPP_BUFFER_TYPE_ION) != MPP_OK) {
		fprintf(stderr, "MPP buffer group 分配失败\n");
		return -1;
	}
	g_fsize = (size_t)stride * h * 3 / 2;
	if (g_input_dmabuf) {
		if (mpp_buffer_get(g_grp, &g_task_packet_buffer, g_fsize) != MPP_OK ||
		    !g_task_packet_buffer ||
		    g_mpi->poll(g_ctx, MPP_PORT_INPUT, (MppPollType)2000) != MPP_OK ||
		    g_mpi->dequeue(g_ctx, MPP_PORT_INPUT, &g_input_task) != MPP_OK || !g_input_task) {
			fprintf(stderr, "MPP 共享输入任务初始化失败\n");
			return -1;
		}
		return 0;
	}
	if (mpp_buffer_get(g_grp, &g_fbuf, g_fsize) != MPP_OK) {
		fprintf(stderr, "buffer_get 失败\n");
		return -1;
	}
	return 0;
}

static void enc_release(void)
{
	if (g_ctx) {
		if (g_shared_frame)
			g_mpi->reset(g_ctx);
		mpp_destroy(g_ctx);
		g_ctx = NULL;
	}
	if (g_shared_frame)
		mpp_frame_deinit(&g_shared_frame);
	if (g_shared_packet)
		mpp_packet_deinit(&g_shared_packet);
	g_input_task = g_submitted_task = NULL;
	g_unused_count = 0;
	memset(g_unused_tasks, 0, sizeof(g_unused_tasks));
	if (g_task_packet_buffer) {
		mpp_buffer_put(g_task_packet_buffer);
		g_task_packet_buffer = NULL;
	}
	if (g_fbuf) {
		mpp_buffer_put(g_fbuf);
		g_fbuf = NULL;
	}
	if (g_grp) {
		mpp_buffer_group_put(g_grp);
		g_grp = NULL;
	}
}
#endif


/* ---------------- ① RGA 缩放(验证移植的最小一步) ---------------- */
static int g_detect, g_rga_w = 640, g_rga_h = 360;
#ifdef ENTRANCE_NEXT
static int g_npu_input_dmabuf;
#else
static unsigned long g_rga_sum, g_rga_n;
static unsigned char *g_rgb;
static int g_npu_w = 640, g_npu_h = 640;
static int g_npu_input_dmabuf;

#ifdef HAVE_RKNN
static rknn_context g_nctx;
static rknn_tensor_mem *g_npu_rgb_mem;
static int g_npu_pad_rw = -1, g_npu_pad_rh = -1;
#endif

#ifdef HAVE_RGA
static rga_buffer_t g_rga_src, g_rga_dst;
static unsigned char *g_rga_buf;

/* Preserve aspect ratio for the pinned YOLOv8 model, then pad with RGB 114. */
static void letterbox_size(unsigned sw, unsigned sh, int tw, int th, int *rw, int *rh)
{
	if ((unsigned long long)sw * (unsigned)th > (unsigned long long)sh * (unsigned)tw) {
		*rw = tw;
		*rh = (int)((unsigned long long)sh * (unsigned)tw / sw);
	} else {
		*rh = th;
		*rw = (int)((unsigned long long)sw * (unsigned)th / sh);
	}
	*rw &= ~1;
	*rh &= ~1;
}

static void pad_rgb(unsigned char *rgb, int tw, int th, int rw, int rh)
{
	int x = (tw - rw) / 2, y = (th - rh) / 2, row;
	size_t stride = (size_t)tw * 3;

	for (row = rh - 1; row >= 0; row--) {
		unsigned char *dst = rgb + (size_t)(row + y) * stride;
		memmove(dst + x * 3, rgb + (size_t)row * stride, (size_t)rw * 3);
		memset(dst, 114, (size_t)x * 3);
		memset(dst + (x + rw) * 3, 114, (size_t)(tw - x - rw) * 3);
	}
	memset(rgb, 114, (size_t)y * stride);
	memset(rgb + (size_t)(y + rh) * stride, 114, (size_t)(th - y - rh) * stride);
}

static int rga_init(void)
{
	g_rga_buf = malloc((size_t)g_rga_w * g_rga_h * 3 / 2);
	if (!g_rga_buf) {
		fprintf(stderr, "RGA 缓冲分配失败\n");
		return -1;
	}
	g_rga_dst = wrapbuffer_virtualaddr_t(g_rga_buf, g_rga_w, g_rga_h,
					     g_rga_w, g_rga_h,
					     RK_FORMAT_YCbCr_420_SP);
	return 0;
}

/* Copy mode uses the capture mapping; shared mode passes its DMA-BUF fd. */
static int rga_scale_to(const void *src_va, unsigned sw, unsigned sh, unsigned src_stride,
		     int src_fd, rknn_tensor_mem *target)
{
	IM_STATUS st;
#ifdef ENTRANCE_NEXT
#define RGB_PREFILLED (g_detect_pipeline || g_worker_input)
#else
#define RGB_PREFILLED g_detect_pipeline
#endif
#ifdef HAVE_RKNN
	int rw, rh;
	letterbox_size(sw, sh, g_npu_w, g_npu_h, &rw, &rh);
	if (rw < 2 || rh < 2)
		return -1;
	g_rga_dst = wrapbuffer_virtualaddr_t(g_rgb, rw, rh, g_npu_w, g_npu_h,
					     RK_FORMAT_RGB_888);
#endif

	if (src_fd >= 0)
		g_rga_src = wrapbuffer_fd_t(src_fd, sw, sh, src_stride, sh,
					  RK_FORMAT_YCbCr_420_SP);
	else
		g_rga_src = wrapbuffer_virtualaddr_t((void *)src_va, sw, sh, src_stride, sh,
						     RK_FORMAT_YCbCr_420_SP);
#ifdef HAVE_RKNN
	if (g_npu_input_dmabuf) {
		im_rect src_rect = {0}, dst_rect = {0}, pat_rect = {0};
		rga_buffer_t pat = {0};

		if (!target || target->fd < 0)
			return -1;
		if (RGB_PREFILLED) {
			if (g_npu_pad_rw < 0) { g_npu_pad_rw = rw; g_npu_pad_rh = rh; }
			if (rw != g_npu_pad_rw || rh != g_npu_pad_rh) return -1;
		}
		/* The border persists until the capture geometry changes. */
		if (!RGB_PREFILLED && (rw != g_npu_pad_rw || rh != g_npu_pad_rh)) {
			if (rknn_mem_sync(g_nctx, target,
			                  RKNN_MEMORY_SYNC_FROM_DEVICE) != RKNN_SUCC)
				return -1;
			memset(g_rgb, 114, (size_t)g_npu_w * g_npu_h * 3);
			if (rknn_mem_sync(g_nctx, target,
			                  RKNN_MEMORY_SYNC_TO_DEVICE) != RKNN_SUCC)
				return -1;
			g_npu_pad_rw = rw;
			g_npu_pad_rh = rh;
		}
		g_rga_dst = wrapbuffer_fd_t(target->fd, g_npu_w, g_npu_h,
		                           g_npu_w, g_npu_h, RK_FORMAT_RGB_888);
		dst_rect.x = (g_npu_w - rw) / 2;
		dst_rect.y = (g_npu_h - rh) / 2;
		dst_rect.width = rw;
		dst_rect.height = rh;
		st = improcess(g_rga_src, g_rga_dst, pat, src_rect, dst_rect,
		               pat_rect, IM_SYNC);
	} else
#endif
		st = imresize_t(g_rga_src, g_rga_dst, 0, 0, 0, 1);
	if (st != IM_STATUS_SUCCESS) {
		fprintf(stderr, "RGA 失败: %s\n", imStrError(st));
		return -1;
	}
#ifdef HAVE_RKNN
	if (g_npu_input_dmabuf && !RGB_PREFILLED) {
		/* The following diagnostics read the RGA-written buffer on the CPU. */
		if (rknn_mem_sync(g_nctx, target,
		                  RKNN_MEMORY_SYNC_FROM_DEVICE) != RKNN_SUCC)
			return -1;
	} else if (!g_npu_input_dmabuf) {
		pad_rgb(g_rgb, g_npu_w, g_npu_h, rw, rh);
	}
#endif
	if (!RGB_PREFILLED) {	/* 采样均值: 与 camd 同口径(Y 平面每 16 像素取 1) */
#undef RGB_PREFILLED
		unsigned long sum = 0, n = 0;
#ifdef HAVE_RKNN
		unsigned char *y = g_rgb;
#else
		unsigned char *y = g_rga_buf;
#endif

		for (int i = 0; i <
#ifdef HAVE_RKNN
		     g_npu_w * g_npu_h * 3
#else
		     g_rga_w * g_rga_h
#endif
		     ; i += 16) {
			sum += y[i];
			n++;
		}
		g_rga_sum += sum;
		g_rga_n += n;
	}
	return 0;
}
#endif
#endif
#define OBJ_THRESH 0.35f
#define NMS_THRESH 0.45f
#define MAX_BOX 512
static float g_obj_thresh = OBJ_THRESH;
#define MAX_OUT 16
#ifndef ENTRANCE_NEXT
static int g_no_obj_mul = 1; /* YOLOv8 score_sum is not a second objectness probability. */
#endif
static float g_det_score = 0.45f;   /* 触发所需分数 */
static int g_det_frames = 3;        /* 连续命中帧数 */
static unsigned g_det_every = 1;     /* sample one in N captured frames */
static int g_streak;
static int g_det_announced;	    /* 本轮连击是否已打过"检测触发" */
/* S1(事件治理,docs/37): 事件延长判定用 last_detect_ms,不用 streak ——
 * 检测偶尔漏一帧会清 streak,但"目标是否持续在场"应以最近一次命中时间
 * 加 post 窗口来判;streak 只保留触发门限语义。 */
static double g_last_detect_ms; /* 最近一次检测命中(ms,同 ring ts 基准) */
/* docs/37 §5 要求 JSON 自描述: 事件期间被合并的触发数、事件开始前冷却期
 * 被跳过的触发数。计数必须放在检测侧"每次连击 episode"上 —— 放在主循环
 * 触发门会每帧都命中, 按帧放大(命中帧率 12 fps 就是 12 倍)。 */
static unsigned g_ev_coalesced;		/* 本事件期间被合并的触发数 */
static unsigned g_ev_cdskip_pend;	/* 冷却期内累计(等下一个事件认领) */
static unsigned g_ev_cdskip;		/* 本事件开始前冷却期跳过数 */
static int ev_active(void);
#ifndef ENTRANCE_NEXT
static int ev_cooldown_active(void);
#endif
/* 观测(docs/37 §8.1): "连击开始/检测触发"只在状态变化时打印, 连续命中
 * 35 秒也只有 2 行 —— 据此无法区分"没有命中"与"一直命中但不打印", T3 的
 * 判读卡在这里。补两类客观计数: 5 秒一行的命中率统计 + 连击结束一行。
 * 纯观测, 不改变任何判定逻辑(命中仍按单帧 score 门限刷新 last_detect_ms)。 */
static unsigned g_det_frm_win, g_det_hit_win;	/* 本统计窗内帧数 / 命中帧数 */
static double g_det_peak_win;			/* 本统计窗内最高分 */
static double g_det_mean_sum;			/* 本统计窗内 NPU 输入均值之和 */
static unsigned g_det_mean_n;			/* 本统计窗内均值采样帧数 */
static double g_det_next_ms = 5000.0;		/* 下次统计打印(相对 t0_ms) */
static double g_det_end_ms;			/* 上次"连击结束"打印时刻 */
#ifndef ENTRANCE_NEXT
struct dbox {
	float x1, y1, x2, y2, score;
	int cls;
};
static int cmp_box(const void *a, const void *b)
{
	const struct dbox *x = a, *y = b;

	return (x->score < y->score) - (x->score > y->score);
}
static float box_iou(const struct dbox *a, const struct dbox *b)
{
	float xx1 = a->x1 > b->x1 ? a->x1 : b->x1;
	float yy1 = a->y1 > b->y1 ? a->y1 : b->y1;
	float xx2 = a->x2 < b->x2 ? a->x2 : b->x2;
	float yy2 = a->y2 < b->y2 ? a->y2 : b->y2;
	float w = xx2 - xx1 > 0 ? xx2 - xx1 : 0;
	float h = yy2 - yy1 > 0 ? yy2 - yy1 : 0;
	float inter = w * h;
	float ua = (a->x2 - a->x1) * (a->y2 - a->y1) +
		   (b->x2 - b->x1) * (b->y2 - b->y1) - inter;

	return ua > 0 ? inter / ua : 0;
}
static int decode_yolov8(rknn_tensor_attr *oa, int8_t **od, struct dbox *res,
			 int maxn, float *p_maxscore)
{
	static const int strides[3] = { 8, 16, 32 };
	int n = 0, s, y, x, k, side, c;

	*p_maxscore = 0;

	for (s = 0; s < 3; s++) {
		rknn_tensor_attr *areg = &oa[s * 3 + 0];
		rknn_tensor_attr *acls = &oa[s * 3 + 1];
		rknn_tensor_attr *ascr = &oa[s * 3 + 2];
		int gh = areg->dims[2], gw = areg->dims[3];
		int stride, idx;
		int8_t *reg, *cls, *scr;

		if (gh <= 0 || gw <= 0)
			continue;
		if ((int)acls->dims[2] != gh || (int)ascr->dims[2] != gh)
			continue;
		stride = strides[s];
		reg = od[s * 3 + 0];
		cls = od[s * 3 + 1];
		scr = od[s * 3 + 2];
		/* The contiguous mode validates this fixed model's grids at startup. */
		int8_t maxima[80 * 80];
		uint8_t winners[80 * 80];
		if (g_side_contiguous) {
			int cells = gh * gw;
			memcpy(maxima, cls, (size_t)cells);
			memset(winners, 0, (size_t)cells);
			for (c = 1; c < 80; ++c) {
				const int8_t *plane = cls + (size_t)c * cells;
				for (int pos = 0; pos < cells; ++pos) {
					if (plane[pos] > maxima[pos]) {
						maxima[pos] = plane[pos];
						winners[pos] = (uint8_t)c;
					}
				}
			}
		}
		for (y = 0; y < gh; y++) {
			for (x = 0; x < gw; x++) {
				float score, bestv = 0, conf, d[4] = { 0, 0, 0, 0 };
				int best = -1;

				idx = y * gw + x;
				score = (scr[idx] - ascr->zp) * ascr->scale;
				if (g_side_contiguous) {
					float v = (maxima[idx] - acls->zp) * acls->scale;
					if (v > 0) { bestv = v; best = winners[idx]; }
				} else for (c = 0; c < 80; c++) {
					float v = (cls[(size_t)c * gh * gw + idx] - acls->zp) *
						  acls->scale;

					if (v > bestv) {
						bestv = v;
						best = c;
					}
				}
				/* 官方 rknn_model_zoo 的 yolov8 demo 直接拿 class 概率当 score;
				 * 之前一律 obj*cls,会把弱纹理目标系统性压到阈值以下。*/
				conf = g_no_obj_mul ? bestv : score * bestv;
				if (conf > *p_maxscore)
					*p_maxscore = conf;
				if (best < 0 || conf < g_obj_thresh)
					continue;
				for (side = 0; side < 4; side++) {
					float p[16], mx = -1e9f, sum = 0, acc = 0;

					for (k = 0; k < 16; k++) {
						float v = (reg[((size_t)side * 16 + k) * gh * gw + idx] -
							   areg->zp) * areg->scale;

						p[k] = v;
						if (v > mx)
							mx = v;
					}
					for (k = 0; k < 16; k++) {
						p[k] = expf(p[k] - mx);
						sum += p[k];
					}
					for (k = 0; k < 16; k++)
						acc += (p[k] / sum) * k;
					d[side] = acc;
				}
				if (n < maxn) {
					float cx = (x + 0.5f) * stride, cy = (y + 0.5f) * stride;

					res[n].x1 = cx - d[0] * stride;
					res[n].y1 = cy - d[1] * stride;
					res[n].x2 = cx + d[2] * stride;
					res[n].y2 = cy + d[3] * stride;
					res[n].score = conf;
					res[n].cls = best;
					n++;
				}
			}
		}
	}
	/* 贪心 NMS */
	if (n > 1) {
		int keep = 0, i, j;

		qsort(res, (size_t)n, sizeof(res[0]), cmp_box);
		for (i = 0; i < n; i++) {
			int drop = 0;

			for (j = 0; j < keep; j++) {
				if (res[i].cls == res[j].cls && box_iou(&res[i], &res[j]) > NMS_THRESH) {
					drop = 1;
					break;
				}
			}
			if (!drop)
				res[keep++] = res[i];
		}
		n = keep;
	}
	return n;
}
#endif
/* ---------------- ② RKNN 推理(只统计 det 数与最大分, 不画框) ---------------- */
static const char *g_model = "/root/npu/examples/yolov8/model/yolov8n_rk3568_i8.rknn";
static unsigned g_det_total, g_det_max;
static float g_score_max;

#ifdef HAVE_RKNN
#ifdef ENTRANCE_NEXT
static int open_detector(void)
{
	const struct detector_config cfg = {g_model,g_det_score,g_obj_thresh,
		g_npu_input_dmabuf,g_side_contiguous,g_pipeline_selfcheck};
	return detector_open(&media_io->detection,&cfg);
}
#else
static rknn_tensor_attr g_in_attr, g_out_attr[MAX_OUT];
static unsigned g_nout;

static int npu_init(void)
{
	int ret, sz;
	FILE *f;
	void *model;
	struct stat st;

	if (stat(g_model, &st) < 0) { fprintf(stderr, "模型不存在: %s\n", g_model); return -1; }
	f = fopen(g_model, "rb"); if (!f) return -1;
	model = malloc((size_t)st.st_size);
	if (!model || fread(model, 1, (size_t)st.st_size, f) != (size_t)st.st_size) { free(model); fclose(f); return -1; }
	fclose(f);

	ret = rknn_init(&g_nctx, model, (uint32_t)st.st_size, 0, NULL);
	free(model);
	if (ret != RKNN_SUCC) { fprintf(stderr, "rknn_init %d\n", ret); return -1; }

	ret = rknn_query(g_nctx, RKNN_QUERY_NATIVE_INPUT_ATTR, &g_in_attr, sizeof(g_in_attr));
	if (ret != RKNN_SUCC) { fprintf(stderr, "query native input %d\n", ret); return -1; }
	if (g_npu_input_dmabuf && (g_in_attr.n_dims != 4 ||
	    g_in_attr.dims[0] != 1 || g_in_attr.dims[1] != 640 ||
	    g_in_attr.dims[2] != 640 || g_in_attr.dims[3] != 3)) {
		fprintf(stderr, "不支持的 NPU 共享输入维度\n");
		return -1;
	}
	/* NATIVE 输入是 NHWC [1,640,640,3] */
	g_npu_h = (int)g_in_attr.dims[1];
	g_npu_w = (int)g_in_attr.dims[2];

	sz = g_npu_w * g_npu_h * 3;
	if (g_npu_input_dmabuf) {
		rknn_tensor_attr input = g_in_attr;

		/* The board-validated path is a tightly packed UINT8 RGB image.
		 * Runtime conversion remains enabled for the INT8 model input. */
		if (g_in_attr.n_dims != 4 || g_in_attr.dims[0] != 1 ||
		    g_in_attr.dims[3] != 3 || g_in_attr.fmt != RKNN_TENSOR_NHWC ||
		    g_in_attr.type != RKNN_TENSOR_INT8 || g_in_attr.zp != -128 ||
		    g_in_attr.qnt_type != RKNN_TENSOR_QNT_AFFINE_ASYMMETRIC ||
		    fabsf(g_in_attr.scale - 1.0f / 255.0f) > 0.000001f ||
		    g_npu_w != 640 || g_npu_h != 640 ||
		    g_in_attr.size_with_stride != (unsigned)sz ||
		    (g_in_attr.w_stride && g_in_attr.w_stride != (unsigned)g_npu_w) ||
		    (g_in_attr.h_stride && g_in_attr.h_stride != (unsigned)g_npu_h)) {
			fprintf(stderr, "不支持的 NPU 共享输入契约\n");
			return -1;
		}
		g_npu_rgb_mem = rknn_create_mem(g_nctx, (uint32_t)sz);
		if (!g_npu_rgb_mem || !g_npu_rgb_mem->virt_addr ||
		    g_npu_rgb_mem->fd < 0 || g_npu_rgb_mem->size < (unsigned)sz) {
			fprintf(stderr, "NPU 共享输入分配失败\n");
			return -1;
		}
		input.type = RKNN_TENSOR_UINT8;
		input.fmt = RKNN_TENSOR_NHWC;
		input.pass_through = 0;
		if (rknn_set_io_mem(g_nctx, g_npu_rgb_mem, &input) != RKNN_SUCC) {
			fprintf(stderr, "NPU 共享输入绑定失败\n");
			return -1;
		}
		g_rgb = g_npu_rgb_mem->virt_addr;
		printf(">>> NPU 输入: dmabuf UINT8 RGB, runtime 转换已启用\n");
	} else {
		g_rgb = malloc((size_t)sz);
		if (!g_rgb) return -1;
	}

	{	rknn_input_output_num io;
		unsigned k;

		memset(&io, 0, sizeof(io));
		ret = rknn_query(g_nctx, RKNN_QUERY_IN_OUT_NUM, &io, sizeof(io));
		if (ret != RKNN_SUCC) { fprintf(stderr, "query out num %d\n", ret); return -1; }
		if (io.n_input != 1 || io.n_output != 9) {
			fprintf(stderr, "expected pinned YOLOv8 model with 1 input / 9 outputs\n");
			return -1;
		}
		g_nout = io.n_output > MAX_OUT ? MAX_OUT : io.n_output;
		for (k = 0; k < g_nout; k++) {
			memset(&g_out_attr[k], 0, sizeof(g_out_attr[k]));
			g_out_attr[k].index = k;   /* 必须显式设 index, 否则每次拿到的都是 0 号张量 */
			ret = rknn_query(g_nctx, RKNN_QUERY_OUTPUT_ATTR, &g_out_attr[k],
					 sizeof(g_out_attr[k]));
			if (ret != RKNN_SUCC) { fprintf(stderr, "query out attr %u\n", k); return -1; }
		}
	}
	if (g_side_contiguous) {
		for (unsigned k = 0; k < g_nout; ++k) {
			const rknn_tensor_attr *a = &g_out_attr[k];
			unsigned grid = 80u >> (k / 3);
			unsigned channels = k % 3 == 0 ? 64 : k % 3 == 1 ? 80 : 1;
			if (a->n_dims != 4 || a->fmt != RKNN_TENSOR_NCHW ||
			    a->type != RKNN_TENSOR_INT8 || a->qnt_type != RKNN_TENSOR_QNT_AFFINE_ASYMMETRIC ||
			    !isfinite(a->scale) || a->scale <= 0 || a->dims[0] != 1 ||
			    a->dims[1] != channels || a->dims[2] != grid || a->dims[3] != grid ||
			    a->size != channels * grid * grid) {
				fprintf(stderr, "unsupported selfpath output layout at %u\n", k);
				return -1;
			}
		}
	}
	if (g_det_score < g_obj_thresh)
		g_obj_thresh = g_det_score;
	printf(">>> NPU 就绪 %dx%d nout=%u\n", g_npu_w, g_npu_h, g_nout);
	return 0;
}

static void prepare_npu_outputs(rknn_output *outputs, unsigned count)
{
	unsigned i;
	memset(outputs, 0, sizeof(*outputs) * count);
	for (i = 0; i < count; i++)
		outputs[i].index = i;
}

static int npu_infer(const unsigned char *rgb, rknn_tensor_mem *memory, int bind, struct ep_detection *d)
{
	rknn_input in;
	rknn_output outs[MAX_OUT];
	struct dbox boxes[MAX_BOX];
	int ret, nd;
	float maxscore = 0.0f;
	size_t i, sz = (size_t)g_npu_w * g_npu_h * 3;

	memset(d, 0, sizeof(*d));
	if (memory && bind) {
		rknn_tensor_attr input = g_in_attr;
		input.type = RKNN_TENSOR_UINT8; input.fmt = RKNN_TENSOR_NHWC; input.pass_through = 0;
		if (rknn_set_io_mem(g_nctx, memory, &input) != RKNN_SUCC ||
		    rknn_mem_sync(g_nctx, memory, RKNN_MEMORY_SYNC_FROM_DEVICE) != RKNN_SUCC) return -1;
	}
	memset(&in, 0, sizeof(in));
	in.index = 0;
	in.buf = (void *)rgb;
	in.size = (uint32_t)sz;
	in.type = RKNN_TENSOR_UINT8;
	in.fmt = RKNN_TENSOR_NHWC;
	in.pass_through = 0; /* Runtime applies the model's own input conversion. */
	{	/* 诊断 + 观测: RGB 模型输入字节的采样均值。
		 * 前 3 帧打明细(定位"有没有数据"); 均值同时进 5 s 统计窗口 ——
		 * 这是"检测输入是不是当帧"的唯一可观测判据: 遮住 J10 后均值
		 * 必须骤降; 若不降, 说明 RGA/NPU 读到的是陈旧缓冲, 属代码缺陷
		 * (docs/37 §8.2 S0)。旧实现的 mean 只在前 3 帧打印, 拿它比较
		 * "遮住前后"是无效证据。 */
		static int dbg;
		long s = 0;
		double in_mean;

		for (i = 0; i < sz; i += 64)
			s += rgb[i];
		in_mean = sz >= 64 ? (double)s / (double)(sz / 64) : 0.0;
		d->mean = in_mean;
		if (g_pipeline_selfcheck) d->input_hash = ep_hash(UINT64_C(1469598103934665603), rgb, sz);
		if (dbg++ < 3)
			fprintf(stderr,
				"[npu] in: sz=%u mean=%.1f rgb0=%u/%u/%u type=UINT8 pass_through=0\n",
				(uint32_t)sz, in_mean,
				rgb[0], rgb[1], rgb[2]);
	}

	if (memory)
		ret = rknn_mem_sync(g_nctx, memory, RKNN_MEMORY_SYNC_TO_DEVICE);
	else
		ret = rknn_inputs_set(g_nctx, 1, &in);
	if (ret != RKNN_SUCC) {
		fprintf(stderr, "[npu] %s ret=%d\n",
		        g_npu_input_dmabuf ? "input mem_sync" : "inputs_set", ret);
		return -1;
	}
	ret = rknn_run(g_nctx, NULL);
	if (ret != RKNN_SUCC) {
		fprintf(stderr, "[npu] run ret=%d\n", ret);
		return -1;
	}

	prepare_npu_outputs(outs, g_nout);
	ret = rknn_outputs_get(g_nctx, g_nout, outs, NULL);
	if (ret != RKNN_SUCC) {
		fprintf(stderr, "[npu] outputs_get ret=%d nout=%u\n", ret, g_nout);
		return -1;
	}
	for (i = 0; i < g_nout; i++) {
		if (!outs[i].buf || outs[i].size < g_out_attr[i].size) {
			fprintf(stderr, "[npu] output %zu too small: got=%u required=%u\n",
				i, outs[i].size, g_out_attr[i].size);
			rknn_outputs_release(g_nctx, g_nout, outs);
			return -1;
		}
	}
	{	static int dbg2;
		if (dbg2++ < 2 && outs[0].buf)
			fprintf(stderr, "[npu] out0 size=%d b0..b7=%d %d %d %d %d %d %d %d\n",
				(int)outs[0].size,
				((int8_t *)outs[0].buf)[0], ((int8_t *)outs[0].buf)[1],
				((int8_t *)outs[0].buf)[2], ((int8_t *)outs[0].buf)[3],
				((int8_t *)outs[0].buf)[4], ((int8_t *)outs[0].buf)[5],
				((int8_t *)outs[0].buf)[6], ((int8_t *)outs[0].buf)[7]);
	}

	{	int8_t *od[MAX_OUT];
		for (i = 0; i < g_nout; i++)
			od[i] = (int8_t *)outs[i].buf;
		nd = decode_yolov8(g_out_attr, od, boxes, MAX_BOX, &maxscore);
	}
	if (g_pipeline_selfcheck) {
		d->output_hash = UINT64_C(1469598103934665603);
		for (i = 0; i < g_nout; i++) d->output_hash = ep_hash(d->output_hash, outs[i].buf, g_out_attr[i].size);
	}
	if (rknn_outputs_release(g_nctx, g_nout, outs) != RKNN_SUCC) return -1;
	d->nd = nd; d->maxscore = maxscore;
	for (i = 0; i < (size_t)nd; i++)
		if (boxes[i].cls == 0 && boxes[i].score >= g_det_score) {
			d->hit = 1; d->score = boxes[i].score; break;
		}
	return 0;
}
#endif
static void npu_apply(const struct ep_detection *d)
{
	int nd = d->nd;
	float maxscore = d->maxscore;
	g_det_mean_sum += d->mean; g_det_mean_n++;

	{	/* 触发判定: 目标类 + 分数门限, 且必须连续 N 帧。
		 * P5: 只在状态变化时打印, 不再每帧一行 ——
		 *   ① 连击开始(streak 0->1)一行: 本次连击的首帧分数;
		 *   ② 本次连击首次达标(streak 达到 g_det_frames)一行:
		 *      "检测触发", 报达标帧的 streak 与分数。
		 * 预热期主循环会把 g_trigger 复位(见 main 里"预热未满"),
		 * 因此不能用 "!g_trigger" 判断是否打印 —— 那样预热期每帧都会
		 * 重开一次门限, A1 曾连刷 28 行(streak=3..30)。这里用
		 * g_det_announced 记住"本轮连击已报过", 预热复位 g_trigger
		 * 不会影响它; 置位仍用 s >= g_det_frames, 预热结束后哪怕
		 * streak 已经很大也能立刻触发。连击中断(streak 归零)或事件
		 * 完成时清 g_det_announced, 下一轮连击照常各打一行。 */
		int hit = d->hit, s;

		if (hit) {
#ifdef ENTRANCE_NEXT
			s = g_streak = event_streak(g_streak, 1);
#else
			s = ++g_streak;
#endif
			/* S1: 命中即刷新"目标在场"时刻(事件延长判定唯一依据);
			 * 与主循环 ts 同用 CLOCK_MONOTONIC, 基准一致 */
			g_last_detect_ms = now_ms(CLOCK_MONOTONIC);
			if (s == 1 && g_det_frames > 1)
				printf(">>> 检测连击开始 streak=1 score=%.3f "
				       "(阈值 %.2f, 需连续 %d 帧)\n",
				       (double)d->score, (double)g_det_score,
				       g_det_frames);
			if (s >= g_det_frames) {
				if (!g_det_announced) {
					g_det_announced = 1;
					printf(">>> 检测触发 streak=%d score=%.3f\n",
					       s, (double)d->score);
					/* 本 episode 落在哪: 冷却期 -> 记跳过;
					 * 事件进行中 -> 记合并(docs/37 §5) */
#ifdef ENTRANCE_NEXT
					g_new_episode = 1;
#else
					if (ev_cooldown_active())
						g_ev_cdskip_pend++;
					else if (ev_active())
						g_ev_coalesced++;
#endif
				}
				g_trigger = 1;
			}
		} else {
			/* 观测: 连击结束必须可见 —— T3 的正确判读是"整段
			 * 没有出现任何一行连击结束"(说明 streak 一次没断),
			 * 而不是"没有命中日志"。噪声场景可能逐帧翻转, 节流 1 行/秒。 */
			if (g_streak > 0 &&
			    now_ms(CLOCK_MONOTONIC) - g_det_end_ms > 1000.0) {
				double tnow = now_ms(CLOCK_MONOTONIC);

				g_det_end_ms = tnow;
				printf(">>> 检测连击结束 streak=%d (最近命中 %.1fs 前)\n",
				       g_streak, g_last_detect_ms > 0 ?
				       (tnow - g_last_detect_ms) / 1000.0 : -1.0);
				fflush(stdout);
			}
#ifdef ENTRANCE_NEXT
			g_streak = event_streak(g_streak, 0);
			g_trigger = g_new_episode = 0;
#else
			g_streak = 0;
#endif
			g_det_announced = 0;
		}
		/* 观测: 5 秒一行命中率 —— 唯一能证明/否证"无目标仍在命中"
		 * 的数据(命中 = 有 class0 框且 score >= g_det_score)。 */
		g_det_frm_win++;
		if (hit)
			g_det_hit_win++;
		if (maxscore > g_det_peak_win)
			g_det_peak_win = maxscore;
		{
			double t = now_ms(CLOCK_MONOTONIC);

			if (t - t0_ms >= g_det_next_ms) {
				printf(">>> 检测统计 %.0fs: 命中 %u/%u 帧 (%.0f%%), "
				       "峰值 %.3f, 输入均值 %.1f, streak=%d, "
				       "最近命中 %.1fs 前\n",
				       (t - t0_ms) / 1000.0, g_det_hit_win,
				       g_det_frm_win, g_det_frm_win ?
				       100.0 * g_det_hit_win / g_det_frm_win : 0.0,
				       g_det_peak_win, g_det_mean_n ?
				       g_det_mean_sum / g_det_mean_n : 0.0, g_streak,
				       g_last_detect_ms > 0 ?
				       (t - g_last_detect_ms) / 1000.0 : -1.0);
				fflush(stdout);
				g_det_next_ms += 5000.0;
				g_det_hit_win = 0;
				g_det_frm_win = 0;
				g_det_peak_win = 0;
				g_det_mean_sum = 0;
				g_det_mean_n = 0;
			}
		}
	}

	g_det_total += (unsigned)nd;
	if ((unsigned)nd > g_det_max) g_det_max = (unsigned)nd;
	if (maxscore > g_score_max) g_score_max = maxscore;
	return;
}
#ifndef ENTRANCE_NEXT
static int npu_run(const unsigned char *rgb)
{
	struct ep_detection d;
	if (npu_infer(rgb, g_npu_input_dmabuf ? g_npu_rgb_mem : NULL, 0, &d)) return -1;
	npu_apply(&d);
	return 0;
}
#endif
#endif

#ifndef ENTRANCE_NEXT
static void rga_to_rgb(void)
{
	g_rga_dst = wrapbuffer_virtualaddr_t(g_rgb, g_npu_w, g_npu_h,
					     g_npu_w, g_npu_h, RK_FORMAT_RGB_888);
}
#endif

#if defined(HAVE_RKNN) && defined(HAVE_RGA)
#include "evrec_detect_pipeline.h"
#ifdef ENTRANCE_NEXT
#include "../src/detect/worker.h"
static struct side_session side = {.fd=-1};
static struct side_config side_cfg;

static void side_apply(const struct ep_detection *d, const struct main_sample *src, uint64_t now)
{
	npu_apply(d);
	if (d->hit && g_trigger && g_streak >= g_det_frames && !g_confirmed.accepted)
		g_confirmed = (struct confirmation){src->epoch, side.generation, src->seq,
			src->driver_seq, src->stamp_ns, now, g_new_episode};
	g_trigger = g_new_episode = 0;
}

static void side_tick(void) { selfpath_tick(&side, &side_cfg); }
static int side_stop(void) { return selfpath_stop(&side, &side_cfg); }

/* Serial debug and the compatibility two-slot pipeline share the same
 * typed detector. The entrance profile runs inference only in its worker. */
static int process_detection(const struct v4l2_buffer *b, int input_fd, uint32_t seq,
                             uint64_t dq_ns, double media_ms, double *stage,
                             double *scale_ms, double *infer_ms)
{
	int slot = 0;
	if (g_detect_pipeline) {
		++g_dp_eligible;
		slot = ep_reserve(&g_dp);
		if (slot < 0) return -1;
	}
	if (detector_scale(media_io->detection,cap.map[b->index],cap.w,cap.h,cap.stride,input_fd,slot))
		return -1;
	*scale_ms = now_ms(CLOCK_MONOTONIC) - *stage;
	*stage += *scale_ms;
	if (g_detect_pipeline) {
		struct ep_job job = {g_capture_epoch,seq,b->sequence,dq_ns,media_ms};
		return ep_submit(&g_dp,slot,&job);
	}
	struct ep_detection result;
	if (detector_run(media_io->detection,slot,0,&result)) return -1;
	npu_apply(&result);
	*infer_ms = now_ms(CLOCK_MONOTONIC) - *stage;
	*stage += *infer_ms;
	return 0;
}

static int worker_init(const struct side_config *cfg)
{
	g_model = cfg->model;
	g_det_score = cfg->score;
	g_obj_thresh = cfg->object_threshold;
	g_side_contiguous = cfg->contiguous;
	g_npu_input_dmabuf = 1;
	if (open_detector()) return -1;
	return detector_prefill(media_io->detection,1);
}

/* Stable entry points for the deployed rkcammon timing probes. */
static __attribute__((noinline,noclone)) int rga_scale_to(const void *data, unsigned w, unsigned h, unsigned stride, int fd)
{
	return detector_scale(media_io->detection,data,w,h,stride,fd,0);
}
static __attribute__((noinline,noclone)) int npu_infer(struct ep_detection *out)
{
	return detector_run(media_io->detection,0,1,out);
}
#else
#include "evrec_selfpath.h"
#endif
#endif

/* ---------------- 环形缓冲 ---------------- */
/* A standalone event starts only where SPS and PPS precede an IDR in the
 * same packet. Other packetization is rejected until explicitly supported. */
static int h264_packet_flags(const unsigned char *p, int len)
{
	int i, flags = 0;

	for (i = 0; i + 3 < len; i++) {
		if (p[i] != 0 || p[i + 1] != 0)
			continue;
		if (p[i + 2] == 1) {
			int t = p[i + 3] & 0x1f;

			if (t == 7)
				flags |= 2;
			else if (t == 8)
				flags |= 4;
			else if (t == 5) {
				flags |= 1;
				if ((flags & 6) == 6)
					flags |= 8;
			}
			i += 2;
		}
	}
	return flags;
}

#ifdef ENTRANCE_NEXT
static struct segment_writer g_writer;
static int g_segment_failed, g_wait_for_key;
#else
/* Event payload/packet metadata writes run on one bounded writer thread.
 * Queue overflow and write errors fail the event; .part is retained.
 * Event open and final publication remain synchronous at segment boundaries. */
static FILE *g_ev_fp;			/* 当前事件 .part 文件 */
static FILE *g_ev_packets;		/* 包时间记录，与视频一起关闭 */
static char g_ev_path[512];		/* 最终名(不含 .part) */
static unsigned long g_ev_bytes;	/* 当前事件已写字节 */
static unsigned long g_ev_last_pkts;	/* 已写入的包游标(=g_pushed 快照) */
#endif
/* S3: 分段语义 —— event_id 跨段不变; segment_index 每切一段 +1;
 * max-duration 切段不进 cooldown(docs/37 §3.2)。 */
static unsigned g_ev_event_seq;		/* 进程内事件序号: 命名与 event_id 同源 */
static unsigned g_ev_event_id;		/* 当前事件的 event_id(跨段不变) */
static unsigned g_ev_segment;		/* 当前事件内段号(0 基) */
static int g_max_event_sec;
/* S4: cooldown + 磁盘水位(docs/37 §3.2/§3.3) */
static int g_cooldown_sec;		/* --cooldown, 0=关(默认) */
#ifndef ENTRANCE_NEXT
static double g_cooldown_until_ms;	/* 冷却截止(单调 ms); 只在 target_left 后设置 */
#endif
#ifdef ENTRANCE_NEXT
static int g_disk_min_mb = VOL_LIMIT_MB;
#else
static int g_disk_min_mb = 1000;	/* --disk-min-mb; 300s 段实测 62MB,500 仅容 8 段 */
static int g_disk_hyst_mb = 1000;	/* 滞回带: 回升须越过 min+hyst 才恢复 */
static int g_disk_stopped;		/* 1=水位停录中 */
static double g_disk_next_check;	/* 事件中每 10s 查一次 */
static char g_disk_dir[512] = "/root";	/* 水位量测目录: -o 前缀所在目录 */
#endif

static int ev_active(void)
{
#ifdef ENTRANCE_NEXT
	return g_policy.phase == EVENT_RECORDING;
#else
	return g_ev_fp != NULL;
#endif
}

#ifndef ENTRANCE_NEXT
static int ev_cooldown_active(void)
{
	return g_cooldown_until_ms > 0 &&
	       now_ms(CLOCK_MONOTONIC) < g_cooldown_until_ms;
}
#endif
static double g_ev_first_ts, g_ev_last_ts;	/* 媒体跨度: 首包/末包 ts_ms */
#define EV_BUF_CAP (4u << 20) /* 4 MiB event write batch, not a per-packet fsync */
static int g_pre_seconds, g_post_seconds;
static char g_out_base[512];		/* 事件输出前缀(带运行时间戳, main 里赋值) */

#ifndef ENTRANCE_NEXT
static atomic_int g_ev_werr;		/* writer publishes errors to capture loop */
static unsigned char ev_buf[EV_BUF_CAP];	/* 用户态写缓冲(批量, 不逐包 fsync) */
static unsigned ev_bn;
#define EVW_QUEUE_MAX_BYTES (64u << 20)
#define EVW_QUEUE_MAX_PACKETS 4096u
static struct evw_queue g_ev_queue = EVW_QUEUE_INITIALIZER;

static void ev_flush(void)
{
	if (ev_bn == 0)
		return;
	if (g_ev_fp && fwrite(ev_buf, 1, ev_bn, g_ev_fp) != ev_bn)
		g_ev_werr = 1;
	g_ev_bytes += ev_bn;
	ev_bn = 0;
}

static int evw_consume(const struct evw_packet *p)
{
	if (!g_ev_packets || fprintf(g_ev_packets, "%u,%u,%.3f,%.3f,%d,%d\n",
				     p->seq, p->pkt, p->ts_ms, p->cap_ms,
				     (int)p->len, p->key) < 0) {
		g_ev_werr = 1;
		return -1;
	}
	if (p->len > EV_BUF_CAP - ev_bn)
		ev_flush();
	if (g_ev_werr)
		return -1;
	if (p->len <= EV_BUF_CAP - ev_bn) {
		memcpy(ev_buf + ev_bn, p->data, p->len);
		ev_bn += (unsigned)p->len;
	} else {
		if (g_ev_fp && fwrite(p->data, 1, p->len, g_ev_fp) != p->len)
			g_ev_werr = 1;
		g_ev_bytes += (unsigned long)p->len;
	}
	return g_ev_werr ? -1 : 0;
}

static int evw_finish_io(void)
{
	ev_flush();
	/* Only the writer closes these streams; the producer joins before reuse. */
	if (g_ev_fp && fclose(g_ev_fp) != 0)
		g_ev_werr = 1;
	g_ev_fp = NULL;
	if (g_ev_packets && fclose(g_ev_packets) != 0)
		g_ev_werr = 1;
	g_ev_packets = NULL;
	return g_ev_werr ? -1 : 0;
}

static int evw_enqueue(const unsigned char *d, int len, unsigned seq, unsigned pkt,
		       double ts_ms, double cap_ms, int key)
{
	if (len <= 0 || evw_queue_push(&g_ev_queue, d, (size_t)len, seq, pkt,
				       ts_ms, cap_ms, key) != 0) {
		fprintf(stderr, ">>> 事件写队列已满或写入失败\n");
		g_ev_werr = 1;
		return -1;
	}
	g_ev_last_ts = ts_ms;
	return 0;
}

static void evw_write(const unsigned char *d, int len, unsigned seq, unsigned pkt,
		      double ts_ms, double cap_ms, int start)
{
	if (g_pushed <= g_ev_last_pkts)
		return;
	g_ev_last_pkts = g_pushed;
	(void)evw_enqueue(d, len, seq, pkt, ts_ms, cap_ms, start);
}
#endif

/* S2: 事件开启 —— 开 .part, 从 ring 写 pre-roll(自 IDR 到 ring 尾),
 * 之后 ring_push 的新包按包级游标(g_ev_last_pkts)过滤。 */

static struct rec *ring_at(int i);	/* 前向声明 */

/* S3: ring 内最新的 IDR 下标。续段(pre_i<0)必须从这里起写:
 * 旧实现把 pre_i<0 当成"从 ring 头写", 每段都把整个环(最多
 * --ring-mb)的历史再写一遍 —— 板上实测段体积 2.1/4.0/6.1/8.1MB
 * 逐段递增就是这个原因, 且新段开头是任意历史帧而非 IDR。 */
static int ring_last_idr(void)
{
#ifdef ENTRANCE_NEXT
	const int ring_cnt = g_history.count;
#endif
	int i;

	for (i = ring_cnt - 1; i >= 0; i--)
		if (ring_at(i)->key)
			return i;
	/* 环内无 IDR(切段条件保证不会走到): 宁可只写尾包, 也不把整个环
	 * 倒进新段 —— 后者正是旧实现"每段体积递增"的来源。 */
	return -1;
}

/* S3(docs/37 §3.2): "事件是否仍在场" —— 切段续录与收尾共用同一判据:
 * 最近一次命中/触发落在 post 窗口内才允许续段, 否则事件到此结束。
 * 没有这条门, 切段链会在无目标时自我续命(旧 S3 板上实测: 镜头无人
 * 仍连录 5 段、只有 SIGTERM 能停 —— 无限录 = 磁盘写满)。
 * 手动触发模式没有检测命中刷新 g_last_detect_ms, 触发时刻已写入该值
 * (见主循环), 因此 max-event-sec 到点即收尾, 行为可预期。 */
#ifndef ENTRANCE_NEXT
static int event_alive(int post_sec)
{
	return g_last_detect_ms > 0 &&
	       now_ms(CLOCK_MONOTONIC) - g_last_detect_ms <= post_sec * 1000.0;
}
#endif

#ifdef ENTRANCE_NEXT
static int start_volume(const char *out)
{
	const char *slash = strrchr(out, '/');
	const char *expected = getenv("ENTRANCE_RUN_IDENTITY");
	char directory[512] = ".";
	if (slash) {
		size_t n = slash == out ? 1 : (size_t)(slash - out);
		if (n >= sizeof directory) return -1;
		memcpy(directory, out, n);
		directory[n] = 0;
	}
	if (volume_open_at(&g_volume, directory, g_disk_min_mb, -1, expected))
		return -1;
	time_t now = time(NULL);
	struct tm tmv;
	char stamp[16];
	if (!localtime_r(&now, &tmv) ||
	    strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &tmv) != 15) return -1;
	int n = snprintf(g_out_base, sizeof g_out_base, "%s_%s", out, stamp);
	if (n < 0 || n >= (int)sizeof g_out_base) return -1;
	fprintf(stderr, "recording volume=%s state=%d free_mb=%ld\n",
		g_volume.identity, g_volume.policy.state, g_volume.policy.free_mb);
	return 0;
}

static long disk_free_mb(void)
{
	return volume_space(&g_volume, ep_now() / 1000000, NULL);
}

static int disk_allow(void)
{
	int allowed;
	volume_space(&g_volume, ep_now() / 1000000, &allowed);
	return allowed;
}
#else
/* S4: 磁盘可用 MB —— 量"实际写入的那个文件系统"(-o 前缀所在目录)。
 * 写死 /root 会在 -o 指向其它挂载点时量错盘, 水位形同虚设。 */
static long disk_free_mb(void)
{
	struct statvfs v;

	if (statvfs(g_disk_dir, &v) != 0 &&
	    statvfs("/", &v) != 0)
		return -1;	/* 查不到就不拦录像 */
	return (long)((double)v.f_bavail * v.f_frsize / (1024 * 1024));
}

/* S4: 水位决策 —— 返回 1=允许开新事件/继续录, 0=停录(双阈值+滞回)。
 * 每次调用最多 10s 查一次 statvfs, 其余用缓存值。 */
static int disk_allow(void)
{
	static long cached = -1;
	double now = now_ms(CLOCK_MONOTONIC);

	if (now >= g_disk_next_check) {
		cached = disk_free_mb();
		g_disk_next_check = now + 10000.0;
	}
	if (cached < 0)
		return 1;		/* 查询失败不拦录像 */
	if (g_disk_stopped) {
		if (cached >= g_disk_min_mb + g_disk_hyst_mb) {
			g_disk_stopped = 0;
			printf(">>> 磁盘回升(%ldMB >= %dMB @%s), 恢复录像\n",
			       cached, g_disk_min_mb + g_disk_hyst_mb, g_disk_dir);
		}
	} else if (cached < g_disk_min_mb) {
		g_disk_stopped = 1;
		printf(">>> 磁盘低水位(%ldMB < %dMB @%s), 停止开启新事件\n",
		       cached, g_disk_min_mb, g_disk_dir);
	}
	return !g_disk_stopped;
}
#endif

/* 公共: 按 (事件序号, 段号) 开 .part + 写 pre-roll + 置包游标。
 * event_id / segment 由调用方决定, 本函数不改写它们 —— 旧实现每次
 * open 都把 g_ev_segment 归零、重新生成 event_id, 续段因此变成"新事件"。
 * 命名: 段 0 = PREFIX-NN, 续段 = PREFIX-NN-sN; NN 只随事件递增。 */
#ifndef ENTRANCE_NEXT
static int evw_open_at(int pre_i, unsigned serial, unsigned segment,
		       unsigned event_id)
{
	char path[560];
	char expanded[sizeof(g_out_base) + 32];
	int i, from = pre_i >= 0 ? pre_i : ring_last_idr();

	if (from < 0 || from >= ring_cnt || !ring_at(from)->key) {
		fprintf(stderr, "[evw] open refused: no decodable start packet\n");
		return -1;
	}

	/* 评审防御: 事件已在写时禁止重开 —— 重开等于 fopen("wb") 截断
	 * 当前事件 + 泄漏旧 fd(板上实测 168 次/25s 的根因)。 */
	if (g_ev_fp != NULL) {
		fprintf(stderr, "[evw] open refused: event already active\n");
		return -1;
	}

	if (segment == 0)
		snprintf(expanded, sizeof(expanded), "%s-%02u", g_out_base, serial);
	else
		snprintf(expanded, sizeof(expanded), "%s-%02u-s%u", g_out_base,
			 serial, segment);
	snprintf(g_ev_path, sizeof(g_ev_path), "%.*s", (int)sizeof(g_ev_path) - 1,
		 expanded);
	snprintf(path, sizeof(path), "%s.part", g_ev_path);
	g_ev_fp = fopen(path, "wb");
	if (!g_ev_fp) {
		fprintf(stderr, ">>> evw_open %s 失败: %s\n",
			path, strerror(errno));
		return -1;
	}
	g_ev_bytes = 0;
	g_ev_werr = 0;
	snprintf(path, sizeof(path), "%s.packets.part", g_ev_path);
	g_ev_packets = fopen(path, "w");
	if (!g_ev_packets ||
	    fprintf(g_ev_packets, "frame_seq,packet_index,media_ms,capture_ms,bytes,decodable_start\n") < 0) {
		fprintf(stderr, ">>> 包时间记录打开失败: %s\n", strerror(errno));
		g_ev_werr = 1;
		return -1;
	}
	g_ev_first_ts = g_ev_last_ts = 0;
	g_ev_event_id = event_id;
	g_ev_segment = segment;
	if (evw_queue_start(&g_ev_queue, EVW_QUEUE_MAX_BYTES, EVW_QUEUE_MAX_PACKETS,
			    evw_consume, evw_finish_io) != 0) {
		fprintf(stderr, ">>> 事件写线程启动失败\n");
		g_ev_werr = 1;
		return -1;
	}
	/* pre-roll: from(最近 IDR) 到 ring 尾; 这些包之后由 evw_write 过滤。
	 * 续段时 from 就是切段那个 IDR, 与上一段末尾的同一包重叠 1 个,
	 * 这是刻意的: 两段都从 IDR 起, 各自独立可解码。 */
	for (i = from; g_ev_fp && i < ring_cnt; i++) {
		struct rec *r = ring_at(i);
		if (evw_enqueue(r->data, r->len, r->seq, r->pkt,
				r->ts_ms, r->cap_ms, r->key) != 0)
			break;
		if (i == from)
			g_ev_first_ts = r->ts_ms;
	}
	/* 包级游标: pre-roll 写完后全局已推包数为界, 之后的新包才 append */
	g_ev_last_pkts = g_pushed;
	return g_ev_werr ? -1 : 0;
}

/* 新事件: 序号 +1, event_id = 序号, 段号从 0 起。
 * 序号只在 open 成功后才提交, 失败不吞号(便于对账文件名连续)。 */
static int evw_open_new(int pre_i)
{
	unsigned serial = g_ev_event_seq + 1;
	int rc = evw_open_at(pre_i, serial, 0, serial);

	if (rc == 0) {
		g_ev_event_seq = serial;
		g_ev_coalesced = 0;		/* 事件级: 新事件从头算 */
		g_ev_cdskip = g_ev_cdskip_pend;	/* 冷却期跳过的归到本事件 */
		g_ev_cdskip_pend = 0;
	}
	return rc;
}

/* 续段: 事件序号与 event_id 不变, 段号 +1(docs/37 §3.2)。 */
static int evw_open_next(int pre_i)
{
	return evw_open_at(pre_i, g_ev_event_seq, g_ev_segment + 1,
			   g_ev_event_id);
}
#endif

/* 事件完成: 计数 + 复位事件级状态(段号归零, 下一事件从 0 起)。
 * 只做计数与清理; --max-events 的 break 留给主循环。
 * 注意: 段文件落盘不调用本函数 —— 分段落盘 ≠ 事件完成。 */
static void evw_event_finish(void)
{
#ifdef ENTRANCE_NEXT
	g_events = (int)g_policy.ended;
#else
	g_events++;
#endif
	g_ev_segment = 0;
	g_ev_event_id = 0;
	g_pre_seq = 0;
	g_trigger = 0;
}

/* S4 评审修正: 事件结束的唯一收口 —— 打印 + 计数 + cooldown 置位。
 * 所有结束路径(目标离场 / 水位停录 / 续段失败)都只调它一次。
 * 旧实现里 disk_low 分支先 finish 又掉进 else 再 finish: g_events 双计、
 * 日志打两遍(第二次 event_id 已被清零)、还误报"续段失败"。
 * cooldown 只认 target_left: 切段(水位/时长)不该压制下一个真实目标。 */
static void evw_event_end(const char *reason)
{
#ifdef ENTRANCE_NEXT
	if (!ev_active()) return;
	event_ended(&g_policy, reason, ep_now(), g_cooldown_sec, g_max_events);
	printf(">>> 事件 %u 结束(末段索引 %u, %s)\n", g_ev_event_id, g_ev_segment, reason);
#else
	printf(">>> 事件 %u 完成(%u 段, %s)\n", g_ev_event_id,
	       g_ev_segment + 1, reason ? reason : "?");
#endif
	evw_event_finish();
#ifndef ENTRANCE_NEXT
	if (g_cooldown_sec > 0 && reason && !strcmp(reason, "target_left"))
		g_cooldown_until_ms = now_ms(CLOCK_MONOTONIC) +
				      (double)g_cooldown_sec * 1000.0;
#endif
}

/* S2: 事件收尾 —— flush+close+rename+JSON。close_reason 由调用方给。
 * S3: 本函数只负责"落一段", 不再自增 g_events —— 分段落盘不等于
 * 事件完成, 事件计数由调用方在事件真正结束时 +1(--max-events 语义)。 */
#ifndef ENTRANCE_NEXT
static int evw_close(const char *reason, unsigned trig_seq, double trig_ts)
{
	char path[560], jpath[560];
	FILE *j;
	int had_packets = g_ev_packets != NULL;

	if (evw_queue_stop(&g_ev_queue) != 0) {
		g_ev_werr = 1;
		/* A failed join leaves stream ownership with the worker. */
		if (g_ev_queue.started) {
			fprintf(stderr, ">>> 事件写线程无法回收，不发布文件\n");
			return -1;
		}
	}
	ev_flush();
	if (g_ev_fp && fclose(g_ev_fp) != 0)
		g_ev_werr = 1;
	g_ev_fp = NULL;
	if (g_ev_packets && fclose(g_ev_packets) != 0)
		g_ev_werr = 1;
	g_ev_packets = NULL;
	snprintf(path, sizeof(path), "%s.part", g_ev_path);
	if (g_ev_werr) {
		fprintf(stderr, ">>> 视频写入或关闭失败，保留 %s\n", path);
		return -1;
	}
	/* Publish JSON only after its close succeeds. Consumers must never treat
	 * a parseable but still-open metadata file as a completed event. */
	snprintf(jpath, sizeof(jpath), "%s.pending.json", g_ev_path);
	{
		char final[560];
		snprintf(final, sizeof(final), "%s.h264", g_ev_path);
		if (rename(path, final) != 0) {
			fprintf(stderr, ">>> rename %s 失败: %s\n",
				path, strerror(errno));
			return -1;
		}
		if (had_packets) {
			snprintf(path, sizeof(path), "%s.packets.part", g_ev_path);
			snprintf(final, sizeof(final), "%s.packets.csv", g_ev_path);
			if (rename(path, final) != 0) {
				fprintf(stderr, ">>> rename %s 失败: %s\n", path, strerror(errno));
				return -1;
			}
		}
	}
	j = fopen(jpath, "w");
	if (!j) {
		fprintf(stderr, ">>> fopen %s 失败: %s\n", jpath, strerror(errno));
		return -1;
	}
	{
		int failed = 0;

		if (fprintf(j,
			"{\"schema\":2,\"file\":\"%s.h264\",\"trigger_seq\":%u,"
			"\"trigger_ts_ms\":%.1f,\"close_reason\":\"%s\","
			"\"bytes\":%lu,\"duration_ms\":%.1f,"
			"\"event_id\":%u,\"segment_index\":%u,"
			"\"coalesced\":%u,\"cooldown_skipped\":%u,"
			"\"disk_free_mb\":%ld,"
			"\"first_ts_ms\":%.1f,\"last_ts_ms\":%.1f,"
			"\"requested_pre_sec\":%d,\"requested_post_sec\":%d,"
			"\"actual_preroll_ms\":%.1f,\"timestamp_source\":\"%s\","
			"\"detection_pipeline\":%s,\"trigger_source_frame_seq\":%u,\"trigger_source_epoch\":%u,\"trigger_result_applied_ns\":%llu,"
			"\"detector_generation\":%u,\"write_error\":%s}\n",
			g_ev_path, trig_seq, trig_ts, reason,
			g_ev_bytes, g_ev_last_ts - g_ev_first_ts,
			g_ev_event_id, g_ev_segment,
			g_ev_coalesced, g_ev_cdskip, disk_free_mb(),
			g_ev_first_ts, g_ev_last_ts,
			g_pre_seconds, g_post_seconds,
			g_ev_segment == 0 ? trig_ts - g_ev_first_ts : 0.0,
			g_ts_flags == 1 ? "v4l2-monotonic" : "dqbuf-monotonic",
			g_detect_pipeline ? "true" : "false", g_event_trigger_source.seq, g_event_trigger_source.epoch,
			(unsigned long long)g_event_trigger_applied_ns,
			g_event_side_generation, g_ev_werr ? "true" : "false") < 0) {
			fprintf(stderr, ">>> 写入 %s 失败: %s\n", jpath, strerror(errno));
			failed = 1;
		}
		if (fclose(j) != 0) {
			fprintf(stderr, ">>> 关闭 %s 失败: %s\n", jpath, strerror(errno));
			failed = 1;
		}
		if (failed)
			return -1;
	}
	if (g_ev_werr)
		return -1;
	snprintf(path, sizeof(path), "%s.json", g_ev_path);
	if (rename(jpath, path) != 0) {
		fprintf(stderr, ">>> rename %s 失败: %s\n", jpath, strerror(errno));
		return -1;
	}
	return 0;
}
#endif

/* Ownership transfers only on success. The caller retains d on failure. */
#ifdef ENTRANCE_NEXT
static struct rec *ring_at(int i)
{
	return preroll_at(&g_history, i);
}

static int push_recording_packet(struct rec packet, unsigned fps)
{
	if (preroll_push(&g_history, packet, ring_limit, fps)) return -1;
	struct rec *r = ring_at(g_history.count - 1);
	++g_pushed;
	if (ev_active() && !g_segment_failed) {
		if (sw_append(&g_writer,g_ev_event_id,g_ev_segment,r)) g_segment_failed=1;
		else g_ev_last_ts = r->ts_ms;
	}
	return 0;
}

#include "../src/recorder/dispatch.h"
static struct frame_batch pending_frame;
#else
static int ring_push(unsigned char *d, int len, unsigned seq, unsigned pkt,
		      int key, double cap_ms)
{
	struct rec *r;

	if (!d || len <= 0 || (size_t)len > ring_limit)
		return -1;
	while (ring_cnt > 0 &&
	       (ring_cnt == MAX_FRAMES || ring_bytes > ring_limit - (size_t)len)) {
		r = &ring[ring_head];
		ring_bytes -= (size_t)r->len;
		free(r->data);
		r->data = NULL;
		ring_head = (ring_head + 1) % MAX_FRAMES;
		ring_cnt--;
	}
	if (ring_cnt == MAX_FRAMES || ring_bytes > ring_limit - (size_t)len)
		return -1;
	r = &ring[(ring_head + ring_cnt) % MAX_FRAMES];
	r->data = d;
	r->len = len;
	r->seq = seq;	/* 源帧序号(可能多包重复) */
	r->pkt = pkt;
	r->key = key;
	r->ts_ms = cap_ms;
	r->abs_ms = now_ms(CLOCK_REALTIME);
	r->cap_ms = cap_ms;	/* 同一媒体标签；处理耗时另见可选帧观测 */
	ring_cnt++;
	g_pushed++;
	ring_bytes += (size_t)len;
	/* S2: 事件进行中, 新包实时 append 到当前事件(单点挂在 ring_push,
	 * 包级游标过滤; 写失败只置 g_ev_werr, 由主循环收尾) */
	if (g_ev_fp)
		evw_write(d, len, seq, pkt, r->ts_ms, r->cap_ms, r->key);
	return 0;
}

static struct rec *ring_at(int i)
{
	return &ring[(ring_head + i) % MAX_FRAMES];
}

/* Latest IDR at or before the requested beginning, measured in ring time. */
static int ring_preroll_start(double trigger_ms, int pre_sec)
{
	int i;
	double cutoff = trigger_ms - (double)pre_sec * 1000.0;

	for (i = ring_cnt - 1; i >= 0; i--)
		if (ring_at(i)->key && ring_at(i)->ts_ms <= cutoff)
			return i;
	return -1;
}
#endif

/* ---------------- 内置 RTSP 服务端(单客户端, 协议照搬 cam_rtsp.c) ----------------
 *
 * 服务端只保留一个客户端: 第二个连接 accept 后立即 close, 不影响第一个。
 * sender_thread 从投递环取出编码包后调用 rtsp_send_packet():
 *   - 没有 PLAY / 没有客户端时直接返回, 包照旧 free;
 *   - 发送路径非阻塞(MSG_DONTWAIT + O_NONBLOCK), 队列满时用 poll(POLLOUT)
 *     有界等待(单包最多 1s), 所以慢客户端反压不到采集/编码/录像;
 *   - 一包要么 4+len 字节全部进内核, 要么把连接判死; 短写就接着写完,
 *     绝不把"发了一半"的包留在流里(P10: 帧内截断会造成宏块损坏);
 *   - 一帧一旦开始发就必须发完, 任何失败都只能断开连接;
 *   - g_rtsp_lock 把 "RTP 数据" 与 "RTSP 响应" 串行化, PLAY 的 200 OK
 *     绝不会被 RTP 插队(interleaved 流里响应必须完整先到)。
 */

#define RTSP_REQ_MAX 4096
#define RTSP_SDP_MAX 2048

/* 发送结果: 0=整包已发出, DROP=整包丢弃(客户端还在), FATAL=连接已坏 */
static int g_rtsp_port;			/* 0=关闭, --rtsp PORT 开启 */

/* 丢掉恢复前编码器里残留的包: 否则旧包会顶着恢复后的新 frame_seq 入环,
 * .json/OSD 的序号就和码流内容对不上了。最多清 64 个, 防驱动异常时死循环。 */
static void enc_drain_packets(void)
{
	MppPacket pkt = NULL;
	int guard = 0;

	/* Shared task mode has no outstanding input after a successful frame. */
	if (g_input_dmabuf)
		return;
	while (g_mpi->encode_get_packet(g_ctx, &pkt) == MPP_OK && pkt &&
	       ++guard < 64) {
		mpp_packet_deinit(&pkt);
		pkt = NULL;
	}
}

/* The encoder and its input buffer survive capture recovery.  A newly
 * negotiated layout must therefore match the layout they were created for. */
static int capture_matches_encoder(int w, int h, unsigned stride, size_t capacity)
{
	size_t pixels, bytes;
	int i;

	if (w <= 0 || h <= 0 || cap.w != (unsigned)w || cap.h != (unsigned)h ||
	    cap.stride != stride || !cap.stride ||
	    cap.nbufs <= 0 || (size_t)cap.nbufs > sizeof(cap.len) / sizeof(cap.len[0]))
		return 0;
	if ((size_t)cap.stride > SIZE_MAX / cap.h)
		return 0;
	pixels = (size_t)cap.stride * cap.h;
	if (pixels > SIZE_MAX / 3)
		return 0;
	bytes = pixels * 3 / 2;
	if (bytes > capacity)
		return 0;
	for (i = 0; i < cap.nbufs; i++)
		if (cap.len[i] < bytes)
			return 0;
	return 1;
}

static int link_recover(const char *dev, int w, int h, int used)
{
	int i;
	unsigned expected_stride = cap.stride;

#ifdef ENTRANCE_NEXT
	if (g_shared_frame || g_submitted_task) {
		fprintf(stderr, "capture recovery refused: MPP still owns input\n");
		return -1;
	}
#endif
	for (i = used; i < g_recover; i++) {
		int r;

		/* SIGTERM 后不再重开: 保证优雅退出的 2s 上限不被坏设备拖长 */
		if (g_stop)
			return -1;
		cap_release();
#ifdef ENTRANCE_NEXT
		if (g_stop)
			return -1;
#endif
		r = cap_open(dev, w, h, 4);
		printf(">>> 恢复 第 %d/%d 次: 重开设备 %s\n", i + 1, g_recover,
		       r == 0 ? "成功" : "失败");
		fflush(stdout);
		if (r < 0)
			continue;
		if (!capture_matches_encoder(w, h, expected_stride, g_fsize)) {
			fprintf(stderr,
				">>> 恢复格式与编码器不一致: %ux%u stride=%u, 原为 %dx%d stride=%u; 停止恢复\n",
				cap.w, cap.h, cap.stride, w, h, expected_stride);
			cap_release();
			return -1;
		}
		enc_drain_packets();
		/* 恢复后立刻要一个 IDR: 录像环/事件切片从这里重新对齐; RTSP
		 * 发送端等 IDR, EACH_IDR 模式下参数集随该 IDR 一起补发 */
#ifdef ENTRANCE_NEXT
		if (g_stop || g_mpi->control(g_ctx, MPP_ENC_SET_IDR_FRAME, NULL) != MPP_OK) {
			fprintf(stderr, "capture recovery: IDR unavailable\n");
			cap_release();
			return -1;
		}
#else
		g_mpi->control(g_ctx, MPP_ENC_SET_IDR_FRAME, NULL);
#endif
		rtsp_hub_notify_recover();	/* H1: hub 内部重置发送端状态 */
		return i + 1;
	}
	return -1;
}

/* ---------------- RTSP 服务端+投递环: 已提炼到 tools/rtsp_hub.c(H1) ----------------
 *
 * 本区域代码(原 1400-2520 行, RTSP 信令/RTP 打包/pkb 投递环/accept/发送线程)
 * 原样提炼到 rtsp_hub.c —— H1 单客户端行为等价替换, 多客户端(H3)在该文件演进。
 * 这里只保留桥接:
 *   - hub 的停止注入: evrec 的信号 handler 置 g_stop, 主循环轮询转调
 *     rtsp_hub_set_stop()(避免 signal handler 直接碰 hub 内部锁);
 *   - 对外符号: rtsp_scan_nals / rtsp_has_nal / rtsp_start / rtsp_stop /
 *     pkb_push / pkb_set_stop / rtsp_ring_report / rtsp_stats_report
 *     (签名与原 static 版本一致, 由 rtsp_hub.c 提供)。 */

/* With detection enabled, report stage cost per processed capture frame.
 * Sampling can skip RGA/RKNN on some frames; selected work remains serial.
 * The reciprocal of stage cost is not end-to-end measured FPS. */
static double g_t_rga, g_t_npu, g_t_enc;	/* 累计 ms */
static unsigned long g_t_frames;		/* 累计帧数 */
static double g_t_next_ms = 5000.0;		/* 下次打印时刻(相对 t_start) */

static void stage_report(void)
{
#ifdef ENTRANCE_NEXT
	const size_t ring_bytes = g_history.bytes;
#endif
	double tot;

	if (!g_t_frames)
		return;
	tot = g_t_rga + g_t_npu + g_t_enc;
	if (g_detect_pipeline) {
		printf(">>> 并行采集主路径(不含检测线程): RGA %.2f + 编码/归还 %.2f ms/帧 frames=%lu ring=%zu/%zu\n", g_t_rga/g_t_frames, g_t_enc/g_t_frames, g_t_frames, ring_bytes, ring_limit);
		return;
	}
	printf(">>> 阶段耗时(均值, %lu 帧): RGA %.2f + RKNN %.2f + 编码 %.2f "
	       "= %.2f ms/帧 -> %.1f fps\n",
	       g_t_frames, g_t_rga / g_t_frames, g_t_npu / g_t_frames,
	       g_t_enc / g_t_frames, tot / g_t_frames,
	       tot > 0 ? 1000.0 * (double)g_t_frames / tot : 0.0);
	fflush(stdout);
}

/* --fault-sim dqbuf:N[,N...]: 解析注入点(仅测试用) */
static int parse_fault_sim(const char *s)
{
	const char *p;
	int maxn = (int)(sizeof(g_fault_dqbuf) / sizeof(g_fault_dqbuf[0]));

	if (strncmp(s, "dqbuf:", 6) != 0)
		return -1;
	p = s + 6;
	while (*p) {
		char *end = NULL;
		long n;

		if (g_fault_cnt >= maxn)
			return -1;
		n = strtol(p, &end, 10);
		if (end == p || n <= 0 || n > 100000000L)
			return -1;
		g_fault_dqbuf[g_fault_cnt++] = (int)n;
		p = end;
		if (*p == ',')
			p++;
		else if (*p)
			return -1;
	}
	return g_fault_cnt > 0 ? 0 : -1;
}

/* 第 N 次 DQBUF 强制返回 -1(模拟链路断开), 每个注入点只生效一次 */
static int fault_sim_dqbuf(void)
{
	int i;

	g_dqbuf_calls++;
	for (i = 0; i < g_fault_cnt; i++)
		if (!g_fault_done[i] && g_fault_dqbuf[i] == (int)g_dqbuf_calls) {
			g_fault_done[i] = 1;
			fprintf(stderr, ">>> [fault-sim] 第 %u 次 DQBUF 注入失败\n",
				g_dqbuf_calls);
			fflush(stderr);
			errno = EIO;
			return -1;
		}
	return 0;
}

#ifdef ENTRANCE_NEXT
static void discard_preroll(void)
{
	preroll_clear(&g_history);
}
#endif

static void app_release(void)
{
	#if defined(HAVE_RKNN) && defined(HAVE_RGA)
	dp_release();
	#endif
#ifdef ENTRANCE_NEXT
	recorder_media_close(media_io);
	discard_preroll();
#else
	/* On an encoding error MPP may still own the capture buffer. */
	if (g_input_dmabuf)
		enc_release();
	cap_release();
	while (ring_cnt > 0) {
		free(ring[ring_head].data);
		ring[ring_head].data = NULL;
		ring_head = (ring_head + 1) % MAX_FRAMES;
		ring_cnt--;
	}
	enc_release();
#ifdef HAVE_RKNN
	if (g_npu_rgb_mem) {
		rknn_destroy_mem(g_nctx, g_npu_rgb_mem);
		g_npu_rgb_mem = NULL;
		g_rgb = NULL;
	}
	if (g_nctx)
		rknn_destroy(g_nctx);
#endif
#ifdef HAVE_RGA
	free(g_rga_buf);
#endif
	free(g_rgb);
#endif
}

#ifdef ENTRANCE_NEXT
/* One bounded wait. Return to the outer loop even on a side-only wakeup or
 * EINTR so writer failure, SIGTERM and the deadline all remain observable. */
enum main_wait { WAIT_AGAIN, WAIT_READY, WAIT_FAULT, WAIT_STOP };

static enum main_wait main_deadline(int *wait_ms)
{
	uint64_t now = ep_now();
	enum progress_status s = progress_guard_check(&g_progress, now, g_stop, wait_ms);
	if (s == PROGRESS_STOP)
		return WAIT_STOP;
	if (s == PROGRESS_OK)
		return WAIT_READY;
	fprintf(stderr, "capture timeout=%s epoch=%u now_ns=%llu stream_on_ns=%llu "
		"last_dq_ns=%llu last_complete_ns=%llu\n",
		s == PROGRESS_FIRST_TIMEOUT ? "first" : "steady", g_capture_epoch,
		(unsigned long long)now, (unsigned long long)g_progress.stream_on_ns,
		(unsigned long long)g_progress.last_valid_dq_ns,
		(unsigned long long)g_progress.last_complete_ns);
	return WAIT_FAULT;
}

static enum main_wait wait_capture(struct pollfd *inputs, nfds_t count, int *side_due)
{
	int wait_ms, rc, saved;
	enum main_wait s = main_deadline(&wait_ms);
	*side_due = 0;
	if (s != WAIT_READY)
		return s;
	rc = poll(inputs, count, wait_ms);
	saved = errno;
	s = main_deadline(&wait_ms);
	if (s != WAIT_READY)
		return s;
	if (rc < 0 && saved == EINTR)
		return WAIT_AGAIN;
	if (rc < 0 || (inputs[0].revents & (POLLERR | POLLHUP | POLLNVAL))) {
		fprintf(stderr, "capture poll error=%d revents=0x%x\n",
			rc < 0 ? saved : 0, inputs[0].revents);
		return WAIT_FAULT;
	}
	*side_due = !rc || (count > 1 && inputs[1].revents);
	return inputs[0].revents & POLLIN ? WAIT_READY : WAIT_AGAIN;
}

static int capture_dq(struct v4l2_buffer *b)
{
	/* Unlike setup ioctls, an interrupted nonblocking DQ must recheck time. */
	return ioctl(cap.fd, VIDIOC_DQBUF, b);
}
#else
#define capture_dq(b) xioctl(cap.fd, VIDIOC_DQBUF, (b))
#endif

#ifdef ENTRANCE_NEXT
struct event_runtime {
	struct timespec trig_mtime;
	int pre_ready;
	double preroll_unready_since;
	unsigned trig_seq;
	double trig_ts;
	const char *end_reason;
};

enum tick_result { TICK_OK, TICK_STOP, TICK_MAX, TICK_ERROR };

static int start_segment(struct event_runtime *run, int from, int rotate)
{
	struct segment_spec spec = {
		.event=rotate ? g_ev_event_id : g_ev_event_seq+1,
		.segment=rotate ? g_ev_segment+1 : 0,
		.trigger=run->trig_seq, .trigger_ms=run->trig_ts,
		.source_epoch=g_event_trigger_source.epoch, .source_seq=g_event_trigger_source.seq,
		.applied_ns=g_event_trigger_applied_ns, .generation=g_event_side_generation,
		.driver_clock=g_ts_flags==1, .pre=g_pre_seconds, .post=g_post_seconds,
		.pipeline=g_detect_pipeline, .free_mb=disk_free_mb(),
		.skipped=rotate ? g_ev_cdskip : g_ev_cdskip_pend
	};
	int n = rotate ? snprintf(spec.base,sizeof spec.base,"%s-%02u-s%u",g_out_base,spec.event,spec.segment) :
		snprintf(spec.base,sizeof spec.base,"%s-%02u",g_out_base,spec.event);
	if (n<0 || n>=(int)sizeof spec.base ||
	    sw_begin(&g_writer,&spec,&g_history,from,rotate,g_ev_coalesced)) return -1;
	g_ev_segment=spec.segment;
	monitor.latest.trigger_kind=g_detect ? (g_side_dev ? 3 : 2) : 1;
	monitor.latest.trigger_seq=g_detect ? spec.source_seq : spec.trigger;
	g_ev_event_seq=g_ev_event_id=spec.event;
	g_ev_first_ts=ring_at(from)->ts_ms;
	g_ev_last_ts=ring_at(g_history.count-1)->ts_ms;
	if (!rotate) {
		g_ev_coalesced=0;
		g_ev_cdskip=spec.skipped;
		g_ev_cdskip_pend=0;
	}
	return 0;
}

static void writer_receipts(void)
{
	struct segment_ack a;
	while (sw_collect(&g_writer,&a)) {
		fprintf(stderr,"segment event=%u index=%u opened=%d status=%s errno=%d ns=%llu\n",
			a.event,a.segment,a.opened,a.error ? "FAILED" : "SEALED",a.error,
			(unsigned long long)ep_now());
		if (a.error) {
			g_wait_for_key=1;
			if (ev_active() && a.event==g_ev_event_id) g_segment_failed=1;
		}
	}
}

/* Only the recorder main loop reports. Detector traffic and writer
 * activity must never stand in for successful encoder returns. */
static void report_progress(unsigned phase)
{
	if (!monitor.active) return;
	uint64_t now=ep_now();
	channel_control(&monitor);
	if (!monitor.pending && now<monitor.next_ns && phase==monitor.latest.phase) return;
	struct progress_sample *p=&monitor.latest;
	p->epoch=g_capture_epoch;
	p->cooldown_until_ns=g_policy.cooldown_until_ns;
	p->dq_ns=g_progress.last_valid_dq_ns;
	p->event=g_ev_event_id;
	p->segment=g_ev_segment;
	p->first_us=(uint64_t)(g_ev_first_ts*1000.);
	p->last_us=(uint64_t)(g_ev_last_ts*1000.);
	rtsp_sample(p,now);
	if ((g_writer.started || phase==DRAINING) && !pthread_mutex_trylock(&g_writer.lock)) {
		p->writer_ns=now;
		p->admitted=g_writer.next_ticket;
		p->opened=g_writer.opened;
		p->refused=g_writer.refused;
		p->throttled=g_writer.throttled &&
			(g_writer.bytes>g_writer.max_bytes/2 || g_writer.count>g_writer.max_count/2 ||
			 g_writer.slot[0].error || g_writer.slot[1].error);
		p->seal_ns=g_writer.seal_ns;
		p->queue_bytes=g_writer.bytes;
		p->queue_peak=g_writer.peak_bytes;
		p->sealed=g_writer.sealed;
		p->failed=g_writer.failed;
		p->writer_progress=g_writer.progress;
		p->busy=0;
		for (int i=0;i<2;++i) {
			enum segment_phase state=g_writer.slot[i].phase;
			if (state==SW_PENDING || state==SW_OPENED) p->busy=1;
		}
		pthread_mutex_unlock(&g_writer.lock);
	}
	if (!pthread_mutex_trylock(&g_volume.lock)) {
		struct volume_policy current=g_volume.policy;
		volume_ready(&current,now/1000000);
		p->volume_state=current.state;
		p->volume_sample_ms=current.sampled_ms;
		p->free_mb=current.free_mb;
		pthread_mutex_unlock(&g_volume.lock);
	}
#if defined(HAVE_RKNN) && defined(HAVE_RGA)
	if (g_side_dev) {
		p->generation=side.generation;
		p->health=side.health;
		p->received=side.match.received_total;
		p->accepted=side.match.totals[MATCH_ACCEPT];
		p->positive=side.match.positive_total;
		p->valid_ns=side.match.accepted_ns;
		p->result_source_ns=side.online ? side.match.accepted_source_ns : 0;
		p->result_ready_ns=side.online ? side.match.accepted_ready_ns : 0;
		p->streak=g_streak;
		for (unsigned i=0;i<6;i++) p->reject[i]=side.match.totals[i+1];
	}
#endif
	channel_publish(&monitor,now,phase);
}

/* Single main-thread adapter. Media comes from the encoded ring, while
 * cooldown, retriggers and IDR deadlines use the processing clock. */
static enum tick_result event_tick(struct event_runtime *run, unsigned frame_seq,
				   int pre_sec, int post_sec, uint64_t now_ns)
{
	struct stat st;
	const double ts = (double)now_ns / 1000000.0;
	const double warmup_timeout_ms = 60000.0;
	enum gap_reason gap;
	int pre_i = preroll_start(&g_history, pre_sec, &gap);
	struct rec *tail = ring_at(g_history.count - 1);
	if (!tail || tail->seq != frame_seq || tail->epoch != g_capture_epoch) {
		run->end_reason = "missing_encoded_frame";
		return TICK_ERROR;
	}
	if (pre_i >= 0 && !run->pre_ready) {
		run->pre_ready = 1;
		printf(">>> 预录就绪: 已覆盖 %d 秒并包含起始 IDR\n", pre_sec);
	} else if (pre_i < 0) {
		if (run->pre_ready || (gap != PRE_CONTIGUOUS && g_history.gaps == 1)) {
			if (run->pre_ready || tail->gap != PRE_CONTIGUOUS)
				fprintf(stderr, "preroll_gap epoch=%u driver=%u cause=%s\n",
					tail->epoch, tail->driver_seq, preroll_reason(gap));
			if (run->pre_ready) run->preroll_unready_since = ts;
			run->pre_ready = 0;
		}
		if (ts - run->preroll_unready_since >= warmup_timeout_ms) {
			fprintf(stderr, "preroll_timeout gaps=%llu rejected=%u\n",
				(unsigned long long)g_history.gaps, g_policy.gap_rejections);
			if (!g_detect || g_side_dev || g_detect_pipeline) {
				run->end_reason = "preroll_timeout";
				return TICK_ERROR;
			}
			/* Serial detection remains available for debugging. */
			run->preroll_unready_since = ts;
		}
	}
	if (g_trig_path && !stat(g_trig_path, &st) &&
	    (run->trig_mtime.tv_sec != st.st_mtim.tv_sec || run->trig_mtime.tv_nsec != st.st_mtim.tv_nsec)) {
		run->trig_mtime = st.st_mtim;
		g_trigger = 1;
	}
#if defined(HAVE_RKNN) && defined(HAVE_RGA)
	if (g_side_dev && g_confirmed.accepted) {
		struct confirmation c;
		if (consume_confirmation(&g_confirmed,g_capture_epoch,side.generation,
		                         now_ns,MATCH_AGE_NS,&c) && g_side_available) {
			g_dp_trigger_source = (struct ep_job){.epoch=c.epoch,.seq=c.seq,.driver_seq=c.driver};
			g_dp_trigger_applied_ns = c.accepted;
			g_trigger = 1;
			g_new_episode = c.episode;
		} else fprintf(stderr,"event cancelled source=%u stale or invalid session\n",c.driver);
	}
#endif
	int request = g_trigger;
	if (request) g_trigger = 0;
	int due = ev_active() && g_max_event_sec > 0 &&
		g_ev_last_ts - g_ev_first_ts >= (double)g_max_event_sec * 1000.0;
	int idr = due ? ring_last_idr() : -1;
	struct event_input in = {
		.now_ns=now_ns, .hit_ns=(uint64_t)(g_last_detect_ms * 1000000.0),
		.post_ns=(uint64_t)post_sec * 1000000000, .idr_wait_ns=2000000000,
		.stop=g_stop, .writable=disk_allow(), .ready=run->pre_ready,
		.unavailable=g_side_dev && !g_side_available,
		.request=request, .manual=!g_detect, .new_episode=g_new_episode,
		.due=due, .key=idr >= 0 && ring_at(idr)->seq == frame_seq
	};
	g_new_episode = 0;
	const unsigned suppressed = g_policy.suppressed;
	struct event_decision decision = event_step(&g_policy, in);
	g_ev_cdskip_pend += g_policy.suppressed - suppressed;
	g_ev_coalesced = g_policy.merged;
	if (g_stop) return TICK_STOP;
	if (g_segment_failed) {
		g_segment_failed=0;
		g_wait_for_key=1;
		evw_event_end("write_error");
		return g_max_events && g_events>=g_max_events ? TICK_MAX : TICK_OK;
	}
	if (decision.action == EVENT_REJECT) {
		unsigned reason = !strcmp(decision.reason,"cooldown") ? BLOCK_COOLDOWN :
		                  !strcmp(decision.reason,"disk_low") ? BLOCK_SPACE : BLOCK_PREROLL;
		++monitor.latest.open_reject[reason];
		fprintf(stderr, "event rejected reason=%s epoch=%u driver=%u pre=%s\n",
			decision.reason, tail->epoch, tail->driver_seq,
			run->pre_ready ? "ready" : preroll_reason(gap));
	} else if (decision.action == EVENT_OPEN) {
		if (monitor.latest.admission) {
			if (monitor.latest.admission & ADMISSION_BACKLOG) ++monitor.latest.open_reject[BLOCK_BACKLOG];
			if (monitor.latest.admission & ADMISSION_WRITER) ++monitor.latest.open_reject[BLOCK_WRITER];
			fprintf(stderr,"event rejected reason=admission flags=%u seq=%u\n",
				monitor.latest.admission,frame_seq);
			return TICK_OK;
		}
		if (g_detect_pipeline || g_side_dev) {
			g_event_trigger_source = g_dp_trigger_source;
			g_event_trigger_applied_ns = g_dp_trigger_applied_ns;
		}
#if defined(HAVE_RKNN) && defined(HAVE_RGA)
		if (g_side_dev) g_event_side_generation = side.generation;
#endif
		run->trig_seq = frame_seq;
		run->trig_ts = tail->ts_ms;
		g_pre_seq = ring_at(pre_i)->seq;
		if (g_wait_for_key || start_segment(run,pre_i,0)) {
			++monitor.latest.open_reject[g_wait_for_key ? BLOCK_PREROLL : BLOCK_CAPACITY];
			fprintf(stderr,"event rejected reason=writer_unavailable epoch=%u seq=%u\n",tail->epoch,tail->seq);
			return TICK_OK;
		}
		event_opened(&g_policy, in.now_ns);
		fprintf(stderr, "[evw] open event_id=%u trigger=%u pre_seq=%u epoch=%u\n",
			g_ev_event_id, run->trig_seq, g_pre_seq, tail->epoch);
	} else if (decision.action == EVENT_REQUEST_IDR) {
		if (g_mpi->control(g_ctx, MPP_ENC_SET_IDR_FRAME, NULL) != MPP_OK) {
			run->end_reason = "idr_request_failed";
			return TICK_ERROR;
		}
	} else if (decision.action == EVENT_END || decision.action == EVENT_ROTATE) {
		if (decision.action == EVENT_ROTATE && !g_stop && !monitor.latest.admission && !start_segment(run,idr,1)) {
			printf(">>> 分段 %u (event_id=%u, IDR 边界)\n", g_ev_segment,g_ev_event_id);
		} else {
			const char *why=g_stop ? "sigterm" :
				decision.action==EVENT_ROTATE ? "rotation_refused" : decision.reason;
			if (decision.action==EVENT_ROTATE)
				fprintf(stderr,"rotation refused event=%u seq=%u\n",g_ev_event_id,frame_seq);
			if (sw_seal(&g_writer,why,g_ev_coalesced)) why="write_error";
			evw_event_end(why);
			if (g_max_events && g_events >= g_max_events) {
				return TICK_MAX;
			}
		}
	}
	return TICK_OK;
}
#endif

static void usage(void)
{
	printf(
"用法: ./evrec -d <video> -w <宽> -h <高> -o <输出前缀> [选项]\n"
"\n"
"必填/常用:\n"
"  -d DEV            采集设备, 如 /dev/video5\n"
"  -w W              宽, 如 1920\n"
"  -h H              高, 如 1080 (单独写 -h 则打印本帮助)\n"
"  -o PREFIX         输出前缀, 生成 PREFIX-<时间>-<序号>.h264/.json\n"
"  --pre SEC         事件前保留秒数 (默认 3)\n"
"  --post SEC        事件后继续录秒数 (默认 2)\n"
"  --ring-mb MB      环形缓冲上限(默认 24)\n"
"  --kbps KBPS       编码码率 (默认 8000)\n"
"  --fps FPS         编码标称帧率 (默认 30；应与相机配置一致)\n"
"  --gop FRAMES      IDR 周期 (默认等于标称帧率)\n"
"  --encoder-input M copy(默认) 或 dmabuf(MPP 采集池共享输入，无隐式回退)\n"
"  --frame-metrics P 可选独立 CSV，最多 4096 帧，退出后写出；默认关闭\n"
"\n"
"触发:\n"
"  --trigger FILE    监听文件 mtime 变化触发; 不给则等 SIGUSR1\n"
"  --max-event-sec N 单段最长秒数: 到点且 ring 尾为 IDR 时切段,\n"
"                    event_id 跨段不变, segment_index+1; 目标已离场则\n"
"                    直接收尾不再续段(实际段长最多超 1 个 GOP)\n"
"  --max-events N    最多录 N 个事件(0=不限, 默认 0)\n"
"  --cooldown S      事件结束后的冷却秒数(target_left 后, 0=关)\n"
"  --disk-min-mb M   磁盘低于 M MB 停录, 回升 M+1000 才恢复(默认 1000;\n"
"                    量的是 -o 前缀所在文件系统)\n"
"\n"
"检测(内置 YOLOv8n):\n"
"  --detect          启用检测, 命中即自动触发\n"
"  --model PATH      RKNN 模型路径\n"
"  --npu-input MODE  copy(默认) 或 dmabuf(共享 RGB 输入, runtime 转换)\n"
"  --det-score F     命中分数阈值 (默认 0.45)\n"
"  --det-frames N    连续命中帧数才触发 (默认 3)\n"
"  --detect-every N  每 N 个采集帧检测一次 (1..120, 默认 1)\n"
"  --detect-pipeline 双RGB槽并行自动检测，要求detect/dmabuf/every=1；忽略SIGUSR1\n"
"  --detect-selfpath DEV  同源 ISP 小图检测，副路独立重开，要求detect/dmabuf/every=1\n"
"  --selfpath-contiguous  副路按 INT8 类别平面扫描\n"
"  --selfpath-poll        主循环同时等待采集和副路结果\n"
#ifdef ENTRANCE_NEXT
"  --selfpath-policy MODE fifo (default), latest15 (30 Hz source), latest, deadline100\n"
#endif
"  --pipeline-selfcheck 仅生成图像验证双槽输入，不打开摄像头\n"
"  --obj-thresh F    objectness 阈值 (默认 0)\n"
"  --rga-size WxH    RGA 缩放目标 (默认 640x360)\n"
"\n"
"OSD(叠加源帧序号与时间戳):\n"
"  --osd / --no-osd  开/关, 默认关(不开参数时行为与旧版一致)\n"
"\n"
"RTSP 推流(多客户端):\n"
"  --rtsp [PORT]     开推流, 省略端口=8554, 0=关闭(默认关闭)\n"
"  --rtsp-clients N  最大并发播放客户端数(默认 4, 超出的 PLAY 收 453)\n"
"  --rtsp-deadline-s N  慢客户端硬上限: 连续 N 秒零发送进展判死(默认 5)\n"
"  --ts-offset N    RTP 时间戳注入偏移(回绕测试用, 默认 0=关); 例:\n"
"                   --ts-offset $((0xFFFFFFFF-90000*60)) 使 ts 在第 60s 回绕\n"
"  --rtsp-ring N     推流分发环深度(包数, 默认 30)\n"
"  --rtsp-ring-mb M  推流分发环字节上限(MB, 默认 8; 双上限, 字节优先逐出)\n"
"  --rtp-trace FILE  每个 RTP 包一行(seq/ts/mark/nal/fu/s/e/payload/send),\n"
"                    仅 --rtsp 时生效; 默认关闭, 不影响正常发送路径\n"
"\n"
"链路恢复与退出:\n"
"  --recover N       链路故障后重开设备次数 (默认 2, 0=不恢复)\n"
"  --fault-sim dqbuf:N  第 N 次 DQBUF 强制失败(仅测试, 可逗号列多个)\n"
"\n"
"运行时指标: 每秒 `rtsp: conn= play=N/M sent= epoch= rej453= fds=` 加每个\n"
"            客户端一行 `rtsp cN: sent=包/字节 skip= evict= dead= lag= idle=`;\n"
"            evict=被环逐出(被动丢), skip=等 IDR 主动跳帧, dead=发送判死\n");
}

#ifdef ENTRANCE_NEXT
int recorder_run(int argc, char **argv, struct recorder_media *io)
{
	media_io = io;
#else
int main(int argc, char **argv)
{
#endif
#if defined(HAVE_RGA) && defined(HAVE_RKNN)
#ifdef ENTRANCE_NEXT
	if ((argc==9 || argc==10) && !strcmp(argv[1],"--selfpath-worker")) {
		const struct worker_ops ops = {worker_init,rga_scale_to,npu_infer,xioctl};
		int status = selfpath_worker(argv, &ops);
		app_release();
		return status;
	}
#else
	if (argc==9 && !strcmp(argv[1],"--selfpath-worker")) return side_worker(argv);
#endif
#endif
	const char *dev = "/dev/video5", *out = "/root/ev/ev";
	int w = 1920, h = 1080, pre_sec = 3, post_sec = 2, kbps = 8000;
	int fps = 30, gop = 0;
	int i;
#ifndef ENTRANCE_NEXT
	int pre_i = -1;
#endif
	int rc = 0;		/* 进程退出码: 0=正常, 1=真错误, 2=链路恢复失败 */
	const char *end_reason = "runtime_error";
	int reached_max = 0;	/* 因 --max-events 正常结束 */
#ifdef ENTRANCE_NEXT
	struct event_runtime events = {0};
#else
	int pre_ready = 0;
	const double warmup_timeout_ms = 60000.0;
#endif
	int got_term;		/* 主循环退出时是否已收到 SIGTERM */
	int recover_used = 0;	/* 本轮故障链已用掉的恢复次数 */
#ifndef ENTRANCE_NEXT
	int unstable = -1;	/* >=0: 恢复后已采到的帧数(-1=已判定稳定) */
#endif
	unsigned seq = 0;	/* 源帧序号: 只有 DQBUF 成功才 +1, 编码包循环不碰 */
	unsigned frame_seq = 0;	/* 当前帧的源帧序号(编码包循环内只读) */
#ifdef ENTRANCE_NEXT
	double t_start, previous_cap_ms = -1;
#else
	unsigned trig_seq = 0;	/* P6: 触发帧的源帧序号(写进 json 的 trigger_seq) */
	double trig_ts = 0, t_start, previous_cap_ms = -1;
#endif
#ifndef ENTRANCE_NEXT
	double preroll_unready_since;
	struct stat st;
	time_t trig_mtime = 0;
#endif

	/* 带值参数缺值时 argv[++i] 取到 argv[argc](NULL), atoi/sscanf(NULL)
	 * 直接段错误 —— 与 "-h 单独出现"是同一个坑, 其余带值参数在这里统一
	 * 预检一遍; 缺值报错退出 1, 不再崩在解析里。 */
	{
		static const char * const need_val[] = {
			"-d", "-w", "--pre", "--post", "--ring-mb", "-o",
			"--trigger", "--kbps", "--fps", "--gop", "--model", "--max-events",
			"--det-score", "--det-frames", "--detect-every", "--obj-thresh",
			"--rga-size", "--rtsp-ring", "--rtsp-ring-mb",
			"--rtsp-clients", "--rtsp-deadline-s", "--ts-offset",
			"--recover", "--fault-sim", "--rtp-trace", "--encoder-input", "--npu-input",
			"--frame-metrics","--detect-selfpath",
#ifdef ENTRANCE_NEXT
			"--selfpath-policy",
#endif
		};
		size_t j;

		for (i = 1; i < argc; i++)
			for (j = 0; j < sizeof(need_val) / sizeof(need_val[0]); j++)
				if (!strcmp(argv[i], need_val[j])) {
					if (i + 1 >= argc) {
						fprintf(stderr, "%s 缺少参数值\n", argv[i]);
						return 1;
					}
					i++;	/* 跳过参数值, 吃法与主循环一致 */
					break;
				}
	}

	for (i = 1; i < argc; i++) {
#ifdef ENTRANCE_NEXT
		if ((strcmp(argv[i], "-h") || i + 1 < argc) &&
		    (strcmp(argv[i], "--rtsp") || (i + 1 < argc && argv[i+1][0] != '-')) &&
		    !recorder_number(argv[i], argv[i+1])) {
			fprintf(stderr, "invalid numeric option: %s\n", argv[i]);
			return 1;
		}
#endif
		if (!strcmp(argv[i], "--detect-pipeline")) g_detect_pipeline = 1;
		else if (!strcmp(argv[i],"--detect-selfpath")) g_side_dev = argv[++i];
		else if (!strcmp(argv[i],"--selfpath-contiguous")) g_side_contiguous = 1;
		else if (!strcmp(argv[i],"--selfpath-poll")) g_side_poll = 1;
#if defined(ENTRANCE_NEXT) && defined(HAVE_RGA) && defined(HAVE_RKNN)
		else if (!strcmp(argv[i],"--selfpath-policy")) {
			side.mode=side_parse(argv[++i]);
			if (side.mode==SIDE_INVALID) { fprintf(stderr,"invalid selfpath policy\n"); return 1; }
		}
#endif
		else if (!strcmp(argv[i], "--pipeline-selfcheck")) { g_pipeline_selfcheck = 1; g_detect_pipeline = 1; }
		else if (!strcmp(argv[i], "-d")) dev = argv[++i];
		else if (!strcmp(argv[i], "-w")) w = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-?")) {
			usage();
			return 0;
		}
		else if (!strcmp(argv[i], "-h")) {
			/* 单独一个 -h 当"帮助"用: 以前直接 atoi(NULL) 段错误。
			 * 后面跟着数字仍然按"高度"解释, 保持老脚本兼容。 */
			if (i + 1 >= argc) {
				usage();
				return 0;
			}
			h = atoi(argv[++i]);
		}
		else if (!strcmp(argv[i], "--pre")) pre_sec = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--post")) post_sec = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--ring-mb")) ring_limit = (size_t)atoi(argv[++i]) << 20;
		else if (!strcmp(argv[i], "-o"))
			out = argv[++i];
		else if (!strcmp(argv[i], "--trigger")) g_trig_path = argv[++i];
		else if (!strcmp(argv[i], "--frame-metrics")) g_frame_metrics_path = argv[++i];
		else if (!strcmp(argv[i], "--kbps")) kbps = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--fps")) fps = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--gop")) gop = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--encoder-input")) {
			const char *mode = argv[++i];
			if (strcmp(mode, "copy") && strcmp(mode, "dmabuf")) {
				fprintf(stderr, "--encoder-input 只支持 copy 或 dmabuf\n");
				return 1;
			}
			g_input_dmabuf = !strcmp(mode, "dmabuf");
		}
		else if (!strcmp(argv[i], "--detect")) g_detect = 1;
		else if (!strcmp(argv[i], "--model")) g_model = argv[++i];
		else if (!strcmp(argv[i], "--npu-input")) {
			const char *mode;
			if (i + 1 >= argc) {
				fprintf(stderr, "--npu-input 缺少参数\n");
				return 1;
			}
			mode = argv[++i];
			if (strcmp(mode, "copy") && strcmp(mode, "dmabuf")) {
				fprintf(stderr, "--npu-input 只支持 copy 或 dmabuf\n");
				return 1;
			}
			g_npu_input_dmabuf = !strcmp(mode, "dmabuf");
		}
		else if (!strcmp(argv[i], "--max-events")) g_max_events = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--max-event-sec")) g_max_event_sec = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--cooldown")) g_cooldown_sec = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--disk-min-mb")) g_disk_min_mb = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--det-score")) g_det_score = (float)atof(argv[++i]);
		else if (!strcmp(argv[i], "--det-frames")) g_det_frames = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--detect-every")) {
			char *end;
			long value;
			errno = 0;
			value = strtol(argv[++i], &end, 10);
			if (errno || !*argv[i] || *end || value < 1 || value > 120) {
				fprintf(stderr, "--detect-every 取 1..120\n");
				return 1;
			}
			g_det_every = (unsigned)value;
		}
		else if (!strcmp(argv[i], "--obj-thresh")) g_obj_thresh = (float)atof(argv[++i]);
		else if (!strcmp(argv[i], "--rga-size")) sscanf(argv[++i], "%dx%d", &g_rga_w, &g_rga_h);
		else if (!strcmp(argv[i], "--osd")) g_osd = 1;
		else if (!strcmp(argv[i], "--no-osd")) g_osd = 0;
		else if (!strcmp(argv[i], "--rtsp")) {
			/* 省略 PORT 时用默认端口 8554; 0 显式关闭 */
			if (i + 1 < argc && argv[i + 1][0] != '-')
				g_rtsp_port = atoi(argv[++i]);
			else
				g_rtsp_port = 8554;
		}
		else if (!strcmp(argv[i], "--rtsp-ring")) rtsp_hub_set_ring_depth(atoi(argv[++i]));
		else if (!strcmp(argv[i], "--rtsp-ring-mb")) rtsp_hub_set_ring_mb(atoi(argv[++i]));
		else if (!strcmp(argv[i], "--rtsp-clients")) rtsp_hub_set_max_clients(atoi(argv[++i]));
		else if (!strcmp(argv[i], "--rtsp-deadline-s")) rtsp_hub_set_deadline(atoi(argv[++i]));
		else if (!strcmp(argv[i], "--ts-offset")) rtsp_hub_set_ts_offset((uint32_t)strtoul(argv[++i], NULL, 0));
		else if (!strcmp(argv[i], "--rtp-trace")) rtsp_hub_set_trace_path(argv[++i]);
		else if (!strcmp(argv[i], "--recover")) {
			g_recover = atoi(argv[++i]);
			if (g_recover < 0)
				g_recover = 0;
			if (g_recover > 100)
				g_recover = 100;
		}
		else if (!strcmp(argv[i], "--fault-sim")) {
			if (parse_fault_sim(argv[++i]) < 0) {
				fprintf(stderr, "--fault-sim 只支持 dqbuf:N[,N...] (N>0)\n");
				return 1;
			}
		}
#ifdef ENTRANCE_NEXT
		else {
			fprintf(stderr, "unknown option: %s\n", argv[i]);
			return 1;
		}
#endif
	}
	if (g_side_dev && (g_detect_pipeline || !strcmp(dev,g_side_dev))) return 1;
	if (g_side_contiguous && !g_side_dev) { fprintf(stderr, "contiguous scan requires selfpath\n"); return 1; }
	if (g_side_poll && !g_side_dev) { fprintf(stderr, "result poll requires selfpath\n"); return 1; }
	if (g_side_dev) fprintf(stderr, "selfpath result wait=%s\n", g_side_poll ? "joint" : "frame");
#if defined(ENTRANCE_NEXT) && defined(HAVE_RGA) && defined(HAVE_RKNN)
	if (side.mode!=SIDE_FIFO && !g_side_dev) return 1;
	side_cfg = (struct side_config){g_side_dev,g_model,g_det_score,g_obj_thresh,
		g_side_contiguous,g_side_poll,side_apply,dp_reset_streak};
#endif
	if ((g_detect_pipeline || g_side_dev) && (!g_detect || !g_npu_input_dmabuf || g_det_every != 1 || g_trig_path)) {
		fprintf(stderr, "pipeline requires detect, NPU dmabuf, every=1 and no manual trigger\n"); return 1;
	}
#if !defined(HAVE_RGA) || !defined(HAVE_RKNN)
	if (g_detect_pipeline) { fprintf(stderr, "pipeline requires RGA/RKNN\n"); return 1; }
#endif
	if (g_npu_input_dmabuf && !g_detect) {
		fprintf(stderr, "--npu-input dmabuf 需要 --detect\n");
		return 1;
	}
#if !defined(HAVE_RGA) || !defined(HAVE_RKNN)
	if (g_npu_input_dmabuf) {
		fprintf(stderr, "--npu-input dmabuf 需要 RGA 和 RKNN\n");
		return 1;
	}
#endif
	if (g_rtsp_port < 0 || g_rtsp_port > 65535) {
		fprintf(stderr, "--rtsp 取值 0..65535 (0=关闭)\n");
		return 1;
	}
	if (pre_sec < 0 || post_sec < 0 || fps < 1 || fps > 120 || gop < 0) {
		fprintf(stderr, "预录/后录必须非负，fps 取 1..120，gop 必须非负\n");
		return 1;
	}
	if (!gop)
		gop = fps;
	g_pre_seconds = pre_sec;
	g_post_seconds = post_sec;
#ifdef ENTRANCE_NEXT
	if (!event_prefix_ok(out)) {
		fprintf(stderr, "invalid or too long event path\n");
		return 1;
	}
	if (!g_pipeline_selfcheck && start_volume(out)) {
		fprintf(stderr, "recording volume preflight failed\n");
		return 1;
	}
#endif
	if (g_frame_metrics_path) {
		if (evm_open(&g_frame_metrics, g_frame_metrics_path) < 0) {
			perror("frame metrics");
			return 1;
		}
		if (atexit(frame_metrics_exit)) {
			frame_metrics_exit();
			return 1;
		}
	}

	/* Experimental async mode attributes events to accepted detector results. */
	signal(SIGUSR1, (g_detect_pipeline || g_side_dev) ? SIG_IGN : on_sig);
	{	/* SIGTERM 用不带 SA_RESTART 的 sigaction:
		 * 否则阻塞的 DQBUF 会被内核自动重启, 收不到 EINTR, 无法及时退出 */
		struct sigaction sa;

		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = on_term;
		sigemptyset(&sa.sa_mask);
		sa.sa_flags = 0;
		sigaction(SIGTERM, &sa, NULL);
		sigaction(SIGINT, &sa, NULL);
	}
#ifdef ENTRANCE_NEXT
	const uint64_t origin_ns = ep_now();
	t0_ms = (double)origin_ns / 1000000.0;
#else
	t0_ms = now_ms(CLOCK_MONOTONIC);
#endif
	t_start = t0_ms;
#ifdef ENTRANCE_NEXT
	events.preroll_unready_since = t_start;
#else
	preroll_unready_since = t_start;
#endif

#if defined(HAVE_RGA) && defined(HAVE_RKNN)
	if (g_side_dev && g_frame_metrics_path) {
#ifdef ENTRANCE_NEXT
		if (selfpath_log(&side,g_frame_metrics_path)) return 1;
#else
		char *path = NULL;
		if (asprintf(&path,"%s.side.csv",g_frame_metrics_path)<0) return 1;
		side.log = evm_exclusive(path); free(path);
		if (!side.log) return 1;
		setvbuf(side.log,NULL,_IOLBF,0);
		fputs("generation,packet_generation,driver_seq,stamp_ns,epoch,frame_seq,apply_ns,hit,score,result,ready_ns\n",side.log);
#endif
	}
	if (g_pipeline_selfcheck) {
		int check;
#ifdef ENTRANCE_NEXT
		if (open_detector()) return 1;
		check = dp_selfcheck(); app_release(); return check ? 1 : 0;
#else
		if (rga_init() || npu_init()) { app_release(); return 1; }
		rga_to_rgb(); check = dp_selfcheck(); app_release(); return check ? 1 : 0;
#endif
	}
#endif
#ifdef ENTRANCE_NEXT
	if (volume_monitor(&g_volume)) {
		fprintf(stderr, "recording volume monitor failed\n");
		return 1;
	}
	progress_guard_init(&g_progress);
	if (channel_open(&monitor)) {
		fprintf(stderr,"invalid progress channel\n");
		return 1;
	}
	report_progress(STARTING);
#endif
	if (cap_open(dev, w, h, 4) < 0)
		return 1;
	/* 分辨率以 S_FMT 回填为准(驱动可能改), stride 同理 */
	w = (int)cap.w;
	h = (int)cap.h;
	if (enc_init(w, h, (int)cap.stride, kbps, fps, gop) < 0) {
		cap_release();
		enc_release();
		return 1;
	}
#ifdef HAVE_RGA
	if (g_detect && !g_side_dev) {
#ifdef ENTRANCE_NEXT
		if (open_detector()) return 1;
		if (g_detect_pipeline && dp_start()) { app_release(); return 1; }
#else
		if (rga_init() < 0) {
			app_release();
			return 1;
		}
#ifdef HAVE_RKNN
		if (npu_init() < 0) {
			app_release();
			return 1;
		}
		rga_to_rgb();
		if (g_detect_pipeline && dp_start()) { app_release(); return 1; }
#endif
#endif
	}
#endif
#ifndef ENTRANCE_NEXT
	{	/* 输出名加时间戳: 长跑/多次启动不会覆盖同名文件 */
		time_t now_t = time(NULL);
		struct tm tmv;
		char tstr[32];

		localtime_r(&now_t, &tmv);
		strftime(tstr, sizeof(tstr), "%Y%m%d-%H%M%S", &tmv);
		snprintf(g_outbuf, sizeof(g_outbuf), "%s_%s", out, tstr);
		out = g_outbuf;
		/* 事件前缀必须带运行时间戳: 否则两次运行都写 PREFIX-01.h264,
		 * 第二次 fopen("wb") 直接覆盖第一次的事件(285923c 说明里声称
		 * 做了, 实际漏了 —— 板上 /root/ev/s5-01.part 即证据)。 */
		snprintf(g_out_base, sizeof(g_out_base), "%.*s",
			 (int)sizeof(g_out_base) - 1, out);
		/* S4: 水位量测目录 = 输出前缀的目录部分(无目录则用 /) */
		{
			const char *slash = strrchr(g_out_base, '/');
			size_t n = slash ? (size_t)(slash - g_out_base) : 0;

			if (n > 0 && n + 1 < sizeof(g_disk_dir)) {
				memcpy(g_disk_dir, g_out_base, n);
				g_disk_dir[n] = '\0';
			} else {
				snprintf(g_disk_dir, sizeof(g_disk_dir), "%s",
					 slash ? "/" : ".");
			}
		}
	}
#endif
	printf(">>> 采集 %s %dx%d,pre=%ds post=%ds ring=%zuMB 编码标称fps=%d gop=%d\n",
	       dev, w, h, pre_sec, post_sec, ring_limit >> 20, fps, gop);
	printf(">>> 编码输入模式=%s\n", g_input_dmabuf ? "dmabuf" : "copy");
	if (g_detect)
		printf(">>> 检测间隔=%u 采集帧; 连续命中按检测帧计数\n", g_det_every);
	if (g_osd)
		printf(">>> OSD 开启: #<seq> + t mm:ss.mmm @左上角(4px, sc=2), stride=%u\n",
		       cap.stride);

	/* 采集/编码初始化都成功后再起线程: 失败路径直接 return, 不需要 join */
	if (pkb_start(0) != 0) {
		app_release();
		return 1;
	}
	/* RTSP is required when requested. */
	if (g_rtsp_port > 0) {
		signal(SIGPIPE, SIG_IGN);
		if (rtsp_start(g_rtsp_port) < 0) {
			fprintf(stderr, ">>> RTSP 启动失败(端口 %d 被占?)\n",
				g_rtsp_port);
			pkb_stop();
			app_release();
			return 1;
		}
	}

#ifdef ENTRANCE_NEXT
	if (sw_start(&g_writer,g_volume.fd,SW_BYTES,SW_PACKETS)) {
		fprintf(stderr,"segment writer start failed\n");
		pkb_set_stop(); rtsp_stop(); pkb_stop();
		app_release(); volume_close(&g_volume);
		return 1;
	}
#endif
	for (;;) {
		struct v4l2_buffer b;
		struct v4l2_plane pl;
		struct pollfd inputs[2] = {{ .fd = cap.fd, .events = POLLIN }, { .fd = -1, .events = POLLIN }};
		MppFrame frame = NULL;
		MppPacket pkt = NULL;
		MppBuffer encoder_buffer;
		int input_fd = -1;
		double ts, cap_ms, t_stage = 0, t_rga = 0, t_npu = 0;
		RK_S64 frame_pts;
		struct evm_row *metrics_row = NULL;
		uint64_t source_dq_ns;
#ifdef ENTRANCE_NEXT
		uint64_t media_ns;
#endif

		if (g_stop)
			break;
#if defined(HAVE_RKNN) && defined(HAVE_RGA)
		if (g_detect_pipeline && dp_drain()) { end_reason = "detection_error"; rc = 1; break; }
#endif
		/* A blocked camera must not hide a writer failure indefinitely. */
#ifdef ENTRANCE_NEXT
		writer_receipts();
		monitor.latest.preroll_ready=events.pre_ready && !g_wait_for_key;
		report_progress(CAPTURING);
		if (!ev_active() && g_wait_for_key) {
			discard_preroll();
			events.pre_ready=0;
			events.preroll_unready_since=now_ms(CLOCK_MONOTONIC);
			g_wait_for_key=0;
		}
#else
		if (g_ev_werr || evw_queue_failed(&g_ev_queue)) {
			fprintf(stderr, ">>> 事件写入器失败\n");
			end_reason = "write_error";
			rc = 1;
			break;
		}
#endif
		{
			nfds_t count = 1;
#if defined(HAVE_RKNN) && defined(HAVE_RGA)
			if (g_side_poll && side.fd >= 0 && !side.pending) {
				inputs[1].fd = side.fd;
				count = 2;
			}
#endif
#ifdef ENTRANCE_NEXT
			int side_due;
			enum main_wait status = wait_capture(inputs, count, &side_due);
			if (status == WAIT_STOP)
				break;
			if (status == WAIT_FAULT)
				goto link_fault;
#if defined(HAVE_RKNN) && defined(HAVE_RGA)
			if (g_side_poll && side_due && side.pid > 0) {
				side_tick();
				g_side_available = side.online;
			}
#endif
			if (status == WAIT_AGAIN)
				continue;
#else
			int pr = poll(inputs, count, 200);
			if (pr < 0 && errno == EINTR)
				continue;
			if (pr < 0 || (inputs[0].revents & (POLLERR | POLLHUP | POLLNVAL))) {
				if (pr < 0)
					perror("capture poll");
				else
					fprintf(stderr, ">>> capture poll revents=0x%x\n", inputs[0].revents);
				goto link_fault;
			}
#if defined(HAVE_RKNN) && defined(HAVE_RGA)
			if (g_side_poll && (inputs[1].revents || (!pr && side.pid > 0))) {
				side_tick();
				g_side_available = side.online;
			}
#endif
			if (!(inputs[0].revents & POLLIN))
				continue;
#endif
		}
		memset(&pl, 0, sizeof(pl));
		memset(&b, 0, sizeof(b));
		b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
		b.memory = g_input_dmabuf ? V4L2_MEMORY_DMABUF : V4L2_MEMORY_MMAP;
		b.length = 1;
		b.m.planes = &pl;
		if (fault_sim_dqbuf() < 0 || capture_dq(&b) < 0) {
			if (g_stop)
				break;	/* SIGTERM: 不再重试, 尽快退出 */
			if (errno == EINTR || errno == EAGAIN)
				continue;
			perror("DQBUF");
			goto link_fault;
		}
		source_dq_ns = ep_now();
		if (g_frame_metrics.enabled)
			metrics_row = evm_begin(&g_frame_metrics, seq, b.sequence,
				b.index, b.flags,
				(uint64_t)b.timestamp.tv_sec * UINT64_C(1000000000) +
				(uint64_t)b.timestamp.tv_usec * 1000, g_input_dmabuf);
		if (b.index >= (unsigned)cap.nbufs || !cap.map[b.index]) {
			fprintf(stderr, ">>> DQBUF 返回无效缓冲区索引 %u\n", b.index);
			end_reason = "capture_buffer_error";
			rc = 1;
			break;
		}
#ifdef ENTRANCE_NEXT
		if (capture_take(&cap, &b, 0)) {
			fprintf(stderr, ">>> invalid main capture layout index=%u bytes=%u\n",
				b.index, pl.bytesused);
			end_reason = "capture_buffer_error";
			rc = 1;
			break;
		}
#endif
		if (g_input_dmabuf) {
#ifndef ENTRANCE_NEXT
			if ((b.flags & V4L2_BUF_FLAG_ERROR) || pl.data_offset ||
			    pl.bytesused < (size_t)cap.stride * cap.h * 3 / 2) {
				fprintf(stderr, ">>> 共享输入帧错误或长度不足\n");
				end_reason = "capture_buffer_error";
				rc = 1;
				break;
			}
#endif
			input_fd = mpp_buffer_get_fd(cap.input[b.index]);
			if (input_fd < 0) {
				fprintf(stderr, ">>> 共享输入 DMA-BUF fd 无效\n");
				end_reason = "capture_buffer_error";
				rc = 1;
				break;
			}
		}
		ts = now_ms(CLOCK_MONOTONIC);
		{
			/* V4L2 驱动时间标签: 取样位置须核对 TSTAMP_SRC 和 BSP，
			 * 不能仅凭 MONOTONIC 就认定是曝光/采集完成时刻。
			 * MONOTONIC flag 表示可与用户态 CLOCK_MONOTONIC 比较；
			 * 驱动没给(时间戳为 0/非 MONOTONIC)则退化为 DQBUF 时刻,
			 * 口径由首帧打印的 flags 与 json 的 cap_ms 诚实标明。 */
			double vb2_ms = (double)b.timestamp.tv_sec * 1000.0 +
					(double)b.timestamp.tv_usec / 1000.0;
			int flags = (int)(b.flags & V4L2_BUF_FLAG_TIMESTAMP_MASK);

			int source = vb2_ms > 0 && flags == V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;

			if (g_ts_flags < 0) {
				g_ts_flags = source;
				if (source)
					printf(">>> vb2 ts = MONOTONIC(驱动时间标签，与 DQBUF 同钟源，取样位置另核对)\n");
				else
					printf(">>> vb2 ts flags=0x%x(非 MONOTONIC, cap 退化为 DQBUF 时刻)\n",
					       flags);
				fflush(stdout);
			}
			if (source != g_ts_flags) {
				fprintf(stderr, ">>> 采集时间戳来源改变，停止本次运行\n");
				end_reason = "timestamp_source_changed";
				rc = 1;
				break;
			}
#ifdef ENTRANCE_NEXT
			uint64_t stamp_ns = source ?
				(uint64_t)b.timestamp.tv_sec * UINT64_C(1000000000) +
				(uint64_t)b.timestamp.tv_usec * 1000 : source_dq_ns;
			if (stamp_ns < origin_ns) {
				end_reason = "timestamp_discontinuity";
				rc = 1;
				break;
			}
			media_ns = stamp_ns - origin_ns;
			cap_ms = (double)media_ns / 1000000.0;
#else
			if (!source)
				cap_ms = ts - t0_ms;
			else
				cap_ms = vb2_ms - t0_ms;
#endif
		}
		if (cap_ms < 0 || (previous_cap_ms >= 0 && cap_ms < previous_cap_ms)) {
			fprintf(stderr, ">>> 采集时间戳不连续，停止本次运行\n");
			end_reason = "timestamp_discontinuity";
			rc = 1;
			break;
		}
		previous_cap_ms = cap_ms;
#ifdef ENTRANCE_NEXT
		progress_guard_on_dq(&g_progress, source_dq_ns);
		if (monitor.latest.dq_ns && monitor.latest.epoch==g_capture_epoch &&
		    b.sequence!=monitor.latest.driver_seq+1u) ++monitor.latest.gaps;
		monitor.latest.dq_ns=source_dq_ns;
		monitor.latest.driver_seq=b.sequence;
#else
		/* 恢复后连采 30 帧才算链路稳定, 复位"同一故障链"的尝试计数 */
		if (unstable >= 0 && ++unstable >= RECOVER_STABLE_FRAMES) {
			unstable = -1;
			recover_used = 0;
			printf(">>> 链路稳定 %d 帧, 恢复计数复位\n",
			       RECOVER_STABLE_FRAMES);
			fflush(stdout);
		}
#endif
		/* 帧序号在这里 +1: 一次 DQBUF = 一个源帧。编码器一帧可能吐出
		 * 多个包(SPS/PPS 单独成包等), 但包循环里只读 frame_seq, 所以
		 * OSD 的 # 与 .json 的 seq 永远按源帧递增, 不会被包数带偏。 */
		frame_seq = seq++;
#if defined(HAVE_RGA) && defined(HAVE_RKNN)
		if (g_side_dev) {
#ifdef ENTRANCE_NEXT
			match_main(&side.match, (struct main_sample){g_capture_epoch,frame_seq,b.sequence,
				g_ts_flags == 1 ? (uint64_t)b.timestamp.tv_sec*1000000000+b.timestamp.tv_usec*1000ULL : 0});
#else
			unsigned slot = b.sequence % 16;
			side.latest_slot = slot;
			side.history[slot].job = (struct ep_job){g_capture_epoch,frame_seq,b.sequence,source_dq_ns,cap_ms};
			side.history[slot].stamp = g_ts_flags == 1 ? (uint64_t)b.timestamp.tv_sec*1000000000+b.timestamp.tv_usec*1000ULL : 0;
#endif
		}
#endif
		/* 阶段计时: t_stage 从"送 RGA"起算, 编码段在取包循环结束后补上 */
#ifdef ENTRANCE_NEXT
		const uint32_t captured_driver = b.sequence;
#endif
		t_stage = now_ms(CLOCK_MONOTONIC);
#ifdef ENTRANCE_NEXT
		if (g_detect && !g_side_dev && frame_seq % g_det_every == 0 &&
		    process_detection(&b,input_fd,frame_seq,source_dq_ns,cap_ms,&t_stage,&t_rga,&t_npu)) {
			dp_reset_streak();
			end_reason = "detection_error";
			rc = 1;
			break;
		}
#else
#ifdef HAVE_RGA
#ifdef HAVE_RKNN
		if (g_detect && !g_side_dev && frame_seq % g_det_every == 0) {
			int slot = -1, rga_rc;
			if (g_detect_pipeline) {
				g_dp_eligible++; slot = ep_reserve(&g_dp);
				if (slot < 0) { end_reason = "detection_error"; rc = 1; break; }
			}
			rga_rc = rga_scale_to(cap.map[b.index], w, h, cap.stride, input_fd,
			                          g_detect_pipeline ? g_dp_mem[slot] : g_npu_rgb_mem);
			t_rga = now_ms(CLOCK_MONOTONIC) - t_stage;
			t_stage += t_rga;
			if (!rga_rc && g_detect_pipeline) {
				struct ep_job job = {0};
				job.epoch = g_capture_epoch; job.seq = frame_seq;
				job.driver_seq = b.sequence; job.dq_ns = source_dq_ns; job.media_ms = cap_ms;
				rga_rc = ep_submit(&g_dp, slot, &job);
			}
			if (rga_rc != 0 || (!g_detect_pipeline && npu_run(g_rgb) != 0)) {
				g_streak = 0;
				g_det_announced = 0;
				g_trigger = 0;
				end_reason = "detection_error";
				rc = 1;
				break;
			}
			t_npu = g_detect_pipeline ? 0 : now_ms(CLOCK_MONOTONIC) - t_stage;
			t_stage += t_npu;
		}
#else
		if (g_detect) {
			rga_scale_to(cap.map[b.index], w, h, cap.stride, input_fd, NULL);
			t_rga = now_ms(CLOCK_MONOTONIC) - t_stage;
			t_stage += t_rga;
		}
#endif
#endif
#endif
		encoder_buffer = g_input_dmabuf ? cap.input[b.index] : g_fbuf;
		if (!encoder_buffer || !mpp_buffer_get_ptr(encoder_buffer)) {
			fprintf(stderr, ">>> 编码输入缓冲映射失败\n");
			end_reason = "encoding_buffer_error";
			rc = 1;
			break;
		}
		if (!g_input_dmabuf) {
			memcpy(mpp_buffer_get_ptr(encoder_buffer), cap.map[b.index],
			       (size_t)cap.stride * h * 3 / 2);
			g_input_copy_bytes += (size_t)cap.stride * h * 3 / 2;
		}
		/* OSD 画在编码输入缓冲(最终被编码的那块内存)上, 必须在 encode_put_frame 之前 */
		if (g_osd) {
			if (g_input_dmabuf &&
			    shared_cpu_sync(input_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW) < 0) {
				perror("DMA_BUF_SYNC_START");
				end_reason = "input_sync_error";
				rc = 1;
				break;
			}
			g_osd_seq = frame_seq;	/* 与 .json 的 seq/frame_seq 同源 */
			/* 时间标签用 vb2 采集时刻(口径统一), 首帧 ≈ 0 */
			g_osd_ms = cap_ms;
			draw_osd(mpp_buffer_get_ptr(encoder_buffer), (int)cap.stride, w, h);
			if (g_input_dmabuf &&
			    shared_cpu_sync(input_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW) < 0) {
				perror("DMA_BUF_SYNC_END");
				end_reason = "input_sync_error";
				rc = 1;
				break;
			}
		}
#ifdef ENTRANCE_NEXT
		if (!g_input_dmabuf) {
			if (capture_requeue(&cap, &b)) {
				if (g_stop) break;
				perror("QBUF");
				goto link_fault;
			}
			evm_qbuf(metrics_row);
		}
		frame_pts = (RK_S64)(cap_ms * 1000.0) + 1;
		if (encoder_prepare(&encoder, encoder_buffer, frame_pts, &frame)) {
			fprintf(stderr, ">>> 编码输入准备失败\n");
			end_reason = "encoding_frame_error";
			rc = 1;
			break;
		}
		if (g_input_dmabuf && frame_handoff(&cap.slots[b.index], b.sequence)) {
			mpp_frame_deinit(&frame);
			end_reason = "input_handoff_error";
			rc = 1;
			break;
		}
#else
		if (!g_input_dmabuf && xioctl(cap.fd, VIDIOC_QBUF, &b) < 0) {
			if (g_stop)
				break;
			perror("QBUF");
			goto link_fault;
		}
		if (!g_input_dmabuf)
			evm_qbuf(metrics_row);

		if (mpp_frame_init(&frame) != MPP_OK || !frame) {
			fprintf(stderr, ">>> 编码帧分配失败\n");
			end_reason = "encoding_frame_error";
			rc = 1;
			break;
		}
		mpp_frame_set_width(frame, w);
		mpp_frame_set_height(frame, h);
		mpp_frame_set_hor_stride(frame, (int)cap.stride);
		mpp_frame_set_ver_stride(frame, h);
		mpp_frame_set_fmt(frame, MPP_FMT_YUV420SP);
		mpp_frame_set_buffer(frame, encoder_buffer);
		frame_pts = (RK_S64)(cap_ms * 1000.0) + 1;
		mpp_frame_set_pts(frame, frame_pts);
#endif
		if ((g_input_dmabuf ? shared_submit(frame) :
		     g_mpi->encode_put_frame(g_ctx, frame)) != MPP_OK) {
			if (!g_input_dmabuf || g_shared_frame != frame)
				mpp_frame_deinit(&frame);
			fprintf(stderr, ">>> encode_put_frame 失败\n");
			end_reason = "encoding_error";
			rc = 1;
			break;
		}
		if (!g_input_dmabuf)
			mpp_frame_deinit(&frame);

		{
			unsigned pkn = 0;	/* 帧内包序号, 只用于 json 的 pkt */
			int enc_fault = 0;
			int frame_complete = 0;

			for (;;) {
				MPP_RET er = g_input_dmabuf ? shared_get_packet(&pkt) :
					g_mpi->encode_get_packet(g_ctx, &pkt);
				void *pos;
				size_t len;
				unsigned char *copy;
				int isk, nal_flags, last_packet;

				if (er != MPP_OK) {
					fprintf(stderr,
						">>> encode_get_packet 失败 ret=%d\n",
						(int)er);
					enc_fault = 1;
					break;
				}
				if (!pkt) {
					fprintf(stderr, ">>> 编码帧未在超时内完成\n");
					enc_fault = 1;
					break;
				}
				last_packet = !mpp_packet_is_partition(pkt) || mpp_packet_is_eoi(pkt);
				if (mpp_packet_get_pts(pkt) != frame_pts) {
					fprintf(stderr, ">>> 编码包 PTS 与输入帧不匹配\n");
					mpp_packet_deinit(&pkt);
					enc_fault = 1;
					break;
				}
				pos = mpp_packet_get_pos(pkt);
				len = mpp_packet_get_length(pkt);
				if (len == 0) {
					mpp_packet_deinit(&pkt);
					if (last_packet) {
						enc_fault = 1;
						break;
					}
					continue;
				}
#ifdef ENTRANCE_NEXT
				if (!pos || !batch_fits(&pending_frame,ring_limit,len) || !(copy = malloc(len))) {
#else
				if (len > INT_MAX || !(copy = malloc(len))) {
#endif
					fprintf(stderr, ">>> 编码包分配失败或过大: %zu\n", len);
					mpp_packet_deinit(&pkt);
					end_reason = "packet_memory_error";
					rc = 1;
					break;
				}
#ifdef ENTRANCE_NEXT
				struct rec packet = {.data=copy, .len=(int)len, .seq=frame_seq,
					.pkt=pkn, .epoch=g_capture_epoch,
					.driver_seq=captured_driver, .media_ns=media_ns};
				if (rec_copy(&packet,pos)) {
					free(copy);
					mpp_packet_deinit(&pkt);
					sw_abort(&g_writer, EIO);
					end_reason="integrity_error";
					rc=1;
					break;
				}
#else
				memcpy(copy, pos, len);
#endif
				nal_flags = h264_packet_flags(copy, (int)len);
				isk = !!(nal_flags & 1);
#ifndef ENTRANCE_NEXT
				/* SPS/PPS may also arrive in a packet without an IDR. */
				rtsp_scan_nals(copy, (int)len);
#endif
				/* seq 只读: 同一帧的所有包共用 frame_seq */
#ifdef ENTRANCE_NEXT
				packet.key=!!(nal_flags & 8);
				if (stage_packet(&pending_frame,ring_limit,packet,isk))
#else
				if (ring_push(copy, (int)len, frame_seq, pkn, !!(nal_flags & 8),
					      cap_ms) != 0)
#endif
				{
					fprintf(stderr, ">>> 编码包无法放入录像环: %zu\n", len);
					free(copy);
					mpp_packet_deinit(&pkt);
					end_reason = "ring_capacity_error";
					rc = 1;
					break;
				}
				/* 同一包的副本进投递环; malloc/memcpy 后立即返回,
				 * 与录像环完全独立, 环满由 pkb_push 丢最旧 */
#ifndef ENTRANCE_NEXT
				pkb_push(copy, (int)len, frame_seq, isk, cap_ms);
#endif
				pkn++;
				mpp_packet_deinit(&pkt);
#ifndef ENTRANCE_NEXT
				if (g_ev_werr) {
					end_reason = "write_error";
					rc = 1;
					break;
				}
#endif
				if (last_packet) {
					frame_complete = 1;
					break;
				}
			}
			if (enc_fault || (!frame_complete && !rc)) {
				end_reason = "encode_error";
				rc = 1;
			}
			if (rc) {
#ifdef ENTRANCE_NEXT
				drop_batch(&pending_frame);
#endif
				break;
			}
		}
		evm_encoded(metrics_row);
#ifdef ENTRANCE_NEXT
		const struct dispatch_target target = {media_io,&g_frame_metrics,push_recording_packet};
		enum frame_finish finished = finish_batch(&pending_frame,&target,g_capture_epoch,
		                                         &b,encoder_buffer,frame_pts,fps,metrics_row);
		if (finished == FINISH_QBUF) {
			if (g_stop) break;
			goto link_fault;
		}
		if (finished != FINISH_OK) {
			end_reason = finished == FINISH_INPUT ? "input_return_error" : "write_error";
			rc = 1;
			break;
		}
#else
		if (g_input_dmabuf) {
			if (shared_return_input(encoder_buffer, frame_pts) < 0) {
				fprintf(stderr, ">>> MPP 输入归还不匹配或超时\n");
				end_reason = "input_return_error";
				rc = 1;
				break;
			}
			evm_input_returned(metrics_row);
			frame = NULL;
			pl.m.fd = input_fd;
			pl.length = (unsigned)cap.len[b.index];
			if (xioctl(cap.fd, VIDIOC_QBUF, &b) < 0) {
				if (g_stop)
					break;
				perror("QBUF shared");
				goto link_fault;
			}
			evm_qbuf(metrics_row);
		}
		evm_completed(&g_frame_metrics, metrics_row);
#endif
#ifdef ENTRANCE_NEXT
		if (progress_guard_on_complete(&g_progress, ep_now()) && recover_used) {
			fprintf(stderr, "capture stable epoch=%u completed=%u reset_budget=%d\n",
				g_capture_epoch, g_progress.completed, recover_used);
			recover_used = 0;
		}
		++monitor.latest.completed;
		monitor.latest.complete_ns=g_progress.last_complete_ns;
#endif
#if defined(HAVE_RKNN) && defined(HAVE_RGA)
		if (g_side_dev) { side_tick(); g_side_available = side.online; }
		if (g_detect_pipeline && dp_drain()) { end_reason = "detection_error"; rc = 1; break; }
#endif

		/* 阶段耗时累计(仅 --detect): 编码段 = 拷入缓冲 + OSD + 送帧到取包 */
		if (g_detect && !g_side_dev) {
			g_t_rga += t_rga;
			g_t_npu += t_npu;
			g_t_enc += now_ms(CLOCK_MONOTONIC) - t_stage;
			g_t_frames++;
			if (ts - t_start >= g_t_next_ms) {
				stage_report();
				g_t_next_ms += 5000.0;
			}
		}

		/* S4/H1: 投递环收支与聚合日志移入 hub(自带节拍), 主循环只轮询 */
		rtsp_hub_poll_reports(ts - t_start);

#ifdef ENTRANCE_NEXT
		enum tick_result step = event_tick(&events, frame_seq, pre_sec, post_sec, ep_now());
		if (step == TICK_ERROR) {
			end_reason = events.end_reason;
			rc = 1;
			break;
		}
		if (step == TICK_MAX) reached_max = 1;
		if (step != TICK_OK) break;
		continue;

link_fault:
#else
		if (ring_cnt > 0 &&
		    ring_preroll_start(ring_at(ring_cnt - 1)->ts_ms, pre_sec) >= 0) {
			if (!pre_ready)
				pre_ready = 1;
			if (preroll_unready_since > 0) {
				printf(">>> 预录就绪: 已覆盖 %d 秒并包含起始 IDR\n", pre_sec);
				preroll_unready_since = 0;
			}
		} else {
			if (pre_ready) {
				pre_ready = 0;
				preroll_unready_since = ts;
			}
			if (ts - preroll_unready_since >= warmup_timeout_ms) {
				fprintf(stderr, ">>> 预录等待超时，检查 IDR、预录时长和环容量\n");
				end_reason = "preroll_timeout";
				rc = 1;
				break;
			}
		}

		/* ---------------- 事件状态机(docs/37 §3.1/§3.2) ----------------
		 * 每帧顺序: ①分段 ②触发开新事件 ③目标离场收尾。
		 * 三块共享 g_ev_fp/trig_seq/trig_ts 一组状态, 且都以"事件是否
		 * 在写"为门, 互斥, 不会同帧打架。事件进行中的后续命中只刷
		 * g_last_detect_ms(检测回调内), 不再重进触发块 —— 旧实现每帧
		 * 无条件 evw_open, 无触发时也会开幽灵事件(板上"镜头无人连录
		 * 5 段"就是它), 且会覆盖 trig_seq/trig_ts。 */

		/* ① 分段: 事件在写 + 配额 > 0 + 媒体跨度到点 + ring 尾是 IDR。
		 * 段边界必须落在 IDR 上, 段文件才能独立解码; 因此实际段时长会
		 * 略超 --max-event-sec(最多一个 GOP)。 */
		if (g_ev_fp != NULL && g_max_event_sec > 0 &&
		    g_ev_last_ts - g_ev_first_ts >=
				(double)g_max_event_sec * 1000.0 &&
		    ring_cnt > 0 && ring_at(ring_cnt - 1)->key) {
			int alive = event_alive(post_sec);
			/* 目标仍在场 + 水位允许 -> 切段续录; 否则本次就是事件结束:
			 * 已离场用 target_left, 水位不足用 disk_low
			 * (max_duration 只是同时撞上的上限, 不是结束原因)。 */
			int disk_block = alive && !disk_allow();
			const char *reason = !alive ? (g_side_dev && !g_side_available ? "detection_unavailable" : "target_left")
			                   : disk_block ? "disk_low"
			                   : "max_duration";
			int keep = alive && !disk_block;

			if (evw_close(reason, trig_seq, trig_ts) != 0 || g_ev_werr) {
				fprintf(stderr, ">>> 分段收尾失败\n");
				rc = 1;
				break;
			}
			if (keep && evw_open_next(-1) != 0) {
				fprintf(stderr, ">>> 续段失败, 事件提前结束\n");
				end_reason = "event_open_error";
				rc = 1;
				break;
			}
			if (!keep) {
				evw_event_end(reason);	/* 唯一出口, 只收口一次 */
				if (g_max_events && g_events >= g_max_events) {
					reached_max = 1;
					break;
				}
				continue;	/* 事件已结束, 本帧不走 ②③ */
			}
			printf(">>> 分段 %u (event_id=%u, IDR 边界)\n",
			       g_ev_segment, g_ev_event_id);
		}

		/* ①b 事件内水位检查: 与是否分段无关 —— 默认 --max-event-sec 0
		 * (不分段)时, 进行中的长事件也必须能被低水位收尾, 否则磁盘照样
		 * 写满, 而防写满正是 S4 的全部意义。disk_allow() 自带 10 s 缓存,
		 * 每帧只是一次比较。 */
		if (g_ev_fp != NULL && !disk_allow()) {
			if (evw_close("disk_low", trig_seq, trig_ts) != 0 ||
			    g_ev_werr) {
				fprintf(stderr, ">>> 事件落盘失败\n");
				rc = 1;
				break;
			}
			evw_event_end("disk_low");
			if (g_max_events && g_events >= g_max_events) {
				reached_max = 1;
				break;
			}
			continue;
		}

		/* ② 触发: 信号 或 触发文件 mtime 变化 */
		if (!g_trigger && g_trig_path && stat(g_trig_path, &st) == 0 &&
		    st.st_mtime != trig_mtime) {
			trig_mtime = st.st_mtime;
			g_trigger = 1;
		}
		if (g_trigger && g_ev_fp == NULL) {
			/* S4: cooldown 期内不开新事件(目标在场判定照走, 只抑制
			 * 文件); 低水位同理 —— 两处都必须 continue 跳出触发块,
			 * 只清 g_trigger 不跳出会让块内后续照常开启事件。 */
			if (g_cooldown_until_ms > 0 &&
			    now_ms(CLOCK_MONOTONIC) < g_cooldown_until_ms) {
				g_trigger = 0;
				continue;
			} else if (g_cooldown_until_ms > 0) {
				g_cooldown_until_ms = 0;	/* 冷却结束 */
			}
			if (!disk_allow()) {
				g_trigger = 0;
				continue;	/* 低水位: 不开新事件, 检测统计照走 */
			}
			if (ring_cnt == 0 ||
			    (pre_i = ring_preroll_start(ring_at(ring_cnt - 1)->ts_ms,
							 pre_sec)) < 0) {
				fprintf(stderr, ">>> 预录尚未覆盖请求时长，拒绝本次触发\n");
				g_trigger = 0;
			} else {
				/* P6: 触发帧 = 本次循环 DQBUF 到的那一帧(检测/触发
				 * 文件/信号都在这一帧的循环里被看到); trig_ts 取该帧
				 * 的环形时间戳(与 json 的 ts_ms 同源), 前后窗口不错位。 */
				if (g_detect_pipeline || g_side_dev) { g_event_trigger_source = g_dp_trigger_source; g_event_trigger_applied_ns = g_dp_trigger_applied_ns; }
#if defined(HAVE_RKNN) && defined(HAVE_RGA)
				if (g_side_dev) g_event_side_generation = side.generation;
#endif
				trig_seq = frame_seq;
				trig_ts = ring_cnt > 0 ?
					  ring_at(ring_cnt - 1)->ts_ms : ts - t_start;
				g_pre_seq = ring_at(pre_i)->seq;
				/* 触发即"目标在场"锚点: 手动触发模式没有检测命中
				 * 刷新 g_last_detect_ms, 事件靠它 + post 窗口收尾 */
				g_last_detect_ms = now_ms(CLOCK_MONOTONIC);
				printf(">>> 触发 seq=%u ts=%.1fms -> pre_i=%d "
				       "pre_seq=%u (ring_cnt=%d head=%d pushed=%lu)\n",
				       trig_seq, trig_ts, pre_i, g_pre_seq,
				       ring_cnt, ring_head, g_pushed);
				if (evw_open_new(pre_i) == 0) {
					fprintf(stderr,
						"[evw] open event_id=%u last_pkts=%lu "
						"pushed=%lu\n",
						g_ev_event_id, g_ev_last_pkts,
						g_pushed);
				} else {
					fprintf(stderr,
						">>> 事件写入器打开失败, 事件放弃\n");
					end_reason = "event_open_error";
					rc = 1;
					break;
				}
				/* 触发已消费(成功或失败): 事件延长由
				 * last_detect_ms 判定, 与触发状态无关 */
				g_trigger = 0;
				pre_i = -1;
				g_pre_seq = 0;
			}
		}

		/* ③ 目标离场: 事件在写, 且最近命中/触发超出 post 窗口 -> 收尾。
		 * S1(docs/37 §3.1): 判据是"事件活跃 + 目标离场", 不是时间锚点;
		 * 检测漏帧不会把持续目标拆成碎事件。 */
		if (g_ev_fp != NULL && g_last_detect_ms > 0 &&
		    now_ms(CLOCK_MONOTONIC) - g_last_detect_ms > post_sec * 1000.0) {
			const char *reason = g_side_dev && !g_side_available ? "detection_unavailable" : "target_left";
			if (evw_close(reason, trig_seq, trig_ts) != 0 ||
			    g_ev_werr) {
				fprintf(stderr, ">>> 事件落盘失败\n");
				rc = 1;
				break;
			}
			/* S1(docs/37 §3.4): 不 ring_clear —— ring 照滚, 下一个
			 * 事件的 pre-roll 从这里取; g_streak 不清(目标仍在场时
			 * streak 已在增长, 清零会漏事件)。
			 * S4: 这里是 cooldown 唯一的置位点(target_left 收尾)。 */
			evw_event_end(reason);
			if (g_max_events && g_events >= g_max_events) {
				reached_max = 1;
				break;
			}
			continue;
		}
		continue;

link_fault:
#endif
		/* 采集链路故障: 只重建 V4L2, MPP 编码器与 RTSP 服务端不动 */
		{
			int used;
#ifdef ENTRANCE_NEXT
			if (g_stop)
				break;
			fprintf(stderr, "capture fault dev=%s epoch=%u next_seq=%u used=%d limit=%d\n",
				dev, g_capture_epoch, seq, recover_used, g_recover);
			report_progress(REOPENING);
			if (ev_active()) {
				int failed=sw_seal(&g_writer,"capture_fault",g_ev_coalesced);
				evw_event_end(failed ? "write_error" : "capture_fault");
				g_segment_failed=0;
				if (g_max_events && g_events >= g_max_events) {
					reached_max = 1;
					break;
				}
			}
#if defined(HAVE_RKNN) && defined(HAVE_RGA)
			if (g_side_dev) {
				side_stop();
				g_side_available = 0;
				if (side.pid > 0) {
					fprintf(stderr, "capture recovery blocked: selfpath still active\n");
					rc = 2;
					break;
				}
				match_begin(&side.match, side.generation, ep_now());
			}
			if (g_detect)
				dp_reset_streak();
#endif
			g_dp_trigger_source = (struct ep_job){0};
			g_dp_trigger_applied_ns = 0;
			g_last_detect_ms = 0;
			g_streak = g_det_announced = g_new_episode = 0;
			g_trigger = 0;
			discard_preroll();
			events.pre_ready = 0;
			used = link_recover(dev, w, h, recover_used);
#else
#if defined(HAVE_RKNN) && defined(HAVE_RGA)
			if (g_side_dev) { side_retire(); g_side_available=0; }
#endif

			printf(">>> 链路故障, 开始恢复(上限 %d 次)\n", g_recover);
			fflush(stdout);
			/* 还没恢复成功就又坏 -> 沿用本轮剩余次数, 防无限重开 */
			used = link_recover(dev, w, h,
					    unstable >= 0 ? recover_used : 0);
#endif
			if (used < 0) {
				if (g_stop) {
					printf(">>> 恢复中止(SIGTERM)\n");
					fflush(stdout);
					break;	/* 走优雅退出, 不算链路失败 */
				}
				printf(">>> 恢复失败, 退出\n");
				fflush(stdout);
				rc = 2;
				break;
			}
			recover_used = used;
#ifdef ENTRANCE_NEXT
			events.preroll_unready_since = now_ms(CLOCK_MONOTONIC);
			++monitor.latest.recovery_count;
			fprintf(stderr, "capture reopened epoch=%u next_seq=%u used=%d stream_on_ns=%llu\n",
				g_capture_epoch, seq, used, (unsigned long long)g_progress.stream_on_ns);
#else
			unstable = 0;
#endif
			printf(">>> 恢复成功, 继续采集(frame_seq 从 %u 起)\n",
			       frame_seq);
			fflush(stdout);
		}
	}

	/* P9: 检测开启时收尾打一行三阶段均值(每 5 s 也打过), 作为
	 * "RGA+RKNN+编码三者串行 -> ~10 fps" 的可复核数字 */
#if defined(HAVE_RKNN) && defined(HAVE_RGA)
#ifdef ENTRANCE_NEXT
	if (g_side_dev && side_stop()) { rc=1; end_reason="worker_stop_error"; }
	/* Keep the observation file open across worker retirement/reopen. */
	if (side.log) { fclose(side.log); side.log = NULL; }
#else
	if (g_side_dev) side_stop();
#endif
	if (g_detect_pipeline && dp_stop()) { rc = 1; end_reason = "detection_error"; }
#endif
	stage_report();
	printf(">>> 输入统计 mode=%s copy_bytes=%llu returned=%llu\n",
	       g_input_dmabuf ? "dmabuf" : "copy", g_input_copy_bytes, g_input_returned);
	/* 先记下退出原因: 停线程会唤醒发送线程, 不能事后区分 */
	got_term = g_stop;
#ifdef ENTRANCE_NEXT
	if (!strncmp(end_reason,"encod",5)) ++monitor.latest.encoder_failures;
	if (!strcmp(end_reason,"input_return_error")) ++monitor.latest.return_failures;
	if (!strcmp(end_reason,"packet_memory_error")) ++monitor.latest.packet_alloc_failures;
	report_progress(DRAINING);
	if (ev_active()) {
		const char *reason=rc ? end_reason : got_term ? "sigterm" : "stopped";
		if (sw_seal(&g_writer,reason,g_ev_coalesced)) rc=1;
		evw_event_end(reason);
	}
	fprintf(stderr, "event summary ended=%u gaps=%llu preroll_rejected=%u suppressed=%u\n",
		g_policy.ended, (unsigned long long)g_history.gaps, g_policy.gap_rejections, g_policy.suppressed);
#else
	/* SIGTERM 且流式事件进行中: 先收尾当前事件(flush+close+rename+JSON,
	 * close_reason=sigterm), 再停 RTSP/线程/采集。S2 后这是唯一的
	 * 在途事件通道(只有 g_ev_fp 代表"事件在录")。 */
	if (g_ev_fp != NULL) {
		const char *reason = rc ? end_reason : got_term ? "sigterm" : "stopped";
		if (evw_close(reason, trig_seq, trig_ts) == 0 && !g_ev_werr) {
			printf(">>> %s: 进行中的事件已落盘 %s\n", reason, g_ev_path);
			fflush(stdout);
		} else {
			fprintf(stderr, ">>> %s: 事件落盘失败\n", reason);
			if (!rc)
				rc = 1;
		}
	}
	/* 信号 handler 只置 g_stop: 这里在锁内把它同步成 sender 的停止条件,
	 * 先让 RTSP 线程退, 再 join sender 并释放投递环残留 */
#endif
#ifdef ENTRANCE_NEXT
	uint64_t stop_preview_ns=ep_now();
#endif
	pkb_set_stop();
	rtsp_stop();
	pkb_stop();
#ifdef ENTRANCE_NEXT
	monitor.latest.preview_stop_ns=ep_now()-stop_preview_ns;
#endif
	app_release();
#ifdef ENTRANCE_NEXT
	if (sw_shutdown(&g_writer,15000)) {
		fprintf(stderr,"segment writer stop timeout, leaving ownership with worker\n");
		return 1;
	}
	writer_receipts();
	fprintf(stderr,"writer sealed=%llu failed=%llu refused=%llu peak_bytes=%zu peak_packets=%zu\n",
		(unsigned long long)g_writer.sealed,(unsigned long long)g_writer.failed,
		(unsigned long long)g_writer.refused,g_writer.peak_bytes,g_writer.peak_count);
	if (g_writer.failed) rc=1;
	monitor.next_ns=0;
	report_progress(DRAINING);
	sw_destroy(&g_writer);
	if (volume_close(&g_volume)) {
		fprintf(stderr, "recording volume monitor did not close cleanly\n");
		rc = 1;
	}
#endif
	if (evm_finish(&g_frame_metrics) < 0) {
		fprintf(stderr, ">>> 帧观测写入失败\n");
		rc = 1;
	}
	evm_report(&g_frame_metrics);
	/* SIGTERM: 优雅退出; 进行中的事件已在上面收尾落盘。
	 * 若同时已有真错误(rc!=0), 以错误码为准, 不掩盖失败。 */
	if (got_term && !rc) {
		printf(">>> 收到 SIGTERM, 已停止\n");
		return 0;
	}
	/* 达到 --max-events 属正常结束(事件已在循环内落盘); 落盘失败已打印过 */
	if (reached_max || rc)
		return rc;
	/* 触发到 dump 的旧兜底路径已删除; 保留原无数据退出行为。 */
	fprintf(stderr, "未触发或无数据, 不落盘\n");
	return 1;
}
