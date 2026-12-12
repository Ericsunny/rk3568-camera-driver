#ifndef ENTRANCE_RTSP_POLICY_H
#define ENTRANCE_RTSP_POLICY_H
#include <stdint.h>
#include <netinet/in.h>

/* One parser per encoder, used by the producing thread only. A pending SPS
 * is never visible to readers. Only the returned complete pair is published. */
struct rtsp_parameters {
    uint8_t sps[128], pps[128];
    int sl, pl;
};
int rtsp_parse_pair(struct rtsp_parameters *pending, struct rtsp_parameters *pair,
                    const uint8_t *bytes, int size);
uint32_t rtsp_ticks(uint64_t media_ns, uint32_t offset);
int rtsp_ipv4(const char *text, int allow_any, struct in_addr *out);
#endif
