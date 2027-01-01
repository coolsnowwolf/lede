/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * AN SQM native classifier for the ZOAF v2/v3 format produced by
 * fxfall/ZWRT package/zte/sqm-npu-policy/scripts/compile-oaf-db.py.
 * No packet forwarding, dynamic allocation or file operations during lookup.
 */
#include "oaf.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    MAX_RECORDS = 16384, MAX_DOMAINS = 1536, MAX_SIGS = 512,
    MAX_PAYLOAD = 524288, MAX_ICON = 262144,
    HOST_BUCKETS = 1024, PORT_BUCKETS = 512
};

struct app {
    uint16_t id;
    uint8_t cat;
    char name[56];
};

struct predicate {
    uint16_t offset;
    uint8_t value, mask;
};

struct rule {
    uint16_t app, next, sl, sh, dl, dh;
    uint8_t cat, target, proto, kind, count, glob, literal;
    struct predicate pred[4];
    char host[64], uri[32];
};

struct oaf_db {
    struct oaf_info info;
    struct app *apps;
    struct rule *rules;
    uint16_t suffix[HOST_BUCKETS], wildcard, ports[PORT_BUCKETS], proto[3];
};

static const uint8_t queues[] = {0,1,2,3,4,5,6,7,1,6,7};
static const uint8_t default_cat[] = {2,1,5,6,4,4,9,11,1,9,11};

const char *oaf_category(uint8_t category)
{
    static const char *const names[] = {
        "其他流量", "游戏对战", "实时通话", "直播互动", "影音流媒",
        "社交通讯", "网页资讯", "办公协作", "云盘同步", "高速下载",
        "代理隧道", "P2P雷区", "系统控制"
    };
    return names[category <= 12 ? category : 0];
}

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t le32(const uint8_t *p)
{
    return le16(p) | ((uint32_t)le16(p + 2) << 16);
}

static uint32_t crc32_ieee(const uint8_t *p, size_t n)
{
    uint32_t crc = UINT32_MAX;
    while (n--) {
        crc ^= *p++;
        for (int i = 0; i < 8; i++)
            crc = (crc >> 1) ^ ((crc & 1u) ? UINT32_C(0xedb88320) : 0u);
    }
    return ~crc;
}

static int by_id(const void *x, const void *y)
{
    return (int)((const struct app *)x)->id - (int)((const struct app *)y)->id;
}

static const struct app *find_app(const struct oaf_db *db, uint16_t id)
{
    struct app key = { .id = id };
    return db && id ?
        bsearch(&key, db->apps, db->info.apps, sizeof(*db->apps), by_id) : NULL;
}

const char *oaf_app(const struct oaf_db *db, uint16_t id, uint8_t *category)
{
    const struct app *a = find_app(db, id);
    if (category)
        *category = a ? a->cat : 0;
    return a ? a->name : NULL;
}

/* Construct on demand in the inspecting process only. The resident
 * NFQUEUE worker neither pays for this memory nor handles these queries. */
struct oaf_entry *oaf_catalog(const struct oaf_db *db)
{
    if (!db)
        return NULL;
    struct oaf_entry *rows = calloc(db->info.apps ? db->info.apps : 1, sizeof(*rows));
    if (!rows)
        return NULL;
    for (uint32_t i = 0; i < db->info.apps; i++) {
        rows[i].id = db->apps[i].id;
        rows[i].name = db->apps[i].name;
    }
    for (uint32_t i = 1; i <= db->info.rules; i++) {
        const struct rule *r = db->rules + i;
        const struct app *a = find_app(db, r->app);
        if (!a) {
            free(rows);
            return NULL;
        }
        struct oaf_entry *e = rows + (a - db->apps);
        e->queues[queues[r->target]]++;
        e->categories |= (uint16_t)(1u << r->cat);
        if (r->kind == OAF_DOMAIN)
            e->domains++;
        else if (r->kind == OAF_PORT)
            e->ports++;
        else
            e->signatures++;
    }
    for (uint32_t i = 0; i < db->info.apps; i++)
        if (!rows[i].categories)
            rows[i].categories = (uint16_t)(1u << db->apps[i].cat);
    return rows;
}

