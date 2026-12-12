#pragma once
#include "../capture/session.h"
#include "../encode/mpp_session.h"
#include "../detect/rknn_session.h"

#ifdef __cplusplus
extern "C" {
#endif
// One recorder invocation per process. The C loop borrows this state.
// A stopped writer only retains compressed copies, never these device handles.
struct recorder_media {
    struct capture_session capture;
    struct encoder_session codec;
    struct detector *detection;
};
int recorder_run(int argc, char **argv, struct recorder_media *media);
void recorder_media_close(struct recorder_media *media);
#ifdef __cplusplus
}
#endif
