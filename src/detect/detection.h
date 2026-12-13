#pragma once
#include <stdint.h>
#include <stddef.h>

struct ep_detection {
    int hit, nd;
    float score, maxscore;
    double mean;
    uint64_t input_hash, output_hash;
};

static inline uint64_t ep_hash(uint64_t h, const void *data, size_t n)
{
    const unsigned char *p = (const unsigned char*)data;
    while (n--) { h ^= *p++; h *= UINT64_C(1099511628211); }
    return h;
}
