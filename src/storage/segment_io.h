#pragma once
#include "segment_writer.h"
#include "journal.h"
#include <stdio.h>

/* Owned by the single writer thread. */
struct segment_io {
    struct segment_lease lease;
    FILE *video, *index;
    void (*observe)(void *context, int entering);
    void *context;
    size_t bytes;
    unsigned seq, pkt, driver, epoch, first_driver, gaps;
    uint64_t stamp, max_interval, opened_ns;
    double first_ms, last_ms;
    int have_data;
    SHA256_CTX stream;
};
int segment_open(struct segment_io *io, int dirfd, const struct segment_spec *spec);
int segment_write(struct segment_io *io, const struct rec *p);
int segment_finish(struct segment_io *io, int dirfd, const struct segment_slot *s, int error);
