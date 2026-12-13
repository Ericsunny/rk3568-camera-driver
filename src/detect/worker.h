#pragma once
#include "selfpath.h"
#include "../capture/session.h"

/* In the worker process. scale must finish all reads before returning;
 * infer consumes only the independent RGB buffer. */
struct worker_ops {
    int (*init)(const struct side_config *);
    int (*scale)(const void *, unsigned, unsigned, unsigned, int);
    int (*infer)(struct ep_detection *);
    capture_ioctl io;
};
int selfpath_worker(char **argv, const struct worker_ops *ops);
