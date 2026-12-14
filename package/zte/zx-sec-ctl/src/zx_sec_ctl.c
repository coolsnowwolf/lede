// SPDX-License-Identifier: GPL-2.0-only
/*
 * zx-sec-ctl: ZTE ZX279133/ZX279132 BTTL SEC (/dev/zx279133-sec + /dev/crypto)
 * & Native Linux kTLS self-test, zero-copy benchmark, and HW counter verifier.
 */

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "cryptodev.h"
#include "zx_sec_sdk.h"

/* Fallback SOL_TLS / linux/tls.h definitions for musl toolchains */
#ifndef SOL_TLS
#define SOL_TLS				282
#endif
#ifndef TCP_ULP
#define TCP_ULP				31
#endif
#ifndef TLS_TX
#define TLS_TX				1
#define TLS_RX				2
#endif
#ifndef TLS_1_2_VERSION
#define TLS_1_2_VERSION			0x0303
#define TLS_1_3_VERSION			0x0304
#endif
#ifndef TLS_CIPHER_AES_GCM_128
#define TLS_CIPHER_AES_GCM_128		51
#endif
#ifndef TLS_CIPHER_AES_GCM_256
#define TLS_CIPHER_AES_GCM_256		52
#endif
#ifndef SPLICE_F_MORE
#define SPLICE_F_MORE			0x04
#endif

struct zx_tls_crypto_info_hdr {
	uint16_t version;
	uint16_t cipher_type;
};

struct zx_tls12_crypto_info_aes_gcm_128 {
	struct zx_tls_crypto_info_hdr info;
	unsigned char iv[8];
	unsigned char key[16];
	unsigned char salt[4];
	unsigned char rec_seq[8];
};

struct zx_tls12_crypto_info_aes_gcm_256 {
	struct zx_tls_crypto_info_hdr info;
	unsigned char iv[8];
	unsigned char key[32];
	unsigned char salt[4];
	unsigned char rec_seq[8];
};

_Static_assert(sizeof(struct zx_sec_op) == 64, "zx_sec_op ABI size must be 64B");
_Static_assert(sizeof(struct zx_sec_batch) == 24, "zx_sec_batch ABI size must be 24B");
_Static_assert(sizeof(struct zx_sec_info) == 40, "zx_sec_info ABI size must be 40B");

/* Shared NIST / GB/T / RFC test vectors */
static const uint8_t g_gcm_key256[32] = {
	0xfe, 0xff, 0xe9, 0x92, 0x86, 0x65, 0x73, 0x1c,
	0x6d, 0x6a, 0x8f, 0x94, 0x67, 0x30, 0x83, 0x08,
	0xfe, 0xff, 0xe9, 0x92, 0x86, 0x65, 0x73, 0x1c,
	0x6d, 0x6a, 0x8f, 0x94, 0x67, 0x30, 0x83, 0x08,
};
static const uint8_t g_gcm_iv12[12] = {
	0xca, 0xfe, 0xba, 0xbe, 0xfa, 0xce,
	0xdb, 0xad, 0xde, 0xca, 0xf8, 0x88,
};
static const uint8_t g_gcm_aad20[20] = {
	0xfe, 0xed, 0xfa, 0xce, 0xde, 0xad, 0xbe, 0xef,
	0xfe, 0xed, 0xfa, 0xce, 0xde, 0xad, 0xbe, 0xef,
	0xab, 0xad, 0xda, 0xd2,
};
static const uint8_t g_gcm_pt60[60] = {
	0xd9, 0x31, 0x32, 0x25, 0xf8, 0x84, 0x06, 0xe5,
	0xa5, 0x59, 0x09, 0xc5, 0xaf, 0xf5, 0x26, 0x9a,
	0x86, 0xa7, 0xa9, 0x53, 0x15, 0x34, 0xf7, 0xda,
	0x2e, 0x4c, 0x30, 0x3d, 0x8a, 0x31, 0x8a, 0x72,
	0x1c, 0x3c, 0x0c, 0x95, 0x95, 0x68, 0x09, 0x53,
	0x2f, 0xcf, 0x0e, 0x24, 0x49, 0xa6, 0xb5, 0x25,
	0xb1, 0x6a, 0xed, 0xf5, 0xaa, 0x0d, 0xe6, 0x57,
	0xba, 0x63, 0x7b, 0x39,
};
static const uint8_t g_gcm256_exp_ct60[60] = {
	0x52, 0x2d, 0xc1, 0xf0, 0x99, 0x56, 0x7d, 0x07,
	0xf4, 0x7f, 0x37, 0xa3, 0x2a, 0x84, 0x42, 0x7d,
	0x64, 0x3a, 0x8c, 0xdc, 0xbf, 0xe5, 0xc0, 0xc9,
	0x75, 0x98, 0xa2, 0xbd, 0x25, 0x55, 0xd1, 0xaa,
	0x8c, 0xb0, 0x8e, 0x48, 0x59, 0x0d, 0xbb, 0x3d,
	0xa7, 0xb0, 0x8b, 0x10, 0x56, 0x82, 0x88, 0x38,
	0xc5, 0xf6, 0x1e, 0x63, 0x93, 0xba, 0x7a, 0x0a,
	0xbc, 0xc9, 0xf6, 0x62,
};
static const uint8_t g_gcm256_exp_tag16[16] = {
	0x76, 0xfc, 0x6e, 0xce, 0x0f, 0x4e, 0x17, 0x68,
	0xcd, 0xdf, 0x88, 0x53, 0xbb, 0x2d, 0x55, 0x1b,
};
static const uint8_t g_sm4_key_pt[16] = {
	0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef,
	0xfe, 0xdc, 0xba, 0x98, 0x76, 0x54, 0x32, 0x10,
};
static const uint8_t g_sm4_exp_ct[16] = {
	0x68, 0x1e, 0xdf, 0x34, 0xd2, 0x06, 0x96, 0x5e,
	0x86, 0xb3, 0xe9, 0x4f, 0x53, 0x6e, 0x42, 0x46,
};
static const uint8_t g_rfc4231_key[4] = { 'J', 'e', 'f', 'e' };
static const char g_rfc4231_msg[] = "what do ya want for nothing?";
static const uint8_t g_exp_hmac_sha256[32] = {
	0x5b, 0xdc, 0xc1, 0x46, 0xbf, 0x60, 0x75, 0x4e,
	0x6a, 0x04, 0x24, 0x26, 0x08, 0x95, 0x75, 0xc7,
	0x5a, 0x00, 0x3f, 0x08, 0x9d, 0x27, 0x39, 0x83,
	0x9d, 0xec, 0x58, 0xb9, 0x64, 0xec, 0x38, 0x43,
};

