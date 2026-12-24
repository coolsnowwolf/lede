/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * proto_tplink_tpds.c — Complete TP-Link EasyMesh / TPDS Protocol Module (OUI 00:0A:EB)
 *
 * Implements 1:1 protocol parity with zte-meshd for TP-Link EasyMesh (易展) agents:
 *  1. Vendor TLV (00:0A:EB) + 26-entry TP-Link MAC OUI table (with LAA/VAP fallback)
 *  2. WSC 2.0 8-step M1..M7->M8 & WSC_Done pairing (V1 PKr CRC32, V2 0x03 token,
 *     V2 0x02 LZMA1 CSM v1 wireless JSON, V2 0x06 cap_al_mac)
 *  3. Pairwise 4-way key handshake (0x53 M1 -> 0x54 M2 -> 0x55 M3 -> 0x56 M4 -> 0x57 M5)
 *     + CAP topology_db sync (rid "1"/"2") + LAN uplink confirm (0x60->0x61 / 0x62->0x63)
 *  4. AES-128-CCM encrypted CMDU TX/RX (sub 0x59 AAD + sub 0x58 PN||0x00||CT+Tag16),
 *     undecryptable-0x59 fast rekey recovery, and multi-TLV sub=0x6A reassembly
 *  5. 6-module 4s periodic polling (device_info, led, port_manage, wireless, hosts_info,
 *     mapd) + 3s bh_info (0x4C) + 10s CAP discovery (0x0000) + TLV 0x96 Q8.8 RSSI decode
 *  6. Direct remote actions (LED, reboot, txpower, radio_cfg, wireless_sync, steer 0x4A,
 *     kick/block/unblock 0x49)
 *
 * Compatible with both builtin (-DZMESH_MOD_BUILTIN) and dynamic shared (.so) builds.
 */
#include "zmesh_1905.h"
#include "zmesh_crypto.h"
#include "zmesh_mod_abi.h"

#include <ctype.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define TP_MAX_WSC_SESS     4U
#define TP_MAX_STA_CACHE    64U
#define TP_SUB6A_BUF_CAP    16384U
#define TP_WSC_TIMEOUT_MS   60000ULL

/* WSC 2.0 Message Types (Attribute 0x1022) */
#define TP_WSC_MSG_M1       0x04U
#define TP_WSC_MSG_M2       0x05U
#define TP_WSC_MSG_M3       0x07U
#define TP_WSC_MSG_M4       0x08U
#define TP_WSC_MSG_M5       0x09U
#define TP_WSC_MSG_M6       0x0AU
#define TP_WSC_MSG_M7       0x0BU
#define TP_WSC_MSG_M8       0x0CU
#define TP_WSC_MSG_ACK      0x0DU
#define TP_WSC_MSG_NACK     0x0EU
#define TP_WSC_MSG_DONE     0x0FU

#define TP_CAPS_BASE \
	(ZMESH_CAP_UPGRADE | ZMESH_CAP_STEER | ZMESH_CAP_KICK)
/* ZMESH_CAP_REBOOT is deliberately not advertised: a TPDS reboot makes
 * the TL-7DR6430 drop out of its agent/bridge state (it comes back as a
 * standalone router with its own 192.168.1.0/24 DHCP) and it must be
 * factory-reset and re-paired.  Do not offer that action until the agent
 * state is durable across a node reboot. */
#define TP_CAPS_READY \
	(ZMESH_CAP_LED | ZMESH_CAP_RADIO_OVERRIDE | \
	 ZMESH_CAP_UPGRADE | ZMESH_CAP_STEER | ZMESH_CAP_KICK | ZMESH_CAP_PORTS)

static const uint8_t TPDS_OUI[3] = { 0x00U, 0x0AU, 0xEBU };
static const uint8_t TP_WSC_V2_EXT[6] = { 0x00U, 0x37U, 0x2AU, 0x00U, 0x01U, 0x20U };

static uint16_t g_tpds_mid = 100U;

struct tp_sta_cache {
	bool     used;
	uint8_t  mac[6];
	uint8_t  bssid[6];
	char     band[12];
	char     vap_role[16];
	char     hostname[64];
	char     ip[46];
	char     phy_mode[16];
	int8_t   signal_dbm;
	uint16_t tx_mbps;
	uint16_t rx_mbps;
	bool     from_mapd;
	bool     from_hosts;
	bool     from_0x96;
	uint64_t last_seen_ms;
};

struct tp_peer_ctx {
	bool     used;
	uint8_t  al_mac[6];
	uint8_t  src_mac[6];
	bool     pw_ready;
	bool     topo_synced;
	bool     uplink_confirmed;
	bool     pmk_locked;
	uint8_t  pmk_idx;
	uint8_t  mesh_id[8];
	uint8_t  anonce[32];
	uint8_t  snonce[32];
	uint8_t  ptk[40];
	uint8_t  ucast_key[16];
	uint8_t  mcast_key[16];
	uint64_t tx_pn;
	uint64_t rx_pn_ucast;
	uint64_t rx_pn_mcast;
	bool     rx_pn_ucast_init;
	bool     rx_pn_mcast_init;
	uint8_t  poll_step;
	uint8_t  led_caps;
	bool     wlan_no_bs;
	bool     mapd_no_guest;
	bool     has_mapd_seen;
	bool     topo_sync_sent;
	uint64_t last_seen_ms;
	uint64_t last_54_sent_ms;
	uint64_t pw_ok_ms;
	uint64_t last_poll_ms;
	uint64_t last_bh_ms;
	uint64_t last_disc_ms;
	uint64_t last_kick_ms;
	uint64_t last_mapd_ms;
	uint8_t  sub6a_buf[TP_SUB6A_BUF_CAP];
	size_t   sub6a_len;
	uint32_t layout_max[ZMESH_MAX_PORTS];
	uint8_t  layout_cnt;
	struct tp_sta_cache sta_cache[TP_MAX_STA_CACHE];
};

struct tp_wsc_sess {
	bool     used;
	uint8_t  stage;
	uint8_t  al_mac[6];
	uint8_t  src_mac[6];
	uint8_t  m1_mac[6];
	uint8_t  ruid[6];
	bool     has_ruid;
	uint8_t  rf_bands;
	uint16_t auth_flags;
	uint8_t  n1[16];
	uint8_t  n2[16];
	uint8_t  auth_key[32];
	uint8_t  kw_key[16];
	uint8_t  pke[ZMESH_MODP1536_LEN];
	uint8_t  pkr[ZMESH_MODP1536_LEN];
	uint8_t  psk1[16];
	uint8_t  psk2[16];
	uint8_t  r_s1[16];
	uint8_t  r_s2[16];
	uint8_t  e_hash1[32];
	uint8_t  e_hash2[32];
	uint8_t  last_msg[1024];
	size_t   last_msg_len;
	uint64_t ts_ms;
};

struct tp_global_ctx {
	bool     keys_ready;
	uint8_t  ucast_key[16];
	uint8_t  mcast_key[16];
	uint64_t ucast_pn;
	uint64_t mcast_pn;
	bool     pmk_valid;
	uint8_t  pmk_token[32];
	uint8_t  pmk[32];
	bool     salt_ready;
	uint8_t  token_salt[16];
	char     fallback_bh_key[33];
	bool     auth_peers_loaded;
	uint8_t  auth_peers[ZMESH_MAX_NODES][6];
	size_t   auth_peer_count;
	uint64_t last_bh_ms;
	uint64_t last_disc_ms;
};

static struct tp_peer_ctx   g_tp_peers[ZMESH_MAX_NODES];
static struct tp_wsc_sess   g_tp_wsc[TP_MAX_WSC_SESS];
static struct tp_global_ctx g_tp;

/* Static scratch buffers to keep function stack frames small on musl targets */
static uint8_t g_rx_dec_buf[TP_SUB6A_BUF_CAP];
static char    g_json_work[TP_SUB6A_BUF_CAP];
static uint8_t g_tx_enc_pt[1360];
static uint8_t g_tx_enc_ct[1360];
static uint8_t g_tx_enc_tlvs[1500];
static uint8_t g_tx_l2_buf[1536];
static uint8_t g_ds_pay[1152];
static uint8_t g_ds_inner[1280];
static char    g_wlan_json[1080];
static uint8_t g_wsc_plain[2048];
static uint8_t g_wsc_enc[2100];
static uint8_t g_wsc_msg[2200];
static uint8_t g_wsc_tlvs[2304];

/* =========================================================================
 * 1. Low-Level Byte / String / MAC Helpers
 * ========================================================================= */

static uint16_t tp_rd_be16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t tp_rd_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static uint64_t tp_rd_le64(const uint8_t p[8])
{
	uint64_t v = 0U;
	int i;

	for (i = 7; i >= 0; --i)
		v = (v << 8) | (uint64_t)p[i];
	return v;
}

static void tp_wr_be16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)((v >> 8) & 0xFFU);
	p[1] = (uint8_t)(v & 0xFFU);
}

static void tp_wr_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)((v >> 24) & 0xFFU);
	p[1] = (uint8_t)((v >> 16) & 0xFFU);
	p[2] = (uint8_t)((v >> 8) & 0xFFU);
	p[3] = (uint8_t)(v & 0xFFU);
}

static void tp_wr_le64(uint8_t out[8], uint64_t v)
{
	size_t i;

	for (i = 0U; i < 8U; ++i) {
		out[i] = (uint8_t)(v & 0xFFU);
		v >>= 8;
	}
}

static bool tp_mem_contains(const char *hay, size_t hay_len,
			    const char *needle, size_t nlen)
{
	size_t i;

	if (!hay || !needle || nlen == 0U || nlen > hay_len)
		return false;
	for (i = 0U; i + nlen <= hay_len; ++i) {
		if (memcmp(hay + i, needle, nlen) == 0)
			return true;
	}
	return false;
}

static int tp_strcasecmp(const char *a, const char *b)
{
	while (*a && *b) {
		int ca = tolower((unsigned char)*a);
		int cb = tolower((unsigned char)*b);
		if (ca != cb)
			return ca - cb;
		++a;
		++b;
	}
	return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

static void tp_copy_str(char *dst, size_t cap, const char *src)
{
	if (!dst || cap == 0U)
		return;
	if (!src) {
		dst[0] = '\0';
		return;
	}
	(void)snprintf(dst, cap, "%.*s", (int)(cap - 1U), src);
}

static void tp_sanitize_text(const uint8_t *src, size_t len, char *dst, size_t cap)
{
	size_t i, o = 0U;

	if (!dst || cap == 0U)
		return;
	if (!src || len == 0U) {
		dst[0] = '\0';
		return;
	}
	for (i = 0U; i < len && o + 1U < cap; ++i) {
		uint8_t c = src[i];
		if (c == 0U)
			break;
		if (c < 0x20U || c == 0x7FU)
			continue;
		dst[o++] = (char)c;
	}
	while (o > 0U && dst[o - 1U] == ' ')
		--o;
	dst[o] = '\0';
}

static int tp_hex_val(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return 10 + (c - 'a');
	if (c >= 'A' && c <= 'F')
		return 10 + (c - 'A');
	return -1;
}

/* Accepts AA:BB:CC:DD:EE:FF, AA-BB-CC-DD-EE-FF, or AABBCCDDEEFF */
static bool tp_parse_any_mac(const char *s, uint8_t out[6])
{
	uint8_t nibbles[12];
	size_t n = 0U;
	size_t i;

	if (!s || !out)
		return false;
	for (; *s; ++s) {
		int hv;
		if (*s == ':' || *s == '-' || *s == ' ' || *s == '\t')
			continue;
		hv = tp_hex_val(*s);
		if (hv < 0)
			return false;
		if (n >= 12U)
			return false;
		nibbles[n++] = (uint8_t)hv;
	}
	if (n != 12U)
		return false;
	for (i = 0U; i < 6U; ++i)
		out[i] = (uint8_t)((nibbles[i * 2U] << 4) | nibbles[i * 2U + 1U]);
	return !zmesh_mac_is_zero(out);
}

static bool tp_is_same_device_mac(const uint8_t a[6], const uint8_t b[6])
{
	uint8_t diff5;

	if (!a || !b)
		return false;
	if (memcmp(a, b, 6U) == 0)
		return true;
	if (a[1] != b[1] || a[2] != b[2] || a[3] != b[3] || a[4] != b[4])
		return false;
	if ((a[0] & 0xF0U) != (b[0] & 0xF0U))
		return false;
	diff5 = (a[5] >= b[5]) ? (uint8_t)(a[5] - b[5]) : (uint8_t)(b[5] - a[5]);
	return diff5 <= 16U;
}

/* =========================================================================
 * 2. TP-Link OUI Recognition & Peer Context Management
 * ========================================================================= */

static bool tp_is_exact_oui(uint32_t oui)
{
	switch (oui) {
	case 0x001D0FU: case 0x14EBB6U: case 0x1C3BF3U: case 0x246968U:
	case 0x30B5C2U: case 0x3460F9U: case 0x40ED00U: case 0x50C7BFU:
	case 0x54AF97U: case 0x5C628BU: case 0x5CA6E6U: case 0x60A4B7U:
	case 0x6C5AB0U: case 0x74DA88U: case 0x788CB5U: case 0x80EA07U:
	case 0x98DAC4U: case 0x9C4782U: case 0xA8574EU: case 0xB09575U:
	case 0xC006C3U: case 0xC0C9E3U: case 0xD80D17U: case 0xE848B8U:
	case 0xEC086BU: case 0xF4F26DU:
		return true;
	default:
		return false;
	}
}

static bool tp_is_tplink_mac(const uint8_t mac[6])
{
	uint32_t oui;

	if (!mac || zmesh_mac_is_zero(mac))
		return false;
	oui = ((uint32_t)mac[0] << 16) | ((uint32_t)mac[1] << 8) | (uint32_t)mac[2];
	if (tp_is_exact_oui(oui))
		return true;
	/* Strip locally-administered bit (0x02) and Realtek/QCA VAP low-nibble flips */
	if (mac[0] & 0x02U) {
		uint32_t base_oui = ((uint32_t)(mac[0] & (uint8_t)~0x02U) << 16) |
				    ((uint32_t)mac[1] << 8) | (uint32_t)mac[2];
		uint32_t rtk_oui;
		if (tp_is_exact_oui(base_oui))
			return true;
		rtk_oui = (((uint32_t)((mac[0] & 0xF0U) | 0x08U)) << 16) |
			  ((uint32_t)mac[1] << 8) | (uint32_t)mac[2];
		if (tp_is_exact_oui(rtk_oui))
			return true;
	}
	return false;
}

static struct tp_peer_ctx *tp_find_peer(const uint8_t al_mac[6],
					const uint8_t src_mac[6])
{
	size_t i;

	for (i = 0U; i < ZMESH_MAX_NODES; ++i) {
		if (!g_tp_peers[i].used)
			continue;
		if (al_mac && !zmesh_mac_is_zero(al_mac) &&
		    (memcmp(g_tp_peers[i].al_mac, al_mac, 6U) == 0 ||
		     memcmp(g_tp_peers[i].src_mac, al_mac, 6U) == 0))
			return &g_tp_peers[i];
		if (src_mac && !zmesh_mac_is_zero(src_mac) &&
		    (memcmp(g_tp_peers[i].src_mac, src_mac, 6U) == 0 ||
		     memcmp(g_tp_peers[i].al_mac, src_mac, 6U) == 0))
			return &g_tp_peers[i];
	}
	return NULL;
}

static struct tp_peer_ctx *tp_find_or_alloc_peer(const uint8_t al_mac[6],
						 const uint8_t src_mac[6],
						 uint64_t now_ms)
{
	struct tp_peer_ctx *p = tp_find_peer(al_mac, src_mac);
	size_t i;
	size_t oldest_i = 0U;
	uint64_t oldest_ms = UINT64_MAX;

	if (p) {
		if (al_mac && !zmesh_mac_is_zero(al_mac))
			memcpy(p->al_mac, al_mac, 6U);
		if (src_mac && !zmesh_mac_is_zero(src_mac))
			memcpy(p->src_mac, src_mac, 6U);
		p->last_seen_ms = now_ms;
		return p;
	}

	for (i = 0U; i < ZMESH_MAX_NODES; ++i) {
		if (!g_tp_peers[i].used) {
			p = &g_tp_peers[i];
			break;
		}
		if (g_tp_peers[i].last_seen_ms < oldest_ms) {
			oldest_ms = g_tp_peers[i].last_seen_ms;
			oldest_i = i;
		}
	}
	if (!p)
		p = &g_tp_peers[oldest_i];

	memset(p, 0, sizeof(*p));
	p->used = true;
	if (al_mac && !zmesh_mac_is_zero(al_mac))
		memcpy(p->al_mac, al_mac, 6U);
	else if (src_mac)
		memcpy(p->al_mac, src_mac, 6U);
	if (src_mac && !zmesh_mac_is_zero(src_mac))
		memcpy(p->src_mac, src_mac, 6U);
	else if (al_mac)
		memcpy(p->src_mac, al_mac, 6U);
	p->last_seen_ms = now_ms;
	return p;
}

/*
 * Sub 0x68 carries the CAP's AL MAC. A TP-Link RE puts its controller's AL
 * there; a CAP (or any zmeshd, which emits the same CAP tail) puts its own.
 * A sender whose 0x68 equals its own AL / source MAC is a controller, never
 * an RE to adopt. zte-meshd made the same split with is_zwrt.
 */
static bool tp_sub68_is_self(const uint8_t *v, size_t l,
			     const uint8_t al_mac[6], const uint8_t src_mac[6])
{
	if (!v || l < 12U || memcmp(v, TPDS_OUI, 3U) != 0 || v[3] != 0x68U ||
	    tp_rd_be16(v + 4U) < 6U)
		return false;
	return (al_mac && memcmp(v + 6U, al_mac, 6U) == 0) ||
	       (src_mac && memcmp(v + 6U, src_mac, 6U) == 0);
}

static bool tp_index_is_cap_announce(const struct zmesh_tlv_index *tlvs,
				     const uint8_t src_mac[6])
{
	const struct zmesh_tlv_span *al;
	const uint8_t *al_mac = src_mac;
	uint16_t i;

	if (!tlvs)
		return false;
	al = zmesh_tlv_find(tlvs, ZMESH_TLV_AL_MAC);
	if (al && al->len >= 6U)
		al_mac = al->val;
	for (i = 0U; i < tlvs->count; ++i) {
		const struct zmesh_tlv_span *t = &tlvs->items[i];

		if (t->type == ZMESH_TLV_VENDOR_SPECIFIC &&
		    tp_sub68_is_self(t->val, t->len, al_mac, src_mac))
			return true;
	}
	return false;
}

static void tp_drop_peer(const uint8_t al_mac[6], const uint8_t src_mac[6])
{
	struct tp_peer_ctx *p;

	while ((p = tp_find_peer(al_mac, src_mac)) != NULL)
		memset(p, 0, sizeof(*p));
}

/*
 * MACs that announced themselves as CAP recently. Such a sender also sends
 * frames that carry no 0x68 (e.g. an older zmeshd's encrypted sub 0x59
 * bh_info_inform, which we cannot decrypt), so every adoption point has to
 * remember it, not only the frame that showed 0x68.
 */
#define TP_CAP_SEEN_TTL_MS 120000ULL

struct tp_cap_seen {
	bool     used;
	uint8_t  mac[6];
	uint64_t seen_ms;
};

static struct tp_cap_seen g_tp_caps[ZMESH_MAX_NODES];

static void tp_cap_mark(const uint8_t mac[6], uint64_t now_ms)
{
	size_t i, slot = ZMESH_MAX_NODES, oldest = 0U;

	if (!mac || zmesh_mac_is_zero(mac))
		return;
	for (i = 0U; i < ZMESH_MAX_NODES; ++i) {
		if (g_tp_caps[i].used && memcmp(g_tp_caps[i].mac, mac, 6U) == 0) {
			g_tp_caps[i].seen_ms = now_ms;
			return;
		}
		if (!g_tp_caps[i].used && slot == ZMESH_MAX_NODES)
			slot = i;
		if (g_tp_caps[i].seen_ms < g_tp_caps[oldest].seen_ms)
			oldest = i;
	}
	if (slot == ZMESH_MAX_NODES)
		slot = oldest;
	g_tp_caps[slot].used = true;
	memcpy(g_tp_caps[slot].mac, mac, 6U);
	g_tp_caps[slot].seen_ms = now_ms;
}

static bool tp_cap_known(const uint8_t mac[6], uint64_t now_ms)
{
	size_t i;

	if (!mac || zmesh_mac_is_zero(mac))
		return false;
	for (i = 0U; i < ZMESH_MAX_NODES; ++i) {
		if (!g_tp_caps[i].used || memcmp(g_tp_caps[i].mac, mac, 6U) != 0)
			continue;
		return now_ms < g_tp_caps[i].seen_ms ||
		       now_ms - g_tp_caps[i].seen_ms <= TP_CAP_SEEN_TTL_MS;
	}
	return false;
}

static void tp_cap_forget(const uint8_t mac[6])
{
	size_t i;

	if (!mac || zmesh_mac_is_zero(mac))
		return;
	for (i = 0U; i < ZMESH_MAX_NODES; ++i)
		if (g_tp_caps[i].used && memcmp(g_tp_caps[i].mac, mac, 6U) == 0)
			memset(&g_tp_caps[i], 0, sizeof(g_tp_caps[i]));
}

static struct zmesh_node_ir *tp_sync_node_ir(const struct zmesh_mod_host_api *host,
					     const struct tp_peer_ctx *peer)
{
	struct zmesh_node_ir *node;

	if (!host || !peer || !host->find_or_add_node)
		return NULL;
	node = host->find_or_add_node(host->host_ctx, peer->al_mac, "tplink_tpds");
	if (!node)
		return NULL;

	tp_copy_str(node->vendor, sizeof(node->vendor), "TP-Link");
	tp_copy_str(node->proto_id, sizeof(node->proto_id), "tplink_tpds");
	if (!node->model[0])
		tp_copy_str(node->model, sizeof(node->model), "TPDS-Agent");
	node->role = ZMESH_ROLE_AGENT;
	node->online = true;
	node->last_seen_ms = host->now_ms;
	node->caps_mask |= TP_CAPS_BASE;
	if (peer->pw_ready) {
		node->encrypted_ready = true;
		node->need_re_pair = false;
		node->caps_mask |= TP_CAPS_READY;
	} else {
		node->encrypted_ready = false;
	}
	return node;
}

static uint16_t tp_next_mid(const struct zmesh_mod_host_api *host)
{
	if (host && host->next_mid)
		return host->next_mid(host->host_ctx);
	return g_tpds_mid++;
}

static uint64_t tp_now_ms(const struct zmesh_mod_host_api *host)
{
	if (host && host->now_ms > 0U)
		return host->now_ms;
	return zmesh_mono_ms();
}

/* =========================================================================
 * 3. IEEE 1905.1 TLV Builders & Host Transport Wrapper
 * ========================================================================= */

static bool tp_tlv_put(uint8_t *buf, size_t cap, size_t *off,
		       uint8_t type, const void *val, uint16_t len)
{
	if (!buf || !off || *off + 3U + (size_t)len > cap)
		return false;
	buf[*off] = type;
	tp_wr_be16(buf + *off + 1U, len);
	if (len > 0U && val)
		memcpy(buf + *off + 3U, val, len);
	*off += 3U + (size_t)len;
	return true;
}

static bool tp_tlv_put_vendor_sub(uint8_t *buf, size_t cap, size_t *off,
				  uint8_t sub, const void *val, uint16_t len)
{
	size_t tlv_val_len = 6U + (size_t)len;

	if (!buf || !off || tlv_val_len > 0xFFFFU || *off + 3U + tlv_val_len > cap)
		return false;
	buf[*off] = ZMESH_TLV_VENDOR_SPECIFIC;
	tp_wr_be16(buf + *off + 1U, (uint16_t)tlv_val_len);
	memcpy(buf + *off + 3U, TPDS_OUI, 3U);
	buf[*off + 6U] = sub;
	tp_wr_be16(buf + *off + 7U, len);
	if (len > 0U && val)
		memcpy(buf + *off + 9U, val, len);
	*off += 3U + tlv_val_len;
	return true;
}

static bool tp_sub_tlv_put(uint8_t *buf, size_t cap, size_t *off,
			   uint8_t stype, const void *val, uint16_t slen)
{
	if (!buf || !off || *off + 3U + (size_t)slen > cap)
		return false;
	buf[*off] = stype;
	tp_wr_be16(buf + *off + 1U, slen);
	if (slen > 0U && val)
		memcpy(buf + *off + 3U, val, slen);
	*off += 3U + (size_t)slen;
	return true;
}

static void tp_build_ctrl_mesh_id(const struct zmesh_mod_host_api *host,
				  uint8_t out[9])
{
	char id_s[16];

	out[0] = 0x01U; /* CAP / Controller mesh_id tag */
	(void)snprintf(id_s, sizeof(id_s), "ZWRT%02X%02X",
		       (unsigned)host->local_al_mac[4],
		       (unsigned)host->local_al_mac[5]);
	memcpy(out + 1U, id_s, 8U);
}

static bool tp_tlv_put_common_tail(const struct zmesh_mod_host_api *host,
				   uint8_t *buf, size_t cap, size_t *off)
{
	uint8_t mid_buf[9];
	uint8_t b_one = 0x01U;

	tp_build_ctrl_mesh_id(host, mid_buf);
	return tp_tlv_put_vendor_sub(buf, cap, off, 0x01U, mid_buf, 9U) &&
	       tp_tlv_put_vendor_sub(buf, cap, off, 0xA8U, &b_one, 1U) &&
	       tp_tlv_put_vendor_sub(buf, cap, off, 0x68U, host->local_al_mac, 6U);
}

static int tp_send_cmdu(const struct zmesh_mod_host_api *host,
			const uint8_t dst_mac[6], uint16_t msg_type,
			uint16_t mid, uint8_t flags,
			const uint8_t *tlv_buf, size_t tlv_len)
{
	if (!host || !dst_mac)
		return -1;
	if (host->send_cmdu_frag) {
		uint8_t f = (tlv_len <= 1460U) ? (uint8_t)(flags | ZMESH_1905_FLAG_LAST_FRAG) : flags;
		return host->send_cmdu_frag(host->host_ctx, dst_mac,
					    msg_type, mid, f, tlv_buf, tlv_len);
	}
	if (host->send_l2) {
		size_t total = ZMESH_1905_HDR_LEN + tlv_len + 3U;
		if (total > sizeof(g_tx_l2_buf))
			return -1;
		g_tx_l2_buf[0] = 0x00U;
		g_tx_l2_buf[1] = 0x00U;
		tp_wr_be16(g_tx_l2_buf + 2U, msg_type);
		tp_wr_be16(g_tx_l2_buf + 4U, mid);
		g_tx_l2_buf[6] = 0x00U;
		g_tx_l2_buf[7] = (uint8_t)(flags | ZMESH_1905_FLAG_LAST_FRAG);
		if (tlv_len > 0U && tlv_buf)
			memcpy(g_tx_l2_buf + ZMESH_1905_HDR_LEN, tlv_buf, tlv_len);
		g_tx_l2_buf[ZMESH_1905_HDR_LEN + tlv_len] = 0x00U;
		g_tx_l2_buf[ZMESH_1905_HDR_LEN + tlv_len + 1U] = 0x00U;
		g_tx_l2_buf[ZMESH_1905_HDR_LEN + tlv_len + 2U] = 0x00U;
		return host->send_l2(host->host_ctx, dst_mac, ZMESH_ETH_P_1905,
				     g_tx_l2_buf, total);
	}
	return -1;
}

/* =========================================================================
 * 4. TP-Link Token, Keys, PTK Derivation, AES-CBC Key Wrap & AES-128-CCM
 * ========================================================================= */

static void tp_ensure_keys(void)
{
	struct timespec ts;
	uint64_t base_pn = (1ULL << 52);

	if (g_tp.keys_ready)
		return;
	zmesh_rng_bytes(g_tp.ucast_key, 16U);
	zmesh_rng_bytes(g_tp.mcast_key, 16U);
	g_tp.ucast_key[0] |= 0x01U;
	g_tp.mcast_key[0] |= 0x02U;
	if (clock_gettime(CLOCK_REALTIME, &ts) == 0 && ts.tv_sec > 1700000000LL)
		base_pn = ((uint64_t)ts.tv_sec) << 20;
	g_tp.ucast_pn = base_pn;
	g_tp.mcast_pn = base_pn;
	g_tp.keys_ready = true;
}

static const char *tp_state_dir(void)
{
	const char *env = getenv("ZMESH_STATE_DIR");
	return (env && env[0]) ? env : "/etc/zmesh";
}

static __attribute__((noinline)) void tp_ensure_token_salt(void)
{
	static const char hex[] = "0123456789abcdef";
	char dir[224], path[256], tmp[272];
	uint8_t raw[32];
	bool loaded = false;
	int fd;
	size_t i;

	if (g_tp.salt_ready)
		return;
	(void)snprintf(dir, sizeof(dir), "%s", tp_state_dir());
	(void)snprintf(path, sizeof(path), "%s/tpds_secret.bin", dir);
	fd = open(path, O_RDONLY);
	if (fd >= 0) {
		ssize_t nr = read(fd, raw, sizeof(raw));
		(void)close(fd);
		if (nr == (ssize_t)sizeof(raw))
			loaded = true;
	}
	if (!loaded) {
		zmesh_rng_bytes(raw, sizeof(raw));
		(void)mkdir(dir, 0700);
		(void)snprintf(tmp, sizeof(tmp), "%s/tpds_secret.bin.tmp", dir);
		fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
		if (fd >= 0) {
			ssize_t nw = write(fd, raw, sizeof(raw));
			(void)close(fd);
			if (nw == (ssize_t)sizeof(raw))
				(void)rename(tmp, path);
			else
				(void)unlink(tmp);
		}
	}
	memcpy(g_tp.token_salt, raw, 16U);
	for (i = 0U; i < 16U; ++i) {
		g_tp.fallback_bh_key[i * 2U]      = hex[(raw[16U + i] >> 4) & 0x0FU];
		g_tp.fallback_bh_key[i * 2U + 1U] = hex[raw[16U + i] & 0x0FU];
	}
	g_tp.fallback_bh_key[32] = '\0';
	zmesh_wipe_secret(raw, sizeof(raw));
	g_tp.salt_ready = true;
}

static __attribute__((noinline)) void tp_load_auth_peers(void)
{
	char path[256], line[64];
	FILE *fp;

	if (g_tp.auth_peers_loaded)
		return;
	g_tp.auth_peers_loaded = true;
	g_tp.auth_peer_count = 0U;
	(void)snprintf(path, sizeof(path), "%s/tpds_peers.list", tp_state_dir());
	fp = fopen(path, "r");
	if (!fp)
		return;
	while (g_tp.auth_peer_count < ZMESH_MAX_NODES && fgets(line, sizeof(line), fp)) {
		uint8_t mac[6];
		if (zmesh_parse_mac(line, mac) && !zmesh_mac_is_zero(mac) && (mac[0] & 1U) == 0U) {
			memcpy(g_tp.auth_peers[g_tp.auth_peer_count], mac, 6U);
			g_tp.auth_peer_count++;
		}
	}
	(void)fclose(fp);
}

static __attribute__((noinline)) void tp_save_auth_peers(void)
{
	char dir[224], path[256], tmp[272];
	int fd;
	FILE *fp;
	size_t i;

	(void)snprintf(dir, sizeof(dir), "%s", tp_state_dir());
	(void)mkdir(dir, 0700);
	(void)snprintf(path, sizeof(path), "%s/tpds_peers.list", dir);
	(void)snprintf(tmp, sizeof(tmp), "%s/tpds_peers.list.tmp", dir);
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		return;
	fp = fdopen(fd, "w");
	if (!fp) {
		(void)close(fd);
		(void)unlink(tmp);
		return;
	}
	for (i = 0U; i < g_tp.auth_peer_count; ++i) {
		(void)fprintf(fp, "%02X:%02X:%02X:%02X:%02X:%02X\n",
			      (unsigned)g_tp.auth_peers[i][0], (unsigned)g_tp.auth_peers[i][1],
			      (unsigned)g_tp.auth_peers[i][2], (unsigned)g_tp.auth_peers[i][3],
			      (unsigned)g_tp.auth_peers[i][4], (unsigned)g_tp.auth_peers[i][5]);
	}
	(void)fclose(fp);
	(void)rename(tmp, path);
}

static bool tp_is_auth_peer(const uint8_t mac[6])
{
	size_t i;

	if (!mac || zmesh_mac_is_zero(mac))
		return false;
	tp_load_auth_peers();
	for (i = 0U; i < g_tp.auth_peer_count; ++i) {
		if (memcmp(g_tp.auth_peers[i], mac, 6U) == 0)
			return true;
	}
	return false;
}

static void tp_record_auth_peer(const uint8_t mac[6])
{
	if (!mac || zmesh_mac_is_zero(mac) || (mac[0] & 1U) != 0U)
		return;
	if (tp_is_auth_peer(mac))
		return;
	if (g_tp.auth_peer_count >= ZMESH_MAX_NODES)
		return;
	memcpy(g_tp.auth_peers[g_tp.auth_peer_count], mac, 6U);
	g_tp.auth_peer_count++;
	tp_save_auth_peers();
}

static void tp_forget_auth_peer(const uint8_t mac[6])
{
	size_t i;

	if (!mac || zmesh_mac_is_zero(mac))
		return;
	tp_load_auth_peers();
	for (i = 0U; i < g_tp.auth_peer_count; ++i) {
		if (memcmp(g_tp.auth_peers[i], mac, 6U) == 0) {
			if (i + 1U < g_tp.auth_peer_count)
				memmove(g_tp.auth_peers[i], g_tp.auth_peers[i + 1U],
					(g_tp.auth_peer_count - i - 1U) * 6U);
			g_tp.auth_peer_count--;
			tp_save_auth_peers();
			return;
		}
	}
}

/* Controller identity token: salted with persisted 128-bit per-controller CSPRNG salt */
static void tp_build_identity_token(const struct zmesh_mod_host_api *host,
				    const char *ssid_opt,
				    uint8_t tok_out[32])
{
	const char *ssid = (ssid_opt && ssid_opt[0] != '\0') ? ssid_opt : NULL;
	uint8_t seed[80];
	size_t slen;

	tp_ensure_token_salt();
	if (!ssid && host && host->ssid[0] != '\0')
		ssid = host->ssid;
	if (!ssid)
		ssid = "ZWRT";

	slen = strlen(ssid);
	if (slen > 32U)
		slen = 32U;
	memcpy(seed, "ZWRT-TP-TOKEN!", 14U);
	memcpy(seed + 14U, host->local_al_mac, 6U);
	memcpy(seed + 20U, g_tp.token_salt, sizeof(g_tp.token_salt));
	memcpy(seed + 20U + sizeof(g_tp.token_salt), ssid, slen);
	zmesh_hash256_oneshot(seed, 20U + sizeof(g_tp.token_salt) + slen, tok_out);
	zmesh_wipe_secret(seed, sizeof(seed));
}

#define TP_MAX_TOKEN_SEEDS  16U

struct tp_token_seed_cache {
	char    seeds[TP_MAX_TOKEN_SEEDS][33];
	uint8_t count;
	char    last_host_ssid[33];
	time_t  mtime_zmesh;
	time_t  mtime_zte;
	bool    has_zmesh;
	bool    has_zte;
	bool    loaded;
};

static struct tp_token_seed_cache g_tp_seeds;

static void tp_seed_add(const char *val)
{
	size_t len, i;

	if (!val || g_tp_seeds.count >= TP_MAX_TOKEN_SEEDS)
		return;
	while (*val == ' ' || *val == '\t' || *val == '\r' || *val == '\n')
		val++;
	len = strlen(val);
	while (len > 0U && (val[len - 1U] == ' ' || val[len - 1U] == '\t' ||
			    val[len - 1U] == '\r' || val[len - 1U] == '\n'))
		len--;
	if (len == 0U || len > 32U)
		return;
	for (i = 0U; i < g_tp_seeds.count; ++i) {
		if (strlen(g_tp_seeds.seeds[i]) == len &&
		    memcmp(g_tp_seeds.seeds[i], val, len) == 0)
			return;
	}
	memcpy(g_tp_seeds.seeds[g_tp_seeds.count], val, len);
	g_tp_seeds.seeds[g_tp_seeds.count][len] = '\0';
	g_tp_seeds.count++;
}

static void tp_seed_add_words(const char *val)
{
	char tmp[256];
	char *p;

	if (!val || val[0] == '\0')
		return;
	(void)snprintf(tmp, sizeof(tmp), "%s", val);
	p = tmp;
	while (*p != '\0') {
		char *start;
		while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' ||
		       *p == ',' || *p == ';')
			p++;
		if (*p == '\0')
			break;
		start = p;
		while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\r' &&
		       *p != '\n' && *p != ',' && *p != ';')
			p++;
		if (*p != '\0') {
			*p = '\0';
			p++;
		}
		tp_seed_add(start);
	}
}

