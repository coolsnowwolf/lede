/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmeshd_ir.c — Controller-side IR Translator & Hybrid Module Engine
 *
 * Responsibilities:
 *  - Validate & register compile-time builtin protocol modules
 *  - Dynamically load *.so / *.dylib modules via dlopen() (unless ZMESH_STATIC_ONLY)
 *  - Parse declarative JSON device profiles (zero external JSON library)
 *  - Single-pass score-based Wire <-> Canonical IR translation
 */
#include "zmeshd_ir.h"

#include <dirent.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef ZMESH_STATIC_ONLY
#include <dlfcn.h>
#endif

/* Compile-time ABI v3 layout lock on LP64 / AArch64 targets */
_Static_assert(sizeof(void *) != 8U || sizeof(struct zmesh_mod_desc) == 72U,
	       "ABI v3 struct zmesh_mod_desc size changed from 72 bytes");
_Static_assert(sizeof(void *) != 8U || sizeof(struct zmesh_proto_ops) == 80U,
	       "ABI v3 struct zmesh_proto_ops size changed from 80 bytes");
_Static_assert(sizeof(void *) != 8U ||
	       (offsetof(struct zmesh_proto_ops, exec_action) == 48U &&
		offsetof(struct zmesh_proto_ops, ipc_call) == 56U),
	       "ABI v3: zmesh_proto_ops additions must follow the v2 ops");
_Static_assert(sizeof(void *) != 8U ||
	       (offsetof(struct zmesh_mod_host_api, bridge_if) == 248U &&
		offsetof(struct zmesh_mod_host_api, is_controller) == 480U &&
		offsetof(struct zmesh_mod_host_api, fronthaul) == 488U &&
		offsetof(struct zmesh_mod_host_api, peer_admitted) == 496U),
	       "ABI v3: the v2 part of zmesh_mod_host_api moved");
_Static_assert(sizeof(void *) != 8U ||
	       (offsetof(struct zmesh_mod_host_api, run_dir) == 504U &&
		sizeof(struct zmesh_mod_host_api) == 528U),
	       "ABI v3 struct zmesh_mod_host_api size changed from 528 bytes");
_Static_assert(sizeof(struct zmesh_host_fronthaul) == 2770U,
	       "ABI v3 struct zmesh_host_fronthaul size changed from 2770 bytes");

static bool ends_with(const char *str, const char *suffix)
{
	size_t slen, suflen;

	if (!str || !suffix)
		return false;
	slen = strlen(str);
	suflen = strlen(suffix);
	if (slen < suflen)
		return false;
	return strcmp(str + slen - suflen, suffix) == 0;
}

static zmesh_err_t validate_desc(const struct zmesh_mod_desc *desc)
{
	if (!desc || !desc->id || !desc->id[0] || !desc->name || !desc->version)
		return ZMESH_ERR_INVAL;
	if (desc->abi_version != ZMESH_MOD_ABI_VERSION)
		return ZMESH_ERR_ABI_MISMATCH;
	if (desc->struct_size != sizeof(struct zmesh_mod_desc))
		return ZMESH_ERR_ABI_MISMATCH;
	if (desc->kind == ZMESH_MOD_KIND_PROTOCOL &&
	    (!desc->proto_ops || !desc->proto_ops->match_frame || !desc->proto_ops->decode_to_ir))
		return ZMESH_ERR_INVAL;
	return ZMESH_OK;
}

void zmeshd_ir_init(struct zmeshd_ir_ctx *ctx)
{
	if (!ctx)
		return;
	memset(ctx, 0, sizeof(*ctx));
}

void zmeshd_ir_destroy(struct zmeshd_ir_ctx *ctx)
{
	size_t i;

	if (!ctx)
		return;
#ifndef ZMESH_STATIC_ONLY
	for (i = 0U; i < ctx->module_count; ++i) {
		if (ctx->modules[i].is_dynamic && ctx->modules[i].dl_handle) {
			(void)dlclose(ctx->modules[i].dl_handle);
			ctx->modules[i].dl_handle = NULL;
		}
	}
#else
	(void)i;
#endif
	memset(ctx, 0, sizeof(*ctx));
}

