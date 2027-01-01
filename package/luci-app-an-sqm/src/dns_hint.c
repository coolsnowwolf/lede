/* SPDX-License-Identifier: GPL-2.0-only */
#include "dns_hint.h"
#include <string.h>

/* Local DNS hints are scoped to the exact client/remote pair. A CDN
 * collision makes the address ambiguous until the last hint expires.
 * Keep the table fixed-size. A full bucket drops new hints rather than
 * silently evicting live conflict information. */
#define BUCKETS 256u
#define WAYS 4u
#define MAX_TTL 600u
#define MAX_WIRE 8192u
#define MAX_ANSWER 48u
#define MAX_RECORDS 96u
#define MAX_ALIAS 8u

struct hint {
    uint64_t expires;
    unsigned char client[16], remote[16];
    char name[254]; /* An empty name and a live expiry means ambiguous. */
};

static struct hint cache[BUCKETS][WAYS];

static struct hint *find_pair(const unsigned char *client,
                              const unsigned char *remote, uint64_t now)
{
    uint32_t hash = 2166136261u;
    unsigned int i;
    struct hint *free_slot = NULL;
    struct hint *bucket;

    for (i = 0; i < 16; i++) {
        hash = (hash ^ client[i]) * 16777619u;
        hash = (hash ^ remote[i]) * 16777619u;
    }
    bucket = cache[(hash ^ (hash >> 16)) % BUCKETS];
    for (i = 0; i < WAYS; i++) {
        struct hint *h = bucket + i;
        if (h->expires <= now)
            free_slot = h;
        else if (!memcmp(h->client, client, 16) && !memcmp(h->remote, remote, 16))
            return h;
    }
    return free_slot;
}

void hint_clear(void)
{
    memset(cache, 0, sizeof(cache));
}

const char *hint_lookup(const unsigned char client[16],
                        const unsigned char remote[16], uint64_t now_ms)
{
    struct hint *h;
    if (!client || !remote)
        return NULL;
    h = find_pair(client, remote, now_ms);
    return h && h->expires > now_ms && h->name[0] ? h->name : NULL;
}

static void remember(const unsigned char *client, const unsigned char *remote,
                     const char *name, uint32_t ttl, uint64_t now)
{
    struct hint *h = find_pair(client, remote, now);
    uint64_t duration = (uint64_t)ttl * 1000;
    uint64_t until = UINT64_MAX - now < duration ? UINT64_MAX : now + duration;

    if (!h)
        return;
    if (h->expires > now && strcmp(h->name, name)) {
        h->name[0] = 0;
        if (until > h->expires)
            h->expires = until;
        return;
    }
    h->expires = until;
    if (!ttl)
        return;
    memcpy(h->client, client, 16);
    memcpy(h->remote, remote, 16);
    memcpy(h->name, name, strlen(name) + 1);
}

struct message {
    const unsigned char *p;
    size_t n;
    /* Only prior, validated label boundaries may be compressed targets. */
    unsigned char boundary[MAX_WIRE / 8];
};

struct rr {
    uint16_t owner, type, data;
    uint32_t ttl;
};

static uint16_t read16(const unsigned char *p)
{
    return (uint16_t)((unsigned int)p[0] << 8 | p[1]);
}

static uint32_t read32(const unsigned char *p)
{
    return ((uint32_t)read16(p) << 16) | read16(p + 2);
}

/* Return the offset following the encoded name, never the pointer target.
 * A pointer must point behind the entire current name, so it cannot loop
 * through its own first label. Also cap the depth and expanded size. */
static size_t expand(struct message *m, size_t start, char name[254])
{
    size_t pos = start, end = 0, dest = 0, ceiling = start;
    unsigned int jumps = 0;

    while (pos < m->n) {
        size_t i, n = m->p[pos];
        if (n >= 192) {
            size_t target;
            if (m->n - pos < 2 || ++jumps > 16)
                return 0;
            target = read16(m->p + pos) & 0x3fffu;
            if (target < 12 || target >= ceiling ||
                !(m->boundary[target / 8] & (1u << (target % 8))))
                return 0;
            if (!end)
                end = pos + 2;
            m->boundary[pos / 8] |= (unsigned char)(1u << (pos % 8));
            ceiling = target;
            pos = target;
            continue;
        }
        m->boundary[pos / 8] |= (unsigned char)(1u << (pos % 8));
        pos++;
        if (!n) {
            name[dest] = 0;
            return end ? end : pos;
        }
        if (n > 63 || n > m->n - pos || dest + (dest != 0) + n > 253 ||
            m->p[pos] == '-' || m->p[pos + n - 1] == '-')
            return 0;
        if (dest)
            name[dest++] = '.';
        for (i = 0; i < n; i++) {
            unsigned char c = m->p[pos++];
            if (c >= 'A' && c <= 'Z')
                c |= 0x20;
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'))
                return 0;
            name[dest++] = (char)c;
        }
    }
    return 0;
}

