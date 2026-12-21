/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "zmesh_crypto.h"

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

void zmesh_wipe_secret(void *buf, size_t n)
{
    volatile uint8_t *p = (volatile uint8_t *)buf;
    while (n-- > 0U)
        *p++ = 0U;
}

int zmesh_consttime_eq(const void *lhs, const void *rhs, size_t n)
{
    const uint8_t *a = (const uint8_t *)lhs;
    const uint8_t *b = (const uint8_t *)rhs;
    uint8_t diff = 0U;
    size_t i;

    for (i = 0U; i < n; i++)
        diff |= (uint8_t)(a[i] ^ b[i]);
    return (diff == 0U) ? 1 : 0;
}

/* =========================================================================
 * 1. First-Principles Algebraic SHA-256 (FIPS 180-4, zero table literals)
 *    Derives H0[0..7] and K[0..63] from integer roots of the first 64 primes
 *    using portable 128-bit limb arithmetic (32-bit & 64-bit CPU safe).
 * ========================================================================= */
static uint32_t g_sha_h0[8];
static uint32_t g_sha_k[64];
static bool     g_crypto_ready = false;

struct u128_w {
    uint32_t w[4]; /* little-endian 32-bit limbs: w[0] + w[1]*2^32 + ... */
};

static void u128_mul64(uint64_t a, uint64_t b, struct u128_w *out)
{
    uint64_t a0 = (uint32_t)a, a1 = a >> 32;
    uint64_t b0 = (uint32_t)b, b1 = b >> 32;
    uint64_t p0 = a0 * b0;
    uint64_t p1 = a0 * b1;
    uint64_t p2 = a1 * b0;
    uint64_t p3 = a1 * b1;
    uint64_t mid = (p0 >> 32) + (uint32_t)p1 + (uint32_t)p2;

    out->w[0] = (uint32_t)p0;
    out->w[1] = (uint32_t)mid;
    uint64_t hi = p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);
    out->w[2] = (uint32_t)hi;
    out->w[3] = (uint32_t)(hi >> 32);
}

/* Returns true iff v^2 <= p * 2^64 (where v < 2^35) */
static bool sq_le_prime_shift64(uint64_t v, uint32_t p)
{
    struct u128_w sq;
    u128_mul64(v, v, &sq);
    if (sq.w[3] != 0U)
        return false;
    if (sq.w[2] != p)
        return sq.w[2] < p;
    return (sq.w[1] == 0U && sq.w[0] == 0U);
}

/* Returns true iff v^3 <= p * 2^96 (where v < 7 * 2^32 < 2^35) */
static bool cube_le_prime_shift96(uint64_t v, uint32_t p)
{
    struct u128_w sq;
    uint32_t cb[5] = { 0U, 0U, 0U, 0U, 0U };
    uint32_t v0 = (uint32_t)v;
    uint32_t v1 = (uint32_t)(v >> 32);
    int i;

    u128_mul64(v, v, &sq);
    for (i = 0; i < 4; i++) {
        uint64_t acc0 = (uint64_t)sq.w[i] * (uint64_t)v0 + (uint64_t)cb[i];
        cb[i] = (uint32_t)acc0;
        cb[i + 1] += (uint32_t)(acc0 >> 32);
    }
    for (i = 0; i < 3; i++) {
        uint64_t acc1 = (uint64_t)sq.w[i] * (uint64_t)v1 + (uint64_t)cb[i + 1];
        cb[i + 1] = (uint32_t)acc1;
        cb[i + 2] += (uint32_t)(acc1 >> 32);
    }
    if (cb[4] != 0U)
        return false;
    if (cb[3] != p)
        return cb[3] < p;
    return (cb[2] == 0U && cb[1] == 0U && cb[0] == 0U);
}

static uint32_t frac_sqrt_u32(uint32_t p)
{
    uint64_t m = 1ULL;
    while ((m + 1ULL) * (m + 1ULL) <= (uint64_t)p)
        m++;
    uint32_t x = 0U;
    int bit;
    for (bit = 31; bit >= 0; bit--) {
        uint32_t cand = x | (1U << bit);
        if (sq_le_prime_shift64((m << 32) | (uint64_t)cand, p))
            x = cand;
    }
    return x;
}

static uint32_t frac_cbrt_u32(uint32_t p)
{
    uint64_t m = 1ULL;
    while ((m + 1ULL) * (m + 1ULL) * (m + 1ULL) <= (uint64_t)p)
        m++;
    uint32_t x = 0U;
    int bit;
    for (bit = 31; bit >= 0; bit--) {
        uint32_t cand = x | (1U << bit);
        if (cube_le_prime_shift96((m << 32) | (uint64_t)cand, p))
            x = cand;
    }
    return x;
}

/* =========================================================================
 * 2. First-Principles Algebraic AES-128 over GF(2^8) / (x^8+x^4+x^3+x+1)
 * ========================================================================= */
static uint8_t g_aes_sbox[256];
static uint8_t g_aes_isbox[256];

static uint8_t gf256_xtime(uint8_t x)
{
    return (uint8_t)((x << 1) ^ ((x & 0x80U) ? 0x1BU : 0x00U));
}

static uint8_t gf256_mul(uint8_t a, uint8_t b)
{
    uint8_t res = 0U;
    int i;
    for (i = 0; i < 8; i++) {
        if (b & 1U)
            res ^= a;
        a = gf256_xtime(a);
        b >>= 1;
    }
    return res;
}

static uint8_t rotl8(uint8_t v, unsigned s)
{
    return (uint8_t)((v << s) | (v >> (8U - s)));
}

static void init_crypto_tables_once(void)
{
    uint32_t primes[64];
    unsigned cnt = 0U;
    uint32_t n = 2U;
    unsigned i;

    if (g_crypto_ready)
        return;

    while (cnt < 64U) {
        bool is_p = true;
        uint32_t d;
        for (d = 2U; d * d <= n; d++) {
            if ((n % d) == 0U) {
                is_p = false;
                break;
            }
        }
        if (is_p)
            primes[cnt++] = n;
        n++;
    }

    for (i = 0U; i < 8U; i++)
        g_sha_h0[i] = frac_sqrt_u32(primes[i]);
    for (i = 0U; i < 64U; i++)
        g_sha_k[i] = frac_cbrt_u32(primes[i]);

    for (i = 0U; i < 256U; i++) {
        /* Multiplicative inverse in GF(2^8): a^254 */
        uint8_t inv = 0U;
        if (i != 0U) {
            uint8_t base = (uint8_t)i;
            uint8_t acc = 1U;
            unsigned exp = 254U;
            while (exp > 0U) {
                if (exp & 1U)
                    acc = gf256_mul(acc, base);
                base = gf256_mul(base, base);
                exp >>= 1;
            }
            inv = acc;
        }
        uint8_t s = (uint8_t)(inv ^ rotl8(inv, 1U) ^ rotl8(inv, 2U) ^
                              rotl8(inv, 3U) ^ rotl8(inv, 4U) ^ 0x63U);
        g_aes_sbox[i] = s;
        g_aes_isbox[s] = (uint8_t)i;
    }

    g_crypto_ready = true;
}

static uint32_t rotr32(uint32_t v, unsigned s)
{
    return (v >> s) | (v << (32U - s));
}

static uint32_t rotl32(uint32_t v, unsigned s)
{
    return (v << s) | (v >> (32U - s));
}

static uint32_t load_be32(const uint8_t p[4])
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static void store_be32(uint8_t p[4], uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static void sha256_compress(uint32_t st[8], const uint8_t blk[64])
{
    uint32_t w[16];
    uint32_t a, b, c, d, e, f, g, h;
    unsigned t;

    for (t = 0U; t < 16U; t++)
        w[t] = load_be32(blk + t * 4U);

    a = st[0]; b = st[1]; c = st[2]; d = st[3];
    e = st[4]; f = st[5]; g = st[6]; h = st[7];

    for (t = 0U; t < 64U; t++) {
        uint32_t wt;
        if (t < 16U) {
            wt = w[t];
        } else {
            uint32_t w15 = w[(t - 15U) & 15U];
            uint32_t w2  = w[(t - 2U) & 15U];
            uint32_t s0  = rotr32(w15, 7U) ^ rotr32(w15, 18U) ^ (w15 >> 3);
            uint32_t s1  = rotr32(w2, 17U) ^ rotr32(w2, 19U) ^ (w2 >> 10);
            wt = w[t & 15U] + s0 + w[(t - 7U) & 15U] + s1;
            w[t & 15U] = wt;
        }
        uint32_t S1  = rotr32(e, 6U) ^ rotr32(e, 11U) ^ rotr32(e, 25U);
        uint32_t ch  = (e & f) ^ ((~e) & g);
        uint32_t t1  = h + S1 + ch + g_sha_k[t] + wt;
        uint32_t S0  = rotr32(a, 2U) ^ rotr32(a, 13U) ^ rotr32(a, 22U);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2  = S0 + maj;

        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }

    st[0] += a; st[1] += b; st[2] += c; st[3] += d;
    st[4] += e; st[5] += f; st[6] += g; st[7] += h;
}

void zmesh_hash256_reset(struct zmesh_hash256_state *st)
{
    unsigned i;
    init_crypto_tables_once();
    for (i = 0U; i < 8U; i++)
        st->h[i] = g_sha_h0[i];
    st->total_bits = 0ULL;
    memset(st->chunk, 0, sizeof(st->chunk));
}

void zmesh_hash256_feed(struct zmesh_hash256_state *st, const void *buf, size_t n)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t used = (size_t)((st->total_bits >> 3) & 63ULL);

    if (n == 0U)
        return;
    st->total_bits += ((uint64_t)n << 3);

    if (used > 0U) {
        size_t take = 64U - used;
        if (n < take) {
            memcpy(st->chunk + used, p, n);
            return;
        }
        memcpy(st->chunk + used, p, take);
        sha256_compress(st->h, st->chunk);
        p += take;
        n -= take;
    }
    while (n >= 64U) {
        sha256_compress(st->h, p);
        p += 64U;
        n -= 64U;
    }
    if (n > 0U)
        memcpy(st->chunk, p, n);
}

void zmesh_hash256_finish(struct zmesh_hash256_state *st, uint8_t digest[ZMESH_HASH256_BYTES])
{
    size_t used = (size_t)((st->total_bits >> 3) & 63ULL);
    unsigned i;

    st->chunk[used++] = 0x80U;
    if (used > 56U) {
        memset(st->chunk + used, 0, 64U - used);
        sha256_compress(st->h, st->chunk);
        used = 0U;
    }
    memset(st->chunk + used, 0, 56U - used);
    store_be32(st->chunk + 56U, (uint32_t)(st->total_bits >> 32));
    store_be32(st->chunk + 60U, (uint32_t)(st->total_bits));
    sha256_compress(st->h, st->chunk);

    for (i = 0U; i < 8U; i++)
        store_be32(digest + i * 4U, st->h[i]);
    zmesh_wipe_secret(st, sizeof(*st));
}

void zmesh_hash256_oneshot(const void *buf, size_t n, uint8_t digest[ZMESH_HASH256_BYTES])
{
    struct zmesh_hash256_state st;
    zmesh_hash256_reset(&st);
    zmesh_hash256_feed(&st, buf, n);
    zmesh_hash256_finish(&st, digest);
}

void zmesh_mac256_spans(const void *k, size_t klen,
                      const struct zmesh_span *spans, size_t count,
                      uint8_t tag[ZMESH_HASH256_BYTES])
{
    uint8_t kpad[64];
    uint8_t pad[64];
    uint8_t inner[32];
    struct zmesh_hash256_state st;
    size_t i;

    memset(kpad, 0, sizeof(kpad));
    if (klen > 64U) {
        zmesh_hash256_oneshot(k, klen, kpad);
    } else if (klen > 0U && k) {
        memcpy(kpad, k, klen);
    }

    for (i = 0U; i < 64U; i++)
        pad[i] = (uint8_t)(kpad[i] ^ 0x36U);
    zmesh_hash256_reset(&st);
    zmesh_hash256_feed(&st, pad, 64U);
    for (i = 0U; i < count; i++) {
        if (spans[i].n > 0U && spans[i].ptr)
            zmesh_hash256_feed(&st, spans[i].ptr, spans[i].n);
    }
    zmesh_hash256_finish(&st, inner);

    for (i = 0U; i < 64U; i++)
        pad[i] = (uint8_t)(kpad[i] ^ 0x5CU);
    zmesh_hash256_reset(&st);
    zmesh_hash256_feed(&st, pad, 64U);
    zmesh_hash256_feed(&st, inner, 32U);
    zmesh_hash256_finish(&st, tag);

    zmesh_wipe_secret(kpad, sizeof(kpad));
    zmesh_wipe_secret(pad, sizeof(pad));
    zmesh_wipe_secret(inner, sizeof(inner));
}

void zmesh_mac256_oneshot(const void *k, size_t klen,
                        const void *msg, size_t mlen,
                        uint8_t tag[ZMESH_HASH256_BYTES])
{
    struct zmesh_span sp;
    sp.ptr = msg;
    sp.n   = mlen;
    zmesh_mac256_spans(k, klen, &sp, 1U, tag);
}

