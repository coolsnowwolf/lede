// SPDX-License-Identifier: GPL-2.0-only
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "sqm_ctl_internal.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define ZTE_OAF_DB_MAGIC	"ZOAF"
#define ZTE_OAF_MAX_DOMAINS	1536U
#define ZTE_OAF_MAX_SIGS	512U
#define ZTE_OAF_MAX_DICT_BYTES	95U
#define ZTE_OAF_MAX_SIG_PREDS	4U
/* ZOAF v3 icon pack: payload cap raised 256 KiB -> 512 KiB so an optional
 * user-supplied icon sprite (sprite.webp + apps.json) rides inside oaf.db. */
#define ZTE_OAF_DB_MAX_PAYLOAD		524288U
#define ZTE_OAF_MAX_ICON_FILE_BYTES	262144U
#define ZTE_OAF_ICON_META_SIZE		20U
#define ZTE_OAF_ICON_CHUNK_HDR		6U
#define ZTE_OAF_ICON_FILE_SPRITE	0U
#define ZTE_OAF_ICON_FILE_APPS		1U

static const char * const g_cat_names[13] = {
	"其他流量",	/* 0 */
	"游戏对战",	/* 1 */
	"实时通话",	/* 2 */
	"直播互动",	/* 3 */
	"影音流媒",	/* 4 */
	"社交通讯",	/* 5 */
	"网页资讯",	/* 6 */
	"办公协作",	/* 7 */
	"云盘同步",	/* 8 */
	"高速下载",	/* 9 */
	"代理隧道",	/* 10 */
	"P2P雷区",	/* 11 */
	"系统控制",	/* 12 */
};

const char *zc_oaf_cat_name(uint8_t cat_id)
{
	if (cat_id <= 12U)
		return g_cat_names[cat_id];
	return g_cat_names[0];
}

static const char *target_id_to_str(uint8_t tid)
{
	static const char * const names[] = {
		"q0", "q1", "q2", "q3", "q4", "q5", "q6", "q7",
		"game", "bulk", "bt"
	};
	if (tid < sizeof(names) / sizeof(names[0]))
		return names[tid];
	return "q4";
}

static const char *target_id_to_nftset_stem(uint8_t tid)
{
	switch (tid) {
	case 0: return "zte_q0";
	case 1: return "zte_q1";
	case 2: return "zte_q2";
	case 3: return "zte_q3";
	case 4: return "zte_q4";
	case 5: return "zte_q5";
	case 6:
	case 9: return "zte_bulk";
	case 7:
	case 10: return "zte_bt";
	case 8: return "zte_game";
	default: return NULL;
	}
}

static uint8_t target_id_default_cat(uint8_t tid)
{
	switch (tid) {
	case 0: return 2U;
	case 1:
	case 8: return 1U;
	case 2: return 5U;
	case 3: return 6U;
	case 4:
	case 5: return 4U;
	case 6:
	case 9: return 9U;
	case 7:
	case 10: return 11U;
	default: return 6U;
	}
}

static int parse_target_name(const char *raw, uint8_t *tid_out)
{
	if (!raw || !*raw)
		return -EINVAL;
	if (*raw == '@')
		raw++;
	if (!strcasecmp(raw, "game")) {
		*tid_out = 8;
		return 0;
	}
	if (!strcasecmp(raw, "bulk")) {
		*tid_out = 9;
		return 0;
	}
	if (!strcasecmp(raw, "bt")) {
		*tid_out = 10;
		return 0;
	}
	if ((raw[0] == 'q' || raw[0] == 'Q') &&
	    raw[1] >= '0' && raw[1] <= '7' && raw[2] == '\0') {
		*tid_out = (uint8_t)(raw[1] - '0');
		return 0;
	}
	return -EINVAL;
}

/* Exact 1:1 alignment with package/zte/sqm-npu-policy/scripts/compile-oaf-db.py CAT_DEFS */
static bool match_cat_alias(const char *s, uint8_t *cat_out, uint8_t *def_tid_out)
{
	static const struct {
		const char *alias;
		uint8_t cat_id;
		uint8_t def_tid;
	} tbl[] = {
		{ "game", 1, 8 }, { "gaming", 1, 8 }, { "esports", 1, 8 },
		{ "游戏", 1, 8 }, { "手游", 1, 8 }, { "端游", 1, 8 }, { "游戏对战", 1, 8 },
		{ "voip", 2, 0 }, { "call", 2, 0 }, { "rtc", 2, 0 }, { "voice", 2, 0 },
		{ "通话", 2, 0 }, { "语音", 2, 0 }, { "音视频", 2, 0 }, { "实时通话", 2, 0 },
		{ "live", 3, 3 }, { "livestream", 3, 3 }, { "直播", 3, 3 }, { "直播互动", 3, 3 },
		{ "video", 4, 4 }, { "stream", 4, 4 }, { "streaming", 4, 4 },
		{ "media", 4, 4 }, { "music", 4, 4 }, { "视频", 4, 4 },
		{ "影音", 4, 4 }, { "流媒体", 4, 4 }, { "音乐", 4, 4 }, { "影音流媒", 4, 4 },
		{ "im", 5, 2 }, { "chat", 5, 2 }, { "social", 5, 2 },
		{ "社交", 5, 2 }, { "聊天", 5, 2 }, { "通讯", 5, 2 }, { "社交通讯", 5, 2 },
		{ "web", 6, 3 }, { "news", 6, 3 }, { "shop", 6, 3 }, { "shopping", 6, 3 },
		{ "网页", 6, 3 }, { "购物", 6, 3 }, { "资讯", 6, 3 }, { "论坛", 6, 3 },
		{ "网页资讯", 6, 3 },
		{ "meeting", 7, 1 }, { "office", 7, 1 }, { "work", 7, 1 },
		{ "dev", 7, 1 }, { "remote", 7, 1 }, { "办公", 7, 1 },
		{ "会议", 7, 1 }, { "协作", 7, 1 }, { "远程", 7, 1 }, { "研发", 7, 1 },
		{ "办公协作", 7, 1 },
		{ "cloud", 8, 9 }, { "nas", 8, 9 }, { "sync", 8, 9 }, { "backup", 8, 9 },
		{ "netdisk", 8, 9 }, { "云盘", 8, 9 }, { "网盘", 8, 9 }, { "同步", 8, 9 },
		{ "备份", 8, 9 }, { "云盘同步", 8, 9 },
		{ "download", 9, 9 }, { "cdn", 9, 9 }, { "update", 9, 9 },
		{ "bulk", 9, 9 }, { "store", 9, 9 }, { "下载", 9, 9 },
		{ "更新", 9, 9 }, { "商店", 9, 9 }, { "镜像", 9, 9 }, { "高速下载", 9, 9 },
		{ "proxy", 10, 3 }, { "vpn", 10, 3 }, { "tunnel", 10, 3 },
		{ "代理", 10, 3 }, { "隧道", 10, 3 }, { "加速", 10, 3 }, { "代理隧道", 10, 3 },
		{ "p2p", 11, 10 }, { "bt", 11, 10 }, { "pcdn", 11, 10 },
		{ "torrent", 11, 10 }, { "swarm", 11, 10 }, { "雷区", 11, 10 },
		{ "P2P雷区", 11, 10 },
		{ "sys", 12, 0 }, { "system", 12, 0 }, { "control", 12, 0 },
		{ "dns", 12, 0 }, { "ntp", 12, 0 }, { "系统", 12, 0 },
		{ "控制", 12, 0 }, { "系统控制", 12, 0 },
	};

	if (!s || !*s)
		return false;
	for (size_t i = 0; i < sizeof(tbl) / sizeof(tbl[0]); i++) {
		if (!strcasecmp(s, tbl[i].alias)) {
			if (cat_out)
				*cat_out = tbl[i].cat_id;
			if (def_tid_out)
				*def_tid_out = tbl[i].def_tid;
			return true;
		}
	}
	return false;
}

static void sanitize_app_display_name(const char *src, char *dst, size_t dst_sz)
{
	char buf[128];
	const char *p = src ? src : "";

	while (*p && isspace((unsigned char)*p))
		p++;
	/* Strip leading "自定义" prefixes so UI never renders raw custom markers */
	if (strncmp(p, "自定义", 9) == 0) {
		const char *after = p + 9;
		while (*after == ' ' || *after == '\t' || *after == '-' ||
		       *after == '_' || *after == '/')
			after++;
		if (strncmp(after, "\xc2\xb7", 2) == 0) {
			after += 2;
			while (*after && isspace((unsigned char)*after))
				after++;
		}
		if (*after)
			p = after;
		else
			p = "扩展应用";
	}
	snprintf(buf, sizeof(buf), "%s", p);
	size_t len = strlen(buf);
	while (len > 0 && isspace((unsigned char)buf[len - 1U]))
		buf[--len] = '\0';

	/* Strip trailing _app<digits> or -app<digits> (e.g. 微信_app1002 -> 微信) */
	if (len > 5U) {
		size_t d = len;
		while (d > 0 && isdigit((unsigned char)buf[d - 1U]))
			d--;
		if (d < len && d >= 4U &&
		    (buf[d - 4U] == '_' || buf[d - 4U] == '-') &&
		    strncasecmp(buf + d - 3U, "app", 3) == 0 &&
		    d - 4U > 0U) {
			buf[d - 4U] = '\0';
			len = d - 4U;
			while (len > 0 && isspace((unsigned char)buf[len - 1U]))
				buf[--len] = '\0';
		}
	}

	if (!dst || dst_sz == 0)
		return;
	if (len == 0)
		snprintf(buf, sizeof(buf), "网络应用");
	size_t sl = strlen(buf);
	if (sl < dst_sz) {
		memcpy(dst, buf, sl + 1U);
		return;
	}
	size_t cut = dst_sz - 1U;
	while (cut > 0 && ((unsigned char)buf[cut] & 0xc0U) == 0x80U)
		cut--;
	memcpy(dst, buf, cut);
	dst[cut] = '\0';
}

static void utf8_safe_copy(char *dst, size_t dst_sz, const char *src)
{
	sanitize_app_display_name(src, dst, dst_sz);
}

static void split_cat_and_app(const char *raw_label, uint8_t fallback_cat,
			      uint8_t tid, uint8_t *cat_out,
			      char *app_out, size_t app_sz)
{
	char tmp[128];
	uint8_t c = (fallback_cat >= 1U && fallback_cat <= 12U) ?
		    fallback_cat : target_id_default_cat(tid);

	snprintf(tmp, sizeof(tmp), "%s", raw_label ? raw_label : "");
	char *p = tmp;
	while (*p && isspace((unsigned char)*p))
		p++;
	size_t n = strlen(p);
	while (n > 0 && isspace((unsigned char)p[n - 1]))
		p[--n] = '\0';

	char *sep = strchr(p, '/');
	size_t sep_len = 1U;
	if (!sep)
		sep = strchr(p, '|');
	if (!sep) {
		sep = strstr(p, "\xc2\xb7");
		sep_len = 2U;
	}
	if (sep && sep > p) {
		char prefix[48];
		size_t pl = (size_t)(sep - p);
		if (pl < sizeof(prefix)) {
			memcpy(prefix, p, pl);
			prefix[pl] = '\0';
			while (pl > 0 && isspace((unsigned char)prefix[pl - 1]))
				prefix[--pl] = '\0';
			uint8_t parsed_cat = 0;
			if (match_cat_alias(prefix, &parsed_cat, NULL)) {
				char *rest = sep + sep_len;
				while (*rest && isspace((unsigned char)*rest))
					rest++;
				if (*rest) {
					c = parsed_cat;
					p = rest;
				}
			}
		}
	}

	*cat_out = c;
	utf8_safe_copy(app_out, app_sz, *p ? p : "扩展应用");
}