/* NIST SP 800-38A F.5.3 AES-192-CTR vector (verifies alg=2 192-bit path) */
static const uint8_t g_ctr192_key[24] = {
	0x8e, 0x73, 0xb0, 0xf7, 0xda, 0x0e, 0x64, 0x52,
	0xc8, 0x10, 0xf3, 0x2b, 0x80, 0x90, 0x79, 0xe5,
	0x62, 0xf8, 0xea, 0xd2, 0x52, 0x2c, 0x6b, 0x7b,
};
static const uint8_t g_ctr192_iv0[16] = {
	0xf0, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7,
	0xf8, 0xf9, 0xfa, 0xfb, 0xfc, 0xfd, 0xfe, 0xff,
};
static const uint8_t g_ctr192_pt16[16] = {
	0x6b, 0xc1, 0xbe, 0xe2, 0x2e, 0x40, 0x9f, 0x96,
	0xe9, 0x3d, 0x7e, 0x11, 0x73, 0x93, 0x17, 0x2a,
};
static const uint8_t g_ctr192_exp_ct16[16] = {
	0x1a, 0xbc, 0x93, 0x24, 0x17, 0x52, 0x1c, 0xa2,
	0x4f, 0x2b, 0x04, 0x59, 0xfe, 0x7e, 0x6e, 0x0b,
};

static uint64_t mono_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void wipe_mem(void *p, size_t n)
{
	volatile uint8_t *vp = (volatile uint8_t *)p;

	while (n--)
		*vp++ = 0;
}

static const char *alg_name(enum zx_sec_alg alg)
{
	switch (alg) {
	case ZX_SEC_ALG_AES_128_GCM: return "aes-128-gcm";
	case ZX_SEC_ALG_AES_192_GCM: return "aes-192-gcm";
	case ZX_SEC_ALG_AES_256_GCM: return "aes-256-gcm";
	case ZX_SEC_ALG_AES_128_CCM: return "aes-128-ccm";
	case ZX_SEC_ALG_AES_128_CTR: return "aes-128-ctr";
	case ZX_SEC_ALG_AES_192_CTR: return "aes-192-ctr";
	case ZX_SEC_ALG_AES_256_CTR: return "aes-256-ctr";
	case ZX_SEC_ALG_AES_128_CBC: return "aes-128-cbc";
	case ZX_SEC_ALG_AES_192_CBC: return "aes-192-cbc";
	case ZX_SEC_ALG_AES_256_CBC: return "aes-256-cbc";
	case ZX_SEC_ALG_AES_128_ECB: return "aes-128-ecb";
	case ZX_SEC_ALG_AES_192_ECB: return "aes-192-ecb";
	case ZX_SEC_ALG_AES_256_ECB: return "aes-256-ecb";
	case ZX_SEC_ALG_DES_CBC:     return "des-cbc";
	case ZX_SEC_ALG_3DES_CBC:    return "3des-cbc";
	case ZX_SEC_ALG_SM4_128_CBC: return "sm4-128-cbc";
	case ZX_SEC_ALG_SM4_128_CTR: return "sm4-128-ctr";
	case ZX_SEC_ALG_SM4_128_ECB: return "sm4-128-ecb";
	case ZX_SEC_ALG_HMAC_SHA256: return "hmac-sha256";
	case ZX_SEC_ALG_HMAC_SM3:    return "hmac-sm3";
	default:                     return "unknown";
	}
}

static bool read_debugfs_gcm_completed(uint64_t *out_pkts, uint64_t *out_bytes)
{
	FILE *fp = fopen("/sys/kernel/debug/zx279133-ipsec/stats", "r");
	char line[256];
	bool found = false;

	if (!fp)
		return false;

	while (fgets(line, sizeof(line), fp)) {
		char name[64];
		unsigned long long enq = 0, cmp = 0, byt = 0;

		if (sscanf(line, "%63s %llu %llu %llu", name, &enq, &cmp, &byt) == 4 &&
		    strcmp(name, "gcm(aes)") == 0) {
			*out_pkts = (uint64_t)cmp;
			*out_bytes = (uint64_t)byt;
			found = true;
			break;
		}
	}
	fclose(fp);
	return found;
}

static int cmd_info(void)
{
	struct zx_sec_handle h;
	int cfd = -1;
	int rc = zx_sec_open(&h, 0);

	if (rc < 0) {
		fprintf(stderr, "Failed to open %s: %s (%d)\n",
			ZX_SEC_DEV_PATH, strerror(-rc), rc);
		return 1;
	}

	printf("ZX279133/ZX279132 BTTL SEC Userspace Zero-Copy Device (%s)\n", ZX_SEC_DEV_PATH);
	printf("  abi_version  : %u\n", h.info.abi_version);
	printf("  queue_id     : PD%u (%s)\n", h.info.queue_id,
	       h.info.queue_id ? "dedicated userspace ring" : "shared PD0 mux ring");
	printf("  queue_depth  : %u inflight/dir\n", h.info.queue_depth);
	printf("  max_batch    : %u ops/ioctl\n", h.info.max_batch);
	printf("  arena_size   : %u KiB (slot_size=%u B, slots=%u)\n",
	       h.info.arena_size >> 10, h.info.slot_size,
	       h.info.arena_size / h.info.slot_size);
	printf("  max_op_len   : %u B\n", h.info.max_op_len);
	printf("  max_sessions : %u hardware-resident ctxStatic slots\n",
	       h.info.max_sessions);
	printf("  algorithms   :");
	for (enum zx_sec_alg a = ZX_SEC_ALG_AES_128_GCM; a < ZX_SEC_ALG_MAX; a++) {
		if (h.info.alg_mask & ZX_SEC_ALG_BIT(a))
			printf(" %s", alg_name(a));
	}
	printf("\n");

	cfd = open("/dev/crypto", O_RDWR | O_CLOEXEC);
	if (cfd >= 0) {
		uint32_t asym = 0;

		(void)ioctl(cfd, CIOCASYMFEAT, &asym);
		printf("  /dev/crypto  : ONLINE (OpenSSL devcrypto ABI v1.14, asym_feat=0x%x)\n",
		       asym);
		close(cfd);
	} else {
		printf("  /dev/crypto  : UNAVAILABLE (%s)\n", strerror(errno));
	}

	zx_sec_close(&h);
	return 0;
}