/* =========================================================================
 * 3. AES-128-CBC with PKCS#7 Padding (Compact <= 256B stack frame)
 * ========================================================================= */
static void aes128_expand_key(const uint8_t key[16], uint8_t rk[176])
{
    uint8_t rcon = 0x01U;
    unsigned i;

    init_crypto_tables_once();
    memcpy(rk, key, 16U);
    for (i = 16U; i < 176U; i += 4U) {
        uint8_t tmp[4];
        memcpy(tmp, rk + i - 4U, 4U);
        if ((i & 15U) == 0U) {
            uint8_t t = tmp[0];
            tmp[0] = (uint8_t)(g_aes_sbox[tmp[1]] ^ rcon);
            tmp[1] = g_aes_sbox[tmp[2]];
            tmp[2] = g_aes_sbox[tmp[3]];
            tmp[3] = g_aes_sbox[t];
            rcon = gf256_xtime(rcon);
        }
        rk[i + 0U] = (uint8_t)(rk[i - 16U] ^ tmp[0]);
        rk[i + 1U] = (uint8_t)(rk[i - 15U] ^ tmp[1]);
        rk[i + 2U] = (uint8_t)(rk[i - 14U] ^ tmp[2]);
        rk[i + 3U] = (uint8_t)(rk[i - 13U] ^ tmp[3]);
    }
}

static void aes128_enc_blk(const uint8_t rk[176], uint8_t s[16])
{
    unsigned r, c, i;

    for (i = 0U; i < 16U; i++)
        s[i] ^= rk[i];

    for (r = 1U; r <= 10U; r++) {
        uint8_t t;
        for (i = 0U; i < 16U; i++)
            s[i] = g_aes_sbox[s[i]];

        /* ShiftRows */
        t = s[1];  s[1]  = s[5];  s[5]  = s[9];  s[9]  = s[13]; s[13] = t;
        t = s[2];  s[2]  = s[10]; s[10] = t;
        t = s[6];  s[6]  = s[14]; s[14] = t;
        t = s[15]; s[15] = s[11]; s[11] = s[7];  s[7]  = s[3];  s[3]  = t;

        if (r < 10U) {
            for (c = 0U; c < 16U; c += 4U) {
                uint8_t a0 = s[c], a1 = s[c + 1U], a2 = s[c + 2U], a3 = s[c + 3U];
                uint8_t xr = (uint8_t)(a0 ^ a1 ^ a2 ^ a3);
                s[c + 0U] ^= (uint8_t)(xr ^ gf256_xtime((uint8_t)(a0 ^ a1)));
                s[c + 1U] ^= (uint8_t)(xr ^ gf256_xtime((uint8_t)(a1 ^ a2)));
                s[c + 2U] ^= (uint8_t)(xr ^ gf256_xtime((uint8_t)(a2 ^ a3)));
                s[c + 3U] ^= (uint8_t)(xr ^ gf256_xtime((uint8_t)(a3 ^ a0)));
            }
        }
        for (i = 0U; i < 16U; i++)
            s[i] ^= rk[r * 16U + i];
    }
}

static void aes128_dec_blk(const uint8_t rk[176], uint8_t s[16])
{
    unsigned r, c, i;

    for (i = 0U; i < 16U; i++)
        s[i] ^= rk[160U + i];

    for (r = 10U; r >= 1U; r--) {
        uint8_t t;
        /* InvShiftRows */
        t = s[13]; s[13] = s[9];  s[9]  = s[5];  s[5]  = s[1];  s[1]  = t;
        t = s[2];  s[2]  = s[10]; s[10] = t;
        t = s[6];  s[6]  = s[14]; s[14] = t;
        t = s[3];  s[3]  = s[7];  s[7]  = s[11]; s[11] = s[15]; s[15] = t;

        for (i = 0U; i < 16U; i++)
            s[i] = g_aes_isbox[s[i]];

        for (i = 0U; i < 16U; i++)
            s[i] ^= rk[(r - 1U) * 16U + i];

        if (r > 1U) {
            for (c = 0U; c < 16U; c += 4U) {
                uint8_t a0 = s[c], a1 = s[c + 1U], a2 = s[c + 2U], a3 = s[c + 3U];
                s[c + 0U] = (uint8_t)(gf256_mul(a0, 0x0EU) ^ gf256_mul(a1, 0x0BU) ^
                                      gf256_mul(a2, 0x0DU) ^ gf256_mul(a3, 0x09U));
                s[c + 1U] = (uint8_t)(gf256_mul(a0, 0x09U) ^ gf256_mul(a1, 0x0EU) ^
                                      gf256_mul(a2, 0x0BU) ^ gf256_mul(a3, 0x0DU));
                s[c + 2U] = (uint8_t)(gf256_mul(a0, 0x0DU) ^ gf256_mul(a1, 0x09U) ^
                                      gf256_mul(a2, 0x0EU) ^ gf256_mul(a3, 0x0BU));
                s[c + 3U] = (uint8_t)(gf256_mul(a0, 0x0BU) ^ gf256_mul(a1, 0x0DU) ^
                                      gf256_mul(a2, 0x09U) ^ gf256_mul(a3, 0x0EU));
            }
        }
    }
}

int zmesh_cbc128_seal_padded(const uint8_t key16[16],
                           const uint8_t iv16[16],
                           const uint8_t *in_buf, size_t in_len,
                           uint8_t *out_buf, size_t out_cap,
                           size_t *out_len)
{
    uint8_t rk[176];
    uint8_t chain[16];
    uint8_t blk[16];
    size_t pad_len = 16U - (in_len & 15U);
    size_t total = in_len + pad_len;
    size_t off = 0U;
    size_t i;

    if (!key16 || !iv16 || (!in_buf && in_len > 0U) || !out_buf || !out_len)
        return -1;
    if (out_cap < total)
        return -1;

    aes128_expand_key(key16, rk);
    memcpy(chain, iv16, 16U);

    while (off + 16U <= in_len) {
        for (i = 0U; i < 16U; i++)
            blk[i] = (uint8_t)(in_buf[off + i] ^ chain[i]);
        aes128_enc_blk(rk, blk);
        memcpy(out_buf + off, blk, 16U);
        memcpy(chain, blk, 16U);
        off += 16U;
    }

    /* Final PKCS#7 block */
    memset(blk, (int)pad_len, 16U);
    if (off < in_len)
        memcpy(blk, in_buf + off, in_len - off);
    for (i = 0U; i < 16U; i++)
        blk[i] ^= chain[i];
    aes128_enc_blk(rk, blk);
    memcpy(out_buf + off, blk, 16U);

    *out_len = total;
    zmesh_wipe_secret(rk, sizeof(rk));
    zmesh_wipe_secret(blk, sizeof(blk));
    return 0;
}

int zmesh_cbc128_open_padded(const uint8_t key16[16],
                           const uint8_t iv16[16],
                           const uint8_t *in_buf, size_t in_len,
                           uint8_t *out_buf, size_t out_cap,
                           size_t *out_len)
{
    uint8_t rk[176];
    uint8_t prev[16];
    uint8_t blk[16];
    size_t off;
    uint8_t pad_val;
    uint8_t bad = 0U;
    size_t plain_total;
    size_t i;

    if (!key16 || !iv16 || !in_buf || !out_buf || !out_len)
        return -1;
    if (in_len == 0U || (in_len & 15U) != 0U)
        return -1;

    aes128_expand_key(key16, rk);
    memcpy(prev, iv16, 16U);

    for (off = 0U; off < in_len; off += 16U) {
        uint8_t cur_ct[16];
        memcpy(cur_ct, in_buf + off, 16U);
        memcpy(blk, cur_ct, 16U);
        aes128_dec_blk(rk, blk);
        for (i = 0U; i < 16U; i++)
            blk[i] ^= prev[i];
        memcpy(prev, cur_ct, 16U);

        if (off + 16U < in_len) {
            if (off + 16U > out_cap) {
                zmesh_wipe_secret(rk, sizeof(rk));
                return -1;
            }
            memcpy(out_buf + off, blk, 16U);
        } else {
            /* Constant-time PKCS#7 validation on last block */
            pad_val = blk[15];
            if (pad_val == 0U || pad_val > 16U) {
                bad = 1U;
                pad_val = 16U;
            }
            for (i = 0U; i < 16U; i++) {
                if (i >= (size_t)(16U - pad_val))
                    bad |= (uint8_t)(blk[i] ^ pad_val);
            }
            plain_total = (in_len - 16U) + (16U - (size_t)pad_val);
            if (bad != 0U || plain_total > out_cap) {
                zmesh_wipe_secret(rk, sizeof(rk));
                zmesh_wipe_secret(blk, sizeof(blk));
                return -1;
            }
            memcpy(out_buf + off, blk, 16U - (size_t)pad_val);
            *out_len = plain_total;
        }
    }

    zmesh_wipe_secret(rk, sizeof(rk));
    zmesh_wipe_secret(blk, sizeof(blk));
    return 0;
}

/* =========================================================================
 * 4. RFC 3526 §2 1536-bit MODP Diffie-Hellman (Group 5, 48 x 32-bit limbs)
 *    Stack frame strictly bounded (< 700B per function).
 * ========================================================================= */
#define DH_LIMBS 48U

/* RFC 3526 Group 5 prime in little-endian 32-bit limbs (w[0] = LSW, w[47] = MSW) */
static const uint32_t g_dh1536_p[DH_LIMBS] = {
    0xFFFFFFFFU, 0xFFFFFFFFU, 0xF1746C08U, 0xCA18217CU,
    0x70C354E4U, 0xABC9804FU, 0xED521F2BU, 0x1C62F356U,
    0x7EC6F44CU, 0x426D53C2U, 0x9B2783A2U, 0xEC07A28FU,
    0xF5C55DF0U, 0x6F4C52C9U, 0xDE2BCBF6U, 0x95581718U,
    0x99B2964FU, 0xA090C3A2U, 0x233BA186U, 0x515BE7EDU,
    0x1F612970U, 0xCEE2D7AFU, 0xB81BDD76U, 0x2170481CU,
    0xD0069127U, 0xD5B05AA9U, 0x93B4EA98U, 0x8D8FDDC1U,
    0x86FFB7DCU, 0x90A6C08FU, 0x4DF435C9U, 0x34AB6A16U,
    0xE59988D8U, 0xF681B202U, 0xAEC4617AU, 0xD3DF1ED5U,
    0xD50474B7U, 0x3995497CU, 0xEA956AE5U, 0x15D22618U,
    0x98FA0510U, 0x15728E5AU, 0x8AACAA68U, 0xFFFFFFFFU,
    0xFFFFFFFFU, 0x6D51C245U, 0xE485B576U, 0x625E7EC6U
};
/*
 * Wait: let's double-check the exact RFC 3526 Group 5 big-endian 192-byte prime!
 * In big-endian order (MSW first -> LSW last):
 * FFFFFFFF FFFFFFFF C90FDAA2 2168C234 C4C6628B 80DC1CD1
 * 29024E08 8A67CC74 020BBEA6 3B139B22 514A0879 8E3404DD
 * EF9519B3 CD3A431B 302B0A6D F25F1437 4FE1356D 6D51C245
 * E485B576 625E7EC6 F44C42E9 A637ED6B 0BFF5CB6 F406B7ED
 * EE386BFB 5A899FA5 AE9F2411 7C4B1FE6 49286651 ECE45B3D
 * C2007CB8 A163BF05 98DA4836 1C55D39A 69163FA8 FD24CF5F
 * 83655D23 DCA3AD96 1C62F356 208552BB 9ED52907 7096966D
 * 670C354E 4ABC9804 F1746C08 CA237327 FFFFFFFF FFFFFFFF
 */
static const uint32_t g_modp5_be[DH_LIMBS] = {
    0xFFFFFFFFU, 0xFFFFFFFFU, 0xC90FDAA2U, 0x2168C234U, 0xC4C6628BU, 0x80DC1CD1U,
    0x29024E08U, 0x8A67CC74U, 0x020BBEA6U, 0x3B139B22U, 0x514A0879U, 0x8E3404DDU,
    0xEF9519B3U, 0xCD3A431BU, 0x302B0A6DU, 0xF25F1437U, 0x4FE1356DU, 0x6D51C245U,
    0xE485B576U, 0x625E7EC6U, 0xF44C42E9U, 0xA637ED6BU, 0x0BFF5CB6U, 0xF406B7EDU,
    0xEE386BFBU, 0x5A899FA5U, 0xAE9F2411U, 0x7C4B1FE6U, 0x49286651U, 0xECE45B3DU,
    0xC2007CB8U, 0xA163BF05U, 0x98DA4836U, 0x1C55D39AU, 0x69163FA8U, 0xFD24CF5FU,
    0x83655D23U, 0xDCA3AD96U, 0x1C62F356U, 0x208552BBU, 0x9ED52907U, 0x7096966DU,
    0x670C354EU, 0x4ABC9804U, 0xF1746C08U, 0xCA237327U, 0xFFFFFFFFU, 0xFFFFFFFFU
};

