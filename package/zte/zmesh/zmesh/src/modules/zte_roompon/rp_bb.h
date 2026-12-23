/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * RoomPON module: JSON reply builder and argument table on json-c objects,
 * in the shape of the libubox blobmsg calls.
 */
#ifndef ZTE_ROOMPON_BB_H
#define ZTE_ROOMPON_BB_H

#include <stdbool.h>
#include <stdint.h>

#include <json-c/json.h>

#define RP_BB_DEPTH 8

struct rp_bb {
	json_object *head;		/* the reply object */
	json_object *stk[RP_BB_DEPTH];	/* open tables / arrays, stk[0] = head */
	int top;
};

void rp_bb_init(struct rp_bb *b);
void rp_bb_free(struct rp_bb *b);

/* Add v (reference taken) under name, or append when inside an array. */
void rp_bb_add(struct rp_bb *b, const char *name, json_object *v);
void rp_bb_add_string(struct rp_bb *b, const char *name, const char *v);
void rp_bb_add_bool(struct rp_bb *b, const char *name, bool v);
void rp_bb_add_u32(struct rp_bb *b, const char *name, uint32_t v);
void rp_bb_add_u64(struct rp_bb *b, const char *name, uint64_t v);
/* A new reference to o (shared, not copied). */
void rp_bb_add_json(struct rp_bb *b, const char *name, json_object *o);

void *rp_bb_open_table(struct rp_bb *b, const char *name);
void *rp_bb_open_array(struct rp_bb *b, const char *name);
void rp_bb_close(struct rp_bb *b, void *cookie);

/* Argument table (blobmsg_parse): a key of the wrong type is left out. */
enum { RP_T_STRING, RP_T_TABLE, RP_T_BOOL, RP_T_INT };

struct rp_policy {
	const char *name;
	int type;
};

void rp_args_parse(const struct rp_policy *pol, int n, json_object **tb, json_object *args);
const char *rp_arg_string(json_object *a);
bool rp_arg_bool(json_object *a);
uint32_t rp_arg_u32(json_object *a);

#endif /* ZTE_ROOMPON_BB_H */
