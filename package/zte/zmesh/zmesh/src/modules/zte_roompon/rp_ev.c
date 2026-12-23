// SPDX-License-Identifier: GPL-2.0-only
/*
 * RoomPON module event layer (see rp_ev.h).
 */
#include <time.h>

#include "rp_ev.h"

static LIST_HEAD(fds);
static LIST_HEAD(timers);

/* fill order of the last rp_ev_fill, for rp_ev_dispatch */
static struct rp_fd *snap[RP_EV_MAX_FDS];
static size_t n_snap;

uint64_t rp_now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

int rp_fd_add(struct rp_fd *u, unsigned int flags)
{
	if (!u || u->fd < 0)
		return -1;
	u->flags = flags;
	if (!u->registered) {
		list_add_tail(&u->list, &fds);
		u->registered = true;
	}
	return 0;
}

void rp_fd_delete(struct rp_fd *u)
{
	size_t i;

	if (!u || !u->registered)
		return;
	list_del(&u->list);
	u->registered = false;
	u->flags = 0;
	for (i = 0; i < n_snap; i++)
		if (snap[i] == u)
			snap[i] = NULL;
}

void rp_tmo_set(struct rp_tmo *t, int ms)
{
	if (!t)
		return;
	if (ms < 0)
		ms = 0;
	if (t->pending)
		list_del(&t->list);
	t->when = rp_now_ms() + (uint64_t)ms;
	t->pending = true;
	list_add_tail(&t->list, &timers);
}

void rp_tmo_cancel(struct rp_tmo *t)
{
	if (!t || !t->pending)
		return;
	list_del(&t->list);
	t->pending = false;
}

size_t rp_ev_fd_count(void)
{
	struct rp_fd *u;
	size_t n = 0;

	list_for_each_entry(u, &fds, list)
		n++;
	return n;
}

size_t rp_ev_fill(struct pollfd *pfds, size_t max, int *timeout_ms)
{
	struct rp_fd *u;
	struct rp_tmo *t;
	uint64_t now = rp_now_ms();
	size_t n = 0;

	if (max > RP_EV_MAX_FDS)
		max = RP_EV_MAX_FDS;
	list_for_each_entry(u, &fds, list) {
		if (n >= max)
			break;
		pfds[n].fd = u->fd;
		pfds[n].events = (short)(((u->flags & RP_EV_READ) ? POLLIN : 0) |
					 ((u->flags & RP_EV_WRITE) ? POLLOUT : 0));
		pfds[n].revents = 0;
		snap[n] = u;
		n++;
	}
	n_snap = n;
	if (timeout_ms) {
		list_for_each_entry(t, &timers, list) {
			uint64_t d = t->when > now ? t->when - now : 0;

			if (*timeout_ms < 0 || d < (uint64_t)*timeout_ms)
				*timeout_ms = (int)d;
		}
	}
	return n;
}

static bool fd_registered(const struct rp_fd *p)
{
	struct rp_fd *u;

	list_for_each_entry(u, &fds, list)
		if (u == p)
			return true;
	return false;
}

void rp_ev_run_timers(void)
{
	unsigned int guard = 0;

	/* earliest due first; a callback may set or cancel any timer */
	while (guard++ < 1024) {
		struct rp_tmo *t, *best = NULL;
		uint64_t now = rp_now_ms();

		list_for_each_entry(t, &timers, list)
			if (t->when <= now && (!best || t->when < best->when))
				best = t;
		if (!best)
			break;
		list_del(&best->list);
		best->pending = false;
		if (best->cb)
			best->cb(best);
	}
}

void rp_ev_dispatch(const struct pollfd *pfds, size_t n)
{
	size_t i;

	if (n > n_snap)
		n = n_snap;
	for (i = 0; pfds && i < n; i++) {
		struct rp_fd *u = snap[i];
		unsigned int ev = 0;
		short re = pfds[i].revents;

		if (!re || !u || !fd_registered(u) || u->fd != pfds[i].fd)
			continue;
		if (re & (POLLIN | POLLHUP | POLLERR | POLLNVAL))
			ev |= RP_EV_READ;
		if (re & (POLLOUT | POLLHUP | POLLERR | POLLNVAL))
			ev |= RP_EV_WRITE;
		ev &= u->flags;
		if (ev && u->cb)
			u->cb(u, ev);
	}
	n_snap = 0;
	rp_ev_run_timers();
}

void rp_ev_pump(void)
{
	struct pollfd p[RP_EV_MAX_FDS];
	size_t n = rp_ev_fill(p, RP_EV_MAX_FDS, NULL);

	if (n && poll(p, (nfds_t)n, 0) <= 0) {
		size_t i;

		for (i = 0; i < n; i++)
			p[i].revents = 0;
	}
	rp_ev_dispatch(p, n);
}