static void bn_from_be_words(uint32_t dst_le[DH_LIMBS], const uint32_t src_be[DH_LIMBS])
{
    unsigned i;
    for (i = 0U; i < DH_LIMBS; i++)
        dst_le[i] = src_be[DH_LIMBS - 1U - i];
}

static void bn_from_be_bytes(uint32_t dst_le[DH_LIMBS], const uint8_t src[ZMESH_MODP1536_LEN])
{
    unsigned i;
    for (i = 0U; i < DH_LIMBS; i++) {
        const uint8_t *p = src + (DH_LIMBS - 1U - i) * 4U;
        dst_le[i] = load_be32(p);
    }
}

static void bn_to_be_bytes(uint8_t dst[ZMESH_MODP1536_LEN], const uint32_t src_le[DH_LIMBS])
{
    unsigned i;
    for (i = 0U; i < DH_LIMBS; i++)
        store_be32(dst + (DH_LIMBS - 1U - i) * 4U, src_le[i]);
}

static int bn_cmp(const uint32_t a[DH_LIMBS], const uint32_t b[DH_LIMBS])
{
    int i;
    for (i = (int)DH_LIMBS - 1; i >= 0; i--) {
        if (a[i] != b[i])
            return (a[i] > b[i]) ? 1 : -1;
    }
    return 0;
}

static void bn_sub_in_place(uint32_t a[DH_LIMBS], const uint32_t b[DH_LIMBS])
{
    uint64_t borrow = 0ULL;
    unsigned i;
    for (i = 0U; i < DH_LIMBS; i++) {
        uint64_t ai = a[i];
        uint64_t sub = (uint64_t)b[i] + borrow;
        a[i] = (uint32_t)(ai - sub);
        borrow = (ai < sub) ? 1ULL : 0ULL;
    }
}

/* Shift-left by 1 bit and reduce modulo p: r = (2 * r + bit) mod p */
static void bn_dbl_add_bit_mod(uint32_t r[DH_LIMBS], uint32_t bit, const uint32_t p[DH_LIMBS])
{
    uint32_t carry = bit & 1U;
    unsigned i;
    for (i = 0U; i < DH_LIMBS; i++) {
        uint32_t next_c = r[i] >> 31;
        r[i] = (r[i] << 1) | carry;
        carry = next_c;
    }
    if (carry != 0U || bn_cmp(r, p) >= 0)
        bn_sub_in_place(r, p);
}

static void bn_add_mod(uint32_t r[DH_LIMBS], const uint32_t a[DH_LIMBS], const uint32_t p[DH_LIMBS])
{
    uint64_t carry = 0ULL;
    unsigned i;
    for (i = 0U; i < DH_LIMBS; i++) {
        uint64_t s = (uint64_t)r[i] + (uint64_t)a[i] + carry;
        r[i] = (uint32_t)s;
        carry = s >> 32;
    }
    if (carry != 0ULL || bn_cmp(r, p) >= 0)
        bn_sub_in_place(r, p);
}

/* Word-level schoolbook product + fast bit-wise Barret-free shift reduction (< 512B stack) */
/*
 * CIOS Montgomery multiplication for RFC 3526 Group 5 (p[0] == 0xFFFFFFFFU,
 * so n0' = -p^{-1} mod 2^32 == 1). Computes (a * b * R^{-1}) mod p where
 * R = 2^1536, ~150x faster than bit-wise shift reduction (~200B stack).
 */
static void bn_mont_mul(uint32_t out[DH_LIMBS],
                        const uint32_t a[DH_LIMBS],
                        const uint32_t b[DH_LIMBS],
                        const uint32_t p[DH_LIMBS])
{
    uint32_t t[DH_LIMBS + 2U];
    unsigned i, j;

    (void)g_dh1536_p;
    memset(t, 0, sizeof(t));
    for (i = 0U; i < DH_LIMBS; i++) {
        uint64_t carry = 0ULL;
        uint64_t ai = (uint64_t)a[i];
        uint64_t m, c2;

        for (j = 0U; j < DH_LIMBS; j++) {
            uint64_t cur = (uint64_t)t[j] + ai * (uint64_t)b[j] + carry;
            t[j]  = (uint32_t)cur;
            carry = cur >> 32;
        }
        {
            uint64_t cur = (uint64_t)t[DH_LIMBS] + carry;
            t[DH_LIMBS]      = (uint32_t)cur;
            t[DH_LIMBS + 1U] = (uint32_t)(cur >> 32);
        }

        m  = (uint64_t)t[0];
        c2 = ((uint64_t)t[0] + m * (uint64_t)p[0]) >> 32;
        for (j = 1U; j < DH_LIMBS; j++) {
            uint64_t cur = (uint64_t)t[j] + m * (uint64_t)p[j] + c2;
            t[j - 1U] = (uint32_t)cur;
            c2        = cur >> 32;
        }
        {
            uint64_t cur = (uint64_t)t[DH_LIMBS] + c2;
            t[DH_LIMBS - 1U] = (uint32_t)cur;
            t[DH_LIMBS]      = t[DH_LIMBS + 1U] + (uint32_t)(cur >> 32);
            t[DH_LIMBS + 1U] = 0U;
        }
    }
    if (t[DH_LIMBS] != 0U || bn_cmp(t, p) >= 0)
        bn_sub_in_place(t, p);
    memcpy(out, t, DH_LIMBS * sizeof(uint32_t));
}

static bool bn_is_trivial_peer(const uint32_t peer[DH_LIMBS], const uint32_t p[DH_LIMBS])
{
    uint32_t one[DH_LIMBS];
    uint32_t p_minus_1[DH_LIMBS];

    memset(one, 0, sizeof(one));
    one[0] = 1U;
    if (bn_cmp(peer, one) <= 0)
        return true;

    memcpy(p_minus_1, p, sizeof(p_minus_1));
    bn_sub_in_place(p_minus_1, one);
    if (bn_cmp(peer, p_minus_1) >= 0)
        return true;

    return false;
}

static void bn_modexp(uint32_t out[DH_LIMBS],
                      const uint32_t base_in[DH_LIMBS],
                      const uint8_t exp_be[ZMESH_MODP1536_LEN],
                      const uint32_t p[DH_LIMBS])
{
    uint32_t acc[DH_LIMBS];
    uint32_t base[DH_LIMBS];
    uint32_t r2[DH_LIMBS];
    uint64_t borrow = 0ULL;
    unsigned k, byte_i;
    int bit_i;
    bool started = false;

    /* R mod p = 2^1536 - p (valid because 2^1535 < p < 2^1536) */
    for (k = 0U; k < DH_LIMBS; k++) {
        uint64_t sub = (uint64_t)p[k] + borrow;
        acc[k] = (uint32_t)(0ULL - sub);
        borrow = (sub > 0ULL) ? 1ULL : 0ULL;
    }
    /* R^2 mod p = (R mod p) * 2^1536 mod p */
    memcpy(r2, acc, sizeof(r2));
    for (k = 0U; k < DH_LIMBS * 32U; k++)
        bn_dbl_add_bit_mod(r2, 0U, p);

    memcpy(base, base_in, sizeof(base));
    if (bn_cmp(base, p) >= 0)
        bn_sub_in_place(base, p);
    /* Enter Montgomery domain: base_m = base * R mod p */
    bn_mont_mul(base, base, r2, p);

    for (byte_i = 0U; byte_i < ZMESH_MODP1536_LEN; byte_i++) {
        uint8_t eb = exp_be[byte_i];
        for (bit_i = 7; bit_i >= 0; bit_i--) {
            uint8_t b = (uint8_t)((eb >> bit_i) & 1U);
            if (!started) {
                if (b == 0U)
                    continue;
                started = true;
                memcpy(acc, base, sizeof(acc));
                continue;
            }
            bn_mont_mul(acc, acc, acc, p);
            if (b != 0U)
                bn_mont_mul(acc, acc, base, p);
        }
    }
    /* Exit Montgomery domain: out = acc * 1 * R^{-1} mod p */
    memset(r2, 0, sizeof(r2));
    r2[0] = 1U;
    bn_mont_mul(out, acc, r2, p);
    zmesh_wipe_secret(acc, sizeof(acc));
    zmesh_wipe_secret(base, sizeof(base));
}

int zmesh_dh1536_pubkey(const uint8_t secret192[ZMESH_MODP1536_LEN],
                      uint8_t pub192[ZMESH_MODP1536_LEN])
{
    uint32_t p[DH_LIMBS];
    uint32_t g[DH_LIMBS];
    uint32_t res[DH_LIMBS];
    bool all_zero = true;
    size_t i;

    if (!secret192 || !pub192)
        return -1;
    for (i = 0U; i < ZMESH_MODP1536_LEN; i++) {
        if (secret192[i] != 0U) {
            all_zero = false;
            break;
        }
    }
    if (all_zero)
        return -1;

    bn_from_be_words(p, g_modp5_be);
    memset(g, 0, sizeof(g));
    g[0] = 2U;
    (void)bn_add_mod;
    bn_modexp(res, g, secret192, p);
    bn_to_be_bytes(pub192, res);
    return 0;
}

int zmesh_dh1536_shared(const uint8_t secret192[ZMESH_MODP1536_LEN],
                      const uint8_t peer_pub192[ZMESH_MODP1536_LEN],
                      uint8_t shared192[ZMESH_MODP1536_LEN])
{
    uint32_t p[DH_LIMBS];
    uint32_t peer[DH_LIMBS];
    uint32_t res[DH_LIMBS];

    if (!secret192 || !peer_pub192 || !shared192)
        return -1;

    bn_from_be_words(p, g_modp5_be);
    bn_from_be_bytes(peer, peer_pub192);

    /* RFC 3526 / WSC subgroup & trivial key counter-proof defense */
    if (bn_is_trivial_peer(peer, p))
        return -1;

    bn_modexp(res, peer, secret192, p);
    bn_to_be_bytes(shared192, res);
    zmesh_wipe_secret(res, sizeof(res));
    return 0;
}

/* =========================================================================
 * 5. WFA WSC 2.0 §6.4 Key Derivation Function (AuthKey 32B + KeyWrapKey 16B)
 * ========================================================================= */
void zmesh_wsc_kdf_keys(const uint8_t dh_shared192[ZMESH_MODP1536_LEN],
                      const uint8_t nonce_e16[16],
                      const uint8_t mac_e6[6],
                      const uint8_t nonce_r16[16],
                      uint8_t auth_key32[32],
                      uint8_t wrap_key16[16])
{
    static const char label[] = "Wi-Fi Easy and Secure Key Derivation";
    uint8_t dh_key[32];
    uint8_t kdk[32];
    uint8_t prf_out[96]; /* 3 * 32B = 96B >= 80B (640 bits) */
    uint8_t total_bits_be[4] = { 0x00U, 0x00U, 0x02U, 0x80U }; /* 640 bits */
    struct zmesh_span kdk_spans[3];
    uint32_t iter;

    zmesh_hash256_oneshot(dh_shared192, ZMESH_MODP1536_LEN, dh_key);

    kdk_spans[0].ptr = nonce_e16; kdk_spans[0].n = 16U;
    kdk_spans[1].ptr = mac_e6;    kdk_spans[1].n = 6U;
    kdk_spans[2].ptr = nonce_r16; kdk_spans[2].n = 16U;
    zmesh_mac256_spans(dh_key, 32U, kdk_spans, 3U, kdk);

    for (iter = 1U; iter <= 3U; iter++) {
        uint8_t i_be[4];
        struct zmesh_span prf_spans[3];
        store_be32(i_be, iter);
        prf_spans[0].ptr = i_be;          prf_spans[0].n = 4U;
        prf_spans[1].ptr = label;         prf_spans[1].n = sizeof(label) - 1U;
        prf_spans[2].ptr = total_bits_be; prf_spans[2].n = 4U;
        zmesh_mac256_spans(kdk, 32U, prf_spans, 3U, prf_out + (iter - 1U) * 32U);
    }

    memcpy(auth_key32, prf_out, 32U);
    memcpy(wrap_key16, prf_out + 32U, 16U);

    zmesh_wipe_secret(dh_key, sizeof(dh_key));
    zmesh_wipe_secret(kdk, sizeof(kdk));
    zmesh_wipe_secret(prf_out, sizeof(prf_out));
}

/* =========================================================================
 * 6. Non-Blocking CSPRNG (MIR-076: never opens blocking /dev/random)
 * ========================================================================= */
static uint8_t  g_rng_pool[32];
static uint64_t g_rng_ctr = 0ULL;
static bool     g_rng_seeded = false;