static bool tp_uci_parse_opt_line(const char *line, const char *opt_name,
				  char *out, size_t out_sz)
{
	const char *p = line;
	size_t olen = strlen(opt_name), vlen;
	char q = '\0';

	if (!out || out_sz == 0U)
		return false;
	while (*p == ' ' || *p == '\t')
		p++;
	if (strncmp(p, "option", 6U) != 0 || (p[6] != ' ' && p[6] != '\t'))
		return false;
	p += 6;
	while (*p == ' ' || *p == '\t')
		p++;
	if (strncmp(p, opt_name, olen) != 0 || (p[olen] != ' ' && p[olen] != '\t'))
		return false;
	p += olen;
	while (*p == ' ' || *p == '\t')
		p++;
	if (*p == '\'' || *p == '"') {
		q = *p++;
		vlen = 0U;
		while (p[vlen] != '\0' && p[vlen] != q && vlen + 1U < out_sz) {
			out[vlen] = p[vlen];
			vlen++;
		}
	} else {
		vlen = 0U;
		while (p[vlen] != '\0' && p[vlen] != '\r' && p[vlen] != '\n' &&
		       p[vlen] != '#' && vlen + 1U < out_sz) {
			out[vlen] = p[vlen];
			vlen++;
		}
		while (vlen > 0U && (out[vlen - 1U] == ' ' || out[vlen - 1U] == '\t'))
			vlen--;
	}
	out[vlen] = '\0';
	return (vlen > 0U);
}

static void tp_scan_uci_seeds(const char *path,
			      char *tp_tok, size_t tp_tok_sz,
			      char *ssid_5g, size_t ssid_5g_sz,
			      char *tp_hist, size_t tp_hist_sz,
			      char enr[][33], uint8_t *enr_cnt, uint8_t enr_max)
{
	FILE *fp;
	char line[384], val[256];

	fp = fopen(path, "r");
	if (!fp)
		return;
	while (fgets(line, sizeof(line), fp)) {
		if (tp_tok && tp_tok[0] == '\0' &&
		    tp_uci_parse_opt_line(line, "tp_token_ssid", tp_tok, tp_tok_sz)) {
			continue;
		} else if (ssid_5g && ssid_5g[0] == '\0' &&
			   tp_uci_parse_opt_line(line, "ssid_5g", ssid_5g, ssid_5g_sz)) {
			continue;
		} else if (tp_hist && tp_hist[0] == '\0' &&
			   tp_uci_parse_opt_line(line, "tp_token_hist", tp_hist, tp_hist_sz)) {
			continue;
		} else if (enr && enr_cnt && *enr_cnt < enr_max &&
			   tp_uci_parse_opt_line(line, "token_ssid", val, sizeof(val))) {
			size_t l = strlen(val);
			if (l > 0U && l <= 32U) {
				memcpy(enr[*enr_cnt], val, l + 1U);
				(*enr_cnt)++;
			}
		}
	}
	fclose(fp);
}

static void tp_refresh_token_seeds(const struct zmesh_mod_host_api *host)
{
	struct stat st_z, st_l;
	bool has_z = (stat("/etc/config/zmesh", &st_z) == 0);
	bool has_l = (stat("/etc/config/zte_mesh", &st_l) == 0);
	const char *hssid = (host && host->ssid[0] != '\0') ? host->ssid : "";
	const char *env_seeds;
	char z_tok[33] = "", z_5g[33] = "", z_hist[256] = "";
	char l_tok[33] = "", l_hist[256] = "";
	char l_enr[8][33];
	uint8_t l_enr_cnt = 0U, i;

	if (g_tp_seeds.loaded &&
	    g_tp_seeds.has_zmesh == has_z &&
	    g_tp_seeds.has_zte == has_l &&
	    (!has_z || g_tp_seeds.mtime_zmesh == st_z.st_mtime) &&
	    (!has_l || g_tp_seeds.mtime_zte == st_l.st_mtime) &&
	    strcmp(g_tp_seeds.last_host_ssid, hssid) == 0)
		return;

	memset(&g_tp_seeds, 0, sizeof(g_tp_seeds));
	g_tp_seeds.loaded = true;
	g_tp_seeds.has_zmesh = has_z;
	g_tp_seeds.has_zte = has_l;
	if (has_z)
		g_tp_seeds.mtime_zmesh = st_z.st_mtime;
	if (has_l)
		g_tp_seeds.mtime_zte = st_l.st_mtime;
	(void)snprintf(g_tp_seeds.last_host_ssid, sizeof(g_tp_seeds.last_host_ssid),
		       "%s", hssid);

	env_seeds = getenv("ZMESH_TP_TOKEN_SEEDS");
	if (env_seeds && env_seeds[0] != '\0')
		tp_seed_add_words(env_seeds);

	if (has_z)
		tp_scan_uci_seeds("/etc/config/zmesh", z_tok, sizeof(z_tok),
				  z_5g, sizeof(z_5g), z_hist, sizeof(z_hist),
				  NULL, NULL, 0U);
	if (has_l)
		tp_scan_uci_seeds("/etc/config/zte_mesh", l_tok, sizeof(l_tok),
				  NULL, 0U, l_hist, sizeof(l_hist),
				  l_enr, &l_enr_cnt, 8U);

	/* Priority: explicit migrated tp_token_ssid -> host->ssid -> ssid_5g -> hist -> enrolled -> ZWRT */
	tp_seed_add(z_tok);
	tp_seed_add(l_tok);
	tp_seed_add(hssid);
	tp_seed_add(z_5g);
	tp_seed_add_words(z_hist);
	tp_seed_add_words(l_hist);
	for (i = 0U; i < l_enr_cnt; ++i)
		tp_seed_add(l_enr[i]);
	tp_seed_add("ZWRT");
}

static const char *tp_pick_token_seed(const struct zmesh_mod_host_api *host,
				      uint8_t idx)
{
	tp_refresh_token_seeds(host);
	if (g_tp_seeds.count == 0U)
		return "ZWRT";
	return g_tp_seeds.seeds[idx % g_tp_seeds.count];
}

/* IEEE 802.11i-style PRF-SHA1 with UTF-32LE "Pairwise key expansion" (88B) */
static void tp_derive_ptk(const uint8_t pmk[32],
			  const uint8_t peer_nonce[32], const uint8_t peer_mac[6],
			  const uint8_t local_nonce[32], const uint8_t local_mac[6],
			  uint8_t ptk_out[20])
{
	static const char lbl[] = "Pairwise key expansion";
	uint8_t buf[88U + 1U + 76U + 1U];
	size_t off = 0U;
	size_t i;

	memset(buf, 0, sizeof(buf));
	for (i = 0U; i < 22U; ++i)
		buf[i * 4U] = (uint8_t)lbl[i];
	off = 88U;
	buf[off++] = 0x00U;

	if (memcmp(local_mac, peer_mac, 6U) < 0) {
		memcpy(buf + off, local_mac, 6U);
		memcpy(buf + off + 6U, peer_mac, 6U);
	} else {
		memcpy(buf + off, peer_mac, 6U);
		memcpy(buf + off + 6U, local_mac, 6U);
	}
	off += 12U;

	if (memcmp(local_nonce, peer_nonce, 32U) < 0) {
		memcpy(buf + off, local_nonce, 32U);
		memcpy(buf + off + 32U, peer_nonce, 32U);
	} else {
		memcpy(buf + off, peer_nonce, 32U);
		memcpy(buf + off + 32U, local_nonce, 32U);
	}
	off += 64U;
	buf[off++] = 0x00U;

	zmesh_hmac_sha1_oneshot(pmk, 32U, buf, off, ptk_out);
	zmesh_wipe_secret(buf, sizeof(buf));
}

static bool tp_aes_wrap_key16(const uint8_t kek[16], const uint8_t key16[16],
			      uint8_t out48[48])
{
	size_t clen = 0U;

	zmesh_rng_bytes(out48, 16U);
	if (zmesh_cbc128_seal_padded(kek, out48, key16, 16U,
				     out48 + 16U, 32U, &clen) != 0 ||
	    clen != 32U)
		return false;
	return true;
}

/*
 * Wrap an inner IEEE 1905.1 CMDU TLV body in TP-Link's AES-128-CCM envelope:
 *   TLV 0x0B sub=0x59 (37B AAD header) + TLV 0x0B sub=0x58 (PN[8]||0x00||CT||Tag16)
 * Byte-for-byte compatible with zte_mesh_1905.c:4877-4956, sent via host->send_cmdu_frag.
 */
static int tp_send_encrypted_cmdu(const struct zmesh_mod_host_api *host,
				  const uint8_t dst_mac[6], uint16_t mtype,
				  uint16_t mid, bool is_mcast,
				  uint8_t inner_tp_sub,
				  const uint8_t *inner_tlvs,
				  size_t inner_tlvs_len)
{
	uint8_t aad[37], sub59_val[6], pn_le[8], tag[16];
	size_t pt_len = inner_tlvs_len + 3U;
	size_t sub58_val_len, sub58_tlv_total, ct_tag_len, aoff, toff;
	uint64_t pn;
	const uint8_t *key;

	if (!host || !dst_mac || pt_len > sizeof(g_tx_enc_pt))
		return -1;
	tp_ensure_keys();

	if (inner_tlvs_len > 0U && inner_tlvs)
		memcpy(g_tx_enc_pt, inner_tlvs, inner_tlvs_len);
	g_tx_enc_pt[inner_tlvs_len] = 0x00U;
	g_tx_enc_pt[inner_tlvs_len + 1U] = 0x00U;
	g_tx_enc_pt[inner_tlvs_len + 2U] = 0x00U;

	pn = is_mcast ? ++g_tp.mcast_pn : ++g_tp.ucast_pn;
	tp_wr_le64(pn_le, pn);
	key = is_mcast ? g_tp.mcast_key : g_tp.ucast_key;

	ct_tag_len = pt_len + 16U;
	sub58_val_len = 9U + ct_tag_len;
	sub58_tlv_total = 3U + 6U + sub58_val_len;

	/* 37B AAD: Eth[14] || CMDU_hdr[8] || sub=0x59 TLV[15] */
	memcpy(aad, dst_mac, 6U);
	memcpy(aad + 6U, host->local_al_mac, 6U);
	aad[12] = 0x89U;
	aad[13] = 0x3AU;
	aad[14] = 0x00U;
	aad[15] = 0x00U;
	tp_wr_be16(aad + 16U, mtype);
	tp_wr_be16(aad + 18U, mid);
	aad[20] = 0x00U;
	aad[21] = ZMESH_1905_FLAG_LAST_FRAG;

	sub59_val[0] = 0x01U; /* crypt_ver = 1 */
	tp_wr_be16(sub59_val + 1U, 37U);
	tp_wr_be16(sub59_val + 3U, (uint16_t)sub58_tlv_total);
	sub59_val[5] = inner_tp_sub;

	aoff = 22U;
	if (!tp_tlv_put_vendor_sub(aad, sizeof(aad), &aoff, 0x59U, sub59_val, 6U) ||
	    aoff != 37U)
		return -1;

	if (zmesh_aes128_ccm_encrypt(key, pn_le, 8U, aad, 37U,
				     g_tx_enc_pt, pt_len,
				     g_tx_enc_ct, tag, 16U) != 0)
		return -1;

	if (15U + 18U + ct_tag_len > sizeof(g_tx_enc_tlvs))
		return -1;

	/* TLV 1: sub=0x59 (15 bytes copied verbatim from AAD) */
	memcpy(g_tx_enc_tlvs, aad + 22U, 15U);
	toff = 15U;

	/* TLV 2: sub=0x58 = 0x0B | BE16(6+9+ct_tag_len) | OUI | 0x58 | BE16(9+ct_tag_len) | PN[8] | 0x00 | CT | Tag16 */
	g_tx_enc_tlvs[toff] = ZMESH_TLV_VENDOR_SPECIFIC;
	tp_wr_be16(g_tx_enc_tlvs + toff + 1U, (uint16_t)(6U + 9U + ct_tag_len));
	memcpy(g_tx_enc_tlvs + toff + 3U, TPDS_OUI, 3U);
	g_tx_enc_tlvs[toff + 6U] = 0x58U;
	tp_wr_be16(g_tx_enc_tlvs + toff + 7U, (uint16_t)(9U + ct_tag_len));
	memcpy(g_tx_enc_tlvs + toff + 9U, pn_le, 8U);
	g_tx_enc_tlvs[toff + 17U] = 0x00U;
	memcpy(g_tx_enc_tlvs + toff + 18U, g_tx_enc_ct, pt_len);
	memcpy(g_tx_enc_tlvs + toff + 18U + pt_len, tag, 16U);
	toff += 18U + ct_tag_len;

	if (!is_mcast) {
		struct tp_peer_ctx *p = tp_find_peer(dst_mac, dst_mac);
		if (p)
			p->tx_pn = pn;
	}
	return tp_send_cmdu(host, dst_mac, mtype, mid, ZMESH_1905_FLAG_LAST_FRAG,
			    g_tx_enc_tlvs, toff);
}

static bool tp_is_sub59_header(const uint8_t *tlv_buf, size_t tlv_len)
{
	uint16_t l59;

	if (!tlv_buf || tlv_len < 15U || tlv_buf[0] != ZMESH_TLV_VENDOR_SPECIFIC)
		return false;
	l59 = tp_rd_be16(tlv_buf + 1U);
	return l59 >= 12U && (3U + (size_t)l59 <= tlv_len) &&
	       memcmp(tlv_buf + 3U, TPDS_OUI, 3U) == 0 &&
	       tlv_buf[6] == 0x59U;
}

static bool tp_try_decrypt_cmdu(const struct zmesh_mod_host_api *host,
				const uint8_t src_mac[6], uint16_t msg_type,
				uint16_t mid, uint8_t flags,
				const uint8_t *tlv_buf, size_t tlv_len,
				uint8_t *plain_tlvs, size_t plain_cap,
				size_t *plain_len_out, uint64_t *pn_out,
				bool *used_mcast_out)
{
	uint16_t l59, s59_len, aad_len, l58, s58_len;
	size_t t58_off, rem, ct_len, vlen;
	const uint8_t *v59, *t58, *pn, *ct, *tag;
	uint8_t aad[160];
	const uint8_t *dst_cands[2];
	const uint8_t *key_cands[2];
	uint8_t flag_cands[3];
	size_t nflags = 0U, di, fi, ki;
	bool ok = false, matched_mcast = false;

	if (!host || !g_tp.keys_ready || !tlv_buf || !plain_tlvs || !plain_len_out)
		return false;
	if (tlv_len < 15U + 18U || tlv_buf[0] != ZMESH_TLV_VENDOR_SPECIFIC)
		return false;
	l59 = tp_rd_be16(tlv_buf + 1U);
	if (l59 < 12U || 3U + (size_t)l59 > tlv_len)
		return false;
	if (memcmp(tlv_buf + 3U, TPDS_OUI, 3U) != 0 || tlv_buf[6] != 0x59U)
		return false;
	s59_len = tp_rd_be16(tlv_buf + 7U);
	if (s59_len < 6U || 6U + (size_t)s59_len > (size_t)l59)
		return false;
	v59 = tlv_buf + 9U;
	if (v59[0] != 0x01U)
		return false;

	aad_len = tp_rd_be16(v59 + 1U);
	if (aad_len < 22U || aad_len > sizeof(aad))
		return false;
	t58_off = (size_t)(aad_len - 22U);
	if (t58_off >= tlv_len)
		return false;
	rem = tlv_len - t58_off;
	if (rem < 18U)
		return false;
	t58 = tlv_buf + t58_off;
	if (t58[0] != ZMESH_TLV_VENDOR_SPECIFIC)
		return false;
	l58 = tp_rd_be16(t58 + 1U);
	if (l58 < 6U + 9U + 16U || 3U + (size_t)l58 > rem)
		return false;
	if (memcmp(t58 + 3U, TPDS_OUI, 3U) != 0 || t58[6] != 0x58U)
		return false;
	s58_len = tp_rd_be16(t58 + 7U);
	if (s58_len < 9U + 16U || 6U + (size_t)s58_len > (size_t)l58)
		return false;

	pn = t58 + 9U;
	ct = t58 + 18U;
	ct_len = (size_t)(s58_len - 9U - 16U);
	tag = ct + ct_len;
	if (ct_len > plain_cap)
		return false;

	memcpy(aad + 6U, src_mac, 6U);
	aad[12] = 0x89U;
	aad[13] = 0x3AU;
	aad[14] = 0x00U;
	aad[15] = 0x00U;
	tp_wr_be16(aad + 16U, msg_type);
	tp_wr_be16(aad + 18U, mid);
	aad[20] = 0x00U;
	if (t58_off > 0U)
		memcpy(aad + 22U, tlv_buf, t58_off);

	dst_cands[0] = host->local_al_mac;
	dst_cands[1] = ZMESH_1905_MCAST_MAC;
	key_cands[0] = g_tp.ucast_key;
	key_cands[1] = g_tp.mcast_key;

	flag_cands[nflags++] = flags;
	if (flags != ZMESH_1905_FLAG_LAST_FRAG)
		flag_cands[nflags++] = ZMESH_1905_FLAG_LAST_FRAG;
	if (flags != 0x00U)
		flag_cands[nflags++] = 0x00U;

	for (di = 0U; di < 2U && !ok; ++di) {
		memcpy(aad, dst_cands[di], 6U);
		for (fi = 0U; fi < nflags && !ok; ++fi) {
			aad[21] = flag_cands[fi];
			for (ki = 0U; ki < 2U && !ok; ++ki) {
				size_t idx = (di == 0U) ? ki : (1U - ki);
				if (zmesh_aes128_ccm_decrypt(key_cands[idx], pn, 8U,
							     aad, aad_len,
							     ct, ct_len, tag, 16U,
							     plain_tlvs) == 0) {
					ok = true;
					matched_mcast = (idx == 1U);
				}
			}
		}
	}
	if (!ok)
		return false;

	/* Trim at End-of-Message TLV */
	vlen = 0U;
	while (vlen + 3U <= ct_len) {
		uint8_t t = plain_tlvs[vlen];
		uint16_t l = tp_rd_be16(plain_tlvs + vlen + 1U);
		if (t == ZMESH_TLV_EOM && l == 0U)
			break;
		if (vlen + 3U + (size_t)l > ct_len)
			break;
		vlen += 3U + (size_t)l;
	}
	*plain_len_out = vlen;
	if (pn_out)
		*pn_out = tp_rd_le64(pn);
	if (used_mcast_out)
		*used_mcast_out = matched_mcast;
	return true;
}

/* =========================================================================
 * 5. TP-Link Control & Telemetry Senders (0x4C, 0x0000, 0x6A, Wireless Sync)
 * ========================================================================= */

static int tp_send_passthrough_ds(const struct zmesh_mod_host_api *host,
				  const uint8_t dst_mac[6],
				  const char *req_id, const char *json)
{
	size_t poff = 0U, ioff = 0U;
	uint8_t dir = 0x00U;
	size_t id_len, j_len;

	if (!host || !dst_mac || !req_id || !json)
		return -1;
	id_len = strlen(req_id);
	j_len = strlen(json) + 1U; /* include NUL for TP-Link jsonObjectFromString */
	if (id_len == 0U || id_len > 31U || j_len > 1080U)
		return -1;
	if (!tp_sub_tlv_put(g_ds_pay, sizeof(g_ds_pay), &poff, 0x02U, req_id, (uint16_t)id_len) ||
	    !tp_sub_tlv_put(g_ds_pay, sizeof(g_ds_pay), &poff, 0x03U, &dir, 1U) ||
	    !tp_sub_tlv_put(g_ds_pay, sizeof(g_ds_pay), &poff, 0x04U, json, (uint16_t)j_len) ||
	    poff + 3U > sizeof(g_ds_pay))
		return -1;
	g_ds_pay[poff++] = 0x00U;
	g_ds_pay[poff++] = 0x00U;
	g_ds_pay[poff++] = 0x00U;

	if (!tp_tlv_put_vendor_sub(g_ds_inner, sizeof(g_ds_inner), &ioff, 0x6AU, g_ds_pay, (uint16_t)poff) ||
	    !tp_tlv_put_common_tail(host, g_ds_inner, sizeof(g_ds_inner), &ioff))
		return -1;
	return tp_send_encrypted_cmdu(host, dst_mac, ZMESH_CMDU_VENDOR_SPECIFIC,
				      tp_next_mid(host), false, 0x6AU, g_ds_inner, ioff);
}

static void tp_send_bh_info_inform(const struct zmesh_mod_host_api *host)
{
	uint8_t bh[102], mid_buf[9], inner[256];
	size_t ioff = 0U, i;
	uint8_t nsta = 0U;

	if (!host)
		return;
	memset(bh, 0, sizeof(bh));
	bh[0] = 0x03U; /* bh_info version 3 */
	bh[3] = 0x00U; /* distance2cap = 0 (CAP) */
	bh[4] = 0x01U; /* is_controller = 1 */
	bh[6] = 0x00U; /* linkmap = 0 */
	memcpy(bh + 7U, host->local_al_mac, 6U);
	bh[13] = 0xE8U; /* LE16 rate2cap = 1000 Mbps */
	bh[14] = 0x03U;
	memcpy(bh + 15U, host->local_al_mac, 6U);
	bh[21] = 0x03U; /* wan_status = 3 (online + Internet) */
	bh[22] = 0x00U;
	tp_build_ctrl_mesh_id(host, mid_buf);
	memcpy(bh + 23U, mid_buf + 1U, 8U);

	for (i = 0U; i < ZMESH_MAX_NODES && nsta < 8U; ++i) {
		if (!g_tp_peers[i].used || !g_tp_peers[i].uplink_confirmed)
			continue;
		memcpy(bh + 54U + (size_t)nsta * 6U, g_tp_peers[i].al_mac, 6U);
		++nsta;
	}
	bh[53] = nsta;

	if (tp_tlv_put_vendor_sub(inner, sizeof(inner), &ioff, 0x4CU, bh, sizeof(bh)) &&
	    tp_tlv_put_common_tail(host, inner, sizeof(inner), &ioff)) {
		(void)tp_send_encrypted_cmdu(host, ZMESH_1905_MCAST_MAC,
					     ZMESH_CMDU_VENDOR_SPECIFIC,
					     tp_next_mid(host), true,
					     0x4CU, inner, ioff);
	}
}

static void tp_send_cap_discovery(const struct zmesh_mod_host_api *host)
{
	uint8_t tlvs[256], mid_buf[9];
	uint8_t sup_svc[2] = { 0x01U, 0x00U };
	uint8_t b_one = 0x01U;
	uint8_t ver6[3] = { 0x00U, 0x00U, 0x06U };
	uint8_t prod_st[4] = { 0x00U, 0x00U, 0x00U, 0x22U };
	size_t off = 0U;

	if (!host)
		return;
	tp_build_ctrl_mesh_id(host, mid_buf);
	if (tp_tlv_put(tlvs, sizeof(tlvs), &off, ZMESH_TLV_AL_MAC, host->local_al_mac, 6U) &&
	    tp_tlv_put(tlvs, sizeof(tlvs), &off, ZMESH_TLV_MAC_ADDR, host->local_al_mac, 6U) &&
	    tp_tlv_put_vendor_sub(tlvs, sizeof(tlvs), &off, 0x92U, &b_one, 1U) &&
	    tp_tlv_put_vendor_sub(tlvs, sizeof(tlvs), &off, 0x01U, mid_buf, 9U) &&
	    tp_tlv_put(tlvs, sizeof(tlvs), &off, ZMESH_TLV_SUPPORTED_SERVICE, sup_svc, 2U) &&
	    tp_tlv_put_vendor_sub(tlvs, sizeof(tlvs), &off, 0x02U, ver6, 3U) &&
	    tp_tlv_put_vendor_sub(tlvs, sizeof(tlvs), &off, 0xA8U, &b_one, 1U) &&
	    tp_tlv_put_vendor_sub(tlvs, sizeof(tlvs), &off, 0xA7U, prod_st, 4U) &&
	    tp_tlv_put_vendor_sub(tlvs, sizeof(tlvs), &off, 0x68U, host->local_al_mac, 6U)) {
		(void)tp_send_cmdu(host, ZMESH_1905_MCAST_MAC,
				   ZMESH_CMDU_TOPO_DISCOVERY,
				   tp_next_mid(host), ZMESH_1905_FLAG_LAST_FRAG,
				   tlvs, off);
	}
}

