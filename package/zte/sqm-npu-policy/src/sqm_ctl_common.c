// SPDX-License-Identifier: GPL-2.0-only
#include "sqm_ctl_internal.h"

const uint32_t g_default_weights[8] = {
	245760, 65536, 65536, 16384, 16384, 16384, 4096, 1536
};

const char * const g_counter_keys[16] = {
	"dpi_bt_handshake",
	"dpi_bt_dht",
	"dpi_bt_tracker",
	"dpi_utp",
	"dpi_stun",
	"dpi_web",
	"dpi_sni",
	"dpi_sig",
	"fanout_triggers",
	"demotions_elephant",
	"demotions_retroactive",
	"demotions_bulk",
	"demotions_pps",
	"demotions_ack",
	"whitelist_hits",
	"hw_port_hints",
};

const char *learn_reason_str(uint8_t r)
{
	switch (r) {
	case 1: return "bt_handshake";
	case 2: return "bt_dht";
	case 3: return "bt_tracker";
	case 4: return "utp";
	case 5: return "fanout";
	case 6: return "elephant";
	case 7: return "sni_sig";
	default: return "none";
	}
}

bool parse_mac_str(const char *s, uint8_t mac[6])
{
	uint8_t out[6];

	if (!s)
		return false;
	while (*s && isspace((unsigned char)*s))
		s++;
	for (int i = 0; i < 6; i++) {
		if (!isxdigit((unsigned char)s[0]) || !isxdigit((unsigned char)s[1]))
			return false;
		char hex[3] = { s[0], s[1], '\0' };
		out[i] = (uint8_t)strtoul(hex, NULL, 16);
		s += 2;
		if (i < 5) {
			if (*s != ':')
				return false;
			s++;
		}
	}
	while (*s && isspace((unsigned char)*s))
		s++;
	if (*s != '\0' || (out[0] & 0x01U) != 0U)
		return false;
	if ((out[0] | out[1] | out[2] | out[3] | out[4] | out[5]) == 0U)
		return false;
	memcpy(mac, out, 6);
	return true;
}