const struct oaf_info *oaf_info(const struct oaf_db *db)
{
    return db ? &db->info : NULL;
}

void oaf_free(struct oaf_db *db)
{
    if (db) {
        free(db->apps);
        free(db->rules);
        free(db);
    }
}

static bool valid_utf8(const uint8_t *s, size_t len, bool label)
{
    const uint8_t *end = s + len;
    while (s < end) {
        uint8_t b = *s++;
        if (b < 0x80) {
            if (!b || (label && (b < 32 || b == 127)))
                return false;
            continue;
        }
        if (b < 0xc2 || b > 0xf4)
            return false;
        unsigned rest = b < 0xe0 ? 1 : b < 0xf0 ? 2 : 3;
        if ((size_t)(end - s) < rest ||
            (b == 0xe0 && *s < 0xa0) || (b == 0xed && *s >= 0xa0) ||
            (b == 0xf0 && *s < 0x90) || (b == 0xf4 && *s >= 0x90))
            return false;
        while (rest--)
            if ((*s++ & 0xc0) != 0x80)
                return false;
    }
    return true;
}

static bool ascii_token(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (p[i] <= 32 || p[i] > 126 || p[i] == ';')
            return false;
    return true;
}

static char lower_ascii(uint8_t c)
{
    return (char)(c >= 'A' && c <= 'Z' ? c + 32 : c);
}

static bool name_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
}

/* Wire patterns beginning with "*.domain" include the apex. Other '*'
 * characters are globs, not regexes. Empty DNS labels are never valid. */
static bool pattern(struct rule *r, const uint8_t *p, size_t len)
{
    if (len < 2 || len > 63)
        return false;
    if (p[0] == '*' && p[1] == '.') {
        p += 2;
        len -= 2;
    }
    if (!len || p[0] == '.' || p[len - 1] == '.')
        return false;
    for (size_t i = 0; i < len; i++) {
        char c = lower_ascii(p[i]);
        if (c == '*')
            r->glob = 1;
        else if (c == '.') {
            if (p[i - 1] == '.')
                return false;
        } else if (name_char(c))
            r->literal++;
        else
            return false;
        r->host[i] = c;
    }
    return r->literal >= 2;
}

static int hex_digit(uint8_t c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    c = (uint8_t)lower_ascii(c);
    return c >= 'a' && c <= 'f' ? (int)(c - 'a' + 10) : -1;
}

static int read_hex(const uint8_t **cur, const uint8_t *end, int max)
{
    int n = 0, digit;
    const uint8_t *p = *cur;
    while (p < end && (digit = hex_digit(*p)) >= 0) {
        n = 16 * n + digit;
        if (n > max)
            return -1;
        p++;
    }
    if (p == *cur)
        return -1;
    *cur = p;
    return n;
}

static bool dictionary(struct rule *r, const uint8_t *p, size_t len)
{
    const uint8_t *end = p + len;
    while (p < end) {
        if (r->count == 4)
            return false;
        int offset = read_hex(&p, end, 511);
        if (offset < 0 || p == end || *p++ != ':')
            return false;
        int value = read_hex(&p, end, 255), mask = 255;
        if (p < end && *p == '/') {
            p++;
            mask = read_hex(&p, end, 255);
        }
        if (value < 0 || mask < 0)
            return false;
        r->pred[r->count++] = (struct predicate){
            (uint16_t)offset, (uint8_t)value, (uint8_t)mask
        };
        if (p != end && (*p++ != '|' || p == end))
            return false;
    }
    return true;
}

static bool port_range(uint16_t lo, uint16_t hi)
{
    return lo ? lo <= hi : !hi;
}