static void tp_sync_cap_to_re_topo_db(const struct zmesh_mod_host_api *host,
				      const uint8_t dst_mac[6], bool do_set)
{
	char mac_key[16], json[256];
	const uint8_t *m;

	if (!host || !dst_mac)
		return;
	m = host->local_al_mac;
	(void)snprintf(mac_key, sizeof(mac_key), "%02X%02X%02X%02X%02X%02X",
		       (unsigned)m[0], (unsigned)m[1], (unsigned)m[2],
		       (unsigned)m[3], (unsigned)m[4], (unsigned)m[5]);
	if (!do_set) {
		(void)snprintf(json, sizeof(json),
			       "{\"method\":\"add\",\"mapd\":{\"table\":\"topology_db\","
			       "\"name\":\"%s\",\"para\":{\"mac\":\"%s\",\"name\":\"ZWRT\",\"model\":\"ZWRT\"}}}",
			       mac_key, mac_key);
		(void)tp_send_passthrough_ds(host, dst_mac, "1", json);
	} else {
		(void)snprintf(json, sizeof(json),
			       "{\"method\":\"set\",\"mapd\":{\"%s\":{\"mac\":\"%s\",\"name\":\"ZWRT\",\"model\":\"ZWRT\"}}}",
			       mac_key, mac_key);
		(void)tp_send_passthrough_ds(host, dst_mac, "2", json);
	}
}

static void tp_send_wlan_get(const struct zmesh_mod_host_api *host,
			     const struct tp_peer_ctx *peer)
{
	if (!host || !peer)
		return;
	if (peer->wlan_no_bs) {
		(void)tp_send_passthrough_ds(host, peer->src_mac, "wlan_get_2",
			"{\"method\":\"get\",\"wireless\":{\"name\":[\"wlan_host_2g\",\"wlan_host_5g\"]}}");
	} else {
		(void)tp_send_passthrough_ds(host, peer->src_mac, "wlan_get",
			"{\"method\":\"get\",\"wireless\":{\"name\":[\"wlan_bs\",\"wlan_host_2g\",\"wlan_host_5g\"]}}");
	}
}

static void tp_send_mapd_get(const struct zmesh_mod_host_api *host,
			     const struct tp_peer_ctx *peer)
{
	if (!host || !peer)
		return;
	if (peer->mapd_no_guest) {
		(void)tp_send_passthrough_ds(host, peer->src_mac, "sta_mapd_2",
			"{\"method\":\"get\",\"mapd\":{\"name\":[\"wlan_sta_list_2g\",\"wlan_sta_list_5g\"]}}");
	} else {
		(void)tp_send_passthrough_ds(host, peer->src_mac, "sta_mapd",
			"{\"method\":\"get\",\"mapd\":{\"name\":[\"wlan_sta_list_2g\",\"wlan_sta_list_5g\",\"wlan_sta_list_guest\"]}}");
	}
}

static const char *tp_auth_str_from_akm(uint8_t akm_mask, bool compat_psk)
{
	if (!compat_psk && (akm_mask & 0x02U))
		return "3"; /* WPA2-PSK / WPA3-SAE */
	return "0"; /* WPA-PSK / WPA2-PSK */
}

static int tp_fmt_host_band_fields(char *dst, size_t cap,
				   const struct zmesh_mod_host_api *host,
				   bool is_bs, bool bs_en, bool is_5g, bool compat_psk)
{
	char essid[132], ekey[132];
	const char *ssid = "ZWRT";
	const char *key = "";
	uint8_t akm = 0x01U;
	bool has_key;
	int n;

	if (host) {
		ssid = (host->ssid[0] != '\0') ? host->ssid : "ZWRT";
		akm = host->akm_mask;
		key = host->passphrase;
		if (is_5g && host->split_band && host->ssid_5g[0] != '\0') {
			ssid = host->ssid_5g;
			if (host->passphrase_5g[0] != '\0')
				key = host->passphrase_5g;
			if (host->akm_mask_5g != 0U)
				akm = host->akm_mask_5g;
		}
		if (akm & 0x04U)
			key = "";
	}
	has_key = (key[0] != '\0');

	zmesh_json_escape(essid, sizeof(essid), ssid);
	zmesh_json_escape(ekey, sizeof(ekey), key);

	if (is_bs) {
		if (has_key) {
			n = snprintf(dst, cap,
				     "\"bs_enable\":\"%s\",\"wifi_enable\":\"1\","
				     "\"ssid\":\"%s\",\"ssidbrd\":\"1\","
				     "\"encryption\":\"1\",\"key\":\"%s\",\"auth\":\"%s\",\"cipher\":\"1\"",
				     bs_en ? "1" : "0", essid, ekey,
				     tp_auth_str_from_akm(akm, compat_psk));
		} else {
			n = snprintf(dst, cap,
				     "\"bs_enable\":\"%s\",\"wifi_enable\":\"1\","
				     "\"ssid\":\"%s\",\"ssidbrd\":\"1\","
				     "\"encryption\":\"0\",\"key\":\"\"",
				     bs_en ? "1" : "0", essid);
		}
	} else {
		if (has_key) {
			n = snprintf(dst, cap,
				     "\"enable\":\"1\",\"ssid\":\"%s\",\"ssidbrd\":\"1\","
				     "\"encryption\":\"1\",\"key\":\"%s\",\"auth\":\"%s\",\"cipher\":\"1\"",
				     essid, ekey,
				     tp_auth_str_from_akm(akm, compat_psk));
		} else {
			n = snprintf(dst, cap,
				     "\"enable\":\"1\",\"ssid\":\"%s\",\"ssidbrd\":\"1\","
				     "\"encryption\":\"0\",\"key\":\"\"",
				     essid);
		}
	}
	zmesh_wipe_secret(ekey, sizeof(ekey));
	return n;
}

static int tp_build_wireless_json(const struct zmesh_mod_host_api *host,
				  bool for_m8, bool compat_psk, bool bands_only,
				  char *out, size_t out_cap)
{
	char f_bs[340], f_2g[320], f_5g[320];
	int n_bs = 0, n_2g, n_5g, jn = -1;
	bool bs_en;

	if (!host || !out || out_cap == 0U)
		return -1;
	bs_en = !host->split_band;
	if (!bands_only)
		n_bs = tp_fmt_host_band_fields(f_bs, sizeof(f_bs), host, true, bs_en, false, compat_psk);
	n_2g = tp_fmt_host_band_fields(f_2g, sizeof(f_2g), host, false, false, false, compat_psk);
	n_5g = tp_fmt_host_band_fields(f_5g, sizeof(f_5g), host, false, false, true, compat_psk);

	if ((!bands_only && (n_bs <= 0 || (size_t)n_bs >= sizeof(f_bs))) ||
	    n_2g <= 0 || (size_t)n_2g >= sizeof(f_2g) ||
	    n_5g <= 0 || (size_t)n_5g >= sizeof(f_5g)) {
		jn = -1;
	} else if (for_m8) {
		jn = snprintf(out, out_cap,
			      "{\"wifi-web\":{\"wlan_bs\":{%s},\"wlan_host_2g\":{%s},\"wlan_host_5g\":{%s}}}",
			      f_bs, f_2g, f_5g);
	} else if (bands_only) {
		jn = snprintf(out, out_cap,
			      "{\"method\":\"set\",\"wireless\":{\"wlan_host_2g\":{%s},\"wlan_host_5g\":{%s}}}",
			      f_2g, f_5g);
	} else {
		jn = snprintf(out, out_cap,
			      "{\"method\":\"set\",\"wireless\":{\"wlan_bs\":{%s},\"wlan_host_2g\":{%s},\"wlan_host_5g\":{%s}}}",
			      f_bs, f_2g, f_5g);
	}

	zmesh_wipe_secret(f_bs, sizeof(f_bs));
	zmesh_wipe_secret(f_2g, sizeof(f_2g));
	zmesh_wipe_secret(f_5g, sizeof(f_5g));
	if (jn <= 0 || (size_t)jn >= out_cap)
		return -1;
	return jn;
}

static int tp_send_wireless_config_peer(const struct zmesh_mod_host_api *host,
					const struct tp_peer_ctx *peer,
					bool compat_psk, bool bands_only)
{
	const char *rid;
	int jn, rc;

	if (!host || !peer || !peer->pw_ready)
		return -1;
	jn = tp_build_wireless_json(host, false, compat_psk, bands_only,
				    g_wlan_json, sizeof(g_wlan_json));
	if (jn <= 0 || (size_t)jn >= sizeof(g_wlan_json)) {
		zmesh_wipe_secret(g_wlan_json, sizeof(g_wlan_json));
		return -1;
	}
	rid = compat_psk ? "wlan_set_c" : (bands_only ? "wlan_set_2" : "wlan_set");
	rc = tp_send_passthrough_ds(host, peer->src_mac, rid, g_wlan_json);
	zmesh_wipe_secret(g_wlan_json, sizeof(g_wlan_json));
	return rc;
}

/* =========================================================================
 * 6. WSC 2.0 8-Step Engine (M1..M7->M8 + WSC_Done) for TP-Link Pairing
 * ========================================================================= */

static bool tp_wsc_put(uint8_t *buf, size_t cap, size_t *off,
		       uint16_t attr, const void *val, uint16_t len)
{
	if (!buf || !off || *off + 4U + (size_t)len > cap)
		return false;
	tp_wr_be16(buf + *off, attr);
	tp_wr_be16(buf + *off + 2U, len);
	if (len > 0U && val)
		memcpy(buf + *off + 4U, val, len);
	*off += 4U + (size_t)len;
	return true;
}

static bool tp_wsc_put_u8(uint8_t *buf, size_t cap, size_t *off,
			  uint16_t attr, uint8_t v)
{
	return tp_wsc_put(buf, cap, off, attr, &v, 1U);
}

static bool tp_wsc_put_be16(uint8_t *buf, size_t cap, size_t *off,
			    uint16_t attr, uint16_t v)
{
	uint8_t b[2];

	tp_wr_be16(b, v);
	return tp_wsc_put(buf, cap, off, attr, b, 2U);
}

static void tp_wsc_hmac2(const uint8_t key[32],
			 const uint8_t *a, size_t alen,
			 const uint8_t *b, size_t blen,
			 uint8_t out[32])
{
	struct zmesh_span sp[2];

	sp[0].ptr = a; sp[0].n = alen;
	sp[1].ptr = b; sp[1].n = blen;
	zmesh_mac256_spans(key, 32U, sp, 2U, out);
}

static void tp_wsc_derive_psk12_pbc(const uint8_t auth_key[32],
				    uint8_t psk1[16], uint8_t psk2[16])
{
	uint8_t full[32];

	zmesh_mac256_oneshot(auth_key, 32U, "0000", 4U, full);
	memcpy(psk1, full, 16U);
	memcpy(psk2, full, 16U);
	zmesh_wipe_secret(full, sizeof(full));
}

static void tp_wsc_secret_hash(const uint8_t auth_key[32],
			       const uint8_t snonce[16],
			       const uint8_t psk[16],
			       const uint8_t pke[ZMESH_MODP1536_LEN],
			       const uint8_t pkr[ZMESH_MODP1536_LEN],
			       uint8_t hash_out[32])
{
	struct zmesh_span sp[4];

	sp[0].ptr = snonce; sp[0].n = 16U;
	sp[1].ptr = psk;    sp[1].n = 16U;
	sp[2].ptr = pke;    sp[2].n = ZMESH_MODP1536_LEN;
	sp[3].ptr = pkr;    sp[3].n = ZMESH_MODP1536_LEN;
	zmesh_mac256_spans(auth_key, 32U, sp, 4U, hash_out);
}

static void tp_wsc_clear_sess(struct tp_wsc_sess *s)
{
	if (s)
		zmesh_wipe_secret(s, sizeof(*s));
}

static struct tp_wsc_sess *tp_wsc_find_by_src(const uint8_t src_mac[6],
					      uint64_t now_ms)
{
	size_t i;

	for (i = 0U; i < TP_MAX_WSC_SESS; ++i) {
		if (!g_tp_wsc[i].used)
			continue;
		if (now_ms > g_tp_wsc[i].ts_ms &&
		    (now_ms - g_tp_wsc[i].ts_ms) > TP_WSC_TIMEOUT_MS) {
			tp_wsc_clear_sess(&g_tp_wsc[i]);
			continue;
		}
		if (memcmp(g_tp_wsc[i].src_mac, src_mac, 6U) == 0)
			return &g_tp_wsc[i];
	}
	return NULL;
}

static struct tp_wsc_sess *tp_wsc_find_sess(const uint8_t src_mac[6],
					    const uint8_t n2[16],
					    uint64_t now_ms)
{
	size_t i;

	for (i = 0U; i < TP_MAX_WSC_SESS; ++i) {
		if (!g_tp_wsc[i].used)
			continue;
		if (now_ms > g_tp_wsc[i].ts_ms &&
		    (now_ms - g_tp_wsc[i].ts_ms) > TP_WSC_TIMEOUT_MS) {
			tp_wsc_clear_sess(&g_tp_wsc[i]);
			continue;
		}
		if (memcmp(g_tp_wsc[i].n2, n2, 16U) == 0 &&
		    (memcmp(g_tp_wsc[i].src_mac, src_mac, 6U) == 0 ||
		     memcmp(g_tp_wsc[i].al_mac, src_mac, 6U) == 0))
			return &g_tp_wsc[i];
	}
	return NULL;
}

static struct tp_wsc_sess *tp_wsc_alloc_sess(const uint8_t src_mac[6],
					     const uint8_t al_mac[6],
					     uint64_t now_ms)
{
	size_t i, oldest_i = 0U;
	uint64_t oldest_ms = UINT64_MAX;

	for (i = 0U; i < TP_MAX_WSC_SESS; ++i) {
		if (g_tp_wsc[i].used && now_ms > g_tp_wsc[i].ts_ms &&
		    (now_ms - g_tp_wsc[i].ts_ms) > TP_WSC_TIMEOUT_MS)
			tp_wsc_clear_sess(&g_tp_wsc[i]);
	}
	for (i = 0U; i < TP_MAX_WSC_SESS; ++i) {
		if (g_tp_wsc[i].used &&
		    (memcmp(g_tp_wsc[i].src_mac, src_mac, 6U) == 0 ||
		     memcmp(g_tp_wsc[i].al_mac, al_mac, 6U) == 0)) {
			tp_wsc_clear_sess(&g_tp_wsc[i]);
			return &g_tp_wsc[i];
		}
	}
	for (i = 0U; i < TP_MAX_WSC_SESS; ++i) {
		if (!g_tp_wsc[i].used)
			return &g_tp_wsc[i];
		if (g_tp_wsc[i].ts_ms < oldest_ms) {
			oldest_ms = g_tp_wsc[i].ts_ms;
			oldest_i = i;
		}
	}
	tp_wsc_clear_sess(&g_tp_wsc[oldest_i]);
	return &g_tp_wsc[oldest_i];
}

static uint8_t tp_wsc_peek_msg_type(const uint8_t *wsc, size_t len)
{
	size_t off = 0U;

	while (off + 4U <= len) {
		uint16_t attr = tp_rd_be16(wsc + off);
		uint16_t alen = tp_rd_be16(wsc + off + 2U);
		if (off + 4U + (size_t)alen > len)
			break;
		if (attr == 0x1022U && alen == 1U)
			return wsc[off + 4U];
		off += 4U + (size_t)alen;
	}
	return 0U;
}

static bool tp_wsc_put_m8_credential(const struct zmesh_mod_host_api *host,
				     const struct tp_wsc_sess *s,
				     uint8_t *plain, size_t plain_cap,
				     size_t *poff)
{
	static uint8_t cred[1152];
	static uint8_t uncomp[1280];
	static uint8_t cfg_blob[840];
	static uint8_t tp_cfg[864];
	static char jbuf[1088];
	static const uint8_t tp_ver[12] = {
		0x00U, 0x0AU, 0xEBU, 0x00U, 0x00U, 0x02U, 0x02U,
		0x04U, 0x00U, 0x02U, 0x00U, 0x00U
	};
	uint8_t mid_buf[9], tp_v1[25], tp_tok[42], tp_cap[16];
	char bh_ssid[9];
	tp_ensure_token_salt();
	const char *ssid = (host->ssid[0] != '\0') ? host->ssid : "ZWRT";
	const char *bh_key = (!(host->akm_mask & 0x04U) && strlen(host->passphrase) >= 8U)
			     ? host->passphrase : g_tp.fallback_bh_key;
	size_t coff = 0U, mod_payload_len, uncomp_len, lzma_len, cfg_blob_len;
	uint32_t pkr_crc;
	int jn;
	bool ok;

	tp_build_ctrl_mesh_id(host, mid_buf);
	memcpy(bh_ssid, mid_buf + 1U, 8U);
	bh_ssid[8] = '\0';

	/* 1. CSM v1 wireless JSON container (84B hdr + 34B mod hdr + JSON) + LZMA1 */
	jn = tp_build_wireless_json(host, true, false, false, jbuf, sizeof(jbuf));
	if (jn <= 0 || (size_t)jn >= sizeof(jbuf)) {
		zmesh_wipe_secret(jbuf, sizeof(jbuf));
		return false;
	}
	mod_payload_len = 34U + (size_t)jn;
	uncomp_len = 84U + mod_payload_len;
	if (uncomp_len > sizeof(uncomp)) {
		zmesh_wipe_secret(jbuf, sizeof(jbuf));
		return false;
	}
	memset(uncomp, 0, 84U + 34U);
	tp_wr_be16(uncomp + 80U, 1U);
	tp_wr_be16(uncomp + 82U, (uint16_t)mod_payload_len);
	memcpy(uncomp + 84U, "wireless", 8U);
	tp_wr_be16(uncomp + 116U, (uint16_t)jn);
	memcpy(uncomp + 118U, jbuf, (size_t)jn);
	zmesh_md5_oneshot(uncomp + 84U, mod_payload_len, uncomp);

	lzma_len = zmesh_lzma1_compress(uncomp, uncomp_len,
					cfg_blob + 8U, sizeof(cfg_blob) - 8U);
	zmesh_wipe_secret(uncomp, sizeof(uncomp));
	zmesh_wipe_secret(jbuf, sizeof(jbuf));
	if (lzma_len == 0U || 8U + lzma_len > sizeof(cfg_blob)) {
		zmesh_wipe_secret(cfg_blob, sizeof(cfg_blob));
		return false;
	}
	tp_wr_be32(cfg_blob, (uint32_t)uncomp_len);
	tp_wr_be32(cfg_blob + 4U, (uint32_t)lzma_len);
	cfg_blob_len = 8U + lzma_len;

	/* 2. 0x1049 V1 Identity IE: CRC-32(PKr, 192) LE bytes at [9+4,6,8,10] */
	tp_v1[0] = 0x00U; tp_v1[1] = 0x0AU; tp_v1[2] = 0xEBU;
	tp_v1[3] = 0x00U; tp_v1[4] = 0x00U; tp_v1[5] = 0x02U; tp_v1[6] = 0x01U;
	tp_v1[7] = 0x01U; tp_v1[8] = 0x10U;
	zmesh_rng_bytes(tp_v1 + 9U, 16U);
	pkr_crc = zmesh_crc32(s->pkr, ZMESH_MODP1536_LEN);
	tp_v1[9U + 4U]  = (uint8_t)(pkr_crc & 0xFFU);
	tp_v1[9U + 6U]  = (uint8_t)((pkr_crc >> 8) & 0xFFU);
	tp_v1[9U + 8U]  = (uint8_t)((pkr_crc >> 16) & 0xFFU);
	tp_v1[9U + 10U] = (uint8_t)((pkr_crc >> 24) & 0xFFU);

	/* 3. 0x1049 V2 sub 0x03 (32B wired identity_token) */
	tp_tok[0] = 0x00U; tp_tok[1] = 0x0AU; tp_tok[2] = 0xEBU;
	tp_tok[3] = 0x00U; tp_tok[4] = 0x00U; tp_tok[5] = 0x02U; tp_tok[6] = 0x02U;
	tp_tok[7] = 0x03U; tp_tok[8] = 0x00U; tp_tok[9] = 0x20U;
	tp_build_identity_token(host, ssid, tp_tok + 10U);

	/* 4. 0x1049 V2 sub 0x02 (WPS_TP_ID_JSON_CONFIG) */
	if (12U + cfg_blob_len > sizeof(tp_cfg)) {
		zmesh_wipe_secret(cfg_blob, sizeof(cfg_blob));
		return false;
	}
	tp_cfg[0] = 0x00U; tp_cfg[1] = 0x0AU; tp_cfg[2] = 0xEBU;
	tp_cfg[3] = 0x00U; tp_cfg[4] = 0x00U; tp_cfg[5] = 0x02U; tp_cfg[6] = 0x02U;
	tp_cfg[7] = 0x02U;
	tp_wr_be16(tp_cfg + 8U, (uint16_t)(cfg_blob_len + 2U));
	tp_wr_be16(tp_cfg + 10U, (uint16_t)cfg_blob_len);
	memcpy(tp_cfg + 12U, cfg_blob, cfg_blob_len);

	/* 5. Assemble 0x100E Credential container */
	ok = tp_wsc_put_u8(cred, sizeof(cred), &coff, 0x1026U, 1U) &&
	     tp_wsc_put(cred, sizeof(cred), &coff, 0x1045U, bh_ssid, 8U) &&
	     tp_wsc_put_be16(cred, sizeof(cred), &coff, 0x1003U, 0x0020U) &&
	     tp_wsc_put_be16(cred, sizeof(cred), &coff, 0x100FU, 0x0008U) &&
	     tp_wsc_put(cred, sizeof(cred), &coff, 0x1027U, bh_key, (uint16_t)strlen(bh_key)) &&
	     tp_wsc_put(cred, sizeof(cred), &coff, 0x1049U, tp_v1, sizeof(tp_v1)) &&
	     tp_wsc_put(cred, sizeof(cred), &coff, 0x1049U, tp_tok, sizeof(tp_tok)) &&
	     tp_wsc_put(cred, sizeof(cred), &coff, 0x1049U, tp_ver, sizeof(tp_ver)) &&
	     tp_wsc_put(cred, sizeof(cred), &coff, 0x1049U, tp_cfg, (uint16_t)(12U + cfg_blob_len)) &&
	     tp_wsc_put(cred, sizeof(cred), &coff, 0x1020U, s->m1_mac, 6U) &&
	     tp_wsc_put(plain, plain_cap, poff, 0x100EU, cred, (uint16_t)coff);

	/* 6. Outside 0x100E: 0x1049 V2 sub 0x06 (cap_al_mac) */
	if (ok) {
		tp_cap[0] = 0x00U; tp_cap[1] = 0x0AU; tp_cap[2] = 0xEBU;
		tp_cap[3] = 0x00U; tp_cap[4] = 0x00U; tp_cap[5] = 0x02U; tp_cap[6] = 0x02U;
		tp_cap[7] = 0x06U; tp_cap[8] = 0x00U; tp_cap[9] = 0x06U;
		memcpy(tp_cap + 10U, host->local_al_mac, 6U);
		ok = tp_wsc_put(plain, plain_cap, poff, 0x1049U, tp_cap, sizeof(tp_cap));
	}

	zmesh_wipe_secret(cred, sizeof(cred));
	zmesh_wipe_secret(tp_cfg, sizeof(tp_cfg));
	zmesh_wipe_secret(cfg_blob, sizeof(cfg_blob));
	zmesh_wipe_secret(tp_tok, sizeof(tp_tok));
	return ok;
}

static void tp_wsc_send_reply(const struct zmesh_mod_host_api *host,
			      const uint8_t dst_mac[6], uint16_t rx_mid,
			      const uint8_t *opt_ruid,
			      const uint8_t *wsc_msg, size_t wsc_len)
{
	uint8_t b_one = 0x01U;
	size_t toff = 0U;

	if (!tp_tlv_put_vendor_sub(g_wsc_tlvs, sizeof(g_wsc_tlvs), &toff, 0x92U, &b_one, 1U))
		return;
	if (opt_ruid &&
	    !tp_tlv_put(g_wsc_tlvs, sizeof(g_wsc_tlvs), &toff, ZMESH_TLV_AP_RADIO_ID, opt_ruid, 6U))
		return;
	if (!tp_tlv_put(g_wsc_tlvs, sizeof(g_wsc_tlvs), &toff, ZMESH_TLV_WSC, wsc_msg, (uint16_t)wsc_len) ||
	    !tp_tlv_put_common_tail(host, g_wsc_tlvs, sizeof(g_wsc_tlvs), &toff))
		return;
	(void)tp_send_cmdu(host, dst_mac, ZMESH_CMDU_AP_AUTOCFG_WSC,
			   rx_mid, 0U, g_wsc_tlvs, toff);
}

static void tp_handle_wsc_m1(const struct zmesh_mod_host_api *host,
			     const uint8_t src_mac[6], const uint8_t al_mac[6],
			     const uint8_t *opt_ruid, uint16_t rx_mid,
			     const uint8_t *m1, size_t m1_len)
{
	static const uint8_t dev_type[8] = { 0x00U, 0x06U, 0x00U, 0x50U, 0xF2U, 0x04U, 0x00U, 0x01U };
	static const uint8_t os_ver[4] = { 0x80U, 0x00U, 0x00U, 0x01U };
	uint8_t m1_mac[6], n1[16], n2[16], uuid_r[16];
	uint8_t priv_r[ZMESH_MODP1536_LEN], pub_r[ZMESH_MODP1536_LEN];
	uint8_t pke[ZMESH_MODP1536_LEN], shared[ZMESH_MODP1536_LEN];
	uint8_t auth_key[32], kw_key[16], hmac[32];
	uint8_t rf_bands = 0x01U;
	uint16_t auth_flags = 0x0021U;
	bool has_mac = false, has_n1 = false, has_pke = false;
	size_t off = 0U, moff = 0U;
	struct tp_wsc_sess *s;
	uint64_t now_ms = tp_now_ms(host);

	while (off + 4U <= m1_len) {
		uint16_t attr = tp_rd_be16(m1 + off);
		uint16_t alen = tp_rd_be16(m1 + off + 2U);
		const uint8_t *av;
		if (off + 4U + (size_t)alen > m1_len)
			return;
		av = m1 + off + 4U;
		if (attr == 0x1020U && alen == 6U) {
			memcpy(m1_mac, av, 6U);
			has_mac = true;
		} else if (attr == 0x101AU && alen == 16U) {
			memcpy(n1, av, 16U);
			has_n1 = true;
		} else if (attr == 0x1032U && alen == ZMESH_MODP1536_LEN) {
			memcpy(pke, av, ZMESH_MODP1536_LEN);
			has_pke = true;
		} else if (attr == 0x103CU && alen == 1U) {
			rf_bands = av[0];
		} else if (attr == 0x1004U && alen == 2U) {
			auth_flags = tp_rd_be16(av);
		}
		off += 4U + (size_t)alen;
	}
	if (!has_mac || !has_n1 || !has_pke)
		return;
	{
		const uint8_t *peer_id = (al_mac && !zmesh_mac_is_zero(al_mac)) ? al_mac : m1_mac;
		bool unbound = host->is_node_unbound &&
			       host->is_node_unbound(host->host_ctx, peer_id);
		struct zmesh_node_ir *existing;
		bool authorized;

		if (unbound && !host->pairing_open) {
			tp_forget_auth_peer(peer_id);
			return;
		}
		existing = host->find_node ? host->find_node(host->host_ctx, peer_id) : NULL;
		authorized = !unbound && ((existing && existing->encrypted_ready) ||
					  tp_is_auth_peer(peer_id) ||
					  tp_is_auth_peer(m1_mac));
		if (!host->pairing_open && !authorized)
			return;
	}

	zmesh_rng_bytes(priv_r, sizeof(priv_r));
	priv_r[0] |= 0x80U;
	priv_r[sizeof(priv_r) - 1U] |= 0x01U;
	if (zmesh_dh1536_pubkey(priv_r, pub_r) != 0 ||
	    zmesh_dh1536_shared(priv_r, pke, shared) != 0) {
		zmesh_wipe_secret(priv_r, sizeof(priv_r));
		zmesh_wipe_secret(shared, sizeof(shared));
		return;
	}
	zmesh_wipe_secret(priv_r, sizeof(priv_r));

	zmesh_rng_bytes(n2, sizeof(n2));
	zmesh_rng_bytes(uuid_r, sizeof(uuid_r));
	zmesh_wsc_kdf_keys(shared, n1, m1_mac, n2, auth_key, kw_key);
	zmesh_wipe_secret(shared, sizeof(shared));

	/* 8-step M2 without 0x1018 Encrypted Settings (matches zte_mesh_1905.c:1987-2020) */
	if (!tp_wsc_put_u8(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x104AU, 0x10U) ||
	    !tp_wsc_put_u8(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x1022U, TP_WSC_MSG_M2) ||
	    !tp_wsc_put(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x101AU, n1, 16U) ||
	    !tp_wsc_put(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x1039U, n2, 16U) ||
	    !tp_wsc_put(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x1048U, uuid_r, 16U) ||
	    !tp_wsc_put(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x1032U, pub_r, ZMESH_MODP1536_LEN) ||
	    !tp_wsc_put_be16(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x1004U, 0x0021U) ||
	    !tp_wsc_put_be16(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x1010U, 0x0009U) ||
	    !tp_wsc_put_u8(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x100DU, 0x01U) ||
	    !tp_wsc_put_be16(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x1008U, 0x2480U) ||
	    !tp_wsc_put(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x1021U, "ZWRT", 4U) ||
	    !tp_wsc_put(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x1023U, "ZXSLC SR1010", 12U) ||
	    !tp_wsc_put(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x1024U, "V3.0", 4U) ||
	    !tp_wsc_put(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x1042U, "00000000", 8U) ||
	    !tp_wsc_put(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x1054U, dev_type, 8U) ||
	    !tp_wsc_put(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x1011U, "ZWRT", 4U) ||
	    !tp_wsc_put_u8(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x103CU, rf_bands) ||
	    !tp_wsc_put_be16(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x1002U, 0x0000U) ||
	    !tp_wsc_put_be16(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x1009U, 0x0000U) ||
	    !tp_wsc_put_be16(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x1012U, 0x0004U) ||
	    !tp_wsc_put(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x102DU, os_ver, 4U) ||
	    !tp_wsc_put(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x1049U, TP_WSC_V2_EXT, sizeof(TP_WSC_V2_EXT)))
		goto out;

	tp_wsc_hmac2(auth_key, m1, m1_len, g_wsc_msg, moff, hmac);
	if (!tp_wsc_put(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x1005U, hmac, 8U))
		goto out;

	s = tp_wsc_alloc_sess(src_mac, al_mac, now_ms);
	if (s && moff <= sizeof(s->last_msg)) {
		s->used = true;
		s->stage = 2U;
		s->ts_ms = now_ms;
		memcpy(s->al_mac, al_mac, 6U);
		memcpy(s->src_mac, src_mac, 6U);
		memcpy(s->m1_mac, m1_mac, 6U);
		if (opt_ruid) {
			memcpy(s->ruid, opt_ruid, 6U);
			s->has_ruid = true;
		}
		s->rf_bands = rf_bands;
		s->auth_flags = auth_flags;
		memcpy(s->n1, n1, 16U);
		memcpy(s->n2, n2, 16U);
		memcpy(s->auth_key, auth_key, 32U);
		memcpy(s->kw_key, kw_key, 16U);
		memcpy(s->pke, pke, ZMESH_MODP1536_LEN);
		memcpy(s->pkr, pub_r, ZMESH_MODP1536_LEN);
		tp_wsc_derive_psk12_pbc(auth_key, s->psk1, s->psk2);
		zmesh_rng_bytes(s->r_s1, 16U);
		zmesh_rng_bytes(s->r_s2, 16U);
		memcpy(s->last_msg, g_wsc_msg, moff);
		s->last_msg_len = moff;
	}
	tp_wsc_send_reply(host, src_mac, rx_mid, opt_ruid, g_wsc_msg, moff);

out:
	zmesh_wipe_secret(auth_key, sizeof(auth_key));
	zmesh_wipe_secret(kw_key, sizeof(kw_key));
}

