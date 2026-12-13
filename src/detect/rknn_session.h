#pragma once
#include "detection.h"
#ifdef __cplusplus
extern "C" {
#endif

struct detector;
struct detector_config {
    const char *model;
    float score, object_threshold;
    int shared, contiguous, selfcheck;
};
// Borrow a slot only while the caller holds its producer/consumer reservation.
// No SDK pointer or output buffer escapes into the event loop.
int detector_open(struct detector **session, const struct detector_config *config);
void detector_close(struct detector **session);
int detector_prefill(struct detector *session, unsigned slots);
int detector_scale(struct detector *session, const void *nv12, unsigned width, unsigned height,
                   unsigned stride, int fd, unsigned slot);
int detector_run(struct detector *session, unsigned slot, int bind, struct ep_detection *out);

#ifdef __cplusplus
}
#endif