static bool catalog_upsert(struct zc_oaf_catalog *cat, uint16_t app_id,
			   uint8_t cat_id, bool is_custom, const char *name)
{
	if (!cat || app_id == 0 || !name || !*name)
		return true;
	for (size_t i = 0; i < cat->count; i++) {
		if (cat->items[i].app_id == app_id) {
			if (cat->items[i].is_custom && !is_custom)
				return true;
			cat->items[i].cat_id = cat_id;
			cat->items[i].is_custom = is_custom ? 1U : 0U;
			utf8_safe_copy(cat->items[i].name, sizeof(cat->items[i].name), name);
			return true;
		}
	}
	if (cat->count >= cat->cap) {
		size_t ncap = cat->cap ? (cat->cap * 2U) : 256U;
		struct zc_oaf_app_meta *ni = realloc(cat->items, ncap * sizeof(*ni));
		if (!ni)
			return false;
		cat->items = ni;
		cat->cap = ncap;
	}
	struct zc_oaf_app_meta *it = &cat->items[cat->count++];
	it->app_id = app_id;
	it->cat_id = cat_id;
	it->is_custom = is_custom ? 1U : 0U;
	utf8_safe_copy(it->name, sizeof(it->name), name);
	return true;
}

static bool catalog_has_appid(const struct zc_oaf_catalog *cat, uint16_t id)
{
	for (size_t i = 0; cat && i < cat->count; i++) {
		if (cat->items[i].app_id == id)
			return true;
	}
	return false;
}

static uint16_t catalog_register_custom(struct zc_oaf_catalog *cat,
					uint16_t explicit_id,
					uint8_t cat_id, const char *name,
					uint16_t *next_custom_id,
					bool *oom_out)
{
	if (explicit_id >= 1U && explicit_id <= 49999U) {
		if (!catalog_upsert(cat, explicit_id, cat_id, true, name) && oom_out)
			*oom_out = true;
		return explicit_id;
	}
	for (size_t i = 0; cat && i < cat->count; i++) {
		if (cat->items[i].is_custom &&
		    cat->items[i].cat_id == cat_id &&
		    strcmp(cat->items[i].name, name) == 0)
			return cat->items[i].app_id;
	}
	uint16_t cur = (*next_custom_id >= 50000U && *next_custom_id <= 65534U) ?
		       *next_custom_id : 50000U;
	uint16_t id = 0U;
	for (uint32_t step = 0; step < 15535U; step++) {
		uint16_t cand = cur;
		cur = (cur >= 65534U) ? 50000U : (uint16_t)(cur + 1U);
		if (!catalog_has_appid(cat, cand)) {
			id = cand;
			break;
		}
	}
	*next_custom_id = cur;
	if (id == 0U) {
		if (oom_out)
			*oom_out = true;
		return 0U;
	}
	if (!catalog_upsert(cat, id, cat_id, true, name) && oom_out)
		*oom_out = true;
	return id;
}

void zc_oaf_catalog_free(struct zc_oaf_catalog *cat)
{
	if (!cat)
		return;
	free(cat->items);
	memset(cat, 0, sizeof(*cat));
}

void zc_oaf_catalog_save_tmpfs(const struct zc_oaf_catalog *cat)
{
	char tmp_rel[384], run_rel[384], map_rel[384], json_rel[384];
	const char *tmp_dir = zc_rel_path("/tmp", tmp_rel, sizeof(tmp_rel));
	const char *run_dir = zc_rel_path("/tmp/run", run_rel, sizeof(run_rel));
	const char *map_p = zc_rel_path(ZTE_SQM_APPS_MAP_PATH, map_rel, sizeof(map_rel));
	const char *json_p = zc_rel_path(ZTE_SQM_APPS_JSON_PATH, json_rel, sizeof(json_rel));
	int pid = (int)getpid();

	(void)mkdir(tmp_dir, 0755);
	(void)mkdir(run_dir, 0755);

	struct zc_buf mb, jb;
	zc_buf_init(&mb, 4096);
	zc_buf_init(&jb, 8192);

	zc_buf_puts(&jb, "{\"categories\":{");
	for (uint8_t c = 0; c <= 12U; c++) {
		if (c > 0)
			zc_buf_puts(&jb, ",");
		zc_buf_printf(&jb, "\"%u\":", (unsigned int)c);
		zc_buf_json_str(&jb, zc_oaf_cat_name(c));
	}
	zc_buf_puts(&jb, "},\"apps\":{");

	size_t emitted = 0;
	for (size_t i = 0; cat && i < cat->count; i++) {
		const struct zc_oaf_app_meta *it = &cat->items[i];
		if (it->app_id == 0U)
			continue;
		zc_buf_printf(&mb, "%u\t%u\t%u\t%s\n",
			      (unsigned int)it->app_id,
			      (unsigned int)it->cat_id,
			      (unsigned int)it->is_custom,
			      it->name);
		if (emitted++)
			zc_buf_puts(&jb, ",");
		zc_buf_printf(&jb, "\"%u\":{\"cat_id\":%u,\"custom\":%s,\"name\":",
			      (unsigned int)it->app_id,
			      (unsigned int)it->cat_id,
			      it->is_custom ? "true" : "false");
		zc_buf_json_str(&jb, it->name);
		zc_buf_puts(&jb, "}");
	}
	zc_buf_puts(&jb, "}}\n");

	if (!mb.oom && mb.data) {
		char tmp_m[432];
		int n = snprintf(tmp_m, sizeof(tmp_m), "%s.tmp.%d", map_p, pid);
		if (n > 0 && (size_t)n < sizeof(tmp_m)) {
			FILE *fp = fopen(tmp_m, "wb");
			if (fp) {
				size_t nw = mb.len ? fwrite(mb.data, 1, mb.len, fp) : 0U;
				if (fclose(fp) == 0 && nw == mb.len &&
				    rename(tmp_m, map_p) == 0) {
					/* committed */
				} else {
					(void)unlink(tmp_m);
				}
			}
		}
	}
	if (!jb.oom && jb.data) {
		char tmp_j[432];
		int n = snprintf(tmp_j, sizeof(tmp_j), "%s.tmp.%d", json_p, pid);
		if (n > 0 && (size_t)n < sizeof(tmp_j)) {
			FILE *fp = fopen(tmp_j, "wb");
			if (fp) {
				size_t nw = jb.len ? fwrite(jb.data, 1, jb.len, fp) : 0U;
				if (fclose(fp) == 0 && nw == jb.len &&
				    rename(tmp_j, json_p) == 0) {
					/* committed */
				} else {
					(void)unlink(tmp_j);
				}
			}
		}
	}

	zc_buf_free(&mb);
	zc_buf_free(&jb);
}

int zc_oaf_catalog_load_tmpfs(struct zc_oaf_catalog *cat)
{
	char rel[384], line[256];
	uint8_t seen[8192];

	memset(cat, 0, sizeof(*cat));
	memset(seen, 0, sizeof(seen));

	FILE *fp = fopen(zc_rel_path(ZTE_SQM_APPS_MAP_PATH, rel, sizeof(rel)), "r");
	if (!fp)
		return 0;

	while (fgets(line, sizeof(line), fp)) {
		unsigned int aid = 0, cid = 0, cust = 0;
		char *t1 = strchr(line, '\t');
		if (!t1)
			continue;
		*t1++ = '\0';
		char *t2 = strchr(t1, '\t');
		if (!t2)
			continue;
		*t2++ = '\0';
		char *t3 = strchr(t2, '\t');
		if (!t3)
			continue;
		*t3++ = '\0';
		size_t nl = strlen(t3);
		while (nl > 0 && (t3[nl - 1] == '\n' || t3[nl - 1] == '\r'))
			t3[--nl] = '\0';
		aid = (unsigned int)strtoul(line, NULL, 10);
		cid = (unsigned int)strtoul(t1, NULL, 10);
		cust = (unsigned int)strtoul(t2, NULL, 10);
		if (aid >= 1U && aid <= 65535U && cid <= 12U && nl > 0) {
			uint8_t mask = (uint8_t)(1U << (aid & 7U));
			if (!(seen[aid >> 3] & mask)) {
				if (cat->count >= cat->cap) {
					size_t ncap = cat->cap ? (cat->cap * 2U) : 256U;
					struct zc_oaf_app_meta *ni = realloc(cat->items, ncap * sizeof(*ni));
					if (!ni)
						continue;
					cat->items = ni;
					cat->cap = ncap;
				}
				seen[aid >> 3] |= mask;
				struct zc_oaf_app_meta *it = &cat->items[cat->count++];
				it->app_id = (uint16_t)aid;
				it->cat_id = (uint8_t)cid;
				it->is_custom = (cust != 0U) ? 1U : 0U;
				utf8_safe_copy(it->name, sizeof(it->name), t3);
			} else {
				(void)catalog_upsert(cat, (uint16_t)aid, (uint8_t)cid,
						     cust != 0U, t3);
			}
		}
	}
	fclose(fp);
	return 0;
}

void zc_oaf_resolve_label(const struct zc_oaf_catalog *cat,
			  uint16_t app_id, uint8_t fallback_cat,
			  const char *raw_name,
			  uint8_t *cat_out, bool *custom_out,
			  char *app_out, size_t app_sz,
			  char *full_out, size_t full_sz)
{
	uint8_t cid = (fallback_cat <= 12U) ? fallback_cat : 0U;
	bool is_cust = false;
	const char *aname = NULL;

	if (app_id > 0 && cat) {
		for (size_t i = 0; i < cat->count; i++) {
			if (cat->items[i].app_id == app_id) {
				if (cat->items[i].cat_id > 0)
					cid = cat->items[i].cat_id;
				is_cust = (cat->items[i].is_custom != 0U);
				aname = cat->items[i].name;
				break;
			}
		}
	}
	if (!aname) {
		if (raw_name && *raw_name)
			aname = raw_name;
		else if (cid >= 1U && cid <= 12U)
			aname = zc_oaf_cat_name(cid);
		else {
			cid = 0U;
			aname = "未归类流量";
		}
	}

	char clean_app[64];
	utf8_safe_copy(clean_app, sizeof(clean_app), aname);
	if (cat_out)
		*cat_out = cid;
	if (custom_out)
		*custom_out = is_cust;
	if (app_out && app_sz > 0)
		utf8_safe_copy(app_out, app_sz, clean_app);
	if (full_out && full_sz > 0)
		snprintf(full_out, full_sz, "%s · %s", zc_oaf_cat_name(cid), clean_app);
}

struct dns_dom_item {
	char domain[64];
	uint8_t tid;
	uint8_t is_custom;
};

struct dns_dom_table {
	struct dns_dom_item *items;
	size_t count;
	size_t cap;
	bool oom;
};

struct oaf_uniq_set {
	char **keys;
	size_t count;
	size_t cap;
	bool oom;
};

static void oaf_uniq_free(struct oaf_uniq_set *s)
{
	if (!s)
		return;
	for (size_t i = 0; i < s->count; i++)
		free(s->keys[i]);
	free(s->keys);
	memset(s, 0, sizeof(*s));
}

static void oaf_uniq_add(struct oaf_uniq_set *s, const char *key)
{
	if (!s || s->oom || !key || !*key)
		return;
	for (size_t i = 0; i < s->count; i++) {
		if (!strcasecmp(s->keys[i], key))
			return;
	}
	if (s->count >= s->cap) {
		size_t ncap = s->cap ? (s->cap * 2U) : 256U;
		char **nk = realloc(s->keys, ncap * sizeof(*nk));
		if (!nk) {
			s->oom = true;
			return;
		}
		s->keys = nk;
		s->cap = ncap;
	}
	char *dup = strdup(key);
	if (!dup) {
		s->oom = true;
		return;
	}
	s->keys[s->count++] = dup;
}

