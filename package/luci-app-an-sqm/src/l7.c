/* SPDX-License-Identifier: GPL-2.0-only
 * Bounded, allocation-free classification of visible client metadata.
 * No per-flow state. Each invocation starts at application offset zero.
 */
#include "l7.h"
#ifdef __KERNEL__
#include <linux/string.h>
#else
#include <string.h>
#endif

typedef unsigned char byte;

static unsigned int get16(const byte *p)
{
    return ((unsigned int)p[0] << 8) | p[1];
}

static int digit(byte ch)
{
    return ch >= '0' && ch <= '9';
}

static byte lower(byte ch)
{
    return (byte)((ch >= 'A' && ch <= 'Z') ? (ch | 0x20) : ch);
}

static int text_is(const byte *p, size_t n, const char *word)
{
    size_t i;

    for (i = 0; i < n; i++)
        if (!word[i] || lower(p[i]) != (byte)word[i])
            return 0;
    return !word[n];
}

/* Only DNS-style ASCII labels. Internationalized names must already be
 * in A-label form. Never retain an IP literal as an application name. */
static int name_copy(char *dst, const byte *src, size_t n, int dns)
{
    size_t i, label = 0;
    int all_numeric = 1;

    if (n && src[n - 1] == '.')
        n--;
    if (!n || n > 253)
        return 0;
    for (i = 0; i < n; i++) {
        byte c = lower(src[i]);
        if (c == '.') {
            if (!label || src[i - 1] == '-')
                return 0;
            label = 0;
        } else {
            if (!(digit(c) || (c >= 'a' && c <= 'z') || (dns && c == '_') ||
                  (c == '-' && label)) || ++label > 63)
                return 0;
            if (!digit(c))
                all_numeric = 0;
        }
        dst[i] = (char)c;
    }
    if (!label || src[n - 1] == '-')
        return 0;
    dst[n] = 0;
    if (all_numeric && !dns)
        dst[0] = 0;
    return 1;
}

/* TLS handshake records may split even an extension length field. Consume
 * fragments in place rather than allocating a second ClientHello buffer. */
struct tls_cursor {
    const byte *p;
    size_t wire, span, left;
    int partial;
};

static int tls_read(struct tls_cursor *t, void *out, size_t count)
{
    byte *dst = out;
    if (count > t->left)
        return 0;
    t->left -= count;
    while (count) {
        size_t n;
        if (!t->span) {
            if ((t->wire && t->p[0] != 22) ||
                (t->wire >= 2 && t->p[1] != 3) ||
                (t->wire >= 3 && (!t->p[2] || t->p[2] > 3)))
                return 0;
            if (t->wire < 5) {
                t->partial = 1;
                return 0;
            }
            t->span = get16(t->p + 3);
            if (!t->span || t->span > L7_MAX_BYTES - 5)
                return 0;
            t->p += 5;
            t->wire -= 5;
            if (t->span > t->wire) {
                t->partial = 1;
                return 0;
            }
        }
        n = t->span < count ? t->span : count;
        if (dst) {
            memcpy(dst, t->p, n);
            dst += n;
        }
        count -= n;
        t->p += n;
        t->wire -= n;
        t->span -= n;
    }
    return 1;
}

static int tls_sni(struct tls_cursor *t, size_t n, struct l7_info *out)
{
    byte h[3];
    int seen = 0;

    if (n < 6 || !tls_read(t, h, 2) || get16(h) != n - 2)
        return 0;
    n -= 2;
    while (n) {
        size_t k;
        if (n < 3 || !tls_read(t, h, 3))
            return 0;
        n -= 3;
        k = get16(h + 1);
        if (!k || k > n)
            return 0;
        if (!h[0]) {
            if (seen || k > 253 || !tls_read(t, out->host, k) ||
                !name_copy(out->host, (const byte *)out->host, k, 0))
                return 0;
            if (!out->host[0]) out->flags |= L7_F_LITERAL;
            seen = 1;
        } else if (!tls_read(t, NULL, k)) {
            return 0;
        }
        n -= k;
    }
    return 1;
}

static int tls_alpn(struct tls_cursor *t, size_t n, struct l7_info *out)
{
    byte h[2];
    int first = 1;
    if (n < 4 || !tls_read(t, h, 2) || get16(h) != n - 2)
        return 0;
    n -= 2;
    while (n) {
        size_t i;
        if (!tls_read(t, h, 1) || !h[0] || h[0] > n - 1)
            return 0;
        if (first && h[0] < sizeof(out->alpn)) {
            if (!tls_read(t, out->alpn, h[0]))
                return 0;
            out->alpn[h[0]] = 0;
            for (i = 0; i < h[0]; i++) {
                byte ch = (byte)out->alpn[i];
                if (ch < 33 || ch > 126) {
                    memset(out->alpn, 0, sizeof(out->alpn));
                    break;
                }
            }
        } else {
            if (first)
                out->flags |= L7_F_ALPN_LONG;
            if (!tls_read(t, NULL, h[0]))
                return 0;
        }
        first = 0;
        n -= 1u + h[0];
    }
    return 1;
}

/* DTLS uses a distinct record/handshake header and an extra cookie
 * vector. Only parse an entire initial ClientHello in one datagram.
 * TLS over TCP continues to allow a handshake split across records. */