static void tp_handle_wsc_m3(const struct zmesh_mod_host_api *host,
			     const uint8_t src_mac[6], uint16_t rx_mid,
			     const uint8_t *m3, size_t m3_len)
{
	uint8_t n2[16], eh1[32], eh2[32], rx_auth[8], calc[32];
	uint8_t r_hash1[32], r_hash2[32], iv[16];
	bool has_n2 = false, has_eh1 = false, has_eh2 = false, has_auth = false;
	size_t off = 0U, auth_off = 0U, poff = 0U, clen = 0U, moff = 0U;
	struct tp_wsc_sess *s;
	uint64_t now_ms = tp_now_ms(host);

	while (off + 4U <= m3_len) {
		uint16_t attr = tp_rd_be16(m3 + off);
		uint16_t alen = tp_rd_be16(m3 + off + 2U);
		const uint8_t *av;
		if (off + 4U + (size_t)alen > m3_len)
			return;
		av = m3 + off + 4U;
		if (attr == 0x1039U && alen == 16U) {
			memcpy(n2, av, 16U); has_n2 = true;
		} else if (attr == 0x1014U && alen == 32U) {
			memcpy(eh1, av, 32U); has_eh1 = true;
		} else if (attr == 0x1015U && alen == 32U) {
			memcpy(eh2, av, 32U); has_eh2 = true;
		} else if (attr == 0x1005U && alen == 8U) {
			auth_off = off; memcpy(rx_auth, av, 8U); has_auth = true;
		}
		off += 4U + (size_t)alen;
	}
	if (!has_n2 || !has_eh1 || !has_eh2 || !has_auth || m3_len > 1024U)
		return;
	s = tp_wsc_find_sess(src_mac, n2, now_ms);
	if (!s || s->stage != 2U)
		return;
	tp_wsc_hmac2(s->auth_key, s->last_msg, s->last_msg_len, m3, auth_off, calc);
	if (!zmesh_consttime_eq(rx_auth, calc, 8U))
		return;

	memcpy(s->e_hash1, eh1, 32U);
	memcpy(s->e_hash2, eh2, 32U);
	tp_wsc_secret_hash(s->auth_key, s->r_s1, s->psk1, s->pke, s->pkr, r_hash1);
	tp_wsc_secret_hash(s->auth_key, s->r_s2, s->psk2, s->pke, s->pkr, r_hash2);

	zmesh_rng_bytes(iv, 16U);
	if (!tp_wsc_put(g_wsc_plain, sizeof(g_wsc_plain), &poff, 0x103FU, s->r_s1, 16U) ||
	    !tp_wsc_put(g_wsc_plain, sizeof(g_wsc_plain), &poff, 0x1049U, TP_WSC_V2_EXT, sizeof(TP_WSC_V2_EXT)))
		return;
	zmesh_mac256_oneshot(s->auth_key, 32U, g_wsc_plain, poff, calc);
	if (!tp_wsc_put(g_wsc_plain, sizeof(g_wsc_plain), &poff, 0x101EU, calc, 8U))
		return;

	memcpy(g_wsc_enc, iv, 16U);
	if (zmesh_cbc128_seal_padded(s->kw_key, iv, g_wsc_plain, poff,
				     g_wsc_enc + 16U, sizeof(g_wsc_enc) - 16U, &clen) != 0)
		return;
	zmesh_wipe_secret(g_wsc_plain, poff);

	if (!tp_wsc_put_u8(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x104AU, 0x10U) ||
	    !tp_wsc_put_u8(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x1022U, TP_WSC_MSG_M4) ||
	    !tp_wsc_put(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x101AU, s->n1, 16U) ||
	    !tp_wsc_put(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x103DU, r_hash1, 32U) ||
	    !tp_wsc_put(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x103EU, r_hash2, 32U) ||
	    !tp_wsc_put(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x1018U, g_wsc_enc, (uint16_t)(16U + clen)) ||
	    !tp_wsc_put(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x1049U, TP_WSC_V2_EXT, sizeof(TP_WSC_V2_EXT)))
		return;
	tp_wsc_hmac2(s->auth_key, m3, m3_len, g_wsc_msg, moff, calc);
	if (!tp_wsc_put(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x1005U, calc, 8U) ||
	    moff > sizeof(s->last_msg))
		return;

	s->stage = 4U;
	s->ts_ms = now_ms;
	memcpy(s->last_msg, g_wsc_msg, moff);
	s->last_msg_len = moff;
	tp_wsc_send_reply(host, src_mac, rx_mid, s->has_ruid ? s->ruid : NULL, g_wsc_msg, moff);
}

static void tp_handle_wsc_m5(const struct zmesh_mod_host_api *host,
			     const uint8_t src_mac[6], uint16_t rx_mid,
			     const uint8_t *m5, size_t m5_len)
{
	uint8_t n2[16], rx_auth[8], calc[32], es1[16], iv[16];
	const uint8_t *enc_ptr = NULL;
	size_t enc_len = 0U, off = 0U, auth_off = 0U, plen = 0U, soff = 0U;
	size_t poff = 0U, clen = 0U, moff = 0U;
	bool has_n2 = false, has_auth = false, has_es1 = false, kw_ok = false;
	struct tp_wsc_sess *s;
	uint64_t now_ms = tp_now_ms(host);

	while (off + 4U <= m5_len) {
		uint16_t attr = tp_rd_be16(m5 + off);
		uint16_t alen = tp_rd_be16(m5 + off + 2U);
		const uint8_t *av;
		if (off + 4U + (size_t)alen > m5_len)
			return;
		av = m5 + off + 4U;
		if (attr == 0x1039U && alen == 16U) {
			memcpy(n2, av, 16U); has_n2 = true;
		} else if (attr == 0x1018U && alen >= 32U) {
			enc_ptr = av; enc_len = alen;
		} else if (attr == 0x1005U && alen == 8U) {
			auth_off = off; memcpy(rx_auth, av, 8U); has_auth = true;
		}
		off += 4U + (size_t)alen;
	}
	if (!has_n2 || !enc_ptr || !has_auth || m5_len > 1024U)
		return;
	s = tp_wsc_find_sess(src_mac, n2, now_ms);
	if (!s || s->stage != 4U)
		return;
	tp_wsc_hmac2(s->auth_key, s->last_msg, s->last_msg_len, m5, auth_off, calc);
	if (!zmesh_consttime_eq(rx_auth, calc, 8U))
		return;
	if (zmesh_cbc128_open_padded(s->kw_key, enc_ptr, enc_ptr + 16U, enc_len - 16U,
				     g_wsc_plain, sizeof(g_wsc_plain), &plen) != 0)
		return;

	while (soff + 4U <= plen) {
		uint16_t sa = tp_rd_be16(g_wsc_plain + soff);
		uint16_t sl = tp_rd_be16(g_wsc_plain + soff + 2U);
		const uint8_t *sv;
		if (soff + 4U + (size_t)sl > plen)
			break;
		sv = g_wsc_plain + soff + 4U;
		if (sa == 0x1016U && sl == 16U) {
			memcpy(es1, sv, 16U); has_es1 = true;
		} else if (sa == 0x101EU && sl == 8U) {
			zmesh_mac256_oneshot(s->auth_key, 32U, g_wsc_plain, soff, calc);
			kw_ok = (zmesh_consttime_eq(sv, calc, 8U) != 0);
		}
		soff += 4U + (size_t)sl;
	}
	zmesh_wipe_secret(g_wsc_plain, plen);
	if (!has_es1 || !kw_ok)
		return;

	tp_wsc_secret_hash(s->auth_key, es1, s->psk1, s->pke, s->pkr, calc);
	zmesh_wipe_secret(es1, sizeof(es1));
	if (!zmesh_consttime_eq(calc, s->e_hash1, 32U))
		return;

	zmesh_rng_bytes(iv, 16U);
	if (!tp_wsc_put(g_wsc_plain, sizeof(g_wsc_plain), &poff, 0x1040U, s->r_s2, 16U) ||
	    !tp_wsc_put(g_wsc_plain, sizeof(g_wsc_plain), &poff, 0x1049U, TP_WSC_V2_EXT, sizeof(TP_WSC_V2_EXT)))
		return;
	zmesh_mac256_oneshot(s->auth_key, 32U, g_wsc_plain, poff, calc);
	if (!tp_wsc_put(g_wsc_plain, sizeof(g_wsc_plain), &poff, 0x101EU, calc, 8U))
		return;

	memcpy(g_wsc_enc, iv, 16U);
	if (zmesh_cbc128_seal_padded(s->kw_key, iv, g_wsc_plain, poff,
				     g_wsc_enc + 16U, sizeof(g_wsc_enc) - 16U, &clen) != 0)
		return;
	zmesh_wipe_secret(g_wsc_plain, poff);

	if (!tp_wsc_put_u8(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x104AU, 0x10U) ||
	    !tp_wsc_put_u8(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x1022U, TP_WSC_MSG_M6) ||
	    !tp_wsc_put(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x101AU, s->n1, 16U) ||
	    !tp_wsc_put(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x1018U, g_wsc_enc, (uint16_t)(16U + clen)) ||
	    !tp_wsc_put(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x1049U, TP_WSC_V2_EXT, sizeof(TP_WSC_V2_EXT)))
		return;
	tp_wsc_hmac2(s->auth_key, m5, m5_len, g_wsc_msg, moff, calc);
	if (!tp_wsc_put(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x1005U, calc, 8U) ||
	    moff > sizeof(s->last_msg))
		return;

	s->stage = 6U;
	s->ts_ms = now_ms;
	memcpy(s->last_msg, g_wsc_msg, moff);
	s->last_msg_len = moff;
	tp_wsc_send_reply(host, src_mac, rx_mid, s->has_ruid ? s->ruid : NULL, g_wsc_msg, moff);
}

static void tp_handle_wsc_m7(const struct zmesh_mod_host_api *host,
			     const uint8_t src_mac[6], uint16_t rx_mid,
			     const uint8_t *m7, size_t m7_len)
{
	uint8_t n2[16], rx_auth[8], calc[32], es2[16], iv[16];
	const uint8_t *enc_ptr = NULL;
	size_t enc_len = 0U, off = 0U, auth_off = 0U, plen = 0U, soff = 0U;
	size_t poff = 0U, clen = 0U, moff = 0U;
	bool has_n2 = false, has_auth = false, has_es2 = false, kw_ok = false;
	struct tp_wsc_sess *s;
	uint64_t now_ms = tp_now_ms(host);

	while (off + 4U <= m7_len) {
		uint16_t attr = tp_rd_be16(m7 + off);
		uint16_t alen = tp_rd_be16(m7 + off + 2U);
		const uint8_t *av;
		if (off + 4U + (size_t)alen > m7_len)
			return;
		av = m7 + off + 4U;
		if (attr == 0x1039U && alen == 16U) {
			memcpy(n2, av, 16U); has_n2 = true;
		} else if (attr == 0x1018U && alen >= 32U) {
			enc_ptr = av; enc_len = alen;
		} else if (attr == 0x1005U && alen == 8U) {
			auth_off = off; memcpy(rx_auth, av, 8U); has_auth = true;
		}
		off += 4U + (size_t)alen;
	}
	if (!has_n2 || !enc_ptr || !has_auth || m7_len > 1536U)
		return;
	s = tp_wsc_find_sess(src_mac, n2, now_ms);
	if (!s || s->stage != 6U)
		return;
	tp_wsc_hmac2(s->auth_key, s->last_msg, s->last_msg_len, m7, auth_off, calc);
	if (!zmesh_consttime_eq(rx_auth, calc, 8U))
		return;
	if (zmesh_cbc128_open_padded(s->kw_key, enc_ptr, enc_ptr + 16U, enc_len - 16U,
				     g_wsc_plain, sizeof(g_wsc_plain), &plen) != 0)
		return;

	while (soff + 4U <= plen) {
		uint16_t sa = tp_rd_be16(g_wsc_plain + soff);
		uint16_t sl = tp_rd_be16(g_wsc_plain + soff + 2U);
		const uint8_t *sv;
		if (soff + 4U + (size_t)sl > plen)
			break;
		sv = g_wsc_plain + soff + 4U;
		if (sa == 0x1017U && sl == 16U) {
			memcpy(es2, sv, 16U); has_es2 = true;
		} else if (sa == 0x101EU && sl == 8U) {
			zmesh_mac256_oneshot(s->auth_key, 32U, g_wsc_plain, soff, calc);
			kw_ok = (zmesh_consttime_eq(sv, calc, 8U) != 0);
		}
		soff += 4U + (size_t)sl;
	}
	zmesh_wipe_secret(g_wsc_plain, plen);
	if (!has_es2 || !kw_ok)
		return;

	tp_wsc_secret_hash(s->auth_key, es2, s->psk2, s->pke, s->pkr, calc);
	zmesh_wipe_secret(es2, sizeof(es2));
	if (!zmesh_consttime_eq(calc, s->e_hash2, 32U))
		return;

	if (!tp_wsc_put_m8_credential(host, s, g_wsc_plain, sizeof(g_wsc_plain), &poff) ||
	    !tp_wsc_put(g_wsc_plain, sizeof(g_wsc_plain), &poff, 0x1049U, TP_WSC_V2_EXT, sizeof(TP_WSC_V2_EXT))) {
		zmesh_wipe_secret(g_wsc_plain, sizeof(g_wsc_plain));
		return;
	}
	tp_record_auth_peer(!zmesh_mac_is_zero(s->al_mac) ? s->al_mac : s->m1_mac);
	zmesh_mac256_oneshot(s->auth_key, 32U, g_wsc_plain, poff, calc);
	if (!tp_wsc_put(g_wsc_plain, sizeof(g_wsc_plain), &poff, 0x101EU, calc, 8U)) {
		zmesh_wipe_secret(g_wsc_plain, sizeof(g_wsc_plain));
		return;
	}

	zmesh_rng_bytes(iv, 16U);
	memcpy(g_wsc_enc, iv, 16U);
	if (zmesh_cbc128_seal_padded(s->kw_key, iv, g_wsc_plain, poff,
				     g_wsc_enc + 16U, sizeof(g_wsc_enc) - 16U, &clen) != 0) {
		zmesh_wipe_secret(g_wsc_plain, sizeof(g_wsc_plain));
		return;
	}
	zmesh_wipe_secret(g_wsc_plain, poff);

	if (!tp_wsc_put_u8(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x104AU, 0x10U) ||
	    !tp_wsc_put_u8(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x1022U, TP_WSC_MSG_M8) ||
	    !tp_wsc_put(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x101AU, s->n1, 16U) ||
	    !tp_wsc_put(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x1018U, g_wsc_enc, (uint16_t)(16U + clen)) ||
	    !tp_wsc_put(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x1049U, TP_WSC_V2_EXT, sizeof(TP_WSC_V2_EXT)))
		return;
	tp_wsc_hmac2(s->auth_key, m7, m7_len, g_wsc_msg, moff, calc);
	if (!tp_wsc_put(g_wsc_msg, sizeof(g_wsc_msg), &moff, 0x1005U, calc, 8U))
		return;

	s->stage = 8U;
	s->ts_ms = now_ms;
	tp_wsc_send_reply(host, src_mac, rx_mid, s->has_ruid ? s->ruid : NULL, g_wsc_msg, moff);
}

static void tp_handle_wsc_done(const struct zmesh_mod_host_api *host,
			       const uint8_t src_mac[6], uint16_t rx_mid,
			       const uint8_t *msg, size_t msg_len)
{
	uint8_t n1[16], n2[16], ack[96];
	bool has_n1 = false, has_n2 = false;
	size_t off = 0U, ack_off = 0U;
	struct tp_wsc_sess *s;
	struct tp_peer_ctx *peer;
	uint64_t now_ms = tp_now_ms(host);

	while (off + 4U <= msg_len) {
		uint16_t attr = tp_rd_be16(msg + off);
		uint16_t alen = tp_rd_be16(msg + off + 2U);
		const uint8_t *av;
		if (off + 4U + (size_t)alen > msg_len)
			return;
		av = msg + off + 4U;
		if (attr == 0x101AU && alen == 16U) {
			memcpy(n1, av, 16U); has_n1 = true;
		} else if (attr == 0x1039U && alen == 16U) {
			memcpy(n2, av, 16U); has_n2 = true;
		}
		off += 4U + (size_t)alen;
	}
	if (!has_n1 || !has_n2)
		return;
	s = tp_wsc_find_sess(src_mac, n2, now_ms);
	if (!s || s->stage != 8U || memcmp(s->n1, n1, 16U) != 0)
		return;

	if (tp_wsc_put_u8(ack, sizeof(ack), &ack_off, 0x104AU, 0x10U) &&
	    tp_wsc_put_u8(ack, sizeof(ack), &ack_off, 0x1022U, TP_WSC_MSG_ACK) &&
	    tp_wsc_put(ack, sizeof(ack), &ack_off, 0x101AU, n1, 16U) &&
	    tp_wsc_put(ack, sizeof(ack), &ack_off, 0x1039U, n2, 16U) &&
	    tp_wsc_put(ack, sizeof(ack), &ack_off, 0x1049U, TP_WSC_V2_EXT, sizeof(TP_WSC_V2_EXT))) {
		tp_wsc_send_reply(host, src_mac, rx_mid, NULL, ack, ack_off);
	}
	peer = tp_find_or_alloc_peer(s->al_mac, src_mac, now_ms);
	if (peer)
		(void)tp_sync_node_ir(host, peer);
	tp_wsc_clear_sess(s);
}

/* =========================================================================
 * 7. Zero-Dependency Bounds-Checked JSON Scanner
 * ========================================================================= */

struct tp_jval {
	const char *start;
	const char *end;
	char        type; /* '{', '[', '"', 'n' */
};

static const char *tp_js_ws(const char *p, const char *end)
{
	while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
		++p;
	return p;
}

static const char *tp_js_parse(const char *p, const char *end,
			       struct tp_jval *out, int depth)
{
	if (!p || p >= end || depth > 16)
		return NULL;
	p = tp_js_ws(p, end);
	if (p >= end)
		return NULL;

	if (*p == '"') {
		const char *s = p++;
		while (p < end) {
			if (*p == '\\') {
				p += 2;
				if (p > end)
					return NULL;
				continue;
			}
			if (*p == '"') {
				++p;
				if (out) {
					out->start = s;
					out->end = p;
					out->type = '"';
				}
				return p;
			}
			++p;
		}
		return NULL;
	}

	if (*p == '{' || *p == '[') {
		char open_c = *p;
		char close_c = (open_c == '{') ? '}' : ']';
		const char *s = p++;
		p = tp_js_ws(p, end);
		if (p < end && *p == close_c) {
			++p;
			if (out) {
				out->start = s;
				out->end = p;
				out->type = open_c;
			}
			return p;
		}
		while (p < end) {
			p = tp_js_ws(p, end);
			if (open_c == '{') {
				p = tp_js_parse(p, end, NULL, depth + 1);
				if (!p)
					return NULL;
				p = tp_js_ws(p, end);
				if (p >= end || *p != ':')
					return NULL;
				++p;
			}
			p = tp_js_parse(p, end, NULL, depth + 1);
			if (!p)
				return NULL;
			p = tp_js_ws(p, end);
			if (p >= end)
				return NULL;
			if (*p == ',') {
				++p;
				continue;
			}
			if (*p == close_c) {
				++p;
				if (out) {
					out->start = s;
					out->end = p;
					out->type = open_c;
				}
				return p;
			}
			return NULL;
		}
		return NULL;
	}

	/* Scalar: number, true, false, null */
	{
		const char *s = p;
		while (p < end && *p != ',' && *p != '}' && *p != ']' &&
		       *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n')
			++p;
		if (p == s)
			return NULL;
		if (out) {
			out->start = s;
			out->end = p;
			out->type = 'n';
		}
		return p;
	}
}

static bool tp_js_as_str(const struct tp_jval *v, char *dst, size_t cap)
{
	const char *p, *e;
	size_t o = 0U;

	if (!dst || cap == 0U)
		return false;
	dst[0] = '\0';
	if (!v || !v->start || v->start >= v->end)
		return false;
	if (v->type == '"') {
		p = v->start + 1;
		e = v->end - 1;
		while (p < e && o + 1U < cap) {
			if (*p == '\\' && p + 1 < e) {
				++p;
				if (*p == 'n') dst[o++] = '\n';
				else if (*p == 'r') dst[o++] = '\r';
				else if (*p == 't') dst[o++] = '\t';
				else if (*p == 'u' && p + 4 < e) {
					int h0 = tp_hex_val(p[1]), h1 = tp_hex_val(p[2]);
					int h2 = tp_hex_val(p[3]), h3 = tp_hex_val(p[4]);
					if (h0 >= 0 && h1 >= 0 && h2 >= 0 && h3 >= 0) {
						unsigned cp = (unsigned)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
						if (cp >= 0x20U && cp < 0x7FU)
							dst[o++] = (char)cp;
						p += 4;
					}
				} else {
					dst[o++] = *p;
				}
				++p;
			} else {
				dst[o++] = *p++;
			}
		}
		dst[o] = '\0';
		return true;
	}
	if (v->type == 'n') {
		size_t n = (size_t)(v->end - v->start);
		if (n == 4U && memcmp(v->start, "null", 4U) == 0)
			return false;
		if (n >= cap)
			n = cap - 1U;
		memcpy(dst, v->start, n);
		dst[n] = '\0';
		return true;
	}
	return false;
}

static bool tp_js_as_int(const struct tp_jval *v, long *out_val)
{
	char tmp[32];
	char *ep = NULL;
	long x;

	if (!out_val || !tp_js_as_str(v, tmp, sizeof(tmp)) || !tmp[0])
		return false;
	x = strtol(tmp, &ep, 10);
	if (ep == tmp)
		return false;
	*out_val = x;
	return true;
}

static bool tp_js_obj_iter(const struct tp_jval *obj, const char **cursor,
			   char *key_out, size_t key_cap, struct tp_jval *val_out)
{
	const char *p, *end;
	struct tp_jval kv;

	if (!obj || obj->type != '{' || !cursor || !val_out)
		return false;
	end = obj->end - 1;
	p = (*cursor) ? *cursor : (obj->start + 1);
	p = tp_js_ws(p, end);
	if (p < end && *p == ',')
		p = tp_js_ws(p + 1, end);
	if (p >= end)
		return false;

	p = tp_js_parse(p, end, &kv, 0);
	if (!p || kv.type != '"')
		return false;
	p = tp_js_ws(p, end);
	if (p >= end || *p != ':')
		return false;
	++p;
	p = tp_js_parse(p, end, val_out, 0);
	if (!p)
		return false;
	if (key_out && key_cap > 0U)
		(void)tp_js_as_str(&kv, key_out, key_cap);
	*cursor = p;
	return true;
}

static bool tp_js_arr_iter(const struct tp_jval *arr, const char **cursor,
			   struct tp_jval *elem_out)
{
	const char *p, *end;

	if (!arr || arr->type != '[' || !cursor || !elem_out)
		return false;
	end = arr->end - 1;
	p = (*cursor) ? *cursor : (arr->start + 1);
	p = tp_js_ws(p, end);
	if (p < end && *p == ',')
		p = tp_js_ws(p + 1, end);
	if (p >= end)
		return false;
	p = tp_js_parse(p, end, elem_out, 0);
	if (!p)
		return false;
	*cursor = p;
	return true;
}

static bool tp_js_obj_get(const struct tp_jval *obj, const char *key,
			  struct tp_jval *val_out)
{
	const char *cur = NULL;
	char kbuf[64];
	struct tp_jval v;