static void dns_dom_upsert(struct dns_dom_table *dt, const char *pat,
			   uint8_t tid, bool is_custom)
{
	if (!dt || dt->oom || !pat || !*pat)
		return;
	if (pat[0] == '*' && pat[1] == '.')
		pat += 2;
	else if (pat[0] == '.')
		pat++;
	if (strchr(pat, '*') != NULL)
		return;
	if (strchr(pat, '.') == NULL)
		return;
	size_t n = strlen(pat);
	if (n < 3U || n >= 64U)
		return;
	for (size_t i = 0; i < n; i++) {
		unsigned char c = (unsigned char)pat[i];
		if (!(isalnum(c) || c == '.' || c == '-' || c == '_'))
			return;
	}

	for (size_t i = 0; i < dt->count; i++) {
		if (!strcasecmp(dt->items[i].domain, pat)) {
			if (dt->items[i].is_custom && !is_custom)
				return;
			dt->items[i].tid = tid;
			dt->items[i].is_custom = is_custom ? 1U : 0U;
			return;
		}
	}
	if (dt->count >= dt->cap) {
		size_t ncap = dt->cap ? (dt->cap * 2U) : 256U;
		struct dns_dom_item *ni = realloc(dt->items, ncap * sizeof(*ni));
		if (!ni) {
			dt->oom = true;
			return;
		}
		dt->items = ni;
		dt->cap = ncap;
	}
	snprintf(dt->items[dt->count].domain, sizeof(dt->items[0].domain), "%s", pat);
	dt->items[dt->count].tid = tid;
	dt->items[dt->count].is_custom = is_custom ? 1U : 0U;
	dt->count++;
}

static void dns_dom_emit_all(const struct dns_dom_table *dt,
			     struct zc_buf *dnsmasq_out)
{
	if (!dt || !dnsmasq_out)
		return;
	for (size_t i = 0; i < dt->count && !dnsmasq_out->oom; i++) {
		const char *stem = target_id_to_nftset_stem(dt->items[i].tid);
		if (!stem)
			continue;
		zc_buf_printf(dnsmasq_out,
			      "nftset=/%s/4#inet#zte_sqm#%s4,6#inet#zte_sqm#%s6\n",
			      dt->items[i].domain, stem, stem);
	}
}

static void emit_domain_rule(struct zc_buf *cmd_out, struct dns_dom_table *dt,
			     struct oaf_uniq_set *uniq_doms,
			     const char *pat, uint8_t tid,
			     bool is_custom, uint8_t cat_id, uint16_t app_id)
{
	zc_buf_printf(cmd_out, "domain add %s %s @%u:%u:%u\n",
		      pat, target_id_to_str(tid),
		      is_custom ? 1U : 0U,
		      (unsigned int)cat_id,
		      (unsigned int)app_id);
	dns_dom_upsert(dt, pat, tid, is_custom);
	if (uniq_doms) {
		const char *k = pat;
		if (k[0] == '*' && k[1] == '.')
			k += 2;
		else if (k[0] == '.')
			k++;
		oaf_uniq_add(uniq_doms, k);
	}
}

static void emit_sig_rule(struct zc_buf *cmd_out, struct oaf_uniq_set *uniq_sigs,
			  const char *name,
			  uint8_t proto_id, uint16_t sp_lo, uint16_t sp_hi,
			  uint16_t dp_lo, uint16_t dp_hi,
			  const char *dict, const char *req, const char *host,
			  uint8_t tid, bool is_custom,
			  uint8_t cat_id, uint16_t app_id)
{
	const char *pstr = (proto_id == 6U) ? "tcp" :
			   (proto_id == 17U) ? "udp" : "any";
	const char *eff_name = (name && *name) ? name : "sig";
	char sp_buf[16], dp_buf[16];

	if (sp_hi == 0U)
		snprintf(sp_buf, sizeof(sp_buf), "0");
	else if (sp_lo == sp_hi)
		snprintf(sp_buf, sizeof(sp_buf), "%u", (unsigned int)sp_lo);
	else
		snprintf(sp_buf, sizeof(sp_buf), "%u-%u",
			 (unsigned int)sp_lo, (unsigned int)sp_hi);

	if (dp_hi == 0U)
		snprintf(dp_buf, sizeof(dp_buf), "0");
	else if (dp_lo == dp_hi)
		snprintf(dp_buf, sizeof(dp_buf), "%u", (unsigned int)dp_lo);
	else
		snprintf(dp_buf, sizeof(dp_buf), "%u-%u",
			 (unsigned int)dp_lo, (unsigned int)dp_hi);

	zc_buf_printf(cmd_out, "sig add %s %s %s %s %s %s %s %s @%u:%u:%u\n",
		      eff_name,
		      pstr, sp_buf, dp_buf,
		      (dict && *dict) ? dict : "-",
		      target_id_to_str(tid),
		      (req && *req) ? req : "-",
		      (host && *host) ? host : "-",
		      is_custom ? 1U : 0U,
		      (unsigned int)cat_id,
		      (unsigned int)app_id);
	if (uniq_sigs)
		oaf_uniq_add(uniq_sigs, eff_name);
}

static uint16_t rd_le16(const uint8_t *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Reject embedded NUL, whitespace, ';', and non-printable ASCII in rule tokens */
static bool oaf_valid_ascii_token(const uint8_t *p, size_t len, size_t min_len)
{
	if (len < min_len)
		return false;
	for (size_t i = 0; i < len; i++) {
		uint8_t c = p[i];
		if (c <= 0x20U || c > 0x7eU || c == ';')
			return false;
	}
	return true;
}

static bool oaf_valid_req_token(const uint8_t *p, size_t len)
{
	if (!oaf_valid_ascii_token(p, len, 1U) || len >= 32U)
		return false;
	if (p[0] == '@')
		return false;
	if (len == 1U && p[0] == '-')
		return false;
	return true;
}

static bool oaf_valid_domain_bytes(const uint8_t *p, size_t len)
{
	size_t non_wild_non_dot = 0;
	size_t body_off = 0;

	if (len < 2U || len >= 64U)
		return false;
	if (len >= 2U && p[0] == '*' && p[1] == '.')
		body_off = 2U;
	if (body_off >= len || p[body_off] == '.' || p[len - 1U] == '.')
		return false;
	for (size_t i = 0; i < len; i++) {
		uint8_t c = p[i];
		if (c == '*')
			continue;
		if (c == '.') {
			if (i + 1U < len && p[i + 1U] == '.')
				return false;
			continue;
		}
		if (!((c >= 'a' && c <= 'z') ||
		      (c >= 'A' && c <= 'Z') ||
		      (c >= '0' && c <= '9') ||
		      c == '-' || c == '_'))
			return false;
		non_wild_non_dot++;
	}
	return non_wild_non_dot >= 2U;
}

static bool oaf_valid_utf8_label(const uint8_t *p, size_t len)
{
	if (len == 0U || len >= 56U)
		return false;
	for (size_t i = 0; i < len; i++) {
		uint8_t c = p[i];
		if (c < 0x20U || c == 0x7fU)
			return false;
	}
	return true;
}

static bool oaf_valid_port_pair(uint16_t lo, uint16_t hi)
{
	if (lo == 0U && hi == 0U)
		return true;
	return lo >= 1U && lo <= hi;
}

struct oaf_icon_stream {
	bool     meta_seen;
	uint32_t slen;
	uint32_t alen;
	uint32_t scrc_exp;
	uint32_t acrc_exp;
	uint32_t scrc_cur;
	uint32_t acrc_cur;
	size_t   sgot;
	size_t   agot;
	uint16_t sseq;
	uint16_t aseq;
	uint8_t  sprite_hdr[12];
	size_t   sprite_hdr_got;
	bool     apps_has_nul;
	uint8_t  apps_first_nonws;
	uint8_t  apps_last_nonws;
};

static void oaf_icon_stream_init(struct oaf_icon_stream *ist)
{
	memset(ist, 0, sizeof(*ist));
	ist->scrc_cur = 0xffffffffU;
	ist->acrc_cur = 0xffffffffU;
}

static int oaf_icon_stream_parse_meta(struct oaf_icon_stream *ist,
				      const uint8_t *rec, size_t rem)
{
	if (ist->meta_seen || rem < ZTE_OAF_ICON_META_SIZE)
		return -EINVAL;
	uint8_t mver = rec[1];
	uint16_t mrsv = rd_le16(rec + 2U);
	uint32_t slen = rd_le32(rec + 4U);
	uint32_t alen = rd_le32(rec + 8U);
	uint32_t scrc = rd_le32(rec + 12U);
	uint32_t acrc = rd_le32(rec + 16U);
	if (mver != 1U || mrsv != 0U ||
	    slen < 12U || slen > ZTE_OAF_MAX_ICON_FILE_BYTES ||
	    alen < 2U || alen > ZTE_OAF_MAX_ICON_FILE_BYTES)
		return -EINVAL;
	ist->meta_seen = true;
	ist->slen = slen;
	ist->alen = alen;
	ist->scrc_exp = scrc;
	ist->acrc_exp = acrc;
	return 0;
}

static int oaf_icon_stream_parse_chunk(struct oaf_icon_stream *ist,
				       const uint8_t *rec, size_t rem,
				       uint8_t *sprite_out, uint8_t *apps_out,
				       size_t *step_out)
{
	if (!ist->meta_seen || rem < ZTE_OAF_ICON_CHUNK_HDR)
		return -EINVAL;
	uint8_t fid = rec[1];
	uint16_t seq = rd_le16(rec + 2U);
	uint16_t clen = rd_le16(rec + 4U);
	if (fid > 1U || clen == 0U || ZTE_OAF_ICON_CHUNK_HDR + clen > rem)
		return -EINVAL;
	const uint8_t *data = rec + ZTE_OAF_ICON_CHUNK_HDR;
	if (fid == ZTE_OAF_ICON_FILE_SPRITE) {
		if (seq != ist->sseq || ist->sgot + clen > ist->slen)
			return -EINVAL;
		if (ist->sprite_hdr_got < sizeof(ist->sprite_hdr)) {
			size_t need = sizeof(ist->sprite_hdr) - ist->sprite_hdr_got;
			size_t take = clen < need ? clen : need;
			memcpy(ist->sprite_hdr + ist->sprite_hdr_got, data, take);
			ist->sprite_hdr_got += take;
		}
		if (sprite_out)
			memcpy(sprite_out + ist->sgot, data, clen);
		ist->scrc_cur = zc_crc32_ieee_update(ist->scrc_cur, data, clen);
		ist->sgot += clen;
		ist->sseq++;
	} else {
		if (seq != ist->aseq || ist->agot + clen > ist->alen)
			return -EINVAL;
		for (size_t k = 0; k < clen; k++) {
			uint8_t c = data[k];
			if (c == 0U) {
				ist->apps_has_nul = true;
			} else if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
				if (ist->apps_first_nonws == 0U)
					ist->apps_first_nonws = c;
				ist->apps_last_nonws = c;
			}
		}
		if (apps_out)
			memcpy(apps_out + ist->agot, data, clen);
		ist->acrc_cur = zc_crc32_ieee_update(ist->acrc_cur, data, clen);
		ist->agot += clen;
		ist->aseq++;
	}
	*step_out = ZTE_OAF_ICON_CHUNK_HDR + (size_t)clen;
	return 0;
}

static int oaf_icon_stream_finish(const struct oaf_icon_stream *ist)
{
	if (!ist->meta_seen)
		return 0;
	if (ist->sgot != ist->slen || ist->agot != ist->alen)
		return -EINVAL;
	if (ist->sprite_hdr_got < 12U ||
	    memcmp(ist->sprite_hdr, "RIFF", 4) != 0 ||
	    memcmp(ist->sprite_hdr + 8, "WEBP", 4) != 0)
		return -EINVAL;
	if (ist->apps_has_nul ||
	    ist->apps_first_nonws != '{' || ist->apps_last_nonws != '}')
		return -EINVAL;
	if ((~ist->scrc_cur) != ist->scrc_exp || (~ist->acrc_cur) != ist->acrc_exp)
		return -EBADMSG;
	return 0;
}