void format_mac_str(const uint8_t mac[6], char out[20])
{
	snprintf(out, 20, "%02x:%02x:%02x:%02x:%02x:%02x",
		 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

void format_family_addr(uint8_t family, const uint8_t addr[16],
			       char *out, size_t out_sz)
{
	out[0] = '\0';
	if (family == AF_INET || family == 2U)
		(void)inet_ntop(AF_INET, addr, out, (socklen_t)out_sz);
	else if (family == AF_INET6 || family == 10U)
		(void)inet_ntop(AF_INET6, addr, out, (socklen_t)out_sz);
	if (!out[0])
		snprintf(out, out_sz, "0.0.0.0");
}

int local_tz_offset_minutes(struct tm *lt_out)
{
	time_t now = time(NULL);
	struct tm lt, gt;

	if (lt_out)
		memset(lt_out, 0, sizeof(*lt_out));
	if (!localtime_r(&now, &lt) || !gmtime_r(&now, &gt))
		return 480; /* Default UTC+8 if clock unavailable */
	if (lt_out)
		*lt_out = lt;

	int day_diff = lt.tm_yday - gt.tm_yday;
	if (day_diff > 1)
		day_diff = -1;
	else if (day_diff < -1)
		day_diff = 1;
	int mins = day_diff * 1440 + (lt.tm_hour - gt.tm_hour) * 60 +
		   (lt.tm_min - gt.tm_min);
	if (mins < -840)
		mins = -840;
	if (mins > 840)
		mins = 840;
	return mins;
}

static bool parse_hhmm_minutes(const char *s, uint16_t *min_out, uint16_t defval)
{
	unsigned int hh = 0, mm = 0;

	if (!s || !*s) {
		*min_out = defval;
		return true;
	}
	if (sscanf(s, "%u:%u", &hh, &mm) != 2)
		return false;
	if (hh == 24U && mm == 0U) {
		*min_out = 1440U;
		return true;
	}
	if (hh > 23U || mm > 59U)
		return false;
	*min_out = (uint16_t)(hh * 60U + mm);
	return true;
}

/*
 * Parse weekday spec into bitmask matching tm_wday & kernel days_mask:
 *   bit 0 = Sun (0 or 7), bit 1 = Mon (1) ... bit 6 = Sat (6).
 */
static uint8_t parse_weekdays_mask(const char *s)
{
	if (!s || !*s || !strcasecmp(s, "all") || !strcasecmp(s, "daily") ||
	    !strcmp(s, "*"))
		return 0x7fU;
	if (!strcasecmp(s, "weekdays") || !strcasecmp(s, "workdays"))
		return 0x3eU; /* Mon..Fri */
	if (!strcasecmp(s, "weekend") || !strcasecmp(s, "weekends"))
		return 0x41U; /* Sun,Sat */

	char buf[128], *save = NULL;
	uint8_t mask = 0;
	snprintf(buf, sizeof(buf), "%s", s);
	for (char *tok = strtok_r(buf, " ,;\t", &save); tok;
	     tok = strtok_r(NULL, " ,;\t", &save)) {
		if (!strcasecmp(tok, "sun") || !strcmp(tok, "0") || !strcmp(tok, "7"))
			mask |= (1U << 0);
		else if (!strcasecmp(tok, "mon") || !strcmp(tok, "1"))
			mask |= (1U << 1);
		else if (!strcasecmp(tok, "tue") || !strcmp(tok, "2"))
			mask |= (1U << 2);
		else if (!strcasecmp(tok, "wed") || !strcmp(tok, "3"))
			mask |= (1U << 3);
		else if (!strcasecmp(tok, "thu") || !strcmp(tok, "4"))
			mask |= (1U << 4);
		else if (!strcasecmp(tok, "fri") || !strcmp(tok, "5"))
			mask |= (1U << 5);
		else if (!strcasecmp(tok, "sat") || !strcmp(tok, "6"))
			mask |= (1U << 6);
		else if (strncmp(tok, "0x", 2) == 0)
			mask |= (uint8_t)(strtoul(tok, NULL, 16) & 0x7fU);
	}
	return mask ? mask : 0x7fU;
}

static bool time_window_is_active(uint8_t days_mask, uint16_t start_min,
				  uint16_t end_min, int wday, int cur_min)
{
	if (wday < 0 || wday > 6 || days_mask == 0)
		return false;
	if (start_min == end_min)
		return (days_mask & (1U << wday)) != 0U;
	if (start_min < end_min) {
		if (!(days_mask & (1U << wday)))
			return false;
		return cur_min >= (int)start_min && cur_min < (int)end_min;
	}
	/* Cross-midnight window (e.g. 23:00 -> 07:00) */
	if (cur_min >= (int)start_min && (days_mask & (1U << wday)))
		return true;
	int prev_wday = (wday + 6) % 7;
	if (cur_min < (int)end_min && (days_mask & (1U << prev_wday)))
		return true;
	return false;
}

bool zc_valid_token_no_ctrl(const char *s, size_t max_len)
{
	size_t len;

	if (!s || !*s)
		return false;
	len = strlen(s);
	if (len == 0U || len > max_len)
		return false;
	for (size_t i = 0; i < len; i++) {
		unsigned char c = (unsigned char)s[i];
		if (c <= 0x20U || c >= 0x7fU)
			return false;
		if (c == ';' || c == '\'' || c == '"' || c == '\\' ||
		    c == '`' || c == '$' || c == '{' || c == '}')
			return false;
	}
	return true;
}

bool zc_parse_u32_strict(const char *s, uint32_t min_v, uint32_t max_v,
				uint32_t *out)
{
	if (!s || !*s)
		return false;
	uint64_t acc = 0ULL;
	for (const char *p = s; *p; p++) {
		if (*p < '0' || *p > '9')
			return false;
		acc = acc * 10ULL + (uint64_t)(*p - '0');
		if (acc > (uint64_t)max_v)
			return false;
	}
	if (acc < (uint64_t)min_v)
		return false;
	if (out)
		*out = (uint32_t)acc;
	return true;
}

bool zc_valid_ifname(const char *s)
{
	size_t len;

	if (!zc_valid_token_no_ctrl(s, 15U))
		return false;
	if (!strcmp(s, ".") || !strcmp(s, ".."))
		return false;
	len = strlen(s);
	if (!isalnum((unsigned char)s[0]))
		return false;
	for (size_t i = 0; i < len; i++) {
		unsigned char c = (unsigned char)s[i];
		if (!(isalnum(c) || c == '_' || c == '-' || c == '.'))
			return false;
	}
	return true;
}

bool zc_valid_ip_or_cidr_ex(const char *s, bool allow_cidr,
				   bool host_only_cidr, int *af_out)
{
	char addr_buf[64];
	const char *slash;
	uint32_t plen = 0U;
	bool has_cidr = false;
	unsigned char bin[16];

	if (!zc_valid_token_no_ctrl(s, 64U))
		return false;

	slash = strchr(s, '/');
	if (slash) {
		if (!allow_cidr)
			return false;
		if (strchr(slash + 1, '/') != NULL)
			return false;
		size_t alen = (size_t)(slash - s);
		if (alen == 0U || alen >= sizeof(addr_buf))
			return false;
		memcpy(addr_buf, s, alen);
		addr_buf[alen] = '\0';
		if (!zc_parse_u32_strict(slash + 1, 0U, 128U, &plen))
			return false;
		has_cidr = true;
	} else {
		if (strlen(s) >= sizeof(addr_buf))
			return false;
		snprintf(addr_buf, sizeof(addr_buf), "%s", s);
	}

	if (strchr(addr_buf, ':') != NULL) {
		if (inet_pton(AF_INET6, addr_buf, bin) != 1)
			return false;
		if (has_cidr && (host_only_cidr ? (plen != 128U) : (plen > 128U)))
			return false;
		if (af_out)
			*af_out = AF_INET6;
		return true;
	}
	if (inet_pton(AF_INET, addr_buf, bin) != 1)
		return false;
	if (has_cidr && (host_only_cidr ? (plen != 32U) : (plen > 32U)))
		return false;
	if (af_out)
		*af_out = AF_INET;
	return true;
}

bool zc_valid_ip_or_cidr(const char *s, bool allow_cidr)
{
	return zc_valid_ip_or_cidr_ex(s, allow_cidr, false, NULL);
}

bool zc_format_port_spec(const char *expr, char *norm_out,
				size_t norm_sz, bool *neg_out,
				bool *multi_out)
{
	if (!expr)
		return false;
	while (*expr == ' ' || *expr == '\t')
		expr++;
	if (!*expr)
		return false;

	bool neg = false;
	if (strncmp(expr, "!=", 2) == 0) {
		neg = true;
		expr += 2;
		while (*expr == ' ' || *expr == '\t')
			expr++;
	}
	if (!*expr || strlen(expr) > 128U)
		return false;
	for (const char *p = expr; *p; p++) {
		unsigned char c = (unsigned char)*p;
		if (!((c >= '0' && c <= '9') || c == '-' || c == ',' ||
		      c == ' ' || c == '\t'))
			return false;
	}

	char work[136];
	int wn = snprintf(work, sizeof(work), "%s", expr);
	if (wn <= 0 || (size_t)wn >= sizeof(work))
		return false;

	size_t items = 0U, out_len = 0U;
	char *cur = work;
	for (;;) {
		char *comma = strchr(cur, ',');
		if (comma)
			*comma = '\0';
		while (*cur == ' ' || *cur == '\t')
			cur++;
		size_t tl = strlen(cur);
		while (tl > 0U && (cur[tl - 1U] == ' ' || cur[tl - 1U] == '\t'))
			cur[--tl] = '\0';
		if (tl == 0U || items >= 16U)
			return false;

		char *dash = strchr(cur, '-');
		char seg[20];
		int sn;
		if (dash) {
			*dash = '\0';
			if (strchr(dash + 1, '-') != NULL)
				return false;
			uint32_t lo = 0U, hi = 0U;
			if (!zc_parse_u32_strict(cur, 1U, 65535U, &lo) ||
			    !zc_parse_u32_strict(dash + 1, 1U, 65535U, &hi) ||
			    lo > hi)
				return false;
			sn = (lo == hi) ?
			     snprintf(seg, sizeof(seg), "%u", lo) :
			     snprintf(seg, sizeof(seg), "%u-%u", lo, hi);
		} else {
			uint32_t pt = 0U;
			if (!zc_parse_u32_strict(cur, 1U, 65535U, &pt))
				return false;
			sn = snprintf(seg, sizeof(seg), "%u", pt);
		}
		if (sn <= 0 || (size_t)sn >= sizeof(seg))
			return false;
		if (norm_out && norm_sz > 0U) {
			size_t need = (items > 0U ? 2U : 0U) + (size_t)sn;
			if (out_len + need + 1U > norm_sz)
				return false;
			if (items > 0U) {
				norm_out[out_len++] = ',';
				norm_out[out_len++] = ' ';
			}
			memcpy(norm_out + out_len, seg, (size_t)sn);
			out_len += (size_t)sn;
			norm_out[out_len] = '\0';
		}
		items++;
		if (!comma)
			break;
		cur = comma + 1;
	}
	if (neg_out)
		*neg_out = neg;
	if (multi_out)
		*multi_out = (items > 1U);
	return items > 0U;
}

bool zc_valid_port_spec(const char *s)
{
	return zc_format_port_spec(s, NULL, 0U, NULL, NULL);
}

bool zc_format_dscp(const char *s, char *out, size_t out_sz)
{
	static const char * const k_dscp_names[] = {
		"cs0", "cs1", "cs2", "cs3", "cs4", "cs5", "cs6", "cs7",
		"be", "ef", "va", "le", "lephb",
		"af11", "af12", "af13", "af21", "af22", "af23",
		"af31", "af32", "af33", "af41", "af42", "af43"
	};

	if (!s)
		return false;
	while (*s == ' ' || *s == '\t')
		s++;
	if (!*s)
		return false;

	bool neg = false;
	if (strncmp(s, "!=", 2) == 0) {
		neg = true;
		s += 2;
		while (*s == ' ' || *s == '\t')
			s++;
	}
	char tok[16];
	size_t tl = 0U;
	while (s[tl] && s[tl] != ' ' && s[tl] != '\t') {
		if (tl + 1U >= sizeof(tok))
			return false;
		tok[tl] = (char)tolower((unsigned char)s[tl]);
		tl++;
	}
	tok[tl] = '\0';
	const char *rest = s + tl;
	while (*rest == ' ' || *rest == '\t')
		rest++;
	if (tl == 0U || *rest != '\0')
		return false;

	bool ok = false;
	uint32_t dval = 0U;
	if (zc_parse_u32_strict(tok, 0U, 63U, &dval)) {
		ok = true;
	} else if (strncmp(tok, "0x", 2) == 0 && tl >= 3U && tl <= 4U) {
		char *endp = NULL;
		unsigned long hv = strtoul(tok + 2, &endp, 16);
		if (endp && *endp == '\0' && hv <= 63UL) {
			dval = (uint32_t)hv;
			snprintf(tok, sizeof(tok), "0x%02x", dval);
			ok = true;
		}
	} else {
		for (size_t i = 0; i < sizeof(k_dscp_names) / sizeof(k_dscp_names[0]); i++) {
			if (strcmp(tok, k_dscp_names[i]) == 0) {
				/* nftables 1.1.x names RFC 8622 DSCP 0x01 "lephb", not "le". */
				if (strcmp(tok, "le") == 0)
					snprintf(tok, sizeof(tok), "lephb");
				ok = true;
				break;
			}
		}
	}
	if (!ok)
		return false;
	if (out && out_sz > 0U) {
		int n = neg ? snprintf(out, out_sz, "!= %s", tok) :
			      snprintf(out, out_sz, "%s", tok);
		if (n <= 0 || (size_t)n >= out_sz)
			return false;
	}
	return true;
}

bool zc_valid_dscp(const char *s)
{
	return zc_format_dscp(s, NULL, 0U);
}

bool zc_valid_nft_addr_expr(const char *val, bool is_v6)
{
	if (!zc_valid_token_no_ctrl(val, 96U))
		return false;
	if (val[0] == '@') {
		size_t n = strlen(val);
		if (n < 2U || n > 48U)
			return false;
		for (size_t i = 1U; i < n; i++) {
			unsigned char c = (unsigned char)val[i];
			if (!(isalnum(c) || c == '_'))
				return false;
		}
		return true;
	}
	if (is_v6 && strncmp(val, "::", 2) == 0 && strstr(val, "/::") != NULL) {
		const char *sl = strchr(val, '/');
		if (!sl || strchr(sl + 1, '/') != NULL)
			return false;
		char lhs[64];
		size_t ll = (size_t)(sl - val);
		if (ll == 0U || ll >= sizeof(lhs))
			return false;
		memcpy(lhs, val, ll);
		lhs[ll] = '\0';
		unsigned char b1[16], b2[16];
		return inet_pton(AF_INET6, lhs, b1) == 1 &&
		       inet_pton(AF_INET6, sl + 1, b2) == 1;
	}
	int af = 0;
	if (!zc_valid_ip_or_cidr_ex(val, true, false, &af))
		return false;
	return is_v6 ? (af == AF_INET6) : (af == AF_INET);
}




static void utf8_copy_safe(char *dst, size_t dst_sz, const char *src)
{
	if (!dst || dst_sz == 0)
		return;
	if (!src || !*src) {
		dst[0] = '\0';
		return;
	}
	size_t max_len = dst_sz - 1U;
	size_t slen = strlen(src);
	if (slen <= max_len) {
		memcpy(dst, src, slen + 1U);
		return;
	}
	/* Trim back to a valid UTF-8 character boundary so multi-byte CJK names never split. */
	size_t cut = max_len;
	while (cut > 0 && ((unsigned char)src[cut] & 0xc0U) == 0x80U)
		cut--;
	if (cut > 0) {
		unsigned char lead = (unsigned char)src[cut];
		size_t need = 1U;
		if ((lead & 0xe0U) == 0xc0U)
			need = 2U;
		else if ((lead & 0xf0U) == 0xe0U)
			need = 3U;
		else if ((lead & 0xf8U) == 0xf0U)
			need = 4U;
		if (cut + need <= max_len)
			cut += need;
	}
	memcpy(dst, src, cut);
	dst[cut] = '\0';
}

size_t load_dhcp_static_hosts(struct dhcp_static_host *out, size_t cap)
{
	struct zc_uci_doc ddoc;
	size_t n = 0;

	if (!out || cap == 0)
		return 0;
	if (zc_uci_load(DHCP_UCI_PATH, &ddoc) != 0)
		return 0;

	for (const struct zc_uci_sec *s = ddoc.secs; s; s = s->next) {
		if (strcmp(s->type, "host") != 0)
			continue;
		if (strcmp(zc_uci_get(s, "enable", "1"), "0") == 0)
			continue;
		const char *raw_nm = zc_uci_get(s, "name", "");
		if (!raw_nm)
			continue;
		while (*raw_nm && isspace((unsigned char)*raw_nm))
			raw_nm++;
		size_t nlen = strlen(raw_nm);
		while (nlen > 0 && isspace((unsigned char)raw_nm[nlen - 1U]))
			nlen--;
		if (nlen == 0)
			continue;

		char clean_nm[64];
		char tmp_nm[256];
		if (nlen >= sizeof(tmp_nm))
			nlen = sizeof(tmp_nm) - 1U;
		memcpy(tmp_nm, raw_nm, nlen);
		tmp_nm[nlen] = '\0';
		utf8_copy_safe(clean_nm, sizeof(clean_nm), tmp_nm);
		if (!clean_nm[0])
			continue;

		const char *raw_ip = zc_uci_get(s, "ip", "");
		char clean_ip[64] = "";
		struct in_addr v4;
		if (raw_ip && *raw_ip && strcmp(raw_ip, "ignore") != 0 &&
		    inet_pton(AF_INET, raw_ip, &v4) == 1)
			snprintf(clean_ip, sizeof(clean_ip), "%s", raw_ip);

		bool added_any_mac = false;
		for (const struct zc_uci_opt *o = s->opts; o; o = o->next) {
			if (!o->key || strcmp(o->key, "mac") != 0 || !o->val || !*o->val)
				continue;
			char mbuf[256], *msave = NULL;
			snprintf(mbuf, sizeof(mbuf), "%s", o->val);
			for (char *mt = strtok_r(mbuf, " \t,;", &msave);
			     mt; mt = strtok_r(NULL, " \t,;", &msave)) {
				uint8_t mac[6];
				if (strchr(mt, '*') != NULL || !parse_mac_str(mt, mac))
					continue;
				added_any_mac = true;
				size_t existing = n;
				for (size_t k = 0; k < n; k++) {
					if (out[k].has_mac &&
					    memcmp(out[k].mac, mac, 6) == 0) {
						existing = k;
						break;
					}
				}
				if (existing < n) {
					if (strcmp(out[existing].name, clean_nm) != 0)
						out[existing].conflict = true;
					if (!out[existing].ip[0] && clean_ip[0])
						snprintf(out[existing].ip,
							 sizeof(out[existing].ip),
							 "%s", clean_ip);
				} else if (n < cap) {
					memset(&out[n], 0, sizeof(out[n]));
					memcpy(out[n].mac, mac, 6);
					out[n].has_mac = true;
					snprintf(out[n].ip, sizeof(out[n].ip),
						 "%s", clean_ip);
					snprintf(out[n].name, sizeof(out[n].name),
						 "%s", clean_nm);
					n++;
				}
			}
		}

		if (!added_any_mac && clean_ip[0] && n < cap) {
			size_t existing = n;
			for (size_t k = 0; k < n; k++) {
				if (!out[k].has_mac &&
				    strcmp(out[k].ip, clean_ip) == 0) {
					existing = k;
					break;
				}
			}
			if (existing < n) {
				if (strcmp(out[existing].name, clean_nm) != 0)
					out[existing].conflict = true;
			} else {
				memset(&out[n], 0, sizeof(out[n]));
				out[n].has_mac = false;
				snprintf(out[n].ip, sizeof(out[n].ip), "%s", clean_ip);
				snprintf(out[n].name, sizeof(out[n].name), "%s", clean_nm);
				n++;
			}
		}
	}

	zc_uci_free(&ddoc);
	return n;
}

void resolve_client_hostname(const uint8_t mac[6],
				    const char *ip_hint,
				    const struct dhcp_static_host *dhosts,
				    size_t ndhost,
				    const struct lease_entry *leases,
				    size_t nlease,
				    const struct zc_uci_doc *sqm_doc,
				    const char *fallback_host,
				    char *out, size_t out_sz)
{
	if (!out || out_sz == 0)
		return;
	out[0] = '\0';

	/* 1. Highest priority: /etc/config/dhcp static lease remark/name (Issue #12) */
	for (size_t d = 0; d < ndhost; d++) {
		if (dhosts[d].has_mac && !dhosts[d].conflict &&
		    memcmp(dhosts[d].mac, mac, 6) == 0 && dhosts[d].name[0]) {
			utf8_copy_safe(out, out_sz, dhosts[d].name);
			return;
		}
	}
	if (ip_hint && *ip_hint) {
		for (size_t d = 0; d < ndhost; d++) {
			if (!dhosts[d].has_mac && !dhosts[d].conflict &&
			    strcmp(dhosts[d].ip, ip_hint) == 0 && dhosts[d].name[0]) {
				utf8_copy_safe(out, out_sz, dhosts[d].name);
				return;
			}
		}
	}

	/* 2. Active DHCP lease hostname (/tmp/dhcp.leases) */
	for (size_t l = 0; l < nlease; l++) {
		if (memcmp(leases[l].mac, mac, 6) == 0 && leases[l].hostname[0]) {
			utf8_copy_safe(out, out_sz, leases[l].hostname);
			return;
		}
	}

	/* 3. SQM mac_policy custom remark (skip policies with empty name) */
	if (sqm_doc) {
		char mac_s[20];
		format_mac_str(mac, mac_s);
		for (const struct zc_uci_sec *s = sqm_doc->secs; s; s = s->next) {
			if (strcmp(s->type, "mac_policy") != 0)
				continue;
			if (!strcasecmp(zc_uci_get(s, "mac", ""), mac_s)) {
				const char *nm = zc_uci_get(s, "name", "");
				if (nm && *nm) {
					utf8_copy_safe(out, out_sz, nm);
					return;
				}
			}
		}
	}

	/* 4. Historical cached hostname */
	if (fallback_host && *fallback_host)
		utf8_copy_safe(out, out_sz, fallback_host);
}

size_t load_arp_table(struct arp_entry *out, size_t cap)
{
	char rel[384], line[256];
	FILE *fp = fopen(zc_rel_path("/proc/net/arp", rel, sizeof(rel)), "r");
	size_t n = 0;

	if (!fp)
		return 0;
	if (!fgets(line, sizeof(line), fp)) {
		fclose(fp);
		return 0;
	}
	while (fgets(line, sizeof(line), fp) && n < cap) {
		char ip_s[64], hw_s[32], fl_s[32], mac_s[32];
		uint8_t mac[6];

		if (sscanf(line, "%63s %31s %31s %31s",
			   ip_s, hw_s, fl_s, mac_s) != 4)
			continue;
		if (strcmp(fl_s, "0x0") == 0)
			continue;
		if (!parse_mac_str(mac_s, mac))
			continue;
		snprintf(out[n].ip, sizeof(out[n].ip), "%s", ip_s);
		memcpy(out[n].mac, mac, 6);
		n++;
	}
	fclose(fp);
	return n;
}

size_t load_dhcp_leases(struct lease_entry *out, size_t cap)
{
	char rel[384], line[320];
	FILE *fp = fopen(zc_rel_path(DHCP_LEASES_PATH, rel, sizeof(rel)), "r");
	size_t n = 0;

	if (!fp)
		return 0;
	while (fgets(line, sizeof(line), fp) && n < cap) {
		unsigned long long exp_ts = 0;
		char mac_s[32], ip_s[64], host_s[64];
		uint8_t mac[6];

		if (sscanf(line, "%llu %31s %63s %63s",
			   &exp_ts, mac_s, ip_s, host_s) != 4)
			continue;
		if (!parse_mac_str(mac_s, mac))
			continue;
		memcpy(out[n].mac, mac, 6);
		snprintf(out[n].ip, sizeof(out[n].ip), "%s", ip_s);
		if (strcmp(host_s, "*") == 0)
			out[n].hostname[0] = '\0';
		else
			snprintf(out[n].hostname, sizeof(out[n].hostname), "%s", host_s);
		n++;
	}
	fclose(fp);
	return n;
}

static size_t parse_ipv6_neigh_text(const char *text, struct arp_entry *out, size_t cap)
{
	size_t n = 0;

	if (!text || !*text || !out || cap == 0)
		return 0;

	char *dup = strdup(text);
	if (!dup)
		return 0;

	char *save_ln = NULL;
	for (char *ln = strtok_r(dup, "\r\n", &save_ln);
	     ln && n < cap;
	     ln = strtok_r(NULL, "\r\n", &save_ln)) {
		char *save_tok = NULL;
		char *ip_s = strtok_r(ln, " \t", &save_tok);
		if (!ip_s || !strchr(ip_s, ':'))
			continue;
		if (strncasecmp(ip_s, "fe80:", 5) == 0 ||
		    strncasecmp(ip_s, "ff", 2) == 0)
			continue;
		struct in6_addr a6;
		if (inet_pton(AF_INET6, ip_s, &a6) != 1)
			continue;

		char *mac_s = NULL;
		char *last_tok = NULL;
		for (char *tok = strtok_r(NULL, " \t", &save_tok);
		     tok;
		     tok = strtok_r(NULL, " \t", &save_tok)) {
			if (strcmp(tok, "lladdr") == 0) {
				mac_s = strtok_r(NULL, " \t", &save_tok);
				last_tok = mac_s;
			} else {
				last_tok = tok;
			}
		}
		if (!mac_s)
			continue;
		if (last_tok &&
		    (strcasecmp(last_tok, "FAILED") == 0 ||
		     strcasecmp(last_tok, "INCOMPLETE") == 0))
			continue;

		uint8_t mac[6];
		if (!parse_mac_str(mac_s, mac))
			continue;
		snprintf(out[n].ip, sizeof(out[n].ip), "%s", ip_s);
		memcpy(out[n].mac, mac, 6);
		n++;
	}

	free(dup);
	return n;
}

size_t load_ipv6_neigh(struct arp_entry *out, size_t cap)
{
	if (zc_root_prefix()[0]) {
		char rel[384];
		FILE *fp = fopen(zc_rel_path("/tmp/sqm-npu-neigh6.txt", rel, sizeof(rel)), "r");
		if (!fp)
			return 0;
		struct zc_buf tb;
		zc_buf_init(&tb, 1024);
		char buf[1024];
		size_t nr;
		while ((nr = fread(buf, 1, sizeof(buf), fp)) > 0)
			zc_buf_putn(&tb, buf, nr);
		fclose(fp);
		size_t n = parse_ipv6_neigh_text(tb.data, out, cap);
		zc_buf_free(&tb);
		return n;
	}

	const char *ip_bin = NULL;
	if (access("/sbin/ip", X_OK) == 0)
		ip_bin = "/sbin/ip";
	else if (access("/usr/sbin/ip", X_OK) == 0)
		ip_bin = "/usr/sbin/ip";
	else
		return 0;

	char *argv[] = { (char *)ip_bin, "-6", "neigh", "show", NULL };
	struct zc_buf nb;
	zc_buf_init(&nb, 2048);
	size_t n = 0;
	if (zc_exec_capture(argv, &nb) == 0 && nb.data)
		n = parse_ipv6_neigh_text(nb.data, out, cap);
	zc_buf_free(&nb);
	return n;
}

double parse_finite_double(const char *s, double fallback, bool non_neg)
{
	char *end = NULL;
	double v;

	if (!s || !*s)
		return fallback;
	v = strtod(s, &end);
	if (end == s || !isfinite(v))
		return fallback;
	if (non_neg && v < 0.0)
		return 0.0;
	return v;
}

bool resolve_mac_or_ip(const char *arg, uint8_t mac_out[6],
			      char ip_out[64])
{
	struct arp_entry arps[256];
	size_t narp;

	ip_out[0] = '\0';
	if (!arg || !*arg)
		return false;

	if (parse_mac_str(arg, mac_out)) {
		narp = load_arp_table(arps, 256);
		for (size_t i = 0; i < narp; i++) {
			if (memcmp(arps[i].mac, mac_out, 6) == 0) {
				snprintf(ip_out, 64, "%s", arps[i].ip);
				break;
			}
		}
		if (!ip_out[0]) {
			size_t n6 = load_ipv6_neigh(arps, 256);
			for (size_t i = 0; i < n6; i++) {
				if (memcmp(arps[i].mac, mac_out, 6) == 0) {
					snprintf(ip_out, 64, "%s", arps[i].ip);
					break;
				}
			}
		}
		return true;
	}

	if (strchr(arg, ':') != NULL) {
		struct in6_addr target6, cur6;
		char canon[64];

		if (inet_pton(AF_INET6, arg, &target6) != 1)
			return false;
		if (!inet_ntop(AF_INET6, &target6, canon, sizeof(canon)))
			snprintf(canon, sizeof(canon), "%s", arg);

		size_t n6 = load_ipv6_neigh(arps, 256);
		for (size_t i = 0; i < n6; i++) {
			if (inet_pton(AF_INET6, arps[i].ip, &cur6) == 1 &&
			    memcmp(&cur6, &target6, sizeof(target6)) == 0) {
				memcpy(mac_out, arps[i].mac, 6);
				snprintf(ip_out, 64, "%s", canon);
				return true;
			}
		}

		struct zc_uci_doc doc6;
		if (zc_uci_load(SQM_UCI_PATH, &doc6) == 0) {
			for (const struct zc_uci_sec *s = doc6.secs; s; s = s->next) {
				if (strcmp(s->type, "host_limit") != 0)
					continue;
				const char *sip = zc_uci_get(s, "ip", "");
				const char *smac = zc_uci_get(s, "mac", "");
				if (sip[0] && inet_pton(AF_INET6, sip, &cur6) == 1 &&
				    memcmp(&cur6, &target6, sizeof(target6)) == 0 &&
				    parse_mac_str(smac, mac_out)) {
					snprintf(ip_out, 64, "%s", canon);
					zc_uci_free(&doc6);
					return true;
				}
			}
			zc_uci_free(&doc6);
		}
		return false;
	}

	narp = load_arp_table(arps, 256);
	for (size_t i = 0; i < narp; i++) {
		if (strcmp(arps[i].ip, arg) == 0) {
			memcpy(mac_out, arps[i].mac, 6);
			snprintf(ip_out, 64, "%s", arg);
			return true;
		}
	}

	struct lease_entry leases[256];
	size_t nlease = load_dhcp_leases(leases, 256);
	for (size_t i = 0; i < nlease; i++) {
		if (strcmp(leases[i].ip, arg) == 0) {
			memcpy(mac_out, leases[i].mac, 6);
			snprintf(ip_out, 64, "%s", arg);
			return true;
		}
	}

	struct zc_uci_doc doc;
	if (zc_uci_load(SQM_UCI_PATH, &doc) == 0) {
		for (const struct zc_uci_sec *s = doc.secs; s; s = s->next) {
			if (strcmp(s->type, "host_limit") != 0)
				continue;
			const char *sip = zc_uci_get(s, "ip", "");
			const char *smac = zc_uci_get(s, "mac", "");
			if (strcmp(sip, arg) == 0 && parse_mac_str(smac, mac_out)) {
				snprintf(ip_out, 64, "%s", arg);
				zc_uci_free(&doc);
				return true;
			}
		}
		zc_uci_free(&doc);
	}
	return false;
}

bool parse_weights_str(const char *s, uint32_t weights[8])
{
	char buf[256], *save = NULL;
	int idx = 0;

	if (!s || !*s) {
		memcpy(weights, g_default_weights, sizeof(g_default_weights));
		return true;
	}
	snprintf(buf, sizeof(buf), "%s", s);
	for (char *tok = strtok_r(buf, " ,\t", &save); tok && idx < 8;
	     tok = strtok_r(NULL, " ,\t", &save)) {
		unsigned long v = strtoul(tok, NULL, 10);
		if (v < 1UL || v > 262143UL) {
			memcpy(weights, g_default_weights, sizeof(g_default_weights));
			return false;
		}
		weights[idx++] = (uint32_t)v;
	}
	if (idx != 8) {
		memcpy(weights, g_default_weights, sizeof(g_default_weights));
		return false;
	}
	return true;
}

uint32_t count_custom_oaf_lines(const char *path)
{
	char rel[384], line[1024];
	FILE *fp = fopen(zc_rel_path(path, rel, sizeof(rel)), "r");
	uint32_t cnt = 0;

	if (!fp)
		return 0;
	while (fgets(line, sizeof(line), fp)) {
		char *p = line;
		while (*p && isspace((unsigned char)*p))
			p++;
		if (*p && *p != '#')
			cnt++;
	}
	fclose(fp);
	return cnt;
}



static void parse_pol_u16_tokens(const char *raw, uint16_t *cat_mask_io,
				 uint16_t *apps_io, size_t *napp_io, bool is_cat)
{
	if (!raw || !*raw)
		return;
	const char *p = raw;
	while (*p) {
		while (*p && (isspace((unsigned char)*p) || *p == ',' || *p == ';'))
			p++;
		if (!*p)
			break;
		char *end = NULL;
		unsigned long v = strtoul(p, &end, 0);
		if (end == p) {
			while (*p && !isspace((unsigned char)*p) && *p != ',' && *p != ';')
				p++;
			continue;
		}
		if (is_cat) {
			if (v >= 1UL && v <= 12UL && cat_mask_io)
				*cat_mask_io |= (uint16_t)(1U << v);
		} else if (v >= 1UL && v <= 65535UL && apps_io && napp_io &&
			   *napp_io < ZTE_NPU_SQM_RULE_APPS_MAX) {
			bool dup = false;
			for (size_t k = 0; k < *napp_io; k++) {
				if (apps_io[k] == (uint16_t)v) {
					dup = true;
					break;
				}
			}
			if (!dup)
				apps_io[(*napp_io)++] = (uint16_t)v;
		}
		p = end;
	}
}

size_t collect_uci_mac_policies(const struct zc_uci_doc *doc,
				       int cur_wday, int cur_min,
				       struct parsed_mac_pol *out, size_t cap)
{
	size_t n = 0;

	if (!doc || !out)
		return 0;
	for (const struct zc_uci_sec *s = doc->secs; s && n < cap; s = s->next) {
		if (strcmp(s->type, "mac_policy") != 0)
			continue;
		if (!zc_uci_get_bool(s, "enabled", true))
			continue;

		uint8_t mac[6];
		if (!parse_mac_str(zc_uci_get(s, "mac", ""), mac))
			continue;

		const char *mode_s = zc_uci_get(s, "mode", "block");
		uint8_t act = 0, tq = 1U;
		if (!strcasecmp(mode_s, "block") || !strcasecmp(mode_s, "drop")) {
			act = 1U;
		} else if (!strcasecmp(mode_s, "low") || !strcasecmp(mode_s, "throttle")) {
			act = 2U;
		} else if (!strcasecmp(mode_s, "vip") || !strcasecmp(mode_s, "priority")) {
			act = 3U;
			tq = (uint8_t)(zc_uci_get_u32(s, "target_queue", 1U) & 7U);
		} else if (!strcasecmp(mode_s, "queue")) {
			act = 4U;
			tq = (uint8_t)(zc_uci_get_u32(s, "target_queue", 1U) & 7U);
		} else if ((mode_s[0] == 'q' || mode_s[0] == 'Q') &&
			   mode_s[1] >= '0' && mode_s[1] <= '7' && mode_s[2] == '\0') {
			act = 4U;
			tq = (uint8_t)(mode_s[1] - '0');
		}
		if (act == 0U)
			continue;

		uint16_t st_m = 0, en_m = 1440U;
		if (!parse_hhmm_minutes(zc_uci_get(s, "start_time", "00:00"), &st_m, 0U) ||
		    !parse_hhmm_minutes(zc_uci_get(s, "end_time", "24:00"), &en_m, 1440U))
			continue;

		uint8_t dmask = parse_weekdays_mask(zc_uci_get(s, "weekdays", "all"));
		uint32_t up_k = zc_uci_get_u32(s, "up_kbps", (act == 2U) ? 256U : 0U);
		uint32_t dn_k = zc_uci_get_u32(s, "down_kbps", (act == 2U) ? 512U : 0U);
		if (act == 2U) {
			if (up_k < 64U)
				up_k = 64U;
			if (dn_k < 64U)
				dn_k = 64U;
		} else {
			up_k = 0U;
			dn_k = 0U;
		}

		uint16_t cat_mask = 0U;
		uint16_t app_ids[ZTE_NPU_SQM_RULE_APPS_MAX] = { 0 };
		size_t napp = 0U;
		uint32_t cm_raw = zc_uci_get_u32(s, "cat_mask", 0U);
		if (cm_raw > 0U)
			cat_mask |= (uint16_t)(cm_raw & 0x1ffeU);
		for (const struct zc_uci_opt *o = s->opts; o; o = o->next) {
			if (!o->val || !*o->val)
				continue;
			if (!strcmp(o->key, "cats") || !strcmp(o->key, "cat_ids"))
				parse_pol_u16_tokens(o->val, &cat_mask, NULL, NULL, true);
			else if (!strcmp(o->key, "apps") || !strcmp(o->key, "app_ids"))
				parse_pol_u16_tokens(o->val, NULL, app_ids, &napp, false);
		}

		uint32_t q_min = zc_uci_get_u32(s, "quota_min", 0U);
		uint32_t q_mb = zc_uci_get_u32(s, "quota_mb", 0U);
		bool quic_fb = zc_uci_get_bool(s, "quic_fallback",
					       (cat_mask != 0U || napp > 0U));
		bool guard_doh = zc_uci_get_bool(s, "block_doh", false);

		struct parsed_mac_pol *mp = &out[n++];
		memset(mp, 0, sizeof(*mp));
		memcpy(mp->mac, mac, 6);
		mp->action = act;
		mp->days_mask = dmask;
		mp->target_q = tq & 7U;
		mp->flags = (quic_fb ? 0x08U : 0U) | (guard_doh ? 0x10U : 0U);
		mp->start_min = st_m;
		mp->end_min = en_m;
		mp->cat_mask = cat_mask;
		memcpy(mp->app_ids, app_ids, sizeof(mp->app_ids));
		mp->quota_min = q_min;
		mp->quota_mb = q_mb;
		mp->up_kbps = up_k;
		mp->down_kbps = dn_k;
		mp->has_l7_or_quota = (cat_mask != 0U || napp > 0U ||
				       q_min > 0U || q_mb > 0U);
		mp->active_now = time_window_is_active(dmask, st_m, en_m,
						       cur_wday, cur_min);
		if (s->name)
			snprintf(mp->sec_id, sizeof(mp->sec_id), "%s", s->name);
		snprintf(mp->name, sizeof(mp->name), "%s",
			 zc_uci_get(s, "name", ""));
	}
	return n;
}

static size_t collect_uci_app_limits(const struct zc_uci_doc *doc,
				     struct parsed_app_limit *out, size_t cap)
{
	size_t n = 0;

	if (!doc || !out)
		return 0;
	for (const struct zc_uci_sec *s = doc->secs; s && n < cap; s = s->next) {
		if (strcmp(s->type, "app_limit") != 0)
			continue;
		if (!zc_uci_get_bool(s, "enabled", true))
			continue;
		uint32_t aid = zc_uci_get_u32(s, "app_id", 0U);
		uint32_t cid = zc_uci_get_u32(s, "cat_id", 0U);
		uint32_t up_k = zc_uci_get_u32(s, "up_kbps", 0U);
		uint32_t dn_k = zc_uci_get_u32(s, "down_kbps", 0U);
		if ((aid == 0U && (cid == 0U || cid > 12U)) ||
		    aid > 65535U || (up_k == 0U && dn_k == 0U))
			continue;
		uint8_t mac[6] = { 0 };
		bool has_mac = false;
		const char *ms = zc_uci_get(s, "mac", "");
		if (ms && *ms && strcasecmp(ms, "any") != 0 && strcmp(ms, "*") != 0) {
			if (!parse_mac_str(ms, mac))
				continue;
			has_mac = true;
		}
		struct parsed_app_limit *al = &out[n++];
		memset(al, 0, sizeof(*al));
		if (s->name)
			snprintf(al->sec_id, sizeof(al->sec_id), "%s", s->name);
		snprintf(al->name, sizeof(al->name), "%s", zc_uci_get(s, "name", ""));
		al->has_mac = has_mac;
		if (has_mac)
			memcpy(al->mac, mac, 6);
		al->app_id = (uint16_t)aid;
		al->cat_id = (uint8_t)(cid <= 12U ? cid : 0U);
		al->up_kbps = up_k;
		al->down_kbps = dn_k;
	}
	return n;
}

void emit_kernel_mac_policy_line(struct zc_buf *kcmd,
					const struct parsed_mac_pol *mp)
{
	char ms[20], act_buf[16], apps_buf[64];
	size_t off = 0;

	format_mac_str(mp->mac, ms);
	if (mp->action == 1U)
		snprintf(act_buf, sizeof(act_buf), "block");
	else if (mp->action == 2U)
		snprintf(act_buf, sizeof(act_buf), "low");
	else if (mp->action == 4U)
		snprintf(act_buf, sizeof(act_buf), "q%u", (unsigned int)(mp->target_q & 7U));
	else if ((mp->target_q & 7U) != 1U)
		snprintf(act_buf, sizeof(act_buf), "q%u", (unsigned int)(mp->target_q & 7U));
	else
		snprintf(act_buf, sizeof(act_buf), "vip");

	apps_buf[0] = '\0';
	for (size_t a = 0; a < ZTE_NPU_SQM_RULE_APPS_MAX && mp->app_ids[a] != 0U; a++) {
		int w = snprintf(apps_buf + off, sizeof(apps_buf) - off,
				 "%s%u", a ? "," : "", (unsigned int)mp->app_ids[a]);
		if (w > 0 && off + (size_t)w < sizeof(apps_buf))
			off += (size_t)w;
	}
	if (!apps_buf[0])
		snprintf(apps_buf, sizeof(apps_buf), "-");

	zc_buf_printf(kcmd,
		      "mac-policy add %s %s 0x%02x %u %u %u %u 0x%x %s %u %u 0x%02x\n",
		      ms, act_buf,
		      (unsigned int)mp->days_mask,
		      (unsigned int)mp->start_min,
		      (unsigned int)mp->end_min,
		      mp->up_kbps, mp->down_kbps,
		      (unsigned int)mp->cat_mask,
		      apps_buf,
		      mp->quota_min, mp->quota_mb,
		      (unsigned int)mp->flags);
}

void emit_kernel_app_limits(const struct zc_uci_doc *doc, struct zc_buf *kcmd)
{
	struct parsed_app_limit alims[128];
	size_t n = collect_uci_app_limits(doc, alims, 128);

	zc_buf_puts(kcmd, "flow-cap clear-l7\n");
	for (size_t i = 0; i < n; i++) {
		char lip[28], tag[24];
		if (alims[i].has_mac) {
			char ms[20];
			format_mac_str(alims[i].mac, ms);
			snprintf(lip, sizeof(lip), "mac:%s", ms);
		} else {
			snprintf(lip, sizeof(lip), "any");
		}
		if (alims[i].app_id > 0U)
			snprintf(tag, sizeof(tag), "app:%u", (unsigned int)alims[i].app_id);
		else
			snprintf(tag, sizeof(tag), "cat:%u", (unsigned int)alims[i].cat_id);
		zc_buf_printf(kcmd,
			      "flow-cap set group any %s any any any %u %u 0 %s\n",
			      lip, alims[i].up_kbps, alims[i].down_kbps, tag);
	}
}

static void find_static_host_limit(const struct zc_uci_doc *doc,
				   const uint8_t mac[6],
				   uint32_t *up_out, uint32_t *dn_out)
{
	*up_out = 0U;
	*dn_out = 0U;
	if (!doc)
		return;
	for (const struct zc_uci_sec *s = doc->secs; s; s = s->next) {
		if (strcmp(s->type, "host_limit") != 0)
			continue;
		uint8_t m[6];
		if (!parse_mac_str(zc_uci_get(s, "mac", ""), m))
			continue;
		if (memcmp(m, mac, 6) == 0) {
			*up_out = zc_uci_get_u32(s, "up_kbps", 0U);
			*dn_out = zc_uci_get_u32(s, "down_kbps", 0U);
			return;
		}
	}
}

void find_client_limit_entry(const struct zc_uci_doc *cl_doc,
				    const uint8_t mac[6],
				    uint64_t *up_bps_out, uint64_t *dn_bps_out,
				    uint32_t *burst_out)
{
	*up_bps_out = 0ULL;
	*dn_bps_out = 0ULL;
	if (burst_out)
		*burst_out = 0U;
	if (!cl_doc)
		return;
	for (const struct zc_uci_sec *s = cl_doc->secs; s; s = s->next) {
		if (strcmp(s->type, "client") != 0)
			continue;
		if (!zc_uci_get_bool(s, "enabled", true))
			continue;
		uint8_t m[6];
		if (!parse_mac_str(zc_uci_get(s, "mac", ""), m))
			continue;
		if (memcmp(m, mac, 6) == 0) {
			const char *u = zc_uci_get(s, "upload", "0");
			const char *d = zc_uci_get(s, "download", "0");
			char *eu = NULL, *ed = NULL;
			if (u[0] >= '0' && u[0] <= '9') {
				errno = 0;
				unsigned long long uv = strtoull(u, &eu, 10);
				if (errno == 0 && eu && eu != u && *eu == '\0' &&
				    uv <= 1048576000ULL)
					*up_bps_out = (uint64_t)uv;
			}
			if (d[0] >= '0' && d[0] <= '9') {
				errno = 0;
				unsigned long long dv = strtoull(d, &ed, 10);
				if (errno == 0 && ed && ed != d && *ed == '\0' &&
				    dv <= 1048576000ULL)
					*dn_bps_out = (uint64_t)dv;
			}
			if (burst_out) {
				uint32_t b = zc_uci_get_u32(s, "burst_bytes", 0U);
				if (b == 0U)
					b = zc_uci_get_u32(s, "burst", 0U);
				*burst_out = b;
			}
			return;
		}
	}
}

int reconcile_orphan_mac_policers(const struct zc_uci_doc *doc,
					 const uint8_t (*skip_macs)[6],
					 size_t nskip)
{
	struct zte_npu_clients_resp *resp = calloc(1, sizeof(*resp));
	struct zc_uci_doc cl_doc;
	bool has_cl;
	int err = 0;

	if (!resp)
		return -ENOMEM;
	has_cl = (zc_uci_load("/etc/config/client_limits", &cl_doc) == 0);
	resp->version = ZTE_NPU_CTL_VERSION;
	int grc = zc_npu_ctl_call(ZTE_NPU_CTL_IOC_GET_CLIENTS, resp, false);
	if (grc < 0) {
		err = grc;
	} else {
		for (uint32_t i = 0;
		     i < resp->count && i < ZTE_NPU_CTL_MAX_CLIENTS; i++) {
			const struct zte_npu_client_entry *ce = &resp->entries[i];
			bool in_skip = false;

			for (size_t j = 0; j < nskip; j++) {
				if (memcmp(ce->mac, skip_macs[j], 6) == 0) {
					in_skip = true;
					break;
				}
			}
			if (in_skip)
				continue;

			uint32_t sup_k = 0U, sdn_k = 0U;
			find_static_host_limit(doc, ce->mac, &sup_k, &sdn_k);
			uint64_t want_up = (uint64_t)sup_k * 125ULL;
			uint64_t want_dn = (uint64_t)sdn_k * 125ULL;
			uint32_t want_burst = 0U;
			if (want_up == 0ULL && want_dn == 0ULL && has_cl)
				find_client_limit_entry(&cl_doc, ce->mac,
							&want_up, &want_dn,
							&want_burst);
			if (want_burst == 0U && (want_up > 0ULL || want_dn > 0ULL))
				want_burst = ce->burst_bytes;
			if (ce->upload_bps != want_up ||
			    ce->download_bps != want_dn ||
			    ((want_up > 0ULL || want_dn > 0ULL) &&
			     ce->burst_bytes != want_burst)) {
				struct zte_npu_client_req creq;
				memset(&creq, 0, sizeof(creq));
				memcpy(creq.mac, ce->mac, 6);
				creq.upload_bps = want_up;
				creq.download_bps = want_dn;
				creq.burst_bytes = (want_up > 0ULL || want_dn > 0ULL) ?
						   want_burst : 0U;
				int src = zc_npu_ctl_call(ZTE_NPU_CTL_IOC_SET_CLIENT,
							  &creq, true);
				if (src < 0 && src != -ENOENT)
					err = src;
			}
		}
	}
	if (has_cl)
		zc_uci_free(&cl_doc);
	free(resp);
	return err;
}

/*
 * Synchronize active time-scheduled MAC policies to:
 *   1. Kernel timezone offset (`config tz_offset_min=...`)
 *   2. fw4 / nftables `inet zte_sqm` `@zte_mac_block`, `@zte_block_ip4`, `@zte_block_ip6`, `@zte_mac_vip`, `@zte_mac_q0..q7`
 *   3. ZX279133 NPU hardware MAC policer (`ZTE_NPU_CTL_IOC_SET_CLIENT`) for `low` mode
 * Zero NAND writes: state cache lives exclusively in `/var/run/sqm-npu-mac-pol.state`.
 */

size_t dedup_effective_mac_policies(const struct parsed_mac_pol *pols,
					   size_t npol,
					   struct eff_mac_pol *eff,
					   bool *has_block_out)
{
	size_t neff = 0;
	bool has_block = false;

	for (size_t i = 0; i < npol; i++) {
		size_t idx = neff;
		for (size_t j = 0; j < neff; j++) {
			if (memcmp(eff[j].mac, pols[i].mac, 6) == 0) {
				idx = j;
				break;
			}
		}
		if (idx == neff) {
			memset(&eff[neff], 0, sizeof(eff[neff]));
			memcpy(eff[neff].mac, pols[i].mac, 6);
			eff[neff].target_q = 1U;
			neff++;
		}
		if (!pols[i].active_now)
			continue;
		if (pols[i].flags & 0x08U)
			eff[idx].no_quic = true;
		if (pols[i].flags & 0x10U)
			eff[idx].no_doh = true;
		/* L7-scoped or quota rules are enforced per-flow in nf_flow_table_sqm */
		if (pols[i].has_l7_or_quota)
			continue;
		/* Whole-MAC priority: 1(block) > 2(low) > 3/4(vip/queue); within 3/4 prefer lower queue */
		uint8_t cur_a = eff[idx].act;
		uint8_t new_a = pols[i].action;
		uint8_t new_q = (new_a == 4U) ? (pols[i].target_q & 7U) :
				((new_a == 3U) ? (pols[i].target_q & 7U) : 1U);
		bool take = (cur_a == 0U) ||
			    (new_a == 1U) ||
			    (new_a == 2U && cur_a != 1U) ||
			    ((new_a == 3U || new_a == 4U) &&
			     (cur_a == 3U || cur_a == 4U) &&
			     new_q < eff[idx].target_q);
		if (take) {
			eff[idx].act = new_a;
			eff[idx].target_q = new_q;
			eff[idx].up_k = pols[i].up_kbps;
			eff[idx].dn_k = pols[i].down_kbps;
		}
	}
	for (size_t i = 0; i < neff; i++) {
		if (eff[i].act == 1U || eff[i].no_quic || eff[i].no_doh)
			has_block = true;
	}
	if (has_block_out)
		*has_block_out = has_block;
	return neff;
}

static void mix_neigh_sig_item(uint64_t *sum_h, uint64_t *xor_h,
			       const uint8_t mac[6], uint8_t tag,
			       const void *addr_bin, size_t addr_len)
{
	uint8_t buf[24];
	size_t n = 0;

	memcpy(buf, mac, 6);
	buf[6] = tag;
	n = 7U;
	if (addr_bin && addr_len > 0U && n + addr_len <= sizeof(buf)) {
		memcpy(buf + n, addr_bin, addr_len);
		n += addr_len;
	}
	uint64_t mix = 0xcbf29ce484222325ULL;
	for (size_t i = 0; i < n; i++) {
		mix ^= (uint64_t)buf[i];
		mix *= 0x100000001b3ULL;
	}
	mix ^= (mix >> 32) ^ ((uint64_t)zc_crc32_ieee(buf, n) << 17);
	*sum_h += mix;
	*xor_h ^= mix;
}

void compute_blocked_neigh_sig(const struct eff_mac_pol *eff, size_t neff,
				      const struct arp_entry *arps, size_t narp,
				      const struct lease_entry *leases, size_t nlease,
				      const struct arp_entry *neigh6, size_t nneigh6,
				      uint64_t *sum_out, uint64_t *xor_out)
{
	uint64_t sum_h = 0ULL, xor_h = 0ULL;

	for (size_t i = 0; i < neff; i++) {
		if (eff[i].act != 1U)
			continue;
		for (size_t a = 0; a < narp; a++) {
			struct in_addr v4;
			if (memcmp(arps[a].mac, eff[i].mac, 6) == 0 &&
			    inet_pton(AF_INET, arps[a].ip, &v4) == 1)
				mix_neigh_sig_item(&sum_h, &xor_h, eff[i].mac, 4U, &v4, sizeof(v4));
		}
		for (size_t l = 0; l < nlease; l++) {
			struct in_addr v4;
			if (memcmp(leases[l].mac, eff[i].mac, 6) == 0 &&
			    inet_pton(AF_INET, leases[l].ip, &v4) == 1)
				mix_neigh_sig_item(&sum_h, &xor_h, eff[i].mac, 4U, &v4, sizeof(v4));
		}
		for (size_t v = 0; v < nneigh6; v++) {
			struct in6_addr v6;
			if (memcmp(neigh6[v].mac, eff[i].mac, 6) == 0 &&
			    inet_pton(AF_INET6, neigh6[v].ip, &v6) == 1)
				mix_neigh_sig_item(&sum_h, &xor_h, eff[i].mac, 6U, &v6, sizeof(v6));
		}
	}
	*sum_out = sum_h;
	*xor_out = xor_h;
}

void append_mac_nft_set_elements(struct zc_buf *nb,
					const struct eff_mac_pol *eff, size_t neff,
					const struct arp_entry *arps, size_t narp,
					const struct lease_entry *leases, size_t nlease,
					const struct arp_entry *neigh6, size_t nneigh6,
					bool include_vip)
{
	for (size_t i = 0; i < neff; i++) {
		char ms[20];
		format_mac_str(eff[i].mac, ms);
		if (eff[i].act == 1U) {
			zc_buf_printf(nb,
				      "add element inet zte_sqm zte_mac_block { %s }\n",
				      ms);
			for (size_t a = 0; a < narp; a++) {
				int af = 0;
				if (memcmp(arps[a].mac, eff[i].mac, 6) == 0 &&
				    zc_valid_ip_or_cidr_ex(arps[a].ip, false, false, &af) &&
				    af == AF_INET) {
					zc_buf_printf(nb,
						      "add element inet zte_sqm zte_block_ip4 { %s }\n",
						      arps[a].ip);
				}
			}
			for (size_t l = 0; l < nlease; l++) {
				int af = 0;
				if (memcmp(leases[l].mac, eff[i].mac, 6) == 0 &&
				    zc_valid_ip_or_cidr_ex(leases[l].ip, false, false, &af) &&
				    af == AF_INET) {
					zc_buf_printf(nb,
						      "add element inet zte_sqm zte_block_ip4 { %s }\n",
						      leases[l].ip);
				}
			}
			for (size_t v = 0; v < nneigh6; v++) {
				int af = 0;
				if (memcmp(neigh6[v].mac, eff[i].mac, 6) == 0 &&
				    zc_valid_ip_or_cidr_ex(neigh6[v].ip, false, false, &af) &&
				    af == AF_INET6) {
					zc_buf_printf(nb,
						      "add element inet zte_sqm zte_block_ip6 { %s }\n",
						      neigh6[v].ip);
				}
			}
		} else if (include_vip && (eff[i].act == 3U || eff[i].act == 4U)) {
			uint8_t q = eff[i].target_q & 7U;
			if (eff[i].act == 3U && q == 1U) {
				zc_buf_printf(nb,
					      "add element inet zte_sqm zte_mac_vip { %s }\n",
					      ms);
			} else {
				zc_buf_printf(nb,
					      "add element inet zte_sqm zte_mac_q%u { %s }\n",
					      (unsigned int)q, ms);
			}
		}
		if (eff[i].no_quic && eff[i].act != 1U) {
			zc_buf_printf(nb,
				      "add element inet zte_sqm zte_mac_noquic { %s }\n",
				      ms);
		}
		if (eff[i].no_doh && eff[i].act != 1U) {
			zc_buf_printf(nb,
				      "add element inet zte_sqm zte_mac_nodoh { %s }\n",
				      ms);
		}
	}
}

void save_mac_guard_sig_file(const struct zc_buf *sig_buf)
{
	char st_rel[384], dir_rel[384], tmp_s[432];
	const char *st_path = zc_rel_path(MAC_GUARD_STATE_PATH, st_rel, sizeof(st_rel));

	if (!sig_buf || sig_buf->oom || !sig_buf->data)
		return;
	(void)mkdir(zc_rel_path("/var/run", dir_rel, sizeof(dir_rel)), 0755);
	int tn = snprintf(tmp_s, sizeof(tmp_s), "%s.tmp.%d", st_path, (int)getpid());
	if (tn <= 0 || (size_t)tn >= sizeof(tmp_s))
		return;
	FILE *wf = fopen(tmp_s, "wb");
	if (!wf)
		return;
	size_t nw = sig_buf->len ? fwrite(sig_buf->data, 1, sig_buf->len, wf) : 0U;
	if (fclose(wf) == 0 && nw == sig_buf->len)
		(void)rename(tmp_s, st_path);
	else
		(void)unlink(tmp_s);
}

void build_mac_guard_sig(struct zc_buf *sig_buf,
				bool wan_en, bool is_smart, int tz_min,
				uint64_t nh_sum, uint64_t nh_xor,
				const struct eff_mac_pol *eff, size_t neff,
				const struct parsed_mac_pol *pols, size_t npol)
{
	zc_buf_printf(sig_buf, "en=%u;smart=%u;tz=%d;nh=%016llx_%016llx;",
		      wan_en ? 1U : 0U, is_smart ? 1U : 0U, tz_min,
		      (unsigned long long)nh_sum,
		      (unsigned long long)nh_xor);
	for (size_t i = 0; i < neff; i++) {
		char ms[20];
		format_mac_str(eff[i].mac, ms);
		zc_buf_printf(sig_buf, "%s:%u:%u:%u:%u:%u:%u;",
			      ms, (unsigned int)eff[i].act,
			      (unsigned int)eff[i].target_q,
			      eff[i].up_k, eff[i].dn_k,
			      eff[i].no_quic ? 1U : 0U,
			      eff[i].no_doh ? 1U : 0U);
	}
	for (size_t i = 0; i < npol; i++) {
		char ms[20];
		format_mac_str(pols[i].mac, ms);
		zc_buf_printf(sig_buf,
			      "r%zu=%s:%u:%x:%u:%u:%x:%u:%u:%u:%u:%u:%u:%u:%u:%u:%u:%u:%u:%u:%x;",
			      i, ms, (unsigned int)pols[i].action,
			      (unsigned int)pols[i].days_mask,
			      (unsigned int)pols[i].start_min,
			      (unsigned int)pols[i].end_min,
			      (unsigned int)pols[i].cat_mask,
			      (unsigned int)pols[i].app_ids[0],
			      (unsigned int)pols[i].app_ids[1],
			      (unsigned int)pols[i].app_ids[2],
			      (unsigned int)pols[i].app_ids[3],
			      (unsigned int)pols[i].app_ids[4],
			      (unsigned int)pols[i].app_ids[5],
			      (unsigned int)pols[i].app_ids[6],
			      (unsigned int)pols[i].app_ids[7],
			      pols[i].up_kbps, pols[i].down_kbps,
			      pols[i].quota_min, pols[i].quota_mb,
			      (unsigned int)pols[i].target_q,
			      (unsigned int)pols[i].flags);
	}
}

int sync_mac_policy_collect_and_apply_policers(const struct zc_uci_doc *doc,
						      const struct eff_mac_pol *eff,
						      size_t neff)
{
	uint64_t eff_up_bps[ZTE_NPU_SQM_MAX_MPOL_BATCH];
	uint64_t eff_dn_bps[ZTE_NPU_SQM_MAX_MPOL_BATCH];
	uint32_t eff_burst[ZTE_NPU_SQM_MAX_MPOL_BATCH];
	uint8_t skip_macs[ZTE_NPU_SQM_MAX_MPOL_BATCH][6];
	struct zc_uci_doc cl_doc;
	bool has_cl = (zc_uci_load("/etc/config/client_limits", &cl_doc) == 0);
	bool need_mac_flag = false;
	int err = 0;

	for (size_t i = 0; i < neff; i++) {
		uint32_t up_k = 0U, dn_k = 0U, burst = 0U;
		uint64_t up_bps = 0ULL, dn_bps = 0ULL;
		memcpy(skip_macs[i], eff[i].mac, 6);
		if (eff[i].act == 2U) {
			up_bps = (uint64_t)eff[i].up_k * 125ULL;
			dn_bps = (uint64_t)eff[i].dn_k * 125ULL;
		} else {
			find_static_host_limit(doc, eff[i].mac, &up_k, &dn_k);
			up_bps = (uint64_t)up_k * 125ULL;
			dn_bps = (uint64_t)dn_k * 125ULL;
			if (up_bps == 0ULL && dn_bps == 0ULL && has_cl)
				find_client_limit_entry(&cl_doc, eff[i].mac,
							&up_bps, &dn_bps,
							&burst);
		}
		eff_up_bps[i] = up_bps;
		eff_dn_bps[i] = dn_bps;
		eff_burst[i] = burst;
		if (up_bps > 0ULL || dn_bps > 0ULL)
			need_mac_flag = true;
	}
	if (has_cl)
		zc_uci_free(&cl_doc);
	if (need_mac_flag) {
		struct zte_npu_qos_op_req fl = {
			.version = ZTE_NPU_CTL_VERSION,
			.op = ZTE_NPU_QOS_OP_SET_FLAGS,
			.flags_mask = ZTE_NPU_QOS_F_MAC_LIMIT_ENABLED,
			.flags_val = ZTE_NPU_QOS_F_MAC_LIMIT_ENABLED,
		};
		int frc = zc_npu_ctl_call(ZTE_NPU_CTL_IOC_QOS_OP, &fl, true);
		if (frc < 0) {
			fprintf(stderr,
				"sqm-npu-ctl: enable mac_limit flag failed: %s\n",
				strerror(-frc));
			err = frc;
		}
	}
	for (size_t i = 0; i < neff; i++) {
		struct zte_npu_client_req creq;
		memset(&creq, 0, sizeof(creq));
		memcpy(creq.mac, eff[i].mac, 6);
		creq.upload_bps = eff_up_bps[i];
		creq.download_bps = eff_dn_bps[i];
		creq.burst_bytes = (eff_up_bps[i] > 0ULL || eff_dn_bps[i] > 0ULL) ?
				   eff_burst[i] : 0U;
		int crc = zc_npu_ctl_call(ZTE_NPU_CTL_IOC_SET_CLIENT, &creq, true);
		if (crc < 0 && crc != -ENOENT) {
			char ms[20];
			format_mac_str(eff[i].mac, ms);
			fprintf(stderr,
				"sqm-npu-ctl: apply mac policer %s failed: %s\n",
				ms, strerror(-crc));
			if (err == 0)
				err = crc;
		}
	}
	int rrc = reconcile_orphan_mac_policers(doc, skip_macs, neff);
	if (rrc < 0 && err == 0)
		err = rrc;
	return err;
}

static bool sqm_is_queue_split_active(void)
{
	struct zte_npu_qos_status *qst = calloc(1, sizeof(*qst));
	bool active = false;

	if (!qst)
		return false;
	qst->version = ZTE_NPU_CTL_VERSION;
	if (zc_npu_ctl_call(ZTE_NPU_CTL_IOC_GET_QOS_STATUS, qst, false) == 0)
		active = (qst->flags & ZTE_NPU_QOS_F_QUEUE_SPLIT) != 0U;
	free(qst);
	return active;
}

uint32_t parse_ds_bt_mode_str(const char *s)
{
	if (!s || !*s)
		return 3U; /* auto */
	if (strcasecmp(s, "off") == 0 || strcmp(s, "0") == 0)
		return 0U;
	if (strcasecmp(s, "police") == 0 || strcmp(s, "1") == 0)
		return 1U;
	if (strcasecmp(s, "software") == 0 || strcmp(s, "2") == 0)
		return 2U;
	return 3U; /* auto */
}

bool sqm_uci_profile_is_balanced(const struct zc_uci_sec *wan)
{
	const char *p = wan ? zc_uci_get(wan, "profile", "smart") : "smart";
	return p && strcasecmp(p, "balanced") == 0;
}


int sync_mac_policy_runtime(const struct zc_uci_doc *opt_doc, bool force_apply)
{
	struct zc_uci_doc local_doc;
	const struct zc_uci_doc *doc = opt_doc;
	bool loaded_local = false;

	if (!doc) {
		if (zc_uci_load(SQM_UCI_PATH, &local_doc) < 0)
			return 0;
		doc = &local_doc;
		loaded_local = true;
	}

	struct tm lt;
	int tz_min = local_tz_offset_minutes(&lt);
	int cur_wday = lt.tm_wday;
	int cur_min = lt.tm_hour * 60 + lt.tm_min;

	struct parsed_mac_pol pols[ZTE_NPU_SQM_MAX_MPOL_BATCH];
	size_t npol = collect_uci_mac_policies(doc, cur_wday, cur_min,
					       pols, ZTE_NPU_SQM_MAX_MPOL_BATCH);

	const struct zc_uci_sec *wan = zc_uci_find_named(doc, "wan", "wan");
	bool wan_en = wan && zc_uci_get_bool(wan, "enabled", false);
	bool is_smart = wan_en && sqm_is_queue_split_active();
	if (!wan_en) {
		char st_rel[384], gf_rel[384];
		const char *st_path = zc_rel_path(MAC_GUARD_STATE_PATH, st_rel, sizeof(st_rel));
		const char *gf_path = zc_rel_path(MAC_GUARD_FLAG_PATH, gf_rel, sizeof(gf_rel));
		if (!force_apply && access(st_path, F_OK) != 0 && access(gf_path, F_OK) != 0) {
			if (loaded_local)
				zc_uci_free(&local_doc);
			return 0;
		}
		int cerr = 0;
		if (zc_npu_sqm_cmd("mac-policy clear\n", 17U) < 0)
			cerr = 1;
		if (reconcile_orphan_mac_policers(doc, NULL, 0) < 0)
			cerr = 1;
		if (zc_root_prefix()[0] || access("/usr/sbin/nft", X_OK) == 0) {
			const char *del_nft = "table inet zte_sqm\ndelete table inet zte_sqm\n";
			char *nav[] = { "/usr/sbin/nft", "-f", "-", NULL };
			if (zc_exec_pipe_stdin(nav, del_nft, strlen(del_nft)) < 0)
				cerr = 1;
		}
		if (cerr == 0) {
			(void)unlink(st_path);
			(void)unlink(gf_path);
		}
		if (loaded_local)
			zc_uci_free(&local_doc);
		return cerr;
	}

	struct eff_mac_pol eff[ZTE_NPU_SQM_MAX_MPOL_BATCH];
	bool has_block = false;
	size_t neff = dedup_effective_mac_policies(pols, npol, eff, &has_block);

	struct arp_entry *arps = has_block ? calloc(128, sizeof(*arps)) : NULL;
	size_t narp = arps ? load_arp_table(arps, 128) : 0U;
	struct lease_entry *leases = has_block ? calloc(128, sizeof(*leases)) : NULL;
	size_t nlease = leases ? load_dhcp_leases(leases, 128) : 0U;
	struct arp_entry *neigh6 = has_block ? calloc(128, sizeof(*neigh6)) : NULL;
	size_t nneigh6 = neigh6 ? load_ipv6_neigh(neigh6, 128) : 0U;
	uint64_t nh_sum = 0ULL, nh_xor = 0ULL;
	if (has_block)
		compute_blocked_neigh_sig(eff, neff, arps, narp, leases, nlease,
					  neigh6, nneigh6, &nh_sum, &nh_xor);

	/* Build deterministic state signature including live IPv4/IPv6 neighbor hash */
	struct zc_buf sig_buf;
	zc_buf_init(&sig_buf, 512);
	build_mac_guard_sig(&sig_buf, wan_en, is_smart, tz_min,
			    nh_sum, nh_xor, eff, neff, pols, npol);

	char st_rel[384];
	const char *st_path = zc_rel_path(MAC_GUARD_STATE_PATH, st_rel, sizeof(st_rel));
	if (!force_apply && !sig_buf.oom && sig_buf.data) {
		FILE *sf = fopen(st_path, "rb");
		if (sf) {
			bool same = false;
			if (fseek(sf, 0, SEEK_END) == 0) {
				long fsz = ftell(sf);
				if (fsz >= 0 && fsz <= 131072L &&
				    (size_t)fsz == sig_buf.len &&
				    fseek(sf, 0, SEEK_SET) == 0) {
					char *old_sig = malloc((size_t)fsz + 1U);
					if (old_sig) {
						size_t nr = fsz > 0 ? fread(old_sig, 1, (size_t)fsz, sf) : 0U;
						old_sig[nr] = '\0';
						same = (nr == (size_t)fsz &&
							memcmp(old_sig, sig_buf.data, (size_t)fsz) == 0);
						free(old_sig);
					}
				}
			}
			fclose(sf);
			if (same) {
				free(arps);
				free(leases);
				free(neigh6);
				zc_buf_free(&sig_buf);
				if (loaded_local)
					zc_uci_free(&local_doc);
				return 0;
			}
		}
	}

	int err = 0;

	/* 1. Sync kernel timezone offset & MAC L7/time rules (preserves daily quota counters) */
	{
		struct zc_buf kb;
		zc_buf_init(&kb, 1024);
		zc_buf_printf(&kb, "config tz_offset_min=%d\nmac-policy clear\n", tz_min);
		for (size_t i = 0; i < npol; i++)
			emit_kernel_mac_policy_line(&kb, &pols[i]);
		if (kb.oom || !kb.data || zc_npu_sqm_cmd(kb.data, kb.len) < 0)
			err = 1;
		zc_buf_free(&kb);
	}

	/* 2. Apply MAC policers & clear orphans */
	if (sync_mac_policy_collect_and_apply_policers(doc, eff, neff) < 0)
		err = 1;

	/* 3. Single-transaction atomic flush + add on nftables MAC sets */
	if (zc_root_prefix()[0] || access("/usr/sbin/nft", X_OK) == 0) {
		struct zc_buf nb;
		zc_buf_init(&nb, 1024);
		zc_buf_puts(&nb,
			    "flush set inet zte_sqm zte_mac_block\n"
			    "flush set inet zte_sqm zte_block_ip4\n"
			    "flush set inet zte_sqm zte_block_ip6\n"
			    "flush set inet zte_sqm zte_mac_noquic\n"
			    "flush set inet zte_sqm zte_mac_nodoh\n");
		if (is_smart) {
			zc_buf_puts(&nb, "flush set inet zte_sqm zte_mac_vip\n");
			for (unsigned int q = 0U; q < 8U; q++)
				zc_buf_printf(&nb, "flush set inet zte_sqm zte_mac_q%u\n", q);
		}
		append_mac_nft_set_elements(&nb, eff, neff, arps, narp,
					    leases, nlease, neigh6, nneigh6,
					    is_smart);
		if (nb.oom || !nb.data) {
			err = 1;
		} else {
			char *nav[] = { "/usr/sbin/nft", "-f", "-", NULL };
			if (zc_exec_pipe_stdin(nav, nb.data, nb.len) < 0)
				err = 1;
		}
		zc_buf_free(&nb);
	}

	free(arps);
	free(leases);
	free(neigh6);

	if (err == 0)
		save_mac_guard_sig_file(&sig_buf);
	zc_buf_free(&sig_buf);
	if (loaded_local)
		zc_uci_free(&local_doc);
	return err;
}


size_t collect_nft_rule_hits(struct rule_hit *out, size_t cap)
{
	if (zc_root_prefix()[0] || access("/usr/sbin/nft", X_OK) != 0)
		return 0;

	char *argv[] = { "/usr/sbin/nft", "list", "table", "inet", "zte_sqm", NULL };
	struct zc_buf nb;
	size_t cnt = 0;

	zc_buf_init(&nb, 2048);
	if (zc_exec_capture(argv, &nb) == 0 && nb.data) {
		char *save = NULL;
		for (char *ln = strtok_r(nb.data, "\n", &save);
		     ln && cnt < cap;
		     ln = strtok_r(NULL, "\n", &save)) {
			const char *cp = strstr(ln, "counter packets ");
			const char *cm = strstr(ln, "comment \"SQM_RULE:");
			if (!cp || !cm)
				continue;
			unsigned long long pk = 0, by = 0;
			if (sscanf(cp, "counter packets %llu bytes %llu", &pk, &by) != 2)
				continue;
			cm += strlen("comment \"SQM_RULE:");
			const char *q = strchr(cm, '"');
			size_t nl = q ? (size_t)(q - cm) : strlen(cm);
			if (nl == 0)
				continue;
			if (nl >= sizeof(out[0].name))
				nl = sizeof(out[0].name) - 1U;

			char rname[64];
			memcpy(rname, cm, nl);
			rname[nl] = '\0';
			bool merged = false;
			for (size_t i = 0; i < cnt; i++) {
				if (strcmp(out[i].name, rname) == 0) {
					out[i].pkts += pk;
					out[i].bytes += by;
					merged = true;
					break;
				}
			}
			if (!merged) {
				snprintf(out[cnt].name, sizeof(out[cnt].name), "%s", rname);
				out[cnt].pkts = pk;
				out[cnt].bytes = by;
				cnt++;
			}
		}
	}
	zc_buf_free(&nb);
	return cnt;
}

void append_host_limits_json(struct zc_buf *jb,
				    const struct zte_npu_clients_resp *cl_resp)
{
	struct arp_entry arps[256];
	size_t narp = load_arp_table(arps, 256);
	struct zc_uci_doc doc;
	bool have_uci = (zc_uci_load(SQM_UCI_PATH, &doc) == 0);

	zc_buf_puts(jb, "[");
	uint32_t emitted = 0;
	for (uint32_t i = 0; cl_resp && i < cl_resp->count && i < ZTE_NPU_CTL_MAX_CLIENTS; i++) {
		const struct zte_npu_client_entry *ce = &cl_resp->entries[i];
		char mac_s[20], ip_s[64] = "";

		format_mac_str(ce->mac, mac_s);
		for (size_t a = 0; a < narp; a++) {
			if (memcmp(arps[a].mac, ce->mac, 6) == 0) {
				snprintf(ip_s, sizeof(ip_s), "%s", arps[a].ip);
				break;
			}
		}
		if (!ip_s[0] && have_uci) {
			for (const struct zc_uci_sec *s = doc.secs; s; s = s->next) {
				if (strcmp(s->type, "host_limit") != 0)
					continue;
				const char *sm = zc_uci_get(s, "mac", "");
				if (strcasecmp(sm, mac_s) == 0) {
					snprintf(ip_s, sizeof(ip_s), "%s",
						 zc_uci_get(s, "ip", ""));
					break;
				}
			}
		}

		if (emitted++)
			zc_buf_puts(jb, ",");
		zc_buf_puts(jb, "{\"mac\":");
		zc_buf_json_str(jb, mac_s);
		zc_buf_puts(jb, ",\"ip\":");
		zc_buf_json_str(jb, ip_s);
		zc_buf_printf(jb,
			      ",\"slot\":%u,\"programmed\":%s,"
			      "\"up_kbps\":%llu,\"down_kbps\":%llu,\"burst_bytes\":%u}",
			      (unsigned int)ce->slot,
			      ce->programmed ? "true" : "false",
			      (unsigned long long)((ce->upload_bps * 8ULL) / 1000ULL),
			      (unsigned long long)((ce->download_bps * 8ULL) / 1000ULL),
			      (unsigned int)ce->burst_bytes);
	}
	zc_buf_puts(jb, "]");
	if (have_uci)
		zc_uci_free(&doc);
}

void append_flow_caps_json(struct zc_buf *jb,
				  const struct zc_oaf_catalog *app_cat,
				  const struct zte_npu_sqm_flow_cap_entry *fcaps,
				  uint32_t count)
{
	zc_buf_puts(jb, "[");
	for (uint32_t i = 0; fcaps && i < count; i++) {
		const struct zte_npu_sqm_flow_cap_entry *fc = &fcaps[i];
		char lan_s[64], peer_s[64], mac_s[20] = "", app_n[64] = "", full_n[96] = "";
		bool has_peer_ip = (fc->has_peer & 1U) != 0U;
		bool any_lan = (fc->has_peer & 2U) != 0U;
		bool has_mac = (fc->has_peer & 4U) != 0U;
		const char *pstr = (fc->proto == IPPROTO_TCP) ? "tcp" :
				   (fc->proto == IPPROTO_UDP) ? "udp" : "any";
		const char *fam_s = any_lan ? "dual" :
				    ((fc->family == AF_INET6 || fc->family == 10U) ? "ipv6" : "ipv4");

		if (has_mac) {
			format_mac_str(fc->mac, mac_s);
			snprintf(lan_s, sizeof(lan_s), "mac:%s", mac_s);
		} else if (any_lan) {
			snprintf(lan_s, sizeof(lan_s), "any");
		} else {
			format_family_addr(fc->family, fc->lan_addr, lan_s, sizeof(lan_s));
		}
		if (has_peer_ip && !any_lan)
			format_family_addr(fc->family, fc->peer_addr, peer_s, sizeof(peer_s));
		else
			snprintf(peer_s, sizeof(peer_s), "any");

		if (fc->app_id > 0U) {
			uint8_t rc_cat = 0;
			bool rc_cust = false;
			zc_oaf_resolve_label(app_cat, fc->app_id, fc->cat_id, NULL,
					     &rc_cat, &rc_cust, app_n, sizeof(app_n),
					     full_n, sizeof(full_n));
		} else if (fc->cat_id > 0U && fc->cat_id <= 12U) {
			snprintf(app_n, sizeof(app_n), "%s", zc_oaf_cat_name(fc->cat_id));
			snprintf(full_n, sizeof(full_n), "%s（整类）", app_n);
		}

		if (i > 0)
			zc_buf_puts(jb, ",");
		zc_buf_printf(jb, "{\"id\":%u,\"scope\":\"%s\",\"family\":\"%s\",\"proto\":\"%s\",\"lan\":",
			      (unsigned int)fc->id,
			      fc->scope == 0U ? "flow" : "group",
			      fam_s, pstr);
		zc_buf_json_str(jb, lan_s);
		zc_buf_puts(jb, ",\"mac\":");
		zc_buf_json_str(jb, mac_s);
		zc_buf_printf(jb, ",\"lport\":%u,\"peer\":", (unsigned int)fc->lport);
		zc_buf_json_str(jb, peer_s);
		zc_buf_printf(jb,
			      ",\"pport\":%u,\"cat_id\":%u,\"app_id\":%u,\"app_name\":",
			      (unsigned int)fc->pport,
			      (unsigned int)fc->cat_id,
			      (unsigned int)fc->app_id);
		zc_buf_json_str(jb, full_n[0] ? full_n : app_n);
		zc_buf_printf(jb,
			      ",\"up_kbps\":%llu,\"down_kbps\":%llu,"
			      "\"flows\":%u,\"ttl_s\":%u}",
			      (unsigned long long)fc->up_kbps,
			      (unsigned long long)fc->down_kbps,
			      (unsigned int)fc->flows,
			      (unsigned int)fc->ttl_s);
	}
	zc_buf_puts(jb, "]");
}

void append_app_limits_json(struct zc_buf *jb,
				   const struct zc_oaf_catalog *app_cat,
				   const struct zc_uci_doc *opt_doc,
				   const struct zte_npu_sqm_flow_cap_entry *fcaps,
				   uint32_t fcap_cnt)
{
	struct zc_uci_doc local_doc;
	const struct zc_uci_doc *doc = opt_doc;
	bool loaded = false;

	if (!doc && zc_uci_load(SQM_UCI_PATH, &local_doc) == 0) {
		doc = &local_doc;
		loaded = true;
	}
	struct parsed_app_limit alims[128];
	size_t n = collect_uci_app_limits(doc, alims, 128);

	zc_buf_puts(jb, "[");
	for (size_t i = 0; i < n; i++) {
		char mac_s[20] = "", app_n[64] = "", full_n[96] = "";
		uint8_t cid = alims[i].cat_id;
		uint32_t bound_flows = 0U, cap_id = 0U;

		if (alims[i].has_mac)
			format_mac_str(alims[i].mac, mac_s);
		if (alims[i].app_id > 0U) {
			bool rc_cust = false;
			zc_oaf_resolve_label(app_cat, alims[i].app_id, cid, NULL,
					     &cid, &rc_cust, app_n, sizeof(app_n),
					     full_n, sizeof(full_n));
		} else {
			snprintf(app_n, sizeof(app_n), "%s", zc_oaf_cat_name(cid));
			snprintf(full_n, sizeof(full_n), "%s（整类）", app_n);
		}
		if (alims[i].name[0])
			snprintf(app_n, sizeof(app_n), "%s", alims[i].name);

		for (uint32_t k = 0; fcaps && k < fcap_cnt; k++) {
			const struct zte_npu_sqm_flow_cap_entry *fc = &fcaps[k];
			bool fc_mac = (fc->has_peer & 4U) != 0U;
			if (fc_mac != alims[i].has_mac)
				continue;
			if (fc_mac && memcmp(fc->mac, alims[i].mac, 6) != 0)
				continue;
			if (alims[i].app_id > 0U && fc->app_id == alims[i].app_id) {
				bound_flows = fc->flows;
				cap_id = fc->id;
				break;
			}
			if (alims[i].app_id == 0U && fc->app_id == 0U &&
			    fc->cat_id == alims[i].cat_id) {
				bound_flows = fc->flows;
				cap_id = fc->id;
				break;
			}
		}

		if (i > 0)
			zc_buf_puts(jb, ",");
		zc_buf_puts(jb, "{\"id\":");
		zc_buf_json_str(jb, alims[i].sec_id);
		zc_buf_printf(jb, ",\"cap_id\":%u,\"app_id\":%u,\"cat_id\":%u,\"cat_name\":",
			      (unsigned int)cap_id,
			      (unsigned int)alims[i].app_id,
			      (unsigned int)cid);
		zc_buf_json_str(jb, zc_oaf_cat_name(cid));
		zc_buf_puts(jb, ",\"app_name\":");
		zc_buf_json_str(jb, app_n);
		zc_buf_puts(jb, ",\"label\":");
		zc_buf_json_str(jb, full_n[0] ? full_n : app_n);
		zc_buf_puts(jb, ",\"mac\":");
		zc_buf_json_str(jb, mac_s);
		zc_buf_printf(jb, ",\"up_kbps\":%u,\"down_kbps\":%u,\"flows\":%u}",
			      alims[i].up_kbps, alims[i].down_kbps,
			      (unsigned int)bound_flows);
	}
	zc_buf_puts(jb, "]");
	if (loaded)
		zc_uci_free(&local_doc);
}

void sqm_sync_oaf_icons(bool en_oaf)
{
	if (en_oaf)
		(void)zc_oaf_export_icons(NULL, NULL);
	else
		zc_oaf_remove_icons(NULL);
}

void sqm_ensure_oaf_icons_ready(bool en_oaf,
				       const struct zc_oaf_db_info *dbi)
{
	char dir_rel[384], sprite_path[512], apps_path[512];
	const char *dir;

	if (!en_oaf || !dbi || !dbi->valid || !dbi->has_icons)
		return;
	dir = zc_rel_path(ZTE_OAF_ICON_DIR_PATH, dir_rel, sizeof(dir_rel));
	if (snprintf(sprite_path, sizeof(sprite_path), "%s/%s",
		     dir, ZTE_OAF_ICON_SPRITE_NAME) >= (int)sizeof(sprite_path) ||
	    snprintf(apps_path, sizeof(apps_path), "%s/%s",
		     dir, ZTE_OAF_ICON_APPS_NAME) >= (int)sizeof(apps_path))
		return;
	if (access(sprite_path, R_OK) != 0 || access(apps_path, R_OK) != 0)
		(void)zc_oaf_export_icons(NULL, NULL);
}