static size_t signature(struct rule *r, const uint8_t *p, size_t left)
{
    if (left < 18)
        return 0;
    uint8_t nl = p[14], bl = p[15], ul = p[16], hl = p[17];
    size_t n = 18u + nl + bl + ul + hl;
    if (n > left || !nl || nl > 23 || bl > 95 || ul > 31 || hl > 31)
        return 0;
    r->proto = p[2];
    r->cat = p[3];
    r->app = le16(p + 4);
    r->sl = le16(p + 6);
    r->sh = le16(p + 8);
    r->dl = le16(p + 10);
    r->dh = le16(p + 12);
    if ((r->proto && r->proto != 6 && r->proto != 17) ||
        !port_range(r->sl, r->sh) || !port_range(r->dl, r->dh) ||
        (!r->sh && !r->dh && !bl && !ul && !hl) ||
        !ascii_token(p + 18, nl) || !dictionary(r, p + 18 + nl, bl))
        return 0;
    const uint8_t *uri = p + 18 + nl + bl;
    if (ul && (!ascii_token(uri, ul) || uri[0] == '@' || (ul == 1 && uri[0] == '-')))
        return 0;
    if (hl && !pattern(r, uri + ul, hl))
        return 0;
    memcpy(r->uri, uri, ul);
    r->kind = bl || hl || ul ? OAF_SIGNATURE : OAF_PORT;
    return n;
}

static unsigned host_bucket(const char *s)
{
    uint32_t h = UINT32_C(2166136261);
    while (*s)
        h = (h ^ (uint8_t)*s++) * UINT32_C(16777619);
    return h % HOST_BUCKETS;
}

static unsigned proto_index(uint8_t proto)
{
    return proto == 6 ? 1u : proto == 17 ? 2u : 0u;
}

static void index_rule(struct oaf_db *db, uint16_t i)
{
    struct rule *r = db->rules + i;
    uint16_t *head;
    if (r->kind == OAF_DOMAIN) {
        head = r->glob ? &db->wildcard : &db->suffix[host_bucket(r->host)];
    } else if (r->dl && r->dl == r->dh) {
        head = &db->ports[r->dl % PORT_BUCKETS];
    } else {
        head = &db->proto[proto_index(r->proto)];
    }
    r->next = *head;
    *head = i;
}

/* Optional icon packs are validated as part of the database transaction.
 * The bounded JSON reader checks the compiler's apps / cols / grid schema. */
enum json_type { J_VALUE, J_ROOT, J_APPS, J_COORD, J_POS, J_COLS };
struct json {
    const uint8_t *p, *end;
};

static bool take(struct json *j, uint8_t c)
{
    while (j->p < j->end && strchr(" \r\n\t", *j->p))
        j->p++;
    if (j->p == j->end || *j->p != c)
        return false;
    j->p++;
    return true;
}

static bool json_string(struct json *j)
{
    while (j->p < j->end) {
        uint8_t c = *j->p++;
        if (c < ' ')
            return false;
        if (c == '"')
            return true;
        if (c != '\\')
            continue;
        if (j->p == j->end)
            return false;
        c = *j->p++;
        if (c == 'u') {
            for (int k = 0; k < 4; k++)
                if (j->p == j->end || hex_digit(*j->p++) < 0)
                    return false;
        } else if (!strchr("\"\\/bfnrt", c))
            return false;
    }
    return false;
}

static bool digit_at(const struct json *j)
{
    return j->p < j->end && *j->p >= '0' && *j->p <= '9';
}

static bool json_number(struct json *j, enum json_type type)
{
    unsigned value = 0;
    if (type == J_VALUE && j->p < j->end && *j->p == '-')
        j->p++;
    if (!digit_at(j))
        return false;
    if (*j->p == '0')
        j->p++;
    else {
        do {
            if (value <= 256)
                value = 10 * value + (unsigned)(*j->p - '0');
            j->p++;
        } while (digit_at(j));
    }
    if (type == J_COLS)
        return value > 0 && value <= 256;
    if (type == J_POS)
        return true;
    if (j->p < j->end && *j->p == '.') {
        j->p++;
        if (!digit_at(j))
            return false;
        while (digit_at(j))
            j->p++;
    }
    if (j->p < j->end && (*j->p == 'e' || *j->p == 'E')) {
        j->p++;
        if (j->p < j->end && (*j->p == '+' || *j->p == '-'))
            j->p++;
        if (!digit_at(j))
            return false;
        while (digit_at(j))
            j->p++;
    }
    return true;
}

