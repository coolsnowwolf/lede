/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "zte_pond.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef __linux__
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <mtd/mtd-user.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/sysmacros.h>
#endif

static void sb_reserve(struct zte_strbuf *sb, size_t extra)
{
	size_t need;
	size_t ncap;
	char *nbuf;

	if (sb->oom)
		return;
	if (extra > SIZE_MAX - sb->len - 1) {
		sb->oom = true;
		return;
	}
	need = sb->len + extra + 1;
	if (need <= sb->cap)
		return;

	ncap = sb->cap ? sb->cap : 512;
	while (ncap < need) {
		if (ncap > SIZE_MAX / 2) {
			ncap = need;
			break;
		}
		ncap *= 2;
	}
	nbuf = realloc(sb->buf, ncap);
	if (!nbuf) {
		sb->oom = true;
		return;
	}
	sb->buf = nbuf;
	sb->cap = ncap;
}

void sb_init(struct zte_strbuf *sb, size_t initial_cap)
{
	sb->buf = NULL;
	sb->len = 0;
	sb->cap = 0;
	sb->oom = false;
	sb_reserve(sb, initial_cap ? initial_cap : 512);
	if (sb->buf)
		sb->buf[0] = '\0';
}

void sb_free(struct zte_strbuf *sb)
{
	free(sb->buf);
	sb->buf = NULL;
	sb->len = 0;
	sb->cap = 0;
	sb->oom = false;
}

void sb_puts(struct zte_strbuf *sb, const char *s)
{
	size_t n;

	if (!s || sb->oom)
		return;
	n = strlen(s);
	sb_reserve(sb, n);
	if (sb->oom)
		return;
	memcpy(sb->buf + sb->len, s, n);
	sb->len += n;
	sb->buf[sb->len] = '\0';
}

void sb_appendf(struct zte_strbuf *sb, const char *fmt, ...)
{
	va_list ap, ap2;
	int n;

	if (sb->oom)
		return;
	va_start(ap, fmt);
	va_copy(ap2, ap);
	n = vsnprintf(NULL, 0, fmt, ap);
	va_end(ap);
	if (n < 0) {
		va_end(ap2);
		return;
	}
	sb_reserve(sb, (size_t)n);
	if (!sb->oom) {
		vsnprintf(sb->buf + sb->len, sb->cap - sb->len, fmt, ap2);
		sb->len += (size_t)n;
	}
	va_end(ap2);
}

void sb_put_json_str(struct zte_strbuf *sb, const char *s)
{
	const unsigned char *p;

	sb_puts(sb, "\"");
	if (s) {
		for (p = (const unsigned char *)s; *p; p++) {
			switch (*p) {
			case '"':
				sb_puts(sb, "\\\"");
				break;
			case '\\':
				sb_puts(sb, "\\\\");
				break;
			case '\b':
				sb_puts(sb, "\\b");
				break;
			case '\f':
				sb_puts(sb, "\\f");
				break;
			case '\n':
				sb_puts(sb, "\\n");
				break;
			case '\r':
				sb_puts(sb, "\\r");
				break;
			case '\t':
				sb_puts(sb, "\\t");
				break;
			default:
				if (*p < 0x20)
					sb_appendf(sb, "\\u%04x", (unsigned int)*p);
				else
					sb_appendf(sb, "%c", (char)*p);
				break;
			}
		}
	}
	sb_puts(sb, "\"");
}

void zte_secure_zero(void *ptr, size_t len)
{
	volatile unsigned char *vp = (volatile unsigned char *)ptr;

	while (len--)
		*vp++ = 0;
}