static enum l7_status client_hello(const byte *p, size_t len, struct l7_info *out,
                                    int dtls)
{
    struct tls_cursor t = {p, len, 0, 4, 0};
    byte h[4];
    unsigned int seen = 0;
    size_t n;

    if (dtls) {
        if (len < 25 || p[0] != 22 || p[1] != 0xfe ||
            (p[2] != 0xff && p[2] != 0xfd) || get16(p + 3) != 0 ||
            get16(p + 11) != len - 13 || p[13] != 1 ||
            p[14] || get16(p + 15) != len - 25 ||
            p[19] || p[20] || p[21] || memcmp(p + 14, p + 22, 3))
            return L7_UNKNOWN;
        t.p = p + 25;
        t.wire = t.span = t.left = len - 25;
        if (!tls_read(&t, h, 2) || h[0] != 0xfe || (h[1] != 0xff && h[1] != 0xfd))
            goto fail;
    } else {
        if (!tls_read(&t, h, 4) || h[0] != 1)
            goto fail;
        t.left = ((size_t)h[1] << 16) | get16(h + 2);
        if (t.left > L7_MAX_BYTES - 9 || !tls_read(&t, h, 2) ||
            h[0] != 3 || !h[1] || h[1] > 3)
            goto fail;
    }
    if (!tls_read(&t, NULL, 32) || !tls_read(&t, h, 1) ||
        h[0] > 32 || !tls_read(&t, NULL, h[0]))
        goto fail;
    if (dtls && (!tls_read(&t, h, 1) || !tls_read(&t, NULL, h[0])))
        goto fail;
    if (!tls_read(&t, h, 2))
        goto fail;
    n = get16(h);
    if (n < 2 || (n & 1) || !tls_read(&t, NULL, n) ||
        !tls_read(&t, h, 1) || !h[0] || !tls_read(&t, NULL, h[0]))
        goto fail;
    if (t.left && (!tls_read(&t, h, 2) || get16(h) != t.left))
        goto fail;
    while (t.left) {
        unsigned int type;
        if (!tls_read(&t, h, 4))
            goto fail;
        type = get16(h);
        n = get16(h + 2);
        if (n > t.left)
            goto fail;
        if (type == 0) {
            if ((seen & 1u) || !tls_sni(&t, n, out))
                goto fail;
            seen |= 1u;
        } else if (type == 16) {
            if ((seen & 2u) || !tls_alpn(&t, n, out))
                goto fail;
            seen |= 2u;
        } else {
            if (type == 0xfe0d) {
                if (out->flags & L7_F_ECH)
                    goto fail;
                out->flags |= L7_F_ECH;
            }
            if (!tls_read(&t, NULL, n))
                goto fail;
        }
    }
    /* Cover names and outer ALPN may not describe the application. */
    if (out->flags & L7_F_ECH) {
        memset(out->host, 0, sizeof(out->host));
        memset(out->alpn, 0, sizeof(out->alpn));
    }
    out->proto = dtls ? L7_DTLS : L7_TLS;
    return L7_FOUND;
fail:
    return t.partial ? L7_MORE : L7_UNKNOWN;
}

/* The caller supplies the complete 12-byte header. */
static int dns_query_header(const byte *p)
{
    return !(get16(p + 2) & ~0x0130u) && get16(p + 4) == 1 &&
           !get16(p + 6) && !get16(p + 8) && get16(p + 10) <= 1;
}

/* A single uncompressed IN question. A standard EDNS OPT may follow. */
static int dns_question(const byte *p, size_t len, struct l7_info *out)
{
    size_t pos = 12, k = 0;
    if (len < 17 || !dns_query_header(p))
        return 0;
    for (;;) {
        size_t n;
        if (pos >= len)
            return 0;
        n = p[pos++];
        if (!n)
            break;
        if (k)
            out->host[k++] = '.';
        if (n > 63 || n > len - pos || n + k > 253 ||
            memchr(p + pos, '.', n))
            return 0;
        memcpy(out->host + k, p + pos, n);
        k += n;
        pos += n;
    }
    if (len - pos < 4 || !get16(p + pos) || get16(p + pos + 2) != 1 ||
        (k && !name_copy(out->host, (const byte *)out->host, k, 1)))
        return 0;
    pos += 4;
    if (get16(p + 10)) {
        if (len - pos < 11 || p[pos] || get16(p + pos + 1) != 41 ||
            get16(p + pos + 5) ||
            get16(p + pos + 9) != len - pos - 11)
            return 0;
        pos += 11;
        while (pos < len) {
            if (len - pos < 4 || get16(p + pos + 2) > len - pos - 4)
                return 0;
            pos += 4u + get16(p + pos + 2);
        }
    }
    if (pos != len)
        return 0;
    out->proto = L7_DNS;
    return 1;
}

/* RFC 8489 / RFC 8656. Require message framing, magic cookie, correctly
 * padded attributes and the defining attributes of each TURN request.
 * ChannelData lacks the cookie and is intentionally not inferred. */