static bool json_value(struct json *j, enum json_type type, unsigned depth)
{
    if (depth > 16)
        return false;
    if (type == J_ROOT || type == J_APPS || type == J_VALUE) {
        if (take(j, '{')) {
            bool apps = false, cols = false;
            if (take(j, '}'))
                return type != J_ROOT;
            do {
                if (!take(j, '"'))
                    return false;
                const uint8_t *start = j->p;
                if (!json_string(j))
                    return false;
                size_t n = (size_t)(j->p - start - 1);
                enum json_type sub = J_VALUE;
                if (type == J_ROOT && n == 4 && !memcmp(start, "apps", 4)) {
                    if (apps)
                        return false;
                    apps = true;
                    sub = J_APPS;
                } else if (type == J_ROOT && n == 4 && !memcmp(start, "cols", 4)) {
                    if (cols)
                        return false;
                    cols = true;
                    sub = J_COLS;
                } else if (type == J_APPS) {
                    if (!n)
                        return false;
                    for (size_t i = 0; i < n; i++)
                        if (start[i] < '0' || start[i] > '9')
                            return false;
                    sub = J_COORD;
                }
                if (!take(j, ':') || !json_value(j, sub, depth + 1))
                    return false;
            } while (take(j, ','));
            return take(j, '}') && (type != J_ROOT || apps);
        }
        if (type != J_VALUE)
            return false;
    }
    if (type == J_COORD || type == J_VALUE) {
        if (take(j, '[')) {
            unsigned count = 0;
            if (take(j, ']'))
                return type != J_COORD;
            do {
                enum json_type sub = type == J_COORD && count < 2 ? J_POS : J_VALUE;
                if (!json_value(j, sub, depth + 1))
                    return false;
                count++;
            } while (take(j, ','));
            return take(j, ']') && (type != J_COORD || count >= 2);
        }
        if (type == J_COORD)
            return false;
        if (take(j, '"'))
            return json_string(j);
        static const char *const tokens[] = { "true", "false", "null" };
        for (size_t k = 0; k < 3; k++) {
            size_t n = strlen(tokens[k]);
            if ((size_t)(j->end - j->p) >= n && !memcmp(j->p, tokens[k], n)) {
                j->p += n;
                return true;
            }
        }
    }
    if (take(j, 0) || j->p == j->end)
        return false;
    return json_number(j, type);
}

struct icons {
    uint32_t size[2], crc[2], got[2], seq[2];
    uint8_t *data;
};

static size_t icon_record(struct icons *ic, const uint8_t *p, size_t left)
{
    if (*p == 5) {
        if (ic->data || left < 20 || p[1] != 1 || le16(p + 2))
            return 0;
        for (unsigned k = 0; k < 2; k++) {
            ic->size[k] = le32(p + 4 + 4 * k);
            ic->crc[k] = le32(p + 12 + 4 * k);
            if (ic->size[k] < (k ? 1u : 12u) || ic->size[k] > MAX_ICON)
                return 0;
        }
        size_t total = ic->size[0] + ic->size[1];
        if (total > left - 20)
            return 0;
        ic->data = malloc(total);
        return ic->data ? 20 : 0;
    }
    if (!ic->data || left < 6 || p[1] > 1)
        return 0;
    unsigned k = p[1], n = le16(p + 4);
    if (!n || n > left - 6 || n > ic->size[k] - ic->got[k] ||
        le16(p + 2) != ic->seq[k])
        return 0;
    memcpy(ic->data + (k ? ic->size[0] : 0) + ic->got[k], p + 6, n);
    ic->got[k] += n;
    ic->seq[k]++;
    return 6 + n;
}