uint64_t zte_mono_ms(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return 0;
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static int hex_nibble(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

bool zte_hex_to_bytes(const char *hex, uint8_t *out, size_t out_len)
{
	size_t i;

	if (!hex || !out)
		return false;
	if (hex[0] == '0' && (hex[1] == 'x' || hex[1] == 'X'))
		hex += 2;
	if (strlen(hex) != out_len * 2)
		return false;
	for (i = 0; i < out_len; i++) {
		int hi = hex_nibble(hex[i * 2]);
		int lo = hex_nibble(hex[i * 2 + 1]);

		if (hi < 0 || lo < 0)
			return false;
		out[i] = (uint8_t)((hi << 4) | lo);
	}
	return true;
}

void zte_bytes_to_hex(const uint8_t *in, size_t in_len, char *out, bool upper)
{
	static const char lo_lut[] = "0123456789abcdef";
	static const char hi_lut[] = "0123456789ABCDEF";
	const char *lut = upper ? hi_lut : lo_lut;
	size_t i;

	for (i = 0; i < in_len; i++) {
		out[i * 2] = lut[(in[i] >> 4) & 0xf];
		out[i * 2 + 1] = lut[in[i] & 0xf];
	}
	out[in_len * 2] = '\0';
}

/* --- Compact AES-128 & RFC 4493 AES-CMAC --- */
static const uint8_t aes_sbox[256] = {
	0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5,
	0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
	0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0,
	0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
	0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc,
	0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
	0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a,
	0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
	0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0,
	0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
	0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b,
	0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
	0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85,
	0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
	0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5,
	0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
	0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17,
	0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
	0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88,
	0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
	0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c,
	0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
	0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9,
	0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
	0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6,
	0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
	0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e,
	0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
	0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94,
	0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
	0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68,
	0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16,
};

static inline uint8_t gf_xtime(uint8_t x)
{
	return (uint8_t)((x << 1) ^ ((x & 0x80U) ? 0x1bU : 0x00U));
}

void zte_aes128_encrypt(const uint8_t key[16], const uint8_t in[16],
			uint8_t out[16])
{
	static const uint8_t rcon[10] = {
		0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36,
	};
	uint8_t rk[176];
	uint8_t st[16];
	unsigned int i, r, c;

	memcpy(rk, key, 16);
	for (i = 4; i < 44; i++) {
		uint8_t tmp[4];

		memcpy(tmp, &rk[(i - 1) * 4], 4);
		if ((i & 3U) == 0) {
			uint8_t t = tmp[0];

			tmp[0] = aes_sbox[tmp[1]] ^ rcon[(i / 4) - 1];
			tmp[1] = aes_sbox[tmp[2]];
			tmp[2] = aes_sbox[tmp[3]];
			tmp[3] = aes_sbox[t];
		}
		for (c = 0; c < 4; c++)
			rk[i * 4 + c] = rk[(i - 4) * 4 + c] ^ tmp[c];
	}

	for (i = 0; i < 16; i++)
		st[i] = in[i] ^ rk[i];

	for (r = 1; r <= 10; r++) {
		uint8_t t;

		for (i = 0; i < 16; i++)
			st[i] = aes_sbox[st[i]];

		t = st[1]; st[1] = st[5]; st[5] = st[9]; st[9] = st[13]; st[13] = t;
		t = st[2]; st[2] = st[10]; st[10] = t;
		t = st[6]; st[6] = st[14]; st[14] = t;
		t = st[15]; st[15] = st[11]; st[11] = st[7]; st[7] = st[3]; st[3] = t;

		if (r < 10) {
			for (c = 0; c < 4; c++) {
				uint8_t *col = &st[c * 4];
				uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
				uint8_t xr = a0 ^ a1 ^ a2 ^ a3;

				col[0] ^= xr ^ gf_xtime(a0 ^ a1);
				col[1] ^= xr ^ gf_xtime(a1 ^ a2);
				col[2] ^= xr ^ gf_xtime(a2 ^ a3);
				col[3] ^= xr ^ gf_xtime(a3 ^ a0);
			}
		}

		for (i = 0; i < 16; i++)
			st[i] ^= rk[r * 16 + i];
	}

	memcpy(out, st, 16);
	zte_secure_zero(rk, sizeof(rk));
	zte_secure_zero(st, sizeof(st));
}

static void cmac_subkey(const uint8_t in[16], uint8_t out[16])
{
	uint8_t carry = 0;
	int i;

	for (i = 15; i >= 0; i--) {
		uint8_t next = (in[i] & 0x80U) ? 1U : 0U;

		out[i] = (uint8_t)((in[i] << 1) | carry);
		carry = next;
	}
	if (in[0] & 0x80U)
		out[15] ^= 0x87U;
}

void zte_aes128_cmac(const uint8_t key[16], const uint8_t *msg, size_t len,
		     uint8_t mac[16])
{
	uint8_t zero[16] = { 0 };
	uint8_t l[16], k1[16], k2[16];
	uint8_t x[16] = { 0 }, y[16], m_last[16];
	size_t n, i, j;
	bool complete;

	zte_aes128_encrypt(key, zero, l);
	cmac_subkey(l, k1);
	cmac_subkey(k1, k2);

	n = (len + 15) / 16;
	if (n == 0) {
		n = 1;
		complete = false;
	} else {
		complete = (len % 16) == 0;
	}

	if (complete) {
		for (i = 0; i < 16; i++)
			m_last[i] = msg[(n - 1) * 16 + i] ^ k1[i];
	} else {
		size_t rem = len % 16;

		memset(m_last, 0, sizeof(m_last));
		if (rem > 0)
			memcpy(m_last, &msg[(n - 1) * 16], rem);
		m_last[rem] = 0x80U;
		for (i = 0; i < 16; i++)
			m_last[i] ^= k2[i];
	}

	for (i = 0; i + 1 < n; i++) {
		for (j = 0; j < 16; j++)
			y[j] = x[j] ^ msg[i * 16 + j];
		zte_aes128_encrypt(key, y, x);
	}
	for (j = 0; j < 16; j++)
		y[j] = x[j] ^ m_last[j];
	zte_aes128_encrypt(key, y, mac);

	zte_secure_zero(l, sizeof(l));
	zte_secure_zero(k1, sizeof(k1));
	zte_secure_zero(k2, sizeof(k2));
	zte_secure_zero(x, sizeof(x));
	zte_secure_zero(y, sizeof(y));
	zte_secure_zero(m_last, sizeof(m_last));
}

/* --- Pure C11 SHA-256 (FIPS 180-4) & HMAC-SHA-256 (RFC 2104) --- */
static const uint32_t g_sha256_k[64] = {
	0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U,
	0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
	0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U,
	0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
	0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU,
	0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
	0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U,
	0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
	0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U,
	0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
	0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U,
	0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
	0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U,
	0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
	0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U,
	0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U
};

struct zte_sha256_ctx {
	uint32_t state[8];
	uint64_t total_bits;
	uint8_t buf[64];
	size_t buf_len;
};

static inline uint32_t sha256_rotr32(uint32_t x, unsigned int n)
{
	return (x >> n) | (x << (32U - n));
}

static void sha256_compress(struct zte_sha256_ctx *c, const uint8_t block[64])
{
	uint32_t w[64];
	uint32_t a, b, cc, d, e, f, g, h;
	unsigned int i;

	for (i = 0; i < 16U; i++) {
		w[i] = ((uint32_t)block[i * 4U] << 24) |
		       ((uint32_t)block[i * 4U + 1U] << 16) |
		       ((uint32_t)block[i * 4U + 2U] << 8) |
		       (uint32_t)block[i * 4U + 3U];
	}
	for (i = 16U; i < 64U; i++) {
		uint32_t s0 = sha256_rotr32(w[i - 15U], 7U) ^
			      sha256_rotr32(w[i - 15U], 18U) ^ (w[i - 15U] >> 3);
		uint32_t s1 = sha256_rotr32(w[i - 2U], 17U) ^
			      sha256_rotr32(w[i - 2U], 19U) ^ (w[i - 2U] >> 10);
		w[i] = w[i - 16U] + s0 + w[i - 7U] + s1;
	}

	a = c->state[0];
	b = c->state[1];
	cc = c->state[2];
	d = c->state[3];
	e = c->state[4];
	f = c->state[5];
	g = c->state[6];
	h = c->state[7];

	for (i = 0; i < 64U; i++) {
		uint32_t S1 = sha256_rotr32(e, 6U) ^ sha256_rotr32(e, 11U) ^
			      sha256_rotr32(e, 25U);
		uint32_t ch = (e & f) ^ ((~e) & g);
		uint32_t t1 = h + S1 + ch + g_sha256_k[i] + w[i];
		uint32_t S0 = sha256_rotr32(a, 2U) ^ sha256_rotr32(a, 13U) ^
			      sha256_rotr32(a, 22U);
		uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
		uint32_t t2 = S0 + maj;

		h = g;
		g = f;
		f = e;
		e = d + t1;
		d = cc;
		cc = b;
		b = a;
		a = t1 + t2;
	}

	c->state[0] += a;
	c->state[1] += b;
	c->state[2] += cc;
	c->state[3] += d;
	c->state[4] += e;
	c->state[5] += f;
	c->state[6] += g;
	c->state[7] += h;
	zte_secure_zero(w, sizeof(w));
}

static void sha256_init(struct zte_sha256_ctx *c)
{
	c->state[0] = 0x6a09e667U;
	c->state[1] = 0xbb67ae85U;
	c->state[2] = 0x3c6ef372U;
	c->state[3] = 0xa54ff53aU;
	c->state[4] = 0x510e527fU;
	c->state[5] = 0x9b05688cU;
	c->state[6] = 0x1f83d9abU;
	c->state[7] = 0x5be0cd19U;
	c->total_bits = 0;
	c->buf_len = 0;
}

static void sha256_update(struct zte_sha256_ctx *c, const uint8_t *data, size_t len)
{
	size_t off = 0;

	if (!data || len == 0)
		return;

	c->total_bits += (uint64_t)len * 8ULL;

	if (c->buf_len > 0) {
		size_t need = 64U - c->buf_len;
		size_t take = len < need ? len : need;

		memcpy(c->buf + c->buf_len, data, take);
		c->buf_len += take;
		off += take;
		if (c->buf_len == 64U) {
			sha256_compress(c, c->buf);
			c->buf_len = 0;
		}
	}

	while (off + 64U <= len) {
		sha256_compress(c, data + off);
		off += 64U;
	}

	if (off < len) {
		c->buf_len = len - off;
		memcpy(c->buf, data + off, c->buf_len);
	}
}

static void sha256_final(struct zte_sha256_ctx *c, uint8_t digest[32])
{
	uint64_t bits = c->total_bits;
	unsigned int i;

	c->buf[c->buf_len++] = 0x80U;
	if (c->buf_len > 56U) {
		memset(c->buf + c->buf_len, 0, 64U - c->buf_len);
		sha256_compress(c, c->buf);
		c->buf_len = 0;
	}
	memset(c->buf + c->buf_len, 0, 56U - c->buf_len);
	for (i = 0; i < 8U; i++)
		c->buf[56U + i] = (uint8_t)(bits >> (56U - i * 8U));
	sha256_compress(c, c->buf);

	for (i = 0; i < 8U; i++) {
		digest[i * 4U] = (uint8_t)(c->state[i] >> 24);
		digest[i * 4U + 1U] = (uint8_t)(c->state[i] >> 16);
		digest[i * 4U + 2U] = (uint8_t)(c->state[i] >> 8);
		digest[i * 4U + 3U] = (uint8_t)(c->state[i]);
	}
	zte_secure_zero(c, sizeof(*c));
}

void zte_sha256(const uint8_t *msg, size_t len, uint8_t digest[32])
{
	struct zte_sha256_ctx ctx;

	sha256_init(&ctx);
	sha256_update(&ctx, msg, len);
	sha256_final(&ctx, digest);
}

void zte_hmac_sha256(const uint8_t *key, size_t key_len,
		     const uint8_t *msg, size_t len, uint8_t mac[32])
{
	struct zte_sha256_ctx ctx;
	uint8_t kblk[64] = { 0 };
	uint8_t pad[64];
	uint8_t inner[32];
	size_t i;

	if (key && key_len > 64U)
		zte_sha256(key, key_len, kblk);
	else if (key && key_len > 0U)
		memcpy(kblk, key, key_len);

	for (i = 0; i < 64U; i++)
		pad[i] = kblk[i] ^ 0x36U;
	sha256_init(&ctx);
	sha256_update(&ctx, pad, 64U);
	sha256_update(&ctx, msg, len);
	sha256_final(&ctx, inner);

	for (i = 0; i < 64U; i++)
		pad[i] = kblk[i] ^ 0x5cU;
	sha256_init(&ctx);
	sha256_update(&ctx, pad, 64U);
	sha256_update(&ctx, inner, 32U);
	sha256_final(&ctx, mac);

	zte_secure_zero(kblk, sizeof(kblk));
	zte_secure_zero(pad, sizeof(pad));
	zte_secure_zero(inner, sizeof(inner));
}

/* --- Mode & Enum String Mapping --- */
uint8_t zte_mode_from_str(const char *s)
{
	if (!s || !*s)
		return ZTE_PON_MODE_XGPON;
	if (!strcasecmp(s, "xgpon") || !strcasecmp(s, "10gpon") || !strcmp(s, "7"))
		return ZTE_PON_MODE_XGPON;
	if (!strcasecmp(s, "xgspon") || !strcmp(s, "8"))
		return ZTE_PON_MODE_XGSPON;
	if (!strcasecmp(s, "gpon") || !strcmp(s, "6"))
		return ZTE_PON_MODE_GPON;
	if (!strcasecmp(s, "10gepon") || !strcasecmp(s, "10gepon_asym") ||
	    !strcasecmp(s, "10gepon-asym") || !strcasecmp(s, "xepon") ||
	    !strcasecmp(s, "epon-10g") || !strcmp(s, "1"))
		return ZTE_PON_MODE_10GEPON_ASYM;
	if (!strcasecmp(s, "10gepon_sym") || !strcasecmp(s, "10gepon-sym") ||
	    !strcmp(s, "4"))
		return ZTE_PON_MODE_10GEPON_SYM;
	if (!strcasecmp(s, "epon") || !strcasecmp(s, "epon-1g") ||
	    !strcasecmp(s, "1gepon") || !strcmp(s, "0"))
		return ZTE_PON_MODE_EPON;
	return ZTE_PON_MODE_XGPON;
}

const char *zte_mode_to_str(uint8_t mode)
{
	switch (mode) {
	case ZTE_PON_MODE_EPON:
		return "epon";
	case ZTE_PON_MODE_10GEPON_ASYM:
		return "10gepon";
	case ZTE_PON_MODE_10GEPON_SYM:
		return "10gepon_sym";
	case ZTE_PON_MODE_GPON:
		return "gpon";
	case ZTE_PON_MODE_XGSPON:
		return "xgspon";
	case ZTE_PON_MODE_XGPON:
	default:
		return "xgpon";
	}
}

bool zte_mode_is_epon(uint8_t mode)
{
	return mode == ZTE_PON_MODE_EPON ||
	       mode == ZTE_PON_MODE_10GEPON_ASYM ||
	       mode == ZTE_PON_MODE_10GEPON_SYM;
}

uint8_t zte_tx_mode_from_str(const char *s)
{
	if (!s || !*s)
		return 5;
	if (!strcasecmp(s, "dual_auto") || !strcasecmp(s, "auto") || !strcmp(s, "5"))
		return 5;
	if (!strcasecmp(s, "idm48") || !strcasecmp(s, "idm") || !strcmp(s, "0"))
		return 0;
	if (!strcasecmp(s, "idm44") || !strcasecmp(s, "idm64") || !strcmp(s, "1"))
		return 1;
	if (!strcasecmp(s, "lp") || !strcmp(s, "2"))
		return 2;
	if (!strcasecmp(s, "lp_oem") || !strcmp(s, "3"))
		return 3;
	if (!strcasecmp(s, "lp_raw") || !strcmp(s, "4"))
		return 4;
	return 5;
}

const char *zte_tx_mode_to_str(uint8_t mode)
{
	switch (mode) {
	case 0:
		return "idm48";
	case 1:
		return "idm44";
	case 2:
		return "lp";
	case 3:
		return "lp_oem";
	case 4:
		return "lp_raw";
	case 5:
	default:
		return "dual_auto";
	}
}

uint8_t zte_ik_mode_from_str(const char *s)
{
	if (!s || !*s)
		return ZTE_PON_IK_AFTER_NEXT_TX;
	if (!strcasecmp(s, "immediate") || !strcmp(s, "0"))
		return ZTE_PON_IK_IMMEDIATE;
	if (!strcasecmp(s, "after_next_tx") || !strcasecmp(s, "after_resp") ||
	    !strcmp(s, "1"))
		return ZTE_PON_IK_AFTER_NEXT_TX;
	if (!strcasecmp(s, "after_two_tx") || !strcasecmp(s, "after_avc") ||
	    !strcmp(s, "2"))
		return ZTE_PON_IK_AFTER_TWO_TX;
	return ZTE_PON_IK_AFTER_NEXT_TX;
}

const char *zte_ik_mode_to_str(uint8_t mode)
{
	switch (mode) {
	case ZTE_PON_IK_IMMEDIATE:
		return "immediate";
	case ZTE_PON_IK_AFTER_TWO_TX:
		return "after_two_tx";
	case ZTE_PON_IK_AFTER_NEXT_TX:
	default:
		return "after_next_tx";
	}
}

const char *zte_onu_state_str(uint8_t state, uint8_t mode)
{
	if (zte_mode_is_epon(mode))
		return state >= 5 ? "EPON_LINK_UP" : "EPON_WAIT_LINK";
	switch (state) {
	case 1:
		return "O1 (Initial)";
	case 2:
		return "O2 (Standby)";
	case 3:
		return "O3 (Serial_Number)";
	case 4:
		return "O4 (Ranging)";
	case 5:
		return "O5 (Operation)";
	case 6:
		return "O6 (POPUP)";
	case 7:
		return "O7 (Emergency_Stop)";
	default:
		return "O0 (Stopped)";
	}
}

const char *zte_auth_meaning_str(int status)
{
	switch (status) {
	case 0:
		return "init";
	case 1:
		return "authenticated";
	case 2:
		return "loid_not_found";
	case 3:
		return "password_mismatch";
	case 4:
		return "loid_conflict";
	default:
		return "unreported";
	}
}

const char *zte_omci_me_name(uint16_t class_id)
{
	switch (class_id) {
	case 2: return "ONU_Data";
	case 5: return "Cardholder";
	case 6: return "CircuitPack";
	case 7: return "SoftwareImage";
	case 11: return "PPTP_EthUNI";
	case 24: return "EthPMHD_1";
	case 45: return "MACBridgeServiceProfile";
	case 47: return "MACBridgePortConfigData";
	case 49: return "MACBridgePortFilterTable";
	case 79: return "MACBridgePortFilterPreassign";
	case 84: return "VLANTaggingFilterData";
	case 130: return "IEEE8021pMapper";
	case 131: return "OLT-G";
	case 134: return "IPHostConfigData";
	case 171: return "ExtVLANTaggingOpConfigData";
	case 256: return "ONU-G";
	case 257: return "ONU2-G";
	case 262: return "T-CONT";
	case 263: return "ANI-G";
	case 266: return "GEM_IWTP";
	case 268: return "GEM_PortNetworkCTP";
	case 277: return "PriorityQueue";
	case 278: return "TrafficScheduler";
	case 280: return "TrafficDescriptor";
	case 281: return "MulticastGEM_IWTP";
	case 309: return "MulticastOperationsProfile";
	case 310: return "MulticastSubscriberConfigInfo";
	case 329: return "VirtualEthernetInterfacePoint";
	case 332: return "EnhancedSecurityControl";
	case 65529: return "CTC_ExtONUAuth";
	case 65530: return "CTC_LOIDAuth";
	default: return "ME";
	}
}

const char *zte_omci_action_name(uint8_t action)
{
	switch (action & 0x1fU) {
	case 4: return "Create";
	case 6: return "Delete";
	case 8: return "Set";
	case 9: return "Get";
	case 11: return "GetAllAlarms";
	case 12: return "GetAllAlarmsNext";
	case 13: return "MibUpload";
	case 14: return "MibUploadNext";
	case 15: return "MibReset";
	case 16: return "Alarm";
	case 17: return "AVC";
	case 18: return "Test";
	case 19: return "StartSwDl";
	case 20: return "DlSection";
	case 21: return "EndSwDl";
	case 22: return "ActivateSw";
	case 23: return "CommitSw";
	case 24: return "SyncTime";
	case 25: return "Reboot";
	case 26: return "GetNext";
	case 27: return "TestResult";
	case 28: return "GetCurrentData";
	case 29: return "SetTable";
	default: return "Act";
	}
}

/* --- Factory Identity & mtd4 TAGH0201 Binary Parser --- */
int zte_find_mtd_dev(const char *part_name, char *dev_out, size_t dev_sz,
		     char *idx_out, size_t idx_sz)
{
	FILE *fp;
	char line[256];

	if (dev_out && dev_sz)
		dev_out[0] = '\0';
	if (idx_out && idx_sz)
		idx_out[0] = '\0';

	fp = fopen("/proc/mtd", "r");
	if (!fp)
		return -ENOENT;

	while (fgets(line, sizeof(line), fp)) {
		char *colon = strchr(line, ':');
		char *q1, *q2;

		if (!colon || strncmp(line, "mtd", 3) != 0)
			continue;
		q1 = strchr(colon, '"');
		if (!q1)
			continue;
		q2 = strchr(q1 + 1, '"');
		if (!q2)
			continue;
		*q2 = '\0';
		if (strcmp(q1 + 1, part_name) == 0) {
			*colon = '\0';
			if (idx_out && idx_sz)
				snprintf(idx_out, idx_sz, "%s", line);
			if (dev_out && dev_sz)
				snprintf(dev_out, dev_sz, "/dev/%s", line);
			fclose(fp);
			return 0;
		}
	}
	fclose(fp);
	return -ENOENT;
}

static uint32_t jffs2_hdr_crc32(const uint8_t *buf, size_t len)
{
	uint32_t crc = 0;
	size_t i;

	for (i = 0; i < len; i++) {
		int bit;

		crc ^= (uint32_t)buf[i];
		for (bit = 0; bit < 8; bit++) {
			if (crc & 1U)
				crc = (crc >> 1) ^ 0xedb88320U;
			else
				crc >>= 1;
		}
	}
	return crc;
}

static bool jffs2_hdr_is_valid(const uint8_t hdr[12], uint32_t max_totlen)
{
	uint16_t magic = (uint16_t)hdr[0] | ((uint16_t)hdr[1] << 8);
	uint16_t nodetype = (uint16_t)hdr[2] | ((uint16_t)hdr[3] << 8);
	uint32_t totlen = (uint32_t)hdr[4] |
			  ((uint32_t)hdr[5] << 8) |
			  ((uint32_t)hdr[6] << 16) |
			  ((uint32_t)hdr[7] << 24);
	uint32_t hdr_crc = (uint32_t)hdr[8] |
			   ((uint32_t)hdr[9] << 8) |
			   ((uint32_t)hdr[10] << 16) |
			   ((uint32_t)hdr[11] << 24);

	if (magic != 0x1985U)
		return false;
	if ((nodetype & 0x0fffU) == 0U || nodetype == 0xffffU)
		return false;
	if (totlen < 12U || totlen > max_totlen)
		return false;
	return jffs2_hdr_crc32(hdr, 8U) == hdr_crc;
}

static bool pread_exact(int fd, uint8_t *buf, size_t len, uint64_t ofs)
{
	size_t done = 0;

	while (done < len) {
		ssize_t r = pread(fd, buf + done, len - done,
				  (off_t)(ofs + done));
		if (r < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}
		if (r == 0)
			return false;
		done += (size_t)r;
	}
	return true;
}

static bool buf_is_all_ff(const uint8_t *buf, size_t len)
{
	size_t i;

	for (i = 0; i < len; i++) {
		if (buf[i] != 0xffU)
			return false;
	}
	return true;
}

bool zte_mtd_has_jffs2(const char *mtd_dev)
{
	int fd;
	uint64_t part_size = 0;
	uint32_t erasesize = 128U * 1024U;
	uint32_t writesize = 2048U;
#ifdef __linux__
	bool is_mtd = false;
#endif
	uint64_t eb;

	if (!mtd_dev || !*mtd_dev)
		return false;

	fd = open(mtd_dev, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;

#ifdef __linux__
	{
		struct mtd_info_user mi;

		memset(&mi, 0, sizeof(mi));
		if (ioctl(fd, MEMGETINFO, &mi) == 0 &&
		    mi.size > 0U && mi.erasesize >= 4096U) {
			is_mtd = true;
			part_size = (uint64_t)mi.size;
			erasesize = (uint32_t)mi.erasesize;
			if (mi.writesize >= 16U && mi.writesize <= erasesize)
				writesize = (uint32_t)mi.writesize;
		}
	}
#endif
	if (part_size == 0U) {
		struct stat st;

		if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0)
			part_size = (uint64_t)st.st_size;
	}

	if (part_size < 12U || erasesize < 4096U ||
	    erasesize > 4U * 1024U * 1024U) {
		close(fd);
		return false;
	}
	if (part_size > 32ULL * 1024ULL * 1024ULL)
		part_size = 32ULL * 1024ULL * 1024ULL;

	for (eb = 0; eb + 12ULL <= part_size; eb += erasesize) {
		uint8_t hdr[12];

#ifdef __linux__
		if (is_mtd) {
			loff_t bad_ofs = (loff_t)eb;

			if (ioctl(fd, MEMGETBADBLOCK, &bad_ofs) > 0)
				continue;
		}
#endif
		if (!pread_exact(fd, hdr, sizeof(hdr), eb))
			continue;
		if (jffs2_hdr_is_valid(hdr, erasesize)) {
			close(fd);
			return true;
		}
		/*
		 * For program-once NAND (inline cleanmarker in page 0) or a
		 * corrupted page 0, also probe page 1 of a non-erased block.
		 */
		if (!buf_is_all_ff(hdr, sizeof(hdr)) &&
		    writesize >= 12U &&
		    writesize + 12U <= erasesize &&
		    eb + writesize + 12ULL <= part_size &&
		    pread_exact(fd, hdr, sizeof(hdr), eb + writesize) &&
		    jffs2_hdr_is_valid(hdr, erasesize)) {
			close(fd);
			return true;
		}
	}

	close(fd);
	return false;
}

static bool tagh_valid_hdr(const uint8_t *b, size_t pos, size_t n)
{
	uint16_t t, l, m;

	if (pos + 6 > n)
		return false;
	t = (uint16_t)(b[pos] | ((uint16_t)b[pos + 1] << 8));
	l = (uint16_t)(b[pos + 2] | ((uint16_t)b[pos + 3] << 8));
	m = (uint16_t)(b[pos + 4] | ((uint16_t)b[pos + 5] << 8));
	return t > 0 && t < 65535U && l > 0 && l <= 256U &&
	       l == m && (pos + 6 + l <= n);
}

static void tagh_copy_ascii(const uint8_t *src, size_t len, char *dst,
			    size_t dst_sz, bool allow_space)
{
	size_t i, o = 0;

	if (!dst || dst_sz == 0)
		return;
	for (i = 0; i < len && o + 1 < dst_sz; i++) {
		uint8_t c = src[i];

		if (c == 0)
			break;
		if ((allow_space && c >= 32 && c <= 126) ||
		    (!allow_space && c >= 33 && c <= 126))
			dst[o++] = (char)c;
	}
	while (o > 0 && dst[o - 1] == ' ')
		o--;
	dst[o] = '\0';
}

static bool is_valid_gpon_sn12(const char *s)
{
	size_t i;

	if (!s || strlen(s) != 12U)
		return false;
	for (i = 0; i < 4U; i++) {
		if (!isalnum((unsigned char)s[i]))
			return false;
	}
	for (i = 4U; i < 12U; i++) {
		if (!isxdigit((unsigned char)s[i]))
			return false;
	}
	if (strncasecmp(s, "RCOM", 4U) == 0)
		return false;
	if (strncasecmp(s + 4U, "00000000", 8U) == 0 ||
	    strncasecmp(s + 4U, "FFFFFFFF", 8U) == 0)
		return false;
	return true;
}

static bool is_valid_vendor_vssn(const char *vendor_id, const char *vssn)
{
	char combined[16];

	if (!vendor_id || !vssn ||
	    strlen(vendor_id) != 4U || strlen(vssn) != 8U)
		return false;
	snprintf(combined, sizeof(combined), "%.4s%.8s", vendor_id, vssn);
	return is_valid_gpon_sn12(combined);
}

int zte_parse_paramtag_buf(const uint8_t *buf, size_t len,
			   struct zte_factory_info *out)
{
	static const uint8_t magic[8] = { 'T', 'A', 'G', 'H', '0', '2', '0', '1' };
	ssize_t pos = -1;
	char raw_2178[80] = { 0 };
	char raw_2180[36] = { 0 };
	char raw_2181[36] = { 0 };
	char raw_2182[36] = { 0 };
	char raw_2183[64] = { 0 };
	char alt_mac[18] = { 0 };
	size_t i, cur;

	if (!buf || !out || len < 26)
		return -EINVAL;

	for (i = 0; i + 20 <= len; i++) {
		if (memcmp(buf + i, magic, 8) == 0)
			pos = (ssize_t)(i + 20);
	}
	if (pos < 0)
		return -ENOENT;

	cur = (size_t)pos;
	while (cur + 6 <= len) {
		uint16_t tag, vlen;
		const uint8_t *val;

		if (!tagh_valid_hdr(buf, cur, len)) {
			if (tagh_valid_hdr(buf, cur + 1, len))
				cur += 1;
			else if (tagh_valid_hdr(buf, cur + 2, len))
				cur += 2;
			else if (tagh_valid_hdr(buf, cur + 3, len))
				cur += 3;
			else
				break;
		}
		tag = (uint16_t)(buf[cur] | ((uint16_t)buf[cur + 1] << 8));
		vlen = (uint16_t)(buf[cur + 2] | ((uint16_t)buf[cur + 3] << 8));
		val = buf + cur + 6;

		switch (tag) {
		case 256:
			if (vlen >= 6 &&
			    (val[0] & 0x01U) == 0 &&
			    (val[0] | val[1] | val[2] | val[3] | val[4] | val[5]) != 0)
				snprintf(out->mac, sizeof(out->mac),
					 "%02x:%02x:%02x:%02x:%02x:%02x",
					 val[0], val[1], val[2],
					 val[3], val[4], val[5]);
			break;
		case 32769:
			if (vlen >= 6 &&
			    (val[0] & 0x01U) == 0 &&
			    (val[0] | val[1] | val[2] | val[3] | val[4] | val[5]) != 0)
				snprintf(alt_mac, sizeof(alt_mac),
					 "%02x:%02x:%02x:%02x:%02x:%02x",
					 val[0], val[1], val[2],
					 val[3], val[4], val[5]);
			break;
		case 512:
			tagh_copy_ascii(val, vlen, out->sn, sizeof(out->sn), false);
			break;
		case 515:
		case 32775:
			tagh_copy_ascii(val, vlen, out->hw_ver,
					sizeof(out->hw_ver), true);
			break;
		case 516:
		case 32774:
			tagh_copy_ascii(val, vlen, out->model,
					sizeof(out->model), true);
			break;
		case 2183:
			tagh_copy_ascii(val, vlen, raw_2183,
					sizeof(raw_2183), true);
			break;
		case 2176:
			tagh_copy_ascii(val, vlen, out->vendor_id,
					sizeof(out->vendor_id), false);
			break;
		case 2177:
			tagh_copy_ascii(val, vlen, out->vssn,
					sizeof(out->vssn), false);
			/* Some factory tags omit the trailing zero nibble. */
			if (vlen == 7 && strlen(out->vssn) == 7 &&
			    strspn(out->vssn, "0123456789abcdefABCDEF") == 7 &&
			    !access("/proc/device-tree/soc/bdinfo@0/"
				    "zte,vssn-pad-trailing-zero", F_OK)) {
				out->vssn[7] = '0';
				out->vssn[8] = '\0';
			}
			break;
		case 2178:
			/* GPONPWD (GPON PLOAM password; fallback when 2179 REG_ID is empty). */
			tagh_copy_ascii(val, vlen, raw_2178,
					sizeof(raw_2178), false);
			break;
		case 2179:
			tagh_copy_ascii(val, vlen, out->regid,
					sizeof(out->regid), false);
			break;
		case 2180:
			tagh_copy_ascii(val, vlen, raw_2180,
					sizeof(raw_2180), false);
			break;
		case 2181:
			tagh_copy_ascii(val, vlen, raw_2181,
					sizeof(raw_2181), false);
			break;
		case 2182:
			tagh_copy_ascii(val, vlen, raw_2182,
					sizeof(raw_2182), false);
			break;
		default:
			break;
		}
		cur += 6 + vlen;
	}

	if (!out->mac[0] && alt_mac[0])
		snprintf(out->mac, sizeof(out->mac), "%s", alt_mac);

	/*
	 * Reconcile OEM TAGH0201 TLV schema (verified from ZTE g7615-ct /
	 * f7005mv3 setmac and Skyworth sismac @ 0x4224):
	 *  - Common (ZTE "ZTEG" & Skyworth "SKYW"):
	 *      2176=VENDORID, 2177=GPONSN (8-hex VSSN), 2178=GPONPWD,
	 *      2179=REG_ID, 2180=PONLOID, 2181=PONPASSWD,
	 *      2182=EPONSN (fallback 8-hex VSSN / 12-char SN).
	 *  - Tag 2183 is vendor-specific: MODELID on Skyworth ("SKYW"),
	 *    but FirstUseDate (CMCC) or PSK (CT) on ZTE — never model.
	 */
	snprintf(out->loid, sizeof(out->loid), "%.*s",
		 (int)(sizeof(out->loid) - 1), raw_2180);
	snprintf(out->loid_passwd, sizeof(out->loid_passwd), "%.*s",
		 (int)(sizeof(out->loid_passwd) - 1), raw_2181);
	if (!out->regid[0] && raw_2178[0])
		snprintf(out->regid, sizeof(out->regid), "%.*s",
			 (int)(sizeof(out->regid) - 1), raw_2178);
	if (!out->vssn[0] && strlen(raw_2182) == 8U)
		snprintf(out->vssn, sizeof(out->vssn), "%.*s",
			 (int)(sizeof(out->vssn) - 1), raw_2182);
	else if (!out->sn[0] && is_valid_gpon_sn12(raw_2182))
		snprintf(out->sn, sizeof(out->sn), "%.*s",
			 (int)(sizeof(out->sn) - 1), raw_2182);
	if ((strncasecmp(out->vendor_id, "SKYW", 4U) == 0 ||
	     strncasecmp(out->sn, "SKYW", 4U) == 0) &&
	    !out->model[0] && raw_2183[0])
		snprintf(out->model, sizeof(out->model), "%.*s",
			 (int)(sizeof(out->model) - 1), raw_2183);

	zte_secure_zero(raw_2178, sizeof(raw_2178));
	zte_secure_zero(raw_2180, sizeof(raw_2180));
	zte_secure_zero(raw_2181, sizeof(raw_2181));
	zte_secure_zero(raw_2182, sizeof(raw_2182));
	zte_secure_zero(raw_2183, sizeof(raw_2183));

	/*
	 * On boards like G7615 CU (V1.1), tag 512 holds a 19-char factory/board
	 * barcode (e.g. 01FFFFFFFF011FFF23Z) while tag 2176 (vendor_id) +
	 * tag 2177 (vssn) hold the real 12-char GPON SN (e.g. ZTEG + 8 hex).
	 * Prefer valid vendor_id+vssn whenever tag 512 is missing or not a
	 * valid 12-char GPON SN.
	 */
	if ((!out->sn[0] || !is_valid_gpon_sn12(out->sn)) &&
	    is_valid_vendor_vssn(out->vendor_id, out->vssn))
		snprintf(out->sn, sizeof(out->sn), "%.4s%.8s",
			 out->vendor_id, out->vssn);
	else if (!out->sn[0] && out->vendor_id[0] && out->vssn[0])
		snprintf(out->sn, sizeof(out->sn), "%.4s%.15s",
			 out->vendor_id, out->vssn);
	if (!out->sn[0] && !out->mac[0])
		return -ENODATA;

	/*
	 * On boards like F7005MV3, tag 512 holds the real 12-char PON SN
	 * (e.g. ZTEGD73D3507) while tag 2176/2177 hold unprogrammed OEM
	 * placeholders (RCOM / 5FD11090). Align vendor_id/vssn with SN.
	 */
	if (is_valid_gpon_sn12(out->sn) &&
	    (!out->vendor_id[0] || strncasecmp(out->sn, out->vendor_id, 4U) != 0)) {
		snprintf(out->vendor_id, sizeof(out->vendor_id), "%.4s", out->sn);
		snprintf(out->vssn, sizeof(out->vssn), "%.8s", out->sn + 4);
	}

	out->valid = true;
	return 0;
}

static void read_sysinfo_model(char *out, size_t out_sz)
{
	FILE *fp = fopen("/tmp/sysinfo/model", "r");
	size_t n;

	if (!fp || !out || out_sz == 0) {
		if (fp)
			fclose(fp);
		return;
	}
	if (fgets(out, (int)out_sz, fp)) {
		n = strlen(out);
		while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' ||
				 out[n - 1] == ' '))
			out[--n] = '\0';
	}
	fclose(fp);
}

