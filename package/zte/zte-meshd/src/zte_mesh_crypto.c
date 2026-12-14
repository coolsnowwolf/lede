/* SPDX-License-Identifier: GPL-2.0-only */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "zte_mesh_crypto.h"

void zm_memzero_explicit(void *p, size_t n)
{
	volatile uint8_t *vp = (volatile uint8_t *)p;

	while (n--)
		*vp++ = 0;
}

bool zm_const_time_eq(const void *a, const void *b, size_t n)
{
	const uint8_t *pa = (const uint8_t *)a;
	const uint8_t *pb = (const uint8_t *)b;
	uint8_t diff = 0;

	for (size_t i = 0; i < n; i++)
		diff |= (uint8_t)(pa[i] ^ pb[i]);
	return diff == 0;
}

bool zm_const_time_eq_hex64(const char *a, const char *b)
{
	if (!a || !b || strlen(a) != 64 || strlen(b) != 64)
		return false;
	return zm_const_time_eq(a, b, 64);
}

int zm_csprng(uint8_t *out, size_t len)
{
	int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
	size_t off = 0;

	if (fd < 0)
		return -errno;
	while (off < len) {
		ssize_t r = read(fd, out + off, len - off);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			close(fd);
			return -errno;
		}
		if (r == 0) {
			close(fd);
			return -EIO;
		}
		off += (size_t)r;
	}
	close(fd);
	return 0;
}

void zm_bin_to_hex(const uint8_t *in, size_t len, char *out)
{
	static const char hex[] = "0123456789abcdef";

	for (size_t i = 0; i < len; i++) {
		out[i * 2]     = hex[(in[i] >> 4) & 0xfU];
		out[i * 2 + 1] = hex[in[i] & 0xfU];
	}
	out[len * 2] = '\0';
}