static int cmd_selftest(void)
{
	struct zx_sec_handle h;
	uint32_t sid = 0;
	struct zx_sec_op ops[16];
	int rc, fails = 0;

	rc = zx_sec_open(&h, ZX_SEC_DEF_ARENA_SIZE);
	if (rc < 0) {
		fprintf(stderr, "[FAIL] zx_sec_open: %s\n", strerror(-rc));
		return 1;
	}

	/* 1. AES-256-GCM Encrypt / Decrypt / Tampered-Tag / Batch=16 */
	rc = zx_sec_sess_alloc(&h, ZX_SEC_ALG_AES_256_GCM, g_gcm_key256, 32, &sid);
	if (rc < 0) {
		fprintf(stderr, "[FAIL] ALLOC_SESS AES-256-GCM: %d\n", rc);
		zx_sec_close(&h);
		return 1;
	}

	memcpy(h.arena + 0, g_gcm_aad20, 20);
	memcpy(h.arena + 64, g_gcm_pt60, 60);
	memset(&ops[0], 0, sizeof(ops[0]));
	ops[0].sess_id = sid;
	ops[0].dir = ZX_SEC_DIR_ENCRYPT;
	ops[0].tag_len = 16;
	ops[0].aad_len = 20;
	ops[0].aad_off = 0;
	ops[0].data_off = 64;
	ops[0].payload_len = 60;
	memcpy(ops[0].iv, g_gcm_iv12, 12);

	rc = zx_sec_submit_batch(&h, &ops[0], 1, NULL);
	if (rc < 0 || ops[0].status != 0 ||
	    memcmp(h.arena + 64, g_gcm256_exp_ct60, 60) != 0 ||
	    memcmp(h.arena + 64 + 60, g_gcm256_exp_tag16, 16) != 0) {
		fprintf(stderr, "[FAIL] PD AES-256-GCM NIST TC16 encrypt (rc=%d st=%d)\n",
			rc, ops[0].status);
		fails++;
	} else {
		printf("[PASS] /dev/zx279133-sec AES-256-GCM NIST SP800-38D TC16 zero-copy encrypt\n");
	}

	ops[0].dir = ZX_SEC_DIR_DECRYPT;
	rc = zx_sec_submit_batch(&h, &ops[0], 1, NULL);
	if (rc < 0 || ops[0].status != 0 ||
	    memcmp(h.arena + 64, g_gcm_pt60, 60) != 0) {
		fprintf(stderr, "[FAIL] PD AES-256-GCM NIST TC16 decrypt (rc=%d st=%d)\n",
			rc, ops[0].status);
		fails++;
	} else {
		printf("[PASS] /dev/zx279133-sec AES-256-GCM NIST SP800-38D TC16 zero-copy decrypt\n");
	}

	/* Tampered tag must return -EBADMSG */
	memcpy(h.arena + 64, g_gcm256_exp_ct60, 60);
	memcpy(h.arena + 64 + 60, g_gcm256_exp_tag16, 16);
	h.arena[64 + 60] ^= 0x01;
	rc = zx_sec_submit_batch(&h, &ops[0], 1, NULL);
	if (rc < 0 || ops[0].status != -EBADMSG) {
		fprintf(stderr, "[FAIL] PD AES-256-GCM tampered tag expected -EBADMSG, got rc=%d st=%d\n",
			rc, ops[0].status);
		fails++;
	} else {
		printf("[PASS] /dev/zx279133-sec AES-256-GCM tampered ICV rejected (-EBADMSG)\n");
	}

	/* Batch=16 multi-slot test */
	memset(ops, 0, sizeof(ops));
	for (uint32_t i = 0; i < 16; i++) {
		uint32_t base = i * 4096U;

		memcpy(h.arena + base, g_gcm_aad20, 20);
		memcpy(h.arena + base + 64, g_gcm_pt60, 60);
		ops[i].sess_id = sid;
		ops[i].dir = ZX_SEC_DIR_ENCRYPT;
		ops[i].tag_len = 16;
		ops[i].aad_len = 20;
		ops[i].aad_off = base;
		ops[i].data_off = base + 64;
		ops[i].payload_len = 60;
		memcpy(ops[i].iv, g_gcm_iv12, 12);
	}
	rc = zx_sec_submit_batch(&h, ops, 16, NULL);
	if (rc < 0) {
		fprintf(stderr, "[FAIL] PD batch=16 submit failed: %d\n", rc);
		fails++;
	} else {
		bool all_ok = true;

		for (uint32_t i = 0; i < 16; i++) {
			uint32_t base = i * 4096U + 64U;

			if (ops[i].status != 0 ||
			    memcmp(h.arena + base, g_gcm256_exp_ct60, 60) != 0 ||
			    memcmp(h.arena + base + 60, g_gcm256_exp_tag16, 16) != 0)
				all_ok = false;
		}
		if (!all_ok) {
			fprintf(stderr, "[FAIL] PD batch=16 output mismatch\n");
			fails++;
		} else {
			printf("[PASS] /dev/zx279133-sec AES-256-GCM batch=16 zero-copy burst\n");
		}
	}

	/* Out-of-bounds overflow check must return -EINVAL */
	memset(&ops[0], 0, sizeof(ops[0]));
	ops[0].sess_id = sid;
	ops[0].dir = ZX_SEC_DIR_ENCRYPT;
	ops[0].tag_len = 16;
	ops[0].data_off = h.info.arena_size - 32U;
	ops[0].payload_len = 64U;
	if (zx_sec_submit_batch(&h, &ops[0], 1, NULL) != -EINVAL) {
		fprintf(stderr, "[FAIL] PD arena overflow guard did not reject out-of-bounds op\n");
		fails++;
	} else {
		printf("[PASS] /dev/zx279133-sec WC arena overflow guard (-EINVAL)\n");
	}

	(void)zx_sec_sess_free(&h, sid);

	/* 2. AES-192-CTR NIST SP 800-38A F.5.3 */
	if (h.info.alg_mask & ZX_SEC_ALG_BIT(ZX_SEC_ALG_AES_192_CTR)) {
		if (zx_sec_sess_alloc(&h, ZX_SEC_ALG_AES_192_CTR, g_ctr192_key, 24, &sid) == 0) {
			memcpy(h.arena, g_ctr192_pt16, 16);
			memset(&ops[0], 0, sizeof(ops[0]));
			ops[0].sess_id = sid;
			ops[0].dir = ZX_SEC_DIR_ENCRYPT;
			ops[0].data_off = 0;
			ops[0].payload_len = 16;
			memcpy(ops[0].iv, g_ctr192_iv0, 16);
			rc = zx_sec_submit_batch(&h, &ops[0], 1, NULL);
			if (rc < 0 || ops[0].status != 0 ||
			    memcmp(h.arena, g_ctr192_exp_ct16, 16) != 0) {
				fprintf(stderr, "[FAIL] /dev/zx279133-sec AES-192-CTR NIST F.5.3\n");
				fails++;
			} else {
				printf("[PASS] /dev/zx279133-sec AES-192-CTR NIST SP800-38A F.5.3\n");
			}
			(void)zx_sec_sess_free(&h, sid);
		}
	}

	/* 3. SM4-128-CBC GB/T 32907-2016 roundtrip */
	if (h.info.alg_mask & ZX_SEC_ALG_BIT(ZX_SEC_ALG_SM4_128_CBC)) {
		if (zx_sec_sess_alloc(&h, ZX_SEC_ALG_SM4_128_CBC, g_sm4_key_pt, 16, &sid) == 0) {
			memcpy(h.arena, g_sm4_key_pt, 16);
			memset(&ops[0], 0, sizeof(ops[0]));
			ops[0].sess_id = sid;
			ops[0].dir = ZX_SEC_DIR_ENCRYPT;
			ops[0].data_off = 0;
			ops[0].payload_len = 16;
			rc = zx_sec_submit_batch(&h, &ops[0], 1, NULL);
			if (rc < 0 || ops[0].status != 0 ||
			    memcmp(h.arena, g_sm4_exp_ct, 16) != 0) {
				fprintf(stderr, "[FAIL] PD SM4-128-CBC encrypt\n");
				fails++;
			} else {
				ops[0].dir = ZX_SEC_DIR_DECRYPT;
				rc = zx_sec_submit_batch(&h, &ops[0], 1, NULL);
				if (rc < 0 || ops[0].status != 0 ||
				    memcmp(h.arena, g_sm4_key_pt, 16) != 0) {
					fprintf(stderr, "[FAIL] PD SM4-128-CBC decrypt\n");
					fails++;
				} else {
					printf("[PASS] /dev/zx279133-sec SM4-128-CBC GB/T 32907-2016 roundtrip\n");
				}
			}
			(void)zx_sec_sess_free(&h, sid);
		}
	}

	/* 4. HMAC-SHA256 RFC 4231 Test Case 2 */
	if (h.info.alg_mask & ZX_SEC_ALG_BIT(ZX_SEC_ALG_HMAC_SHA256)) {
		if (zx_sec_sess_alloc(&h, ZX_SEC_ALG_HMAC_SHA256, g_rfc4231_key, 4, &sid) == 0) {
			memcpy(h.arena, g_rfc4231_msg, 28);
			memset(h.arena + 28, 0, 32);
			memset(&ops[0], 0, sizeof(ops[0]));
			ops[0].sess_id = sid;
			ops[0].dir = ZX_SEC_DIR_ENCRYPT;
			ops[0].tag_len = 32;
			ops[0].data_off = 0;
			ops[0].payload_len = 28;
			rc = zx_sec_submit_batch(&h, &ops[0], 1, NULL);
			if (rc < 0 || ops[0].status != 0 ||
			    memcmp(h.arena + 28, g_exp_hmac_sha256, 32) != 0) {
				fprintf(stderr, "[FAIL] PD HMAC-SHA256 RFC 4231\n");
				fails++;
			} else {
				printf("[PASS] /dev/zx279133-sec HMAC-SHA256 RFC 4231 Test Case 2\n");
			}
			(void)zx_sec_sess_free(&h, sid);
		}
	}

	zx_sec_close(&h);
	return fails ? 1 : 0;
}