static void read_fallback_hw_ver(struct zte_factory_info *out)
{
	FILE *fp;
	char dt_buf[64];
	size_t n, first_len, mlen;

	if (!out || out->hw_ver[0])
		return;

	fp = fopen("/sys/firmware/devicetree/base/soc/bdinfo@0/board_info_name", "rb");
	if (fp) {
		n = fread(dt_buf, 1U, sizeof(dt_buf) - 1U, fp);
		fclose(fp);
		if (n > 0U) {
			dt_buf[n] = '\0';
			first_len = strlen(dt_buf);
			if (first_len + 1U < n && dt_buf[first_len + 1U] != '\0') {
				snprintf(out->hw_ver, sizeof(out->hw_ver), "%s",
					 dt_buf + first_len + 1U);
				if (out->hw_ver[0])
					return;
			}
		}
	}

	mlen = strlen(out->model);
	if (mlen >= 2U) {
		size_t p = mlen;

		while (p > 0U && isdigit((unsigned char)out->model[p - 1U]))
			p--;
		if (p > 0U && p < mlen &&
		    (out->model[p - 1U] == 'V' || out->model[p - 1U] == 'v')) {
			snprintf(out->hw_ver, sizeof(out->hw_ver), "V%s.0",
				 out->model + p);
		}
	}
}

