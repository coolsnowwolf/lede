// SPDX-License-Identifier: GPL-2.0-only
/*
 * RoomPON framing and payload helpers. No libubox here, so the unit test
 * builds on any host with zlib.
 */
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <zlib.h>

#include "rp_proto.h"

/*
 * AV5 V3.0.6P3N3 /bin/fttr name table 0x2bab4 (the master numbering); the
 * G1615 V3.0.6P3N4 table 0x45934 has the same names at 0..45.
 */
static const char *const rp_names[RP_EV_MAX] = {
	[0] = "ID_FTTR_CUSTOMIZE_START",
	[1] = "ID_FTTR_REPORT_SLAVE_BR0_ADDRESS",
	[2] = "ID_FTTR_REPORT_SLAVE_STA_INFO",
	[3] = "ID_FTTR_IPTVBIND_MASTER_TO_SLAVE",
	[4] = "ID_FTTR_WEBLOGINUSERPASS_MASTER_TO_SLAVE",
	[5] = "ID_FTTR_WANLEDSTATUS_MASTER_TO_SLAVE",
	[6] = "ID_FTTR_SLAVE_BR0_UP_SLAVE_TO_MASTER",
	[7] = "ID_FTTR_IPTV_BIND_SET_MASTER_TO_SLAVE",
	[8] = "ID_FTTR_SLAVE_OPTICAL_MASTER_TO_SLAVE",
	[9] = "ID_FTTR_WLAN_RADIO_SET_MASTER_TO_SLAVE",
	[10] = "ID_FTTR_WLAN_RADIO_GET_MASTER_TO_SLAVE",
	[11] = "ID_FTTR_WEB_MASTER_SYNCHRONIZE_SLAVE",
	[12] = "ID_FTTR_ZSCP_ALARM_SLAVE_TO_MASTER",
	[13] = "ID_FTTR_SEND_ROOMPON_MASTEROUI_ANDSN",
	[14] = "ID_FTTR_SEND_LINKINFO_MASTER_TO_SLAVE",
	[15] = "ID_FTTR_REPORT_STA_INFO_SLAVE_TO_MASTER",
	[16] = "ID_FTTR_ZSCP_OPERESP_S_TO_M",
	[17] = "ID_FTTR_ZSCP_OPEREQ_M_TO_S",
	[18] = "ID_FTTR_WLAN_SET_MASTER_TO_SLAVE",
	[19] = "ID_FTTR_PORT_VLAN_SET_M_TO_S",
	[20] = "ID_FTTR_PORT_VLAN_REPORT_S_TO_M",
	[21] = "ID_FTTR_DHCP_FILTER_SET_MASTER_TO_SLAVE",
	[22] = "ID_FTTR_SLAVE_BOSA_MASTER_TO_SLAVE",
	[23] = "ID_FTTR_PORT_ISOLATE_MASTER_TO_SLAVE",
	[30] = "ID_FTTR_MF_ALARM_S_TO_M",
	[31] = "ID_FTTR_MF_CMDREQ_M_TO_S",
	[32] = "ID_FTTR_MF_CMDRESP_S_TO_M",
	[33] = "ID_FTTR_MF_REPORT_S_TO_M",
	[34] = "ID_FTTR_REPORT_SLAVE_CAP",
	[35] = "ID_FTTR_MF_PERF_DATA_SLAVE_AND_MASTER",
	[36] = "ID_FTTR_SLAVE_TSERVER_MASTER_TO_SLAVE",
	[38] = "ID_FTTR_SLAVE_UPLINKTYPE_MASTER_TO_SLAVE",
	[39] = "ID_FTTR_SLAVE_DEVRESTART_SLAVE_TO_MASTER",
	[41] = "ID_FTTR_NET_LOCK_SET_MASTER_TO_SLAVE",
	[42] = "ID_FTTR_WLAN_RSSIOPS_SET_MASTER_TO_SLAVE",
	[43] = "ID_FTTR_WLAN_RSSIENABLE_SET_MASTER_TO_SLAVE",
	[44] = "ID_FTTR_ZSCP_PERF_DATA_SLAVE_AND_MASTER",
	[45] = "ID_FTTR_PON_DISTANCE_SET_MASTER_TO_SLAVE",
	[46] = "ID_FTTR_CUSTOMIZE_END",
};

/* G1615 P3N4 BinaryCmptlist 0x6965c == AV5 master list 0x426a4. */
const uint8_t rp_binary_cmpt_default[] = {
	1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20,
	21, 22, 23, 30, 31, 32, 33, 34, 35, 44, 45,
};
const size_t rp_binary_cmpt_default_len = sizeof(rp_binary_cmpt_default);