	if (!obj || obj->type != '{' || !key || !val_out)
		return false;
	while (tp_js_obj_iter(obj, &cur, kbuf, sizeof(kbuf), &v)) {
		if (strcmp(kbuf, key) == 0) {
			*val_out = v;
			return true;
		}
	}
	return false;
}

static bool tp_js_get_first_str(const struct tp_jval *obj,
				const char *const *keys, size_t nkeys,
				char *out, size_t cap)
{
	size_t i;
	struct tp_jval v;

	for (i = 0U; i < nkeys; ++i) {
		if (tp_js_obj_get(obj, keys[i], &v) &&
		    tp_js_as_str(&v, out, cap) && out[0] != '\0')
			return true;
	}
	return false;
}

/* =========================================================================
 * 8. TPDS JSON Parsers -> Canonical IR (device_info, led, ports, wireless,
 *    mapd, hosts_info) + TLV 0x96 Q8.8 RSSI Decode
 * ========================================================================= */

static uint32_t tp_layout_code_to_mbps(const char *part)
{
	long c;

	if (!part || !part[0])
		return 1000U;
	c = strtol(part, NULL, 10);
	if (c == 5L) return 10000U;
	if (c == 4L) return 2500U;
	if (c == 3L) return 1000U;
	if (c == 2L) return 100U;
	if (c == 1L) return 10U;
	return (c >= 100L) ? (uint32_t)c : 1000U;
}

static uint32_t tp_nego_rate_to_mbps(const struct tp_jval *v, uint32_t max_mbps)
{
	char s[32];
	char *ep = NULL;
	double fv;
	long iv;

	if (!tp_js_as_str(v, s, sizeof(s)) || !s[0] || strcmp(s, "0") == 0)
		return 0U;
	fv = strtod(s, &ep);
	if (ep && (*ep == 'G' || *ep == 'g'))
		return (uint32_t)(fv * 1000.0 + 0.5);
	if (ep && (*ep == 'M' || *ep == 'm'))
		return (fv > 0.0) ? (uint32_t)(fv + 0.5) : 0U;
	iv = strtol(s, NULL, 10);
	if (iv <= 0L)
		return 0U;
	if (iv >= 10L)
		return (uint32_t)iv;
	if (iv == 5L) return 10000U;
	if (iv == 4L) return 2500U;
	if (iv == 3L) return 1000U;
	if (iv == 2L) return 100U;
	if (iv == 1L) return 10U;
	return (max_mbps > 0U) ? max_mbps : 1000U;
}

static int8_t tp_parse_json_rssi(const struct tp_jval *obj)
{
	static const char *const rkeys[3] = { "rssi", "sta_rssi", "rssi_dbm" };
	struct tp_jval v;
	long rv;
	size_t i;

	for (i = 0U; i < 3U; ++i) {
		if (tp_js_obj_get(obj, rkeys[i], &v) && tp_js_as_int(&v, &rv)) {
			if (rv < 0L && rv >= -105L)
				return (int8_t)rv;
			if (rv >= 15L && rv <= 105L)
				return (int8_t)(-rv);
		}
	}
	if (tp_js_obj_get(obj, "signal", &v) && tp_js_as_int(&v, &rv)) {
		if (rv < 0L && rv >= -105L)
			return (int8_t)rv;
	}
	return 0;
}

static struct tp_sta_cache *tp_sta_cache_get(struct tp_peer_ctx *peer,
					     const uint8_t mac[6], bool create)
{
	size_t i, oldest_i = 0U;
	uint64_t oldest_ms = UINT64_MAX;

	if (!peer || !mac || zmesh_mac_is_zero(mac))
		return NULL;
	for (i = 0U; i < TP_MAX_STA_CACHE; ++i) {
		if (peer->sta_cache[i].used &&
		    memcmp(peer->sta_cache[i].mac, mac, 6U) == 0)
			return &peer->sta_cache[i];
	}
	if (!create)
		return NULL;
	for (i = 0U; i < TP_MAX_STA_CACHE; ++i) {
		if (!peer->sta_cache[i].used) {
			memset(&peer->sta_cache[i], 0, sizeof(peer->sta_cache[i]));
			peer->sta_cache[i].used = true;
			memcpy(peer->sta_cache[i].mac, mac, 6U);
			return &peer->sta_cache[i];
		}
		if (peer->sta_cache[i].last_seen_ms < oldest_ms) {
			oldest_ms = peer->sta_cache[i].last_seen_ms;
			oldest_i = i;
		}
	}
	memset(&peer->sta_cache[oldest_i], 0, sizeof(peer->sta_cache[oldest_i]));
	peer->sta_cache[oldest_i].used = true;
	memcpy(peer->sta_cache[oldest_i].mac, mac, 6U);
	return &peer->sta_cache[oldest_i];
}

static void tp_parse_dev_info_json(struct tp_peer_ctx *peer,
				   struct zmesh_node_ir *node,
				   const struct tp_jval *root)
{
	static const char *const fw_k[5] = {
		"sw_version", "sw_ver", "firmware_version", "soft_ver", "softVer"
	};
	static const char *const hw_k[4] = {
		"hw_version", "hw_ver", "hardware_version", "hardVer"
	};
	static const char *const mod_k[5] = {
		"device_model", "model_name", "modelName", "device_name", "product_name"
	};
	static const char *const ip_k[2] = { "ip", "lan_ip" };
	static const char *const lay_k[2] = { "etherPortLayout", "ether_port_layout" };
	struct tp_jval info = *root, tmp, tmp2;
	char buf[64];

	if (tp_js_obj_get(root, "device_info", &tmp) && tmp.type == '{' &&
	    tp_js_obj_get(&tmp, "info", &tmp2) && tmp2.type == '{') {
		info = tmp2;
	} else if (tp_js_obj_get(root, "data", &tmp) && tmp.type == '{' &&
		   tp_js_obj_get(&tmp, "device_info", &tmp2) && tmp2.type == '{' &&
		   tp_js_obj_get(&tmp2, "info", &tmp) && tmp.type == '{') {
		info = tmp;
	} else if (tp_js_obj_get(root, "info", &tmp) && tmp.type == '{') {
		info = tmp;
	}
	if (info.type != '{')
		return;

	if (tp_js_get_first_str(&info, fw_k, 5U, buf, sizeof(buf)))
		tp_copy_str(node->fw_ver, sizeof(node->fw_ver), buf);
	if (tp_js_get_first_str(&info, hw_k, 4U, buf, sizeof(buf)))
		tp_copy_str(node->hw_ver, sizeof(node->hw_ver), buf);
	if (tp_js_get_first_str(&info, mod_k, 5U, buf, sizeof(buf)))
		tp_copy_str(node->model, sizeof(node->model), buf);
	if (tp_js_get_first_str(&info, ip_k, 2U, buf, sizeof(buf)) &&
	    strcmp(buf, "0.0.0.0") != 0 && strcmp(buf, "::") != 0)
		tp_copy_str(node->mgmt_ip, sizeof(node->mgmt_ip), buf);

	if (tp_js_get_first_str(&info, lay_k, 2U, buf, sizeof(buf))) {
		const char *p = buf;
		uint8_t cnt = 0U;
		tp_copy_str(node->eth_layout, sizeof(node->eth_layout), buf);
		while (*p && cnt < ZMESH_MAX_PORTS) {
			char part[16];
			size_t pi = 0U;
			while (*p && *p != '-' && pi + 1U < sizeof(part))
				part[pi++] = *p++;
			part[pi] = '\0';
			if (part[0])
				peer->layout_max[cnt++] = tp_layout_code_to_mbps(part);
			if (*p == '-')
				++p;
		}
		peer->layout_cnt = cnt;
		if (node->port_count == 0U && cnt > 0U) {
			uint8_t i;
			for (i = 0U; i < cnt; ++i) {
				struct zmesh_port_ir *pt = &node->ports[i];
				memset(pt, 0, sizeof(*pt));
				pt->slot = (uint8_t)(i + 1U);
				(void)snprintf(pt->ifname, sizeof(pt->ifname), "port%u", (unsigned)(i + 1U));
				if (peer->layout_max[i] >= 2500U)
					(void)snprintf(pt->label, sizeof(pt->label), "2.5G-%u", (unsigned)(i + 1U));
				else
					(void)snprintf(pt->label, sizeof(pt->label), "LAN%u", (unsigned)(i + 1U));
				tp_copy_str(pt->role, sizeof(pt->role), "lan");
				pt->max_speed_mbps = peer->layout_max[i];
			}
			node->port_count = cnt;
		}
	}
}

static void tp_parse_led_json(struct tp_peer_ctx *peer,
			      struct zmesh_node_ir *node,
			      const struct tp_jval *root)
{
	struct tp_jval cfg = *root, tmp, tmp2, v;
	char s[16];
	uint8_t lcaps = 0U;

	if (tp_js_obj_get(root, "led", &tmp) && tmp.type == '{' &&
	    tp_js_obj_get(&tmp, "config", &tmp2) && tmp2.type == '{') {
		cfg = tmp2;
	} else if (tp_js_obj_get(root, "data", &tmp) && tmp.type == '{' &&
		   tp_js_obj_get(&tmp, "led", &tmp2) && tmp2.type == '{' &&
		   tp_js_obj_get(&tmp2, "config", &tmp) && tmp.type == '{') {
		cfg = tmp;
	} else if (tp_js_obj_get(root, "config", &tmp) && tmp.type == '{') {
		cfg = tmp;
	}
	if (cfg.type != '{')
		return;

	if (tp_js_obj_get(&cfg, "mesh_led_enable", &v))
		lcaps |= 0x01U;
	if (tp_js_obj_get(&cfg, "sys_led_enable", &v))
		lcaps |= 0x02U;
	if (lcaps != 0U)
		peer->led_caps = lcaps;

	if (tp_js_obj_get(&cfg, "sys_led_enable", &v) && tp_js_as_str(&v, s, sizeof(s))) {
		node->light_state = (tp_strcasecmp(s, "on") == 0 ||
				     strcmp(s, "1") == 0 ||
				     tp_strcasecmp(s, "true") == 0) ? 1 : 0;
	} else if (tp_js_obj_get(&cfg, "mesh_led_enable", &v) && tp_js_as_str(&v, s, sizeof(s))) {
		node->light_state = (tp_strcasecmp(s, "on") == 0 ||
				     strcmp(s, "1") == 0 ||
				     tp_strcasecmp(s, "true") == 0) ? 1 : 0;
	}
}

static bool tp_is_flat_port_obj(const struct tp_jval *elem)
{
	struct tp_jval v;

	if (!elem || elem->type != '{')
		return false;
	if (tp_js_obj_get(elem, "phy_info", &v))
		return false;
	return tp_js_obj_get(elem, "phy_port", &v) ||
	       tp_js_obj_get(elem, "nego_rate", &v) ||
	       tp_js_obj_get(elem, "status", &v);
}

static void tp_parse_port_json(struct tp_peer_ctx *peer,
			       struct zmesh_node_ir *node,
			       const struct tp_jval *root)
{
	struct tp_jval pm = *root, tmp, tmp2, dinfo, phy_arr;
	bool has_phy_arr = false;
	const char *cur = NULL;
	struct tp_jval phy;
	uint8_t cnt = 0U, up_cnt = 0U;
	int only_up_i = -1;
	bool has_explicit_uplink = false;

	if (tp_js_obj_get(root, "port_manage", &tmp) && tmp.type == '{') {
		pm = tmp;
	} else if (tp_js_obj_get(root, "data", &tmp) && tmp.type == '{' &&
		   tp_js_obj_get(&tmp, "port_manage", &tmp2) && tmp2.type == '{') {
		pm = tmp2;
	}
	if (pm.type != '{')
		return;

	memset(&phy_arr, 0, sizeof(phy_arr));
	if (tp_js_obj_get(&pm, "dev_info", &dinfo)) {
		if (dinfo.type == '[') {
			const char *c2 = NULL;
			struct tp_jval first, dev;
			if (tp_js_arr_iter(&dinfo, &c2, &first)) {
				if (tp_is_flat_port_obj(&first)) {
					phy_arr = dinfo;
					has_phy_arr = true;
				} else {
					struct tp_jval matched, sole;
					size_t dcnt = 0U;
					bool got_match = false;
					memset(&matched, 0, sizeof(matched));
					memset(&sole, 0, sizeof(sole));
					c2 = NULL;
					while (tp_js_arr_iter(&dinfo, &c2, &dev)) {
						char mstr[32];
						uint8_t dmac[6];
						static const char *const mk[3] = { "mac", "dev_mac", "al_mac" };
						if (dev.type != '{')
							continue;
						if (dcnt == 0U)
							sole = dev;
						++dcnt;
						if (tp_js_get_first_str(&dev, mk, 3U, mstr, sizeof(mstr)) &&
						    tp_parse_any_mac(mstr, dmac) &&
						    tp_is_same_device_mac(dmac, peer->al_mac)) {
							matched = dev;
							got_match = true;
							break;
						}
					}
					if (!got_match && dcnt == 1U) {
						matched = sole;
						got_match = true;
					}
					if (got_match && tp_js_obj_get(&matched, "phy_info", &tmp) &&
					    tmp.type == '[') {
						phy_arr = tmp;
						has_phy_arr = true;
					}
				}
			}
		} else if (dinfo.type == '{') {
			const char *c2 = NULL;
			char kbuf[48];
			struct tp_jval dev, matched, sole;
			size_t dcnt = 0U;
			bool got_match = false;
			memset(&matched, 0, sizeof(matched));
			memset(&sole, 0, sizeof(sole));
			while (tp_js_obj_iter(&dinfo, &c2, kbuf, sizeof(kbuf), &dev)) {
				char mstr[32];
				uint8_t dmac[6];
				static const char *const mk[3] = { "mac", "dev_mac", "al_mac" };
				if (dev.type != '{')
					continue;
				if (dcnt == 0U)
					sole = dev;
				++dcnt;
				if (tp_js_get_first_str(&dev, mk, 3U, mstr, sizeof(mstr)) &&
				    tp_parse_any_mac(mstr, dmac) &&
				    tp_is_same_device_mac(dmac, peer->al_mac)) {
					matched = dev;
					got_match = true;
					break;
				}
			}
			if (!got_match && dcnt == 1U) {
				matched = sole;
				got_match = true;
			}
			if (got_match && tp_js_obj_get(&matched, "phy_info", &tmp) &&
			    tmp.type == '[') {
				phy_arr = tmp;
				has_phy_arr = true;
			}
		}
	} else if (tp_js_obj_get(&pm, "phy_info", &tmp) && tmp.type == '[') {
		phy_arr = tmp;
		has_phy_arr = true;
	}

	if (!has_phy_arr || phy_arr.type != '[')
		return;

	while (tp_js_arr_iter(&phy_arr, &cur, &phy) && cnt < ZMESH_MAX_PORTS) {
		struct tp_jval v;
		long p_idx = (long)cnt;
		uint32_t speed_cap = 0U, max_m = 1000U, spd_m = 0U;
		char st_s[16], r_s[16];
		long r_num = 0L;
		bool is_up = false, is_up_role = false;
		struct zmesh_port_ir *pt;

		if (phy.type != '{')
			continue;
		if ((tp_js_obj_get(&phy, "phy", &v) ||
		     tp_js_obj_get(&phy, "phy_port", &v) ||
		     tp_js_obj_get(&phy, "index", &v) ||
		     tp_js_obj_get(&phy, "phy_idx", &v) ||
		     tp_js_obj_get(&phy, "port", &v)) && tp_js_as_int(&v, &p_idx)) {
			if (p_idx < 0L)
				p_idx = (long)cnt;
		}
		if (tp_js_obj_get(&phy, "speed", &v))
			speed_cap = tp_nego_rate_to_mbps(&v, 0U);
		if (speed_cap >= 100U)
			max_m = speed_cap;
		else if (cnt < peer->layout_cnt && peer->layout_max[cnt] > 0U)
			max_m = peer->layout_max[cnt];
		else if ((size_t)p_idx < peer->layout_cnt && peer->layout_max[p_idx] > 0U)
			max_m = peer->layout_max[p_idx];

		if ((tp_js_obj_get(&phy, "status", &v) || tp_js_obj_get(&phy, "link", &v)) &&
		    tp_js_as_str(&v, st_s, sizeof(st_s))) {
			is_up = (strcmp(st_s, "1") == 0 ||
				 tp_strcasecmp(st_s, "up") == 0 ||
				 tp_strcasecmp(st_s, "true") == 0);
		}
		if ((tp_js_obj_get(&phy, "role", &v) || tp_js_obj_get(&phy, "port_role", &v)) &&
		    tp_js_as_str(&v, r_s, sizeof(r_s))) {
			r_num = strtol(r_s, NULL, 10);
			is_up_role = (tp_strcasecmp(r_s, "wan") == 0 ||
				      tp_strcasecmp(r_s, "uplink") == 0 ||
				      (r_num >= 6L && r_num <= 9L));
		}
		if (is_up) {
			if (tp_js_obj_get(&phy, "nego_rate", &v) ||
			    tp_js_obj_get(&phy, "speed", &v) ||
			    tp_js_obj_get(&phy, "rate", &v))
				spd_m = tp_nego_rate_to_mbps(&v, max_m);
			if (spd_m == 0U)
				spd_m = max_m;
		}

		pt = &node->ports[cnt];
		memset(pt, 0, sizeof(*pt));
		pt->slot = (uint8_t)(cnt + 1U);
		(void)snprintf(pt->ifname, sizeof(pt->ifname), "port%u", (unsigned)(cnt + 1U));
		if (max_m >= 2500U)
			(void)snprintf(pt->label, sizeof(pt->label), "2.5G-%u", (unsigned)(cnt + 1U));
		else if (is_up_role && cnt == 0U)
			tp_copy_str(pt->label, sizeof(pt->label), "WAN/LAN1");
		else
			(void)snprintf(pt->label, sizeof(pt->label), "LAN%u", (unsigned)(cnt + 1U));
		tp_copy_str(pt->role, sizeof(pt->role), is_up_role ? "uplink" : "lan");
		pt->up = is_up;
		pt->is_uplink = is_up_role;
		pt->speed_mbps = spd_m;
		pt->max_speed_mbps = max_m;
		tp_copy_str(pt->duplex, sizeof(pt->duplex), is_up ? "full" : "");

		if (is_up_role)
			has_explicit_uplink = true;
		if (is_up) {
			++up_cnt;
			only_up_i = (int)cnt;
		}
		++cnt;
	}

	if (cnt > 0U) {
		uint8_t i;
		if (!has_explicit_uplink && up_cnt == 1U && only_up_i >= 0) {
			tp_copy_str(node->ports[only_up_i].role, sizeof(node->ports[only_up_i].role), "uplink");
			node->ports[only_up_i].is_uplink = true;
		}
		node->port_count = cnt;
		for (i = 0U; i < cnt; ++i) {
			if (node->ports[i].is_uplink && node->ports[i].up) {
				tp_copy_str(node->backhaul_port, sizeof(node->backhaul_port),
					    node->ports[i].label);
				if (node->backhaul == ZMESH_LINK_WIRED && node->ports[i].speed_mbps > 0U) {
					uint16_t sp = (node->ports[i].speed_mbps > 65535U)
						      ? 65535U : (uint16_t)node->ports[i].speed_mbps;
					node->link_tx_mbps = sp;
					node->link_rx_mbps = sp;
				}
				break;
			}
		}
	}
}

static struct zmesh_radio_ir *tp_find_or_add_radio_by_band(struct zmesh_node_ir *node,
							   uint8_t band)
{
	uint8_t i;

	for (i = 0U; i < node->radio_count && i < ZMESH_MAX_RADIOS; ++i) {
		if (node->radios[i].band == band)
			return &node->radios[i];
	}
	if (node->radio_count >= ZMESH_MAX_RADIOS)
		return NULL;
	i = node->radio_count++;
	memset(&node->radios[i], 0, sizeof(node->radios[i]));
	node->radios[i].band = band;
	node->radios[i].present = true;
	(void)snprintf(node->radios[i].ifname, sizeof(node->radios[i].ifname),
		       "%s", (band == 0U) ? "wlan_2g" : "wlan_5g");
	return &node->radios[i];
}

static void tp_apply_wlan_band_obj(struct zmesh_node_ir *node, uint8_t band,
				   const struct tp_jval *obj)
{
	struct zmesh_radio_ir *r;
	struct tp_jval v;
	char s[48];
	long iv;

	if (!node || !obj || obj->type != '{')
		return;
	r = tp_find_or_add_radio_by_band(node, band);
	if (!r)
		return;
	r->present = true;

	if (tp_js_obj_get(obj, "power", &v) && tp_js_as_str(&v, s, sizeof(s))) {
		if (strcmp(s, "0") == 0 || tp_strcasecmp(s, "high") == 0 || tp_strcasecmp(s, "max") == 0) {
			tp_copy_str(r->power_level, sizeof(r->power_level), "high");
			tp_copy_str(r->txpower_label, sizeof(r->txpower_label), "High");
		} else if (strcmp(s, "1") == 0 || tp_strcasecmp(s, "middle") == 0 ||
			   tp_strcasecmp(s, "mid") == 0 || tp_strcasecmp(s, "medium") == 0) {
			tp_copy_str(r->power_level, sizeof(r->power_level), "middle");
			tp_copy_str(r->txpower_label, sizeof(r->txpower_label), "Medium");
		} else if (strcmp(s, "2") == 0 || tp_strcasecmp(s, "low") == 0 || tp_strcasecmp(s, "min") == 0) {
			tp_copy_str(r->power_level, sizeof(r->power_level), "low");
			tp_copy_str(r->txpower_label, sizeof(r->txpower_label), "Low");
		}
	}
	if (tp_js_obj_get(obj, "channel", &v) && tp_js_as_int(&v, &iv)) {
		if (iv > 0L && iv <= 255L)
			r->channel = (uint8_t)iv;
	}
	if ((tp_js_obj_get(obj, "bandwidth", &v) || tp_js_obj_get(obj, "htmode", &v)) &&
	    tp_js_as_str(&v, s, sizeof(s))) {
		if (strcmp(s, "1") == 0 || strcmp(s, "20") == 0 || tp_strcasecmp(s, "HT20") == 0 ||
		    tp_strcasecmp(s, "HE20") == 0 || tp_strcasecmp(s, "VHT20") == 0) {
			r->bw_mhz = 20U;
			tp_copy_str(r->htmode, sizeof(r->htmode), "HE20");
		} else if (strcmp(s, "2") == 0 || strcmp(s, "40") == 0 || tp_strcasecmp(s, "HT40") == 0 ||
			   tp_strcasecmp(s, "HE40") == 0 || tp_strcasecmp(s, "VHT40") == 0) {
			r->bw_mhz = 40U;
			tp_copy_str(r->htmode, sizeof(r->htmode), "HE40");
		} else if (strcmp(s, "3") == 0 || strcmp(s, "80") == 0 ||
			   tp_strcasecmp(s, "HE80") == 0 || tp_strcasecmp(s, "VHT80") == 0) {
			r->bw_mhz = 80U;
			tp_copy_str(r->htmode, sizeof(r->htmode), "HE80");
		} else if (strcmp(s, "4") == 0 || strcmp(s, "5") == 0 || strcmp(s, "160") == 0 ||
			   tp_strcasecmp(s, "HE160") == 0 || tp_strcasecmp(s, "VHT160") == 0) {
			r->bw_mhz = 160U;
			tp_copy_str(r->htmode, sizeof(r->htmode), "HE160");
		} else if (strcmp(s, "0") == 0 || tp_strcasecmp(s, "auto") == 0) {
			if (!r->htmode[0])
				tp_copy_str(r->htmode, sizeof(r->htmode), "auto");
		} else {
			tp_copy_str(r->htmode, sizeof(r->htmode), s);
		}
	}
	if (tp_js_obj_get(obj, "enable", &v) && tp_js_as_str(&v, s, sizeof(s))) {
		r->disabled = (strcmp(s, "0") == 0 || tp_strcasecmp(s, "off") == 0 ||
			       tp_strcasecmp(s, "false") == 0);
	} else if (tp_js_obj_get(obj, "disabled", &v) && tp_js_as_str(&v, s, sizeof(s))) {
		r->disabled = (strcmp(s, "1") == 0 || tp_strcasecmp(s, "true") == 0);
	}
	if (tp_js_obj_get(obj, "ssid", &v) && tp_js_as_str(&v, s, sizeof(s)) && s[0])
		tp_copy_str(r->ssid, sizeof(r->ssid), s);
}

static void tp_parse_wlan_json(struct zmesh_node_ir *node, const struct tp_jval *root)
{
	struct tp_jval wl = *root, tmp;

	if (tp_js_obj_get(root, "wireless", &tmp) && tmp.type == '{')
		wl = tmp;
	if (wl.type != '{')
		return;
	if (tp_js_obj_get(&wl, "wlan_host_2g", &tmp) && tmp.type == '{')
		tp_apply_wlan_band_obj(node, 0U, &tmp);
	if (tp_js_obj_get(&wl, "wlan_host_5g", &tmp) && tmp.type == '{')
		tp_apply_wlan_band_obj(node, 1U, &tmp);
}

static void tp_report_cached_wifi_sta(const struct zmesh_mod_host_api *host,
				      const struct tp_peer_ctx *peer,
				      const struct tp_sta_cache *sc,
				      uint8_t src_bit)
{
	struct zmesh_client_ir cli;

	if (!host || !host->report_client || !peer || !sc)
		return;
	memset(&cli, 0, sizeof(cli));
	memcpy(cli.mac, sc->mac, 6U);
	memcpy(cli.bssid, sc->bssid, 6U);
	tp_copy_str(cli.ip, sizeof(cli.ip), sc->ip);
	tp_copy_str(cli.hostname, sizeof(cli.hostname), sc->hostname);
	tp_copy_str(cli.conn_type, sizeof(cli.conn_type), "wifi");
	tp_copy_str(cli.band, sizeof(cli.band), sc->band[0] ? sc->band : "5G");
	tp_copy_str(cli.vap_role, sizeof(cli.vap_role), sc->vap_role[0] ? sc->vap_role : "main");
	tp_copy_str(cli.phy_mode, sizeof(cli.phy_mode), sc->phy_mode);
	cli.signal_dbm = sc->signal_dbm;
	cli.tx_mbps = sc->tx_mbps;
	cli.rx_mbps = sc->rx_mbps;
	cli.source_bit = src_bit;
	host->report_client(host->host_ctx, peer->al_mac, &cli);
}

static void tp_ingest_mapd_entry(const struct zmesh_mod_host_api *host,
				 struct tp_peer_ctx *peer,
				 const struct tp_jval *entry,
				 const char *band_s, const char *vrole,
				 uint64_t now_ms, size_t *reported_cnt)
{
	static const char *const mac_k[3] = { "mac", "sta_mac", "addr" };
	static const char *const hn_k[2] = { "hostname", "name" };
	char mstr[32], hstr[64];
	uint8_t cmac[6];
	struct tp_jval v;
	struct tp_sta_cache *sc;
	long iv;
	int8_t rssi;

	if (!entry || entry->type != '{')
		return;
	if (!tp_js_get_first_str(entry, mac_k, 3U, mstr, sizeof(mstr)) ||
	    !tp_parse_any_mac(mstr, cmac))
		return;

	sc = tp_sta_cache_get(peer, cmac, true);
	if (!sc)
		return;
	sc->from_mapd = true;
	sc->last_seen_ms = now_ms;
	tp_copy_str(sc->band, sizeof(sc->band), band_s);
	tp_copy_str(sc->vap_role, sizeof(sc->vap_role), vrole);

	rssi = tp_parse_json_rssi(entry);
	if (rssi < 0)
		sc->signal_dbm = rssi;
	if ((tp_js_obj_get(entry, "tx_rate", &v) ||
	     tp_js_obj_get(entry, "tx_mbps", &v) ||
	     tp_js_obj_get(entry, "down_rate", &v)) &&
	    tp_js_as_int(&v, &iv) && iv > 0L)
		sc->tx_mbps = (iv > 65535L) ? 65535U : (uint16_t)iv;
	if ((tp_js_obj_get(entry, "rx_rate", &v) ||
	     tp_js_obj_get(entry, "rx_mbps", &v) ||
	     tp_js_obj_get(entry, "up_rate", &v)) &&
	    tp_js_as_int(&v, &iv) && iv > 0L)
		sc->rx_mbps = (iv > 65535L) ? 65535U : (uint16_t)iv;
	if (tp_js_get_first_str(entry, hn_k, 2U, hstr, sizeof(hstr)))
		tp_copy_str(sc->hostname, sizeof(sc->hostname), hstr);

	tp_report_cached_wifi_sta(host, peer, sc, ZMESH_CLI_SRC_OEM_WIFI);
	if (reported_cnt)
		++(*reported_cnt);
}

static void tp_ingest_mapd_list(const struct zmesh_mod_host_api *host,
				struct tp_peer_ctx *peer,
				const struct tp_jval *md, const char *list_key,
				const char *band_s, const char *vrole,
				uint64_t now_ms, size_t *reported_cnt)
{
	struct tp_jval lst, elem;
	const char *cur = NULL;
	char kbuf[48];

	if (!tp_js_obj_get(md, list_key, &lst))
		return;
	if (lst.type == '[') {
		while (tp_js_arr_iter(&lst, &cur, &elem)) {
			if (elem.type == '{') {
				struct tp_jval mv;
				if (tp_js_obj_get(&elem, "mac", &mv) ||
				    tp_js_obj_get(&elem, "sta_mac", &mv) ||
				    tp_js_obj_get(&elem, "addr", &mv)) {
					tp_ingest_mapd_entry(host, peer, &elem, band_s, vrole, now_ms, reported_cnt);
				} else {
					const char *c2 = NULL;
					struct tp_jval sub;
					while (tp_js_obj_iter(&elem, &c2, kbuf, sizeof(kbuf), &sub))
						tp_ingest_mapd_entry(host, peer, &sub, band_s, vrole, now_ms, reported_cnt);
				}
			}
		}
	} else if (lst.type == '{') {
		while (tp_js_obj_iter(&lst, &cur, kbuf, sizeof(kbuf), &elem))
			tp_ingest_mapd_entry(host, peer, &elem, band_s, vrole, now_ms, reported_cnt);
	}
}

static void tp_parse_mapd_json(const struct zmesh_mod_host_api *host,
			       struct tp_peer_ctx *peer,
			       const struct tp_jval *root)
{
	struct tp_jval md = *root, tmp;
	uint64_t now_ms = tp_now_ms(host);
	size_t i, reported = 0U;

	if (tp_js_obj_get(root, "mapd", &tmp) && tmp.type == '{')
		md = tmp;
	if (md.type != '{')
		return;

	for (i = 0U; i < TP_MAX_STA_CACHE; ++i)
		peer->sta_cache[i].from_mapd = false;

	tp_ingest_mapd_list(host, peer, &md, "wlan_sta_list_2g", "2.4G", "main", now_ms, &reported);
	tp_ingest_mapd_list(host, peer, &md, "wlan_sta_list_5g", "5G", "main", now_ms, &reported);
	tp_ingest_mapd_list(host, peer, &md, "wlan_sta_list_5g2", "5G", "main", now_ms, &reported);
	tp_ingest_mapd_list(host, peer, &md, "wlan_sta_list_guest", "2.4G", "guest", now_ms, &reported);
	tp_ingest_mapd_list(host, peer, &md, "wlan_sta_list_guest_5g", "5G", "guest", now_ms, &reported);

	peer->has_mapd_seen = true;
	peer->last_mapd_ms = now_ms;

	if (host && host->prune_node_clients)
		host->prune_node_clients(host->host_ctx, peer->al_mac,
					 ZMESH_CLI_SRC_OEM_WIFI, now_ms);
}

static void tp_ingest_host_entry(const struct zmesh_mod_host_api *host,
				 struct tp_peer_ctx *peer,
				 const struct tp_jval *h,
				 bool allow_wired, uint64_t now_ms)
{
	static const char *const mac_k[2] = { "mac", "host_mac" };
	static const char *const hn_k[2] = { "hostname", "name" };
	static const char *const ip_k[2] = { "ip", "ipaddr" };
	static const char *const pm_k[3] = { "parent_mac", "cap_mac", "device_mac" };
	static const char *const wt_k[3] = { "type", "wire_type", "conn_type" };
	char mstr[32], hstr[64], ipstr[46], pmstr[32], wt[16], wm[16], phystr[16];
	uint8_t cmac[6], pmac[6];
	struct tp_jval v;
	struct tp_sta_cache *sc;
	bool is_wired, is_wifi;

	if (!h || h->type != '{')
		return;
	if (!tp_js_get_first_str(h, mac_k, 2U, mstr, sizeof(mstr)) ||
	    !tp_parse_any_mac(mstr, cmac))
		return;
	if (tp_js_obj_get(h, "is_mesh", &v) && tp_js_as_str(&v, wt, sizeof(wt)) &&
	    strcmp(wt, "1") == 0)
		return;

	hstr[0] = '\0';
	ipstr[0] = '\0';
	(void)tp_js_get_first_str(h, hn_k, 2U, hstr, sizeof(hstr));
	if (tp_js_get_first_str(h, ip_k, 2U, ipstr, sizeof(ipstr))) {
		if (strcmp(ipstr, "0.0.0.0") == 0 || strcmp(ipstr, "::") == 0)
			ipstr[0] = '\0';
	}

	/* Enrich any already-known STA entry with IP & hostname */
	sc = tp_sta_cache_get(peer, cmac, false);
	if (sc) {
		if (hstr[0])
			tp_copy_str(sc->hostname, sizeof(sc->hostname), hstr);
		if (ipstr[0])
			tp_copy_str(sc->ip, sizeof(sc->ip), ipstr);
	}

	/* Filter by parent_mac if present */
	if (tp_js_get_first_str(h, pm_k, 3U, pmstr, sizeof(pmstr)) &&
	    tp_parse_any_mac(pmstr, pmac) &&
	    !tp_is_same_device_mac(pmac, peer->al_mac))
		return;

	wt[0] = '\0';
	wm[0] = '\0';
	(void)tp_js_get_first_str(h, wt_k, 3U, wt, sizeof(wt));
	if (tp_js_obj_get(h, "wifi_mode", &v))
		(void)tp_js_as_str(&v, wm, sizeof(wm));

	is_wired = ((strcmp(wt, "0") == 0 ||
		     tp_strcasecmp(wt, "wired") == 0 ||
		     tp_strcasecmp(wt, "ether") == 0 ||
		     (wt[0] == '\0' && wm[0] == '\0')) &&
		    (!sc || !sc->from_mapd));
	is_wifi = (strcmp(wt, "1") == 0 ||
		   tp_strcasecmp(wt, "wireless") == 0 ||
		   tp_strcasecmp(wt, "wifi") == 0);

	if (is_wired) {
		if (allow_wired && host && host->report_client) {
			struct zmesh_client_ir cli;
			memset(&cli, 0, sizeof(cli));
			memcpy(cli.mac, cmac, 6U);
			tp_copy_str(cli.ip, sizeof(cli.ip), ipstr);
			tp_copy_str(cli.hostname, sizeof(cli.hostname), hstr);
			tp_copy_str(cli.conn_type, sizeof(cli.conn_type), "wired");
			tp_copy_str(cli.band, sizeof(cli.band), "LAN");
			tp_copy_str(cli.vap_role, sizeof(cli.vap_role), "lan");
			tp_copy_str(cli.port_label, sizeof(cli.port_label), "LAN");
			tp_copy_str(cli.phy_mode, sizeof(cli.phy_mode), "eth");
			cli.source_bit = ZMESH_CLI_SRC_OEM_WIRED;
			host->report_client(host->host_ctx, peer->al_mac, &cli);
		}
	} else if (is_wifi) {
		long iv;
		int8_t rssi;
		sc = tp_sta_cache_get(peer, cmac, true);
		if (!sc)
			return;
		sc->from_hosts = true;
		sc->last_seen_ms = now_ms;
		if (strcmp(wm, "0") == 0)
			tp_copy_str(sc->band, sizeof(sc->band), "2.4G");
		else if (strcmp(wm, "1") == 0 || strcmp(wm, "2") == 0)
			tp_copy_str(sc->band, sizeof(sc->band), "5G");
		if (!sc->vap_role[0])
			tp_copy_str(sc->vap_role, sizeof(sc->vap_role), "main");
		if (hstr[0])
			tp_copy_str(sc->hostname, sizeof(sc->hostname), hstr);
		if (ipstr[0])
			tp_copy_str(sc->ip, sizeof(sc->ip), ipstr);
		rssi = tp_parse_json_rssi(h);
		if (rssi < 0 && !sc->from_0x96)
			sc->signal_dbm = rssi;
		if (tp_js_obj_get(h, "phy_mode", &v) && tp_js_as_str(&v, phystr, sizeof(phystr))) {
			if (strcmp(phystr, "7") == 0)
				tp_copy_str(sc->phy_mode, sizeof(sc->phy_mode), "11be");
			else if (strcmp(phystr, "6") == 0)
				tp_copy_str(sc->phy_mode, sizeof(sc->phy_mode), "11ax");
			else if (strcmp(phystr, "5") == 0)
				tp_copy_str(sc->phy_mode, sizeof(sc->phy_mode), "11ac");
			else if (strcmp(phystr, "4") == 0)
				tp_copy_str(sc->phy_mode, sizeof(sc->phy_mode), "11n");
			else if (phystr[0])
				tp_copy_str(sc->phy_mode, sizeof(sc->phy_mode), phystr);
		}
		if ((tp_js_obj_get(h, "tx_rate", &v) || tp_js_obj_get(h, "tx_mbps", &v)) &&
		    tp_js_as_int(&v, &iv) && iv > 0L)
			sc->tx_mbps = (iv > 65535L) ? 65535U : (uint16_t)iv;
		if ((tp_js_obj_get(h, "rx_rate", &v) || tp_js_obj_get(h, "rx_mbps", &v)) &&
		    tp_js_as_int(&v, &iv) && iv > 0L)
			sc->rx_mbps = (iv > 65535L) ? 65535U : (uint16_t)iv;
		tp_report_cached_wifi_sta(host, peer, sc, ZMESH_CLI_SRC_OEM_WIFI);
	}
}

static void tp_dispatch_host_container(const struct zmesh_mod_host_api *host,
				       struct tp_peer_ctx *peer,
				       const struct tp_jval *ev,
				       bool allow_wired, uint64_t now_ms)
{
	struct tp_jval mv;

	if (!ev || ev->type != '{')
		return;
	if (tp_js_obj_get(ev, "mac", &mv) || tp_js_obj_get(ev, "host_mac", &mv)) {
		tp_ingest_host_entry(host, peer, ev, allow_wired, now_ms);
	} else {
		const char *cur = NULL;
		char kbuf[48];
		struct tp_jval sub;
		while (tp_js_obj_iter(ev, &cur, kbuf, sizeof(kbuf), &sub)) {
			if (sub.type == '{' &&
			    (tp_js_obj_get(&sub, "mac", &mv) || tp_js_obj_get(&sub, "host_mac", &mv)))
				tp_ingest_host_entry(host, peer, &sub, allow_wired, now_ms);
		}
	}
}

static void tp_parse_hosts_json(const struct zmesh_mod_host_api *host,
				struct tp_peer_ctx *peer,
				const struct zmesh_node_ir *node,
				const struct tp_jval *root)
{
	struct tp_jval hi = *root, tmp, tmp2;
	bool has_downlink_lan_up = false, allow_wired;
	uint8_t pi;
	uint64_t now_ms = tp_now_ms(host);

	if (tp_js_obj_get(root, "hosts_info", &tmp) && tmp.type == '{' &&
	    tp_js_obj_get(&tmp, "host_info", &tmp2)) {
		hi = tmp2;
	} else if (tp_js_obj_get(root, "host_info", &tmp)) {
		hi = tmp;
	}

	if (node) {
		for (pi = 0U; pi < node->port_count && pi < ZMESH_MAX_PORTS; ++pi) {
			if (!node->ports[pi].is_uplink && node->ports[pi].up) {
				has_downlink_lan_up = true;
				break;
			}
		}
		allow_wired = (node->port_count == 0U) || has_downlink_lan_up;
	} else {
		allow_wired = true;
	}

	if (hi.type == '[') {
		const char *cur = NULL;
		struct tp_jval ev;
		while (tp_js_arr_iter(&hi, &cur, &ev))
			tp_dispatch_host_container(host, peer, &ev, allow_wired, now_ms);
	} else if (hi.type == '{') {
		const char *cur = NULL;
		char kbuf[48];
		struct tp_jval ev;
		while (tp_js_obj_iter(&hi, &cur, kbuf, sizeof(kbuf), &ev))
			tp_dispatch_host_container(host, peer, &ev, allow_wired, now_ms);
	}

	if (host && host->prune_node_clients) {
		host->prune_node_clients(host->host_ctx, peer->al_mac,
					 ZMESH_CLI_SRC_OEM_WIRED, now_ms);
		if (!peer->has_mapd_seen || (now_ms > peer->last_mapd_ms &&
					     (now_ms - peer->last_mapd_ms) > 30000ULL)) {
			host->prune_node_clients(host->host_ctx, peer->al_mac,
						 ZMESH_CLI_SRC_OEM_WIFI, now_ms);
		}
	}
}

static uint16_t tp_norm_1905_rate_mbps(uint32_t raw)
{
	if (raw == 0U || raw == 0xFFFFFFFFU)
		return 0U;
	if (raw > 100000U) {
		uint32_t mbps = (raw + 500U) / 1000U;
		return (mbps <= 11520U) ? (uint16_t)mbps : 0U;
	}
	return (raw <= 11520U) ? (uint16_t)raw : 0U;
}

/*
 * Parse TLV 0x96 Associated STA Link Metrics with TP-Link RCPI overflow fix
 * (zte_mesh_1905.c:4667-4708):
 *  - TP-Link packs multiple [6B STA][1B nbss][nbss * 19B] entries in one TLV 0x96
 *  - b0[10..13] holds 00 00 <frac> <int8_dbm> LE signed Q8.8 RSSI dBm
 *  - b0[14..17] (ul_raw) holds exact negotiated PHY Mbps
 */
static void tp_parse_tlv_0x96(const struct zmesh_mod_host_api *host,
			      struct tp_peer_ctx *peer,
			      const struct zmesh_node_ir *node,
			      const uint8_t *v, size_t l)
{
	size_t off = 0U;
	uint64_t now_ms = tp_now_ms(host);

	if (!host || !peer || !v || l < 7U)
		return;

	while (off + 7U <= l) {
		const uint8_t *sta_mac = v + off;
		uint8_t nbss = v[off + 6U];
		size_t rec_len = 7U + (size_t)nbss * 19U;
		const uint8_t *b0;
		uint32_t dl_raw, ul_raw;
		uint16_t ul_m, dl_m;
		int8_t rssi_dbm = 0;
		struct tp_sta_cache *sc;
		uint8_t ri;

		if (nbss == 0U || off + rec_len > l)
			break;
		b0 = v + off + 7U;
		dl_raw = tp_rd_be32(b0 + 10U);
		ul_raw = tp_rd_be32(b0 + 14U);
		ul_m = tp_norm_1905_rate_mbps(ul_raw);
		dl_m = ul_m;

		if (b0[10] == 0x00U && b0[11] == 0x00U &&
		    dl_raw != ul_raw &&
		    b0[13] >= 0x97U && b0[13] <= 0xF1U) {
			int16_t q88 = (int16_t)((uint16_t)b0[12] | ((uint16_t)b0[13] << 8));
			int rssi = (q88 >= 0 ? (q88 + 128) : (q88 - 128)) / 256;
			if (rssi >= -105 && rssi <= -15)
				rssi_dbm = (int8_t)rssi;
		} else if (b0[18] >= 1U && b0[18] <= 220U &&
			   !(b0[10] == 0x00U && b0[11] == 0x00U)) {
			int rssi = ((int)b0[18] / 2) - 110;
			if (rssi < -105) rssi = -105;
			if (rssi > -15) rssi = -15;
			rssi_dbm = (int8_t)rssi;
		}

		sc = tp_sta_cache_get(peer, sta_mac, true);
		if (sc) {
			memcpy(sc->bssid, b0, 6U);
			sc->from_0x96 = true;
			sc->last_seen_ms = now_ms;
			if (rssi_dbm < 0)
				sc->signal_dbm = rssi_dbm;
			if (dl_m > 0U)
				sc->tx_mbps = dl_m;
			if (ul_m > 0U)
				sc->rx_mbps = ul_m;
			if (!sc->band[0] && node) {
				for (ri = 0U; ri < node->radio_count && ri < ZMESH_MAX_RADIOS; ++ri) {
					if (memcmp(node->radios[ri].bssid, b0, 6U) == 0) {
						tp_copy_str(sc->band, sizeof(sc->band),
							    (node->radios[ri].band == 0U) ? "2.4G" : "5G");
						break;
					}
				}
			}
			tp_report_cached_wifi_sta(host, peer, sc, ZMESH_CLI_SRC_1905_METRICS);
		}
		off += rec_len;
	}
}

/* =========================================================================
 * 9. Vendor Sub-TLV Handlers (0x53/0x55/0x57, 0x60/0x62, 0x6A)
 * ========================================================================= */

static void tp_handle_sub6a_json(const struct zmesh_mod_host_api *host,
				 struct tp_peer_ctx *peer,
				 struct zmesh_node_ir *node,
				 const uint8_t src_mac[6],
				 const uint8_t *sv, size_t sl)
{
	char rid[32];
	bool has_dir = false;
	uint8_t dir = 0x01U;
	const uint8_t *js_raw = NULL;
	size_t jlen = 0U, p = 0U;
	struct tp_jval root;
	bool parsed_json = false;

	rid[0] = '?';
	rid[1] = '\0';

	while (p + 3U <= sl) {
		uint8_t st = sv[p];
		uint16_t stl = tp_rd_be16(sv + p + 1U);
		if (st == 0x00U && stl == 0U)
			break;
		if (p + 3U + (size_t)stl > sl)
			break;
		if (st == 0x02U && stl > 0U) {
			size_t rl = ((size_t)stl < sizeof(rid) - 1U) ? (size_t)stl : (sizeof(rid) - 1U);
			memcpy(rid, sv + p + 3U, rl);
			rid[rl] = '\0';
		} else if (st == 0x03U && stl == 1U) {
			has_dir = true;
			dir = sv[p + 3U];
		} else if (st == 0x04U && stl > 0U) {
			const uint8_t *zn;
			js_raw = sv + p + 3U;
			jlen = (size_t)stl;
			zn = (const uint8_t *)memchr(js_raw, 0, jlen);
			if (zn)
				jlen = (size_t)(zn - js_raw);
		}
		p += 3U + (size_t)stl;
	}
	if ((has_dir && dir == 0x00U) || !js_raw || jlen == 0U)
		return;

	if (jlen >= sizeof(g_json_work))
		jlen = sizeof(g_json_work) - 1U;
	memcpy(g_json_work, js_raw, jlen);
	g_json_work[jlen] = '\0';

	memset(&root, 0, sizeof(root));
	if (tp_js_parse(g_json_work, g_json_work + jlen, &root, 0) != NULL &&
	    root.type == '{')
		parsed_json = true;

	if (strcmp(rid, "1") == 0) {
		if (tp_mem_contains(g_json_work, jlen, "-40203", 6U)) {
			tp_sync_cap_to_re_topo_db(host, src_mac, true);
		} else if (tp_mem_contains(g_json_work, jlen, "\"error_code\":0", 14U)) {
			peer->topo_synced = true;
			tp_send_cap_discovery(host);
			tp_send_bh_info_inform(host);
		}
	} else if (strcmp(rid, "2") == 0) {
		peer->topo_synced = true;
		tp_send_cap_discovery(host);
		tp_send_bh_info_inform(host);
	} else if (strcmp(rid, "dev_info") == 0) {
		if (parsed_json && node)
			tp_parse_dev_info_json(peer, node, &root);
	} else if (strcmp(rid, "led_get") == 0) {
		if (parsed_json && node)
			tp_parse_led_json(peer, node, &root);
	} else if (strcmp(rid, "led_on") == 0 || strcmp(rid, "led_off") == 0) {
		bool want_on = (strcmp(rid, "led_on") == 0);
		if (!tp_mem_contains(g_json_work, jlen, "\"error_code\":0", 14U)) {
			char fb_json[128];
			peer->led_caps = 1U;
			(void)snprintf(fb_json, sizeof(fb_json),
				       "{\"method\":\"set\",\"led\":{\"config\":{\"mesh_led_enable\":%d}}}",
				       want_on ? 1 : 0);
			(void)tp_send_passthrough_ds(host, src_mac,
						     want_on ? "led_on_1" : "led_off_1", fb_json);
		} else if (node) {
			node->light_state = want_on ? 1 : 0;
		}
	} else if (strcmp(rid, "led_on_1") == 0 || strcmp(rid, "led_off_1") == 0) {
		if (tp_mem_contains(g_json_work, jlen, "\"error_code\":0", 14U) && node)
			node->light_state = (strcmp(rid, "led_on_1") == 0) ? 1 : 0;
	} else if (strcmp(rid, "port_get") == 0) {
		if (parsed_json && node)
			tp_parse_port_json(peer, node, &root);
	} else if (strcmp(rid, "wlan_get") == 0 || strcmp(rid, "wlan_get_2") == 0) {
		if (strcmp(rid, "wlan_get") == 0 &&
		    !tp_mem_contains(g_json_work, jlen, "wlan_host_2g", 12U) &&
		    !tp_mem_contains(g_json_work, jlen, "\"error_code\":0", 14U)) {
			peer->wlan_no_bs = true;
			tp_send_wlan_get(host, peer);
		} else if (parsed_json && node) {
			tp_parse_wlan_json(node, &root);
		}
	} else if (strcmp(rid, "wlan_set") == 0 || strcmp(rid, "wlan_set_2") == 0 ||
		   strcmp(rid, "wlan_set_c") == 0) {
		if (tp_mem_contains(g_json_work, jlen, "\"error_code\":0", 14U))
			tp_send_wlan_get(host, peer);
		else if (strcmp(rid, "wlan_set") == 0)
			(void)tp_send_wireless_config_peer(host, peer, true, false);
	} else if (strncmp(rid, "pwr_", 4U) == 0 && strlen(rid) == 8U &&
		   (rid[4] == '2' || rid[4] == '5') && rid[5] == 'g' && rid[6] == '_' &&
		   rid[7] >= '0' && rid[7] <= '2') {
		if (tp_mem_contains(g_json_work, jlen, "\"error_code\":0", 14U)) {
			tp_send_wlan_get(host, peer);
		} else {
			const char *bname = (rid[4] == '2') ? "wlan_host_2g" : "wlan_host_5g";
			const char *lv = (rid[7] == '0') ? "high" : ((rid[7] == '1') ? "middle" : "low");
			char fb_json[128];
			(void)snprintf(fb_json, sizeof(fb_json),
				       "{\"method\":\"set\",\"wireless\":{\"%s\":{\"power\":\"%s\"}}}",
				       bname, lv);
			(void)tp_send_passthrough_ds(host, src_mac, "pwr_s", fb_json);
		}
	} else if (strcmp(rid, "pwr_s") == 0 ||
		   strcmp(rid, "rcfg_2g") == 0 || strcmp(rid, "rcfg_5g") == 0) {
		if (tp_mem_contains(g_json_work, jlen, "\"error_code\":0", 14U))
			tp_send_wlan_get(host, peer);
	} else if (strcmp(rid, "sta_mapd") == 0 || strcmp(rid, "sta_mapd_2") == 0) {
		if (strcmp(rid, "sta_mapd") == 0 &&
		    !tp_mem_contains(g_json_work, jlen, "wlan_sta_list_2g", 16U) &&
		    !tp_mem_contains(g_json_work, jlen, "\"error_code\":0", 14U)) {
			peer->mapd_no_guest = true;
			tp_send_mapd_get(host, peer);
		} else if (parsed_json) {
			tp_parse_mapd_json(host, peer, &root);
		}
	} else if (strcmp(rid, "hosts_get") == 0) {
		if (parsed_json)
			tp_parse_hosts_json(host, peer, node, &root);
	} else if (strcmp(rid, "reboot") == 0) {
		if (!tp_mem_contains(g_json_work, jlen, "\"error_code\":0", 14U))
			(void)tp_send_passthrough_ds(host, src_mac, "reboot_obj",
						     "{\"method\":\"do\",\"system\":{\"reboot\":{}}}");
	}
}

static void tp_handle_vendor_sub(const struct zmesh_mod_host_api *host,
				 struct tp_peer_ctx *peer,
				 struct zmesh_node_ir *node,
				 const uint8_t src_mac[6], uint16_t mid,
				 uint8_t sub, const uint8_t *sv, size_t sl)
{
	uint64_t now_ms = tp_now_ms(host);

	if (!host || !peer)
		return;

	if (sub == 0x53U) {
		/* Pairwise M1 (RE -> CAP): 0x01 ver=1, 0x02 ANonce(32B) */
		uint8_t ver = 0U;
		const uint8_t *anonce = NULL;
		size_t p = 0U;
		bool anonce_changed, prev_ready, retry_after_54;
		uint8_t z32[32], tok[32], mid_buf[9];
		const char *seed_ssid;
		uint8_t pay[96], mic[ZMESH_SHA1_BYTES], rtlv[192];
		size_t poff = 0U, roff = 0U;
		uint8_t b_ver = 0x01U;

		while (p + 3U <= sl) {
			uint8_t st = sv[p];
			uint16_t stl = tp_rd_be16(sv + p + 1U);
			if (st == 0x00U && stl == 0U)
				break;
			if (p + 3U + (size_t)stl > sl)
				break;
			if (st == 0x01U && stl == 1U)
				ver = sv[p + 3U];
			else if (st == 0x02U && stl == 32U)
				anonce = sv + p + 3U;
			p += 3U + (size_t)stl;
		}
		if (ver != 0x01U || !anonce)
			return;

		anonce_changed = (memcmp(peer->anonce, anonce, 32U) != 0);
		prev_ready = peer->pw_ready;
		retry_after_54 = (!prev_ready && peer->last_54_sent_ms > 0U &&
				  now_ms >= peer->last_54_sent_ms &&
				  (now_ms - peer->last_54_sent_ms) <= 30000ULL);
		memcpy(peer->anonce, anonce, 32U);
		if (anonce_changed) {
			if (prev_ready && !peer->topo_synced && peer->pw_ok_ms > 0U &&
			    now_ms >= peer->pw_ok_ms && (now_ms - peer->pw_ok_ms) <= 10000ULL &&
			    g_tp.keys_ready) {
				if (g_tp.ucast_pn < (1ULL << 60))
					g_tp.ucast_pn += (1ULL << 42);
				if (g_tp.mcast_pn < (1ULL << 60))
					g_tp.mcast_pn += (1ULL << 42);
			}
			peer->pw_ready = false;
			peer->rx_pn_ucast = 0U;
			peer->rx_pn_ucast_init = false;
			peer->rx_pn_mcast = 0U;
			peer->rx_pn_mcast_init = false;
			peer->topo_synced = false;
			peer->topo_sync_sent = false;
			peer->uplink_confirmed = false;
			peer->poll_step = 0U;
			peer->sub6a_len = 0U;
			if (node)
				node->encrypted_ready = false;
			if (retry_after_54) {
				peer->pmk_locked = false;
				peer->pmk_idx++;
			} else if (!peer->pmk_locked) {
				peer->pmk_idx = 0U;
			}
		} else if (!prev_ready) {
			peer->pmk_locked = false;
			peer->pmk_idx++;
		}

		memset(z32, 0, sizeof(z32));
		if (anonce_changed || memcmp(peer->snonce, z32, 32U) == 0)
			zmesh_rng_bytes(peer->snonce, 32U);

		seed_ssid = tp_pick_token_seed(host, peer->pmk_idx);
		tp_build_identity_token(host, seed_ssid, tok);
		tp_build_ctrl_mesh_id(host, mid_buf);
		memcpy(peer->mesh_id, mid_buf + 1U, 8U);

		if (!g_tp.pmk_valid || memcmp(g_tp.pmk_token, tok, 32U) != 0) {
			zmesh_pbkdf2_hmac_sha1(tok, 32U, peer->mesh_id, 8U,
					       4096U, g_tp.pmk, 32U);
			memcpy(g_tp.pmk_token, tok, 32U);
			g_tp.pmk_valid = true;
		}
		memset(peer->ptk, 0, sizeof(peer->ptk));
		tp_derive_ptk(g_tp.pmk, peer->anonce, peer->al_mac,
			      peer->snonce, host->local_al_mac, peer->ptk);
		zmesh_wipe_secret(tok, sizeof(tok));

		/* Build M2 (sub=0x54): 0x01 ver=1 | 0x04 SNonce(32) | 0x05 MIC(16) | 00 00 00 */
		if (!tp_sub_tlv_put(pay, sizeof(pay), &poff, 0x01U, &b_ver, 1U) ||
		    !tp_sub_tlv_put(pay, sizeof(pay), &poff, 0x04U, peer->snonce, 32U))
			return;
		zmesh_hmac_sha1_oneshot(peer->ptk, 16U, pay, poff, mic);
		if (!tp_sub_tlv_put(pay, sizeof(pay), &poff, 0x05U, mic, 16U) ||
		    poff + 3U > sizeof(pay))
			return;
		pay[poff++] = 0x00U;
		pay[poff++] = 0x00U;
		pay[poff++] = 0x00U;

		if (tp_tlv_put_vendor_sub(rtlv, sizeof(rtlv), &roff, 0x54U, pay, (uint16_t)poff) &&
		    tp_tlv_put_common_tail(host, rtlv, sizeof(rtlv), &roff)) {
			(void)tp_send_cmdu(host, src_mac, ZMESH_CMDU_VENDOR_SPECIFIC,
					   tp_next_mid(host), ZMESH_1905_FLAG_LAST_FRAG,
					   rtlv, roff);
			peer->last_54_sent_ms = now_ms;
		}
	} else if (sub == 0x55U) {
		/* Pairwise M3 (RE -> CAP): verify 0x05 MIC, reply 0x56 with wrapped keys */
		const uint8_t *peer_mic = NULL;
		size_t mic_off = 0U, p = 0U;
		uint8_t exp_mic[ZMESH_SHA1_BYTES];
		uint8_t wrap_uc[48], wrap_mc[48], pn_pair[16];
		uint8_t pay[208], mic[ZMESH_SHA1_BYTES], rtlv[300];
		size_t poff = 0U, roff = 0U;
		uint8_t b_ver = 0x01U;

		while (p + 3U <= sl) {
			uint8_t st = sv[p];
			uint16_t stl = tp_rd_be16(sv + p + 1U);
			if (st == 0x00U && stl == 0U)
				break;
			if (p + 3U + (size_t)stl > sl)
				break;
			if (st == 0x05U && stl == 16U) {
				peer_mic = sv + p + 3U;
				mic_off = p;
				break;
			}
			p += 3U + (size_t)stl;
		}
		if (!peer_mic || mic_off == 0U)
			return;
		zmesh_hmac_sha1_oneshot(peer->ptk, 16U, sv, mic_off, exp_mic);
		if (!zmesh_consttime_eq(exp_mic, peer_mic, 16U)) {
			peer->pmk_locked = false;
			peer->pmk_idx++;
			return;
		}
		peer->pmk_locked = true;
		peer->last_54_sent_ms = 0U;

		tp_ensure_keys();
		if (!tp_aes_wrap_key16(peer->ptk, g_tp.ucast_key, wrap_uc) ||
		    !tp_aes_wrap_key16(peer->ptk, g_tp.mcast_key, wrap_mc))
			return;
		tp_wr_le64(pn_pair, g_tp.ucast_pn);
		tp_wr_le64(pn_pair + 8U, g_tp.mcast_pn);

		/* M4 (sub=0x56): 0x01 | 0x06 cap_mac | 0x07 ucast | 0x08 mcast | 0x0B pns | 0x05 MIC | 00 00 00 */
		if (!tp_sub_tlv_put(pay, sizeof(pay), &poff, 0x01U, &b_ver, 1U) ||
		    !tp_sub_tlv_put(pay, sizeof(pay), &poff, 0x06U, host->local_al_mac, 6U) ||
		    !tp_sub_tlv_put(pay, sizeof(pay), &poff, 0x07U, wrap_uc, 48U) ||
		    !tp_sub_tlv_put(pay, sizeof(pay), &poff, 0x08U, wrap_mc, 48U) ||
		    !tp_sub_tlv_put(pay, sizeof(pay), &poff, 0x0BU, pn_pair, 16U))
			return;
		zmesh_hmac_sha1_oneshot(peer->ptk, 16U, pay, poff, mic);
		if (!tp_sub_tlv_put(pay, sizeof(pay), &poff, 0x05U, mic, 16U) ||
		    poff + 3U > sizeof(pay))
			return;
		pay[poff++] = 0x00U;
		pay[poff++] = 0x00U;
		pay[poff++] = 0x00U;

		if (tp_tlv_put_vendor_sub(rtlv, sizeof(rtlv), &roff, 0x56U, pay, (uint16_t)poff) &&
		    tp_tlv_put_common_tail(host, rtlv, sizeof(rtlv), &roff)) {
			(void)tp_send_cmdu(host, src_mac, ZMESH_CMDU_VENDOR_SPECIFIC,
					   tp_next_mid(host), ZMESH_1905_FLAG_LAST_FRAG,
					   rtlv, roff);
			memcpy(peer->ucast_key, g_tp.ucast_key, 16U);
			memcpy(peer->mcast_key, g_tp.mcast_key, 16U);
			peer->tx_pn = g_tp.ucast_pn;
			peer->pw_ready = true;
			peer->pw_ok_ms = now_ms;
			peer->last_bh_ms = now_ms;
			(void)tp_sync_node_ir(host, peer);
			tp_send_bh_info_inform(host);
		}
	} else if (sub == 0x57U) {
		/* Pairwise M5 complete ACK from RE: sync CAP MAC into RE /mapd/topology_db */
		peer->pw_ready = true;
		peer->pw_ok_ms = now_ms;
		peer->last_bh_ms = now_ms;
		peer->topo_sync_sent = true;
		(void)tp_sync_node_ir(host, peer);
		tp_sync_cap_to_re_topo_db(host, src_mac, false);
	} else if (sub == 0x60U) {
		/* Encrypted LAN Uplink Confirm (RE -> CAP): reply encrypted 0x61 echoing exact mid */
		uint8_t inner[96];
		size_t ioff = 0U;
		if (tp_tlv_put_vendor_sub(inner, sizeof(inner), &ioff, 0x61U, host->local_al_mac, 6U) &&
		    tp_tlv_put_common_tail(host, inner, sizeof(inner), &ioff)) {
			(void)tp_send_encrypted_cmdu(host, src_mac, ZMESH_CMDU_VENDOR_SPECIFIC,
						     mid, false, 0x61U, inner, ioff);
			peer->pw_ready = true;
			peer->uplink_confirmed = true;
			(void)tp_sync_node_ir(host, peer);
			tp_send_bh_info_inform(host);
		}
	} else if (sub == 0x62U) {
		/* Encrypted LAN Uplink Cancel (RE -> CAP): reply encrypted 0x63 echoing exact mid */
		uint8_t inner[96];
		size_t ioff = 0U;
		if (tp_tlv_put_vendor_sub(inner, sizeof(inner), &ioff, 0x63U, NULL, 0U) &&
		    tp_tlv_put_common_tail(host, inner, sizeof(inner), &ioff)) {
			(void)tp_send_encrypted_cmdu(host, src_mac, ZMESH_CMDU_VENDOR_SPECIFIC,
						     mid, false, 0x63U, inner, ioff);
			peer->uplink_confirmed = false;
		}
	} else if (sub == 0x6AU) {
		tp_handle_sub6a_json(host, peer, node, src_mac, sv, sl);
	}
}

/* =========================================================================
 * 10. Core Module ABI Callbacks (match, decode, lower, on_rx_cmdu, on_tick,
 *     exec_action)
 * ========================================================================= */

static int tplink_match(const struct zmesh_rx_frame *rx)
{
	if (!rx || rx->ethertype != ZMESH_ETH_P_1905)
		return 0;
	/* Another controller's CAP announce (e.g. a peer zmeshd), not an RE */
	if (tp_index_is_cap_announce(rx->tlvs, rx->src_mac) ||
	    tp_cap_known(rx->src_mac, zmesh_mono_ms()))
		return 0;
	if (rx->tlvs && zmesh_tlv_find_vendor(rx->tlvs, TPDS_OUI))
		return 95;
	if (rx->has_oui && memcmp(rx->oui, TPDS_OUI, 3U) == 0)
		return 95;
	if (tp_is_tplink_mac(rx->src_mac))
		return 85;
	if (rx->tlvs) {
		const struct zmesh_tlv_span *al = zmesh_tlv_find(rx->tlvs, ZMESH_TLV_AL_MAC);
		if (al && al->len >= 6U && tp_is_tplink_mac(al->val))
			return 85;
	}
	if (tp_find_peer(rx->src_mac, rx->src_mac) != NULL)
		return 85;
	return 0;
}

static zmesh_err_t tplink_decode(const struct zmesh_rx_frame *rx,
				 struct zmesh_ir_event *ev)
{
	const struct zmesh_tlv_span *al, *vt;
	const struct tp_peer_ctx *peer;
	uint8_t sub = 0U;

