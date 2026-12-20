#pragma once
#ifdef __cplusplus
extern "C" {
#endif
/* All operations run on the writer or in separate service helpers. The run
 * descriptor is borrowed. A successful, nonblocking per-stem lease owns
 * both descriptors until journal_release. Lock files are never replaced. */
struct segment_lease { int jobs, lock, held; };
int journal_acquire(struct segment_lease *lease, int run, const char *base);
void journal_release(struct segment_lease *lease);
int journal_prepare(int run, int jobs, const char *base, unsigned event, unsigned segment,
                    const unsigned char expected[32]);
int journal_put(int dir, const char *leaf, const char *data);
int journal_regular(int dir, const char *leaf);
int journal_valid_name(const char *stem);
#ifdef __cplusplus
}
#endif

/* Only the disposable, separately linked crash-test executables opt in. */
#ifdef ENTRANCE_TEST_CRASH
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
static inline void commit_point(const char *phase) {
    const char *at = getenv("TEST_COMMIT_POINT");
    if (at && !strcmp(at, phase)) _exit(86);
}
#else
static inline void commit_point(const char *phase) { (void)phase; }
#endif