static enum l7_proto stun_message(const byte *p, size_t n)
{
    size_t pos = 20;
    unsigned int type, attr = 0;
    if (n < 20 || n % 4 || get16(p + 2) != n - 20 ||
        memcmp(p + 4, "\x21\x12\xa4\x42", 4))
        return L7_NONE;
    type = get16(p);
    while (pos < n) {
        size_t len = get16(p + pos + 2);
        const byte *v = p + pos + 4;
        if (len > n - pos - 4)
            return L7_NONE;
        switch (get16(p + pos)) {
        case 0x0019: /* REQUESTED-TRANSPORT */
            if (len == 4 && (v[0] == 17 || v[0] == 6))
                attr |= 1;
            break;
        case 0x0012: /* XOR-PEER-ADDRESS */
            if ((len == 8 && v[1] == 1) || (len == 20 && v[1] == 2))
                attr |= 2;
            break;
        case 0x000c: /* CHANNEL-NUMBER */
            if (len == 4 && get16(v) >= 0x4000 && get16(v) <= 0x7fff)
                attr |= 4;
            break;
        case 0x0013: /* DATA */
            attr |= 8;
            break;
        }
        pos += 4 + ((len + 3) & ~(size_t)3);
    }
    if ((type & ~0x0110u) == 1)
        return L7_STUN;
    if ((type == 3 && (attr & 1)) || type == 4 ||
        (type == 8 && (attr & 2)) || (type == 9 && (attr & 6) == 6) ||
        ((type == 0x16 || type == 0x17) && (attr & 10) == 10))
        return L7_TURN;
    return L7_NONE;
}

/* Compound RTCP. A matching SDES CNAME after the first report reduces
 * accidental matches on opaque UDP. No report or identifier is retained. */
static int rtcp_compound(const byte *p, size_t n)
{
    size_t report, sdes, off;
    if (n < 20 || (n & 3) || (p[0] & 0xe0) != 0x80 ||
        (p[1] != 200 && p[1] != 201))
        return 0;
    report = (get16(p + 2) + 1u) * 4;
    if (report != (p[1] == 200 ? 28u : 8u) + (p[0] & 31u) * 24u ||
        report > n - 12 || p[report] != 0x81 || p[report + 1] != 202 ||
        memcmp(p + 4, p + report + 4, 4))
        return 0;
    sdes = (get16(p + report + 2) + 1u) * 4;
    if (sdes != n - report || p[report + 8] != 1 || !p[report + 9])
        return 0;
    off = report + 8;
    while (off < n && p[off]) {
        if (n - off < 2 || p[off + 1] > n - off - 2)
            return 0;
        off += 2 + p[off + 1];
    }
    if (off >= n || n - off > 4)
        return 0;
    while (off < n)
        if (p[off++]) return 0;
    return 1;
}

/* Only public QUIC Initial framing. Do not inspect protected payload. */
static int varlen(const byte *p, size_t n, size_t *pos, size_t *value)
{
    size_t bytes, v, i;
    if (*pos >= n)
        return 0;
    bytes = (size_t)1 << (p[*pos] >> 6);
    if (bytes > n - *pos)
        return 0;
    v = p[(*pos)++] & 63;
    for (i = 1; i < bytes; i++) {
        if (v > (L7_MAX_BYTES >> 8))
            return 0;
        v = (v << 8) | p[(*pos)++];
    }
    if (v > n - *pos)
        return 0;
    *value = v;
    return 1;
}

static int quic_initial(const byte *p, size_t n)
{
    size_t pos, len;
    if (n < 1200 ||
        !(((p[0] & 0xf0) == 0xc0 && !memcmp(p + 1, "\0\0\0\1", 4)) ||
          ((p[0] & 0xf0) == 0xd0 && !memcmp(p + 1, "\x6b\x33\x43\xcf", 4))))
        return 0;
    if (p[5] < 8 || p[5] > 20)
        return 0;
    pos = 6 + p[5];
    if (p[pos] > 20)
        return 0;
    pos += 1u + p[pos];
    if (!varlen(p, n, &pos, &len))
        return 0;
    pos += len;
    return varlen(p, n, &pos, &len) && len >= 20;
}

/* Parse the first request only. Unknown methods and obsolete header folding
 * are deliberately not promoted to a domain match. */
static int field_char(byte c)
{
    return digit(c) || (lower(c) >= 'a' && lower(c) <= 'z') ||
           (c && strchr("!#$%&'*+-.^_`|~", c) != NULL);
}

static int authority(char *name, const byte *s, size_t n, int require_port)
{
    size_t i;
    unsigned int port = 0;
    int ipv6 = 0;
    if (!n)
        return 0;
    if (s[0] == '[') {
        for (i = 1; i < n && s[i] != ']'; i++)
            if (!digit(s[i]) && s[i] != ':' && s[i] != '.' &&
                !(lower(s[i]) >= 'a' && lower(s[i]) <= 'f'))
                return 0;
        if (i >= n || i < 3 || !memchr(s, ':', i))
            return 0;
        ipv6 = 1;
        i++;
    } else {
        for (i = 0; i < n && s[i] != ':'; i++)
            ;
    }
    if (!i || (!ipv6 && !name_copy(name, s, i, 0)))
        return 0;
    if (i == n)
        return !require_port;
    if (s[i++] != ':' || i == n || n - i > 5)
        return 0;
    while (i < n) {
        if (!digit(s[i]))
            return 0;
        port = port * 10 + s[i++] - '0';
    }
    return port > 0 && port <= 65535;
}