static bool icons_ok(const struct icons *ic)
{
    if (!ic->data)
        return true;
    const uint8_t *json = ic->data + ic->size[0];
    if (ic->size[0] != ic->got[0] || ic->size[1] != ic->got[1] ||
        crc32_ieee(ic->data, ic->size[0]) != ic->crc[0] ||
        crc32_ieee(json, ic->size[1]) != ic->crc[1] ||
        memcmp(ic->data, "RIFF", 4) || memcmp(ic->data + 8, "WEBP", 4) ||
        !valid_utf8(json, ic->size[1], false))
        return false;
    struct json j = {json, json + ic->size[1]};
    return json_value(&j, J_ROOT, 0) && !take(&j, 0) && j.p == j.end;
}

static size_t record(struct oaf_db *db, struct icons *ic, const uint8_t *p, size_t left)
{
    if (!left)
        return 0;
    if (*p == 4 || *p == 5)
        return db->info.version == 3 ? icon_record(ic, p, left) : 0;
    if (*p == 3) {
        if (left < 5 || p[1] > 12 || !le16(p + 2) ||
            !p[4] || p[4] > 55 || p[4] > left - 5 ||
            !valid_utf8(p + 5, p[4], true))
            return 0;
        struct app *a = db->apps + db->info.apps++;
        a->cat = p[1];
        a->id = le16(p + 2);
        memcpy(a->name, p + 5, p[4]);
        return 5u + p[4];
    }
    if (db->info.rules >= MAX_DOMAINS + MAX_SIGS || left < 6 || p[1] >= sizeof(queues))
        return 0;
    struct rule *r = db->rules + ++db->info.rules;
    r->target = p[1];
    size_t n;
    if (*p == 1) {
        if (++db->info.domains > MAX_DOMAINS || p[5] > left - 6 ||
            !pattern(r, p + 6, p[5]))
            return 0;
        r->kind = OAF_DOMAIN;
        r->cat = p[2];
        r->app = le16(p + 3);
        n = 6u + p[5];
    } else if (*p == 2) {
        n = signature(r, p, left);
        if (++db->info.signatures > MAX_SIGS || !n)
            return 0;
    } else
        return 0;
    if (r->cat > 12 || !r->app)
        return 0;
    index_rule(db, (uint16_t)db->info.rules);
    return n;
}

struct oaf_db *oaf_load(const char *path, char *err, size_t errlen)
{
    return oaf_load_artwork(path, err, errlen, NULL);
}