	if (!rx || !ev)
		return ZMESH_ERR_INVAL;
	memset(ev, 0, sizeof(*ev));
	memcpy(ev->src_mac, rx->src_mac, 6U);
	memcpy(ev->node.al_mac, rx->src_mac, 6U);

	if (rx->tlvs) {
		uint16_t ti;
		al = zmesh_tlv_find(rx->tlvs, ZMESH_TLV_AL_MAC);
		if (al && al->len >= 6U)
			memcpy(ev->node.al_mac, al->val, 6U);
		vt = zmesh_tlv_find_vendor(rx->tlvs, TPDS_OUI);
		if (vt && vt->len >= 4U)
			sub = vt->val[3];
		for (ti = 0U; ti < rx->tlvs->count; ++ti) {
			const struct zmesh_tlv_span *t = &rx->tlvs->items[ti];
			if (t->type == ZMESH_TLV_VENDOR_SPECIFIC && t->len >= 7U &&
			    memcmp(t->val, TPDS_OUI, 3U) == 0) {
				uint8_t vsub = t->val[3];
				uint16_t vlen = tp_rd_be16(t->val + 4U);
				if (vsub == 0x93U && 6U + (size_t)vlen <= t->len && vlen > 0U) {
					tp_sanitize_text(t->val + 6U, vlen,
							 ev->node.model, sizeof(ev->node.model));
				}
			}
		}
		zmesh_1905_extract_topo_tlvs(rx->tlvs, &ev->node);
	}