static bool load_factory_cache(const char *path, struct zte_factory_info *out)
{
	FILE *fp = fopen(path, "r");
	char line[256];
	bool saw_sn = false;

	if (!fp)
		return false;
	while (fgets(line, sizeof(line), fp)) {
		char *eq = strchr(line, '=');
		size_t vlen;

		if (!eq)
			continue;
		*eq++ = '\0';
		vlen = strlen(eq);
		while (vlen > 0 && (eq[vlen - 1] == '\n' || eq[vlen - 1] == '\r'))
			eq[--vlen] = '\0';

		if (!strcmp(line, "factory_param_part"))
			snprintf(out->param_part, sizeof(out->param_part), "%s", eq);
		else if (!strcmp(line, "factory_model"))
			snprintf(out->model, sizeof(out->model), "%s", eq);
		else if (!strcmp(line, "factory_hw_ver"))
			snprintf(out->hw_ver, sizeof(out->hw_ver), "%s", eq);
		else if (!strcmp(line, "factory_sn")) {
			snprintf(out->sn, sizeof(out->sn), "%s", eq);
			saw_sn = out->sn[0] != '\0';
		} else if (!strcmp(line, "factory_vendor_id"))
			snprintf(out->vendor_id, sizeof(out->vendor_id), "%s", eq);
		else if (!strcmp(line, "factory_vssn"))
			snprintf(out->vssn, sizeof(out->vssn), "%s", eq);
		else if (!strcmp(line, "factory_regid"))
			snprintf(out->regid, sizeof(out->regid), "%s", eq);
		else if (!strcmp(line, "factory_loid"))
			snprintf(out->loid, sizeof(out->loid), "%s", eq);
		else if (!strcmp(line, "factory_loid_password"))
			snprintf(out->loid_passwd, sizeof(out->loid_passwd), "%s", eq);
		else if (!strcmp(line, "factory_mac"))
			snprintf(out->mac, sizeof(out->mac), "%s", eq);
	}
	fclose(fp);
	if (saw_sn || out->mac[0] != '\0')
		out->valid = true;
	return out->valid;
}

static void save_factory_cache(const char *path, const struct zte_factory_info *in)
{
	char tmp_path[128];
	int fd;
	FILE *fp;

	if (!path || !in || !in->valid)
		return;
	snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%d", path, (int)getpid());
	fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		return;
	fp = fdopen(fd, "w");
	if (!fp) {
		close(fd);
		unlink(tmp_path);
		return;
	}
	fprintf(fp, "factory_param_part=%s\n", in->param_part);
	fprintf(fp, "factory_model=%s\n", in->model);
	fprintf(fp, "factory_hw_ver=%s\n", in->hw_ver);
	fprintf(fp, "factory_sn=%s\n", in->sn);
	fprintf(fp, "factory_vendor_id=%s\n", in->vendor_id);
	fprintf(fp, "factory_vssn=%s\n", in->vssn);
	fprintf(fp, "factory_regid=%s\n", in->regid);
	fprintf(fp, "factory_loid=%s\n", in->loid);
	fprintf(fp, "factory_loid_password=%s\n", in->loid_passwd);
	fprintf(fp, "factory_mac=%s\n", in->mac);
	fclose(fp);
	rename(tmp_path, path);
}

static int parse_paramtag_file(const char *path, struct zte_factory_info *out)
{
	const size_t max_read = 4U * 1024U * 1024U;
	size_t cap = 64U * 1024U, total = 0U;
	uint8_t *buf;
	int fd, ret;

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	buf = malloc(cap);
	if (!buf) {
		close(fd);
		return -ENOMEM;
	}
	for (;;) {
		if (total == cap) {
			uint8_t *nb;

			if (cap >= max_read)
				break;
			cap *= 2U;
			if (cap > max_read)
				cap = max_read;
			nb = realloc(buf, cap);
			if (!nb) {
				zte_secure_zero(buf, total);
				free(buf);
				close(fd);
				return -ENOMEM;
			}
			buf = nb;
		}
		ssize_t n = read(fd, buf + total, cap - total);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			zte_secure_zero(buf, total);
			free(buf);
			close(fd);
			return -EIO;
		}
		if (n == 0)
			break;
		total += (size_t)n;
	}
	close(fd);
	if (total == 0U) {
		free(buf);
		return -EIO;
	}
	ret = zte_parse_paramtag_buf(buf, total, out);
	zte_secure_zero(buf, total);
	free(buf);
	return ret;
}

int zte_load_factory_info(struct zte_factory_info *out, bool force_refresh)
{
	const char *override_mtd = getenv("ZTE_PON_MTD4_PATH");
	const char *cache_path = getenv("ZTE_PON_FACTORY_CACHE_PATH");
	char dev_path[64] = { 0 };
	char idx_name[32] = { 0 };
	int ret = -ENOENT;

	if (!out)
		return -EINVAL;
	memset(out, 0, sizeof(*out));
	if (!cache_path || !*cache_path)
		cache_path = ZTE_PON_FACTORY_CACHE;

	if (!force_refresh && !override_mtd && load_factory_cache(cache_path, out)) {
		if (!out->model[0])
			read_sysinfo_model(out->model, sizeof(out->model));
		read_fallback_hw_ver(out);
		return 0;
	}

	if (override_mtd && *override_mtd) {
		snprintf(out->param_part, sizeof(out->param_part), "mtd4");
		ret = parse_paramtag_file(override_mtd, out);
		if (!out->model[0])
			read_sysinfo_model(out->model, sizeof(out->model));
		read_fallback_hw_ver(out);
		return ret;
	}

	{
		static const char * const part_names[] = {
			"parameter tags", "parameter_tags", "tagparam", "wlan",
			"wlan_ext"
		};
		char first_idx[32] = "";
		bool any_part = false;
		size_t pi;

		if (access("/tagparam/paramtag", R_OK) == 0) {
			ret = parse_paramtag_file("/tagparam/paramtag", out);
			if (ret == 0)
				snprintf(out->param_part, sizeof(out->param_part), "tagparam");
		}

		for (pi = 0; ret != 0 && pi < sizeof(part_names) / sizeof(part_names[0]); pi++) {
			if (zte_find_mtd_dev(part_names[pi], dev_path,
					     sizeof(dev_path), idx_name,
					     sizeof(idx_name)) != 0)
				continue;

			if (!any_part) {
				any_part = true;
				snprintf(first_idx, sizeof(first_idx), "%s", idx_name);
			}

#ifdef __linux__
			/*
			 * PON ONUs store (/tagparam)/paramtag inside a read-only JFFS2 partition.
			 * Pre-probe for a valid JFFS2 node header before mount() so non-JFFS2
			 * contents (e.g. a mismatched/overwritten partition) never trigger
			 * kernel jffs2_scan_eraseblock() errors.
			 */
			if (ret != 0 && strncmp(idx_name, "mtd", 3) == 0 &&
			    isdigit((unsigned char)idx_name[3]) &&
			    zte_mtd_has_jffs2(dev_path)) {
				int idx_num = atoi(idx_name + 3);
				char blk_dev[64], mtd_src[64], mnt_dir[64], fpath[128];
				struct stat sb;
				bool mounted = false;

				snprintf(blk_dev, sizeof(blk_dev), "/dev/mtdblock%d", idx_num);
				if (stat(blk_dev, &sb) != 0)
					(void)mknod(blk_dev, S_IFBLK | 0600, makedev(31, idx_num));

				snprintf(mtd_src, sizeof(mtd_src), "mtd:%s", part_names[pi]);
				snprintf(mnt_dir, sizeof(mnt_dir), "/tmp/zte-paramtag-%d", (int)getpid());
				if (mkdir(mnt_dir, 0700) == 0) {
					if (mount(mtd_src, mnt_dir, "jffs2", MS_RDONLY, NULL) == 0 ||
					    (errno != EIO &&
					     mount(blk_dev, mnt_dir, "jffs2", MS_RDONLY, NULL) == 0) ||
					    (errno != EIO &&
					     mount(idx_name, mnt_dir, "jffs2", MS_RDONLY, NULL) == 0)) {
						mounted = true;
					}
					if (mounted) {
						snprintf(fpath, sizeof(fpath), "%s/tagparam/paramtag", mnt_dir);
						ret = parse_paramtag_file(fpath, out);
						if (ret != 0) {
							snprintf(fpath, sizeof(fpath), "%s/paramtag", mnt_dir);
							ret = parse_paramtag_file(fpath, out);
						}
						(void)umount(mnt_dir);
					}
					(void)rmdir(mnt_dir);
				}
			}
#endif
			if (ret != 0)
				ret = parse_paramtag_file(dev_path, out);
			if (ret == 0) {
				snprintf(out->param_part, sizeof(out->param_part), "%s", idx_name);
				break;
			}
		}

		if (ret != 0 && !any_part) {
			snprintf(out->param_part, sizeof(out->param_part), "missing");
			read_sysinfo_model(out->model, sizeof(out->model));
			read_fallback_hw_ver(out);
			return -ENOENT;
		}
		if (ret != 0)
			snprintf(out->param_part, sizeof(out->param_part), "%s", first_idx);
	}

	if (!out->model[0])
		read_sysinfo_model(out->model, sizeof(out->model));
	read_fallback_hw_ver(out);
	if (ret == 0)
		save_factory_cache(cache_path, out);
	return ret;
}

/* --- Lightweight Native UCI File Parser --- */
static char *skip_ws(char *s)
{
	while (*s && isspace((unsigned char)*s))
		s++;
	return s;
}

static char *parse_uci_token(char **cursor, char *tok, size_t tok_sz)
{
	char *p = skip_ws(*cursor);
	size_t o = 0;
	char quote = 0;

	if (!*p || *p == '#') {
		tok[0] = '\0';
		*cursor = p;
		return tok;
	}
	if (*p == '\'' || *p == '"')
		quote = *p++;

	while (*p) {
		if (quote) {
			if (*p == quote) {
				p++;
				break;
			}
			if (*p == '\\' && p[1])
				p++;
		} else if (isspace((unsigned char)*p) || *p == '#') {
			break;
		}
		if (o + 1 < tok_sz)
			tok[o++] = *p;
		p++;
	}
	tok[o] = '\0';
	*cursor = p;
	return tok;
}