const char *rp_event_name(unsigned int id)
{
	return id < RP_EV_MAX ? rp_names[id] : NULL;
}

int rp_event_by_name(const char *name)
{
	const char *slash;
	unsigned int i;

	if (!name)
		return -1;
	slash = strchr(name, '/');
	if (slash)
		name = slash + 1;
	for (i = 0; i < RP_EV_MAX; i++)
		if (rp_names[i] && !strcmp(rp_names[i], name))
			return (int)i;
	return -1;
}

static uint32_t get_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | p[3];
}

static void put_be32(uint8_t *p, uint32_t v)
{
	p[0] = v >> 24;
	p[1] = v >> 16;
	p[2] = v >> 8;
	p[3] = v;
}

int rp_frame_parse(const uint8_t *buf, size_t len, size_t max_frame,
		   struct rp_frame *out)
{
	uint32_t flen;

	if (len < 4)
		return 0;
	flen = get_be32(buf);
	if (flen == 0 || flen > max_frame)
		return -1;
	if (len - 4 < flen)
		return 0;
	out->type = buf[4];
	out->flags = 0;
	out->payload = buf + 5;
	out->len = flen - 1;
	/*
	 * Stock PA_JSON_Sender_to_PlugC(compress=1) sends type 1 followed by a
	 * 0x00 compressed marker (from fttr_fill_compressed_json_buf) and the
	 * zlib stream. Valid JSON text never starts with NUL.
	 */
	if (out->type == RP_TYPE_JSON && out->len >= 1 && out->payload[0] == 0x00) {
		out->type = RP_TYPE_ZLIB;
		out->flags |= RP_FRAME_F_STOCK_ZLIB;
		out->payload++;
		out->len--;
	}
	return (int)(flen + 4);
}

size_t rp_stock_zlib_pad_len(size_t plain_len, size_t frame_wire_len)
{
	return plain_len + 5 > frame_wire_len ?
		(plain_len + 5) - frame_wire_len : 0;
}

void rp_frame_header(uint8_t hdr[5], uint8_t type, size_t plen)
{
	put_be32(hdr, (uint32_t)(plen + 1));
	hdr[4] = type;
}

char *rp_inflate(const uint8_t *in, size_t inlen, size_t max_out,
		 size_t *outlen)
{
	z_stream zs;
	size_t cap = 4096, used = 0;
	char *out, *n;
	int ret;

	if (!inlen || max_out < 2)
		return NULL;
	if (cap > max_out)
		cap = max_out;
	out = malloc(cap);
	if (!out)
		return NULL;
	memset(&zs, 0, sizeof(zs));
	if (inflateInit(&zs) != Z_OK) {
		free(out);
		return NULL;
	}
	zs.next_in = (Bytef *)in;
	zs.avail_in = (uInt)inlen;
	do {
		if (used == cap) {
			if (cap >= max_out)
				goto fail;
			cap = cap * 2 > max_out ? max_out : cap * 2;
			n = realloc(out, cap);
			if (!n)
				goto fail;
			out = n;
		}
		zs.next_out = (Bytef *)out + used;
		zs.avail_out = (uInt)(cap - used);
		ret = inflate(&zs, Z_NO_FLUSH);
		used = cap - zs.avail_out;
		if (ret != Z_OK && ret != Z_STREAM_END)
			goto fail;
		if (ret == Z_OK && zs.avail_in == 0 && zs.avail_out != 0)
			goto fail; /* truncated stream */
	} while (ret != Z_STREAM_END);
	inflateEnd(&zs);

	/* Stock compresses strlen + 1 bytes: drop the NUL, then terminate. */
	while (used && out[used - 1] == '\0')
		used--;
	if (used + 1 > cap) {
		n = realloc(out, used + 1);
		if (!n) {
			free(out);
			return NULL;
		}
		out = n;
	}
	out[used] = '\0';
	if (memchr(out, '\0', used)) {
		free(out);
		return NULL;
	}
	*outlen = used;
	return out;

fail:
	inflateEnd(&zs);
	free(out);
	return NULL;
}

uint8_t *rp_deflate(const char *str, size_t *outlen)
{
	uLong srclen = strlen(str) + 1;
	uLongf dlen = compressBound(srclen);
	uint8_t *out = malloc(dlen);

	if (!out)
		return NULL;
	if (compress2(out, &dlen, (const Bytef *)str, srclen, 9) != Z_OK) {
		free(out);
		return NULL;
	}
	*outlen = dlen;
	return out;
}

int rp_sevent_parse(const uint8_t *p, size_t len, struct rp_sevent *out)
{
	if (len < 10)
		return -1;
	memcpy(out->mac, p, 6);
	out->event = get_be32(p + 6);
	out->body = p + 10;
	out->len = len - 10;
	return 0;
}

