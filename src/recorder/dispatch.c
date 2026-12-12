#include "dispatch.h"
#include "../../tools/evrec_metrics.h"
#include "../../tools/rtsp_hub.h"
#include <limits.h>

int batch_fits(const struct frame_batch *batch, size_t limit, size_t len)
{
	return len && len <= INT_MAX && len <= limit &&
		batch->count < PREROLL_CAPACITY && batch->bytes <= limit - len;
}

int stage_packet(struct frame_batch *batch, size_t limit, struct rec packet, int idr)
{
	if (!packet.data || packet.len < 1 || !batch_fits(batch,limit,(size_t)packet.len) ||
	    packet.pkt != batch->count) return -1;
	if (packet.pkt) {
		const struct rec *first = batch->packet;
		if (packet.epoch != first->epoch || packet.seq != first->seq ||
		    packet.driver_seq != first->driver_seq || packet.media_ns != first->media_ns) return -1;
	}
	batch->packet[batch->count] = packet;
	batch->idr[batch->count++] = !!idr;
	batch->bytes += packet.len;
	return 0;
}

void drop_batch(struct frame_batch *batch)
{
	while (batch->count) {
		struct rec *p = &batch->packet[--batch->count];
		free(p->data);
		p->data = NULL;
	}
	batch->bytes = 0;
}

enum frame_finish finish_batch(struct frame_batch *batch, const struct dispatch_target *target,
                               unsigned epoch, struct v4l2_buffer *b, MppBuffer input,
                               RK_S64 pts, unsigned fps, struct evm_row *row)
{
	struct capture_session *capture = &target->media->capture;
	enum frame_finish result = FINISH_INPUT;
	if (!batch->count || b->index >= (unsigned)capture->nbufs || b->index >= 8)
		goto done;
	struct frame_slot *slot = &capture->slots[b->index];
	const struct rec *first = batch->packet;
	if (first->epoch != epoch || first->driver_seq != slot->sequence) goto done;
	if (capture->dmabuf) {
		if (slot->owner != ENCODER || slot->sequence != b->sequence ||
		    capture->input[b->index] != input || encoder_return(&target->media->codec, input, pts)) goto done;
		evm_input_returned(row);
		if (frame_returned(slot,b->sequence)) goto done;
		if (capture_requeue(capture,b)) {
			result = FINISH_QBUF;
			goto done;
		}
		evm_qbuf(row);
	}
	if (slot->owner != DRIVER) goto done;
	evm_completed(target->metrics, row);
	result = FINISH_WRITE;
	for (unsigned i=0; i<batch->count; ++i) {
		struct rec *p = &batch->packet[i];
		if (target->store(*p, fps)) goto done;
		/* Ring now owns this allocation. The preview borrows it until
		 * the return of pkb_push, before another ring push can evict it. */
		const unsigned char *borrowed = p->data;
		p->data = NULL;
		pkb_push(borrowed,p->len,p->seq,batch->idr[i],p->media_ns);
	}
	result = FINISH_OK;
done:
	if (result != FINISH_OK && batch->count)
		fprintf(stderr, "frame dispatch failed status=%d epoch=%u seq=%u driver=%u packets=%u\n",
			result,batch->packet[0].epoch,batch->packet[0].seq,
			batch->packet[0].driver_seq,batch->count);
	drop_batch(batch);
	return result;
}