static int target(struct l7_info *out, const byte *s, size_t n, int connect,
                  int rtsp, int *proxy)
{
    size_t i = 0;
    int slash = 0;
    if (memchr(s, '#', n))
        return 0;
    if (connect) {
        *proxy = 1;
        return authority(out->host, s, n, 1);
    }
    if (n >= 7 && text_is(s, 7, rtsp ? "rtsp://" : "http://"))
        i = 7;
    else if (n >= 8 && text_is(s, 8, rtsp ? "rtsps://" : "https://"))
        i = 8;
    if (rtsp && !i && !(n == 1 && s[0] == '*'))
        return 0;
    if (i) {
        size_t end = i;
        while (end < n && s[end] != '/' && s[end] != '?')
            end++;
        if (!authority(out->host, s + i, end - i, 0))
            return 0;
        *proxy = 1;
        n -= end;
        s += end;
        slash = !n || s[0] == '?';
    } else if (!n || (s[0] != '/' && !(n == 1 && s[0] == '*'))) {
        return 0;
    }
    if (n + (size_t)slash >= sizeof(out->uri)) {
        out->flags |= L7_F_URI_LONG;
    } else {
        if (slash)
            out->uri[0] = '/';
        memcpy(out->uri + slash, s, n);
        out->uri[n + (size_t)slash] = 0;
    }
    return 1;
}

/* 1 for complete, 0 for incomplete, -1 for malformed. */
static int line_len(const byte *s, size_t n, size_t *length)
{
    size_t i;
    for (i = 0; i < n; i++) {
        byte c = s[i];
        if (c == '\r') {
            if (i + 1 == n)
                return 0;
            *length = i;
            return s[i + 1] == '\n' ? 1 : -1;
        }
        if ((c < 32 && c != '\t') || c == 127)
            return -1;
    }
    return 0;
}

enum { HTTP_METHOD = 1, SIP_METHOD = 2, CONNECT_METHOD = 4, RTSP_METHOD = 8 };

static unsigned int method_prefix(const byte *p, size_t n, size_t *off)
{
    static const struct {
        const char *word;
        unsigned int flags;
    } methods[] = {
        {"GET ", HTTP_METHOD}, {"POST ", HTTP_METHOD}, {"HEAD ", HTTP_METHOD},
        {"PUT ", HTTP_METHOD}, {"PATCH ", HTTP_METHOD}, {"TRACE ", HTTP_METHOD},
        {"DELETE ", HTTP_METHOD}, {"CONNECT ", HTTP_METHOD | CONNECT_METHOD},
        {"PROPFIND ", HTTP_METHOD}, {"PROPPATCH ", HTTP_METHOD},
        {"MKCOL ", HTTP_METHOD}, {"COPY ", HTTP_METHOD}, {"MOVE ", HTTP_METHOD},
        {"LOCK ", HTTP_METHOD}, {"UNLOCK ", HTTP_METHOD},
        {"OPTIONS ", HTTP_METHOD | SIP_METHOD | RTSP_METHOD}, {"INVITE ", SIP_METHOD},
        {"DESCRIBE ", RTSP_METHOD}, {"SETUP ", RTSP_METHOD},
        {"PLAY ", RTSP_METHOD}, {"PAUSE ", RTSP_METHOD},
        {"PLAY_NOTIFY ", RTSP_METHOD}, {"TEARDOWN ", RTSP_METHOD},
        {"GET_PARAMETER ", RTSP_METHOD}, {"SET_PARAMETER ", RTSP_METHOD},
        {"REDIRECT ", RTSP_METHOD}, {"ANNOUNCE ", RTSP_METHOD},
        {"RECORD ", RTSP_METHOD},
        {"ACK ", SIP_METHOD}, {"BYE ", SIP_METHOD}, {"REGISTER ", SIP_METHOD},
        {"CANCEL ", SIP_METHOD}, {"MESSAGE ", SIP_METHOD}, {"INFO ", SIP_METHOD},
        {"SUBSCRIBE ", SIP_METHOD}, {"NOTIFY ", SIP_METHOD},
        {"UPDATE ", SIP_METHOD}, {"REFER ", SIP_METHOD}, {"PRACK ", SIP_METHOD}
    };
    size_t i;
    for (i = 0; i < sizeof(methods) / sizeof(methods[0]); i++) {
        size_t k = strlen(methods[i].word);
        if (!memcmp(p, methods[i].word, n < k ? n : k)) {
            *off = k;
            return methods[i].flags;
        }
    }
    return 0;
}

static int list_has_token(const byte *p, size_t n, const char *token)
{
    size_t i = 0;
    while (i < n) {
        size_t start, end;
        while (i < n && (p[i] == ' ' || p[i] == '\t' || p[i] == ','))
            i++;
        start = i;
        while (i < n && p[i] != ',')
            i++;
        end = i;
        while (end > start && (p[end - 1] == ' ' || p[end - 1] == '\t'))
            end--;
        if (text_is(p + start, end - start, token))
            return 1;
    }
    return 0;
}

/* RFC 6455 opening request. Validate the public header's wire shape only. */
static int websocket_nonce(const byte *p, size_t n)
{
    if (n != 24 || p[22] != '=' || p[23] != '=')
        return 0;
    for (size_t i = 0; i < 22; i++) {
        byte c = lower(p[i]);
        if (!(c >= 'a' && c <= 'z') && !digit(c) && c != '+' && c != '/')
            return 0;
    }
    return p[21] == 'A' || p[21] == 'Q' || p[21] == 'g' || p[21] == 'w';
}

