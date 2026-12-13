/* Local LP64 ABI shared by the recorder and rkcammon. All times CLOCK_MONOTONIC. */
#ifndef EVREC_MEMSTATS_H
#define EVREC_MEMSTATS_H
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define EVW_MEMFD "rkcam-evw-v1"
struct evw_kernel_stats {
	unsigned long long tid, reclaim_count, reclaim_ns, reclaim_max_ns, pages;
	unsigned long long reclaim_start, unpaired, decisions, positive, requested_ms, first_positive;
	unsigned long long first_reclaim, memcg_count;
};
struct evw_live {
	uint64_t seq, version, generation, phase, tid;
	int64_t kernel_fd;
	uint64_t waiting, waiting_bytes, peak, oldest_ns, consume_start;
	uint64_t in_bytes, out_bytes, errors, io_start, io_max_start, io_max_ns;
	uint64_t max_wait_ns, max_wait_enqueue_ns;
	uint64_t byte_limit, packet_limit, capacity_rejects;
	uint64_t saved;
	struct evw_kernel_stats last;
};
enum { EVW_IDLE, EVW_WRITING, EVW_DRAINING, EVW_DONE, EVW_FAILED };

static inline uint64_t evw_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

/* Caller holds the queue lock. Readers retry if a publication overlapped pread. */
static inline void evw_publish_begin(struct evw_live *s)
{
	__atomic_add_fetch(&s->seq, 1, __ATOMIC_SEQ_CST);
}
static inline void evw_publish_end(struct evw_live *s)
{
	__atomic_add_fetch(&s->seq, 1, __ATOMIC_RELEASE);
}
static inline int evw_read_kernel(const char *path, struct evw_kernel_stats *s)
{
	FILE *f = fopen(path, "r");
	char line[512];
	int ok = 0;
	if (!f) return 0;
	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, "rkcam_memmon_v1: %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu",
			&s->tid, &s->reclaim_count, &s->reclaim_ns, &s->reclaim_max_ns,
			&s->pages, &s->reclaim_start, &s->unpaired, &s->decisions,
			&s->positive, &s->requested_ms, &s->first_positive,
			&s->first_reclaim, &s->memcg_count) == 13) {
			ok = 1;
			break;
		}
	}
	fclose(f);
	return ok;
}
#endif