static int cmd_cryptodev_selftest(void)
{
	int base_fd = -1, cfd = -1;
	uint32_t clone_fd = 0;
	struct session_op sop;
	struct session_info_op siop;
	struct crypt_auth_op caop;
	struct crypt_op cop;
	uint8_t unaligned_slab[256];
	uint8_t *ubuf = unaligned_slab + 3; /* deliberately unaligned mod 64 */
	uint8_t tag_buf[16];
	uint8_t iv_buf[16];
	int fails = 0;

	base_fd = open("/dev/crypto", O_RDWR | O_CLOEXEC);
	if (base_fd < 0) {
		fprintf(stderr, "[FAIL] open(/dev/crypto): %s\n", strerror(errno));
		return 1;
	}

	/* 1. CRIOGET independent cloned descriptor test */
	if (ioctl(base_fd, CRIOGET, &clone_fd) < 0) {
		fprintf(stderr, "[FAIL] CRIOGET: %s\n", strerror(errno));
		close(base_fd);
		return 1;
	}
	cfd = (int)clone_fd;
	close(base_fd);
	base_fd = -1;
	printf("[PASS] /dev/crypto CRIOGET anon_inode session clone (fd=%d)\n", cfd);

	/* 2. CRYPTO_AES_GCM (256-bit NIST TC16) + unaligned user buffer + tampered tag */
	memset(&sop, 0, sizeof(sop));
	sop.cipher = CRYPTO_AES_GCM;
	sop.keylen = sizeof(g_gcm_key256);
	sop.key = (uint8_t *)(uintptr_t)g_gcm_key256;
	if (ioctl(cfd, CIOCGSESSION, &sop) < 0) {
		fprintf(stderr, "[FAIL] CIOCGSESSION(CRYPTO_AES_GCM): %s\n", strerror(errno));
		close(cfd);
		return 1;
	}

	memset(&siop, 0, sizeof(siop));
	siop.ses = sop.ses;
	if (ioctl(cfd, CIOCGSESSINFO, &siop) < 0 ||
	    !(siop.flags & SIOP_FLAG_KERNEL_DRIVER_ONLY)) {
		fprintf(stderr, "[FAIL] CIOCGSESSINFO(CRYPTO_AES_GCM) missing HW driver flag\n");
		fails++;
	} else {
		printf("[PASS] /dev/crypto CIOCGSESSINFO driver=%s (HW-only)\n",
		       siop.cipher_info.cra_driver_name);
	}

	/* Put canary bytes around ubuf[0..75] to verify zero adjacent cacheline corruption (N-05) */
	memset(unaligned_slab, 0xa5, sizeof(unaligned_slab));
	memcpy(ubuf, g_gcm_pt60, 60);
	memset(&caop, 0, sizeof(caop));
	caop.ses = sop.ses;
	caop.op = COP_ENCRYPT;
	caop.len = 60;
	caop.auth_len = 20;
	caop.auth_src = (uint8_t *)(uintptr_t)g_gcm_aad20;
	caop.src = ubuf;
	caop.dst = ubuf;
	caop.tag = tag_buf;
	caop.tag_len = 16;
	caop.iv = (uint8_t *)(uintptr_t)g_gcm_iv12;
	caop.iv_len = 12;

	if (ioctl(cfd, CIOCAUTHCRYPT, &caop) < 0 ||
	    memcmp(ubuf, g_gcm256_exp_ct60, 60) != 0 ||
	    memcmp(tag_buf, g_gcm256_exp_tag16, 16) != 0 ||
	    unaligned_slab[0] != 0xa5 || unaligned_slab[2] != 0xa5 ||
	    ubuf[60] != 0xa5) {
		fprintf(stderr, "[FAIL] /dev/crypto CIOCAUTHCRYPT AES-256-GCM encrypt/canary\n");
		fails++;
	} else {
		printf("[PASS] /dev/crypto CIOCAUTHCRYPT AES-256-GCM unaligned encrypt + canary intact\n");
	}

	/* Decrypt with appended tag (tag == NULL ABI used by OpenSSL/cryptodev) */
	memcpy(ubuf + 60, tag_buf, 16);
	caop.op = COP_DECRYPT;
	caop.len = 60 + 16;
	caop.tag = NULL;
	if (ioctl(cfd, CIOCAUTHCRYPT, &caop) < 0 ||
	    memcmp(ubuf, g_gcm_pt60, 60) != 0) {
		fprintf(stderr, "[FAIL] /dev/crypto CIOCAUTHCRYPT AES-256-GCM appended-tag decrypt\n");
		fails++;
	} else {
		printf("[PASS] /dev/crypto CIOCAUTHCRYPT AES-256-GCM appended-tag decrypt\n");
	}

	/* Tampered tag rejection (-EBADMSG) */
	memcpy(ubuf, g_gcm256_exp_ct60, 60);
	memcpy(ubuf + 60, g_gcm256_exp_tag16, 16);
	ubuf[60] ^= 0x80;
	errno = 0;
	if (ioctl(cfd, CIOCAUTHCRYPT, &caop) == 0 || errno != EBADMSG) {
		fprintf(stderr, "[FAIL] /dev/crypto tampered GCM tag expected EBADMSG, got errno=%d\n",
			errno);
		fails++;
	} else {
		printf("[PASS] /dev/crypto CIOCAUTHCRYPT tampered ICV rejected (EBADMSG)\n");
	}
	(void)ioctl(cfd, CIOCFSESSION, &sop.ses);

	/* 3. CRYPTO_AES_CBC (256-bit) in-place COP_FLAG_WRITE_IV chaining (N-08) */
	memset(&sop, 0, sizeof(sop));
	sop.cipher = CRYPTO_AES_CBC;
	sop.keylen = 32;
	sop.key = (uint8_t *)(uintptr_t)g_gcm_key256;
	if (ioctl(cfd, CIOCGSESSION, &sop) < 0) {
		fprintf(stderr, "[FAIL] CIOCGSESSION(CRYPTO_AES_CBC): %s\n", strerror(errno));
		fails++;
	} else {
		uint8_t orig64[64], work64[64], last_ct16[16], iv0[16];

		for (size_t i = 0; i < sizeof(orig64); i++)
			orig64[i] = (uint8_t)(i * 7U + 3U);
		memset(iv0, 0x33, sizeof(iv0));
		memcpy(iv_buf, iv0, sizeof(iv0));
		memcpy(work64, orig64, sizeof(orig64));

		memset(&cop, 0, sizeof(cop));
		cop.ses = sop.ses;
		cop.op = COP_ENCRYPT;
		cop.flags = COP_FLAG_WRITE_IV;
		cop.len = sizeof(work64);
		cop.src = work64;
		cop.dst = work64;
		cop.iv = iv_buf;

		if (ioctl(cfd, CIOCCRYPT, &cop) < 0 ||
		    memcmp(iv_buf, work64 + 48, 16) != 0) {
			fprintf(stderr, "[FAIL] /dev/crypto AES-256-CBC encrypt WRITE_IV mismatch\n");
			fails++;
		} else {
			memcpy(last_ct16, work64 + 48, 16);
			memcpy(iv_buf, iv0, sizeof(iv0));
			cop.op = COP_DECRYPT;
			if (ioctl(cfd, CIOCCRYPT, &cop) < 0 ||
			    memcmp(work64, orig64, sizeof(orig64)) != 0 ||
			    memcmp(iv_buf, last_ct16, 16) != 0) {
				fprintf(stderr, "[FAIL] /dev/crypto AES-256-CBC in-place decrypt WRITE_IV (N-08)\n");
				fails++;
			} else {
				printf("[PASS] /dev/crypto AES-256-CBC in-place COP_FLAG_WRITE_IV chaining (N-08)\n");
			}
		}

		/* fork() shared-fd safety check (N-04) */
		pid_t pid = fork();

		if (pid == 0) {
			uint8_t cbuf[32];

			memset(cbuf, 0x5a, sizeof(cbuf));
			memset(iv_buf, 0x11, sizeof(iv_buf));
			memset(&cop, 0, sizeof(cop));
			cop.ses = sop.ses;
			cop.op = COP_ENCRYPT;
			cop.len = sizeof(cbuf);
			cop.src = cbuf;
			cop.dst = cbuf;
			cop.iv = iv_buf;
			_exit(ioctl(cfd, CIOCCRYPT, &cop) == 0 ? 0 : 2);
		} else if (pid > 0) {
			int wstatus = 0;

			(void)waitpid(pid, &wstatus, 0);
			if (!WIFEXITED(wstatus) || WEXITSTATUS(wstatus) != 0) {
				fprintf(stderr, "[FAIL] /dev/crypto fork() child CIOCCRYPT failed\n");
				fails++;
			} else {
				printf("[PASS] /dev/crypto fork()-shared descriptor refcount safety (N-04)\n");
			}
		}
		(void)ioctl(cfd, CIOCFSESSION, &sop.ses);
	}

	/* 4. CRYPTO_AES_CTR (192-bit NIST SP 800-38A F.5.3 + counter increment) */
	memset(&sop, 0, sizeof(sop));
	sop.cipher = CRYPTO_AES_CTR;
	sop.keylen = sizeof(g_ctr192_key);
	sop.key = (uint8_t *)(uintptr_t)g_ctr192_key;
	if (ioctl(cfd, CIOCGSESSION, &sop) < 0) {
		fprintf(stderr, "[FAIL] CIOCGSESSION(CRYPTO_AES_CTR 192b): %s\n", strerror(errno));
		fails++;
	} else {
		static const uint8_t exp_next_iv[16] = {
			0xf0, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7,
			0xf8, 0xf9, 0xfa, 0xfb, 0xfc, 0xfd, 0xff, 0x00,
		};

		memcpy(ubuf, g_ctr192_pt16, 16);
		memcpy(iv_buf, g_ctr192_iv0, 16);
		memset(&cop, 0, sizeof(cop));
		cop.ses = sop.ses;
		cop.op = COP_ENCRYPT;
		cop.flags = COP_FLAG_WRITE_IV;
		cop.len = 16;
		cop.src = ubuf;
		cop.dst = ubuf;
		cop.iv = iv_buf;
		if (ioctl(cfd, CIOCCRYPT, &cop) < 0 ||
		    memcmp(ubuf, g_ctr192_exp_ct16, 16) != 0 ||
		    memcmp(iv_buf, exp_next_iv, 16) != 0) {
			fprintf(stderr, "[FAIL] /dev/crypto AES-192-CTR NIST F.5.3 + WRITE_IV\n");
			fails++;
		} else {
			printf("[PASS] /dev/crypto AES-192-CTR NIST SP800-38A F.5.3 + counter WRITE_IV\n");
		}
		(void)ioctl(cfd, CIOCFSESSION, &sop.ses);
	}

	/* 5. CRYPTO_SM4_CBC (GB/T 32907-2016) & CRYPTO_SHA2_256_HMAC (RFC 4231) */
	memset(&sop, 0, sizeof(sop));
	sop.cipher = CRYPTO_SM4_CBC;
	sop.keylen = 16;
	sop.key = (uint8_t *)(uintptr_t)g_sm4_key_pt;
	if (ioctl(cfd, CIOCGSESSION, &sop) == 0) {
		memset(iv_buf, 0, 16);
		memcpy(ubuf, g_sm4_key_pt, 16);
		memset(&cop, 0, sizeof(cop));
		cop.ses = sop.ses;
		cop.op = COP_ENCRYPT;
		cop.len = 16;
		cop.src = ubuf;
		cop.dst = ubuf;
		cop.iv = iv_buf;
		if (ioctl(cfd, CIOCCRYPT, &cop) < 0 ||
		    memcmp(ubuf, g_sm4_exp_ct, 16) != 0) {
			fprintf(stderr, "[FAIL] /dev/crypto CRYPTO_SM4_CBC\n");
			fails++;
		} else {
			printf("[PASS] /dev/crypto CRYPTO_SM4_CBC GB/T 32907-2016\n");
		}
		(void)ioctl(cfd, CIOCFSESSION, &sop.ses);
	}

	memset(&sop, 0, sizeof(sop));
	sop.mac = CRYPTO_SHA2_256_HMAC;
	sop.mackeylen = sizeof(g_rfc4231_key);
	sop.mackey = (uint8_t *)(uintptr_t)g_rfc4231_key;
	if (ioctl(cfd, CIOCGSESSION, &sop) == 0) {
		uint8_t mac_out[32] = { 0 };

		memset(&cop, 0, sizeof(cop));
		cop.ses = sop.ses;
		cop.flags = COP_FLAG_FINAL;
		cop.len = 28;
		cop.src = (uint8_t *)(uintptr_t)g_rfc4231_msg;
		cop.mac = mac_out;
		if (ioctl(cfd, CIOCCRYPT, &cop) < 0 ||
		    memcmp(mac_out, g_exp_hmac_sha256, 32) != 0) {
			fprintf(stderr, "[FAIL] /dev/crypto CRYPTO_SHA2_256_HMAC RFC 4231\n");
			fails++;
		} else {
			printf("[PASS] /dev/crypto CRYPTO_SHA2_256_HMAC RFC 4231 TC2\n");
		}
		(void)ioctl(cfd, CIOCFSESSION, &sop.ses);
	}

	close(cfd);
	return fails ? 1 : 0;
}