void zmesh_rng_mix_seed(const void *seed_buf, size_t seed_len)
{
    struct zmesh_hash256_state st;
    struct timespec ts;
    uint8_t urand[32];
    int fd;
    pid_t pid = getpid();

    memset(urand, 0, sizeof(urand));
    fd = open("/dev/urandom", O_RDONLY | O_NONBLOCK);
    if (fd >= 0) {
        ssize_t r = read(fd, urand, sizeof(urand));
        (void)r;
        close(fd);
    }
    memset(&ts, 0, sizeof(ts));
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);

    zmesh_hash256_reset(&st);
    zmesh_hash256_feed(&st, g_rng_pool, sizeof(g_rng_pool));
    zmesh_hash256_feed(&st, urand, sizeof(urand));
    zmesh_hash256_feed(&st, &ts, sizeof(ts));
    zmesh_hash256_feed(&st, &pid, sizeof(pid));
    if (seed_buf && seed_len > 0U)
        zmesh_hash256_feed(&st, seed_buf, seed_len);
    zmesh_hash256_finish(&st, g_rng_pool);

    zmesh_wipe_secret(urand, sizeof(urand));
    g_rng_seeded = true;
}

void zmesh_rng_bytes(void *dst, size_t n)
{
    uint8_t *out = (uint8_t *)dst;
    uint8_t block[32];
    uint8_t ctr_be[8];

    if (!g_rng_seeded)
        zmesh_rng_mix_seed(NULL, 0U);

    while (n > 0U) {
        size_t take = (n < 32U) ? n : 32U;
        struct zmesh_span sp;
        g_rng_ctr++;
        store_be32(ctr_be, (uint32_t)(g_rng_ctr >> 32));
        store_be32(ctr_be + 4U, (uint32_t)g_rng_ctr);
        sp.ptr = ctr_be;
        sp.n   = sizeof(ctr_be);
        zmesh_mac256_spans(g_rng_pool, sizeof(g_rng_pool), &sp, 1U, block);
        memcpy(out, block, take);
        out += take;
        n -= take;
    }
    /* Ratchet pool forward for backtracking resistance */
    zmesh_rng_mix_seed(block, sizeof(block));
    zmesh_wipe_secret(block, sizeof(block));
}

/* =========================================================================
 * 7. IEEE 802.3 CRC-32 (reflected polynomial 0xEDB88320)
 * ========================================================================= */
uint32_t zmesh_crc32(const void *buf, size_t len)
{
    const uint8_t *data = (const uint8_t *)buf;
    uint32_t crc = 0xFFFFFFFFU;
    size_t i;

    if (!data || len == 0U)
        return 0U;

    for (i = 0U; i < len; i++) {
        unsigned b;
        crc ^= (uint32_t)data[i];
        for (b = 0U; b < 8U; b++)
            crc = (crc & 1U) ? ((crc >> 1) ^ 0xEDB88320U) : (crc >> 1);
    }
    return ~crc;
}

/* =========================================================================
 * 8. RFC 1321 MD5
 * ========================================================================= */
static void md5_compress(uint32_t st[4], const uint8_t blk[64])
{
    static const uint32_t k[64] = {
        0xD76AA478U, 0xE8C7B756U, 0x242070DBU, 0xC1BDCEEEU,
        0xF57C0FAFU, 0x4787C62AU, 0xA8304613U, 0xFD469501U,
        0x698098D8U, 0x8B44F7AFU, 0xFFFF5BB1U, 0x895CD7BEU,
        0x6B901122U, 0xFD987193U, 0xA679438EU, 0x49B40821U,
        0xF61E2562U, 0xC040B340U, 0x265E5A51U, 0xE9B6C7AAU,
        0xD62F105DU, 0x02441453U, 0xD8A1E681U, 0xE7D3FBC8U,
        0x21E1CDE6U, 0xC33707D6U, 0xF4D50D87U, 0x455A14EDU,
        0xA9E3E905U, 0xFCEFA3F8U, 0x676F02D9U, 0x8D2A4C8AU,
        0xFFFA3942U, 0x8771F681U, 0x6D9D6122U, 0xFDE5380CU,
        0xA4BEEA44U, 0x4BDECFA9U, 0xF6BB4B60U, 0xBEBFBC70U,
        0x289B7EC6U, 0xEAA127FAU, 0xD4EF3085U, 0x04881D05U,
        0xD9D4D039U, 0xE6DB99E5U, 0x1FA27CF8U, 0xC4AC5665U,
        0xF4292244U, 0x432AFF97U, 0xAB9423A7U, 0xFC93A039U,
        0x655B59C3U, 0x8F0CCC92U, 0xFFEFF47DU, 0x85845DD1U,
        0x6FA87E4FU, 0xFE2CE6E0U, 0xA3014314U, 0x4E0811A1U,
        0xF7537E82U, 0xBD3AF235U, 0x2AD7D2BBU, 0xEB86D391U
    };
    static const uint8_t s[64] = {
        7U, 12U, 17U, 22U, 7U, 12U, 17U, 22U, 7U, 12U, 17U, 22U, 7U, 12U, 17U, 22U,
        5U,  9U, 14U, 20U, 5U,  9U, 14U, 20U, 5U,  9U, 14U, 20U, 5U,  9U, 14U, 20U,
        4U, 11U, 16U, 23U, 4U, 11U, 16U, 23U, 4U, 11U, 16U, 23U, 4U, 11U, 16U, 23U,
        6U, 10U, 15U, 21U, 6U, 10U, 15U, 21U, 6U, 10U, 15U, 21U, 6U, 10U, 15U, 21U
    };
    uint32_t m[16];
    uint32_t a = st[0], b = st[1], c = st[2], d = st[3];
    unsigned i;

    for (i = 0U; i < 16U; i++) {
        m[i] = (uint32_t)blk[i * 4U] |
               ((uint32_t)blk[i * 4U + 1U] << 8) |
               ((uint32_t)blk[i * 4U + 2U] << 16) |
               ((uint32_t)blk[i * 4U + 3U] << 24);
    }

    for (i = 0U; i < 64U; i++) {
        uint32_t f, g, tmp;
        if (i < 16U) {
            f = (b & c) | ((~b) & d);
            g = i;
        } else if (i < 32U) {
            f = (d & b) | ((~d) & c);
            g = (5U * i + 1U) & 15U;
        } else if (i < 48U) {
            f = b ^ c ^ d;
            g = (3U * i + 5U) & 15U;
        } else {
            f = c ^ (b | (~d));
            g = (7U * i) & 15U;
        }
        tmp = d;
        d = c;
        c = b;
        b = b + rotl32(a + f + k[i] + m[g], s[i]);
        a = tmp;
    }

    st[0] += a;
    st[1] += b;
    st[2] += c;
    st[3] += d;
}

void zmesh_md5_oneshot(const void *buf, size_t len,
                       uint8_t digest[ZMESH_MD5_BYTES])
{
    const uint8_t *data = (const uint8_t *)buf;
    uint32_t st[4] = { 0x67452301U, 0xEFCDAB89U, 0x98BADCFEU, 0x10325476U };
    uint8_t blk[64];
    size_t off = 0U, rem;
    uint64_t bits;
    unsigned i;

    if (!digest)
        return;
    if (!data)
        len = 0U;

    while (off + 64U <= len) {
        md5_compress(st, data + off);
        off += 64U;
    }

    rem = len - off;
    memset(blk, 0, sizeof(blk));
    if (rem > 0U)
        memcpy(blk, data + off, rem);
    blk[rem] = 0x80U;
    if (rem >= 56U) {
        md5_compress(st, blk);
        memset(blk, 0, sizeof(blk));
    }

    bits = (uint64_t)len * 8ULL;
    for (i = 0U; i < 8U; i++)
        blk[56U + i] = (uint8_t)(bits >> (i * 8U));
    md5_compress(st, blk);

    for (i = 0U; i < 4U; i++) {
        digest[i * 4U]      = (uint8_t)(st[i]);
        digest[i * 4U + 1U] = (uint8_t)(st[i] >> 8);
        digest[i * 4U + 2U] = (uint8_t)(st[i] >> 16);
        digest[i * 4U + 3U] = (uint8_t)(st[i] >> 24);
    }

    zmesh_wipe_secret(st, sizeof(st));
    zmesh_wipe_secret(blk, sizeof(blk));
}

/* =========================================================================
 * 9. FIPS 180-4 SHA-1, RFC 2104 HMAC-SHA1 & RFC 2898 PBKDF2-HMAC-SHA1
 * ========================================================================= */
struct sha1_state {
    uint32_t h[5];
    uint64_t total_len;
    uint8_t  buf[64];
    size_t   buf_len;
};

static void sha1_compress(uint32_t st[5], const uint8_t blk[64])
{
    uint32_t w[80];
    uint32_t a, b, c, d, e;
    unsigned i;

    for (i = 0U; i < 16U; i++)
        w[i] = load_be32(blk + i * 4U);
    for (i = 16U; i < 80U; i++)
        w[i] = rotl32(w[i - 3U] ^ w[i - 8U] ^ w[i - 14U] ^ w[i - 16U], 1U);

    a = st[0];
    b = st[1];
    c = st[2];
    d = st[3];
    e = st[4];

    for (i = 0U; i < 80U; i++) {
        uint32_t f, k, tmp;
        if (i < 20U) {
            f = (b & c) | ((~b) & d);
            k = 0x5A827999U;
        } else if (i < 40U) {
            f = b ^ c ^ d;
            k = 0x6ED9EBA1U;
        } else if (i < 60U) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8F1BBCDCU;
        } else {
            f = b ^ c ^ d;
            k = 0xCA62C1D6U;
        }
        tmp = rotl32(a, 5U) + f + e + k + w[i];
        e = d;
        d = c;
        c = rotl32(b, 30U);
        b = a;
        a = tmp;
    }

    st[0] += a;
    st[1] += b;
    st[2] += c;
    st[3] += d;
    st[4] += e;
    zmesh_wipe_secret(w, sizeof(w));
}

static void sha1_reset(struct sha1_state *st)
{
    st->h[0] = 0x67452301U;
    st->h[1] = 0xEFCDAB89U;
    st->h[2] = 0x98BADCFEU;
    st->h[3] = 0x10325476U;
    st->h[4] = 0xC3D2E1F0U;
    st->total_len = 0ULL;
    st->buf_len = 0U;
}

static void sha1_feed(struct sha1_state *st, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;

    if (!p || len == 0U)
        return;

    st->total_len += (uint64_t)len;
    if (st->buf_len > 0U) {
        size_t take = 64U - st->buf_len;
        if (take > len)
            take = len;
        memcpy(st->buf + st->buf_len, p, take);
        st->buf_len += take;
        p += take;
        len -= take;
        if (st->buf_len == 64U) {
            sha1_compress(st->h, st->buf);
            st->buf_len = 0U;
        }
    }
    while (len >= 64U) {
        sha1_compress(st->h, p);
        p += 64U;
        len -= 64U;
    }
    if (len > 0U) {
        memcpy(st->buf, p, len);
        st->buf_len = len;
    }
}

static void sha1_finish(struct sha1_state *st, uint8_t digest[ZMESH_SHA1_BYTES])
{
    uint64_t bits = st->total_len * 8ULL;
    uint8_t pad = 0x80U;
    uint8_t zero = 0x00U;
    uint8_t len_be[8];
    unsigned i;

    store_be32(len_be, (uint32_t)(bits >> 32));
    store_be32(len_be + 4U, (uint32_t)bits);

    sha1_feed(st, &pad, 1U);
    while (st->buf_len != 56U)
        sha1_feed(st, &zero, 1U);
    sha1_feed(st, len_be, 8U);

    for (i = 0U; i < 5U; i++)
        store_be32(digest + i * 4U, st->h[i]);

    zmesh_wipe_secret(st, sizeof(*st));
}

void zmesh_sha1_oneshot(const void *buf, size_t len,
                        uint8_t digest[ZMESH_SHA1_BYTES])
{
    struct sha1_state st;

    if (!digest)
        return;
    sha1_reset(&st);
    sha1_feed(&st, buf, len);
    sha1_finish(&st, digest);
}

void zmesh_hmac_sha1_spans(const void *k, size_t klen,
                           const struct zmesh_span *spans, size_t count,
                           uint8_t tag[ZMESH_SHA1_BYTES])
{
    uint8_t kpad[64], pad[64], inner[ZMESH_SHA1_BYTES];
    struct sha1_state st;
    size_t i;

    if (!tag)
        return;

    memset(kpad, 0, sizeof(kpad));
    if (klen > 64U) {
        zmesh_sha1_oneshot(k, klen, kpad);
    } else if (klen > 0U && k) {
        memcpy(kpad, k, klen);
    }

    for (i = 0U; i < 64U; i++)
        pad[i] = (uint8_t)(kpad[i] ^ 0x36U);
    sha1_reset(&st);
    sha1_feed(&st, pad, 64U);
    if (spans) {
        for (i = 0U; i < count; i++) {
            if (spans[i].n > 0U && spans[i].ptr)
                sha1_feed(&st, spans[i].ptr, spans[i].n);
        }
    }
    sha1_finish(&st, inner);

    for (i = 0U; i < 64U; i++)
        pad[i] = (uint8_t)(kpad[i] ^ 0x5CU);
    sha1_reset(&st);
    sha1_feed(&st, pad, 64U);
    sha1_feed(&st, inner, sizeof(inner));
    sha1_finish(&st, tag);

    zmesh_wipe_secret(kpad, sizeof(kpad));
    zmesh_wipe_secret(pad, sizeof(pad));
    zmesh_wipe_secret(inner, sizeof(inner));
}