static enum l7_status request(const byte *p, size_t n, size_t start,
                              unsigned int methods, struct l7_info *out)
{
    size_t pos, len, end, version;
    int sip, rtsp, proxy = 0, host = 0, upgrade = 0;
    unsigned int fields = 0;
    char check[254];
    int line = line_len(p, n, &len);

    if (line <= 0)
        return line ? L7_UNKNOWN : L7_MORE;
    for (end = start; end < len && p[end] != ' '; end++)
        if (p[end] < 33 || p[end] > 126)
            return L7_UNKNOWN;
    if (end == start || end >= len)
        return L7_UNKNOWN;
    version = len - (end + 1);
    sip = version == 7 && !memcmp(p + end + 1, "SIP/2.0", 7);
    rtsp = version == 8 && (!memcmp(p + end + 1, "RTSP/1.0", 8) ||
                            !memcmp(p + end + 1, "RTSP/2.0", 8));
    if (sip) {
        size_t k = end - start;
        if (!(methods & SIP_METHOD) ||
            !((k > 4 && (text_is(p + start, 4, "sip:") ||
                         text_is(p + start, 4, "tel:"))) ||
              (k > 5 && text_is(p + start, 5, "sips:"))))
            return L7_UNKNOWN;
    } else if (rtsp) {
        if (!(methods & RTSP_METHOD) ||
            (p[start] == '*' && memcmp(p, "OPTIONS ", 8)) ||
            !target(out, p + start, end - start, 0, 1, &proxy))
            return L7_UNKNOWN;
    } else {
        if (!(methods & HTTP_METHOD) || version != 8 ||
            memcmp(p + end + 1, "HTTP/1.", 7) ||
            (p[len - 1] != '0' && p[len - 1] != '1') ||
            !target(out, p + start, end - start, methods & CONNECT_METHOD, 0, &proxy))
            return L7_UNKNOWN;
        if (p[len - 1] == '1')
            host = -1; /* Required for HTTP/1.1. */
        upgrade = host == -1 && start == 4 && !memcmp(p, "GET ", 4);
    }
    pos = len + 2;
    for (;;) {
        const byte *s = p + pos;
        size_t colon = 0, value, to;
        line = line_len(s, n - pos, &len);
        if (line <= 0)
            return line ? L7_UNKNOWN : L7_MORE;
        if (!len)
            break;
        while (colon < len && field_char(s[colon]))
            colon++;
        if (!colon || colon == len || s[colon] != ':')
            return L7_UNKNOWN;
        value = colon + 1;
        while (value < len && (s[value] == ' ' || s[value] == '\t'))
            value++;
        to = len;
        while (to > value && (s[to - 1] == ' ' || s[to - 1] == '\t'))
            to--;
        if (rtsp) {
            if (text_is(s, colon, "cseq")) {
                if (fields || value == to || to - value > 9)
                    return L7_UNKNOWN;
                while (value < to)
                    if (!digit(s[value++]))
                        return L7_UNKNOWN;
                fields = 1u;
            }
        } else if (!sip && text_is(s, colon, "host")) {
            if (host == 1 || !authority(proxy ? check : out->host, s + value,
                                         to - value, 0))
                return L7_UNKNOWN;
            host = 1;
        } else if (upgrade) {
            if (text_is(s, colon, "connection") &&
                list_has_token(s + value, to - value, "upgrade"))
                fields |= 1;
            if (text_is(s, colon, "upgrade") &&
                list_has_token(s + value, to - value, "websocket"))
                fields |= 2;
            if (text_is(s, colon, "sec-websocket-key") &&
                websocket_nonce(s + value, to - value))
                fields |= 4;
            if (text_is(s, colon, "sec-websocket-version") &&
                text_is(s + value, to - value, "13"))
                fields |= 8;
        } else if (sip && value < to) {
            if ((text_is(s, colon, "via") || text_is(s, colon, "v")) &&
                to - value > 8 && !memcmp(s + value, "SIP/2.0/", 8))
                fields |= 1u;
            if (text_is(s, colon, "call-id") || text_is(s, colon, "i"))
                fields |= 2u;
            if (text_is(s, colon, "cseq") && digit(s[value]))
                fields |= 4u;
            if (text_is(s, colon, "from") || text_is(s, colon, "f"))
                fields |= 8u;
            if (text_is(s, colon, "to") || text_is(s, colon, "t"))
                fields |= 16u;
            if (text_is(s, colon, "max-forwards") && digit(s[value]))
                fields |= 32u;
        }
        pos += len + 2;
    }
    if (host < 0 || (sip && fields != 63u) || (rtsp && !fields))
        return L7_UNKNOWN;
    if ((proxy || host==1) && !out->host[0]) out->flags |= L7_F_LITERAL;
    out->proto = sip ? L7_SIP : rtsp ? L7_RTSP :
                 upgrade && fields == 15 ? L7_WEBSOCKET : L7_HTTP;
    return L7_FOUND;
}

static enum l7_status ssh_client(const byte *p, size_t n, struct l7_info *out)
{
    size_t len, i;
    int line = line_len(p, n < 255 ? n : 255, &len);

    if (line <= 0)
        return !line && n < 255 ? L7_MORE : L7_UNKNOWN;
    if (len > 8 && !memcmp(p, "SSH-2.0-", 8))
        i = 8;
    else if (len > 9 && !memcmp(p, "SSH-1.99-", 9))
        i = 9;
    else
        return L7_UNKNOWN;
    if (p[i] == ' ')
        return L7_UNKNOWN;
    for (; i < len; i++)
        if (p[i] < 32 || p[i] > 126)
            return L7_UNKNOWN;
    out->proto = L7_SSH;
    return L7_FOUND;
}

/* MQTT CONNECT. A two-byte variable integer already covers the inspection
 * window. Skip length-delimited opaque fields without exporting their data. */
static int mqtt_size(const byte *p, size_t n, size_t *off, size_t *value)
{
    byte x;
    if (*off >= n)
        return 0;
    x = p[(*off)++];
    *value = x & 127;
    if (x & 128) {
        if (*off >= n)
            return 0;
        x = p[(*off)++];
        if (!x || x >= 128)
            return -1;
        *value += (size_t)x << 7;
    }
    return 1;
}

