/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef AN_SQM_ENGINE_H
#define AN_SQM_ENGINE_H
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include "l7.h"
#include "oaf.h"

#define AN_REPLY  0xa75800fcu
#define AN_WAIT   0xa75800ffu
#define AN_PARSE_FALLBACK 0xa75800fdu
#define AN_BYPASS 0xa75800feu
#define AN_CLASS  0xa7580080u
#define AN_DIR    "/var/run/an-sqm/"
#ifndef AN_DB
#define AN_DB     "/etc/an-sqm/oaf.db"
#endif
#define AN_CFG    AN_DIR "engine.cfg"
#define AN_QUEUE  7581
#define AN_DNS    7582
struct flow_key {
    unsigned char src[16], dst[16];
    uint16_t sport, dport;
    uint8_t proto;
};
struct packet {
    struct flow_key key;
    const unsigned char *data;
    size_t len;
    uint32_t seq;
    uint8_t flags, truncated;
};
struct classifier;
enum inspect_mode { COMPLETE, TCP_MORE, RTP_PROBE };
struct stats {
    uint64_t inputs, pending, decisions, retransmits, gaps, conflicts, truncated;
    uint64_t evictions, expired, hints, dns_packets, unknown, malformed, lost, verdict_gone, netlink_overrun;
    uint64_t overrides, ech, limited, queue[8], methods[8];
    uint64_t media_wait, media_matched, media_miss, media_busy, proto[L7_COUNT];
    uint64_t media_replies, media_reverse, media_limit, media_recovered;
    uint64_t linked, link_evictions, no_ct, reused, mac_present, mac_hits;
};
extern struct stats st;
extern struct classifier *active;
int packet_read(const unsigned char *p, size_t len, struct packet *out);
uint32_t engine_packet(const struct packet *p, uint64_t now);
uint32_t engine_reply(const struct packet *p, uint64_t now);
void flows_clear(void);
void flows_expire(uint64_t now);
struct classifier *classifier_load(FILE *f, char *why, size_t size);
void classifier_free(struct classifier *c);
int classifier_dns(const struct classifier *c);
uint32_t classify(const struct flow_key *key, const uint8_t *buf, size_t len,
                  const struct l7_info *info, int partial, uint64_t now);
void classifier_reset(void);
void classifier_report(FILE *f);
void classifier_context(uint32_t ctid, const uint8_t *lan_mac);
const uint8_t *classifier_mac(void);
uint32_t classifier_id(void);
void classifier_links(FILE *f);
void db_report(FILE *f, const struct oaf_db *db);
void json_string(FILE *f, const char *s);
#endif
