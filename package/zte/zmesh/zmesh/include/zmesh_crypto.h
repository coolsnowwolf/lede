/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmesh_crypto.h — Zero-dependency POSIX C11 cryptography primitives
 * Shared between controller (zmeshd / zmeshd-ir) and micro-agent (zmesh-agent).
 *
 * Includes:
 *  - Constant-time compare & explicit secret zeroization
 *  - IEEE 802.3 CRC-32
 *  - RFC 1321 MD5
 *  - FIPS 180-4 SHA-1, RFC 2104 HMAC-SHA1 (oneshot & multi-span), PBKDF2-HMAC-SHA1
 *  - SHA-256 & HMAC-SHA256 (oneshot & multi-span)
 *  - AES-128-CBC with PKCS#7 padding (WSC M2 credentials)
 *  - RFC 3610 AES-128-CCM AEAD
 *  - RFC 3526 MODP-1536 Diffie-Hellman & WFA WSC 2.0 KDF
 *  - Standalone LZMA1 (.lzma FORMAT_ALONE) literal range encoder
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

#define ZMESH_MD5_BYTES     16U
#define ZMESH_SHA1_BYTES    20U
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

uint32_t zmesh_crc32(const void *buf, size_t len);

/*
 * Raw reflected CRC-32 (polynomial 0xEDB88320) with caller-supplied initial
 * seed (0 for QMesh/AiMesh cfg_mnt 12-byte TLV headers) and NO initial/final
 * bitwise inversion (FG-ZIR-11).
 */
uint32_t zmesh_crc32_raw0(uint32_t seed, const void *buf, size_t len);

/* AES-256-ECB with PKCS#7 padding (32-byte key, zero IV; used by cfg_mnt) */
int zmesh_ecb256_seal_padded(const uint8_t key32[32],
			     const uint8_t *in_buf, size_t in_len,
			     uint8_t *out_buf, size_t out_cap,
			     size_t *out_len);

int zmesh_ecb256_open_padded(const uint8_t key32[32],
			     const uint8_t *in_buf, size_t in_len,
			     uint8_t *out_buf, size_t out_cap,
			     size_t *out_len);

/* Zero-dependency RSA-2048 (e = 65537) PKCS#1 v1.5 & X.509 SPKI PEM */
#define ZMESH_RSA2048_BYTES 256U

struct zmesh_rsa2048_key {
	uint8_t  n[ZMESH_RSA2048_BYTES]; /* Big-endian modulus N = p * q */
	uint8_t  d[ZMESH_RSA2048_BYTES]; /* Big-endian private exponent d */
	uint32_t e;                      /* Public exponent (65537) */
};

int zmesh_rsa2048_keygen(struct zmesh_rsa2048_key *kp);

int zmesh_rsa2048_export_spki_pem(const struct zmesh_rsa2048_key *kp,
				  char *pem_out, size_t pem_cap,
				  size_t *pem_len_out);

int zmesh_rsa2048_import_spki_pem(const char *pem, size_t pem_len,
				  uint8_t n_be256[ZMESH_RSA2048_BYTES],
				  uint32_t *e_out);

int zmesh_rsa2048_pub_encrypt_pkcs1(const uint8_t n_be256[ZMESH_RSA2048_BYTES],
				    uint32_t e,
				    const uint8_t *in_buf, size_t in_len,
				    uint8_t out256[ZMESH_RSA2048_BYTES]);

int zmesh_rsa2048_priv_decrypt_pkcs1(const struct zmesh_rsa2048_key *kp,
				     const uint8_t in256[ZMESH_RSA2048_BYTES],
				     uint8_t *out_buf, size_t out_cap,
				     size_t *out_len_out);

void zmesh_md5_oneshot(const void *buf, size_t len,
		       uint8_t digest[ZMESH_MD5_BYTES]);

void zmesh_sha1_oneshot(const void *buf, size_t len,
			uint8_t digest[ZMESH_SHA1_BYTES]);

void zmesh_hmac_sha1_spans(const void *k, size_t klen,
			   const struct zmesh_span *spans, size_t count,
			   uint8_t tag[ZMESH_SHA1_BYTES]);

void zmesh_hmac_sha1_oneshot(const void *k, size_t klen,
			     const void *msg, size_t mlen,
			     uint8_t tag[ZMESH_SHA1_BYTES]);

void zmesh_pbkdf2_hmac_sha1(const uint8_t *pwd, size_t pwd_len,
			    const uint8_t *salt, size_t salt_len,
			    uint32_t iterations,
			    uint8_t *dk, size_t dk_len);

int zmesh_aes128_ccm_encrypt(const uint8_t key16[16],
			     const uint8_t *nonce, size_t nonce_len,
			     const uint8_t *aad, size_t aad_len,
			     const uint8_t *pt, size_t pt_len,
			     uint8_t *ct_out, uint8_t *tag_out, size_t tag_len);

int zmesh_aes128_ccm_decrypt(const uint8_t key16[16],
			     const uint8_t *nonce, size_t nonce_len,
			     const uint8_t *aad, size_t aad_len,
			     const uint8_t *ct, size_t ct_len,
			     const uint8_t *tag, size_t tag_len,
			     uint8_t *pt_out);

/*
 * Standalone LZMA1 (.lzma FORMAT_ALONE) literal range encoder.
 * Writes a standard 13-byte .lzma header (props=0x00 [lc=0, lp=0, pb=0],
 * dict_size=4096 LE32, uncompressed_size=in_len LE64) followed by the
 * literal range-encoded bitstream (including 5-byte flush).
 * Returns output length (>= 18) on success, or 0 on invalid args / overflow.
 */
size_t zmesh_lzma1_compress(const uint8_t *in, size_t in_len,
			    uint8_t *out, size_t out_cap);

#ifdef __cplusplus
}
#endif

#endif /* ZMESH_CRYPTO_H */
