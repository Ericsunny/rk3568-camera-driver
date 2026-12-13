#include "mpp_session.h"
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static double clock_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000.0 + t.tv_nsec / 1000000.0;
}

int encoder_prepare(const struct encoder_session *e, MppBuffer input, RK_S64 pts, MppFrame *frame)
{
	if (!e->ctx || !input || !frame || *frame || e->submitted_task ||
	    mpp_buffer_get_size(input) < e->fsize ||
	    mpp_frame_init(frame) != MPP_OK || !*frame)
		return -1;
	mpp_frame_set_width(*frame, e->width);
	mpp_frame_set_height(*frame, e->height);
	mpp_frame_set_hor_stride(*frame, e->stride);
	mpp_frame_set_ver_stride(*frame, e->height);
	mpp_frame_set_fmt(*frame, MPP_FMT_YUV420SP);
	mpp_frame_set_buffer(*frame, input);
	mpp_frame_set_pts(*frame, pts);
	return 0;
}

MPP_RET encoder_submit(struct encoder_session *e, MppFrame frame)
{
	if (!frame || !e->input_task || e->submitted_task || e->shared_frame)
		return MPP_NOK;
	e->shared_frame = frame;
	if (mpp_packet_init_with_buffer(&e->shared_packet, e->task_packet_buffer) != MPP_OK ||
	    !e->shared_packet)
		return MPP_NOK;
	mpp_packet_set_length(e->shared_packet, 0);
	if (mpp_task_meta_set_frame(e->input_task, KEY_INPUT_FRAME, frame) != MPP_OK ||
	    mpp_task_meta_set_packet(e->input_task, KEY_OUTPUT_PACKET, e->shared_packet) != MPP_OK)
		return MPP_NOK;
	e->submitted_task = e->input_task;
	e->input_task = NULL;
	return e->mpi->enqueue(e->ctx, MPP_PORT_INPUT, e->submitted_task);
}

MPP_RET encoder_packet(struct encoder_session *e, MppPacket *packet)
{
	MppTask task = NULL;
	MppPacket returned = NULL;

	if (!packet || !e->submitted_task ||
	    e->mpi->poll(e->ctx, MPP_PORT_OUTPUT, (MppPollType)2000) != MPP_OK ||
	    e->mpi->dequeue(e->ctx, MPP_PORT_OUTPUT, &task) != MPP_OK || !task ||
	    mpp_task_meta_get_packet(task, KEY_OUTPUT_PACKET, &returned) != MPP_OK ||
	    !returned || returned != e->shared_packet)
		return MPP_NOK;
	/* This configuration does not enable split output. Fail explicitly if the
	 * task interface returns a partial frame rather than reusing its buffer. */
	if (mpp_packet_is_partition(returned) && !mpp_packet_is_eoi(returned))
		return MPP_NOK;
	if (e->mpi->enqueue(e->ctx, MPP_PORT_OUTPUT, task) != MPP_OK)
		return MPP_NOK;
	*packet = returned;
	e->shared_packet = NULL; /* caller now owns packet destruction */
	return MPP_OK;
}

int encoder_return(struct encoder_session *e, MppBuffer buffer, RK_S64 pts)
{
	int i;
	if (!e->submitted_task || !e->shared_frame || e->shared_packet || !buffer) return -1;
	double deadline = clock_ms() + 2000.0;

	for (i = 0; i < 32; i++) {
		MppTask task = NULL;
		MppFrame frame = NULL;
		double left_ms = deadline - clock_ms();

		if (left_ms < 1 ||
		    e->mpi->poll(e->ctx, MPP_PORT_INPUT, (MppPollType)left_ms) != MPP_OK ||
		    e->mpi->dequeue(e->ctx, MPP_PORT_INPUT, &task) != MPP_OK || !task)
			return -1;
		if (task != e->submitted_task) {
			for (unsigned j=0; j<e->unused_count; ++j)
				if (e->unused_tasks[j] == task) return -1;
			if (e->unused_count >= 32)
				return -1;
			e->unused_tasks[e->unused_count++] = task;
			continue;
		}
		if (mpp_task_meta_get_frame(task, KEY_INPUT_FRAME, &frame) != MPP_OK ||
		    !frame || frame != e->shared_frame || mpp_frame_get_pts(frame) != pts ||
		    mpp_frame_get_buffer(frame) != buffer)
			return -1;
		e->input_task = task;
		e->submitted_task = NULL;
		mpp_frame_deinit(&e->shared_frame);
		e->input_returned++;
		return 0;
	}
	return -1;
}

void encoder_close(struct encoder_session *e)
{
	if (e->ctx) {
		if (e->shared_frame && e->mpi)
			e->mpi->reset(e->ctx);
		mpp_destroy(e->ctx);
		e->ctx = NULL;
	}
	if (e->shared_frame)
		mpp_frame_deinit(&e->shared_frame);
	if (e->shared_packet)
		mpp_packet_deinit(&e->shared_packet);
	e->input_task = e->submitted_task = NULL;
	e->unused_count = 0;
	memset(e->unused_tasks, 0, sizeof(e->unused_tasks));
	if (e->task_packet_buffer) {
		mpp_buffer_put(e->task_packet_buffer);
		e->task_packet_buffer = NULL;
	}
	if (e->fbuf) {
		mpp_buffer_put(e->fbuf);
		e->fbuf = NULL;
	}
	if (e->grp) {
		mpp_buffer_group_put(e->grp);
		e->grp = NULL;
	}
}