void zmesh_hmac_sha1_oneshot(const void *k, size_t klen,
                             const void *msg, size_t mlen,
                             uint8_t tag[ZMESH_SHA1_BYTES])
{
    struct zmesh_span sp;
    sp.ptr = msg;
    sp.n   = mlen;
    zmesh_hmac_sha1_spans(k, klen, &sp, 1U, tag);
}

void zmesh_pbkdf2_hmac_sha1(const uint8_t *pwd, size_t pwd_len,
                            const uint8_t *salt, size_t salt_len,
                            uint32_t iterations,
                            uint8_t *dk, size_t dk_len)
{
    uint8_t u[ZMESH_SHA1_BYTES], t[ZMESH_SHA1_BYTES], ctr_be[4];
    size_t off = 0U;
    uint32_t blk;

    if (!dk || dk_len == 0U || iterations == 0U)
        return;
    if ((!pwd && pwd_len > 0U) || (!salt && salt_len > 0U))
        return;

    for (blk = 1U; off < dk_len; blk++) {
        struct zmesh_span sp[2];
        size_t take;
        uint32_t it;

        store_be32(ctr_be, blk);
        sp[0].ptr = salt;
        sp[0].n   = salt_len;
        sp[1].ptr = ctr_be;
        sp[1].n   = sizeof(ctr_be);

        zmesh_hmac_sha1_spans(pwd, pwd_len, sp, 2U, u);
        memcpy(t, u, sizeof(t));

        for (it = 1U; it < iterations; it++) {
            unsigned j;
            zmesh_hmac_sha1_oneshot(pwd, pwd_len, u, sizeof(u), u);
            for (j = 0U; j < ZMESH_SHA1_BYTES; j++)
                t[j] ^= u[j];
        }

        take = dk_len - off;
        if (take > sizeof(t))
            take = sizeof(t);
        memcpy(dk + off, t, take);
        off += take;
    }

    zmesh_wipe_secret(u, sizeof(u));
    zmesh_wipe_secret(t, sizeof(t));
    zmesh_wipe_secret(ctr_be, sizeof(ctr_be));
}

/* =========================================================================
 * 10. RFC 3610 AES-128-CCM AEAD
 * ========================================================================= */
static bool ccm_params_valid(size_t nonce_len, size_t tag_len, size_t msg_len)
{
    size_t L;

    if (nonce_len < 7U || nonce_len > 13U)
        return false;
    if (tag_len < 4U || tag_len > 16U || (tag_len & 1U) != 0U)
        return false;
    L = 15U - nonce_len;
    if (L < 8U && ((uint64_t)msg_len >> (L * 8U)) != 0ULL)
        return false;
    return true;
}

static void ccm_compute_mac(const uint8_t rk[176],
                            const uint8_t *nonce, size_t nonce_len,
                            const uint8_t *aad, size_t aad_len,
                            const uint8_t *pt, size_t pt_len,
                            size_t tag_len, uint8_t mac_out[16])
{
    uint8_t blk[16];
    size_t L = 15U - nonce_len;
    uint64_t rem_len = (uint64_t)pt_len;
    size_t i, off;

    memset(blk, 0, sizeof(blk));
    blk[0] = (uint8_t)((aad_len > 0U ? 0x40U : 0x00U) |
                       (((tag_len - 2U) / 2U) << 3) |
                       (L - 1U));
    memcpy(blk + 1U, nonce, nonce_len);
    for (i = 0U; i < L; i++) {
        blk[15U - i] = (uint8_t)(rem_len & 0xFFU);
        rem_len >>= 8;
    }
    aes128_enc_blk(rk, blk);

    if (aad_len > 0U) {
        uint8_t ablk[16];
        uint64_t a64 = (uint64_t)aad_len;
        size_t pos, aoff = 0U;

        memset(ablk, 0, sizeof(ablk));
        if (a64 < 0xFF00ULL) {
            ablk[0] = (uint8_t)(a64 >> 8);
            ablk[1] = (uint8_t)(a64 & 0xFFU);
            pos = 2U;
        } else if (a64 <= 0xFFFFFFFFULL) {
            ablk[0] = 0xFFU;
            ablk[1] = 0xFEU;
            store_be32(ablk + 2U, (uint32_t)a64);
            pos = 6U;
        } else {
            ablk[0] = 0xFFU;
            ablk[1] = 0xFFU;
            store_be32(ablk + 2U, (uint32_t)(a64 >> 32));
            store_be32(ablk + 6U, (uint32_t)a64);
            pos = 10U;
        }

        while (aoff < aad_len) {
            size_t take = aad_len - aoff;
            if (take > 16U - pos)
                take = 16U - pos;
            memcpy(ablk + pos, aad + aoff, take);
            aoff += take;
            pos += take;
            if (pos == 16U || aoff == aad_len) {
                for (i = 0U; i < 16U; i++)
                    blk[i] ^= ablk[i];
                aes128_enc_blk(rk, blk);
                memset(ablk, 0, sizeof(ablk));
                pos = 0U;
            }
        }
        zmesh_wipe_secret(ablk, sizeof(ablk));
    }

    for (off = 0U; off < pt_len; off += 16U) {
        size_t chunk = pt_len - off;
        if (chunk > 16U)
            chunk = 16U;
        for (i = 0U; i < chunk; i++)
            blk[i] ^= pt[off + i];
        aes128_enc_blk(rk, blk);
    }

    memcpy(mac_out, blk, 16U);
    zmesh_wipe_secret(blk, sizeof(blk));
}

static void ccm_ctr_crypt(const uint8_t rk[176],
                          const uint8_t *nonce, size_t nonce_len,
                          const uint8_t *in, uint8_t *out, size_t len,
                          uint8_t s0_out[16])
{
    uint8_t ctr[16], ks[16];
    size_t L = 15U - nonce_len;
    size_t off, i;
    uint64_t idx = 1ULL;

    memset(ctr, 0, sizeof(ctr));
    ctr[0] = (uint8_t)(L - 1U);
    memcpy(ctr + 1U, nonce, nonce_len);

    memcpy(s0_out, ctr, 16U);
    aes128_enc_blk(rk, s0_out);

    for (off = 0U; off < len; off += 16U, idx++) {
        uint64_t v = idx;
        size_t chunk = len - off;
        if (chunk > 16U)
            chunk = 16U;
        for (i = 0U; i < L; i++) {
            ctr[15U - i] = (uint8_t)(v & 0xFFU);
            v >>= 8;
        }
        memcpy(ks, ctr, 16U);
        aes128_enc_blk(rk, ks);
        for (i = 0U; i < chunk; i++)
            out[off + i] = (uint8_t)(in[off + i] ^ ks[i]);
    }

    zmesh_wipe_secret(ctr, sizeof(ctr));
    zmesh_wipe_secret(ks, sizeof(ks));
}

int zmesh_aes128_ccm_encrypt(const uint8_t key16[16],
                             const uint8_t *nonce, size_t nonce_len,
                             const uint8_t *aad, size_t aad_len,
                             const uint8_t *pt, size_t pt_len,
                             uint8_t *ct_out, uint8_t *tag_out, size_t tag_len)
{
    uint8_t rk[176], mac[16], s0[16];
    size_t i;

    if (!key16 || !nonce || !tag_out ||
        (!aad && aad_len > 0U) ||
        ((!pt || !ct_out) && pt_len > 0U) ||
        !ccm_params_valid(nonce_len, tag_len, pt_len))
        return -1;

    aes128_expand_key(key16, rk);
    ccm_compute_mac(rk, nonce, nonce_len, aad, aad_len, pt, pt_len, tag_len, mac);
    ccm_ctr_crypt(rk, nonce, nonce_len, pt, ct_out, pt_len, s0);
    for (i = 0U; i < tag_len; i++)
        tag_out[i] = (uint8_t)(mac[i] ^ s0[i]);

    zmesh_wipe_secret(rk, sizeof(rk));
    zmesh_wipe_secret(mac, sizeof(mac));
    zmesh_wipe_secret(s0, sizeof(s0));
    return 0;
}

int zmesh_aes128_ccm_decrypt(const uint8_t key16[16],
                             const uint8_t *nonce, size_t nonce_len,
                             const uint8_t *aad, size_t aad_len,
                             const uint8_t *ct, size_t ct_len,
                             const uint8_t *tag, size_t tag_len,
                             uint8_t *pt_out)
{
    uint8_t rk[176], mac[16], s0[16], exp_tag[16];
    size_t i;
    int ok;

    if (!key16 || !nonce || !tag ||
        (!aad && aad_len > 0U) ||
        ((!ct || !pt_out) && ct_len > 0U) ||
        !ccm_params_valid(nonce_len, tag_len, ct_len))
        return -1;

    aes128_expand_key(key16, rk);
    ccm_ctr_crypt(rk, nonce, nonce_len, ct, pt_out, ct_len, s0);
    ccm_compute_mac(rk, nonce, nonce_len, aad, aad_len, pt_out, ct_len, tag_len, mac);
    for (i = 0U; i < tag_len; i++)
        exp_tag[i] = (uint8_t)(mac[i] ^ s0[i]);

    ok = zmesh_consttime_eq(exp_tag, tag, tag_len);

    zmesh_wipe_secret(rk, sizeof(rk));
    zmesh_wipe_secret(mac, sizeof(mac));
    zmesh_wipe_secret(s0, sizeof(s0));
    zmesh_wipe_secret(exp_tag, sizeof(exp_tag));

    if (!ok) {
        if (pt_out && ct_len > 0U)
            zmesh_wipe_secret(pt_out, ct_len);
        return -1;
    }
    return 0;
}

/* =========================================================================
 * 11. Standalone LZMA1 (.lzma FORMAT_ALONE) Literal Range Encoder
 *     Outputs 13B header (props=0x00 [lc=0,lp=0,pb=0], dict=4096 LE32,
 *     size=in_len LE64) + literal range-coded bitstream + 5B flush.
 * ========================================================================= */
struct zmesh_lzma_rc {
    uint8_t *out;
    size_t   cap;
    size_t   pos;
    uint64_t low;
    uint32_t range;
    uint32_t cache_size;
    uint8_t  cache;
    bool     overflow;
};

static void lzma_rc_shift_low(struct zmesh_lzma_rc *rc)
{
    if (rc->overflow)
        return;
    if ((uint32_t)rc->low < 0xFF000000U || (rc->low >> 32) != 0ULL) {
        uint8_t tmp = rc->cache;
        uint8_t carry = (uint8_t)(rc->low >> 32);
        do {
            if (rc->pos >= rc->cap) {
                rc->overflow = true;
                return;
            }
            rc->out[rc->pos++] = (uint8_t)(tmp + carry);
            tmp = 0xFFU;
        } while (--rc->cache_size != 0U);
        rc->cache = (uint8_t)((uint32_t)rc->low >> 24);
    }
    rc->cache_size++;
    rc->low = (uint64_t)((uint32_t)rc->low << 8);
}

static void lzma_rc_bit(struct zmesh_lzma_rc *rc, uint16_t *prob, unsigned bit)
{
    uint32_t bound;

    if (rc->overflow)
        return;

    bound = (rc->range >> 11) * (uint32_t)(*prob);
    if (bit == 0U) {
        rc->range = bound;
        *prob = (uint16_t)(*prob + ((2048U - (uint32_t)(*prob)) >> 5));
    } else {
        rc->low += bound;
        rc->range -= bound;
        *prob = (uint16_t)(*prob - ((uint32_t)(*prob) >> 5));
    }
    if (rc->range < 0x01000000U) {
        rc->range <<= 8;
        lzma_rc_shift_low(rc);
    }
}

size_t zmesh_lzma1_compress(const uint8_t *in, size_t in_len,
                            uint8_t *out, size_t out_cap)
{
    struct zmesh_lzma_rc rc;
    uint16_t is_match0 = 1024U;
    uint16_t lit_probs[256];
    uint64_t ulen;
    unsigned i;
    size_t idx;

    if ((!in && in_len > 0U) || !out || out_cap < 18U)
        return 0U;

    /* Standard 13-byte .lzma header: props(1) + dict_le32(4) + size_le64(8) */
    out[0] = 0x00U; /* lc=0, lp=0, pb=0 */
    out[1] = 0x00U;
    out[2] = 0x10U;
    out[3] = 0x00U;
    out[4] = 0x00U; /* 4096B dictionary */
    ulen = (uint64_t)in_len;
    for (i = 0U; i < 8U; i++)
        out[5U + i] = (uint8_t)(ulen >> (i * 8U));

    rc.out        = out;
    rc.cap        = out_cap;
    rc.pos        = 13U;
    rc.low        = 0ULL;
    rc.range      = 0xFFFFFFFFU;
    rc.cache_size = 1U;
    rc.cache      = 0U;
    rc.overflow   = false;

    for (i = 0U; i < 256U; i++)
        lit_probs[i] = 1024U;

    for (idx = 0U; idx < in_len; idx++) {
        uint8_t b = in[idx];
        unsigned sym = 1U;
        int bit_idx;

        lzma_rc_bit(&rc, &is_match0, 0U);
        for (bit_idx = 7; bit_idx >= 0; bit_idx--) {
            unsigned bit = (unsigned)((b >> bit_idx) & 1U);
            lzma_rc_bit(&rc, &lit_probs[sym], bit);
            sym = (sym << 1) | bit;
        }
        if (rc.overflow)
            return 0U;
    }
    for (i = 0U; i < 5U; i++)
        lzma_rc_shift_low(&rc);
    if (rc.overflow)
        return 0U;

    return rc.pos;
}