	ev->kind = (rx->msg_type == ZMESH_CMDU_VENDOR_SPECIFIC) ?
		   ZMESH_IR_EV_OEM_TELEMETRY : ZMESH_IR_EV_NODE_SEEN;
	tp_copy_str(ev->source_proto, sizeof(ev->source_proto), "tplink_tpds");
	tp_copy_str(ev->node.vendor, sizeof(ev->node.vendor), "TP-Link");
	if (!ev->node.model[0])
		tp_copy_str(ev->node.model, sizeof(ev->node.model), "TPDS-Agent");
	tp_copy_str(ev->node.proto_id, sizeof(ev->node.proto_id), "tplink_tpds");
	ev->node.role = ZMESH_ROLE_AGENT;
	ev->node.backhaul = ZMESH_LINK_WIRED;
	ev->node.light_state = -1;
	ev->node.caps_mask |= TP_CAPS_BASE;
	peer = tp_find_peer(ev->node.al_mac, rx->src_mac);
	if (peer && peer->pw_ready) {
		ev->node.encrypted_ready = true;
		ev->node.caps_mask |= TP_CAPS_READY;
	}
	ev->node.online = true;
	ev->node.last_seen_ms = zmesh_mono_ms();
	(void)snprintf(ev->summary, sizeof(ev->summary),
		       "TP-Link TPDS 00:0A:EB CMDU 0x%04x sub 0x%02x",
		       (unsigned)rx->msg_type, (unsigned)sub);
	return ZMESH_OK;
}

static zmesh_err_t tplink_lower_intent(const struct zmesh_node_ir *target,
				       const struct zmesh_intent_ir *intent,
				       struct zmesh_tx_frame *tx_out)
{
	struct zmesh_cmdu_writer w;
	uint8_t body[256];
	char js[180];
	char essid[72];
	int jlen;

	if (!target || !intent || !tx_out)
		return ZMESH_ERR_INVAL;
	memset(tx_out, 0, sizeof(*tx_out));
	tx_out->ethertype = ZMESH_ETH_P_1905;
	memcpy(tx_out->dst_mac, target->al_mac, 6U);

	zmesh_json_escape(essid, sizeof(essid), intent->ssid);
	jlen = snprintf(js, sizeof(js), "{\"tx\":%u,\"ssid\":\"%s\",\"ch2\":%u,\"ch5\":%u}",
			(unsigned)intent->tx_id, essid,
			(unsigned)intent->channel_2g, (unsigned)intent->channel_5g);
	if (jlen < 0 || (size_t)jlen > sizeof(body) - 3U)
		return ZMESH_ERR_NOSPC;

	body[0] = 0x6AU;
	tp_wr_be16(body + 1U, (uint16_t)jlen);
	memcpy(body + 3U, js, (size_t)jlen);

	zmesh_cmdu_init(&w, tx_out->buf, sizeof(tx_out->buf),
			ZMESH_CMDU_VENDOR_SPECIFIC, g_tpds_mid++, ZMESH_1905_FLAG_LAST_FRAG);
	(void)zmesh_cmdu_put_vendor_tlv(&w, TPDS_OUI, body, (uint16_t)(3U + (size_t)jlen));
	return zmesh_cmdu_finish(&w, &tx_out->len);
}

/* FG-ZRM-07: Plaintext 0x8014 lower_roam is disabled on TP-Link TPDS; steering uses encrypted 0x4A via exec_action. */

static void tp_send_topo_response(const struct zmesh_mod_host_api *host,
				  const struct tp_peer_ctx *peer,
				  const uint8_t src_mac[6], uint16_t mid,
				  bool encrypted)
{
	uint8_t dev_info[16], nbr[6 + 7 * 8], op_bss[128], rtlvs[512];
	uint8_t sup_svc[2] = { 0x01U, ZMESH_MAP_SVC_CONTROLLER };
	uint8_t b_one = 0x01U;
	const uint8_t *peer_al = (peer && !zmesh_mac_is_zero(peer->al_mac))
				 ? peer->al_mac : src_mac;
	size_t roff = 0U, noff = 6U, boff = 0U, i;
	uint8_t r;

	if (!host || !src_mac)
		return;

	/* TLV 0x03 Device Information: CAP AL MAC + 1 Gigabit Ethernet interface */
	memcpy(dev_info, host->local_al_mac, 6U);
	dev_info[6] = 0x01U;
	memcpy(dev_info + 7U, host->local_al_mac, 6U);
	dev_info[13] = 0x00U;
	dev_info[14] = 0x01U; /* IEEE 802.3ab */
	dev_info[15] = 0x00U;

	/* TLV 0x07 1905.1 Neighbor Device: requesting RE + other active TP peers */
	memcpy(nbr, host->local_al_mac, 6U);
	memcpy(nbr + noff, peer_al, 6U);
	nbr[noff + 6U] = 0x00U;
	noff += 7U;
	for (i = 0U; i < ZMESH_MAX_NODES && noff + 7U <= sizeof(nbr); ++i) {
		const struct tp_peer_ctx *p = &g_tp_peers[i];
		const uint8_t *pal;
		if (!p->used)
			continue;
		pal = zmesh_mac_is_zero(p->al_mac) ? p->src_mac : p->al_mac;
		if (memcmp(pal, peer_al, 6U) == 0)
			continue;
		memcpy(nbr + noff, pal, 6U);
		nbr[noff + 6U] = 0x00U;
		noff += 7U;
	}

	/*
	 * TLV 0x83 AP Operational BSS: match zte-meshd 1d8003e6f5d.
	 * When CAP has no local Wi-Fi radios, advertise 2 synthetic radios with
	 * nbss=0 (136B total) so RE does not storm AP Metrics Queries (0x800B)
	 * against phantom BSSIDs.
	 */
	{
		const struct zmesh_node_ir *local =
			host->find_node ? host->find_node(host->host_ctx, host->local_al_mac) : NULL;
		if (local && local->radio_count > 0U) {
			uint8_t nr = local->radio_count > ZMESH_MAX_RADIOS
				     ? ZMESH_MAX_RADIOS : local->radio_count;
			op_bss[boff++] = nr;
			for (r = 0U; r < nr; ++r) {
				const struct zmesh_radio_ir *lr = &local->radios[r];
				bool has_bss = !zmesh_mac_is_zero(lr->bssid);
				const char *ssid = (lr->band == 1U && host->split_band &&
						    host->ssid_5g[0] != '\0')
						   ? host->ssid_5g
						   : (host->ssid[0] != '\0' ? host->ssid : "ZWRT");
				size_t slen = strlen(ssid);
				if (slen > 32U)
					slen = 32U;
				if (boff + 7U + (has_bss ? (7U + slen) : 0U) > sizeof(op_bss))
					break;
				memcpy(op_bss + boff,
				       zmesh_mac_is_zero(lr->ruid) ? host->local_al_mac : lr->ruid, 6U);
				boff += 6U;
				if (has_bss) {
					op_bss[boff++] = 1U;
					memcpy(op_bss + boff, lr->bssid, 6U);
					boff += 6U;
					op_bss[boff++] = (uint8_t)slen;
					memcpy(op_bss + boff, ssid, slen);
					boff += slen;
				} else {
					op_bss[boff++] = 0U;
				}
			}
		} else {
			op_bss[boff++] = 2U;
			for (r = 0U; r < 2U; ++r) {
				uint8_t ruid[6];
				memcpy(ruid, host->local_al_mac, 6U);
				ruid[5] = (uint8_t)(ruid[5] + r);
				if (boff + 7U > sizeof(op_bss))
					break;
				memcpy(op_bss + boff, ruid, 6U);
				boff += 6U;
				op_bss[boff++] = 0U;
			}
		}
	}

	if (!tp_tlv_put_vendor_sub(rtlvs, sizeof(rtlvs), &roff, 0x92U, &b_one, 1U) ||
	    !tp_tlv_put(rtlvs, sizeof(rtlvs), &roff, ZMESH_TLV_DEVICE_INFO,
			dev_info, sizeof(dev_info)) ||
	    !tp_tlv_put(rtlvs, sizeof(rtlvs), &roff, ZMESH_TLV_1905_NEIGHBOR,
			nbr, (uint16_t)noff) ||
	    !tp_tlv_put(rtlvs, sizeof(rtlvs), &roff, ZMESH_TLV_SUPPORTED_SERVICE,
			sup_svc, sizeof(sup_svc)) ||
	    !tp_tlv_put(rtlvs, sizeof(rtlvs), &roff, ZMESH_TLV_AP_OPER_BSS,
			op_bss, (uint16_t)boff) ||
	    !tp_tlv_put_common_tail(host, rtlvs, sizeof(rtlvs), &roff))
		return;

	if (encrypted || (peer && peer->pw_ready)) {
		(void)tp_send_encrypted_cmdu(host, src_mac, ZMESH_CMDU_TOPO_RESPONSE,
					     mid, false, 0x00U, rtlvs, roff);
	} else {
		(void)tp_send_cmdu(host, src_mac, ZMESH_CMDU_TOPO_RESPONSE,
				   mid, ZMESH_1905_FLAG_LAST_FRAG, rtlvs, roff);
	}
}

static bool tp_put_eth_link_metrics(const struct zmesh_mod_host_api *host,
				    const uint8_t nbr_al[6],
				    const uint8_t nbr_if[6],
				    bool want_tx, bool want_rx,
				    uint8_t *rtlvs, size_t rcap, size_t *roff)
{
	if (want_tx) {
		uint8_t txm[41];
		memcpy(txm, host->local_al_mac, 6U);
		memcpy(txm + 6U, nbr_al, 6U);
		memcpy(txm + 12U, host->local_al_mac, 6U);
		memcpy(txm + 18U, nbr_if, 6U);
		txm[24] = 0x00U;
		txm[25] = 0x01U; /* IEEE 802.3ab */
		txm[26] = 0x00U; /* no legacy 802.1 bridge */
		tp_wr_be32(txm + 27U, 0U);
		tp_wr_be32(txm + 31U, 1000U);
		tp_wr_be16(txm + 35U, 1000U); /* 1000 Mbps capacity */
		tp_wr_be16(txm + 37U, 100U);  /* 100% link availability */
		tp_wr_be16(txm + 39U, 1000U); /* 1000 Mbps PHY rate */
		if (!tp_tlv_put(rtlvs, rcap, roff, ZMESH_TLV_TX_LINK_METRIC,
				txm, sizeof(txm)))
			return false;
	}
	if (want_rx) {
		uint8_t rxm[35];
		memcpy(rxm, host->local_al_mac, 6U);
		memcpy(rxm + 6U, nbr_al, 6U);
		memcpy(rxm + 12U, host->local_al_mac, 6U);
		memcpy(rxm + 18U, nbr_if, 6U);
		rxm[24] = 0x00U;
		rxm[25] = 0x01U; /* IEEE 802.3ab */
		tp_wr_be32(rxm + 26U, 0U);
		tp_wr_be32(rxm + 30U, 1000U);
		rxm[34] = 0xFFU; /* RSSI N/A for Ethernet per IEEE 1905.1 */
		if (!tp_tlv_put(rtlvs, rcap, roff, ZMESH_TLV_RX_LINK_METRIC,
				rxm, sizeof(rxm)))
			return false;
	}
	return true;
}

static void tp_handle_link_metric_query(const struct zmesh_mod_host_api *host,
					const struct tp_peer_ctx *peer,
					const uint8_t src_mac[6], uint16_t mid,
					const uint8_t *tlv_buf, size_t tlv_len,
					bool encrypted)
{
	uint8_t nbr_spec = 0x00U, req = 0x02U;
	uint8_t query_mac[6] = { 0 };
	bool has_query_mac = false;
	bool want_tx, want_rx;
	uint8_t rtlvs[512];
	size_t p = 0U, roff = 0U, i;

	if (!host || !src_mac)
		return;

	while (tlv_buf && p + 3U <= tlv_len) {
		uint8_t t = tlv_buf[p];
		uint16_t l = tp_rd_be16(tlv_buf + p + 1U);
		const uint8_t *v;
		if (t == ZMESH_TLV_EOM && l == 0U)
			break;
		if (p + 3U + (size_t)l > tlv_len)
			break;
		v = tlv_buf + p + 3U;
		if (t == ZMESH_TLV_LINK_METRIC_QUERY) {
			if (l >= 8U && v[0] == 0x01U) {
				nbr_spec = v[0];
				memcpy(query_mac, v + 1U, 6U);
				has_query_mac = true;
				req = v[7];
			} else if (l >= 2U && v[0] == 0x00U) {
				nbr_spec = v[0];
				req = v[1];
			}
			break;
		}
		p += 3U + (size_t)l;
	}

	want_tx = (req == 0x00U || req == 0x02U || req > 0x02U);
	want_rx = (req == 0x01U || req == 0x02U || req > 0x02U);

	if (nbr_spec == 0x01U && has_query_mac) {
		const struct tp_peer_ctx *target = tp_find_peer(query_mac, query_mac);
		if (!target && memcmp(query_mac, host->local_al_mac, 6U) == 0)
			target = peer;
		if (target) {
			const uint8_t *nal = zmesh_mac_is_zero(target->al_mac)
					     ? target->src_mac : target->al_mac;
			const uint8_t *nif = zmesh_mac_is_zero(target->src_mac)
					     ? nal : target->src_mac;
			if (!tp_put_eth_link_metrics(host, nal, nif, want_tx, want_rx,
						     rtlvs, sizeof(rtlvs) - 64U, &roff))
				return;
		} else {
			uint8_t rc = 0x00U; /* Invalid neighbor */
			if (!tp_tlv_put(rtlvs, sizeof(rtlvs), &roff,
					ZMESH_TLV_LINK_METRIC_RESULT, &rc, 1U))
				return;
		}
	} else {
		const uint8_t *peer_al = (peer && !zmesh_mac_is_zero(peer->al_mac))
					 ? peer->al_mac : src_mac;
		const uint8_t *peer_if = (peer && !zmesh_mac_is_zero(peer->src_mac))
					 ? peer->src_mac : src_mac;
		if (!tp_put_eth_link_metrics(host, peer_al, peer_if, want_tx, want_rx,
					     rtlvs, sizeof(rtlvs) - 64U, &roff))
			return;
		for (i = 0U; i < ZMESH_MAX_NODES; ++i) {
			const struct tp_peer_ctx *q = &g_tp_peers[i];
			const uint8_t *qal, *qif;
			if (!q->used)
				continue;
			qal = zmesh_mac_is_zero(q->al_mac) ? q->src_mac : q->al_mac;
			if (memcmp(qal, peer_al, 6U) == 0)
				continue;
			if (roff + 84U > sizeof(rtlvs) - 64U)
				break;
			qif = zmesh_mac_is_zero(q->src_mac) ? qal : q->src_mac;
			(void)tp_put_eth_link_metrics(host, qal, qif, want_tx, want_rx,
						      rtlvs, sizeof(rtlvs) - 64U, &roff);
		}
	}

	if (!tp_tlv_put_common_tail(host, rtlvs, sizeof(rtlvs), &roff))
		return;
	if (encrypted || (peer && peer->pw_ready)) {
		(void)tp_send_encrypted_cmdu(host, src_mac, ZMESH_CMDU_LINK_METRIC_RESP,
					     mid, false, 0x00U, rtlvs, roff);
	} else {
		(void)tp_send_cmdu(host, src_mac, ZMESH_CMDU_LINK_METRIC_RESP,
				   mid, ZMESH_1905_FLAG_LAST_FRAG, rtlvs, roff);
	}
}

static void tp_send_ap_cap_report(const struct zmesh_mod_host_api *host,
				  const struct tp_peer_ctx *peer,
				  const uint8_t src_mac[6], uint16_t mid,
				  bool encrypted)
{
	uint8_t rtlvs[512], scan_cap[32], inv[96];
	uint8_t ap_cap = 0xC0U;
	uint8_t prof = ZMESH_MAP_PROFILE_R2;
	uint8_t p2cap[4] = { 0x00U, 0x00U, 0x00U, 0x02U };
	size_t roff = 0U, sc_off = 1U, ioff = 0U;
	uint8_t r;
	char sn_s[16];
	const char *sw_s = "ZWRT-3.0.0";
	const char *ee_s = "OpenWrt-25.12";
	const char *chip_s = "ZX279133";

	if (!host || !src_mac)
		return;
	if (!tp_tlv_put(rtlvs, sizeof(rtlvs), &roff, ZMESH_TLV_AP_CAP, &ap_cap, 1U))
		return;
	scan_cap[0] = 2U;
	for (r = 0U; r < 2U; ++r) {
		uint8_t ruid[6], bcap[11], ht[7], vht[12], he[17];
		uint8_t opcls = (r == 0U) ? 81U : 128U;
		uint8_t mlen = (r == 1U) ? 8U : 4U;
		uint8_t mi;

		memcpy(ruid, host->local_al_mac, 6U);
		ruid[5] = (uint8_t)(ruid[5] + r);

		memcpy(bcap, ruid, 6U);
		bcap[6] = 4U;
		bcap[7] = 1U;
		bcap[8] = opcls;
		bcap[9] = 23U;
		bcap[10] = 0U;
		(void)tp_tlv_put(rtlvs, sizeof(rtlvs), &roff,
				 ZMESH_TLV_AP_RADIO_BASIC_CAPS, bcap, sizeof(bcap));

		memcpy(ht, ruid, 6U);
		ht[6] = 0x5EU;
		(void)tp_tlv_put(rtlvs, sizeof(rtlvs), &roff, 0x86U, ht, sizeof(ht));

		if (r == 1U) {
			memcpy(vht, ruid, 6U);
			tp_wr_be16(vht + 6U, 0xFFFAU);
			tp_wr_be16(vht + 8U, 0xFFFAU);
			vht[10] = 0x53U;
			vht[11] = 0x90U;
			(void)tp_tlv_put(rtlvs, sizeof(rtlvs), &roff, 0x87U, vht, sizeof(vht));
		}

		memcpy(he, ruid, 6U);
		he[6] = mlen;
		for (mi = 0U; mi < mlen; mi += 2U)
			tp_wr_be16(he + 7U + mi, 0xFFFAU);
		he[7U + mlen] = (r == 1U) ? 0x25U : 0x24U;
		he[8U + mlen] = (r == 1U) ? 0xD0U : 0x90U;
		(void)tp_tlv_put(rtlvs, sizeof(rtlvs), &roff, 0x88U,
				 he, (uint16_t)(9U + mlen));

		if (sc_off + 14U <= sizeof(scan_cap)) {
			memcpy(scan_cap + sc_off, ruid, 6U);
			sc_off += 6U;
			scan_cap[sc_off++] = 0x00U;
			memset(scan_cap + sc_off, 0, 4U);
			sc_off += 4U;
			scan_cap[sc_off++] = 1U;
			scan_cap[sc_off++] = opcls;
			scan_cap[sc_off++] = 0U;
		}
	}
	(void)tp_tlv_put(rtlvs, sizeof(rtlvs), &roff, 0xA5U, scan_cap, (uint16_t)sc_off);
	(void)tp_tlv_put(rtlvs, sizeof(rtlvs), &roff, ZMESH_TLV_MULTIAP_PROFILE, &prof, 1U);
	(void)tp_tlv_put(rtlvs, sizeof(rtlvs), &roff, 0xB4U, p2cap, sizeof(p2cap));

	(void)snprintf(sn_s, sizeof(sn_s), "%02X%02X%02X%02X%02X%02X",
		       (unsigned)host->local_al_mac[0], (unsigned)host->local_al_mac[1],
		       (unsigned)host->local_al_mac[2], (unsigned)host->local_al_mac[3],
		       (unsigned)host->local_al_mac[4], (unsigned)host->local_al_mac[5]);
	inv[ioff++] = 12U;
	memcpy(inv + ioff, sn_s, 12U);
	ioff += 12U;
	inv[ioff++] = (uint8_t)strlen(sw_s);
	memcpy(inv + ioff, sw_s, strlen(sw_s));
	ioff += strlen(sw_s);
	inv[ioff++] = (uint8_t)strlen(ee_s);
	memcpy(inv + ioff, ee_s, strlen(ee_s));
	ioff += strlen(ee_s);
	inv[ioff++] = 2U;
	for (r = 0U; r < 2U && ioff + 7U + strlen(chip_s) <= sizeof(inv); ++r) {
		memcpy(inv + ioff, host->local_al_mac, 6U);
		inv[ioff + 5U] = (uint8_t)(inv[ioff + 5U] + r);
		ioff += 6U;
		inv[ioff++] = (uint8_t)strlen(chip_s);
		memcpy(inv + ioff, chip_s, strlen(chip_s));
		ioff += strlen(chip_s);
	}
	(void)tp_tlv_put(rtlvs, sizeof(rtlvs), &roff, 0xD4U, inv, (uint16_t)ioff);

	if (!tp_tlv_put_common_tail(host, rtlvs, sizeof(rtlvs), &roff))
		return;
	if (encrypted || (peer && peer->pw_ready)) {
		(void)tp_send_encrypted_cmdu(host, src_mac, ZMESH_CMDU_AP_CAP_REPORT,
					     mid, false, 0x00U, rtlvs, roff);
	} else {
		(void)tp_send_cmdu(host, src_mac, ZMESH_CMDU_AP_CAP_REPORT,
				   mid, ZMESH_1905_FLAG_LAST_FRAG, rtlvs, roff);
	}
}

static void tp_send_empty_reply(const struct zmesh_mod_host_api *host,
				const struct tp_peer_ctx *peer,
				const uint8_t src_mac[6], uint16_t msg_type,
				uint16_t mid, bool encrypted)
{
	uint8_t rtlvs[96];
	size_t roff = 0U;

	if (!host || !src_mac)
		return;
	if (!tp_tlv_put_common_tail(host, rtlvs, sizeof(rtlvs), &roff))
		return;
	if (encrypted || (peer && peer->pw_ready)) {
		(void)tp_send_encrypted_cmdu(host, src_mac, msg_type,
					     mid, false, 0x00U, rtlvs, roff);
	} else {
		(void)tp_send_cmdu(host, src_mac, msg_type,
				   mid, ZMESH_1905_FLAG_LAST_FRAG, rtlvs, roff);
	}
}

static int tp_process_tlvs(const struct zmesh_mod_host_api *host,
			   const uint8_t src_mac[6], uint16_t msg_type,
			   uint16_t mid, uint8_t flags,
			   const uint8_t *tlv_buf, size_t tlv_len,
			   bool was_decrypted)
{
	uint64_t now_ms = tp_now_ms(host);
	uint8_t orig_al[6];
	bool has_orig_al = false;
	bool has_tp_oui = was_decrypted;
	const uint8_t *wsc_ptr = NULL;
	size_t wsc_len = 0U;
	const uint8_t *ruid_ptr = NULL;
	const uint8_t *sub68 = NULL;
	size_t sub68_len = 0U;
	uint8_t search_band = ZMESH_1905_BAND_5G;
	size_t p = 0U;
	struct tp_peer_ctx *peer;
	struct zmesh_node_ir *node;
	bool handled = was_decrypted;

	(void)flags;
	memcpy(orig_al, src_mac, 6U);

	/* Pass 1: identify TP-Link origin, AL MAC, WSC / RUID / band TLVs */
	while (p + 3U <= tlv_len) {
		uint8_t t = tlv_buf[p];
		uint16_t l = tp_rd_be16(tlv_buf + p + 1U);
		const uint8_t *v;
		if (t == ZMESH_TLV_EOM && l == 0U)
			break;
		if (p + 3U + (size_t)l > tlv_len)
			break;
		v = tlv_buf + p + 3U;
		if (t == ZMESH_TLV_AL_MAC && l >= 6U) {
			if (memcmp(v, host->local_al_mac, 6U) != 0) {
				memcpy(orig_al, v, 6U);
				has_orig_al = true;
			}
		} else if (t == ZMESH_TLV_DEVICE_INFO && l >= 6U && !has_orig_al) {
			if (memcmp(v, host->local_al_mac, 6U) != 0) {
				memcpy(orig_al, v, 6U);
				has_orig_al = true;
			}
		} else if (t == ZMESH_TLV_AP_RADIO_ID && l >= 6U) {
			ruid_ptr = v;
		} else if (t == ZMESH_TLV_WSC && l > 0U) {
			wsc_ptr = v;
			wsc_len = l;
		} else if (t == ZMESH_TLV_AUTOCFG_FREQ_BAND && l >= 1U) {
			search_band = v[0];
		} else if (t == ZMESH_TLV_VENDOR_SPECIFIC && l >= 6U &&
			   memcmp(v, TPDS_OUI, 3U) == 0) {
			/* Note: sub=0x68 carries CAP's AL-MAC, never the RE's AL-MAC */
			has_tp_oui = true;
			if (v[3] == 0x68U) {
				sub68 = v;
				sub68_len = l;
			}
		}
		p += 3U + (size_t)l;
	}

	if (memcmp(orig_al, host->local_al_mac, 6U) == 0)
		return was_decrypted ? 1 : 0;

	/*
	 * Sender announces itself as CAP (its own AL in 0x68): another
	 * controller or a zmeshd, never an RE. Do not adopt it, and forget a
	 * peer adopted earlier, so its zmesh-agent's Search / WSC M1 reach the
	 * standard 1905 registrar instead of the TP-Link engine.
	 */
	if (tp_sub68_is_self(sub68, sub68_len, orig_al, src_mac)) {
		tp_cap_mark(orig_al, now_ms);
		tp_cap_mark(src_mac, now_ms);
	} else if (!was_decrypted && sub68 && sub68_len >= 12U &&
		   tp_rd_be16(sub68 + 4U) >= 6U &&
		   memcmp(sub68 + 6U, host->local_al_mac, 6U) == 0) {
		/*
		 * A plain frame whose 0x68 names this CAP: the former CAP
		 * announcer now acts as our RE (e.g. a TP-Link unit switched
		 * from CAP to RE). Adopt it now, not after the TTL.
		 */
		tp_cap_forget(orig_al);
		tp_cap_forget(src_mac);
	}
	if (tp_cap_known(orig_al, now_ms) || tp_cap_known(src_mac, now_ms)) {
		struct tp_wsc_sess *ws = tp_wsc_find_by_src(src_mac, now_ms);

		if (ws)
			tp_wsc_clear_sess(ws);
		tp_drop_peer(orig_al, src_mac);
		return was_decrypted ? 1 : 0;
	}

	/* Decide if this CMDU belongs to TP-Link module */
	peer = tp_find_peer(orig_al, src_mac);
	if (!has_tp_oui && !peer && !tp_is_tplink_mac(src_mac) &&
	    !tp_is_tplink_mac(orig_al) &&
	    !(msg_type == ZMESH_CMDU_AP_AUTOCFG_WSC && tp_wsc_find_by_src(src_mac, now_ms)))
		return 0;

	peer = tp_find_or_alloc_peer(orig_al, src_mac, now_ms);
	if (!peer)
		return was_decrypted ? 1 : 0;
	node = tp_sync_node_ir(host, peer);

	/* AP-Autoconfig Search (0x0007) -> TP-Link 0x0008 Response */
	if (msg_type == ZMESH_CMDU_AP_AUTOCFG_SEARCH) {
		uint8_t rtlvs[256];
		uint8_t role = ZMESH_1905_ROLE_REGISTRAR;
		uint8_t sup_svc[2] = { 0x01U, 0x00U };
		uint8_t b_one = 0x01U;
		size_t roff = 0U;
		if (tp_tlv_put_vendor_sub(rtlvs, sizeof(rtlvs), &roff, 0x92U, &b_one, 1U) &&
		    tp_tlv_put(rtlvs, sizeof(rtlvs), &roff, ZMESH_TLV_SUPPORTED_ROLE, &role, 1U) &&
		    tp_tlv_put(rtlvs, sizeof(rtlvs), &roff, ZMESH_TLV_SUPPORTED_FREQ_BAND, &search_band, 1U) &&
		    tp_tlv_put(rtlvs, sizeof(rtlvs), &roff, ZMESH_TLV_SUPPORTED_SERVICE, sup_svc, 2U) &&
		    tp_tlv_put_common_tail(host, rtlvs, sizeof(rtlvs), &roff)) {
			(void)tp_send_cmdu(host, src_mac, ZMESH_CMDU_AP_AUTOCFG_RESP,
					   mid, ZMESH_1905_FLAG_LAST_FRAG, rtlvs, roff);
		}
		return 1;
	}

	/* WSC 8-step pairing (0x0009): M1->M2, M3->M4, M5->M6, M7->M8, Done->ACK */
	if (msg_type == ZMESH_CMDU_AP_AUTOCFG_WSC && wsc_ptr && wsc_len >= 4U) {
		uint8_t mtype_wsc = tp_wsc_peek_msg_type(wsc_ptr, wsc_len);
		if (mtype_wsc == TP_WSC_MSG_M1)
			tp_handle_wsc_m1(host, src_mac, orig_al, ruid_ptr, mid, wsc_ptr, wsc_len);
		else if (mtype_wsc == TP_WSC_MSG_M3)
			tp_handle_wsc_m3(host, src_mac, mid, wsc_ptr, wsc_len);
		else if (mtype_wsc == TP_WSC_MSG_M5)
			tp_handle_wsc_m5(host, src_mac, mid, wsc_ptr, wsc_len);
		else if (mtype_wsc == TP_WSC_MSG_M7)
			tp_handle_wsc_m7(host, src_mac, mid, wsc_ptr, wsc_len);
		else if (mtype_wsc == TP_WSC_MSG_DONE)
			tp_handle_wsc_done(host, src_mac, mid, wsc_ptr, wsc_len);
		else if (mtype_wsc == TP_WSC_MSG_NACK) {
			struct tp_wsc_sess *ws = tp_wsc_find_by_src(src_mac, now_ms);
			if (ws)
				tp_wsc_clear_sess(ws);
		}
		return 1;
	}

	/*
	 * Topology Discovery (0x0000) from TP-Link RE:
	 * If RE includes TP-Link vendor sub=0x00 (active CAP discovery probe,
	 * sent every ~10s by TL-7DR6430 / newer EasyMesh REs), immediately reply
	 * with TP-Link CAP Discovery (0x0000, 126B). Ignoring sub=0x00 causes RE
	 * to declare CAP dead, bounce all 2.4G/5G VAPs, and loop 0x60 uplink confirm.
	 */
	if (msg_type == ZMESH_CMDU_TOPO_DISCOVERY) {
		size_t dp = 0U;
		while (dp + 3U <= tlv_len) {
			uint8_t dt = tlv_buf[dp];
			uint16_t dl = tp_rd_be16(tlv_buf + dp + 1U);
			if (dt == ZMESH_TLV_EOM && dl == 0U)
				break;
			if (dp + 3U + (size_t)dl > tlv_len)
				break;
			if (dt == ZMESH_TLV_VENDOR_SPECIFIC && dl >= 6U &&
			    memcmp(tlv_buf + dp + 3U, TPDS_OUI, 3U) == 0 &&
			    tlv_buf[dp + 6U] == 0x00U) {
				tp_send_cap_discovery(host);
				break;
			}
			dp += 3U + (size_t)dl;
		}
		return 1;
	}

	/* Topology Query (0x0002) from TP-Link RE (encrypted or plaintext) -> reply 0x0003 */
	if (msg_type == ZMESH_CMDU_TOPO_QUERY) {
		tp_send_topo_response(host, peer, src_mac, mid, was_decrypted);
		return 1;
	}

	/* Link Metric Query (0x0005) from TP-Link RE -> reply 0x0006 (TX/RX Ethernet metrics) */
	if (msg_type == ZMESH_CMDU_LINK_METRIC_QUERY) {
		tp_handle_link_metric_query(host, peer, src_mac, mid,
					    tlv_buf, tlv_len, was_decrypted);
		return 1;
	}

	/* AP Capability Query (0x8001) from TP-Link RE -> reply 0x8002 (AP Capability TLV 0xA1) */
	if (msg_type == ZMESH_CMDU_AP_CAP_QUERY) {
		tp_send_ap_cap_report(host, peer, src_mac, mid, was_decrypted);
		return 1;
	}

	/* AP Metrics Query (0x800B) -> reply 0x800C (empty metrics + common_tail when CAP has no local BSS) */
	if (msg_type == ZMESH_CMDU_AP_METRICS_QUERY) {
		tp_send_empty_reply(host, peer, src_mac, ZMESH_CMDU_AP_METRICS_RESP,
				    mid, was_decrypted);
		return 1;
	}

	/* Associated STA Link Metrics Query (0x800D) -> reply 0x800E */
	if (msg_type == ZMESH_CMDU_ASSOC_STA_METRICS_Q) {
		tp_send_empty_reply(host, peer, src_mac, ZMESH_CMDU_ASSOC_STA_METRICS_R,
				    mid, was_decrypted);
		return 1;
	}

	/* Encrypted Multi-AP Reports from RE require 1905 ACK (0x8000) echoing mid */
	if (was_decrypted &&
	    (msg_type == ZMESH_CMDU_AP_CAP_REPORT ||
	     msg_type == 0x800AU ||
	     msg_type == ZMESH_CMDU_AP_METRICS_RESP ||
	     msg_type == ZMESH_CMDU_ASSOC_STA_METRICS_R)) {
		tp_send_empty_reply(host, peer, src_mac, ZMESH_CMDU_1905_ACK,
				    mid, true);
		handled = true;
	}

	/* Standard / Decrypted Topology Response (0x0003) */
	if (msg_type == ZMESH_CMDU_TOPO_RESPONSE && node) {
		static struct zmesh_tlv_index topo_idx;
		if (zmesh_tlv_scan(tlv_buf, tlv_len, &topo_idx) == ZMESH_OK)
			zmesh_1905_extract_topo_tlvs(&topo_idx, node);
	}

	/* Pass 2: process vendor sub-TLVs, multi-fragment 0x6A, 0x93 model, 0x84 & 0x96 */
	peer->sub6a_len = 0U;
	p = 0U;
	while (p + 3U <= tlv_len) {
		uint8_t t = tlv_buf[p];
		uint16_t l = tp_rd_be16(tlv_buf + p + 1U);
		const uint8_t *v;
		if (t == ZMESH_TLV_EOM && l == 0U)
			break;
		if (p + 3U + (size_t)l > tlv_len)
			break;
		v = tlv_buf + p + 3U;

		if (t == ZMESH_TLV_VENDOR_SPECIFIC && l >= 6U &&
		    memcmp(v, TPDS_OUI, 3U) == 0) {
			uint8_t sub = v[3];
			uint16_t sl = tp_rd_be16(v + 4U);
			if (6U + (size_t)sl <= (size_t)l) {
				if (sub == 0x93U && sl > 0U && node) {
					char m_cand[48];
					tp_sanitize_text(v + 6U, sl, m_cand, sizeof(m_cand));
					if (m_cand[0])
						tp_copy_str(node->model, sizeof(node->model), m_cand);
				} else if (sub == 0x6AU) {
					if (was_decrypted) {
						if (peer->sub6a_len + (size_t)sl <= sizeof(peer->sub6a_buf)) {
							memcpy(peer->sub6a_buf + peer->sub6a_len, v + 6U, sl);
							peer->sub6a_len += sl;
						}
						handled = true;
					}
				} else if (sub == 0x53U || sub == 0x55U || sub == 0x57U ||
					   (was_decrypted && (sub == 0x60U || sub == 0x62U))) {
					tp_handle_vendor_sub(host, peer, node, src_mac, mid,
							     sub, v + 6U, sl);
					handled = true;
				}
			}
		} else if (t == ZMESH_TLV_ASSOC_STA_LINK_METRIC && l >= 7U &&
			   (msg_type == ZMESH_CMDU_AP_METRICS_RESP ||
			    msg_type == ZMESH_CMDU_ASSOC_STA_METRICS_R)) {
			tp_parse_tlv_0x96(host, peer, node, v, l);
			handled = true;
		} else if (t == ZMESH_TLV_ASSOC_CLIENTS && l >= 1U) {
			size_t ao = 1U;
			uint8_t nbss = v[0], bi;
			for (bi = 0U; bi < nbss && ao + 8U <= (size_t)l; ++bi) {
				const uint8_t *bssid = v + ao;
				uint16_t ncli = tp_rd_be16(v + ao + 6U);
				uint16_t ci;
				ao += 8U;
				for (ci = 0U; ci < ncli && ao + 8U <= (size_t)l; ++ci) {
					struct tp_sta_cache *sc = tp_sta_cache_get(peer, v + ao, true);
					if (sc) {
						memcpy(sc->bssid, bssid, 6U);
						sc->last_seen_ms = now_ms;
					}
					ao += 8U;
				}
			}
		}
		p += 3U + (size_t)l;
	}

	if (peer->sub6a_len > 0U) {
		size_t slen = peer->sub6a_len;
		peer->sub6a_len = 0U;
		tp_handle_vendor_sub(host, peer, node, src_mac, mid,
				     0x6AU, peer->sub6a_buf, slen);
		handled = true;
	}

	return handled ? 1 : 0;
}

static int tplink_on_rx_cmdu(const struct zmesh_mod_host_api *host,
			     const uint8_t src_mac[6], uint16_t msg_type,
			     uint16_t mid, uint8_t flags,
			     const uint8_t *tlv_buf, size_t tlv_len)
{
	uint64_t now_ms;

	if (!host || !src_mac || !tlv_buf || tlv_len == 0U)
		return 0;
	/* CAP / registrar role only: a zmeshd in agent role is not a TP CAP */
	if (!host->is_controller)
		return 0;
	if (memcmp(src_mac, host->local_al_mac, 6U) == 0)
		return 0;

	now_ms = tp_now_ms(host);

	/* Intercept AES-128-CCM encrypted TP-Link CMDU (sub=0x59 + sub=0x58) */
	if (tp_is_sub59_header(tlv_buf, tlv_len)) {
		size_t dec_len = 0U;
		uint64_t rx_pn = 0U;
		bool used_mcast = false;
		struct tp_peer_ctx *peer;

		if (tp_try_decrypt_cmdu(host, src_mac, msg_type, mid, flags,
					tlv_buf, tlv_len,
					g_rx_dec_buf, sizeof(g_rx_dec_buf),
					&dec_len, &rx_pn, &used_mcast)) {
			peer = tp_find_peer(src_mac, src_mac);
			if (peer) {
				uint64_t *last_pn = used_mcast ? &peer->rx_pn_mcast : &peer->rx_pn_ucast;
				bool *pn_init = used_mcast ? &peer->rx_pn_mcast_init : &peer->rx_pn_ucast_init;
				if (*pn_init && rx_pn <= *last_pn)
					return 1;
				*last_pn = rx_pn;
				*pn_init = true;
			}
			return tp_process_tlvs(host, src_mac, msg_type, mid, flags,
					       g_rx_dec_buf, dec_len, true);
		}

		/*
		 * Undecryptable sub=0x59 (e.g. CAP rebooted with fresh keys while
		 * already-paired RE still encrypts with old keys): reset pw_ready
		 * and kick RE immediately (2s rate limit) with 0x0000 + 0x4C so
		 * RE initiates pairwise 0x53 4-way handshake!
		 * Not for a sender known as CAP: an older zmeshd multicasts its
		 * own encrypted bh_info_inform, which is not an RE's traffic.
		 */
		if (tp_cap_known(src_mac, now_ms))
			return 1;
		peer = tp_find_or_alloc_peer(src_mac, src_mac, now_ms);
		if (peer) {
			peer->pw_ready = false;
			peer->rx_pn_ucast = 0U;
			peer->rx_pn_ucast_init = false;
			peer->rx_pn_mcast = 0U;
			peer->rx_pn_mcast_init = false;
			peer->topo_synced = false;
			peer->topo_sync_sent = false;
			(void)tp_sync_node_ir(host, peer);
			if (peer->last_kick_ms == 0U || now_ms < peer->last_kick_ms ||
			    (now_ms - peer->last_kick_ms) >= 2000ULL) {
				peer->last_kick_ms = now_ms;
				tp_ensure_keys();
				tp_send_cap_discovery(host);
				tp_send_bh_info_inform(host);
			}
		}
		return 1;
	}

	return tp_process_tlvs(host, src_mac, msg_type, mid, flags,
			       tlv_buf, tlv_len, false);
}

static void tplink_on_tick(const struct zmesh_mod_host_api *host,
			   struct zmesh_node_ir *nodes, size_t node_count)
{
	uint64_t now_ms;
	size_t i;
	bool has_active_tp = false;