static int load_binary_oaf_db(const char *db_path, bool emit_rules,
			      struct zc_oaf_catalog *cat,
			      struct zc_buf *cmd_out,
			      struct dns_dom_table *dt,
			      struct oaf_uniq_set *uniq_doms,
			      struct oaf_uniq_set *uniq_sigs,
			      struct zc_oaf_load_stats *st,
			      struct zc_oaf_db_info *info_out)
{
	char rel[384];
	FILE *fp = fopen(zc_rel_path(db_path, rel, sizeof(rel)), "rb");
	struct stat sb;
	uint8_t hdr[28];

	if (info_out)
		memset(info_out, 0, sizeof(*info_out));

	if (!fp) {
		int e = -errno;
		if (info_out)
			info_out->err_code = e;
		return e;
	}
	if (fstat(fileno(fp), &sb) != 0) {
		int e = -errno;
		fclose(fp);
		if (info_out) {
			info_out->present = true;
			info_out->err_code = e;
		}
		return e;
	}
	if (info_out) {
		info_out->present = true;
		info_out->size = sb.st_size > 0 ? (uint64_t)sb.st_size : 0ULL;
	}
	if (sb.st_size < (off_t)sizeof(hdr)) {
		fclose(fp);
		if (info_out)
			info_out->err_code = -EINVAL;
		return -EINVAL;
	}
	if (fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) {
		fclose(fp);
		if (info_out)
			info_out->err_code = -EINVAL;
		return -EINVAL;
	}
	uint16_t ver = rd_le16(hdr + 4);
	uint16_t flags = rd_le16(hdr + 6);
	if (memcmp(hdr, ZTE_OAF_DB_MAGIC, 4) != 0 ||
	    ver < 1U || ver > 3U ||
	    flags != 0U) {
		fclose(fp);
		if (info_out)
			info_out->err_code = -EINVAL;
		return -EINVAL;
	}
	if (info_out)
		info_out->ver = ver;

	uint32_t rec_cnt = rd_le32(hdr + 16);
	uint32_t plen = rd_le32(hdr + 20);
	uint32_t expected_crc = rd_le32(hdr + 24);
	if (info_out)
		info_out->crc = expected_crc;

	if (plen > ZTE_OAF_DB_MAX_PAYLOAD || rec_cnt > 16384U) {
		fclose(fp);
		if (info_out)
			info_out->err_code = -E2BIG;
		return -E2BIG;
	}
	if ((uint64_t)sb.st_size != 28ULL + (uint64_t)plen) {
		fclose(fp);
		if (info_out)
			info_out->err_code = -EINVAL;
		return -EINVAL;
	}
	if (plen == 0U) {
		fclose(fp);
		if (rec_cnt != 0U) {
			if (info_out)
				info_out->err_code = -EINVAL;
			return -EINVAL;
		}
		if (expected_crc == zc_crc32_ieee((const uint8_t *)"", 0U)) {
			if (info_out)
				info_out->valid = true;
			return 0;
		}
		if (info_out)
			info_out->err_code = -EBADMSG;
		return -EBADMSG;
	}

	uint8_t *payload = malloc(plen);
	if (!payload) {
		fclose(fp);
		if (info_out)
			info_out->err_code = -ENOMEM;
		return -ENOMEM;
	}
	if (fread(payload, 1, plen, fp) != plen) {
		fclose(fp);
		free(payload);
		if (info_out)
			info_out->err_code = -EIO;
		return -EIO;
	}
	fclose(fp);

	if (zc_crc32_ieee(payload, plen) != expected_crc) {
		zc_secure_zero(payload, plen);
		free(payload);
		if (info_out)
			info_out->err_code = -EBADMSG;
		return -EBADMSG;
	}

	size_t off = 0;
	int rc = 0;
	struct oaf_icon_stream ist;
	oaf_icon_stream_init(&ist);
	for (uint32_t i = 0; i < rec_cnt; i++) {
		if (off >= (size_t)plen) {
			rc = -EINVAL;
			break;
		}
		uint8_t kind = payload[off];
		if (ver == 1U) {
			if (kind == 1U) {
				if (off + 3U > plen) { rc = -EINVAL; break; }
				uint8_t tid = payload[off + 1];
				uint8_t slen = payload[off + 2];
				if (tid >= 11U || off + 3U + slen > plen ||
				    !oaf_valid_domain_bytes(payload + off + 3U, slen)) {
					rc = -EINVAL;
					break;
				}
				if (emit_rules) {
					char pat[64];
					memcpy(pat, payload + off + 3U, slen);
					pat[slen] = '\0';
					for (uint8_t k = 0; k < slen; k++)
						pat[k] = (char)tolower((unsigned char)pat[k]);
					emit_domain_rule(cmd_out, dt, uniq_doms, pat, tid, false,
							 target_id_default_cat(tid), 0U);
					zc_secure_zero(pat, sizeof(pat));
					if (cmd_out->oom || (dt && dt->oom)) {
						rc = -ENOMEM;
						break;
					}
				}
				if (st)
					st->db_domains++;
				if (info_out)
					info_out->domains++;
				off += 3U + slen;
			} else if (kind == 2U) {
				if (off + 15U > plen) { rc = -EINVAL; break; }
				uint8_t tid = payload[off + 1];
				uint8_t pid = payload[off + 2];
				uint16_t sp_lo = rd_le16(payload + off + 3U);
				uint16_t sp_hi = rd_le16(payload + off + 5U);
				uint16_t dp_lo = rd_le16(payload + off + 7U);
				uint16_t dp_hi = rd_le16(payload + off + 9U);
				uint8_t nl = payload[off + 11], dl = payload[off + 12];
				uint8_t rl = payload[off + 13], hl = payload[off + 14];
				size_t tot = 15U + nl + dl + rl + hl;
				if (tid >= 11U ||
				    (pid != 0U && pid != 6U && pid != 17U) ||
				    !oaf_valid_port_pair(sp_lo, sp_hi) ||
				    !oaf_valid_port_pair(dp_lo, dp_hi) ||
				    off + tot > plen ||
				    nl == 0U || nl >= 24U || dl >= 96U || rl >= 32U || hl >= 32U ||
				    (sp_hi == 0U && dp_hi == 0U && dl == 0U && rl == 0U && hl == 0U)) {
					rc = -EINVAL;
					break;
				}
				const uint8_t *p = payload + off + 15U;
				if (!oaf_valid_ascii_token(p, nl, 1U) ||
				    (dl > 0U && !oaf_valid_ascii_token(p + nl, dl, 1U)) ||
				    (rl > 0U && !oaf_valid_req_token(p + nl + dl, rl)) ||
				    (hl > 0U && (hl >= 32U || !oaf_valid_domain_bytes(p + nl + dl + rl, hl)))) {
					rc = -EINVAL;
					break;
				}
				if (emit_rules) {
					char name[24], dict[96], req[32], host[32];
					memcpy(name, p, nl); name[nl] = '\0'; p += nl;
					memcpy(dict, p, dl); dict[dl] = '\0'; p += dl;
					memcpy(req,  p, rl); req[rl]  = '\0'; p += rl;
					memcpy(host, p, hl); host[hl] = '\0';
					emit_sig_rule(cmd_out, uniq_sigs, name, pid, sp_lo, sp_hi,
						      dp_lo, dp_hi, dict, req, host, tid,
						      false, target_id_default_cat(tid), 0U);
					zc_secure_zero(name, sizeof(name));
					zc_secure_zero(dict, sizeof(dict));
					zc_secure_zero(req, sizeof(req));
					zc_secure_zero(host, sizeof(host));
					if (cmd_out->oom) {
						rc = -ENOMEM;
						break;
					}
				}
				if (st)
					st->db_sigs++;
				if (info_out)
					info_out->sigs++;
				off += tot;
			} else {
				rc = -EINVAL;
				break;
			}
		} else {
			if (kind == 3U) {
				if (off + 5U > plen) { rc = -EINVAL; break; }
				uint8_t cat_id = payload[off + 1];
				uint16_t app_id = rd_le16(payload + off + 2U);
				uint8_t ll = payload[off + 4];
				if (cat_id > 12U || app_id == 0U ||
				    off + 5U + ll > plen ||
				    !oaf_valid_utf8_label(payload + off + 5U, ll)) {
					rc = -EINVAL;
					break;
				}
				if (cat) {
					char lbl[56];
					memcpy(lbl, payload + off + 5U, ll);
					lbl[ll] = '\0';
					bool ok = catalog_upsert(cat, app_id, cat_id, false, lbl);
					zc_secure_zero(lbl, sizeof(lbl));
					if (!ok) {
						rc = -ENOMEM;
						break;
					}
				}
				if (info_out)
					info_out->app_count++;
				off += 5U + ll;
			} else if (kind == 1U) {
				if (off + 6U > plen) { rc = -EINVAL; break; }
				uint8_t tid = payload[off + 1];
				uint8_t cat_id = payload[off + 2];
				uint16_t app_id = rd_le16(payload + off + 3U);
				uint8_t slen = payload[off + 5];
				if (tid >= 11U || cat_id > 12U || app_id == 0U ||
				    off + 6U + slen > plen ||
				    !oaf_valid_domain_bytes(payload + off + 6U, slen)) {
					rc = -EINVAL;
					break;
				}
				if (emit_rules) {
					char pat[64];
					memcpy(pat, payload + off + 6U, slen);
					pat[slen] = '\0';
					for (uint8_t k = 0; k < slen; k++)
						pat[k] = (char)tolower((unsigned char)pat[k]);
					emit_domain_rule(cmd_out, dt, uniq_doms, pat, tid, false, cat_id, app_id);
					zc_secure_zero(pat, sizeof(pat));
					if (cmd_out->oom || (dt && dt->oom)) {
						rc = -ENOMEM;
						break;
					}
				}
				if (st)
					st->db_domains++;
				if (info_out)
					info_out->domains++;
				off += 6U + slen;
			} else if (kind == 2U) {
				if (off + 18U > plen) { rc = -EINVAL; break; }
				uint8_t tid = payload[off + 1];
				uint8_t pid = payload[off + 2];
				uint8_t cat_id = payload[off + 3];
				uint16_t app_id = rd_le16(payload + off + 4U);
				uint16_t sp_lo = rd_le16(payload + off + 6U);
				uint16_t sp_hi = rd_le16(payload + off + 8U);
				uint16_t dp_lo = rd_le16(payload + off + 10U);
				uint16_t dp_hi = rd_le16(payload + off + 12U);
				uint8_t nl = payload[off + 14], dl = payload[off + 15];
				uint8_t rl = payload[off + 16], hl = payload[off + 17];
				size_t tot = 18U + nl + dl + rl + hl;
				if (tid >= 11U || cat_id > 12U || app_id == 0U ||
				    (pid != 0U && pid != 6U && pid != 17U) ||
				    !oaf_valid_port_pair(sp_lo, sp_hi) ||
				    !oaf_valid_port_pair(dp_lo, dp_hi) ||
				    off + tot > plen ||
				    nl == 0U || nl >= 24U || dl >= 96U || rl >= 32U || hl >= 32U ||
				    (sp_hi == 0U && dp_hi == 0U && dl == 0U && rl == 0U && hl == 0U)) {
					rc = -EINVAL;
					break;
				}
				const uint8_t *p = payload + off + 18U;
				if (!oaf_valid_ascii_token(p, nl, 1U) ||
				    (dl > 0U && !oaf_valid_ascii_token(p + nl, dl, 1U)) ||
				    (rl > 0U && !oaf_valid_req_token(p + nl + dl, rl)) ||
				    (hl > 0U && (hl >= 32U || !oaf_valid_domain_bytes(p + nl + dl + rl, hl)))) {
					rc = -EINVAL;
					break;
				}
				if (emit_rules) {
					char name[24], dict[96], req[32], host[32];
					memcpy(name, p, nl); name[nl] = '\0'; p += nl;
					memcpy(dict, p, dl); dict[dl] = '\0'; p += dl;
					memcpy(req,  p, rl); req[rl]  = '\0'; p += rl;
					memcpy(host, p, hl); host[hl] = '\0';
					emit_sig_rule(cmd_out, uniq_sigs, name, pid, sp_lo, sp_hi,
						      dp_lo, dp_hi, dict, req, host, tid,
						      false, cat_id, app_id);
					zc_secure_zero(name, sizeof(name));
					zc_secure_zero(dict, sizeof(dict));
					zc_secure_zero(req, sizeof(req));
					zc_secure_zero(host, sizeof(host));
					if (cmd_out->oom) {
						rc = -ENOMEM;
						break;
					}
				}
				if (st)
					st->db_sigs++;
				if (info_out)
					info_out->sigs++;
				off += tot;
			} else if (ver == 3U && kind == 4U) {
				size_t step = 0;
				rc = oaf_icon_stream_parse_chunk(&ist, payload + off,
								 (size_t)plen - off,
								 NULL, NULL, &step);
				if (rc != 0)
					break;
				off += step;
			} else if (ver == 3U && kind == 5U) {
				rc = oaf_icon_stream_parse_meta(&ist, payload + off,
								(size_t)plen - off);
				if (rc != 0)
					break;
				off += ZTE_OAF_ICON_META_SIZE;
			} else {
				rc = -EINVAL;
				break;
			}
		}
	}