static int options_valid(const unsigned char *p, size_t n)
{
    while (n) {
        size_t k;
        if (n < 4)
            return 0;
        k = 4u + read16(p + 2);
        if (k > n)
            return 0;
        p += k;
        n -= k;
    }
    return 1;
}

static int read_records(struct message *m, size_t pos, size_t an, size_t ns,
                        size_t total, struct rr *records)
{
    size_t i;
    int opt_seen = 0;
    char temp[254];

    for (i = 0; i < total; i++) {
        size_t header = expand(m, pos, temp), data, k;
        uint16_t type, rrclass;
        uint32_t ttl;

        if (!header || m->n - header < 10)
            return 0;
        type = read16(m->p + header);
        rrclass = read16(m->p + header + 2);
        ttl = read32(m->p + header + 4);
        k = read16(m->p + header + 8);
        data = header + 10;
        if (!type || k > m->n - data)
            return 0;
        if (type == 41) {
            /* EDNS0 only. Extended error code and version must be zero. */
            if (opt_seen || i < an + ns || m->p[pos] != 0 ||
                (ttl >> 16) != 0 || !options_valid(m->p + data, k))
                return 0;
            opt_seen = 1;
        } else if (rrclass != 1 || !temp[0] ||
                   (type == 1 && k != 4) || (type == 28 && k != 16)) {
            return 0;
        }
        if (type == 5 &&
            (expand(m, data, temp) != data + k || !temp[0]))
            return 0;
        if (i < an) {
            records[i].owner = (uint16_t)pos;
            records[i].data = (uint16_t)data;
            records[i].type = type;
            records[i].ttl = ttl > 0x7fffffffu ? 0 : ttl;
        }
        pos = data + k;
    }
    return pos == m->n;
}

static int make_remote(unsigned char remote[16], uint16_t type,
                       const unsigned char *src)
{
    static const unsigned char v4[12] = {0,0,0,0,0,0,0,0,0,0,0xff,0xff};
    static const unsigned char zero[16] = {0};
    if (type == 1) {
        if (src[0] == 0 || src[0] == 127 || src[0] >= 224)
            return 0;
        memcpy(remote, v4, 12);
        memcpy(remote + 12, src, 4);
    } else {
        if (src[0] == 0xff || !memcmp(src, v4, 12) || !memcmp(src, zero, 16) ||
            (!memcmp(src, zero, 15) && src[15] == 1))
            return 0;
        memcpy(remote, src, 16);
    }
    return 1;
}

void hint_learn(const unsigned char client[16], const unsigned char *dns,
                size_t len, uint64_t now_ms)
{
    struct message m;
    struct rr r[MAX_ANSWER];
    char query[254], current[254], owner[254], cname[254];
    unsigned char matched[MAX_ANSWER];
    size_t an, ns, total, qend, i;
    unsigned int hop;
    uint32_t ttl = MAX_TTL;
    uint16_t qtype;

    if (!client || !dns || len < 17 || len > MAX_WIRE ||
        (read16(dns + 2) & 0xfa4fu) != 0x8000 || read16(dns + 4) != 1)
        return;
    an = read16(dns + 6);
    ns = read16(dns + 8);
    total = an + ns + read16(dns + 10);
    if (!an || an > MAX_ANSWER || total > MAX_RECORDS)
        return;
    m.p = dns;
    m.n = len;
    memset(m.boundary, 0, sizeof(m.boundary));
    qend = expand(&m, 12, query);
    if (!qend || !query[0] || len - qend < 4 || read16(dns + qend + 2) != 1)
        return;
    qtype = read16(dns + qend);
    if ((qtype != 1 && qtype != 28) ||
        !read_records(&m, qend + 4, an, ns, total, r))
        return;

    memcpy(current, query, strlen(query) + 1);
    for (hop = 0; hop <= MAX_ALIAS; hop++) {
        size_t hits = 0;
        int address = 0;
        cname[0] = 0;
        for (i = 0; i < an; i++) {
            if (!expand(&m, r[i].owner, owner))
                return;
            if (strcmp(owner, current))
                continue;
            if (r[i].type == 5) {
                if (cname[0] || !expand(&m, r[i].data, cname) || !cname[0] ||
                    !strcmp(cname, current) || !strcmp(cname, query))
                    return;
            } else if (r[i].type == 1 || r[i].type == 28) {
                address = 1;
                if (r[i].type != qtype)
                    continue;
                matched[hits++] = (unsigned char)i;
            } else {
                continue;
            }
            if (r[i].ttl < ttl)
                ttl = r[i].ttl;
        }
        if (cname[0]) {
            if (address)
                return;
            memcpy(current, cname, strlen(cname) + 1);
            continue;
        }
        /* Nothing has been committed until the complete answer and alias
         * chain have passed validation. Never learn authority/glue records. */
        for (i = 0; i < hits; i++) {
            unsigned char remote[16];
            if (make_remote(remote, qtype, dns + r[matched[i]].data))
                remember(client, remote, query, ttl, now_ms);
        }
        return;
    }
}
