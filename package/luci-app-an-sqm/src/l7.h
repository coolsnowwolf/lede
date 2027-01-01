/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef AN_SQM_L7_H
#define AN_SQM_L7_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stddef.h>
#endif

#define L7_MAX_BYTES 8192u
#define L7_F_ECH 1u          /* ECH or GREASE. Never expose a cover name. */
#define L7_F_URI_LONG 2u     /* Complete target did not fit. uri[] is empty. */
#define L7_F_ALPN_LONG 4u    /* First offered identifier did not fit. */
#define L7_F_LITERAL 8u      /* IP literal: never substitute a cached DNS name. */

enum l7_status { L7_UNKNOWN = 0, L7_MORE = 1, L7_FOUND = 2 };
enum l7_proto {
    L7_NONE = 0, L7_TLS, L7_HTTP, L7_DNS, L7_QUIC, L7_STUN,
    L7_SSH, L7_BITTORRENT, L7_SIP, L7_HTTP2,
    L7_MQTT, L7_RTSP, L7_NTP, L7_RDP,
    L7_DTLS, L7_TURN, L7_WEBSOCKET, L7_SMB, L7_RTCP, L7_RTP,
    L7_BT_DHT, L7_BT_TRACKER, L7_COUNT
};

struct l7_info {
    enum l7_proto proto;
    unsigned int flags;
    char host[254];
    char uri[1025];
    char alpn[64];
};

/* Provide a contiguous client-side TCP stream prefix (6) or a single complete
 * UDP datagram (17). No IP or transport header. The result cannot overlap the
 * input. L7_MORE only applies to TCP. No metadata is returned on a miss.
 * Callers should keep result storage off the kernel stack and gate DNS
 * on destination port 53 and NTP on UDP destination port 123. */
enum l7_status l7_parse(const unsigned char *buf, size_t len, unsigned int transport,
                        struct l7_info *out);
const char *l7_name(enum l7_proto proto);

#endif