const struct zmeshd_ir_mod_entry *zmeshd_ir_find_module(const struct zmeshd_ir_ctx *ctx,
							const char *id)
{
	size_t i;

	if (!ctx || !id)
		return NULL;
	for (i = 0U; i < ctx->module_count; ++i) {
		if (ctx->modules[i].desc && strcmp(ctx->modules[i].desc->id, id) == 0)
			return &ctx->modules[i];
	}
	return NULL;
}

const struct zmesh_device_profile *zmeshd_ir_find_profile(const struct zmeshd_ir_ctx *ctx,
							  const char *id)
{
	size_t i;

	if (!ctx || !id)
		return NULL;
	for (i = 0U; i < ctx->profile_count; ++i) {
		if (strcmp(ctx->profiles[i].id, id) == 0)
			return &ctx->profiles[i];
	}
	return NULL;
}

zmesh_err_t zmeshd_ir_register_builtin(struct zmeshd_ir_ctx *ctx,
				       const struct zmesh_mod_desc *desc)
{
	zmesh_err_t rc;
	struct zmeshd_ir_mod_entry *e;

	if (!ctx)
		return ZMESH_ERR_INVAL;
	rc = validate_desc(desc);
	if (rc != ZMESH_OK)
		return rc;
	if (zmeshd_ir_find_module(ctx, desc->id) != NULL)
		return ZMESH_ERR_EXIST;
	if (ctx->module_count >= ZMESHD_IR_MAX_MODULES)
		return ZMESH_ERR_NOSPC;

	e = &ctx->modules[ctx->module_count++];
	memset(e, 0, sizeof(*e));
	e->desc = desc;
	e->is_dynamic = false;
	e->enabled = true;
	(void)snprintf(e->source_path, sizeof(e->source_path), "builtin");
	return ZMESH_OK;
}

zmesh_err_t zmeshd_ir_load_plugin_file(struct zmeshd_ir_ctx *ctx, const char *path)
{
#ifdef ZMESH_STATIC_ONLY
	(void)ctx;
	(void)path;
	return ZMESH_ERR_UNSUPPORTED;
#else
	void *handle;
	union {
		void                 *obj;
		zmesh_mod_get_desc_fn fn;
	} sym;
	const struct zmesh_mod_desc *desc;
	zmesh_err_t rc;
	struct zmeshd_ir_mod_entry *e;

	if (!ctx || !path || !path[0])
		return ZMESH_ERR_INVAL;
	if (ctx->module_count >= ZMESHD_IR_MAX_MODULES)
		return ZMESH_ERR_NOSPC;

	handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
	if (!handle)
		return ZMESH_ERR_DLOPEN;

	sym.obj = dlsym(handle, ZMESH_MOD_ENTRY_SYMBOL);
	if (!sym.obj) {
		(void)dlclose(handle);
		return ZMESH_ERR_ABI_MISMATCH;
	}

	desc = sym.fn();
	rc = validate_desc(desc);
	if (rc != ZMESH_OK) {
		(void)dlclose(handle);
		return rc;
	}
	if (zmeshd_ir_find_module(ctx, desc->id) != NULL) {
		(void)dlclose(handle);
		return ZMESH_ERR_EXIST;
	}

	e = &ctx->modules[ctx->module_count++];
	memset(e, 0, sizeof(*e));
	e->desc = desc;
	e->dl_handle = handle;
	e->is_dynamic = true;
	e->enabled = true;
	(void)snprintf(e->source_path, sizeof(e->source_path), "%s", path);
	return ZMESH_OK;
#endif
}