	if (rc == 0 && off != (size_t)plen)
		rc = -EINVAL;
	if (rc == 0 && ver == 3U)
		rc = oaf_icon_stream_finish(&ist);

	if (info_out) {
		info_out->err_code = rc;
		info_out->valid = (rc == 0);
		if (rc == 0 && ver == 3U && ist.meta_seen) {
			info_out->has_icons = true;
			info_out->icon_bytes = ist.slen + ist.alen;
		} else {
			info_out->has_icons = false;
			info_out->icon_bytes = 0;
		}
	}

	zc_secure_zero(payload, plen);
	free(payload);
	return rc;
}

#define OAF_INSPECT_CACHE_PATH	"/tmp/run/sqm-npu-oafdb.meta"
#define OAF_INSPECT_CACHE_MAGIC	0x4F414643U
#define OAF_INSPECT_CACHE_VER	1U

struct oaf_inspect_cache_rec {
	uint32_t magic;
	uint32_t ver;
	uint64_t dev;
	uint64_t ino;
	uint64_t size;
	int64_t  mtime_sec;
	int64_t  mtime_nsec;
	struct zc_oaf_db_info info;
};

int zc_oaf_inspect_db(const char *db_path, struct zc_oaf_db_info *info_out)
{
	const char *p = (db_path && *db_path) ? db_path : ZTE_OAF_DB_DEFAULT_PATH;
	bool use_cache = (strcmp(p, ZTE_OAF_DB_DEFAULT_PATH) == 0);
	char rel_db[384], rel_cache[384], tmp_cache[416];
	struct stat st;
	bool have_stat = (stat(zc_rel_path(p, rel_db, sizeof(rel_db)), &st) == 0);

	if (!have_stat) {
		struct zc_oaf_db_info empty;
		memset(&empty, 0, sizeof(empty));
		empty.err_code = -errno;
		if (info_out)
			*info_out = empty;
		return empty.err_code ? empty.err_code : -ENOENT;
	}

	if (use_cache) {
		FILE *cfp = fopen(zc_rel_path(OAF_INSPECT_CACHE_PATH, rel_cache, sizeof(rel_cache)), "rb");
		if (cfp) {
			struct oaf_inspect_cache_rec rec;
			size_t n = fread(&rec, 1, sizeof(rec), cfp);
			fclose(cfp);
			if (n == sizeof(rec) &&
			    rec.magic == OAF_INSPECT_CACHE_MAGIC &&
			    rec.ver == OAF_INSPECT_CACHE_VER &&
			    rec.dev == (uint64_t)st.st_dev &&
			    rec.ino == (uint64_t)st.st_ino &&
			    rec.size == (uint64_t)st.st_size &&
			    rec.mtime_sec == (int64_t)st.st_mtim.tv_sec &&
			    rec.mtime_nsec == (int64_t)st.st_mtim.tv_nsec) {
				if (info_out)
					*info_out = rec.info;
				return rec.info.err_code;
			}
		}
	}

	struct zc_oaf_db_info local_info;
	int rc = load_binary_oaf_db(p, false, NULL, NULL, NULL, NULL, NULL,
				    NULL, &local_info);
	if (use_cache) {
		struct oaf_inspect_cache_rec rec;
		memset(&rec, 0, sizeof(rec));
		rec.magic = OAF_INSPECT_CACHE_MAGIC;
		rec.ver = OAF_INSPECT_CACHE_VER;
		rec.dev = (uint64_t)st.st_dev;
		rec.ino = (uint64_t)st.st_ino;
		rec.size = (uint64_t)st.st_size;
		rec.mtime_sec = (int64_t)st.st_mtim.tv_sec;
		rec.mtime_nsec = (int64_t)st.st_mtim.tv_nsec;
		rec.info = local_info;
		snprintf(tmp_cache, sizeof(tmp_cache), "%s.tmp.%ld",
			 zc_rel_path(OAF_INSPECT_CACHE_PATH, rel_cache, sizeof(rel_cache)),
			 (long)getpid());
		FILE *wfp = fopen(tmp_cache, "wb");
		if (wfp) {
			bool wrote = (fwrite(&rec, 1, sizeof(rec), wfp) == sizeof(rec));
			if (fclose(wfp) == 0 && wrote) {
				(void)rename(tmp_cache, rel_cache);
			} else {
				(void)unlink(tmp_cache);
			}
		}
	}
	if (info_out)
		*info_out = local_info;
	return rc;
}

static bool parse_port_int(const char *s, unsigned long *out)
{
	char *end = NULL;
	unsigned long v;

	if (!s || !*s)
		return false;
	while (*s && isspace((unsigned char)*s))
		s++;
	if (!*s || *s == '-' || *s == '+')
		return false;
	int base = (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) ? 16 : 10;
	errno = 0;
	v = strtoul(s, &end, base);
	if (errno != 0 || !end || end == s)
		return false;
	while (*end && isspace((unsigned char)*end))
		end++;
	if (*end != '\0')
		return false;
	*out = v;
	return true;
}

static size_t split_port_ranges(const char *spec, uint16_t lo_out[8], uint16_t hi_out[8])
{
	char buf[96], *save = NULL;
	size_t n = 0;

	if (!spec || !*spec || !strcmp(spec, "0") || !strcmp(spec, "-") ||
	    !strcasecmp(spec, "any") || !strcmp(spec, "*")) {
		lo_out[0] = 0;
		hi_out[0] = 0;
		return 1;
	}
	if (strlen(spec) >= sizeof(buf))
		return 0;
	snprintf(buf, sizeof(buf), "%s", spec);
	for (char *tok = strtok_r(buf, ",", &save); tok;
	     tok = strtok_r(NULL, ",", &save)) {
		while (*tok && isspace((unsigned char)*tok))
			tok++;
		if (!*tok)
			return 0;
		if (n >= 8U)
			return 0;
		char *dash = strchr(tok, '-');
		unsigned long a = 0, b = 0;
		bool ok;
		if (dash) {
			*dash++ = '\0';
			ok = parse_port_int(tok, &a) && parse_port_int(dash, &b);
		} else {
			ok = parse_port_int(tok, &a);
			b = a;
		}
		if (!ok || a < 1UL || b > 65535UL || b < a)
			return 0;
		lo_out[n] = (uint16_t)a;
		hi_out[n] = (uint16_t)b;
		n++;
	}
	return n;
}

static bool subspec_head_matches(const char *s)
{
	while (*s && isspace((unsigned char)*s))
		s++;
	if (*s == ';')
		return strchr(s + 1, ';') != NULL;
	static const char * const kws[] = {
		"tcp_udp", "tcp/udp", "tcp", "udp", "any", "0", "*"
	};
	for (size_t i = 0; i < sizeof(kws) / sizeof(kws[0]); i++) {
		size_t kl = strlen(kws[i]);
		if (strncasecmp(s, kws[i], kl) == 0) {
			const char *p = s + kl;
			while (*p && isspace((unsigned char)*p))
				p++;
			if (*p == ';') {
				size_t sc = 0;
				for (const char *q = p; *q; q++) {
					if (*q == ';')
						sc++;
				}
				return sc >= 5U;
			}
		}
	}
	return false;
}

/* Split OAF 3.0 `[sub1,sub2]` into NUL-terminated subspecs in-place */
static size_t split_oaf_subspecs_inplace(char *spec, char *subs[8])
{
	size_t n = 0, semi_cnt = 0;
	char *start = spec;

	for (char *p = spec; *p && n < 7U; p++) {
		if (*p == ';') {
			semi_cnt++;
		} else if (*p == ',' && semi_cnt >= 5U && subspec_head_matches(p + 1)) {
			*p = '\0';
			subs[n++] = start;
			start = p + 1;
			semi_cnt = 0;
		}
	}
	if (*start && n < 8U)
		subs[n++] = start;
	return n;
}

static bool oaf_extra_fields_ignored(char * const *extra, size_t nextra)
{
	for (size_t i = 0; i < nextra; i++) {
		const char *f = extra[i];
		if (!f || !*f)
			continue;
		if (!strcasecmp(f, "ignore") || !strcasecmp(f, "ignore=1"))
			return true;
		if (i == 1U && (!strcmp(f, "1") || !strcasecmp(f, "true")))
			return true;
		if (strstr(f, "ignore=1") != NULL)
			return true;
	}
	return false;
}

static const char *strip_0x(const char *s)
{
	while (*s && isspace((unsigned char)*s))
		s++;
	if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
		return s + 2;
	return s;
}

static int hex_nibble(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return 10 + (c - 'a');
	if (c >= 'A' && c <= 'F')
		return 10 + (c - 'A');
	return -1;
}