	/*
	 * CAP discovery, bh_info_inform and RE polling are controller duties.
	 * An agent-role zmeshd (e.g. on a Lite FTTR slave) sending them makes
	 * its controller adopt it as a TP-Link RE.
	 */
	if (!host || !host->is_controller)
		return;
	now_ms = tp_now_ms(host);

	/* Sync any TP-Link nodes present in host table into our peer table */
	for (i = 0U; i < node_count && nodes; ++i) {
		if ((strcmp(nodes[i].proto_id, "tplink_tpds") == 0 ||
		     tp_is_tplink_mac(nodes[i].al_mac)) &&
		    !tp_cap_known(nodes[i].al_mac, now_ms)) {
			struct tp_peer_ctx *p = tp_find_peer(nodes[i].al_mac, nodes[i].al_mac);
			if (!p && nodes[i].online)
				p = tp_find_or_alloc_peer(nodes[i].al_mac, nodes[i].al_mac,
							  nodes[i].last_seen_ms ? nodes[i].last_seen_ms : now_ms);
			if (p) {
				nodes[i].caps_mask |= TP_CAPS_BASE;
				if (p->pw_ready) {
					nodes[i].encrypted_ready = true;
					nodes[i].caps_mask |= TP_CAPS_READY;
				}
			}
		}
	}

	/* Per-peer 4s 6-module polling */
	for (i = 0U; i < ZMESH_MAX_NODES; ++i) {
		struct tp_peer_ctx *p = &g_tp_peers[i];
		uint8_t step;

		if (!p->used)
			continue;
		if (now_ms > p->last_seen_ms && (now_ms - p->last_seen_ms) > 60000ULL) {
			if (p->pw_ready && (now_ms - p->last_seen_ms) > 90000ULL)
				p->pw_ready = false;
			continue;
		}
		has_active_tp = true;

		if (!p->pw_ready)
			continue;

		/* If 0x57 ACK was missed, trigger topo_db sync after 3s */
		if (!p->topo_synced && !p->topo_sync_sent &&
		    now_ms >= p->pw_ok_ms && (now_ms - p->pw_ok_ms) >= 3000ULL) {
			p->topo_sync_sent = true;
			tp_sync_cap_to_re_topo_db(host, p->src_mac, false);
		}

		if (p->last_poll_ms == 0U || now_ms < p->last_poll_ms ||
		    (now_ms - p->last_poll_ms) >= 4000ULL) {
			p->last_poll_ms = now_ms;
			step = (uint8_t)(p->poll_step++ % 6U);
			switch (step) {
			case 0U:
				(void)tp_send_passthrough_ds(host, p->src_mac, "dev_info",
					"{\"method\":\"get\",\"device_info\":{\"name\":\"info\"}}");
				break;
			case 1U:
				(void)tp_send_passthrough_ds(host, p->src_mac, "led_get",
					"{\"method\":\"get\",\"led\":{\"name\":\"config\"}}");
				break;
			case 2U:
				(void)tp_send_passthrough_ds(host, p->src_mac, "port_get",
					"{\"method\":\"get\",\"port_manage\":{\"table\":\"dev_info\"}}");
				break;
			case 3U:
				tp_send_wlan_get(host, p);
				break;
			case 4U:
				(void)tp_send_passthrough_ds(host, p->src_mac, "hosts_get",
					"{\"method\":\"get\",\"hosts_info\":{\"table\":\"host_info\"}}");
				break;
			default:
				tp_send_mapd_get(host, p);
				break;
			}
		}
	}

	/* Every 3s: broadcast encrypted sub=0x4C bh_info_inform when TP-Link peers active */
	if (has_active_tp &&
	    (g_tp.last_bh_ms == 0U || now_ms < g_tp.last_bh_ms ||
	     (now_ms - g_tp.last_bh_ms) >= 3000ULL)) {
		g_tp.last_bh_ms = now_ms;
		tp_send_bh_info_inform(host);
	}

	/* Every 10s: plaintext CAP discovery (0x0000) + encrypted Topo/Metrics queries */
	if (g_tp.last_disc_ms == 0U || now_ms < g_tp.last_disc_ms ||
	    (now_ms - g_tp.last_disc_ms) >= 10000ULL) {
		g_tp.last_disc_ms = now_ms;
		tp_send_cap_discovery(host);

		for (i = 0U; i < ZMESH_MAX_NODES; ++i) {
			struct tp_peer_ctx *p = &g_tp_peers[i];
			struct zmesh_node_ir *node;
			uint8_t qtlvs[128], b_one = 0x01U;
			size_t qoff = 0U;

			if (!p->used || !p->pw_ready)
				continue;
			if (now_ms > p->last_seen_ms && (now_ms - p->last_seen_ms) > 60000ULL)
				continue;
			p->last_disc_ms = now_ms;

			/* Encrypted 0x0002 Topology Query (for 0x83 Oper BSS / 0x84 Assoc Clients) */
			if (tp_tlv_put_vendor_sub(qtlvs, sizeof(qtlvs), &qoff, 0x92U, &b_one, 1U) &&
			    tp_tlv_put_common_tail(host, qtlvs, sizeof(qtlvs), &qoff)) {
				(void)tp_send_encrypted_cmdu(host, p->src_mac,
							     ZMESH_CMDU_TOPO_QUERY,
							     tp_next_mid(host), false,
							     0x00U, qtlvs, qoff);
			}

			/* Encrypted 0x800B AP Metrics Query (for 0x800C TLV 0x96 Q8.8 RSSI) */
			node = host->find_node ? host->find_node(host->host_ctx, p->al_mac) : NULL;
			if (node && node->radio_count > 0U) {
				uint8_t mq[40], mtlvs[128];
				uint8_t nb = 0U, ri;
				size_t moff = 0U;
				for (ri = 0U; ri < node->radio_count && ri < ZMESH_MAX_RADIOS && nb < 6U; ++ri) {
					if (!zmesh_mac_is_zero(node->radios[ri].bssid)) {
						memcpy(mq + 1U + (size_t)nb * 6U,
						       node->radios[ri].bssid, 6U);
						++nb;
					}
				}
				if (nb > 0U) {
					mq[0] = nb;
					if (tp_tlv_put(mtlvs, sizeof(mtlvs), &moff,
						       ZMESH_TLV_AP_METRIC_QUERY,
						       mq, (uint16_t)(1U + (size_t)nb * 6U)) &&
					    tp_tlv_put_common_tail(host, mtlvs, sizeof(mtlvs), &moff)) {
						(void)tp_send_encrypted_cmdu(host, p->src_mac,
									     ZMESH_CMDU_AP_METRICS_QUERY,
									     tp_next_mid(host), false,
									     0x00U, mtlvs, moff);
					}
				}
			}
		}
	}
}

static int tp_parse_power_level(const struct zmesh_action_ir *act)
{
	if (act->power_level[0] != '\0') {
		if (strcmp(act->power_level, "0") == 0 ||
		    tp_strcasecmp(act->power_level, "high") == 0 ||
		    tp_strcasecmp(act->power_level, "max") == 0)
			return 0;
		if (strcmp(act->power_level, "1") == 0 ||
		    tp_strcasecmp(act->power_level, "middle") == 0 ||
		    tp_strcasecmp(act->power_level, "mid") == 0 ||
		    tp_strcasecmp(act->power_level, "medium") == 0)
			return 1;
		if (strcmp(act->power_level, "2") == 0 ||
		    tp_strcasecmp(act->power_level, "low") == 0 ||
		    tp_strcasecmp(act->power_level, "min") == 0)
			return 2;
		return -1;
	}
	if (act->txpower_dbm >= 18)
		return 0;
	if (act->txpower_dbm >= 12)
		return 1;
	return 2;
}

static int tp_parse_bw_code(const char *htmode)
{
	if (!htmode || !htmode[0])
		return -1;
	if (strcmp(htmode, "0") == 0 || tp_strcasecmp(htmode, "auto") == 0)
		return 0;
	if (strcmp(htmode, "1") == 0 || strcmp(htmode, "20") == 0 ||
	    tp_strcasecmp(htmode, "HT20") == 0 || tp_strcasecmp(htmode, "VHT20") == 0 ||
	    tp_strcasecmp(htmode, "HE20") == 0 || tp_strcasecmp(htmode, "EHT20") == 0)
		return 1;
	if (strcmp(htmode, "2") == 0 || strcmp(htmode, "40") == 0 ||
	    tp_strcasecmp(htmode, "HT40") == 0 || tp_strcasecmp(htmode, "VHT40") == 0 ||
	    tp_strcasecmp(htmode, "HE40") == 0 || tp_strcasecmp(htmode, "EHT40") == 0)
		return 2;
	if (strcmp(htmode, "3") == 0 || strcmp(htmode, "80") == 0 ||
	    tp_strcasecmp(htmode, "VHT80") == 0 || tp_strcasecmp(htmode, "HE80") == 0 ||
	    tp_strcasecmp(htmode, "EHT80") == 0)
		return 3;
	if (strcmp(htmode, "4") == 0 || strcmp(htmode, "5") == 0 || strcmp(htmode, "160") == 0 ||
	    tp_strcasecmp(htmode, "VHT160") == 0 || tp_strcasecmp(htmode, "HE160") == 0 ||
	    tp_strcasecmp(htmode, "EHT160") == 0)
		return 4;
	return -1;
}

static zmesh_err_t tplink_exec_action(const struct zmesh_mod_host_api *host,
				      struct zmesh_node_ir *target,
				      const struct zmesh_action_ir *act)
{
	struct tp_peer_ctx *peer;

	if (!host || !target || !act)
		return ZMESH_ERR_INVAL;
	peer = tp_find_peer(target->al_mac, target->al_mac);
	if (!peer || !peer->pw_ready)
		return ZMESH_ERR_AUTH;

	switch (act->kind) {
	case ZMESH_ACT_LED_ON:
	case ZMESH_ACT_LED_OFF: {
		bool want_on = (act->kind == ZMESH_ACT_LED_ON);
		char json[192];
		const char *rid;
		int rc;

		if (peer->led_caps == 1U) {
			rid = want_on ? "led_on_1" : "led_off_1";
			(void)snprintf(json, sizeof(json),
				       "{\"method\":\"set\",\"led\":{\"config\":{\"mesh_led_enable\":%d}}}",
				       want_on ? 1 : 0);
		} else {
			rid = want_on ? "led_on" : "led_off";
			(void)snprintf(json, sizeof(json),
				       "{\"method\":\"set\",\"led\":{\"config\":{\"mesh_led_enable\":%d,\"sys_led_enable\":\"%s\"}}}",
				       want_on ? 1 : 0, want_on ? "on" : "off");
		}
		rc = tp_send_passthrough_ds(host, peer->src_mac, rid, json);
		if (rc < 0)
			return ZMESH_ERR_IO;
		target->light_state = want_on ? 1 : 0;
		peer->poll_step = 1U;
		return ZMESH_OK;
	}
	case ZMESH_ACT_REBOOT:
		/* TP-Link TPDS reboot loses the agent/bridge state and requires a
		 * factory reset + re-pair.  Refuse until re-enrollment after boot is
		 * implemented, even if the action is requested directly. */
		return ZMESH_ERR_UNSUPPORTED;

	case ZMESH_ACT_TXPOWER: {
		int lv;
		const char *bname;
		char rid[16], json[128];

		if (act->band > 1U)
			return ZMESH_ERR_INVAL;
		lv = tp_parse_power_level(act);
		if (lv < 0 || lv > 2)
			return ZMESH_ERR_INVAL;
		bname = (act->band == 0U) ? "wlan_host_2g" : "wlan_host_5g";
		(void)snprintf(rid, sizeof(rid), "pwr_%s_%d",
			       (act->band == 0U) ? "2g" : "5g", lv);
		(void)snprintf(json, sizeof(json),
			       "{\"method\":\"set\",\"wireless\":{\"%s\":{\"power\":\"%d\"}}}",
			       bname, lv);
		return (tp_send_passthrough_ds(host, peer->src_mac, rid, json) >= 0)
		       ? ZMESH_OK : ZMESH_ERR_IO;
	}
	case ZMESH_ACT_RADIO_CFG: {
		int bw_code;
		const char *bname;
		char rid[16], fields[96], json[192];
		size_t foff = 0U;
		int n;

		if (act->band > 1U || act->channel > 196U)
			return ZMESH_ERR_INVAL;
		bw_code = tp_parse_bw_code(act->htmode);
		n = snprintf(fields + foff, sizeof(fields) - foff,
			     "\"channel\":\"%u\"", (unsigned)act->channel);
		if (n > 0 && (size_t)n < sizeof(fields) - foff)
			foff += (size_t)n;
		if (bw_code >= 0) {
			n = snprintf(fields + foff, sizeof(fields) - foff,
				     "%s\"bandwidth\":\"%d\"",
				     (foff > 0U) ? "," : "", bw_code);
			if (n > 0 && (size_t)n < sizeof(fields) - foff)
				foff += (size_t)n;
		}
		if (foff == 0U)
			return ZMESH_ERR_INVAL;
		bname = (act->band == 0U) ? "wlan_host_2g" : "wlan_host_5g";
		(void)snprintf(rid, sizeof(rid), "rcfg_%s", (act->band == 0U) ? "2g" : "5g");
		(void)snprintf(json, sizeof(json),
			       "{\"method\":\"set\",\"wireless\":{\"%s\":{%s}}}",
			       bname, fields);
		return (tp_send_passthrough_ds(host, peer->src_mac, rid, json) >= 0)
		       ? ZMESH_OK : ZMESH_ERR_IO;
	}
	case ZMESH_ACT_WIRELESS_SYNC:
		return (tp_send_wireless_config_peer(host, peer, false, false) >= 0)
		       ? ZMESH_OK : ZMESH_ERR_IO;

	case ZMESH_ACT_STEER: {
		uint8_t val[22], pay[48], inner[192];
		size_t poff = 0U, ioff = 0U;

		/* FG-ZRM-17 / M4-R1: Require verified unicast wireless BSSID; reject br-lan local_al_mac */
		if (zmesh_mac_is_zero(act->sta_mac) ||
		    !zmesh_is_verified_unicast_bssid(act->target_bssid) ||
		    (!zmesh_mac_is_zero(host->local_al_mac) &&
		     memcmp(act->target_bssid, host->local_al_mac, 6U) == 0))
			return ZMESH_ERR_INVAL;
		memcpy(val, host->local_al_mac, 6U);
		memcpy(val + 6U, act->sta_mac, 6U);
		tp_wr_be32(val + 12U, 0U);
		memcpy(val + 16U, act->target_bssid, 6U);

		pay[0] = 0x01U;
		tp_wr_be16(pay + 1U, (uint16_t)sizeof(val));
		memcpy(pay + 3U, val, sizeof(val));
		poff = 3U + sizeof(val);
		pay[poff++] = 0x00U;
		pay[poff++] = 0x00U;
		pay[poff++] = 0x00U;

		if (!tp_tlv_put_vendor_sub(inner, sizeof(inner), &ioff, 0x4AU, pay, (uint16_t)poff) ||
		    !tp_tlv_put_common_tail(host, inner, sizeof(inner), &ioff))
			return ZMESH_ERR_NOSPC;
		return (tp_send_encrypted_cmdu(host, peer->src_mac, ZMESH_CMDU_VENDOR_SPECIFIC,
					       tp_next_mid(host), false, 0x4AU, inner, ioff) >= 0)
		       ? ZMESH_OK : ZMESH_ERR_IO;
	}
	case ZMESH_ACT_KICK:
	case ZMESH_ACT_BLOCK:
	case ZMESH_ACT_UNBLOCK: {
		uint8_t val[12], pay[32], inner[192];
		size_t poff = 0U, ioff = 0U;
		bool block = (act->kind != ZMESH_ACT_UNBLOCK);

		if (zmesh_mac_is_zero(act->sta_mac))
			return ZMESH_ERR_INVAL;
		memcpy(val, host->local_al_mac, 6U);
		memcpy(val + 6U, act->sta_mac, 6U);

		pay[0] = block ? 0x01U : 0x02U;
		tp_wr_be16(pay + 1U, (uint16_t)sizeof(val));
		memcpy(pay + 3U, val, sizeof(val));
		poff = 3U + sizeof(val);
		pay[poff++] = 0x00U;
		pay[poff++] = 0x00U;
		pay[poff++] = 0x00U;

		if (!tp_tlv_put_vendor_sub(inner, sizeof(inner), &ioff, 0x49U, pay, (uint16_t)poff) ||
		    !tp_tlv_put_common_tail(host, inner, sizeof(inner), &ioff))
			return ZMESH_ERR_NOSPC;
		return (tp_send_encrypted_cmdu(host, peer->src_mac, ZMESH_CMDU_VENDOR_SPECIFIC,
					       tp_next_mid(host), false, 0x49U, inner, ioff) >= 0)
		       ? ZMESH_OK : ZMESH_ERR_IO;
	}
	default:
		return ZMESH_ERR_UNSUPPORTED;
	}
}

static const struct zmesh_proto_ops g_tplink_ops = {
	.match_frame  = tplink_match,
	.decode_to_ir = tplink_decode,
	.lower_intent = tplink_lower_intent,
	.lower_roam   = NULL,
	.on_rx_cmdu   = tplink_on_rx_cmdu,
	.on_tick      = tplink_on_tick,
	.exec_action  = tplink_exec_action
};

static const struct zmesh_mod_desc g_tplink_desc = {
	.abi_version = ZMESH_MOD_ABI_VERSION,
	.struct_size = sizeof(struct zmesh_mod_desc),
	.kind        = ZMESH_MOD_KIND_PROTOCOL,
	.id          = "tplink_tpds",
	.name        = "TP-Link EasyMesh / TPDS",
	.version     = "1.0.0",
	.vendor      = "TP-Link",
	.ethertype   = ZMESH_ETH_P_1905,
	.oui         = { 0x00U, 0x0AU, 0xEBU },
	.has_oui     = true,
	.caps        = ZMESH_MOD_CAP_EASYMESH | ZMESH_MOD_CAP_OEM_VENDOR | ZMESH_MOD_CAP_ROAM_BTM,
	.proto_ops   = &g_tplink_ops
};

#ifdef ZMESH_MOD_BUILTIN
const struct zmesh_mod_desc *zmesh_mod_tplink_tpds_desc(void)
{
	return &g_tplink_desc;
}
#else
const struct zmesh_mod_desc *zmesh_mod_get_desc(void)
{
	return &g_tplink_desc;
}
#endif