int zmeshd_ir_scan_module_dir(struct zmeshd_ir_ctx *ctx, const char *dir_path)
{
	DIR *dir;
	struct dirent *de;
	int loaded = 0;

	if (!ctx || !dir_path || !dir_path[0])
		return 0;
	dir = opendir(dir_path);
	if (!dir)
		return 0;

	while ((de = readdir(dir)) != NULL) {
		char full[512];

		if (de->d_name[0] == '.')
			continue;
		if (!ends_with(de->d_name, ".so") && !ends_with(de->d_name, ".dylib"))
			continue;
		if (snprintf(full, sizeof(full), "%s/%s", dir_path, de->d_name) >= (int)sizeof(full))
			continue;
		if (zmeshd_ir_load_plugin_file(ctx, full) == ZMESH_OK)
			loaded++;
	}
	(void)closedir(dir);
	return loaded;
}

/* Lightweight zero-dependency JSON field extractors for flat profile descriptors */
static bool extract_json_str(const char *json, const char *key, char *out, size_t out_sz)
{
	char pat[64];
	const char *p, *q;
	size_t n = 0U;

	if (!json || !key || !out || out_sz == 0U)
		return false;
	out[0] = '\0';
	if (snprintf(pat, sizeof(pat), "\"%s\"", key) >= (int)sizeof(pat))
		return false;

	p = strstr(json, pat);
	if (!p)
		return false;
	p += strlen(pat);
	while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
		p++;
	if (*p != ':')
		return false;
	p++;
	while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
		p++;
	if (*p != '"')
		return false;
	p++;
	q = p;
	while (*q && *q != '"' && n + 1U < out_sz) {
		if (*q == '\\' && q[1] != '\0')
			q++;
		out[n++] = *q++;
	}
	out[n] = '\0';
	return (*q == '"');
}

static bool extract_json_int(const char *json, const char *key, int *out)
{
	char pat[64];
	const char *p;
	char *endp = NULL;
	long v;

	if (!json || !key || !out)
		return false;
	if (snprintf(pat, sizeof(pat), "\"%s\"", key) >= (int)sizeof(pat))
		return false;
	p = strstr(json, pat);
	if (!p)
		return false;
	p += strlen(pat);
	while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
		p++;
	if (*p != ':')
		return false;
	p++;
	while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
		p++;
	if (*p == '"')
		p++;
	v = strtol(p, &endp, 10);
	if (endp == p)
		return false;
	*out = (int)v;
	return true;
}

zmesh_err_t zmeshd_ir_load_profile_file(struct zmeshd_ir_ctx *ctx, const char *path)
{
	FILE *fp;
	char *buf;
	size_t nread;
	struct zmesh_device_profile *prof;
	char id_tmp[48];
	char dialect_str[32];
	int off_db = 0;

	if (!ctx || !path || !path[0])
		return ZMESH_ERR_INVAL;
	if (ctx->profile_count >= ZMESHD_IR_MAX_PROFILES)
		return ZMESH_ERR_NOSPC;

	fp = fopen(path, "rb");
	if (!fp)
		return ZMESH_ERR_IO;
	buf = (char *)malloc(4096U);
	if (!buf) {
		(void)fclose(fp);
		return ZMESH_ERR_NOMEM;
	}
	nread = fread(buf, 1U, 4095U, fp);
	(void)fclose(fp);
	buf[nread] = '\0';

	if (!extract_json_str(buf, "id", id_tmp, sizeof(id_tmp)) || !id_tmp[0]) {
		free(buf);
		return ZMESH_ERR_PARSE;
	}
	if (zmeshd_ir_find_profile(ctx, id_tmp) != NULL) {
		free(buf);
		return ZMESH_ERR_EXIST;
	}

	prof = &ctx->profiles[ctx->profile_count];
	memset(prof, 0, sizeof(*prof));
	(void)snprintf(prof->id, sizeof(prof->id), "%s", id_tmp);
	(void)extract_json_str(buf, "vendor", prof->vendor, sizeof(prof->vendor));
	(void)extract_json_str(buf, "model", prof->model, sizeof(prof->model));
	if (extract_json_str(buf, "dialect", dialect_str, sizeof(dialect_str)))
		prof->dialect = zmesh_dialect_from_name(dialect_str);
	(void)extract_json_str(buf, "bridge", prof->bridge, sizeof(prof->bridge));
	(void)extract_json_str(buf, "preempt_stop", prof->preempt_stop, sizeof(prof->preempt_stop));
	(void)extract_json_str(buf, "preempt_protect", prof->preempt_protect, sizeof(prof->preempt_protect));
	(void)extract_json_str(buf, "quirks", prof->quirks, sizeof(prof->quirks));
	if (extract_json_int(buf, "rssi_offset_db", &off_db)) {
		if (off_db < -12)
			off_db = -12;
		else if (off_db > 12)
			off_db = 12;
		prof->rssi_offset_db = (int8_t)off_db;
	}
	(void)snprintf(prof->source_path, sizeof(prof->source_path), "%s", path);

	ctx->profile_count++;
	free(buf);
	return ZMESH_OK;
}