static int mqtt_properties(const byte *p, size_t n, size_t *pos)
{
    size_t k;
    if (mqtt_size(p, n, pos, &k) != 1 || k > n - *pos)
        return 0;
    *pos += k;
    return 1;
}

static int mqtt_field(const byte *p, size_t n, size_t *pos, int required)
{
    size_t k;
    if (n - *pos < 2)
        return 0;
    k = get16(p + *pos);
    *pos += 2;
    if (k > n - *pos || (required && !k))
        return 0;
    *pos += k;
    return 1;
}

static enum l7_status mqtt_connect(const byte *p, size_t n, struct l7_info *out)
{
    size_t pos = 1, k;
    int version, flags, rc = mqtt_size(p, n, &pos, &k);
    if (!rc)
        return L7_MORE;
    if (rc < 0 || k < 12 || k > L7_MAX_BYTES - pos)
        return L7_UNKNOWN;
    if (k > n - pos)
        return L7_MORE;
    n = pos + k;
    if (!memcmp(p + pos, "\0\4MQTT", 6)) {
        version = p[pos + 6];
        if (version != 4 && version != 5)
            return L7_UNKNOWN;
        pos += 7;
    } else if (k >= 14 && !memcmp(p + pos, "\0\6MQIsdp\3", 9)) {
        version = 3;
        pos += 9;
    } else {
        return L7_UNKNOWN;
    }
    flags = p[pos];
    pos += 3;
    if ((flags & 1) || (flags & 24) == 24 || (!(flags & 4) && (flags & 56)) ||
        (version < 5 && (flags & 192) == 64) ||
        (version == 5 && !mqtt_properties(p, n, &pos)) ||
        !mqtt_field(p, n, &pos, version == 3 || !(flags & 2)))
        return L7_UNKNOWN;
    if ((flags & 4) && ((version == 5 && !mqtt_properties(p, n, &pos)) ||
                        !mqtt_field(p, n, &pos, 1) || !mqtt_field(p, n, &pos, 0)))
        return L7_UNKNOWN;
    if (((flags & 128) && !mqtt_field(p, n, &pos, 0)) ||
        ((flags & 64) && !mqtt_field(p, n, &pos, 0)) || pos != n)
        return L7_UNKNOWN;
    out->proto = L7_MQTT;
    return L7_FOUND;
}

/* RDP requires a TPKT, class-0 X.224 Connection Request, and a complete
 * RDP_NEG_REQ. Bare X.224 alone is shared by other protocols. */
static enum l7_status rdp_connect(const byte *p, size_t n, struct l7_info *out)
{
    size_t end, pos = 11;
    if (n < 4)
        return L7_MORE;
    end = get16(p + 2);
    if (p[1] || end < 19 || end > 260 || (n > 4 && p[4] != end - 5))
        return L7_UNKNOWN;
    if (n < end)
        return L7_MORE;
    if (memcmp(p + 5, "\xe0\0\0\0\0\0", 6))
        return L7_UNKNOWN;
    if (end - pos > 8 && text_is(p + pos, 8, "cookie: ")) {
        size_t k;
        if (line_len(p + pos, end - pos, &k) != 1 || k <= 8)
            return L7_UNKNOWN;
        pos += k + 2;
    }
    if (end - pos < 8 || p[pos] != 1 || (p[pos + 1] & ~11u) ||
        p[pos + 2] != 8 || p[pos + 3] || p[pos + 4] > 31 ||
        p[pos + 5] || p[pos + 6] || p[pos + 7])
        return L7_UNKNOWN;
    if (p[pos + 1] & 8) {
        if (end - pos != 44 || memcmp(p + pos + 8, "\6\0\44\0", 4))
            return L7_UNKNOWN;
    } else if (end - pos != 8) {
        return L7_UNKNOWN;
    }
    out->proto = L7_RDP;
    return L7_FOUND;
}

/* Conservative NTPv3/v4 client subset. Plain 48-byte time requests only,
 * with mode 3, zero stratum and empty reference/origin/receive fields. */
/* Direct-hosted SMB2/3 NEGOTIATE request, not an arbitrary SMB prefix. */
static enum l7_status smb_negotiate(const byte *p, size_t n, struct l7_info *out)
{
    size_t size;
    unsigned int dialects;
    if (n < 4)
        return L7_MORE;
    size = get16(p + 2);
    if (size < 102 || size > L7_MAX_BYTES - 4 ||
        memcmp(p + 4, "\xfeSMB\x40\0", n - 4 < 6 ? n - 4 : 6))
        return L7_UNKNOWN;
    if (n < size + 4)
        return L7_MORE;
    if (p[16] || p[17] || (p[20] & 3) || p[68] != 36 || p[69])
        return L7_UNKNOWN;
    dialects = p[70] + (unsigned int)p[71] * 256;
    if (!dialects || dialects > (size - 100) / 2)
        return L7_UNKNOWN;
    for (unsigned int i = 0; i < dialects; i++) {
        const byte *d = p + 104 + i * 2;
        unsigned int id = d[0] + (unsigned int)d[1] * 256;
        if (id == 0x202 || id == 0x210 || id == 0x300 || id == 0x302 || id == 0x311) {
            out->proto = L7_SMB;
            return L7_FOUND;
        }
    }
    return L7_UNKNOWN;
}