bool zte_parse_sn_8b(const char *s, uint8_t sn8[8])
{
	char clean[32];
	size_t i = 0, o = 0;

	if (!s || !sn8)
		return false;
	while (s[i] && o + 1 < sizeof(clean)) {
		if (!isspace((unsigned char)s[i]) && s[i] != '-' && s[i] != ':')
			clean[o++] = s[i];
		i++;
	}
	clean[o] = '\0';
	if (zte_hex_to_bytes(clean, sn8, 8))
		return true;
	if (o == 12 &&
	    isalnum((unsigned char)clean[0]) && isalnum((unsigned char)clean[1]) &&
	    isalnum((unsigned char)clean[2]) && isalnum((unsigned char)clean[3])) {
		uint8_t tail[4];

		if (zte_hex_to_bytes(clean + 4, tail, 4)) {
			sn8[0] = (uint8_t)clean[0];
			sn8[1] = (uint8_t)clean[1];
			sn8[2] = (uint8_t)clean[2];
			sn8[3] = (uint8_t)clean[3];
			memcpy(&sn8[4], tail, 4);
			return true;
		}
	}
	return false;
}

void zte_format_sn_8b(const uint8_t sn8[8], char *out, size_t out_sz)
{
	if (!out || !out_sz)
		return;
	if (!sn8) {
		out[0] = '\0';
		return;
	}
	if (isalnum(sn8[0]) && isalnum(sn8[1]) &&
	    isalnum(sn8[2]) && isalnum(sn8[3]))
		snprintf(out, out_sz, "%c%c%c%c%02X%02X%02X%02X",
			 sn8[0], sn8[1], sn8[2], sn8[3],
			 sn8[4], sn8[5], sn8[6], sn8[7]);
	else
		snprintf(out, out_sz, "%02X%02X%02X%02X%02X%02X%02X%02X",
			 sn8[0], sn8[1], sn8[2], sn8[3],
			 sn8[4], sn8[5], sn8[6], sn8[7]);
}

bool zte_parse_mac_str(const char *s, uint8_t mac[6])
{
	char clean[32];
	size_t i = 0, o = 0, len;
	uint8_t tmp[6];

	if (!s || !mac)
		return false;
	while (*s && isspace((unsigned char)*s))
		s++;
	len = strlen(s);
	while (len > 0U && isspace((unsigned char)s[len - 1U]))
		len--;
	if (len == 17U && (s[2] == ':' || s[2] == '-')) {
		char sep = s[2];

		for (i = 0; i < 6U; i++) {
			size_t pos = i * 3U;

			if (!isxdigit((unsigned char)s[pos]) ||
			    !isxdigit((unsigned char)s[pos + 1U]))
				return false;
			if (i < 5U && s[pos + 2U] != sep)
				return false;
			clean[o++] = s[pos];
			clean[o++] = s[pos + 1U];
		}
		clean[o] = '\0';
	} else if (len == 12U) {
		memcpy(clean, s, 12U);
		clean[12] = '\0';
	} else {
		return false;
	}

	if (!zte_hex_to_bytes(clean, tmp, 6U))
		return false;
	/* Reject multicast/broadcast (bit 0 of first octet) and all-zero MACs */
	if ((tmp[0] & 0x01U) != 0U)
		return false;
	if ((tmp[0] | tmp[1] | tmp[2] | tmp[3] | tmp[4] | tmp[5]) == 0U)
		return false;
	memcpy(mac, tmp, 6U);
	return true;
}

static bool uci_read_first_line(const char *path, char *out, size_t out_sz)
{
	FILE *fp;
	size_t n;

	if (out && out_sz)
		out[0] = '\0';
	fp = fopen(path, "r");
	if (!fp)
		return false;
	if (!fgets(out, (int)out_sz, fp)) {
		fclose(fp);
		return false;
	}
	fclose(fp);
	n = strlen(out);
	while (n > 0U && (out[n - 1U] == '\n' || out[n - 1U] == '\r' ||
			  out[n - 1U] == ' '))
		out[--n] = '\0';
	return true;
}

bool zte_is_calib_lock_active(void)
{
	char buf[32];
	long pid;

	if (!uci_read_first_line(ZTE_PON_CALIB_LOCK "/pid", buf, sizeof(buf)))
		return false;
	pid = strtol(buf, NULL, 10);
	if (pid <= 1)
		return false;
	return kill((pid_t)pid, 0) == 0 || errno == EPERM;
}

static bool dt_read_be32_u32(const char *path, uint32_t *out)
{
	uint8_t raw[4];
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t nr;

	if (fd < 0)
		return false;
	nr = read(fd, raw, sizeof(raw));
	close(fd);
	if (nr != (ssize_t)sizeof(raw))
		return false;
	*out = ((uint32_t)raw[0] << 24) | ((uint32_t)raw[1] << 16) |
	       ((uint32_t)raw[2] << 8) | (uint32_t)raw[3];
	return *out != 0U;
}

int zte_find_gpon_i2c_bus(void)
{
	static const char * const dt_paths[] = {
		"/sys/firmware/devicetree/base/soc/ethernet@19000000/pon/zte,gpon-i2c",
		"/sys/firmware/devicetree/base/soc/nppt@19000000/pon/zte,gpon-i2c",
		"/proc/device-tree/soc/ethernet@19000000/pon/zte,gpon-i2c",
		"/proc/device-tree/soc/nppt@19000000/pon/zte,gpon-i2c",
	};
	uint32_t want_ph = 0;
	DIR *dir;
	struct dirent *de;
	size_t i;

	for (i = 0; i < sizeof(dt_paths) / sizeof(dt_paths[0]); i++) {
		if (dt_read_be32_u32(dt_paths[i], &want_ph))
			break;
	}
	if (!want_ph)
		return -1;

	dir = opendir("/sys/bus/i2c/devices");
	if (!dir)
		return -1;
	while ((de = readdir(dir)) != NULL) {
		char ph_path[352];
		uint32_t cur_ph = 0;
		char *end = NULL;
		long idx;

		if (strncmp(de->d_name, "i2c-", 4) != 0 ||
		    !isdigit((unsigned char)de->d_name[4]))
			continue;
		idx = strtol(de->d_name + 4, &end, 10);
		if (!end || *end != '\0' || idx < 0 || idx > INT_MAX)
			continue;
		if ((size_t)snprintf(ph_path, sizeof(ph_path),
				     "/sys/bus/i2c/devices/%s/of_node/phandle",
				     de->d_name) >= sizeof(ph_path))
			continue;
		if (dt_read_be32_u32(ph_path, &cur_ph) && cur_ph == want_ph) {
			closedir(dir);
			return (int)idx;
		}
	}
	closedir(dir);
	return -1;
}

int zte_find_pon_i2c_bus(void)
{
	int gpon_bus = zte_find_gpon_i2c_bus();
	DIR *dir = opendir("/sys/bus/i2c/devices");
	struct dirent *de;
	char alias_rel[128] = "", alias_full[256] = "";
	char alias_real[PATH_MAX] = "";
	bool have_alias = false;
	int best_idx = -1, best_score = 0, fallback = -1;

	if (!dir)
		return -1;

	if (uci_read_first_line("/sys/firmware/devicetree/base/aliases/i2c0",
				alias_rel, sizeof(alias_rel)) &&
	    alias_rel[0] == '/') {
		if ((size_t)snprintf(alias_full, sizeof(alias_full),
				     "/sys/firmware/devicetree/base%s",
				     alias_rel) < sizeof(alias_full) &&
		    realpath(alias_full, alias_real) != NULL)
			have_alias = true;
	}

	while ((de = readdir(dir)) != NULL) {
		char npath[320], ofpath[352], name[64];
		char of_real[PATH_MAX];
		char *end = NULL;
		long lidx;
		int idx, score = 0;

		if (strncmp(de->d_name, "i2c-", 4) != 0 ||
		    !isdigit((unsigned char)de->d_name[4]))
			continue;
		lidx = strtol(de->d_name + 4, &end, 10);
		if (!end || *end != '\0' || lidx < 0 || lidx > INT_MAX)
			continue;
		idx = (int)lidx;
		if (idx == gpon_bus)
			continue;

		if (have_alias &&
		    (size_t)snprintf(ofpath, sizeof(ofpath),
				     "/sys/bus/i2c/devices/%s/of_node",
				     de->d_name) < sizeof(ofpath) &&
		    realpath(ofpath, of_real) != NULL &&
		    strcmp(of_real, alias_real) == 0)
			score = 4;

		if (score == 0 &&
		    (size_t)snprintf(npath, sizeof(npath),
				     "/sys/bus/i2c/devices/%s/name",
				     de->d_name) < sizeof(npath) &&
		    uci_read_first_line(npath, name, sizeof(name))) {
			if (strcmp(name, "i2c-pon") == 0 ||
			    strstr(name, "14f03000") != NULL)
				score = 3;
			else if (strstr(name, "pon") != NULL &&
				 strstr(name, "gpon") == NULL)
				score = 2;
			else if (strstr(name, "gpio") != NULL)
				score = 1;
		}

		if (score > best_score ||
		    (score > 0 && score == best_score &&
		     (best_idx < 0 || idx < best_idx))) {
			best_score = score;
			best_idx = idx;
		}
		if (idx == 0)
			fallback = 0;
	}
	closedir(dir);
	return best_idx >= 0 ? best_idx : fallback;
}

int zte_detect_active_pon_mode(const char *pon_cfg_path)
{
	struct zte_uci_cfg ucfg;
	int mode;

#ifdef __linux__
	{
		struct zte_pon_info info;
		int fd = open(ZTE_PON_DEV_PATH, O_RDONLY | O_CLOEXEC);

		if (fd >= 0) {
			memset(&info, 0, sizeof(info));
			if (ioctl(fd, ZTE_PON_IOC_GET_INFO, &info) == 0 &&
			    info.initialized) {
				close(fd);
				return (int)info.pon_mode;
			}
			close(fd);
		}
	}
#endif
	(void)zte_load_uci_cfg(pon_cfg_path && *pon_cfg_path ?
			       pon_cfg_path : "/etc/config/pon",
			       "/etc/config/zte-pon", NULL, &ucfg);
	mode = (int)ucfg.pon_mode;
	zte_secure_zero(&ucfg, sizeof(ucfg));
	return mode;
}

bool zte_has_dual_bob_optics(void)
{
	static const char * const dt_paths[] = {
		"/sys/firmware/devicetree/base/soc/ethernet@19000000/pon/zte,gpon-i2c",
		"/sys/firmware/devicetree/base/soc/ethernet@19000000/pon/gpon-txp-gpios",
		"/sys/firmware/devicetree/base/soc/ethernet@19000000/pon/gpon-mux-gpios",
		"/sys/firmware/devicetree/base/soc/nppt@19000000/pon/zte,gpon-i2c",
		"/sys/firmware/devicetree/base/soc/nppt@19000000/pon/gpon-txp-gpios",
		"/sys/firmware/devicetree/base/soc/nppt@19000000/pon/gpon-mux-gpios",
		"/proc/device-tree/soc/ethernet@19000000/pon/zte,gpon-i2c",
		"/proc/device-tree/soc/ethernet@19000000/pon/gpon-txp-gpios",
		"/proc/device-tree/soc/ethernet@19000000/pon/gpon-mux-gpios",
		"/proc/device-tree/soc/nppt@19000000/pon/zte,gpon-i2c",
		"/proc/device-tree/soc/nppt@19000000/pon/gpon-txp-gpios",
		"/proc/device-tree/soc/nppt@19000000/pon/gpon-mux-gpios",
	};
	size_t i;

	for (i = 0; i < sizeof(dt_paths) / sizeof(dt_paths[0]); i++) {
		if (access(dt_paths[i], F_OK) == 0)
			return true;
	}
	return false;
}

uint8_t zte_default_pon_mode(void)
{
	return zte_has_dual_bob_optics() ?
	       ZTE_PON_MODE_GPON : ZTE_PON_MODE_XGPON;
}

bool zte_has_aux_bob_epon(void)
{
	static const char * const dt_paths[] = {
		"/sys/firmware/devicetree/base/soc/ethernet@19000000/pon/zte,aux-bob-epon",
		"/sys/firmware/devicetree/base/soc/nppt@19000000/pon/zte,aux-bob-epon",
		"/proc/device-tree/soc/ethernet@19000000/pon/zte,aux-bob-epon",
		"/proc/device-tree/soc/nppt@19000000/pon/zte,aux-bob-epon",
	};
	size_t i;

	for (i = 0; i < sizeof(dt_paths) / sizeof(dt_paths[0]); i++) {
		if (access(dt_paths[i], F_OK) == 0)
			return true;
	}
	return false;
}

bool zte_mode_uses_aux_bob(int mode)
{
	if (mode == ZTE_PON_MODE_GPON)
		return true;
	return mode == ZTE_PON_MODE_EPON && zte_has_aux_bob_epon();
}