int zmeshd_ir_scan_profile_dir(struct zmeshd_ir_ctx *ctx, const char *dir_path)
{
	DIR *dir;
	struct dirent *de;
	int loaded = 0;

	if (!ctx || !dir_path || !dir_path[0])
		return 0;
	dir = opendir(dir_path);
	if (!dir)
		return 0;

	while ((de = readdir(dir)) != NULL) {
		char full[512];

		if (de->d_name[0] == '.' || !ends_with(de->d_name, ".json"))
			continue;
		if (snprintf(full, sizeof(full), "%s/%s", dir_path, de->d_name) >= (int)sizeof(full))
			continue;
		if (zmeshd_ir_load_profile_file(ctx, full) == ZMESH_OK)
			loaded++;
	}
	(void)closedir(dir);
	return loaded;
}

zmesh_err_t zmeshd_ir_translate_rx(struct zmeshd_ir_ctx *ctx,
				   const struct zmesh_rx_frame *rx,
				   struct zmesh_ir_event *ev_out)
{
	size_t i;
	int best_score = 0;
	struct zmeshd_ir_mod_entry *best = NULL;
	zmesh_err_t rc;

	if (!ctx || !rx || !ev_out)
		return ZMESH_ERR_INVAL;
	memset(ev_out, 0, sizeof(*ev_out));

	for (i = 0U; i < ctx->module_count; ++i) {
		struct zmeshd_ir_mod_entry *e = &ctx->modules[i];
		int score;

		if (!e->enabled || !e->desc || !e->desc->proto_ops || !e->desc->proto_ops->match_frame)
			continue;
		score = e->desc->proto_ops->match_frame(rx);
		if (score > best_score) {
			best_score = score;
			best = e;
		}
	}
	if (!best)
		return ZMESH_ERR_UNSUPPORTED;

	rc = best->desc->proto_ops->decode_to_ir(rx, ev_out);
	if (rc == ZMESH_OK) {
		best->rx_matched++;
		(void)snprintf(ev_out->source_proto, sizeof(ev_out->source_proto),
			       "%s", best->desc->id);
	}
	return rc;
}

zmesh_err_t zmeshd_ir_lower_intent(struct zmeshd_ir_ctx *ctx,
				   const struct zmesh_node_ir *target,
				   const struct zmesh_intent_ir *intent,
				   struct zmesh_tx_frame *tx_out)
{
	size_t i;

	if (!ctx || !target || !intent || !tx_out)
		return ZMESH_ERR_INVAL;

	for (i = 0U; i < ctx->module_count; ++i) {
		struct zmeshd_ir_mod_entry *e = &ctx->modules[i];

		if (!e->enabled || !e->desc || !e->desc->proto_ops ||
		    !e->desc->proto_ops->lower_intent)
			continue;
		if (strcmp(e->desc->id, target->proto_id) == 0) {
			zmesh_err_t rc = e->desc->proto_ops->lower_intent(target, intent, tx_out);

			if (rc == ZMESH_OK)
				e->tx_lowered++;
			return rc;
		}
	}
	return ZMESH_ERR_NOENT;
}