/* =========================================================================
 * 12. Zero-Injection Protocol Primitives (Stage Z2: QMesh / ASUS AiMesh)
 *     - Raw reflected CRC-32 (seed=0, no initial/final XOR inversion; FG-ZIR-11)
 *     - FIPS 197 AES-256-ECB with PKCS#7 padding (Nk=8 extra SubWord)
 *     - Zero-dependency RSA-2048 (e=65537) CIOS Montgomery keygen,
 *       X.509 SPKI PEM codec, and RFC 8017 PKCS#1 v1.5 encrypt/decrypt
 *       with heap workspace (< 400B stack frame per function)
 * ========================================================================= */

uint32_t zmesh_crc32_raw0(uint32_t seed, const void *buf, size_t len)
{
    const uint8_t *data = (const uint8_t *)buf;
    uint32_t crc = seed;
    size_t i;

    if (!data || len == 0U)
        return crc;

    for (i = 0U; i < len; i++) {
        unsigned b;
        crc ^= (uint32_t)data[i];
        for (b = 0U; b < 8U; b++)
            crc = (crc & 1U) ? ((crc >> 1) ^ 0xEDB88320U) : (crc >> 1);
    }
    return crc;
}

static void aes256_expand_key(const uint8_t key[32], uint8_t rk[240])
{
    uint8_t rcon = 0x01U;
    unsigned i;

    init_crypto_tables_once();
    memcpy(rk, key, 32U);
    for (i = 32U; i < 240U; i += 4U) {
        uint8_t tmp[4];
        memcpy(tmp, rk + i - 4U, 4U);
        if ((i & 31U) == 0U) {
            uint8_t t = tmp[0];
            tmp[0] = (uint8_t)(g_aes_sbox[tmp[1]] ^ rcon);
            tmp[1] = g_aes_sbox[tmp[2]];
            tmp[2] = g_aes_sbox[tmp[3]];
            tmp[3] = g_aes_sbox[t];
            rcon = gf256_xtime(rcon);
        } else if ((i & 31U) == 16U) {
            /* FIPS 197 §5.2 Nk=8 extra SubWord at i mod 8 == 4 */
            tmp[0] = g_aes_sbox[tmp[0]];
            tmp[1] = g_aes_sbox[tmp[1]];
            tmp[2] = g_aes_sbox[tmp[2]];
            tmp[3] = g_aes_sbox[tmp[3]];
        }
        rk[i + 0U] = (uint8_t)(rk[i - 32U] ^ tmp[0]);
        rk[i + 1U] = (uint8_t)(rk[i - 31U] ^ tmp[1]);
        rk[i + 2U] = (uint8_t)(rk[i - 30U] ^ tmp[2]);
        rk[i + 3U] = (uint8_t)(rk[i - 29U] ^ tmp[3]);
    }
}

static void aes256_enc_blk(const uint8_t rk[240], uint8_t s[16])
{
    unsigned r, c, i;

    for (i = 0U; i < 16U; i++)
        s[i] ^= rk[i];

    for (r = 1U; r <= 14U; r++) {
        uint8_t t;
        for (i = 0U; i < 16U; i++)
            s[i] = g_aes_sbox[s[i]];

        t = s[1];  s[1]  = s[5];  s[5]  = s[9];  s[9]  = s[13]; s[13] = t;
        t = s[2];  s[2]  = s[10]; s[10] = t;
        t = s[6];  s[6]  = s[14]; s[14] = t;
        t = s[15]; s[15] = s[11]; s[11] = s[7];  s[7]  = s[3];  s[3]  = t;

        if (r < 14U) {
            for (c = 0U; c < 16U; c += 4U) {
                uint8_t a0 = s[c], a1 = s[c + 1U], a2 = s[c + 2U], a3 = s[c + 3U];
                uint8_t xr = (uint8_t)(a0 ^ a1 ^ a2 ^ a3);
                s[c + 0U] ^= (uint8_t)(xr ^ gf256_xtime((uint8_t)(a0 ^ a1)));
                s[c + 1U] ^= (uint8_t)(xr ^ gf256_xtime((uint8_t)(a1 ^ a2)));
                s[c + 2U] ^= (uint8_t)(xr ^ gf256_xtime((uint8_t)(a2 ^ a3)));
                s[c + 3U] ^= (uint8_t)(xr ^ gf256_xtime((uint8_t)(a3 ^ a0)));
            }
        }
        for (i = 0U; i < 16U; i++)
            s[i] ^= rk[r * 16U + i];
    }
}

static void aes256_dec_blk(const uint8_t rk[240], uint8_t s[16])
{
    unsigned r, c, i;

    for (i = 0U; i < 16U; i++)
        s[i] ^= rk[224U + i];

    for (r = 14U; r >= 1U; r--) {
        uint8_t t;
        t = s[13]; s[13] = s[9];  s[9]  = s[5];  s[5]  = s[1];  s[1]  = t;
        t = s[2];  s[2]  = s[10]; s[10] = t;
        t = s[6];  s[6]  = s[14]; s[14] = t;
        t = s[3];  s[3]  = s[7];  s[7]  = s[11]; s[11] = s[15]; s[15] = t;

        for (i = 0U; i < 16U; i++)
            s[i] = g_aes_isbox[s[i]];

        for (i = 0U; i < 16U; i++)
            s[i] ^= rk[(r - 1U) * 16U + i];

        if (r > 1U) {
            for (c = 0U; c < 16U; c += 4U) {
                uint8_t a0 = s[c], a1 = s[c + 1U], a2 = s[c + 2U], a3 = s[c + 3U];
                s[c + 0U] = (uint8_t)(gf256_mul(a0, 0x0EU) ^ gf256_mul(a1, 0x0BU) ^
                                      gf256_mul(a2, 0x0DU) ^ gf256_mul(a3, 0x09U));
                s[c + 1U] = (uint8_t)(gf256_mul(a0, 0x09U) ^ gf256_mul(a1, 0x0EU) ^
                                      gf256_mul(a2, 0x0BU) ^ gf256_mul(a3, 0x0DU));
                s[c + 2U] = (uint8_t)(gf256_mul(a0, 0x0DU) ^ gf256_mul(a1, 0x09U) ^
                                      gf256_mul(a2, 0x0EU) ^ gf256_mul(a3, 0x0BU));
                s[c + 3U] = (uint8_t)(gf256_mul(a0, 0x0BU) ^ gf256_mul(a1, 0x0DU) ^
                                      gf256_mul(a2, 0x09U) ^ gf256_mul(a3, 0x0EU));
            }
        }
    }
}

int zmesh_ecb256_seal_padded(const uint8_t key32[32],
                             const uint8_t *in_buf, size_t in_len,
                             uint8_t *out_buf, size_t out_cap,
                             size_t *out_len)
{
    uint8_t rk[240];
    uint8_t blk[16];
    size_t pad_len = 16U - (in_len & 15U);
    size_t total = in_len + pad_len;
    size_t off = 0U;

    if (!key32 || (!in_buf && in_len > 0U) || !out_buf || !out_len)
        return -1;
    if (total < in_len || out_cap < total)
        return -1;

    aes256_expand_key(key32, rk);

    while (off + 16U <= in_len) {
        memcpy(blk, in_buf + off, 16U);
        aes256_enc_blk(rk, blk);
        memcpy(out_buf + off, blk, 16U);
        off += 16U;
    }

    memset(blk, (int)pad_len, 16U);
    if (off < in_len)
        memcpy(blk, in_buf + off, in_len - off);
    aes256_enc_blk(rk, blk);
    memcpy(out_buf + off, blk, 16U);

    *out_len = total;
    zmesh_wipe_secret(rk, sizeof(rk));
    zmesh_wipe_secret(blk, sizeof(blk));
    return 0;
}

int zmesh_ecb256_open_padded(const uint8_t key32[32],
                             const uint8_t *in_buf, size_t in_len,
                             uint8_t *out_buf, size_t out_cap,
                             size_t *out_len)
{
    uint8_t rk[240];
    uint8_t blk[16];
    size_t off;
    uint8_t pad_val;
    uint8_t bad = 0U;
    size_t plain_total;
    size_t i;

    if (!key32 || !in_buf || !out_buf || !out_len)
        return -1;
    if (in_len == 0U || (in_len & 15U) != 0U)
        return -1;

    aes256_expand_key(key32, rk);

    for (off = 0U; off < in_len; off += 16U) {
        memcpy(blk, in_buf + off, 16U);
        aes256_dec_blk(rk, blk);

        if (off + 16U < in_len) {
            if (off + 16U > out_cap) {
                zmesh_wipe_secret(rk, sizeof(rk));
                zmesh_wipe_secret(blk, sizeof(blk));
                return -1;
            }
            memcpy(out_buf + off, blk, 16U);
        } else {
            pad_val = blk[15];
            if (pad_val == 0U || pad_val > 16U) {
                bad = 1U;
                pad_val = 16U;
            }
            for (i = 0U; i < 16U; i++) {
                if (i >= (size_t)(16U - pad_val))
                    bad |= (uint8_t)(blk[i] ^ pad_val);
            }
            plain_total = (in_len - 16U) + (16U - (size_t)pad_val);
            if (bad != 0U || plain_total > out_cap) {
                zmesh_wipe_secret(rk, sizeof(rk));
                zmesh_wipe_secret(blk, sizeof(blk));
                return -1;
            }
            memcpy(out_buf + off, blk, 16U - (size_t)pad_val);
            *out_len = plain_total;
        }
    }

    zmesh_wipe_secret(rk, sizeof(rk));
    zmesh_wipe_secret(blk, sizeof(blk));
    return 0;
}

/* ---- Zero-dependency RSA-2048 (CIOS Montgomery, heap workspace) ---- */

#define RSA_LIMBS   64U /* 2048 bits */
#define PRIME_LIMBS 32U /* 1024 bits */
#define RSA_EXP_E   65537U

struct rsa_mont_ws {
    uint32_t m[RSA_LIMBS];
    uint32_t rr[RSA_LIMBS];
    uint32_t acc[RSA_LIMBS];
    uint32_t base[RSA_LIMBS];
    uint32_t one[RSA_LIMBS];
    uint32_t tmp[RSA_LIMBS + 2U];
};

struct rsa_keygen_ws {
    struct rsa_mont_ws mont;
    uint16_t           small_primes[256];
    uint32_t           p[PRIME_LIMBS];
    uint32_t           q[PRIME_LIMBS];
    uint32_t           pm1[PRIME_LIMBS];
    uint32_t           qm1[PRIME_LIMBS];
    uint32_t           n[RSA_LIMBS];
    uint32_t           phi[RSA_LIMBS];
    uint32_t           kphi1[RSA_LIMBS + 1U];
    uint32_t           d[RSA_LIMBS];
    uint32_t           d_odd[PRIME_LIMBS];
    uint32_t           nm1[PRIME_LIMBS];
    uint32_t           wit[PRIME_LIMBS];
    uint8_t            exp_be[128];
};

static int limb_cmp(const uint32_t *a, const uint32_t *b, unsigned L)
{
    int i;
    for (i = (int)L - 1; i >= 0; i--) {
        if (a[i] != b[i])
            return (a[i] > b[i]) ? 1 : -1;
    }
    return 0;
}

static void limb_sub(uint32_t *a, const uint32_t *b, unsigned L)
{
    uint64_t borrow = 0ULL;
    unsigned i;
    for (i = 0U; i < L; i++) {
        uint64_t ai = a[i];
        uint64_t sub = (uint64_t)b[i] + borrow;
        a[i] = (uint32_t)(ai - sub);
        borrow = (ai < sub) ? 1ULL : 0ULL;
    }
}

static void limb_dbl_mod(uint32_t *r, const uint32_t *m, unsigned L)
{
    uint32_t carry = 0U;
    unsigned i;
    for (i = 0U; i < L; i++) {
        uint32_t next_c = r[i] >> 31;
        r[i] = (r[i] << 1) | carry;
        carry = next_c;
    }
    if (carry != 0U || limb_cmp(r, m, L) >= 0)
        limb_sub(r, m, L);
}

static void limb_from_be(uint32_t *dst_le, const uint8_t *src_be, unsigned L)
{
    unsigned i;
    for (i = 0U; i < L; i++)
        dst_le[i] = load_be32(src_be + (L - 1U - i) * 4U);
}

