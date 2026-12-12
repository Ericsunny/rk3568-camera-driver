#pragma once
#include <stddef.h>
#include <string.h>

/* Reject overlong sequences, surrogates, invalid continuations and > U+10FFFF. */
static inline int event_utf8(const char *s)
{
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        unsigned c = *p++;
        if (c < 128) continue;
        if (c < 0xc2 || c > 0xf4 ||
            (c == 0xe0 && *p < 0xa0) || (c == 0xed && *p >= 0xa0) ||
            (c == 0xf0 && *p < 0x90) || (c == 0xf4 && *p >= 0x90)) return 0;
        int n = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
        while (n--) if ((*p++ & 0xc0) != 0x80) return 0;
    }
    return 1;
}

/* Include "_YYYYMMDD-HHMMSS", "-4294967295-s4294967295" and reserve
 * basename space for the longest delivery temporary suffix. */
static inline int event_prefix_ok(const char *prefix)
{
    if (!prefix || !event_utf8(prefix) || strpbrk(prefix, "\r\n")) return 0;
    const char *leaf = strrchr(prefix, '/');
    leaf = leaf ? leaf + 1 : prefix;
    return *leaf && strlen(prefix) + 16 + 23 < 512 && strlen(leaf) + 16 + 23 + 32 <= 255;
}

static inline int event_escape(char *out, size_t capacity, const char *s)
{
    static const char digits[] = "0123456789abcdef";
    if (!capacity || !event_utf8(s)) return -1;
    while (*s) {
        unsigned char c = (unsigned char)*s++;
        size_t n = c < 32 ? 6 : (c == '"' || c == '\\') ? 2 : 1;
        if (capacity <= n) return -1;
        capacity -= n;
        if (n == 6) {
            memcpy(out, "\\u00", 4);
            out += 4;
            *out++ = digits[c >> 4];
            *out++ = digits[c & 15];
        } else {
            if (n == 2) *out++ = '\\';
            *out++ = (char)c;
        }
    }
    *out = 0;
    return 0;
}