zmesh_err_t zmeshd_ir_lower_roam(struct zmeshd_ir_ctx *ctx,
				 const struct zmesh_node_ir *target,
				 const struct zmesh_roam_req_ir *req,
				 struct zmesh_tx_frame *tx_out)
{
	size_t i;

	if (!ctx || !target || !req || !tx_out)
		return ZMESH_ERR_INVAL;

	for (i = 0U; i < ctx->module_count; ++i) {
		struct zmeshd_ir_mod_entry *e = &ctx->modules[i];

		if (!e->enabled || !e->desc || !e->desc->proto_ops ||
		    !e->desc->proto_ops->lower_roam)
			continue;
		if (strcmp(e->desc->id, target->proto_id) == 0) {
			zmesh_err_t rc = e->desc->proto_ops->lower_roam(target, req, tx_out);

			if (rc == ZMESH_OK)
				e->tx_lowered++;
			return rc;
		}
	}
	return ZMESH_ERR_NOENT;
}

int zmeshd_ir_dispatch_rx_cmdu(struct zmeshd_ir_ctx *ctx,
			       const struct zmesh_mod_host_api *host,
			       const uint8_t src_mac[6], uint16_t msg_type,
			       uint16_t mid, uint8_t flags,
			       const uint8_t *tlv_buf, size_t tlv_len)
{
	size_t i;

	if (!ctx || !host || !src_mac || (!tlv_buf && tlv_len > 0U))
		return 0;

	for (i = 0U; i < ctx->module_count; ++i) {
		struct zmeshd_ir_mod_entry *e = &ctx->modules[i];
		int rc;

		if (!e->enabled || !e->desc || !e->desc->proto_ops ||
		    !e->desc->proto_ops->on_rx_cmdu)
			continue;
		rc = e->desc->proto_ops->on_rx_cmdu(host, src_mac, msg_type, mid,
						    flags, tlv_buf, tlv_len);
		if (rc > 0) {
			e->rx_matched++;
			return 1;
		}
	}
	return 0;
}

void zmeshd_ir_dispatch_tick(struct zmeshd_ir_ctx *ctx,
			     const struct zmesh_mod_host_api *host,
			     struct zmesh_node_ir *nodes, size_t node_count)
{
	size_t i;

	if (!ctx || !host)
		return;

	for (i = 0U; i < ctx->module_count; ++i) {
		struct zmeshd_ir_mod_entry *e = &ctx->modules[i];

		if (!e->enabled || !e->desc || !e->desc->proto_ops ||
		    !e->desc->proto_ops->on_tick)
			continue;
		e->desc->proto_ops->on_tick(host, nodes, node_count);
	}
}

zmesh_err_t zmeshd_ir_exec_action(struct zmeshd_ir_ctx *ctx,
				  const struct zmesh_mod_host_api *host,
				  struct zmesh_node_ir *target,
				  const struct zmesh_action_ir *act)
{
	size_t i;

	if (!ctx || !host || !target || !act)
		return ZMESH_ERR_INVAL;

	/* FG-ZRM-05: Strictly isolate bound proto_id — never fall through across vendor modules! */
	if (target->proto_id[0]) {
		for (i = 0U; i < ctx->module_count; ++i) {
			struct zmeshd_ir_mod_entry *e = &ctx->modules[i];

			if (!e->enabled || !e->desc || !e->desc->id)
				continue;
			if (strcmp(e->desc->id, target->proto_id) == 0) {
				zmesh_err_t rc;
				if (!e->desc->proto_ops || !e->desc->proto_ops->exec_action)
					return ZMESH_ERR_UNSUPPORTED;
				rc = e->desc->proto_ops->exec_action(host, target, act);
				if (rc == ZMESH_OK)
					e->tx_lowered++;
				return rc;
			}
		}
		return ZMESH_ERR_UNSUPPORTED;
	}

	for (i = 0U; i < ctx->module_count; ++i) {
		struct zmeshd_ir_mod_entry *e = &ctx->modules[i];
		zmesh_err_t rc;

		if (!e->enabled || !e->desc || !e->desc->id ||
		    !e->desc->proto_ops || !e->desc->proto_ops->exec_action)
			continue;
		rc = e->desc->proto_ops->exec_action(host, target, act);
		if (rc == ZMESH_OK) {
			e->tx_lowered++;
			return ZMESH_OK;
		}
	}

	return ZMESH_ERR_UNSUPPORTED;
}