int zte_find_active_pon_i2c_bus(int mode_hint)
{
	int gpon_bus = zte_find_gpon_i2c_bus();

	if (gpon_bus >= 0) {
		int mode = mode_hint >= 0 ? mode_hint :
			   zte_detect_active_pon_mode(NULL);

		if (zte_mode_uses_aux_bob(mode))
			return gpon_bus;
	}
	return zte_find_pon_i2c_bus();
}

bool zte_bosa_calib_status_ok(const char *status)
{
	return status &&
	       (!strcmp(status, "applied") ||
		!strcmp(status, "already_calibrated"));
}

bool zte_bosa_is_calibrated(int bus)
{
	FILE *fp;
	char line[256];
	char status[32] = "";
	int calib_bus = -1;

	fp = fopen(ZTE_PON_CALIB_STATE, "r");
	if (!fp)
		return false;

	while (fgets(line, sizeof(line), fp)) {
		char *eq = strchr(line, '=');
		size_t vlen;

		if (!eq)
			continue;
		*eq++ = '\0';
		vlen = strlen(eq);
		while (vlen > 0 && (eq[vlen - 1] == '\n' || eq[vlen - 1] == '\r'))
			eq[--vlen] = '\0';
		if (!strcmp(line, "calib_status") && *eq) {
			snprintf(status, sizeof(status), "%s", eq);
		} else if (!strcmp(line, "calib_bus") && *eq) {
			char *end;
			long value = strtol(eq, &end, 10);

			if (end != eq && !*end && value >= 0 && value < INT_MAX)
				calib_bus = (int)value;
		}
	}
	fclose(fp);

	if (!zte_bosa_calib_status_ok(status))
		return false;
	if (bus >= 0 && calib_bus >= 0 && calib_bus != bus)
		return false;
	return true;
}

