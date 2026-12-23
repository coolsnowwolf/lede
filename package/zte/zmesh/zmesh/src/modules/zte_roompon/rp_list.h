/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Minimal intrusive doubly linked list for the RoomPON module (the subset
 * of the usual list.h API that the slave/session/request tables use).
 */
#ifndef ZTE_ROOMPON_LIST_H
#define ZTE_ROOMPON_LIST_H

#include <stdbool.h>
#include <stddef.h>

struct list_head {
	struct list_head *next, *prev;
};

#ifndef container_of
#define container_of(ptr, type, member) \
	((type *)(void *)((char *)(ptr) - offsetof(type, member)))
#endif

#define LIST_HEAD_INIT(name) { &(name), &(name) }
#define LIST_HEAD(name) struct list_head name = LIST_HEAD_INIT(name)

static inline void INIT_LIST_HEAD(struct list_head *h)
{
	h->next = h;
	h->prev = h;
}

static inline bool list_empty(const struct list_head *h)
{
	return h->next == h;
}

static inline void list_add_tail(struct list_head *n, struct list_head *h)
{
	n->prev = h->prev;
	n->next = h;
	h->prev->next = n;
	h->prev = n;
}

static inline void list_del(struct list_head *e)
{
	e->prev->next = e->next;
	e->next->prev = e->prev;
	e->next = e;
	e->prev = e;
}

#define list_entry(ptr, type, member) container_of(ptr, type, member)
#define list_first_entry(h, type, member) list_entry((h)->next, type, member)

#define list_for_each_entry(p, h, member)					\
	for (p = list_entry((h)->next, __typeof__(*p), member);			\
	     &p->member != (h);							\
	     p = list_entry(p->member.next, __typeof__(*p), member))

#define list_for_each_entry_safe(p, n, h, member)				\
	for (p = list_entry((h)->next, __typeof__(*p), member),			\
	     n = list_entry(p->member.next, __typeof__(*p), member);		\
	     &p->member != (h);							\
	     p = n, n = list_entry(n->member.next, __typeof__(*n), member))

#endif /* ZTE_ROOMPON_LIST_H */
