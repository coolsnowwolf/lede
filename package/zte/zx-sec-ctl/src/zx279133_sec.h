/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * Userspace zero-copy offload UAPI for ZTE ZX279133/ZX279132 BTTL SEC
 * adaptive hardware queue (PD1..PD3 dedicated or PD0 mux, /dev/zx279133-sec)
 */
#ifndef _UAPI_LINUX_ZX279133_SEC_H
#define _UAPI_LINUX_ZX279133_SEC_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define ZX_SEC_DEV_NAME		"zx279133-sec"
#define ZX_SEC_DEV_PATH		"/dev/zx279133-sec"
#define ZX_SEC_ABI_VERSION	1U
#define ZX_SEC_IOC_MAGIC	'Z'

#define ZX_SEC_DIR_ENCRYPT	0U
#define ZX_SEC_DIR_DECRYPT	1U

#define ZX_SEC_MAX_BATCH	64U
#define ZX_SEC_MAX_KEY_SIZE	64U
#define ZX_SEC_MAX_SESSIONS	256U
#define ZX_SEC_DEFAULT_SLOT_SZ	65536U
#define ZX_SEC_MAX_DATA_LEN	65280U
#define ZX_SEC_MIN_ARENA_SIZE	65536U
#define ZX_SEC_DEF_ARENA_SIZE	(1024U * 1024U)
#define ZX_SEC_MAX_ARENA_SIZE	(4U * 1024U * 1024U)

enum zx_sec_alg {
	ZX_SEC_ALG_NONE		= 0,
	ZX_SEC_ALG_AES_128_GCM	= 1,
	ZX_SEC_ALG_AES_256_GCM	= 2,
	ZX_SEC_ALG_AES_128_CCM	= 3,
	ZX_SEC_ALG_AES_128_CTR	= 4,
	ZX_SEC_ALG_AES_256_CTR	= 5,
	ZX_SEC_ALG_AES_128_CBC	= 6,
	ZX_SEC_ALG_AES_256_CBC	= 7,
	ZX_SEC_ALG_SM4_128_CBC	= 8,
	ZX_SEC_ALG_SM4_128_CTR	= 9,
	ZX_SEC_ALG_HMAC_SHA256	= 10,
	ZX_SEC_ALG_HMAC_SM3	= 11,
	ZX_SEC_ALG_AES_192_GCM	= 12,
	ZX_SEC_ALG_AES_192_CTR	= 13,
	ZX_SEC_ALG_AES_192_CBC	= 14,
	ZX_SEC_ALG_DES_CBC	= 15,
	ZX_SEC_ALG_3DES_CBC	= 16,
	ZX_SEC_ALG_AES_128_ECB	= 17,
	ZX_SEC_ALG_AES_192_ECB	= 18,
	ZX_SEC_ALG_AES_256_ECB	= 19,
	ZX_SEC_ALG_SM4_128_ECB	= 20,
	ZX_SEC_ALG_MAX
};

#define ZX_SEC_ALG_BIT(alg)	(1ULL << (alg))

/* Optional per-op flags in struct zx_sec_op.flags */
#define ZX_SEC_OP_F_SEP_DST	(1U << 0) /* write output to dst_off instead of in-place data_off */

/**
 * struct zx_sec_info - BTTL SEC userspace queue capabilities & WC arena geometry
 * @abi_version:   ZX_SEC_ABI_VERSION (1)
 * @queue_id:      Hardware BTTL SEC PD queue index bound to userspace
 *                 (1..3 = dedicated hardware queue PD1..PD3; 0 = shared PD0 mux)
 * @queue_depth:   Max in-flight hardware descriptors per direction
 *                 (1016 in 2Q, 504 in 4Q, 1020 in 1Q-Mux)
 * @max_batch:     Max operations per ZX_SEC_IOC_SUBMIT_BATCH call (64)
 * @arena_size:    Per-fd Write-Combining mmap arena size in bytes
 * @slot_size:     Recommended per-slot stride in arena (65536 bytes)
 * @max_op_len:    Max single-op payload length in bytes (65280 bytes)
 * @max_sessions:  Total hardware-resident session key slots (256)
 * @alg_mask:      Supported algorithm bitmask (ZX_SEC_ALG_BIT(ZX_SEC_ALG_*))
 */
struct zx_sec_info {
	__u32 abi_version;
	__u32 queue_id;
	__u32 queue_depth;
	__u32 max_batch;
	__u32 arena_size;
	__u32 slot_size;
	__u32 max_op_len;
	__u32 max_sessions;
	__u64 alg_mask;
};

