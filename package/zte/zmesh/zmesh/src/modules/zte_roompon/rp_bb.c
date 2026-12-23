// SPDX-License-Identifier: GPL-2.0-only
/*
 * RoomPON module: JSON reply builder and argument table (see rp_bb.h).
 */
#include "rp_bb.h"

void rp_bb_free(struct rp_bb *b)
{
	if (b->head)
		json_object_put(b->head);
	b->head = NULL;
	b->top = 0;
}

void rp_bb_init(struct rp_bb *b)
{
	rp_bb_free(b);
	b->head = json_object_new_object();
	b->stk[0] = b->head;
	b->top = 0;
}

void rp_bb_add(struct rp_bb *b, const char *name, json_object *v)
{
	json_object *cur;

	if (!b->head)
		rp_bb_init(b);
	cur = b->stk[b->top];
	if (json_object_is_type(cur, json_type_array))
		json_object_array_add(cur, v);
	else if (name)
		json_object_object_add(cur, name, v);
	else
		json_object_put(v);
}

void rp_bb_add_string(struct rp_bb *b, const char *name, const char *v)
{
	rp_bb_add(b, name, json_object_new_string(v ? v : ""));
}

void rp_bb_add_bool(struct rp_bb *b, const char *name, bool v)
{
	rp_bb_add(b, name, json_object_new_boolean(v));
}

void rp_bb_add_u32(struct rp_bb *b, const char *name, uint32_t v)
{
	/* printed as signed 32 bit, as blobmsg_format_json did */
	rp_bb_add(b, name, json_object_new_int((int32_t)v));
}

void rp_bb_add_u64(struct rp_bb *b, const char *name, uint64_t v)
{
	rp_bb_add(b, name, json_object_new_int64((int64_t)v));
}

void rp_bb_add_json(struct rp_bb *b, const char *name, json_object *o)
{
	rp_bb_add(b, name, o ? json_object_get(o) : json_object_new_object());
}

static void *bb_open(struct rp_bb *b, const char *name, json_object *n)
{
	if (!b->head)
		rp_bb_init(b);
	if (b->top + 1 >= RP_BB_DEPTH) {
		json_object_put(n);
		return NULL;
	}
	rp_bb_add(b, name, n);
	b->stk[++b->top] = n;
	return n;
}

void *rp_bb_open_table(struct rp_bb *b, const char *name)
{
	return bb_open(b, name, json_object_new_object());
}

void *rp_bb_open_array(struct rp_bb *b, const char *name)
{
	return bb_open(b, name, json_object_new_array());
}

void rp_bb_close(struct rp_bb *b, void *cookie)
{
	if (cookie && b->top > 0 && b->stk[b->top] == cookie)
		b->top--;
}

void rp_args_parse(const struct rp_policy *pol, int n, json_object **tb, json_object *args)
{
	int i;

	for (i = 0; i < n; i++) {
		json_object *v = NULL;
		bool ok = false;

		tb[i] = NULL;
		if (!args || !pol[i].name || !json_object_is_type(args, json_type_object) ||
		    !json_object_object_get_ex(args, pol[i].name, &v) || !v)
			continue;
		switch (pol[i].type) {
		case RP_T_STRING:
			ok = json_object_is_type(v, json_type_string);
			break;
		case RP_T_TABLE:
			ok = json_object_is_type(v, json_type_object);
			break;
		case RP_T_BOOL:
			/* JSON true/false, or 0/1 */
			ok = json_object_is_type(v, json_type_boolean) ||
			     json_object_is_type(v, json_type_int);
			break;
		case RP_T_INT:
			ok = json_object_is_type(v, json_type_int);
			break;
		}
		if (ok)
			tb[i] = v;
	}
}

const char *rp_arg_string(json_object *a)
{
	const char *s = a ? json_object_get_string(a) : NULL;

	return s ? s : "";
}

bool rp_arg_bool(json_object *a)
{
	return a && json_object_get_boolean(a);
}

uint32_t rp_arg_u32(json_object *a)
{
	int64_t v = a ? json_object_get_int64(a) : 0;

	return v < 0 ? 0 : (uint32_t)v;
}
