/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Header-only C11 zero-copy SDK for /dev/zx279133-sec (BTTL SEC Queue 1)
 */
#ifndef ZX_SEC_SDK_H
#define ZX_SEC_SDK_H

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "zx279133_sec.h"

struct zx_sec_handle {
	int fd;
	uint8_t *arena;
	struct zx_sec_info info;
};

static inline int zx_sec_open(struct zx_sec_handle *h, uint32_t req_arena_size)
{
	void *map;

	if (!h)
		return -EINVAL;
	memset(h, 0, sizeof(*h));
	h->fd = open(ZX_SEC_DEV_PATH, O_RDWR | O_CLOEXEC);
	if (h->fd < 0)
		return -errno;

	if (req_arena_size > 0) {
		struct zx_sec_arena_req areq = {
			.size = req_arena_size,
			.flags = 0,
		};

		if (ioctl(h->fd, ZX_SEC_IOC_INIT_ARENA, &areq) < 0) {
			int err = -errno;

			close(h->fd);
			h->fd = -1;
			return err;
		}
	}

	if (ioctl(h->fd, ZX_SEC_IOC_GET_INFO, &h->info) < 0) {
		int err = -errno;

		close(h->fd);
		h->fd = -1;
		return err;
	}

	if (h->info.abi_version != ZX_SEC_ABI_VERSION ||
	    h->info.slot_size == 0 ||
	    h->info.arena_size < ZX_SEC_MIN_ARENA_SIZE ||
	    h->info.arena_size < h->info.slot_size) {
		close(h->fd);
		h->fd = -1;
		return -EPROTO;
	}
	if (req_arena_size > 0 && h->info.arena_size < req_arena_size) {
		close(h->fd);
		h->fd = -1;
		return -ENOSPC;
	}

	map = mmap(NULL, h->info.arena_size, PROT_READ | PROT_WRITE,
		   MAP_SHARED, h->fd, 0);
	if (map == MAP_FAILED) {
		int err = -errno;

		close(h->fd);
		h->fd = -1;
		return err;
	}

	h->arena = (uint8_t *)map;
	return 0;
}

static inline void zx_sec_close(struct zx_sec_handle *h)
{
	if (!h)
		return;
	if (h->arena && h->info.arena_size) {
		munmap(h->arena, h->info.arena_size);
		h->arena = NULL;
	}
	if (h->fd >= 0) {
		close(h->fd);
		h->fd = -1;
	}
}

static inline int zx_sec_sess_alloc(struct zx_sec_handle *h,
				    enum zx_sec_alg alg,
				    const void *key, uint32_t key_len,
				    uint32_t *out_sess_id)
{
	struct zx_sec_sess_req req;
	int rc;

	if (!h || h->fd < 0 || !key || !out_sess_id ||
	    !key_len || key_len > ZX_SEC_MAX_KEY_SIZE)
		return -EINVAL;

	memset(&req, 0, sizeof(req));
	req.alg = (uint32_t)alg;
	req.key_len = key_len;
	memcpy(req.key, key, key_len);

	rc = ioctl(h->fd, ZX_SEC_IOC_ALLOC_SESS, &req);
	for (size_t i = 0; i < sizeof(req.key); i++)
		((volatile uint8_t *)req.key)[i] = 0;
	if (rc < 0)
		return -errno;

	*out_sess_id = req.sess_id;
	return 0;
}

static inline int zx_sec_sess_free(struct zx_sec_handle *h, uint32_t sess_id)
{
	if (!h || h->fd < 0)
		return -EINVAL;
	if (ioctl(h->fd, ZX_SEC_IOC_FREE_SESS, &sess_id) < 0)
		return -errno;
	return 0;
}

static inline int zx_sec_submit_batch(struct zx_sec_handle *h,
				      struct zx_sec_op *ops, uint32_t count,
				      bool *out_poll_hit)
{
	struct zx_sec_batch batch = {
		.ops_ptr = (uint64_t)(uintptr_t)ops,
		.count = count,
	};

	if (!h || h->fd < 0 || !ops || !count || count > ZX_SEC_MAX_BATCH)
		return -EINVAL;
	if (ioctl(h->fd, ZX_SEC_IOC_SUBMIT_BATCH, &batch) < 0)
		return -errno;
	if (out_poll_hit)
		*out_poll_hit = (batch.poll_completed != 0);
	return 0;
}

static inline uint8_t *zx_sec_slot_ptr(const struct zx_sec_handle *h,
				       uint32_t slot_idx, uint32_t *out_off)
{
	uint32_t off;

	if (!h || !h->arena || !h->info.slot_size ||
	    slot_idx >= h->info.arena_size / h->info.slot_size)
		return NULL;

	off = slot_idx * h->info.slot_size;
	if (out_off)
		*out_off = off;
	return h->arena + off;
}

#endif /* ZX_SEC_SDK_H */