static int hex_nib(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

int zm_hex_to_bin(const char *hex, uint8_t *out, size_t expected_bytes)
{
	if (!hex || strlen(hex) != expected_bytes * 2U)
		return -EINVAL;
	for (size_t i = 0; i < expected_bytes; i++) {
		int hi = hex_nib(hex[i * 2]);
		int lo = hex_nib(hex[i * 2 + 1]);
		if (hi < 0 || lo < 0)
			return -EINVAL;
		out[i] = (uint8_t)((hi << 4) | lo);
	}
	return 0;
}

/* ---------------- Single-Line RFC 4648 Base64 ---------------- */

int zm_base64_encode(const uint8_t *in, size_t in_len, char *out, size_t out_cap)
{
	static const char b64[] =
		"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	size_t need = ((in_len + 2U) / 3U) * 4U + 1U;
	size_t o = 0;

	if (!out || out_cap < need)
		return -ENOSPC;
	for (size_t i = 0; i < in_len; i += 3U) {
		uint32_t v = (uint32_t)in[i] << 16;
		if (i + 1U < in_len)
			v |= (uint32_t)in[i + 1U] << 8;
		if (i + 2U < in_len)
			v |= (uint32_t)in[i + 2U];

		out[o++] = b64[(v >> 18) & 0x3FU];
		out[o++] = b64[(v >> 12) & 0x3FU];
		out[o++] = (i + 1U < in_len) ? b64[(v >> 6) & 0x3FU] : '=';
		out[o++] = (i + 2U < in_len) ? b64[v & 0x3FU] : '=';
	}
	out[o] = '\0';
	return (int)o;
}

static int b64_val(char c)
{
	if (c >= 'A' && c <= 'Z')
		return c - 'A';
	if (c >= 'a' && c <= 'z')
		return c - 'a' + 26;
	if (c >= '0' && c <= '9')
		return c - '0' + 52;
	if (c == '+')
		return 62;
	if (c == '/')
		return 63;
	return -1;
}

int zm_base64_decode(const char *in, size_t in_len,
		     uint8_t *out, size_t out_cap, size_t *out_len)
{
	size_t o = 0;

	if (!in || !out || !out_len || (in_len & 3U) != 0)
		return -EINVAL;
	if (in_len == 0) {
		*out_len = 0;
		return 0;
	}

	for (size_t i = 0; i < in_len; i += 4U) {
		int a = b64_val(in[i]);
		int b = b64_val(in[i + 1U]);
		int c = (in[i + 2U] == '=') ? 0 : b64_val(in[i + 2U]);
		int d = (in[i + 3U] == '=') ? 0 : b64_val(in[i + 3U]);

		if (a < 0 || b < 0 || c < 0 || d < 0)
			return -EINVAL;
		if (in[i + 2U] == '=' && (i + 4U != in_len || in[i + 3U] != '='))
			return -EINVAL;
		if (in[i + 3U] == '=' && i + 4U != in_len)
			return -EINVAL;

		uint32_t v = ((uint32_t)a << 18) | ((uint32_t)b << 12) |
			     ((uint32_t)c << 6) | (uint32_t)d;

		if (o >= out_cap)
			return -ENOSPC;
		out[o++] = (uint8_t)(v >> 16);
		if (in[i + 2U] != '=') {
			if (o >= out_cap)
				return -ENOSPC;
			out[o++] = (uint8_t)(v >> 8);
		}
		if (in[i + 3U] != '=') {
			if (o >= out_cap)
				return -ENOSPC;
			out[o++] = (uint8_t)v;
		}
	}
	*out_len = o;
	return 0;
}

/* ---------------- RFC 6234 SHA-256 & RFC 2104 HMAC-SHA256 ---------------- */

static const uint32_t K256[64] = {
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

static inline uint32_t rotr32(uint32_t x, uint32_t n)
{
	return (x >> n) | (x << (32U - n));
}

static void sha256_transform(struct zm_sha256_ctx *c, const uint8_t data[64])
{
	uint32_t w[64], a, b, cc, d, e, f, g, h;

	for (int i = 0; i < 16; i++)
		w[i] = ((uint32_t)data[i * 4] << 24) |
		       ((uint32_t)data[i * 4 + 1] << 16) |
		       ((uint32_t)data[i * 4 + 2] << 8) |
		       data[i * 4 + 3];
	for (int i = 16; i < 64; i++) {
		uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
		uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	a = c->state[0]; b = c->state[1]; cc = c->state[2]; d = c->state[3];
	e = c->state[4]; f = c->state[5]; g = c->state[6]; h = c->state[7];

	for (int i = 0; i < 64; i++) {
		uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
		uint32_t ch = (e & f) ^ ((~e) & g);
		uint32_t t1 = h + S1 + ch + K256[i] + w[i];
		uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
		uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
		uint32_t t2 = S0 + maj;
		h = g; g = f; f = e; e = d + t1;
		d = cc; cc = b; b = a; a = t1 + t2;
	}
	c->state[0] += a; c->state[1] += b; c->state[2] += cc; c->state[3] += d;
	c->state[4] += e; c->state[5] += f; c->state[6] += g;  c->state[7] += h;
}

void zm_sha256_init(struct zm_sha256_ctx *c)
{
	c->state[0] = 0x6a09e667U; c->state[1] = 0xbb67ae85U;
	c->state[2] = 0x3c6ef372U; c->state[3] = 0xa54ff53aU;
	c->state[4] = 0x510e527fU; c->state[5] = 0x9b05688cU;
	c->state[6] = 0x1f83d9abU; c->state[7] = 0x5be0cd19U;
	c->bitcount = 0;
}

void zm_sha256_update(struct zm_sha256_ctx *c, const uint8_t *data, size_t len)
{
	size_t idx = (size_t)((c->bitcount >> 3) & 63U);

	c->bitcount += (uint64_t)len << 3;
	for (size_t i = 0; i < len; i++) {
		c->buffer[idx++] = data[i];
		if (idx == 64) {
			sha256_transform(c, c->buffer);
			idx = 0;
		}
	}
}

void zm_sha256_final(struct zm_sha256_ctx *c, uint8_t out[ZM_SHA256_LEN])
{
	size_t idx = (size_t)((c->bitcount >> 3) & 63U);

	c->buffer[idx++] = 0x80U;
	if (idx > 56) {
		memset(c->buffer + idx, 0, 64 - idx);
		sha256_transform(c, c->buffer);
		idx = 0;
	}
	memset(c->buffer + idx, 0, 56 - idx);
	for (int i = 0; i < 8; i++)
		c->buffer[56 + i] = (uint8_t)(c->bitcount >> ((7 - i) * 8));
	sha256_transform(c, c->buffer);
	for (int i = 0; i < 8; i++) {
		out[i * 4]     = (uint8_t)(c->state[i] >> 24);
		out[i * 4 + 1] = (uint8_t)(c->state[i] >> 16);
		out[i * 4 + 2] = (uint8_t)(c->state[i] >> 8);
		out[i * 4 + 3] = (uint8_t)c->state[i];
	}
}

void zm_sha256(const uint8_t *data, size_t len, uint8_t out[ZM_SHA256_LEN])
{
	struct zm_sha256_ctx c;

	zm_sha256_init(&c);
	zm_sha256_update(&c, data, len);
	zm_sha256_final(&c, out);
	zm_memzero_explicit(&c, sizeof(c));
}

void zm_hmac_sha256_2(const uint8_t *key, size_t klen,
		      const uint8_t *m1, size_t l1,
		      const uint8_t *m2, size_t l2,
		      uint8_t out[ZM_SHA256_LEN])
{
	uint8_t k_pad[64], tk[32], inner[32], ipad[64], opad[64];
	struct zm_sha256_ctx c;

	memset(k_pad, 0, sizeof(k_pad));
	if (klen > 64) {
		zm_sha256(key, klen, tk);
		memcpy(k_pad, tk, 32);
	} else if (klen > 0) {
		memcpy(k_pad, key, klen);
	}

	for (int i = 0; i < 64; i++) {
		ipad[i] = k_pad[i] ^ 0x36U;
		opad[i] = k_pad[i] ^ 0x5cU;
	}

	zm_sha256_init(&c);
	zm_sha256_update(&c, ipad, 64);
	if (m1 && l1 > 0)
		zm_sha256_update(&c, m1, l1);
	if (m2 && l2 > 0)
		zm_sha256_update(&c, m2, l2);
	zm_sha256_final(&c, inner);

	zm_sha256_init(&c);
	zm_sha256_update(&c, opad, 64);
	zm_sha256_update(&c, inner, 32);
	zm_sha256_final(&c, out);

	zm_memzero_explicit(k_pad, sizeof(k_pad));
	zm_memzero_explicit(tk, sizeof(tk));
	zm_memzero_explicit(inner, sizeof(inner));
	zm_memzero_explicit(ipad, sizeof(ipad));
	zm_memzero_explicit(opad, sizeof(opad));
	zm_memzero_explicit(&c, sizeof(c));
}

void zm_hmac_sha256(const uint8_t *key, size_t klen,
		    const uint8_t *msg, size_t mlen,
		    uint8_t out[ZM_SHA256_LEN])
{
	zm_hmac_sha256_2(key, klen, msg, mlen, NULL, 0, out);
}

void zm_hmac_sha256_hex(const char *key, const char *msg, char hex_out[65])
{
	uint8_t mac[ZM_SHA256_LEN];

	zm_hmac_sha256((const uint8_t *)key, strlen(key),
		       (const uint8_t *)msg, strlen(msg), mac);
	zm_bin_to_hex(mac, sizeof(mac), hex_out);
	zm_memzero_explicit(mac, sizeof(mac));
}

/* ---------------- Compact FIPS-197 AES-128-CBC ---------------- */

static const uint8_t aes_sbox[256] = {
	0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
	0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
	0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
	0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
	0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
	0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
	0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
	0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
	0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
	0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
	0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
	0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
	0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
	0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
	0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
	0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
};

static const uint8_t aes_rsbox[256] = {
	0x52,0x09,0x6a,0xd5,0x30,0x36,0xa5,0x38,0xbf,0x40,0xa3,0x9e,0x81,0xf3,0xd7,0xfb,
	0x7c,0xe3,0x39,0x82,0x9b,0x2f,0xff,0x87,0x34,0x8e,0x43,0x44,0xc4,0xde,0xe9,0xcb,
	0x54,0x7b,0x94,0x32,0xa6,0xc2,0x23,0x3d,0xee,0x4c,0x95,0x0b,0x42,0xfa,0xc3,0x4e,
	0x08,0x2e,0xa1,0x66,0x28,0xd9,0x24,0xb2,0x76,0x5b,0xa2,0x49,0x6d,0x8b,0xd1,0x25,
	0x72,0xf8,0xf6,0x64,0x86,0x68,0x98,0x16,0xd4,0xa4,0x5c,0xcc,0x5d,0x65,0xb6,0x92,
	0x6c,0x70,0x48,0x50,0xfd,0xed,0xb9,0xda,0x5e,0x15,0x46,0x57,0xa7,0x8d,0x9d,0x84,
	0x90,0xd8,0xab,0x00,0x8c,0xbc,0xd3,0x0a,0xf7,0xe4,0x58,0x05,0xb8,0xb3,0x45,0x06,
	0xd0,0x2c,0x1e,0x8f,0xca,0x3f,0x0f,0x02,0xc1,0xaf,0xbd,0x03,0x01,0x13,0x8a,0x6b,
	0x3a,0x91,0x11,0x41,0x4f,0x67,0xdc,0xea,0x97,0xf2,0xcf,0xce,0xf0,0xb4,0xe6,0x73,
	0x96,0xac,0x74,0x22,0xe7,0xad,0x35,0x85,0xe2,0xf9,0x37,0xe8,0x1c,0x75,0xdf,0x6e,
	0x47,0xf1,0x1a,0x71,0x1d,0x29,0xc5,0x89,0x6f,0xb7,0x62,0x0e,0xaa,0x18,0xbe,0x1b,
	0xfc,0x56,0x3e,0x4b,0xc6,0xd2,0x79,0x20,0x9a,0xdb,0xc0,0xfe,0x78,0xcd,0x5a,0xf4,
	0x1f,0xdd,0xa8,0x33,0x88,0x07,0xc7,0x31,0xb1,0x12,0x10,0x59,0x27,0x80,0xec,0x5f,
	0x60,0x51,0x7f,0xa9,0x19,0xb5,0x4a,0x0d,0x2d,0xe5,0x7a,0x9f,0x93,0xc9,0x9c,0xef,
	0xa0,0xe0,0x3b,0x4d,0xae,0x2a,0xf5,0xb0,0xc8,0xeb,0xbb,0x3c,0x83,0x53,0x99,0x61,
	0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d
};

static const uint8_t aes_rcon[11] = {
	0x00, 0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36
};

static inline uint8_t gf_xtime(uint8_t x)
{
	return (uint8_t)((x << 1) ^ (((x >> 7) & 1U) * 0x1bU));
}

static inline uint8_t gf_mul(uint8_t x, uint8_t y)
{
	uint8_t r = 0;

	for (int i = 0; i < 4; i++) {
		if (y & 1U)
			r ^= x;
		x = gf_xtime(x);
		y >>= 1;
	}
	return r;
}

static void aes128_expand_key(const uint8_t key[16], uint8_t rk[176])
{
	memcpy(rk, key, 16);
	for (int i = 4; i < 44; i++) {
		uint8_t tmp[4];
		memcpy(tmp, rk + (i - 1) * 4, 4);
		if ((i & 3) == 0) {
			uint8_t t = tmp[0];
			tmp[0] = aes_sbox[tmp[1]] ^ aes_rcon[i >> 2];
			tmp[1] = aes_sbox[tmp[2]];
			tmp[2] = aes_sbox[tmp[3]];
			tmp[3] = aes_sbox[t];
		}
		for (int j = 0; j < 4; j++)
			rk[i * 4 + j] = rk[(i - 4) * 4 + j] ^ tmp[j];
	}
}

static void aes128_enc_block(const uint8_t rk[176], uint8_t s[16])
{
	for (int i = 0; i < 16; i++)
		s[i] ^= rk[i];

	for (int round = 1; round <= 10; round++) {
		uint8_t t;

		for (int i = 0; i < 16; i++)
			s[i] = aes_sbox[s[i]];

		/* ShiftRows */
		t = s[1]; s[1] = s[5]; s[5] = s[9]; s[9] = s[13]; s[13] = t;
		t = s[2]; s[2] = s[10]; s[10] = t; t = s[6]; s[6] = s[14]; s[14] = t;
		t = s[15]; s[15] = s[11]; s[11] = s[7]; s[7] = s[3]; s[3] = t;

		/* MixColumns */
		if (round < 10) {
			for (int c = 0; c < 16; c += 4) {
				uint8_t a0 = s[c], a1 = s[c + 1], a2 = s[c + 2], a3 = s[c + 3];
				uint8_t all = a0 ^ a1 ^ a2 ^ a3;
				s[c]     ^= all ^ gf_xtime(a0 ^ a1);
				s[c + 1] ^= all ^ gf_xtime(a1 ^ a2);
				s[c + 2] ^= all ^ gf_xtime(a2 ^ a3);
				s[c + 3] ^= all ^ gf_xtime(a3 ^ a0);
			}
		}

		for (int i = 0; i < 16; i++)
			s[i] ^= rk[round * 16 + i];
	}
}

static void aes128_dec_block(const uint8_t rk[176], uint8_t s[16])
{
	for (int i = 0; i < 16; i++)
		s[i] ^= rk[160 + i];

	for (int round = 9; round >= 0; round--) {
		uint8_t t;

		/* InvShiftRows */
		t = s[13]; s[13] = s[9]; s[9] = s[5]; s[5] = s[1]; s[1] = t;
		t = s[2]; s[2] = s[10]; s[10] = t; t = s[6]; s[6] = s[14]; s[14] = t;
		t = s[3]; s[3] = s[7]; s[7] = s[11]; s[11] = s[15]; s[15] = t;

		for (int i = 0; i < 16; i++)
			s[i] = aes_rsbox[s[i]];

		for (int i = 0; i < 16; i++)
			s[i] ^= rk[round * 16 + i];

		/* InvMixColumns */
		if (round > 0) {
			for (int c = 0; c < 16; c += 4) {
				uint8_t a0 = s[c], a1 = s[c + 1], a2 = s[c + 2], a3 = s[c + 3];
				s[c]     = gf_mul(a0, 0x0e) ^ gf_mul(a1, 0x0b) ^ gf_mul(a2, 0x0d) ^ gf_mul(a3, 0x09);
				s[c + 1] = gf_mul(a0, 0x09) ^ gf_mul(a1, 0x0e) ^ gf_mul(a2, 0x0b) ^ gf_mul(a3, 0x0d);
				s[c + 2] = gf_mul(a0, 0x0d) ^ gf_mul(a1, 0x09) ^ gf_mul(a2, 0x0e) ^ gf_mul(a3, 0x0b);
				s[c + 3] = gf_mul(a0, 0x0b) ^ gf_mul(a1, 0x0d) ^ gf_mul(a2, 0x09) ^ gf_mul(a3, 0x0e);
			}
		}
	}
}

int zm_aes128_cbc_encrypt_pkcs7(const uint8_t key[16], const uint8_t iv[16],
				const uint8_t *plain, size_t plain_len,
				uint8_t *out, size_t out_cap, size_t *out_len)
{
	uint8_t rk[176], prev[16], blk[16];
	size_t pad = 16U - (plain_len & 15U);
	size_t total = plain_len + pad;

	if (total > out_cap)
		return -ENOSPC;

	aes128_expand_key(key, rk);
	memcpy(prev, iv, 16);

	for (size_t off = 0; off < total; off += 16) {
		size_t chunk = (plain_len > off) ? (plain_len - off) : 0;
		if (chunk >= 16) {
			memcpy(blk, plain + off, 16);
		} else {
			if (chunk > 0)
				memcpy(blk, plain + off, chunk);
			memset(blk + chunk, (int)pad, 16 - chunk);
		}
		for (int i = 0; i < 16; i++)
			blk[i] ^= prev[i];
		aes128_enc_block(rk, blk);
		memcpy(out + off, blk, 16);
		memcpy(prev, blk, 16);
	}

	*out_len = total;
	zm_memzero_explicit(rk, sizeof(rk));
	zm_memzero_explicit(blk, sizeof(blk));
	return 0;
}

int zm_aes128_cbc_decrypt_pkcs7(const uint8_t key[16], const uint8_t iv[16],
				const uint8_t *cipher, size_t cipher_len,
				uint8_t *out, size_t out_cap, size_t *out_len)
{
	uint8_t rk[176], prev[16], blk[16], next_prev[16];

	if (cipher_len == 0 || (cipher_len & 15U) != 0 || cipher_len > out_cap)
		return -EINVAL;

	aes128_expand_key(key, rk);
	memcpy(prev, iv, 16);

	for (size_t off = 0; off < cipher_len; off += 16) {
		memcpy(blk, cipher + off, 16);
		memcpy(next_prev, blk, 16);
		aes128_dec_block(rk, blk);
		for (int i = 0; i < 16; i++)
			out[off + i] = blk[i] ^ prev[i];
		memcpy(prev, next_prev, 16);
	}

	uint8_t pad = out[cipher_len - 1];
	uint8_t bad = (pad == 0 || pad > 16) ? 1U : 0U;
	size_t check_n = (pad >= 1 && pad <= 16) ? pad : 1U;
	for (size_t i = 0; i < check_n; i++)
		bad |= (uint8_t)(out[cipher_len - 1 - i] ^ pad);

	zm_memzero_explicit(rk, sizeof(rk));
	zm_memzero_explicit(blk, sizeof(blk));
	if (bad != 0) {
		zm_memzero_explicit(out, cipher_len);
		return -EBADMSG;
	}
	*out_len = cipher_len - pad;
	return 0;
}

/* -------- Variable-Width Clean-Room BigInt (DH-1536 & RSA-512..2048) -------- */

#define BN_LIMBS	48 /* 48 * 32 = 1536 bits (little-endian limb order) */
#define BN_MAX_LIMBS	64 /* 64 * 32 = 2048 bits */

/* RFC 3526 Section 3 1536-bit MODP Prime (big-endian bytes) */
static const uint8_t DH1536_P_BE[192] = {
	0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xC9,0x0F,0xDA,0xA2,0x21,0x68,0xC2,0x34,
	0xC4,0xC6,0x62,0x8B,0x80,0xDC,0x1C,0xD1,0x29,0x02,0x4E,0x08,0x8A,0x67,0xCC,0x74,
	0x02,0x0B,0xBE,0xA6,0x3B,0x13,0x9B,0x22,0x51,0x4A,0x08,0x79,0x8E,0x34,0x04,0xDD,
	0xEF,0x95,0x19,0xB3,0xCD,0x3A,0x43,0x1B,0x30,0x2B,0x0A,0x6D,0xF2,0x5F,0x14,0x37,
	0x4F,0xE1,0x35,0x6D,0x6D,0x51,0xC2,0x45,0xE4,0x85,0xB5,0x76,0x62,0x5E,0x7E,0xC6,
	0xF4,0x4C,0x42,0xE9,0xA6,0x37,0xED,0x6B,0x0B,0xFF,0x5C,0xB6,0xF4,0x06,0xB7,0xED,
	0xEE,0x38,0x6B,0xFB,0x5A,0x89,0x9F,0xA5,0xAE,0x9F,0x24,0x11,0x7C,0x4B,0x1F,0xE6,
	0x49,0x28,0x66,0x51,0xEC,0xE4,0x5B,0x3D,0xC2,0x00,0x7C,0xB8,0xA1,0x63,0xBF,0x05,
	0x98,0xDA,0x48,0x36,0x1C,0x55,0xD3,0x9A,0x69,0x16,0x3F,0xA8,0xFD,0x24,0xCF,0x5F,
	0x83,0x65,0x5D,0x23,0xDC,0xA3,0xAD,0x96,0x1C,0x62,0xF3,0x56,0x20,0x85,0x52,0xBB,
	0x9E,0xD5,0x29,0x07,0x70,0x96,0x96,0x6D,0x67,0x0C,0x35,0x4E,0x4A,0xBC,0x98,0x04,
	0xF1,0x74,0x6C,0x08,0xCA,0x23,0x73,0x27,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF
};

static void bn_var_from_be(uint32_t *a, int limbs, const uint8_t *be)
{
	int total_bytes = limbs * 4;

	for (int i = 0; i < limbs; i++) {
		int off = total_bytes - (i + 1) * 4;
		a[i] = ((uint32_t)be[off] << 24) |
		       ((uint32_t)be[off + 1] << 16) |
		       ((uint32_t)be[off + 2] << 8) |
		       (uint32_t)be[off + 3];
	}
}

static void bn_var_to_be(const uint32_t *a, int limbs, uint8_t *be)
{
	int total_bytes = limbs * 4;

	for (int i = 0; i < limbs; i++) {
		int off = total_bytes - (i + 1) * 4;
		be[off]     = (uint8_t)(a[i] >> 24);
		be[off + 1] = (uint8_t)(a[i] >> 16);
		be[off + 2] = (uint8_t)(a[i] >> 8);
		be[off + 3] = (uint8_t)a[i];
	}
}

static int bn_cmp(const uint32_t *a, const uint32_t *b, int n)
{
	for (int i = n - 1; i >= 0; i--) {
		if (a[i] > b[i])
			return 1;
		if (a[i] < b[i])
			return -1;
	}
	return 0;
}

static void bn_sub_in_place(uint32_t *a, const uint32_t *b, int n)
{
	uint64_t borrow = 0;

	for (int i = 0; i < n; i++) {
		uint64_t ai = a[i];
		uint64_t bi = (uint64_t)b[i] + borrow;
		if (ai >= bi) {
			a[i] = (uint32_t)(ai - bi);
			borrow = 0;
		} else {
			a[i] = (uint32_t)((1ULL << 32) + ai - bi);
			borrow = 1;
		}
	}
}

/* Compute (a * b) mod m for `limbs`-limb numbers (`limbs <= BN_MAX_LIMBS`) */
static void bn_var_mul_mod(uint32_t *out,
			   const uint32_t *a,
			   const uint32_t *b,
			   const uint32_t *m,
			   int limbs)
{
	uint32_t prod[BN_MAX_LIMBS * 2];
	uint32_t rem[BN_MAX_LIMBS + 1];
	uint32_t m_ext[BN_MAX_LIMBS + 1];

	memset(prod, 0, (size_t)(limbs * 2) * sizeof(uint32_t));
	for (int i = 0; i < limbs; i++) {
		uint64_t carry = 0;
		for (int j = 0; j < limbs; j++) {
			uint64_t cur = (uint64_t)prod[i + j] +
				       (uint64_t)a[i] * (uint64_t)b[j] + carry;
			prod[i + j] = (uint32_t)cur;
			carry = cur >> 32;
		}
		prod[i + limbs] = (uint32_t)carry;
	}

	/* Load top half prod[limbs..2*limbs-1]; note: if a,b < m and m has MSB set, top half < m */
	memcpy(rem, prod + limbs, (size_t)limbs * sizeof(uint32_t));
	rem[limbs] = 0;
	memcpy(m_ext, m, (size_t)limbs * sizeof(uint32_t));
	m_ext[limbs] = 0;
	while (bn_cmp(rem, m_ext, limbs + 1) >= 0)
		bn_sub_in_place(rem, m_ext, limbs + 1);

	for (int bit = limbs * 32 - 1; bit >= 0; bit--) {
		uint32_t in_bit = (prod[bit >> 5] >> (bit & 31)) & 1U;
		for (int k = limbs; k > 0; k--)
			rem[k] = (rem[k] << 1) | (rem[k - 1] >> 31);
		rem[0] = (rem[0] << 1) | in_bit;
		if (bn_cmp(rem, m_ext, limbs + 1) >= 0)
			bn_sub_in_place(rem, m_ext, limbs + 1);
	}

	memcpy(out, rem, (size_t)limbs * sizeof(uint32_t));
	zm_memzero_explicit(prod, sizeof(prod));
	zm_memzero_explicit(rem, sizeof(rem));
}

static void bn_var_modexp(uint32_t *out,
			  const uint32_t *base,
			  const uint8_t *exp_be,
			  size_t exp_len,
			  const uint32_t *mod_m,
			  int limbs)
{
	uint32_t res[BN_MAX_LIMBS], cur[BN_MAX_LIMBS];

	memset(res, 0, (size_t)limbs * sizeof(uint32_t));
	res[0] = 1U;
	memcpy(cur, base, (size_t)limbs * sizeof(uint32_t));

	for (int byte_i = (int)exp_len - 1; byte_i >= 0; byte_i--) {
		uint8_t b = exp_be[byte_i];
		for (int bit = 0; bit < 8; bit++) {
			if ((b >> bit) & 1U)
				bn_var_mul_mod(res, res, cur, mod_m, limbs);
			bn_var_mul_mod(cur, cur, cur, mod_m, limbs);
		}
	}

	memcpy(out, res, (size_t)limbs * sizeof(uint32_t));
	zm_memzero_explicit(res, sizeof(res));
	zm_memzero_explicit(cur, sizeof(cur));
}

int zm_dh1536_keypair(uint8_t priv[ZM_DH1536_PRIV_LEN],
		      uint8_t pub[ZM_DH1536_PUB_LEN])
{
	uint32_t mod_p[BN_LIMBS], g[BN_LIMBS], pk[BN_LIMBS];
	int rc = zm_csprng(priv, ZM_DH1536_PRIV_LEN);

	if (rc < 0)
		return rc;
	/* Ensure >= 255-bit entropy and non-even non-zero exponent */
	priv[0] |= 0x80U;
	priv[ZM_DH1536_PRIV_LEN - 1] |= 0x01U;

	bn_var_from_be(mod_p, BN_LIMBS, DH1536_P_BE);
	memset(g, 0, sizeof(g));
	g[0] = 2U;
	bn_var_modexp(pk, g, priv, ZM_DH1536_PRIV_LEN, mod_p, BN_LIMBS);
	bn_var_to_be(pk, BN_LIMBS, pub);
	zm_memzero_explicit(pk, sizeof(pk));
	return 0;
}

int zm_dh1536_shared_sha256(const uint8_t peer_pub[ZM_DH1536_PUB_LEN],
			    const uint8_t priv[ZM_DH1536_PRIV_LEN],
			    uint8_t dhkey_out[ZM_SHA256_LEN])
{
	uint32_t mod_p[BN_LIMBS], p_minus_1[BN_LIMBS], one[BN_LIMBS];
	uint32_t peer_bn[BN_LIMBS], shared_bn[BN_LIMBS];
	uint8_t shared_be[ZM_DH1536_PUB_LEN];

	bn_var_from_be(mod_p, BN_LIMBS, DH1536_P_BE);
	memcpy(p_minus_1, mod_p, sizeof(p_minus_1));
	p_minus_1[0] -= 1U; /* P ends with 0xFFFFFFFF, so no borrow */
	memset(one, 0, sizeof(one));
	one[0] = 1U;

	bn_var_from_be(peer_bn, BN_LIMBS, peer_pub);
	/* Strict small-subgroup guard (D-029): require 1 < peer_pub < P - 1 */
	if (bn_cmp(peer_bn, one, BN_LIMBS) <= 0 ||
	    bn_cmp(peer_bn, p_minus_1, BN_LIMBS) >= 0)
		return -EINVAL;

	bn_var_modexp(shared_bn, peer_bn, priv, ZM_DH1536_PRIV_LEN, mod_p, BN_LIMBS);
	bn_var_to_be(shared_bn, BN_LIMBS, shared_be);
	zm_sha256(shared_be, sizeof(shared_be), dhkey_out);

	zm_memzero_explicit(shared_bn, sizeof(shared_bn));
	zm_memzero_explicit(shared_be, sizeof(shared_be));
	return 0;
}

/*
 * WSC 2.0 Section 6.4 Key Derivation Function (D-030):
 *   KDK = HMAC-SHA256(DHKey, N1 || EnrolleeMAC || N2)
 *   PRF(KDK, "Wi-Fi Easy and Secure Key Derivation", 640):
 *     Block_i = HMAC-SHA256(KDK, be32(i) || label(36B) || be32(640))  for i=1..3
 *   AuthKey    = Output[0..31]  (32 bytes)
 *   KeyWrapKey = Output[32..47] (16 bytes)
 */
void zm_wsc_derive_keys(const uint8_t dhkey[ZM_SHA256_LEN],
			const uint8_t n1[16],
			const uint8_t enrollee_mac[6],
			const uint8_t n2[16],
			uint8_t auth_key[32],
			uint8_t key_wrap_key[16])
{
	static const char label[] = "Wi-Fi Easy and Secure Key Derivation";
	uint8_t kdk_in[38], kdk[32], prf_in[4 + 36 + 4], out_buf[96];

	memcpy(kdk_in, n1, 16);
	memcpy(kdk_in + 16, enrollee_mac, 6);
	memcpy(kdk_in + 22, n2, 16);
	zm_hmac_sha256(dhkey, 32, kdk_in, sizeof(kdk_in), kdk);

	memcpy(prf_in + 4, label, 36);
	prf_in[40] = 0x00; prf_in[41] = 0x00; prf_in[42] = 0x02; prf_in[43] = 0x80; /* 640 */

	for (uint32_t i = 1; i <= 3; i++) {
		prf_in[0] = 0x00;
		prf_in[1] = 0x00;
		prf_in[2] = 0x00;
		prf_in[3] = (uint8_t)i;
		zm_hmac_sha256(kdk, 32, prf_in, sizeof(prf_in), out_buf + (i - 1) * 32);
	}

	memcpy(auth_key, out_buf, 32);
	memcpy(key_wrap_key, out_buf + 32, 16);

	zm_memzero_explicit(kdk_in, sizeof(kdk_in));
	zm_memzero_explicit(kdk, sizeof(kdk));
	zm_memzero_explicit(out_buf, sizeof(out_buf));
}

/*
 * WSC 2.0 Section 6.2 & 7.2 PushButton PIN ("00000000") PSK1/PSK2 & E-Hash/R-Hash:
 *   PSK1 = PSK2 = First128Bits(HMAC-SHA256(AuthKey, "0000"))
 *   Hash = HMAC-SHA256(AuthKey, SecretNonce(16B) || PSK(16B) || PKe(192B) || PKr(192B))
 */
void zm_wsc_derive_psk12_pbc(const uint8_t auth_key[32],
			     uint8_t psk1[16],
			     uint8_t psk2[16])
{
	uint8_t full[ZM_SHA256_LEN];

	zm_hmac_sha256(auth_key, 32, (const uint8_t *)"0000", 4, full);
	memcpy(psk1, full, 16);
	memcpy(psk2, full, 16);
	zm_memzero_explicit(full, sizeof(full));
}

void zm_wsc_secret_hash(const uint8_t auth_key[32],
			const uint8_t snonce[16],
			const uint8_t psk[16],
			const uint8_t pke[ZM_DH1536_PUB_LEN],
			const uint8_t pkr[ZM_DH1536_PUB_LEN],
			uint8_t hash_out[32])
{
	uint8_t msg[16 + 16 + ZM_DH1536_PUB_LEN + ZM_DH1536_PUB_LEN];

	memcpy(msg, snonce, 16);
	memcpy(msg + 16, psk, 16);
	memcpy(msg + 32, pke, ZM_DH1536_PUB_LEN);
	memcpy(msg + 32 + ZM_DH1536_PUB_LEN, pkr, ZM_DH1536_PUB_LEN);
	zm_hmac_sha256(auth_key, 32, msg, sizeof(msg), hash_out);
	zm_memzero_explicit(msg, sizeof(msg));
}

/* -------- Clean-Room RFC 8017 RSAES-PKCS1-v1_5 Public-Key Encryption -------- */

int zm_rsa_raw_modexp(const uint8_t *mod_n, size_t mod_len,
		      const uint8_t *exp_be, size_t exp_len,
		      const uint8_t *in_block, uint8_t *out_block)
{
	uint32_t n_bn[BN_MAX_LIMBS], m_bn[BN_MAX_LIMBS], c_bn[BN_MAX_LIMBS];
	int limbs;

	if (!mod_n || !exp_be || !in_block || !out_block)
		return -EINVAL;
	if (mod_len < ZM_RSA_MIN_BYTES || mod_len > ZM_RSA_MAX_BYTES ||
	    (mod_len & 3U) != 0 || exp_len == 0 || exp_len > ZM_RSA_MAX_BYTES)
		return -EINVAL;
	if ((mod_n[0] & 0x80U) == 0 || (mod_n[mod_len - 1U] & 1U) == 0)
		return -EINVAL;

	limbs = (int)(mod_len / 4U);
	bn_var_from_be(n_bn, limbs, mod_n);
	bn_var_from_be(m_bn, limbs, in_block);
	if (bn_cmp(m_bn, n_bn, limbs) >= 0)
		return -EINVAL;

	bn_var_modexp(c_bn, m_bn, exp_be, exp_len, n_bn, limbs);
	bn_var_to_be(c_bn, limbs, out_block);
	zm_memzero_explicit(m_bn, sizeof(m_bn));
	zm_memzero_explicit(c_bn, sizeof(c_bn));
	return 0;
}

int zm_rsa_pkcs1_v15_pub_encrypt(const uint8_t *mod_n, size_t mod_len,
				 uint32_t pub_exp,
				 const uint8_t *plain, size_t plain_len,
				 uint8_t *out, size_t out_cap, size_t *out_len)
{
	uint8_t em[ZM_RSA_MAX_BYTES], exp_be[4];
	size_t max_chunk, off = 0, out_off = 0;

	if (!mod_n || !out || !out_len || (!plain && plain_len > 0))
		return -EINVAL;
	if (mod_len < ZM_RSA_MIN_BYTES || mod_len > ZM_RSA_MAX_BYTES ||
	    (mod_len & 3U) != 0 || (mod_n[0] & 0x80U) == 0 ||
	    (mod_n[mod_len - 1U] & 1U) == 0)
		return -EINVAL;

	if (pub_exp == 0)
		pub_exp = 65537U;
	if (pub_exp < 3U || (pub_exp & 1U) == 0)
		return -EINVAL;

	exp_be[0] = (uint8_t)(pub_exp >> 24);
	exp_be[1] = (uint8_t)(pub_exp >> 16);
	exp_be[2] = (uint8_t)(pub_exp >> 8);
	exp_be[3] = (uint8_t)pub_exp;

	max_chunk = mod_len - 11U;
	size_t blocks = (plain_len == 0) ? 1U : ((plain_len + max_chunk - 1U) / max_chunk);
	if (blocks * mod_len > out_cap)
		return -ENOSPC;

	do {
		size_t chunk = (plain_len - off > max_chunk) ? max_chunk : (plain_len - off);
		size_t ps_len = mod_len - 3U - chunk;

		em[0] = 0x00U;
		em[1] = 0x02U;
		int rc = zm_csprng(em + 2U, ps_len);
		if (rc < 0) {
			zm_memzero_explicit(em, sizeof(em));
			return rc;
		}
		for (size_t i = 0; i < ps_len; i++) {
			while (em[2U + i] == 0x00U) {
				rc = zm_csprng(&em[2U + i], 1U);
				if (rc < 0) {
					zm_memzero_explicit(em, sizeof(em));
					return rc;
				}
			}
		}
		em[2U + ps_len] = 0x00U;
		if (chunk > 0)
			memcpy(em + 3U + ps_len, plain + off, chunk);

		rc = zm_rsa_raw_modexp(mod_n, mod_len, exp_be, sizeof(exp_be),
				       em, out + out_off);
		if (rc < 0) {
			zm_memzero_explicit(em, sizeof(em));
			return rc;
		}
		out_off += mod_len;
		off += chunk;
	} while (off < plain_len);

	zm_memzero_explicit(em, sizeof(em));
	*out_len = out_off;
	return 0;
}

uint32_t zm_crc32(const uint8_t *data, size_t len)
{
	uint32_t crc = 0xFFFFFFFFU;

	for (size_t i = 0; i < len; i++) {
		crc ^= (uint32_t)data[i];
		for (int b = 0; b < 8; b++)
			crc = (crc & 1U) ? ((crc >> 1) ^ 0xEDB88320U) : (crc >> 1);
	}
	return ~crc;
}

static inline uint32_t md5_rotl(uint32_t x, unsigned int s)
{
	return (x << s) | (x >> (32U - s));
}

static void md5_transform(uint32_t st[4], const uint8_t blk[64])
{
	static const uint32_t k[64] = {
		0xd76aa478U, 0xe8c7b756U, 0x242070dbU, 0xc1bdceeeU,
		0xf57c0fafU, 0x4787c62aU, 0xa8304613U, 0xfd469501U,
		0x698098d8U, 0x8b44f7afU, 0xffff5bb1U, 0x895cd7beU,
		0x6b901122U, 0xfd987193U, 0xa679438eU, 0x49b40821U,
		0xf61e2562U, 0xc040b340U, 0x265e5a51U, 0xe9b6c7aaU,
		0xd62f105dU, 0x02441453U, 0xd8a1e681U, 0xe7d3fbc8U,
		0x21e1cde6U, 0xc33707d6U, 0xf4d50d87U, 0x455a14edU,
		0xa9e3e905U, 0xfcefa3f8U, 0x676f02d9U, 0x8d2a4c8aU,
		0xfffa3942U, 0x8771f681U, 0x6d9d6122U, 0xfde5380cU,
		0xa4beea44U, 0x4bdecfa9U, 0xf6bb4b60U, 0xbebfbc70U,
		0x289b7ec6U, 0xeaa127faU, 0xd4ef3085U, 0x04881d05U,
		0xd9d4d039U, 0xe6db99e5U, 0x1fa27cf8U, 0xc4ac5665U,
		0xf4292244U, 0x432aff97U, 0xab9423a7U, 0xfc93a039U,
		0x655b59c3U, 0x8f0ccc92U, 0xffeff47dU, 0x85845dd1U,
		0x6fa87e4fU, 0xfe2ce6e0U, 0xa3014314U, 0x4e0811a1U,
		0xf7537e82U, 0xbd3af235U, 0x2ad7d2bbU, 0xeb86d391U
	};
	static const uint8_t s[64] = {
		7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
		5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20,
		4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
		6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21
	};
	uint32_t m[16];
	uint32_t a = st[0], b = st[1], c = st[2], d = st[3];

	for (unsigned int i = 0; i < 16U; i++) {
		m[i] = (uint32_t)blk[i * 4U] |
		       ((uint32_t)blk[i * 4U + 1U] << 8) |
		       ((uint32_t)blk[i * 4U + 2U] << 16) |
		       ((uint32_t)blk[i * 4U + 3U] << 24);
	}
	for (unsigned int i = 0; i < 64U; i++) {
		uint32_t f, g;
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
		uint32_t tmp = d;
		d = c;
		c = b;
		b = b + md5_rotl(a + f + k[i] + m[g], s[i]);
		a = tmp;
	}
	st[0] += a;
	st[1] += b;
	st[2] += c;
	st[3] += d;
}

void zm_md5(const uint8_t *data, size_t len, uint8_t out[16])
{
	uint32_t st[4] = { 0x67452301U, 0xefcdab89U, 0x98badcfeU, 0x10325476U };
	uint8_t blk[64];
	size_t off = 0;

	while (off + 64U <= len) {
		md5_transform(st, data + off);
		off += 64U;
	}
	size_t rem = len - off;
	memset(blk, 0, sizeof(blk));
	if (rem > 0)
		memcpy(blk, data + off, rem);
	blk[rem] = 0x80U;
	if (rem >= 56U) {
		md5_transform(st, blk);
		memset(blk, 0, sizeof(blk));
	}
	uint64_t bits = (uint64_t)len * 8ULL;
	for (unsigned int i = 0; i < 8U; i++)
		blk[56U + i] = (uint8_t)(bits >> (i * 8U));
	md5_transform(st, blk);

	for (unsigned int i = 0; i < 4U; i++) {
		out[i * 4U]      = (uint8_t)(st[i]);
		out[i * 4U + 1U] = (uint8_t)(st[i] >> 8);
		out[i * 4U + 2U] = (uint8_t)(st[i] >> 16);
		out[i * 4U + 3U] = (uint8_t)(st[i] >> 24);
	}
}

struct zm_lzma_rc {
	uint8_t *out;
	size_t cap;
	size_t pos;
	uint64_t low;
	uint32_t range;
	uint32_t cache_size;
	uint8_t cache;
	bool overflow;
};

static void lzma_rc_shift_low(struct zm_lzma_rc *rc)
{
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

static void lzma_rc_bit(struct zm_lzma_rc *rc, uint16_t *prob, unsigned int bit)
{
	uint32_t bound = (rc->range >> 11) * (uint32_t)(*prob);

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

/*
 * Clean-room standalone LZMA1 (.lzma FORMAT_ALONE) literal range encoder.
 * Uses lc=0, lp=0, pb=0 (props=0x00, dict=4096B) so state remains 0 across
 * all literals and decoder probability table stays tiny (5,228B <= 32KiB).
 */
int zm_lzma1_compress(const uint8_t *in, size_t in_len,
		      uint8_t *out, size_t out_cap, size_t *out_len)
{
	if (!in || !out || !out_len || out_cap < 18U)
		return -EINVAL;

	/* Standard 13-byte .lzma header: props(1) + dict_le32(4) + size_le64(8) */
	out[0] = 0x00U; /* lc=0, lp=0, pb=0 */
	out[1] = 0x00U; out[2] = 0x10U; out[3] = 0x00U; out[4] = 0x00U; /* 4096B */
	uint64_t ulen = (uint64_t)in_len;
	for (unsigned int i = 0; i < 8U; i++)
		out[5U + i] = (uint8_t)(ulen >> (i * 8U));

	struct zm_lzma_rc rc = {
		.out = out,
		.cap = out_cap,
		.pos = 13U,
		.low = 0ULL,
		.range = 0xFFFFFFFFU,
		.cache_size = 1U,
		.cache = 0U,
		.overflow = false
	};
	uint16_t is_match0 = 1024U;
	uint16_t lit_probs[256];

	for (unsigned int i = 0; i < 256U; i++)
		lit_probs[i] = 1024U;

	for (size_t i = 0; i < in_len; i++) {
		uint8_t b = in[i];
		unsigned int sym = 1U;
		lzma_rc_bit(&rc, &is_match0, 0U);
		for (int bit_idx = 7; bit_idx >= 0; bit_idx--) {
			unsigned int bit = (b >> bit_idx) & 1U;
			lzma_rc_bit(&rc, &lit_probs[sym], bit);
			sym = (sym << 1) | bit;
		}
		if (rc.overflow)
			return -ENOSPC;
	}
	for (int i = 0; i < 5; i++)
		lzma_rc_shift_low(&rc);
	if (rc.overflow)
		return -ENOSPC;

	*out_len = rc.pos;
	return 0;
}

/* ---------------- RFC 3174 SHA-1 & RFC 2104 HMAC-SHA1 ---------------- */

static inline uint32_t rol32(uint32_t v, unsigned int n)
{
	return (v << n) | (v >> (32U - n));
}

static void sha1_transform(uint32_t st[5], const uint8_t blk[64])
{
	uint32_t w[80];
	for (int i = 0; i < 16; i++)
		w[i] = ((uint32_t)blk[i * 4] << 24) |
		       ((uint32_t)blk[i * 4 + 1] << 16) |
		       ((uint32_t)blk[i * 4 + 2] << 8) |
		       (uint32_t)blk[i * 4 + 3];
	for (int i = 16; i < 80; i++)
		w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1U);

	uint32_t a = st[0], b = st[1], c = st[2], d = st[3], e = st[4];
	for (int i = 0; i < 80; i++) {
		uint32_t f, k;
		if (i < 20) {
			f = (b & c) | ((~b) & d);
			k = 0x5a827999U;
		} else if (i < 40) {
			f = b ^ c ^ d;
			k = 0x6ed9eba1U;
		} else if (i < 60) {
			f = (b & c) | (b & d) | (c & d);
			k = 0x8f1bbcdcU;
		} else {
			f = b ^ c ^ d;
			k = 0xca62c1d6U;
		}
		uint32_t tmp = rol32(a, 5U) + f + e + k + w[i];
		e = d;
		d = c;
		c = rol32(b, 30U);
		b = a;
		a = tmp;
	}
	st[0] += a;
	st[1] += b;
	st[2] += c;
	st[3] += d;
	st[4] += e;
}

struct zm_sha1_ctx {
	uint32_t st[5];
	uint64_t total_len;
	uint8_t buf[64];
	size_t buf_len;
};

static void sha1_init(struct zm_sha1_ctx *c)
{
	c->st[0] = 0x67452301U;
	c->st[1] = 0xefcdab89U;
	c->st[2] = 0x98badcfeU;
	c->st[3] = 0x10325476U;
	c->st[4] = 0xc3d2e1f0U;
	c->total_len = 0;
	c->buf_len = 0;
}

static void sha1_update(struct zm_sha1_ctx *c, const uint8_t *data, size_t len)
{
	if (len == 0)
		return;
	c->total_len += len;
	if (c->buf_len > 0) {
		size_t take = 64U - c->buf_len;
		if (take > len)
			take = len;
		memcpy(c->buf + c->buf_len, data, take);
		c->buf_len += take;
		data += take;
		len -= take;
		if (c->buf_len == 64U) {
			sha1_transform(c->st, c->buf);
			c->buf_len = 0;
		}
	}
	while (len >= 64U) {
		sha1_transform(c->st, data);
		data += 64U;
		len -= 64U;
	}
	if (len > 0) {
		memcpy(c->buf, data, len);
		c->buf_len = len;
	}
}

static void sha1_final(struct zm_sha1_ctx *c, uint8_t out[20])
{
	uint64_t bits = c->total_len * 8U;
	uint8_t pad = 0x80U;
	uint8_t zero = 0x00U;
	uint8_t len_be[8];

	for (int i = 0; i < 8; i++)
		len_be[i] = (uint8_t)(bits >> (56 - i * 8));
	sha1_update(c, &pad, 1U);
	while (c->buf_len != 56U)
		sha1_update(c, &zero, 1U);
	sha1_update(c, len_be, 8U);

	for (int i = 0; i < 5; i++) {
		out[i * 4]     = (uint8_t)(c->st[i] >> 24);
		out[i * 4 + 1] = (uint8_t)(c->st[i] >> 16);
		out[i * 4 + 2] = (uint8_t)(c->st[i] >> 8);
		out[i * 4 + 3] = (uint8_t)(c->st[i] & 0xffU);
	}
	zm_memzero_explicit(c, sizeof(*c));
}

void zm_sha1(const uint8_t *data, size_t len, uint8_t out[20])
{
	struct zm_sha1_ctx c;
	sha1_init(&c);
	sha1_update(&c, data, len);
	sha1_final(&c, out);
}

void zm_hmac_sha1(const uint8_t *key, size_t klen,
		  const uint8_t *msg, size_t mlen,
		  uint8_t out[20])
{
	struct zm_sha1_ctx c;
	uint8_t kbuf[64], ipad[64], opad[64], inner[20];

	memset(kbuf, 0, sizeof(kbuf));
	if (klen > 64U)
		zm_sha1(key, klen, kbuf);
	else if (klen > 0)
		memcpy(kbuf, key, klen);

	for (size_t i = 0; i < 64U; i++) {
		ipad[i] = kbuf[i] ^ 0x36U;
		opad[i] = kbuf[i] ^ 0x5cU;
	}

	sha1_init(&c);
	sha1_update(&c, ipad, 64U);
	sha1_update(&c, msg, mlen);
	sha1_final(&c, inner);

	sha1_init(&c);
	sha1_update(&c, opad, 64U);
	sha1_update(&c, inner, 20U);
	sha1_final(&c, out);

	zm_memzero_explicit(kbuf, sizeof(kbuf));
	zm_memzero_explicit(ipad, sizeof(ipad));
	zm_memzero_explicit(opad, sizeof(opad));
	zm_memzero_explicit(inner, sizeof(inner));
}

void zm_pbkdf2_hmac_sha1(const uint8_t *pass, size_t pass_len,
			 const uint8_t *salt, size_t salt_len,
			 uint32_t iterations, uint8_t *out, size_t out_len)
{
	uint8_t u[20], t[20], sbuf[128];
	size_t off = 0;

	if (salt_len + 4U > sizeof(sbuf) || iterations == 0)
		return;
	if (salt_len > 0)
		memcpy(sbuf, salt, salt_len);

	for (uint32_t blk = 1U; off < out_len; blk++) {
		sbuf[salt_len]     = (uint8_t)(blk >> 24);
		sbuf[salt_len + 1] = (uint8_t)(blk >> 16);
		sbuf[salt_len + 2] = (uint8_t)(blk >> 8);
		sbuf[salt_len + 3] = (uint8_t)(blk & 0xffU);
		zm_hmac_sha1(pass, pass_len, sbuf, salt_len + 4U, u);
		memcpy(t, u, 20U);
		for (uint32_t it = 1U; it < iterations; it++) {
			zm_hmac_sha1(pass, pass_len, u, 20U, u);
			for (int j = 0; j < 20; j++)
				t[j] ^= u[j];
		}
		size_t take = out_len - off;
		if (take > 20U)
			take = 20U;
		memcpy(out + off, t, take);
		off += take;
	}
	zm_memzero_explicit(u, sizeof(u));
	zm_memzero_explicit(t, sizeof(t));
	zm_memzero_explicit(sbuf, sizeof(sbuf));
}

/* ---------------- RFC 3610 AES-128-CCM ---------------- */

static void ccm_compute_mac(const uint8_t rk[176],
			    const uint8_t *nonce, size_t nonce_len,
			    const uint8_t *aad, size_t aad_len,
			    const uint8_t *plain, size_t plain_len,
			    size_t tag_len, uint8_t mac_out[16])
{
	uint8_t blk[16];
	size_t L = 15U - nonce_len;

	memset(blk, 0, sizeof(blk));
	blk[0] = (uint8_t)((aad_len > 0 ? 0x40U : 0x00U) |
			   (((tag_len - 2U) / 2U) << 3) |
			   (L - 1U));
	memcpy(blk + 1U, nonce, nonce_len);
	size_t rem_len = plain_len;
	for (size_t i = 0; i < L && i < sizeof(size_t); i++) {
		blk[15U - i] = (uint8_t)(rem_len & 0xffU);
		rem_len >>= 8;
	}
	aes128_enc_block(rk, blk);

	if (aad_len > 0) {
		uint8_t ablk[16];
		size_t pos = 0, aoff = 0;
		memset(ablk, 0, sizeof(ablk));
		ablk[0] = (uint8_t)((aad_len >> 8) & 0xffU);
		ablk[1] = (uint8_t)(aad_len & 0xffU);
		pos = 2U;
		while (aoff < aad_len) {
			size_t take = aad_len - aoff;
			if (take > 16U - pos)
				take = 16U - pos;
			memcpy(ablk + pos, aad + aoff, take);
			aoff += take;
			pos += take;
			if (pos == 16U || aoff == aad_len) {
				for (int i = 0; i < 16; i++)
					blk[i] ^= ablk[i];
				aes128_enc_block(rk, blk);
				memset(ablk, 0, sizeof(ablk));
				pos = 0;
			}
		}
	}

	for (size_t off = 0; off < plain_len; off += 16U) {
		size_t chunk = plain_len - off;
		if (chunk > 16U)
			chunk = 16U;
		for (size_t i = 0; i < chunk; i++)
			blk[i] ^= plain[off + i];
		aes128_enc_block(rk, blk);
	}
	memcpy(mac_out, blk, 16);
}

static void ccm_ctr_crypt(const uint8_t rk[176],
			  const uint8_t *nonce, size_t nonce_len,
			  const uint8_t *in, uint8_t *out, size_t len,
			  uint8_t s0_out[16])
{
	uint8_t ctr[16], ks[16];
	size_t L = 15U - nonce_len;

	memset(ctr, 0, sizeof(ctr));
	ctr[0] = (uint8_t)(L - 1U);
	memcpy(ctr + 1U, nonce, nonce_len);

	memcpy(s0_out, ctr, 16);
	aes128_enc_block(rk, s0_out);

	uint32_t idx = 1U;
	for (size_t off = 0; off < len; off += 16U, idx++) {
		memset(ctr + 1U + nonce_len, 0, L);
		uint32_t v = idx;
		for (size_t i = 0; i < L && i < 4U; i++) {
			ctr[15U - i] = (uint8_t)(v & 0xffU);
			v >>= 8;
		}
		memcpy(ks, ctr, 16);
		aes128_enc_block(rk, ks);
		size_t chunk = len - off;
		if (chunk > 16U)
			chunk = 16U;
		for (size_t i = 0; i < chunk; i++)
			out[off + i] = in[off + i] ^ ks[i];
	}
	zm_memzero_explicit(ks, sizeof(ks));
}

int zm_aes128_ccm_encrypt(const uint8_t key[16],
			  const uint8_t *nonce, size_t nonce_len,
			  const uint8_t *aad, size_t aad_len,
			  const uint8_t *plain, size_t plain_len,
			  size_t tag_len,
			  uint8_t *out, size_t out_cap, size_t *out_len)
{
	uint8_t rk[176], mac[16], s0[16];

	if (!key || !nonce || !out || !out_len ||
	    nonce_len < 7U || nonce_len > 13U ||
	    tag_len < 4U || tag_len > 16U || (tag_len & 1U) != 0 ||
	    aad_len >= 0xff00U || plain_len + tag_len > out_cap)
		return -EINVAL;

	aes128_expand_key(key, rk);
	ccm_compute_mac(rk, nonce, nonce_len, aad, aad_len, plain, plain_len, tag_len, mac);
	ccm_ctr_crypt(rk, nonce, nonce_len, plain, out, plain_len, s0);
	for (size_t i = 0; i < tag_len; i++)
		out[plain_len + i] = mac[i] ^ s0[i];

	*out_len = plain_len + tag_len;
	zm_memzero_explicit(rk, sizeof(rk));
	zm_memzero_explicit(mac, sizeof(mac));
	zm_memzero_explicit(s0, sizeof(s0));
	return 0;
}

int zm_aes128_ccm_decrypt(const uint8_t key[16],
			  const uint8_t *nonce, size_t nonce_len,
			  const uint8_t *aad, size_t aad_len,
			  const uint8_t *cipher_tag, size_t cipher_tag_len,
			  size_t tag_len,
			  uint8_t *out, size_t out_cap, size_t *out_len)
{
	uint8_t rk[176], mac[16], s0[16], exp_tag[16];

	if (!key || !nonce || !cipher_tag || !out || !out_len ||
	    nonce_len < 7U || nonce_len > 13U ||
	    tag_len < 4U || tag_len > 16U || (tag_len & 1U) != 0 ||
	    aad_len >= 0xff00U || cipher_tag_len < tag_len)
		return -EINVAL;

	size_t plain_len = cipher_tag_len - tag_len;
	if (plain_len > out_cap)
		return -ENOSPC;

	aes128_expand_key(key, rk);
	ccm_ctr_crypt(rk, nonce, nonce_len, cipher_tag, out, plain_len, s0);
	ccm_compute_mac(rk, nonce, nonce_len, aad, aad_len, out, plain_len, tag_len, mac);
	for (size_t i = 0; i < tag_len; i++)
		exp_tag[i] = mac[i] ^ s0[i];

	bool ok = zm_const_time_eq(exp_tag, cipher_tag + plain_len, tag_len);
	zm_memzero_explicit(rk, sizeof(rk));
	zm_memzero_explicit(mac, sizeof(mac));
	zm_memzero_explicit(s0, sizeof(s0));
	zm_memzero_explicit(exp_tag, sizeof(exp_tag));
	if (!ok) {
		zm_memzero_explicit(out, plain_len);
		return -EBADMSG;
	}
	*out_len = plain_len;
	return 0;
}