/* Normalize OAF dict (`0x` hex, multi-byte hex), report negative offsets, safe token truncation */
static bool normalize_custom_dict(const char *raw_dict, char out[96], bool *all_neg_skipped)
{
	char work[256], *save = NULL;
	size_t wlen = 0, npreds = 0, neg_cnt = 0;

	out[0] = '\0';
	if (all_neg_skipped)
		*all_neg_skipped = false;
	if (!raw_dict || !*raw_dict || !strcmp(raw_dict, "-"))
		return true;

	snprintf(work, sizeof(work), "%s", raw_dict);
	for (char *tok = strtok_r(work, "|", &save); tok; tok = strtok_r(NULL, "|", &save)) {
		while (*tok && isspace((unsigned char)*tok))
			tok++;
		size_t tl = strlen(tok);
		while (tl > 0 && isspace((unsigned char)tok[tl - 1]))
			tok[--tl] = '\0';
		if (!*tok)
			continue;

		char *colon = strchr(tok, ':');
		if (!colon)
			return false;
		*colon++ = '\0';
		if (tok[0] == '-') {
			neg_cnt++;
			fprintf(stderr,
				"oaf_db: skipping unsupported negative dict offset '%s:%s'\n",
				tok, colon);
			continue;
		}
		char *end = NULL;
		const char *off_hex = strip_0x(tok);
		if (!*off_hex)
			return false;
		unsigned long off_val = strtoul(off_hex, &end, 16);
		if (!end || *end != '\0' || off_val >= 512UL)
			return false;

		char *slash = strchr(colon, '/');
		const char *val_hex = strip_0x(colon);
		const char *mask_hex = "";
		if (slash) {
			*slash++ = '\0';
			val_hex = strip_0x(colon);
			mask_hex = strip_0x(slash);
		}
		size_t vlen = strlen(val_hex);
		size_t mlen = strlen(mask_hex);
		if (vlen == 0U || (vlen > 1U && (vlen & 1U) != 0U))
			return false;
		for (size_t i = 0; i < vlen; i++) {
			if (hex_nibble(val_hex[i]) < 0)
				return false;
		}
		for (size_t i = 0; i < mlen; i++) {
			if (hex_nibble(mask_hex[i]) < 0)
				return false;
		}

		size_t nbytes = (vlen == 1U) ? 1U : (vlen / 2U);
		if (mlen > 0U && !(mlen == 1U && nbytes == 1U) &&
		    mlen != 2U && mlen != nbytes * 2U)
			return false;

		for (size_t b = 0; b < nbytes; b++) {
			unsigned long cur_off = off_val + b;
			if (cur_off >= 512UL)
				break;
			int vb = (vlen == 1U) ? hex_nibble(val_hex[0]) :
				 ((hex_nibble(val_hex[2 * b]) << 4) | hex_nibble(val_hex[2 * b + 1]));
			int mb = 0xff;
			if (mlen == 1U)
				mb = hex_nibble(mask_hex[0]);
			else if (mlen == 2U)
				mb = (hex_nibble(mask_hex[0]) << 4) | hex_nibble(mask_hex[1]);
			else if (mlen == nbytes * 2U)
				mb = (hex_nibble(mask_hex[2 * b]) << 4) | hex_nibble(mask_hex[2 * b + 1]);

			char pred[16];
			int pn = (mb == 0xff) ?
				 snprintf(pred, sizeof(pred), "%02lx:%02x", cur_off, vb) :
				 snprintf(pred, sizeof(pred), "%02lx:%02x/%02x", cur_off, vb, mb);
			if (pn <= 0 || (size_t)pn >= sizeof(pred))
				return false;
			size_t add_len = (npreds == 0U) ? (size_t)pn : (1U + (size_t)pn);
			if (npreds >= ZTE_OAF_MAX_SIG_PREDS ||
			    wlen + add_len > ZTE_OAF_MAX_DICT_BYTES)
				break;
			if (npreds > 0U)
				out[wlen++] = '|';
			memcpy(out + wlen, pred, (size_t)pn);
			wlen += (size_t)pn;
			out[wlen] = '\0';
			npreds++;
		}
	}

	if (npreds == 0U && neg_cnt > 0U && all_neg_skipped)
		*all_neg_skipped = true;
	return true;
}

static bool normalize_custom_domain(const char *raw, char out[64])
{
	char tmp[64];
	size_t n = 0;

	out[0] = '\0';
	if (!raw)
		return false;
	while (*raw && isspace((unsigned char)*raw))
		raw++;
	size_t rlen = strlen(raw);
	while (rlen > 0 && isspace((unsigned char)raw[rlen - 1U]))
		rlen--;
	if (rlen < 2U || rlen >= sizeof(tmp))
		return false;
	for (size_t i = 0; i < rlen; i++) {
		if (isspace((unsigned char)raw[i]))
			return false;
		tmp[n++] = (char)tolower((unsigned char)raw[i]);
	}
	tmp[n] = '\0';
	if (strchr(tmp, '.') == NULL && strchr(tmp, '*') == NULL) {
		if (n + 2U >= 64U)
			return false;
		snprintf(out, 64U, "*%.61s*", tmp);
	} else {
		snprintf(out, 64U, "%.63s", tmp);
	}
	return oaf_valid_domain_bytes((const uint8_t *)out, strlen(out));
}

static bool normalize_custom_sig_host(const char *raw, char out[32])
{
	char tmp[32];
	size_t n = 0;

	out[0] = '\0';
	if (!raw)
		return true;
	while (*raw && isspace((unsigned char)*raw))
		raw++;
	size_t rlen = strlen(raw);
	while (rlen > 0 && isspace((unsigned char)raw[rlen - 1U]))
		rlen--;
	if (rlen == 0U || (rlen == 1U && raw[0] == '-'))
		return true;
	if (rlen >= 2U && raw[0] == '*' && raw[1] == '.') {
		raw += 2;
		rlen -= 2;
	} else if (raw[0] == '.') {
		raw++;
		rlen--;
	}
	if (rlen == 0U || rlen >= sizeof(tmp))
		return false;
	for (size_t i = 0; i < rlen; i++) {
		if (isspace((unsigned char)raw[i]))
			return false;
		tmp[n++] = (char)tolower((unsigned char)raw[i]);
	}
	tmp[n] = '\0';
	if (strchr(tmp, '.') == NULL && strchr(tmp, '*') == NULL) {
		if (n + 2U < 32U)
			snprintf(out, 32U, "*%.29s*", tmp);
		else
			snprintf(out, 32U, "%.31s", tmp);
	} else {
		snprintf(out, 32U, "%.31s", tmp);
	}
	return oaf_valid_domain_bytes((const uint8_t *)out, strlen(out));
}

struct oaf_aid_seq {
	uint16_t aid;
	uint16_t seq;
};

static uint16_t next_aid_sig_seq(struct oaf_aid_seq *seqs, size_t *cnt,
				 size_t cap, uint16_t aid)
{
	for (size_t i = 0; i < *cnt; i++) {
		if (seqs[i].aid == aid)
			return seqs[i].seq++;
	}
	if (*cnt < cap) {
		seqs[*cnt].aid = aid;
		seqs[*cnt].seq = 1U;
		(*cnt)++;
		return 0U;
	}
	return 0U;
}

static int parse_custom_oaf_file(const char *custom_path,
				 struct zc_oaf_catalog *cat,
				 struct zc_buf *cmd_out,
				 struct dns_dom_table *dt,
				 struct oaf_uniq_set *uniq_doms,
				 struct oaf_uniq_set *uniq_sigs,
				 struct zc_oaf_load_stats *st)
{
	char rel[384];
	char *line = NULL;
	size_t line_cap = 0;
	ssize_t gl;
	FILE *fp = fopen(zc_rel_path(custom_path, rel, sizeof(rel)), "r");
	uint8_t cur_tid = 4U;
	uint8_t cur_cat = 4U;
	uint16_t next_custom_id = 50000U;
	struct oaf_aid_seq aid_seqs[512];
	size_t n_aid_seqs = 0;
	bool cat_oom = false;
	int parse_err = 0;

	if (!fp)
		return (errno == ENOENT) ? 0 : -errno;