static void bench_cryptodev_one(int cfd, const char *label, uint32_t cipher,
				uint32_t key_len, bool is_aead,
				uint32_t pkt_len, double dur_sec)
{
	static const uint8_t key32[32] = {
		0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
		0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x01,
		0x12, 0x23, 0x34, 0x45, 0x56, 0x67, 0x78, 0x89,
		0x9a, 0xab, 0xbc, 0xcd, 0xde, 0xef, 0xf0, 0x02,
	};
	uint8_t aad[13] = { 0 };
	uint8_t iv[16] = { 0 };
	uint8_t tag[16] = { 0 };
	struct session_op sop;
	uint8_t *buf = NULL;
	uint64_t ops = 0, start_ns, end_ns, limit_ns;

	if (posix_memalign((void **)&buf, 64, pkt_len + 64) != 0 || !buf)
		return;
	memset(buf, 0x42, pkt_len + 64);

	memset(&sop, 0, sizeof(sop));
	sop.cipher = cipher;
	sop.keylen = key_len;
	sop.key = (uint8_t *)(uintptr_t)key32;
	if (ioctl(cfd, CIOCGSESSION, &sop) < 0) {
		free(buf);
		return;
	}

	start_ns = mono_ns();
	end_ns = start_ns;
	limit_ns = start_ns + (uint64_t)(dur_sec * 1e9);
	do {
		if (is_aead) {
			struct crypt_auth_op caop = {
				.ses = sop.ses,
				.op = COP_ENCRYPT,
				.len = pkt_len,
				.auth_len = sizeof(aad),
				.auth_src = aad,
				.src = buf,
				.dst = buf,
				.tag = tag,
				.tag_len = 16,
				.iv = iv,
				.iv_len = 12,
			};

			if (ioctl(cfd, CIOCAUTHCRYPT, &caop) < 0)
				break;
		} else {
			struct crypt_op cop = {
				.ses = sop.ses,
				.op = COP_ENCRYPT,
				.len = pkt_len,
				.src = buf,
				.dst = buf,
				.iv = iv,
			};

			if (ioctl(cfd, CIOCCRYPT, &cop) < 0)
				break;
		}
		ops++;
		end_ns = mono_ns();
	} while (end_ns < limit_ns);

	(void)ioctl(cfd, CIOCFSESSION, &sop.ses);
	free(buf);

	if (ops > 0 && end_ns > start_ns) {
		double sec = (double)(end_ns - start_ns) / 1e9;
		double mbps = ((double)ops * (double)pkt_len * 8.0) / (sec * 1e6);
		double kpps = (double)ops / (sec * 1e3);

		printf("  %-14s %5uB (%s): %7.1f Mbps (%6.1f kop/s)\n",
		       label, pkt_len, pkt_len <= 16384 ? "WC-bounce" : "SG-direct",
		       mbps, kpps);
	}
}

