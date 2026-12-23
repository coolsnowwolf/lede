/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * RoomPON module event layer: file descriptors and one-shot timers driven
 * by the zmeshd loop (fill_pollfds / on_pollfds), in the shape of the
 * libubox uloop calls. Single threaded; callbacks run in the zmeshd loop
 * and must not block.
 */
#ifndef ZTE_ROOMPON_EV_H
#define ZTE_ROOMPON_EV_H

#include <poll.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "rp_list.h"

#define RP_EV_READ	1U
#define RP_EV_WRITE	2U

/* most fds handed to the daemon poll (see ZMESHD_IR_MAX_MOD_PFDS) */
#define RP_EV_MAX_FDS	48U

struct rp_fd;
typedef void (*rp_fd_cb)(struct rp_fd *u, unsigned int events);

struct rp_fd {
	struct list_head list;
	int fd;
	unsigned int flags;
	bool registered;
	rp_fd_cb cb;
};

struct rp_tmo;
typedef void (*rp_tmo_cb)(struct rp_tmo *t);

struct rp_tmo {
	struct list_head list;
	bool pending;
	uint64_t when;		/* monotonic ms */
	rp_tmo_cb cb;
};

uint64_t rp_now_ms(void);

/* (Re)register u for the given RP_EV_* flags. */
int rp_fd_add(struct rp_fd *u, unsigned int flags);
void rp_fd_delete(struct rp_fd *u);

void rp_tmo_set(struct rp_tmo *t, int ms);
void rp_tmo_cancel(struct rp_tmo *t);

/* Number of registered fds. */
size_t rp_ev_fd_count(void);

/* Poll entries for the registered fds; lowers *timeout_ms to the next timer. */
size_t rp_ev_fill(struct pollfd *pfds, size_t max, int *timeout_ms);

/*
 * The entries rp_ev_fill handed out, after poll: fd callbacks for those
 * ready, then the due timers.
 */
void rp_ev_dispatch(const struct pollfd *pfds, size_t n);

/* poll(.., 0) over all registered fds and the due timers (tick fallback). */
void rp_ev_pump(void);

void rp_ev_run_timers(void);

#endif /* ZTE_ROOMPON_EV_H */