uint8_t *rp_mevent_build(uint32_t event, const void *body, size_t blen,
			 uint16_t seq, size_t *outlen)
{
	uint8_t *out = malloc(4 + blen + 2);

	if (!out)
		return NULL;
	put_be32(out, event);
	if (blen)
		memcpy(out + 4, body, blen);
	out[4 + blen] = seq >> 8;
	out[4 + blen + 1] = seq & 0xff;
	*outlen = 4 + blen + 2;
	return out;
}

int rp_mevent_parse(const uint8_t *p, size_t len, uint32_t *event,
		    const uint8_t **body, size_t *blen, uint16_t *seq)
{
	if (len < 6)
		return -1;
	*event = get_be32(p);
	*body = p + 4;
	*blen = len - 6;
	*seq = (uint16_t)((p[len - 2] << 8) | p[len - 1]);
	return 0;
}

void rp_build_meshcfg(uint8_t out[RP_MESHCFG_LEN], int mesh_enable)
{
	static const char name[] = "OBJ_MESHCFG_ID";

	memset(out, 0, RP_MESHCFG_LEN);
	/* HIWORD(s[0]) = 1: name valid; s[6] = 0; name at s[7]. */
	out[2] = 1;
	memcpy(out + 28, name, sizeof(name) - 1);
	/*
	 * Bytes 64.. carry the master's 0x260-byte MultiAP config. The
	 * G1615 reads only byte 124 (enable) and applies it with
	 * CmMultiAPSetMultiAPCfg (0x205e4). The rest stays zero.
	 */
	out[RP_MESHCFG_ENABLE_OFF] = mesh_enable ? 1 : 0;
}

void rp_build_ouisn(uint8_t out[RP_OUISN_LEN], const char *oui, const char *sn)
{
	memset(out, 0, RP_OUISN_LEN);
	if (oui)
		strncpy((char *)out, oui, 8);
	if (sn)
		strncpy((char *)out + 9, sn, 64);
}

void rp_build_linkinfo(uint8_t out[RP_LINKINFO_LEN])
{
	memset(out, 0, RP_LINKINFO_LEN);
	memcpy(out, "1;", 2);
}

void rp_build_wanled(uint8_t out[4], int on)
{
	uint32_t v = on ? 1 : 0;

	out[0] = v & 0xff;
	out[1] = (v >> 8) & 0xff;
	out[2] = (v >> 16) & 0xff;
	out[3] = (v >> 24) & 0xff;
}

static int hexval(int c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	c = tolower(c);
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	return -1;
}

int rp_mac_parse(const char *s, uint8_t mac[6])
{
	int n = 0, hi, lo;

	if (!s)
		return -1;
	while (*s && n < 6) {
		if (*s == ':' || *s == '-') {
			s++;
			continue;
		}
		hi = hexval((unsigned char)s[0]);
		lo = s[1] ? hexval((unsigned char)s[1]) : -1;
		if (hi < 0 || lo < 0)
			return -1;
		mac[n++] = (uint8_t)(hi << 4 | lo);
		s += 2;
	}
	return (n == 6 && !*s) ? 0 : -1;
}

void rp_mac_fmt12(const uint8_t mac[6], char out[13])
{
	static const char hx[] = "0123456789ABCDEF";
	int i;

	for (i = 0; i < 6; i++) {
		out[i * 2] = hx[mac[i] >> 4];
		out[i * 2 + 1] = hx[mac[i] & 15];
	}
	out[12] = '\0';
}

void rp_mac_fmt17(const uint8_t mac[6], char out[18])
{
	static const char hx[] = "0123456789abcdef";
	int i;

	for (i = 0; i < 6; i++) {
		out[i * 3] = hx[mac[i] >> 4];
		out[i * 3 + 1] = hx[mac[i] & 15];
		out[i * 3 + 2] = i == 5 ? '\0' : ':';
	}
}

uint8_t *rp_hex_decode(const char *hex, size_t *outlen)
{
	size_t n = 0, cap = strlen(hex) / 2 + 1;
	uint8_t *out = malloc(cap);
	int hi, lo;

	if (!out)
		return NULL;
	while (*hex) {
		if (isspace((unsigned char)*hex) || *hex == ':') {
			hex++;
			continue;
		}
		hi = hexval((unsigned char)hex[0]);
		lo = hex[1] ? hexval((unsigned char)hex[1]) : -1;
		if (hi < 0 || lo < 0) {
			free(out);
			return NULL;
		}
		out[n++] = (uint8_t)(hi << 4 | lo);
		hex += 2;
	}
	*outlen = n;
	return out;
}