struct oaf_db *oaf_load_artwork(const char *path, char *err, size_t errlen,
                                struct oaf_artwork *art)
{
    if (art)
        *art = (struct oaf_artwork){0};
    struct oaf_db *db = NULL;
    uint8_t head[28], *body = NULL;
    struct icons ic = {0};
    const char *problem = "cannot open oaf.db";
    FILE *fp = path ? fopen(path, "rb") : NULL;
    if (!fp)
        goto done;
    problem = "invalid ZOAF header";
    if (fread(head, 1, sizeof(head), fp) != sizeof(head) || memcmp(head, "ZOAF", 4))
        goto done;
    uint16_t ver = le16(head + 4);
    uint32_t count = le32(head + 16), bytes = le32(head + 20), crc = le32(head + 24);
    if ((ver != 2 && ver != 3) || le16(head + 6) || count > MAX_RECORDS ||
        bytes > MAX_PAYLOAD || count > bytes / 6)
        goto done;
    problem = "out of memory";
    body = malloc(bytes ? bytes : 1);
    if (!body)
        goto done;
    problem = "invalid ZOAF length or CRC32";
    if (fread(body, 1, bytes, fp) != bytes || fgetc(fp) != EOF || ferror(fp) ||
        crc32_ieee(body, bytes) != crc)
        goto done;
    problem = "out of memory";
    db = calloc(1, sizeof(*db));
    if (!db)
        goto done;
    db->info.version = ver;
    db->info.bytes = bytes + (uint32_t)sizeof(head);
    db->info.crc32 = crc;
    uint32_t max_rules = count < MAX_DOMAINS + MAX_SIGS ? count : MAX_DOMAINS + MAX_SIGS;
    db->rules = calloc(max_rules + 1, sizeof(*db->rules));
    db->apps = calloc(count ? count : 1, sizeof(*db->apps));
    if (!db->rules || !db->apps)
        goto done;
    size_t off = 0;
    problem = "invalid ZOAF record";
    for (uint32_t i = 0; i < count; i++) {
        size_t n = record(db, &ic, body + off, bytes - off);
        if (!n) {
            if (err && errlen)
                snprintf(err, errlen, "%s #%u", problem, (unsigned)(i + 1));
            problem = "";
            goto done;
        }
        off += n;
    }
    problem = "trailing ZOAF records";
    if (off != bytes)
        goto done;
    problem = "invalid ZOAF icon pack";
    if (!icons_ok(&ic))
        goto done;
    problem = "duplicate ZOAF application ID";
    qsort(db->apps, db->info.apps, sizeof(*db->apps), by_id);
    for (uint32_t i = 1; i < db->info.apps; i++)
        if (db->apps[i - 1].id == db->apps[i].id)
            goto done;
    problem = "unknown ZOAF application ID";
    for (uint32_t i = 1; i <= db->info.rules; i++) {
        struct rule *r = db->rules + i;
        uint8_t cat;
        if (!oaf_app(db, r->app, &cat))
            goto done;
        if (!r->cat)
            r->cat = cat ? cat : default_cat[r->target];
        db->info.queues[queues[r->target]]++;
    }
    if (art && ic.data) {
        art->data = ic.data;
        art->sprite = ic.size[0];
        art->grid = ic.size[1];
        ic.data = NULL;
    }
    problem = NULL;
done:
    if (fp)
        fclose(fp);
    free(body);
    free(ic.data);
    if (err && errlen && (!problem || *problem))
        snprintf(err, errlen, "%s", problem ? problem : "");
    if (problem) {
        oaf_free(db);
        db = NULL;
    }
    return db;
}

static bool normalize_host(const char *s, char host[254])
{
    if (!s || !*s)
        return false;
    size_t i = 0, label = 0;
    while (s[i]) {
        char c = lower_ascii((uint8_t)s[i]);
        if (c == '.' && label && !s[i + 1])
            break;
        if (i == 253)
            return false;
        if (c == '.') {
            if (!label)
                return false;
            label = 0;
        } else if (!name_char(c) || ++label > 63)
            return false;
        host[i++] = c;
    }
    host[i] = 0;
    return label != 0;
}

/* Iterative star matching. A star may span DNS labels, while the start of
 * a non-star pattern has to be at a label boundary. */
static bool glob_match(const char *s, const char *pat)
{
    const char *retry = NULL, *star = NULL;
    while (*s) {
        if (*pat == '*') {
            star = ++pat;
            retry = s;
        } else if (*s == *pat) {
            s++;
            pat++;
        } else if (star) {
            s = ++retry;
            pat = star;
        } else
            return false;
    }
    while (*pat == '*')
        pat++;
    return !*pat;
}

static bool host_match(const struct rule *r, const char *host)
{
    if (!host)
        return false;
    if (r->glob && *r->host == '*')
        return glob_match(host, r->host);
    bool single = !r->glob && !strchr(r->host, '.');
    size_t n = strlen(r->host);
    for (const char *s = host; s; ) {
        const char *dot = strchr(s, '.');
        if (r->glob ? glob_match(s, r->host) :
            single && dot ? (size_t)(dot - s) == n && !memcmp(s, r->host, n) :
                            !strcmp(s, r->host))
            return true;
        s = dot ? dot + 1 : NULL;
    }
    return false;
}