static int cmd_cryptodev_bench(double dur_sec)
{
	static const uint32_t sizes[] = { 1408, 16384, 32768 };
	int cfd = open("/dev/crypto", O_RDWR | O_CLOEXEC);

	if (cfd < 0) {
		fprintf(stderr, "Failed to open /dev/crypto: %s\n", strerror(errno));
		return 1;
	}

	printf("ZX279133/ZX279132 /dev/crypto (OpenSSL devcrypto ABI) Benchmark (%.2fs/case):\n",
	       dur_sec);
	for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		bench_cryptodev_one(cfd, "aes-256-gcm", CRYPTO_AES_GCM, 32,
				    true, sizes[i], dur_sec);
	}
	bench_cryptodev_one(cfd, "aes-128-gcm", CRYPTO_AES_GCM, 16, true, 16384, dur_sec);
	bench_cryptodev_one(cfd, "aes-256-cbc", CRYPTO_AES_CBC, 32, false, 16384, dur_sec);
	bench_cryptodev_one(cfd, "aes-256-ctr", CRYPTO_AES_CTR, 32, false, 16384, dur_sec);
	bench_cryptodev_one(cfd, "sm4-128-cbc", CRYPTO_SM4_CBC, 16, false, 16384, dur_sec);

	close(cfd);
	return 0;
}

