#pragma once
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

enum volume_state { VOL_UNKNOWN, VOL_READY, VOL_LOW, VOL_FAILED };
enum volume_check { VOL_OK, VOL_LOST, VOL_ERROR };

struct volume_policy {
    enum volume_state state;
    unsigned minimum, low_latched, consecutive;
    uint64_t sampled_ms;
    long free_mb;
};

struct volume {
    int fd, wake;
    pthread_t thread;
    char directory[512], identity[96];
    pthread_mutex_t lock;
    struct volume_policy policy;
};

#define VOL_INTERVAL_MS 10000u
#define VOL_LIMIT_MB 1000u
#define VOL_RECLAIM(minimum) ((minimum) + 200u)
#define VOL_RESUME(minimum) ((minimum) + 1000u)
#define VOL_TARGET(minimum) ((minimum) + 1100u)

/* Called by the sampler only, or with a simulated clock in tests. */
void volume_update(struct volume_policy *p, enum volume_check check, long mb,
                   uint64_t sample_ms, int probed);
int volume_ready(struct volume_policy *p, uint64_t now_ms);
int volume_open_at(struct volume *v, const char *directory, unsigned minimum, int pinned,
                   const char *expected);
int volume_open(struct volume *v, const char *directory, unsigned minimum);
int volume_same(const char *directory, const char *identity);
int volume_sample(struct volume *v);
int volume_monitor(struct volume *v);
/* Join before closing the pinned descriptor. Leave ownership intact on timeout. */
int volume_close(struct volume *v);
long volume_space(struct volume *v, uint64_t now_ms, int *allowed);
int volume_unused(int dirfd, const char *base);
FILE *volume_create(int dirfd, const char *path);
int volume_publish(int dirfd, const char *source, const char *dest);

#ifdef __cplusplus
}
#endif
