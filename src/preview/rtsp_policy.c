#include "rtsp_policy.h"
#include <arpa/inet.h>
#include <string.h>

uint32_t rtsp_ticks(uint64_t media_ns, uint32_t offset)
{
    const uint64_t second = UINT64_C(1000000000);
    uint64_t ticks = (media_ns / second) * 90000 +
                     (media_ns % second) * 90000 / second;
    return (uint32_t)ticks + offset;
}

int rtsp_ipv4(const char *text, int allow_any, struct in_addr *out)
{
    if (!text || inet_pton(AF_INET, text, out) != 1)
        return -1;
    uint32_t host = ntohl(out->s_addr);
    if (!host) return allow_any ? 0 : -1;
    return (host >> 24) && (host >> 24) < 224 ? 0 : -1;
}

static int prefix(const uint8_t *p, int remaining)
{
    if (remaining < 3 || p[0] || p[1]) return 0;
    if (p[2] == 1) return 3;
    return remaining >= 4 && !p[2] && p[3] == 1 ? 4 : 0;
}

/* This encoder emits one SPS followed by its PPS, including on IDR. Accept
 * split packets, but never complete a pair across a VCL NAL or a new SPS. */
int rtsp_parse_pair(struct rtsp_parameters *pending, struct rtsp_parameters *pair,
                    const uint8_t *bytes, int size)
{
    int found = 0;
    for (int i = 0; i < size;) {
        int sc = prefix(bytes + i, size - i);
        if (!sc) { ++i; continue; }
        int start = i + sc;
        i = start;
        while (i < size && !prefix(bytes + i, size - i)) ++i;
        int len = i - start;
        if (!len) continue;
        int type = bytes[start] & 31;
        if (type == 7) {
            pending->sl = 0;
            if (len >= 4 && len <= (int)sizeof(pending->sps)) {
                memcpy(pending->sps, bytes + start, len);
                pending->sl = len;
            }
        } else if (type == 8) {
            if (pending->sl && len >= 2 && len <= (int)sizeof(pending->pps)) {
                memcpy(pending->pps, bytes + start, len);
                pending->pl = len;
                *pair = *pending;
                found = 1;
            }
            pending->sl = 0;
        } else if (type >= 1 && type <= 5) {
            pending->sl = 0;
        }
    }
    return found;
}