	while ((gl = getline(&line, &line_cap, fp)) >= 0) {
		if (gl > 65536) {
			parse_err = -E2BIG;
			break;
		}
		char *p = line;
		while (*p && isspace((unsigned char)*p))
			p++;
		size_t len = strlen(p);
		while (len > 0 && isspace((unsigned char)p[len - 1]))
			p[--len] = '\0';
		if (!*p)
			continue;

		if (*p == '#') {
			size_t kwlen = 0;
			if (!strncasecmp(p, "#class", 6) && isspace((unsigned char)p[6]))
				kwlen = 6U;
			else if (!strncasecmp(p, "#category", 9) && isspace((unsigned char)p[9]))
				kwlen = 9U;
			if (kwlen > 0) {
				char *c = p + kwlen;
				while (*c && isspace((unsigned char)*c))
					c++;
				char *sp = c;
				while (*sp && !isspace((unsigned char)*sp))
					sp++;
				char *explicit_t = NULL;
				if (*sp) {
					*sp++ = '\0';
					while (*sp && isspace((unsigned char)*sp))
						sp++;
					if (*sp && *sp != '#') {
						explicit_t = sp;
						char *te = sp;
						while (*te && !isspace((unsigned char)*te))
							te++;
						*te = '\0';
					}
				}
				uint8_t alias_cat = 0, alias_tid = 4U;
				if (match_cat_alias(c, &alias_cat, &alias_tid)) {
					cur_cat = alias_cat;
					cur_tid = alias_tid;
				}
				if (explicit_t && parse_target_name(explicit_t, &cur_tid) == 0 && alias_cat == 0)
					cur_cat = target_id_default_cat(cur_tid);
			}
			continue;
		}

		if (st)
			st->custom_lines++;

		char inline_lbl[64] = "";
		char *hash = NULL;
		for (char *s = p; *s; s++) {
			if ((*s == ' ' || *s == '\t') && s[1] == '#') {
				hash = s;
				break;
			}
		}
		if (hash) {
			*hash = '\0';
			char *cm = hash + 2;
			while (*cm && isspace((unsigned char)*cm))
				cm++;
			utf8_safe_copy(inline_lbl, sizeof(inline_lbl), cm);
			size_t plen = strlen(p);
			while (plen > 0 && isspace((unsigned char)p[plen - 1]))
				p[--plen] = '\0';
		}

		char *colon_br = strstr(p, ":[");
		if (!colon_br)
			colon_br = strstr(p, ": [");
		if (colon_br) {
			uint8_t line_tid = cur_tid;
			char *last_rbr = strrchr(colon_br, ']');
			if (!last_rbr)
				continue;
			char *tail = last_rbr + 1;
			while (*tail && isspace((unsigned char)*tail))
				tail++;
			size_t tlen = strlen(tail);
			while (tlen > 0 && isspace((unsigned char)tail[tlen - 1]))
				tail[--tlen] = '\0';
			if (*tail)
				(void)parse_target_name(tail, &line_tid);
			*(last_rbr + 1) = '\0';

			char head_buf[128];
			size_t hl = (size_t)(colon_br - p);
			if (hl >= sizeof(head_buf))
				hl = sizeof(head_buf) - 1U;
			memcpy(head_buf, p, hl);
			head_buf[hl] = '\0';

			char *hp = head_buf;
			uint16_t explicit_aid = 0U;
			while (*hp && isspace((unsigned char)*hp))
				hp++;
			if (isdigit((unsigned char)*hp)) {
				char *num_end = NULL;
				unsigned long parsed_id = strtoul(hp, &num_end, 10);
				if (num_end && isspace((unsigned char)*num_end)) {
					char *after = num_end;
					while (*after && isspace((unsigned char)*after))
						after++;
					if (*after) {
						if (parsed_id >= 1UL && parsed_id <= 49999UL)
							explicit_aid = (uint16_t)parsed_id;
						hp = after;
					}
				}
			}

			uint8_t app_cat = cur_cat;
			char app_label[56];
			split_cat_and_app(hp, cur_cat, line_tid, &app_cat,
					  app_label, sizeof(app_label));
			uint16_t aid = catalog_register_custom(cat, explicit_aid, app_cat,
							       app_label, &next_custom_id,
							       &cat_oom);
			if (aid == 0U)
				continue;

			char *cur_br = colon_br + 1;
			while ((cur_br = strchr(cur_br, '[')) != NULL) {
				char *end_br = strchr(cur_br + 1, ']');
				if (!end_br)
					break;
				char raw_spec[512];
				size_t sl = (size_t)(end_br - (cur_br + 1));
				if (sl >= sizeof(raw_spec))
					sl = sizeof(raw_spec) - 1U;
				memcpy(raw_spec, cur_br + 1, sl);
				raw_spec[sl] = '\0';
				cur_br = end_br + 1;

				char *subspecs[8];
				size_t nsub = split_oaf_subspecs_inplace(raw_spec, subspecs);
				for (size_t sub_i = 0; sub_i < nsub; sub_i++) {
					char *fields[10] = { "", "", "", "", "", "", "", "", "", "" };
					size_t nfields = 0;
					char *sc = subspecs[sub_i];
					while (sc && nfields < 10U) {
						char *semi = strchr(sc, ';');
						if (semi) {
							*semi = '\0';
							fields[nfields] = sc;
							sc = semi + 1;
						} else {
							fields[nfields] = sc;
							sc = NULL;
						}
						while (*fields[nfields] && isspace((unsigned char)*fields[nfields]))
							fields[nfields]++;
						size_t fl = strlen(fields[nfields]);
						while (fl > 0 && isspace((unsigned char)fields[nfields][fl - 1]))
							fields[nfields][--fl] = '\0';
						nfields++;
					}
					if (nfields > 6U && oaf_extra_fields_ignored(&fields[6], nfields - 6U))
						continue;

					const char *p_raw = fields[0];
					const char *sp_raw = fields[1];
					const char *dp_raw = fields[2];
					const char *h_raw = fields[3];
					const char *r_raw = fields[4];
					const char *d_raw = fields[5];

					if (strcmp(h_raw, "-") == 0)
						h_raw = "";
					if (strcmp(r_raw, "-") == 0)
						r_raw = "";

					if (*h_raw && !*sp_raw && !*dp_raw && !*r_raw && !*d_raw) {
						char hbuf[256], *hsave = NULL;
						snprintf(hbuf, sizeof(hbuf), "%s", h_raw);
						for (char *ht = strtok_r(hbuf, ",", &hsave); ht;
						     ht = strtok_r(NULL, ",", &hsave)) {
							char dom_norm[64];
							if (normalize_custom_domain(ht, dom_norm)) {
								emit_domain_rule(cmd_out, dt, uniq_doms,
										 dom_norm, line_tid,
										 true, app_cat, aid);
								if (st)
									st->custom_domains++;
							}
						}
						continue;
					}

					char dict_norm[96];
					bool all_neg = false;
					if (!normalize_custom_dict(d_raw, dict_norm, &all_neg))
						continue;
					if (*r_raw && !oaf_valid_req_token((const uint8_t *)r_raw,
									   strlen(r_raw)))
						continue;

					uint8_t protos[2] = { 0, 0 };
					size_t nproto = 1;
					if (!strcasecmp(p_raw, "tcp_udp") || !strcasecmp(p_raw, "tcp/udp")) {
						protos[0] = 6U;
						protos[1] = 17U;
						nproto = 2;
					} else if (!strcasecmp(p_raw, "tcp")) {
						protos[0] = 6U;
					} else if (!strcasecmp(p_raw, "udp")) {
						protos[0] = 17U;
					}

					uint16_t sp_lo[8], sp_hi[8], dp_lo[8], dp_hi[8];
					size_t nsp = split_port_ranges(sp_raw, sp_lo, sp_hi);
					size_t ndp = split_port_ranges(dp_raw, dp_lo, dp_hi);
					if (nsp == 0U || ndp == 0U)
						continue;

					char hosts[8][32];
					size_t nhost = 0;
					bool host_bad = false;
					if (*h_raw) {
						char hbuf[256], *hsave = NULL;
						if (strlen(h_raw) >= sizeof(hbuf)) {
							host_bad = true;
						} else {
							snprintf(hbuf, sizeof(hbuf), "%s", h_raw);
							for (char *ht = strtok_r(hbuf, ",", &hsave);
							     ht;
							     ht = strtok_r(NULL, ",", &hsave)) {
								if (nhost >= 8U ||
								    !normalize_custom_sig_host(ht, hosts[nhost]) ||
								    !hosts[nhost][0]) {
									host_bad = true;
									break;
								}
								nhost++;
							}
						}
						if (host_bad || nhost == 0U)
							continue;
					} else {
						hosts[0][0] = '\0';
						nhost = 1;
					}
					if (all_neg && sp_hi[0] == 0U && dp_hi[0] == 0U &&
					    !*r_raw && !hosts[0][0])
						continue;

					for (size_t pi = 0; pi < nproto; pi++) {
						for (size_t si = 0; si < nsp; si++) {
							for (size_t di = 0; di < ndp; di++) {
								for (size_t hi = 0; hi < nhost; hi++) {
									if (sp_hi[si] == 0U && dp_hi[di] == 0U &&
									    !dict_norm[0] && !*r_raw && !hosts[hi][0])
										continue;
									char sname[24];
									uint16_t sseq = next_aid_sig_seq(
										aid_seqs, &n_aid_seqs, 512U, aid);
									snprintf(sname, sizeof(sname), "c%u_%u",
										 (unsigned int)aid,
										 (unsigned int)sseq);
									emit_sig_rule(cmd_out, uniq_sigs,
										      sname, protos[pi],
										      sp_lo[si], sp_hi[si],
										      dp_lo[di], dp_hi[di],
										      dict_norm, r_raw, hosts[hi],
										      line_tid, true,
										      app_cat, aid);
									if (st)
										st->custom_sigs++;
								}
							}
						}
					}
					zc_secure_zero(dict_norm, sizeof(dict_norm));
					zc_secure_zero(hosts, sizeof(hosts));
				}
			}
			continue;
		}

		if (strncmp(p, "domain ", 7) == 0 || strncmp(p, "domain\t", 7) == 0) {
			char *save = NULL;
			(void)strtok_r(p, " \t", &save);
			char *pat = strtok_r(NULL, " \t", &save);
			char *tstr = strtok_r(NULL, " \t", &save);
			char *lbl_rest = save ? save : "";
			while (*lbl_rest && isspace((unsigned char)*lbl_rest))
				lbl_rest++;
			uint8_t tid = cur_tid;
			char dom_norm[64];
			if (pat && (!tstr || parse_target_name(tstr, &tid) == 0) &&
			    normalize_custom_domain(pat, dom_norm)) {
				uint8_t app_cat = cur_cat;
				char app_label[56];
				const char *raw_l = *lbl_rest ? lbl_rest :
						    (inline_lbl[0] ? inline_lbl : "域名识别应用");
				split_cat_and_app(raw_l, cur_cat, tid, &app_cat,
						  app_label, sizeof(app_label));
				uint16_t aid = catalog_register_custom(cat, 0U, app_cat,
								       app_label, &next_custom_id,
								       &cat_oom);
				if (aid == 0U) {
					zc_secure_zero(dom_norm, sizeof(dom_norm));
					continue;
				}
				emit_domain_rule(cmd_out, dt, uniq_doms, dom_norm, tid, true, app_cat, aid);
				zc_secure_zero(dom_norm, sizeof(dom_norm));
				if (st)
					st->custom_domains++;
			}
			continue;
		}

		if (strncmp(p, "sig ", 4) == 0 || strncmp(p, "sig\t", 4) == 0) {
			char *save = NULL;
			(void)strtok_r(p, " \t", &save);
			char *name = strtok_r(NULL, " \t", &save);
			char *pr = strtok_r(NULL, " \t", &save);
			char *sp = strtok_r(NULL, " \t", &save);
			char *dp = strtok_r(NULL, " \t", &save);
			char *dc = strtok_r(NULL, " \t", &save);
			char *tg = strtok_r(NULL, " \t", &save);
			char *rq = strtok_r(NULL, " \t", &save);
			char *hs = strtok_r(NULL, " \t", &save);
			uint8_t tid = cur_tid;
			if (!name || !pr || !sp || !dp || !dc || !tg ||
			    parse_target_name(tg, &tid) < 0)
				continue;
			char dict_norm[96], host_norm[32];
			bool all_neg = false;
			if (!normalize_custom_dict(dc, dict_norm, &all_neg) ||
			    !normalize_custom_sig_host(hs, host_norm))
				continue;
			const char *req_use = (rq && strcmp(rq, "-")) ? rq : "";
			if (*req_use && !oaf_valid_req_token((const uint8_t *)req_use,
							     strlen(req_use)))
				continue;

			uint8_t app_cat = cur_cat;
			char app_label[56];
			split_cat_and_app(inline_lbl[0] ? inline_lbl : name,
					  cur_cat, tid, &app_cat,
					  app_label, sizeof(app_label));
			uint16_t aid = catalog_register_custom(cat, 0U, app_cat,
							       app_label, &next_custom_id,
							       &cat_oom);
			if (aid == 0U)
				continue;
			uint8_t pid = !strcasecmp(pr, "tcp") ? 6U :
				      (!strcasecmp(pr, "udp") ? 17U : 0U);
			uint16_t sp_lo[8], sp_hi[8], dp_lo[8], dp_hi[8];
			size_t nsp = split_port_ranges(sp, sp_lo, sp_hi);
			size_t ndp = split_port_ranges(dp, dp_lo, dp_hi);
			if (nsp == 0U || ndp == 0U)
				continue;
			for (size_t i = 0; i < nsp; i++) {
				for (size_t j = 0; j < ndp; j++) {
					if (sp_hi[i] == 0U && dp_hi[j] == 0U &&
					    !dict_norm[0] && !*req_use && !host_norm[0])
						continue;
					char sname[24];
					uint16_t sseq = next_aid_sig_seq(aid_seqs, &n_aid_seqs, 512U, aid);
					snprintf(sname, sizeof(sname), "c%u_%u",
						 (unsigned int)aid, (unsigned int)sseq);
					emit_sig_rule(cmd_out, uniq_sigs, sname, pid,
						      sp_lo[i], sp_hi[i],
						      dp_lo[j], dp_hi[j],
						      dict_norm, req_use, host_norm,
						      tid, true, app_cat, aid);
					if (st)
						st->custom_sigs++;
				}
			}
			zc_secure_zero(dict_norm, sizeof(dict_norm));
			zc_secure_zero(host_norm, sizeof(host_norm));
		}
	}

	int io_err = ferror(fp) ? -EIO : 0;
	free(line);
	fclose(fp);
	if (parse_err < 0)
		return parse_err;
	if (io_err < 0)
		return io_err;
	if (cat_oom || cmd_out->oom || (dt && dt->oom) ||
	    (uniq_doms && uniq_doms->oom) || (uniq_sigs && uniq_sigs->oom))
		return -ENOMEM;
	return 0;
}

int zc_oaf_build_sqm_cmds(const char *db_path, bool enable_builtin,
			  const char *custom_path, bool enable_custom,
			  struct zc_buf *cmd_out,
			  struct zc_buf *dnsmasq_out,
			  struct zc_oaf_load_stats *stats_out,
			  struct zc_oaf_catalog *cat_out)
{
	struct zc_oaf_load_stats st;
	struct zc_oaf_catalog cat;
	struct dns_dom_table dt;
	struct oaf_uniq_set uniq_doms, uniq_sigs;
	struct zc_buf stage_cmds;
	int rc = 0;

	if (!cmd_out || cmd_out->oom || (dnsmasq_out && dnsmasq_out->oom))
		return -EINVAL;

	memset(&st, 0, sizeof(st));
	memset(&cat, 0, sizeof(cat));
	memset(&dt, 0, sizeof(dt));
	memset(&uniq_doms, 0, sizeof(uniq_doms));
	memset(&uniq_sigs, 0, sizeof(uniq_sigs));
	if (cat_out)
		memset(cat_out, 0, sizeof(*cat_out));
	zc_buf_init(&stage_cmds, 4096);
	if (stage_cmds.oom)
		return -ENOMEM;

	if (enable_builtin) {
		const char *p = (db_path && *db_path) ? db_path : ZTE_OAF_DB_DEFAULT_PATH;
		rc = load_binary_oaf_db(p, true, &cat, &stage_cmds, &dt,
					&uniq_doms, &uniq_sigs, &st, NULL);
		if (rc < 0 && rc != -ENOENT)
			goto out_fail;
		rc = 0;
	}

	if (enable_custom) {
		const char *cp = (custom_path && *custom_path) ?
				 custom_path : ZTE_CUSTOM_OAF_DEFAULT_PATH;
		rc = parse_custom_oaf_file(cp, &cat, &stage_cmds, &dt,
					   &uniq_doms, &uniq_sigs, &st);
		if (rc < 0)
			goto out_fail;
	}

