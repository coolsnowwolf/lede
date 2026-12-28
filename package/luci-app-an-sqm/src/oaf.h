/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef AN_SQM_OAF_H
#define AN_SQM_OAF_H

#include <stddef.h>
#include <stdint.h>

struct oaf_db;
struct oaf_query {
    uint8_t proto;                    /* TCP 6 or UDP 17 */
    uint16_t sport, dport;            /* LAN and peer ports in host byte order */
    const char *host, *uri;           /* NUL terminated or NULL */
    const uint8_t *payload;           /* transport payload, offset zero */
    size_t payload_len;
    uint8_t skip_ports;               /* suppress pure L4 rules only */
};

enum { OAF_DOMAIN = 1, OAF_SIGNATURE = 2, OAF_PORT = 3 };

struct oaf_hit {
    uint16_t app_id;
    uint8_t category, queue, kind;
    uint32_t rule_id;                 /* one-based, excluding metadata */
    const char *name;
};

struct oaf_info {
    uint32_t version, apps, rules, domains, signatures, bytes, crc32;
    uint32_t queues[8]; /* logical queues before runtime policy overrides */
};

/* Successful loads return an immutable index. All names and metadata
 * returned from it remain valid through the lifetime of that index. */
struct oaf_db *oaf_load(const char *path, char *err, size_t errlen);
/* Only the on-demand display helper takes ownership of the validated
 * sprite and grid. No artwork retained by the forwarding classifier. */
struct oaf_artwork {
    uint8_t *data;
    uint32_t sprite, grid;
};
struct oaf_db *oaf_load_artwork(const char *path, char *err, size_t errlen,
                                struct oaf_artwork *art);
void oaf_free(struct oaf_db *db);
const struct oaf_info *oaf_info(const struct oaf_db *db);
const char *oaf_app(const struct oaf_db *db, uint16_t app_id, uint8_t *category);
const char *oaf_category(uint8_t category);

/* One row per application, ordered by ID. Includes unused IDs. Caller
 * frees the array before releasing db. No packet data or raw signatures. */
struct oaf_entry {
    const char *name;
    uint16_t id, categories, domains, signatures, ports, queues[8];
};
struct oaf_entry *oaf_catalog(const struct oaf_db *db);

/* Return 1 on match, 0 on miss. Only host-only records are eligible for DNS. */
int oaf_match(const struct oaf_db *db, const struct oaf_query *q, struct oaf_hit *hit);
int oaf_match_domain(const struct oaf_db *db, const char *host, struct oaf_hit *hit);
#endif
