#pragma once
#include "media.h"
#include "../event/preroll.h"

struct evm_context;
struct evm_row;
enum frame_finish { FINISH_OK, FINISH_INPUT, FINISH_QBUF, FINISH_WRITE };

/* Only copied compressed packets. Stage transfers ownership on success.
 * The sink must accept ownership on success and keep bytes valid through
 * the following preview push. A failed finish consumes all remaining packets. */
struct frame_batch {
    struct rec packet[PREROLL_CAPACITY];
    unsigned char idr[PREROLL_CAPACITY];
    unsigned count;
    size_t bytes;
};
struct dispatch_target {
    struct recorder_media *media;
    struct evm_context *metrics;
    int (*store)(struct rec packet, unsigned fps);
};
int batch_fits(const struct frame_batch *batch, size_t limit, size_t len);
int stage_packet(struct frame_batch *batch, size_t limit, struct rec packet, int idr);
void drop_batch(struct frame_batch *batch);
enum frame_finish finish_batch(struct frame_batch *batch, const struct dispatch_target *target,
                               unsigned epoch, struct v4l2_buffer *b, MppBuffer input,
                               RK_S64 pts, unsigned fps, struct evm_row *row);