int zmeshd_ir_mod_call(struct zmeshd_ir_ctx *ctx,
		       const struct zmesh_mod_host_api *host,
		       const char *module_id, const char *req, size_t req_len,
		       char *resp, size_t resp_sz)
{
	size_t i;

	if (!ctx || !host || !module_id || !req || !resp || resp_sz == 0U)
		return ZMESH_ERR_INVAL;
	resp[0] = '\0';
	for (i = 0U; i < ctx->module_count; ++i) {
		struct zmeshd_ir_mod_entry *e = &ctx->modules[i];

		if (!e->enabled || !e->desc || !e->desc->id ||
		    strcmp(e->desc->id, module_id) != 0)
			continue;
		if (!e->desc->proto_ops || !e->desc->proto_ops->ipc_call)
			return ZMESH_ERR_UNSUPPORTED;
		return e->desc->proto_ops->ipc_call(host, req, req_len, resp, resp_sz);
	}
	return ZMESH_ERR_NOENT;
}

size_t zmeshd_ir_fill_pollfds(struct zmeshd_ir_ctx *ctx, struct pollfd *pfds,
			      size_t max, int *timeout_ms)
{
	size_t i, used = 0U;

	if (!ctx)
		return 0U;
	ctx->pfd_span_count = 0U;
	for (i = 0U; i < ctx->module_count; ++i) {
		struct zmeshd_ir_mod_entry *e = &ctx->modules[i];
		struct zmeshd_ir_pfd_span *sp;
		size_t n = 0U;

		if (!e->enabled || !e->desc || !e->desc->proto_ops ||
		    !e->desc->proto_ops->on_pollfds)
			continue;
		if (e->desc->proto_ops->fill_pollfds && pfds && used < max) {
			n = e->desc->proto_ops->fill_pollfds(pfds + used, max - used, timeout_ms);
			if (n > max - used)
				n = max - used;
		}
		sp = &ctx->pfd_spans[ctx->pfd_span_count++];
		sp->mod = (uint16_t)i;
		sp->base = (uint16_t)used;
		sp->count = (uint16_t)n;
		used += n;
	}
	return used;
}

void zmeshd_ir_dispatch_pollfds(struct zmeshd_ir_ctx *ctx,
				const struct zmesh_mod_host_api *host,
				const struct pollfd *pfds, size_t n)
{
	size_t i;

	if (!ctx || !host)
		return;
	for (i = 0U; i < ctx->pfd_span_count; ++i) {
		const struct zmeshd_ir_pfd_span *sp = &ctx->pfd_spans[i];
		struct zmeshd_ir_mod_entry *e;

		if (sp->mod >= ctx->module_count)
			continue;
		e = &ctx->modules[sp->mod];
		if (!e->enabled || !e->desc || !e->desc->proto_ops ||
		    !e->desc->proto_ops->on_pollfds)
			continue;
		if ((size_t)sp->base + sp->count > n)
			continue;
		e->desc->proto_ops->on_pollfds(host, pfds ? pfds + sp->base : NULL, sp->count);
	}
	ctx->pfd_span_count = 0U;
}

static size_t append_str(char *buf, size_t sz, size_t pos, const char *s)
{
	size_t len = strlen(s);

	if (pos + 1U >= sz)
		return pos;
	if (pos + len >= sz)
		len = sz - pos - 1U;
	memcpy(buf + pos, s, len);
	buf[pos + len] = '\0';
	return pos + len;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 4, 5)))