char *rp_zscp_body_text(const uint8_t *b, size_t len, size_t max_out,
			size_t *outlen)
{
	char *out;
	size_t n = len;

	if (!b || !len)
		return NULL;
	/* G1615 sub_29D60: buf[0] = 0, compress2(level 9) of the text after it. */
	if (b[0] == 0x00)
		return rp_inflate(b + 1, len - 1, max_out, outlen);
	while (n && b[n - 1] == '\0')
		n--;
	if (!n || n + 1 > max_out || memchr(b, '\0', n))
		return NULL;
	out = malloc(n + 1);
	if (!out)
		return NULL;
	memcpy(out, b, n);
	out[n] = '\0';
	*outlen = n;
	return out;
}

struct sbuf {
	char *p;
	size_t len, cap;
	int err;
};

static void sb_add(struct sbuf *b, const char *s, size_t n)
{
	char *np;
	size_t nc;

	if (b->err)
		return;
	if (b->len + n + 1 > b->cap) {
		nc = b->cap ? b->cap : 256;
		while (nc < b->len + n + 1)
			nc *= 2;
		np = realloc(b->p, nc);
		if (!np) {
			b->err = 1;
			return;
		}
		b->p = np;
		b->cap = nc;
	}
	memcpy(b->p + b->len, s, n);
	b->len += n;
	b->p[b->len] = '\0';
}

static void sb_str(struct sbuf *b, const char *s)
{
	sb_add(b, s, strlen(s));
}

/* JSON string literal; bytes >= 0x80 pass through (UTF-8 SSIDs). */
static void sb_jstr(struct sbuf *b, const char *s)
{
	static const char hx[] = "0123456789abcdef";
	char esc[7];

	sb_add(b, "\"", 1);
	for (; s && *s; s++) {
		unsigned char c = (unsigned char)*s;

		if (c == '"' || c == '\\') {
			esc[0] = '\\';
			esc[1] = (char)c;
			sb_add(b, esc, 2);
		} else if (c < 0x20) {
			memcpy(esc, "\\u00", 4);
			esc[4] = hx[c >> 4];
			esc[5] = hx[c & 15];
			sb_add(b, esc, 6);
		} else {
			sb_add(b, (const char *)&c, 1);
		}
	}
	sb_add(b, "\"", 1);
}

char *rp_zscp_req_build(const char *id, const char *cmd, const char *seq,
			const char *const *kv, size_t nkv)
{
	struct sbuf b = { 0 };
	size_t i;

	if (!id || !cmd || !seq)
		return NULL;
	sb_str(&b, "{\"id\":");
	sb_jstr(&b, id);
	sb_str(&b, ",\"jsonrpc\":\"2.0\",\"parameter\":{\"CmdType\":");
	sb_jstr(&b, cmd);
	sb_str(&b, ",\"SequenceId\":");
	sb_jstr(&b, seq);
	for (i = 0; i < nkv; i++) {
		if (!kv[2 * i] || !kv[2 * i + 1])
			continue;
		sb_str(&b, ",");
		sb_jstr(&b, kv[2 * i]);
		sb_str(&b, ":");
		sb_jstr(&b, kv[2 * i + 1]);
	}
	sb_str(&b, "}}");
	if (b.err) {
		free(b.p);
		return NULL;
	}
	return b.p;
}

static int all_digits(const char *s)
{
	if (!s || !*s)
		return 0;
	for (; *s; s++)
		if (*s < '0' || *s > '9')
			return 0;
	return 1;
}

/* A plain decimal without sign or leading zero ("0", "7", "13"; not "07"). */
static int canon_num(const char *s, size_t maxlen)
{
	return all_digits(s) && strlen(s) <= maxlen && (s[0] != '0' || !s[1]);
}

static int in_list(const char *v, const char *const *list)
{
	for (; v && *list; list++)
		if (!strcmp(v, *list))
			return 1;
	return 0;
}