static void bench_one(struct zx_sec_handle *h, enum zx_sec_alg alg,
		      uint32_t key_len, uint8_t tag_len, uint16_t aad_len,
		      uint32_t pkt_len, uint32_t batch_sz, double dur_sec)
{
	static const uint8_t key32[32] = {
		0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
		0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x01,
		0x12, 0x23, 0x34, 0x45, 0x56, 0x67, 0x78, 0x89,
		0x9a, 0xab, 0xbc, 0xcd, 0xde, 0xef, 0xf0, 0x02,
	};
	struct zx_sec_op *ops = NULL;
	uint32_t sid = 0;
	uint64_t batches = 0, poll_hits = 0, total_pkts = 0;
	uint64_t start_ns = 0, end_ns = 0, limit_ns = 0;

	uint32_t max_batch = h->info.max_batch ? h->info.max_batch : ZX_SEC_MAX_BATCH;

	if (!batch_sz || batch_sz > ZX_SEC_MAX_BATCH || batch_sz > max_batch ||
	    !(h->info.alg_mask & ZX_SEC_ALG_BIT(alg)))
		return;
	if (aad_len > 64U ||
	    (h->info.max_op_len && pkt_len > h->info.max_op_len) ||
	    64ULL + (uint64_t)pkt_len + (uint64_t)tag_len > (uint64_t)h->info.slot_size ||
	    (uint64_t)batch_sz * (uint64_t)h->info.slot_size > (uint64_t)h->info.arena_size) {
		fprintf(stderr,
			"  %-14s %5uB (batch=%2u): skipped (arena=%u slot=%u max_op=%u)\n",
			alg_name(alg), pkt_len, batch_sz,
			h->info.arena_size, h->info.slot_size, h->info.max_op_len);
		return;
	}
	ops = calloc(batch_sz, sizeof(*ops));
	if (!ops)
		return;
	if (zx_sec_sess_alloc(h, alg, key32, key_len, &sid) < 0) {
		free(ops);
		return;
	}

	for (uint32_t i = 0; i < batch_sz; i++) {
		uint32_t base = 0;

		if (!zx_sec_slot_ptr(h, i, &base)) {
			(void)zx_sec_sess_free(h, sid);
			free(ops);
			return;
		}
		ops[i].sess_id = sid;
		ops[i].dir = ZX_SEC_DIR_ENCRYPT;
		ops[i].tag_len = tag_len;
		ops[i].aad_len = aad_len;
		ops[i].aad_off = base;
		ops[i].data_off = base + 64U;
		ops[i].payload_len = pkt_len;
		ops[i].iv[11] = (uint8_t)i;
	}

	start_ns = mono_ns();
	end_ns = start_ns;
	limit_ns = start_ns + (uint64_t)(dur_sec * 1e9);
	do {
		bool poll_hit = false;
		int rc = zx_sec_submit_batch(h, ops, batch_sz, &poll_hit);

		if (rc < 0) {
			if (batches == 0)
				fprintf(stderr,
					"  %-14s %5uB (batch=%2u): submit failed: %s\n",
					alg_name(alg), pkt_len, batch_sz,
					strerror(-rc));
			break;
		}
		batches++;
		if (poll_hit)
			poll_hits++;
		total_pkts += batch_sz;
		end_ns = mono_ns();
	} while (end_ns < limit_ns);

	(void)zx_sec_sess_free(h, sid);
	free(ops);

	if (batches > 0 && end_ns > start_ns) {
		double sec = (double)(end_ns - start_ns) / 1e9;
		double mbps = ((double)total_pkts * (double)pkt_len * 8.0) /
			      (sec * 1e6);
		double kpps = (double)total_pkts / (sec * 1e3);
		double poll_pct = 100.0 * (double)poll_hits / (double)batches;

		printf("  %-14s %5uB (batch=%2u): %7.1f Mbps (%6.1f kpps, poll_hit=%5.1f%%)\n",
		       alg_name(alg), pkt_len, batch_sz, mbps, kpps, poll_pct);
	}
}

static int cmd_bench(double dur_sec)
{
	static const uint32_t sizes[] = { 512, 1408, 16384 };
	static const uint32_t batches[] = { 1, 16 };
	struct zx_sec_handle h;
	/* Request 2 MiB arena (32 * 64 KiB slots) so batch=16 has zero slot overlap */
	int rc = zx_sec_open(&h, 2U * 1024U * 1024U);

	if (rc < 0) {
		fprintf(stderr, "Failed to open %s: %s\n",
			ZX_SEC_DEV_PATH, strerror(-rc));
		return 1;
	}

	printf("ZX279133/ZX279132 /dev/zx279133-sec (PD%u) Zero-Copy Benchmark (%.2fs/case):\n",
	       h.info.queue_id, dur_sec);
	for (size_t b = 0; b < sizeof(batches) / sizeof(batches[0]); b++) {
		for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
			bench_one(&h, ZX_SEC_ALG_AES_256_GCM, 32, 16, 13,
				  sizes[s], batches[b], dur_sec);
		}
	}
	bench_one(&h, ZX_SEC_ALG_AES_128_GCM, 16, 16, 13, 1408, 16, dur_sec);
	bench_one(&h, ZX_SEC_ALG_AES_256_CBC, 32, 0, 0, 1408, 16, dur_sec);
	bench_one(&h, ZX_SEC_ALG_SM4_128_CBC, 16, 0, 0, 1408, 16, dur_sec);

	zx_sec_close(&h);
	return 0;
}