static int ntp_client(const byte *p, size_t len)
{
    static const byte zero[36] = {0};
    return len == 48 && ((p[0] & 63) == 27 || (p[0] & 63) == 35) &&
           !p[1] && p[2] <= 17 && !memcmp(p + 4, zero, sizeof(zero));
}

/* BEP 5 KRPC. Recognize only complete client queries, not arbitrary
 * bencoded data or peer responses. Parse exactly two dictionary levels.
 * Unknown scalar extensions and short lists of strings (BEP 32 want)
 * are allowed. No dynamic allocation or recursive container walk. */
struct krpc_string {
    const byte *p;
    size_t n;
};
struct krpc_reader {
    const byte *p, *end;
};
static int krpc_number(struct krpc_reader *r, byte end, unsigned int *result)
{
    const byte *start = r->p;
    unsigned int v = 0;
    while (r->p < r->end && digit(*r->p)) {
        if (r->p - start == 5 || (r->p > start && !v))
            return 0;
        v = 10 * v + (*r->p++ - '0');
    }
    if (r->p == start || r->p == r->end || *r->p++ != end)
        return 0;
    *result = v;
    return 1;
}
static int krpc_text(struct krpc_reader *r, struct krpc_string *value)
{
    unsigned int n;
    if (!krpc_number(r, ':', &n) || n > (size_t)(r->end - r->p))
        return 0;
    value->p = r->p;
    value->n = n;
    r->p += n;
    return 1;
}
static int krpc_key(struct krpc_reader *r, struct krpc_string *key)
{
    struct krpc_string prev = *key;
    if (!krpc_text(r, key) || !key->n || key->n > 32)
        return 0;
    if (prev.n) {
        int cmp = memcmp(prev.p, key->p, prev.n < key->n ? prev.n : key->n);
        if (cmp > 0 || (!cmp && prev.n >= key->n))
            return 0;
    }
    return r->p < r->end;
}
static int krpc_is(struct krpc_string field, const char *value)
{
    return field.n == strlen(value) && !memcmp(field.p, value, field.n);
}
static int krpc_extra(struct krpc_reader *r)
{
    struct krpc_string value;
    unsigned int num;
    if (*r->p == 'i') {
        r->p++;
        return krpc_number(r, 'e', &num);
    }
    if (*r->p != 'l')
        return krpc_text(r, &value);
    r->p++;
    for (unsigned int i = 0; i < 8 && r->p < r->end && *r->p != 'e'; i++)
        if (!krpc_text(r, &value))
            return 0;
    return r->p < r->end && *r->p++ == 'e';
}
enum { K_ID = 1, K_TARGET = 2, K_HASH = 4, K_TOKEN = 8, K_PORT = 16 };
static unsigned int krpc_args(struct krpc_reader *r)
{
    struct krpc_string key = {0}, val;
    unsigned int seen = 0, count = 0;
    if (*r->p++ != 'd')
        return 0;
    while (r->p < r->end && *r->p != 'e') {
        if (++count > 24 || !krpc_key(r, &key))
            return 0;
        unsigned int flag = krpc_is(key, "id") ? K_ID :
                            krpc_is(key, "target") ? K_TARGET :
                            krpc_is(key, "info_hash") ? K_HASH : 0;
        if (flag) {
            if (!krpc_text(r, &val) || val.n != 20)
                return 0;
            seen |= flag;
        } else if (krpc_is(key, "token")) {
            if (!krpc_text(r, &val) || !val.n)
                return 0;
            seen |= K_TOKEN;
        } else if (krpc_is(key, "port") || krpc_is(key, "implied_port")) {
            unsigned int port;
            if (*r->p++ != 'i' || !krpc_number(r, 'e', &port))
                return 0;
            if (krpc_is(key, "port")) {
                if (!port || port > 65535)
                    return 0;
                seen |= K_PORT;
            } else if (port > 1) {
                return 0;
            }
        } else if (!krpc_extra(r)) {
            return 0;
        }
    }
    if (r->p == r->end || *r->p++ != 'e')
        return 0;
    return seen;
}
static int krpc_query(const byte *p, size_t len)
{
    if (len < 50 || len > 2048 || p[0] != 'd' || p[len - 1] != 'e')
        return 0;
    struct krpc_reader r = {p + 1, p + len - 1};
    struct krpc_string key = {0}, query = {0}, value;
    unsigned int seen = 0, count = 0, transaction = 0, type = 0;
    while (r.p < r.end) {
        if (++count > 24 || !krpc_key(&r, &key))
            return 0;
        if (krpc_is(key, "a")) {
            seen = krpc_args(&r);
            if (!(seen & K_ID))
                return 0;
        } else if (krpc_is(key, "q")) {
            if (!krpc_text(&r, &query))
                return 0;
        } else if (krpc_is(key, "t")) {
            if (!krpc_text(&r, &value) || !value.n || value.n > 32)
                return 0;
            transaction = 1;
        } else if (krpc_is(key, "y")) {
            if (!krpc_text(&r, &value) || !krpc_is(value, "q"))
                return 0;
            type = 1;
        } else if (!krpc_extra(&r)) {
            return 0;
        }
    }
    if (!transaction || !type || !query.n || !(seen & K_ID))
        return 0;
    if (krpc_is(query, "ping"))
        return seen == K_ID;
    if (krpc_is(query, "find_node"))
        return seen == (K_ID | K_TARGET);
    if (krpc_is(query, "get_peers"))
        return seen == (K_ID | K_HASH);
    return krpc_is(query, "announce_peer") && seen == (K_ID | K_HASH | K_TOKEN | K_PORT);
}