int rp_zscp_check_ssid_set(const char *const *kv, size_t nkv, const char **err)
{
	const char *idx = NULL, *ssid = NULL, *enc = NULL, *pwd = NULL;
	const char *en = NULL, *adv = NULL;
	size_t i, l;
	long v;

	for (i = 0; i < nkv; i++) {
		const char *k = kv[2 * i], *val = kv[2 * i + 1];

		if (!k || !val) {
			*err = "empty field";
			return -1;
		}
		if (!strcmp(k, "SSIDIndex"))
			idx = val;
		else if (!strcmp(k, "SSID"))
			ssid = val;
		else if (!strcmp(k, "ENCRYPT"))
			enc = val;
		else if (!strcmp(k, "PWD"))
			pwd = val;
		else if (!strcmp(k, "Enable"))
			en = val;
		else if (!strcmp(k, "SSIDAdvertisementEnabled"))
			adv = val;
		else {
			*err = "unknown field (allowed: SSIDIndex SSID ENCRYPT PWD Enable SSIDAdvertisementEnabled)";
			return -1;
		}
	}
	/* sub_39160: "0" or a positive atoi; the slave checks <= 4 * WlanNum. */
	if (!canon_num(idx, 2) || (v = strtol(idx, NULL, 10)) < 1) {
		*err = "SSIDIndex must be a number from 1";
		return -1;
	}
	if (!ssid && !enc && !pwd && !en && !adv) {
		*err = "nothing to set";
		return -1;
	}
	if (ssid && ((l = strlen(ssid)) < 1 || l > 32)) {
		*err = "SSID must be 1..32 bytes";
		return -1;
	}
	if (enc) {
		/* Table 0x6AEB8: 0..13 without 5 and 6 (WEP); "00" is not canonical. */
		if (!canon_num(enc, 2) ||
		    (v = strtol(enc, NULL, 10)) > 13 || v == 5 || v == 6) {
			*err = "ENCRYPT must be 0-4 or 7-13";
			return -1;
		}
	}
	if (pwd) {
		const char *p;

		l = strlen(pwd);
		if (l < 8 || l > 63) {
			*err = "PWD must be 8..63 characters";
			return -1;
		}
		for (p = pwd; *p; p++)
			if ((unsigned char)*p < 0x20 || *p == 0x7f) {
				*err = "PWD has a control character";
				return -1;
			}
		/* The slave applies PWD only together with a non-open ENCRYPT. */
		if (!enc || !strcmp(enc, "0")) {
			*err = "PWD needs ENCRYPT (not 0) in the same request";
			return -1;
		}
	}
	if (en && strcmp(en, "0") && strcmp(en, "1")) {
		*err = "Enable must be 0 or 1";
		return -1;
	}
	if (adv && strcmp(adv, "true") && strcmp(adv, "false")) {
		*err = "SSIDAdvertisementEnabled must be true or false";
		return -1;
	}
	return 0;
}

static const char *kv_get(const char *const *kv, size_t nkv, const char *key)
{
	size_t i;

	for (i = 0; i < nkv; i++)
		if (kv[2 * i] && !strcmp(kv[2 * i], key))
			return kv[2 * i + 1];
	return NULL;
}

/* Every key in allowed, no value NULL; else *err and -1. */
static int kv_only(const char *const *kv, size_t nkv, const char *const *allowed,
		   const char *what, const char **err)
{
	size_t i;

	for (i = 0; i < nkv; i++) {
		if (!kv[2 * i] || !kv[2 * i + 1]) {
			*err = "empty field";
			return -1;
		}
		if (!in_list(kv[2 * i], allowed)) {
			*err = what;
			return -1;
		}
	}
	return 0;
}

static int no_ctrl(const char *s)
{
	for (; *s; s++)
		if ((unsigned char)*s < 0x20 || *s == 0x7f)
			return 0;
	return 1;
}

const char *rp_radio_type_norm(const char *v)
{
	if (!v)
		return NULL;
	if (!strcasecmp(v, "ALL"))
		return "ALL";
	if (!strcasecmp(v, "2.4G"))
		return "2.4G";
	if (!strcasecmp(v, "5G"))
		return "5G";
	return NULL;
}