/**
 * struct zx_sec_arena_req - Optional pre-mmap arena size configuration
 * @size:  in: requested byte size (page-aligned, 64 KiB .. 4 MiB);
 *         out: allocated per-fd WC arena byte size
 * @flags: reserved, must be 0
 */
struct zx_sec_arena_req {
	__u32 size;
	__u32 flags;
};

/**
 * struct zx_sec_sess_req - Hardware-resident session key allocation request
 * @alg:     in: enum zx_sec_alg
 * @key_len: in: key byte length (8/16/24/32 for ciphers, 1..64 for HMAC)
 * @sess_id: out: allocated session handle (0 .. ZX_SEC_MAX_SESSIONS - 1)
 * @flags:   in: reserved, must be 0
 * @key:     in: raw key material (forward & inverse keys are pre-expanded into
 *               Queue 1 ctxStatic DDR once; zero key copy on subsequent packets)
 */
struct zx_sec_sess_req {
	__u32 alg;
	__u32 key_len;
	__u32 sess_id;
	__u32 flags;
	__u8  key[ZX_SEC_MAX_KEY_SIZE];
};

/**
 * struct zx_sec_op - Single zero-copy crypto operation descriptor (64 bytes)
 * @sess_id:     in: resident session handle from ZX_SEC_IOC_ALLOC_SESS
 * @dir:         in: ZX_SEC_DIR_ENCRYPT (0) or ZX_SEC_DIR_DECRYPT (1)
 * @tag_len:     in: AEAD ICV / HMAC digest length in bytes (0 for skciphers)
 * @aad_len:     in: AEAD AAD length in bytes (0 .. 128 for GCM, 0 .. 126 for CCM)
 * @data_off:    in: byte offset in WC mmap arena for input payload
 *                   (for AEAD decrypt, [ciphertext (payload_len) | tag (tag_len)]
 *                    must be contiguous at data_off)
 * @dst_off:     in: output byte offset in WC mmap arena when
 *                   (flags & ZX_SEC_OP_F_SEP_DST); ignored for in-place ops
 * @aad_off:     in: byte offset in WC mmap arena for AAD when aad_len > 0
 * @payload_len: in: plaintext/cipher body byte length (excludes tag_len & aad_len)
 * @flags:       in: ZX_SEC_OP_F_* bitmask (0 = in-place at data_off)
 * @status:      out: per-op completion code (0 = OK, -EBADMSG = auth fail, <0 err)
 * @iv:          in: 12B GCM nonce in iv[0..11], or 16B RFC3610 CCM / CTR / CBC IV
 * @user_cookie: in: opaque caller cookie preserved untouched across completion
 * @reserved:    must be 0
 */
struct zx_sec_op {
	__u32 sess_id;
	__u8  dir;
	__u8  tag_len;
	__u16 aad_len;
	__u32 data_off;
	__u32 dst_off;
	__u32 aad_off;
	__u32 payload_len;
	__u32 flags;
	__s32 status;
	__u8  iv[16];
	__u64 user_cookie;
	__u64 reserved;
};

/**
 * struct zx_sec_batch - Batched submission ioctl argument
 * @ops_ptr:        in: user pointer to struct zx_sec_op[count]
 * @count:          in: number of operations (1 .. ZX_SEC_MAX_BATCH)
 * @done:           out: number of operations processed
 * @poll_completed: out: 1 if completed purely in adaptive spin-poll (0 IRQs),
 *                       0 if GIC_SPI 175 interrupt wakeup was used
 * @reserved:       must be 0
 */
struct zx_sec_batch {
	__u64 ops_ptr;
	__u32 count;
	__u32 done;
	__u32 poll_completed;
	__u32 reserved;
};

#define ZX_SEC_IOC_GET_INFO	_IOR(ZX_SEC_IOC_MAGIC, 0x01, struct zx_sec_info)
#define ZX_SEC_IOC_INIT_ARENA	_IOWR(ZX_SEC_IOC_MAGIC, 0x02, struct zx_sec_arena_req)
#define ZX_SEC_IOC_ALLOC_SESS	_IOWR(ZX_SEC_IOC_MAGIC, 0x03, struct zx_sec_sess_req)
#define ZX_SEC_IOC_FREE_SESS	_IOW(ZX_SEC_IOC_MAGIC, 0x04, __u32)
#define ZX_SEC_IOC_SUBMIT_BATCH	_IOWR(ZX_SEC_IOC_MAGIC, 0x05, struct zx_sec_batch)

#endif /* _UAPI_LINUX_ZX279133_SEC_H */
