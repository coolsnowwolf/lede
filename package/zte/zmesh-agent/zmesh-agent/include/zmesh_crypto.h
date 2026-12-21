/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmesh_crypto.h — Zero-dependency POSIX C11 cryptography primitives
 * Shared between controller (zmeshd / zmeshd-ir) and micro-agent (zmesh-agent).
 *
 * Includes:
 *  - Constant-time compare & explicit secret zeroization
 *  - SHA-256 & HMAC-SHA256 (oneshot & multi-span)
 *  - AES-128-CBC with PKCS#7 padding (WSC M2 credentials)
 *  - RFC 3526 MODP-1536 Diffie-Hellman & WFA WSC 2.0 KDF
 *  - /dev/urandom + monotonic clock CSPRNG
 */
#ifndef ZMESH_CRYPTO_H
#define ZMESH_CRYPTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ZMESH_HASH256_BYTES 32U
#define ZMESH_BLK128_BYTES  16U
#define ZMESH_MODP1536_LEN  192U

struct zmesh_hash256_state {
	uint32_t h[8];
	uint64_t total_bits;
	uint8_t  chunk[64];
};

struct zmesh_span {
	const void *ptr;
	size_t      n;
};

void zmesh_wipe_secret(void *buf, size_t n);
int  zmesh_consttime_eq(const void *lhs, const void *rhs, size_t n);

void zmesh_hash256_reset(struct zmesh_hash256_state *st);
void zmesh_hash256_feed(struct zmesh_hash256_state *st, const void *buf, size_t n);
void zmesh_hash256_finish(struct zmesh_hash256_state *st, uint8_t digest[ZMESH_HASH256_BYTES]);
void zmesh_hash256_oneshot(const void *buf, size_t n, uint8_t digest[ZMESH_HASH256_BYTES]);

void zmesh_mac256_oneshot(const void *k, size_t klen,
			  const void *msg, size_t mlen,
			  uint8_t tag[ZMESH_HASH256_BYTES]);

void zmesh_mac256_spans(const void *k, size_t klen,
			const struct zmesh_span *spans, size_t count,
			uint8_t tag[ZMESH_HASH256_BYTES]);

int zmesh_cbc128_seal_padded(const uint8_t key16[16],
			     const uint8_t iv16[16],
			     const uint8_t *in_buf, size_t in_len,
			     uint8_t *out_buf, size_t out_cap,
			     size_t *out_len);

int zmesh_cbc128_open_padded(const uint8_t key16[16],
			     const uint8_t iv16[16],
			     const uint8_t *in_buf, size_t in_len,
			     uint8_t *out_buf, size_t out_cap,
			     size_t *out_len);

int zmesh_dh1536_pubkey(const uint8_t secret192[ZMESH_MODP1536_LEN],
			uint8_t pub192[ZMESH_MODP1536_LEN]);

int zmesh_dh1536_shared(const uint8_t secret192[ZMESH_MODP1536_LEN],
			const uint8_t peer_pub192[ZMESH_MODP1536_LEN],
			uint8_t shared192[ZMESH_MODP1536_LEN]);

void zmesh_wsc_kdf_keys(const uint8_t dh_shared192[ZMESH_MODP1536_LEN],
			const uint8_t nonce_e16[16],
			const uint8_t mac_e6[6],
			const uint8_t nonce_r16[16],
			uint8_t auth_key32[32],
			uint8_t wrap_key16[16]);

void zmesh_rng_mix_seed(const void *seed_buf, size_t seed_len);
void zmesh_rng_bytes(void *dst, size_t n);

#ifdef __cplusplus
}
#endif

#endif /* ZMESH_CRYPTO_H */