int rp_zscp_check_radio_set(const char *const *kv, size_t nkv, const char **err)
{
	static const char *const allowed[] = {
		"RadioType", "Enable", "TransmitPower", "Standard", "Channel",
		"FrequencyWidth", NULL,
	};
	static const char *const power[] = { "100", "80", "60", "40", "20", NULL };
	static const char *const widths[] = {
		"20M", "40M", "80M", "160M", "Auto20M40M", "Auto20M40M80M", NULL,
	};
	static const char *const std24[] = {
		"b", "g", "n", "b/g", "g/n", "b/g/n", "b/g/n/ax", NULL,
	};
	static const char *const std5[] = {
		"a", "n", "a/n", "a/n/ac", "a/n/ac/ax", NULL,
	};
	const char *rt, *en, *tp, *st, *ch, *bw;
	long c = 0;
	int is5;

	if (kv_only(kv, nkv, allowed,
		    "unknown field (allowed: RadioType Enable TransmitPower Standard Channel FrequencyWidth)",
		    err))
		return -1;
	rt = kv_get(kv, nkv, "RadioType");
	en = kv_get(kv, nkv, "Enable");
	tp = kv_get(kv, nkv, "TransmitPower");
	st = kv_get(kv, nkv, "Standard");
	ch = kv_get(kv, nkv, "Channel");
	bw = kv_get(kv, nkv, "FrequencyWidth");
	/* "2.4G" -> WLAN1, "5G" -> WLAN5, anything else -3 (ALL too). */
	if (!rt || (strcmp(rt, "2.4G") && strcmp(rt, "5G"))) {
		*err = "RadioType must be 2.4G or 5G";
		return -1;
	}
	is5 = !strcmp(rt, "5G");
	if (!en && !tp && !st && !ch && !bw) {
		*err = "nothing to set";
		return -1;
	}
	if (en && strcmp(en, "0") && strcmp(en, "1")) {
		*err = "Enable must be 0 or 1";
		return -1;
	}
	if (tp && !in_list(tp, power)) {
		*err = "TransmitPower must be 100, 80, 60, 40 or 20";
		return -1;
	}
	if (st && !in_list(st, is5 ? std5 : std24)) {
		*err = "Standard is not in the band's StandardList";
		return -1;
	}
	if (bw && (!in_list(bw, widths) ||
		   (!is5 && strcmp(bw, "20M") && strcmp(bw, "40M") && strcmp(bw, "Auto20M40M")))) {
		*err = "FrequencyWidth is not valid for this band";
		return -1;
	}
	if (ch) {
		if (!canon_num(ch, 3)) {
			*err = "Channel must be a number (0 = auto)";
			return -1;
		}
		c = strtol(ch, NULL, 10);
		/* 2.4G <= 13; 5G 36-64 or 149-165 only (100-144 refused). */
		if (c && (is5 ? (c < 36 || c > 165 || (c > 64 && c < 149)) : c > 13)) {
			*err = "Channel not accepted by the slave for this band";
			return -1;
		}
		if (bw && c == 165 && strcmp(bw, "20M")) {
			*err = "channel 165 only with 20M";
			return -1;
		}
		if (bw && c > 64 && !strcmp(bw, "160M")) {
			*err = "160M only on channels up to 64";
			return -1;
		}
	}
	return 0;
}

static int hhmm_ok(const char *t)
{
	const char *colon = t ? strchr(t, ':') : NULL;
	size_t hl;
	long h, m;

	if (!colon)
		return 0;
	hl = (size_t)(colon - t);
	if (hl < 1 || hl > 2 || strlen(colon + 1) != 2)
		return 0;
	for (size_t i = 0; i < hl; i++)
		if (t[i] < '0' || t[i] > '9')
			return 0;
	if (!all_digits(colon + 1))
		return 0;
	h = strtol(t, NULL, 10);
	m = strtol(colon + 1, NULL, 10);
	return h <= 24 && m <= 59 && (h < 24 || m == 0);
}

static int cycle_ok(const char *c)
{
	if (!strcmp(c, "Day"))
		return 1;
	for (;;) {
		if (*c < '1' || *c > '7')
			return 0;
		c++;
		if (!*c)
			return 1;
		if (*c++ != ',')
			return 0;
	}
}

