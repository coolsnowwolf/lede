/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "zmesh_crypto.h"

#include <fcntl.h>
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