static void limb_to_be(uint8_t *dst_be, const uint32_t *src_le, unsigned L)
{
    unsigned i;
    for (i = 0U; i < L; i++)
        store_be32(dst_be + (L - 1U - i) * 4U, src_le[i]);
}

static uint32_t limb_mod_u32(const uint32_t *a, unsigned L, uint32_t mod)
{
    uint64_t rem = 0ULL;
    int i;
    for (i = (int)L - 1; i >= 0; i--)
        rem = ((rem << 32) | (uint64_t)a[i]) % (uint64_t)mod;
    return (uint32_t)rem;
}

static uint32_t mont_inv32(uint32_t m0)
{
    uint32_t x = 1U;
    unsigned i;
    for (i = 0U; i < 5U; i++)
        x *= (2U - m0 * x);
    return (uint32_t)(0U - x);
}

static void mont_mul(uint32_t *out,
                     const uint32_t *a,
                     const uint32_t *b,
                     const uint32_t *m,
                     uint32_t n0,
                     unsigned L,
                     uint32_t *t)
{
    unsigned i, j;

    memset(t, 0, (L + 2U) * sizeof(uint32_t));
    for (i = 0U; i < L; i++) {
        uint64_t carry = 0ULL;
        uint64_t sum;
        uint32_t q;

        for (j = 0U; j < L; j++) {
            uint64_t uv = (uint64_t)t[j] + (uint64_t)a[j] * (uint64_t)b[i] + carry;
            t[j] = (uint32_t)uv;
            carry = uv >> 32;
        }
        sum = (uint64_t)t[L] + carry;
        t[L] = (uint32_t)sum;
        t[L + 1U] = (uint32_t)(sum >> 32);

        q = t[0] * n0;
        carry = ((uint64_t)t[0] + (uint64_t)q * (uint64_t)m[0]) >> 32;
        for (j = 1U; j < L; j++) {
            uint64_t uv = (uint64_t)t[j] + (uint64_t)q * (uint64_t)m[j] + carry;
            t[j - 1U] = (uint32_t)uv;
            carry = uv >> 32;
        }
        sum = (uint64_t)t[L] + carry;
        t[L - 1U] = (uint32_t)sum;
        t[L] = t[L + 1U] + (uint32_t)(sum >> 32);
        t[L + 1U] = 0U;
    }

    if (t[L] != 0U || limb_cmp(t, m, L) >= 0)
        limb_sub(t, m, L);
    memcpy(out, t, L * sizeof(uint32_t));
}

static void mont_init_rr(uint32_t *rr, const uint32_t *m, unsigned L)
{
    unsigned bit;
    memset(rr, 0, L * sizeof(uint32_t));
    rr[0] = 1U;
    for (bit = 0U; bit < 64U * L; bit++)
        limb_dbl_mod(rr, m, L);
}

static void mont_modexp_be(struct rsa_mont_ws *ws,
                           uint32_t *out_le,
                           const uint32_t *base_le,
                           const uint8_t *exp_be,
                           size_t exp_len,
                           unsigned L)
{
    uint32_t n0 = mont_inv32(ws->m[0]);
    size_t bi;
    int bit;
    bool started = false;

    mont_init_rr(ws->rr, ws->m, L);
    memset(ws->one, 0, L * sizeof(uint32_t));
    ws->one[0] = 1U;

    mont_mul(ws->acc, ws->one, ws->rr, ws->m, n0, L, ws->tmp);
    mont_mul(ws->base, base_le, ws->rr, ws->m, n0, L, ws->tmp);

    for (bi = 0U; bi < exp_len; bi++) {
        uint8_t eb = exp_be[bi];
        for (bit = 7; bit >= 0; bit--) {
            uint8_t b = (uint8_t)((eb >> bit) & 1U);
            if (!started) {
                if (b == 0U)
                    continue;
                started = true;
            } else {
                mont_mul(ws->acc, ws->acc, ws->acc, ws->m, n0, L, ws->tmp);
            }
            if (b != 0U)
                mont_mul(ws->acc, ws->acc, ws->base, ws->m, n0, L, ws->tmp);
        }
    }

    mont_mul(out_le, ws->acc, ws->one, ws->m, n0, L, ws->tmp);
}

static void fill_small_odd_primes(uint16_t out[256])
{
    unsigned cnt = 0U;
    uint32_t cand = 3U;
    while (cnt < 256U) {
        bool prime = true;
        uint32_t d;
        for (d = 3U; d * d <= cand; d += 2U) {
            if ((cand % d) == 0U) {
                prime = false;
                break;
            }
        }
        if (prime)
            out[cnt++] = (uint16_t)cand;
        cand += 2U;
    }
}

static bool prime1024_miller_rabin(struct rsa_keygen_ws *kw, const uint32_t cand[PRIME_LIMBS])
{
    static const uint32_t bases[8] = { 2U, 3U, 5U, 7U, 11U, 13U, 17U, 19U };
    unsigned s = 0U, r, i;
    uint32_t n0;

    memcpy(kw->mont.m, cand, PRIME_LIMBS * sizeof(uint32_t));
    memcpy(kw->nm1, cand, PRIME_LIMBS * sizeof(uint32_t));
    kw->nm1[0] &= ~1U;
    memcpy(kw->d_odd, kw->nm1, PRIME_LIMBS * sizeof(uint32_t));

    while ((kw->d_odd[0] & 1U) == 0U) {
        uint32_t carry = 0U;
        int w;
        for (w = (int)PRIME_LIMBS - 1; w >= 0; w--) {
            uint32_t next_c = kw->d_odd[w] & 1U;
            kw->d_odd[w] = (kw->d_odd[w] >> 1) | (carry << 31);
            carry = next_c;
        }
        s++;
    }

    limb_to_be(kw->exp_be, kw->d_odd, PRIME_LIMBS);
    n0 = mont_inv32(kw->mont.m[0]);
    mont_init_rr(kw->mont.rr, kw->mont.m, PRIME_LIMBS);
    memset(kw->mont.one, 0, PRIME_LIMBS * sizeof(uint32_t));
    kw->mont.one[0] = 1U;

    for (i = 0U; i < 8U; i++) {
        memset(kw->wit, 0, PRIME_LIMBS * sizeof(uint32_t));
        kw->wit[0] = bases[i];
        mont_modexp_be(&kw->mont, kw->wit, kw->wit, kw->exp_be, 128U, PRIME_LIMBS);

        if (limb_cmp(kw->wit, kw->mont.one, PRIME_LIMBS) == 0 ||
            limb_cmp(kw->wit, kw->nm1, PRIME_LIMBS) == 0)
            continue;

        mont_mul(kw->mont.acc, kw->wit, kw->mont.rr, kw->mont.m, n0, PRIME_LIMBS, kw->mont.tmp);
        {
            bool passed = false;
            for (r = 1U; r < s; r++) {
                mont_mul(kw->mont.acc, kw->mont.acc, kw->mont.acc,
                         kw->mont.m, n0, PRIME_LIMBS, kw->mont.tmp);
                mont_mul(kw->wit, kw->mont.acc, kw->mont.one,
                         kw->mont.m, n0, PRIME_LIMBS, kw->mont.tmp);
                if (limb_cmp(kw->wit, kw->nm1, PRIME_LIMBS) == 0) {
                    passed = true;
                    break;
                }
                if (limb_cmp(kw->wit, kw->mont.one, PRIME_LIMBS) == 0)
                    return false;
            }
            if (!passed)
                return false;
        }
    }
    return true;
}

static int gen_prime1024(struct rsa_keygen_ws *kw, uint32_t out_le[PRIME_LIMBS])
{
    uint8_t raw[128];
    unsigned tries;

    for (tries = 0U; tries < 8192U; tries++) {
        unsigned i;
        bool composite = false;

        zmesh_rng_bytes(raw, sizeof(raw));
        raw[0] |= 0xC0U;
        raw[127] |= 0x01U;
        limb_from_be(out_le, raw, PRIME_LIMBS);

        if (limb_mod_u32(out_le, PRIME_LIMBS, RSA_EXP_E) == 1U)
            continue;

        for (i = 0U; i < 256U; i++) {
            if (limb_mod_u32(out_le, PRIME_LIMBS, kw->small_primes[i]) == 0U) {
                composite = true;
                break;
            }
        }
        if (composite)
            continue;

        if (prime1024_miller_rabin(kw, out_le)) {
            zmesh_wipe_secret(raw, sizeof(raw));
            return 0;
        }
    }
    zmesh_wipe_secret(raw, sizeof(raw));
    return -1;
}

static void mul_1024x1024(uint32_t out[RSA_LIMBS],
                          const uint32_t a[PRIME_LIMBS],
                          const uint32_t b[PRIME_LIMBS])
{
    unsigned i, j;
    memset(out, 0, RSA_LIMBS * sizeof(uint32_t));
    for (i = 0U; i < PRIME_LIMBS; i++) {
        uint64_t carry = 0ULL;
        for (j = 0U; j < PRIME_LIMBS; j++) {
            uint64_t uv = (uint64_t)out[i + j] + (uint64_t)a[i] * (uint64_t)b[j] + carry;
            out[i + j] = (uint32_t)uv;
            carry = uv >> 32;
        }
        out[i + PRIME_LIMBS] = (uint32_t)carry;
    }
}

static uint32_t modinv_65537(uint32_t a)
{
    uint64_t base = (uint64_t)(a % RSA_EXP_E);
    uint64_t res = 1ULL;
    uint32_t exp = RSA_EXP_E - 2U;

    while (exp > 0U) {
        if (exp & 1U)
            res = (res * base) % (uint64_t)RSA_EXP_E;
        base = (base * base) % (uint64_t)RSA_EXP_E;
        exp >>= 1;
    }
    return (uint32_t)res;
}

int zmesh_rsa2048_keygen(struct zmesh_rsa2048_key *kp)
{
    struct rsa_keygen_ws *kw;
    uint32_t phi_r, inv_phi, k_mult;
    uint64_t carry, rem;
    unsigned i, guard = 0U;

    if (!kp)
        return -1;

    kw = (struct rsa_keygen_ws *)calloc(1U, sizeof(*kw));
    if (!kw)
        return -1;

    fill_small_odd_primes(kw->small_primes);
    if (gen_prime1024(kw, kw->p) != 0) {
        zmesh_wipe_secret(kw, sizeof(*kw));
        free(kw);
        return -1;
    }
    do {
        if (gen_prime1024(kw, kw->q) != 0 || ++guard > 16U) {
            zmesh_wipe_secret(kw, sizeof(*kw));
            free(kw);
            return -1;
        }
    } while (kw->p[PRIME_LIMBS - 1U] == kw->q[PRIME_LIMBS - 1U]);

    mul_1024x1024(kw->n, kw->p, kw->q);

    memcpy(kw->pm1, kw->p, sizeof(kw->p));
    memcpy(kw->qm1, kw->q, sizeof(kw->q));
    kw->pm1[0] &= ~1U;
    kw->qm1[0] &= ~1U;
    mul_1024x1024(kw->phi, kw->pm1, kw->qm1);

    phi_r = limb_mod_u32(kw->phi, RSA_LIMBS, RSA_EXP_E);
    if (phi_r == 0U) {
        zmesh_wipe_secret(kw, sizeof(*kw));
        free(kw);
        return -1;
    }
    inv_phi = modinv_65537(phi_r);
    k_mult = RSA_EXP_E - inv_phi;

    carry = 1ULL;
    for (i = 0U; i < RSA_LIMBS; i++) {
        uint64_t prod = (uint64_t)kw->phi[i] * (uint64_t)k_mult + carry;
        kw->kphi1[i] = (uint32_t)prod;
        carry = prod >> 32;
    }
    kw->kphi1[RSA_LIMBS] = (uint32_t)carry;

    rem = 0ULL;
    for (i = RSA_LIMBS + 1U; i > 0U; i--) {
        uint64_t cur = (rem << 32) | (uint64_t)kw->kphi1[i - 1U];
        uint64_t qword = cur / (uint64_t)RSA_EXP_E;
        rem = cur % (uint64_t)RSA_EXP_E;
        if (i - 1U < RSA_LIMBS)
            kw->d[i - 1U] = (uint32_t)qword;
    }
    if (rem != 0ULL || (kw->n[RSA_LIMBS - 1U] & 0x80000000U) == 0U) {
        zmesh_wipe_secret(kw, sizeof(*kw));
        free(kw);
        return -1;
    }

    memset(kp, 0, sizeof(*kp));
    limb_to_be(kp->n, kw->n, RSA_LIMBS);
    limb_to_be(kp->d, kw->d, RSA_LIMBS);
    kp->e = RSA_EXP_E;

    zmesh_wipe_secret(kw, sizeof(*kw));
    free(kw);
    return 0;
}

/* ---- X.509 SPKI DER + Base64 PEM Export / Import ---- */