#endif
static size_t append_jsonf(char *buf, size_t sz, size_t pos, const char *fmt, ...)
{
	va_list ap;
	int n;

	if (pos + 1U >= sz)
		return pos;
	va_start(ap, fmt);
	n = vsnprintf(buf + pos, sz - pos, fmt, ap);
	va_end(ap);
	if (n <= 0)
		return pos;
	if ((size_t)n >= sz - pos)
		return sz - 1U;
	return pos + (size_t)n;
}

size_t zmeshd_ir_dump_json(const struct zmeshd_ir_ctx *ctx, char *buf, size_t buf_sz)
{
	size_t pos = 0U;
	size_t i;
	char esc1[128], esc2[128], esc3[192];

	if (!ctx || !buf || buf_sz == 0U)
		return 0U;
	buf[0] = '\0';
	{
		char head[48];

		(void)snprintf(head, sizeof(head), "{\"abi_version\":%u,\"modules\":[",
			       (unsigned)ZMESH_MOD_ABI_VERSION);
		pos = append_str(buf, buf_sz, pos, head);
	}

	for (i = 0U; i < ctx->module_count; ++i) {
		const struct zmeshd_ir_mod_entry *e = &ctx->modules[i];
		const struct zmesh_mod_desc *d = e->desc;
		char oui_s[16] = "";

		if (!d)
			continue;
		if (d->has_oui) {
			(void)snprintf(oui_s, sizeof(oui_s), "%02X:%02X:%02X",
				       d->oui[0], d->oui[1], d->oui[2]);
		}
		zmesh_json_escape(esc1, sizeof(esc1), d->name);
		zmesh_json_escape(esc2, sizeof(esc2), d->vendor ? d->vendor : "");
		zmesh_json_escape(esc3, sizeof(esc3), e->source_path);
		pos = append_jsonf(buf, buf_sz, pos,
				   "%s{\"id\":\"%s\",\"name\":\"%s\",\"version\":\"%s\","
				   "\"vendor\":\"%s\",\"mode\":\"%s\",\"oui\":\"%s\","
				   "\"ethertype\":\"0x%04x\",\"caps\":%u,\"enabled\":%s,"
				   "\"experimental\":%s,"
				   "\"rx_matched\":%llu,\"tx_lowered\":%llu,\"source\":\"%s\"}",
				   (i > 0U) ? "," : "",
				   d->id, esc1, d->version, esc2,
				   e->is_dynamic ? "dynamic" : "builtin",
				   oui_s, (unsigned)d->ethertype, (unsigned)d->caps,
				   e->enabled ? "true" : "false",
				   ((d->caps & ZMESH_MOD_CAP_EXPERIMENTAL) != 0U) ? "true" : "false",
				   (unsigned long long)e->rx_matched,
				   (unsigned long long)e->tx_lowered, esc3);
	}

	pos = append_str(buf, buf_sz, pos, "],\"profiles\":[");
	for (i = 0U; i < ctx->profile_count; ++i) {
		const struct zmesh_device_profile *p = &ctx->profiles[i];

		zmesh_json_escape(esc1, sizeof(esc1), p->model);
		zmesh_json_escape(esc2, sizeof(esc2), p->quirks);
		zmesh_json_escape(esc3, sizeof(esc3), p->preempt_stop);
		pos = append_jsonf(buf, buf_sz, pos,
				   "%s{\"id\":\"%s\",\"vendor\":\"%s\",\"model\":\"%s\","
				   "\"dialect\":\"%s\",\"bridge\":\"%s\","
				   "\"rssi_offset_db\":%d,"
				   "\"preempt_stop\":\"%s\",\"quirks\":\"%s\"}",
				   (i > 0U) ? "," : "",
				   p->id, p->vendor, esc1,
				   zmesh_dialect_name(p->dialect), p->bridge,
				   (int)p->rssi_offset_db, esc3, esc2);
	}
	pos = append_str(buf, buf_sz, pos, "]}");
	return pos;
}
