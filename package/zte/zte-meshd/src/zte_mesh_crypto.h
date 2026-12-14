/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef ZTE_MESH_CRYPTO_H
#define ZTE_MESH_CRYPTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ZM_DH1536_PUB_LEN	192
#define ZM_DH1536_PRIV_LEN	32
#define ZM_SHA256_LEN		32
#define ZM_AES128_BLOCK_LEN	16
#define ZM_RSA_MIN_BYTES	64
#define ZM_RSA_MAX_BYTES	256

struct zm_sha256_ctx {
	uint32_t state[8];
	uint64_t bitcount;
	uint8_t buffer[64];
};

void zm_memzero_explicit(void *p, size_t n);
bool zm_const_time_eq(const void *a, const void *b, size_t n);
bool zm_const_time_eq_hex64(const char *a, const char *b);
int zm_csprng(uint8_t *out, size_t len);

void zm_sha256_init(struct zm_sha256_ctx *c);
void zm_sha256_update(struct zm_sha256_ctx *c, const uint8_t *data, size_t len);
void zm_sha256_final(struct zm_sha256_ctx *c, uint8_t out[ZM_SHA256_LEN]);
void zm_sha256(const uint8_t *data, size_t len, uint8_t out[ZM_SHA256_LEN]);

void zm_hmac_sha256(const uint8_t *key, size_t klen,
		    const uint8_t *msg, size_t mlen,
		    uint8_t out[ZM_SHA256_LEN]);
void zm_hmac_sha256_2(const uint8_t *key, size_t klen,
		      const uint8_t *m1, size_t l1,
		      const uint8_t *m2, size_t l2,
		      uint8_t out[ZM_SHA256_LEN]);
void zm_hmac_sha256_hex(const char *key, const char *msg, char hex_out[65]);

/* AES-128-CBC with PKCS#7 padding */
int zm_aes128_cbc_encrypt_pkcs7(const uint8_t key[16], const uint8_t iv[16],
				const uint8_t *plain, size_t plain_len,
				uint8_t *out, size_t out_cap, size_t *out_len);
int zm_aes128_cbc_decrypt_pkcs7(const uint8_t key[16], const uint8_t iv[16],
				const uint8_t *cipher, size_t cipher_len,
				uint8_t *out, size_t out_cap, size_t *out_len);

/* RFC 3526 Group 2 (1536-bit MODP) Diffie-Hellman & WSC 2.0 KDF + M3..M8 PBC */
int zm_dh1536_keypair(uint8_t priv[ZM_DH1536_PRIV_LEN],
		      uint8_t pub[ZM_DH1536_PUB_LEN]);
int zm_dh1536_shared_sha256(const uint8_t peer_pub[ZM_DH1536_PUB_LEN],
			    const uint8_t priv[ZM_DH1536_PRIV_LEN],
			    uint8_t dhkey_out[ZM_SHA256_LEN]);
void zm_wsc_derive_keys(const uint8_t dhkey[ZM_SHA256_LEN],
			const uint8_t n1[16],
			const uint8_t enrollee_mac[6],
			const uint8_t n2[16],
			uint8_t auth_key[32],
			uint8_t key_wrap_key[16]);
void zm_wsc_derive_psk12_pbc(const uint8_t auth_key[32],
			     uint8_t psk1[16],
			     uint8_t psk2[16]);
void zm_wsc_secret_hash(const uint8_t auth_key[32],
			const uint8_t snonce[16],
			const uint8_t psk[16],
			const uint8_t pke[ZM_DH1536_PUB_LEN],
			const uint8_t pkr[ZM_DH1536_PUB_LEN],
			uint8_t hash_out[32]);

/* Clean-room RFC 8017 RSAES-PKCS1-v1_5 public-key block encryption (512..2048-bit) */
int zm_rsa_pkcs1_v15_pub_encrypt(const uint8_t *mod_n, size_t mod_len,
				 uint32_t pub_exp,
				 const uint8_t *plain, size_t plain_len,
				 uint8_t *out, size_t out_cap, size_t *out_len);
int zm_rsa_raw_modexp(const uint8_t *mod_n, size_t mod_len,
		      const uint8_t *exp_be, size_t exp_len,
		      const uint8_t *in_block, uint8_t *out_block);

/* Single-line RFC 4648 Base64 & Hex utilities */
int zm_base64_encode(const uint8_t *in, size_t in_len, char *out, size_t out_cap);
int zm_base64_decode(const char *in, size_t in_len,
		     uint8_t *out, size_t out_cap, size_t *out_len);
void zm_bin_to_hex(const uint8_t *in, size_t len, char *out);
int zm_hex_to_bin(const char *hex, uint8_t *out, size_t expected_bytes);

/* IEEE 802.3 CRC-32, RFC 1321 MD5 & standalone LZMA1 (.lzma) encoder */
uint32_t zm_crc32(const uint8_t *data, size_t len);
void zm_md5(const uint8_t *data, size_t len, uint8_t out[16]);
int zm_lzma1_compress(const uint8_t *in, size_t in_len,
		      uint8_t *out, size_t out_cap, size_t *out_len);

/* RFC 3174 SHA-1, RFC 2104 HMAC-SHA1, RFC 2898 PBKDF2-SHA1 & RFC 3610 AES-128-CCM */
void zm_sha1(const uint8_t *data, size_t len, uint8_t out[20]);
void zm_hmac_sha1(const uint8_t *key, size_t klen,
		  const uint8_t *msg, size_t mlen,
		  uint8_t out[20]);
void zm_pbkdf2_hmac_sha1(const uint8_t *pass, size_t pass_len,
			 const uint8_t *salt, size_t salt_len,
			 uint32_t iterations, uint8_t *out, size_t out_len);
int zm_aes128_ccm_encrypt(const uint8_t key[16],
			  const uint8_t *nonce, size_t nonce_len,
			  const uint8_t *aad, size_t aad_len,
			  const uint8_t *plain, size_t plain_len,
			  size_t tag_len,
			  uint8_t *out, size_t out_cap, size_t *out_len);
int zm_aes128_ccm_decrypt(const uint8_t key[16],
			  const uint8_t *nonce, size_t nonce_len,
			  const uint8_t *aad, size_t aad_len,
			  const uint8_t *cipher_tag, size_t cipher_tag_len,
			  size_t tag_len,
			  uint8_t *out, size_t out_cap, size_t *out_len);

#endif /* ZTE_MESH_CRYPTO_H */