static enum l7_status parse_visible(const byte *p, size_t len,
                                    unsigned int transport, struct l7_info *out)
{
    static const char h2[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const char bt[] = "\023BitTorrent protocol";
    size_t off = 0;
    unsigned int methods;
    if (transport == 6) {
        size_t msg;
        if (!p[0] && (len < 2 || !p[1]))
            return smb_negotiate(p, len, out);
        if (len >= 8 && !memcmp(p + 4, "\x21\x12\xa4\x42", 4)) {
            msg = 20u + get16(p + 2);
            if (msg > len && msg <= L7_MAX_BYTES)
                return L7_MORE;
            if (msg <= len) {
                out->proto = stun_message(p, msg);
                if (out->proto != L7_NONE)
                    return L7_FOUND;
            }
        }
        if (p[0] == 22)
            return client_hello(p, len, out, 0);
        if (p[0] == 16)
            return mqtt_connect(p, len, out);
        if (p[0] == 3 && (len < 2 || !p[1]))
            return rdp_connect(p, len, out);
        if (p[0] == 19) {
            if (memcmp(p, bt, len < 20 ? len : 20))
                return L7_UNKNOWN;
            if (len < 68)
                return L7_MORE;
            out->proto = L7_BITTORRENT;
            return L7_FOUND;
        }
        if (!memcmp(p, h2, len < sizeof(h2) - 1 ? len : sizeof(h2) - 1)) {
            if (len < sizeof(h2) - 1)
                return L7_MORE;
            out->proto = L7_HTTP2;
            return L7_FOUND;
        }
        if (!memcmp(p, "SSH-", len < 4 ? len : 4))
            return ssh_client(p, len, out);
        if (p[0] < 32) {
            if (len < 2)
                return L7_MORE;
            msg = get16(p);
            if (msg < 17 || msg > L7_MAX_BYTES - 2)
                return L7_UNKNOWN;
            if (msg > len - 2)
                return L7_MORE;
            return dns_question(p + 2, msg, out) ? L7_FOUND : L7_UNKNOWN;
        }
    } else {
        /* BEP 15 connect = protocol id, zero action, transaction id. */
        if (len == 16 && !memcmp(p, "\x00\x00\x04\x17\x27\x10\x19\x80\0\0\0\0", 12)) {
            out->proto = L7_BT_TRACKER;
            return L7_FOUND;
        }
        if (krpc_query(p, len)) {
            out->proto = L7_BT_DHT;
            return L7_FOUND;
        }
        if (ntp_client(p, len)) {
            out->proto = L7_NTP;
            return L7_FOUND;
        }
        if (p[0] == 22 && len > 1 && p[1] == 0xfe)
            return client_hello(p, len, out, 1);
        out->proto = stun_message(p, len);
        if (out->proto != L7_NONE)
            return L7_FOUND;
        if (rtcp_compound(p, len)) {
            out->proto = L7_RTCP;
            return L7_FOUND;
        }
        if (quic_initial(p, len)) {
            out->proto = L7_QUIC;
            return L7_FOUND;
        }
        if (dns_question(p, len, out))
            return L7_FOUND;
        out->host[0] = 0;
    }
    methods = method_prefix(p, len, &off);
    if (!methods || (transport == 17 && !(methods & SIP_METHOD)))
        return L7_UNKNOWN;
    if (len < off)
        return L7_MORE;
    return request(p, len, off, transport == 17 ? SIP_METHOD : methods, out);
}

enum l7_status l7_parse(const unsigned char *buf, size_t len, unsigned int transport,
                        struct l7_info *out)
{
    enum l7_status status;
    if (!out)
        return L7_UNKNOWN;
    memset(out, 0, sizeof(*out));
    if (!buf || (transport != 6 && transport != 17) ||
        (transport == 17 && len > L7_MAX_BYTES))
        return L7_UNKNOWN;
    if (!len)
        return transport == 6 ? L7_MORE : L7_UNKNOWN;
    if (len > L7_MAX_BYTES)
        len = L7_MAX_BYTES;
    status = parse_visible(buf, len, transport, out);
    /* A padded DNS request can share its TCP length prefix with several
     * binary protocols. Only reconsider an incomplete or unmatched prefix,
     * and require a DNS question header before waiting for the whole frame. */
    if (status != L7_FOUND && transport == 6 && len >= 14 &&
        (buf[0] == 3 || buf[0] == 16 || buf[0] == 19 || buf[0] == 22) &&
        dns_query_header(buf + 2)) {
        size_t size = get16(buf);
        memset(out, 0, sizeof(*out));
        if (len < size + 2)
            return L7_MORE;
        status = dns_question(buf + 2, size, out) ? L7_FOUND : L7_UNKNOWN;
    }
    if (status != L7_FOUND) {
        memset(out, 0, sizeof(*out));
        if (transport == 17 || len == L7_MAX_BYTES)
            return L7_UNKNOWN;
    }
    return status;
}

const char *l7_name(enum l7_proto proto)
{
    static const char *const names[] = {
        "unknown", "tls", "http", "dns", "quic", "stun",
        "ssh", "bittorrent", "sip", "http2", "mqtt", "rtsp", "ntp", "rdp",
        "dtls", "turn", "websocket", "smb", "rtcp", "rtp", "btdht", "bttracker"
    };
    return (unsigned int)proto < sizeof(names) / sizeof(names[0])
           ? names[proto] : names[0];
}