int rp_mf_check(const char *cmd, const char *const *kv, size_t nkv, int ssid_max,
		const char **err)
{
	static const char *const wifi_keys[] = {
		"SSIDIndex", "SSID", "ENCRYPT", "Enable", "SSIDAdvertisementEnabled",
		"Standard", "PWD", NULL,
	};
	static const char *const radio_keys[] = {
		"RadioType", "Enable", "TransmitPower", "Standard", "FrequencyWidth",
		"Channel", NULL,
	};
	static const char *const timer_keys[] = {
		"StartTime", "EndTime", "Enable", "ControlCycle", NULL,
	};
	static const char *const lock_keys[] = { "LockStatus", "LockReason", NULL };
	static const char *const guest_keys[] = {
		"RadioType", "Duration", "SSID", "ENCRYPT", "Enable", "PWD", NULL,
	};
	/* mf_mqtt fttr_get_encrypt: 1-5, 9, 10 (6-8 answer -2). */
	static const char *const encrypt[] = { "1", "2", "3", "4", "5", "9", "10", NULL };
	/* 11be: G2715V6; a slave without it (G1615) answers -3 and sets nothing */
	static const char *const std24[] = {
		"11b", "11g", "11bg", "11n", "11gn", "11bgn", "11ax", "11be", NULL,
	};
	static const char *const std5[] = {
		"11a", "11n", "11na", "11ac", "11ax", "11be", NULL,
	};
	static const char *const power[] = { "100", "80", "60", "40", "20", NULL };
	static const char *const widths[] = {
		"20M", "40M", "Auto20M40M", "80M", "Auto20M40M80M", "160M",
		"Auto20M40M80M160M", NULL,
	};
	const char *v, *rt;
	size_t l;
	long n;

	if (!cmd || !*cmd) {
		*err = "no CmdType";
		return -1;
	}
	if (ssid_max < 4)
		ssid_max = 8;
	rt = kv_get(kv, nkv, "RadioType");
	if (!strcmp(cmd, "GET_FU_RADIO_INFO") || !strcmp(cmd, "GET_WIFI_NEIGHBOR")) {
		/* handler 0x251d4 / 0x25c0c: MAC and RadioType ALL, 5G or 2.4G */
		if (!rt || (strcmp(rt, "ALL") && strcmp(rt, "2.4G") && strcmp(rt, "5G"))) {
			*err = "RadioType must be ALL, 2.4G or 5G";
			return -1;
		}
		return 0;
	}
	if (!strcmp(cmd, "SET_FU_WIFI_INFO")) {
		const char *idx = kv_get(kv, nkv, "SSIDIndex");

		if (kv_only(kv, nkv, wifi_keys,
			    "unknown field (allowed: SSIDIndex SSID ENCRYPT Enable SSIDAdvertisementEnabled Standard PWD)",
			    err))
			return -1;
		if (!canon_num(idx, 2) || (n = strtol(idx, NULL, 10)) < 1 || n > ssid_max) {
			*err = "SSIDIndex must be a number from 1 to 4 x WLAN count";
			return -1;
		}
		if (nkv < 2) {
			*err = "nothing to set";
			return -1;
		}
		if ((v = kv_get(kv, nkv, "SSID")) && ((l = strlen(v)) < 1 || l > 32)) {
			*err = "SSID must be 1..32 bytes";
			return -1;
		}
		if ((v = kv_get(kv, nkv, "ENCRYPT")) && !in_list(v, encrypt)) {
			*err = "ENCRYPT must be 1-5, 9 or 10";
			return -1;
		}
		if ((v = kv_get(kv, nkv, "Enable")) && strcmp(v, "0") && strcmp(v, "1")) {
			*err = "Enable must be 0 or 1";
			return -1;
		}
		if ((v = kv_get(kv, nkv, "SSIDAdvertisementEnabled")) &&
		    strcmp(v, "true") && strcmp(v, "false")) {
			*err = "SSIDAdvertisementEnabled must be true or false";
			return -1;
		}
		/* SSIDIndex 1-4 is 2.4G, 5-8 5G (live G1615). */
		if ((v = kv_get(kv, nkv, "Standard")) &&
		    !in_list(v, (n - 1) / 4 ? std5 : std24)) {
			*err = "Standard is not valid for this SSID's band";
			return -1;
		}
		if ((v = kv_get(kv, nkv, "PWD")) && (strlen(v) > 64 || !no_ctrl(v))) {
			*err = "PWD must be at most 64 printable characters";
			return -1;
		}
		return 0;
	}
	if (!strcmp(cmd, "SET_FU_RADIO_INFO")) {
		if (kv_only(kv, nkv, radio_keys,
			    "unknown field (allowed: RadioType Enable TransmitPower Standard FrequencyWidth Channel)",
			    err))
			return -1;
		if (!rt || (strcmp(rt, "ALL") && strcmp(rt, "2.4G") && strcmp(rt, "5G"))) {
			*err = "RadioType must be ALL, 2.4G or 5G";
			return -1;
		}
		if (nkv < 2) {
			*err = "nothing to set";
			return -1;
		}
		/* handler 0x24120: with ALL only Enable and TransmitPower apply. */
		if (!strcmp(rt, "ALL") && (kv_get(kv, nkv, "Standard") ||
		    kv_get(kv, nkv, "FrequencyWidth") || kv_get(kv, nkv, "Channel"))) {
			*err = "RadioType ALL takes only Enable and TransmitPower";
			return -1;
		}
		if ((v = kv_get(kv, nkv, "Enable")) && strcmp(v, "0") && strcmp(v, "1")) {
			*err = "Enable must be 0 or 1";
			return -1;
		}
		if ((v = kv_get(kv, nkv, "TransmitPower")) && !in_list(v, power)) {
			*err = "TransmitPower must be 100, 80, 60, 40 or 20";
			return -1;
		}
		if ((v = kv_get(kv, nkv, "Standard")) &&
		    !in_list(v, strcmp(rt, "5G") ? std24 : std5)) {
			*err = "Standard is not valid for this band";
			return -1;
		}
		if ((v = kv_get(kv, nkv, "FrequencyWidth")) && !in_list(v, widths)) {
			*err = "FrequencyWidth must be 20M, 40M, Auto20M40M, 80M, Auto20M40M80M, 160M or Auto20M40M80M160M";
			return -1;
		}
		/* The G2715V6 does not refuse 160M on 2.4G itself. */
		if (v && strcmp(rt, "5G") && strcmp(v, "20M") && strcmp(v, "40M") &&
		    strcmp(v, "Auto20M40M")) {
			*err = "FrequencyWidth on 2.4G must be 20M, 40M or Auto20M40M";
			return -1;
		}
		if ((v = kv_get(kv, nkv, "Channel")) && !canon_num(v, 3)) {
			*err = "Channel must be a number (0 = auto)";
			return -1;
		}
		return 0;
	}
	if (!strcmp(cmd, "SET_FU_WIFI_TIMER")) {
		if (kv_only(kv, nkv, timer_keys,
			    "unknown field (allowed: StartTime EndTime Enable ControlCycle)", err))
			return -1;
		if (!hhmm_ok(kv_get(kv, nkv, "StartTime")) || !hhmm_ok(kv_get(kv, nkv, "EndTime"))) {
			*err = "StartTime and EndTime must be H:MM (UTC, up to 24:00)";
			return -1;
		}
		v = kv_get(kv, nkv, "Enable");
		if (!v || (strcmp(v, "0") && strcmp(v, "1"))) {
			*err = "Enable must be 0 or 1";
			return -1;
		}
		if ((v = kv_get(kv, nkv, "ControlCycle")) && !cycle_ok(v)) {
			*err = "ControlCycle must be Day or a list of 1-7";
			return -1;
		}
		return 0;
	}
	if (!strcmp(cmd, "SET_FU_LOCKNET_INFO")) {
		/* Without either of them the stock mf_mqtt crashes (0x21f84). */
		if (kv_only(kv, nkv, lock_keys, "unknown field (allowed: LockStatus LockReason)", err))
			return -1;
		if (!canon_num(kv_get(kv, nkv, "LockStatus"), 10) ||
		    !canon_num(kv_get(kv, nkv, "LockReason"), 10)) {
			*err = "LockStatus and LockReason are both required, as decimal numbers";
			return -1;
		}
		return 0;
	}
	if (!strcmp(cmd, "SET_FU_GUEST_SSID")) {
		if (kv_only(kv, nkv, guest_keys,
			    "unknown field (allowed: RadioType Duration SSID ENCRYPT Enable PWD)", err))
			return -1;
		/* Without RadioType the handler 0x264c4 does nothing and answers 0. */
		if (!rt || (strcmp(rt, "ALL") && strcmp(rt, "2.4G") && strcmp(rt, "5G"))) {
			*err = "RadioType must be ALL, 2.4G or 5G";
			return -1;
		}
		v = kv_get(kv, nkv, "Duration");
		if (!canon_num(v, 4) || strtol(v, NULL, 10) > 1440) {
			*err = "Duration must be 0..1440";
			return -1;
		}
		if ((v = kv_get(kv, nkv, "SSID")) && ((l = strlen(v)) < 1 || l > 32)) {
			*err = "SSID must be 1..32 bytes";
			return -1;
		}
		if ((v = kv_get(kv, nkv, "ENCRYPT")) && !in_list(v, encrypt)) {
			*err = "ENCRYPT must be 1-5, 9 or 10";
			return -1;
		}
		if ((v = kv_get(kv, nkv, "Enable")) && strcmp(v, "0") && strcmp(v, "1")) {
			*err = "Enable must be 0 or 1";
			return -1;
		}
		/* An empty PWD would be written as an empty PSK. */
		if ((v = kv_get(kv, nkv, "PWD")) && (!*v || strlen(v) > 64 || !no_ctrl(v))) {
			*err = "PWD must be 1..64 printable characters";
			return -1;
		}
		return 0;
	}
	if (rt && !rp_radio_type_norm(rt)) {
		*err = "RadioType must be ALL, 2.4G or 5G";
		return -1;
	}
	return 0;
}

int rp_perf_parse(const uint8_t *b, size_t len, uint32_t *field,
		  const uint8_t **msg, size_t *mlen)
{
	if (!b || len < 10)
		return -1;
	*field = get_be32(b + 6);
	*msg = b + 10;
	*mlen = len - 10;
	return 0;
}

int rp_check_stock_image(const uint8_t *hdr, size_t len, const char *model)
{
	static const uint8_t magic[12] = {
		0x99, 0x99, 0x99, 0x99, 0x44, 0x44, 0x44, 0x44,
		0x55, 0x55, 0x55, 0x55,
	};
	char name[65];

	if (len < 0x240 || memcmp(hdr, magic, sizeof(magic)))
		return -1;
	/* Product string at 0x180, e.g. "ZXHN G1615 UNI V3.0.6P4N2". */
	memcpy(name, hdr + 0x180, 64);
	name[64] = '\0';
	if (strncmp(name, "ZXHN ", 5))
		return -1;
	if (model && *model && !strstr(name, model))
		return -2;
	return 0;
}
