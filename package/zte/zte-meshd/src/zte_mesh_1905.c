/* SPDX-License-Identifier: GPL-2.0-only */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "zte_mesh_1905.h"

/* IEEE 1905.1 Multicast MAC: 01:80:C2:00:00:13 */
static const uint8_t I1905_MCAST_MAC[6] = { 0x01, 0x80, 0xC2, 0x00, 0x00, 0x13 };
/* WFA Multi-AP OUI: 50:6F:9A */
static const uint8_t WFA_MAP_OUI[3] = { 0x50, 0x6F, 0x9A };
/* WFA WSC Vendor Extension ID: 00:37:2A */
static const uint8_t WFA_WSC_OUI[3] = { 0x00, 0x37, 0x2A };
/* ZTE IEEE 1905.1 Vendor OUI (verified from multiapd 0x3af18 -> 00:19:C6) */
static const uint8_t ZTE_1905_OUI[3] = { 0x00, 0x19, 0xC6 };
/* TP-Link IEEE 1905.1 Vendor OUI (verified live from TL-7DR6430 0x0007/0x0009 -> 00:0A:EB) */
static const uint8_t TPLINK_1905_OUI[3] = { 0x00, 0x0A, 0xEB };

static bool is_zero_mac(const uint8_t m[6])
{
	return (m[0] | m[1] | m[2] | m[3] | m[4] | m[5]) == 0;
}

/* ZWRT L2 Onboarding Sub-Protocol over CMDU 0x0004 + ZTE_1905_OUI + "ZML2" */
#define ZML2_SUB_CTRL_ANNOUNCE	0xF1U
#define ZML2_SUB_ONBOARD_REQ	0xF2U
#define ZML2_SUB_ONBOARD_OFFER	0xF3U
#define ZML2_SUB_ONBOARD_ACK	0xF4U
#define ZML2_SUB_ONBOARD_PART	0xF5U
#define ZML2_SUB_NODE_CMD	0xF6U
#define ZML2_FIRST_CHUNK_MAX	1024U
#define ZML2_CONT_CHUNK_MAX	1280U

struct __attribute__((packed)) i1905_cmdu_hdr {
	uint8_t  message_version;
	uint8_t  reserved;
	uint16_t message_type_be;
	uint16_t message_id_be;
	uint8_t  fragment_id;
	uint8_t  flags; /* bit7: last_fragment, bit6: relay_indicator */
};

_Static_assert(sizeof(struct i1905_cmdu_hdr) == 8, "CMDU header must be 8 bytes");

static inline uint16_t rd_be16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static inline uint32_t rd_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline void wr_be16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)v;
}

static inline void wr_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static inline uint64_t rd_be64(const uint8_t *p)
{
	return ((uint64_t)rd_be32(p) << 32) | (uint64_t)rd_be32(p + 4U);
}

static inline void wr_be64(uint8_t *p, uint64_t v)
{
	wr_be32(p, (uint32_t)(v >> 32));
	wr_be32(p + 4U, (uint32_t)v);
}

static void mac_to_colon(const uint8_t m[6], char out[18])
{
	snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x",
		 m[0], m[1], m[2], m[3], m[4], m[5]);
}

static void sanitize_utf8_str(const uint8_t *src, size_t len, char *dst, size_t dst_cap)
{
	size_t o = 0;

	if (dst_cap == 0)
		return;
	for (size_t i = 0; i < len && o + 1 < dst_cap; ) {
		uint8_t c = src[i];
		if (c == 0)
			break;
		if (c == '"' || c == '\\') {
			dst[o++] = '_';
			i++;
		} else if (c >= 0x20 && c <= 0x7e) {
			dst[o++] = (char)c;
			i++;
		} else if ((c & 0xE0U) == 0xC0U && c >= 0xC2U &&
			   i + 1 < len && (src[i + 1] & 0xC0U) == 0x80U) {
			if (o + 2 >= dst_cap) break;
			dst[o++] = (char)src[i++];
			dst[o++] = (char)src[i++];
		} else if ((c & 0xF0U) == 0xE0U && i + 2 < len &&
			   (src[i + 1] & 0xC0U) == 0x80U && (src[i + 2] & 0xC0U) == 0x80U &&
			   !(c == 0xE0U && src[i + 1] < 0xA0U) &&
			   !(c == 0xEDU && src[i + 1] >= 0xA0U)) {
			if (o + 3 >= dst_cap) break;
			dst[o++] = (char)src[i++];
			dst[o++] = (char)src[i++];
			dst[o++] = (char)src[i++];
		} else if ((c & 0xF8U) == 0xF0U && c <= 0xF4U && i + 3 < len &&
			   (src[i + 1] & 0xC0U) == 0x80U && (src[i + 2] & 0xC0U) == 0x80U &&
			   (src[i + 3] & 0xC0U) == 0x80U &&
			   !(c == 0xF0U && src[i + 1] < 0x90U) &&
			   !(c == 0xF4U && src[i + 1] >= 0x90U)) {
			if (o + 4 >= dst_cap) break;
			dst[o++] = (char)src[i++];
			dst[o++] = (char)src[i++];
			dst[o++] = (char)src[i++];
			dst[o++] = (char)src[i++];
		} else {
			i++;
		}
	}
	while (o > 0 && dst[o - 1] == ' ')
		o--;
	dst[o] = '\0';
}

/*
 * RFC 3629 UTF-8 JSON payload sanitizer for raw OEM JSON documents (DEF-07):
 * Preserves valid JSON structure and valid UTF-8 sequences, stops at NUL,
 * and replaces invalid / GBK bytes or raw control chars with safe ASCII '?' / ' '.
 */
static bool store_sanitized_json_utf8(const uint8_t *src, size_t len,
				      char *dst, size_t dst_cap)
{
	static char tmp[I1905_MAX_CMDU_LEN];
	size_t cap = (dst_cap <= sizeof(tmp)) ? dst_cap : sizeof(tmp);
	size_t o = 0, i = 0;
	bool complete = true;

	if (!dst || dst_cap == 0U)
		return false;
	while (i < len) {
		uint8_t c = src[i];
		if (c == 0U)
			break;
		if (o + 1U >= cap) {
			complete = false;
			break;
		}
		if (c == '\t' || c == '\n' || c == '\r' || c < 0x20U || c == 0x7FU) {
			tmp[o++] = ' ';
			i++;
		} else if (c < 0x80U) {
			tmp[o++] = (char)c;
			i++;
		} else if (c >= 0xC2U && c <= 0xDFU && i + 1U < len &&
			   (src[i + 1U] & 0xC0U) == 0x80U) {
			if (o + 2U >= cap) { complete = false; break; }
			tmp[o++] = (char)src[i++];
			tmp[o++] = (char)src[i++];
		} else if ((c & 0xF0U) == 0xE0U && i + 2U < len &&
			   (src[i + 1U] & 0xC0U) == 0x80U &&
			   (src[i + 2U] & 0xC0U) == 0x80U &&
			   !(c == 0xE0U && src[i + 1U] < 0xA0U) &&
			   !(c == 0xEDU && src[i + 1U] >= 0xA0U)) {
			if (o + 3U >= cap) { complete = false; break; }
			tmp[o++] = (char)src[i++];
			tmp[o++] = (char)src[i++];
			tmp[o++] = (char)src[i++];
		} else if (c >= 0xF0U && c <= 0xF4U && i + 3U < len &&
			   (src[i + 1U] & 0xC0U) == 0x80U &&
			   (src[i + 2U] & 0xC0U) == 0x80U &&
			   (src[i + 3U] & 0xC0U) == 0x80U &&
			   !(c == 0xF0U && src[i + 1U] < 0x90U) &&
			   !(c == 0xF4U && src[i + 1U] >= 0x90U)) {
			if (o + 4U >= cap) { complete = false; break; }
			tmp[o++] = (char)src[i++];
			tmp[o++] = (char)src[i++];
			tmp[o++] = (char)src[i++];
			tmp[o++] = (char)src[i++];
		} else {
			/* Guard GBK 2nd byte 0x5C ('\\') from escaping closing JSON quote (P5-008/009) */
			tmp[o++] = '?';
			if (c >= 0x81U && c <= 0xFEU && i + 1U < len && src[i + 1U] == '\\')
				i += 2U;
			else
				i++;
		}
	}
	tmp[o] = '\0';
	/* Never clobber a previously valid JSON snapshot with a truncated prefix (PH-01) */
	if (complete || dst[0] == '\0')
		memcpy(dst, tmp, o + 1U);
	return complete;
}

/*
 * Lossless UTF-8 JSON string escaper for SSIDs & WPA passphrases (S1-PRE-07, D4-068):
 * Preserves multi-byte UTF-8 (Chinese SSIDs), spaces, quotes (\"), and backslashes (\\).
 */
static void json_escape_utf8_str(const uint8_t *src, size_t len, char *dst, size_t dst_cap)
{
	size_t o = 0;

	if (dst_cap == 0)
		return;
	for (size_t i = 0; i < len && o + 1U < dst_cap; ) {
		uint8_t c = src[i];
		if (c == 0)
			break;
		if (c == '"' || c == '\\') {
			if (o + 2U >= dst_cap)
				break;
			dst[o++] = '\\';
			dst[o++] = (char)c;
			i++;
		} else if (c >= 0x20U && c <= 0x7eU) {
			dst[o++] = (char)c;
			i++;
		} else if ((c & 0xE0U) == 0xC0U && i + 1U < len &&
			   (src[i + 1U] & 0xC0U) == 0x80U) {
			if (o + 2U >= dst_cap)
				break;
			dst[o++] = (char)src[i++];
			dst[o++] = (char)src[i++];
		} else if ((c & 0xF0U) == 0xE0U && i + 2U < len &&
			   (src[i + 1U] & 0xC0U) == 0x80U &&
			   (src[i + 2U] & 0xC0U) == 0x80U) {
			if (o + 3U >= dst_cap)
				break;
			dst[o++] = (char)src[i++];
			dst[o++] = (char)src[i++];
			dst[o++] = (char)src[i++];
		} else if ((c & 0xF8U) == 0xF0U && i + 3U < len &&
			   (src[i + 1U] & 0xC0U) == 0x80U &&
			   (src[i + 2U] & 0xC0U) == 0x80U &&
			   (src[i + 3U] & 0xC0U) == 0x80U) {
			if (o + 4U >= dst_cap)
				break;
			dst[o++] = (char)src[i++];
			dst[o++] = (char)src[i++];
			dst[o++] = (char)src[i++];
			dst[o++] = (char)src[i++];
		} else {
			i++;
		}
	}
	dst[o] = '\0';
}

static void sanitize_json_str(const uint8_t *src, size_t len, char *dst, size_t dst_cap)
{
	size_t o = 0;

	if (dst_cap == 0)
		return;
	for (size_t i = 0; i < len && o + 1 < dst_cap; i++) {
		uint8_t c = src[i];
		if (c == 0)
			break;
		if (c == '"' || c == '\\') {
			if (o + 2 >= dst_cap)
				break;
			dst[o++] = '_';
		} else if (c >= 0x20 && c <= 0x7e) {
			dst[o++] = (char)c;
		}
	}
	dst[o] = '\0';
}

static const char *lookup_exact_oui(uint32_t oui)
{
	switch (oui) {
	case 0x0019C6U: case 0x001E73U: case 0x002293U: case 0x38D82FU:
	case 0x74A78EU: case 0x8C79F5U: case 0xC492D9U: case 0xC864C7U:
	case 0xD476EAU: case 0xD4B709U: case 0xE47726U: case 0xF8DF15U:
		return "ZTE";
	case 0x00E0FCU: case 0x488EEFU: case 0x707BE8U: case 0x88F872U:
	case 0xC8D15EU:
		return "Huawei";
	case 0x04CF8CU: case 0x185936U: case 0x286C07U: case 0x28D127U:
	case 0x34CE00U: case 0x4C49E3U: case 0x50642BU: case 0x50EC50U:
	case 0x584498U: case 0x640980U: case 0x6490C1U: case 0x64CC2EU:
	case 0x7811DCU: case 0x88C397U: case 0x8CBEBEU: case 0x9C9D7EU:
	case 0xA439B3U: case 0xC40BCBU: case 0xD4619DU: case 0xD4970BU:
	case 0xEC4118U: case 0xF0B429U: case 0xF48B32U:
		return "Xiaomi";
	case 0x001D0FU: case 0x14EBB6U: case 0x1C3BF3U: case 0x246968U:
	case 0x30B5C2U: case 0x3460F9U: case 0x40ED00U: case 0x50C7BFU:
	case 0x54AF97U: case 0x5C628BU: case 0x5CA6E6U: case 0x60A4B7U:
	case 0x6C5AB0U: case 0x74DA88U: case 0x788CB5U: case 0x80EA07U:
	case 0x98DAC4U: case 0x9C4782U: case 0xA8574EU: case 0xB09575U:
	case 0xC006C3U: case 0xC0C9E3U: case 0xD80D17U: case 0xE848B8U:
	case 0xEC086BU: case 0xF4F26DU:
		return "TP-Link";
	case 0x04D4C4U: case 0x2CFDA1U: case 0xF02F74U:
		return "ASUS";
	case 0x3891D5U: case 0x70F96DU:
		return "H3C";
	case 0x000C43U: case 0x000CE7U:
		return "MediaTek";
	case 0x00037FU: case 0x8C8580U:
		return "Qualcomm";
	case 0x001018U: case 0x00904CU:
		return "Broadcom";
	case 0x00E04CU:
		return "Realtek";
	case 0x00146CU: case 0x28C68EU: case 0xA040A0U:
		return "Netgear";
	case 0x0014BFU: case 0xC05627U:
		return "Linksys";
	case 0x00055DU: case 0x28107BU: case 0xA0AB1BU:
		return "D-Link";
	case 0x00193AU: case 0x6854FDU:
		return "Nokia";
	default:
		return NULL;
	}
}

const char *i1905_classify_oui_vendor(const uint8_t mac[6])
{
	uint32_t oui = ((uint32_t)mac[0] << 16) | ((uint32_t)mac[1] << 8) | mac[2];
	const char *v = lookup_exact_oui(oui);

	if (v)
		return v;

	/*
	 * Strip locally-administered bit (0x02) and Realtek/QCA VAP low-nibble flips
	 * (e.g. TP-Link TL-7DR6430 A8:57:4E -> AA:57:4E / AE:57:4E / A2:57:4E, S1-PRE-08)
	 */
	if (mac[0] & 0x02U) {
		uint32_t base_oui = ((uint32_t)(mac[0] & ~0x02U) << 16) |
				    ((uint32_t)mac[1] << 8) | mac[2];
		v = lookup_exact_oui(base_oui);
		if (v)
			return v;
		uint32_t rtk_oui = (((uint32_t)((mac[0] & 0xF0U) | 0x08U)) << 16) |
				   ((uint32_t)mac[1] << 8) | mac[2];
		v = lookup_exact_oui(rtk_oui);
		if (v)
			return v;
		return "Local/ZWRT";
	}
	return "Generic-1905";
}

void i1905_init(struct i1905_ctx *ctx, const uint8_t al_mac[6],
		i1905_tx_fn tx_cb, i1905_event_fn ev_cb, void *cb_priv)
{
	uint8_t rnd[2] = { 0x10, 0x00 };

	memset(ctx, 0, sizeof(*ctx));
	memcpy(ctx->al_mac, al_mac, 6);
	snprintf(ctx->hostname, sizeof(ctx->hostname), "ZWRT");
	snprintf(ctx->model, sizeof(ctx->model), "ZXHN G7615AV5");
	snprintf(ctx->market_sign, sizeof(ctx->market_sign), "8000");
	ctx->beacon_int_ms = 100;
	ctx->uplink_speed_mbps = 1000U;
	ctx->ieee80211k = true;
	ctx->ieee80211v = true;
	ctx->smart_connect = true;
	ctx->band_steer = true;
	ctx->roam_rssi_2g = -78;
	ctx->roam_rssi_5g = -74;
	ctx->mlo_enable = true;
	ctx->local_led_on = true;
	ctx->agent_metric_sta_link = true;
	ctx->agent_metric_sta_traffic = true;
	ctx->last_disc_mono = -100;
	(void)zm_csprng(rnd, sizeof(rnd));
	ctx->next_mid = (uint16_t)(0x4000U | (rd_be16(rnd) & 0x3fffU));
	ctx->tx_cb = tx_cb;
	ctx->ev_cb = ev_cb;
	ctx->cb_priv = cb_priv;
}

void i1905_set_enrolled_macs(struct i1905_ctx *ctx,
			     const uint8_t (*macs)[6], uint8_t count)
{
	if (!ctx)
		return;
	if (count > I1905_MAX_PEERS)
		count = I1905_MAX_PEERS;
	ctx->enrolled_count = count;
	if (count > 0 && macs)
		memcpy(ctx->enrolled_macs, macs, (size_t)count * 6U);

	for (unsigned int i = 0; i < I1905_MAX_PEERS; i++) {
		if (ctx->peers[i].used && i1905_is_mac_enrolled(ctx, ctx->peers[i].al_mac))
			ctx->peers[i].is_enrolled = true;
	}
}

bool i1905_is_mac_enrolled(const struct i1905_ctx *ctx, const uint8_t mac[6])
{
	if (!ctx || !mac)
		return false;
	for (uint8_t i = 0; i < ctx->enrolled_count && i < I1905_MAX_PEERS; i++) {
		if (memcmp(ctx->enrolled_macs[i], mac, 6) == 0)
			return true;
	}
	return false;
}

static bool i1905_is_tp_enrolled(const struct i1905_ctx *ctx, const uint8_t mac[6])
{
	if (!ctx || !mac)
		return false;
	for (uint8_t i = 0; i < ctx->tp_enrolled_count && i < I1905_MAX_PEERS; i++) {
		if (memcmp(ctx->tp_enrolled_macs[i], mac, 6) == 0)
			return true;
	}
	return false;
}

void i1905_set_tp_enrolled_macs(struct i1905_ctx *ctx,
				const uint8_t (*macs)[6], uint8_t count)
{
	if (!ctx)
		return;
	if (count > I1905_MAX_PEERS)
		count = I1905_MAX_PEERS;
	ctx->tp_enrolled_count = count;
	if (count > 0 && macs)
		memcpy(ctx->tp_enrolled_macs, macs, (size_t)count * 6U);

	for (unsigned int i = 0; i < I1905_MAX_PEERS; i++) {
		if (ctx->peers[i].used && i1905_is_tp_enrolled(ctx, ctx->peers[i].al_mac)) {
			ctx->peers[i].is_enrolled = true;
			ctx->peers[i].is_tplink_ez = true;
			if (ctx->peers[i].vendor[0] == '\0' ||
			    strcmp(ctx->peers[i].vendor, "Generic-1905") == 0)
				snprintf(ctx->peers[i].vendor, sizeof(ctx->peers[i].vendor), "TP-Link");
		}
	}
}

void i1905_set_tp_token_cands(struct i1905_ctx *ctx,
			      const char (*cands)[33], uint8_t count)
{
	if (!ctx)
		return;
	if (count > 6U)
		count = 6U;
	bool changed = (ctx->tp_token_cand_cnt != count);
	if (!changed && count > 0U && cands) {
		for (uint8_t i = 0; i < count; i++) {
			if (strncmp(ctx->tp_token_cands[i], cands[i], 33U) != 0) {
				changed = true;
				break;
			}
		}
	}
	ctx->tp_token_cand_cnt = count;
	memset(ctx->tp_token_cands, 0, sizeof(ctx->tp_token_cands));
	if (count > 0U && cands) {
		for (uint8_t i = 0; i < count; i++)
			snprintf(ctx->tp_token_cands[i], sizeof(ctx->tp_token_cands[i]),
				 "%.*s", 32, cands[i]);
	}
	if (changed) {
		ctx->tp_pmk_valid = false;
		for (unsigned int i = 0; i < I1905_MAX_PEERS; i++) {
			if (ctx->peers[i].used && !ctx->peers[i].tp_pw_ready)
				ctx->peers[i].tp_pmk_locked = false;
		}
	}
}

static void enroll_mac_runtime(struct i1905_ctx *ctx, struct i1905_peer *peer,
			       const uint8_t mac[6], const char *rx_ifname)
{
	if (peer)
		peer->is_enrolled = true;
	if (!i1905_is_mac_enrolled(ctx, mac) && ctx->enrolled_count < I1905_MAX_PEERS) {
		memcpy(ctx->enrolled_macs[ctx->enrolled_count++], mac, 6);
	}
	if (ctx->ev_cb) {
		char jbuf[192];
		snprintf(jbuf, sizeof(jbuf),
			 "{\"vendor\":\"%.*s\",\"model\":\"%.*s\"}",
			 48, (peer && peer->vendor[0]) ? peer->vendor : i1905_classify_oui_vendor(mac),
			 48, (peer && peer->model[0]) ? peer->model : "IEEE 1905.1 Agent");
		ctx->ev_cb(ctx->cb_priv, "wsc_peer_enrolled", mac, rx_ifname, jbuf);
	}
}

/* Emit sanitized handshake telemetry when diag_until_mono is active (S1-PRE-15) */
static void emit_diag_event(struct i1905_ctx *ctx, int64_t now_mono,
			    const uint8_t src_mac[6], const char *rx_ifname,
			    const char *stage, const char *detail)
{
	char jbuf[256];

	if (!ctx || !ctx->ev_cb || now_mono >= ctx->diag_until_mono)
		return;
	snprintf(jbuf, sizeof(jbuf),
		 "{\"stage\":\"%.*s\",\"detail\":\"%.*s\"}",
		 32, stage ? stage : "1905",
		 160, detail ? detail : "");
	ctx->ev_cb(ctx->cb_priv, "oem_diag", src_mac, rx_ifname, jbuf);
}

/* Append a standard IEEE 1905.1 TLV [1B type][2B BE len][value] */
static bool tlv_put(uint8_t *buf, size_t cap, size_t *off,
		    uint8_t type, const void *val, uint16_t len)
{
	if (*off + 3U + len > cap)
		return false;
	buf[*off] = type;
	wr_be16(buf + *off + 1U, len);
	if (len > 0 && val)
		memcpy(buf + *off + 3U, val, len);
	*off += 3U + len;
	return true;
}

/*
 * E6-011..018 Counter-Proved ZTE OEM Extension Gate:
 * - Never emit ZTE 00:19:C6 TLVs in PROTO_MODE_EASYMESH_STD.
 * - On multicast (peer == NULL: 0x0000/0x0007/0x000A), keep 00:19:C6 in
 *   ZWRT_HYBRID / ZTE_OEM_1905 so ZTE stock multiapd discovers ZWRT.
 * - On unicast (peer != NULL), emit 00:19:C6 ONLY when the peer positively
 *   presented ZTE OUI or 00:19:C6 (peer->is_zte_oem || vendor=="ZTE"),
 *   keeping all Generic-1905 & third-party EasyMesh unicast CMDUs 100% pure WFA.
 */
static bool peer_wants_zte_oem_ext(const struct i1905_ctx *ctx,
				   const struct i1905_peer *peer)
{
	if (!ctx || ctx->proto_mode == PROTO_MODE_EASYMESH_STD)
		return false;
	if (!peer)
		return true;
	if (peer->is_tplink_ez || peer->is_zwrt)
		return false;
	if (ctx->proto_mode == PROTO_MODE_ZTE_OEM_1905)
		return peer->map_profile == 0U || peer->is_zte_oem ||
		       strcmp(peer->vendor, "ZTE") == 0;
	return peer->is_zte_oem || strcmp(peer->vendor, "ZTE") == 0;
}

static bool tlv_put_zte_dev_iden_ext_peer(const struct i1905_ctx *ctx,
					  const struct i1905_peer *peer,
					  uint8_t *buf, size_t cap, size_t *off)
{
	if (!peer_wants_zte_oem_ext(ctx, peer))
		return true;

	uint8_t vbuf[256];
	size_t voff = 0;
	const char *model = ctx->model[0] ? ctx->model : "ZXSLC SR1010";
	const char *msign = ctx->market_sign[0] ? ctx->market_sign : "8000";
	size_t mlen = strlen(model);
	size_t slen = strlen(msign);

	if (mlen > 48)
		mlen = 48;
	if (slen > 15)
		slen = 15;

	/* 6B ZTE Vendor Header */
	memcpy(vbuf, ZTE_1905_OUI, 3);
	vbuf[3] = 0x02U;
	vbuf[4] = 0x00U;
	vbuf[5] = 0x09U;
	voff = 6U;

	/* Sub-TLV 0x40 (VonderDevIdenExt) */
	size_t sub40_hdr = voff;
	vbuf[voff++] = 0x40U;
	voff += 2U; /* reserve 2B BE sub-length */
	size_t sub40_start = voff;

	memset(vbuf + voff, 0, 128U);
	snprintf((char *)(vbuf + voff), 64U, "ZWRT%02X%02X%02X%02X%02X%02X",
		 ctx->al_mac[0], ctx->al_mac[1], ctx->al_mac[2],
		 ctx->al_mac[3], ctx->al_mac[4], ctx->al_mac[5]);
	voff += 128U;

	vbuf[voff++] = 0x00U; /* str[0]: "" */
	vbuf[voff++] = (uint8_t)mlen;
	memcpy(vbuf + voff, model, mlen);
	voff += mlen;
	vbuf[voff++] = 3U; /* str[2]: "ZTE" */
	memcpy(vbuf + voff, "ZTE", 3U);
	voff += 3U;
	vbuf[voff++] = (uint8_t)slen;
	memcpy(vbuf + voff, msign, slen);
	voff += slen;
	vbuf[voff++] = 0x00U; /* str[4]: "" */
	wr_be32(vbuf + voff, 0x00000080U);
	voff += 4U;

	wr_be16(vbuf + sub40_hdr + 1U, (uint16_t)(voff - sub40_start));

	/* Sub-TLV 0x41 (DeviceVersion) */
	vbuf[voff++] = 0x41U;
	wr_be16(vbuf + voff, 3U);
	voff += 2U;
	vbuf[voff++] = 0x03U;
	vbuf[voff++] = 0x03U;
	vbuf[voff++] = 0x03U;

	return tlv_put(buf, cap, off, TLV_VENDOR_SPECIFIC, vbuf, (uint16_t)voff);
}

static bool tlv_put_zte_dev_iden_ext(const struct i1905_ctx *ctx,
				     uint8_t *buf, size_t cap, size_t *off)
{
	return tlv_put_zte_dev_iden_ext_peer(ctx, NULL, buf, cap, off);
}

static bool tlv_put_map_profile_peer(const struct i1905_ctx *ctx,
				     const struct i1905_peer *peer,
				     uint8_t *buf, size_t cap, size_t *off)
{
	/*
	 * E6-019 / E6-113 Counter-Proof Fix: TLV 0xB3 declares THIS node's supported
	 * WFA Multi-AP Profile (Profile-2 = 0x02). Never downgrade to 0x01 merely
	 * because the peer's MAC has a ZTE OUI (ZWRT routers themselves use ZTE OUIs!),
	 * unless the user explicitly selected legacy-only PROTO_MODE_ZTE_OEM_1905.
	 */
	(void)peer;
	uint8_t prof = (ctx && ctx->proto_mode == PROTO_MODE_ZTE_OEM_1905) ? 0x01U : 0x02U;
	return tlv_put(buf, cap, off, TLV_MAP_PROFILE, &prof, 1U);
}

static bool tlv_put_r2_vlan_policy(const struct i1905_ctx *ctx,
				   uint8_t *buf, size_t cap, size_t *off)
{
	/* E6-028 Counter-Proof: Never emit 0xB5/0xB6 on flat untagged br-lan (primary_vid==0) */
	if (!ctx || ctx->primary_vid == 0U || ctx->primary_vid > 4094U)
		return true;

	uint8_t d8021q[3];
	wr_be16(d8021q, ctx->primary_vid);
	d8021q[2] = 0x00U; /* Default PCP = 0 */
	if (!tlv_put(buf, cap, off, TLV_MAP_DEFAULT_8021Q_SETTINGS, d8021q, sizeof(d8021q)))
		return false;

	if (ctx->guest_vid > 1U && ctx->guest_vid <= 4094U) {
		uint8_t tsp[264];
		size_t toff = 1U;
		uint8_t n_ssids = 0U;
		for (uint8_t i = 0; i < ctx->bss_count && i < I1905_MAX_BSS_SLOTS; i++) {
			if (!ctx->bss[i].enabled || ctx->bss[i].ssid[0] == '\0')
				continue;
			uint8_t sl = (uint8_t)strlen(ctx->bss[i].ssid);
			if (toff + 1U + sl + 2U > sizeof(tsp))
				break;
			bool is_guest = (!ctx->bss[i].is_backhaul && i >= 2U &&
					 strcasestr(ctx->bss[i].ssid, "guest") != NULL);
			tsp[toff++] = sl;
			memcpy(tsp + toff, ctx->bss[i].ssid, sl);
			toff += sl;
			wr_be16(tsp + toff, is_guest ? ctx->guest_vid : ctx->primary_vid);
			toff += 2U;
			n_ssids++;
		}
		tsp[0] = n_ssids;
		if (n_ssids > 0U &&
		    !tlv_put(buf, cap, off, TLV_MAP_TRAFFIC_SEP_POLICY, tsp, (uint16_t)toff))
			return false;
	}
	return true;
}

static bool tlv_put_tplink_sub(uint8_t *buf, size_t cap, size_t *off,
			       uint8_t sub, const void *val, uint16_t len)
{
	size_t tlv_val_len = 6U + (size_t)len;
	if (tlv_val_len > 0xffffU || *off + 3U + tlv_val_len > cap)
		return false;
	buf[*off] = TLV_VENDOR_SPECIFIC;
	wr_be16(buf + *off + 1U, (uint16_t)tlv_val_len);
	memcpy(buf + *off + 3U, TPLINK_1905_OUI, 3);
	buf[*off + 6U] = sub;
	wr_be16(buf + *off + 7U, len);
	if (len > 0U && val)
		memcpy(buf + *off + 9U, val, len);
	*off += 3U + tlv_val_len;
	return true;
}

static void build_tplink_identity_token(const struct i1905_ctx *ctx,
					const char *ssid_opt,
					uint8_t tok_out[32])
{
	const char *ssid = (ssid_opt && ssid_opt[0] != '\0') ? ssid_opt : NULL;
	if (!ssid && ctx->tp_token_ssid[0] != '\0')
		ssid = ctx->tp_token_ssid;
	if (!ssid) {
		for (uint8_t i = 0; i < ctx->bss_count && i < I1905_MAX_BSS_SLOTS; i++) {
			if (ctx->bss[i].enabled && !ctx->bss[i].is_backhaul &&
			    ctx->bss[i].ssid[0] != '\0') {
				ssid = ctx->bss[i].ssid;
				break;
			}
		}
		if (!ssid) {
			for (uint8_t i = 0; i < ctx->bss_count && i < I1905_MAX_BSS_SLOTS; i++) {
				if (ctx->bss[i].enabled && ctx->bss[i].ssid[0] != '\0') {
					ssid = ctx->bss[i].ssid;
					break;
				}
			}
		}
		if (!ssid)
			ssid = "ZWRT";
	}
	uint8_t seed[64];
	size_t slen = strlen(ssid);
	if (slen > 32U)
		slen = 32U;
	memcpy(seed, "ZWRT-TP-TOKEN!", 14U);
	memcpy(seed + 14U, ctx->al_mac, 6U);
	memcpy(seed + 20U, ssid, slen);
	zm_sha256(seed, 20U + slen, tok_out);
	zm_memzero_explicit(seed, sizeof(seed));
}

static void build_tplink_ctrl_mesh_id(const struct i1905_ctx *ctx, uint8_t out[9])
{
	char id_s[16];
	out[0] = 0x01U; /* CAP / Controller mesh_id tag */
	snprintf(id_s, sizeof(id_s), "ZWRT%02X%02X", ctx->al_mac[4], ctx->al_mac[5]);
	memcpy(out + 1U, id_s, 8U);
}

static bool tlv_put_tplink_common_tail(const struct i1905_ctx *ctx,
				       uint8_t *buf, size_t cap, size_t *off)
{
	uint8_t mid_buf[9];
	uint8_t b_one = 0x01U;
	build_tplink_ctrl_mesh_id(ctx, mid_buf);
	return tlv_put_tplink_sub(buf, cap, off, 0x01U, mid_buf, 9U) &&
	       tlv_put_tplink_sub(buf, cap, off, 0xA8U, &b_one, 1U) &&
	       tlv_put_tplink_sub(buf, cap, off, 0x68U, ctx->al_mac, 6U);
}

static void parse_tplink_vendor_tlv(struct i1905_peer *peer, const uint8_t *v, size_t l)
{
	if (!peer || l < 6U || memcmp(v, TPLINK_1905_OUI, 3) != 0)
		return;
	if (!peer->is_zwrt) {
		peer->is_tplink_ez = true;
		peer->is_zte_oem = false;
		snprintf(peer->vendor, sizeof(peer->vendor), "TP-Link");
	}
	uint8_t sub = v[3];
	uint16_t sl = rd_be16(v + 4U);
	if (6U + sl > l)
		return;
	const uint8_t *sv = v + 6U;
	if (sub == 0x93U && sl > 0U) {
		char m_cand[68] = { 0 };
		sanitize_utf8_str(sv, sl, m_cand, sizeof(m_cand));
		if (m_cand[0])
			snprintf(peer->model, sizeof(peer->model), "%s", m_cand);
	}
}

static void parse_zte_vendor_tlv(struct i1905_peer *peer, const uint8_t *v, size_t l)
{
	if (!peer || l < 6U || memcmp(v, ZTE_1905_OUI, 3) != 0 || v[3] != 0x02U)
		return;

	if (!peer->is_zwrt)
		peer->is_zte_oem = true;
	if (strcmp(peer->vendor, "Generic-1905") == 0 || peer->vendor[0] == '\0')
		snprintf(peer->vendor, sizeof(peer->vendor), "ZTE");

	size_t s = 6U;
	while (s + 3U <= l) {
		uint8_t st = v[s];
		uint16_t sl = rd_be16(v + s + 1U);
		if (s + 3U + sl > l)
			break;
		const uint8_t *sv = v + s + 3U;
		if (st == 0x40U && sl > 130U) {
			if (memcmp(sv, "ZWRT", 4) == 0) {
				peer->is_zwrt = true;
				peer->is_zte_oem = false;
				snprintf(peer->vendor, sizeof(peer->vendor), "ZWRT");
			}
			if (sv[64] != 0) {
				char pname[68] = { 0 };
				sanitize_utf8_str(sv + 64U, 64U, pname, sizeof(pname));
				if (pname[0])
					snprintf(peer->product_name, sizeof(peer->product_name), "%s", pname);
			}
			size_t q = 128U;
			char s1[68] = { 0 }, s2[68] = { 0 };
			for (unsigned int idx = 0; idx < 4U && q < sl; idx++) {
				uint8_t n = sv[q++];
				if (q + n > sl)
					break;
				if (idx == 1U && n > 0U)
					sanitize_json_str(sv + q, n, s1, sizeof(s1));
				else if (idx == 2U && n > 0U)
					sanitize_json_str(sv + q, n, s2, sizeof(s2));
				q += n;
			}
			const char *m_cand = NULL;
			if (strcasecmp(s1, "ZTE") == 0) {
				snprintf(peer->vendor, sizeof(peer->vendor), "ZTE");
				if (s2[0])
					m_cand = s2;
			} else if (strcasecmp(s2, "ZTE") == 0) {
				snprintf(peer->vendor, sizeof(peer->vendor), "ZTE");
				if (s1[0])
					m_cand = s1;
			} else if (s1[0]) {
				m_cand = s1;
			}
			if (m_cand && (peer->model[0] == '\0' ||
				       strcmp(peer->model, "IEEE 1905.1 Device") == 0))
				snprintf(peer->model, sizeof(peer->model), "%s", m_cand);
		} else if (st == 0x21U) {
			if (sl == 7U && (memcmp(sv, peer->al_mac, 6) == 0 ||
					 memcmp(sv, peer->src_mac, 6) == 0))
				peer->light_state = sv[6] ? 1 : 0;
			else if (sl == 1U)
				peer->light_state = sv[0] ? 1 : 0;
		} else if (st == 0x48U && sl >= 1U) {
			peer->light_state = sv[sl - 1U] ? 1 : 0;
		}
		s += 3U + sl;
	}
}

/* Append a WSC attribute [2B BE type][2B BE len][value] */
static bool wsc_put(uint8_t *buf, size_t cap, size_t *off,
		    uint16_t attr, const void *val, uint16_t len)
{
	if (*off + 4U + len > cap)
		return false;
	wr_be16(buf + *off, attr);
	wr_be16(buf + *off + 2U, len);
	if (len > 0 && val)
		memcpy(buf + *off + 4U, val, len);
	*off += 4U + len;
	return true;
}

static bool wsc_put_u8(uint8_t *buf, size_t cap, size_t *off, uint16_t attr, uint8_t v)
{
	return wsc_put(buf, cap, off, attr, &v, 1);
}

static bool wsc_put_be16(uint8_t *buf, size_t cap, size_t *off, uint16_t attr, uint16_t v)
{
	uint8_t b[2];

	wr_be16(b, v);
	return wsc_put(buf, cap, off, attr, b, 2);
}

static uint8_t wsc_peek_msg_type(const uint8_t *wsc, size_t wsc_len)
{
	size_t off = 0;

	while (off + 4U <= wsc_len) {
		uint16_t attr = rd_be16(wsc + off);
		uint16_t alen = rd_be16(wsc + off + 2U);
		if (off + 4U + alen > wsc_len)
			break;
		if (attr == 0x1022U && alen == 1U)
			return wsc[off + 4U];
		off += 4U + alen;
	}
	return 0;
}

/*
 * Fragment-aware CMDU transmitter (D-026, R2-032):
 * Splits TLV stream cleanly on TLV boundaries whenever total > I1905_FRAG_PAYLOAD_MAX,
 * attaching End-of-Message TLV (0x00, 0x0000) to every fragment.
 */
static int send_cmdu_tlvs(struct i1905_ctx *ctx, int ifindex,
			  const uint8_t dst_mac[6], uint16_t mtype,
			  uint16_t mid, bool relay,
			  const uint8_t *tlvs, size_t tlvs_len)
{
	uint8_t frame[1514];
	size_t pos = 0;
	uint8_t fid = 0;
	int out_if = (ifindex > 0) ? ifindex : ctx->default_ifindex;

	if (!ctx->tx_cb)
		return -ENOTCONN;

	do {
		struct i1905_cmdu_hdr *hdr = (struct i1905_cmdu_hdr *)frame;
		size_t chunk = 0;

		while (pos + chunk + 3U <= tlvs_len) {
			uint16_t tlen = rd_be16(tlvs + pos + chunk + 1U);
			size_t step = 3U + (size_t)tlen;
			if (pos + chunk + step > tlvs_len) {
				pos = tlvs_len;
				break;
			}
			if (chunk > 0 && chunk + step > I1905_FRAG_PAYLOAD_MAX)
				break;
			if (chunk == 0 && step > I1905_FRAG_PAYLOAD_MAX)
				return -EMSGSIZE;
			chunk += step;
		}

		bool is_last = (pos + chunk >= tlvs_len);
		hdr->message_version = 0x00;
		hdr->reserved = 0x00;
		wr_be16((uint8_t *)&hdr->message_type_be, mtype);
		wr_be16((uint8_t *)&hdr->message_id_be, mid);
		hdr->fragment_id = fid++;
		hdr->flags = (uint8_t)((is_last ? 0x80U : 0x00U) |
				       (relay ? 0x40U : 0x00U));

		if (chunk > 0)
			memcpy(frame + 8U, tlvs + pos, chunk);
		frame[8U + chunk]     = 0x00;
		frame[8U + chunk + 1] = 0x00;
		frame[8U + chunk + 2] = 0x00;

		size_t wire_len = 8U + chunk + 3U;
		if (wire_len < 46U) {
			memset(frame + wire_len, 0, 46U - wire_len);
			wire_len = 46U;
		}

		int rc = ctx->tx_cb(ctx->cb_priv, out_if, dst_mac, frame, wire_len);
		if (rc < 0)
			return rc;
		pos += chunk;
	} while (pos < tlvs_len);

	return 0;
}

static uint16_t alloc_mid(struct i1905_ctx *ctx)
{
	if (++ctx->next_mid == 0)
		ctx->next_mid = 1;
	return ctx->next_mid;
}

static int tp_send_encrypted_cmdu(struct i1905_ctx *ctx, int ifindex,
				  const uint8_t dst_mac[6], uint16_t mtype,
				  uint16_t mid, bool is_mcast,
				  uint8_t inner_tp_sub,
				  const uint8_t *inner_tlvs,
				  size_t inner_tlvs_len);
static void tp_send_passthrough_ds(struct i1905_ctx *ctx, int ifindex,
				   const uint8_t dst_mac[6],
				   const char *req_id, const char *json);
static void tp_send_wlan_get(struct i1905_ctx *ctx, int ifindex,
			     const struct i1905_peer *peer);
static int tp_send_wireless_config_peer(struct i1905_ctx *ctx,
					struct i1905_peer *peer,
					bool compat_psk, bool bands_only);

/*
 * Unified peer-aware CMDU transmitter (DEF-08):
 * Automatically appends TP-Link EasyMesh tail TLVs (0x01/0xA8/0x68) and wraps
 * in AES-128-CCM (0x59 + 0x58) when pairwise keys are ready, without leaking
 * ZTE 00:19:C6 or Profile 0xB3 TLVs to TP-Link agents.
 */
static int send_cmdu_peer_auto(struct i1905_ctx *ctx,
			       const struct i1905_peer *peer,
			       int ifindex, const uint8_t dst_mac[6],
			       uint16_t mtype, uint16_t mid,
			       uint8_t *tlvs, size_t tlvs_cap, size_t tlvs_len)
{
	int out_if = (ifindex > 0) ? ifindex : ctx->default_ifindex;

	if (peer && peer->is_tplink_ez) {
		if (!tlv_put_tplink_common_tail(ctx, tlvs, tlvs_cap, &tlvs_len))
			return -ENOSPC;
		if (peer->tp_pw_ready)
			return tp_send_encrypted_cmdu(ctx, out_if, dst_mac, mtype,
						      mid, false, 0x00U,
						      tlvs, tlvs_len);
	}
	return send_cmdu_tlvs(ctx, out_if, dst_mac, mtype, mid, false,
			      tlvs_len ? tlvs : NULL, tlvs_len);
}

bool i1905_has_pending_acks(const struct i1905_ctx *ctx)
{
	if (!ctx)
		return false;
	for (unsigned int i = 0; i < I1905_PEND_ACK_SLOTS; i++) {
		if (ctx->pend_acks[i].used)
			return true;
	}
	return false;
}

static void queue_reliable_cmdu(struct i1905_ctx *ctx,
				const struct i1905_peer *peer,
				int ifindex, const uint8_t dst_mac[6],
				uint16_t mtype, uint16_t mid,
				const uint8_t *tlvs, size_t tlvs_len)
{
	int slot_i = -1, oldest_i = 0;
	int64_t oldest_t = INT64_MAX;

	if (!ctx || !dst_mac || (dst_mac[0] & 0x01U) != 0U ||
	    tlvs_len > I1905_PEND_ACK_MAX_LEN ||
	    (peer && peer->is_tplink_ez))
		return;

	for (unsigned int i = 0; i < I1905_PEND_ACK_SLOTS; i++) {
		if (!ctx->pend_acks[i].used) {
			slot_i = (int)i;
			break;
		}
		if (ctx->pend_acks[i].next_tx_mono < oldest_t) {
			oldest_t = ctx->pend_acks[i].next_tx_mono;
			oldest_i = (int)i;
		}
	}
	if (slot_i < 0)
		slot_i = oldest_i;

	struct i1905_pend_ack *pa = &ctx->pend_acks[slot_i];
	pa->used = true;
	pa->ifindex = (ifindex > 0) ? ifindex : ctx->default_ifindex;
	pa->retries = 0U;
	pa->mtype = mtype;
	pa->mid = mid;
	memcpy(pa->dst_mac, dst_mac, 6U);
	pa->next_tx_mono = ctx->last_tick_mono + 1;
	pa->len = tlvs_len;
	if (tlvs_len > 0U && tlvs)
		memcpy(pa->tlvs, tlvs, tlvs_len);
}

static void ack_reliable_cmdu(struct i1905_ctx *ctx, uint16_t rx_mid)
{
	if (!ctx || rx_mid == 0U)
		return;
	for (unsigned int i = 0; i < I1905_PEND_ACK_SLOTS; i++) {
		if (ctx->pend_acks[i].used && ctx->pend_acks[i].mid == rx_mid)
			ctx->pend_acks[i].used = false;
	}
}

static void clear_peer_pending_acks(struct i1905_ctx *ctx, const uint8_t mac1[6],
				    const uint8_t mac2[6])
{
	if (!ctx)
		return;
	for (unsigned int i = 0; i < I1905_PEND_ACK_SLOTS; i++) {
		if (!ctx->pend_acks[i].used)
			continue;
		if ((mac1 && memcmp(ctx->pend_acks[i].dst_mac, mac1, 6U) == 0) ||
		    (mac2 && memcmp(ctx->pend_acks[i].dst_mac, mac2, 6U) == 0))
			ctx->pend_acks[i].used = false;
	}
}

static struct i1905_peer *find_or_alloc_peer(struct i1905_ctx *ctx,
					     const uint8_t al_mac[6],
					     const uint8_t src_mac[6],
					     int rx_ifindex,
					     const char *rx_ifname,
					     int64_t now_mono)
{
	int free_idx = -1, oldest_idx = 0;
	int64_t oldest_ts = INT64_MAX;
	bool same_mac = (memcmp(al_mac, src_mac, 6) == 0);

	if (memcmp(al_mac, ctx->al_mac, 6) == 0)
		return NULL;

	for (unsigned int i = 0; i < I1905_MAX_PEERS; i++) {
		if (ctx->peers[i].used &&
		    memcmp(ctx->peers[i].al_mac, al_mac, 6) == 0) {
			struct i1905_peer *p = &ctx->peers[i];
			/*
			 * E6-072 Counter-Proof: Never let a relayed multicast frame
			 * (src_mac == relay's MAC != al_mac) clobber a direct 1-hop
			 * neighbor's reachable src_mac while last_direct_mono is fresh.
			 */
			if (same_mac || p->last_direct_mono == 0 ||
			    (now_mono - p->last_direct_mono) > 25) {
				memcpy(p->src_mac, src_mac, 6);
				p->rx_ifindex = rx_ifindex;
				if (rx_ifname && rx_ifname[0])
					snprintf(p->rx_ifname, sizeof(p->rx_ifname), "%.*s",
						 (int)(sizeof(p->rx_ifname) - 1U), rx_ifname);
			}
			if (same_mac)
				p->last_direct_mono = now_mono;
			if (i1905_is_mac_enrolled(ctx, al_mac))
				p->is_enrolled = true;
			p->last_seen_mono = now_mono;
			return p;
		}
		if (!ctx->peers[i].used && free_idx < 0) {
			free_idx = (int)i;
		} else if (ctx->peers[i].used && ctx->peers[i].last_seen_mono < oldest_ts) {
			oldest_ts = ctx->peers[i].last_seen_mono;
			oldest_idx = (int)i;
		}
	}

	int idx = (free_idx >= 0) ? free_idx : oldest_idx;
	struct i1905_peer *p = &ctx->peers[idx];
	memset(p, 0, sizeof(*p));
	p->used = true;
	p->is_1905 = true;
	p->hops = same_mac ? 1U : 2U;
	p->light_state = -1;
	memset(p->sta_band, 0xFF, sizeof(p->sta_band));
	for (uint8_t b = 0; b < I1905_MAX_PEER_BSSIDS; b++)
		p->bss_detail[b].band = 0xFFU;
	memcpy(p->al_mac, al_mac, 6);
	memcpy(p->src_mac, src_mac, 6);
	if (same_mac)
		p->last_direct_mono = now_mono;
	p->rx_ifindex = rx_ifindex;
	if (rx_ifname && rx_ifname[0])
		snprintf(p->rx_ifname, sizeof(p->rx_ifname), "%.*s",
			 (int)(sizeof(p->rx_ifname) - 1U), rx_ifname);
	snprintf(p->vendor, sizeof(p->vendor), "%s", i1905_classify_oui_vendor(al_mac));
	p->is_zte_oem = (strcmp(p->vendor, "ZTE") == 0);
	p->is_enrolled = i1905_is_mac_enrolled(ctx, al_mac);
	p->first_seen_mono = now_mono;
	p->last_seen_mono = now_mono;
	return p;
}

static struct i1905_peer *find_peer_by_src_or_al(struct i1905_ctx *ctx,
						 const uint8_t mac[6])
{
	for (unsigned int i = 0; i < I1905_MAX_PEERS; i++) {
		if (!ctx->peers[i].used)
			continue;
		if (memcmp(ctx->peers[i].al_mac, mac, 6) == 0 ||
		    memcmp(ctx->peers[i].src_mac, mac, 6) == 0)
			return &ctx->peers[i];
	}
	return NULL;
}

static void peer_rebind_bss_and_sta_bands(struct i1905_peer *peer)
{
	if (!peer)
		return;
	for (uint8_t b = 0; b < peer->bssid_count && b < I1905_MAX_PEER_BSSIDS; b++) {
		for (uint8_t r = 0; r < peer->radio_count && r < I1905_MAX_RADIOS; r++) {
			if (memcmp(peer->bss_detail[b].ruid, peer->radios[r].ruid, 6) == 0) {
				if (peer->radios[r].band_verified ||
				    peer->bss_detail[b].band == 0xFFU)
					peer->bss_detail[b].band = peer->radios[r].band;
				break;
			}
		}
	}
	for (uint8_t s = 0; s < peer->sta_count && s < I1905_MAX_STAS_PER_PEER; s++) {
		if (is_zero_mac(peer->sta_bssid[s]))
			continue;
		for (uint8_t b = 0; b < peer->bssid_count && b < I1905_MAX_PEER_BSSIDS; b++) {
			if (memcmp(peer->sta_bssid[s], peer->bss_detail[b].bssid, 6) == 0 &&
			    peer->bss_detail[b].band <= 2U) {
				peer->sta_band[s] = peer->bss_detail[b].band;
				break;
			}
		}
	}
}

static uint8_t peer_resolve_bssid_band(const struct i1905_peer *peer,
				       const uint8_t bssid[6])
{
	if (!peer || !bssid)
		return 0xFFU;
	for (uint8_t b = 0; b < peer->bssid_count && b < I1905_MAX_PEER_BSSIDS; b++) {
		if (memcmp(peer->bss_detail[b].bssid, bssid, 6) == 0 &&
		    peer->bss_detail[b].band <= 2U)
			return peer->bss_detail[b].band;
	}
	for (uint8_t r = 0; r < peer->radio_count && r < I1905_MAX_RADIOS; r++) {
		if (memcmp(peer->radios[r].ruid, bssid, 6) == 0)
			return peer->radios[r].band;
	}
	return 0xFFU;
}

static void peer_learn_radio(struct i1905_peer *peer, const uint8_t ruid[6],
			     uint8_t band, bool verified)
{
	if (!peer)
		return;
	for (uint8_t i = 0; i < peer->radio_count; i++) {
		if (memcmp(peer->radios[i].ruid, ruid, 6) == 0) {
			if (verified || !peer->radios[i].band_verified) {
				peer->radios[i].band = band;
				peer->radios[i].band_verified = verified;
				peer_rebind_bss_and_sta_bands(peer);
			}
			return;
		}
	}
	if (peer->radio_count < I1905_MAX_RADIOS) {
		struct i1905_peer_radio *pr = &peer->radios[peer->radio_count++];
		memcpy(pr->ruid, ruid, 6);
		pr->band = band;
		pr->band_verified = verified;
		peer_rebind_bss_and_sta_bands(peer);
	}
}

static void peer_update_sta_metric(struct i1905_peer *peer, const uint8_t sta_mac[6],
				   int8_t rssi_dbm, uint16_t rx_mbps, uint16_t tx_mbps)
{
	if (!peer)
		return;
	for (uint8_t i = 0; i < peer->sta_count; i++) {
		if (memcmp(peer->sta_macs[i], sta_mac, 6) == 0) {
			if (rssi_dbm < 0)
				peer->sta_rssi[i] = rssi_dbm;
			peer->sta_rx_mbps[i] = rx_mbps;
			peer->sta_tx_mbps[i] = tx_mbps;
			return;
		}
	}
	if (peer->sta_count < I1905_MAX_STAS_PER_PEER) {
		uint8_t idx = peer->sta_count++;
		memcpy(peer->sta_macs[idx], sta_mac, 6);
		peer->sta_band[idx] = 0xFFU;
		peer->sta_rssi[idx] = rssi_dbm;
		peer->sta_rx_mbps[idx] = rx_mbps;
		peer->sta_tx_mbps[idx] = tx_mbps;
	}
}

/* ---------------- ZWRT L2 DH-Encrypted Zero-Touch Onboarding ---------------- */

int i1905_send_zwrt_ctrl_announce(struct i1905_ctx *ctx)
{
	uint8_t tlvs[384], vpay[320];
	size_t off = 0, voff = 0;
	char json[256], mac_s[18];

	mac_to_colon(ctx->al_mac, mac_s);
	int jlen = snprintf(json, sizeof(json),
			    "{\"al_mac\":\"%s\",\"hostname\":\"%s\",\"model\":\"%s\","
			    "\"established\":%d,\"tier\":%u,\"wired_ac\":%d}",
			    mac_s, ctx->hostname, ctx->model,
			    ctx->is_established_ctrl ? 1 : 0,
			    (unsigned int)ctx->role_tier,
			    ctx->is_wired_ac ? 1 : 0);
	if (jlen <= 0 || (size_t)jlen >= sizeof(json))
		return -EINVAL;

	memcpy(vpay, ZTE_1905_OUI, 3);
	memcpy(vpay + 3, "ZML2", 4);
	vpay[7] = ZML2_SUB_CTRL_ANNOUNCE;
	wr_be16(vpay + 8, (uint16_t)jlen);
	memcpy(vpay + 10, json, (size_t)jlen);
	voff = 10U + (size_t)jlen;

	if (!tlv_put(tlvs, sizeof(tlvs), &off, TLV_AL_MAC_ADDRESS, ctx->al_mac, 6) ||
	    !tlv_put(tlvs, sizeof(tlvs), &off, TLV_VENDOR_SPECIFIC, vpay, (uint16_t)voff))
		return -ENOSPC;

	/* Set relay=true so intermediate TP-Link map_filter.ko / 1905 bridges forward ZML2 (S1-PRE-10) */
	return send_cmdu_tlvs(ctx, ctx->default_ifindex, I1905_MCAST_MAC,
			      CMDU_VENDOR_SPECIFIC, alloc_mid(ctx), true, tlvs, off);
}

int i1905_send_zwrt_onboard_req(struct i1905_ctx *ctx, const uint8_t dst_mac[6],
				int ifindex, int64_t now_mono)
{
	uint8_t tlvs[512], vpay[420];
	size_t off = 0, voff = 0;
	char meta[160];

	if (!ctx->has_ephemeral_dh || (now_mono - ctx->eph_ts_mono) > 120) {
		if (zm_dh1536_keypair(ctx->eph_priv, ctx->eph_pub) < 0 ||
		    zm_csprng(ctx->eph_nonce, 16) < 0)
			return -EIO;
		ctx->has_ephemeral_dh = true;
		ctx->eph_ts_mono = now_mono;
	}

	int mlen = snprintf(meta, sizeof(meta),
			    "{\"hostname\":\"%s\",\"model\":\"%s\"}",
			    ctx->hostname, ctx->model);
	if (mlen <= 0 || (size_t)mlen >= sizeof(meta))
		return -EINVAL;

	/* Wire: OUI(3) | "ZML2"(4) | 0xF2(1) | al_mac(6) | n1(16) | pke(192) | meta_len(2) | meta */
	memcpy(vpay, ZTE_1905_OUI, 3);
	memcpy(vpay + 3, "ZML2", 4);
	vpay[7] = ZML2_SUB_ONBOARD_REQ;
	memcpy(vpay + 8, ctx->al_mac, 6);
	memcpy(vpay + 14, ctx->eph_nonce, 16);
	memcpy(vpay + 30, ctx->eph_pub, ZM_DH1536_PUB_LEN);
	wr_be16(vpay + 222, (uint16_t)mlen);
	memcpy(vpay + 224, meta, (size_t)mlen);
	voff = 224U + (size_t)mlen;

	if (!tlv_put(tlvs, sizeof(tlvs), &off, TLV_AL_MAC_ADDRESS, ctx->al_mac, 6) ||
	    !tlv_put(tlvs, sizeof(tlvs), &off, TLV_VENDOR_SPECIFIC, vpay, (uint16_t)voff))
		return -ENOSPC;

	const uint8_t *target = dst_mac ? dst_mac : I1905_MCAST_MAC;
	bool is_mcast = (dst_mac == NULL);
	return send_cmdu_tlvs(ctx, ifindex, target, CMDU_VENDOR_SPECIFIC,
			      alloc_mid(ctx), is_mcast, tlvs, off);
}

/*
 * ZWRT L2 Token-HMAC Signed Control Channel (ZML2 sub=0xF6, DEF-11):
 * Allows Controller -> Agent commands (LED/reboot/steer/ban/cfg) to traverse L2
 * EtherType 0x893A bridges even when L3 IPv4 multicast/unicast is unreachable.
 * Single-TLV budget capped at jlen <= 1150B so it never exceeds 1905 fragment MTU.
 */
int i1905_send_zwrt_l2_signed_cmd(struct i1905_ctx *ctx, const char *token,
				  uint64_t nonce, uint32_t seq,
				  const char *json_body)
{
	uint8_t tlvs[1360], vpay[1240], raw_hmac[32];
	char sign_in[1280], hex_mac[65];
	size_t off = 0, jlen;

	if (!ctx || !token || !token[0] || !json_body || !json_body[0] ||
	    nonce == 0ULL || seq == 0U)
		return -EINVAL;
	jlen = strlen(json_body);
	if (jlen < 2U || jlen > 1150U)
		return -EMSGSIZE;

	int sl = snprintf(sign_in, sizeof(sign_in), "%llu|%u|%s",
			  (unsigned long long)nonce, (unsigned int)seq, json_body);
	if (sl <= 0 || (size_t)sl >= sizeof(sign_in))
		return -EMSGSIZE;
	zm_hmac_sha256_hex(token, sign_in, hex_mac);
	if (zm_hex_to_bin(hex_mac, raw_hmac, 32U) < 0)
		return -EINVAL;

	/* Wire: OUI(3) | "ZML2"(4) | 0xF6(1) | nonce(8) | seq(4) | hmac(32) | jlen(2) | json */
	memcpy(vpay, ZTE_1905_OUI, 3U);
	memcpy(vpay + 3U, "ZML2", 4U);
	vpay[7] = ZML2_SUB_NODE_CMD;
	wr_be64(vpay + 8U, nonce);
	wr_be32(vpay + 16U, seq);
	memcpy(vpay + 20U, raw_hmac, 32U);
	wr_be16(vpay + 52U, (uint16_t)jlen);
	memcpy(vpay + 54U, json_body, jlen);

	if (!tlv_put(tlvs, sizeof(tlvs), &off, TLV_AL_MAC_ADDRESS, ctx->al_mac, 6U) ||
	    !tlv_put(tlvs, sizeof(tlvs), &off, TLV_VENDOR_SPECIFIC,
		     vpay, (uint16_t)(54U + jlen)))
		return -ENOSPC;

	return send_cmdu_tlvs(ctx, ctx->default_ifindex, I1905_MCAST_MAC,
			      CMDU_VENDOR_SPECIFIC, alloc_mid(ctx), true, tlvs, off);
}

static void compute_zml2_ack_hmac(const uint8_t auth_key[32],
				  const uint8_t agent_mac[6],
				  const uint8_t ctrl_mac[6],
				  uint8_t out_hmac[32])
{
	uint8_t msg[20];

	memcpy(msg, "ZML2-ACK", 8);
	memcpy(msg + 8, agent_mac, 6);
	memcpy(msg + 14, ctrl_mac, 6);
	zm_hmac_sha256(auth_key, 32, msg, sizeof(msg), out_hmac);
}

/*
 * Multi-TLV fragmentation-safe ZML2 ONBOARD_OFFER sender (R2-029, R2-031, R2-032)
 */
static int send_zwrt_onboard_offer(struct i1905_ctx *ctx, int rx_ifindex,
				   const uint8_t dst_mac[6],
				   const uint8_t agent_al_mac[6],
				   const uint8_t n1[16],
				   const uint8_t pke[ZM_DH1536_PUB_LEN])
{
	uint8_t priv_r[ZM_DH1536_PRIV_LEN], pub_r[ZM_DH1536_PUB_LEN];
	uint8_t dhkey[32], auth_key[32], kw_key[16], n2[16], iv[16], hmac[32];
	static uint8_t cipher[4200], vpay[1400], tlvs[5200];
	size_t clen = 0, off = 0;
	size_t blen = strlen(ctx->onboard_bundle_json);

	if (blen < 2 || blen > 4000)
		return -EINVAL;
	if (zm_dh1536_keypair(priv_r, pub_r) < 0 ||
	    zm_dh1536_shared_sha256(pke, priv_r, dhkey) < 0 ||
	    zm_csprng(n2, 16) < 0 || zm_csprng(iv, 16) < 0) {
		zm_memzero_explicit(priv_r, sizeof(priv_r));
		return -EINVAL;
	}

	zm_wsc_derive_keys(dhkey, n1, agent_al_mac, n2, auth_key, kw_key);
	int rc = zm_aes128_cbc_encrypt_pkcs7(kw_key, iv,
					     (const uint8_t *)ctx->onboard_bundle_json,
					     blen, cipher, sizeof(cipher), &clen);
	if (rc == 0) {
		size_t first_c = (clen > ZML2_FIRST_CHUNK_MAX) ? ZML2_FIRST_CHUNK_MAX : clen;

		memcpy(vpay, ZTE_1905_OUI, 3);
		memcpy(vpay + 3, "ZML2", 4);
		vpay[7] = ZML2_SUB_ONBOARD_OFFER;
		memcpy(vpay + 8, ctx->al_mac, 6);
		memcpy(vpay + 14, n2, 16);
		memcpy(vpay + 30, pub_r, ZM_DH1536_PUB_LEN);
		memcpy(vpay + 222, iv, 16);
		wr_be16(vpay + 270, (uint16_t)clen);
		memcpy(vpay + 272, cipher, first_c);
		zm_hmac_sha256_2(auth_key, 32, vpay, 238, cipher, clen, hmac);
		memcpy(vpay + 238, hmac, 32);

		if (!tlv_put(tlvs, sizeof(tlvs), &off, TLV_AL_MAC_ADDRESS, ctx->al_mac, 6) ||
		    !tlv_put(tlvs, sizeof(tlvs), &off, TLV_VENDOR_SPECIFIC,
			     vpay, (uint16_t)(272U + first_c))) {
			rc = -ENOSPC;
		} else {
			size_t cpos = first_c;
			while (cpos < clen) {
				size_t part = clen - cpos;
				if (part > ZML2_CONT_CHUNK_MAX)
					part = ZML2_CONT_CHUNK_MAX;
				memcpy(vpay, ZTE_1905_OUI, 3);
				memcpy(vpay + 3, "ZML2", 4);
				vpay[7] = ZML2_SUB_ONBOARD_PART;
				wr_be16(vpay + 8, (uint16_t)cpos);
				wr_be16(vpay + 10, (uint16_t)part);
				memcpy(vpay + 12, cipher + cpos, part);
				if (!tlv_put(tlvs, sizeof(tlvs), &off, TLV_VENDOR_SPECIFIC,
					     vpay, (uint16_t)(12U + part))) {
					rc = -ENOSPC;
					break;
				}
				cpos += part;
			}
		}

		if (rc == 0) {
			memcpy(ctx->last_offer_agent_mac, agent_al_mac, 6);
			memcpy(ctx->last_offer_auth_key, auth_key, 32);
			ctx->has_offer_session = true;

			rc = send_cmdu_tlvs(ctx, rx_ifindex, dst_mac,
					    CMDU_VENDOR_SPECIFIC, alloc_mid(ctx),
					    false, tlvs, off);
		}
	}

	zm_memzero_explicit(priv_r, sizeof(priv_r));
	zm_memzero_explicit(dhkey, sizeof(dhkey));
	zm_memzero_explicit(auth_key, sizeof(auth_key));
	zm_memzero_explicit(kw_key, sizeof(kw_key));
	return rc;
}

static int parse_json_int_field(const char *jstr, const char *key, int defval)
{
	const char *p = strstr(jstr, key);
	if (!p)
		return defval;
	p += strlen(key);
	while (*p == ' ' || *p == '\t')
		p++;
	if (*p < '0' || *p > '9')
		return defval;
	return atoi(p);
}

static void handle_zml2_cmdu(struct i1905_ctx *ctx, int rx_ifindex,
			     const char *rx_ifname, bool is_wired_rx,
			     const uint8_t src_mac[6],
			     const uint8_t *tlvs, size_t tlvs_len,
			     const uint8_t *head_v, size_t head_vlen,
			     int64_t now_mono)
{
	bool pair_open = (now_mono < ctx->pair_until_mono);
	bool auto_wired = is_wired_rx && (ctx->proto_mode == PROTO_MODE_ZWRT_HYBRID);

	if (head_vlen < 10U)
		return;
	uint8_t sub = head_v[7];
	/*
	 * DEF-11: Token-signed 0xF6 commands MUST be accepted even on wireless
	 * backhaul outside the active WPS pairing window; onboarding subs
	 * (0xF1..0xF4) remain gated by pair_open || auto_wired.
	 */
	if (sub != ZML2_SUB_NODE_CMD && !pair_open && !auto_wired)
		return;

	for (unsigned int i = 0; i < I1905_MAX_PEERS; i++) {
		if (ctx->peers[i].used &&
		    (memcmp(ctx->peers[i].al_mac, src_mac, 6) == 0 ||
		     memcmp(ctx->peers[i].src_mac, src_mac, 6) == 0)) {
			ctx->peers[i].is_zwrt = true;
			ctx->peers[i].is_zte_oem = false;
			snprintf(ctx->peers[i].vendor, sizeof(ctx->peers[i].vendor), "ZWRT");
			break;
		}
	}
	if (sub == ZML2_SUB_CTRL_ANNOUNCE && ctx->is_unconfigured_agent) {
		if (!pair_open && (now_mono - ctx->last_auto_req_mono) < 5)
			return;
		ctx->last_auto_req_mono = now_mono;
		(void)i1905_send_zwrt_onboard_req(ctx, src_mac, rx_ifindex, now_mono);
		if (ctx->ev_cb)
			ctx->ev_cb(ctx->cb_priv, "ctrl_detected", src_mac, rx_ifname, "{}");
	} else if (sub == ZML2_SUB_CTRL_ANNOUNCE && ctx->is_controller &&
		   memcmp(src_mac, ctx->al_mac, 6) != 0) {
		uint16_t jlen = rd_be16(head_v + 8);
		char jstr[280];
		bool peer_est = true;
		int peer_tier = -1;
		int peer_wac = 0;

		if (10U + jlen <= head_vlen) {
			size_t cp = (jlen < sizeof(jstr) - 1) ? jlen : (sizeof(jstr) - 1);
			memcpy(jstr, head_v + 10, cp);
			jstr[cp] = '\0';
			if (strstr(jstr, "\"established\":0") != NULL)
				peer_est = false;
			peer_tier = parse_json_int_field(jstr, "\"tier\":", -1);
			peer_wac = parse_json_int_field(jstr, "\"wired_ac\":", 0);
		}
		if (peer_tier < 0)
			peer_tier = peer_est ? (int)ZWRT_TIER_EXPLICIT_CTRL : (int)ZWRT_TIER_AUTO_STANDALONE;

		bool should_yield = (!ctx->is_established_ctrl && peer_est);
		if (!should_yield && auto_wired &&
		    ctx->role_tier == ZWRT_TIER_AUTO_STANDALONE &&
		    peer_tier >= (int)ZWRT_TIER_AUTO_STANDALONE) {
			int my_wac = ctx->is_wired_ac ? 1 : 0;
			if (peer_tier > (int)ctx->role_tier ||
			    (peer_tier == (int)ctx->role_tier && peer_wac > my_wac) ||
			    (peer_tier == (int)ctx->role_tier && peer_wac == my_wac &&
			     memcmp(src_mac, ctx->al_mac, 6) < 0))
				should_yield = true;
		}

		if (should_yield) {
			if (!pair_open && (now_mono - ctx->last_auto_req_mono) < 5)
				return;
			ctx->last_auto_req_mono = now_mono;
			if (ctx->ev_cb) {
				char evbuf[96];
				snprintf(evbuf, sizeof(evbuf),
					 "{\"auto_wired\":%d,\"peer_tier\":%d}",
					 auto_wired ? 1 : 0, peer_tier);
				ctx->ev_cb(ctx->cb_priv, "established_ctrl_seen",
					   src_mac, rx_ifname, evbuf);
			}
		} else if (pair_open && ctx->ev_cb) {
			ctx->ev_cb(ctx->cb_priv, "controller_conflict",
				   src_mac, rx_ifname, "{}");
		}
	} else if (sub == ZML2_SUB_CTRL_ANNOUNCE && !ctx->is_controller &&
		   !ctx->is_unconfigured_agent && (auto_wired || pair_open) &&
		   memcmp(src_mac, ctx->al_mac, 6) != 0) {
		uint16_t jlen = rd_be16(head_v + 8);
		char jstr[280];
		bool peer_est = true;
		int peer_tier = -1;

		if (10U + jlen <= head_vlen) {
			size_t cp = (jlen < sizeof(jstr) - 1) ? jlen : (sizeof(jstr) - 1);
			memcpy(jstr, head_v + 10, cp);
			jstr[cp] = '\0';
			if (strstr(jstr, "\"established\":0") != NULL)
				peer_est = false;
			peer_tier = parse_json_int_field(jstr, "\"tier\":", -1);
		}
		if (peer_tier < 0)
			peer_tier = peer_est ? (int)ZWRT_TIER_EXPLICIT_CTRL : (int)ZWRT_TIER_AUTO_STANDALONE;
		if ((peer_est || pair_open) &&
		    (now_mono - ctx->last_auto_req_mono) >= (pair_open ? 2 : 5)) {
			ctx->last_auto_req_mono = now_mono;
			if (ctx->ev_cb) {
				char evbuf[96];
				snprintf(evbuf, sizeof(evbuf),
					 "{\"auto_wired\":%d,\"peer_tier\":%d,\"established\":%d}",
					 auto_wired ? 1 : 0, peer_tier, peer_est ? 1 : 0);
				ctx->ev_cb(ctx->cb_priv, "wired_ctrl_announce",
					   src_mac, rx_ifname, evbuf);
			}
		}
	} else if (sub == ZML2_SUB_ONBOARD_REQ && ctx->is_controller && ctx->enabled) {
		if (!pair_open && ctx->role_tier < ZWRT_TIER_AUTO_STANDALONE)
			return;
		if (head_vlen < 224)
			return;
		const uint8_t *agent_mac = head_v + 8;
		const uint8_t *n1 = head_v + 14;
		const uint8_t *pke = head_v + 30;
		uint16_t mlen = rd_be16(head_v + 222);
		if (224U + mlen > head_vlen)
			return;
		if (!pair_open && ctx->has_offer_session &&
		    memcmp(agent_mac, ctx->last_offer_agent_mac, 6) == 0 &&
		    (now_mono - ctx->last_auto_offer_mono) < 2)
			return;
		ctx->last_auto_offer_mono = now_mono;
		if (send_zwrt_onboard_offer(ctx, rx_ifindex, src_mac,
					    agent_mac, n1, pke) == 0 && ctx->ev_cb) {
			ctx->ev_cb(ctx->cb_priv, "onboard_offered", agent_mac, rx_ifname, "{}");
		}
	} else if (sub == ZML2_SUB_ONBOARD_OFFER && ctx->is_unconfigured_agent &&
		   ctx->has_ephemeral_dh) {
		static uint8_t reasm_cipher[4112], plain[4112];
		if (head_vlen < 272)
			return;
		const uint8_t *ctrl_mac = head_v + 8;
		const uint8_t *n2 = head_v + 14;
		const uint8_t *pkr = head_v + 30;
		const uint8_t *iv = head_v + 222;
		const uint8_t *rx_hmac = head_v + 238;
		uint16_t total_clen = rd_be16(head_v + 270);
		if (total_clen == 0 || (total_clen & 15U) != 0 || total_clen > 4096)
			return;

		size_t first_part = head_vlen - 272U;
		if (first_part > total_clen)
			return;
		memcpy(reasm_cipher, head_v + 272, first_part);
		size_t filled = first_part;

		if (filled < total_clen) {
			size_t toff = 0;
			while (toff + 3U <= tlvs_len) {
				uint8_t t = tlvs[toff];
				uint16_t l = rd_be16(tlvs + toff + 1U);
				if (t == 0x00U || toff + 3U + l > tlvs_len)
					break;
				const uint8_t *tv = tlvs + toff + 3U;
				if (t == TLV_VENDOR_SPECIFIC && l >= 12 &&
				    memcmp(tv, ZTE_1905_OUI, 3) == 0 &&
				    memcmp(tv + 3, "ZML2", 4) == 0 &&
				    tv[7] == ZML2_SUB_ONBOARD_PART) {
					uint16_t cpos = rd_be16(tv + 8);
					uint16_t cl = rd_be16(tv + 10);
					if (12U + cl <= l && cpos == filled &&
					    (size_t)cpos + cl <= total_clen) {
						memcpy(reasm_cipher + cpos, tv + 12, cl);
						filled += cl;
					}
				}
				toff += 3U + l;
			}
		}
		if (filled != total_clen)
			return;

		uint8_t dhkey[32], auth_key[32], kw_key[16], calc_hmac[32];
		size_t plen = 0;

		if (zm_dh1536_shared_sha256(pkr, ctx->eph_priv, dhkey) < 0)
			return;
		zm_wsc_derive_keys(dhkey, ctx->eph_nonce, ctx->al_mac, n2, auth_key, kw_key);
		zm_hmac_sha256_2(auth_key, 32, head_v, 238, reasm_cipher, total_clen, calc_hmac);

		if (zm_const_time_eq(rx_hmac, calc_hmac, 32) &&
		    zm_aes128_cbc_decrypt_pkcs7(kw_key, iv, reasm_cipher, total_clen,
						plain, sizeof(plain) - 1, &plen) == 0) {
			plain[plen] = '\0';
			zm_memzero_explicit(ctx->eph_priv, sizeof(ctx->eph_priv));
			ctx->has_ephemeral_dh = false;

			uint8_t ack_tlv[160], ack_v[48], ack_mac[32];
			size_t aoff = 0;
			compute_zml2_ack_hmac(auth_key, ctx->al_mac, ctrl_mac, ack_mac);
			memcpy(ack_v, ZTE_1905_OUI, 3);
			memcpy(ack_v + 3, "ZML2", 4);
			ack_v[7] = ZML2_SUB_ONBOARD_ACK;
			memcpy(ack_v + 8, ctx->al_mac, 6);
			memcpy(ack_v + 14, ack_mac, 32);
			if (tlv_put(ack_tlv, sizeof(ack_tlv), &aoff, TLV_AL_MAC_ADDRESS, ctx->al_mac, 6) &&
			    tlv_put(ack_tlv, sizeof(ack_tlv), &aoff, TLV_VENDOR_SPECIFIC, ack_v, 46))
				(void)send_cmdu_tlvs(ctx, rx_ifindex, src_mac,
						     CMDU_VENDOR_SPECIFIC, alloc_mid(ctx),
						     false, ack_tlv, aoff);

			if (ctx->ev_cb)
				ctx->ev_cb(ctx->cb_priv, "onboard_offer_verified",
					   ctrl_mac, rx_ifname, (const char *)plain);
			zm_memzero_explicit(plain, sizeof(plain));
		}
		zm_memzero_explicit(dhkey, sizeof(dhkey));
		zm_memzero_explicit(auth_key, sizeof(auth_key));
		zm_memzero_explicit(kw_key, sizeof(kw_key));
	} else if (sub == ZML2_SUB_ONBOARD_ACK && ctx->is_controller &&
		   ctx->has_offer_session && head_vlen >= 46) {
		uint8_t exp_hmac[32];
		const uint8_t *agent_mac = head_v + 8;

		if (memcmp(agent_mac, ctx->last_offer_agent_mac, 6) != 0)
			return;
		compute_zml2_ack_hmac(ctx->last_offer_auth_key, agent_mac,
				      ctx->al_mac, exp_hmac);
		if (!zm_const_time_eq(head_v + 14, exp_hmac, 32))
			return;

		zm_memzero_explicit(ctx->last_offer_auth_key, sizeof(ctx->last_offer_auth_key));
		ctx->has_offer_session = false;
		ctx->pair_until_mono = 0;
		if (ctx->ev_cb)
			ctx->ev_cb(ctx->cb_priv, "onboard_ack", agent_mac, rx_ifname, "{}");
	} else if (sub == ZML2_SUB_NODE_CMD && ctx->enabled &&
		   head_vlen >= 56U && memcmp(src_mac, ctx->al_mac, 6U) != 0) {
		uint64_t nonce = rd_be64(head_v + 8U);
		uint32_t seq = rd_be32(head_v + 16U);
		uint16_t jlen = rd_be16(head_v + 52U);
		char hmac_hex[65], jbody[1152], env[1280];

		if (nonce == 0ULL || seq == 0U || jlen < 2U || jlen > 1150U ||
		    54U + (size_t)jlen > head_vlen)
			return;
		memcpy(jbody, head_v + 54U, jlen);
		jbody[jlen] = '\0';
		if (strlen(jbody) != jlen)
			return;
		zm_bin_to_hex(head_v + 20U, 32U, hmac_hex);
		int en = snprintf(env, sizeof(env), "ZWRT1|%llu|%u|%s|%s",
				  (unsigned long long)nonce, (unsigned int)seq,
				  hmac_hex, jbody);
		if (en > 0 && (size_t)en < sizeof(env) && ctx->ev_cb)
			ctx->ev_cb(ctx->cb_priv, "zml2_l2_cmd", src_mac, rx_ifname, env);
	}
}

/* -------- Clean-Room WSC 2.0 2-Step (M1/M2) & 8-Step (M1..M8) Engine -------- */

struct wsc_m1_parsed {
	bool has_mac;
	bool has_n1;
	bool has_pke;
	bool has_uuid;
	uint8_t mac[6];
	uint8_t uuid_e[16];
	uint8_t n1[16];
	uint8_t pke[ZM_DH1536_PUB_LEN];
	uint8_t rf_bands; /* bit0=2.4G, bit1=5G */
	uint16_t auth_flags;
	uint16_t encr_flags;
	uint16_t dev_pwd_id;
	uint8_t vendor_oui[3];
	bool has_vendor_oui;
	char manufacturer[36];
	char model_name[36];
};

static bool parse_wsc_m1(const uint8_t *m1, size_t m1_len, struct wsc_m1_parsed *out)
{
	size_t off = 0;
	uint8_t msg_type = 0;

	memset(out, 0, sizeof(*out));
	out->rf_bands = 1;
	out->dev_pwd_id = 0x0004U;
	while (off + 4U <= m1_len) {
		uint16_t attr = rd_be16(m1 + off);
		uint16_t alen = rd_be16(m1 + off + 2U);
		if (off + 4U + alen > m1_len)
			return false;
		const uint8_t *av = m1 + off + 4U;

		switch (attr) {
		case 0x1022U:
			if (alen == 1) msg_type = av[0];
			break;
		case 0x1020U:
			if (alen == 6) { memcpy(out->mac, av, 6); out->has_mac = true; }
			break;
		case 0x1047U:
			if (alen == 16) { memcpy(out->uuid_e, av, 16); out->has_uuid = true; }
			break;
		case 0x101AU:
			if (alen == 16) { memcpy(out->n1, av, 16); out->has_n1 = true; }
			break;
		case 0x1032U:
			if (alen == ZM_DH1536_PUB_LEN) {
				memcpy(out->pke, av, ZM_DH1536_PUB_LEN);
				out->has_pke = true;
			}
			break;
		case 0x103CU:
			if (alen == 1) out->rf_bands = av[0];
			break;
		case 0x1004U:
			if (alen == 2) out->auth_flags = rd_be16(av);
			break;
		case 0x1010U:
			if (alen == 2) out->encr_flags = rd_be16(av);
			break;
		case 0x1012U:
			if (alen == 2) out->dev_pwd_id = rd_be16(av);
			break;
		case 0x1021U:
			sanitize_utf8_str(av, alen, out->manufacturer, sizeof(out->manufacturer));
			break;
		case 0x1023U:
			sanitize_utf8_str(av, alen, out->model_name, sizeof(out->model_name));
			break;
		case 0x1049U:
			if (alen >= 3 && memcmp(av, WFA_WSC_OUI, 3) != 0) {
				memcpy(out->vendor_oui, av, 3);
				out->has_vendor_oui = true;
			}
			break;
		default:
			break;
		}
		off += 4U + alen;
	}
	return msg_type == WSC_MSG_M1 && out->has_mac && out->has_n1 && out->has_pke;
}

static void wsc_clear_sess(struct wsc_registrar_sess *s)
{
	if (s)
		zm_memzero_explicit(s, sizeof(*s));
}

static void wsc_prune_sessions(struct i1905_ctx *ctx, int64_t now_mono)
{
	for (unsigned int i = 0; i < I1905_WSC_MAX_SESSIONS; i++) {
		if (ctx->wsc_sess[i].used && (now_mono - ctx->wsc_sess[i].ts_mono) > 30)
			wsc_clear_sess(&ctx->wsc_sess[i]);
	}
}

static struct wsc_registrar_sess *wsc_alloc_sess(struct i1905_ctx *ctx,
						 const uint8_t al_mac[6],
						 int64_t now_mono)
{
	int free_i = -1, old_i = 0;
	int64_t old_ts = INT64_MAX;

	wsc_prune_sessions(ctx, now_mono);
	for (unsigned int i = 0; i < I1905_WSC_MAX_SESSIONS; i++) {
		if (ctx->wsc_sess[i].used &&
		    memcmp(ctx->wsc_sess[i].al_mac, al_mac, 6) == 0) {
			wsc_clear_sess(&ctx->wsc_sess[i]);
			return &ctx->wsc_sess[i];
		}
		if (!ctx->wsc_sess[i].used && free_i < 0)
			free_i = (int)i;
		else if (ctx->wsc_sess[i].used && ctx->wsc_sess[i].ts_mono < old_ts) {
			old_ts = ctx->wsc_sess[i].ts_mono;
			old_i = (int)i;
		}
	}
	int idx = (free_i >= 0) ? free_i : old_i;
	wsc_clear_sess(&ctx->wsc_sess[idx]);
	return &ctx->wsc_sess[idx];
}

static struct wsc_registrar_sess *wsc_find_sess(struct i1905_ctx *ctx,
						const uint8_t src_mac[6],
						const uint8_t *opt_n2,
						int64_t now_mono)
{
	wsc_prune_sessions(ctx, now_mono);
	for (unsigned int i = 0; i < I1905_WSC_MAX_SESSIONS; i++) {
		struct wsc_registrar_sess *s = &ctx->wsc_sess[i];
		if (!s->used)
			continue;
		if (opt_n2 && memcmp(s->n2, opt_n2, 16) == 0)
			return s;
		if (!opt_n2 && (memcmp(s->src_mac, src_mac, 6) == 0 ||
				memcmp(s->al_mac, src_mac, 6) == 0))
			return s;
	}
	return NULL;
}

static void send_wsc_m2d(struct i1905_ctx *ctx, int rx_ifindex,
			 const uint8_t dst_mac[6], uint16_t rx_mid,
			 const struct wsc_m1_parsed *m1)
{
	uint8_t m2d[192], tlvs[224], n2[16], uuid_r[16];
	size_t moff = 0, off = 0;
	static const uint8_t wsc_v2_ext[6] = { 0x00, 0x37, 0x2A, 0x00, 0x01, 0x20 };

	if (zm_csprng(n2, 16) < 0)
		return;
	memset(uuid_r, 0x5A, 10);
	memcpy(uuid_r + 10, ctx->al_mac, 6);

	if (!wsc_put_u8(m2d, sizeof(m2d), &moff, 0x104AU, 0x10U) ||
	    !wsc_put_u8(m2d, sizeof(m2d), &moff, 0x1022U, WSC_MSG_M2D) ||
	    !wsc_put(m2d, sizeof(m2d), &moff, 0x101AU, m1->n1, 16) ||
	    !wsc_put(m2d, sizeof(m2d), &moff, 0x1039U, n2, 16) ||
	    !wsc_put(m2d, sizeof(m2d), &moff, 0x1048U, uuid_r, 16) ||
	    !wsc_put_be16(m2d, sizeof(m2d), &moff, 0x1004U, 0x0061U) ||
	    !wsc_put_be16(m2d, sizeof(m2d), &moff, 0x1010U, 0x0009U) ||
	    !wsc_put_u8(m2d, sizeof(m2d), &moff, 0x100DU, 0x01U) ||
	    !wsc_put_be16(m2d, sizeof(m2d), &moff, 0x1008U, 0x2080U) ||
	    !wsc_put(m2d, sizeof(m2d), &moff, 0x1021U, "ZWRT", 4) ||
	    !wsc_put(m2d, sizeof(m2d), &moff, 0x1023U, "ZWRT-Mesh", 9) ||
	    !wsc_put(m2d, sizeof(m2d), &moff, 0x1024U, "2.2", 3) ||
	    !wsc_put(m2d, sizeof(m2d), &moff, 0x1042U, "00000000", 8) ||
	    !wsc_put_u8(m2d, sizeof(m2d), &moff, 0x103CU, m1->rf_bands) ||
	    !wsc_put_be16(m2d, sizeof(m2d), &moff, 0x1002U, 0x0000U) ||
	    !wsc_put_be16(m2d, sizeof(m2d), &moff, 0x1009U, 0x0000U) ||
	    !wsc_put(m2d, sizeof(m2d), &moff, 0x1049U, wsc_v2_ext, sizeof(wsc_v2_ext)))
		return;

	if (tlv_put(tlvs, sizeof(tlvs), &off, TLV_WSC, m2d, (uint16_t)moff))
		(void)send_cmdu_tlvs(ctx, rx_ifindex, dst_mac,
				     CMDU_AP_AUTOCONFIG_WSC, rx_mid, false, tlvs, off);
}

static bool build_single_wsc_m2(struct i1905_ctx *ctx,
				const uint8_t *m1_raw, size_t m1_len,
				const struct wsc_m1_parsed *m1,
				const struct i1905_peer *peer,
				const uint8_t peer_al[6],
				const uint8_t pub_r[ZM_DH1536_PUB_LEN],
				const uint8_t dhkey[32],
				const struct i1905_bss_cfg *bss,
				bool combined_fh_bh,
				bool teardown,
				bool omit_enc_settings,
				uint8_t *m2_out, size_t m2_cap, size_t *m2_len_out,
				struct wsc_registrar_sess *save_sess)
{
	uint8_t auth_key[32], kw_key[16], n2[16], iv[16], uuid_r[16];
	uint8_t plain[256], enc_settings[320], hmac[32];
	size_t poff = 0, clen = 0, moff = 0;

	if (zm_csprng(n2, 16) < 0 || zm_csprng(iv, 16) < 0)
		return false;

	memset(uuid_r, 0x5A, 10);
	memcpy(uuid_r + 10, ctx->al_mac, 6);
	/* WSC 2.0 KDF MUST use exact 0x1020 MAC bytes from M1 (even if 00:00:00:00:00:00) */
	zm_wsc_derive_keys(dhkey, m1->n1, m1->mac, n2, auth_key, kw_key);

	if (!omit_enc_settings) {
		const char *ssid = teardown ? "TEARDOWN" : bss->ssid;
		const char *key = (teardown || bss->wsc_auth == 0x0001U) ? "" : bss->key;
		uint16_t auth_t = 0x0001U;
		uint16_t encr_t = 0x0001U;
		bool peer_sae_ok = ((m1->auth_flags & 0x0040U) != 0U) ||
				   (peer && peer->map_profile >= 2U && !peer->is_zte_oem);
		if (!teardown && key[0] != '\0') {
			uint16_t want = bss->wsc_auth ? bss->wsc_auth : 0x0020U;
			if ((want == 0x0060U || want == 0x0040U) && peer_sae_ok)
				auth_t = want;
			else
				auth_t = 0x0020U;
			encr_t = 0x0008U;
		}
		uint8_t map_role_byte = teardown ? 0x10U :
			(bss->is_backhaul ? 0x40U : (combined_fh_bh ? 0x60U : 0x20U));
		/*
		 * WFA Multi-AP R2 (PPM-1389): Profile-2 standard Agents reject/warn
		 * when a Backhaul BSS (0x40/0x60) leaves both Profile-1 (0x08) and
		 * Profile-2 (0x04) disallow bits clear. Set Profile-1 Disallowed (0x08)
		 * on Profile-2 non-OEM peers.
		 */
		if (!teardown && (map_role_byte & 0x40U) &&
		    peer && peer->map_profile >= 2U && !peer->is_zte_oem && !peer->is_tplink_ez)
			map_role_byte |= 0x08U;
		uint8_t map_ext[9] = {
			WFA_WSC_OUI[0], WFA_WSC_OUI[1], WFA_WSC_OUI[2],
			0x00, 0x01, 0x20,
			0x06, 0x01,
			map_role_byte
		};

		if (!wsc_put(plain, sizeof(plain), &poff, 0x1045U, ssid, (uint16_t)strlen(ssid)) ||
		    !wsc_put_be16(plain, sizeof(plain), &poff, 0x1003U, auth_t) ||
		    !wsc_put_be16(plain, sizeof(plain), &poff, 0x100FU, encr_t) ||
		    !wsc_put(plain, sizeof(plain), &poff, 0x1027U, key, (uint16_t)strlen(key)) ||
		    !wsc_put(plain, sizeof(plain), &poff, 0x1020U, peer_al, 6) ||
		    !wsc_put(plain, sizeof(plain), &poff, 0x1049U, map_ext, sizeof(map_ext)))
			goto fail;

		zm_hmac_sha256(auth_key, 32, plain, poff, hmac);
		if (!wsc_put(plain, sizeof(plain), &poff, 0x101EU, hmac, 8))
			goto fail;

		memcpy(enc_settings, iv, 16);
		if (zm_aes128_cbc_encrypt_pkcs7(kw_key, iv, plain, poff,
						enc_settings + 16, sizeof(enc_settings) - 16,
						&clen) < 0)
			goto fail;
	}

	static const uint8_t wsc_v2_ext[6] = { 0x00, 0x37, 0x2A, 0x00, 0x01, 0x20 };
	static const uint8_t dev_type[8] = { 0x00, 0x06, 0x00, 0x50, 0xF2, 0x04, 0x00, 0x01 };
	static const uint8_t os_ver[4] = { 0x80, 0x00, 0x00, 0x01 };
	const char *model_str = ctx->model[0] ? ctx->model : "ZXSLC SR1010";
	const char *host_str = ctx->hostname[0] ? ctx->hostname : "ZWRT";
	uint16_t reg_auth_flags = omit_enc_settings ? 0x0021U : 0x0061U;
	uint16_t reg_cfg_methods = omit_enc_settings ? 0x2480U : 0x2080U;
	uint16_t reg_assoc_state = omit_enc_settings ? 0x0000U : 0x0001U;

	if (!wsc_put_u8(m2_out, m2_cap, &moff, 0x104AU, 0x10U) ||
	    !wsc_put_u8(m2_out, m2_cap, &moff, 0x1022U, WSC_MSG_M2) ||
	    !wsc_put(m2_out, m2_cap, &moff, 0x101AU, m1->n1, 16) ||
	    !wsc_put(m2_out, m2_cap, &moff, 0x1039U, n2, 16) ||
	    !wsc_put(m2_out, m2_cap, &moff, 0x1048U, uuid_r, 16) ||
	    !wsc_put(m2_out, m2_cap, &moff, 0x1032U, pub_r, ZM_DH1536_PUB_LEN) ||
	    !wsc_put_be16(m2_out, m2_cap, &moff, 0x1004U, reg_auth_flags) ||
	    !wsc_put_be16(m2_out, m2_cap, &moff, 0x1010U, 0x0009U) ||
	    !wsc_put_u8(m2_out, m2_cap, &moff, 0x100DU, 0x01U) ||
	    !wsc_put_be16(m2_out, m2_cap, &moff, 0x1008U, reg_cfg_methods) ||
	    !wsc_put(m2_out, m2_cap, &moff, 0x1021U, omit_enc_settings ? "ZWRT" : "ZTE",
		     omit_enc_settings ? 4U : 3U) ||
	    !wsc_put(m2_out, m2_cap, &moff, 0x1023U, model_str, (uint16_t)strlen(model_str)) ||
	    !wsc_put(m2_out, m2_cap, &moff, 0x1024U, "V3.0", 4) ||
	    !wsc_put(m2_out, m2_cap, &moff, 0x1042U, "00000000", 8) ||
	    !wsc_put(m2_out, m2_cap, &moff, 0x1054U, dev_type, 8) ||
	    !wsc_put(m2_out, m2_cap, &moff, 0x1011U, host_str, (uint16_t)strlen(host_str)) ||
	    !wsc_put_u8(m2_out, m2_cap, &moff, 0x103CU, m1->rf_bands) ||
	    !wsc_put_be16(m2_out, m2_cap, &moff, 0x1002U, reg_assoc_state) ||
	    !wsc_put_be16(m2_out, m2_cap, &moff, 0x1009U, 0x0000U) ||
	    !wsc_put_be16(m2_out, m2_cap, &moff, 0x1012U, 0x0004U) ||
	    !wsc_put(m2_out, m2_cap, &moff, 0x102DU, os_ver, 4) ||
	    (!omit_enc_settings && !wsc_put(m2_out, m2_cap, &moff, 0x1018U, enc_settings, (uint16_t)(16U + clen))) ||
	    !wsc_put(m2_out, m2_cap, &moff, 0x1049U, wsc_v2_ext, sizeof(wsc_v2_ext)))
		goto fail;

	/* Authenticator (0x1005) = first 8B of HMAC-SHA256(AuthKey, M1 || M2*) */
	zm_hmac_sha256_2(auth_key, 32, m1_raw, m1_len, m2_out, moff, hmac);
	if (!wsc_put(m2_out, m2_cap, &moff, 0x1005U, hmac, 8))
		goto fail;

	if (save_sess && moff <= sizeof(save_sess->last_msg)) {
		save_sess->used = true;
		save_sess->stage = 2U; /* M2_SENT */
		memcpy(save_sess->al_mac, peer_al, 6);
		memcpy(save_sess->m1_mac, m1->mac, 6);
		save_sess->rf_bands = m1->rf_bands;
		save_sess->auth_flags = m1->auth_flags;
		memcpy(save_sess->n1, m1->n1, 16);
		memcpy(save_sess->n2, n2, 16);
		memcpy(save_sess->auth_key, auth_key, 32);
		memcpy(save_sess->kw_key, kw_key, 16);
		memcpy(save_sess->pke, m1->pke, ZM_DH1536_PUB_LEN);
		memcpy(save_sess->pkr, pub_r, ZM_DH1536_PUB_LEN);
		zm_wsc_derive_psk12_pbc(auth_key, save_sess->psk1, save_sess->psk2);
		(void)zm_csprng(save_sess->r_s1, 16);
		(void)zm_csprng(save_sess->r_s2, 16);
		memcpy(save_sess->last_msg, m2_out, moff);
		save_sess->last_msg_len = moff;
	}

	*m2_len_out = moff;
	zm_memzero_explicit(auth_key, sizeof(auth_key));
	zm_memzero_explicit(kw_key, sizeof(kw_key));
	zm_memzero_explicit(plain, sizeof(plain));
	return true;

fail:
	zm_memzero_explicit(auth_key, sizeof(auth_key));
	zm_memzero_explicit(kw_key, sizeof(kw_key));
	zm_memzero_explicit(plain, sizeof(plain));
	return false;
}

static void handle_controller_wsc_m1(struct i1905_ctx *ctx, int rx_ifindex,
				     const char *rx_ifname, const uint8_t src_mac[6],
				     uint16_t rx_mid, const uint8_t *opt_ruid,
				     const uint8_t *m1_raw, size_t m1_len, int64_t now_mono)
{
	struct wsc_m1_parsed m1;
	static uint8_t tlvs[6144], m2_buf[1024];
	uint8_t priv_r[ZM_DH1536_PRIV_LEN], pub_r[ZM_DH1536_PUB_LEN], dhkey[32];
	size_t off = 0;
	unsigned int built = 0;

	if (!parse_wsc_m1(m1_raw, m1_len, &m1)) {
		emit_diag_event(ctx, now_mono, src_mac, rx_ifname, "wsc_m1_err", "parse_wsc_m1 failed");
		return;
	}

	const uint8_t *peer_al = is_zero_mac(m1.mac) ? src_mac : m1.mac;
	{
		char ddetail[112];
		snprintf(ddetail, sizeof(ddetail),
			 "M1 rf=%u pwd=0x%04x zero_mac=%u vs=%02x:%02x:%02x model=%.*s",
			 m1.rf_bands, m1.dev_pwd_id, is_zero_mac(m1.mac) ? 1U : 0U,
			 m1.vendor_oui[0], m1.vendor_oui[1], m1.vendor_oui[2],
			 28, m1.model_name);
		emit_diag_event(ctx, now_mono, src_mac, rx_ifname, "wsc_m1", ddetail);
	}

	uint8_t cur_band = (m1.rf_bands == 2) ? 1U : ((m1.rf_bands == 4) ? 2U : 0U);
	struct i1905_peer *peer = find_or_alloc_peer(ctx, peer_al, src_mac,
						     rx_ifindex, rx_ifname, now_mono);
	if (peer) {
		/*
		 * Keep native ZWRT<->ZWRT pairing on ZML2 in zwrt_hybrid mode so WSC M2
		 * never races ZML2_SUB_ONBOARD_OFFER or enrolls native ZWRT peers as external
		 * enr_<mac> devices. Explicit easymesh_std controllers still honor WSC M1.
		 */
		if (peer->is_zwrt && ctx->proto_mode == PROTO_MODE_ZWRT_HYBRID)
			return;
		if (opt_ruid)
			peer_learn_radio(peer, opt_ruid, cur_band, true);
		if (m1.manufacturer[0] && !peer->is_zwrt) {
			if (strcasestr(m1.manufacturer, "TP-LINK") != NULL ||
			    strcasestr(m1.manufacturer, "TPLINK") != NULL) {
				snprintf(peer->vendor, sizeof(peer->vendor), "TP-Link");
				peer->is_zte_oem = false;
			} else if (strcasestr(m1.manufacturer, "XIAOMI") != NULL) {
				snprintf(peer->vendor, sizeof(peer->vendor), "Xiaomi");
				peer->is_zte_oem = false;
			} else {
				snprintf(peer->vendor, sizeof(peer->vendor), "%.*s",
					 (int)(sizeof(peer->vendor) - 1U), m1.manufacturer);
				if (strcasestr(m1.manufacturer, "ZTE") != NULL &&
				    strcmp(i1905_classify_oui_vendor(peer_al), "ZTE") == 0)
					peer->is_zte_oem = true;
			}
		}
		if (m1.model_name[0])
			snprintf(peer->model, sizeof(peer->model), "%.*s",
				 (int)(sizeof(peer->model) - 1U), m1.model_name);

		/*
		 * Security Gate (S1-PRE-06, D4-020):
		 * When wps_gate_1905 is enabled, unknown 1905 Agents require an active
		 * 120s WPS pairing window for initial onboarding, while already-enrolled
		 * or provisioned Agents are always permitted buttonless 0x000A Renew!
		 */
		bool pair_open = (now_mono < ctx->pair_until_mono);
		if (ctx->wps_gate_1905 && !pair_open &&
		    !peer->is_enrolled && !peer->wsc_provisioned) {
			send_wsc_m2d(ctx, rx_ifindex, src_mac, rx_mid, &m1);
			if (ctx->ev_cb) {
				char bjson[160];
				snprintf(bjson, sizeof(bjson),
					 "{\"vendor\":\"%.*s\",\"model\":\"%.*s\"}",
					 40, peer->vendor, 40, peer->model);
				ctx->ev_cb(ctx->cb_priv, "wsc_m1_blocked", peer_al, rx_ifname, bjson);
			}
			return;
		}

		/* E6-026 Counter-Proof: Dual-5G tri-band agents emit two 5G M1s with distinct RUIDs */
		bool same_ruid = !opt_ruid ||
				 (memcmp(peer->last_m1_ruid[cur_band], opt_ruid, 6U) == 0);
		if (same_ruid && peer->last_m1_mono[cur_band] > 0 &&
		    (now_mono - peer->last_m1_mono[cur_band]) < 1)
			return;
		peer->last_m1_mono[cur_band] = now_mono;
		if (opt_ruid)
			memcpy(peer->last_m1_ruid[cur_band], opt_ruid, 6U);
	}

	if (zm_dh1536_keypair(priv_r, pub_r) < 0 ||
	    zm_dh1536_shared_sha256(m1.pke, priv_r, dhkey) < 0) {
		zm_memzero_explicit(priv_r, sizeof(priv_r));
		zm_memzero_explicit(dhkey, sizeof(dhkey));
		return;
	}
	zm_memzero_explicit(priv_r, sizeof(priv_r));

	/* Support 2.4G (0x01), 5G (0x02), 6G (0x04) & multi-band M1 (E6-025) */
	uint8_t target_band_mask = (m1.rf_bands & 0x07U) ? (m1.rf_bands & 0x07U) : 0x01U;
	bool is_tp_ez = (peer && peer->is_tplink_ez);
	bool single_m2_for_8step = (peer && (peer->is_tplink_ez || strcmp(peer->vendor, "TP-Link") == 0));
	bool has_split_bh_on_band = false;
	bool assigned_combined_bh = false;

	for (uint8_t i = 0; i < ctx->bss_count && i < I1905_MAX_BSS_SLOTS; i++) {
		if (ctx->bss[i].enabled && ctx->bss[i].is_backhaul &&
		    (ctx->bss[i].band_mask & target_band_mask)) {
			has_split_bh_on_band = true;
			break;
		}
	}

	struct wsc_registrar_sess *sess = wsc_alloc_sess(ctx, peer_al, now_mono);
	if (sess) {
		memcpy(sess->src_mac, src_mac, 6);
		if (opt_ruid) {
			memcpy(sess->ruid, opt_ruid, 6);
			sess->has_ruid = true;
		}
		sess->is_tplink_ez = is_tp_ez;
		sess->ts_mono = now_mono;
	}

	if (is_tp_ez) {
		uint8_t b_one = 0x01U;
		(void)tlv_put_tplink_sub(tlvs, sizeof(tlvs), &off, 0x92U, &b_one, 1U);
	}
	if (opt_ruid || !is_tp_ez) {
		(void)tlv_put(tlvs, sizeof(tlvs), &off, TLV_MAP_AP_RADIO_IDENTIFIER,
			      opt_ruid ? opt_ruid : peer_al, 6U);
	}

	for (uint8_t i = 0; i < ctx->bss_count && i < I1905_MAX_BSS_SLOTS; i++) {
		size_t m2_len = 0;
		if (!ctx->bss[i].enabled || !(ctx->bss[i].band_mask & target_band_mask))
			continue;
		bool combined_fh_bh = (!has_split_bh_on_band && !assigned_combined_bh &&
				       !ctx->bss[i].is_backhaul && (!peer || !peer->is_zte_oem));
		if (build_single_wsc_m2(ctx, m1_raw, m1_len, &m1, peer, peer_al, pub_r, dhkey,
					&ctx->bss[i], combined_fh_bh, false, single_m2_for_8step,
					m2_buf, sizeof(m2_buf), &m2_len,
					(built == 0) ? sess : NULL) &&
		    tlv_put(tlvs, sizeof(tlvs), &off, TLV_WSC, m2_buf, (uint16_t)m2_len)) {
			built++;
			if (combined_fh_bh)
				assigned_combined_bh = true;
			if (single_m2_for_8step)
				break;
		}
	}

	if (built == 0) {
		size_t m2_len = 0;
		struct i1905_bss_cfg dummy;
		memset(&dummy, 0, sizeof(dummy));
		if (build_single_wsc_m2(ctx, m1_raw, m1_len, &m1, peer, peer_al, pub_r, dhkey,
					&dummy, false, true, single_m2_for_8step,
					m2_buf, sizeof(m2_buf), &m2_len, sess))
			(void)tlv_put(tlvs, sizeof(tlvs), &off, TLV_WSC, m2_buf, (uint16_t)m2_len);
	}
	zm_memzero_explicit(dhkey, sizeof(dhkey));

	if (is_tp_ez) {
		(void)tlv_put_tplink_common_tail(ctx, tlvs, sizeof(tlvs), &off);
	} else {
		if (peer && peer->map_profile >= 2U)
			(void)tlv_put_r2_vlan_policy(ctx, tlvs, sizeof(tlvs), &off);
		(void)tlv_put_zte_dev_iden_ext_peer(ctx, peer, tlvs, sizeof(tlvs), &off);
	}

	if (off > 0 && send_cmdu_tlvs(ctx, rx_ifindex, src_mac,
				      CMDU_AP_AUTOCONFIG_WSC, rx_mid,
				      false, tlvs, off) == 0) {
		emit_diag_event(ctx, now_mono, src_mac, rx_ifname, "wsc_m2",
				single_m2_for_8step ? "M1->M2 (8-step) sent" : "M1->M2 (2-step) sent");
		if (peer) {
			peer->wsc_last_stage = 2U;
			/* 2-step Agents (ZTE/Multi-AP) complete at M2; TP-Link upgrades to 8/15 on M8/Done */
			if (!single_m2_for_8step) {
				peer->wsc_provisioned = true;
				enroll_mac_runtime(ctx, peer, peer_al, rx_ifname);
			}
		}
		if (ctx->ev_cb && now_mono < ctx->pair_until_mono) {
			char pjson[160];
			snprintf(pjson, sizeof(pjson),
				 "{\"step\":1,\"vendor\":\"%.*s\",\"model\":\"%.*s\"}",
				 40, peer ? peer->vendor : "1905",
				 40, peer ? peer->model : "Agent");
			ctx->ev_cb(ctx->cb_priv, "wsc_pair_progress", peer_al, rx_ifname, pjson);
		}
		if (!single_m2_for_8step)
			(void)i1905_send_policy_config(ctx, peer_al);
	}
}

/*
 * WSC M3 -> M4 (S1-PRE-04, D4-004):
 * Verify M3 Authenticator over M2 || M3*, store E-Hash1/E-Hash2, send R-Hash1/R-Hash2 + Encrypted(R-S1).
 */
static void handle_controller_wsc_m3(struct i1905_ctx *ctx, int rx_ifindex,
				     const char *rx_ifname, const uint8_t src_mac[6],
				     uint16_t rx_mid, const uint8_t *m3, size_t m3_len,
				     int64_t now_mono)
{
	size_t off = 0, auth_off = 0, poff = 0, clen = 0, m4_off = 0, tlv_off = 0;
	bool has_n2 = false, has_eh1 = false, has_eh2 = false, has_auth = false;
	uint8_t n2[16], eh1[32], eh2[32], rx_auth[8], calc_hmac[32];
	uint8_t r_hash1[32], r_hash2[32], iv[16], plain[96], enc[128], m4[512], tlvs[600];
	static const uint8_t wsc_v2_ext[6] = { 0x00, 0x37, 0x2A, 0x00, 0x01, 0x20 };

	while (off + 4U <= m3_len) {
		uint16_t attr = rd_be16(m3 + off);
		uint16_t alen = rd_be16(m3 + off + 2U);
		if (off + 4U + alen > m3_len)
			return;
		const uint8_t *av = m3 + off + 4U;
		if (attr == 0x1039U && alen == 16U) { memcpy(n2, av, 16); has_n2 = true; }
		else if (attr == 0x1014U && alen == 32U) { memcpy(eh1, av, 32); has_eh1 = true; }
		else if (attr == 0x1015U && alen == 32U) { memcpy(eh2, av, 32); has_eh2 = true; }
		else if (attr == 0x1005U && alen == 8U) {
			auth_off = off;
			memcpy(rx_auth, av, 8);
			has_auth = true;
		}
		off += 4U + alen;
	}
	if (!has_n2 || !has_eh1 || !has_eh2 || !has_auth || m3_len > 1024U)
		return;

	struct wsc_registrar_sess *s = wsc_find_sess(ctx, src_mac, n2, now_mono);
	if (!s || s->stage != 2U) {
		emit_diag_event(ctx, now_mono, src_mac, rx_ifname, "wsc_m3_err", "no sess or stage!=2");
		return;
	}

	zm_hmac_sha256_2(s->auth_key, 32, s->last_msg, s->last_msg_len, m3, auth_off, calc_hmac);
	if (!zm_const_time_eq(rx_auth, calc_hmac, 8)) {
		emit_diag_event(ctx, now_mono, src_mac, rx_ifname, "wsc_m3_err", "M3 auth HMAC mismatch");
		return;
	}

	memcpy(s->e_hash1, eh1, 32);
	memcpy(s->e_hash2, eh2, 32);
	zm_wsc_secret_hash(s->auth_key, s->r_s1, s->psk1, s->pke, s->pkr, r_hash1);
	zm_wsc_secret_hash(s->auth_key, s->r_s2, s->psk2, s->pke, s->pkr, r_hash2);

	if (zm_csprng(iv, 16) < 0)
		return;
	if (!wsc_put(plain, sizeof(plain), &poff, 0x103FU, s->r_s1, 16) ||
	    !wsc_put(plain, sizeof(plain), &poff, 0x1049U, wsc_v2_ext, sizeof(wsc_v2_ext)))
		return;
	zm_hmac_sha256(s->auth_key, 32, plain, poff, calc_hmac);
	if (!wsc_put(plain, sizeof(plain), &poff, 0x101EU, calc_hmac, 8))
		return;

	memcpy(enc, iv, 16);
	if (zm_aes128_cbc_encrypt_pkcs7(s->kw_key, iv, plain, poff,
					enc + 16, sizeof(enc) - 16, &clen) < 0)
		return;

	if (!wsc_put_u8(m4, sizeof(m4), &m4_off, 0x104AU, 0x10U) ||
	    !wsc_put_u8(m4, sizeof(m4), &m4_off, 0x1022U, WSC_MSG_M4) ||
	    !wsc_put(m4, sizeof(m4), &m4_off, 0x101AU, s->n1, 16) ||
	    !wsc_put(m4, sizeof(m4), &m4_off, 0x103DU, r_hash1, 32) ||
	    !wsc_put(m4, sizeof(m4), &m4_off, 0x103EU, r_hash2, 32) ||
	    !wsc_put(m4, sizeof(m4), &m4_off, 0x1018U, enc, (uint16_t)(16U + clen)) ||
	    !wsc_put(m4, sizeof(m4), &m4_off, 0x1049U, wsc_v2_ext, sizeof(wsc_v2_ext)))
		return;

	zm_hmac_sha256_2(s->auth_key, 32, m3, m3_len, m4, m4_off, calc_hmac);
	if (!wsc_put(m4, sizeof(m4), &m4_off, 0x1005U, calc_hmac, 8))
		return;

	if (s->is_tplink_ez) {
		uint8_t b_one = 0x01U;
		(void)tlv_put_tplink_sub(tlvs, sizeof(tlvs), &tlv_off, 0x92U, &b_one, 1U);
	}
	if (s->has_ruid)
		(void)tlv_put(tlvs, sizeof(tlvs), &tlv_off, TLV_MAP_AP_RADIO_IDENTIFIER, s->ruid, 6);
	if (tlv_put(tlvs, sizeof(tlvs), &tlv_off, TLV_WSC, m4, (uint16_t)m4_off) &&
	    (!s->is_tplink_ez || tlv_put_tplink_common_tail(ctx, tlvs, sizeof(tlvs), &tlv_off)) &&
	    send_cmdu_tlvs(ctx, rx_ifindex, src_mac, CMDU_AP_AUTOCONFIG_WSC,
			   rx_mid, false, tlvs, tlv_off) == 0) {
		memcpy(s->last_msg, m4, m4_off);
		s->last_msg_len = m4_off;
		s->stage = 4U;
		s->ts_mono = now_mono;
		emit_diag_event(ctx, now_mono, src_mac, rx_ifname, "wsc_m4", "M3->M4 OK");
	}
	zm_memzero_explicit(plain, sizeof(plain));
}

/*
 * WSC M5 -> M6 (S1-PRE-04, D4-005):
 * Verify M5 Authenticator over M4 || M5*, decrypt E-S1 & verify E-Hash1, send Encrypted(R-S2).
 */
static void handle_controller_wsc_m5(struct i1905_ctx *ctx, int rx_ifindex,
				     const char *rx_ifname, const uint8_t src_mac[6],
				     uint16_t rx_mid, const uint8_t *m5, size_t m5_len,
				     int64_t now_mono)
{
	size_t off = 0, auth_off = 0, enc_len = 0, plen = 0;
	bool has_n2 = false, has_auth = false, has_es1 = false, kw_ok = false;
	const uint8_t *enc_ptr = NULL;
	uint8_t n2[16], rx_auth[8], calc_hmac[32], es1[16], plain[256];
	static const uint8_t wsc_v2_ext[6] = { 0x00, 0x37, 0x2A, 0x00, 0x01, 0x20 };

	while (off + 4U <= m5_len) {
		uint16_t attr = rd_be16(m5 + off);
		uint16_t alen = rd_be16(m5 + off + 2U);
		if (off + 4U + alen > m5_len)
			return;
		const uint8_t *av = m5 + off + 4U;
		if (attr == 0x1039U && alen == 16U) { memcpy(n2, av, 16); has_n2 = true; }
		else if (attr == 0x1018U && alen >= 32U) { enc_ptr = av; enc_len = alen; }
		else if (attr == 0x1005U && alen == 8U) {
			auth_off = off;
			memcpy(rx_auth, av, 8);
			has_auth = true;
		}
		off += 4U + alen;
	}
	if (!has_n2 || !has_auth || !enc_ptr || ((enc_len - 16U) & 15U) != 0 || m5_len > 1024U)
		return;

	struct wsc_registrar_sess *s = wsc_find_sess(ctx, src_mac, n2, now_mono);
	if (!s || s->stage != 4U) {
		emit_diag_event(ctx, now_mono, src_mac, rx_ifname, "wsc_m5_err", "no sess or stage!=4");
		return;
	}

	zm_hmac_sha256_2(s->auth_key, 32, s->last_msg, s->last_msg_len, m5, auth_off, calc_hmac);
	if (!zm_const_time_eq(rx_auth, calc_hmac, 8)) {
		emit_diag_event(ctx, now_mono, src_mac, rx_ifname, "wsc_m5_err", "M5 auth HMAC mismatch");
		return;
	}

	if (zm_aes128_cbc_decrypt_pkcs7(s->kw_key, enc_ptr, enc_ptr + 16U, enc_len - 16U,
					plain, sizeof(plain), &plen) < 0) {
		emit_diag_event(ctx, now_mono, src_mac, rx_ifname, "wsc_m5_err", "M5 AES decrypt fail");
		return;
	}

	size_t soff = 0;
	while (soff + 4U <= plen) {
		uint16_t sa = rd_be16(plain + soff);
		uint16_t sl = rd_be16(plain + soff + 2U);
		if (soff + 4U + sl > plen)
			break;
		const uint8_t *sv = plain + soff + 4U;
		if (sa == 0x1016U && sl == 16U) {
			memcpy(es1, sv, 16);
			has_es1 = true;
		} else if (sa == 0x101EU && sl == 8U) {
			zm_hmac_sha256(s->auth_key, 32, plain, soff, calc_hmac);
			kw_ok = zm_const_time_eq(sv, calc_hmac, 8);
		}
		soff += 4U + sl;
	}
	zm_memzero_explicit(plain, sizeof(plain));
	if (!has_es1 || !kw_ok)
		return;

	zm_wsc_secret_hash(s->auth_key, es1, s->psk1, s->pke, s->pkr, calc_hmac);
	zm_memzero_explicit(es1, sizeof(es1));
	if (!zm_const_time_eq(calc_hmac, s->e_hash1, 32)) {
		emit_diag_event(ctx, now_mono, src_mac, rx_ifname, "wsc_m5_err", "M5 E-Hash1 mismatch");
		return;
	}

	uint8_t iv[16], p6[96], enc6[128], m6[512], tlvs[600];
	size_t poff = 0, clen = 0, m6_off = 0, tlv_off = 0;

	if (zm_csprng(iv, 16) < 0)
		return;
	if (!wsc_put(p6, sizeof(p6), &poff, 0x1040U, s->r_s2, 16) ||
	    !wsc_put(p6, sizeof(p6), &poff, 0x1049U, wsc_v2_ext, sizeof(wsc_v2_ext)))
		return;
	zm_hmac_sha256(s->auth_key, 32, p6, poff, calc_hmac);
	if (!wsc_put(p6, sizeof(p6), &poff, 0x101EU, calc_hmac, 8))
		return;

	memcpy(enc6, iv, 16);
	if (zm_aes128_cbc_encrypt_pkcs7(s->kw_key, iv, p6, poff,
					enc6 + 16, sizeof(enc6) - 16, &clen) < 0)
		return;
	zm_memzero_explicit(p6, sizeof(p6));

	if (!wsc_put_u8(m6, sizeof(m6), &m6_off, 0x104AU, 0x10U) ||
	    !wsc_put_u8(m6, sizeof(m6), &m6_off, 0x1022U, WSC_MSG_M6) ||
	    !wsc_put(m6, sizeof(m6), &m6_off, 0x101AU, s->n1, 16) ||
	    !wsc_put(m6, sizeof(m6), &m6_off, 0x1018U, enc6, (uint16_t)(16U + clen)) ||
	    !wsc_put(m6, sizeof(m6), &m6_off, 0x1049U, wsc_v2_ext, sizeof(wsc_v2_ext)))
		return;

	zm_hmac_sha256_2(s->auth_key, 32, m5, m5_len, m6, m6_off, calc_hmac);
	if (!wsc_put(m6, sizeof(m6), &m6_off, 0x1005U, calc_hmac, 8))
		return;

	if (s->is_tplink_ez) {
		uint8_t b_one = 0x01U;
		(void)tlv_put_tplink_sub(tlvs, sizeof(tlvs), &tlv_off, 0x92U, &b_one, 1U);
	}
	if (s->has_ruid)
		(void)tlv_put(tlvs, sizeof(tlvs), &tlv_off, TLV_MAP_AP_RADIO_IDENTIFIER, s->ruid, 6);
	if (tlv_put(tlvs, sizeof(tlvs), &tlv_off, TLV_WSC, m6, (uint16_t)m6_off) &&
	    (!s->is_tplink_ez || tlv_put_tplink_common_tail(ctx, tlvs, sizeof(tlvs), &tlv_off)) &&
	    send_cmdu_tlvs(ctx, rx_ifindex, src_mac, CMDU_AP_AUTOCONFIG_WSC,
			   rx_mid, false, tlvs, tlv_off) == 0) {
		memcpy(s->last_msg, m6, m6_off);
		s->last_msg_len = m6_off;
		s->stage = 6U;
		s->ts_mono = now_mono;
		emit_diag_event(ctx, now_mono, src_mac, rx_ifname, "wsc_m6", "M5->M6 OK");
	}
}

/*
 * Append one standard WSC 2.0 §8.5.8 `0x100E Credential` container into M8 plaintext
 * (S1-PRE-05, D4-007).
 */
static bool wsc_put_m8_credential(uint8_t *plain, size_t plain_cap, size_t *poff,
				  uint8_t net_idx, const struct i1905_bss_cfg *bss,
				  bool teardown, bool allow_bh_share, uint16_t m1_auth_flags,
				  const uint8_t enrollee_mac[6])
{
	uint8_t cred[256];
	size_t coff = 0;
	const char *ssid = teardown ? "TEARDOWN" : bss->ssid;
	const char *key = (teardown || bss->wsc_auth == 0x0001U) ? "" : bss->key;
	uint16_t auth_t = 0x0001U;
	uint16_t encr_t = 0x0001U;

	if (!teardown && key[0] != '\0') {
		uint16_t want = bss->wsc_auth ? bss->wsc_auth : 0x0020U;
		if ((want == 0x0060U || want == 0x0040U) && (m1_auth_flags & 0x0040U))
			auth_t = want;
		else
			auth_t = 0x0020U;
		encr_t = 0x0008U;
	}

	uint8_t map_ext[12] = {
		WFA_WSC_OUI[0], WFA_WSC_OUI[1], WFA_WSC_OUI[2],
		0x00, 0x01, 0x20, /* Version2 = 2.0 */
		0x01, 0x01, 0x01, /* NetworkKeyShareable = TRUE */
		0x06, 0x01,
		teardown ? 0x10U : (bss->is_backhaul ? 0x40U : (allow_bh_share ? 0x60U : 0x20U))
	};

	if (!wsc_put_u8(cred, sizeof(cred), &coff, 0x1026U, net_idx) ||
	    !wsc_put(cred, sizeof(cred), &coff, 0x1045U, ssid, (uint16_t)strlen(ssid)) ||
	    !wsc_put_be16(cred, sizeof(cred), &coff, 0x1003U, auth_t) ||
	    !wsc_put_be16(cred, sizeof(cred), &coff, 0x100FU, encr_t) ||
	    !wsc_put_u8(cred, sizeof(cred), &coff, 0x1028U, 1U) ||
	    !wsc_put(cred, sizeof(cred), &coff, 0x1027U, key, (uint16_t)strlen(key)) ||
	    !wsc_put(cred, sizeof(cred), &coff, 0x1020U, enrollee_mac, 6) ||
	    !wsc_put(cred, sizeof(cred), &coff, 0x1049U, map_ext, sizeof(map_ext)))
		return false;

	bool ok = wsc_put(plain, plain_cap, poff, 0x100EU, cred, (uint16_t)coff);
	zm_memzero_explicit(cred, sizeof(cred));
	return ok;
}

static size_t json_escape_copy(char *dst, size_t cap, const char *src)
{
	size_t o = 0;

	if (!src) {
		if (cap > 0)
			dst[0] = '\0';
		return 0;
	}
	for (size_t i = 0; src[i] != '\0' && o + 2U < cap; i++) {
		unsigned char c = (unsigned char)src[i];
		if (c == '"' || c == '\\') {
			if (o + 3U >= cap)
				break;
			dst[o++] = '\\';
			dst[o++] = (char)c;
		} else if (c >= 0x20U) {
			dst[o++] = (char)c;
		}
	}
	if (cap > 0)
		dst[o] = '\0';
	return o;
}

/*
 * Build clean-room TP-Link EasyMesh (易展) M8 Credential (0x100E) + cap_al_mac:
 *  - Inside 0x100E: 0x1026/0x1045/0x1003/0x100F/0x1027, 0x1049 V1 Identity IE
 *    (CRC-32 of PKr embedded at payload[4,6,8,10]), V2 sub 0x03 (32B Mesh token),
 *    V2 sub 0x04 (identity_ver=0x0000), V2 sub 0x02 (LZMA1-compressed CSM v1
 *    wireless JSON), and 0x1020 MACAddress.
 *  - Outside 0x100E: 0x1049 V2 sub 0x06 (cap_al_mac).
 */
static void tp_select_host_bss(const struct i1905_ctx *ctx,
			       const struct i1905_bss_cfg **out_2g,
			       const struct i1905_bss_cfg **out_5g,
			       bool *out_bs_enable)
{
	const struct i1905_bss_cfg *b2 = NULL;
	const struct i1905_bss_cfg *b5 = NULL;

	if (ctx) {
		for (uint8_t i = 0; i < ctx->bss_count && i < I1905_MAX_BSS_SLOTS; i++) {
			const struct i1905_bss_cfg *slot = &ctx->bss[i];
			if (!slot->enabled || slot->is_backhaul || slot->ssid[0] == '\0')
				continue;
			if (!b2 && (slot->band_mask & 0x01U) != 0U)
				b2 = slot;
			if (!b5 && (slot->band_mask & 0x02U) != 0U)
				b5 = slot;
		}
	}

	bool bs_en = false;
	if (ctx && ctx->smart_connect && b2 && b5) {
		if (b2 == b5 ||
		    (strcmp(b2->ssid, b5->ssid) == 0 &&
		     strcmp(b2->key, b5->key) == 0 &&
		     b2->wsc_auth == b5->wsc_auth &&
		     b2->hidden == b5->hidden))
			bs_en = true;
	}

	if (out_2g)
		*out_2g = b2;
	if (out_5g)
		*out_5g = b5;
	if (out_bs_enable)
		*out_bs_enable = bs_en;
}

static const char *tp_auth_str(uint16_t wsc_auth, bool compat_psk)
{
	if (!compat_psk && (wsc_auth == 0x0060U || wsc_auth == 0x0040U))
		return "3"; /* WPA2-PSK / WPA3-SAE (TL-7DR6430 wireless.cap) */
	return "0"; /* WPA-PSK / WPA2-PSK */
}

static int tp_fmt_band_fields(char *dst, size_t cap,
			      const struct i1905_bss_cfg *bss,
			      bool is_bs, bool bs_en, bool compat_psk)
{
	if (!bss || !bss->enabled || bss->ssid[0] == '\0') {
		if (is_bs)
			return snprintf(dst, cap, "\"bs_enable\":\"%s\",\"wifi_enable\":\"0\"",
					bs_en ? "1" : "0");
		return snprintf(dst, cap, "\"enable\":\"0\"");
	}

	char essid[132], ekey[132];
	const char *key = (bss->wsc_auth != 0x0001U) ? bss->key : "";
	bool has_key = (key[0] != '\0');
	const char *brd = bss->hidden ? "0" : "1";
	int n;

	json_escape_copy(essid, sizeof(essid), bss->ssid);
	json_escape_copy(ekey, sizeof(ekey), key);

	if (is_bs) {
		if (has_key)
			n = snprintf(dst, cap,
				     "\"bs_enable\":\"%s\",\"wifi_enable\":\"1\","
				     "\"ssid\":\"%s\",\"ssidbrd\":\"%s\","
				     "\"encryption\":\"1\",\"key\":\"%s\",\"auth\":\"%s\",\"cipher\":\"1\"",
				     bs_en ? "1" : "0", essid, brd, ekey,
				     tp_auth_str(bss->wsc_auth, compat_psk));
		else
			n = snprintf(dst, cap,
				     "\"bs_enable\":\"%s\",\"wifi_enable\":\"1\","
				     "\"ssid\":\"%s\",\"ssidbrd\":\"%s\","
				     "\"encryption\":\"0\",\"key\":\"\"",
				     bs_en ? "1" : "0", essid, brd);
	} else {
		if (has_key)
			n = snprintf(dst, cap,
				     "\"enable\":\"1\",\"ssid\":\"%s\",\"ssidbrd\":\"%s\","
				     "\"encryption\":\"1\",\"key\":\"%s\",\"auth\":\"%s\",\"cipher\":\"1\"",
				     essid, brd, ekey,
				     tp_auth_str(bss->wsc_auth, compat_psk));
		else
			n = snprintf(dst, cap,
				     "\"enable\":\"1\",\"ssid\":\"%s\",\"ssidbrd\":\"%s\","
				     "\"encryption\":\"0\",\"key\":\"\"",
				     essid, brd);
	}

	zm_memzero_explicit(ekey, sizeof(ekey));
	return n;
}

static int tp_build_wireless_json(const struct i1905_ctx *ctx,
				  bool for_m8, bool compat_psk, bool bands_only,
				  char *out, size_t out_cap)
{
	const struct i1905_bss_cfg *b2 = NULL;
	const struct i1905_bss_cfg *b5 = NULL;
	bool bs_en = false;
	char f_bs[340], f_2g[320], f_5g[320];
	int n_bs = 0, n_2g = 0, n_5g = 0, jn = -1;

	tp_select_host_bss(ctx, &b2, &b5, &bs_en);

	if (!for_m8 && !b2 && !b5) {
		return snprintf(out, out_cap,
				"{\"method\":\"set\",\"wireless\":{"
				"\"wlan_bs\":{\"wifi_enable\":\"0\"},"
				"\"wlan_host_2g\":{\"enable\":\"0\"},"
				"\"wlan_host_5g\":{\"enable\":\"0\"}}}");
	}

	const struct i1905_bss_cfg *bs_ref = b2 ? b2 : b5;
	struct i1905_bss_cfg fallback_bss;
	if (for_m8 && !b2 && !b5) {
		memset(&fallback_bss, 0, sizeof(fallback_bss));
		fallback_bss.enabled = true;
		snprintf(fallback_bss.ssid, sizeof(fallback_bss.ssid), "ZWRT");
		fallback_bss.wsc_auth = 0x0001U;
		b2 = &fallback_bss;
		b5 = &fallback_bss;
		bs_ref = &fallback_bss;
		bs_en = ctx ? ctx->smart_connect : true;
	}

	if (!bands_only) {
		if (!for_m8 && !bs_en) {
			n_bs = snprintf(f_bs, sizeof(f_bs), "\"bs_enable\":\"0\",\"wifi_enable\":\"1\"");
		} else {
			n_bs = tp_fmt_band_fields(f_bs, sizeof(f_bs), bs_ref,
						  true, bs_en, compat_psk);
		}
	}
	n_2g = tp_fmt_band_fields(f_2g, sizeof(f_2g), b2, false, false, compat_psk);
	n_5g = tp_fmt_band_fields(f_5g, sizeof(f_5g), b5, false, false, compat_psk);

	if ((!bands_only && (n_bs <= 0 || (size_t)n_bs >= sizeof(f_bs))) ||
	    n_2g <= 0 || (size_t)n_2g >= sizeof(f_2g) ||
	    n_5g <= 0 || (size_t)n_5g >= sizeof(f_5g)) {
		jn = -1;
	} else if (for_m8) {
		jn = snprintf(out, out_cap,
			      "{\"wifi-web\":{"
			      "\"wlan_bs\":{%s},"
			      "\"wlan_host_2g\":{%s},"
			      "\"wlan_host_5g\":{%s}}}",
			      f_bs, f_2g, f_5g);
	} else if (bands_only) {
		jn = snprintf(out, out_cap,
			      "{\"method\":\"set\",\"wireless\":{"
			      "\"wlan_host_2g\":{%s},"
			      "\"wlan_host_5g\":{%s}}}",
			      f_2g, f_5g);
	} else {
		jn = snprintf(out, out_cap,
			      "{\"method\":\"set\",\"wireless\":{"
			      "\"wlan_bs\":{%s},"
			      "\"wlan_host_2g\":{%s},"
			      "\"wlan_host_5g\":{%s}}}",
			      f_bs, f_2g, f_5g);
	}

	zm_memzero_explicit(f_bs, sizeof(f_bs));
	zm_memzero_explicit(f_2g, sizeof(f_2g));
	zm_memzero_explicit(f_5g, sizeof(f_5g));
	if (jn <= 0 || (size_t)jn >= out_cap)
		return -1;
	return jn;
}

/*
 * Build TP-Link EasyMesh (TL-7DR6430 dms) M8 encrypted settings plaintext.
 * Clean-room interoperable layout derived from WSC 2.0 + TP-Link public CSM v1:
 *  - 0x100E Credential containing: 0x1026/0x1045/0x1003/0x100F/0x1027 (hidden
 *    backhaul credential & mesh_id), 0x1049 V1 Identity IE (CRC-32 of PKr),
 *    V2 sub 0x03 (32B Mesh token), V2 sub 0x04 (identity_ver=0x0000),
 *    V2 sub 0x02 (LZMA1-compressed CSM v1 wireless JSON), and 0x1020 MACAddress.
 *  - Outside 0x100E: 0x1049 V2 sub 0x06 (cap_al_mac).
 */
static bool wsc_put_tplink_m8_credential(const struct i1905_ctx *ctx,
					 const struct wsc_registrar_sess *s,
					 uint8_t *plain, size_t plain_cap,
					 size_t *poff)
{
	uint8_t cred[1152];
	size_t coff = 0;
	const struct i1905_bss_cfg *b2 = NULL;
	const struct i1905_bss_cfg *b5 = NULL;
	bool bs_en = false;
	tp_select_host_bss(ctx, &b2, &b5, &bs_en);
	const struct i1905_bss_cfg *primary = b2 ? b2 : b5;
	const char *ssid = (primary && primary->ssid[0] != '\0') ? primary->ssid : "ZWRT";
	const char *tok_seed = (ctx->tp_token_ssid[0] != '\0') ? ctx->tp_token_ssid : ssid;
	const char *key = (primary && primary->wsc_auth != 0x0001U) ? primary->key : "";
	bool has_key = (key[0] != '\0');
	uint8_t mid_buf[9];
	char bh_ssid[9];
	const char *bh_key = (has_key && strlen(key) >= 8U) ? key : "ZWRT666E12345678";
	uint16_t auth_t = 0x0020U; /* WPA2-PSK for hidden backhaul credential */
	uint16_t encr_t = 0x0008U; /* AES */

	build_tplink_ctrl_mesh_id(ctx, mid_buf);
	memcpy(bh_ssid, mid_buf + 1U, 8U);
	bh_ssid[8] = '\0';

	/* 1. Build TPDS wireless JSON inside CSM v1 container (84B header + 34B mod header + JSON) */
	char jbuf[1088];
	int jn = tp_build_wireless_json(ctx, true, false, false, jbuf, sizeof(jbuf));
	if (jn <= 0 || (size_t)jn >= sizeof(jbuf)) {
		zm_memzero_explicit(jbuf, sizeof(jbuf));
		return false;
	}

	uint8_t uncomp[1280];
	size_t mod_payload_len = 34U + (size_t)jn;
	size_t uncomp_len = 84U + mod_payload_len;
	if (uncomp_len > sizeof(uncomp)) {
		zm_memzero_explicit(jbuf, sizeof(jbuf));
		return false;
	}
	memset(uncomp, 0, 84U + 34U);
	wr_be16(uncomp + 80U, 1U); /* module_count = 1 */
	wr_be16(uncomp + 82U, (uint16_t)mod_payload_len);
	memcpy(uncomp + 84U, "wireless", 8U);
	wr_be16(uncomp + 116U, (uint16_t)jn);
	memcpy(uncomp + 118U, jbuf, (size_t)jn);
	zm_md5(uncomp + 84U, mod_payload_len, uncomp);

	uint8_t cfg_blob[840];
	size_t lzma_len = 0;
	if (zm_lzma1_compress(uncomp, uncomp_len, cfg_blob + 8U,
			      sizeof(cfg_blob) - 8U, &lzma_len) < 0 ||
	    8U + lzma_len > sizeof(cfg_blob)) {
		zm_memzero_explicit(uncomp, sizeof(uncomp));
		zm_memzero_explicit(jbuf, sizeof(jbuf));
		return false;
	}
	wr_be32(cfg_blob, (uint32_t)uncomp_len);
	wr_be32(cfg_blob + 4U, (uint32_t)lzma_len);
	size_t cfg_blob_len = 8U + lzma_len;
	zm_memzero_explicit(uncomp, sizeof(uncomp));
	zm_memzero_explicit(jbuf, sizeof(jbuf));

	/* 2. Build 0x1049 V1 Identity IE: CRC-32(PKr, 192) LE bytes at payload[4,6,8,10] */
	uint8_t tp_v1[25];
	tp_v1[0] = 0x00U; tp_v1[1] = 0x0AU; tp_v1[2] = 0xEBU;
	tp_v1[3] = 0x00U; tp_v1[4] = 0x00U; tp_v1[5] = 0x02U; tp_v1[6] = 0x01U;
	tp_v1[7] = 0x01U; tp_v1[8] = 0x10U;
	if (zm_csprng(tp_v1 + 9U, 16U) < 0)
		memset(tp_v1 + 9U, 0xA5, 16U);
	uint32_t pkr_crc = zm_crc32(s->pkr, ZM_DH1536_PUB_LEN);
	tp_v1[9U + 4U]  = (uint8_t)(pkr_crc & 0xFFU);
	tp_v1[9U + 6U]  = (uint8_t)((pkr_crc >> 8) & 0xFFU);
	tp_v1[9U + 8U]  = (uint8_t)((pkr_crc >> 16) & 0xFFU);
	tp_v1[9U + 10U] = (uint8_t)((pkr_crc >> 24) & 0xFFU);

	/* 3. Build 0x1049 V2 sub 0x03 (32B wired identity_token) */
	uint8_t tp_tok[42];
	tp_tok[0] = 0x00U; tp_tok[1] = 0x0AU; tp_tok[2] = 0xEBU;
	tp_tok[3] = 0x00U; tp_tok[4] = 0x00U; tp_tok[5] = 0x02U; tp_tok[6] = 0x02U;
	tp_tok[7] = 0x03U; tp_tok[8] = 0x00U; tp_tok[9] = 0x20U;
	build_tplink_identity_token(ctx, tok_seed, tp_tok + 10U);

	/* 4. Build 0x1049 V2 sub 0x04 (identity_ver = 0x0000) */
	static const uint8_t tp_ver[12] = {
		0x00U, 0x0AU, 0xEBU, 0x00U, 0x00U, 0x02U, 0x02U,
		0x04U, 0x00U, 0x02U, 0x00U, 0x00U
	};

	/* 5. Build 0x1049 V2 sub 0x02 (WPS_TP_ID_JSON_CONFIG) */
	uint8_t tp_cfg[864];
	if (12U + cfg_blob_len > sizeof(tp_cfg))
		return false;
	tp_cfg[0] = 0x00U; tp_cfg[1] = 0x0AU; tp_cfg[2] = 0xEBU;
	tp_cfg[3] = 0x00U; tp_cfg[4] = 0x00U; tp_cfg[5] = 0x02U; tp_cfg[6] = 0x02U;
	tp_cfg[7] = 0x02U;
	wr_be16(tp_cfg + 8U, (uint16_t)(cfg_blob_len + 2U));
	wr_be16(tp_cfg + 10U, (uint16_t)cfg_blob_len);
	memcpy(tp_cfg + 12U, cfg_blob, cfg_blob_len);

	/* 6. Assemble 0x100E Credential: 0x1045/0x1027 set hidden backhaul & self_device->network_id */
	bool ok = wsc_put_u8(cred, sizeof(cred), &coff, 0x1026U, 1U) &&
		  wsc_put(cred, sizeof(cred), &coff, 0x1045U, bh_ssid, 8U) &&
		  wsc_put_be16(cred, sizeof(cred), &coff, 0x1003U, auth_t) &&
		  wsc_put_be16(cred, sizeof(cred), &coff, 0x100FU, encr_t) &&
		  wsc_put(cred, sizeof(cred), &coff, 0x1027U, bh_key, (uint16_t)strlen(bh_key)) &&
		  wsc_put(cred, sizeof(cred), &coff, 0x1049U, tp_v1, sizeof(tp_v1)) &&
		  wsc_put(cred, sizeof(cred), &coff, 0x1049U, tp_tok, sizeof(tp_tok)) &&
		  wsc_put(cred, sizeof(cred), &coff, 0x1049U, tp_ver, sizeof(tp_ver)) &&
		  wsc_put(cred, sizeof(cred), &coff, 0x1049U, tp_cfg, (uint16_t)(12U + cfg_blob_len)) &&
		  wsc_put(cred, sizeof(cred), &coff, 0x1020U, s->m1_mac, 6U) &&
		  wsc_put(plain, plain_cap, poff, 0x100EU, cred, (uint16_t)coff);

	/* 7. Outside 0x100E: 0x1049 V2 sub 0x06 (cap_al_mac) */
	if (ok) {
		uint8_t tp_cap[16];
		tp_cap[0] = 0x00U; tp_cap[1] = 0x0AU; tp_cap[2] = 0xEBU;
		tp_cap[3] = 0x00U; tp_cap[4] = 0x00U; tp_cap[5] = 0x02U; tp_cap[6] = 0x02U;
		tp_cap[7] = 0x06U; tp_cap[8] = 0x00U; tp_cap[9] = 0x06U;
		memcpy(tp_cap + 10U, ctx->al_mac, 6U);
		ok = wsc_put(plain, plain_cap, poff, 0x1049U, tp_cap, sizeof(tp_cap));
	}

	zm_memzero_explicit(cred, sizeof(cred));
	zm_memzero_explicit(tp_cfg, sizeof(tp_cfg));
	zm_memzero_explicit(cfg_blob, sizeof(cfg_blob));
	return ok;
}

/*
 * WSC M7 -> M8 (S1-PRE-04/05/20, D4-006/007):
 * Verify M7 Authenticator over M6 || M7*, decrypt E-S2 & verify E-Hash2,
 * build M8 containing nested 0x100E Credential containers for Fronthaul + Guest + Backhaul.
 */
static void handle_controller_wsc_m7(struct i1905_ctx *ctx, int rx_ifindex,
				     const char *rx_ifname, const uint8_t src_mac[6],
				     uint16_t rx_mid, const uint8_t *m7, size_t m7_len,
				     int64_t now_mono)
{
	size_t off = 0, auth_off = 0, enc_len = 0, plen = 0;
	bool has_n2 = false, has_auth = false, has_es2 = false, kw_ok = false;
	bool has_vs_oui = false;
	uint8_t vs_raw[2][64];
	size_t vs_raw_len[2] = { 0, 0 };
	unsigned int vs_cnt = 0;
	char attr_list[64] = { 0 };
	size_t attr_off = 0;
	const uint8_t *enc_ptr = NULL;
	uint8_t n2[16], rx_auth[8], calc_hmac[32], es2[16], plain[1024];
	static const uint8_t wsc_v2_ext[6] = { 0x00, 0x37, 0x2A, 0x00, 0x01, 0x20 };

	while (off + 4U <= m7_len) {
		uint16_t attr = rd_be16(m7 + off);
		uint16_t alen = rd_be16(m7 + off + 2U);
		if (off + 4U + alen > m7_len)
			return;
		const uint8_t *av = m7 + off + 4U;
		if (attr == 0x1039U && alen == 16U) { memcpy(n2, av, 16); has_n2 = true; }
		else if (attr == 0x1018U && alen >= 32U) { enc_ptr = av; enc_len = alen; }
		else if (attr == 0x1049U && alen >= 3U && memcmp(av, WFA_WSC_OUI, 3) != 0) {
			has_vs_oui = true;
			if (vs_cnt < 2U) {
				vs_raw_len[vs_cnt] = (alen > sizeof(vs_raw[0])) ? sizeof(vs_raw[0]) : (size_t)alen;
				memcpy(vs_raw[vs_cnt], av, vs_raw_len[vs_cnt]);
				vs_cnt++;
			}
		} else if (attr == 0x1005U && alen == 8U) {
			auth_off = off;
			memcpy(rx_auth, av, 8);
			has_auth = true;
		}
		off += 4U + alen;
	}
	if (!has_n2 || !has_auth || !enc_ptr || ((enc_len - 16U) & 15U) != 0 || m7_len > 1450U) {
		emit_diag_event(ctx, now_mono, src_mac, rx_ifname, "wsc_m7_err", "M7 bad attrs or len");
		return;
	}

	struct wsc_registrar_sess *s = wsc_find_sess(ctx, src_mac, n2, now_mono);
	if (!s || s->stage != 6U) {
		emit_diag_event(ctx, now_mono, src_mac, rx_ifname, "wsc_m7_err", "no sess or stage!=6");
		return;
	}

	zm_hmac_sha256_2(s->auth_key, 32, s->last_msg, s->last_msg_len, m7, auth_off, calc_hmac);
	if (!zm_const_time_eq(rx_auth, calc_hmac, 8)) {
		emit_diag_event(ctx, now_mono, src_mac, rx_ifname, "wsc_m7_err", "M7 auth HMAC mismatch");
		return;
	}

	if (zm_aes128_cbc_decrypt_pkcs7(s->kw_key, enc_ptr, enc_ptr + 16U, enc_len - 16U,
					plain, sizeof(plain), &plen) < 0) {
		emit_diag_event(ctx, now_mono, src_mac, rx_ifname, "wsc_m7_err", "M7 AES decrypt fail");
		return;
	}

	size_t soff = 0;
	while (soff + 4U <= plen) {
		uint16_t sa = rd_be16(plain + soff);
		uint16_t sl = rd_be16(plain + soff + 2U);
		if (soff + 4U + sl > plen)
			break;
		const uint8_t *sv = plain + soff + 4U;
		if (attr_off + 8U < sizeof(attr_list))
			attr_off += (size_t)snprintf(attr_list + attr_off, sizeof(attr_list) - attr_off,
						     "%s%04x(%u)", attr_off ? "," : "", sa, sl);
		if (sa == 0x1017U && sl == 16U) {
			memcpy(es2, sv, 16);
			has_es2 = true;
		} else if (sa == 0x1049U && sl >= 3U) {
			if (memcmp(sv, WFA_WSC_OUI, 3) != 0)
				has_vs_oui = true;
			if (vs_cnt < 2U) {
				vs_raw_len[vs_cnt] = (sl > sizeof(vs_raw[0])) ? sizeof(vs_raw[0]) : (size_t)sl;
				memcpy(vs_raw[vs_cnt], sv, vs_raw_len[vs_cnt]);
				vs_cnt++;
			}
		} else if (sa == 0x101EU && sl == 8U) {
			zm_hmac_sha256(s->auth_key, 32, plain, soff, calc_hmac);
			kw_ok = zm_const_time_eq(sv, calc_hmac, 8);
		}
		soff += 4U + sl;
	}
	zm_memzero_explicit(plain, sizeof(plain));
	if (!has_es2 || !kw_ok) {
		emit_diag_event(ctx, now_mono, src_mac, rx_ifname, "wsc_m7_err",
				!has_es2 ? "M7 missing E-S2" : "M7 KeyWrapAuth fail");
		return;
	}

	zm_wsc_secret_hash(s->auth_key, es2, s->psk2, s->pke, s->pkr, calc_hmac);
	zm_memzero_explicit(es2, sizeof(es2));
	if (!zm_const_time_eq(calc_hmac, s->e_hash2, 32)) {
		emit_diag_event(ctx, now_mono, src_mac, rx_ifname, "wsc_m7_err", "M7 E-Hash2 mismatch");
		return;
	}

	if (has_vs_oui || attr_off > 0) {
		char ddetail[168];
		snprintf(ddetail, sizeof(ddetail), "M7 attrs=[%s] vs_cnt=%u", attr_list, vs_cnt);
		emit_diag_event(ctx, now_mono, src_mac, rx_ifname, "wsc_m7", ddetail);
		for (unsigned int k = 0; k < vs_cnt; k++) {
			char vhex[132] = { 0 };
			size_t vh = 0;
			for (size_t vi = 0; vi < vs_raw_len[k] && vi < 56U && vh + 3U < sizeof(vhex); vi++)
				vh += (size_t)snprintf(vhex + vh, sizeof(vhex) - vh, "%02x", vs_raw[k][vi]);
			snprintf(ddetail, sizeof(ddetail), "vs[%u](%zu)=%s", k, vs_raw_len[k], vhex);
			emit_diag_event(ctx, now_mono, src_mac, rx_ifname, "wsc_m7_vs", ddetail);
		}
	}

	uint8_t iv[16], p8[1280], enc8[1344], m8[1420], tlvs[1496];
	size_t poff = 0, clen = 0, m8_off = 0, tlv_off = 0;
	uint8_t target_band_mask = (s->rf_bands & 0x03U) ? (s->rf_bands & 0x03U) : 0x01U;
	uint8_t net_idx = 0;

	if (zm_csprng(iv, 16) < 0)
		return;

	if (s->is_tplink_ez) {
		if (!wsc_put_tplink_m8_credential(ctx, s, p8, sizeof(p8), &poff)) {
			emit_diag_event(ctx, now_mono, src_mac, rx_ifname, "wsc_m7_err",
					"TP-Link M8 credential build failed");
			zm_memzero_explicit(p8, sizeof(p8));
			return;
		}
		net_idx = 1U;
	} else {
		for (uint8_t i = 0; i < ctx->bss_count && i < I1905_MAX_BSS_SLOTS; i++) {
			if (!ctx->bss[i].enabled || !(ctx->bss[i].band_mask & target_band_mask))
				continue;
			/* Deduplicate identical SSID+key+role when dual-band M1 (0x03) matches Smart-Connect */
			bool dup = false;
			for (uint8_t j = 0; j < i; j++) {
				if (ctx->bss[j].enabled && (ctx->bss[j].band_mask & target_band_mask) &&
				    ctx->bss[j].is_backhaul == ctx->bss[i].is_backhaul &&
				    strcmp(ctx->bss[j].ssid, ctx->bss[i].ssid) == 0 &&
				    strcmp(ctx->bss[j].key, ctx->bss[i].key) == 0) {
					dup = true;
					break;
				}
			}
			if (dup)
				continue;
			if (wsc_put_m8_credential(p8, sizeof(p8), &poff, (uint8_t)(net_idx + 1U),
						  &ctx->bss[i], false, false, s->auth_flags, s->m1_mac))
				net_idx++;
		}

		if (net_idx == 0) {
			struct i1905_bss_cfg dummy;
			memset(&dummy, 0, sizeof(dummy));
			if (!wsc_put_m8_credential(p8, sizeof(p8), &poff, 1U,
						   &dummy, true, false, s->auth_flags, s->m1_mac))
				return;
		}
	}

	if (!wsc_put(p8, sizeof(p8), &poff, 0x1049U, wsc_v2_ext, sizeof(wsc_v2_ext))) {
		zm_memzero_explicit(p8, sizeof(p8));
		return;
	}
	zm_hmac_sha256(s->auth_key, 32, p8, poff, calc_hmac);
	if (!wsc_put(p8, sizeof(p8), &poff, 0x101EU, calc_hmac, 8)) {
		zm_memzero_explicit(p8, sizeof(p8));
		return;
	}

	memcpy(enc8, iv, 16);
	if (zm_aes128_cbc_encrypt_pkcs7(s->kw_key, iv, p8, poff,
					enc8 + 16, sizeof(enc8) - 16, &clen) < 0) {
		zm_memzero_explicit(p8, sizeof(p8));
		return;
	}
	zm_memzero_explicit(p8, sizeof(p8));

	if (!wsc_put_u8(m8, sizeof(m8), &m8_off, 0x104AU, 0x10U) ||
	    !wsc_put_u8(m8, sizeof(m8), &m8_off, 0x1022U, WSC_MSG_M8) ||
	    !wsc_put(m8, sizeof(m8), &m8_off, 0x101AU, s->n1, 16) ||
	    !wsc_put(m8, sizeof(m8), &m8_off, 0x1018U, enc8, (uint16_t)(16U + clen)) ||
	    !wsc_put(m8, sizeof(m8), &m8_off, 0x1049U, wsc_v2_ext, sizeof(wsc_v2_ext)))
		return;

	zm_hmac_sha256_2(s->auth_key, 32, m7, m7_len, m8, m8_off, calc_hmac);
	if (!wsc_put(m8, sizeof(m8), &m8_off, 0x1005U, calc_hmac, 8))
		return;

	if (s->is_tplink_ez) {
		uint8_t b_one = 0x01U;
		(void)tlv_put_tplink_sub(tlvs, sizeof(tlvs), &tlv_off, 0x92U, &b_one, 1U);
	}
	if (s->has_ruid)
		(void)tlv_put(tlvs, sizeof(tlvs), &tlv_off, TLV_MAP_AP_RADIO_IDENTIFIER, s->ruid, 6);
	if (tlv_put(tlvs, sizeof(tlvs), &tlv_off, TLV_WSC, m8, (uint16_t)m8_off) &&
	    (!s->is_tplink_ez || tlv_put_tplink_common_tail(ctx, tlvs, sizeof(tlvs), &tlv_off)) &&
	    send_cmdu_tlvs(ctx, rx_ifindex, src_mac, CMDU_AP_AUTOCONFIG_WSC,
			   rx_mid, false, tlvs, tlv_off) == 0) {
		s->stage = 8U;
		s->ts_mono = now_mono;
		struct i1905_peer *peer = find_peer_by_src_or_al(ctx, s->al_mac);
		if (peer) {
			peer->wsc_provisioned = true;
			peer->wsc_last_stage = 8U;
			enroll_mac_runtime(ctx, peer, s->al_mac, rx_ifname);
		}
		if (ctx->ev_cb) {
			char pjson[192];
			snprintf(pjson, sizeof(pjson),
				 "{\"step\":2,\"creds\":%u,\"vendor\":\"%.*s\",\"model\":\"%.*s\"}",
				 (unsigned int)net_idx,
				 40, peer ? peer->vendor : "TP-Link",
				 40, peer ? peer->model : "EasyMesh Agent");
			ctx->ev_cb(ctx->cb_priv, "wsc_m8_sent", s->al_mac, rx_ifname, pjson);
		}
		emit_diag_event(ctx, now_mono, src_mac, rx_ifname, "wsc_m8", "M7->M8 Credential push OK");
	}
}

static void handle_controller_wsc_done(struct i1905_ctx *ctx, int rx_ifindex,
				       const char *rx_ifname, const uint8_t src_mac[6],
				       uint16_t rx_mid, const uint8_t *msg, size_t msg_len,
				       int64_t now_mono)
{
	size_t off = 0, ack_off = 0, tlv_off = 0;
	bool has_n1 = false, has_n2 = false;
	uint8_t n1[16], n2[16], ack[96], tlvs[256];
	static const uint8_t wsc_v2_ext[6] = { 0x00, 0x37, 0x2A, 0x00, 0x01, 0x20 };

	while (off + 4U <= msg_len) {
		uint16_t attr = rd_be16(msg + off);
		uint16_t alen = rd_be16(msg + off + 2U);
		if (off + 4U + alen > msg_len)
			return;
		const uint8_t *av = msg + off + 4U;
		if (attr == 0x101AU && alen == 16U) { memcpy(n1, av, 16); has_n1 = true; }
		else if (attr == 0x1039U && alen == 16U) { memcpy(n2, av, 16); has_n2 = true; }
		off += 4U + alen;
	}
	if (!has_n1 || !has_n2)
		return;

	struct wsc_registrar_sess *s = wsc_find_sess(ctx, src_mac, n2, now_mono);
	if (!s || s->stage != 8U || memcmp(s->n1, n1, 16) != 0)
		return;

	uint8_t done_mac[6];
	memcpy(done_mac, s->al_mac, 6);

	if (s->is_tplink_ez) {
		uint8_t b_one = 0x01U;
		(void)tlv_put_tplink_sub(tlvs, sizeof(tlvs), &tlv_off, 0x92U, &b_one, 1U);
	}
	if (wsc_put_u8(ack, sizeof(ack), &ack_off, 0x104AU, 0x10U) &&
	    wsc_put_u8(ack, sizeof(ack), &ack_off, 0x1022U, WSC_MSG_ACK) &&
	    wsc_put(ack, sizeof(ack), &ack_off, 0x101AU, n1, 16) &&
	    wsc_put(ack, sizeof(ack), &ack_off, 0x1039U, n2, 16) &&
	    wsc_put(ack, sizeof(ack), &ack_off, 0x1049U, wsc_v2_ext, sizeof(wsc_v2_ext)) &&
	    tlv_put(tlvs, sizeof(tlvs), &tlv_off, TLV_WSC, ack, (uint16_t)ack_off) &&
	    (!s->is_tplink_ez || tlv_put_tplink_common_tail(ctx, tlvs, sizeof(tlvs), &tlv_off))) {
		(void)send_cmdu_tlvs(ctx, rx_ifindex, src_mac, CMDU_AP_AUTOCONFIG_WSC,
				     rx_mid, false, tlvs, tlv_off);
	}

	wsc_clear_sess(s);
	struct i1905_peer *peer = find_peer_by_src_or_al(ctx, done_mac);
	if (peer) {
		peer->wsc_provisioned = true;
		peer->wsc_last_stage = WSC_MSG_DONE;
		enroll_mac_runtime(ctx, peer, done_mac, rx_ifname);
	}
	if (ctx->ev_cb) {
		char pjson[160];
		snprintf(pjson, sizeof(pjson),
			 "{\"step\":3,\"vendor\":\"%.*s\",\"model\":\"%.*s\"}",
			 40, peer ? peer->vendor : "TP-Link",
			 40, peer ? peer->model : "EasyMesh Agent");
		ctx->ev_cb(ctx->cb_priv, "wsc_m8_done", done_mac, rx_ifname, pjson);
	}
	emit_diag_event(ctx, now_mono, src_mac, rx_ifname, "wsc_done", "WSC_Done -> WSC_ACK complete");
}

static void handle_controller_wsc_nack(struct i1905_ctx *ctx, const char *rx_ifname,
				       const uint8_t src_mac[6],
				       const uint8_t *msg, size_t msg_len, int64_t now_mono)
{
	size_t off = 0;
	bool has_n2 = false;
	uint8_t n2[16];
	uint16_t cfg_err = 0;

	while (off + 4U <= msg_len) {
		uint16_t attr = rd_be16(msg + off);
		uint16_t alen = rd_be16(msg + off + 2U);
		if (off + 4U + alen > msg_len)
			break;
		const uint8_t *av = msg + off + 4U;
		if (attr == 0x1039U && alen == 16U) { memcpy(n2, av, 16); has_n2 = true; }
		else if (attr == 0x1009U && alen == 2U) cfg_err = rd_be16(av);
		off += 4U + alen;
	}
	struct wsc_registrar_sess *s = wsc_find_sess(ctx, src_mac, has_n2 ? n2 : NULL, now_mono);
	if (s)
		wsc_clear_sess(s);
	char ddetail[64];
	snprintf(ddetail, sizeof(ddetail), "WSC_NACK err=0x%04x", cfg_err);
	emit_diag_event(ctx, now_mono, src_mac, rx_ifname, "wsc_nack", ddetail);
}

static void handle_controller_wsc_tlv(struct i1905_ctx *ctx, int rx_ifindex,
				      const char *rx_ifname, const uint8_t src_mac[6],
				      uint16_t rx_mid, const uint8_t *opt_ruid,
				      const uint8_t *wsc, size_t wsc_len, int64_t now_mono)
{
	uint8_t mtype = wsc_peek_msg_type(wsc, wsc_len);

	switch (mtype) {
	case WSC_MSG_M1:
		handle_controller_wsc_m1(ctx, rx_ifindex, rx_ifname, src_mac,
					 rx_mid, opt_ruid, wsc, wsc_len, now_mono);
		break;
	case WSC_MSG_M3:
		handle_controller_wsc_m3(ctx, rx_ifindex, rx_ifname, src_mac,
					 rx_mid, wsc, wsc_len, now_mono);
		break;
	case WSC_MSG_M5:
		handle_controller_wsc_m5(ctx, rx_ifindex, rx_ifname, src_mac,
					 rx_mid, wsc, wsc_len, now_mono);
		break;
	case WSC_MSG_M7:
		handle_controller_wsc_m7(ctx, rx_ifindex, rx_ifname, src_mac,
					 rx_mid, wsc, wsc_len, now_mono);
		break;
	case WSC_MSG_DONE:
		handle_controller_wsc_done(ctx, rx_ifindex, rx_ifname, src_mac,
					   rx_mid, wsc, wsc_len, now_mono);
		break;
	case WSC_MSG_NACK:
		handle_controller_wsc_nack(ctx, rx_ifname, src_mac, wsc, wsc_len, now_mono);
		break;
	default:
		break;
	}
}

/* Slave / Enrollee WSC M1 builder & M2 decryptor (D-035, R2-005..R2-011) */
int i1905_slave_send_autoconfig_search(struct i1905_ctx *ctx, uint8_t band, int64_t now_mono)
{
	uint8_t tlvs[320];
	size_t off = 0;
	uint8_t role_reg = 0x00;
	/* IEEE 1905.1 Table 6-24 + Multi-AP R3: 0x00=2.4G, 0x01=5G, 0x04=6G */
	uint8_t freq = (band == 2U) ? 0x04U : ((band == 1U) ? 0x01U : 0x00U);
	uint8_t sup_svc[2] = { 0x01, 0x01 };
	uint8_t srch_svc[2] = { 0x01, 0x00 };

	(void)now_mono;
	if (!tlv_put(tlvs, sizeof(tlvs), &off, TLV_AL_MAC_ADDRESS, ctx->al_mac, 6) ||
	    !tlv_put(tlvs, sizeof(tlvs), &off, TLV_SEARCHED_ROLE, &role_reg, 1) ||
	    !tlv_put(tlvs, sizeof(tlvs), &off, TLV_AUTOCONFIG_FREQ_BAND, &freq, 1) ||
	    !tlv_put(tlvs, sizeof(tlvs), &off, TLV_MAP_SUPPORTED_SERVICE, sup_svc, 2) ||
	    !tlv_put(tlvs, sizeof(tlvs), &off, TLV_MAP_SEARCHED_SERVICE, srch_svc, 2) ||
	    !tlv_put_map_profile_peer(ctx, NULL, tlvs, sizeof(tlvs), &off) ||
	    !tlv_put_zte_dev_iden_ext(ctx, tlvs, sizeof(tlvs), &off))
		return -ENOSPC;

	int rc = send_cmdu_tlvs(ctx, ctx->default_ifindex, I1905_MCAST_MAC,
				CMDU_AP_AUTOCONFIG_SEARCH, alloc_mid(ctx),
				true, tlvs, off);
	if (ctx->is_unconfigured_agent && ctx->wan_ifindex > 0 &&
	    ctx->wan_ifindex != ctx->default_ifindex)
		(void)send_cmdu_tlvs(ctx, ctx->wan_ifindex, I1905_MCAST_MAC,
				     CMDU_AP_AUTOCONFIG_SEARCH, alloc_mid(ctx),
				     true, tlvs, off);
	return rc;
}

static const struct i1905_local_radio *find_local_radio_by_band(const struct i1905_ctx *ctx,
								uint8_t band)
{
	for (uint8_t r = 0; r < ctx->local_radio_count && r < I1905_MAX_RADIOS; r++) {
		if (ctx->local_radios[r].band == band)
			return &ctx->local_radios[r];
	}
	return NULL;
}

static void slave_send_wsc_m1(struct i1905_ctx *ctx, int rx_ifindex,
			      const uint8_t registrar_mac[6], uint8_t band,
			      int64_t now_mono)
{
	uint8_t m1[512], tlvs[900], uuid_e[16], radio_attr[11];
	size_t moff = 0, off = 0;
	static const uint8_t dev_type[8] = { 0x00, 0x06, 0x00, 0x50, 0xF2, 0x04, 0x00, 0x01 };
	static const uint8_t wsc_v2_ext[6] = { 0x00, 0x37, 0x2A, 0x00, 0x01, 0x20 };
	static const uint8_t os_ver[4] = { 0x80, 0x00, 0x00, 0x01 };
	const char *model_str = ctx->model[0] ? ctx->model : "ZXSLC SR1010";
	const char *host_str = ctx->hostname[0] ? ctx->hostname : "ZWRT";
	const struct i1905_local_radio *lr = find_local_radio_by_band(ctx, band);
	uint8_t rf_attr = (band == 2U) ? 0x04U : ((band == 1U) ? 0x02U : 0x01U);

	if (zm_dh1536_keypair(ctx->slave_priv, ctx->slave_pub) < 0 ||
	    zm_csprng(ctx->slave_n1, 16) < 0)
		return;

	memset(uuid_e, 0x5E, 10);
	memcpy(uuid_e + 10, ctx->al_mac, 6);

	if (!wsc_put_u8(m1, sizeof(m1), &moff, 0x104AU, 0x10U) ||
	    !wsc_put_u8(m1, sizeof(m1), &moff, 0x1022U, WSC_MSG_M1) ||
	    !wsc_put(m1, sizeof(m1), &moff, 0x1047U, uuid_e, 16) ||
	    !wsc_put(m1, sizeof(m1), &moff, 0x1020U, ctx->al_mac, 6) ||
	    !wsc_put(m1, sizeof(m1), &moff, 0x101AU, ctx->slave_n1, 16) ||
	    !wsc_put(m1, sizeof(m1), &moff, 0x1032U, ctx->slave_pub, ZM_DH1536_PUB_LEN) ||
	    !wsc_put_be16(m1, sizeof(m1), &moff, 0x1004U, 0x0061U) ||
	    !wsc_put_be16(m1, sizeof(m1), &moff, 0x1010U, 0x0009U) ||
	    !wsc_put_u8(m1, sizeof(m1), &moff, 0x100DU, 0x01U) ||
	    !wsc_put_be16(m1, sizeof(m1), &moff, 0x1008U, 0x2080U) ||
	    !wsc_put_u8(m1, sizeof(m1), &moff, 0x1044U, 0x01U) ||
	    !wsc_put(m1, sizeof(m1), &moff, 0x1021U,
		     (ctx->proto_mode == PROTO_MODE_ZTE_OEM_1905 ||
		      strcmp(i1905_classify_oui_vendor(ctx->al_mac), "ZTE") == 0) ? "ZTE" : "ZWRT",
		     (ctx->proto_mode == PROTO_MODE_ZTE_OEM_1905 ||
		      strcmp(i1905_classify_oui_vendor(ctx->al_mac), "ZTE") == 0) ? 3U : 4U) ||
	    !wsc_put(m1, sizeof(m1), &moff, 0x1023U, model_str, (uint16_t)strlen(model_str)) ||
	    !wsc_put(m1, sizeof(m1), &moff, 0x1024U, "V3.0", 4) ||
	    !wsc_put(m1, sizeof(m1), &moff, 0x1042U, "00000000", 8) ||
	    !wsc_put(m1, sizeof(m1), &moff, 0x1054U, dev_type, 8) ||
	    !wsc_put(m1, sizeof(m1), &moff, 0x1011U, host_str, (uint16_t)strlen(host_str)) ||
	    !wsc_put_u8(m1, sizeof(m1), &moff, 0x103CU, rf_attr) ||
	    !wsc_put_be16(m1, sizeof(m1), &moff, 0x1002U, 0x0000U) ||
	    !wsc_put_be16(m1, sizeof(m1), &moff, 0x1012U, 0x0004U) ||
	    !wsc_put_be16(m1, sizeof(m1), &moff, 0x1009U, 0x0000U) ||
	    !wsc_put(m1, sizeof(m1), &moff, 0x102DU, os_ver, 4) ||
	    !wsc_put(m1, sizeof(m1), &moff, 0x1049U, wsc_v2_ext, sizeof(wsc_v2_ext)))
		return;

	memcpy(ctx->slave_m1_raw, m1, moff);
	ctx->slave_m1_raw_len = moff;
	ctx->slave_m1_band = band;
	ctx->slave_m1_active = true;
	ctx->slave_m1_mono = now_mono;

	/* WFA Multi-AP §17.2.7 TLV 0x85: [6B RUID][1B max_bss][1B n_opcls][1B opcls][1B max_txp][1B n_nonop=0] */
	if (lr && !is_zero_mac(lr->ruid)) {
		memcpy(radio_attr, lr->ruid, 6U);
	} else {
		memcpy(radio_attr, ctx->al_mac, 6U);
		radio_attr[5] = (uint8_t)(radio_attr[5] + band);
	}
	radio_attr[6] = 4U;
	radio_attr[7] = 1U;
	radio_attr[8] = (lr && lr->opclass > 0U) ? lr->opclass :
			((band == 2U) ? 131U : ((band == 1U) ? 115U : 81U));
	radio_attr[9] = (lr && lr->txpower > 0U) ? lr->txpower : 23U;
	radio_attr[10] = 0U; /* Number of statically non-operable channels = 0 */

	memcpy(ctx->ctrl_src_mac, registrar_mac, 6U);
	ctx->ctrl_ifindex = (rx_ifindex > 0) ? rx_ifindex : ctx->default_ifindex;

	struct i1905_peer *peer = find_peer_by_src_or_al(ctx, registrar_mac);
	if (peer)
		memcpy(ctx->ctrl_al_mac, peer->al_mac, 6U);
	if (tlv_put(tlvs, sizeof(tlvs), &off, TLV_MAP_AP_RADIO_BASIC_CAP, radio_attr, 11U) &&
	    tlv_put(tlvs, sizeof(tlvs), &off, TLV_WSC, m1, (uint16_t)moff) &&
	    tlv_put_zte_dev_iden_ext_peer(ctx, peer, tlvs, sizeof(tlvs), &off))
		(void)send_cmdu_tlvs(ctx, rx_ifindex, registrar_mac,
				     CMDU_AP_AUTOCONFIG_WSC, alloc_mid(ctx),
				     false, tlvs, off);
}

static bool slave_handle_wsc_m2(struct i1905_ctx *ctx, const uint8_t src_mac[6],
				const char *rx_ifname, const uint8_t *m2, size_t m2_len,
				unsigned int m2_idx_in_cmdu)
{
	size_t off = 0, auth_attr_off = 0, enc_len = 0;
	bool has_n2 = false, has_pkr = false, has_auth = false, ok = false;
	uint8_t msg_type = 0, n2[16], pkr[ZM_DH1536_PUB_LEN], rx_auth[8];
	const uint8_t *enc_ptr = NULL;

	if (!ctx->slave_m1_active || ctx->slave_m1_raw_len == 0)
		return false;

	while (off + 4U <= m2_len) {
		uint16_t attr = rd_be16(m2 + off);
		uint16_t alen = rd_be16(m2 + off + 2U);
		if (off + 4U + alen > m2_len)
			return false;
		const uint8_t *av = m2 + off + 4U;
		if (attr == 0x1022U && alen == 1) msg_type = av[0];
		else if (attr == 0x1039U && alen == 16) { memcpy(n2, av, 16); has_n2 = true; }
		else if (attr == 0x1032U && alen == ZM_DH1536_PUB_LEN) { memcpy(pkr, av, ZM_DH1536_PUB_LEN); has_pkr = true; }
		else if (attr == 0x1018U && alen >= 32) { enc_ptr = av; enc_len = alen; }
		else if (attr == 0x1005U && alen == 8) {
			auth_attr_off = off;
			memcpy(rx_auth, av, 8);
			has_auth = true;
		}
		off += 4U + alen;
	}

	if (msg_type != WSC_MSG_M2 || !has_n2 || !has_pkr || !has_auth || !enc_ptr)
		return false;

	uint8_t dhkey[32], auth_key[32], kw_key[16], calc_hmac[32], plain[512];
	size_t plen = 0;

	if (zm_dh1536_shared_sha256(pkr, ctx->slave_priv, dhkey) < 0)
		return false;
	zm_wsc_derive_keys(dhkey, ctx->slave_n1, ctx->al_mac, n2, auth_key, kw_key);
	zm_hmac_sha256_2(auth_key, 32, ctx->slave_m1_raw, ctx->slave_m1_raw_len,
			 m2, auth_attr_off, calc_hmac);

	if (zm_const_time_eq(rx_auth, calc_hmac, 8) &&
	    zm_aes128_cbc_decrypt_pkcs7(kw_key, enc_ptr, enc_ptr + 16, enc_len - 16,
					plain, sizeof(plain), &plen) == 0) {
		char ssid[72] = {0}, key[140] = {0};
		uint16_t auth_t = 0x0020U;
		uint8_t map_flags = 0x20U;
		bool kw_auth_ok = false;
		size_t soff = 0;

		while (soff + 4U <= plen) {
			uint16_t sa = rd_be16(plain + soff);
			uint16_t sl = rd_be16(plain + soff + 2U);
			if (soff + 4U + sl > plen)
				break;
			const uint8_t *sv = plain + soff + 4U;
			if (sa == 0x1045U)
				json_escape_utf8_str(sv, sl, ssid, sizeof(ssid));
			else if (sa == 0x1027U)
				json_escape_utf8_str(sv, sl, key, sizeof(key));
			else if (sa == 0x1003U && sl == 2)
				auth_t = rd_be16(sv);
			else if (sa == 0x101EU && sl == 8) {
				uint8_t kw_hmac[32];
				zm_hmac_sha256(auth_key, 32, plain, soff, kw_hmac);
				kw_auth_ok = zm_const_time_eq(sv, kw_hmac, 8);
			} else if (sa == 0x1049U && sl >= 6 && memcmp(sv, WFA_WSC_OUI, 3) == 0) {
				for (size_t k = 3; k + 2 <= sl; ) {
					uint8_t sub_id = sv[k], sub_l = sv[k + 1];
					if (k + 2 + sub_l > sl) break;
					if (sub_id == 0x06 && sub_l == 1)
						map_flags = sv[k + 2];
					k += 2U + sub_l;
				}
			}
			soff += 4U + sl;
		}

		if (kw_auth_ok && ctx->ev_cb && (ssid[0] || (map_flags & 0x10U))) {
			const char *enc_str = "psk2";
			const char *bstr = (ctx->slave_m1_band == 2U) ? "6g" :
					   ((ctx->slave_m1_band == 1U) ? "5g" : "2g");
			bool is_fh = (map_flags & 0x20U) != 0U || (map_flags & 0x70U) == 0U;
			bool is_bh = (map_flags & 0x40U) != 0U;
			if (auth_t == 0x0001U || key[0] == '\0')
				enc_str = "none";
			else if (auth_t == 0x0040U)
				enc_str = "sae";
			else if (auth_t == 0x0060U)
				enc_str = "sae-mixed";

			char jbuf[460];
			snprintf(jbuf, sizeof(jbuf),
				 "{\"band\":\"%s\",\"slot\":%u,\"ssid\":\"%s\",\"key\":\"%s\","
				 "\"encryption\":\"%s\",\"is_fronthaul\":%s,\"is_backhaul\":%s,"
				 "\"map_flags\":%u,\"teardown\":%s}",
				 bstr, m2_idx_in_cmdu, ssid, key, enc_str,
				 is_fh ? "true" : "false",
				 is_bh ? "true" : "false",
				 (unsigned int)map_flags,
				 (map_flags & 0x10U) ? "true" : "false");
			ctx->ev_cb(ctx->cb_priv, "wsc_m2_applied", src_mac, rx_ifname, jbuf);
			ok = true;
		}
		zm_memzero_explicit(plain, sizeof(plain));
	}
	zm_memzero_explicit(dhkey, sizeof(dhkey));
	zm_memzero_explicit(auth_key, sizeof(auth_key));
	zm_memzero_explicit(kw_key, sizeof(kw_key));
	return ok;
}

/* -------- Standard 1905, TP-Link EasyMesh & ZTE OEM Control Actions -------- */

int i1905_broadcast_renew(struct i1905_ctx *ctx)
{
	int rc = 0;

	/* Clear 1s M1 rate-limiter so immediate Renew M1 replies are never dropped (S1-PRE-19) */
	for (unsigned int i = 0; i < I1905_MAX_PEERS; i++) {
		if (ctx->peers[i].used) {
			memset(ctx->peers[i].last_m1_mono, 0, sizeof(ctx->peers[i].last_m1_mono));
			memset(ctx->peers[i].last_m1_ruid, 0, sizeof(ctx->peers[i].last_m1_ruid));
		}
	}

	for (uint8_t band = 0; band <= 1; band++) {
		uint8_t tlvs[320];
		size_t off = 0;
		uint8_t role_reg = 0x00;

		if (!tlv_put(tlvs, sizeof(tlvs), &off, TLV_AL_MAC_ADDRESS, ctx->al_mac, 6) ||
		    !tlv_put(tlvs, sizeof(tlvs), &off, TLV_SUPPORTED_ROLE, &role_reg, 1) ||
		    !tlv_put(tlvs, sizeof(tlvs), &off, TLV_SUPPORTED_FREQ_BAND, &band, 1) ||
		    !tlv_put_zte_dev_iden_ext(ctx, tlvs, sizeof(tlvs), &off))
			return -ENOSPC;
		rc = send_cmdu_tlvs(ctx, ctx->default_ifindex, I1905_MCAST_MAC,
				    CMDU_AP_AUTOCONFIG_RENEW, alloc_mid(ctx),
				    true, tlvs, off);
	}

	/*
	 * TP-Link EasyMesh REs drop plaintext CMDU 0x000A once pairwise encryption
	 * is established (dms @ 0x6e5cd8 whitelist excludes 0x000A). Push updated
	 * wlan_bs / wlan_host_2g / wlan_host_5g directly via encrypted sub=0x6A TPDS.
	 */
	for (unsigned int i = 0; i < I1905_MAX_PEERS; i++) {
		struct i1905_peer *p = &ctx->peers[i];
		if (!p->used || !p->is_tplink_ez || !p->tp_pw_ready)
			continue;
		if (p->tp_ageout_until_mono > 0 && ctx->last_disc_mono > 0 &&
		    p->tp_ageout_until_mono > ctx->last_disc_mono)
			continue;
		p->tp_wlan_sync_tries = 0;
		p->tp_wlan_sync_mono = ctx->last_tick_mono;
		(void)tp_send_wireless_config_peer(ctx, p, false, false);
	}
	return rc;
}

int i1905_send_policy_config(struct i1905_ctx *ctx, const uint8_t dst_al_mac[6])
{
	uint8_t tlvs[384], sp[36], mrp[36], zpol[48];
	size_t off = 0;
	int rssi2 = ctx->roam_rssi_2g;
	int rssi5 = ctx->roam_rssi_5g;
	uint8_t rcpi2 = (uint8_t)((rssi2 < -110) ? 0 : ((rssi2 > 0) ? 220 : (rssi2 + 110) * 2));
	uint8_t rcpi5 = (uint8_t)((rssi5 < -110) ? 0 : ((rssi5 > 0) ? 220 : (rssi5 + 110) * 2));
	const struct i1905_peer *peer = NULL;
	const uint8_t *tx_dst = dst_al_mac;
	int tx_if = ctx->default_ifindex;

	for (unsigned int i = 0; i < I1905_MAX_PEERS; i++) {
		if (ctx->peers[i].used && memcmp(ctx->peers[i].al_mac, dst_al_mac, 6) == 0) {
			peer = &ctx->peers[i];
			tx_dst = peer->src_mac;
			if (peer->rx_ifindex > 0)
				tx_if = peer->rx_ifindex;
			break;
		}
	}

	if (peer && peer->radio_count > 0) {
		uint8_t k = (peer->radio_count > 3U) ? 3U : peer->radio_count;
		sp[0] = 0U; /* Local Steering Disallowed STA Count */
		sp[1] = 0U; /* BTM Steering Disallowed STA Count */
		sp[2] = k;
		for (uint8_t r = 0; r < k; r++) {
			size_t so = 3U + (size_t)r * 9U;
			memcpy(sp + so, peer->radios[r].ruid, 6U);
			/* 0x00=Disallowed when 11v off; 0x01=Agent-initiated RCPI; 0x02=Mandate */
			sp[so + 6U] = ctx->ieee80211v ? (ctx->roam_force ? 0x02U : 0x01U) : 0x00U;
			sp[so + 7U] = 80U;
			sp[so + 8U] = (peer->radios[r].band == 0U) ? rcpi2 : rcpi5;
		}
		if (!tlv_put(tlvs, sizeof(tlvs), &off, TLV_MAP_STEERING_POLICY,
			     sp, (uint16_t)(3U + (uint16_t)k * 9U)))
			return -ENOSPC;
	}

	mrp[0] = 5;
	if (peer && peer->radio_count > 0) {
		uint8_t k = (peer->radio_count > 3) ? 3 : peer->radio_count;
		mrp[1] = k;
		for (uint8_t r = 0; r < k; r++) {
			size_t ro = 2U + (size_t)r * 10U;
			memcpy(mrp + ro, peer->radios[r].ruid, 6);
			mrp[ro + 6] = (peer->radios[r].band == 0) ? rcpi2 : rcpi5;
			mrp[ro + 7] = 4;
			mrp[ro + 8] = 90;
			mrp[ro + 9] = 0xC0U;
		}
		if (!tlv_put(tlvs, sizeof(tlvs), &off, TLV_MAP_METRIC_REPORTING_POLICY,
			     mrp, (uint16_t)(2U + (uint16_t)k * 10U)))
			return -ENOSPC;
	} else {
		mrp[1] = 2;
		memcpy(mrp + 2, dst_al_mac, 6);
		mrp[8] = rcpi2; mrp[9] = 4; mrp[10] = 90; mrp[11] = 0xC0U;
		memcpy(mrp + 12, dst_al_mac, 6);
		mrp[17] = (uint8_t)(mrp[17] + 1);
		mrp[18] = rcpi5; mrp[19] = 4; mrp[20] = 90; mrp[21] = 0xC0U;
		if (!tlv_put(tlvs, sizeof(tlvs), &off, TLV_MAP_METRIC_REPORTING_POLICY, mrp, 22))
			return -ENOSPC;
	}

	if (peer && peer->map_profile >= 2U) {
		uint8_t scan_pol = 0x00U; /* Report independent channel scans = 0 */
		(void)tlv_put(tlvs, sizeof(tlvs), &off, TLV_MAP_CHANNEL_SCAN_REPORT_POLICY, &scan_pol, 1U);
		if (!tlv_put_r2_vlan_policy(ctx, tlvs, sizeof(tlvs), &off))
			return -ENOSPC;
	}

	/*
	 * ZTE OEM 00:19:C6 Policy sub-TLVs (FEATURE_MAP.md §1-§3 verified):
	 *   0x4A[12]: RoamRssiLmt(2.4/5/6G RCPI) + LoadLmt(80,80,80) + AssocStart(10) + Refuse(0) + Age(BE32 300)
	 *   0x4C[2] = 00 01, 0x5A[1] = EnBtmKickoff(roam_force), 0x4D[1] = 01, 0x60[2] = [mesh_v2, 01]
	 */
	if (peer_wants_zte_oem_ext(ctx, peer)) {
		size_t zoff = 0;
		memcpy(zpol, ZTE_1905_OUI, 3U);
		zpol[3] = 0x02U; zpol[4] = 0x00U; zpol[5] = 0x07U;
		zoff = 6U;

		zpol[zoff++] = 0x4AU; wr_be16(zpol + zoff, 12U); zoff += 2U;
		zpol[zoff++] = rcpi2; zpol[zoff++] = rcpi5; zpol[zoff++] = rcpi5;
		zpol[zoff++] = 80U;   zpol[zoff++] = 80U;   zpol[zoff++] = 80U;
		zpol[zoff++] = 10U;   zpol[zoff++] = 0U;
		wr_be32(zpol + zoff, 300U); zoff += 4U;

		zpol[zoff++] = 0x4CU; wr_be16(zpol + zoff, 2U); zoff += 2U;
		zpol[zoff++] = 0x00U; zpol[zoff++] = 0x01U;

		zpol[zoff++] = 0x5AU; wr_be16(zpol + zoff, 1U); zoff += 2U;
		zpol[zoff++] = ctx->roam_force ? 0x01U : 0x00U;

		zpol[zoff++] = 0x4DU; wr_be16(zpol + zoff, 1U); zoff += 2U;
		zpol[zoff++] = 0x01U;

		zpol[zoff++] = 0x60U; wr_be16(zpol + zoff, 2U); zoff += 2U;
		zpol[zoff++] = ctx->mesh_v2 ? 0x01U : 0x00U;
		zpol[zoff++] = 0x01U;

		if (!tlv_put(tlvs, sizeof(tlvs), &off, TLV_VENDOR_SPECIFIC,
			     zpol, (uint16_t)zoff))
			return -ENOSPC;
	}

	uint16_t pmid = alloc_mid(ctx);
	ctx->last_policy_mid = pmid;
	ctx->policy_tx_cnt++;
	int rc = send_cmdu_peer_auto(ctx, peer, tx_if, tx_dst,
				     CMDU_MULTIAP_POLICY_CFG_REQ, pmid,
				     tlvs, sizeof(tlvs), off);
	if (rc == 0)
		queue_reliable_cmdu(ctx, peer, tx_if, tx_dst,
				    CMDU_MULTIAP_POLICY_CFG_REQ, pmid, tlvs, off);
	return rc;
}

static bool cpref_append_oc(uint8_t *buf, size_t cap, size_t *off, uint8_t *oc_cnt,
			    uint8_t oc, const uint8_t *chs, uint8_t nch, uint8_t pref)
{
	if (*off + 3U + nch > cap || *oc_cnt == 255U)
		return false;
	buf[(*off)++] = oc;
	buf[(*off)++] = nch;
	if (nch > 0 && chs) {
		memcpy(buf + *off, chs, nch);
		*off += nch;
	}
	buf[(*off)++] = pref;
	(*oc_cnt)++;
	return true;
}

static bool cpref_append_oc_allow_one(uint8_t *buf, size_t cap, size_t *off, uint8_t *oc_cnt,
				      uint8_t oc, const uint8_t *all_chs, size_t all_cnt,
				      uint8_t allow_ch)
{
	uint8_t dis[24];
	uint8_t ndis = 0;

	for (size_t i = 0; i < all_cnt && ndis < sizeof(dis); i++) {
		if (all_chs[i] != allow_ch)
			dis[ndis++] = all_chs[i];
	}
	if (ndis > 0 && !cpref_append_oc(buf, cap, off, oc_cnt, oc, dis, ndis, 0x00U))
		return false;
	return cpref_append_oc(buf, cap, off, oc_cnt, oc, &allow_ch, 1U, 0xF0U);
}

static uint8_t map_5g_center_80(uint8_t ch)
{
	if (ch >= 36U && ch <= 48U) return 42U;
	if (ch >= 52U && ch <= 64U) return 58U;
	if (ch >= 100U && ch <= 112U) return 106U;
	if (ch >= 116U && ch <= 128U) return 122U;
	if (ch >= 132U && ch <= 144U) return 138U;
	if (ch >= 149U && ch <= 161U) return 155U;
	return 0U;
}

static uint8_t map_5g_center_160(uint8_t ch)
{
	if (ch >= 36U && ch <= 64U) return 50U;
	if (ch >= 100U && ch <= 128U) return 114U;
	return 0U;
}

static bool build_std_channel_pref_tlv(uint8_t *tlvs, size_t tlvs_cap, size_t *off,
				       const uint8_t ruid[6], uint8_t band,
				       uint8_t channel, uint16_t bw_mhz)
{
	static const uint8_t ch_81[]  = { 1,2,3,4,5,6,7,8,9,10,11,12,13 };
	static const uint8_t ch_83[]  = { 1,2,3,4,5,6,7,8,9 };
	static const uint8_t ch_84[]  = { 5,6,7,8,9,10,11,12,13 };
	static const uint8_t ch_115[] = { 36,40,44,48 };
	static const uint8_t ch_116[] = { 36,44 };
	static const uint8_t ch_117[] = { 40,48 };
	static const uint8_t ch_118[] = { 52,56,60,64 };
	static const uint8_t ch_119[] = { 52,60 };
	static const uint8_t ch_120[] = { 56,64 };
	static const uint8_t ch_121[] = { 100,104,108,112,116,120,124,128,132,136,140,144 };
	static const uint8_t ch_122[] = { 100,108,116,124,132,140 };
	static const uint8_t ch_123[] = { 104,112,120,128,136,144 };
	static const uint8_t ch_124[] = { 149,153,157,161 };
	static const uint8_t ch_125[] = { 149,153,157,161,165,169 };
	static const uint8_t ch_126[] = { 149,157 };
	static const uint8_t ch_127[] = { 153,161 };
	static const uint8_t ch_128[] = { 42,58,106,122,138,155 };
	static const uint8_t ch_129[] = { 50,114 };
	uint8_t cpref[256];
	size_t coff = 7U;
	uint8_t oc_cnt = 0U;

	memcpy(cpref, ruid, 6U);
	cpref[6] = 0U;

	if (band == 0U) {
		uint8_t target_oc = (bw_mhz == 40U) ? ((channel >= 5U) ? 84U : 83U) : 81U;
		static const uint8_t ocs_2g[] = { 81U, 83U, 84U };
		for (size_t i = 0; i < sizeof(ocs_2g); i++) {
			uint8_t oc = ocs_2g[i];
			if (oc != target_oc) {
				if (!cpref_append_oc(cpref, sizeof(cpref), &coff, &oc_cnt,
						     oc, NULL, 0U, 0x00U))
					return false;
			} else if (oc == 81U) {
				if (!cpref_append_oc_allow_one(cpref, sizeof(cpref), &coff, &oc_cnt,
							       81U, ch_81, sizeof(ch_81), channel))
					return false;
			} else if (oc == 83U) {
				if (!cpref_append_oc_allow_one(cpref, sizeof(cpref), &coff, &oc_cnt,
							       83U, ch_83, sizeof(ch_83), channel))
					return false;
			} else {
				if (!cpref_append_oc_allow_one(cpref, sizeof(cpref), &coff, &oc_cnt,
							       84U, ch_84, sizeof(ch_84), channel))
					return false;
			}
		}
	} else if (band == 1U) {
		struct { uint8_t oc; const uint8_t *chs; size_t cnt; } tbl[] = {
			{ 115U, ch_115, sizeof(ch_115) }, { 116U, ch_116, sizeof(ch_116) },
			{ 117U, ch_117, sizeof(ch_117) }, { 118U, ch_118, sizeof(ch_118) },
			{ 119U, ch_119, sizeof(ch_119) }, { 120U, ch_120, sizeof(ch_120) },
			{ 121U, ch_121, sizeof(ch_121) }, { 122U, ch_122, sizeof(ch_122) },
			{ 123U, ch_123, sizeof(ch_123) }, { 124U, ch_124, sizeof(ch_124) },
			{ 125U, ch_125, sizeof(ch_125) }, { 126U, ch_126, sizeof(ch_126) },
			{ 127U, ch_127, sizeof(ch_127) }, { 128U, ch_128, sizeof(ch_128) },
			{ 129U, ch_129, sizeof(ch_129) }
		};
		uint8_t oc20 = (channel >= 149U) ? 125U :
			       ((channel >= 100U) ? 121U :
			       ((channel >= 52U) ? 118U : 115U));
		uint8_t oc_hi = 0U, ch_hi = channel;
		if (bw_mhz >= 160U && map_5g_center_160(channel)) {
			oc_hi = 129U;
			ch_hi = map_5g_center_160(channel);
		} else if (bw_mhz >= 80U && map_5g_center_80(channel)) {
			oc_hi = 128U;
			ch_hi = map_5g_center_80(channel);
		} else if (bw_mhz == 40U) {
			for (size_t i = 0; i < sizeof(tbl) / sizeof(tbl[0]); i++) {
				uint8_t oc = tbl[i].oc;
				if (oc == 116U || oc == 117U || oc == 119U || oc == 120U ||
				    oc == 122U || oc == 123U || oc == 126U || oc == 127U) {
					for (size_t j = 0; j < tbl[i].cnt; j++) {
						if (tbl[i].chs[j] == channel) {
							oc_hi = oc;
							ch_hi = channel;
							break;
						}
					}
				}
			}
		}
		for (size_t i = 0; i < sizeof(tbl) / sizeof(tbl[0]); i++) {
			uint8_t oc = tbl[i].oc;
			if (oc == oc_hi && oc_hi != 0U) {
				if (!cpref_append_oc_allow_one(cpref, sizeof(cpref), &coff, &oc_cnt,
							       oc, tbl[i].chs, tbl[i].cnt, ch_hi))
					return false;
			} else if (oc == oc20 && (oc_hi == 0U || oc_hi == 128U || oc_hi == 129U)) {
				/* Keep primary 20MHz channel operable for 20/80/160MHz selection */
				if (!cpref_append_oc_allow_one(cpref, sizeof(cpref), &coff, &oc_cnt,
							       oc, tbl[i].chs, tbl[i].cnt, channel))
					return false;
			} else if (oc == 124U && oc20 == 125U && channel <= 161U &&
				   (oc_hi == 0U || oc_hi == 128U)) {
				if (!cpref_append_oc_allow_one(cpref, sizeof(cpref), &coff, &oc_cnt,
							       oc, tbl[i].chs, tbl[i].cnt, channel))
					return false;
			} else {
				if (!cpref_append_oc(cpref, sizeof(cpref), &coff, &oc_cnt,
						     oc, NULL, 0U, 0x00U))
					return false;
			}
		}
	} else {
		if (!cpref_append_oc(cpref, sizeof(cpref), &coff, &oc_cnt,
				     131U, &channel, 1U, 0xF0U))
			return false;
	}

	cpref[6] = oc_cnt;
	return tlv_put(tlvs, tlvs_cap, off, TLV_MAP_CHANNEL_PREFERENCE, cpref, (uint16_t)coff);
}

/* CMDU 0x8006 Channel Selection Request (DEF-08) */
int i1905_send_channel_selection_ex(struct i1905_ctx *ctx, const uint8_t dst_al_mac[6],
				    uint8_t band, uint8_t channel, uint16_t bw_mhz,
				    uint8_t txpower_dbm, bool restore_auto)
{
	uint8_t tlvs[384], cpref[16], txp[8], ruid[6];
	const struct i1905_peer *peer = NULL;
	const uint8_t *tx_dst = dst_al_mac;
	int tx_if = ctx->default_ifindex;
	size_t off = 0;
	uint8_t opclass;

	memcpy(ruid, dst_al_mac, 6);
	for (unsigned int i = 0; i < I1905_MAX_PEERS; i++) {
		if (ctx->peers[i].used && memcmp(ctx->peers[i].al_mac, dst_al_mac, 6) == 0) {
			peer = &ctx->peers[i];
			tx_dst = peer->src_mac;
			if (peer->rx_ifindex > 0)
				tx_if = peer->rx_ifindex;
			for (uint8_t r = 0; r < peer->radio_count; r++) {
				if (peer->radios[r].band == band) {
					memcpy(ruid, peer->radios[r].ruid, 6);
					break;
				}
			}
			break;
		}
	}

	if (band == 0) {
		if (bw_mhz == 40U && channel >= 1U && channel <= 13U)
			opclass = (channel >= 5U) ? 84U : 83U;
		else
			opclass = 81U;
	} else if (band == 2) {
		opclass = 131U;
	} else {
		/* Avoid CN-rejected opclass 121 (ch 100..144) on ZTE OEM APs */
		if (peer && peer->is_zte_oem && channel >= 100U && channel <= 144U)
			channel = 0U;
		if (bw_mhz >= 160U && channel >= 36U && channel <= 64U)
			opclass = 129U;
		else if (bw_mhz >= 80U && ((channel >= 36U && channel <= 64U) || (channel >= 149U && channel <= 161U)))
			opclass = 128U;
		else if (bw_mhz == 40U && channel >= 36U && channel <= 161U)
			opclass = (channel >= 149U) ? 126U : ((channel >= 52U) ? 119U : 116U);
		else
			opclass = (channel >= 149U) ? 125U :
				  ((channel >= 100U && !(peer && peer->is_zte_oem)) ? 121U :
				  ((channel >= 52U) ? 118U : 115U));
	}

	if (channel > 0) {
		if (!peer || (!peer->is_zte_oem && !peer->is_tplink_ez)) {
			if (!build_std_channel_pref_tlv(tlvs, sizeof(tlvs), &off,
							ruid, band, channel, bw_mhz))
				return -ENOSPC;
		} else {
			memcpy(cpref, ruid, 6);
			cpref[6] = 1;
			cpref[7] = opclass;
			cpref[8] = 1;
			cpref[9] = channel;
			cpref[10] = 0xE0U; /* Preference=14 (highest explicit), Reason=0 */
			if (!tlv_put(tlvs, sizeof(tlvs), &off, TLV_MAP_CHANNEL_PREFERENCE, cpref, 11))
				return -ENOSPC;
		}
	} else if (restore_auto) {
		/* Empty operating-class list signals Agent to clear fixed channel override */
		memcpy(cpref, ruid, 6);
		cpref[6] = 0;
		if (!tlv_put(tlvs, sizeof(tlvs), &off, TLV_MAP_CHANNEL_PREFERENCE, cpref, 7))
			return -ENOSPC;
	}

	if (txpower_dbm >= 1 && txpower_dbm <= 30) {
		memcpy(txp, ruid, 6);
		txp[6] = txpower_dbm;
		if (!tlv_put(tlvs, sizeof(tlvs), &off, TLV_MAP_TX_POWER_LIMIT, txp, 7))
			return -ENOSPC;
	}

	if (peer && peer->is_tplink_ez && peer->tp_pw_ready &&
	    txpower_dbm >= 1 && txpower_dbm <= 30 && band <= 1U) {
		uint8_t lv = (txpower_dbm >= 21U) ? 0U :
			     ((txpower_dbm >= 15U) ? 1U : 2U);
		(void)i1905_send_tplink_txpower(ctx, dst_al_mac, band, lv);
	}

	if (off == 0)
		return 0;
	uint16_t cmid = alloc_mid(ctx);
	int rc = send_cmdu_peer_auto(ctx, peer, tx_if, tx_dst,
				     CMDU_CHANNEL_SEL_REQ, cmid,
				     tlvs, sizeof(tlvs), off);
	if (rc == 0)
		queue_reliable_cmdu(ctx, peer, tx_if, tx_dst,
				    CMDU_CHANNEL_SEL_REQ, cmid, tlvs, off);
	return rc;
}

int i1905_send_channel_selection(struct i1905_ctx *ctx, const uint8_t dst_al_mac[6],
				 uint8_t band, uint8_t channel, uint8_t txpower_dbm)
{
	return i1905_send_channel_selection_ex(ctx, dst_al_mac, band, channel, 0U, txpower_dbm, false);
}

/*
 * CMDU 0x8016 Client Association Control Request (WFA Multi-AP §17.2.33, DEF-03):
 * ZTE multiapd ClientAssocControlRequestReceive drops multi-TLV 0x8016 frames due
 * to its 184B (2x92B) stack array. Always emit 1 separate CMDU 0x8016 per BSSID
 * with TLV 0x01 (Controller AL MAC) + single TLV 0x9D.
 */
int i1905_send_client_acl_ctrl_ex(struct i1905_ctx *ctx, const uint8_t dst_al_mac[6],
				  const uint8_t sta_mac[6], bool block,
				  uint16_t validity_sec)
{
	const struct i1905_peer *peer = NULL;
	const uint8_t *tx_dst = dst_al_mac;
	int tx_if = ctx->default_ifindex;
	int rc = 0;

	if (!ctx || !dst_al_mac || !sta_mac)
		return -EINVAL;

	for (unsigned int i = 0; i < I1905_MAX_PEERS; i++) {
		if (ctx->peers[i].used && memcmp(ctx->peers[i].al_mac, dst_al_mac, 6) == 0) {
			peer = &ctx->peers[i];
			tx_dst = peer->src_mac;
			if (peer->rx_ifindex > 0)
				tx_if = peer->rx_ifindex;
			break;
		}
	}

	if (peer && peer->is_tplink_ez && peer->tp_pw_ready)
		return i1905_send_tplink_authrej(ctx, dst_al_mac, sta_mac, block);

	uint16_t vsec = block ? (validity_sec > 0U ? validity_sec : 3600U) : 0U;
	uint8_t count = (peer && peer->bssid_count > 0) ? peer->bssid_count : 1U;
	for (uint8_t b = 0; b < count; b++) {
		uint8_t tlvs[128], body[16];
		size_t off = 0;
		const uint8_t *bssid = (peer && peer->bssid_count > 0) ?
				       peer->bssids[b] : dst_al_mac;
		memcpy(body, bssid, 6);
		body[6] = block ? 0x00U : 0x01U;
		wr_be16(body + 7, vsec);
		body[9] = 1U;
		memcpy(body + 10, sta_mac, 6);
		if ((!peer || peer->is_zte_oem) &&
		    !tlv_put(tlvs, sizeof(tlvs), &off, TLV_AL_MAC_ADDRESS, ctx->al_mac, 6U))
			return -ENOSPC;
		if (!tlv_put(tlvs, sizeof(tlvs), &off, TLV_MAP_CLIENT_ASSOC_CTRL_REQ, body, 16U))
			return -ENOSPC;
		uint16_t amid = alloc_mid(ctx);
		int r = send_cmdu_peer_auto(ctx, peer, tx_if, tx_dst,
					    CMDU_CLIENT_ASSOC_CTRL_REQ, amid,
					    tlvs, sizeof(tlvs), off);
		if (r == 0)
			queue_reliable_cmdu(ctx, peer, tx_if, tx_dst,
					    CMDU_CLIENT_ASSOC_CTRL_REQ, amid, tlvs, off);
		else
			rc = r;
	}
	return rc;
}

int i1905_send_client_acl_ctrl(struct i1905_ctx *ctx, const uint8_t dst_al_mac[6],
			       const uint8_t sta_mac[6], bool block)
{
	return i1905_send_client_acl_ctrl_ex(ctx, dst_al_mac, sta_mac, block,
					     block ? 3600U : 0U);
}

/* CMDU 0x8014 Client Steering Request (WFA Multi-AP §17.1.25: TLV 0x9B only) */
int i1905_send_client_steering_req(struct i1905_ctx *ctx, const uint8_t dst_al_mac[6],
				   const uint8_t cur_bssid[6], const uint8_t sta_mac[6],
				   const uint8_t target_bssid[6],
				   uint8_t target_opclass, uint8_t target_channel)
{
	uint8_t tlvs[160], body[32];
	const struct i1905_peer *peer = NULL;
	const uint8_t *tx_dst = dst_al_mac;
	const uint8_t *src_bssid = (cur_bssid && !is_zero_mac(cur_bssid)) ? cur_bssid : NULL;
	bool has_target = (target_bssid && !is_zero_mac(target_bssid));
	int tx_if = ctx->default_ifindex;
	size_t off = 0;

	if (!ctx || !dst_al_mac || !sta_mac)
		return -EINVAL;

	for (unsigned int i = 0; i < I1905_MAX_PEERS; i++) {
		if (ctx->peers[i].used && memcmp(ctx->peers[i].al_mac, dst_al_mac, 6) == 0) {
			peer = &ctx->peers[i];
			tx_dst = peer->src_mac;
			if (peer->rx_ifindex > 0)
				tx_if = peer->rx_ifindex;
			if (!src_bssid) {
				for (uint8_t s = 0; s < peer->sta_count; s++) {
					if (memcmp(peer->sta_macs[s], sta_mac, 6) == 0 &&
					    !is_zero_mac(peer->sta_bssid[s])) {
						src_bssid = peer->sta_bssid[s];
						break;
					}
				}
				if (!src_bssid && peer->bssid_count > 0)
					src_bssid = peer->bssids[0];
			}
			break;
		}
	}
	if (peer && peer->is_tplink_ez && peer->tp_pw_ready && has_target)
		return i1905_send_tplink_steer(ctx, dst_al_mac, sta_mac, target_bssid);

	if (!src_bssid)
		src_bssid = dst_al_mac;
	if (has_target && target_opclass == 0)
		target_opclass = (target_channel > 14U) ?
				 (target_channel >= 149U ? 125U : 115U) : 81U;

	memcpy(body, src_bssid, 6U);
	/* WFA §17.2.29: bit7=Mandate, bit6=DisassocImminent (only if roam_force), bit5=Abridged */
	body[6] = has_target ? (ctx->roam_force ? 0xE0U : 0xA0U) : (ctx->roam_force ? 0x40U : 0x00U);
	wr_be16(body + 7U, has_target ? 0U : 60U);
	wr_be16(body + 9U, ctx->roam_force ? 100U : 0U);
	body[11] = 1U;
	memcpy(body + 12U, sta_mac, 6U);
	if (has_target) {
		body[18] = 1U;
		memcpy(body + 19U, target_bssid, 6U);
		body[25] = target_opclass;
		body[26] = target_channel;
	} else {
		body[18] = 0U;
	}

	if (!tlv_put(tlvs, sizeof(tlvs), &off, TLV_MAP_STEERING_REQUEST,
		     body, has_target ? 27U : 19U))
		return -ENOSPC;
	uint16_t smid = alloc_mid(ctx);
	ctx->last_steer_mid = smid;
	ctx->steer_tx_cnt++;
	int rc = send_cmdu_peer_auto(ctx, peer, tx_if, tx_dst,
				     CMDU_CLIENT_STEERING_REQ, smid,
				     tlvs, sizeof(tlvs), off);
	if (rc == 0)
		queue_reliable_cmdu(ctx, peer, tx_if, tx_dst,
				    CMDU_CLIENT_STEERING_REQ, smid, tlvs, off);
	return rc;
}

/* ZTE OEM 00:19:C6 Remote Reboot (MsgClass=0x07, Sub-TLV=0x20, len=7, DEF-12 fix) */
int i1905_send_zte_node_reboot(struct i1905_ctx *ctx, const uint8_t dst_al_mac[6])
{
	uint8_t tlvs[64], zpay[16];
	const uint8_t *tx_dst = dst_al_mac;
	int tx_if = ctx->default_ifindex;
	size_t off = 0;

	for (unsigned int i = 0; i < I1905_MAX_PEERS; i++) {
		if (ctx->peers[i].used && memcmp(ctx->peers[i].al_mac, dst_al_mac, 6) == 0) {
			tx_dst = ctx->peers[i].src_mac;
			if (ctx->peers[i].rx_ifindex > 0)
				tx_if = ctx->peers[i].rx_ifindex;
			break;
		}
	}

	ctx->zte_tunnel_seq = (uint8_t)((ctx->zte_tunnel_seq + 1U) & 7U);
	memcpy(zpay, ZTE_1905_OUI, 3);
	zpay[3] = 0x02; zpay[4] = ctx->zte_tunnel_seq; zpay[5] = 0x07;
	zpay[6] = 0x20U; wr_be16(zpay + 7, 7);
	memcpy(zpay + 9, dst_al_mac, 6);
	zpay[15] = 0x01;

	if (!tlv_put(tlvs, sizeof(tlvs), &off, TLV_AL_MAC_ADDRESS, ctx->al_mac, 6) ||
	    !tlv_put(tlvs, sizeof(tlvs), &off, TLV_VENDOR_SPECIFIC, zpay, 16))
		return -ENOSPC;

	return send_cmdu_tlvs(ctx, tx_if, tx_dst,
			      CMDU_VENDOR_SPECIFIC, alloc_mid(ctx), false, tlvs, off);
}

/* ZTE OEM 00:19:C6 Panel LED Light On/Off (MsgClass=0x07, Sub-TLV=0x21, len=7, DEF-12 fix) */
int i1905_send_zte_node_light(struct i1905_ctx *ctx, const uint8_t dst_al_mac[6], bool on)
{
	uint8_t tlvs[64], zpay[16];
	const uint8_t *tx_dst = dst_al_mac;
	int tx_if = ctx->default_ifindex;
	size_t off = 0;

	for (unsigned int i = 0; i < I1905_MAX_PEERS; i++) {
		if (ctx->peers[i].used && memcmp(ctx->peers[i].al_mac, dst_al_mac, 6) == 0) {
			ctx->peers[i].light_state = on ? 1 : 0;
			tx_dst = ctx->peers[i].src_mac;
			if (ctx->peers[i].rx_ifindex > 0)
				tx_if = ctx->peers[i].rx_ifindex;
			break;
		}
	}

	ctx->zte_tunnel_seq = (uint8_t)((ctx->zte_tunnel_seq + 1U) & 7U);
	memcpy(zpay, ZTE_1905_OUI, 3);
	zpay[3] = 0x02; zpay[4] = ctx->zte_tunnel_seq; zpay[5] = 0x07;
	zpay[6] = 0x21U; wr_be16(zpay + 7, 7);
	memcpy(zpay + 9, dst_al_mac, 6);
	zpay[15] = on ? 0x01U : 0x00U;

	if (!tlv_put(tlvs, sizeof(tlvs), &off, TLV_AL_MAC_ADDRESS, ctx->al_mac, 6) ||
	    !tlv_put(tlvs, sizeof(tlvs), &off, TLV_VENDOR_SPECIFIC, zpay, 16))
		return -ENOSPC;

	int rc = send_cmdu_tlvs(ctx, tx_if, tx_dst,
				CMDU_VENDOR_SPECIFIC, alloc_mid(ctx), false, tlvs, off);
	/* PH-05: Immediately trigger 0x000D -> 0x000E (sub 0x21) authoritative LED readback */
	(void)send_cmdu_tlvs(ctx, tx_if, tx_dst,
			     CMDU_HIGHER_LAYER_QUERY, alloc_mid(ctx), false, NULL, 0U);
	return rc;
}

/* TP-Link EasyMesh TPDS sub=0x6A LED On/Off & Remote Reboot */
int i1905_send_tplink_led(struct i1905_ctx *ctx, const uint8_t dst_al_mac[6], bool on)
{
	struct i1905_peer *peer = NULL;
	char json[192];
	const char *rid;

	if (!ctx || !dst_al_mac)
		return -EINVAL;
	for (unsigned int i = 0; i < I1905_MAX_PEERS; i++) {
		if (ctx->peers[i].used && memcmp(ctx->peers[i].al_mac, dst_al_mac, 6) == 0) {
			peer = &ctx->peers[i];
			break;
		}
	}
	if (!peer || !peer->is_tplink_ez || !peer->tp_pw_ready)
		return -ENOTCONN;

	/* PH-02: Invalidate stale tp_led_json so UI never snaps back for 20s */
	peer->light_state = on ? 1 : 0;
	peer->tp_led_json[0] = '\0';
	peer->tp_poll_step = 1U;
	if (peer->tp_led_caps == 1U) {
		rid = on ? "led_on_1" : "led_off_1";
		snprintf(json, sizeof(json),
			 "{\"method\":\"set\",\"led\":{\"config\":{\"mesh_led_enable\":%d}}}",
			 on ? 1 : 0);
	} else {
		rid = on ? "led_on" : "led_off";
		snprintf(json, sizeof(json),
			 "{\"method\":\"set\",\"led\":{\"config\":{\"mesh_led_enable\":%d,\"sys_led_enable\":\"%s\"}}}",
			 on ? 1 : 0, on ? "on" : "off");
	}
	tp_send_passthrough_ds(ctx, peer->rx_ifindex > 0 ? peer->rx_ifindex : ctx->default_ifindex,
			       peer->src_mac, rid, json);
	return 0;
}

int i1905_send_tplink_txpower(struct i1905_ctx *ctx, const uint8_t dst_al_mac[6],
			      uint8_t band, uint8_t level)
{
	struct i1905_peer *peer = NULL;
	const char *bname;
	char rid[16], json[128];

	if (!ctx || !dst_al_mac || band > 1U || level > 2U)
		return -EINVAL;
	for (unsigned int i = 0; i < I1905_MAX_PEERS; i++) {
		if (ctx->peers[i].used && memcmp(ctx->peers[i].al_mac, dst_al_mac, 6) == 0) {
			peer = &ctx->peers[i];
			break;
		}
	}
	if (!peer || !peer->is_tplink_ez || !peer->tp_pw_ready)
		return -ENOTCONN;

	bname = (band == 0U) ? "wlan_host_2g" : "wlan_host_5g";
	snprintf(rid, sizeof(rid), "pwr_%s_%u", (band == 0U) ? "2g" : "5g", (unsigned int)level);
	snprintf(json, sizeof(json),
		 "{\"method\":\"set\",\"wireless\":{\"%s\":{\"power\":\"%u\"}}}",
		 bname, (unsigned int)level);
	tp_send_passthrough_ds(ctx, peer->rx_ifindex > 0 ? peer->rx_ifindex : ctx->default_ifindex,
			       peer->src_mac, rid, json);
	return 0;
}

int i1905_send_tplink_radio_cfg(struct i1905_ctx *ctx, const uint8_t dst_al_mac[6],
				uint8_t band, int channel, int bw_code)
{
	struct i1905_peer *peer = NULL;
	const char *bname;
	char rid[16], fields[96], json[192];
	size_t foff = 0;

	if (!ctx || !dst_al_mac || band > 1U)
		return -EINVAL;
	if (channel < -1 || channel > 196 || bw_code < -1 || bw_code > 5)
		return -EINVAL;
	if (channel < 0 && bw_code < 0)
		return 0;

	for (unsigned int i = 0; i < I1905_MAX_PEERS; i++) {
		if (ctx->peers[i].used && memcmp(ctx->peers[i].al_mac, dst_al_mac, 6) == 0) {
			peer = &ctx->peers[i];
			break;
		}
	}
	if (!peer || !peer->is_tplink_ez || !peer->tp_pw_ready)
		return -ENOTCONN;

	if (channel >= 0) {
		int n = snprintf(fields + foff, sizeof(fields) - foff,
				 "\"channel\":\"%d\"", channel);
		if (n > 0 && (size_t)n < sizeof(fields) - foff)
			foff += (size_t)n;
	}
	if (bw_code >= 0) {
		int n = snprintf(fields + foff, sizeof(fields) - foff,
				 "%s\"bandwidth\":\"%d\"",
				 (foff > 0) ? "," : "", bw_code);
		if (n > 0 && (size_t)n < sizeof(fields) - foff)
			foff += (size_t)n;
	}
	if (foff == 0)
		return 0;

	bname = (band == 0U) ? "wlan_host_2g" : "wlan_host_5g";
	snprintf(rid, sizeof(rid), "rcfg_%s", (band == 0U) ? "2g" : "5g");
	snprintf(json, sizeof(json),
		 "{\"method\":\"set\",\"wireless\":{\"%s\":{%s}}}",
		 bname, fields);
	tp_send_passthrough_ds(ctx, peer->rx_ifindex > 0 ? peer->rx_ifindex : ctx->default_ifindex,
			       peer->src_mac, rid, json);
	return 0;
}

int i1905_send_tplink_wireless_config(struct i1905_ctx *ctx, const uint8_t dst_al_mac[6])
{
	struct i1905_peer *peer = NULL;

	if (!ctx || !dst_al_mac)
		return -EINVAL;
	for (unsigned int i = 0; i < I1905_MAX_PEERS; i++) {
		if (ctx->peers[i].used && memcmp(ctx->peers[i].al_mac, dst_al_mac, 6) == 0) {
			peer = &ctx->peers[i];
			break;
		}
	}
	if (!peer || !peer->is_tplink_ez || !peer->tp_pw_ready)
		return -ENOTCONN;
	peer->tp_wlan_sync_tries = 0;
	peer->tp_wlan_sync_mono = 0;
	return tp_send_wireless_config_peer(ctx, peer, false, false);
}

int i1905_send_tplink_reboot(struct i1905_ctx *ctx, const uint8_t dst_al_mac[6])
{
	const struct i1905_peer *peer = NULL;

	if (!ctx || !dst_al_mac)
		return -EINVAL;
	for (unsigned int i = 0; i < I1905_MAX_PEERS; i++) {
		if (ctx->peers[i].used && memcmp(ctx->peers[i].al_mac, dst_al_mac, 6) == 0) {
			peer = &ctx->peers[i];
			break;
		}
	}
	if (!peer || !peer->is_tplink_ez || !peer->tp_pw_ready)
		return -ENOTCONN;

	tp_send_passthrough_ds(ctx, peer->rx_ifindex > 0 ? peer->rx_ifindex : ctx->default_ifindex,
			       peer->src_mac, "reboot",
			       "{\"method\":\"do\",\"system\":{\"reboot\":null}}");
	return 0;
}

/* TP-Link EasyMesh native remote BTM steer: encrypted sub=0x4A (steer_on_aps_request) */
int i1905_send_tplink_steer(struct i1905_ctx *ctx, const uint8_t dst_al_mac[6],
			    const uint8_t sta_mac[6], const uint8_t target_bssid[6])
{
	const struct i1905_peer *peer = NULL;
	uint8_t val[22], pay[48], inner[192];
	size_t poff = 0, ioff = 0;
	int out_if;

	if (!ctx || !dst_al_mac || !sta_mac || !target_bssid || is_zero_mac(target_bssid))
		return -EINVAL;
	for (unsigned int i = 0; i < I1905_MAX_PEERS; i++) {
		if (ctx->peers[i].used && memcmp(ctx->peers[i].al_mac, dst_al_mac, 6) == 0) {
			peer = &ctx->peers[i];
			break;
		}
	}
	if (!peer || !peer->is_tplink_ez || !peer->tp_pw_ready)
		return -ENOTCONN;

	memcpy(val, ctx->al_mac, 6U);
	memcpy(val + 6U, sta_mac, 6U);
	wr_be32(val + 12U, 0U);
	memcpy(val + 16U, target_bssid, 6U);

	pay[0] = 0x01U;
	wr_be16(pay + 1U, (uint16_t)sizeof(val));
	memcpy(pay + 3U, val, sizeof(val));
	poff = 3U + sizeof(val);
	pay[poff++] = 0x00U;
	pay[poff++] = 0x00U;
	pay[poff++] = 0x00U;

	if (!tlv_put_tplink_sub(inner, sizeof(inner), &ioff, 0x4AU, pay, (uint16_t)poff) ||
	    !tlv_put_tplink_common_tail(ctx, inner, sizeof(inner), &ioff))
		return -ENOSPC;

	out_if = (peer->rx_ifindex > 0) ? peer->rx_ifindex : ctx->default_ifindex;
	ctx->steer_tx_cnt++;
	return tp_send_encrypted_cmdu(ctx, out_if, peer->src_mac,
				      CMDU_VENDOR_SPECIFIC, alloc_mid(ctx),
				      false, 0x4AU, inner, ioff);
}

/* TP-Link EasyMesh native STA auth-reject / abort: encrypted sub=0x49 */
int i1905_send_tplink_authrej(struct i1905_ctx *ctx, const uint8_t dst_al_mac[6],
			      const uint8_t sta_mac[6], bool block)
{
	const struct i1905_peer *peer = NULL;
	uint8_t val[12], pay[32], inner[192];
	size_t poff = 0, ioff = 0;
	int out_if;

	if (!ctx || !dst_al_mac || !sta_mac)
		return -EINVAL;
	for (unsigned int i = 0; i < I1905_MAX_PEERS; i++) {
		if (ctx->peers[i].used && memcmp(ctx->peers[i].al_mac, dst_al_mac, 6) == 0) {
			peer = &ctx->peers[i];
			break;
		}
	}
	if (!peer || !peer->is_tplink_ez || !peer->tp_pw_ready)
		return -ENOTCONN;

	memcpy(val, ctx->al_mac, 6U);
	memcpy(val + 6U, sta_mac, 6U);

	pay[0] = block ? 0x01U : 0x02U;
	wr_be16(pay + 1U, (uint16_t)sizeof(val));
	memcpy(pay + 3U, val, sizeof(val));
	poff = 3U + sizeof(val);
	pay[poff++] = 0x00U;
	pay[poff++] = 0x00U;
	pay[poff++] = 0x00U;

	if (!tlv_put_tplink_sub(inner, sizeof(inner), &ioff, 0x49U, pay, (uint16_t)poff) ||
	    !tlv_put_tplink_common_tail(ctx, inner, sizeof(inner), &ioff))
		return -ENOSPC;

	out_if = (peer->rx_ifindex > 0) ? peer->rx_ifindex : ctx->default_ifindex;
	return tp_send_encrypted_cmdu(ctx, out_if, peer->src_mac,
				      CMDU_VENDOR_SPECIFIC, alloc_mid(ctx),
				      false, 0x49U, inner, ioff);
}

/* ZTE OEM 00:19:C6 Wi-Fi 7 MLO Tunnel Notification (02 00 fe) (D-044) */
int i1905_send_zte_mlo_sync(struct i1905_ctx *ctx, const uint8_t dst_al_mac[6], bool mlo_en)
{
	uint8_t tlvs[128], zpay[64];
	const uint8_t *tx_dst = dst_al_mac;
	int tx_if = ctx->default_ifindex;
	size_t off = 0;

	for (unsigned int i = 0; i < I1905_MAX_PEERS; i++) {
		if (ctx->peers[i].used && memcmp(ctx->peers[i].al_mac, dst_al_mac, 6) == 0) {
			tx_dst = ctx->peers[i].src_mac;
			if (ctx->peers[i].rx_ifindex > 0)
				tx_if = ctx->peers[i].rx_ifindex;
			break;
		}
	}

	ctx->zte_tunnel_seq = (uint8_t)((ctx->zte_tunnel_seq + 1U) & 7U);
	memset(zpay, 0, sizeof(zpay));
	memcpy(zpay, ZTE_1905_OUI, 3);
	zpay[3] = 0x02; zpay[4] = ctx->zte_tunnel_seq; zpay[5] = 0xFEU;
	zpay[6] = 0xFEU; wr_be16(zpay + 7, 50);
	wr_be16(zpay + 9, 36);
	memcpy(zpay + 11, "cspd.wlan_manage.wlan_mgr", 25);
	wr_be32(zpay + 47, 1U);
	wr_be32(zpay + 51, 4U);
	wr_be32(zpay + 55, mlo_en ? 1U : 0U);

	if (!tlv_put(tlvs, sizeof(tlvs), &off, TLV_AL_MAC_ADDRESS, ctx->al_mac, 6) ||
	    !tlv_put(tlvs, sizeof(tlvs), &off, TLV_VENDOR_SPECIFIC, zpay, 59))
		return -ENOSPC;

	return send_cmdu_tlvs(ctx, tx_if, tx_dst,
			      CMDU_VENDOR_SPECIFIC, alloc_mid(ctx), false, tlvs, off);
}

int i1905_forget_peer(struct i1905_ctx *ctx, const uint8_t al_mac[6])
{
	if (!ctx || !al_mac)
		return -EINVAL;
	clear_peer_pending_acks(ctx, al_mac, NULL);
	for (unsigned int i = 0; i < I1905_MAX_PEERS; i++) {
		if (!ctx->peers[i].used)
			continue;
		if (memcmp(ctx->peers[i].al_mac, al_mac, 6) == 0 ||
		    memcmp(ctx->peers[i].src_mac, al_mac, 6) == 0) {
			clear_peer_pending_acks(ctx, ctx->peers[i].al_mac, ctx->peers[i].src_mac);
			memset(&ctx->peers[i], 0, sizeof(ctx->peers[i]));
		}
	}
	uint8_t out_cnt = 0;
	for (uint8_t i = 0; i < ctx->enrolled_count && i < I1905_MAX_PEERS; i++) {
		if (memcmp(ctx->enrolled_macs[i], al_mac, 6) != 0) {
			if (out_cnt != i)
				memcpy(ctx->enrolled_macs[out_cnt], ctx->enrolled_macs[i], 6);
			out_cnt++;
		}
	}
	ctx->enrolled_count = out_cnt;
	return 0;
}

/* ---------------- Complete CMDU Dispatcher ---------------- */

static void send_1905_ack(struct i1905_ctx *ctx, int rx_ifindex,
			  const uint8_t dst_mac[6], uint16_t rx_mid)
{
	uint8_t tlvs[96];
	const struct i1905_peer *peer = find_peer_by_src_or_al(ctx, dst_mac);

	if (peer && peer->is_tplink_ez && peer->tp_pw_ready) {
		(void)send_cmdu_peer_auto(ctx, peer, rx_ifindex, dst_mac,
					  CMDU_1905_ACK, rx_mid,
					  tlvs, sizeof(tlvs), 0U);
		return;
	}
	(void)send_cmdu_tlvs(ctx, rx_ifindex, dst_mac, CMDU_1905_ACK,
			     rx_mid, false, NULL, 0);
}

static void send_higher_layer_resp(struct i1905_ctx *ctx,
				   const struct i1905_peer *peer,
				   int rx_ifindex,
				   const uint8_t dst_mac[6], uint16_t rx_mid)
{
	uint8_t tlvs[512], dev_id[192], ipv4_tlv[32], zhop[16];
	size_t off = 0;
	uint8_t prof_v = 0x01; /* 1905.1a */

	memset(dev_id, 0, sizeof(dev_id));
	snprintf((char *)dev_id, 64, "%s", ctx->hostname);
	snprintf((char *)dev_id + 64, 64, "ZTE");
	snprintf((char *)dev_id + 128, 64, "%s", ctx->model);

	memset(ipv4_tlv, 0, sizeof(ipv4_tlv));
	ipv4_tlv[0] = 1;
	memcpy(ipv4_tlv + 1, ctx->al_mac, 6);
	ipv4_tlv[7] = 1;
	ipv4_tlv[8] = ctx->is_controller ? 2U : 1U;
	memcpy(ipv4_tlv + 9, ctx->ipv4, 4);

	(void)tlv_put(tlvs, sizeof(tlvs), &off, TLV_AL_MAC_ADDRESS, ctx->al_mac, 6);
	(void)tlv_put(tlvs, sizeof(tlvs), &off, TLV_1905_PROFILE_VERSION, &prof_v, 1);
	(void)tlv_put(tlvs, sizeof(tlvs), &off, TLV_DEVICE_IDENTIFICATION, dev_id, 192);
	(void)tlv_put(tlvs, sizeof(tlvs), &off, TLV_IPV4, ipv4_tlv, 17);

	/* ZTE OEM CurHop = 2 sub-TLV 0x43 (Controller) or LED state sub-TLV 0x21 (Slave) */
	if (peer_wants_zte_oem_ext(ctx, peer)) {
		if (ctx->is_controller) {
			memcpy(zhop, ZTE_1905_OUI, 3);
			zhop[3] = 0x02; zhop[4] = 0x00; zhop[5] = 0x00;
			zhop[6] = 0x43; wr_be16(zhop + 7, 4);
			wr_be32(zhop + 9, 2U);
			(void)tlv_put(tlvs, sizeof(tlvs), &off, TLV_VENDOR_SPECIFIC, zhop, 13);
		} else {
			memcpy(zhop, ZTE_1905_OUI, 3);
			zhop[3] = 0x02; zhop[4] = 0x00; zhop[5] = 0x07;
			zhop[6] = 0x21U; wr_be16(zhop + 7, 7U);
			memcpy(zhop + 9, ctx->al_mac, 6U);
			zhop[15] = ctx->local_led_on ? 0x01U : 0x00U;
			(void)tlv_put(tlvs, sizeof(tlvs), &off, TLV_VENDOR_SPECIFIC, zhop, 16U);
		}
	}

	(void)send_cmdu_peer_auto(ctx, peer, rx_ifindex, dst_mac,
				  CMDU_HIGHER_LAYER_RESPONSE, rx_mid,
				  tlvs, sizeof(tlvs), off);
}

static bool ipv4_same_slash24(const uint8_t a[4], const uint8_t b[4])
{
	return (a[0] != 0 || a[1] != 0 || a[2] != 0 || a[3] != 0) &&
	       a[0] == b[0] && a[1] == b[1] && a[2] == b[2];
}

static bool ip_str_in_ctrl_subnet(const struct i1905_ctx *ctx, const char *ip_str)
{
	unsigned int o0 = 0, o1 = 0, o2 = 0, o3 = 0;
	if (!ip_str || !ip_str[0] ||
	    (ctx->ipv4[0] == 0 && ctx->ipv4[1] == 0 && ctx->ipv4[2] == 0 && ctx->ipv4[3] == 0))
		return true;
	if (sscanf(ip_str, "%u.%u.%u.%u", &o0, &o1, &o2, &o3) != 4 ||
	    o0 > 255U || o1 > 255U || o2 > 255U || o3 > 255U)
		return false;
	uint8_t oct[4] = { (uint8_t)o0, (uint8_t)o1, (uint8_t)o2, (uint8_t)o3 };
	return ipv4_same_slash24(ctx->ipv4, oct);
}

static void parse_ipv4_tlv_payload(const struct i1905_ctx *ctx,
				   const uint8_t *v, size_t l, char out_ip[16])
{
	if (l < 1)
		return;
	uint8_t nif = v[0];
	size_t q = 1;
	uint8_t best_ip[4] = { 0, 0, 0, 0 };
	int best_score = 0;

	for (uint8_t i = 0; i < nif && q + 7U <= l; i++) {
		uint8_t nip = v[q + 6U];
		q += 7U;
		for (uint8_t a = 0; a < nip && q + 9U <= l; a++) {
			uint8_t atype = v[q];
			const uint8_t *ip = v + q + 1U;
			if ((ip[0] != 0 || ip[1] != 0 || ip[2] != 0 || ip[3] != 0) &&
			    ip[0] != 127 && !(ip[0] == 169 && ip[1] == 254)) {
				int score = 1;
				if (atype == 1U)
					score = 2;
				if (ipv4_same_slash24(ctx->ipv4, ip))
					score = (atype == 1U) ? 4 : 3;
				if (score > best_score) {
					best_score = score;
					memcpy(best_ip, ip, 4);
				}
			}
			q += 9U;
		}
	}
	if (best_score > 0)
		snprintf(out_ip, 16, "%u.%u.%u.%u",
			 best_ip[0], best_ip[1], best_ip[2], best_ip[3]);
}

/*
 * Fold WSC MsgType into CMDU 0x0009 dedup key so OEM stacks that reuse MID across
 * M1->M3->M5->M7->Done are never misclassified as duplicate frames (S1-PRE-18).
 */
static uint16_t compute_dedup_mtype(uint16_t mtype, const uint8_t *tlvs, size_t tlvs_len)
{
	if (mtype == CMDU_VENDOR_SPECIFIC) {
		size_t off = 0;
		while (off + 3U <= tlvs_len) {
			uint8_t t = tlvs[off];
			uint16_t l = rd_be16(tlvs + off + 1U);
			if (t == TLV_END_OF_MESSAGE || off + 3U + l > tlvs_len)
				break;
			if (t == TLV_VENDOR_SPECIFIC && l >= 6U &&
			    memcmp(tlvs + off + 3U, TPLINK_1905_OUI, 3) == 0)
				return (uint16_t)(0x0400U | tlvs[off + 6U]);
			off += 3U + l;
		}
		return mtype;
	}
	if (mtype != CMDU_AP_AUTOCONFIG_WSC)
		return mtype;
	size_t off = 0;
	while (off + 3U <= tlvs_len) {
		uint8_t t = tlvs[off];
		uint16_t l = rd_be16(tlvs + off + 1U);
		if (t == TLV_END_OF_MESSAGE || off + 3U + l > tlvs_len)
			break;
		if ((t == TLV_WSC || (t == 0x0FU && l >= 64U)) && l >= 8U) {
			uint8_t wm = wsc_peek_msg_type(tlvs + off + 3U, l);
			if (wm != 0)
				return (uint16_t)(0x0900U | wm);
		}
		off += 3U + l;
	}
	return mtype;
}

static bool cmdu_needs_1905_ack(uint16_t mtype)
{
	switch (mtype) {
	case CMDU_MULTIAP_POLICY_CFG_REQ:
	case CMDU_CHAN_PREF_REPORT:
	case CMDU_OPERATING_CHANNEL_REPORT:
	case CMDU_UNASSOC_STA_LINK_METRICS_RSP:
	case CMDU_BEACON_METRICS_RESPONSE:
	case CMDU_COMBINED_INFRA_METRICS:
	case CMDU_CLIENT_STEERING_REQ:
	case CMDU_CLIENT_STEERING_BTM_REPORT:
	case CMDU_CLIENT_ASSOC_CTRL_REQ:
	case CMDU_STEERING_COMPLETED:
	case CMDU_HIGHER_LAYER_DATA:
	case CMDU_BACKHAUL_STEERING_RESP:
	case CMDU_CHANNEL_SCAN_REPORT:
	case CMDU_CAC_REQUEST:
	case CMDU_CAC_TERMINATION:
	case CMDU_CLIENT_DISASSOC_STATS:
	case CMDU_SERVICE_PRIORITIZATION_REQ:
	case CMDU_ERROR_RESPONSE:
	case CMDU_ASSOC_STATUS_NOTIFY:
	case CMDU_TUNNELED:
	case CMDU_BH_STA_CAP_REPORT:
	case 0x8033U:
		return true;
	default:
		return false;
	}
}

static bool cmdu_check_and_record_dedup(struct i1905_ctx *ctx,
					const uint8_t src_mac[6],
					uint16_t dedup_mtype, uint16_t mid,
					int64_t now_mono)
{
	for (unsigned int i = 0; i < 128U; i++) {
		if (ctx->dedup[i].exp_mono >= now_mono &&
		    ctx->dedup[i].mid == mid &&
		    ctx->dedup[i].mtype == dedup_mtype &&
		    memcmp(ctx->dedup[i].src_mac, src_mac, 6) == 0)
			return true;
	}
	unsigned int di = ctx->dedup_idx++ & 127U;
	memcpy(ctx->dedup[di].src_mac, src_mac, 6);
	ctx->dedup[di].mid = mid;
	ctx->dedup[di].mtype = dedup_mtype;
	ctx->dedup[di].exp_mono = now_mono + 12;
	return false;
}

/* Parse TLV 0x96 Associated STA Link Metrics inside CMDU 0x800C / 0x800E (S1-PRE-09) */
static uint16_t norm_1905_rate_mbps(uint32_t raw)
{
	/*
	 * WFA Multi-AP §17.2.24 specifies Kbps (e.g. 2402000 for 2402 Mbps), while
	 * several OEM agents emit Mbps directly (e.g. 2402). Convert >100000 as Kbps,
	 * and reject impossible Wi-Fi PHY values (>11520 Mbps, 4x4 EHT320 max).
	 */
	if (raw == 0U || raw == 0xFFFFFFFFU)
		return 0U;
	if (raw > 100000U) {
		uint32_t mbps = (raw + 500U) / 1000U;
		return (mbps <= 11520U) ? (uint16_t)mbps : 0U;
	}
	return (raw <= 11520U) ? (uint16_t)raw : 0U;
}

static void parse_sta_link_metrics_tlvs(struct i1905_peer *peer,
					const uint8_t *tlvs, size_t tlvs_len)
{
	size_t p = 0;

	if (!peer)
		return;
	while (p + 3U <= tlvs_len) {
		uint8_t t = tlvs[p];
		uint16_t l = rd_be16(tlvs + p + 1U);
		if (t == TLV_END_OF_MESSAGE || p + 3U + l > tlvs_len)
			break;
		const uint8_t *v = tlvs + p + 3U;
		if (t == TLV_MAP_ASSOC_STA_LINK_METRICS && l >= 7U) {
			/*
			 * Standard WFA emits one TLV 0x96 per STA; TP-Link packs multiple
			 * consecutive [6B STA][1B nbss][nbss * 19B] entries inside one TLV 0x96.
			 */
			size_t off = 0;
			while (off + 7U <= l) {
				const uint8_t *sta_mac = v + off;
				uint8_t nbss = v[off + 6U];
				size_t rec_len = 7U + (size_t)nbss * 19U;
				if (nbss == 0U || off + rec_len > l)
					break;
				const uint8_t *b0 = v + off + 7U;
				uint32_t dl_raw = rd_be32(b0 + 10U);
				uint32_t ul_raw = rd_be32(b0 + 14U);
				uint8_t rcpi = b0[18U];
				uint16_t dl_m = norm_1905_rate_mbps(dl_raw);
				uint16_t ul_m = norm_1905_rate_mbps(ul_raw);
				int8_t rssi_dbm = 0;

				/*
				 * Live two-point physical verification on TP-Link TL-7DR6430 proves:
				 * 1. ul_raw carries exact negotiated PHY Mbps (e.g. 2402/2162/1921/1729).
				 * 2. b0[18] (rcpi) is corrupted as (hosts_info.online_host.rssi + 110) * 2 mod 256.
				 * 3. dl_raw (b0[10..13]) holds 00 00 <frac> <int8_dbm> — a little-endian
				 *    signed Q8.8 AP-side uplink RSSI in dBm (e.g. 00 00 c8 d5 -> -42.22 dBm,
				 *    tracking +21 dB lockstep when LittleAir moved from -47 to -28 dBm).
				 * Report symmetrical PHY Mbps (rx=ul_m, tx=ul_m) and decode Q8.8 RSSI.
				 */
				if (peer->is_tplink_ez) {
					dl_m = ul_m;
					rssi_dbm = 0;
					if (b0[10] == 0x00U && b0[11] == 0x00U &&
					    dl_raw != ul_raw &&
					    b0[13] >= 0x97U && b0[13] <= 0xF1U) {
						int16_t q88 = (int16_t)((uint16_t)b0[12] |
									((uint16_t)b0[13] << 8));
						int rssi = (q88 >= 0 ? (q88 + 128) : (q88 - 128)) / 256;
						if (rssi >= -105 && rssi <= -15)
							rssi_dbm = (int8_t)rssi;
					}
				} else {
					if (dl_m == 0U && ul_m > 0U)
						dl_m = ul_m;
					else if (ul_m == 0U && dl_m > 0U)
						ul_m = dl_m;
					if (rcpi >= 1U && rcpi <= 220U) {
						int rssi = ((int)rcpi / 2) - 110;
						if (rssi < -105) rssi = -105;
						if (rssi > -15)  rssi = -15;
						rssi_dbm = (int8_t)rssi;
					}
				}
				peer_update_sta_metric(peer, sta_mac, rssi_dbm, ul_m, dl_m);
				off += rec_len;
			}
		}
		p += 3U + l;
	}
}

/* ---------------- Clean-Room TP-Link EasyMesh Pairwise & CCM Uplink ---------------- */

static void tp_ensure_keys(struct i1905_ctx *ctx)
{
	if (ctx->tp_keys_ready)
		return;
	if (zm_csprng(ctx->tp_ucast_key, 16U) < 0)
		memset(ctx->tp_ucast_key, 0x5AU, 16U);
	if (zm_csprng(ctx->tp_mcast_key, 16U) < 0)
		memset(ctx->tp_mcast_key, 0xA5U, 16U);
	ctx->tp_ucast_key[0] |= 0x01U; /* guarantee non-zero */
	ctx->tp_mcast_key[0] |= 0x02U;
	/*
	 * TP-Link dms Refresh PN (0x6bc684) rejects any PN <= RE's stored_pn via
	 * signed 64-bit LE cmp_pn_bytes. Seed from wall-clock (sec << 20, < 2^52)
	 * so CAP restarts and keep-settings sysupgrades are strictly monotonic.
	 */
	struct timespec ts;
	uint64_t base_pn = (1ULL << 52);
	if (clock_gettime(CLOCK_REALTIME, &ts) == 0 && ts.tv_sec > 1700000000LL)
		base_pn = ((uint64_t)ts.tv_sec) << 20;
	ctx->tp_ucast_pn = base_pn;
	ctx->tp_mcast_pn = base_pn;
	ctx->tp_keys_ready = true;
}

static const char *tp_pick_token_seed(const struct i1905_ctx *ctx, uint8_t idx)
{
	const char *pool[8];
	uint8_t n = 0;

	if (!ctx)
		return "ZWRT";
	for (uint8_t i = 0; i < ctx->tp_token_cand_cnt && i < 6U && n < 8U; i++) {
		if (ctx->tp_token_cands[i][0] != '\0')
			pool[n++] = ctx->tp_token_cands[i];
	}
	if (n == 0U) {
		if (ctx->tp_token_ssid[0] != '\0')
			pool[n++] = ctx->tp_token_ssid;
		for (uint8_t bi = 0; bi < ctx->bss_count && bi < I1905_MAX_BSS_SLOTS && n < 7U; bi++) {
			if (ctx->bss[bi].enabled && !ctx->bss[bi].is_backhaul &&
			    ctx->bss[bi].ssid[0] != '\0') {
				bool dup = false;
				for (uint8_t k = 0; k < n; k++) {
					if (strcmp(pool[k], ctx->bss[bi].ssid) == 0) {
						dup = true;
						break;
					}
				}
				if (!dup)
					pool[n++] = ctx->bss[bi].ssid;
				break;
			}
		}
		if (n < 8U) {
			bool has_zwrt = false;
			for (uint8_t k = 0; k < n; k++) {
				if (strcmp(pool[k], "ZWRT") == 0) {
					has_zwrt = true;
					break;
				}
			}
			if (!has_zwrt)
				pool[n++] = "ZWRT";
		}
	}
	if (n == 0U)
		return "ZWRT";
	return pool[idx % n];
}

static void tp_wr_le64(uint8_t out[8], uint64_t v)
{
	for (int i = 0; i < 8; i++) {
		out[i] = (uint8_t)(v & 0xffU);
		v >>= 8;
	}
}

static bool tp_sub_tlv_put(uint8_t *buf, size_t cap, size_t *off,
			   uint8_t stype, const void *val, uint16_t slen)
{
	if (*off + 3U + slen > cap)
		return false;
	buf[*off] = stype;
	wr_be16(buf + *off + 1U, slen);
	if (slen > 0U && val)
		memcpy(buf + *off + 3U, val, slen);
	*off += 3U + slen;
	return true;
}

/* IEEE 802.11i-style PRF-SHA1 with UTF-32LE label "Pairwise key expansion" (88B) */
static void tp_derive_ptk(const uint8_t pmk[32],
			  const uint8_t peer_nonce[32], const uint8_t peer_mac[6],
			  const uint8_t local_nonce[32], const uint8_t local_mac[6],
			  uint8_t ptk_out[20])
{
	static const char lbl[] = "Pairwise key expansion";
	uint8_t buf[88U + 1U + 76U + 1U];
	size_t off = 0;

	memset(buf, 0, sizeof(buf));
	for (size_t i = 0; i < 22U; i++)
		buf[i * 4U] = (uint8_t)lbl[i];
	off = 88U;
	buf[off++] = 0x00U;

	if (memcmp(local_mac, peer_mac, 6) < 0) {
		memcpy(buf + off, local_mac, 6);
		memcpy(buf + off + 6U, peer_mac, 6);
	} else {
		memcpy(buf + off, peer_mac, 6);
		memcpy(buf + off + 6U, local_mac, 6);
	}
	off += 12U;

	if (memcmp(local_nonce, peer_nonce, 32) < 0) {
		memcpy(buf + off, local_nonce, 32);
		memcpy(buf + off + 32U, peer_nonce, 32);
	} else {
		memcpy(buf + off, peer_nonce, 32);
		memcpy(buf + off + 32U, local_nonce, 32);
	}
	off += 64U;
	buf[off++] = 0x00U;

	zm_hmac_sha1(pmk, 32U, buf, off, ptk_out);
	zm_memzero_explicit(buf, sizeof(buf));
}

static bool tp_aes_wrap_key16(const uint8_t kek[16], const uint8_t key16[16],
			      uint8_t out48[48])
{
	size_t clen = 0;
	if (zm_csprng(out48, 16U) < 0)
		memset(out48, 0x3CU, 16U);
	if (zm_aes128_cbc_encrypt_pkcs7(kek, out48, key16, 16U,
					out48 + 16U, 32U, &clen) != 0 ||
	    clen != 32U)
		return false;
	return true;
}

/*
 * Wrap an inner IEEE 1905.1 CMDU TLV body in TP-Link's AES-128-CCM envelope
 * (OUI 00:0A:EB sub 0x59 metadata + sub 0x58 PN[8]||0x00||CCM_CT+Tag16).
 */
static int tp_send_encrypted_cmdu(struct i1905_ctx *ctx, int ifindex,
				  const uint8_t dst_mac[6], uint16_t mtype,
				  uint16_t mid, bool is_mcast,
				  uint8_t inner_tp_sub,
				  const uint8_t *inner_tlvs,
				  size_t inner_tlvs_len)
{
	uint8_t pt[1360], ct[1380], aad[37], wire[1480];
	uint8_t sub59_val[6], pn_le[8];
	size_t pt_len = inner_tlvs_len + 3U;
	size_t ct_len = 0, woff = 0;

	if (!ctx->tx_cb || pt_len > sizeof(pt))
		return -EINVAL;
	tp_ensure_keys(ctx);

	if (inner_tlvs_len > 0U)
		memcpy(pt, inner_tlvs, inner_tlvs_len);
	pt[inner_tlvs_len] = 0x00U;
	pt[inner_tlvs_len + 1U] = 0x00U;
	pt[inner_tlvs_len + 2U] = 0x00U;

	uint64_t pn = is_mcast ? ++ctx->tp_mcast_pn : ++ctx->tp_ucast_pn;
	tp_wr_le64(pn_le, pn);
	const uint8_t *key = is_mcast ? ctx->tp_mcast_key : ctx->tp_ucast_key;

	size_t sub58_val_len = 9U + pt_len + 16U;
	size_t sub58_tlv_total = 3U + 6U + sub58_val_len;

	/* Build 37B AAD: Eth[14] || CMDU_hdr[8] || sub=0x59 TLV[15] */
	memcpy(aad, dst_mac, 6);
	memcpy(aad + 6U, ctx->al_mac, 6);
	aad[12] = 0x89U;
	aad[13] = 0x3AU;
	aad[14] = 0x00U;
	aad[15] = 0x00U;
	wr_be16(aad + 16U, mtype);
	wr_be16(aad + 18U, mid);
	aad[20] = 0x00U;
	aad[21] = 0x80U; /* last_fragment=1, relay=0 */

	sub59_val[0] = 0x01U; /* crypt_ver = 1 */
	wr_be16(sub59_val + 1U, 37U); /* AAD total bytes (Eth14 + CMDU8 + sub59_15) */
	wr_be16(sub59_val + 3U, (uint16_t)sub58_tlv_total);
	sub59_val[5] = inner_tp_sub;

	size_t aoff = 22U;
	if (!tlv_put_tplink_sub(aad, sizeof(aad), &aoff, 0x59U, sub59_val, 6U) ||
	    aoff != 37U)
		return -EINVAL;

	if (zm_aes128_ccm_encrypt(key, pn_le, 8U, aad, 37U,
				  pt, pt_len, 16U,
				  ct, sizeof(ct), &ct_len) != 0)
		return -EINVAL;

	/* Assemble wire payload (after 14B Ethernet header) */
	if (23U + 3U + 6U + 9U + ct_len + 3U > sizeof(wire))
		return -ENOSPC;
	memcpy(wire, aad + 14U, 23U);
	woff = 23U;

	/* sub=0x58 TLV: 0x0B | BE16(6 + 9 + ct_len) | 00:0A:EB | 0x58 | BE16(9 + ct_len) | PN[8] | 0x00 | ct */
	wire[woff] = TLV_VENDOR_SPECIFIC;
	wr_be16(wire + woff + 1U, (uint16_t)(6U + 9U + ct_len));
	memcpy(wire + woff + 3U, TPLINK_1905_OUI, 3);
	wire[woff + 6U] = 0x58U;
	wr_be16(wire + woff + 7U, (uint16_t)(9U + ct_len));
	memcpy(wire + woff + 9U, pn_le, 8U);
	wire[woff + 17U] = 0x00U;
	memcpy(wire + woff + 18U, ct, ct_len);
	woff += 18U + ct_len;

	/* Outer End-of-Message TLV */
	wire[woff++] = 0x00U;
	wire[woff++] = 0x00U;
	wire[woff++] = 0x00U;

	return ctx->tx_cb(ctx->cb_priv, ifindex, dst_mac, wire, woff);
}

/* Send encrypted unicast TP-Link sub=0x6A (mesh_passthrough DS JSON) */
static void tp_send_passthrough_ds(struct i1905_ctx *ctx, int ifindex,
				   const uint8_t dst_mac[6],
				   const char *req_id, const char *json)
{
	uint8_t pay[1152], inner[1280];
	size_t poff = 0, ioff = 0;
	uint8_t dir = 0x00U;
	size_t id_len = strlen(req_id);
	size_t j_len = strlen(json) + 1U; /* include NUL for jsonObjectFromString */

	if (id_len == 0U || id_len > 31U || j_len > 1080U)
		return;
	if (!tp_sub_tlv_put(pay, sizeof(pay), &poff, 0x02U, req_id, (uint16_t)id_len) ||
	    !tp_sub_tlv_put(pay, sizeof(pay), &poff, 0x03U, &dir, 1U) ||
	    !tp_sub_tlv_put(pay, sizeof(pay), &poff, 0x04U, json, (uint16_t)j_len) ||
	    poff + 3U > sizeof(pay))
		return;
	pay[poff++] = 0x00U;
	pay[poff++] = 0x00U;
	pay[poff++] = 0x00U;

	if (tlv_put_tplink_sub(inner, sizeof(inner), &ioff, 0x6AU, pay, (uint16_t)poff) &&
	    tlv_put_tplink_common_tail(ctx, inner, sizeof(inner), &ioff))
		(void)tp_send_encrypted_cmdu(ctx, ifindex, dst_mac,
					     CMDU_VENDOR_SPECIFIC, alloc_mid(ctx),
					     false, 0x6AU, inner, ioff);
}

static void tp_send_wlan_get(struct i1905_ctx *ctx, int ifindex,
			     const struct i1905_peer *peer)
{
	if (!ctx || !peer)
		return;
	if (peer->tp_wlan_no_bs) {
		tp_send_passthrough_ds(ctx, ifindex, peer->src_mac, "wlan_get_2",
			"{\"method\":\"get\",\"wireless\":{\"name\":[\"wlan_host_2g\",\"wlan_host_5g\"]}}");
	} else {
		tp_send_passthrough_ds(ctx, ifindex, peer->src_mac, "wlan_get",
			"{\"method\":\"get\",\"wireless\":{\"name\":[\"wlan_bs\",\"wlan_host_2g\",\"wlan_host_5g\"]}}");
	}
}

static int tp_send_wireless_config_peer(struct i1905_ctx *ctx,
					struct i1905_peer *peer,
					bool compat_psk, bool bands_only)
{
	char json[1080];
	int jn, out_if;
	const char *rid;

	if (!ctx || !peer || !peer->is_tplink_ez || !peer->tp_pw_ready)
		return -ENOTCONN;
	jn = tp_build_wireless_json(ctx, false, compat_psk, bands_only,
				    json, sizeof(json));
	if (jn <= 0 || (size_t)jn >= sizeof(json)) {
		zm_memzero_explicit(json, sizeof(json));
		return -ENOSPC;
	}
	out_if = (peer->rx_ifindex > 0) ? peer->rx_ifindex : ctx->default_ifindex;
	rid = compat_psk ? "wlan_set_c" : (bands_only ? "wlan_set_2" : "wlan_set");
	tp_send_passthrough_ds(ctx, out_if, peer->src_mac, rid, json);
	zm_memzero_explicit(json, sizeof(json));
	return 0;
}

static bool extract_json_subobj_str(const char *jstr, const char *sec_quoted,
				    const char *key_quoted, char *out, size_t out_cap)
{
	const char *sec, *lb, *rb, *p;
	size_t o = 0;

	if (!jstr || !sec_quoted || !key_quoted || !out || out_cap == 0U)
		return false;
	sec = strstr(jstr, sec_quoted);
	if (!sec)
		return false;
	lb = strchr(sec + strlen(sec_quoted), '{');
	if (!lb)
		return false;
	rb = strchr(lb + 1, '}');
	if (!rb)
		return false;
	p = strstr(lb + 1, key_quoted);
	if (!p || p >= rb)
		return false;
	p += strlen(key_quoted);
	while (p < rb && (*p == ' ' || *p == '\t' || *p == ':'))
		p++;
	if (p >= rb)
		return false;
	if (*p == '"') {
		p++;
		while (p < rb && *p != '"' && o + 1U < out_cap) {
			if (*p == '\\' && p + 1 < rb)
				p++;
			out[o++] = *p++;
		}
	} else {
		while (p < rb && *p != ',' && *p != '}' && *p != ' ' && o + 1U < out_cap)
			out[o++] = *p++;
	}
	out[o] = '\0';
	return true;
}

static bool tp_band_json_matches(const char *jstr, const char *sec_quoted,
				 const struct i1905_bss_cfg *bss)
{
	char val[72];

	if (!extract_json_subobj_str(jstr, sec_quoted, "\"enable\"", val, sizeof(val)))
		return true; /* section absent: cannot assert mismatch */
	if (!bss || !bss->enabled || bss->ssid[0] == '\0')
		return (strcmp(val, "0") == 0);
	if (strcmp(val, "1") != 0)
		return false;
	if (extract_json_subobj_str(jstr, sec_quoted, "\"ssid\"", val, sizeof(val)) &&
	    strcmp(val, bss->ssid) != 0)
		return false;
	if (extract_json_subobj_str(jstr, sec_quoted, "\"ssidbrd\"", val, sizeof(val)) &&
	    strcmp(val, bss->hidden ? "0" : "1") != 0)
		return false;
	bool want_enc = (bss->wsc_auth != 0x0001U && bss->key[0] != '\0');
	if (extract_json_subobj_str(jstr, sec_quoted, "\"encryption\"", val, sizeof(val)) &&
	    strcmp(val, want_enc ? "1" : "0") != 0)
		return false;
	if (want_enc &&
	    extract_json_subobj_str(jstr, sec_quoted, "\"key\"", val, sizeof(val)) &&
	    val[0] != '\0' && strcmp(val, bss->key) != 0)
		return false;
	return true;
}

static bool tp_wlan_drift_detected(const struct i1905_ctx *ctx,
				   const struct i1905_peer *peer,
				   bool *bs_ok_out)
{
	const struct i1905_bss_cfg *b2 = NULL;
	const struct i1905_bss_cfg *b5 = NULL;
	bool want_bs = false, bs_ok = true;
	char val[32];

	if (bs_ok_out)
		*bs_ok_out = false;
	if (!ctx || !peer || peer->tp_wlan_json[0] == '\0')
		return false;
	tp_select_host_bss(ctx, &b2, &b5, &want_bs);

	if ((b2 || b5) &&
	    extract_json_subobj_str(peer->tp_wlan_json, "\"wlan_bs\"", "\"bs_enable\"",
				    val, sizeof(val))) {
		bs_ok = (strcmp(val, want_bs ? "1" : "0") == 0);
	}
	if (bs_ok_out)
		*bs_ok_out = bs_ok;
	if (!bs_ok)
		return true;
	if (!tp_band_json_matches(peer->tp_wlan_json, "\"wlan_host_2g\"", b2))
		return true;
	if (!tp_band_json_matches(peer->tp_wlan_json, "\"wlan_host_5g\"", b5))
		return true;
	return false;
}

/* Register CAP AL MAC into RE's /mapd/topology_db via sub=0x6A so parse_cmdu_message calls netif_eth_set_bh() */
static void tp_sync_cap_to_re_topo_db(struct i1905_ctx *ctx, int ifindex,
				      const uint8_t dst_mac[6], bool do_set)
{
	char mac_key[16], json[256];
	const uint8_t *m = ctx->al_mac;

	/* TP-Link TPDS @type:"MAC" requires 12-char uppercase hex WITHOUT colons/hyphens! */
	snprintf(mac_key, sizeof(mac_key), "%02X%02X%02X%02X%02X%02X",
		 m[0], m[1], m[2], m[3], m[4], m[5]);
	if (!do_set) {
		snprintf(json, sizeof(json),
			 "{\"method\":\"add\",\"mapd\":{\"table\":\"topology_db\","
			 "\"name\":\"%s\",\"para\":{\"mac\":\"%s\",\"name\":\"ZWRT\",\"model\":\"ZWRT\"}}}",
			 mac_key, mac_key);
		tp_send_passthrough_ds(ctx, ifindex, dst_mac, "1", json);
	} else {
		snprintf(json, sizeof(json),
			 "{\"method\":\"set\",\"mapd\":{\"%s\":{\"mac\":\"%s\",\"name\":\"ZWRT\",\"model\":\"ZWRT\"}}}",
			 mac_key, mac_key);
		tp_send_passthrough_ds(ctx, ifindex, dst_mac, "2", json);
	}
}

static bool tp_discovery_paused(const struct i1905_ctx *ctx, int64_t now_mono)
{
	for (unsigned int i = 0; i < I1905_MAX_PEERS; i++) {
		const struct i1905_peer *p = &ctx->peers[i];
		if (!p->used || !p->is_tplink_ez || (now_mono - p->last_seen_mono) > 45)
			continue;
		if (p->tp_ageout_until_mono > now_mono)
			return true;
		if ((p->tp_pw_ready || p->wsc_last_stage >= WSC_MSG_M8) &&
		    !p->tp_topo_synced && (now_mono - p->last_seen_mono) <= 12)
			return true;
	}
	return false;
}

static bool tp_ageout_active(const struct i1905_ctx *ctx, int64_t now_mono)
{
	for (unsigned int i = 0; i < I1905_MAX_PEERS; i++) {
		const struct i1905_peer *p = &ctx->peers[i];
		if (p->used && p->is_tplink_ez && p->tp_ageout_until_mono > now_mono)
			return true;
	}
	return false;
}

/* Broadcast encrypted TP-Link sub=0x4C (bh_info_inform, 102B) advertising CAP wired uplink */
static void tp_send_bh_info_inform(struct i1905_ctx *ctx, int ifindex)
{
	uint8_t bh[102], mid_buf[9], inner[256];
	size_t ioff = 0;

	memset(bh, 0, sizeof(bh));
	bh[0] = 0x03U; /* bh_info version 3 */
	bh[3] = 0x00U; /* distance2cap = 0 (CAP) */
	bh[4] = 0x01U; /* is_controller = 1 */
	bh[6] = 0x00U; /* linkmap = 0 */
	memcpy(bh + 7U, ctx->al_mac, 6U);
	bh[13] = 0xE8U; /* LE16 rate2cap = 1000 Mbps */
	bh[14] = 0x03U;
	memcpy(bh + 15U, ctx->al_mac, 6U); /* cap_al_mac */
	bh[21] = 0x03U; /* wan_status = 3 (WAN online + Internet reachable; Pass-1 priority) */
	bh[22] = 0x00U;
	build_tplink_ctrl_mesh_id(ctx, mid_buf);
	memcpy(bh + 23U, mid_buf + 1U, 8U); /* 8B network_id */

	/* Populate confirmed downstream peer AL MACs (bh[53]=count, bh[54..]=6B*N, max 8) */
	uint8_t nsta = 0;
	for (unsigned int i = 0; i < I1905_MAX_PEERS && nsta < 8U; i++) {
		if (!ctx->peers[i].used || !ctx->peers[i].is_tplink_ez ||
		    !ctx->peers[i].tp_uplink_confirmed)
			continue;
		memcpy(bh + 54U + (size_t)nsta * 6U, ctx->peers[i].al_mac, 6U);
		nsta++;
	}
	bh[53] = nsta;

	if (tlv_put_tplink_sub(inner, sizeof(inner), &ioff, 0x4CU, bh, sizeof(bh)) &&
	    tlv_put_tplink_common_tail(ctx, inner, sizeof(inner), &ioff))
		(void)tp_send_encrypted_cmdu(ctx, ifindex, I1905_MCAST_MAC,
					     CMDU_VENDOR_SPECIFIC, alloc_mid(ctx),
					     true, 0x4CU, inner, ioff);
}

static void tp_send_cap_discovery(struct i1905_ctx *ctx, int ifindex)
{
	uint8_t tp_dtlvs[256], mid_buf[9];
	uint8_t sup_svc[2] = { 0x01U, 0x00U };
	uint8_t b_one = 0x01U;
	uint8_t ver6[3] = { 0x00, 0x00, 0x06 };
	uint8_t tp_prod_st[4] = { 0x00, 0x00, 0x00, 0x22 };
	size_t tpoff = 0;

	build_tplink_ctrl_mesh_id(ctx, mid_buf);
	if (tlv_put(tp_dtlvs, sizeof(tp_dtlvs), &tpoff, TLV_AL_MAC_ADDRESS, ctx->al_mac, 6) &&
	    tlv_put(tp_dtlvs, sizeof(tp_dtlvs), &tpoff, TLV_MAC_ADDRESS, ctx->al_mac, 6) &&
	    tlv_put_tplink_sub(tp_dtlvs, sizeof(tp_dtlvs), &tpoff, 0x92U, &b_one, 1U) &&
	    tlv_put_tplink_sub(tp_dtlvs, sizeof(tp_dtlvs), &tpoff, 0x01U, mid_buf, 9U) &&
	    tlv_put(tp_dtlvs, sizeof(tp_dtlvs), &tpoff, TLV_MAP_SUPPORTED_SERVICE, sup_svc, 2) &&
	    tlv_put_tplink_sub(tp_dtlvs, sizeof(tp_dtlvs), &tpoff, 0x02U, ver6, 3U) &&
	    tlv_put_tplink_sub(tp_dtlvs, sizeof(tp_dtlvs), &tpoff, 0xA8U, &b_one, 1U) &&
	    tlv_put_tplink_sub(tp_dtlvs, sizeof(tp_dtlvs), &tpoff, 0xA7U, tp_prod_st, 4U) &&
	    tlv_put_tplink_sub(tp_dtlvs, sizeof(tp_dtlvs), &tpoff, 0x68U, ctx->al_mac, 6U))
		(void)send_cmdu_tlvs(ctx, ifindex, I1905_MCAST_MAC,
				     CMDU_TOPOLOGY_DISCOVERY, alloc_mid(ctx),
				     false, tp_dtlvs, tpoff);
}

/* Decrypt incoming TP-Link AES-128-CCM CMDU (sub 0x59 + sub 0x58) */
static bool tp_try_decrypt_cmdu(const struct i1905_ctx *ctx,
				const uint8_t dst_mac[6], const uint8_t src_mac[6],
				const uint8_t *pkt, size_t pkt_len,
				uint8_t *plain_tlvs, size_t plain_cap,
				size_t *plain_len_out)
{
	if (!ctx->tp_keys_ready || pkt_len < 8U + 15U + 18U)
		return false;
	const uint8_t *t59 = pkt + 8U;
	if (t59[0] != TLV_VENDOR_SPECIFIC)
		return false;
	uint16_t l59 = rd_be16(t59 + 1U);
	if (l59 < 12U || 8U + 3U + l59 > pkt_len)
		return false;
	if (memcmp(t59 + 3U, TPLINK_1905_OUI, 3) != 0 || t59[6] != 0x59U)
		return false;
	uint16_t s59_len = rd_be16(t59 + 7U);
	if (s59_len < 6U || 6U + s59_len > l59)
		return false;
	const uint8_t *v59 = t59 + 9U;
	if (v59[0] != 0x01U)
		return false;

	uint16_t aad_len = rd_be16(v59 + 1U);
	if (aad_len < 22U || aad_len > 160U || (size_t)(aad_len - 14U) >= pkt_len)
		return false;
	const uint8_t *t58 = pkt + (aad_len - 14U);
	size_t rem = pkt_len - (size_t)(aad_len - 14U);
	if (rem < 18U || t58[0] != TLV_VENDOR_SPECIFIC)
		return false;
	uint16_t l58 = rd_be16(t58 + 1U);
	if (l58 < 6U + 9U + 16U || 3U + (size_t)l58 > rem)
		return false;
	if (memcmp(t58 + 3U, TPLINK_1905_OUI, 3) != 0 || t58[6] != 0x58U)
		return false;
	uint16_t s58_len = rd_be16(t58 + 7U);
	if (s58_len < 9U + 16U || 6U + s58_len > l58)
		return false;

	uint8_t aad[160];
	memcpy(aad, dst_mac, 6);
	memcpy(aad + 6U, src_mac, 6);
	aad[12] = 0x89U;
	aad[13] = 0x3AU;
	memcpy(aad + 14U, pkt, (size_t)(aad_len - 14U));
	aad[14] = 0x00U;
	aad[15] = 0x00U;

	const uint8_t *pn = t58 + 9U;
	const uint8_t *ct = t58 + 18U;
	size_t ct_len = (size_t)(s58_len - 9U);
	size_t pt_len = 0;

	int rc = zm_aes128_ccm_decrypt(ctx->tp_ucast_key, pn, 8U, aad, aad_len,
				       ct, ct_len, 16U,
				       plain_tlvs, plain_cap, &pt_len);
	if (rc != 0)
		rc = zm_aes128_ccm_decrypt(ctx->tp_mcast_key, pn, 8U, aad, aad_len,
					   ct, ct_len, 16U,
					   plain_tlvs, plain_cap, &pt_len);
	if (rc != 0)
		return false;

	/* Trim at End-of-Message TLV so caller gets valid_tlvs_len */
	size_t vlen = 0;
	while (vlen + 3U <= pt_len) {
		uint8_t t = plain_tlvs[vlen];
		uint16_t l = rd_be16(plain_tlvs + vlen + 1U);
		if (t == TLV_END_OF_MESSAGE && l == 0U)
			break;
		if (vlen + 3U + l > pt_len)
			break;
		vlen += 3U + l;
	}
	*plain_len_out = vlen;
	return true;
}

static void extract_json_str_val(const char *jstr, const char *key_quoted,
				 char *out, size_t out_cap)
{
	const char *p;
	size_t o = 0;

	if (!jstr || !key_quoted || !out || out_cap == 0U)
		return;
	p = strstr(jstr, key_quoted);
	if (!p)
		return;
	p += strlen(key_quoted);
	while (*p == ' ' || *p == '\t' || *p == ':')
		p++;
	if (*p != '"')
		return;
	p++;
	while (*p != '\0' && *p != '"' && o + 1U < out_cap) {
		if (*p == '\\' && p[1] != '\0')
			p++;
		out[o++] = *p++;
	}
	if (o > 0U)
		out[o] = '\0';
}

static uint16_t opclass_to_bw_mhz(uint8_t opcls)
{
	switch (opcls) {
	case 129U: case 134U:
		return 160U;
	case 128U: case 130U: case 133U:
		return 80U;
	case 83U: case 84U: case 116U: case 117U: case 119U:
	case 120U: case 122U: case 123U: case 126U: case 127U: case 132U:
		return 40U;
	default:
		return 20U;
	}
}

static int score_ie_chain_start(const uint8_t *buf, size_t len, size_t start)
{
	if (start + 2U > len)
		return -1;
	int score = 0, cnt = 0;
	bool saw_ssid = false, saw_rates = false, saw_cap = false;
	size_t i = start;

	while (i + 2U <= len) {
		uint8_t eid = buf[i];
		uint8_t elen = buf[i + 1U];
		if (i + 2U + elen > len) {
			/* Allow a single truncated trailing IE (e.g. TP-Link 155B TLV 0x91 cap) */
			if (cnt >= 3 && (eid == 255U || eid == 221U || eid == 191U || eid == 45U))
				score += 2;
			else
				score -= 6;
			break;
		}
		cnt++;
		if (eid == 0U && elen <= 32U) { saw_ssid = true; score += 4; }
		else if (eid == 1U && elen >= 1U && elen <= 16U) { saw_rates = true; score += 4; }
		else if (eid == 48U && elen >= 18U) { score += 3; }
		else if (eid == 45U && elen == 26U) { saw_cap = true; score += 5; }
		else if (eid == 191U && elen == 12U) { saw_cap = true; score += 5; }
		else if (eid == 255U && elen >= 2U) { saw_cap = true; score += 5; }
		i += 2U + elen;
	}
	if (i == len && cnt >= 2)
		score += 4;
	if (!saw_ssid && !saw_rates && !saw_cap)
		return -1;
	return score;
}

static void parse_client_cap_ies(const uint8_t *buf, size_t len,
				 uint8_t *gen_out, uint8_t *kv_out)
{
	static const size_t cands[] = { 4U, 10U, 0U };
	size_t start = 0;
	int best_score = -1;
	uint8_t gen = 0, kv = 0;

	/*
	 * WFA Multi-AP §17.2.19 TLV 0x91 (after stripping the leading 1B Result Code)
	 * carries the (Re)Association Request frame body: 4B AssocReq fixed header,
	 * 10B ReAssocReq fixed header, or 0B when stripped. Apple STAs prepend a
	 * Vendor IE (0xDD) before SSID (0x00), so score the entire IE chain instead
	 * of assuming SSID is first.
	 */
	for (size_t ci = 0; ci < sizeof(cands) / sizeof(cands[0]); ci++) {
		int sc = score_ie_chain_start(buf, len, cands[ci]);
		if (sc > best_score) {
			best_score = sc;
			start = cands[ci];
		}
	}
	if (best_score < 0)
		start = (len > 4U) ? 4U : 0U;

	for (size_t i = start; i + 2U <= len; ) {
		uint8_t eid = buf[i];
		uint8_t elen = buf[i + 1U];
		if (i + 2U + elen > len) {
			/* Recover truncated trailing Extension IE (255 + ext_id) before stopping */
			if (eid == 255U && i + 3U <= len) {
				uint8_t ext_id = buf[i + 2U];
				if (ext_id == 35U && gen < 6U)
					gen = 6U;
				else if ((ext_id == 108U || ext_id == 107U) && gen < 7U)
					gen = 7U;
			}
			break;
		}
		const uint8_t *ev = buf + i + 2U;
		if (eid == 45U && elen >= 26U && gen < 4U) {
			gen = 4U; /* HT -> Wi-Fi 4 */
		} else if (eid == 191U && elen >= 12U && gen < 5U) {
			gen = 5U; /* VHT -> Wi-Fi 5 */
		} else if (eid == 255U && elen >= 2U) {
			if (ev[0] == 35U && gen < 6U)
				gen = 6U; /* HE -> Wi-Fi 6 */
			else if ((ev[0] == 108U || ev[0] == 107U) && gen < 7U)
				gen = 7U; /* EHT / Multi-Link -> Wi-Fi 7 */
		} else if (eid == 70U && elen >= 1U && ev[0] != 0U) {
			kv |= 0x01U; /* 802.11k RM Enabled */
		} else if (eid == 127U && elen >= 3U && (ev[2] & 0x08U) != 0U) {
			kv |= 0x02U; /* 802.11v BSS Transition */
		}
		i += 2U + elen;
	}
	*gen_out = gen;
	*kv_out = kv;
}

static void send_client_cap_query(struct i1905_ctx *ctx,
				  const struct i1905_peer *peer,
				  const uint8_t bssid[6],
				  const uint8_t sta_mac[6])
{
	uint8_t tlvs[128], cinfo[12];
	size_t off = 0;

	if (!ctx || !peer || !bssid || !sta_mac || is_zero_mac(bssid) || is_zero_mac(sta_mac))
		return;
	memcpy(cinfo, bssid, 6U);
	memcpy(cinfo + 6U, sta_mac, 6U);
	if (!tlv_put(tlvs, sizeof(tlvs), &off, TLV_MAP_CLIENT_INFO, cinfo, 12U))
		return;
	(void)send_cmdu_peer_auto(ctx, peer,
				  peer->rx_ifindex > 0 ? peer->rx_ifindex : ctx->default_ifindex,
				  peer->src_mac, CMDU_CLIENT_CAP_QUERY, alloc_mid(ctx),
				  tlvs, sizeof(tlvs), off);
}

/* Handle TP-Link 00:0A:EB vendor sub-CMDUs (0x53/0x55 pairwise + 0x60/0x62 LAN uplink) */
static void tp_handle_vendor_sub(struct i1905_ctx *ctx, struct i1905_peer *peer,
				 int rx_ifindex, const char *rx_ifname,
				 const uint8_t src_mac[6], uint16_t mid,
				 uint8_t sub, const uint8_t *sv, uint16_t sl,
				 int64_t now_mono)
{
	if (!ctx->is_controller || !ctx->enabled)
		return;
	if (!peer)
		peer = find_or_alloc_peer(ctx, src_mac, src_mac, rx_ifindex, rx_ifname, now_mono);
	if (!peer)
		return;
	if (!peer->is_zwrt) {
		peer->is_tplink_ez = true;
		peer->is_zte_oem = false;
		if (peer->vendor[0] == '\0' || strcmp(peer->vendor, "Generic-1905") == 0)
			snprintf(peer->vendor, sizeof(peer->vendor), "TP-Link");
	}

	if (sub == 0x53U) {
		/* Pairwise Message 1 (RE -> CAP): sub-TLV 0x01 ver=1, 0x02 ANonce(32B) */
		uint8_t ver = 0;
		const uint8_t *anonce = NULL;
		size_t p = 0;
		while (p + 3U <= sl) {
			uint8_t st = sv[p];
			uint16_t stl = rd_be16(sv + p + 1U);
			if (st == 0U && stl == 0U)
				break;
			if (p + 3U + stl > sl)
				break;
			if (st == 0x01U && stl == 1U)
				ver = sv[p + 3U];
			else if (st == 0x02U && stl == 32U)
				anonce = sv + p + 3U;
			p += 3U + stl;
		}
		if (ver != 0x01U || !anonce)
			return;

		bool anonce_changed = (memcmp(peer->tp_anonce, anonce, 32U) != 0);
		bool prev_ready = peer->tp_pw_ready;
		bool retry_after_54 = (!prev_ready && peer->tp_54_sent_mono > 0 &&
				       (now_mono - peer->tp_54_sent_mono) <= 30);
		memcpy(peer->tp_anonce, anonce, 32U);
		if (anonce_changed) {
			/* If RE retried 0x53 before encrypted topo sync succeeded, jump PN ahead of higher stored_pn */
			if (prev_ready && !peer->tp_topo_synced && peer->tp_pw_ok_mono > 0 &&
			    (now_mono - peer->tp_pw_ok_mono) <= 10 && ctx->tp_keys_ready) {
				if (ctx->tp_ucast_pn < (1ULL << 60))
					ctx->tp_ucast_pn += (1ULL << 42);
				if (ctx->tp_mcast_pn < (1ULL << 60))
					ctx->tp_mcast_pn += (1ULL << 42);
			}
			/* DEF-05 / PH-03: RE rebooted or restarted dms; reset pairwise, frags & topo sync state */
			peer->tp_pw_ready = false;
			peer->tp_topo_synced = false;
			peer->tp_uplink_confirmed = false;
			peer->tp_just_synced_new = false;
			peer->tp_ageout_done = false;
			peer->tp_ageout_until_mono = 0;
			peer->tp_poll_step = 0;
			if (retry_after_54) {
				/* Previous 0x54 MIC failed on RE even with fresh ANonce: advance candidate seed */
				peer->tp_pmk_locked = false;
				peer->tp_pmk_idx++;
			} else if (!peer->tp_pmk_locked) {
				peer->tp_pmk_idx = 0;
			}
			if (peer->tp_wlan_sync_mono <= 0 || (now_mono - peer->tp_wlan_sync_mono) >= 60) {
				peer->tp_wlan_sync_tries = 0;
				peer->tp_wlan_sync_mono = 0;
			}
			for (unsigned int fi = 0; fi < 8U; fi++) {
				if (ctx->frags[fi].used && memcmp(ctx->frags[fi].src_mac, src_mac, 6U) == 0)
					ctx->frags[fi].used = false;
			}
		} else if (!prev_ready) {
			/* RE retried 0x53 with same ANonce: advance candidate token seed */
			peer->tp_pmk_locked = false;
			peer->tp_pmk_idx++;
		}
		uint8_t z32[32] = { 0 };
		if (anonce_changed || memcmp(peer->tp_snonce, z32, 32U) == 0) {
			if (zm_csprng(peer->tp_snonce, 32U) < 0)
				memset(peer->tp_snonce, 0x77U, 32U);
		}

		uint8_t tok[32], mid_buf[9];
		const char *seed_ssid = tp_pick_token_seed(ctx, peer->tp_pmk_idx);
		build_tplink_identity_token(ctx, seed_ssid, tok);
		if (!ctx->tp_pmk_valid || memcmp(ctx->tp_pmk_token, tok, 32U) != 0) {
			build_tplink_ctrl_mesh_id(ctx, mid_buf);
			zm_pbkdf2_hmac_sha1(tok, 32U, mid_buf + 1U, 8U, 4096U, ctx->tp_pmk, 32U);
			memcpy(ctx->tp_pmk_token, tok, 32U);
			ctx->tp_pmk_valid = true;
		}
		tp_derive_ptk(ctx->tp_pmk, peer->tp_anonce, peer->al_mac,
			      peer->tp_snonce, ctx->al_mac, peer->tp_ptk);
		zm_memzero_explicit(tok, sizeof(tok));

		/* Build Pairwise Message 2 (sub=0x54): 0x01 ver=1 | 0x04 SNonce | 0x05 MIC(16B) | 00 00 00 */
		uint8_t pay[96], mic[20], rtlv[192];
		size_t poff = 0, roff = 0;
		uint8_t b_ver = 0x01U;
		if (!tp_sub_tlv_put(pay, sizeof(pay), &poff, 0x01U, &b_ver, 1U) ||
		    !tp_sub_tlv_put(pay, sizeof(pay), &poff, 0x04U, peer->tp_snonce, 32U))
			return;
		zm_hmac_sha1(peer->tp_ptk, 16U, pay, poff, mic);
		if (!tp_sub_tlv_put(pay, sizeof(pay), &poff, 0x05U, mic, 16U) ||
		    poff + 3U > sizeof(pay))
			return;
		pay[poff++] = 0x00U; pay[poff++] = 0x00U; pay[poff++] = 0x00U;

		if (tlv_put_tplink_sub(rtlv, sizeof(rtlv), &roff, 0x54U, pay, (uint16_t)poff) &&
		    tlv_put_tplink_common_tail(ctx, rtlv, sizeof(rtlv), &roff)) {
			char d54[64];
			(void)send_cmdu_tlvs(ctx, rx_ifindex, src_mac,
					     CMDU_VENDOR_SPECIFIC, alloc_mid(ctx),
					     false, rtlv, roff);
			peer->tp_54_sent_mono = now_mono;
			snprintf(d54, sizeof(d54), "Sent TP-Link pairwise M2 (0x54) cand=%u",
				 (unsigned int)peer->tp_pmk_idx);
			emit_diag_event(ctx, now_mono, src_mac, rx_ifname, "tp_pw_54_tx", d54);
		}
	} else if (sub == 0x55U) {
		/* Pairwise Message 3 (RE -> CAP): verify sub-TLV 0x05 MIC, reply 0x56 with wrapped keys */
		const uint8_t *peer_mic = NULL;
		size_t mic_off = 0, p = 0;
		while (p + 3U <= sl) {
			uint8_t st = sv[p];
			uint16_t stl = rd_be16(sv + p + 1U);
			if (st == 0U && stl == 0U)
				break;
			if (p + 3U + stl > sl)
				break;
			if (st == 0x05U && stl == 16U) {
				peer_mic = sv + p + 3U;
				mic_off = p;
				break;
			}
			p += 3U + stl;
		}
		if (!peer_mic || mic_off == 0U)
			return;
		uint8_t exp_mic[20];
		zm_hmac_sha1(peer->tp_ptk, 16U, sv, mic_off, exp_mic);
		if (!zm_const_time_eq(exp_mic, peer_mic, 16U)) {
			peer->tp_pmk_locked = false;
			peer->tp_pmk_idx++;
			emit_diag_event(ctx, now_mono, src_mac, rx_ifname,
					"tp_pw_55_mic_fail", "TP-Link pairwise M3 (0x55) MIC mismatch; advancing token candidate");
			return;
		}
		peer->tp_pmk_locked = true;
		peer->tp_54_sent_mono = 0;
		{
			const char *won_seed = tp_pick_token_seed(ctx, peer->tp_pmk_idx);
			if (ctx->ev_cb && won_seed && won_seed[0] != '\0' &&
			    strcmp(won_seed, ctx->tp_token_ssid) != 0) {
				char es[96], ej[144];
				json_escape_copy(es, sizeof(es), won_seed);
				snprintf(ej, sizeof(ej), "{\"token_ssid\":\"%s\"}", es);
				ctx->ev_cb(ctx->cb_priv, "tp_token_resolved", peer->al_mac, rx_ifname, ej);
			}
		}

		tp_ensure_keys(ctx);
		uint8_t wrap_uc[48], wrap_mc[48], pn_pair[16];
		if (!tp_aes_wrap_key16(peer->tp_ptk, ctx->tp_ucast_key, wrap_uc) ||
		    !tp_aes_wrap_key16(peer->tp_ptk, ctx->tp_mcast_key, wrap_mc))
			return;
		tp_wr_le64(pn_pair, ctx->tp_ucast_pn);
		tp_wr_le64(pn_pair + 8U, ctx->tp_mcast_pn);

		/* Build Pairwise Message 4 (sub=0x56): 0x01 | 0x06 cap_mac | 0x07 ucast | 0x08 mcast | 0x0B pns | 0x05 MIC | 00 00 00 */
		uint8_t pay[208], mic[20], rtlv[300];
		size_t poff = 0, roff = 0;
		uint8_t b_ver = 0x01U;
		if (!tp_sub_tlv_put(pay, sizeof(pay), &poff, 0x01U, &b_ver, 1U) ||
		    !tp_sub_tlv_put(pay, sizeof(pay), &poff, 0x06U, ctx->al_mac, 6U) ||
		    !tp_sub_tlv_put(pay, sizeof(pay), &poff, 0x07U, wrap_uc, 48U) ||
		    !tp_sub_tlv_put(pay, sizeof(pay), &poff, 0x08U, wrap_mc, 48U) ||
		    !tp_sub_tlv_put(pay, sizeof(pay), &poff, 0x0BU, pn_pair, 16U))
			return;
		zm_hmac_sha1(peer->tp_ptk, 16U, pay, poff, mic);
		if (!tp_sub_tlv_put(pay, sizeof(pay), &poff, 0x05U, mic, 16U) ||
		    poff + 3U > sizeof(pay))
			return;
		pay[poff++] = 0x00U; pay[poff++] = 0x00U; pay[poff++] = 0x00U;

		if (tlv_put_tplink_sub(rtlv, sizeof(rtlv), &roff, 0x56U, pay, (uint16_t)poff) &&
		    tlv_put_tplink_common_tail(ctx, rtlv, sizeof(rtlv), &roff)) {
			(void)send_cmdu_tlvs(ctx, rx_ifindex, src_mac,
					     CMDU_VENDOR_SPECIFIC, alloc_mid(ctx),
					     false, rtlv, roff);
			peer->tp_pw_ready = true;
			peer->tp_pw_ok_mono = now_mono;
			peer->tp_last_bh_inform_mono = now_mono;
			emit_diag_event(ctx, now_mono, src_mac, rx_ifname,
					"tp_pw_56_tx", "Completed TP-Link pairwise M4 (0x56), sending bh_info (0x4C)");
			tp_send_bh_info_inform(ctx, rx_ifindex);
		}
	} else if (sub == 0x57U) {
		/* Pairwise M5 complete ACK from RE: sync CAP MAC to RE /mapd/topology_db FIRST (before 0x0000!) */
		peer->tp_pw_ready = true;
		peer->tp_pw_ok_mono = now_mono;
		peer->tp_last_bh_inform_mono = now_mono;
		if (!peer->is_enrolled)
			enroll_mac_runtime(ctx, peer, peer->al_mac, rx_ifname);
		tp_sync_cap_to_re_topo_db(ctx, rx_ifindex, src_mac, false);
	} else if (sub == 0x6AU) {
		/*
		 * Encrypted mesh_passthrough DS JSON response from RE (DEF-02, DEF-07):
		 * Walk all sub-TLVs without early break, ignore requests (dir == 0),
		 * trim at first NUL, and cache RFC 3629 UTF-8 sanitized JSON for pull.
		 */
		char rid[32] = "?";
		bool has_dir = false;
		uint8_t dir = 0x01U;
		const uint8_t *js_raw = NULL;
		size_t jlen = 0, p = 0;

		while (p + 3U <= (size_t)sl) {
			uint8_t st = sv[p];
			uint16_t stl = rd_be16(sv + p + 1U);
			if (st == 0x00U && stl == 0U)
				break;
			if (p + 3U + stl > (size_t)sl)
				break;
			if (st == 0x02U && stl > 0U) {
				size_t rl = stl < sizeof(rid) - 1U ? (size_t)stl : sizeof(rid) - 1U;
				memcpy(rid, sv + p + 3U, rl);
				rid[rl] = '\0';
				char *nul = memchr(rid, '\0', rl);
				(void)nul;
			} else if (st == 0x03U && stl == 1U) {
				has_dir = true;
				dir = sv[p + 3U];
			} else if (st == 0x04U && stl > 0U) {
				js_raw = sv + p + 3U;
				jlen = (size_t)stl;
				const uint8_t *zn = memchr(js_raw, 0, jlen);
				if (zn)
					jlen = (size_t)(zn - js_raw);
			}
			p += 3U + stl;
		}
		if ((has_dir && dir == 0U) || !js_raw || jlen == 0U)
			return;

		const char *js = (const char *)js_raw;
		char dbuf[144];
		int hdr_n = snprintf(dbuf, sizeof(dbuf), "id=%s ", rid);
		size_t off = (hdr_n > 0 && (size_t)hdr_n < sizeof(dbuf) - 1U) ? (size_t)hdr_n : 0U;
		size_t cl = jlen < (sizeof(dbuf) - 1U - off) ? jlen : (sizeof(dbuf) - 1U - off);
		memcpy(dbuf + off, js, cl);
		dbuf[off + cl] = '\0';
		for (size_t i = off; i < off + cl; i++) {
			if (dbuf[i] == '"' || dbuf[i] == '\\' || (unsigned char)dbuf[i] < 0x20U ||
			    (unsigned char)dbuf[i] >= 0x7FU)
				dbuf[i] = ' ';
		}
		emit_diag_event(ctx, now_mono, src_mac, rx_ifname, "tp_6a_resp", dbuf);

		if (strcmp(rid, "1") == 0) {
			if (memmem(js, jlen, "-40203", 6)) {
				tp_sync_cap_to_re_topo_db(ctx, rx_ifindex, src_mac, true);
			} else if (memmem(js, jlen, "\"error_code\":0", 14)) {
				peer->tp_topo_synced = true;
				peer->tp_just_synced_new = true;
				peer->tp_topo_sync_mono = now_mono;
				tp_send_cap_discovery(ctx, rx_ifindex);
				tp_send_bh_info_inform(ctx, rx_ifindex);
			}
		} else if (strcmp(rid, "2") == 0) {
			peer->tp_topo_synced = true;
			peer->tp_topo_sync_mono = now_mono;
			tp_send_cap_discovery(ctx, rx_ifindex);
			tp_send_bh_info_inform(ctx, rx_ifindex);
		} else if (strcmp(rid, "dev_info") == 0) {
			(void)store_sanitized_json_utf8(js_raw, jlen, peer->tp_dev_json, sizeof(peer->tp_dev_json));
			extract_json_str_val(peer->tp_dev_json, "\"modelName\"", peer->model, sizeof(peer->model));
			extract_json_str_val(peer->tp_dev_json, "\"device_model\"", peer->model, sizeof(peer->model));
			extract_json_str_val(peer->tp_dev_json, "\"model_name\"", peer->model, sizeof(peer->model));
			extract_json_str_val(peer->tp_dev_json, "\"softVer\"", peer->fw_ver, sizeof(peer->fw_ver));
			extract_json_str_val(peer->tp_dev_json, "\"sw_version\"", peer->fw_ver, sizeof(peer->fw_ver));
			extract_json_str_val(peer->tp_dev_json, "\"sw_ver\"", peer->fw_ver, sizeof(peer->fw_ver));
			extract_json_str_val(peer->tp_dev_json, "\"hardVer\"", peer->hw_ver, sizeof(peer->hw_ver));
			extract_json_str_val(peer->tp_dev_json, "\"hw_version\"", peer->hw_ver, sizeof(peer->hw_ver));
			extract_json_str_val(peer->tp_dev_json, "\"hw_ver\"", peer->hw_ver, sizeof(peer->hw_ver));
		} else if (strcmp(rid, "led_get") == 0) {
			(void)store_sanitized_json_utf8(js_raw, jlen, peer->tp_led_json, sizeof(peer->tp_led_json));
			uint8_t lcaps = 0U;
			if (strstr(peer->tp_led_json, "\"mesh_led_enable\"") != NULL)
				lcaps |= 0x01U;
			if (strstr(peer->tp_led_json, "\"sys_led_enable\"") != NULL)
				lcaps |= 0x02U;
			if (lcaps != 0U)
				peer->tp_led_caps = lcaps;
			if (strstr(peer->tp_led_json, "\"sys_led_enable\":\"off\"") != NULL ||
			    strstr(peer->tp_led_json, "\"mesh_led_enable\":0") != NULL ||
			    strstr(peer->tp_led_json, "\"mesh_led_enable\":\"0\"") != NULL)
				peer->light_state = 0;
			else if (strstr(peer->tp_led_json, "\"sys_led_enable\":\"on\"") != NULL ||
				 strstr(peer->tp_led_json, "\"mesh_led_enable\":1") != NULL ||
				 strstr(peer->tp_led_json, "\"mesh_led_enable\":\"1\"") != NULL)
				peer->light_state = 1;
		} else if (strcmp(rid, "led_on") == 0 || strcmp(rid, "led_off") == 0) {
			bool want_on = (strcmp(rid, "led_on") == 0);
			if (!memmem(js, jlen, "\"error_code\":0", 14)) {
				char fb_json[128];
				peer->tp_led_caps = 1U;
				snprintf(fb_json, sizeof(fb_json),
					 "{\"method\":\"set\",\"led\":{\"config\":{\"mesh_led_enable\":%d}}}",
					 want_on ? 1 : 0);
				tp_send_passthrough_ds(ctx, rx_ifindex, src_mac,
						       want_on ? "led_on_1" : "led_off_1", fb_json);
			} else {
				peer->light_state = want_on ? 1 : 0;
				peer->tp_led_json[0] = '\0';
			}
		} else if (strcmp(rid, "led_on_1") == 0 || strcmp(rid, "led_off_1") == 0) {
			if (memmem(js, jlen, "\"error_code\":0", 14)) {
				peer->light_state = (strcmp(rid, "led_on_1") == 0) ? 1 : 0;
				peer->tp_led_json[0] = '\0';
			}
		} else if (strcmp(rid, "port_get") == 0) {
			(void)store_sanitized_json_utf8(js_raw, jlen, peer->tp_port_json, sizeof(peer->tp_port_json));
		} else if (strcmp(rid, "wlan_get") == 0 || strcmp(rid, "wlan_get_2") == 0) {
			if (strcmp(rid, "wlan_get") == 0 &&
			    !memmem(js, jlen, "wlan_host_2g", 12) &&
			    !memmem(js, jlen, "\"error_code\":0", 14)) {
				peer->tp_wlan_no_bs = true;
				tp_send_wlan_get(ctx, rx_ifindex, peer);
			} else {
				(void)store_sanitized_json_utf8(js_raw, jlen, peer->tp_wlan_json, sizeof(peer->tp_wlan_json));
				if (ctx->enabled && ctx->is_controller && ctx->bss_count > 0U &&
				    peer->tp_pw_ready && peer->tp_topo_synced &&
				    peer->tp_ageout_until_mono <= now_mono &&
				    peer->tp_wlan_sync_tries < 2U &&
				    (now_mono - peer->tp_wlan_sync_mono) >= 15) {
					bool bs_ok = false;
					if (tp_wlan_drift_detected(ctx, peer, &bs_ok)) {
						bool want_bs = false;
						tp_select_host_bss(ctx, NULL, NULL, &want_bs);
						bool bands_only = (!want_bs && bs_ok);
						peer->tp_wlan_sync_tries++;
						peer->tp_wlan_sync_mono = now_mono;
						(void)tp_send_wireless_config_peer(ctx, peer, false, bands_only);
						emit_diag_event(ctx, now_mono, src_mac, rx_ifname,
								"tp_wlan_resync",
								bands_only ? "TP-Link band SSID drift; pushing 2G+5G" :
									     "TP-Link wireless drift; pushing wlan_bs+2G+5G");
					} else {
						peer->tp_wlan_sync_tries = 0;
					}
				}
			}
		} else if (strcmp(rid, "wlan_set") == 0 || strcmp(rid, "wlan_set_2") == 0 ||
			   strcmp(rid, "wlan_set_c") == 0) {
			if (memmem(js, jlen, "\"error_code\":0", 14)) {
				peer->tp_wlan_json[0] = '\0';
				emit_diag_event(ctx, now_mono, src_mac, rx_ifname,
						"tp_wlan_set_ok", "TP-Link wireless config updated via TPDS 0x6A");
				tp_send_wlan_get(ctx, rx_ifindex, peer);
			} else if (strcmp(rid, "wlan_set") == 0) {
				emit_diag_event(ctx, now_mono, src_mac, rx_ifname,
						"tp_wlan_set_fb", "TP-Link wlan_set rejected; retrying WPA/WPA2 compat");
				(void)tp_send_wireless_config_peer(ctx, peer, true, false);
			} else {
				emit_diag_event(ctx, now_mono, src_mac, rx_ifname,
						"tp_wlan_set_err", "TP-Link wireless config set rejected");
			}
		} else if (strncmp(rid, "pwr_", 4) == 0 && strlen(rid) == 8 &&
			   (rid[4] == '2' || rid[4] == '5') && rid[5] == 'g' && rid[6] == '_' &&
			   rid[7] >= '0' && rid[7] <= '2') {
			const char *bname = (rid[4] == '2') ? "wlan_host_2g" : "wlan_host_5g";
			if (memmem(js, jlen, "\"error_code\":0", 14)) {
				tp_send_wlan_get(ctx, rx_ifindex, peer);
			} else {
				const char *lv_str = (rid[7] == '0') ? "high" :
						     ((rid[7] == '1') ? "middle" : "low");
				char fb_json[128];
				snprintf(fb_json, sizeof(fb_json),
					 "{\"method\":\"set\",\"wireless\":{\"%s\":{\"power\":\"%s\"}}}",
					 bname, lv_str);
				tp_send_passthrough_ds(ctx, rx_ifindex, src_mac, "pwr_s", fb_json);
			}
		} else if (strcmp(rid, "pwr_s") == 0) {
			if (memmem(js, jlen, "\"error_code\":0", 14)) {
				tp_send_wlan_get(ctx, rx_ifindex, peer);
			} else {
				emit_diag_event(ctx, now_mono, src_mac, rx_ifname,
						"tp_txpower_err", "TP-Link wireless power set rejected");
			}
		} else if (strcmp(rid, "rcfg_2g") == 0 || strcmp(rid, "rcfg_5g") == 0) {
			if (memmem(js, jlen, "\"error_code\":0", 14)) {
				emit_diag_event(ctx, now_mono, src_mac, rx_ifname,
						"tp_rcfg_ok", "TP-Link channel/bandwidth updated via TPDS 0x6A");
				tp_send_wlan_get(ctx, rx_ifindex, peer);
			} else {
				emit_diag_event(ctx, now_mono, src_mac, rx_ifname,
						"tp_rcfg_err", "TP-Link channel/bandwidth set rejected");
			}
		} else if (strcmp(rid, "sta_mapd") == 0 || strcmp(rid, "sta_mapd_2") == 0) {
			if (strcmp(rid, "sta_mapd") == 0 &&
			    !memmem(js, jlen, "wlan_sta_list_2g", 16) &&
			    !memmem(js, jlen, "\"error_code\":0", 14)) {
				/* PH-03c: RE mapd schema lacks wlan_sta_list_guest; downgrade to 2G+5G */
				peer->tp_sta_no_guest = true;
				tp_send_passthrough_ds(ctx, rx_ifindex, src_mac, "sta_mapd_2",
					"{\"method\":\"get\",\"mapd\":{\"name\":[\"wlan_sta_list_2g\",\"wlan_sta_list_5g\"]}}");
			} else {
				(void)store_sanitized_json_utf8(js_raw, jlen, peer->tp_sta_json, sizeof(peer->tp_sta_json));
			}
		} else if (strcmp(rid, "hosts_get") == 0) {
			(void)store_sanitized_json_utf8(js_raw, jlen, peer->tp_hosts_json, sizeof(peer->tp_hosts_json));
		} else if (strcmp(rid, "reboot") == 0) {
			if (!memmem(js, jlen, "\"error_code\":0", 14))
				tp_send_passthrough_ds(ctx, rx_ifindex, src_mac, "reboot_obj",
						       "{\"method\":\"do\",\"system\":{\"reboot\":{}}}");
		}
	} else if (sub == 0x60U) {
		/* Encrypted LAN Uplink Confirm (RE -> CAP): reply encrypted 0x61 echoing EXACT mid! */
		uint8_t inner[96];
		size_t ioff = 0;
		if (tlv_put_tplink_sub(inner, sizeof(inner), &ioff, 0x61U, ctx->al_mac, 6U) &&
		    tlv_put_tplink_common_tail(ctx, inner, sizeof(inner), &ioff)) {
			(void)tp_send_encrypted_cmdu(ctx, rx_ifindex, src_mac,
						     CMDU_VENDOR_SPECIFIC, mid,
						     false, 0x61U, inner, ioff);
			peer->tp_pw_ready = true;
			peer->tp_uplink_confirmed = true;
			emit_diag_event(ctx, now_mono, src_mac, rx_ifname,
					"tp_uplink_61_ack", "Sent encrypted TP-Link LAN uplink confirm ACK (0x61)");
			tp_send_bh_info_inform(ctx, rx_ifindex);
		}
	} else if (sub == 0x62U) {
		/* Encrypted LAN Uplink Cancel (RE -> CAP): reply encrypted 0x63 echoing EXACT mid */
		uint8_t inner[96];
		size_t ioff = 0;
		if (tlv_put_tplink_sub(inner, sizeof(inner), &ioff, 0x63U, NULL, 0U) &&
		    tlv_put_tplink_common_tail(ctx, inner, sizeof(inner), &ioff)) {
			(void)tp_send_encrypted_cmdu(ctx, rx_ifindex, src_mac,
						     CMDU_VENDOR_SPECIFIC, mid,
						     false, 0x63U, inner, ioff);
			peer->tp_uplink_confirmed = false;
		}
	}
}

static uint8_t rssi_dbm_to_rcpi(int8_t rssi)
{
	int v = (int)rssi;
	if (v < -110)
		return 0U;
	if (v >= 0)
		return 220U;
	return (uint8_t)((v + 110) * 2);
}

int i1905_send_topology_notification(struct i1905_ctx *ctx,
				     const uint8_t sta_mac[6],
				     const uint8_t bssid[6], bool joined)
{
	uint8_t tlvs[96], ev[13];
	size_t off = 0;

	if (!ctx || !ctx->enabled || ctx->proto_mode == PROTO_MODE_PASSIVE_ONLY)
		return -EINVAL;
	if (!tlv_put(tlvs, sizeof(tlvs), &off, TLV_AL_MAC_ADDRESS, ctx->al_mac, 6U))
		return -ENOSPC;
	if (sta_mac && bssid && !is_zero_mac(sta_mac) && !is_zero_mac(bssid)) {
		memcpy(ev, sta_mac, 6U);
		memcpy(ev + 6U, bssid, 6U);
		ev[12] = joined ? 0x80U : 0x00U;
		if (!tlv_put(tlvs, sizeof(tlvs), &off, TLV_MAP_CLIENT_ASSOC_EVENT, ev, sizeof(ev)))
			return -ENOSPC;
		ctx->assoc_evt_tx++;
	}
	return send_cmdu_tlvs(ctx, ctx->default_ifindex, I1905_MCAST_MAC,
			      CMDU_TOPOLOGY_NOTIFICATION, alloc_mid(ctx),
			      true, tlvs, off);
}

void i1905_sync_local_state(struct i1905_ctx *ctx,
			    const struct i1905_local_radio *radios, uint8_t n_radios,
			    const struct i1905_local_bss *bsss, uint8_t n_bsss,
			    const struct i1905_local_sta *stas, uint8_t n_stas,
			    int64_t now_mono)
{
	(void)now_mono;
	if (!ctx)
		return;
	if (n_radios > I1905_MAX_RADIOS)
		n_radios = I1905_MAX_RADIOS;
	if (n_bsss > I1905_MAX_PEER_BSSIDS)
		n_bsss = I1905_MAX_PEER_BSSIDS;
	if (n_stas > I1905_MAX_STAS_PER_PEER)
		n_stas = I1905_MAX_STAS_PER_PEER;

	if (ctx->local_stas_seeded && ctx->enabled &&
	    ctx->proto_mode != PROTO_MODE_PASSIVE_ONLY) {
		uint8_t emitted = 0U;
		for (uint8_t o = 0; o < ctx->local_sta_count && emitted < 8U; o++) {
			bool still_here = false;
			for (uint8_t n = 0; n < n_stas; n++) {
				if (memcmp(ctx->local_stas[o].mac, stas[n].mac, 6U) == 0 &&
				    memcmp(ctx->local_stas[o].bssid, stas[n].bssid, 6U) == 0) {
					still_here = true;
					break;
				}
			}
			if (!still_here) {
				(void)i1905_send_topology_notification(ctx,
					ctx->local_stas[o].mac, ctx->local_stas[o].bssid, false);
				emitted++;
			}
		}
		for (uint8_t n = 0; n < n_stas && emitted < 8U; n++) {
			bool was_here = false;
			for (uint8_t o = 0; o < ctx->local_sta_count; o++) {
				if (memcmp(ctx->local_stas[o].mac, stas[n].mac, 6U) == 0 &&
				    memcmp(ctx->local_stas[o].bssid, stas[n].bssid, 6U) == 0) {
					was_here = true;
					break;
				}
			}
			if (!was_here) {
				(void)i1905_send_topology_notification(ctx,
					stas[n].mac, stas[n].bssid, true);
				emitted++;
			}
		}
	}

	ctx->local_radio_count = n_radios;
	if (n_radios > 0U && radios)
		memcpy(ctx->local_radios, radios, (size_t)n_radios * sizeof(*radios));
	ctx->local_bss_count = n_bsss;
	if (n_bsss > 0U && bsss)
		memcpy(ctx->local_bsss, bsss, (size_t)n_bsss * sizeof(*bsss));
	ctx->local_sta_count = n_stas;
	if (n_stas > 0U && stas)
		memcpy(ctx->local_stas, stas, (size_t)n_stas * sizeof(*stas));
	ctx->local_stas_seeded = true;
}

int i1905_agent_send_oper_chan_report(struct i1905_ctx *ctx, int64_t now_mono)
{
	uint8_t tlvs[128];
	size_t off = 0;

	(void)now_mono;
	if (!ctx || !ctx->enabled || ctx->is_controller || is_zero_mac(ctx->ctrl_src_mac))
		return 0;

	uint8_t rcnt = ctx->local_radio_count;
	if (rcnt == 0U) {
		for (uint8_t r = 0; r < 2U; r++) {
			uint8_t rpt[10];
			memcpy(rpt, ctx->al_mac, 6U);
			rpt[5] = (uint8_t)(rpt[5] + r);
			rpt[6] = 1U;
			rpt[7] = (r == 0U) ? 81U : 115U;
			rpt[8] = (r == 0U) ? 6U : 36U;
			rpt[9] = 20U;
			if (!tlv_put(tlvs, sizeof(tlvs), &off, TLV_MAP_OPERATING_CHANNEL_RPT, rpt, 10U))
				return -ENOSPC;
		}
	} else {
		for (uint8_t r = 0; r < rcnt && r < I1905_MAX_RADIOS; r++) {
			const struct i1905_local_radio *lr = &ctx->local_radios[r];
			uint8_t rpt[10];
			memcpy(rpt, lr->ruid, 6U);
			rpt[6] = 1U;
			rpt[7] = lr->opclass ? lr->opclass :
				 ((lr->band == 2U) ? 131U : ((lr->band == 1U) ? 115U : 81U));
			rpt[8] = lr->channel ? lr->channel : ((lr->band == 0U) ? 6U : 36U);
			rpt[9] = lr->txpower ? lr->txpower : 20U;
			if (!tlv_put(tlvs, sizeof(tlvs), &off, TLV_MAP_OPERATING_CHANNEL_RPT, rpt, 10U))
				return -ENOSPC;
		}
	}
	if (off == 0U)
		return 0;

	const struct i1905_peer *cpeer = find_peer_by_src_or_al(ctx, ctx->ctrl_src_mac);
	int tx_if = (ctx->ctrl_ifindex > 0) ? ctx->ctrl_ifindex : ctx->default_ifindex;
	uint16_t mid = alloc_mid(ctx);
	int rc = send_cmdu_peer_auto(ctx, cpeer, tx_if, ctx->ctrl_src_mac,
				     CMDU_OPERATING_CHANNEL_REPORT, mid,
				     tlvs, sizeof(tlvs), off);
	if (rc == 0) {
		ctx->oper_chan_tx++;
		queue_reliable_cmdu(ctx, cpeer, tx_if, ctx->ctrl_src_mac,
				    CMDU_OPERATING_CHANNEL_REPORT, mid, tlvs, off);
	}
	return rc;
}

int i1905_agent_send_btm_report(struct i1905_ctx *ctx, const uint8_t bssid[6],
				const uint8_t sta_mac[6], uint8_t status_code,
				const uint8_t target_bssid[6], int64_t now_mono)
{
	uint8_t tlvs[96], body[19];
	size_t off = 0, blen = 13U;

	(void)now_mono;
	if (!ctx || !ctx->enabled || !bssid || !sta_mac || is_zero_mac(ctx->ctrl_src_mac))
		return -EINVAL;
	memcpy(body, bssid, 6U);
	memcpy(body + 6U, sta_mac, 6U);
	body[12] = status_code;
	if (target_bssid && !is_zero_mac(target_bssid)) {
		memcpy(body + 13U, target_bssid, 6U);
		blen = 19U;
	}
	if (!tlv_put(tlvs, sizeof(tlvs), &off, TLV_MAP_STEERING_BTM_REPORT, body, (uint16_t)blen))
		return -ENOSPC;

	const struct i1905_peer *cpeer = find_peer_by_src_or_al(ctx, ctx->ctrl_src_mac);
	int tx_if = (ctx->ctrl_ifindex > 0) ? ctx->ctrl_ifindex : ctx->default_ifindex;
	uint16_t mid = alloc_mid(ctx);
	int rc = send_cmdu_peer_auto(ctx, cpeer, tx_if, ctx->ctrl_src_mac,
				     CMDU_CLIENT_STEERING_BTM_REPORT, mid,
				     tlvs, sizeof(tlvs), off);
	if (rc == 0)
		queue_reliable_cmdu(ctx, cpeer, tx_if, ctx->ctrl_src_mac,
				    CMDU_CLIENT_STEERING_BTM_REPORT, mid, tlvs, off);
	return rc;
}

static int agent_send_ap_metrics_response(struct i1905_ctx *ctx,
					  const struct i1905_peer *peer,
					  int rx_ifindex,
					  const uint8_t dst_mac[6],
					  uint16_t rx_mid,
					  const uint8_t (*q_bssids)[6],
					  uint8_t n_q_bssids)
{
	uint8_t *rtlvs = ctx->tx_scratch;
	size_t cap = (peer && peer->is_tplink_ez) ? 1280U : (sizeof(ctx->tx_scratch) - 64U);
	size_t roff = 0;

	for (uint8_t b = 0; b < ctx->local_bss_count && b < I1905_MAX_PEER_BSSIDS; b++) {
		const struct i1905_local_bss *lb = &ctx->local_bsss[b];
		if (n_q_bssids > 0U) {
			bool match = false;
			for (uint8_t qi = 0; qi < n_q_bssids; qi++) {
				if (memcmp(lb->bssid, q_bssids[qi], 6U) == 0) {
					match = true;
					break;
				}
			}
			if (!match)
				continue;
		}
		uint16_t assoc_cnt = 0U;
		for (uint8_t s = 0; s < ctx->local_sta_count; s++) {
			if (memcmp(ctx->local_stas[s].bssid, lb->bssid, 6U) == 0)
				assoc_cnt++;
		}
		uint8_t apm[13];
		memcpy(apm, lb->bssid, 6U);
		apm[6] = (uint8_t)(((uint16_t)lb->chan_util_pct * 255U) / 100U);
		wr_be16(apm + 7U, assoc_cnt);
		apm[9] = 0x80U; /* Include ESP AC_BE */
		apm[10] = 0xF9U; apm[11] = 0xFFU; apm[12] = 0x40U;
		if (!tlv_put(rtlvs, cap, &roff, TLV_MAP_AP_METRICS, apm, sizeof(apm)))
			break;

		uint8_t extm[30];
		memset(extm, 0, sizeof(extm));
		memcpy(extm, lb->bssid, 6U);
		(void)tlv_put(rtlvs, cap, &roff, TLV_MAP_AP_EXT_METRICS, extm, sizeof(extm));

		for (uint8_t s = 0; s < ctx->local_sta_count; s++) {
			const struct i1905_local_sta *ls = &ctx->local_stas[s];
			if (memcmp(ls->bssid, lb->bssid, 6U) != 0)
				continue;
			if (ctx->agent_metric_sta_link) {
				uint8_t slm[26], eslm[29];
				uint32_t dl_kbps = (uint32_t)ls->tx_mbps * 1000U;
				uint32_t ul_kbps = (uint32_t)ls->rx_mbps * 1000U;
				memcpy(slm, ls->mac, 6U);
				slm[6] = 1U;
				memcpy(slm + 7U, lb->bssid, 6U);
				wr_be32(slm + 13U, 1000U);
				wr_be32(slm + 17U, dl_kbps);
				wr_be32(slm + 21U, ul_kbps);
				slm[25] = rssi_dbm_to_rcpi(ls->rssi);
				(void)tlv_put(rtlvs, cap, &roff, TLV_MAP_ASSOC_STA_LINK_METRICS,
					      slm, sizeof(slm));

				memset(eslm, 0, sizeof(eslm));
				memcpy(eslm, ls->mac, 6U);
				eslm[6] = 1U;
				memcpy(eslm + 7U, lb->bssid, 6U);
				wr_be32(eslm + 13U, dl_kbps);
				wr_be32(eslm + 17U, ul_kbps);
				(void)tlv_put(rtlvs, cap, &roff,
					      TLV_MAP_ASSOC_STA_EXT_LINK_METRICS,
					      eslm, sizeof(eslm));
			}
			if (ctx->agent_metric_sta_traffic) {
				uint8_t stf[34];
				memset(stf, 0, sizeof(stf));
				memcpy(stf, ls->mac, 6U);
				(void)tlv_put(rtlvs, cap, &roff, TLV_MAP_ASSOC_STA_TRAFFIC,
					      stf, sizeof(stf));
			}
		}
	}
	ctx->metrics_tx++;
	uint16_t mid = (rx_mid != 0U) ? rx_mid : alloc_mid(ctx);
	return send_cmdu_peer_auto(ctx, peer, rx_ifindex, dst_mac,
				   CMDU_AP_METRICS_RESPONSE, mid,
				   rtlvs, sizeof(ctx->tx_scratch), roff);
}

static void dispatch_complete_cmdu(struct i1905_ctx *ctx, int rx_ifindex,
				   const char *rx_ifname, bool is_wired_rx,
				   const uint8_t src_mac[6],
				   const uint8_t dst_mac[6],
				   uint16_t mtype, uint16_t mid,
				   const uint8_t *tlvs, size_t tlvs_len,
				   int64_t now_mono)
{
	uint8_t peer_al[6];
	bool has_al = false;
	bool is_direct_rx = ((dst_mac[0] & 0x01U) == 0U) ||
			    (mtype == CMDU_TOPOLOGY_DISCOVERY);
	size_t off = 0;

	memcpy(peer_al, src_mac, 6);

	/* First pass: extract AL MAC TLV (0x01) or Device Info TLV (0x03) + ZML2 */
	while (off + 3U <= tlvs_len) {
		uint8_t t = tlvs[off];
		uint16_t l = rd_be16(tlvs + off + 1U);
		if (t == TLV_END_OF_MESSAGE || off + 3U + l > tlvs_len)
			break;
		const uint8_t *v = tlvs + off + 3U;

		if (t == TLV_AL_MAC_ADDRESS && l == 6) {
			memcpy(peer_al, v, 6);
			has_al = true;
		} else if (t == TLV_DEVICE_INFORMATION && l >= 7) {
			memcpy(peer_al, v, 6);
			has_al = true;
		} else if (t == TLV_VENDOR_SPECIFIC && l >= 8 &&
			   memcmp(v, ZTE_1905_OUI, 3) == 0 &&
			   memcmp(v + 3, "ZML2", 4) == 0 &&
			   v[7] != ZML2_SUB_ONBOARD_PART) {
			handle_zml2_cmdu(ctx, rx_ifindex, rx_ifname, is_wired_rx,
					 src_mac, tlvs, tlvs_len, v, l, now_mono);
			return;
		}
		off += 3U + l;
	}

	if (memcmp(peer_al, ctx->al_mac, 6) == 0)
		return;

	struct i1905_peer *peer = NULL;
	if (has_al || mtype == CMDU_TOPOLOGY_RESPONSE ||
	    mtype == CMDU_AP_AUTOCONFIG_WSC ||
	    mtype == CMDU_AP_CAP_REPORT ||
	    mtype == CMDU_CHAN_PREF_REPORT ||
	    mtype == CMDU_OPERATING_CHANNEL_REPORT ||
	    mtype == CMDU_CLIENT_CAP_REPORT ||
	    mtype == CMDU_AP_METRICS_RESPONSE ||
	    mtype == CMDU_ASSOC_STA_LINK_METRICS_RSP ||
	    mtype == CMDU_LINK_METRIC_RESPONSE ||
	    mtype == CMDU_CLIENT_STEERING_BTM_REPORT ||
	    mtype == CMDU_BH_STA_CAP_REPORT) {
		if (!has_al) {
			peer = find_peer_by_src_or_al(ctx, src_mac);
			if (peer) {
				if (is_direct_rx || peer->last_direct_mono == 0 ||
				    (now_mono - peer->last_direct_mono) > 25) {
					peer->rx_ifindex = rx_ifindex;
					if (rx_ifname && rx_ifname[0])
						snprintf(peer->rx_ifname, sizeof(peer->rx_ifname), "%.*s",
							 (int)(sizeof(peer->rx_ifname) - 1U), rx_ifname);
				}
				peer->last_seen_mono = now_mono;
			}
		}
		if (!peer)
			peer = find_or_alloc_peer(ctx, peer_al, src_mac, rx_ifindex, rx_ifname, now_mono);
	} else {
		peer = find_peer_by_src_or_al(ctx, src_mac);
	}

	if (peer && is_direct_rx) {
		memcpy(peer->src_mac, src_mac, 6U);
		peer->rx_ifindex = rx_ifindex;
		if (rx_ifname && rx_ifname[0])
			snprintf(peer->rx_ifname, sizeof(peer->rx_ifname), "%.*s",
				 (int)(sizeof(peer->rx_ifname) - 1U), rx_ifname);
		peer->last_direct_mono = now_mono;
		peer->last_seen_mono = now_mono;
	}

	/* Learn ZTE OEM / TP-Link vendor & WFA Multi-AP Profile (0xB3) on ANY CMDU */
	if (peer) {
		size_t p = 0;
		while (p + 3U <= tlvs_len) {
			uint8_t t = tlvs[p];
			uint16_t l = rd_be16(tlvs + p + 1U);
			if (t == TLV_END_OF_MESSAGE || p + 3U + l > tlvs_len)
				break;
			if (t == TLV_VENDOR_SPECIFIC && l >= 6U) {
				parse_zte_vendor_tlv(peer, tlvs + p + 3U, l);
				parse_tplink_vendor_tlv(peer, tlvs + p + 3U, l);
			} else if (t == TLV_MAP_PROFILE && l == 1U && tlvs[p + 3U] >= 1U) {
				peer->map_profile = tlvs[p + 3U];
			}
			p += 3U + l;
		}
	}

	if (!ctx->enabled && !ctx->is_unconfigured_agent)
		return;

	if (mtype == CMDU_TOPOLOGY_DISCOVERY && peer && ctx->enabled && ctx->is_controller) {
		if (peer->is_tplink_ez && peer->tp_ageout_until_mono > now_mono)
			return;
		if (peer->is_tplink_ez) {
			emit_diag_event(ctx, now_mono, src_mac, rx_ifname,
					"0x0000_rx", "Received TP-Link Topology Discovery (0x0000)");
			/* Reply immediately if peer requested discovery response (sub=0x00) */
			size_t dp = 0;
			while (dp + 3U <= tlvs_len) {
				uint8_t dt = tlvs[dp];
				uint16_t dl = rd_be16(tlvs + dp + 1U);
				if (dt == TLV_END_OF_MESSAGE || dp + 3U + dl > tlvs_len)
					break;
				if (dt == TLV_VENDOR_SPECIFIC && dl >= 6U &&
				    memcmp(tlvs + dp + 3U, TPLINK_1905_OUI, 3) == 0 &&
				    tlvs[dp + 6U] == 0x00U) {
					if (!tp_discovery_paused(ctx, now_mono))
						tp_send_cap_discovery(ctx, rx_ifindex);
					break;
				}
				dp += 3U + dl;
			}
		}
		if (peer->model[0] == '\0' || peer->ipv4[0] == '\0') {
			uint8_t qtlvs[320], htlvs[128];
			size_t qoff = 0;
			if (peer->is_tplink_ez) {
				uint8_t b_one = 0x01U;
				(void)tlv_put_tplink_sub(qtlvs, sizeof(qtlvs), &qoff, 0x92U, &b_one, 1U);
			} else {
				(void)tlv_put_map_profile_peer(ctx, peer, qtlvs, sizeof(qtlvs), &qoff);
				(void)tlv_put_zte_dev_iden_ext_peer(ctx, peer, qtlvs, sizeof(qtlvs), &qoff);
			}
			(void)send_cmdu_peer_auto(ctx, peer, rx_ifindex, peer->src_mac,
						  CMDU_TOPOLOGY_QUERY, alloc_mid(ctx),
						  qtlvs, sizeof(qtlvs), qoff);
			(void)send_cmdu_peer_auto(ctx, peer, rx_ifindex, peer->src_mac,
						  CMDU_HIGHER_LAYER_QUERY, alloc_mid(ctx),
						  htlvs, sizeof(htlvs), 0U);
		}
	} else if (mtype == CMDU_TOPOLOGY_NOTIFICATION && ctx->enabled && ctx->is_controller) {
		if (peer && peer->is_tplink_ez && peer->tp_ageout_until_mono > now_mono)
			return;
		/* Parse TLV 0x92 Client Association Event for instant roam convergence + 0x8009 query */
		if (peer) {
			size_t p = 0;
			while (p + 3U <= tlvs_len) {
				uint8_t t = tlvs[p];
				uint16_t l = rd_be16(tlvs + p + 1U);
				if (t == TLV_END_OF_MESSAGE || p + 3U + l > tlvs_len)
					break;
				const uint8_t *v = tlvs + p + 3U;
				if (t == TLV_MAP_CLIENT_ASSOC_EVENT && l >= 13U) {
					const uint8_t *sta_m = v;
					const uint8_t *bss_m = v + 6U;
					bool joined = (v[12] & 0x80U) != 0U;
					ctx->assoc_evt_rx++;
					if (joined) {
						/* Purge stale STA entry on previous APs for sub-second roam table convergence */
						for (unsigned int pi = 0; pi < I1905_MAX_PEERS; pi++) {
							struct i1905_peer *op = &ctx->peers[pi];
							if (!op->used || op == peer)
								continue;
							uint8_t w = 0U;
							for (uint8_t s = 0; s < op->sta_count; s++) {
								if (memcmp(op->sta_macs[s], sta_m, 6U) == 0)
									continue;
								if (w != s) {
									memcpy(op->sta_macs[w], op->sta_macs[s], 6U);
									memcpy(op->sta_bssid[w], op->sta_bssid[s], 6U);
									op->sta_band[w] = op->sta_band[s];
									op->sta_age_sec[w] = op->sta_age_sec[s];
									op->sta_wifi_gen[w] = op->sta_wifi_gen[s];
									op->sta_cap_retries[w] = op->sta_cap_retries[s];
									op->sta_11kv[w] = op->sta_11kv[s];
									op->sta_rssi[w] = op->sta_rssi[s];
									op->sta_rx_mbps[w] = op->sta_rx_mbps[s];
									op->sta_tx_mbps[w] = op->sta_tx_mbps[s];
								}
								w++;
							}
							op->sta_count = w;
						}
						bool found = false;
						for (uint8_t s = 0; s < peer->sta_count; s++) {
							if (memcmp(peer->sta_macs[s], sta_m, 6U) == 0) {
								memcpy(peer->sta_bssid[s], bss_m, 6U);
								peer->sta_band[s] = peer_resolve_bssid_band(peer, bss_m);
								peer->sta_age_sec[s] = 0U;
								found = true;
								break;
							}
						}
						if (!found && peer->sta_count < I1905_MAX_STAS_PER_PEER) {
							uint8_t idx = peer->sta_count++;
							memcpy(peer->sta_macs[idx], sta_m, 6U);
							memcpy(peer->sta_bssid[idx], bss_m, 6U);
							peer->sta_band[idx] = peer_resolve_bssid_band(peer, bss_m);
							peer->sta_age_sec[idx] = 0U;
							peer->sta_wifi_gen[idx] = 0U;
							peer->sta_cap_retries[idx] = 0U;
							peer->sta_11kv[idx] = 0U;
							peer->sta_rssi[idx] = 0;
							peer->sta_rx_mbps[idx] = 0U;
							peer->sta_tx_mbps[idx] = 0U;
						}
						send_client_cap_query(ctx, peer, bss_m, sta_m);
						if (ctx->ev_cb) {
							char sta_s[18], bss_s[18], jbuf[128];
							mac_to_colon(sta_m, sta_s);
							mac_to_colon(bss_m, bss_s);
							snprintf(jbuf, sizeof(jbuf),
								 "{\"sta\":\"%s\",\"bssid\":\"%s\"}", sta_s, bss_s);
							ctx->ev_cb(ctx->cb_priv, "sta_roam_join", peer->al_mac, rx_ifname, jbuf);
						}
					} else {
						uint8_t w = 0U;
						for (uint8_t s = 0; s < peer->sta_count; s++) {
						if (memcmp(peer->sta_macs[s], sta_m, 6U) == 0 &&
						    (is_zero_mac(peer->sta_bssid[s]) ||
						     memcmp(peer->sta_bssid[s], bss_m, 6U) == 0))
							continue;
						if (w != s) {
							memcpy(peer->sta_macs[w], peer->sta_macs[s], 6U);
							memcpy(peer->sta_bssid[w], peer->sta_bssid[s], 6U);
							peer->sta_band[w] = peer->sta_band[s];
							peer->sta_age_sec[w] = peer->sta_age_sec[s];
							peer->sta_wifi_gen[w] = peer->sta_wifi_gen[s];
							peer->sta_cap_retries[w] = peer->sta_cap_retries[s];
							peer->sta_11kv[w] = peer->sta_11kv[s];
							peer->sta_rssi[w] = peer->sta_rssi[s];
							peer->sta_rx_mbps[w] = peer->sta_rx_mbps[s];
							peer->sta_tx_mbps[w] = peer->sta_tx_mbps[s];
						}
						w++;
					}
					peer->sta_count = w;
				}
			}
			p += 3U + l;
		}
	}
	/* Instant topology refresh when an Agent notifies STA join/leave (S1-PRE-22) */
	uint8_t qtlvs[320];
	size_t qoff = 0;
	const uint8_t *qdst = peer ? peer->src_mac : src_mac;
	int qif = (peer && peer->rx_ifindex > 0) ? peer->rx_ifindex : rx_ifindex;
	if (peer && peer->is_tplink_ez) {
		uint8_t b_one = 0x01U;
		(void)tlv_put_tplink_sub(qtlvs, sizeof(qtlvs), &qoff, 0x92U, &b_one, 1U);
	} else {
		(void)tlv_put_map_profile_peer(ctx, peer, qtlvs, sizeof(qtlvs), &qoff);
		(void)tlv_put_zte_dev_iden_ext_peer(ctx, peer, qtlvs, sizeof(qtlvs), &qoff);
	}
	(void)send_cmdu_peer_auto(ctx, peer, qif, qdst,
				  CMDU_TOPOLOGY_QUERY, alloc_mid(ctx),
				  qtlvs, sizeof(qtlvs), qoff);
	} else if (mtype == CMDU_TOPOLOGY_QUERY && ctx->enabled) {
		uint8_t *rtlvs = ctx->tx_scratch;
		size_t rcap = sizeof(ctx->tx_scratch) - 64U;
		uint8_t dev_info[48], sup_svc[2], op_bss[384], assoc_tlv[600], bss_cfg[260], neigh1905[128];
		size_t roff = 0, doff = 0, boff = 0, aoff = 0, coff = 0, noff = 0;

		/* IEEE 1905.1 §6.4.5 Device Info: Ethernet + optional wireless backhaul bSTA (role=0x40) */
		memcpy(dev_info, ctx->al_mac, 6U);
		dev_info[6] = 1U;
		memcpy(dev_info + 7U, ctx->al_mac, 6U);
		dev_info[13] = 0x00U;
		dev_info[14] = 0x01U; /* IEEE 802.3ab Gigabit Ethernet */
		dev_info[15] = 0x00U; /* media_spec_len = 0 */
		doff = 16U;
		if (!is_zero_mac(ctx->bsta_mac) && memcmp(ctx->bsta_mac, ctx->al_mac, 6U) != 0) {
			dev_info[6] = 2U;
			memcpy(dev_info + doff, ctx->bsta_mac, 6U);
			dev_info[doff + 6U] = 0x01U;
			dev_info[doff + 7U] = 0x05U; /* IEEE 802.11ax */
			dev_info[doff + 8U] = 10U;   /* 10B 802.11 media-specific info */
			memcpy(dev_info + doff + 9U, !is_zero_mac(ctx->ctrl_al_mac) ? ctx->ctrl_al_mac : ctx->al_mac, 6U);
			dev_info[doff + 15U] = 0x40U; /* role = non-AP STA (bits 7..4 = 0100) */
			dev_info[doff + 16U] = 0x00U;
			dev_info[doff + 17U] = 0x00U;
			dev_info[doff + 18U] = 0x00U;
			doff += 19U;
		}

		/* IEEE 1905.1 §6.4.9 1905 Neighbor Device TLV: link CAP <-> active agents */
		memcpy(neigh1905, ctx->al_mac, 6);
		noff = 6U;
		for (unsigned int ni = 0; ni < I1905_MAX_PEERS && noff + 7U <= sizeof(neigh1905); ni++) {
			const struct i1905_peer *np = &ctx->peers[ni];
			if (!np->used || (now_mono - np->last_seen_mono) > 60)
				continue;
			memcpy(neigh1905 + noff, np->al_mac, 6);
			neigh1905[noff + 6U] = 0x00U;
			noff += 7U;
		}
		sup_svc[0] = 0x01;
		sup_svc[1] = ctx->is_controller ? 0x00U : 0x01U;

		/* TLV 0x83 AP Operational BSS + TLV 0xB7 R2 BSS Config Report from real local state when available */
		if (ctx->local_radio_count > 0U && ctx->local_bss_count > 0U) {
			uint8_t nr = (ctx->local_radio_count > I1905_MAX_RADIOS) ?
				     I1905_MAX_RADIOS : ctx->local_radio_count;
			uint8_t written_r = 0U;
			size_t boff_cnt = boff++;
			size_t coff_cnt = coff++;
			for (uint8_t r = 0; r < nr; r++) {
				const struct i1905_local_radio *lr = &ctx->local_radios[r];
				if (boff + 7U > sizeof(op_bss) || coff + 7U > sizeof(bss_cfg))
					break;
				written_r++;
				memcpy(op_bss + boff, lr->ruid, 6U); boff += 6U;
				memcpy(bss_cfg + coff, lr->ruid, 6U); coff += 6U;
				size_t nbss_pos = boff++;
				size_t cbss_pos = coff++;
				uint8_t nbss = 0U, cbss = 0U;
				for (uint8_t bi = 0; bi < ctx->local_bss_count; bi++) {
					const struct i1905_local_bss *lb = &ctx->local_bsss[bi];
					if (memcmp(lb->ruid, lr->ruid, 6U) != 0)
						continue;
					uint8_t slen = (uint8_t)strlen(lb->ssid);
					if (boff + 7U + slen <= sizeof(op_bss)) {
						memcpy(op_bss + boff, lb->bssid, 6U); boff += 6U;
						op_bss[boff++] = slen;
						memcpy(op_bss + boff, lb->ssid, slen); boff += slen;
						nbss++;
					}
					if (coff + 9U + slen <= sizeof(bss_cfg)) {
						memcpy(bss_cfg + coff, lb->bssid, 6U); coff += 6U;
						bss_cfg[coff++] = lb->is_backhaul ? 0x40U : 0x80U;
						bss_cfg[coff++] = 0x00U;
						bss_cfg[coff++] = slen;
						memcpy(bss_cfg + coff, lb->ssid, slen); coff += slen;
						cbss++;
					}
				}
				op_bss[nbss_pos] = nbss;
				bss_cfg[cbss_pos] = cbss;
			}
			op_bss[boff_cnt] = written_r;
			bss_cfg[coff_cnt] = written_r;
		} else {
			op_bss[boff++] = 2U;
			for (uint8_t r = 0; r < 2U; r++) {
				uint8_t ruid[6];
				uint8_t bmask = (r == 0U) ? 0x01U : 0x02U;
				memcpy(ruid, ctx->al_mac, 6U);
				ruid[5] = (uint8_t)(ruid[5] + r);
				if (boff + 7U > sizeof(op_bss))
					break;
				memcpy(op_bss + boff, ruid, 6U);
				boff += 6U;
				size_t nbss_pos = boff++;
				uint8_t nbss = 0U;
				for (uint8_t bi = 0; bi < ctx->bss_count && bi < I1905_MAX_BSS_SLOTS; bi++) {
					if (!ctx->bss[bi].enabled || !(ctx->bss[bi].band_mask & bmask))
						continue;
					uint8_t slen = (uint8_t)strlen(ctx->bss[bi].ssid);
					if (boff + 7U + slen > sizeof(op_bss))
						break;
					uint8_t bssid[6];
					memcpy(bssid, ruid, 6U);
					bssid[5] = (uint8_t)(ruid[5] + (nbss * 2U));
					memcpy(op_bss + boff, bssid, 6U);
					boff += 6U;
					op_bss[boff++] = slen;
					memcpy(op_bss + boff, ctx->bss[bi].ssid, slen);
					boff += slen;
					nbss++;
				}
				op_bss[nbss_pos] = nbss;
			}
		}

		/* TLV 0x84 Associated Clients (WFA Multi-AP §17.2.5) */
		if (ctx->local_bss_count > 0U && ctx->local_sta_count > 0U) {
			uint8_t abss_cnt = 0U;
			aoff = 1U;
			for (uint8_t bi = 0; bi < ctx->local_bss_count; bi++) {
				const uint8_t *bm = ctx->local_bsss[bi].bssid;
				uint16_t nsta = 0U;
				for (uint8_t s = 0; s < ctx->local_sta_count; s++) {
					if (memcmp(ctx->local_stas[s].bssid, bm, 6U) == 0)
						nsta++;
				}
				if (nsta == 0U || aoff + 8U + (size_t)nsta * 8U > sizeof(assoc_tlv))
					continue;
				memcpy(assoc_tlv + aoff, bm, 6U); aoff += 6U;
				wr_be16(assoc_tlv + aoff, nsta); aoff += 2U;
				for (uint8_t s = 0; s < ctx->local_sta_count; s++) {
					if (memcmp(ctx->local_stas[s].bssid, bm, 6U) != 0)
						continue;
					memcpy(assoc_tlv + aoff, ctx->local_stas[s].mac, 6U); aoff += 6U;
					wr_be16(assoc_tlv + aoff, ctx->local_stas[s].age_sec); aoff += 2U;
				}
				abss_cnt++;
			}
			if (abss_cnt > 0U)
				assoc_tlv[0] = abss_cnt;
			else
				aoff = 0U;
		}

		bool is_tp = (peer && peer->is_tplink_ez);
		if (is_tp) {
			uint8_t b_one = 0x01U;
			emit_diag_event(ctx, now_mono, src_mac, rx_ifname,
					"0x0002_rx", "Received TP-Link Topology Query (0x0002), replying 0x0003");
			(void)tlv_put_tplink_sub(rtlvs, rcap, &roff, 0x92U, &b_one, 1U);
		}
		if (tlv_put(rtlvs, rcap, &roff, TLV_DEVICE_INFORMATION, dev_info, (uint16_t)doff) &&
		    (noff <= 6U || tlv_put(rtlvs, rcap, &roff, TLV_1905_NEIGHBOR, neigh1905, (uint16_t)noff)) &&
		    tlv_put(rtlvs, rcap, &roff, TLV_MAP_SUPPORTED_SERVICE, sup_svc, 2U) &&
		    tlv_put(rtlvs, rcap, &roff, TLV_MAP_AP_OPERATIONAL_BSS, op_bss, (uint16_t)boff) &&
		    (aoff == 0U || tlv_put(rtlvs, rcap, &roff, TLV_MAP_ASSOCIATED_CLIENTS, assoc_tlv, (uint16_t)aoff)) &&
		    (is_tp || (tlv_put_map_profile_peer(ctx, peer, rtlvs, rcap, &roff) &&
			       (coff == 0U || (peer && peer->is_zte_oem) ||
				tlv_put(rtlvs, rcap, &roff, TLV_MAP_BSS_CFG_REPORT, bss_cfg, (uint16_t)coff)) &&
			       tlv_put_zte_dev_iden_ext_peer(ctx, peer, rtlvs, rcap, &roff))))
			(void)send_cmdu_peer_auto(ctx, peer, rx_ifindex, src_mac,
						  CMDU_TOPOLOGY_RESPONSE, mid,
						  rtlvs, sizeof(ctx->tx_scratch), roff);
	} else if (mtype == CMDU_TOPOLOGY_RESPONSE && peer) {
		struct i1905_peer_wired_sta raw_wstas[I1905_MAX_WIRED_STAS];
		uint8_t raw_wsta_cnt = 0;
		bool saw_dev_info = false, saw_non1905 = false, saw_neigh1905 = false;
		bool direct_to_ctrl = false;
		size_t p = 0;

		while (p + 3U <= tlvs_len) {
			uint8_t t = tlvs[p];
			uint16_t l = rd_be16(tlvs + p + 1U);
			if (t == TLV_END_OF_MESSAGE || p + 3U + l > tlvs_len)
				break;
			const uint8_t *v = tlvs + p + 3U;

			if (t == TLV_DEVICE_INFORMATION && l >= 7U) {
				uint8_t nif = v[6];
				size_t q = 7U;
				uint16_t old_spd[I1905_MAX_PEER_ETH_IFS];
				uint8_t old_mac[I1905_MAX_PEER_ETH_IFS][6];
				uint8_t old_eth_cnt = peer->eth_if_count;

				for (uint8_t e = 0; e < old_eth_cnt && e < I1905_MAX_PEER_ETH_IFS; e++) {
					memcpy(old_mac[e], peer->eth_ifs[e].mac, 6U);
					old_spd[e] = peer->eth_ifs[e].speed_mbps;
				}
				saw_dev_info = true;
				peer->eth_if_count = 0;
				for (uint8_t i = 0; i < nif && q + 9U <= l; i++) {
					const uint8_t *if_mac = v + q;
					uint16_t mtype_if = rd_be16(v + q + 6U);
					uint8_t mspec_len = v[q + 8U];
					if (q + 9U + mspec_len > l)
						break;
					if ((mtype_if >> 8) == 0x00U && !is_zero_mac(if_mac) &&
					    peer->eth_if_count < I1905_MAX_PEER_ETH_IFS) {
						bool dup = false;
						for (uint8_t e = 0; e < peer->eth_if_count; e++) {
							if (memcmp(peer->eth_ifs[e].mac, if_mac, 6U) == 0) {
								dup = true;
								break;
							}
						}
						if (!dup) {
							struct i1905_peer_eth *pe = &peer->eth_ifs[peer->eth_if_count++];
							memset(pe, 0, sizeof(*pe));
							memcpy(pe->mac, if_mac, 6U);
							pe->media_type = mtype_if;
							pe->speed_mbps = (mtype_if == 0x0000U) ? 100U :
									 ((mtype_if >= 0x0002U) ? 2500U : 1000U);
							for (uint8_t oe = 0; oe < old_eth_cnt && oe < I1905_MAX_PEER_ETH_IFS; oe++) {
								if (memcmp(old_mac[oe], if_mac, 6U) == 0 && old_spd[oe] > 0U) {
									pe->speed_mbps = old_spd[oe];
									break;
								}
							}
							if (memcmp(if_mac, peer->src_mac, 6U) == 0)
								pe->is_uplink = true;
						}
					} else if ((mtype_if >> 8) == 0x01U && !is_zero_mac(if_mac)) {
						/*
						 * IEEE 1905.1 Table 6-13/6-14 Wi-Fi Media-Specific Info (10B):
						 * [0..5] Network Membership (BSSID), [6] Role (0x00=AP),
						 * [7] AP Channel Bandwidth (0=20,1=40,2=80,3=160,4=80+80,5=320),
						 * [8] Channel Center Freq Seg 0 / Operating Channel, [9] Seg 1.
						 */
						uint8_t ch1 = 0U, role_if = 0xFFU;
						uint16_t bw_if = 0U;
						if (mspec_len >= 10U) {
							const uint8_t *ms = v + q + 9U;
							role_if = ms[6];
							ch1 = ms[8];
							switch (ms[7]) {
							case 0U: bw_if = 20U; break;
							case 1U: bw_if = 40U; break;
							case 2U: bw_if = 80U; break;
							case 3U: case 4U: bw_if = 160U; break;
							case 5U: bw_if = 320U; break;
							default: bw_if = 0U; break;
							}
						}
						uint8_t wband = (ch1 >= 36U && ch1 <= 177U) ? 1U :
								((ch1 >= 1U && ch1 <= 14U) ? 0U :
								 ((mtype_if == 0x0101U || mtype_if == 0x0104U ||
								   mtype_if == 0x0105U || mtype_if == 0x0109U) ? 1U : 0U));
						if ((role_if & 0xF0U) == 0x40U) {
							memcpy(peer->bsta_mac, if_mac, 6U);
						} else if (role_if == 0x00U && (ch1 > 0U || bw_if > 0U)) {
							bool matched = false;
							for (uint8_t r = 0; r < peer->radio_count; r++) {
								if (memcmp(peer->radios[r].ruid, if_mac, 6U) == 0) {
									if (ch1 > 0U)
										peer->radios[r].channel = ch1;
									if (bw_if > 0U && ((wband == 0U && bw_if <= 40U) || (wband > 0U && bw_if <= 320U)))
										peer->radios[r].bw_mhz = bw_if;
									matched = true;
									break;
								}
							}
							if (!matched) {
								for (uint8_t r = 0; r < peer->radio_count; r++) {
									if (peer->radios[r].band == wband) {
										if (ch1 > 0U && peer->radios[r].channel == 0U)
											peer->radios[r].channel = ch1;
										if (bw_if > 0U && ((wband == 0U && bw_if <= 40U) || (wband > 0U && bw_if <= 320U)))
											peer->radios[r].bw_mhz = bw_if;
										break;
									}
								}
							}
						} else if (mtype_if == 0x0101U || mtype_if == 0x0104U || mtype_if == 0x0105U) {
							peer_learn_radio(peer, if_mac, 1U, false);
						}
					}
					q += 9U + mspec_len;
				}
			} else if (t == TLV_1905_NEIGHBOR && l >= 6U) {
				if (!saw_neigh1905) {
					saw_neigh1905 = true;
					peer->neigh1905_count = 0;
				}
				const uint8_t *lif = v;
				for (uint8_t e = 0; e < peer->eth_if_count; e++) {
					if (memcmp(peer->eth_ifs[e].mac, lif, 6U) == 0)
						peer->eth_ifs[e].has_1905_neigh = true;
				}
				for (size_t q = 6U; q + 7U <= l; q += 7U) {
					const uint8_t *nmac = v + q;
					if (memcmp(nmac, ctx->al_mac, 6U) == 0) {
						direct_to_ctrl = true;
						for (uint8_t e = 0; e < peer->eth_if_count; e++) {
							if (memcmp(peer->eth_ifs[e].mac, lif, 6U) == 0)
								peer->eth_ifs[e].is_uplink = true;
						}
					}
					if (!is_zero_mac(nmac) && peer->neigh1905_count < 8U) {
						bool dup = false;
						for (uint8_t ni = 0; ni < peer->neigh1905_count; ni++) {
							if (memcmp(peer->neigh1905_macs[ni], nmac, 6U) == 0) {
								dup = true;
								break;
							}
						}
						if (!dup)
							memcpy(peer->neigh1905_macs[peer->neigh1905_count++], nmac, 6U);
					}
				}
			} else if (t == TLV_NON_1905_NEIGHBOR && l >= 12U) {
				saw_non1905 = true;
				const uint8_t *lif = v;
				for (size_t q = 6U; q + 6U <= l; q += 6U) {
					const uint8_t *wmac = v + q;
					if (is_zero_mac(wmac) || (wmac[0] & 0x01U) != 0U ||
					    memcmp(wmac, ctx->al_mac, 6U) == 0 ||
					    memcmp(wmac, peer->al_mac, 6U) == 0)
						continue;
					if (raw_wsta_cnt < I1905_MAX_WIRED_STAS) {
						memcpy(raw_wstas[raw_wsta_cnt].mac, wmac, 6U);
						memcpy(raw_wstas[raw_wsta_cnt].local_if_mac, lif, 6U);
						raw_wsta_cnt++;
					}
				}
			} else if (t == TLV_MAP_AP_OPERATIONAL_BSS && l >= 1U) {
				uint8_t nr = v[0];
				size_t q = 1U;
				struct i1905_peer_bss old_bss[I1905_MAX_PEER_BSSIDS];
				uint8_t old_bcnt = peer->bssid_count;

				memcpy(old_bss, peer->bss_detail, sizeof(old_bss));
				peer->bssid_count = 0;
				for (uint8_t bi = 0; bi < I1905_MAX_PEER_BSSIDS; bi++) {
					memset(&peer->bss_detail[bi], 0, sizeof(peer->bss_detail[bi]));
					peer->bss_detail[bi].band = 0xFFU;
				}

				for (uint8_t r = 0; r < nr && q + 7U <= l; r++) {
					const uint8_t *ruid = v + q;
					uint8_t nbss = v[q + 6U];
					if (nr >= 2U)
						peer_learn_radio(peer, ruid, (r == 0U) ? 0U : ((r == 1U) ? 1U : 2U), false);
					q += 7U;
					for (uint8_t b = 0; b < nbss && q + 7U <= l; b++) {
						uint8_t slen = v[q + 6U];
						if (q + 7U + slen > l) {
							q = l;
							break;
						}
						if (peer->bssid_count < I1905_MAX_PEER_BSSIDS) {
							uint8_t bidx = peer->bssid_count++;
							memcpy(peer->bssids[bidx], v + q, 6U);
							memcpy(peer->bss_detail[bidx].bssid, v + q, 6U);
							memcpy(peer->bss_detail[bidx].ruid, ruid, 6U);
							sanitize_utf8_str(v + q + 7U, slen,
									  peer->bss_detail[bidx].ssid,
									  sizeof(peer->bss_detail[bidx].ssid));
							for (uint8_t ob = 0; ob < old_bcnt && ob < I1905_MAX_PEER_BSSIDS; ob++) {
								if (memcmp(old_bss[ob].bssid, v + q, 6U) == 0) {
									peer->bss_detail[bidx].chan_util_pct = old_bss[ob].chan_util_pct;
									peer->bss_detail[bidx].assoc_cnt = old_bss[ob].assoc_cnt;
									break;
								}
							}
						}
						for (uint8_t bi = 0; bi < ctx->bss_count && bi < I1905_MAX_BSS_SLOTS; bi++) {
							if (ctx->bss[bi].enabled &&
							    slen == strlen(ctx->bss[bi].ssid) &&
							    memcmp(v + q + 7U, ctx->bss[bi].ssid, slen) == 0) {
								peer->wsc_provisioned = true;
								break;
							}
						}
						q += 7U + slen;
					}
				}
				peer_rebind_bss_and_sta_bands(peer);
			} else if (t == TLV_MAP_ASSOCIATED_CLIENTS && l >= 1U) {
				uint8_t old_cnt = peer->sta_count;
				uint8_t old_macs[I1905_MAX_STAS_PER_PEER][6];
				int8_t old_rssi[I1905_MAX_STAS_PER_PEER];
				uint16_t old_rx[I1905_MAX_STAS_PER_PEER];
				uint16_t old_tx[I1905_MAX_STAS_PER_PEER];
				uint8_t old_gen[I1905_MAX_STAS_PER_PEER];
				uint8_t old_ret[I1905_MAX_STAS_PER_PEER];
				uint8_t old_kv[I1905_MAX_STAS_PER_PEER];
				uint8_t cap_queries_sent = 0U;

				memcpy(old_macs, peer->sta_macs, sizeof(old_macs));
				memcpy(old_rssi, peer->sta_rssi, sizeof(old_rssi));
				memcpy(old_rx, peer->sta_rx_mbps, sizeof(old_rx));
				memcpy(old_tx, peer->sta_tx_mbps, sizeof(old_tx));
				memcpy(old_gen, peer->sta_wifi_gen, sizeof(old_gen));
				memcpy(old_ret, peer->sta_cap_retries, sizeof(old_ret));
				memcpy(old_kv, peer->sta_11kv, sizeof(old_kv));

				uint8_t nbss = v[0];
				size_t q = 1U;
				peer->sta_count = 0;
				memset(peer->sta_bssid, 0, sizeof(peer->sta_bssid));
				memset(peer->sta_band, 0xFF, sizeof(peer->sta_band));
				memset(peer->sta_age_sec, 0, sizeof(peer->sta_age_sec));
				memset(peer->sta_wifi_gen, 0, sizeof(peer->sta_wifi_gen));
				memset(peer->sta_cap_retries, 0, sizeof(peer->sta_cap_retries));
				memset(peer->sta_11kv, 0, sizeof(peer->sta_11kv));
				memset(peer->sta_rssi, 0, sizeof(peer->sta_rssi));
				memset(peer->sta_rx_mbps, 0, sizeof(peer->sta_rx_mbps));
				memset(peer->sta_tx_mbps, 0, sizeof(peer->sta_tx_mbps));

				for (uint8_t b = 0; b < nbss && q + 8U <= l; b++) {
					const uint8_t *bss_mac = v + q;
					uint16_t nsta = rd_be16(v + q + 6U);
					uint8_t bband = peer_resolve_bssid_band(peer, bss_mac);
					q += 8U;
					for (uint16_t s = 0; s < nsta && q + 8U <= l; s++) {
						if (peer->sta_count < I1905_MAX_STAS_PER_PEER) {
							uint8_t idx = peer->sta_count++;
							memcpy(peer->sta_macs[idx], v + q, 6U);
							memcpy(peer->sta_bssid[idx], bss_mac, 6U);
							peer->sta_band[idx] = bband;
							peer->sta_age_sec[idx] = rd_be16(v + q + 6U);
							for (uint8_t oi = 0; oi < old_cnt; oi++) {
								if (memcmp(old_macs[oi], v + q, 6U) == 0) {
									peer->sta_rssi[idx] = old_rssi[oi];
									peer->sta_rx_mbps[idx] = old_rx[oi];
									peer->sta_tx_mbps[idx] = old_tx[oi];
									peer->sta_wifi_gen[idx] = old_gen[oi];
									peer->sta_cap_retries[idx] = old_ret[oi];
									peer->sta_11kv[idx] = old_kv[oi];
									break;
								}
							}
							if (ctx->is_controller && peer->sta_wifi_gen[idx] == 0U) {
								if (peer->sta_cap_retries[idx] >= 2U) {
									/* PH-04: Cap retries at 2 to prevent 0x8009 storm & HOL starvation */
									peer->sta_wifi_gen[idx] = 1U;
								} else if (cap_queries_sent < 2U) {
									send_client_cap_query(ctx, peer, bss_mac, v + q);
									peer->sta_cap_retries[idx]++;
									cap_queries_sent++;
								}
							}
						}
						q += 8U;
					}
				}
			}
			p += 3U + l;
		}

		if (saw_neigh1905)
			peer->hops = direct_to_ctrl ? 1U : (peer->neigh1905_count > 0U ? 2U : 1U);

		/*
		 * DEF-06 (ERROR-TABLE.md:27): Only retain TLV 0x06 Non-1905 wired STAs when
		 * TLV 0x03 reported >= 2 distinct Ethernet interface MACs (per-port DSA/switch)
		 * AND local_if_mac is explicitly a non-uplink port with zero 1905 neighbors.
		 * Single-bridge-MAC agents (br-lan) dump the upstream LAN FDB in TLV 0x06!
		 */
		if (saw_dev_info || saw_non1905) {
			peer->wired_sta_count = 0;
			if (peer->eth_if_count >= 2U) {
				for (uint8_t wi = 0; wi < raw_wsta_cnt; wi++) {
					bool non_uplink_port = false;
					for (uint8_t e = 0; e < peer->eth_if_count; e++) {
						if (memcmp(peer->eth_ifs[e].mac,
							   raw_wstas[wi].local_if_mac, 6U) == 0) {
							if (!peer->eth_ifs[e].is_uplink &&
							    !peer->eth_ifs[e].has_1905_neigh)
								non_uplink_port = true;
							break;
						}
					}
					if (non_uplink_port && peer->wired_sta_count < I1905_MAX_WIRED_STAS)
						peer->wired_stas[peer->wired_sta_count++] = raw_wstas[wi];
				}
			}
		}
	} else if (mtype == CMDU_HIGHER_LAYER_QUERY && ctx->enabled) {
		send_higher_layer_resp(ctx, peer, rx_ifindex, src_mac, mid);
	} else if (mtype == CMDU_HIGHER_LAYER_RESPONSE && peer) {
		size_t p = 0;
		while (p + 3U <= tlvs_len) {
			uint8_t t = tlvs[p];
			uint16_t l = rd_be16(tlvs + p + 1U);
			if (t == TLV_END_OF_MESSAGE || p + 3U + l > tlvs_len)
				break;
			const uint8_t *v = tlvs + p + 3U;
			if ((t == TLV_DEVICE_IDENTIFICATION || t == 0x14U) && l >= 192) {
				sanitize_utf8_str(v, 64, peer->hostname, sizeof(peer->hostname));
				if (!peer->is_zwrt) {
					char vnd[68] = { 0 };
					sanitize_utf8_str(v + 64, 64, vnd, sizeof(vnd));
					if (strcasestr(vnd, "TP-LINK") || strcasestr(vnd, "TPLINK")) {
						snprintf(peer->vendor, sizeof(peer->vendor), "TP-Link");
						peer->is_zte_oem = false;
					} else if (vnd[0]) {
						snprintf(peer->vendor, sizeof(peer->vendor), "%s", vnd);
						if (strcasestr(vnd, "ZTE"))
							peer->is_zte_oem = true;
					}
				}
				sanitize_utf8_str(v + 128, 64, peer->model, sizeof(peer->model));
			} else if ((t == TLV_IPV4 || t == 0x16U) && l >= 13) {
				parse_ipv4_tlv_payload(ctx, v, l, peer->ipv4);
			}
			p += 3U + l;
		}
	} else if (mtype == CMDU_AP_AUTOCONFIG_SEARCH && ctx->enabled && ctx->is_controller &&
		   ctx->proto_mode != PROTO_MODE_PASSIVE_ONLY) {
		uint8_t req_band = 0, rtlvs[320];
		size_t p = 0, roff = 0;
		while (p + 3U <= tlvs_len) {
			uint8_t t = tlvs[p];
			uint16_t l = rd_be16(tlvs + p + 1U);
			if (t == TLV_END_OF_MESSAGE || p + 3U + l > tlvs_len)
				break;
			if (t == TLV_AUTOCONFIG_FREQ_BAND && l == 1)
				req_band = tlvs[p + 3U];
			p += 3U + l;
		}
		uint8_t role_reg = 0x00;
		uint8_t sup_svc[2] = { 0x01, 0x00 };
		bool pair_open = (now_mono < ctx->pair_until_mono);
		bool tp_ez_reply = (peer && peer->is_tplink_ez && (pair_open || peer->is_enrolled));
		if (tp_ez_reply) {
			/* TP-Link 易展 (TL-7DR6430 verified): emit 0x0000 + 0x0008 with 00:0A:EB sub-TLVs (no 0xB3) */
			uint8_t dtlvs[256], mid_buf[9];
			size_t doff = 0;
			uint8_t b_one = 0x01U;
			uint8_t ver6[3] = { 0x00, 0x00, 0x06 };
			/* product_status: bit1=1 (EasyMesh mgmt_mode=1, disable CAPWAP AC), bit5=1 (dev_class=1 Router) */
			uint8_t tp_prod_st[4] = { 0x00, 0x00, 0x00, 0x22 };
			const char *mstr = ctx->model[0] ? ctx->model : "ZWRT-SR1010";
			build_tplink_ctrl_mesh_id(ctx, mid_buf);

			if (tlv_put(dtlvs, sizeof(dtlvs), &doff, TLV_AL_MAC_ADDRESS, ctx->al_mac, 6) &&
			    tlv_put(dtlvs, sizeof(dtlvs), &doff, TLV_MAC_ADDRESS, ctx->al_mac, 6) &&
			    tlv_put_tplink_sub(dtlvs, sizeof(dtlvs), &doff, 0x92U, &b_one, 1U) &&
			    tlv_put_tplink_sub(dtlvs, sizeof(dtlvs), &doff, 0x01U, mid_buf, 9U) &&
			    tlv_put(dtlvs, sizeof(dtlvs), &doff, TLV_MAP_SUPPORTED_SERVICE, sup_svc, 2) &&
			    tlv_put_tplink_sub(dtlvs, sizeof(dtlvs), &doff, 0x02U, ver6, 3U) &&
			    tlv_put_tplink_sub(dtlvs, sizeof(dtlvs), &doff, 0xA8U, &b_one, 1U) &&
			    tlv_put_tplink_sub(dtlvs, sizeof(dtlvs), &doff, 0xA7U, tp_prod_st, 4U) &&
			    tlv_put_tplink_sub(dtlvs, sizeof(dtlvs), &doff, 0x68U, ctx->al_mac, 6U))
				(void)send_cmdu_tlvs(ctx, rx_ifindex, I1905_MCAST_MAC,
						     CMDU_TOPOLOGY_DISCOVERY, alloc_mid(ctx),
						     false, dtlvs, doff);

			if (tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_SUPPORTED_ROLE, &role_reg, 1) &&
			    tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_SUPPORTED_FREQ_BAND, &req_band, 1) &&
			    tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_MAP_SUPPORTED_SERVICE, sup_svc, 2) &&
			    tlv_put_tplink_sub(rtlvs, sizeof(rtlvs), &roff, 0x92U, &b_one, 1U) &&
			    tlv_put_tplink_sub(rtlvs, sizeof(rtlvs), &roff, 0x93U, mstr, (uint16_t)(strlen(mstr) + 1U)) &&
			    tlv_put_tplink_sub(rtlvs, sizeof(rtlvs), &roff, 0x01U, mid_buf, 9U) &&
			    tlv_put_tplink_sub(rtlvs, sizeof(rtlvs), &roff, 0xA9U, &b_one, 1U) &&
			    tlv_put_tplink_sub(rtlvs, sizeof(rtlvs), &roff, 0xA8U, &b_one, 1U) &&
			    tlv_put_tplink_sub(rtlvs, sizeof(rtlvs), &roff, 0xA7U, tp_prod_st, 4U) &&
			    tlv_put_tplink_sub(rtlvs, sizeof(rtlvs), &roff, 0xAAU, tp_prod_st, 4U) &&
			    tlv_put_tplink_sub(rtlvs, sizeof(rtlvs), &roff, 0x02U, ver6, 3U) &&
			    tlv_put_tplink_sub(rtlvs, sizeof(rtlvs), &roff, 0x68U, ctx->al_mac, 6U))
				(void)send_cmdu_tlvs(ctx, rx_ifindex, src_mac,
						     CMDU_AP_AUTOCONFIG_RESPONSE, mid, false, rtlvs, roff);
			emit_diag_event(ctx, now_mono, src_mac, rx_ifname, "0x0007_search",
					(req_band == 1) ? "band=5G -> TP-Link 0x0008 Resp" : "band=2.4G -> TP-Link 0x0008 Resp");
		} else {
			if (tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_SUPPORTED_ROLE, &role_reg, 1) &&
			    tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_SUPPORTED_FREQ_BAND, &req_band, 1) &&
			    tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_MAP_SUPPORTED_SERVICE, sup_svc, 2) &&
			    tlv_put_zte_dev_iden_ext_peer(ctx, peer, rtlvs, sizeof(rtlvs), &roff) &&
			    tlv_put_map_profile_peer(ctx, peer, rtlvs, sizeof(rtlvs), &roff))
				(void)send_cmdu_tlvs(ctx, rx_ifindex, src_mac,
						     CMDU_AP_AUTOCONFIG_RESPONSE, mid, false, rtlvs, roff);
			emit_diag_event(ctx, now_mono, src_mac, rx_ifname, "0x0007_search",
					(req_band == 0x04U) ? "band=6G -> 0x0008 Resp" :
					((req_band == 1U) ? "band=5G -> 0x0008 Resp" : "band=2.4G -> 0x0008 Resp"));
		}
	} else if (mtype == CMDU_AP_AUTOCONFIG_RESPONSE && !ctx->is_controller &&
		   (ctx->enabled || now_mono < ctx->pair_until_mono)) {
		uint8_t fband = 0;
		size_t p = 0;
		while (p + 3U <= tlvs_len) {
			uint8_t t = tlvs[p];
			uint16_t l = rd_be16(tlvs + p + 1U);
			if (t == TLV_END_OF_MESSAGE || p + 3U + l > tlvs_len)
				break;
			if (t == TLV_SUPPORTED_FREQ_BAND && l == 1)
				fband = tlvs[p + 3U];
			p += 3U + l;
		}
		if (!ctx->slave_m1_active || (ctx->slave_m1_mono > 0 && (now_mono - ctx->slave_m1_mono) >= 12)) {
			uint8_t band = (fband == 0x04U) ? 2U : ((fband >= 1U) ? 1U : 0U);
			ctx->slave_done_bands = 0;
			slave_send_wsc_m1(ctx, rx_ifindex, src_mac, band, now_mono);
		}
	} else if (mtype == CMDU_AP_AUTOCONFIG_RENEW && !ctx->is_controller && ctx->enabled) {
		/*
		 * E6-029 / E6-114 Counter-Proof Fix: WFA Multi-AP §7.1 requires direct 0x0009
		 * WSC M1 to Controller on 0x000A Renew. Guard against back-to-back dual-band
		 * 0x000A bursts clobbering an in-flight DH-1536 keypair (slave_m1_active),
		 * while allowing recovery after a 12s timeout if a previous M1/M2 was lost.
		 */
		uint8_t fband = 0;
		size_t p = 0;
		while (p + 3U <= tlvs_len) {
			uint8_t t = tlvs[p];
			uint16_t l = rd_be16(tlvs + p + 1U);
			if (t == TLV_END_OF_MESSAGE || p + 3U + l > tlvs_len)
				break;
			if (t == TLV_SUPPORTED_FREQ_BAND && l == 1)
				fband = tlvs[p + 3U];
			else if (t == TLV_AL_MAC_ADDRESS && l == 6)
				memcpy(ctx->ctrl_al_mac, tlvs + p + 3U, 6U);
			p += 3U + l;
		}
		if (!ctx->slave_m1_active || (ctx->slave_m1_mono > 0 && (now_mono - ctx->slave_m1_mono) >= 12)) {
			uint8_t band = (fband == 0x04U) ? 2U : ((fband >= 1U) ? 1U : 0U);
			ctx->slave_done_bands = 0;
			slave_send_wsc_m1(ctx, rx_ifindex, src_mac, band, now_mono);
		}
	} else if (mtype == CMDU_AP_AUTOCONFIG_WSC &&
		   ctx->proto_mode != PROTO_MODE_PASSIVE_ONLY) {
		const uint8_t *rx_ruid = NULL;
		unsigned int m2_idx = 0;
		bool slave_got_m2 = false;
		size_t p = 0;

		while (p + 3U <= tlvs_len) {
			uint8_t t = tlvs[p];
			uint16_t l = rd_be16(tlvs + p + 1U);
			if (t == TLV_END_OF_MESSAGE || p + 3U + l > tlvs_len)
				break;
			const uint8_t *v = tlvs + p + 3U;
			if (t == TLV_MAP_AP_RADIO_BASIC_CAP && l >= 9) {
				rx_ruid = v;
				if (peer) {
					uint8_t opcls = v[8];
					peer_learn_radio(peer, v, (opcls >= 131U) ? 2U : ((opcls >= 115U) ? 1U : 0U), true);
				}
			} else if (!ctx->is_controller && t == TLV_MAP_DEFAULT_8021Q_SETTINGS && l >= 2U) {
				ctx->primary_vid = rd_be16(v) & 0x0FFFU;
			}
			p += 3U + l;
		}

		p = 0;
		while (p + 3U <= tlvs_len) {
			uint8_t t = tlvs[p];
			uint16_t l = rd_be16(tlvs + p + 1U);
			if (t == TLV_END_OF_MESSAGE || p + 3U + l > tlvs_len)
				break;
			const uint8_t *v = tlvs + p + 3U;
			if ((t == TLV_WSC || (t == 0x0FU && l >= 64)) && l >= 16) {
				if (ctx->is_controller && ctx->enabled) {
					handle_controller_wsc_tlv(ctx, rx_ifindex, rx_ifname,
								  src_mac, mid, rx_ruid, v, l, now_mono);
				} else if (!ctx->is_controller &&
					   (ctx->enabled || now_mono < ctx->pair_until_mono)) {
					if (slave_handle_wsc_m2(ctx, src_mac, rx_ifname, v, l, m2_idx)) {
						slave_got_m2 = true;
						m2_idx++;
					}
				}
			}
			p += 3U + l;
		}

		if (slave_got_m2 && !ctx->is_controller) {
			uint8_t done_bit = (uint8_t)(1U << (ctx->slave_m1_band & 3U));
			uint8_t other_band = (ctx->slave_m1_band == 0) ? 1U : 0U;
			uint8_t other_bit = (uint8_t)(1U << other_band);

			ctx->slave_done_bands |= done_bit;
			ctx->slave_m1_active = false;
			ctx->slave_m1_mono = 0;
			zm_memzero_explicit(ctx->slave_priv, sizeof(ctx->slave_priv));

			if (!(ctx->slave_done_bands & other_bit))
				slave_send_wsc_m1(ctx, rx_ifindex, src_mac, other_band, now_mono);
		}
	} else if (mtype == CMDU_CHANNEL_SEL_REQ && !ctx->is_controller && ctx->enabled) {
		/*
		 * E6-052 Counter-Proof Fix: Reply 0x8007 with real Radio RUID(s) in TLV 0x8E
		 * (never AL MAC when local_radios exist), emit slave_radio_cfg per band,
		 * and follow up with 0x8008 Operating Channel Report.
		 */
		uint8_t resp_tlv[128];
		size_t roff = 0, p = 0;
		int band_ch[3] = { -1, -1, -1 };
		int band_pwr[3] = { -1, -1, -1 };
		bool ruid_replied[I1905_MAX_RADIOS] = { false, false, false };
		uint8_t n_resp = 0U;

		ctx->chan_sel_rx++;
		memcpy(ctx->ctrl_src_mac, src_mac, 6U);
		ctx->ctrl_ifindex = rx_ifindex;

		while (p + 3U <= tlvs_len) {
			uint8_t t = tlvs[p];
			uint16_t l = rd_be16(tlvs + p + 1U);
			if (t == TLV_END_OF_MESSAGE || p + 3U + l > tlvs_len)
				break;
			const uint8_t *v = tlvs + p + 3U;
			if (t == TLV_MAP_CHANNEL_PREFERENCE && l >= 11U && v[6] >= 1U && v[8] >= 1U) {
				uint8_t opcls = v[7];
				uint8_t ch = v[9];
				uint8_t b = (opcls >= 131U) ? 2U : ((opcls >= 115U || ch > 14U) ? 1U : 0U);
				band_ch[b] = (int)ch;
				uint8_t rbody[7];
				const struct i1905_local_radio *lr = find_local_radio_by_band(ctx, b);
				memcpy(rbody, (lr && !is_zero_mac(lr->ruid)) ? lr->ruid : v, 6U);
				rbody[6] = 0x00U; /* Accept */
				if (b < I1905_MAX_RADIOS && !ruid_replied[b]) {
					ruid_replied[b] = true;
					if (tlv_put(resp_tlv, sizeof(resp_tlv), &roff, TLV_MAP_CHANNEL_SEL_RESP, rbody, 7U))
						n_resp++;
				}
				for (uint8_t r = 0; r < ctx->local_radio_count; r++) {
					if (ctx->local_radios[r].band == b) {
						ctx->local_radios[r].channel = ch;
						ctx->local_radios[r].opclass = opcls;
					}
				}
			} else if (t == TLV_MAP_TX_POWER_LIMIT && l >= 7U) {
				uint8_t b = 1U;
				for (uint8_t r = 0; r < ctx->local_radio_count; r++) {
					if (memcmp(ctx->local_radios[r].ruid, v, 6U) == 0) {
						b = ctx->local_radios[r].band;
						ctx->local_radios[r].txpower = v[6];
						break;
					}
				}
				if (b < 3U)
					band_pwr[b] = (int)v[6];
				if (b < I1905_MAX_RADIOS && !ruid_replied[b]) {
					uint8_t rbody[7];
					memcpy(rbody, v, 6U);
					rbody[6] = 0x00U;
					ruid_replied[b] = true;
					if (tlv_put(resp_tlv, sizeof(resp_tlv), &roff, TLV_MAP_CHANNEL_SEL_RESP, rbody, 7U))
						n_resp++;
				}
			}
			p += 3U + l;
		}
		if (n_resp == 0U) {
			if (ctx->local_radio_count > 0U) {
				for (uint8_t r = 0; r < ctx->local_radio_count && r < I1905_MAX_RADIOS; r++) {
					uint8_t rbody[7];
					memcpy(rbody, ctx->local_radios[r].ruid, 6U);
					rbody[6] = 0x00U;
					(void)tlv_put(resp_tlv, sizeof(resp_tlv), &roff, TLV_MAP_CHANNEL_SEL_RESP, rbody, 7U);
				}
			} else {
				uint8_t rbody[7];
				memcpy(rbody, ctx->al_mac, 6U);
				rbody[6] = 0x00U;
				(void)tlv_put(resp_tlv, sizeof(resp_tlv), &roff, TLV_MAP_CHANNEL_SEL_RESP, rbody, 7U);
			}
		}
		(void)send_cmdu_peer_auto(ctx, peer, rx_ifindex, src_mac,
					  CMDU_CHANNEL_SEL_RESP, mid,
					  resp_tlv, sizeof(resp_tlv), roff);
		bool emitted_radio_cfg = false;
		if (ctx->ev_cb) {
			static const char * const bnames[3] = { "2g", "5g", "6g" };
			for (uint8_t b = 0; b < 3U; b++) {
				if (band_ch[b] >= 0 || band_pwr[b] > 0) {
					char jbuf[128];
					snprintf(jbuf, sizeof(jbuf),
						 "{\"band\":\"%s\",\"channel\":%d,\"txpower\":%d}",
						 bnames[b], band_ch[b], band_pwr[b]);
					ctx->ev_cb(ctx->cb_priv, "slave_radio_cfg", src_mac, rx_ifname, jbuf);
					emitted_radio_cfg = true;
				}
			}
		}
		if (!emitted_radio_cfg)
			(void)i1905_agent_send_oper_chan_report(ctx, now_mono);
	} else if (mtype == CMDU_CHANNEL_SEL_RESP) {
		ack_reliable_cmdu(ctx, mid);
	} else if (mtype == CMDU_OPERATING_CHANNEL_REPORT) {
		struct i1905_peer *op_peer = peer ? peer :
			find_or_alloc_peer(ctx, peer_al, src_mac, rx_ifindex, rx_ifname, now_mono);
		if (op_peer) {
			size_t p = 0;
			while (p + 3U <= tlvs_len) {
				uint8_t t = tlvs[p];
				uint16_t l = rd_be16(tlvs + p + 1U);
				if (t == TLV_END_OF_MESSAGE || p + 3U + l > tlvs_len)
					break;
				const uint8_t *v = tlvs + p + 3U;
				if (t == TLV_MAP_OPERATING_CHANNEL_RPT && l >= 10U) {
					const uint8_t *ruid = v;
					uint8_t nop = v[6];
					if (nop >= 1U && (size_t)(7U + nop * 2U + 1U) <= l) {
						uint8_t opcls = v[7];
						uint8_t ch = v[8];
						uint8_t txp = v[7U + nop * 2U];
						uint8_t rband = (opcls >= 131U) ? 2U : ((opcls >= 115U || ch > 14U) ? 1U : 0U);
						uint16_t max_bw = 0U;
						for (uint8_t oi = 0; oi < nop; oi++) {
							uint16_t bw = opclass_to_bw_mhz(v[7U + oi * 2U]);
							if (bw > max_bw)
								max_bw = bw;
						}
						peer_learn_radio(op_peer, ruid, rband, true);
						for (uint8_t r = 0; r < op_peer->radio_count; r++) {
							if (memcmp(op_peer->radios[r].ruid, ruid, 6) == 0) {
								op_peer->radios[r].channel = ch;
								if (txp > 0U && txp <= 35U)
									op_peer->radios[r].txpower = txp;
								if (max_bw > 0U)
									op_peer->radios[r].bw_mhz = max_bw;
								break;
							}
						}
					}
				}
				p += 3U + l;
			}
		}
		send_1905_ack(ctx, rx_ifindex, src_mac, mid);
	} else if (mtype == CMDU_AP_METRICS_QUERY && ctx->enabled) {
		uint8_t q_bssids[I1905_MAX_PEER_BSSIDS][6];
		uint8_t n_q = 0U;
		size_t p = 0;
		while (p + 3U <= tlvs_len) {
			uint8_t t = tlvs[p];
			uint16_t l = rd_be16(tlvs + p + 1U);
			if (t == TLV_END_OF_MESSAGE || p + 3U + l > tlvs_len)
				break;
			const uint8_t *v = tlvs + p + 3U;
			if (t == TLV_MAP_AP_METRIC_QUERY && l >= 1U) {
				uint8_t nb = v[0];
				for (uint8_t bi = 0; bi < nb && (size_t)(1U + (bi + 1U) * 6U) <= l &&
				     n_q < I1905_MAX_PEER_BSSIDS; bi++) {
					memcpy(q_bssids[n_q++], v + 1U + (size_t)bi * 6U, 6U);
				}
			}
			p += 3U + l;
		}
		(void)agent_send_ap_metrics_response(ctx, peer, rx_ifindex, src_mac, mid,
						     q_bssids, n_q);
	} else if (mtype == CMDU_AP_METRICS_RESPONSE ||
		   mtype == CMDU_ASSOC_STA_LINK_METRICS_RSP) {
		if (peer) {
			size_t p = 0;
			while (p + 3U <= tlvs_len) {
				uint8_t t = tlvs[p];
				uint16_t l = rd_be16(tlvs + p + 1U);
				if (t == TLV_END_OF_MESSAGE || p + 3U + l > tlvs_len)
					break;
				const uint8_t *v = tlvs + p + 3U;
				if (t == TLV_MAP_AP_METRICS && l >= 9U) {
					uint8_t util = (uint8_t)(((uint16_t)v[6] * 100U) / 255U);
					uint16_t acnt = rd_be16(v + 7U);
					/* TP-Link EasyMesh emits Number of STAs in little-endian (e.g. 03 00 -> 3) */
					if ((peer->is_tplink_ez && v[7] <= 128U && v[8] == 0U) ||
					    (acnt > 255U && (acnt & 0x00FFU) == 0U && v[7] <= 128U))
						acnt = (uint16_t)v[7] | ((uint16_t)v[8] << 8);
					for (uint8_t b = 0; b < peer->bssid_count && b < I1905_MAX_PEER_BSSIDS; b++) {
						if (memcmp(peer->bss_detail[b].bssid, v, 6U) == 0) {
							peer->bss_detail[b].chan_util_pct = util;
							peer->bss_detail[b].assoc_cnt = acnt;
							break;
						}
					}
				}
				p += 3U + l;
			}
		}
		parse_sta_link_metrics_tlvs(peer, tlvs, tlvs_len);
		send_1905_ack(ctx, rx_ifindex, src_mac, mid);
	} else if (mtype == CMDU_LINK_METRIC_RESPONSE && peer) {
		size_t p = 0;
		while (p + 3U <= tlvs_len) {
			uint8_t t = tlvs[p];
			uint16_t l = rd_be16(tlvs + p + 1U);
			if (t == TLV_END_OF_MESSAGE || p + 3U + l > tlvs_len)
				break;
			const uint8_t *v = tlvs + p + 3U;
			if (t == TLV_TX_LINK_METRIC && l >= 41U) {
				for (size_t q = 12U; q + 29U <= l; q += 29U) {
					const uint8_t *lif = v + q;
					uint16_t phy = rd_be16(v + q + 27U);
					if (phy >= 10U && phy <= 10000U) {
						for (uint8_t e = 0; e < peer->eth_if_count; e++) {
							if (memcmp(peer->eth_ifs[e].mac, lif, 6U) == 0) {
								peer->eth_ifs[e].speed_mbps = phy;
								break;
							}
						}
					}
				}
			}
			p += 3U + l;
		}
	} else if (mtype == CMDU_LINK_METRIC_QUERY && ctx->enabled) {
		uint8_t qtype = 0x02U; /* 0=TX, 1=RX, 2=both */
		size_t p = 0;
		while (p + 3U <= tlvs_len) {
			uint8_t t = tlvs[p];
			uint16_t l = rd_be16(tlvs + p + 1U);
			if (t == TLV_END_OF_MESSAGE || p + 3U + l > tlvs_len)
				break;
			if (t == TLV_LINK_METRIC_QUERY && l >= 2U) {
				const uint8_t *v = tlvs + p + 3U;
				if (v[0] == 0x01U && l >= 8U)
					qtype = v[7];
				else if (v[0] == 0x00U)
					qtype = v[1];
				break;
			}
			p += 3U + l;
		}
		const uint8_t *peer_al = peer ? peer->al_mac : src_mac;
		uint8_t rtlvs[256];
		size_t roff = 0;
		if (qtype == 0x00U || qtype == 0x02U) {
			uint8_t txm[41];
			memset(txm, 0, sizeof(txm));
			memcpy(txm + 0U, ctx->al_mac, 6);
			memcpy(txm + 6U, peer_al, 6);
			memcpy(txm + 12U, ctx->al_mac, 6);
			memcpy(txm + 18U, peer_al, 6);
			uint16_t link_mbps = (ctx->uplink_speed_mbps >= 10U && ctx->uplink_speed_mbps <= 10000U) ?
					     ctx->uplink_speed_mbps : 1000U;
			wr_be16(txm + 24U, 0x0001U);   /* IEEE 802.3ab Gigabit Ethernet */
			txm[26] = 0x00U;               /* BridgeFlag = 0 */
			wr_be32(txm + 27U, 0U);        /* PacketErrors */
			wr_be32(txm + 31U, 1U);        /* TransmittedPackets */
			wr_be16(txm + 35U, link_mbps); /* MACThroughputCapacity (Mbps) */
			wr_be16(txm + 37U, 100U);      /* LinkAvailability (%) */
			wr_be16(txm + 39U, link_mbps); /* PHYRate (Mbps) */
			(void)tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_TX_LINK_METRIC, txm, sizeof(txm));
		}
		if (qtype == 0x01U || qtype == 0x02U) {
			uint8_t rxm[35];
			memset(rxm, 0, sizeof(rxm));
			memcpy(rxm + 0U, ctx->al_mac, 6);
			memcpy(rxm + 6U, peer_al, 6);
			memcpy(rxm + 12U, ctx->al_mac, 6);
			memcpy(rxm + 18U, peer_al, 6);
			wr_be16(rxm + 24U, 0x0001U); /* IEEE 802.3ab Gigabit Ethernet */
			wr_be32(rxm + 26U, 0U);      /* PacketErrors */
			wr_be32(rxm + 30U, 1U);      /* PacketsReceived */
			rxm[34] = 0xFFU;             /* RSSI N/A for wired Ethernet */
			(void)tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_RX_LINK_METRIC, rxm, sizeof(rxm));
		}
		(void)send_cmdu_peer_auto(ctx, peer, rx_ifindex, src_mac,
					  CMDU_LINK_METRIC_RESPONSE, mid,
					  rtlvs, sizeof(rtlvs), roff);
	} else if (mtype == CMDU_AP_CAP_QUERY && ctx->enabled) {
		/*
		 * E6-031..038: Complete WFA Multi-AP R1-R3 AP Capability Report (0x8002):
		 * TLV 0xA1 + per-radio 0x85/0x86/0x87/0x88 + 0xA5 + 0xB3 + 0xB4 + 0xD4.
		 */
		uint8_t rtlvs[768], scan_cap[64], inv[160];
		size_t roff = 0, sc_off = 1U, ioff = 0;
		uint8_t ap_cap = 0xC0U; /* Unassoc STA metrics + Agent RCPI steering */
		uint8_t rcnt = ctx->local_radio_count;
		struct i1905_local_radio fb_radios[2];
		const struct i1905_local_radio *rlist = ctx->local_radios;

		if (rcnt == 0U) {
			memset(fb_radios, 0, sizeof(fb_radios));
			for (uint8_t r = 0; r < 2U; r++) {
				memcpy(fb_radios[r].ruid, ctx->al_mac, 6U);
				fb_radios[r].ruid[5] = (uint8_t)(fb_radios[r].ruid[5] + r);
				fb_radios[r].band = r;
				fb_radios[r].channel = (r == 0U) ? 6U : 36U;
				fb_radios[r].opclass = (r == 0U) ? 81U : 128U;
				fb_radios[r].txpower = 23U;
				fb_radios[r].wifi_gen = ctx->wifi5_compat ? 5U : 6U;
				fb_radios[r].bw_mhz = (r == 0U) ? 40U : 160U;
			}
			rlist = fb_radios;
			rcnt = 2U;
		}

		(void)tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_MAP_AP_CAPABILITY, &ap_cap, 1U);
		scan_cap[0] = rcnt;
		for (uint8_t r = 0; r < rcnt && r < I1905_MAX_RADIOS; r++) {
			const struct i1905_local_radio *lr = &rlist[r];
			uint8_t opcls = lr->opclass ? lr->opclass :
					((lr->band == 2U) ? 131U : ((lr->band == 1U) ? 115U : 81U));
			uint8_t gen = lr->wifi_gen ? lr->wifi_gen : (ctx->wifi5_compat ? 5U : 6U);
			uint8_t bcap[11];
			memcpy(bcap, lr->ruid, 6U);
			bcap[6] = 4U;
			bcap[7] = 1U;
			bcap[8] = opcls;
			bcap[9] = lr->txpower ? lr->txpower : 23U;
			bcap[10] = 0U;
			(void)tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_MAP_AP_RADIO_BASIC_CAP, bcap, 11U);

			if (lr->band <= 1U) {
				uint8_t ht[7];
				memcpy(ht, lr->ruid, 6U);
				ht[6] = (lr->bw_mhz >= 40U || lr->band == 1U) ? 0x5EU : 0x5CU;
				(void)tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_MAP_AP_HT_CAP, ht, 7U);
			}
			if (lr->band == 1U && gen >= 5U) {
				uint8_t vht[12];
				memcpy(vht, lr->ruid, 6U);
				wr_be16(vht + 6U, 0xFFFAU);
				wr_be16(vht + 8U, 0xFFFAU);
				vht[10] = (lr->bw_mhz >= 160U) ? 0x53U : 0x52U;
				vht[11] = (lr->bw_mhz >= 160U) ? 0x90U : 0x80U;
				(void)tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_MAP_AP_VHT_CAP, vht, 12U);
			}
			if (gen >= 6U && !ctx->wifi5_compat) {
				uint8_t he[17];
				bool is160 = (lr->band >= 1U && lr->bw_mhz >= 160U);
				uint8_t mlen = is160 ? 8U : 4U;
				memcpy(he, lr->ruid, 6U);
				he[6] = mlen;
				for (uint8_t mi = 0; mi < mlen; mi += 2U)
					wr_be16(he + 7U + mi, 0xFFFAU);
				he[7U + mlen] = is160 ? 0x25U : 0x24U;
				he[8U + mlen] = is160 ? 0xD0U : 0x90U;
				(void)tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_MAP_AP_HE_CAP,
					      he, (uint16_t)(9U + mlen));
			}
			if (sc_off + 14U <= sizeof(scan_cap)) {
				memcpy(scan_cap + sc_off, lr->ruid, 6U); sc_off += 6U;
				scan_cap[sc_off++] = 0x00U;
				wr_be32(scan_cap + sc_off, 0U); sc_off += 4U;
				scan_cap[sc_off++] = 1U;
				scan_cap[sc_off++] = opcls;
				scan_cap[sc_off++] = 0U;
			}
		}

		uint8_t p2cap[4] = { 0x00U, 0x00U, 0x00U, 0x02U };
		(void)tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_MAP_CHANNEL_SCAN_CAP, scan_cap, (uint16_t)sc_off);
		(void)tlv_put_map_profile_peer(ctx, peer, rtlvs, sizeof(rtlvs), &roff);
		(void)tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_MAP_PROFILE2_AP_CAP, p2cap, 4U);

		/* WFA Multi-AP R3 §17.2.76 Device Inventory TLV (0xD4) */
		char sn_s[20];
		const char *sw_s = "ZWRT-3.0.0";
		const char *ee_s = "OpenWrt-25.12";
		const char *chip_s = ctx->model[0] ? ctx->model : "ZX279132";
		snprintf(sn_s, sizeof(sn_s), "%02X%02X%02X%02X%02X%02X",
			 ctx->al_mac[0], ctx->al_mac[1], ctx->al_mac[2],
			 ctx->al_mac[3], ctx->al_mac[4], ctx->al_mac[5]);
		uint8_t l_sn = (uint8_t)strlen(sn_s), l_sw = (uint8_t)strlen(sw_s);
		uint8_t l_ee = (uint8_t)strlen(ee_s), l_ch = (uint8_t)strlen(chip_s);
		inv[ioff++] = l_sn; memcpy(inv + ioff, sn_s, l_sn); ioff += l_sn;
		inv[ioff++] = l_sw; memcpy(inv + ioff, sw_s, l_sw); ioff += l_sw;
		inv[ioff++] = l_ee; memcpy(inv + ioff, ee_s, l_ee); ioff += l_ee;
		size_t inv_rcnt_pos = ioff++;
		uint8_t inv_rcnt = 0U;
		for (uint8_t r = 0; r < rcnt && r < I1905_MAX_RADIOS && ioff + 7U + l_ch <= sizeof(inv); r++) {
			memcpy(inv + ioff, rlist[r].ruid, 6U); ioff += 6U;
			inv[ioff++] = l_ch; memcpy(inv + ioff, chip_s, l_ch); ioff += l_ch;
			inv_rcnt++;
		}
		inv[inv_rcnt_pos] = inv_rcnt;
		(void)tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_MAP_DEVICE_INVENTORY, inv, (uint16_t)ioff);

		ctx->cap_rpt_tx++;
		(void)send_cmdu_peer_auto(ctx, peer, rx_ifindex, src_mac,
					  CMDU_AP_CAP_REPORT, mid,
					  rtlvs, sizeof(rtlvs), roff);
	} else if (mtype == CMDU_AP_CAP_REPORT) {
		ctx->cap_rpt_rx++;
		if (peer) {
			size_t p = 0;
			peer->cap_reported = true;
			while (p + 3U <= tlvs_len) {
				uint8_t t = tlvs[p];
				uint16_t l = rd_be16(tlvs + p + 1U);
				if (t == TLV_END_OF_MESSAGE || p + 3U + l > tlvs_len)
					break;
				const uint8_t *v = tlvs + p + 3U;
				if (t == TLV_MAP_AP_RADIO_BASIC_CAP && l >= 9U) {
					const uint8_t *ruid = v;
					uint8_t nop = v[7];
					uint8_t rband = (v[8] >= 131U) ? 2U : ((v[8] >= 115U) ? 1U : 0U);
					uint16_t max_bw = 20U;
					size_t q = 8U;
					for (uint8_t oi = 0; oi < nop && q + 3U <= l; oi++) {
						uint8_t opcls = v[q];
						uint8_t nst = v[q + 2U];
						if (q + 3U + nst > l)
							break;
						if (opcls >= 131U)
							rband = 2U;
						else if (opcls >= 115U && rband < 1U)
							rband = 1U;
						uint16_t bw = opclass_to_bw_mhz(opcls);
						if (bw > max_bw)
							max_bw = bw;
						q += 3U + nst;
					}
					peer_learn_radio(peer, ruid, rband, true);
					for (uint8_t r = 0; r < peer->radio_count; r++) {
						if (memcmp(peer->radios[r].ruid, ruid, 6U) == 0) {
							if (peer->radios[r].bw_mhz == 0U || max_bw > peer->radios[r].bw_mhz)
								peer->radios[r].bw_mhz = max_bw;
							break;
						}
					}
				} else if (t == TLV_MAP_AP_HT_CAP && l >= 7U) {
					for (uint8_t r = 0; r < peer->radio_count; r++) {
						if (memcmp(peer->radios[r].ruid, v, 6U) == 0) {
							if (peer->radios[r].wifi_gen < 4U)
								peer->radios[r].wifi_gen = 4U;
							if ((v[6] & 0x02U) && peer->radios[r].bw_mhz < 40U)
								peer->radios[r].bw_mhz = 40U;
							break;
						}
					}
				} else if (t == TLV_MAP_AP_VHT_CAP && l >= 12U) {
					uint16_t vbw = (v[11] & 0x30U) ? 160U : 80U;
					for (uint8_t r = 0; r < peer->radio_count; r++) {
						if (memcmp(peer->radios[r].ruid, v, 6U) == 0) {
							if (peer->radios[r].wifi_gen < 5U)
								peer->radios[r].wifi_gen = 5U;
							if (vbw > peer->radios[r].bw_mhz)
								peer->radios[r].bw_mhz = vbw;
							break;
						}
					}
				} else if (t == TLV_MAP_AP_HE_CAP && l >= 9U) {
					uint8_t mcs_len = v[6];
					uint16_t hbw = 0U;
					if (7U + (size_t)mcs_len + 2U <= l) {
						uint8_t f1 = v[7U + mcs_len + 1U];
						if ((f1 & 0xC0U) != 0U || mcs_len >= 8U)
							hbw = 160U;
						else if (peer->radio_count > 0)
							hbw = 80U;
					}
					for (uint8_t r = 0; r < peer->radio_count; r++) {
						if (memcmp(peer->radios[r].ruid, v, 6U) == 0) {
							if (peer->radios[r].wifi_gen < 6U)
								peer->radios[r].wifi_gen = 6U;
							if (peer->radios[r].band > 0U && hbw > peer->radios[r].bw_mhz)
								peer->radios[r].bw_mhz = hbw;
							break;
						}
					}
				} else if (t == TLV_MAP_AP_WIFI7_EHT_CAP && l >= 39U) {
					for (uint8_t r = 0; r < peer->radio_count; r++) {
						if (memmem(v, l, peer->radios[r].ruid, 6U) != NULL)
							peer->radios[r].wifi_gen = 7U;
					}
				} else if (t == TLV_MAP_PROFILE2_AP_CAP && l >= 4U) {
					if (peer->map_profile < 2U)
						peer->map_profile = 2U;
				} else if (t == TLV_MAP_DEVICE_INVENTORY && l >= 3U) {
					/* TLV 0xD4: [0]=sn_len | sn | sw_len | sw_ver | exec_len | exec_env ... */
					size_t q = 0;
					uint8_t sn_len = v[q++];
					if (q + sn_len + 1U <= l) {
						q += sn_len;
						uint8_t sw_len = v[q++];
						if (sw_len > 0U && q + sw_len <= l)
							sanitize_utf8_str(v + q, sw_len, peer->fw_ver, sizeof(peer->fw_ver));
					}
				}
				p += 3U + l;
			}
		}
		send_1905_ack(ctx, rx_ifindex, src_mac, mid);
		/* Controller follow-up: refresh Policy with real RUIDs, query Chan Pref (0x8004) & bSTA Cap (0x8027) */
		if (ctx->is_controller && ctx->enabled && peer && !peer->is_tplink_ez) {
			if (!peer->chan_pref_queried) {
				uint8_t etlvs[32];
				peer->chan_pref_queried = true;
				(void)i1905_send_policy_config(ctx, peer->al_mac);
				(void)send_cmdu_peer_auto(ctx, peer, rx_ifindex, peer->src_mac,
							  CMDU_CHAN_PREF_QUERY, alloc_mid(ctx),
							  etlvs, sizeof(etlvs), 0U);
			}
			if (peer->map_profile >= 2U && !peer->bh_cap_queried) {
				uint8_t btlvs[32];
				peer->bh_cap_queried = true;
				(void)send_cmdu_peer_auto(ctx, peer, rx_ifindex, peer->src_mac,
							  CMDU_BH_STA_CAP_QUERY, alloc_mid(ctx),
							  btlvs, sizeof(btlvs), 0U);
			}
		}
	} else if (mtype == CMDU_CHAN_PREF_QUERY && !ctx->is_controller && ctx->enabled) {
		uint8_t rtlvs[160];
		size_t roff = 0;
		uint8_t rcnt = ctx->local_radio_count;
		if (rcnt == 0U) {
			for (uint8_t r = 0; r < 2U; r++) {
				uint8_t cp[10], ror[7];
				memcpy(cp, ctx->al_mac, 6U); cp[5] = (uint8_t)(cp[5] + r);
				cp[6] = 1U; cp[7] = (r == 0U) ? 81U : 115U; cp[8] = 0U; cp[9] = 0xE0U;
				memcpy(ror, cp, 6U); ror[6] = 0U;
				(void)tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_MAP_CHANNEL_PREFERENCE, cp, 10U);
				(void)tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_MAP_RADIO_OP_RESTRICTION, ror, 7U);
			}
		} else {
			for (uint8_t r = 0; r < rcnt && r < I1905_MAX_RADIOS; r++) {
				const struct i1905_local_radio *lr = &ctx->local_radios[r];
				uint8_t cp[10], ror[7];
				memcpy(cp, lr->ruid, 6U);
				cp[6] = 1U;
				cp[7] = lr->opclass ? lr->opclass : ((lr->band == 2U) ? 131U : ((lr->band == 1U) ? 115U : 81U));
				cp[8] = 0U;   /* All channels in opclass operable */
				cp[9] = 0xE0U; /* Preference = 14 */
				memcpy(ror, lr->ruid, 6U); ror[6] = 0U;
				(void)tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_MAP_CHANNEL_PREFERENCE, cp, 10U);
				(void)tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_MAP_RADIO_OP_RESTRICTION, ror, 7U);
			}
		}
		ctx->chan_pref_tx++;
		if (send_cmdu_peer_auto(ctx, peer, rx_ifindex, src_mac,
					CMDU_CHAN_PREF_REPORT, mid,
					rtlvs, sizeof(rtlvs), roff) == 0)
			queue_reliable_cmdu(ctx, peer, rx_ifindex, src_mac,
					    CMDU_CHAN_PREF_REPORT, mid, rtlvs, roff);
	} else if (mtype == CMDU_CHAN_PREF_REPORT) {
		if (peer) {
			size_t p = 0;
			while (p + 3U <= tlvs_len) {
				uint8_t t = tlvs[p];
				uint16_t l = rd_be16(tlvs + p + 1U);
				if (t == TLV_END_OF_MESSAGE || p + 3U + l > tlvs_len)
					break;
				const uint8_t *v = tlvs + p + 3U;
				if (t == TLV_MAP_CHANNEL_PREFERENCE && l >= 8U && v[6] >= 1U) {
					uint8_t opcls = v[7];
					uint8_t rband = (opcls >= 131U) ? 2U : ((opcls >= 115U) ? 1U : 0U);
					peer_learn_radio(peer, v, rband, true);
				}
				p += 3U + l;
			}
		}
		send_1905_ack(ctx, rx_ifindex, src_mac, mid);
	} else if (mtype == CMDU_CLIENT_CAP_QUERY && ctx->enabled) {
		uint8_t cinfo[12] = { 0 };
		bool has_ci = false;
		size_t p = 0;
		while (p + 3U <= tlvs_len) {
			uint8_t t = tlvs[p];
			uint16_t l = rd_be16(tlvs + p + 1U);
			if (t == TLV_END_OF_MESSAGE || p + 3U + l > tlvs_len)
				break;
			if (t == TLV_MAP_CLIENT_INFO && l == 12U) {
				memcpy(cinfo, tlvs + p + 3U, 12U);
				has_ci = true;
				break;
			}
			p += 3U + l;
		}
		if (has_ci) {
			const struct i1905_local_sta *found_sta = NULL;
			for (uint8_t s = 0; s < ctx->local_sta_count; s++) {
				if (memcmp(ctx->local_stas[s].mac, cinfo + 6U, 6U) == 0 &&
				    (is_zero_mac(cinfo) || memcmp(ctx->local_stas[s].bssid, cinfo, 6U) == 0)) {
					found_sta = &ctx->local_stas[s];
					break;
				}
			}
			uint8_t rtlvs[256];
			size_t roff = 0;
			(void)tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_MAP_CLIENT_INFO, cinfo, 12U);
			if (found_sta) {
				/* Synthesize WFA §17.2.19 (Re)AssocReq body reflecting real STA Wi-Fi gen & 11k/11v */
				uint8_t rpt[128];
				size_t io = 0;
				uint8_t gen = found_sta->wifi_gen ? found_sta->wifi_gen : 6U;
				rpt[io++] = 0x00U; /* Result Code = Success */
				rpt[io++] = 0x31U; rpt[io++] = 0x14U; /* Capab Info LE */
				rpt[io++] = 0x0AU; rpt[io++] = 0x00U; /* Listen Interval LE */
				rpt[io++] = 0U;    rpt[io++] = 0U;    /* Empty SSID IE */
				if (found_sta->kv_flags & 0x01U) {
					rpt[io++] = 70U; rpt[io++] = 5U;
					rpt[io++] = 0x72U; rpt[io++] = 0U; rpt[io++] = 0U; rpt[io++] = 0U; rpt[io++] = 0U;
				}
				if (found_sta->kv_flags & 0x02U) {
					rpt[io++] = 127U; rpt[io++] = 3U;
					rpt[io++] = 0U; rpt[io++] = 0U; rpt[io++] = 0x08U; /* BSS Transition */
				}
				if (gen >= 4U) {
					rpt[io++] = 45U; rpt[io++] = 26U;
					memset(rpt + io, 0, 26U);
					rpt[io] = 0x6FU; rpt[io + 3U] = 0xFFU; rpt[io + 4U] = 0xFFU;
					io += 26U;
				}
				if (gen >= 5U) {
					rpt[io++] = 191U; rpt[io++] = 12U;
					memset(rpt + io, 0, 12U);
					rpt[io + 4U] = 0xFAU; rpt[io + 5U] = 0xFFU;
					io += 12U;
				}
				if (gen >= 6U) {
					rpt[io++] = 255U; rpt[io++] = 22U; rpt[io++] = 35U;
					memset(rpt + io, 0, 21U); io += 21U;
				}
				if (gen >= 7U) {
					rpt[io++] = 255U; rpt[io++] = 10U; rpt[io++] = 108U;
					memset(rpt + io, 0, 9U); io += 9U;
				}
				(void)tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_MAP_CLIENT_CAP_REPORT, rpt, (uint16_t)io);
			} else {
				uint8_t fail_res = 0x01U;
				uint8_t err_tlv[7];
				err_tlv[0] = 0x02U; /* STA not associated */
				memcpy(err_tlv + 1U, cinfo + 6U, 6U);
				(void)tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_MAP_CLIENT_CAP_REPORT, &fail_res, 1U);
				(void)tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_MAP_ERROR_CODE, err_tlv, 7U);
			}
			(void)send_cmdu_peer_auto(ctx, peer, rx_ifindex, src_mac,
						  CMDU_CLIENT_CAP_REPORT, mid,
						  rtlvs, sizeof(rtlvs), roff);
		}
	} else if (mtype == CMDU_CLIENT_CAP_REPORT) {
		if (peer) {
			uint8_t c_bssid[6] = { 0 }, c_sta[6] = { 0 };
			bool has_cinfo = false;
			uint8_t cap_res = 0U, gen = 0U, kv = 0U;
			const uint8_t *ies = NULL;
			size_t ies_len = 0, p = 0;

			while (p + 3U <= tlvs_len) {
				uint8_t t = tlvs[p];
				uint16_t l = rd_be16(tlvs + p + 1U);
				if (t == TLV_END_OF_MESSAGE || p + 3U + l > tlvs_len)
					break;
				const uint8_t *v = tlvs + p + 3U;
				if (t == TLV_MAP_CLIENT_INFO && l == 12U) {
					memcpy(c_bssid, v, 6U);
					memcpy(c_sta, v + 6U, 6U);
					has_cinfo = true;
				} else if (t == TLV_MAP_ERROR_CODE && l >= 1U) {
					cap_res = v[0];
				} else if (t == TLV_MAP_CLIENT_CAP_REPORT && l > 0U) {
					ies = v;
					ies_len = l;
				}
				p += 3U + l;
			}
			if (has_cinfo) {
				if (cap_res == 0U && ies && ies_len >= 2U) {
					const uint8_t *body_ies = ies;
					size_t body_len = ies_len;
					if (ies[0] == 0x00U && ies_len >= 6U) {
						body_ies = ies + 1U;
						body_len = ies_len - 1U;
					} else if (ies[0] == 0x01U && ies_len <= 2U) {
						body_ies = NULL;
						body_len = 0U;
					}
					if (body_ies && body_len >= 2U)
						parse_client_cap_ies(body_ies, body_len, &gen, &kv);
				}
				if (gen == 0U)
					gen = 1U;
				for (uint8_t s = 0; s < peer->sta_count; s++) {
					if (memcmp(peer->sta_macs[s], c_sta, 6U) == 0) {
						peer->sta_wifi_gen[s] = gen;
						peer->sta_11kv[s] = kv;
						if (is_zero_mac(peer->sta_bssid[s]) && !is_zero_mac(c_bssid)) {
							memcpy(peer->sta_bssid[s], c_bssid, 6U);
							peer->sta_band[s] = peer_resolve_bssid_band(peer, c_bssid);
						}
						break;
					}
				}
			}
		}
		send_1905_ack(ctx, rx_ifindex, src_mac, mid);
	} else if (mtype == CMDU_ASSOC_STA_LINK_METRICS_QRY && ctx->enabled) {
		uint8_t qsta[6] = { 0 };
		bool has_qsta = false;
		size_t p = 0;
		while (p + 3U <= tlvs_len) {
			uint8_t t = tlvs[p];
			uint16_t l = rd_be16(tlvs + p + 1U);
			if (t == TLV_END_OF_MESSAGE || p + 3U + l > tlvs_len)
				break;
			if (t == TLV_MAP_ASSOC_STA_LINK_METRICS_QRY && l == 6U) {
				memcpy(qsta, tlvs + p + 3U, 6U);
				has_qsta = true;
				break;
			}
			p += 3U + l;
		}
		if (has_qsta) {
			const struct i1905_local_sta *ls = NULL;
			for (uint8_t s = 0; s < ctx->local_sta_count; s++) {
				if (memcmp(ctx->local_stas[s].mac, qsta, 6U) == 0) {
					ls = &ctx->local_stas[s];
					break;
				}
			}
			uint8_t rtlvs[128];
			size_t roff = 0;
			if (ls) {
				uint8_t slm[26], eslm[29];
				uint32_t dl_kbps = (uint32_t)ls->tx_mbps * 1000U;
				uint32_t ul_kbps = (uint32_t)ls->rx_mbps * 1000U;
				memcpy(slm, ls->mac, 6U); slm[6] = 1U;
				memcpy(slm + 7U, ls->bssid, 6U);
				wr_be32(slm + 13U, 1000U);
				wr_be32(slm + 17U, dl_kbps);
				wr_be32(slm + 21U, ul_kbps);
				slm[25] = rssi_dbm_to_rcpi(ls->rssi);
				(void)tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_MAP_ASSOC_STA_LINK_METRICS, slm, 26U);
				memset(eslm, 0, sizeof(eslm));
				memcpy(eslm, ls->mac, 6U); eslm[6] = 1U;
				memcpy(eslm + 7U, ls->bssid, 6U);
				wr_be32(eslm + 13U, dl_kbps);
				wr_be32(eslm + 17U, ul_kbps);
				(void)tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_MAP_ASSOC_STA_EXT_LINK_METRICS, eslm, 29U);
			} else {
				uint8_t empty_slm[7], err_tlv[7];
				memcpy(empty_slm, qsta, 6U); empty_slm[6] = 0U;
				err_tlv[0] = 0x02U; memcpy(err_tlv + 1U, qsta, 6U);
				(void)tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_MAP_ASSOC_STA_LINK_METRICS, empty_slm, 7U);
				(void)tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_MAP_ERROR_CODE, err_tlv, 7U);
			}
			(void)send_cmdu_peer_auto(ctx, peer, rx_ifindex, src_mac,
						  CMDU_ASSOC_STA_LINK_METRICS_RSP, mid,
						  rtlvs, sizeof(rtlvs), roff);
		}
	} else if (mtype == CMDU_UNASSOC_STA_LINK_METRICS_QRY && ctx->enabled) {
		uint8_t opcls = 81U, rtlvs[32], rsp[2];
		size_t roff = 0, p = 0;
		send_1905_ack(ctx, rx_ifindex, src_mac, mid);
		while (p + 3U <= tlvs_len) {
			uint8_t t = tlvs[p];
			uint16_t l = rd_be16(tlvs + p + 1U);
			if (t == TLV_END_OF_MESSAGE || p + 3U + l > tlvs_len)
				break;
			if (t == TLV_MAP_UNASSOC_STA_LINK_METRICS_QRY && l >= 2U)
				opcls = tlvs[p + 3U];
			p += 3U + l;
		}
		rsp[0] = opcls; rsp[1] = 0U;
		if (tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_MAP_UNASSOC_STA_LINK_METRICS_RSP, rsp, 2U))
			(void)send_cmdu_peer_auto(ctx, peer, rx_ifindex, src_mac,
						  CMDU_UNASSOC_STA_LINK_METRICS_RSP, alloc_mid(ctx),
						  rtlvs, sizeof(rtlvs), roff);
	} else if (mtype == CMDU_BEACON_METRICS_QUERY && ctx->enabled) {
		uint8_t qsta[6] = { 0 }, rtlvs[32], rsp[8];
		size_t roff = 0, p = 0;
		send_1905_ack(ctx, rx_ifindex, src_mac, mid);
		while (p + 3U <= tlvs_len) {
			uint8_t t = tlvs[p];
			uint16_t l = rd_be16(tlvs + p + 1U);
			if (t == TLV_END_OF_MESSAGE || p + 3U + l > tlvs_len)
				break;
			if (t == TLV_MAP_BEACON_METRICS_QUERY && l >= 6U)
				memcpy(qsta, tlvs + p + 3U, 6U);
			p += 3U + l;
		}
		memcpy(rsp, qsta, 6U); rsp[6] = 0U; rsp[7] = 0U;
		if (tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_MAP_BEACON_METRICS_RESPONSE, rsp, 8U))
			(void)send_cmdu_peer_auto(ctx, peer, rx_ifindex, src_mac,
						  CMDU_BEACON_METRICS_RESPONSE, alloc_mid(ctx),
						  rtlvs, sizeof(rtlvs), roff);
	} else if (mtype == CMDU_1905_ACK) {
		ack_reliable_cmdu(ctx, mid);
		if (mid != 0U && mid == ctx->last_policy_mid)
			ctx->policy_ack_cnt++;
		if (mid != 0U && mid == ctx->last_steer_mid)
			ctx->steer_ack_cnt++;
		char abuf[80];
		snprintf(abuf, sizeof(abuf), "RX 1905 ACK mid=0x%04x (policy_ack=%u steer_ack=%u)",
			 (unsigned int)mid, ctx->policy_ack_cnt, ctx->steer_ack_cnt);
		emit_diag_event(ctx, now_mono, src_mac, rx_ifname, "rx_1905_ack", abuf);
	} else if (mtype == CMDU_CLIENT_STEERING_BTM_REPORT) {
		size_t p = 0;
		while (p + 3U <= tlvs_len) {
			uint8_t t = tlvs[p];
			uint16_t l = rd_be16(tlvs + p + 1U);
			if (t == TLV_END_OF_MESSAGE || p + 3U + l > tlvs_len)
				break;
			const uint8_t *v = tlvs + p + 3U;
			if (t == TLV_MAP_STEERING_BTM_REPORT && l >= 13U) {
				uint8_t status = v[12];
				if (status == 0U)
					ctx->btm_report_ok++;
				else
					ctx->btm_report_reject++;
				if (ctx->ev_cb) {
					char sta_s[18], bss_s[18], jbuf[128];
					mac_to_colon(v, bss_s);
					mac_to_colon(v + 6U, sta_s);
					snprintf(jbuf, sizeof(jbuf),
						 "{\"sta\":\"%s\",\"bssid\":\"%s\",\"status\":%u}",
						 sta_s, bss_s, (unsigned int)status);
					ctx->ev_cb(ctx->cb_priv, "btm_report", src_mac, rx_ifname, jbuf);
				}
			}
			p += 3U + l;
		}
		send_1905_ack(ctx, rx_ifindex, src_mac, mid);
	} else if (mtype == CMDU_MULTIAP_POLICY_CFG_REQ) {
		send_1905_ack(ctx, rx_ifindex, src_mac, mid);
		if (!ctx->is_controller && ctx->enabled) {
			size_t p = 0;
			bool pol_changed = false;
			memcpy(ctx->ctrl_src_mac, src_mac, 6U);
			ctx->ctrl_ifindex = rx_ifindex;
			if (peer)
				memcpy(ctx->ctrl_al_mac, peer->al_mac, 6U);
			while (p + 3U <= tlvs_len) {
				uint8_t t = tlvs[p];
				uint16_t l = rd_be16(tlvs + p + 1U);
				if (t == TLV_END_OF_MESSAGE || p + 3U + l > tlvs_len)
					break;
				const uint8_t *v = tlvs + p + 3U;
				if (t == TLV_MAP_METRIC_REPORTING_POLICY && l >= 2U) {
					ctx->agent_metric_interval_sec = v[0];
					if (v[1] >= 1U && l >= 12U) {
						ctx->agent_metric_sta_traffic = (v[11] & 0x80U) != 0U;
						ctx->agent_metric_sta_link = (v[11] & 0x40U) != 0U;
					}
				} else if (t == TLV_MAP_STEERING_POLICY && l >= 3U) {
					size_t q = 0;
					uint8_t dis1 = v[q++];
					if (q + (size_t)dis1 * 6U + 1U <= l) {
						q += (size_t)dis1 * 6U;
						uint8_t dis2 = v[q++];
						if (q + (size_t)dis2 * 6U + 1U <= l) {
							q += (size_t)dis2 * 6U;
							uint8_t nr = v[q++];
							for (uint8_t ri = 0; ri < nr && q + 9U <= l; ri++, q += 9U) {
								int8_t rssi = (int8_t)((int)(v[q + 8U] / 2U) - 110);
								for (uint8_t lr = 0; lr < ctx->local_radio_count; lr++) {
									if (memcmp(ctx->local_radios[lr].ruid, v + q, 6U) == 0) {
										if (ctx->local_radios[lr].band == 0U)
											ctx->roam_rssi_2g = rssi;
										else
											ctx->roam_rssi_5g = rssi;
										pol_changed = true;
									}
								}
							}
						}
					}
				} else if (t == TLV_MAP_DEFAULT_8021Q_SETTINGS && l >= 2U) {
					uint16_t vid = rd_be16(v) & 0x0FFFU;
					if (vid != ctx->primary_vid) {
						ctx->primary_vid = vid;
						pol_changed = true;
					}
				}
				p += 3U + l;
			}
			if (pol_changed && ctx->ev_cb) {
				char jbuf[128];
				snprintf(jbuf, sizeof(jbuf),
					 "{\"roam_rssi_2g\":%d,\"roam_rssi_5g\":%d,\"primary_vid\":%u}",
					 (int)ctx->roam_rssi_2g, (int)ctx->roam_rssi_5g,
					 (unsigned int)ctx->primary_vid);
				ctx->ev_cb(ctx->cb_priv, "slave_policy_cfg", src_mac, rx_ifname, jbuf);
			}
		}
	} else if (mtype == CMDU_CLIENT_STEERING_REQ) {
		send_1905_ack(ctx, rx_ifindex, src_mac, mid);
		if (!ctx->is_controller && ctx->enabled) {
			size_t p = 0;
			memcpy(ctx->ctrl_src_mac, src_mac, 6U);
			ctx->ctrl_ifindex = rx_ifindex;
			while (p + 3U <= tlvs_len) {
				uint8_t t = tlvs[p];
				uint16_t l = rd_be16(tlvs + p + 1U);
				if (t == TLV_END_OF_MESSAGE || p + 3U + l > tlvs_len)
					break;
				const uint8_t *v = tlvs + p + 3U;
				if (t == TLV_MAP_STEERING_REQUEST && l >= 12U) {
					uint8_t req_mode = v[6];
					uint16_t disassoc_t = rd_be16(v + 9U);
					uint8_t nsta = v[11];
					size_t tpos = 12U + (size_t)nsta * 6U;
					const uint8_t *tbss = NULL;
					uint8_t topcls = 0U, tch = 0U;
					if (tpos < l) {
						uint8_t ntgt = v[tpos++];
						if (ntgt >= 1U && tpos + 8U <= l) {
							tbss = v + tpos;
							topcls = v[tpos + 6U];
							tch = v[tpos + 7U];
						}
					}
					if ((req_mode & 0x80U) == 0U) {
						uint8_t etlvs[32];
						(void)send_cmdu_peer_auto(ctx, peer, rx_ifindex, src_mac,
									  CMDU_STEERING_COMPLETED, alloc_mid(ctx),
									  etlvs, sizeof(etlvs), 0U);
					}
					if (ctx->ev_cb) {
						char bss_s[18], tbss_s[18] = "";
						mac_to_colon(v, bss_s);
						if (tbss)
							mac_to_colon(tbss, tbss_s);
						for (uint8_t si = 0; si < nsta && 12U + (size_t)(si + 1U) * 6U <= l; si++) {
							char sta_s[18], jbuf[224];
							mac_to_colon(v + 12U + (size_t)si * 6U, sta_s);
							snprintf(jbuf, sizeof(jbuf),
								 "{\"bssid\":\"%s\",\"sta\":\"%s\",\"target_bssid\":\"%s\","
								 "\"opclass\":%u,\"channel\":%u,\"disassoc_imminent\":%s,"
								 "\"abridged\":%s,\"disassoc_timer\":%u}",
								 bss_s, sta_s, tbss_s, (unsigned int)topcls,
								 (unsigned int)tch,
								 (req_mode & 0x40U) ? "true" : "false",
								 (req_mode & 0x20U) ? "true" : "false",
								 (unsigned int)disassoc_t);
							ctx->ev_cb(ctx->cb_priv, "slave_steer_req", src_mac, rx_ifname, jbuf);
						}
					}
				}
				p += 3U + l;
			}
		}
	} else if (mtype == CMDU_CLIENT_ASSOC_CTRL_REQ) {
		send_1905_ack(ctx, rx_ifindex, src_mac, mid);
		if (!ctx->is_controller && ctx->enabled && ctx->ev_cb) {
			size_t p = 0;
			while (p + 3U <= tlvs_len) {
				uint8_t t = tlvs[p];
				uint16_t l = rd_be16(tlvs + p + 1U);
				if (t == TLV_END_OF_MESSAGE || p + 3U + l > tlvs_len)
					break;
				const uint8_t *v = tlvs + p + 3U;
				if (t == TLV_MAP_CLIENT_ASSOC_CTRL_REQ && l >= 16U) {
					bool block = (v[6] == 0x00U || v[6] == 0x02U);
					uint16_t vsec = rd_be16(v + 7U);
					uint8_t nsta = v[9];
					char bss_s[18];
					mac_to_colon(v, bss_s);
					for (uint8_t si = 0; si < nsta && 10U + (size_t)(si + 1U) * 6U <= l; si++) {
						char sta_s[18], jbuf[160];
						mac_to_colon(v + 10U + (size_t)si * 6U, sta_s);
						snprintf(jbuf, sizeof(jbuf),
							 "{\"bssid\":\"%s\",\"sta\":\"%s\",\"block\":%s,\"validity_sec\":%u}",
							 bss_s, sta_s, block ? "true" : "false",
							 (unsigned int)vsec);
						ctx->ev_cb(ctx->cb_priv, "slave_assoc_ctrl", src_mac, rx_ifname, jbuf);
					}
				}
				p += 3U + l;
			}
		}
	} else if (mtype == CMDU_BACKHAUL_STEERING_REQ && !ctx->is_controller && ctx->enabled) {
		uint8_t rtlvs[64], rsp[13];
		size_t roff = 0, p = 0;
		bool has_req = false;
		send_1905_ack(ctx, rx_ifindex, src_mac, mid);
		while (p + 3U <= tlvs_len) {
			uint8_t t = tlvs[p];
			uint16_t l = rd_be16(tlvs + p + 1U);
			if (t == TLV_END_OF_MESSAGE || p + 3U + l > tlvs_len)
				break;
			const uint8_t *v = tlvs + p + 3U;
			if (t == TLV_MAP_BACKHAUL_STEERING_REQ && l >= 14U) {
				memcpy(rsp, v, 12U);
				rsp[12] = 0x00U; /* Success */
				has_req = true;
				if (ctx->ev_cb) {
					char bsta_s[18], tbss_s[18], jbuf[160];
					mac_to_colon(v, bsta_s);
					mac_to_colon(v + 6U, tbss_s);
					snprintf(jbuf, sizeof(jbuf),
						 "{\"bsta\":\"%s\",\"target_bssid\":\"%s\",\"opclass\":%u,\"channel\":%u}",
						 bsta_s, tbss_s, (unsigned int)v[12], (unsigned int)v[13]);
					ctx->ev_cb(ctx->cb_priv, "slave_bh_steer", src_mac, rx_ifname, jbuf);
				}
				break;
			}
			p += 3U + l;
		}
		if (has_req && tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_MAP_BACKHAUL_STEERING_RESP, rsp, 13U))
			(void)send_cmdu_peer_auto(ctx, peer, rx_ifindex, src_mac,
						  CMDU_BACKHAUL_STEERING_RESP, alloc_mid(ctx),
						  rtlvs, sizeof(rtlvs), roff);
	} else if (mtype == CMDU_CHANNEL_SCAN_REQ && !ctx->is_controller && ctx->enabled) {
		uint8_t rtlvs[128], ts_tlv[22], sr14[14];
		size_t roff = 0, p = 0;
		const char *iso_ts = "2026-12-14T00:00:00Z";
		uint8_t tslen = (uint8_t)strlen(iso_ts);
		send_1905_ack(ctx, rx_ifindex, src_mac, mid);
		ts_tlv[0] = tslen;
		memcpy(ts_tlv + 1U, iso_ts, tslen);
		(void)tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_MAP_TIMESTAMP, ts_tlv, (uint16_t)(1U + tslen));
		while (p + 3U <= tlvs_len) {
			uint8_t t = tlvs[p];
			uint16_t l = rd_be16(tlvs + p + 1U);
			if (t == TLV_END_OF_MESSAGE || p + 3U + l > tlvs_len)
				break;
			const uint8_t *v = tlvs + p + 3U;
			if (t == TLV_MAP_CHANNEL_SCAN_REQ && l >= 11U && v[1] >= 1U) {
				memset(sr14, 0, sizeof(sr14));
				memcpy(sr14, v + 2U, 6U);
				sr14[6] = (v[8] >= 1U) ? v[9] : 81U;
				sr14[7] = (l >= 12U && v[10] >= 1U) ? v[11] : 6U;
				sr14[8] = 0x00U; /* Scan Status = Success */
				(void)tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_MAP_CHANNEL_SCAN_RESULT, sr14, 14U);
				break;
			}
			p += 3U + l;
		}
		(void)send_cmdu_peer_auto(ctx, peer, rx_ifindex, src_mac,
					  CMDU_CHANNEL_SCAN_REPORT, alloc_mid(ctx),
					  rtlvs, sizeof(rtlvs), roff);
	} else if (mtype == CMDU_BH_STA_CAP_QUERY && ctx->enabled) {
		uint8_t rtlvs[128];
		size_t roff = 0;
		uint8_t rcnt = ctx->local_radio_count;
		if (rcnt == 0U) {
			for (uint8_t r = 0; r < 2U; r++) {
				uint8_t bc[13];
				bool has_bsta = (!is_zero_mac(ctx->bsta_mac) && ctx->bsta_band == r);
				memcpy(bc, ctx->al_mac, 6U); bc[5] = (uint8_t)(bc[5] + r);
				bc[6] = has_bsta ? 0x40U : 0x00U;
				if (has_bsta)
					memcpy(bc + 7U, ctx->bsta_mac, 6U);
				(void)tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_MAP_BH_STA_RADIO_CAP,
					      bc, has_bsta ? 13U : 7U);
			}
		} else {
			for (uint8_t r = 0; r < rcnt && r < I1905_MAX_RADIOS; r++) {
				const struct i1905_local_radio *lr = &ctx->local_radios[r];
				uint8_t bc[13];
				bool has_bsta = (!is_zero_mac(ctx->bsta_mac) && ctx->bsta_band == lr->band);
				memcpy(bc, lr->ruid, 6U);
				bc[6] = has_bsta ? 0x40U : 0x00U;
				if (has_bsta)
					memcpy(bc + 7U, ctx->bsta_mac, 6U);
				(void)tlv_put(rtlvs, sizeof(rtlvs), &roff, TLV_MAP_BH_STA_RADIO_CAP,
					      bc, has_bsta ? 13U : 7U);
			}
		}
		(void)send_cmdu_peer_auto(ctx, peer, rx_ifindex, src_mac,
					  CMDU_BH_STA_CAP_REPORT, mid,
					  rtlvs, sizeof(rtlvs), roff);
	} else if (mtype == CMDU_BH_STA_CAP_REPORT) {
		if (peer) {
			size_t p = 0;
			while (p + 3U <= tlvs_len) {
				uint8_t t = tlvs[p];
				uint16_t l = rd_be16(tlvs + p + 1U);
				if (t == TLV_END_OF_MESSAGE || p + 3U + l > tlvs_len)
					break;
				const uint8_t *v = tlvs + p + 3U;
				if (t == TLV_MAP_BH_STA_RADIO_CAP && l >= 13U && (v[6] & 0x40U)) {
					memcpy(peer->bsta_mac, v + 7U, 6U);
				}
				p += 3U + l;
			}
		}
		send_1905_ack(ctx, rx_ifindex, src_mac, mid);
	} else if (mtype == CMDU_COMBINED_INFRA_METRICS) {
		if (peer)
			parse_sta_link_metrics_tlvs(peer, tlvs, tlvs_len);
		send_1905_ack(ctx, rx_ifindex, src_mac, mid);
	} else if (mtype == CMDU_ERROR_RESPONSE) {
		ack_reliable_cmdu(ctx, mid);
		send_1905_ack(ctx, rx_ifindex, src_mac, mid);
	} else if (mtype == CMDU_STEERING_COMPLETED ||
		   mtype == CMDU_HIGHER_LAYER_DATA ||
		   mtype == CMDU_UNASSOC_STA_LINK_METRICS_RSP ||
		   mtype == CMDU_BEACON_METRICS_RESPONSE ||
		   mtype == CMDU_BACKHAUL_STEERING_RESP ||
		   mtype == CMDU_CHANNEL_SCAN_REPORT ||
		   mtype == CMDU_CAC_REQUEST ||
		   mtype == CMDU_CAC_TERMINATION ||
		   mtype == CMDU_CLIENT_DISASSOC_STATS ||
		   mtype == CMDU_SERVICE_PRIORITIZATION_REQ ||
		   mtype == CMDU_ASSOC_STATUS_NOTIFY ||
		   mtype == CMDU_TUNNELED ||
		   mtype == CMDU_QOS_MGMT_NOTIFY) {
		send_1905_ack(ctx, rx_ifindex, src_mac, mid);
	} else if (mtype == CMDU_VENDOR_SPECIFIC) {
		size_t p = 0;
		size_t sub6a_len = 0;
		unsigned int sub6a_cnt = 0;
		while (p + 3U <= tlvs_len) {
			uint8_t t = tlvs[p];
			uint16_t l = rd_be16(tlvs + p + 1U);
			if (t == TLV_END_OF_MESSAGE || p + 3U + l > tlvs_len)
				break;
			const uint8_t *v = tlvs + p + 3U;
			if (t == TLV_VENDOR_SPECIFIC && l >= 3U &&
			    memcmp(v, ZTE_1905_OUI, 3) != 0) {
				bool is_tp_tail = (l >= 4U && memcmp(v, TPLINK_1905_OUI, 3) == 0 &&
						   (v[3] == 0x01U || v[3] == 0xA8U || v[3] == 0x68U));
				if (!is_tp_tail) {
					char ddetail[96];
					if (l >= 4U && memcmp(v, TPLINK_1905_OUI, 3) == 0)
						snprintf(ddetail, sizeof(ddetail),
							 "CMDU 0x0004 TP-Link sub=0x%02x len=%u",
							 v[3], (unsigned int)l);
					else
						snprintf(ddetail, sizeof(ddetail),
							 "CMDU 0x0004 Vendor OUI=%02x:%02x:%02x len=%u",
							 v[0], v[1], v[2], (unsigned int)l);
					emit_diag_event(ctx, now_mono, src_mac, rx_ifname, "0x0004_vs", ddetail);
				}
			}
			if (t == TLV_VENDOR_SPECIFIC && l >= 6U &&
			    memcmp(v, TPLINK_1905_OUI, 3) == 0) {
				uint8_t tp_sub = v[3];
				uint16_t tp_sl = rd_be16(v + 4U);
				if (6U + tp_sl <= l && tp_sub == 0x6AU) {
					/* Multi-fragment TPDS responses split one payload across multiple 0x6A TLVs */
					if (sub6a_len + tp_sl <= sizeof(ctx->tp_sub6a_buf)) {
						memcpy(ctx->tp_sub6a_buf + sub6a_len, v + 6U, tp_sl);
						sub6a_len += tp_sl;
						sub6a_cnt++;
					}
				} else if (6U + tp_sl <= l &&
					   (tp_sub == 0x53U || tp_sub == 0x55U || tp_sub == 0x57U ||
					    tp_sub == 0x60U || tp_sub == 0x62U)) {
					tp_handle_vendor_sub(ctx, peer, rx_ifindex, rx_ifname,
							     src_mac, mid, tp_sub,
							     v + 6U, tp_sl, now_mono);
				}
			} else if (t == TLV_VENDOR_SPECIFIC && l >= 3 && memcmp(v, WFA_MAP_OUI, 3) == 0) {
				if (peer && strcmp(peer->vendor, "Generic-1905") == 0)
					snprintf(peer->vendor, sizeof(peer->vendor), "EasyMesh-WFA");
			} else if (t == TLV_VENDOR_SPECIFIC && l >= 6U &&
				   memcmp(v, ZTE_1905_OUI, 3) == 0 && v[3] == 0x01U &&
				   v[5] <= 0x02U &&
				   ctx->is_controller && ctx->enabled &&
				   ctx->proto_mode != PROTO_MODE_EASYMESH_STD) {
				uint8_t vpay[640], rtlv[680];
				size_t voff = 6U, roff = 0;
				uint8_t qband = v[4];
				uint8_t qtype = v[5];
				memcpy(vpay, v, 6U);

				if (qtype == 0x00U) {
					uint32_t bint = (ctx->beacon_int_ms >= 20U && ctx->beacon_int_ms <= 1000U)
							? ctx->beacon_int_ms : 100U;
					uint32_t max_hop = 4U;
					vpay[voff++] = 0x07U;
					wr_be16(vpay + voff, 4U); voff += 2U;
					wr_be32(vpay + voff, bint); voff += 4U;
					vpay[voff++] = 0x19U;
					wr_be16(vpay + voff, 4U); voff += 2U;
					wr_be32(vpay + voff, max_hop); voff += 4U;
				} else if (qtype == 0x01U) {
					uint8_t ssid_idx = 0U;
					size_t s = 6U;
					while (s + 3U <= l) {
						uint8_t st = v[s];
						uint16_t sl = rd_be16(v + s + 1U);
						if (s + 3U + sl > l) break;
						if (st == 0x0BU && sl >= 1U)
							ssid_idx = v[s + 3U];
						s += 3U + sl;
					}
					uint8_t bmask = (qband == 0U) ? 0x01U : ((qband == 1U) ? 0x02U : 0x04U);
					uint8_t band_fh_cnt = 0U;
					const struct i1905_bss_cfg *matched_bss = NULL;
					for (uint8_t bi = 0; bi < ctx->bss_count && bi < I1905_MAX_BSS_SLOTS; bi++) {
						if (ctx->bss[bi].enabled && !ctx->bss[bi].is_backhaul &&
						    (ctx->bss[bi].band_mask & bmask)) {
							if (band_fh_cnt == ssid_idx)
								matched_bss = &ctx->bss[bi];
							band_fh_cnt++;
						}
					}
					uint8_t ssid_en = (ssid_idx < band_fh_cnt) ? 1U : 0U;
					uint8_t hide_ssid = (matched_bss && matched_bss->hidden) ? 1U : 0U;
					vpay[voff++] = 0x0BU;
					wr_be16(vpay + voff, 1U); voff += 2U;
					vpay[voff++] = ssid_idx;
					vpay[voff++] = 0x0CU;
					wr_be16(vpay + voff, 1U); voff += 2U;
					vpay[voff++] = ssid_en;
					/* Sub-TLV 0x46 (4B BE32): WLANCfg.ForceWiFi5 (DEF-12 verified) */
					vpay[voff++] = 0x46U;
					wr_be16(vpay + voff, 4U); voff += 2U;
					wr_be32(vpay + voff, ctx->wifi5_compat ? 1U : 0U); voff += 4U;
					/* Sub-TLV 0x11 (4B BE32): ACLPolicy (0=off, 1=allow, 2=deny) */
					vpay[voff++] = 0x11U;
					wr_be16(vpay + voff, 4U); voff += 2U;
					wr_be32(vpay + voff, (uint32_t)ctx->acl_policy); voff += 4U;
					/* Sub-TLV 0x0D (1B): HideSSID */
					vpay[voff++] = 0x0DU;
					wr_be16(vpay + voff, 1U); voff += 2U;
					vpay[voff++] = hide_ssid;
				}
				if (tlv_put(rtlv, sizeof(rtlv), &roff, TLV_VENDOR_SPECIFIC,
					    vpay, (uint16_t)voff))
					(void)send_cmdu_tlvs(ctx, rx_ifindex, src_mac,
							     CMDU_VENDOR_SPECIFIC, mid,
							     false, rtlv, roff);
			} else if (t == TLV_VENDOR_SPECIFIC && l >= 9 &&
				   memcmp(v, ZTE_1905_OUI, 3) == 0 && v[3] == 0x02) {
				if (peer && !peer->is_zwrt)
					peer->is_zte_oem = true;
				size_t s = 6;
				while (s + 3U <= l) {
					uint8_t st = v[s];
					uint16_t sl = rd_be16(v + s + 1U);
					if (s + 3U + sl > l) break;
					const uint8_t *sv = v + s + 3U;
					if (st == 0x48U && sl >= 1 && peer) {
						peer->light_state = sv[sl - 1] ? 1 : 0;
					} else if (!ctx->is_controller && ctx->enabled &&
						   sl == 7 && memcmp(sv, ctx->al_mac, 6) == 0 &&
						   ctx->ev_cb) {
						/* DEF-12 fix: 0x20 = Reboot, 0x21 = Panel LED On/Off */
						if (st == 0x20U && sv[6])
							ctx->ev_cb(ctx->cb_priv, "slave_cmd", src_mac, rx_ifname, "{\"cmd\":\"reboot\"}");
						else if (st == 0x21U) {
							ctx->local_led_on = (sv[6] != 0U);
							ctx->ev_cb(ctx->cb_priv, "slave_cmd", src_mac, rx_ifname,
								   sv[6] ? "{\"cmd\":\"led_on\"}" : "{\"cmd\":\"led_off\"}");
						}
					}
					s += 3U + sl;
				}
			}
			p += 3U + l;
		}
		if (sub6a_cnt > 0U && sub6a_len > 0U && sub6a_len <= 0xFFFFU) {
			tp_handle_vendor_sub(ctx, peer, rx_ifindex, rx_ifname,
					     src_mac, mid, 0x6AU,
					     ctx->tp_sub6a_buf, (uint16_t)sub6a_len, now_mono);
		}
	}
}

static void extract_cmdu_orig_al_mac(const uint8_t *tlvs, size_t tlvs_len,
				     const uint8_t fallback_src[6],
				     uint8_t out_al[6])
{
	size_t off = 0;
	memcpy(out_al, fallback_src, 6U);
	while (off + 3U <= tlvs_len) {
		uint8_t t = tlvs[off];
		uint16_t l = rd_be16(tlvs + off + 1U);
		if (t == TLV_END_OF_MESSAGE || off + 3U + l > tlvs_len)
			break;
		if ((t == TLV_AL_MAC_ADDRESS && l == 6U) ||
		    (t == TLV_DEVICE_INFORMATION && l >= 7U)) {
			memcpy(out_al, tlvs + off + 3U, 6U);
			return;
		}
		off += 3U + l;
	}
}

/*
 * E6-071..074 Counter-Proved Disjoint-Domain Multicast Relay (IEEE 1905.1 §7.3):
 * Linux br-lan already floods 01:80:C2:00:00:13 across all bridge member ports
 * (linux/net/bridge/br_input.c:is_link_local_ether_addr only traps ..00..0F).
 * Therefore user-space relay MUST NEVER re-inject onto the receiving bridge
 * or onto a Controller's ISP WAN port; it relays ONLY between disjoint unbridged
 * Agent interfaces (default_ifindex <-> wan_ifindex when !is_controller).
 */
static void maybe_relay_multicast_cmdu(struct i1905_ctx *ctx, int rx_ifindex,
				       const uint8_t dst_mac[6], uint16_t mtype,
				       uint16_t mid, uint8_t hdr_flags,
				       const uint8_t *tlvs, size_t tlvs_len)
{
	if (!ctx || !ctx->enabled || ctx->is_controller ||
	    ctx->proto_mode == PROTO_MODE_PASSIVE_ONLY)
		return;
	if ((hdr_flags & 0x40U) == 0U || (dst_mac[0] & 0x01U) == 0U ||
	    mtype == CMDU_TOPOLOGY_DISCOVERY)
		return;
	if (ctx->wan_ifindex <= 0 || ctx->default_ifindex <= 0 ||
	    ctx->wan_ifindex == ctx->default_ifindex)
		return;
	int relay_if = 0;
	if (rx_ifindex == ctx->default_ifindex)
		relay_if = ctx->wan_ifindex;
	else if (rx_ifindex == ctx->wan_ifindex)
		relay_if = ctx->default_ifindex;
	if (relay_if > 0)
		(void)send_cmdu_tlvs(ctx, relay_if, dst_mac, mtype, mid, true, tlvs, tlvs_len);
}

void i1905_rx_packet(struct i1905_ctx *ctx, int rx_ifindex, const char *rx_ifname,
		     bool is_wired_rx, const uint8_t src_mac[6], const uint8_t dst_mac[6],
		     const uint8_t *pkt, size_t pkt_len, int64_t now_mono)
{
	if (!pkt || pkt_len < sizeof(struct i1905_cmdu_hdr) + 3U)
		return;
	ctx->last_tick_mono = now_mono;
	if (memcmp(src_mac, ctx->al_mac, 6) == 0)
		return;

	const struct i1905_cmdu_hdr *hdr = (const struct i1905_cmdu_hdr *)pkt;
	if (hdr->message_version != 0x00)
		return;

	uint16_t mtype = rd_be16((const uint8_t *)&hdr->message_type_be);
	uint16_t mid = rd_be16((const uint8_t *)&hdr->message_id_be);
	uint8_t fid = hdr->fragment_id;
	uint8_t hdr_flags = hdr->flags;
	bool is_last = (hdr_flags & 0x80U) != 0;
	bool is_single_frag = (fid == 0U && is_last);

	const uint8_t *body = pkt + 8U;
	size_t body_cap = pkt_len - 8U;
	size_t valid_tlvs_len = 0;
	bool pkt_tp_decrypted = false;
	bool raw_split_frag = false;

	/*
	 * DEF-01 Dual-Mode TP-Link CCM Decryption (Case A: per-fragment CCM envelope;
	 * Case B: whole-CMDU CCM envelope split mid-TLV across 1905 fragments):
	 * Attempt per-frame decryption into ctx->rx_dec_buf (V5-002 zero-stack)
	 * BEFORE single-fragment / multi-fragment branching.
	 */
	if (ctx->tp_keys_ready) {
		size_t tp_dec_len = 0;
		if (tp_try_decrypt_cmdu(ctx, dst_mac, src_mac, pkt, pkt_len,
					ctx->rx_dec_buf, sizeof(ctx->rx_dec_buf),
					&tp_dec_len)) {
			body = ctx->rx_dec_buf;
			valid_tlvs_len = tp_dec_len;
			pkt_tp_decrypted = true;
			ctx->tp_dec_ok++;
			if (!is_single_frag)
				ctx->tp_dec_frag_ok++;
			char dbuf[96];
			snprintf(dbuf, sizeof(dbuf),
				 "Decrypted TP-Link CMDU 0x%04x fid=%u last=%u len=%zu",
				 (unsigned int)mtype, (unsigned int)fid,
				 is_last ? 1U : 0U, tp_dec_len);
			emit_diag_event(ctx, now_mono, src_mac, rx_ifname, "tp_dec_ok", dbuf);
		}
	}

	if (!pkt_tp_decrypted) {
		while (valid_tlvs_len + 3U <= body_cap) {
			uint8_t t = body[valid_tlvs_len];
			uint16_t l = rd_be16(body + valid_tlvs_len + 1U);
			if (t == TLV_END_OF_MESSAGE && l == 0U)
				break;
			if (valid_tlvs_len + 3U + l > body_cap) {
				if (is_single_frag)
					return;
				/* Case B: TLV spans fragment boundary; strip trailing 00 00 00 EoM if present */
				if (body_cap >= 3U &&
				    body[body_cap - 3U] == 0x00U &&
				    body[body_cap - 2U] == 0x00U &&
				    body[body_cap - 1U] == 0x00U)
					valid_tlvs_len = body_cap - 3U;
				else
					valid_tlvs_len = body_cap;
				raw_split_frag = true;
				break;
			}
			valid_tlvs_len += 3U + l;
		}
		if (is_single_frag && body_cap >= 15U && body[0] == TLV_VENDOR_SPECIFIC &&
		    rd_be16(body + 1U) >= 12U &&
		    memcmp(body + 3U, TPLINK_1905_OUI, 3U) == 0 && body[6] == 0x59U) {
			ctx->tp_dec_fail++;
			/*
			 * Cold-start / post-sysupgrade fast recovery: an already-paired TP-Link RE
			 * is still transmitting with pre-reboot CCM keys. Register the peer and
			 * kick RE via plaintext 0x0000 + fresh-key 0x4C so RE triggers 0x53 immediately.
			 */
			if (ctx->is_controller && ctx->enabled) {
				struct i1905_peer *ep = find_peer_by_src_or_al(ctx, src_mac);
				bool is_enr = i1905_is_mac_enrolled(ctx, src_mac) ||
					      i1905_is_tp_enrolled(ctx, src_mac);
				if (!ep && is_enr)
					ep = find_or_alloc_peer(ctx, src_mac, src_mac, rx_ifindex, rx_ifname, now_mono);
				if (ep) {
					ep->is_tplink_ez = true;
					ep->is_zte_oem = false;
					if (ep->vendor[0] == '\0' || strcmp(ep->vendor, "Generic-1905") == 0)
						snprintf(ep->vendor, sizeof(ep->vendor), "TP-Link");
					if (is_enr)
						ep->is_enrolled = true;
					ep->tp_pw_ready = false;
					ep->last_seen_mono = now_mono;
					if (ep->tp_ageout_until_mono <= now_mono &&
					    (now_mono - ep->tp_last_rekey_kick_mono) >= 3) {
						ep->tp_last_rekey_kick_mono = now_mono;
						tp_send_cap_discovery(ctx, rx_ifindex);
						tp_send_bh_info_inform(ctx, rx_ifindex);
						emit_diag_event(ctx, now_mono, src_mac, rx_ifname,
								"tp_rekey_kick",
								"Undecryptable 0x59 from TP-Link RE; sent 0x0000+0x4C to trigger 0x53");
					}
				}
			}
			return;
		}
	}

	if (is_single_frag) {
		uint8_t orig_al[6];
		extract_cmdu_orig_al_mac(body, valid_tlvs_len, src_mac, orig_al);
		if (memcmp(orig_al, ctx->al_mac, 6U) == 0)
			return;
		uint16_t dmtype = compute_dedup_mtype(mtype, body, valid_tlvs_len);
		bool skip_dedup = (pkt_tp_decrypted ||
				   (mtype == CMDU_VENDOR_SPECIFIC && (dmtype >> 8) == 0x04U));
		if (!skip_dedup &&
		    cmdu_check_and_record_dedup(ctx, orig_al, dmtype, mid, now_mono)) {
			if ((dst_mac[0] & 0x01U) == 0U && cmdu_needs_1905_ack(mtype))
				send_1905_ack(ctx, rx_ifindex, src_mac, mid);
			return;
		}
		if (!pkt_tp_decrypted)
			maybe_relay_multicast_cmdu(ctx, rx_ifindex, dst_mac, mtype, mid,
						   hdr_flags, body, valid_tlvs_len);
		dispatch_complete_cmdu(ctx, rx_ifindex, rx_ifname, is_wired_rx, src_mac,
				       dst_mac, mtype, mid, body, valid_tlvs_len, now_mono);
		return;
	}

	/* Multi-fragment reassembly (D-026, R2-033, DEF-01 Case A & Case B) */
	struct i1905_frag_slot *slot = NULL;
	int free_i = -1, old_i = 0;
	int64_t old_ts = INT64_MAX;

	for (int i = 0; i < 8; i++) {
		if (ctx->frags[i].used && (now_mono - ctx->frags[i].ts_mono) > 5)
			ctx->frags[i].used = false;
		if (ctx->frags[i].used &&
		    ctx->frags[i].mid == mid &&
		    ctx->frags[i].mtype == mtype &&
		    memcmp(ctx->frags[i].src_mac, src_mac, 6) == 0) {
			slot = &ctx->frags[i];
			break;
		}
		if (!ctx->frags[i].used && free_i < 0)
			free_i = i;
		else if (ctx->frags[i].used && ctx->frags[i].ts_mono < old_ts) {
			old_ts = ctx->frags[i].ts_mono;
			old_i = i;
		}
	}

	if (fid == 0) {
		slot = &ctx->frags[(free_i >= 0) ? free_i : old_i];
		memset(slot, 0, sizeof(*slot));
		slot->used = true;
		slot->is_wired_rx = is_wired_rx;
		slot->tp_decrypted = pkt_tp_decrypted;
		slot->flags = raw_split_frag ? 1U : 0U;
		memcpy(slot->src_mac, src_mac, 6U);
		memcpy(slot->dst_mac, dst_mac, 6U);
		memcpy(slot->first_hdr, pkt, 8U);
		slot->mid = mid;
		slot->mtype = mtype;
		slot->next_fid = 1U;
		slot->rx_ifindex = rx_ifindex;
		slot->ts_mono = now_mono;
		if (valid_tlvs_len > sizeof(slot->buf)) {
			slot->used = false;
			return;
		}
		memcpy(slot->buf, body, valid_tlvs_len);
		slot->len = valid_tlvs_len;
	} else {
		if (!slot || fid != slot->next_fid ||
		    slot->tp_decrypted != pkt_tp_decrypted ||
		    slot->len + valid_tlvs_len > sizeof(slot->buf)) {
			if (slot)
				slot->used = false;
			return;
		}
		/* If fid > 0 was raw-split, keep raw tail without stripping legitimate zero ciphertext */
		if (!pkt_tp_decrypted && (slot->flags & 1U) && !raw_split_frag &&
		    valid_tlvs_len < body_cap) {
			if (body_cap >= 3U &&
			    body[body_cap - 3U] == 0x00U &&
			    body[body_cap - 2U] == 0x00U &&
			    body[body_cap - 1U] == 0x00U)
				valid_tlvs_len = body_cap - 3U;
			else
				valid_tlvs_len = body_cap;
			if (slot->len + valid_tlvs_len > sizeof(slot->buf)) {
				slot->used = false;
				return;
			}
		}
		if (raw_split_frag)
			slot->flags |= 1U;
		memcpy(slot->buf + slot->len, body, valid_tlvs_len);
		slot->len += valid_tlvs_len;
		slot->next_fid++;
		slot->ts_mono = now_mono;
	}

	if (is_last && slot) {
		bool slot_wired = slot->is_wired_rx && is_wired_rx;
		bool final_tp_dec = slot->tp_decrypted;
		const uint8_t *final_tlvs = slot->buf;
		size_t final_len = slot->len;

		slot->used = false;

		/* Case B: reassemble first_hdr[8] || slot->buf || 00 00 00 and try whole-CMDU CCM */
		if (!final_tp_dec && ctx->tp_keys_ready &&
		    final_len >= 33U && 8U + final_len + 3U <= sizeof(ctx->rx_reasm_pkt)) {
			size_t reasm_len = 8U + final_len + 3U;
			size_t dec_len = 0;
			memcpy(ctx->rx_reasm_pkt, slot->first_hdr, 8U);
			memcpy(ctx->rx_reasm_pkt + 8U, slot->buf, final_len);
			ctx->rx_reasm_pkt[8U + final_len] = 0x00U;
			ctx->rx_reasm_pkt[8U + final_len + 1U] = 0x00U;
			ctx->rx_reasm_pkt[8U + final_len + 2U] = 0x00U;

			bool dec_ok = tp_try_decrypt_cmdu(ctx, slot->dst_mac, src_mac,
							  ctx->rx_reasm_pkt, reasm_len,
							  ctx->rx_dec_buf, sizeof(ctx->rx_dec_buf),
							  &dec_len);
			if (!dec_ok && (ctx->rx_reasm_pkt[7] & 0x80U) == 0U) {
				ctx->rx_reasm_pkt[7] |= 0x80U;
				dec_ok = tp_try_decrypt_cmdu(ctx, slot->dst_mac, src_mac,
							     ctx->rx_reasm_pkt, reasm_len,
							     ctx->rx_dec_buf, sizeof(ctx->rx_dec_buf),
							     &dec_len);
			}
			if (dec_ok) {
				final_tlvs = ctx->rx_dec_buf;
				final_len = dec_len;
				final_tp_dec = true;
				ctx->tp_dec_ok++;
				ctx->tp_dec_frag_ok++;
			} else if (final_len >= 15U && slot->buf[0] == TLV_VENDOR_SPECIFIC &&
				   rd_be16(slot->buf + 1U) >= 12U &&
				   memcmp(slot->buf + 3U, TPLINK_1905_OUI, 3U) == 0 &&
				   slot->buf[6] == 0x59U) {
				ctx->tp_dec_fail++;
			}
		}

		/* Strictly verify reassembled TLV stream before dispatch */
		size_t vchk = 0;
		while (vchk + 3U <= final_len) {
			uint8_t t = final_tlvs[vchk];
			uint16_t l = rd_be16(final_tlvs + vchk + 1U);
			if (t == TLV_END_OF_MESSAGE && l == 0U) {
				final_len = vchk;
				break;
			}
			if (vchk + 3U + l > final_len)
				return;
			vchk += 3U + l;
		}
		if (vchk != final_len)
			return;

		uint8_t orig_al[6];
		extract_cmdu_orig_al_mac(final_tlvs, final_len, src_mac, orig_al);
		if (memcmp(orig_al, ctx->al_mac, 6U) == 0)
			return;
		uint16_t dmtype = compute_dedup_mtype(mtype, final_tlvs, final_len);
		bool skip_dedup = (final_tp_dec ||
				   (mtype == CMDU_VENDOR_SPECIFIC && (dmtype >> 8) == 0x04U));
		if (!skip_dedup &&
		    cmdu_check_and_record_dedup(ctx, orig_al, dmtype, mid, now_mono)) {
			if ((slot->dst_mac[0] & 0x01U) == 0U && cmdu_needs_1905_ack(mtype))
				send_1905_ack(ctx, rx_ifindex, src_mac, mid);
			return;
		}
		if (!final_tp_dec)
			maybe_relay_multicast_cmdu(ctx, rx_ifindex, slot->dst_mac, mtype, mid,
						   slot->first_hdr[7], final_tlvs, final_len);
		dispatch_complete_cmdu(ctx, rx_ifindex, rx_ifname, slot_wired, src_mac,
				       slot->dst_mac, mtype, mid, final_tlvs, final_len, now_mono);
	}
}

void i1905_periodic_tick(struct i1905_ctx *ctx, int64_t now_mono)
{
	ctx->last_tick_mono = now_mono;
	wsc_prune_sessions(ctx, now_mono);
	if (ctx->slave_m1_active && ctx->slave_m1_mono > 0 &&
	    (now_mono - ctx->slave_m1_mono) >= 12) {
		ctx->slave_m1_active = false;
		ctx->slave_m1_mono = 0;
		zm_memzero_explicit(ctx->slave_priv, sizeof(ctx->slave_priv));
	}

	/* 0. WFA Multi-AP §17.1 Reliable Unicast CMDU Retransmission (1s x max 2 retries) */
	if (ctx->enabled && ctx->proto_mode != PROTO_MODE_PASSIVE_ONLY) {
		for (unsigned int i = 0; i < I1905_PEND_ACK_SLOTS; i++) {
			struct i1905_pend_ack *pa = &ctx->pend_acks[i];
			if (!pa->used || now_mono < pa->next_tx_mono)
				continue;
			if (pa->retries >= 2U) {
				pa->used = false;
				continue;
			}
			pa->retries++;
			pa->next_tx_mono = now_mono + 1;
			ctx->ack_retx_cnt++;
			(void)send_cmdu_tlvs(ctx, pa->ifindex, pa->dst_mac, pa->mtype,
					     pa->mid, false, pa->len ? pa->tlvs : NULL, pa->len);
		}
	}

	/* 1. Active WPS Zero-Touch L2 Onboarding window (including blind-plug WAN port, R2-025) */
	if (now_mono < ctx->pair_until_mono) {
		if (ctx->is_controller && ctx->enabled) {
			(void)i1905_send_zwrt_ctrl_announce(ctx);
		} else if (ctx->is_unconfigured_agent) {
			(void)i1905_send_zwrt_onboard_req(ctx, NULL, ctx->default_ifindex, now_mono);
			if (ctx->wan_ifindex > 0 && ctx->wan_ifindex != ctx->default_ifindex)
				(void)i1905_send_zwrt_onboard_req(ctx, NULL, ctx->wan_ifindex, now_mono);
		}
	} else if (ctx->proto_mode == PROTO_MODE_ZWRT_HYBRID &&
		   ctx->enabled && ctx->is_controller &&
		   ctx->role_tier >= ZWRT_TIER_AUTO_STANDALONE &&
		   ctx->onboard_bundle_json[0] != '\0' &&
		   (now_mono - ctx->last_auto_ann_mono) >= 5) {
		ctx->last_auto_ann_mono = now_mono;
		(void)i1905_send_zwrt_ctrl_announce(ctx);
	}

	if (!ctx->enabled || ctx->proto_mode == PROTO_MODE_PASSIVE_ONLY)
		return;

	/* 1a. Agent Policy-Driven Periodic AP Metrics Report (0x800C per TLV 0x8A interval) */
	if (!ctx->is_controller && ctx->agent_metric_interval_sec > 0U &&
	    !is_zero_mac(ctx->ctrl_src_mac) &&
	    (now_mono - ctx->last_agent_metric_mono) >= (int64_t)ctx->agent_metric_interval_sec) {
		const struct i1905_peer *cpeer = find_peer_by_src_or_al(ctx, ctx->ctrl_src_mac);
		int tx_if = (ctx->ctrl_ifindex > 0) ? ctx->ctrl_ifindex : ctx->default_ifindex;
		ctx->last_agent_metric_mono = now_mono;
		(void)agent_send_ap_metrics_response(ctx, cpeer, tx_if, ctx->ctrl_src_mac,
						     0U, NULL, 0U);
	}

	/* 1b. Periodic encrypted TP-Link bh_info_inform (sub=0x4C) every 3s, age-out & TPDS stepper */
	if (ctx->is_controller) {
		for (unsigned int i = 0; i < I1905_MAX_PEERS; i++) {
			struct i1905_peer *p = &ctx->peers[i];
			if (!p->used || !p->is_tplink_ez || (now_mono - p->last_seen_mono) > 45)
				continue;
			if (p->tp_just_synced_new && p->tp_topo_synced &&
			    !p->tp_uplink_confirmed && !p->tp_ageout_done &&
			    p->tp_topo_sync_mono > 0 && (now_mono - p->tp_topo_sync_mono) >= 8) {
				p->tp_ageout_done = true;
				p->tp_ageout_until_mono = now_mono + 42;
				emit_diag_event(ctx, now_mono, p->al_mac, p->rx_ifname,
						"tp_ageout_start", "Pausing TP-Link 0x0000 for 42s to clear pre-is_bh topo entry");
			} else if (p->tp_ageout_until_mono > 0 && now_mono >= p->tp_ageout_until_mono) {
				p->tp_ageout_until_mono = 0;
				tp_send_cap_discovery(ctx, p->rx_ifindex);
				tp_send_bh_info_inform(ctx, p->rx_ifindex);
				emit_diag_event(ctx, now_mono, p->al_mac, p->rx_ifname,
						"tp_ageout_resume", "Resumed TP-Link 0x0000 + 0x4C after age-out");
			}

			/* DEF-04: Strictly silence all unicast TPDS queries during 42s age-out */
			if (p->tp_ageout_until_mono > now_mono)
				continue;

			if (p->tp_pw_ready && p->tp_topo_synced &&
			    (now_mono - p->tp_last_ds_mono) >= 4) {
				int out_if = (p->rx_ifindex > 0) ? p->rx_ifindex : ctx->default_ifindex;
				uint8_t step = p->tp_poll_step++ % 5U;
				p->tp_last_ds_mono = now_mono;
				if (step == 0U && p->tp_dev_json[0] != '\0' && (p->tp_poll_step % 30U) != 1U)
					step = 2U;
				switch (step) {
				case 0U:
					tp_send_passthrough_ds(ctx, out_if, p->src_mac, "dev_info",
						"{\"method\":\"get\",\"device_info\":{\"name\":\"info\"}}");
					break;
				case 1U:
					tp_send_passthrough_ds(ctx, out_if, p->src_mac, "led_get",
						"{\"method\":\"get\",\"led\":{\"name\":\"config\"}}");
					break;
				case 2U:
					tp_send_passthrough_ds(ctx, out_if, p->src_mac, "port_get",
						"{\"method\":\"get\",\"port_manage\":{\"table\":\"dev_info\"}}");
					break;
				case 3U:
					tp_send_wlan_get(ctx, out_if, p);
					break;
				default:
					tp_send_passthrough_ds(ctx, out_if, p->src_mac, "hosts_get",
						"{\"method\":\"get\",\"hosts_info\":{\"table\":\"host_info\"}}");
					break;
				}
			}
		}
	}
	if (ctx->is_controller && (now_mono - ctx->last_tp_bh_mono) >= 3 &&
	    !tp_ageout_active(ctx, now_mono)) {
		bool has_tp_peer = (ctx->tp_enrolled_count > 0U);
		for (unsigned int i = 0; !has_tp_peer && i < I1905_MAX_PEERS; i++) {
			if (ctx->peers[i].used && ctx->peers[i].is_tplink_ez &&
			    (ctx->peers[i].tp_pw_ready || ctx->peers[i].is_enrolled) &&
			    (now_mono - ctx->peers[i].last_seen_mono) <= 45) {
				has_tp_peer = true;
				break;
			}
		}
		if (has_tp_peer) {
			ctx->last_tp_bh_mono = now_mono;
			tp_send_bh_info_inform(ctx, ctx->default_ifindex);
		}
	}

	/* 2. IEEE 1905.1 Topology Discovery & Metrics Polling (every ~10s) */
	if ((now_mono - ctx->last_disc_mono) >= 10) {
		uint8_t tlvs[320];
		size_t off = 0;

		ctx->last_disc_mono = now_mono;
		if (tlv_put(tlvs, sizeof(tlvs), &off, TLV_AL_MAC_ADDRESS, ctx->al_mac, 6) &&
		    tlv_put(tlvs, sizeof(tlvs), &off, TLV_MAC_ADDRESS, ctx->al_mac, 6) &&
		    tlv_put_zte_dev_iden_ext(ctx, tlvs, sizeof(tlvs), &off))
			(void)send_cmdu_tlvs(ctx, ctx->default_ifindex, I1905_MCAST_MAC,
					     CMDU_TOPOLOGY_DISCOVERY, alloc_mid(ctx),
					     false, tlvs, off);

		/* Also broadcast TP-Link EasyMesh (00:0A:EB) Topology Discovery so paired REs keep CAP alive */
		if (ctx->is_controller && !tp_discovery_paused(ctx, now_mono))
			tp_send_cap_discovery(ctx, ctx->default_ifindex);

		if (ctx->is_controller) {
			for (unsigned int i = 0; i < I1905_MAX_PEERS; i++) {
				struct i1905_peer *p = &ctx->peers[i];
				uint8_t qtlvs[320];
				size_t qoff = 0;

				if (!p->used || (now_mono - p->last_seen_mono) > 45)
					continue;
				/* DEF-04: Zero unicast queries during TP-Link 42s silent age-out */
				if (p->is_tplink_ez && p->tp_ageout_until_mono > now_mono)
					continue;

				if (p->is_tplink_ez) {
					uint8_t b_one = 0x01U;
					(void)tlv_put_tplink_sub(qtlvs, sizeof(qtlvs), &qoff, 0x92U, &b_one, 1U);
				} else {
					(void)tlv_put_map_profile_peer(ctx, p, qtlvs, sizeof(qtlvs), &qoff);
					(void)tlv_put_zte_dev_iden_ext_peer(ctx, p, qtlvs, sizeof(qtlvs), &qoff);
				}
				(void)send_cmdu_peer_auto(ctx, p, p->rx_ifindex, p->src_mac,
							  CMDU_TOPOLOGY_QUERY, alloc_mid(ctx),
							  qtlvs, sizeof(qtlvs), qoff);

				if (p->ipv4[0] == '\0' || p->model[0] == '\0' ||
				    !ip_str_in_ctrl_subnet(ctx, p->ipv4) ||
				    (p->is_zte_oem && p->light_state < 0)) {
					uint8_t htlvs[128];
					(void)send_cmdu_peer_auto(ctx, p, p->rx_ifindex, p->src_mac,
								  CMDU_HIGHER_LAYER_QUERY, alloc_mid(ctx),
								  htlvs, sizeof(htlvs), 0U);
				}

				/* Poll AP Capabilities (0x8001 -> 0x8002 TLV 0x85/0xD4) up to 4 times */
				if (!p->cap_reported && p->cap_query_retries < 4U &&
				    (p->wsc_provisioned || p->is_enrolled || p->tp_pw_ready)) {
					uint8_t ctlvs[96];
					p->cap_query_retries++;
					(void)send_cmdu_peer_auto(ctx, p, p->rx_ifindex, p->src_mac,
								  CMDU_AP_CAP_QUERY, alloc_mid(ctx),
								  ctlvs, sizeof(ctlvs), 0U);
				}

				/* Poll IEEE 1905.1 Link Metrics (0x0005 -> 0x0006 PHYRate) when eth_ifs known */
				if (p->eth_if_count > 0U && !p->is_tplink_ez) {
					uint8_t ltlvs[64], lq[2] = { 0x00U, 0x02U };
					size_t loff = 0;
					if (tlv_put(ltlvs, sizeof(ltlvs), &loff, TLV_LINK_METRIC_QUERY, lq, 2U))
						(void)send_cmdu_peer_auto(ctx, p, p->rx_ifindex, p->src_mac,
									  CMDU_LINK_METRIC_QUERY, alloc_mid(ctx),
									  ltlvs, sizeof(ltlvs), loff);
				}

				/* Poll AP Metrics (0x800B -> 0x800C TLV 0x94/0x96 STA RCPI) when BSSIDs exist */
				if (p->bssid_count > 0) {
					uint8_t mtlvs[128], mq[40];
					size_t moff = 0;
					uint8_t nb = (p->bssid_count > 6U) ? 6U : p->bssid_count;
					mq[0] = nb;
					memcpy(mq + 1U, p->bssids, (size_t)nb * 6U);
					if (tlv_put(mtlvs, sizeof(mtlvs), &moff,
						    TLV_MAP_AP_METRIC_QUERY, mq, (uint16_t)(1U + nb * 6U)))
						(void)send_cmdu_peer_auto(ctx, p, p->rx_ifindex, p->src_mac,
									  CMDU_AP_METRICS_QUERY, alloc_mid(ctx),
									  mtlvs, sizeof(mtlvs), moff);
				}
			}
		}
	}
}