	if (stage_cmds.oom || dt.oom || uniq_doms.oom || uniq_sigs.oom) {
		rc = -ENOMEM;
		goto out_fail;
	}
	if (uniq_doms.count > ZTE_OAF_MAX_DOMAINS ||
	    uniq_sigs.count > ZTE_OAF_MAX_SIGS) {
		rc = -E2BIG;
		goto out_fail;
	}

	zc_buf_puts(cmd_out, "oaf begin\n");
	if (stage_cmds.len > 0)
		zc_buf_putn(cmd_out, stage_cmds.data, stage_cmds.len);
	zc_buf_puts(cmd_out, "oaf commit\n");
	if (cmd_out->oom) {
		rc = -ENOMEM;
		goto out_fail;
	}

	dns_dom_emit_all(&dt, dnsmasq_out);
	if (dnsmasq_out && dnsmasq_out->oom) {
		rc = -ENOMEM;
		goto out_fail;
	}
	if (cat_out) {
		*cat_out = cat;
		memset(&cat, 0, sizeof(cat));
	}

out_fail:
	if (stage_cmds.data)
		zc_secure_zero(stage_cmds.data, stage_cmds.len);
	zc_buf_free(&stage_cmds);
	free(dt.items);
	oaf_uniq_free(&uniq_doms);
	oaf_uniq_free(&uniq_sigs);
	zc_oaf_catalog_free(&cat);
	if (stats_out)
		*stats_out = st;
	return rc;
}

/* --------------------------------------------------------------------------
 * ZOAF v3 optional icon pack
 *
 * Zero-builtin: sprite.webp + apps.json are generated externally by
 * package/zte/luci-app-zte-sqm/tools/gen-app-icons.py and embedded into the
 * user-supplied oaf.db (compile-oaf-db.py --icons-dir).  Neither the repo
 * nor the firmware image carries third-party icon assets.  At runtime the
 * pack is extracted into tmpfs and LuCI reads it through the luci-static
 * symlink /www/luci-static/resources/zte-sqm-icons -> /tmp/run/sqm-npu-icons.
 * When the db has no icon pack (ZOAF v1/v2 or v3 without ICON_META), is
 * disabled, or fails validation, any stale tmpfs copy is removed so the
 * frontend gracefully falls back to text-only chips.
 * -------------------------------------------------------------------------- */

static int oaf_icon_read_file(const char *path, size_t max_len,
			      uint8_t **out, size_t *out_len)
{
	FILE *fp;
	struct stat sb;
	uint8_t *buf;
	size_t len;

	if (!path || !out || !out_len)
		return -EINVAL;
	*out = NULL;
	*out_len = 0;
	fp = fopen(path, "rb");
	if (!fp)
		return -errno;
	if (fstat(fileno(fp), &sb) != 0 || !S_ISREG(sb.st_mode) || sb.st_size < 0) {
		int e = errno ? -errno : -EINVAL;
		fclose(fp);
		return e;
	}
	if ((uint64_t)sb.st_size > (uint64_t)max_len) {
		fclose(fp);
		return -E2BIG;
	}
	len = (size_t)sb.st_size;
	buf = malloc(len ? len : 1U);
	if (!buf) {
		fclose(fp);
		return -ENOMEM;
	}
	if (len > 0 && fread(buf, 1, len, fp) != len) {
		fclose(fp);
		free(buf);
		return -EIO;
	}
	fclose(fp);
	*out = buf;
	*out_len = len;
	return 0;
}

static int oaf_icon_build_path(const char *dir, const char *name,
			       char *out, size_t out_sz)
{
	int n = snprintf(out, out_sz, "%s/%s", dir, name);
	return (n > 0 && (size_t)n < out_sz) ? 0 : -ENAMETOOLONG;
}

static bool oaf_icon_file_matches(const char *path, const uint8_t *data, size_t len)
{
	uint8_t *have = NULL;
	size_t have_len = 0;
	bool ok;

	if (oaf_icon_read_file(path, ZTE_OAF_MAX_ICON_FILE_BYTES, &have, &have_len) != 0)
		return false;
	ok = (have_len == len) && (len == 0 || memcmp(have, data, len) == 0);
	free(have);
	return ok;
}

/* 1 = written, 0 = already up to date, negative errno = failure */
static int oaf_icon_write_file(const char *dir, const char *name,
			       const uint8_t *data, size_t len)
{
	char path[512], tmp[576];
	int fd, n, rc = 0;
	size_t written = 0;

	if (oaf_icon_build_path(dir, name, path, sizeof(path)) != 0)
		return -ENAMETOOLONG;
	if (oaf_icon_file_matches(path, data, len))
		return 0;
	n = snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, (int)getpid());
	if (n <= 0 || (size_t)n >= sizeof(tmp))
		return -ENAMETOOLONG;
	int oflags = O_WRONLY | O_CREAT | O_TRUNC;
#ifdef O_NOFOLLOW
	oflags |= O_NOFOLLOW;
#endif
	fd = open(tmp, oflags, 0644);
	if (fd < 0)
		return -errno;
	while (written < len) {
		ssize_t w = write(fd, data + written, len - written);
		if (w <= 0) {
			if (w < 0 && errno == EINTR)
				continue;
			rc = (w < 0 && errno) ? -errno : -EIO;
			break;
		}
		written += (size_t)w;
	}
	if (rc == 0)
		(void)fchmod(fd, 0644);
	if (close(fd) != 0 && rc == 0)
		rc = -errno;
	if (rc != 0) {
		(void)unlink(tmp);
		return rc;
	}
	if (rename(tmp, path) != 0) {
		rc = -errno;
		(void)unlink(tmp);
		return rc;
	}
	return 1;
}

void zc_oaf_remove_icons(const char *dir_path)
{
	char dir_rel[384], sprite_path[512], apps_path[512];
	const char *dir;

	dir = zc_rel_path((dir_path && *dir_path) ? dir_path : ZTE_OAF_ICON_DIR_PATH,
			  dir_rel, sizeof(dir_rel));
	if (oaf_icon_build_path(dir, ZTE_OAF_ICON_SPRITE_NAME,
				sprite_path, sizeof(sprite_path)) == 0)
		(void)unlink(sprite_path);
	if (oaf_icon_build_path(dir, ZTE_OAF_ICON_APPS_NAME,
				apps_path, sizeof(apps_path)) == 0)
		(void)unlink(apps_path);
}

int zc_oaf_export_icons(const char *db_path, const char *dir_path)
{
	const char *db = (db_path && *db_path) ? db_path : ZTE_OAF_DB_DEFAULT_PATH;
	char db_rel[384], dir_rel[384], tmp_rel[384], run_rel[384];
	uint8_t *raw = NULL, *sprite = NULL, *apps = NULL;
	const uint8_t *payload;
	size_t raw_len = 0, plen, off = 0;
	uint32_t rec_cnt, expected_crc, i;
	struct oaf_icon_stream ist;
	const char *dir;
	int rc;

	oaf_icon_stream_init(&ist);
	dir = zc_rel_path((dir_path && *dir_path) ? dir_path : ZTE_OAF_ICON_DIR_PATH,
			  dir_rel, sizeof(dir_rel));
	rc = oaf_icon_read_file(zc_rel_path(db, db_rel, sizeof(db_rel)),
				28U + ZTE_OAF_DB_MAX_PAYLOAD, &raw, &raw_len);
	if (rc != 0) {
		zc_oaf_remove_icons(dir_path);
		return rc;
	}
	if (raw_len < 28U || memcmp(raw, ZTE_OAF_DB_MAGIC, 4) != 0) {
		rc = -EINVAL;
		goto out_clean;
	}
	uint16_t ver = rd_le16(raw + 4);
	uint16_t flags = rd_le16(raw + 6);
	rec_cnt = rd_le32(raw + 16);
	plen = rd_le32(raw + 20);
	expected_crc = rd_le32(raw + 24);
	if (ver < 1U || ver > 3U || flags != 0U ||
	    plen > ZTE_OAF_DB_MAX_PAYLOAD || rec_cnt > 16384U ||
	    raw_len != 28U + plen) {
		rc = -EINVAL;
		goto out_clean;
	}
	if (zc_crc32_ieee(raw + 28, plen) != expected_crc) {
		rc = -EBADMSG;
		goto out_clean;
	}
	if (ver < 3U) {
		/* ZOAF v1/v2: no icon pack; drop any stale tmpfs copy. */
		zc_oaf_remove_icons(dir_path);
		rc = 0;
		goto out;
	}
	payload = raw + 28;
	for (i = 0; i < rec_cnt; i++) {
		if (off >= plen) {
			rc = -EINVAL;
			goto out_clean;
		}
		uint8_t kind = payload[off];
		if (kind == 3U) {
			if (off + 5U > plen) {
				rc = -EINVAL;
				goto out_clean;
			}
			size_t step = 5U + (size_t)payload[off + 4U];
			if (off + step > plen) {
				rc = -EINVAL;
				goto out_clean;
			}
			off += step;
		} else if (kind == 1U) {
			if (off + 6U > plen) {
				rc = -EINVAL;
				goto out_clean;
			}
			size_t step = 6U + (size_t)payload[off + 5U];
			if (off + step > plen) {
				rc = -EINVAL;
				goto out_clean;
			}
			off += step;
		} else if (kind == 2U) {
			if (off + 18U > plen) {
				rc = -EINVAL;
				goto out_clean;
			}
			size_t step = 18U + (size_t)payload[off + 14U] +
				      (size_t)payload[off + 15U] +
				      (size_t)payload[off + 16U] +
				      (size_t)payload[off + 17U];
			if (off + step > plen) {
				rc = -EINVAL;
				goto out_clean;
			}
			off += step;
		} else if (kind == 4U) {
			size_t step = 0;
			rc = oaf_icon_stream_parse_chunk(&ist, payload + off,
							 plen - off,
							 sprite, apps, &step);
			if (rc != 0)
				goto out_clean;
			off += step;
		} else if (kind == 5U) {
			rc = oaf_icon_stream_parse_meta(&ist, payload + off,
							plen - off);
			if (rc != 0)
				goto out_clean;
			sprite = malloc(ist.slen);
			apps = malloc(ist.alen);
			if (!sprite || !apps) {
				rc = -ENOMEM;
				goto out_clean;
			}
			off += ZTE_OAF_ICON_META_SIZE;
		} else {
			rc = -EINVAL;
			goto out_clean;
		}
	}
	if (off != plen) {
		rc = -EINVAL;
		goto out_clean;
	}
	if (!ist.meta_seen) {
		/* ZOAF v3 without optional icon pack: remove any stale copy. */
		zc_oaf_remove_icons(dir_path);
		rc = 0;
		goto out;
	}
	rc = oaf_icon_stream_finish(&ist);
	if (rc != 0)
		goto out_clean;

	(void)mkdir(zc_rel_path("/tmp", tmp_rel, sizeof(tmp_rel)), 0755);
	(void)mkdir(zc_rel_path("/tmp/run", run_rel, sizeof(run_rel)), 0755);
	(void)mkdir(dir, 0755);
	(void)chmod(dir, 0755);
	rc = oaf_icon_write_file(dir, ZTE_OAF_ICON_SPRITE_NAME, sprite, ist.slen);
	if (rc < 0)
		goto out_clean;
	rc = oaf_icon_write_file(dir, ZTE_OAF_ICON_APPS_NAME, apps, ist.alen);
	if (rc < 0)
		goto out_clean;
	rc = 0;
	goto out;

out_clean:
	zc_oaf_remove_icons(dir_path);
out:
	free(raw);
	free(sprite);
	free(apps);
	return rc;
}