bool zte_read_bosa_ddm_raw(int bus_override, uint8_t a2_60[10], int *bus_out)
{
	int bus = -1;

	if (bus_out)
		*bus_out = -1;
	if (!a2_60)
		return false;
	memset(a2_60, 0, 10U);

	if (bus_override >= 0) {
		char dev_chk[32];
		struct stat sb;

		snprintf(dev_chk, sizeof(dev_chk), "/dev/i2c-%d", bus_override);
		if (stat(dev_chk, &sb) == 0)
			bus = bus_override;
	}
	if (bus < 0)
		bus = zte_find_active_pon_i2c_bus(-1);
	if (bus < 0)
		return false;
	if (bus_out)
		*bus_out = bus;
	if (zte_is_calib_lock_active())
		return false;
	if (!zte_bosa_is_calibrated(bus))
		return false;

#ifdef __linux__
	{
		char dev[32];
		uint8_t reg = 0x60U;
		struct i2c_msg msgs[2];
		struct i2c_rdwr_ioctl_data rdwr;
		int fd, i;
		bool all_zero = true;

		snprintf(dev, sizeof(dev), "/dev/i2c-%d", bus);
		fd = open(dev, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			return false;

		if (bus == zte_find_gpon_i2c_bus()) {
			/*
			 * OEM bspdriver.ko bob_gpioi2c_readbytes @ 0x9f18 reads
			 * GN25L95 1 byte per I2C transaction (reg + i).
			 */
			for (i = 0; i < 10; i++) {
				uint8_t r = (uint8_t)(0x60U + i);

				msgs[0].addr = 0x51U;
				msgs[0].flags = 0;
				msgs[0].len = 1;
				msgs[0].buf = &r;

				msgs[1].addr = 0x51U;
				msgs[1].flags = I2C_M_RD;
				msgs[1].len = 1U;
				msgs[1].buf = &a2_60[i];

				rdwr.msgs = msgs;
				rdwr.nmsgs = 2;
				if (ioctl(fd, I2C_RDWR, &rdwr) < 0) {
					close(fd);
					return false;
				}
			}
		} else {
			msgs[0].addr = 0x51U;
			msgs[0].flags = 0;
			msgs[0].len = 1;
			msgs[0].buf = &reg;

			msgs[1].addr = 0x51U;
			msgs[1].flags = I2C_M_RD;
			msgs[1].len = 10U;
			msgs[1].buf = a2_60;

			rdwr.msgs = msgs;
			rdwr.nmsgs = 2;
			if (ioctl(fd, I2C_RDWR, &rdwr) < 0) {
				close(fd);
				return false;
			}
		}
		close(fd);

		for (i = 0; i < 10; i++) {
			if (a2_60[i] != 0U) {
				all_zero = false;
				break;
			}
		}
		return !all_zero;
	}
#else
	return false;
#endif
}

const char *zte_enh_mode_to_str(enum zte_enh_row_mode mode)
{
	switch (mode) {
	case ZTE_ENH_ROW_ITU_HMAC_SHA256:
		return "itu-hmac-sha256";
	case ZTE_ENH_ROW_ITU16:
		return "itu";
	case ZTE_ENH_ROW_ZTE17:
		return "zte";
	case ZTE_ENH_ROW_AUTO:
	default:
		return "auto";
	}
}

static bool is_enh_mode_token(const char *val)
{
	if (!val || !*val)
		return false;
	return !strcasecmp(val, "auto") || !strcasecmp(val, "zte") ||
	       !strcasecmp(val, "itu") || !strcasecmp(val, "itu16") ||
	       !strcasecmp(val, "itu-cmac") || !strcasecmp(val, "itu_cmac") ||
	       !strcasecmp(val, "itu-aes-cmac") || !strcasecmp(val, "zte17") ||
	       !strcasecmp(val, "itu-hmac-sha256") ||
	       !strcasecmp(val, "itu_hmac_sha256") ||
	       !strcasecmp(val, "hmac-sha256") ||
	       !strcasecmp(val, "hmac_sha256") || !strcasecmp(val, "hmac") ||
	       !strcasecmp(val, "sha256") || !strcmp(val, "0") ||
	       !strcmp(val, "1") || !strcmp(val, "2") || !strcmp(val, "3");
}

static void parse_enh_mode_opt(struct zte_uci_cfg *cfg, const char *val)
{
	if (!val || !*val)
		return;
	if (!strcasecmp(val, "auto") || !strcmp(val, "2"))
		cfg->enh_row_mode = ZTE_ENH_ROW_AUTO;
	else if (!strcasecmp(val, "itu-hmac-sha256") ||
		 !strcasecmp(val, "itu_hmac_sha256") ||
		 !strcasecmp(val, "hmac-sha256") ||
		 !strcasecmp(val, "hmac_sha256") ||
		 !strcasecmp(val, "hmac") || !strcasecmp(val, "sha256") ||
		 !strcmp(val, "3"))
		cfg->enh_row_mode = ZTE_ENH_ROW_ITU_HMAC_SHA256;
	else if (!strcasecmp(val, "itu") || !strcasecmp(val, "itu16") ||
		 !strcasecmp(val, "itu-cmac") || !strcasecmp(val, "itu_cmac") ||
		 !strcasecmp(val, "itu-aes-cmac") || !strcmp(val, "1"))
		cfg->enh_row_mode = ZTE_ENH_ROW_ITU16;
	else
		cfg->enh_row_mode = ZTE_ENH_ROW_ZTE17;
}

static void parse_enh_psk_opt(struct zte_uci_cfg *cfg, const char *val)
{
	if (!val || !*val)
		return;
	if (!strcasecmp(val, "zero") || !strcasecmp(val, "zeros")) {
		cfg->enh_psk_src = ZTE_PSK_ZERO;
		cfg->enh_psk_invalid = false;
	} else if (!strcasecmp(val, "sn_sn") || !strcasecmp(val, "sn") ||
		   !strcasecmp(val, "sn_concat") || !strcasecmp(val, "auto")) {
		cfg->enh_psk_src = ZTE_PSK_SN_SN;
		cfg->enh_psk_invalid = false;
	} else if (zte_hex_to_bytes(val, cfg->enh_custom_psk, 16)) {
		cfg->enh_psk_src = ZTE_PSK_CUSTOM;
		cfg->enh_psk_invalid = false;
	} else {
		cfg->enh_psk_invalid = true;
	}
}

static void apply_common_pon_opt(struct zte_uci_cfg *cfg, const char *key,
				 const char *val, bool only_if_empty)
{
	if (!strcmp(key, "enabled")) {
		if (!only_if_empty || !cfg->enabled_set) {
			/*
			 * Same rule as pon_master_enabled() in zte-pond.init and
			 * zte-pon-mgr: only an explicit 0/false/no/off/disabled
			 * turns the master switch off; empty means default (on).
			 */
			cfg->enabled = (strcmp(val, "0") != 0 &&
					strcasecmp(val, "false") != 0 &&
					strcasecmp(val, "no") != 0 &&
					strcasecmp(val, "off") != 0 &&
					strcasecmp(val, "disabled") != 0);
			snprintf(cfg->enabled_raw, sizeof(cfg->enabled_raw),
				 "%s", val);
			cfg->enabled_set = true;
		}
	} else if ((!strcmp(key, "led") || !strcmp(key, "led_los") ||
		    !strcmp(key, "los_led")) && *val) {
		/* on (default): normal PON/LOS LED; auto: only when in use; off: disabled */
		if (!strcmp(val, "off") || !strcmp(val, "0"))
			cfg->led_los = 2U;
		else if (!strcmp(val, "auto"))
			cfg->led_los = 1U;
		else
			cfg->led_los = 0U;
	} else if (!strcmp(key, "mode") && *val && (!only_if_empty || !cfg->mode_str[0])) {
		snprintf(cfg->mode_str, sizeof(cfg->mode_str), "%s", val);
		cfg->pon_mode = zte_mode_from_str(val);
	} else if ((!strcmp(key, "device") || !strcmp(key, "netdev") ||
		    !strcmp(key, "pon_netdev")) && *val) {
		snprintf(cfg->netdev, sizeof(cfg->netdev), "%s", val);
	} else if ((!strcmp(key, "serial_number") || !strcmp(key, "sn")) && *val &&
		   (!only_if_empty || !cfg->sn[0])) {
		snprintf(cfg->sn, sizeof(cfg->sn), "%s", val);
	} else if ((!strcmp(key, "macaddr") || !strcmp(key, "pon_mac")) && *val &&
		   (!only_if_empty || !cfg->pon_mac_set)) {
		uint8_t mac[6];

		if (zte_parse_mac_str(val, mac)) {
			memcpy(cfg->pon_mac_bytes, mac, 6U);
			snprintf(cfg->pon_mac, sizeof(cfg->pon_mac),
				 "%02x:%02x:%02x:%02x:%02x:%02x",
				 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
			cfg->pon_mac_set = true;
			cfg->pon_mac_invalid = false;
		} else {
			cfg->pon_mac_invalid = true;
		}
	} else if ((!strcmp(key, "registration_id") || !strcmp(key, "regid")) &&
		   *val && (!only_if_empty || !cfg->regid[0])) {
		snprintf(cfg->regid, sizeof(cfg->regid), "%s", val);
	} else if (!strcmp(key, "loid") && *val && (!only_if_empty || !cfg->loid[0])) {
		snprintf(cfg->loid, sizeof(cfg->loid), "%s", val);
	} else if ((!strcmp(key, "loid_password") || !strcmp(key, "loid_passwd")) &&
		   *val && (!only_if_empty || !cfg->loid_passwd[0])) {
		snprintf(cfg->loid_passwd, sizeof(cfg->loid_passwd), "%s", val);
	} else if (!strcmp(key, "omci_tx_mode") && *val &&
		   (!only_if_empty || !cfg->omci_tx_mode_set)) {
		cfg->omci_tx_mode = zte_tx_mode_from_str(val);
		cfg->omci_tx_mode_set = true;
	} else if (!strcmp(key, "omci_ik_mode") && *val &&
		   (!only_if_empty || !cfg->omci_ik_mode_set)) {
		cfg->omci_ik_mode = zte_ik_mode_from_str(val);
		cfg->omci_ik_mode_set = true;
	} else if (!strcmp(key, "vendor_id") && *val &&
		   (!only_if_empty || !cfg->vendor_id[0])) {
		snprintf(cfg->vendor_id, sizeof(cfg->vendor_id), "%s", val);
	} else if (!strcmp(key, "equipment_id") && *val &&
		   (!only_if_empty || !cfg->equipment_id[0])) {
		snprintf(cfg->equipment_id, sizeof(cfg->equipment_id), "%s", val);
	} else if ((!strcmp(key, "onu_model") || !strcmp(key, "short_model")) &&
		   *val && (!only_if_empty || !cfg->onu_model[0])) {
		snprintf(cfg->onu_model, sizeof(cfg->onu_model), "%s", val);
	} else if (!strcmp(key, "hardware_version") && *val &&
		   (!only_if_empty || !cfg->hw_ver[0])) {
		snprintf(cfg->hw_ver, sizeof(cfg->hw_ver), "%s", val);
	} else if (!strcmp(key, "software_version") && *val) {
		if (!cfg->sw_ver_a_explicit)
			snprintf(cfg->sw_ver_a, sizeof(cfg->sw_ver_a), "%s", val);
		if (!cfg->sw_ver_b_explicit)
			snprintf(cfg->sw_ver_b, sizeof(cfg->sw_ver_b), "%s", val);
	} else if ((!strcmp(key, "software_version_a") || !strcmp(key, "sw_ver_a")) && *val) {
		snprintf(cfg->sw_ver_a, sizeof(cfg->sw_ver_a), "%s", val);
		cfg->sw_ver_a_explicit = true;
	} else if ((!strcmp(key, "software_version_b") || !strcmp(key, "sw_ver_b")) && *val) {
		snprintf(cfg->sw_ver_b, sizeof(cfg->sw_ver_b), "%s", val);
		cfg->sw_ver_b_explicit = true;
	} else if (!strcmp(key, "i2c_bus") && *val) {
		char *endp = NULL;
		long b = strtol(val, &endp, 10);

		if (endp && *endp == '\0' && b >= 0 && b <= 15)
			cfg->i2c_bus = (int)b;
	} else if (!strcmp(key, "ddm_tx_offset") && *val &&
		   (!only_if_empty || !cfg->ddm_tx_offset_explicit)) {
		char *endp = NULL;
		double d = strtod(val, &endp);

		if (endp && endp != val && *endp == '\0' && isfinite(d) &&
		    d >= -20.0 && d <= 20.0) {
			cfg->ddm_tx_offset_db = fabs(d) < 1e-6 ? 0.0 : d;
			cfg->ddm_tx_offset_explicit = true;
		}
	} else if (!strcmp(key, "ddm_rx_offset") && *val &&
		   (!only_if_empty || !cfg->ddm_rx_offset_explicit)) {
		char *endp = NULL;
		double d = strtod(val, &endp);

		if (endp && endp != val && *endp == '\0' && isfinite(d) &&
		    d >= -20.0 && d <= 20.0) {
			cfg->ddm_rx_offset_db = fabs(d) < 1e-6 ? 0.0 : d;
			cfg->ddm_rx_offset_explicit = true;
		}
	} else if (!strcmp(key, "operator_id") && *val) {
		snprintf(cfg->operator_id, sizeof(cfg->operator_id), "%s", val);
	} else if (!strcmp(key, "omcc_version") && *val &&
		   (!only_if_empty || !cfg->omcc_ver_explicit)) {
		unsigned long v = strtoul(val, NULL, 0);

		if (v >= 0x80UL && v <= 0xffUL) {
			cfg->omcc_ver = (uint8_t)v;
			cfg->omcc_ver_explicit = true;
		}
	} else if (!strcmp(key, "disable_enhanced_security") && *val) {
		cfg->enh_sec_enable = strcmp(val, "1") != 0;
	} else if (!strcmp(key, "enh_sec_enable") && *val) {
		cfg->enh_sec_enable = strcmp(val, "0") != 0;
	} else if ((!strcmp(key, "enh_sec_mode") || !strcmp(key, "enh_psk_mode")) && *val) {
		if (is_enh_mode_token(val))
			parse_enh_mode_opt(cfg, val);
		else
			parse_enh_psk_opt(cfg, val);
	} else if ((!strcmp(key, "enh_sec_psk") || !strcmp(key, "enh_custom_psk")) && *val) {
		parse_enh_psk_opt(cfg, val);
	} else if ((!strcmp(key, "oam_operator") || !strcmp(key, "operator") ||
		    !strcmp(key, "profile") || !strcmp(key, "oam_profile")) && *val) {
		snprintf(cfg->oam_profile, sizeof(cfg->oam_profile), "%s", val);
	} else if ((!strcmp(key, "epon_auth_mode") || !strcmp(key, "auth_mode")) && *val) {
		if (!strcasecmp(val, "mac") || !strcasecmp(val, "mac_only") ||
		    !strcasecmp(val, "mac-only") || !strcasecmp(val, "none"))
			snprintf(cfg->epon_auth_mode, sizeof(cfg->epon_auth_mode), "mac");
		else if (!strcasecmp(val, "loid"))
			snprintf(cfg->epon_auth_mode, sizeof(cfg->epon_auth_mode), "loid");
		else
			snprintf(cfg->epon_auth_mode, sizeof(cfg->epon_auth_mode), "auto");
	} else if (!strcmp(key, "ctc_oui") && *val) {
		zte_hex_to_bytes(val, cfg->ctc_oui, 3);
	} else if (!strcmp(key, "ge_ports") && *val) {
		unsigned long gp = strtoul(val, NULL, 10);

		if (gp >= 1UL && gp <= 8UL)
			cfg->ge_ports = (uint8_t)gp;
	} else if (!strcmp(key, "olt_time") && *val && !only_if_empty) {
		if (!strcasecmp(val, "utc")) {
			cfg->olt_time = true;
			cfg->olt_time_utc = true;
		} else {
			cfg->olt_time = strcmp(val, "0") != 0;
		}
	} else if (!strcmp(key, "olt_time_utc") && *val && !only_if_empty) {
		cfg->olt_time_utc = strcmp(val, "0") != 0;
	} else if (!strcmp(key, "fttr_slave") && *val && !only_if_empty) {
		cfg->fttr_slave = !strcmp(val, "1") || !strcasecmp(val, "on") ||
				  !strcasecmp(val, "true") || !strcasecmp(val, "yes");
	} else if (!strcmp(key, "fttr_loid") && *val && !only_if_empty) {
		snprintf(cfg->fttr_loid, sizeof(cfg->fttr_loid), "%.24s", val);
	} else if ((!strcmp(key, "fttr_loid_password") || !strcmp(key, "fttr_loid_passwd")) &&
		   *val && !only_if_empty) {
		snprintf(cfg->fttr_loid_passwd, sizeof(cfg->fttr_loid_passwd), "%.12s", val);
	} else if (!strcmp(key, "mcast_gem") && *val && !only_if_empty) {
		if (!strcasecmp(val, "on") || !strcmp(val, "1") ||
		    !strcasecmp(val, "true") || !strcasecmp(val, "yes"))
			cfg->mcast_gem = ZTE_MCAST_GEM_ON;
		else if (!strcasecmp(val, "off") || !strcmp(val, "0") ||
			 !strcasecmp(val, "false") || !strcasecmp(val, "no"))
			cfg->mcast_gem = ZTE_MCAST_GEM_OFF;
		else if (!strcasecmp(val, "auto"))
			cfg->mcast_gem = ZTE_MCAST_GEM_AUTO;
		else
			fprintf(stderr,
				"[uci] invalid pon.main.mcast_gem='%s' (expected auto|on|off); keeping current mode\n",
				val);
	} else if (!strcmp(key, "mgmt_vlan") && *val && !only_if_empty) {
		if (!strcasecmp(val, "auto"))
			cfg->mgmt_vlan = ZTE_MGMT_VLAN_AUTO;
		else if (!strcasecmp(val, "off") || !strcmp(val, "0"))
			cfg->mgmt_vlan = ZTE_MGMT_VLAN_OFF;
		else if (!strcasecmp(val, "any"))
			cfg->mgmt_vlan = ZTE_MGMT_VLAN_ANY;
		else
			fprintf(stderr,
				"[uci] invalid pon.main.mgmt_vlan='%s' (expected auto|off|any); keeping current mode\n",
				val);
	}
}

static void apply_uci_option(struct zte_uci_cfg *cfg, const char *sec_type,
			     const char *sec_name, const char *key,
			     const char *val, bool is_legacy_zte)
{
	if (is_legacy_zte) {
		if (!strcmp(sec_type, "pon") || !strcmp(sec_name, "pon"))
			apply_common_pon_opt(cfg, key, val, true);
		return;
	}

	if (!strcmp(sec_type, "pon") || !strcmp(sec_type, "line") ||
	    !strcmp(sec_type, "omci") || !strcmp(sec_type, "oam") ||
	    !strcmp(sec_name, "main") || !strcmp(sec_name, "omci") ||
	    !strcmp(sec_name, "oam") || !strcmp(sec_name, "line0") ||
	    !strcmp(sec_name, "line0_omci") || !strcmp(sec_name, "line0_oam"))
		apply_common_pon_opt(cfg, key, val, false);
}

static int parse_uci_file(const char *path, struct zte_uci_cfg *cfg,
			  bool is_legacy_zte)
{
	FILE *fp;
	char line[512];
	char sec_type[64] = { 0 };
	char sec_name[64] = { 0 };

	if (!path || !*path)
		return -ENOENT;
	fp = fopen(path, "r");
	if (!fp)
		return -errno;

	while (fgets(line, sizeof(line), fp)) {
		char *cur = line;
		char kw[32], t1[64], t2[128];

		parse_uci_token(&cur, kw, sizeof(kw));
		if (!kw[0])
			continue;
		if (!strcmp(kw, "config")) {
			parse_uci_token(&cur, sec_type, sizeof(sec_type));
			parse_uci_token(&cur, sec_name, sizeof(sec_name));
		} else if (!strcmp(kw, "option")) {
			parse_uci_token(&cur, t1, sizeof(t1));
			parse_uci_token(&cur, t2, sizeof(t2));
			if (t1[0])
				apply_uci_option(cfg, sec_type, sec_name,
						 t1, t2, is_legacy_zte);
		}
	}
	fclose(fp);
	return 0;
}

static void derive_model_short_id(const char *model, char *out, size_t out_sz)
{
	const char *last_sp;

	if (!out || out_sz < 2)
		return;
	if (!model || !*model) {
		snprintf(out, out_sz, "ZX279133-ONU");
		return;
	}
	last_sp = strrchr(model, ' ');
	if (last_sp && last_sp[1])
		snprintf(out, out_sz, "%.*s", (int)(out_sz - 1), last_sp + 1);
	else
		snprintf(out, out_sz, "%.*s", (int)(out_sz - 1), model);
}

static bool detect_pon_netdev(char *out, size_t out_sz)
{
#ifdef __linux__
	const char *base = "/sys/bus/platform/drivers/zx279133-pon";
	DIR *drv_dir;
	struct dirent *dev_ent;

	if (!out || out_sz < 2)
		return false;

	drv_dir = opendir(base);
	if (!drv_dir)
		return false;

	while ((dev_ent = readdir(drv_dir)) != NULL) {
		char net_dir_path[320];
		DIR *net_dir;
		struct dirent *net_ent;

		if (dev_ent->d_name[0] == '.')
			continue;
		if ((size_t)snprintf(net_dir_path, sizeof(net_dir_path),
				     "%s/%s/net", base, dev_ent->d_name) >=
		    sizeof(net_dir_path))
			continue;
		net_dir = opendir(net_dir_path);
		if (!net_dir)
			continue;
		while ((net_ent = readdir(net_dir)) != NULL) {
			if (net_ent->d_name[0] == '.')
				continue;
			if (strlen(net_ent->d_name) >= out_sz)
				continue;
			snprintf(out, out_sz, "%.*s", (int)(out_sz - 1),
				 net_ent->d_name);
			closedir(net_dir);
			closedir(drv_dir);
			return true;
		}
		closedir(net_dir);
	}
	closedir(drv_dir);
#else
	(void)out;
	(void)out_sz;
#endif
	return false;
}

const char *zte_get_net_cfg_path(void)
{
	const char *env = getenv("ZTE_PON_NET_CFG_PATH");

	return (env && *env) ? env : "/etc/config/network";
}

static bool uci_val_is_true(const char *s)
{
	return s && (!strcmp(s, "1") || !strcasecmp(s, "true") ||
		     !strcasecmp(s, "yes") || !strcasecmp(s, "on"));
}

static bool uci_val_is_false(const char *s)
{
	return s && (!strcmp(s, "0") || !strcasecmp(s, "false") ||
		     !strcasecmp(s, "no") || !strcasecmp(s, "off"));
}

struct netdev_mac_scan {
	bool dev_found;
	bool dev_invalid;
	uint8_t dev_mac[6];
	bool iface_found;
	bool iface_invalid;
	uint8_t iface_mac[6];
};

static void flush_net_sec(const char *ifname, const char *sec_type,
			  const char *dev_name, const char *if_dev,
			  const char *if_ifname, const char *if_proto,
			  const char *if_auto, const char *if_disabled,
			  const char *mac_str, struct netdev_mac_scan *st)
{
	uint8_t parsed[6];

	if (!sec_type[0])
		return;

	if (!strcmp(sec_type, "device")) {
		if (!strcmp(dev_name, ifname)) {
			if (!mac_str[0]) {
				st->dev_found = false;
				st->dev_invalid = false;
			} else if (zte_parse_mac_str(mac_str, parsed)) {
				memcpy(st->dev_mac, parsed, 6U);
				st->dev_found = true;
				st->dev_invalid = false;
			} else {
				st->dev_found = false;
				st->dev_invalid = true;
			}
		}
		return;
	}

	if (!strcmp(sec_type, "interface")) {
		const char *eff_dev = if_dev[0] ? if_dev : if_ifname;
		char first_tok[32] = { 0 };
		size_t i = 0;

		if (!if_proto[0] || !strcmp(if_proto, "none"))
			return;
		if (uci_val_is_true(if_disabled) || uci_val_is_false(if_auto))
			return;
		while (eff_dev[i] && !isspace((unsigned char)eff_dev[i]) &&
		       i + 1U < sizeof(first_tok)) {
			first_tok[i] = eff_dev[i];
			i++;
		}
		first_tok[i] = '\0';
		if (strcmp(first_tok, ifname) != 0 || !mac_str[0])
			return;
		if (zte_parse_mac_str(mac_str, parsed)) {
			memcpy(st->iface_mac, parsed, 6U);
			st->iface_found = true;
			st->iface_invalid = false;
		} else {
			st->iface_invalid = true;
		}
	}
}

bool zte_uci_read_netdev_mac(const char *net_cfg_path, const char *ifname,
			     uint8_t mac_out[6], bool *invalid_out)
{
	FILE *fp;
	char line[512];
	char sec_type[64] = { 0 };
	char dev_name[64] = { 0 };
	char if_dev[64] = { 0 };
	char if_ifname[64] = { 0 };
	char if_proto[32] = { 0 };
	char if_auto[16] = { 0 };
	char if_disabled[16] = { 0 };
	char mac_str[64] = { 0 };
	struct netdev_mac_scan st;

	if (invalid_out)
		*invalid_out = false;
	if (!ifname || !*ifname || !mac_out)
		return false;

	fp = fopen((net_cfg_path && *net_cfg_path) ?
		   net_cfg_path : zte_get_net_cfg_path(), "r");
	if (!fp)
		return false;

	memset(&st, 0, sizeof(st));
	while (fgets(line, sizeof(line), fp)) {
		char *cur = line;
		char kw[32], t1[64], t2[128];

		parse_uci_token(&cur, kw, sizeof(kw));
		if (!kw[0])
			continue;
		if (!strcmp(kw, "config")) {
			flush_net_sec(ifname, sec_type, dev_name, if_dev,
				      if_ifname, if_proto, if_auto,
				      if_disabled, mac_str, &st);
			parse_uci_token(&cur, sec_type, sizeof(sec_type));
			dev_name[0] = '\0';
			if_dev[0] = '\0';
			if_ifname[0] = '\0';
			if_proto[0] = '\0';
			if_auto[0] = '\0';
			if_disabled[0] = '\0';
			mac_str[0] = '\0';
		} else if (!strcmp(kw, "option")) {
			parse_uci_token(&cur, t1, sizeof(t1));
			parse_uci_token(&cur, t2, sizeof(t2));
			if (!strcmp(t1, "name"))
				snprintf(dev_name, sizeof(dev_name), "%.*s",
					 (int)(sizeof(dev_name) - 1U), t2);
			else if (!strcmp(t1, "device"))
				snprintf(if_dev, sizeof(if_dev), "%.*s",
					 (int)(sizeof(if_dev) - 1U), t2);
			else if (!strcmp(t1, "ifname"))
				snprintf(if_ifname, sizeof(if_ifname), "%.*s",
					 (int)(sizeof(if_ifname) - 1U), t2);
			else if (!strcmp(t1, "proto"))
				snprintf(if_proto, sizeof(if_proto), "%.*s",
					 (int)(sizeof(if_proto) - 1U), t2);
			else if (!strcmp(t1, "auto"))
				snprintf(if_auto, sizeof(if_auto), "%.*s",
					 (int)(sizeof(if_auto) - 1U), t2);
			else if (!strcmp(t1, "disabled"))
				snprintf(if_disabled, sizeof(if_disabled), "%.*s",
					 (int)(sizeof(if_disabled) - 1U), t2);
			else if (!strcmp(t1, "macaddr"))
				snprintf(mac_str, sizeof(mac_str), "%.*s",
					 (int)(sizeof(mac_str) - 1U), t2);
		}
	}
	flush_net_sec(ifname, sec_type, dev_name, if_dev, if_ifname,
		      if_proto, if_auto, if_disabled, mac_str, &st);
	fclose(fp);

	if (st.dev_found) {
		memcpy(mac_out, st.dev_mac, 6U);
		return true;
	}
	if (st.iface_found) {
		memcpy(mac_out, st.iface_mac, 6U);
		return true;
	}
	if (invalid_out && (st.dev_invalid || st.iface_invalid))
		*invalid_out = true;
	return false;
}

int zte_load_uci_cfg(const char *pon_cfg_path, const char *legacy_zte_cfg_path,
		     const struct zte_factory_info *fac,
		     struct zte_uci_cfg *out)
{
	int r1, r2;
	char detected_dev[16] = { 0 };
	const char *env_net_cfg;
	bool sn_from_uci;

	if (!out)
		return -EINVAL;
	memset(out, 0, sizeof(*out));

	out->enabled = true;
	out->pon_mode = zte_default_pon_mode();
	out->omci_tx_mode = 5;
	out->omci_ik_mode = ZTE_PON_IK_AFTER_NEXT_TX;
	out->i2c_bus = -1;
	out->enh_sec_enable = true;
	out->enh_row_mode = ZTE_ENH_ROW_AUTO;
	out->enh_psk_src = ZTE_PSK_SN_SN;
	out->ctc_oui[0] = 0x11;
	out->ctc_oui[1] = 0x11;
	out->ctc_oui[2] = 0x11;
	out->ge_ports = 4;
	out->mcast_gem = ZTE_MCAST_GEM_AUTO;
	out->mgmt_vlan = ZTE_MGMT_VLAN_AUTO;
	out->olt_time = true;
	out->olt_time_utc = false;
	/* What a CT FTTR master expects of its slaves (ZWRT ct_fttr profile).
	 * Reported only with fttr_slave on.
	 */
	out->fttr_slave = false;
	snprintf(out->fttr_loid, sizeof(out->fttr_loid), "subGateway");
	snprintf(out->fttr_loid_passwd, sizeof(out->fttr_loid_passwd), "0000000000");
	if (detect_pon_netdev(detected_dev, sizeof(detected_dev)))
		snprintf(out->netdev, sizeof(out->netdev), "%s", detected_dev);
	else
		snprintf(out->netdev, sizeof(out->netdev), "pon");
	snprintf(out->oam_profile, sizeof(out->oam_profile), "ctc");
	snprintf(out->epon_auth_mode, sizeof(out->epon_auth_mode), "auto");
	snprintf(out->operator_id, sizeof(out->operator_id), "CTC");
	snprintf(out->sw_ver_a, sizeof(out->sw_ver_a), "V6.0.10P1N1");
	snprintf(out->sw_ver_b, sizeof(out->sw_ver_b), "V6.0.10P1N1");

	r1 = parse_uci_file(pon_cfg_path ? pon_cfg_path : "/etc/config/pon",
			    out, false);
	r2 = parse_uci_file(legacy_zte_cfg_path ? legacy_zte_cfg_path : "/etc/config/zte-pon",
			    out, true);

	if (!out->mode_str[0])
		snprintf(out->mode_str, sizeof(out->mode_str), "%s",
			 zte_mode_to_str(out->pon_mode));

	if (!strcmp(out->netdev, "line0") || !strcmp(out->netdev, "omci0") ||
	    !out->netdev[0]) {
		snprintf(out->netdev, sizeof(out->netdev), "%s",
			 detected_dev[0] ? detected_dev : "pon");
	} else if (detected_dev[0] && strcmp(out->netdev, detected_dev) != 0) {
		char sys_net[64];
		struct stat sb;

		snprintf(sys_net, sizeof(sys_net), "/sys/class/net/%s", out->netdev);
		if (stat(sys_net, &sb) != 0)
			snprintf(out->netdev, sizeof(out->netdev), "%s", detected_dev);
	}

	/*
	 * Authoritative PON MAC source: /etc/config/network (config device
	 * name='<netdev>', or active bare interface on '<netdev>'). Legacy
	 * pon.main.macaddr remains a fallback only when network has no entry.
	 */
	env_net_cfg = getenv("ZTE_PON_NET_CFG_PATH");
	if ((env_net_cfg && *env_net_cfg) ||
	    !pon_cfg_path || strcmp(pon_cfg_path, "/etc/config/pon") == 0) {
		uint8_t net_mac[6];
		bool net_inv = false;

		if (zte_uci_read_netdev_mac(zte_get_net_cfg_path(),
					    out->netdev, net_mac, &net_inv)) {
			memcpy(out->pon_mac_bytes, net_mac, 6U);
			snprintf(out->pon_mac, sizeof(out->pon_mac),
				 "%02x:%02x:%02x:%02x:%02x:%02x",
				 net_mac[0], net_mac[1], net_mac[2],
				 net_mac[3], net_mac[4], net_mac[5]);
			out->pon_mac_set = true;
			out->pon_mac_invalid = false;
		} else if (net_inv && !out->pon_mac_set) {
			out->pon_mac_invalid = true;
		}
	}

	/*
	 * Only provide hardware identity defaults (SN / hw_ver / model) when UCI
	 * leaves them empty. Never backfill factory RegID/LOID/LOID password and
	 * never overwrite user-configured LuCI/UCI fields.
	 */
	sn_from_uci = out->sn[0] != '\0';
	if (fac && fac->valid) {
		if (!out->sn[0] && fac->sn[0])
			snprintf(out->sn, sizeof(out->sn), "%.19s", fac->sn);
		if (!out->hw_ver[0] && fac->hw_ver[0])
			snprintf(out->hw_ver, sizeof(out->hw_ver), "%.14s", fac->hw_ver);
	}
	if (!out->hw_ver[0])
		snprintf(out->hw_ver, sizeof(out->hw_ver), "V1.1");

	{
		bool sn_parsed = zte_parse_sn_8b(out->sn, out->sn_bytes);

		if (!out->vendor_id[0]) {
			if (sn_parsed &&
			    isalnum((unsigned char)out->sn_bytes[0]) &&
			    isalnum((unsigned char)out->sn_bytes[1]) &&
			    isalnum((unsigned char)out->sn_bytes[2]) &&
			    isalnum((unsigned char)out->sn_bytes[3])) {
				out->vendor_id[0] = (char)out->sn_bytes[0];
				out->vendor_id[1] = (char)out->sn_bytes[1];
				out->vendor_id[2] = (char)out->sn_bytes[2];
				out->vendor_id[3] = (char)out->sn_bytes[3];
				out->vendor_id[4] = '\0';
			} else if (fac && fac->vendor_id[0]) {
				snprintf(out->vendor_id, sizeof(out->vendor_id),
					 "%.4s", fac->vendor_id);
			} else {
				snprintf(out->vendor_id, sizeof(out->vendor_id), "ZTEG");
			}
		}
		if (!out->equipment_id[0])
			derive_model_short_id(fac ? fac->model : NULL,
					      out->equipment_id, sizeof(out->equipment_id));
		if (sn_parsed) {
			snprintf(out->sn_source, sizeof(out->sn_source), "%s",
				 sn_from_uci ? "uci" : "factory");
		} else if (out->sn[0]) {
			/*
			 * A configured SN that does not parse is not used for the
			 * OMCI serial: record it so zte-pond / zte-ponctl can warn
			 * and status can show it, instead of falling back silently.
			 */
			snprintf(out->sn_rejected, sizeof(out->sn_rejected), "%s",
				 out->sn);
			snprintf(out->sn_rejected_from,
				 sizeof(out->sn_rejected_from), "%s",
				 sn_from_uci ? "uci" : "factory");
		}
		if (!sn_parsed) {
			uint8_t mac_fb[6] = { 0 };
			bool have_mac = false;

			if (out->pon_mac_set) {
				memcpy(mac_fb, out->pon_mac_bytes, 6U);
				have_mac = true;
			} else if (fac && fac->mac[0]) {
				unsigned int b[6];

				if (sscanf(fac->mac, "%x:%x:%x:%x:%x:%x",
					   &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) == 6) {
					for (size_t mi = 0; mi < 6U; mi++)
						mac_fb[mi] = (uint8_t)b[mi];
					have_mac = true;
				}
			} else {
				FILE *mfp = fopen("/sys/class/net/br-lan/address", "r");

				if (!mfp)
					mfp = fopen("/sys/class/net/eth0/address", "r");
				if (mfp) {
					unsigned int b[6];

					if (fscanf(mfp, "%x:%x:%x:%x:%x:%x",
						   &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) == 6) {
						for (size_t mi = 0; mi < 6U; mi++)
							mac_fb[mi] = (uint8_t)b[mi];
						have_mac = true;
					}
					fclose(mfp);
				}
			}
			memcpy(out->sn_bytes, out->vendor_id, 4);
			if (have_mac) {
				memcpy(&out->sn_bytes[4], &mac_fb[2], 4U);
				if (!out->sn[0])
					snprintf(out->sn, sizeof(out->sn),
						 "%.4s%02X%02X%02X%02X",
						 out->vendor_id,
						 mac_fb[2], mac_fb[3],
						 mac_fb[4], mac_fb[5]);
			} else {
				memset(&out->sn_bytes[4], 0, 4);
			}
			snprintf(out->sn_source, sizeof(out->sn_source), "%s",
				 have_mac ? "mac-derived" : "vendor-only");
		}
		zte_format_sn_8b(out->sn_bytes, out->sn_omci,
				 sizeof(out->sn_omci));
	}

	if (!out->omcc_ver_explicit)
		out->omcc_ver = (out->pon_mode == ZTE_PON_MODE_GPON) ? 0xa0U : 0xb4U;

	return (r1 == 0 || r2 == 0 || (fac && fac->valid)) ? 0 : r1;
}
