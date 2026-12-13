#pragma once
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Validate both profile strings and direct CLI values before the legacy
 * conversions. Bound every operand of the encoder's kbps * 1000 * 17. */
static inline int recorder_uint(const char *s, int lo, int hi)
{
    if (!s || !*s || s[strspn(s, "0123456789")]) return 0;
    errno = 0;
    long n = strtol(s, NULL, 10);
    return !errno && n >= lo && n <= hi;
}

static inline int recorder_number(const char *arg, const char *value)
{
    static const struct { const char *name; int lo, hi; } ranges[] = {
        {"-w",1,16384}, {"-h",1,16384}, {"--fps",1,120}, {"--gop",0,INT_MAX},
        {"--kbps",1,INT_MAX / 17000}, {"--pre",0,INT_MAX}, {"--post",0,INT_MAX},
        {"--ring-mb",1,INT_MAX >> 10}, {"--max-events",0,INT_MAX},
        {"--max-event-sec",0,INT_MAX}, {"--cooldown",0,INT_MAX},
        {"--disk-min-mb",0,INT_MAX-1100}, {"--det-frames",1,INT_MAX},
        {"--detect-every",1,120}, {"--rtsp",0,65535}, {"--rtsp-ring",1,64},
        {"--rtsp-ring-mb",1,64}, {"--rtsp-clients",1,8},
        {"--rtsp-deadline-s",1,120}, {"--recover",0,100}
    };
    for (size_t i = 0; i < sizeof ranges / sizeof ranges[0]; ++i)
        if (!strcmp(arg, ranges[i].name))
            return recorder_uint(value, ranges[i].lo, ranges[i].hi);
    if (!strcmp(arg, "--obj-thresh") || !strcmp(arg, "--det-score")) {
        if (!value || !*value || value[strspn(value, "0123456789.eE+-")]) return 0;
        char *end;
        errno = 0;
        double v = strtod(value, &end);
        return !errno && !*end && isfinite(v) && v >= 0 && v <= 1 &&
               (!v || (float)v > 0);
    }
    if (!strcmp(arg, "--ts-offset")) {
        if (!value || *value < '0' || *value > '9') return 0;
        char *end;
        errno = 0;
        unsigned long n = strtoul(value, &end, 0);
        return !errno && !*end && n <= UINT32_MAX;
    }
    if (!strcmp(arg, "--rga-size")) {
        const char *x = value ? strchr(value, 'x') : NULL;
        char width[16] = {0};
        if (!x || (size_t)(x - value) >= sizeof width) return 0;
        memcpy(width, value, x - value);
        return recorder_uint(width, 1, 16384) && recorder_uint(x + 1, 1, 16384);
    }
    return 1; /* Non-numeric flags are handled by the recorder. */
}