static int run_ktls_pair_test(uint16_t tls_ver, uint16_t cipher_type,
			      bool use_splice, double dur_sec)
{
	int srv = -1, tx_fd = -1, rx_fd = -1;
	int pfd[2] = { -1, -1 };
	struct sockaddr_in addr;
	socklen_t alen = sizeof(addr);
	struct zx_tls12_crypto_info_aes_gcm_128 ci128;
	struct zx_tls12_crypto_info_aes_gcm_256 ci256;
	const void *ci_ptr = NULL;
	size_t ci_len = 0;
	uint8_t *tx_buf = NULL, *rx_buf = NULL;
	const size_t chunk = 16384;
	uint64_t gcm_pkts_before = 0, gcm_bytes_before = 0;
	uint64_t gcm_pkts_after = 0, gcm_bytes_after = 0;
	bool have_dbg_before;
	uint64_t total_bytes = 0, start_ns = 0, end_ns = 0, limit_ns = 0;
	int one = 1, rc = 1;
	const char *ver_s = (tls_ver == TLS_1_3_VERSION) ? "TLS1.3" : "TLS1.2";
	const char *alg_s = (cipher_type == TLS_CIPHER_AES_GCM_128) ?
			    "AES-128-GCM" : "AES-256-GCM";

	srv = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (srv < 0)
		return 1;
	setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	addr.sin_port = 0;

	if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
	    listen(srv, 1) < 0 ||
	    getsockname(srv, (struct sockaddr *)&addr, &alen) < 0)
		goto out;

	tx_fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (tx_fd < 0 || connect(tx_fd, (struct sockaddr *)&addr, alen) < 0)
		goto out;
	rx_fd = accept(srv, NULL, NULL);
	if (rx_fd < 0)
		goto out;

	setsockopt(tx_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	setsockopt(rx_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	int sndrcv = 512 * 1024;
	setsockopt(tx_fd, SOL_SOCKET, SO_SNDBUF, &sndrcv, sizeof(sndrcv));
	setsockopt(rx_fd, SOL_SOCKET, SO_RCVBUF, &sndrcv, sizeof(sndrcv));

	if (setsockopt(tx_fd, SOL_TCP, TCP_ULP, "tls", sizeof("tls")) < 0 ||
	    setsockopt(rx_fd, SOL_TCP, TCP_ULP, "tls", sizeof("tls")) < 0) {
		fprintf(stderr, "[FAIL] setsockopt(TCP_ULP, \"tls\"): %s\n",
			strerror(errno));
		goto out;
	}

	if (cipher_type == TLS_CIPHER_AES_GCM_128) {
		memset(&ci128, 0, sizeof(ci128));
		ci128.info.version = tls_ver;
		ci128.info.cipher_type = cipher_type;
		memset(ci128.key, 0x37, sizeof(ci128.key));
		memset(ci128.salt, 0x11, sizeof(ci128.salt));
		memset(ci128.iv, 0x22, sizeof(ci128.iv));
		ci_ptr = &ci128;
		ci_len = sizeof(ci128);
	} else {
		memset(&ci256, 0, sizeof(ci256));
		ci256.info.version = tls_ver;
		ci256.info.cipher_type = cipher_type;
		memset(ci256.key, 0x42, sizeof(ci256.key));
		memset(ci256.salt, 0x11, sizeof(ci256.salt));
		memset(ci256.iv, 0x22, sizeof(ci256.iv));
		ci_ptr = &ci256;
		ci_len = sizeof(ci256);
	}

	if (setsockopt(tx_fd, SOL_TLS, TLS_TX, ci_ptr, (socklen_t)ci_len) < 0 ||
	    setsockopt(rx_fd, SOL_TLS, TLS_RX, ci_ptr, (socklen_t)ci_len) < 0) {
		fprintf(stderr, "[FAIL] setsockopt(SOL_TLS %s %s): %s\n",
			ver_s, alg_s, strerror(errno));
		goto out;
	}

	if (use_splice && pipe2(pfd, O_CLOEXEC) < 0)
		goto out;

	tx_buf = malloc(chunk);
	rx_buf = malloc(chunk);
	if (!tx_buf || !rx_buf)
		goto out;
	for (size_t i = 0; i < chunk; i++)
		tx_buf[i] = (uint8_t)(i * 131U + 17U);

	have_dbg_before = read_debugfs_gcm_completed(&gcm_pkts_before,
						     &gcm_bytes_before);

	if (use_splice) {
		if (write(pfd[1], tx_buf, chunk) != (ssize_t)chunk ||
		    splice(pfd[0], NULL, tx_fd, NULL, chunk, 0) != (ssize_t)chunk) {
			perror("kTLS splice");
			goto out;
		}
	} else if (send(tx_fd, tx_buf, chunk, 0) != (ssize_t)chunk) {
		perror("kTLS send");
		goto out;
	}

	size_t got = 0;
	while (got < chunk) {
		ssize_t n = recv(rx_fd, rx_buf + got, chunk - got, 0);

		if (n <= 0)
			goto out;
		got += (size_t)n;
	}
	if (memcmp(tx_buf, rx_buf, chunk) != 0) {
		fprintf(stderr, "[FAIL] kTLS %s %s %s verification mismatch\n",
			ver_s, alg_s, use_splice ? "splice" : "send");
		goto out;
	}
	printf("[PASS] Native Linux kTLS (%s %s %s) 16 KiB integrity verified\n",
	       ver_s, alg_s, use_splice ? "zero-copy splice" : "TX+RX");

	if (dur_sec <= 0.0) {
		rc = 0;
		goto out;
	}

	start_ns = mono_ns();
	end_ns = start_ns;
	limit_ns = start_ns + (uint64_t)(dur_sec * 1e9);
	do {
		ssize_t s;

		if (use_splice) {
			if (write(pfd[1], tx_buf, chunk) != (ssize_t)chunk)
				break;
			s = splice(pfd[0], NULL, tx_fd, NULL, chunk, SPLICE_F_MORE);
		} else {
			s = send(tx_fd, tx_buf, chunk, 0);
		}
		if (s <= 0)
			break;
		size_t rem = (size_t)s;
		while (rem > 0) {
			ssize_t r = recv(rx_fd, rx_buf, rem, 0);

			if (r <= 0) {
				rem = 0;
				break;
			}
			rem -= (size_t)r;
		}
		total_bytes += (uint64_t)s;
		end_ns = mono_ns();
	} while (end_ns < limit_ns);

	double sec = (double)(end_ns - start_ns) / 1e9;
	double mbps = ((double)total_bytes * 8.0) / (sec * 1e6);
	printf("  kTLS %s %-11s %-6s (16 KiB): %7.1f Mbps payload (%7.1f Mbps TX+RX crypto)\n",
	       ver_s, alg_s, use_splice ? "splice" : "send", mbps, mbps * 2.0);

	if (have_dbg_before &&
	    read_debugfs_gcm_completed(&gcm_pkts_after, &gcm_bytes_after)) {
		uint64_t d_pkts = gcm_pkts_after - gcm_pkts_before;
		uint64_t d_bytes = gcm_bytes_after - gcm_bytes_before;

		printf("  PD0 gcm(aes) HW delta: +%llu records, +%llu bytes (%s)\n",
		       (unsigned long long)d_pkts, (unsigned long long)d_bytes,
		       d_pkts > 0 ? "HARDWARE OFFLOAD CONFIRMED" : "WARNING: 0 HW records");
		rc = (d_pkts > 0) ? 0 : 1;
	} else {
		rc = 0;
	}

out:
	wipe_mem(&ci128, sizeof(ci128));
	wipe_mem(&ci256, sizeof(ci256));
	free(tx_buf);
	free(rx_buf);
	if (pfd[0] >= 0)
		close(pfd[0]);
	if (pfd[1] >= 0)
		close(pfd[1]);
	if (rx_fd >= 0)
		close(rx_fd);
	if (tx_fd >= 0)
		close(tx_fd);
	if (srv >= 0)
		close(srv);
	return rc;
}

static int cmd_ktls_bench(double dur_sec)
{
	int rc = 0;

	rc |= run_ktls_pair_test(TLS_1_2_VERSION, TLS_CIPHER_AES_GCM_128, false, 0.0);
	rc |= run_ktls_pair_test(TLS_1_3_VERSION, TLS_CIPHER_AES_GCM_128, true, dur_sec);
	rc |= run_ktls_pair_test(TLS_1_3_VERSION, TLS_CIPHER_AES_GCM_256, false, dur_sec);
	return rc;
}

int main(int argc, char **argv)
{
	const char *cmd = (argc > 1) ? argv[1] : "all";
	double dur = (argc > 2) ? atof(argv[2]) : 0.5;

	if (dur <= 0.05)
		dur = 0.5;

	if (strcmp(cmd, "info") == 0)
		return cmd_info();
	if (strcmp(cmd, "selftest") == 0)
		return cmd_selftest();
	if (strcmp(cmd, "bench") == 0)
		return cmd_bench(dur);
	if (strcmp(cmd, "cryptodev-selftest") == 0)
		return cmd_cryptodev_selftest();
	if (strcmp(cmd, "cryptodev-bench") == 0)
		return cmd_cryptodev_bench(dur);
	if (strcmp(cmd, "ktls-bench") == 0)
		return cmd_ktls_bench(dur);
	if (strcmp(cmd, "all") == 0 || strcmp(cmd, "verify") == 0) {
		int rc = 0;

		rc |= cmd_info();
		rc |= cmd_selftest();
		rc |= cmd_cryptodev_selftest();
		rc |= cmd_bench(dur);
		rc |= cmd_cryptodev_bench(dur);
		rc |= cmd_ktls_bench(dur);
		return rc;
	}

	fprintf(stderr,
		"Usage: %s [info | selftest | bench [sec] | cryptodev-selftest | cryptodev-bench [sec] | ktls-bench [sec] | all [sec]]\n",
		argv[0]);
	return 1;
}