static uint16_t domain_lookup(const struct oaf_db *db, const char *host)
{
    for (const char *s = host; s; ) {
        uint16_t head = db->suffix[host_bucket(s)];
        for (uint16_t i = head; i; i = db->rules[i].next)
            if (!strcmp(s, db->rules[i].host))
                return i;
        const char *dot = strchr(s, '.');
        s = dot ? dot + 1 : NULL;
    }
    uint16_t best = 0;
    for (uint16_t i = db->wildcard; i; i = db->rules[i].next) {
        const struct rule *r = db->rules + i;
        if (r->literal > db->rules[best].literal && host_match(r, host))
            best = i;
    }
    return best;
}

static bool signature_match(const struct rule *r, const struct oaf_query *q, const char *host)
{
    if ((q->skip_ports && r->kind == OAF_PORT) ||
        (r->proto && r->proto != q->proto) ||
        (r->sl && (q->sport < r->sl || q->sport > r->sh)) ||
        (r->dl && (q->dport < r->dl || q->dport > r->dh)) ||
        (r->count && !q->payload))
        return false;
    for (uint8_t i = 0; i < r->count; i++) {
        const struct predicate *p = r->pred + i;
        if (p->offset >= q->payload_len ||
            (q->payload[p->offset] & p->mask) != (p->value & p->mask))
            return false;
    }
    return (!*r->host || host_match(r, host)) &&
           (!*r->uri || (q->uri && strstr(q->uri, r->uri)));
}

/* Specific host suffixes outrank generic byte/port signatures. On an equal
 * host, the signature with the most supporting evidence wins. */
static uint32_t priority(const struct rule *r)
{
    unsigned evidence = *r->host ? (r->glob ? 3 : 4) : r->kind == OAF_SIGNATURE ? 2 : 1;
    return (uint32_t)evidence << 24 | (uint32_t)r->literal << 16 |
           (uint32_t)r->count << 12 | (uint32_t)strlen(r->uri) << 6 |
           (r->dl ? (r->dl == r->dh ? 16u : 8u) : 0u) |
           (r->sl ? (r->sl == r->sh ? 4u : 2u) : 0u) | !!r->proto;
}

static int result(const struct oaf_db *db, uint16_t idx, struct oaf_hit *hit)
{
    if (!idx)
        return 0;
    const struct rule *r = db->rules + idx;
    *hit = (struct oaf_hit){
        .app_id = r->app, .category = r->cat, .queue = queues[r->target],
        .kind = r->kind, .rule_id = idx, .name = oaf_app(db, r->app, NULL)
    };
    return 1;
}

int oaf_match_domain(const struct oaf_db *db, const char *host, struct oaf_hit *hit)
{
    char name[254];
    if (!hit)
        return 0;
    *hit = (struct oaf_hit){0};
    return db && normalize_host(host, name) && result(db, domain_lookup(db, name), hit);
}

int oaf_match(const struct oaf_db *db, const struct oaf_query *q, struct oaf_hit *hit)
{
    if (!hit)
        return 0;
    *hit = (struct oaf_hit){0};
    if (!db || !q || !proto_index(q->proto))
        return 0;
    char name[254];
    const char *host = normalize_host(q->host, name) ? name : NULL;
    uint16_t best = host ? domain_lookup(db, host) : 0;
    uint32_t score = best ? priority(db->rules + best) : 0;
    uint16_t list[] = {db->ports[q->dport % PORT_BUCKETS],
                       db->proto[proto_index(q->proto)], db->proto[0]};
    for (size_t k = 0; k < 3; k++) {
        for (uint16_t i = list[k]; i; i = db->rules[i].next) {
            const struct rule *r = db->rules + i;
            if (!signature_match(r, q, host))
                continue;
            uint32_t rank = priority(r);
            if (rank > score || (rank == score && i > best)) {
                score = rank;
                best = i;
            }
        }
    }
    return result(db, best, hit);
}