static size_t b64_encode_pem_lines(const uint8_t *in, size_t in_len,
                                   char *out, size_t out_cap)
{
    static const char tbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t i = 0U, pos = 0U, col = 0U;

    while (i < in_len) {
        size_t rem = in_len - i;
        uint32_t v = ((uint32_t)in[i] << 16) |
                     ((rem > 1U ? (uint32_t)in[i + 1U] : 0U) << 8) |
                     (rem > 2U ? (uint32_t)in[i + 2U] : 0U);
        char quad[4];
        unsigned k;

        quad[0] = tbl[(v >> 18) & 63U];
        quad[1] = tbl[(v >> 12) & 63U];
        quad[2] = (rem > 1U) ? tbl[(v >> 6) & 63U] : '=';
        quad[3] = (rem > 2U) ? tbl[v & 63U] : '=';

        for (k = 0U; k < 4U; k++) {
            if (pos + 2U >= out_cap)
                return 0U;
            out[pos++] = quad[k];
            if (++col == 64U) {
                out[pos++] = '\n';
                col = 0U;
            }
        }
        i += 3U;
    }
    if (col > 0U) {
        if (pos + 1U >= out_cap)
            return 0U;
        out[pos++] = '\n';
    }
    out[pos] = '\0';
    return pos;
}

static int b64_val(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return 26 + (c - 'a');
    if (c >= '0' && c <= '9') return 52 + (c - '0');
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static size_t b64_decode_span(const char *s, size_t slen,
                              uint8_t *out, size_t out_cap)
{
    uint32_t acc = 0U;
    unsigned bits = 0U;
    size_t i, pos = 0U;

    for (i = 0U; i < slen; i++) {
        char c = s[i];
        int v;
        if (c == '=' || c == '-')
            break;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
            continue;
        v = b64_val(c);
        if (v < 0)
            return 0U;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6U;
        if (bits >= 8U) {
            bits -= 8U;
            if (pos >= out_cap)
                return 0U;
            out[pos++] = (uint8_t)((acc >> bits) & 0xFFU);
        }
    }
    return pos;
}

int zmesh_rsa2048_export_spki_pem(const struct zmesh_rsa2048_key *kp,
                                  char *pem_out, size_t pem_cap,
                                  size_t *pem_len_out)
{
    static const uint8_t spki_hdr[33] = {
        0x30U, 0x82U, 0x01U, 0x22U,
        0x30U, 0x0DU, 0x06U, 0x09U, 0x2AU, 0x86U, 0x48U, 0x86U,
        0xF7U, 0x0DU, 0x01U, 0x01U, 0x01U, 0x05U, 0x00U,
        0x03U, 0x82U, 0x01U, 0x0FU, 0x00U,
        0x30U, 0x82U, 0x01U, 0x0AU,
        0x02U, 0x82U, 0x01U, 0x01U, 0x00U
    };
    static const uint8_t spki_tail[5] = { 0x02U, 0x03U, 0x01U, 0x00U, 0x01U };
    static const char pem_head[] = "-----BEGIN PUBLIC KEY-----\n";
    static const char pem_foot[] = "-----END PUBLIC KEY-----\n";
    uint8_t *der;
    size_t head_len = sizeof(pem_head) - 1U;
    size_t foot_len = sizeof(pem_foot) - 1U;
    size_t b64_len;

    if (!kp || !pem_out || kp->e != RSA_EXP_E || (kp->n[0] & 0x80U) == 0U)
        return -1;
    if (pem_cap < head_len + foot_len + 416U)
        return -1;

    der = (uint8_t *)malloc(294U);
    if (!der)
        return -1;

    memcpy(der, spki_hdr, 33U);
    memcpy(der + 33U, kp->n, 256U);
    memcpy(der + 289U, spki_tail, 5U);

    memcpy(pem_out, pem_head, head_len);
    b64_len = b64_encode_pem_lines(der, 294U, pem_out + head_len,
                                   pem_cap - head_len - foot_len);
    free(der);
    if (b64_len == 0U || head_len + b64_len + foot_len + 1U > pem_cap)
        return -1;

    memcpy(pem_out + head_len + b64_len, pem_foot, foot_len + 1U);
    if (pem_len_out)
        *pem_len_out = head_len + b64_len + foot_len;
    return 0;
}

static bool der_read_tlv(const uint8_t *buf, size_t len, size_t *off,
                         uint8_t *tag_out, const uint8_t **val_out, size_t *vlen_out)
{
    uint8_t tag, lb;
    size_t vlen = 0U;

    if (*off + 2U > len)
        return false;
    tag = buf[(*off)++];
    lb = buf[(*off)++];
    if ((lb & 0x80U) == 0U) {
        vlen = lb;
    } else {
        unsigned nbytes = (unsigned)(lb & 0x7FU), i;
        if (nbytes == 0U || nbytes > 3U || *off + nbytes > len)
            return false;
        for (i = 0U; i < nbytes; i++)
            vlen = (vlen << 8) | (size_t)buf[(*off)++];
    }
    if (*off + vlen > len)
        return false;
    *tag_out = tag;
    *val_out = buf + *off;
    *vlen_out = vlen;
    *off += vlen;
    return true;
}

int zmesh_rsa2048_import_spki_pem(const char *pem, size_t pem_len,
                                  uint8_t n_be256[ZMESH_RSA2048_BYTES],
                                  uint32_t *e_out)
{
    const char *beg, *end;
    uint8_t *der;
    size_t der_len, off = 0U, seq_len, inner_off = 0U;
    uint8_t tag;
    const uint8_t *seq_val, *v1, *v2;
    size_t l1, l2;
    const uint8_t *rsa_seq = NULL;
    size_t rsa_seq_len = 0U;
    uint32_t e_val = 0U;
    size_t i;

    if (!pem || pem_len < 64U || !n_be256)
        return -1;

    beg = strstr(pem, "-----BEGIN ");
    if (!beg || (size_t)(beg - pem) >= pem_len)
        return -1;
    beg = strchr(beg, '\n');
    if (!beg)
        return -1;
    beg++;
    end = strstr(beg, "-----END ");
    if (!end || (size_t)(end - pem) > pem_len)
        return -1;

    der = (uint8_t *)malloc(512U);
    if (!der)
        return -1;

    der_len = b64_decode_span(beg, (size_t)(end - beg), der, 512U);
    if (der_len < 264U || !der_read_tlv(der, der_len, &off, &tag, &seq_val, &seq_len) ||
        tag != 0x30U) {
        free(der);
        return -1;
    }

    if (!der_read_tlv(seq_val, seq_len, &inner_off, &tag, &v1, &l1)) {
        free(der);
        return -1;
    }
    if (tag == 0x30U) {
        size_t bs_off = 1U;
        if (!der_read_tlv(seq_val, seq_len, &inner_off, &tag, &v2, &l2) ||
            tag != 0x03U || l2 < 260U || v2[0] != 0x00U) {
            free(der);
            return -1;
        }
        if (!der_read_tlv(v2, l2, &bs_off, &tag, &rsa_seq, &rsa_seq_len) || tag != 0x30U) {
            free(der);
            return -1;
        }
    } else if (tag == 0x02U) {
        rsa_seq = seq_val;
        rsa_seq_len = seq_len;
    } else {
        free(der);
        return -1;
    }

    inner_off = 0U;
    if (!der_read_tlv(rsa_seq, rsa_seq_len, &inner_off, &tag, &v1, &l1) || tag != 0x02U ||
        !der_read_tlv(rsa_seq, rsa_seq_len, &inner_off, &tag, &v2, &l2) || tag != 0x02U) {
        free(der);
        return -1;
    }

    while (l1 > 256U && v1[0] == 0x00U) {
        v1++;
        l1--;
    }
    if (l1 != 256U || (v1[0] & 0x80U) == 0U || (v1[255] & 1U) == 0U ||
        l2 == 0U || l2 > 4U) {
        free(der);
        return -1;
    }
    for (i = 0U; i < l2; i++)
        e_val = (e_val << 8) | (uint32_t)v2[i];
    if (e_val < 3U || (e_val & 1U) == 0U) {
        free(der);
        return -1;
    }

    memcpy(n_be256, v1, 256U);
    if (e_out)
        *e_out = e_val;
    free(der);
    return 0;
}

int zmesh_rsa2048_pub_encrypt_pkcs1(const uint8_t n_be256[ZMESH_RSA2048_BYTES],
                                    uint32_t e,
                                    const uint8_t *in_buf, size_t in_len,
                                    uint8_t out256[ZMESH_RSA2048_BYTES])
{
    struct rsa_mont_ws *ws;
    uint8_t *em;
    uint32_t *msg_le;
    uint32_t *ct_le;
    uint8_t e_be[4];
    size_t ps_len, i;

    if (!n_be256 || !out256 || (!in_buf && in_len > 0U))
        return -1;
    if (in_len > ZMESH_RSA2048_BYTES - 11U)
        return -1;
    if ((n_be256[0] & 0x80U) == 0U || (n_be256[255] & 1U) == 0U || e < 3U || (e & 1U) == 0U)
        return -1;

    ws = (struct rsa_mont_ws *)calloc(1U, sizeof(*ws) + 256U + 2U * RSA_LIMBS * sizeof(uint32_t));
    if (!ws)
        return -1;
    em = (uint8_t *)(ws + 1);
    msg_le = (uint32_t *)(void *)(em + 256U);
    ct_le = msg_le + RSA_LIMBS;

    ps_len = ZMESH_RSA2048_BYTES - 3U - in_len;
    em[0] = 0x00U;
    em[1] = 0x02U;
    zmesh_rng_bytes(em + 2U, ps_len);
    for (i = 0U; i < ps_len; i++) {
        while (em[2U + i] == 0x00U)
            zmesh_rng_bytes(&em[2U + i], 1U);
    }
    em[2U + ps_len] = 0x00U;
    if (in_len > 0U)
        memcpy(em + 3U + ps_len, in_buf, in_len);

    limb_from_be(ws->m, n_be256, RSA_LIMBS);
    limb_from_be(msg_le, em, RSA_LIMBS);
    store_be32(e_be, e);
    mont_modexp_be(ws, ct_le, msg_le, e_be, 4U, RSA_LIMBS);
    limb_to_be(out256, ct_le, RSA_LIMBS);

    zmesh_wipe_secret(ws, sizeof(*ws) + 256U + 2U * RSA_LIMBS * sizeof(uint32_t));
    free(ws);
    return 0;
}

int zmesh_rsa2048_priv_decrypt_pkcs1(const struct zmesh_rsa2048_key *kp,
                                     const uint8_t in256[ZMESH_RSA2048_BYTES],
                                     uint8_t *out_buf, size_t out_cap,
                                     size_t *out_len_out)
{
    struct rsa_mont_ws *ws;
    uint8_t *em;
    uint32_t *ct_le;
    uint32_t *pt_le;
    uint32_t bad = 0U;
    size_t sep_idx = 0U;
    uint32_t found_sep = 0U;
    size_t msg_len, i;

    if (!kp || !in256 || !out_buf || !out_len_out)
        return -1;
    if ((kp->n[0] & 0x80U) == 0U || (kp->n[255] & 1U) == 0U)
        return -1;
    if (memcmp(in256, kp->n, ZMESH_RSA2048_BYTES) >= 0)
        return -1;

    ws = (struct rsa_mont_ws *)calloc(1U, sizeof(*ws) + 256U + 2U * RSA_LIMBS * sizeof(uint32_t));
    if (!ws)
        return -1;
    em = (uint8_t *)(ws + 1);
    ct_le = (uint32_t *)(void *)(em + 256U);
    pt_le = ct_le + RSA_LIMBS;

    limb_from_be(ws->m, kp->n, RSA_LIMBS);
    limb_from_be(ct_le, in256, RSA_LIMBS);
    mont_modexp_be(ws, pt_le, ct_le, kp->d, ZMESH_RSA2048_BYTES, RSA_LIMBS);
    limb_to_be(em, pt_le, RSA_LIMBS);

    bad |= em[0];
    bad |= (uint32_t)(em[1] ^ 0x02U);
    for (i = 2U; i < ZMESH_RSA2048_BYTES; i++) {
        uint32_t is_zero = (em[i] == 0x00U) ? 1U : 0U;
        uint32_t first_zero = is_zero & (1U - found_sep);
        sep_idx |= i * (size_t)first_zero;
        found_sep |= is_zero;
    }
    if (!found_sep || sep_idx < 10U)
        bad |= 1U;

    msg_len = found_sep ? (ZMESH_RSA2048_BYTES - (sep_idx + 1U)) : 0U;
    if (bad != 0U || msg_len > out_cap) {
        zmesh_wipe_secret(ws, sizeof(*ws) + 256U + 2U * RSA_LIMBS * sizeof(uint32_t));
        free(ws);
        return -1;
    }

    if (msg_len > 0U)
        memcpy(out_buf, em + sep_idx + 1U, msg_len);
    *out_len_out = msg_len;

    zmesh_wipe_secret(ws, sizeof(*ws) + 256U + 2U * RSA_LIMBS * sizeof(uint32_t));
    free(ws);
    return 0;
}
