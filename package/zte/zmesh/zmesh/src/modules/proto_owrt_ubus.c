/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * proto_owrt_ubus.c — Agentless QWRT / OpenWrt / ImmortalWrt Protocol Module
 *
 * Zero-injection controller-side driver (zmesh-mod-owrt-ubus):
 *  - L2 Discovery: IEEE 802.1AB LLDP (0x88CC) with SysDescr matching
 *    QWRT / OpenWrt / ImmortalWrt / LEDE (yields score 0 when ASUS/QMesh OUI
 *    F8:32:E4 is present so proto_aimesh takes priority 92 > 75; FG-ZIR-03).
 *  - L3 Control & Telemetry: Non-blocking HTTP/1.1 POST /ubus JSON-RPC 2.0
 *    state machine against unmodified uhttpd-mod-ubus + rpcd:
 *      * session.login (with FG-ZIR-08 single-attempt auth_failed lockout)
 *      * system.board + uci.get("wireless") + network.wireless.status
 *      * iwinfo.info + iwinfo.assoclist (QCA qcawificfg80211 / MTK mtwifi / nl80211)
 *      * Structured uci.set + uci.apply(rollback=true, timeout=30) + uci.confirm
 *        native 2PC dead-man rollback (FG-ZIR-09, FG-ZIR-10; zero /bin/sh -c)
 *      * hostapd.<if>.bss_transition_request with structured file.exec
 *        hostapd_cli fallback for QWRT qca-hostapd without libubus.so
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "zmesh_1905.h"
#include "zmesh_crypto.h"
#include "zmesh_mod_abi.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#if defined(__GNUC__) || defined(__clang__)
#define ZMESH_NOINLINE __attribute__((noinline))
#else
#define ZMESH_NOINLINE
#endif

#define OWRT_RPC_TIMEOUT_MS   3000ULL
#define OWRT_POLL_PERIOD_MS   5000ULL
#define OWRT_RETRY_BACKOFF_MS 5000ULL
#define OWRT_BODY_CAP         2560U
#define OWRT_TX_CAP           3072U
#define OWRT_RX_CAP           65536U

enum owrt_rpc_step {
	OWRT_STEP_IDLE = 0,
	OWRT_STEP_LOGIN,
	OWRT_STEP_SYS_BOARD,
	OWRT_STEP_UCI_GET_WIRELESS,
	OWRT_STEP_WIFI_STATUS,
	OWRT_STEP_IWINFO_2G,
	OWRT_STEP_IWINFO_5G,
	OWRT_STEP_ASSOC_2G,
	OWRT_STEP_ASSOC_5G,
	OWRT_STEP_NETDEV_STATUS,
	OWRT_STEP_UCI_GET_AP_NET,
	OWRT_STEP_UCI_GET_AP_DHCP,
	OWRT_STEP_UCI_GET_AP_WAN,
	OWRT_STEP_UCI_GET_AP_DEV,
	OWRT_STEP_AP_SET_DHCP,
	OWRT_STEP_AP_DEL_LAN_STATIC,
	OWRT_STEP_AP_SET_LAN_DHCP,
	OWRT_STEP_AP_DISABLE_WAN,
	OWRT_STEP_AP_DISABLE_WAN6,
	OWRT_STEP_AP_ADD_WAN_PORT,
	OWRT_STEP_UCI_SET_2G,
	OWRT_STEP_UCI_DEL_FT_2G,
	OWRT_STEP_UCI_SET_5G,
	OWRT_STEP_UCI_DEL_FT_5G,
	OWRT_STEP_UCI_APPLY,
	OWRT_STEP_UCI_CONFIRM,
	OWRT_STEP_HOSTAPD_ACT,
	OWRT_STEP_HOSTAPD_CLI_ACT,
	OWRT_STEP_HOSTAPD_NR_SET,
	OWRT_STEP_HOSTAPD_CLI_NR_RM,
	OWRT_STEP_HOSTAPD_CLI_NR_SET,
	OWRT_STEP_REBOOT
};

struct owrt_peer {
	bool               in_use;
	uint8_t            al_mac[6];
	char               sid[36];
	uint8_t            cred_hash[ZMESH_HASH256_BYTES];
	bool               has_cred_hash;
	bool               auth_locked;
	bool               board_done;
	bool               relogin_tried;
	bool               used_default_pass;
	bool               auto_synced;
	bool               is_real_host;
	bool               is_qca_wifi;
	bool               ap_checked;
	bool               pending_ap_mode;
	bool               ap_applying;
	bool               ap_need_lan_dhcp;
	bool               ap_need_dhcp_off;
	bool               ap_has_wan;
	uint8_t            addr_tier; /* 0=LLDP/cred IP, 1=ARP IPv4, 2=link_mac fe80, 3=al_mac fe80 */
	uint8_t            link_mac[6];
	char               arp_ip[46];
	char               lldp_ipv6[46];
	char               ap_lan_ip[46];
	char               ap_wan_dev[16];
	char               ap_br_sec[32];
	char               ap_br_ports[160];

	char               uci_sec_2g[32];
	char               uci_sec_5g[32];
	char               ap_if_2g[16];
	char               ap_if_5g[16];

	bool               pending_sync;
	bool               ft_state_known;
	bool               ft_enabled;
	uint16_t           ft_mdid;
	bool               pending_confirm;
	bool               pending_reboot;
	bool               pending_act;
	bool               act_is_kick;
	uint8_t            act_sta[6];
	uint8_t            act_src_bssid[6];
	uint8_t            act_bssid[6];
	uint8_t            act_channel;
	uint8_t            act_steer_flags;
	uint8_t            act_cand_count;
	char               act_cand_nr_hex[ZMESH_MAX_BTM_CANDS][34];
	uint16_t           act_timer;
	char               act_ifname[16];

	bool                     pending_nr_sync;
	uint8_t                  nr_band_idx;
	uint8_t                  nr_cli_idx;
	uint8_t                  nr_rm_idx;
	uint8_t                  nr_count;
	struct zmesh_nr_entry_ir nr_entries[ZMESH_MAX_NR_ENTRIES];
	uint8_t                  nr_vap_bssid[2][6];
	char                     nr_vap_ssid[2][33];
	uint8_t                  nr_prev_bssids[2][ZMESH_MAX_NR_ENTRIES][6];
	uint8_t                  nr_prev_cnt[2];

	uint64_t           last_poll_ms;
	uint64_t           next_allowed_ms;
	uint64_t           sweep_start_ms;
	uint32_t           rpc_seq;

	int                fd;
	bool               connecting;
	enum owrt_rpc_step step;
	enum owrt_rpc_step resume_step;
	uint64_t           req_start_ms;
	size_t             tx_len;
	size_t             tx_off;
	size_t             rx_len;
	char               body_buf[OWRT_BODY_CAP];
	char               tx_buf[OWRT_TX_CAP];
	char               rx_buf[OWRT_RX_CAP];
};

static struct owrt_peer *g_owrt_peers = NULL;

/* ---- Case-insensitive substring helper ---- */

static bool contains_icase(const char *hay, const char *needle)
{
	size_t nlen;

	if (!hay || !needle || !needle[0])
		return false;
	nlen = strlen(needle);
	for (; *hay; ++hay) {
		if (strncasecmp(hay, needle, nlen) == 0)
			return true;
	}
	return false;
}

static bool is_openwrt_sysdescr(const char *s)
{
	return contains_icase(s, "QWRT") ||
	       contains_icase(s, "OpenWrt") ||
	       contains_icase(s, "ImmortalWrt") ||
	       contains_icase(s, "LEDE");
}

static const char *detect_distro_vendor(const char *s)
{
	if (contains_icase(s, "QWRT"))
		return "QWRT";
	if (contains_icase(s, "ImmortalWrt"))
		return "ImmortalWrt";
	return "OpenWrt";
}

/* ---- Bracket-balanced zero-dependency JSON scanner ---- */

static const char *j_skip_ws(const char *p, const char *end)
{
	while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
		p++;
	return p;
}

static const char *j_skip_string(const char *p, const char *end)
{
	if (p >= end || *p != '"')
		return p;
	p++;
	while (p < end) {
		if (*p == '\\') {
			p += (p + 1 < end) ? 2 : 1;
			continue;
		}
		if (*p == '"')
			return p + 1;
		p++;
	}
	return end;
}

static const char *j_skip_value(const char *p, const char *end)
{
	p = j_skip_ws(p, end);
	if (p >= end)
		return end;
	if (*p == '"')
		return j_skip_string(p, end);
	if (*p == '{' || *p == '[') {
		char open_c = *p;
		char close_c = (open_c == '{') ? '}' : ']';
		int depth = 1;
		p++;
		while (p < end && depth > 0) {
			if (*p == '"') {
				p = j_skip_string(p, end);
				continue;
			}
			if (*p == open_c)
				depth++;
			else if (*p == close_c)
				depth--;
			p++;
		}
		return p;
	}
	while (p < end && *p != ',' && *p != '}' && *p != ']' &&
	       *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n')
		p++;
	return p;
}

/*
 * Iterates immediate key-value members of a JSON object [obj_beg, obj_end).
 * On first call *cursor must be NULL; returns true for each member.
 */
static bool j_next_member(const char *obj_beg, const char *obj_end,
			  const char **cursor,
			  char *key_out, size_t key_cap,
			  const char **val_beg_out, const char **val_end_out)
{
	const char *p;
	const char *ks, *ke, *vb, *ve;
	size_t klen = 0U;

	if (!obj_beg || !obj_end || obj_beg >= obj_end)
		return false;
	if (!*cursor) {
		p = j_skip_ws(obj_beg, obj_end);
		if (p >= obj_end || *p != '{')
			return false;
		p++;
	} else {
		p = *cursor;
	}

	p = j_skip_ws(p, obj_end);
	if (p < obj_end && *p == ',')
		p = j_skip_ws(p + 1, obj_end);
	if (p >= obj_end || *p == '}' || *p != '"')
		return false;

	ks = p + 1;
	ke = j_skip_string(p, obj_end);
	if (ke <= ks || ke[-1] != '"')
		return false;
	if (key_out && key_cap > 0U) {
		const char *c = ks;
		while (c < ke - 1 && klen + 1U < key_cap) {
			if (*c == '\\' && c + 1 < ke - 1)
				c++;
			key_out[klen++] = *c++;
		}
		key_out[klen] = '\0';
	}

	p = j_skip_ws(ke, obj_end);
	if (p >= obj_end || *p != ':')
		return false;
	vb = j_skip_ws(p + 1, obj_end);
	ve = j_skip_value(vb, obj_end);
	*val_beg_out = vb;
	*val_end_out = ve;
	*cursor = ve;
	return true;
}

static bool j_next_elem(const char *arr_beg, const char *arr_end,
			const char **cursor,
			const char **val_beg_out, const char **val_end_out)
{
	const char *p, *vb, *ve;

	if (!arr_beg || !arr_end || arr_beg >= arr_end)
		return false;
	if (!*cursor) {
		p = j_skip_ws(arr_beg, arr_end);
		if (p >= arr_end || *p != '[')
			return false;
		p++;
	} else {
		p = *cursor;
	}
	p = j_skip_ws(p, arr_end);
	if (p < arr_end && *p == ',')
		p = j_skip_ws(p + 1, arr_end);
	if (p >= arr_end || *p == ']')
		return false;
	vb = p;
	ve = j_skip_value(vb, arr_end);
	*val_beg_out = vb;
	*val_end_out = ve;
	*cursor = ve;
	return true;
}

static bool j_find_field(const char *obj_beg, const char *obj_end,
			 const char *target_key,
			 const char **val_beg_out, const char **val_end_out)
{
	const char *cur = NULL;
	char k[64];
	const char *vb, *ve;

	while (j_next_member(obj_beg, obj_end, &cur, k, sizeof(k), &vb, &ve)) {
		if (strcmp(k, target_key) == 0) {
			*val_beg_out = vb;
			*val_end_out = ve;
			return true;
		}
	}
	return false;
}

static bool j_val_str(const char *vb, const char *ve, char *out, size_t out_cap)
{
	const char *c;
	size_t n = 0U;

	if (!vb || !ve || !out || out_cap == 0U)
		return false;
	vb = j_skip_ws(vb, ve);
	if (vb >= ve || *vb != '"')
		return false;
	c = vb + 1;
	while (c < ve && *c != '"') {
		if (*c == '\\' && c + 1 < ve)
			c++;
		if (n + 1U < out_cap)
			out[n++] = *c;
		c++;
	}
	out[n] = '\0';
	return (c < ve && *c == '"');
}

static bool j_val_int(const char *vb, const char *ve, int *out)
{
	char tmp[32];
	size_t len;
	char *endp = NULL;
	long v;

	if (!vb || !ve || !out)
		return false;
	vb = j_skip_ws(vb, ve);
	if (vb < ve && *vb == '"')
		vb++;
	if (vb >= ve)
		return false;
	len = (size_t)(ve - vb);
	if (len >= sizeof(tmp))
		len = sizeof(tmp) - 1U;
	memcpy(tmp, vb, len);
	tmp[len] = '\0';
	v = strtol(tmp, &endp, 10);
	if (endp == tmp)
		return false;
	*out = (int)v;
	return true;
}

static bool j_get_str(const char *obj_b, const char *obj_e,
		      const char *key, char *out, size_t out_cap)
{
	const char *vb, *ve;
	return j_find_field(obj_b, obj_e, key, &vb, &ve) &&
	       j_val_str(vb, ve, out, out_cap);
}

static bool j_get_int(const char *obj_b, const char *obj_e,
		      const char *key, int *out)
{
	const char *vb, *ve;
	return j_find_field(obj_b, obj_e, key, &vb, &ve) &&
	       j_val_int(vb, ve, out);
}

static bool j_get_bool(const char *obj_b, const char *obj_e,
		       const char *key, bool *out)
{
	const char *vb, *ve;
	if (!out || !j_find_field(obj_b, obj_e, key, &vb, &ve))
		return false;
	vb = j_skip_ws(vb, ve);
	if (vb + 4 <= ve && strncmp(vb, "true", 4U) == 0) {
		*out = true;
		return true;
	}
	if (vb + 5 <= ve && strncmp(vb, "false", 5U) == 0) {
		*out = false;
		return true;
	}
	return false;
}

static bool lookup_arp_ipv4(const uint8_t mac[6], char *out, size_t cap);
static bool lookup_dhcp_lease_ipv4(const uint8_t mac[6], char *out, size_t cap);
static struct owrt_peer *get_or_alloc_peer(const uint8_t al_mac[6]);

/* ---- L2 LLDP Match & Decode ---- */

static int owrt_ubus_match(const struct zmesh_rx_frame *rx)
{
	struct zmesh_lldp_info lldp;

	if (!rx || rx->ethertype != ZMESH_ETH_P_LLDP || !rx->payload)
		return 0;
	if (zmesh_lldp_parse(rx->payload, rx->payload_len, &lldp) != ZMESH_OK)
		return 0;
	/* FG-ZIR-03: yield unconditionally to proto_aimesh when F8:32:E4 is present */
	if (lldp.has_aimesh_oui)
		return 0;
	if (is_openwrt_sysdescr(lldp.sys_descr))
		return 75;
	return 0;
}

static zmesh_err_t owrt_ubus_decode(const struct zmesh_rx_frame *rx,
				    struct zmesh_ir_event *ev)
{
	struct zmesh_lldp_info lldp;

	if (!rx || !ev)
		return ZMESH_ERR_INVAL;
	if (zmesh_lldp_parse(rx->payload, rx->payload_len, &lldp) != ZMESH_OK)
		return ZMESH_ERR_PARSE;
	if (lldp.has_aimesh_oui || !is_openwrt_sysdescr(lldp.sys_descr))
		return ZMESH_ERR_UNSUPPORTED;

	memset(ev, 0, sizeof(*ev));
	ev->kind = ZMESH_IR_EV_NODE_SEEN;
	memcpy(ev->src_mac, rx->src_mac, 6U);

	/* FG-ZIR-02: canonical AL-MAC from LLDP Chassis ID Subtype 4 */
	if (lldp.has_chassis_mac)
		memcpy(ev->node.al_mac, lldp.chassis_mac, 6U);
	else if (lldp.has_port_mac)
		memcpy(ev->node.al_mac, lldp.port_mac, 6U);
	else
		memcpy(ev->node.al_mac, rx->src_mac, 6U);

	(void)snprintf(ev->source_proto, sizeof(ev->source_proto), "owrt_ubus");
	(void)snprintf(ev->node.proto_id, sizeof(ev->node.proto_id), "owrt_ubus");
	(void)snprintf(ev->node.vendor, sizeof(ev->node.vendor), "%s",
		       detect_distro_vendor(lldp.sys_descr));
	if (lldp.sys_name[0])
		(void)snprintf(ev->node.name, sizeof(ev->node.name), "%.47s", lldp.sys_name);
	if (lldp.sys_descr[0])
		(void)snprintf(ev->node.fw_ver, sizeof(ev->node.fw_ver), "%.31s", lldp.sys_descr);
	{
		struct owrt_peer *peer = get_or_alloc_peer(ev->node.al_mac);
		char arp_ip[46] = "";
		if (peer) {
			if (!zmesh_mac_is_zero(rx->src_mac))
				memcpy(peer->link_mac, rx->src_mac, 6U);
			else if (lldp.has_port_mac && !zmesh_mac_is_zero(lldp.port_mac))
				memcpy(peer->link_mac, lldp.port_mac, 6U);
			if (lldp.mgmt_ipv6[0])
				(void)snprintf(peer->lldp_ipv6, sizeof(peer->lldp_ipv6), "%s",
					       lldp.mgmt_ipv6);
		}
		if ((lookup_dhcp_lease_ipv4(ev->node.al_mac, arp_ip, sizeof(arp_ip)) ||
		     (!zmesh_mac_is_zero(rx->src_mac) &&
		      lookup_dhcp_lease_ipv4(rx->src_mac, arp_ip, sizeof(arp_ip))) ||
		     lookup_arp_ipv4(ev->node.al_mac, arp_ip, sizeof(arp_ip)) ||
		     (!zmesh_mac_is_zero(rx->src_mac) &&
		      lookup_arp_ipv4(rx->src_mac, arp_ip, sizeof(arp_ip)))) &&
		    arp_ip[0])
			(void)snprintf(ev->node.mgmt_ip, sizeof(ev->node.mgmt_ip), "%s", arp_ip);
		else if (lldp.mgmt_ipv4[0])
			(void)snprintf(ev->node.mgmt_ip, sizeof(ev->node.mgmt_ip), "%s", lldp.mgmt_ipv4);
		else if (lldp.mgmt_ipv6[0])
			(void)snprintf(ev->node.mgmt_ip, sizeof(ev->node.mgmt_ip), "%s", lldp.mgmt_ipv6);
	}

	ev->node.role = ZMESH_ROLE_AGENT;
	ev->node.backhaul = ZMESH_LINK_WIRED;
	ev->node.hops = 1U;
	ev->node.light_state = -1;
	ev->node.online = true;
	ev->node.caps_mask = ZMESH_CAP_REBOOT | ZMESH_CAP_RADIO_OVERRIDE |
			     ZMESH_CAP_STEER | ZMESH_CAP_KICK | ZMESH_CAP_11R_FT;
	(void)snprintf(ev->summary, sizeof(ev->summary),
		       "LLDP %.20s (%.24s ip=%.24s)",
		       ev->node.vendor,
		       ev->node.name[0] ? ev->node.name : "OpenWrt",
		       ev->node.mgmt_ip[0] ? ev->node.mgmt_ip : "none");
	return ZMESH_OK;
}

/* ---- Peer Table & Non-Blocking Socket Helpers ---- */

static void close_peer_fd(struct owrt_peer *p)
{
	if (p && p->fd >= 0) {
		(void)close(p->fd);
		p->fd = -1;
	}
	if (p) {
		p->connecting = false;
		p->tx_len = 0U;
		p->tx_off = 0U;
		p->rx_len = 0U;
	}
}

static void wipe_peer(struct owrt_peer *p)
{
	if (!p)
		return;
	close_peer_fd(p);
	zmesh_wipe_secret(p, sizeof(*p));
	p->fd = -1;
}

static struct owrt_peer *get_or_alloc_peer(const uint8_t al_mac[6])
{
	size_t i, free_i = ZMESH_MAX_NODES;

	if (!al_mac || zmesh_mac_is_zero(al_mac))
		return NULL;
	if (!g_owrt_peers) {
		g_owrt_peers = (struct owrt_peer *)calloc(ZMESH_MAX_NODES, sizeof(*g_owrt_peers));
		if (!g_owrt_peers)
			return NULL;
		for (i = 0U; i < ZMESH_MAX_NODES; ++i)
			g_owrt_peers[i].fd = -1;
	}
	for (i = 0U; i < ZMESH_MAX_NODES; ++i) {
		if (g_owrt_peers[i].in_use &&
		    memcmp(g_owrt_peers[i].al_mac, al_mac, 6U) == 0)
			return &g_owrt_peers[i];
		if (!g_owrt_peers[i].in_use && free_i == ZMESH_MAX_NODES)
			free_i = i;
	}
	if (free_i == ZMESH_MAX_NODES)
		return NULL;
	memset(&g_owrt_peers[free_i], 0, sizeof(g_owrt_peers[free_i]));
	g_owrt_peers[free_i].in_use = true;
	g_owrt_peers[free_i].fd = -1;
	memcpy(g_owrt_peers[free_i].al_mac, al_mac, 6U);
	return &g_owrt_peers[free_i];
}

static void compute_cred_hash(const struct zmesh_node_cred *cred,
			      uint8_t digest[ZMESH_HASH256_BYTES])
{
	struct zmesh_hash256_state st;
	zmesh_hash256_reset(&st);
	zmesh_hash256_feed(&st, cred->host, strlen(cred->host));
	zmesh_hash256_feed(&st, ":", 1U);
	zmesh_hash256_feed(&st, cred->username, strlen(cred->username));
	zmesh_hash256_feed(&st, ":", 1U);
	zmesh_hash256_feed(&st, cred->password, strlen(cred->password));
	zmesh_hash256_finish(&st, digest);
}

static int (*g_owrt_test_dialer)(const char *host, uint16_t port, void *ctx) = NULL;
static void *g_owrt_test_dialer_ctx = NULL;

void zmesh_owrt_ubus_set_test_dialer(int (*fn)(const char *host, uint16_t port, void *ctx),
				     void *ctx)
{
	g_owrt_test_dialer = fn;
	g_owrt_test_dialer_ctx = ctx;
}

static int open_nonblock_ubus_conn(const struct zmesh_node_cred *cred, bool *connecting_out)
{
	int fd, fl, rc;

	*connecting_out = false;
	if (!cred || !cred->host[0])
		return -1;

	if (strncmp(cred->host, "twin:", 5U) == 0 && g_owrt_test_dialer) {
		fd = g_owrt_test_dialer(cred->host, cred->port ? cred->port : 80U,
					g_owrt_test_dialer_ctx);
		if (fd < 0)
			return -1;
		fl = fcntl(fd, F_GETFL, 0);
		if (fl >= 0)
			(void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
		return fd;
	}

	if (strncmp(cred->host, "unix:", 5U) == 0) {
		struct sockaddr_un un;
		const char *upath = cred->host + 5U;
		size_t ulen = strlen(upath);

		if (ulen == 0U || ulen >= sizeof(un.sun_path))
			return -1;
		fd = socket(AF_UNIX, SOCK_STREAM, 0);
		if (fd < 0)
			return -1;
		fl = fcntl(fd, F_GETFL, 0);
		if (fl >= 0)
			(void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
		memset(&un, 0, sizeof(un));
		un.sun_family = AF_UNIX;
		memcpy(un.sun_path, upath, ulen + 1U);
		rc = connect(fd, (struct sockaddr *)&un, (socklen_t)sizeof(un));
		if (rc == 0)
			return fd;
		if (errno == EINPROGRESS) {
			*connecting_out = true;
			return fd;
		}
		(void)close(fd);
		return -1;
	}

	if (strchr(cred->host, ':') != NULL) {
		struct sockaddr_in6 sin6;
		char ip6[64];
		const char *pct = strchr(cred->host, '%');
		size_t alen = pct ? (size_t)(pct - cred->host) : strlen(cred->host);
		const char *scope_if = (pct && pct[1]) ? (pct + 1) : "br-lan";

		if (alen == 0U || alen >= sizeof(ip6))
			return -1;
		memcpy(ip6, cred->host, alen);
		ip6[alen] = '\0';

		memset(&sin6, 0, sizeof(sin6));
		sin6.sin6_family = AF_INET6;
		sin6.sin6_port = htons(cred->port ? cred->port : 80U);
		if (inet_pton(AF_INET6, ip6, &sin6.sin6_addr) != 1)
			return -1;
		if (IN6_IS_ADDR_LOOPBACK(&sin6.sin6_addr) ||
		    IN6_IS_ADDR_UNSPECIFIED(&sin6.sin6_addr) ||
		    IN6_IS_ADDR_MULTICAST(&sin6.sin6_addr))
			return -1;
		if (IN6_IS_ADDR_V4MAPPED(&sin6.sin6_addr)) {
			uint8_t o0 = sin6.sin6_addr.s6_addr[12];
			if (o0 == 0U || o0 == 127U || o0 >= 224U)
				return -1;
		}
		if (IN6_IS_ADDR_LINKLOCAL(&sin6.sin6_addr))
			sin6.sin6_scope_id = if_nametoindex(scope_if);

		fd = socket(AF_INET6, SOCK_STREAM, 0);
		if (fd < 0)
			return -1;
		fl = fcntl(fd, F_GETFL, 0);
		if (fl >= 0)
			(void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
		rc = connect(fd, (struct sockaddr *)&sin6, (socklen_t)sizeof(sin6));
		if (rc == 0)
			return fd;
		if (errno == EINPROGRESS) {
			*connecting_out = true;
			return fd;
		}
		(void)close(fd);
		return -1;
	}

	{
		struct sockaddr_in sin;
		memset(&sin, 0, sizeof(sin));
		sin.sin_family = AF_INET;
		sin.sin_port = htons(cred->port ? cred->port : 80U);
		if (inet_pton(AF_INET, cred->host, &sin.sin_addr) != 1)
			return -1;
		{
			uint8_t o0 = (uint8_t)(ntohl(sin.sin_addr.s_addr) >> 24);
			if (o0 == 0U || o0 == 127U || o0 >= 224U)
				return -1;
		}

		fd = socket(AF_INET, SOCK_STREAM, 0);
		if (fd < 0)
			return -1;
		fl = fcntl(fd, F_GETFL, 0);
		if (fl >= 0)
			(void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
		rc = connect(fd, (struct sockaddr *)&sin, (socklen_t)sizeof(sin));
		if (rc == 0)
			return fd;
		if (errno == EINPROGRESS) {
			*connecting_out = true;
			return fd;
		}
		(void)close(fd);
		return -1;
	}
}

static const char *akm_to_uci_encryption(uint8_t akm_mask, const char *passphrase)
{
	if (!passphrase || !passphrase[0] || (akm_mask & ZMESH_AKM_OPEN) != 0U)
		return "none";
	if ((akm_mask & ZMESH_AKM_PSK2_SAE) == ZMESH_AKM_PSK2_SAE)
		return "sae-mixed";
	if ((akm_mask & ZMESH_AKM_SAE) != 0U)
		return "sae";
	return "psk2+ccmp";
}

static void owrt_ssid_to_hex(const char *ssid, char *hex_out, size_t hex_cap)
{
	static const char lut[] = "0123456789abcdef";
	size_t i, n;

	if (!hex_out || hex_cap == 0U)
		return;
	hex_out[0] = '\0';
	if (!ssid)
		return;
	n = strnlen(ssid, 32U);
	if (n * 2U + 1U > hex_cap)
		n = (hex_cap - 1U) / 2U;
	for (i = 0U; i < n; ++i) {
		uint8_t b = (uint8_t)ssid[i];
		hex_out[i * 2U]      = lut[(b >> 4) & 0x0FU];
		hex_out[i * 2U + 1U] = lut[b & 0x0FU];
	}
	hex_out[n * 2U] = '\0';
}

static bool owrt_entry_matches_band(const struct owrt_peer *p,
				    const struct zmesh_mod_host_api *host,
				    uint8_t band,
				    const struct zmesh_nr_entry_ir *e)
{
	const char *band_ssid = "";
	const char *want_ssid;

	zmesh_host_band_cred(host, band, &band_ssid, NULL, NULL);
	want_ssid = (band < 2U && p->nr_vap_ssid[band][0]) ? p->nr_vap_ssid[band] : band_ssid;
	if (!e || !e->nr_hex26[0] || !e->ssid[0])
		return false;
	if (band < 2U && !zmesh_mac_is_zero(p->nr_vap_bssid[band]) &&
	    memcmp(p->nr_vap_bssid[band], e->bssid, 6U) == 0)
		return false;
	if (want_ssid && want_ssid[0] && strcmp(want_ssid, e->ssid) != 0)
		return false;
	return true;
}

static void owrt_record_band_nr_snapshot(struct owrt_peer *p,
					 const struct zmesh_mod_host_api *host,
					 uint8_t band)
{
	uint8_t i, cnt = 0U;
	if (band >= 2U)
		return;
	for (i = 0U; i < p->nr_count && i < ZMESH_MAX_NR_ENTRIES; ++i) {
		if (owrt_entry_matches_band(p, host, band, &p->nr_entries[i]) &&
		    cnt < ZMESH_MAX_NR_ENTRIES) {
			memcpy(p->nr_prev_bssids[band][cnt++], p->nr_entries[i].bssid, 6U);
		}
	}
	p->nr_prev_cnt[band] = cnt;
}

static bool owrt_find_next_stale_rm(struct owrt_peer *p,
				    const struct zmesh_mod_host_api *host,
				    uint8_t band, uint8_t *out_mac)
{
	if (band >= 2U)
		return false;
	while (p->nr_rm_idx < p->nr_prev_cnt[band]) {
		const uint8_t *old_m = p->nr_prev_bssids[band][p->nr_rm_idx++];
		bool keep = false;
		uint8_t i;
		for (i = 0U; i < p->nr_count && i < ZMESH_MAX_NR_ENTRIES; ++i) {
			if (owrt_entry_matches_band(p, host, band, &p->nr_entries[i]) &&
			    memcmp(p->nr_entries[i].bssid, old_m, 6U) == 0) {
				keep = true;
				break;
			}
		}
		if (!keep) {
			memcpy(out_mac, old_m, 6U);
			return true;
		}
	}
	return false;
}

static bool owrt_find_next_cli_set(struct owrt_peer *p,
				   const struct zmesh_mod_host_api *host,
				   uint8_t band,
				   const struct zmesh_nr_entry_ir **out_e)
{
	while (p->nr_cli_idx < p->nr_count && p->nr_cli_idx < ZMESH_MAX_NR_ENTRIES) {
		const struct zmesh_nr_entry_ir *e = &p->nr_entries[p->nr_cli_idx++];
		if (owrt_entry_matches_band(p, host, band, e)) {
			*out_e = e;
			return true;
		}
	}
	return false;
}

static void owrt_advance_nr_band(struct owrt_peer *p)
{
	p->nr_rm_idx = 0U;
	p->nr_cli_idx = 0U;
	if (p->nr_band_idx == 0U && p->ap_if_5g[0]) {
		p->nr_band_idx = 1U;
	} else {
		p->pending_nr_sync = false;
		p->nr_band_idx = 0U;
	}
}

ZMESH_NOINLINE
static int owrt_format_rrm_nr_set_json(char *out, size_t out_cap,
				       uint32_t id, const char *sid,
				       const char *ifname,
				       const struct owrt_peer *p,
				       const struct zmesh_mod_host_api *host,
				       uint8_t band)
{
	char eif[32];
	size_t pos = 0U, added = 0U;
	uint8_t i;
	int n;

	zmesh_json_escape(eif, sizeof(eif), ifname);
	n = snprintf(out, out_cap,
		     "{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"call\","
		     "\"params\":[\"%s\",\"hostapd.%s\",\"rrm_nr_set\",{\"list\":[",
		     (unsigned)id, sid, eif);
	if (n <= 0 || (size_t)n >= out_cap)
		return -1;
	pos = (size_t)n;

	for (i = 0U; i < p->nr_count && i < ZMESH_MAX_NR_ENTRIES; ++i) {
		const struct zmesh_nr_entry_ir *e = &p->nr_entries[i];
		char bmac[18], essid[136];
		if (!owrt_entry_matches_band(p, host, band, e))
			continue;
		zmesh_format_mac(e->bssid, bmac);
		zmesh_json_escape(essid, sizeof(essid), e->ssid);
		n = snprintf(out + pos, out_cap - pos,
			     "%s[\"%s\",\"%s\",\"%s\"]",
			     (added > 0U) ? "," : "", bmac, essid, e->nr_hex26);
		if (n <= 0 || pos + (size_t)n + 8U >= out_cap)
			break;
		pos += (size_t)n;
		added++;
	}
	n = snprintf(out + pos, out_cap - pos, "]}]}");
	if (n <= 0 || pos + (size_t)n >= out_cap)
		return -1;
	return (int)(pos + (size_t)n);
}

ZMESH_NOINLINE
static int owrt_format_hostapd_cli_set_nr_json(char *out, size_t out_cap,
					       uint32_t id, const char *sid,
					       const char *ifname,
					       const struct zmesh_nr_entry_ir *e)
{
	char eif[32], bmac[18], hex_ssid[68];

	zmesh_json_escape(eif, sizeof(eif), ifname);
	zmesh_format_mac(e->bssid, bmac);
	owrt_ssid_to_hex(e->ssid, hex_ssid, sizeof(hex_ssid));
	return snprintf(out, out_cap,
			"{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"call\","
			"\"params\":[\"%s\",\"file\",\"exec\","
			"{\"command\":\"/usr/sbin/hostapd_cli\","
			"\"params\":[\"-i\",\"%s\",\"set_neighbor\",\"%s\","
			"\"ssid=%s\",\"nr=%s\"]}]}",
			(unsigned)id, sid, eif, bmac, hex_ssid, e->nr_hex26);
}

ZMESH_NOINLINE
static bool build_ubus_http_req(struct owrt_peer *p,
				const struct zmesh_mod_host_api *host,
				const struct zmesh_node_cred *cred,
				enum owrt_rpc_step step)
{
#define body (p->body_buf)
	const char *sid = p->sid[0] ? p->sid : "00000000000000000000000000000000";
	int blen = -1, hlen;
	uint32_t id = ++p->rpc_seq;

	switch (step) {
	case OWRT_STEP_LOGIN: {
		char eu[64], ep[160];
		zmesh_json_escape(eu, sizeof(eu), cred->username[0] ? cred->username : "root");
		zmesh_json_escape(ep, sizeof(ep), cred->password);
		blen = snprintf(body, sizeof(body),
				"{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"call\","
				"\"params\":[\"00000000000000000000000000000000\","
				"\"session\",\"login\",{\"username\":\"%s\",\"password\":\"%s\"}]}",
				(unsigned)id, eu, ep);
		zmesh_wipe_secret(ep, sizeof(ep));
		break;
	}
	case OWRT_STEP_SYS_BOARD:
		blen = snprintf(body, sizeof(body),
				"{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"call\","
				"\"params\":[\"%s\",\"system\",\"board\",{}]}",
				(unsigned)id, sid);
		break;
	case OWRT_STEP_UCI_GET_WIRELESS:
		blen = snprintf(body, sizeof(body),
				"{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"call\","
				"\"params\":[\"%s\",\"uci\",\"get\",{\"config\":\"wireless\"}]}",
				(unsigned)id, sid);
		break;
	case OWRT_STEP_WIFI_STATUS:
		blen = snprintf(body, sizeof(body),
				"{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"call\","
				"\"params\":[\"%s\",\"network.wireless\",\"status\",{}]}",
				(unsigned)id, sid);
		break;
	case OWRT_STEP_IWINFO_2G:
	case OWRT_STEP_IWINFO_5G: {
		const char *ifn = (step == OWRT_STEP_IWINFO_2G) ? p->ap_if_2g : p->ap_if_5g;
		char eif[32];
		zmesh_json_escape(eif, sizeof(eif), ifn);
		blen = snprintf(body, sizeof(body),
				"{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"call\","
				"\"params\":[\"%s\",\"iwinfo\",\"info\",{\"device\":\"%s\"}]}",
				(unsigned)id, sid, eif);
		break;
	}
	case OWRT_STEP_ASSOC_2G:
	case OWRT_STEP_ASSOC_5G: {
		const char *ifn = (step == OWRT_STEP_ASSOC_2G) ? p->ap_if_2g : p->ap_if_5g;
		char eif[32];
		zmesh_json_escape(eif, sizeof(eif), ifn);
		blen = snprintf(body, sizeof(body),
				"{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"call\","
				"\"params\":[\"%s\",\"iwinfo\",\"assoclist\",{\"device\":\"%s\"}]}",
				(unsigned)id, sid, eif);
		break;
	}
	case OWRT_STEP_NETDEV_STATUS:
		blen = snprintf(body, sizeof(body),
				"{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"call\","
				"\"params\":[\"%s\",\"network.device\",\"status\",{}]}",
				(unsigned)id, sid);
		break;
	case OWRT_STEP_UCI_GET_AP_NET:
		blen = snprintf(body, sizeof(body),
				"{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"call\","
				"\"params\":[\"%s\",\"uci\",\"get\","
				"{\"config\":\"network\",\"section\":\"lan\"}]}",
				(unsigned)id, sid);
		break;
	case OWRT_STEP_UCI_GET_AP_DHCP:
		blen = snprintf(body, sizeof(body),
				"{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"call\","
				"\"params\":[\"%s\",\"uci\",\"get\","
				"{\"config\":\"dhcp\",\"section\":\"lan\"}]}",
				(unsigned)id, sid);
		break;
	case OWRT_STEP_UCI_GET_AP_WAN:
		blen = snprintf(body, sizeof(body),
				"{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"call\","
				"\"params\":[\"%s\",\"uci\",\"get\","
				"{\"config\":\"network\",\"section\":\"wan\"}]}",
				(unsigned)id, sid);
		break;
	case OWRT_STEP_UCI_GET_AP_DEV:
		blen = snprintf(body, sizeof(body),
				"{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"call\","
				"\"params\":[\"%s\",\"uci\",\"get\","
				"{\"config\":\"network\",\"type\":\"device\"}]}",
				(unsigned)id, sid);
		break;
	case OWRT_STEP_AP_SET_DHCP:
		blen = snprintf(body, sizeof(body),
				"{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"call\","
				"\"params\":[\"%s\",\"uci\",\"set\","
				"{\"config\":\"dhcp\",\"section\":\"lan\","
				"\"values\":{\"ignore\":\"1\",\"force\":\"0\","
				"\"dhcpv4\":\"disabled\",\"dhcpv6\":\"disabled\","
				"\"ra\":\"disabled\"}}]}",
				(unsigned)id, sid);
		break;
	case OWRT_STEP_AP_DEL_LAN_STATIC:
		blen = snprintf(body, sizeof(body),
				"{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"call\","
				"\"params\":[\"%s\",\"uci\",\"delete\","
				"{\"config\":\"network\",\"section\":\"lan\","
				"\"options\":[\"ipaddr\",\"netmask\",\"gateway\","
				"\"ip6assign\",\"ip6hint\"]}]}",
				(unsigned)id, sid);
		break;
	case OWRT_STEP_AP_SET_LAN_DHCP:
		blen = snprintf(body, sizeof(body),
				"{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"call\","
				"\"params\":[\"%s\",\"uci\",\"set\","
				"{\"config\":\"network\",\"section\":\"lan\","
				"\"values\":{\"proto\":\"dhcp\",\"peerdns\":\"1\"}}]}",
				(unsigned)id, sid);
		break;
	case OWRT_STEP_AP_DISABLE_WAN:
		blen = snprintf(body, sizeof(body),
				"{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"call\","
				"\"params\":[\"%s\",\"uci\",\"set\","
				"{\"config\":\"network\",\"section\":\"wan\","
				"\"values\":{\"disabled\":\"1\",\"auto\":\"0\"}}]}",
				(unsigned)id, sid);
		break;
	case OWRT_STEP_AP_DISABLE_WAN6:
		blen = snprintf(body, sizeof(body),
				"{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"call\","
				"\"params\":[\"%s\",\"uci\",\"set\","
				"{\"config\":\"network\",\"section\":\"wan6\","
				"\"values\":{\"disabled\":\"1\",\"auto\":\"0\"}}]}",
				(unsigned)id, sid);
		break;
	case OWRT_STEP_AP_ADD_WAN_PORT: {
		char esec[64];
		zmesh_json_escape(esec, sizeof(esec), p->ap_br_sec);
		blen = snprintf(body, sizeof(body),
				"{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"call\","
				"\"params\":[\"%s\",\"uci\",\"set\","
				"{\"config\":\"network\",\"section\":\"%s\","
				"\"values\":{\"ports\":[%s]}}]}",
				(unsigned)id, sid, esec, p->ap_br_ports);
		break;
	}
	case OWRT_STEP_UCI_SET_2G:
	case OWRT_STEP_UCI_SET_5G: {
		const char *sec = (step == OWRT_STEP_UCI_SET_2G) ? p->uci_sec_2g : p->uci_sec_5g;
		const char *eff_ssid = host->ssid;
		const char *eff_pass = host->passphrase;
		uint8_t eff_akm = host->akm_mask;
		const char *enc;
		char esec[64], essid[80], ekey[160], ft_ext[240] = "";

		if (step == OWRT_STEP_UCI_SET_5G && host->split_band && host->ssid_5g[0]) {
			eff_ssid = host->ssid_5g;
			if (host->passphrase_5g[0])
				eff_pass = host->passphrase_5g;
			if (host->akm_mask_5g != 0U)
				eff_akm = host->akm_mask_5g;
			/* An open 5G never gets the 2.4G passphrase */
			if ((eff_akm & ZMESH_AKM_OPEN) != 0U)
				eff_pass = "";
		}
		enc = akm_to_uci_encryption(eff_akm, eff_pass);
		zmesh_json_escape(esec, sizeof(esec), sec);
		zmesh_json_escape(essid, sizeof(essid), eff_ssid);
		zmesh_json_escape(ekey, sizeof(ekey), eff_pass);
		if (p->ft_state_known) {
			bool can_ft = !p->is_qca_wifi && p->ft_enabled && strcmp(enc, "none") != 0 &&
				      strlen(eff_pass) >= 8U;
			bool is_sae = (strcmp(enc, "sae") == 0 || strcmp(enc, "sae-mixed") == 0);
			uint16_t mdid = p->ft_mdid ? p->ft_mdid : 0x5A4DU;
			if (can_ft && is_sae) {
				char kh[33];
				if (zmesh_derive_ft_kh_key(eff_pass, mdid, eff_ssid, kh)) {
					(void)snprintf(ft_ext, sizeof(ft_ext),
						       ",\"ieee80211r\":\"1\",\"mobility_domain\":\"%04x\","
						       "\"ft_over_ds\":\"0\",\"ft_psk_generate_local\":\"0\","
						       "\"r0kh\":[\"ff:ff:ff:ff:ff:ff,*,%s\"],"
						       "\"r1kh\":[\"00:00:00:00:00:00,00:00:00:00:00:00,%s\"]",
						       (unsigned)mdid, kh, kh);
				}
			} else if (can_ft) {
				(void)snprintf(ft_ext, sizeof(ft_ext),
					       ",\"ieee80211r\":\"1\",\"mobility_domain\":\"%04x\","
					       "\"ft_over_ds\":\"0\",\"ft_psk_generate_local\":\"1\"",
					       (unsigned)mdid);
			} else {
				(void)snprintf(ft_ext, sizeof(ft_ext), ",\"ieee80211r\":\"0\"");
			}
		}
		blen = snprintf(body, sizeof(body),
				"{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"call\","
				"\"params\":[\"%s\",\"uci\",\"set\","
				"{\"config\":\"wireless\",\"section\":\"%s\","
				"\"values\":{\"ssid\":\"%s\",\"encryption\":\"%s\","
				"\"key\":\"%s\",\"ieee80211k\":\"1\","
				"\"ieee80211v\":\"1\",\"bss_transition\":\"1\"%s}}]}",
				(unsigned)id, sid, esec, essid, enc, ekey, ft_ext);
		zmesh_wipe_secret(ekey, sizeof(ekey));
		break;
	}
	case OWRT_STEP_UCI_DEL_FT_2G:
	case OWRT_STEP_UCI_DEL_FT_5G: {
		const char *sec = (step == OWRT_STEP_UCI_DEL_FT_2G) ? p->uci_sec_2g : p->uci_sec_5g;
		const char *b_key;
		uint8_t b_akm;
		const char *enc;
		bool keep_psk_gen;
		char esec[64];

		zmesh_host_band_cred(host, (step == OWRT_STEP_UCI_DEL_FT_2G) ? 0U : 1U,
				     NULL, &b_key, &b_akm);
		enc = akm_to_uci_encryption(b_akm, b_key);
		keep_psk_gen = !p->is_qca_wifi && p->ft_enabled && strcmp(enc, "none") != 0 &&
			       strcmp(enc, "sae") != 0 && strcmp(enc, "sae-mixed") != 0;
		zmesh_json_escape(esec, sizeof(esec), sec);
		blen = snprintf(body, sizeof(body),
				"{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"call\","
				"\"params\":[\"%s\",\"uci\",\"delete\","
				"{\"config\":\"wireless\",\"section\":\"%s\","
				"\"options\":[\"r0kh\",\"r1kh\"%s]}]}",
				(unsigned)id, sid, esec,
				keep_psk_gen ? "" : ",\"ft_psk_generate_local\"");
		break;
	}
	case OWRT_STEP_UCI_APPLY:
		/* FG-ZIR-10: native rpcd 30s dead-man rollback until uci.confirm */
		blen = snprintf(body, sizeof(body),
				"{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"call\","
				"\"params\":[\"%s\",\"uci\",\"apply\","
				"{\"rollback\":true,\"timeout\":30}]}",
				(unsigned)id, sid);
		break;
	case OWRT_STEP_UCI_CONFIRM:
		blen = snprintf(body, sizeof(body),
				"{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"call\","
				"\"params\":[\"%s\",\"uci\",\"confirm\",{}]}",
				(unsigned)id, sid);
		break;
	case OWRT_STEP_HOSTAPD_ACT: {
		char smac[18], eif[32], nbrs_json[160];
		bool is_soft = ((p->act_steer_flags & ZMESH_STEER_F_SOFT) != 0U) &&
			       ((p->act_steer_flags & ZMESH_STEER_F_HARD) == 0U);
		unsigned tmr = is_soft ? 0U : (unsigned)(p->act_timer ? p->act_timer : 100U);
		size_t npos = 0U;
		uint8_t ci, added = 0U;

		zmesh_format_mac(p->act_sta, smac);
		zmesh_json_escape(eif, sizeof(eif), p->act_ifname);
		nbrs_json[0] = '\0';
		if (!p->act_is_kick) {
			for (ci = 0U; ci < p->act_cand_count && ci < ZMESH_MAX_BTM_CANDS; ++ci) {
				if (strlen(p->act_cand_nr_hex[ci]) >= 26U) {
					int w = snprintf(nbrs_json + npos, sizeof(nbrs_json) - npos,
							 "%s\"%.32s\"", added ? "," : "",
							 p->act_cand_nr_hex[ci]);
					if (w > 0 && npos + (size_t)w < sizeof(nbrs_json)) {
						npos += (size_t)w;
						added++;
					}
				}
			}
			if (added == 0U && zmesh_is_verified_unicast_bssid(p->act_bssid)) {
				char one_hex[34];
				uint8_t ch = p->act_channel ? p->act_channel : 36U;
				(void)zmesh_build_11k_nr_body(p->act_bssid, (ch <= 14U) ? 0U : 1U,
							      ch, 80U, true, false, true, 0xFFU,
							      NULL, 0U, one_hex, sizeof(one_hex));
				if (one_hex[0]) {
					(void)snprintf(nbrs_json, sizeof(nbrs_json), "\"%s\"", one_hex);
					added = 1U;
				}
			}
		}
		if (p->act_is_kick) {
			blen = snprintf(body, sizeof(body),
					"{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"call\","
					"\"params\":[\"%s\",\"hostapd.%s\",\"del_client\","
					"{\"addr\":\"%s\",\"reason\":5,\"deauth\":true,\"ban_time\":3000}]}",
					(unsigned)id, sid, eif, smac);
		} else if (added > 0U) {
			blen = snprintf(body, sizeof(body),
					"{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"call\","
					"\"params\":[\"%s\",\"hostapd.%s\",\"bss_transition_request\","
					"{\"addr\":\"%s\",\"neighbors\":[%s],"
					"\"disassociation_imminent\":%s,"
					"\"disassociation_timer\":%u,\"abridged\":true}]}",
					(unsigned)id, sid, eif, smac, nbrs_json,
					is_soft ? "false" : "true", tmr);
		} else {
			blen = snprintf(body, sizeof(body),
					"{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"call\","
					"\"params\":[\"%s\",\"hostapd.%s\",\"bss_transition_request\","
					"{\"addr\":\"%s\",\"disassociation_imminent\":%s,"
					"\"disassociation_timer\":%u,\"abridged\":true}]}",
					(unsigned)id, sid, eif, smac,
					is_soft ? "false" : "true", tmr);
		}
		break;
	}
	case OWRT_STEP_HOSTAPD_CLI_ACT: {
		/* FG-ZIR-09: structured argv array via file.exec, zero /bin/sh -c */
		char smac[18], eif[32], cli_nbrs[256];
		bool is_soft = ((p->act_steer_flags & ZMESH_STEER_F_SOFT) != 0U) &&
			       ((p->act_steer_flags & ZMESH_STEER_F_HARD) == 0U);
		unsigned tmr = is_soft ? 0U : (unsigned)(p->act_timer ? p->act_timer : 100U);
		size_t cpos = 0U;
		uint8_t ci;

		zmesh_format_mac(p->act_sta, smac);
		zmesh_json_escape(eif, sizeof(eif), p->act_ifname);
		cli_nbrs[0] = '\0';
		for (ci = 0U; !p->act_is_kick && ci < p->act_cand_count && ci < ZMESH_MAX_BTM_CANDS; ++ci) {
			const char *hx = p->act_cand_nr_hex[ci];
			if (strlen(hx) >= 26U) {
				char b0[3] = { hx[12], hx[13], 0 }, b1[3] = { hx[14], hx[15], 0 };
				char b2[3] = { hx[16], hx[17], 0 }, b3[3] = { hx[18], hx[19], 0 };
				char oc_s[3] = { hx[20], hx[21], 0 }, ch_s[3] = { hx[22], hx[23], 0 };
				char ph_s[3] = { hx[24], hx[25], 0 };
				uint32_t info_le = (uint32_t)strtoul(b0, NULL, 16) |
						   ((uint32_t)strtoul(b1, NULL, 16) << 8) |
						   ((uint32_t)strtoul(b2, NULL, 16) << 16) |
						   ((uint32_t)strtoul(b3, NULL, 16) << 24);
				int w = snprintf(cli_nbrs + cpos, sizeof(cli_nbrs) - cpos,
						 ",\"neighbor=%c%c:%c%c:%c%c:%c%c:%c%c:%c%c,0x%08x,%lu,%lu,%lu\"",
						 hx[0], hx[1], hx[2], hx[3], hx[4], hx[5],
						 hx[6], hx[7], hx[8], hx[9], hx[10], hx[11],
						 (unsigned)info_le,
						 strtoul(oc_s, NULL, 16),
						 strtoul(ch_s, NULL, 16),
						 strtoul(ph_s, NULL, 16));
				if (w > 0 && cpos + (size_t)w < sizeof(cli_nbrs))
					cpos += (size_t)w;
			}
		}
		if (p->act_is_kick) {
			blen = snprintf(body, sizeof(body),
					"{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"call\","
					"\"params\":[\"%s\",\"file\",\"exec\","
					"{\"command\":\"/usr/sbin/hostapd_cli\","
					"\"params\":[\"-i\",\"%s\",\"deauthenticate\",\"%s\"]}]}",
					(unsigned)id, sid, eif, smac);
		} else {
			blen = snprintf(body, sizeof(body),
					"{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"call\","
					"\"params\":[\"%s\",\"file\",\"exec\","
					"{\"command\":\"/usr/sbin/hostapd_cli\","
					"\"params\":[\"-i\",\"%s\",\"bss_tm_req\",\"%s\","
					"\"disassoc_imminent=%u\",\"disassoc_timer=%u\","
					"\"abridged=1\",\"pref=1\"%s]}]}",
					(unsigned)id, sid, eif, smac,
					is_soft ? 0U : 1U, tmr, cli_nbrs);
		}
		break;
	}
	case OWRT_STEP_HOSTAPD_NR_SET: {
		const char *ifn = (p->nr_band_idx == 0U && p->ap_if_2g[0]) ?
				  p->ap_if_2g : (p->ap_if_5g[0] ? p->ap_if_5g : "ath0");
		blen = owrt_format_rrm_nr_set_json(body, sizeof(body), id, sid, ifn,
						   p, host, p->nr_band_idx);
		break;
	}
	case OWRT_STEP_HOSTAPD_CLI_NR_RM: {
		const char *ifn = (p->nr_band_idx == 0U && p->ap_if_2g[0]) ?
				  p->ap_if_2g : (p->ap_if_5g[0] ? p->ap_if_5g : "ath0");
		uint8_t rmac[6];
		char eif[32], bmac[18];
		if (!owrt_find_next_stale_rm(p, host, p->nr_band_idx, rmac))
			return false;
		zmesh_json_escape(eif, sizeof(eif), ifn);
		zmesh_format_mac(rmac, bmac);
		blen = snprintf(body, sizeof(body),
				"{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"call\","
				"\"params\":[\"%s\",\"file\",\"exec\","
				"{\"command\":\"/usr/sbin/hostapd_cli\","
				"\"params\":[\"-i\",\"%s\",\"remove_neighbor\",\"%s\"]}]}",
				(unsigned)id, sid, eif, bmac);
		break;
	}
	case OWRT_STEP_HOSTAPD_CLI_NR_SET: {
		const char *ifn = (p->nr_band_idx == 0U && p->ap_if_2g[0]) ?
				  p->ap_if_2g : (p->ap_if_5g[0] ? p->ap_if_5g : "ath0");
		const struct zmesh_nr_entry_ir *ne = NULL;
		if (!owrt_find_next_cli_set(p, host, p->nr_band_idx, &ne))
			return false;
		blen = owrt_format_hostapd_cli_set_nr_json(body, sizeof(body), id, sid, ifn, ne);
		break;
	}
	case OWRT_STEP_REBOOT:
		blen = snprintf(body, sizeof(body),
				"{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"call\","
				"\"params\":[\"%s\",\"system\",\"reboot\",{}]}",
				(unsigned)id, sid);
		break;
	default:
		return false;
	}

	if (blen <= 0 || (size_t)blen >= sizeof(body))
		return false;

	{
		char host_hdr[80];
		if (strncmp(cred->host, "unix:", 5U) == 0) {
			(void)snprintf(host_hdr, sizeof(host_hdr), "localhost");
		} else if (strchr(cred->host, ':') != NULL) {
			const char *pct = strchr(cred->host, '%');
			size_t alen = pct ? (size_t)(pct - cred->host) : strlen(cred->host);
			if (alen > 60U)
				alen = 60U;
			(void)snprintf(host_hdr, sizeof(host_hdr), "[%.*s]", (int)alen, cred->host);
		} else {
			(void)snprintf(host_hdr, sizeof(host_hdr), "%.79s", cred->host);
		}
		hlen = snprintf(p->tx_buf, sizeof(p->tx_buf),
				"POST /ubus HTTP/1.1\r\n"
				"Host: %s\r\n"
				"Content-Type: application/json\r\n"
				"Connection: close\r\n"
				"Content-Length: %d\r\n\r\n%s",
				host_hdr, blen, body);
	}
	zmesh_wipe_secret(body, sizeof(body));
#undef body
	if (hlen <= 0 || (size_t)hlen >= sizeof(p->tx_buf))
		return false;

	p->tx_len = (size_t)hlen;
	p->tx_off = 0U;
	p->rx_len = 0U;
	return true;
}

static bool start_rpc_step(struct owrt_peer *p,
			   const struct zmesh_mod_host_api *host,
			   const struct zmesh_node_cred *cred,
			   enum owrt_rpc_step step)
{
	bool connecting = false;
	int fd;

	close_peer_fd(p);
	if (!build_ubus_http_req(p, host, cred, step))
		return false;
	fd = open_nonblock_ubus_conn(cred, &connecting);
	if (fd < 0)
		return false;
	p->fd = fd;
	p->connecting = connecting;
	p->step = step;
	p->req_start_ms = host->now_ms;
	return true;
}

/* ---- Radio & Telemetry JSON Parsers ---- */

static struct zmesh_radio_ir *ensure_band_radio(struct zmesh_node_ir *nd, uint8_t band)
{
	uint8_t i;

	for (i = 0U; i < nd->radio_count && i < ZMESH_MAX_RADIOS; ++i) {
		if (nd->radios[i].band == band) {
			nd->radios[i].present = true;
			return &nd->radios[i];
		}
	}
	if (nd->radio_count >= ZMESH_MAX_RADIOS)
		return NULL;
	i = nd->radio_count++;
	memset(&nd->radios[i], 0, sizeof(nd->radios[i]));
	nd->radios[i].band = band;
	nd->radios[i].present = true;
	nd->radios[i].bw_mhz = (band == 0U) ? 20U : 80U;
	(void)snprintf(nd->radios[i].htmode, sizeof(nd->radios[i].htmode),
		       "%s", (band == 0U) ? "HE20" : "HE80");
	return &nd->radios[i];
}

static int infer_band_from_hwmode(const char *hwmode)
{
	size_t len;

	if (!hwmode || !hwmode[0])
		return -1;
	if (contains_icase(hwmode, "6g"))
		return 2;
	if (strcasecmp(hwmode, "11a") == 0 || strcasecmp(hwmode, "11ac") == 0 ||
	    strcasecmp(hwmode, "11an") == 0 || strcasecmp(hwmode, "11anac") == 0)
		return 1;
	if (strcasecmp(hwmode, "11bgn") == 0)
		return 0;
	len = strlen(hwmode);
	if (len >= 3U && strncasecmp(hwmode, "11", 2U) == 0) {
		char last = (char)tolower((unsigned char)hwmode[len - 1U]);
		if (last == 'a')
			return 1;
		if (last == 'g' || last == 'b')
			return 0;
	}
	return -1;
}

static uint8_t infer_band_hint(const char *band_s, int ch, const char *hwmode,
			       const char *dev, const char *ifn)
{
	int hwb;

	if (band_s && (strcasecmp(band_s, "2g") == 0 || strcasecmp(band_s, "2.4g") == 0))
		return 0U;
	if (band_s && strcasecmp(band_s, "6g") == 0)
		return 2U;
	if (band_s && strcasecmp(band_s, "5g") == 0)
		return 1U;
	if (ch >= 1 && ch <= 14)
		return 0U;
	if (ch > 14)
		return 1U;
	hwb = infer_band_from_hwmode(hwmode);
	if (hwb >= 0)
		return (uint8_t)hwb;
	if (ifn && (strncmp(ifn, "rax", 3U) == 0 || strcmp(ifn, "ath1") == 0 ||
		    strcmp(ifn, "wlan1") == 0 || strncmp(ifn, "phy1", 4U) == 0))
		return 1U;
	if (ifn && (strncmp(ifn, "ra", 2U) == 0 || strcmp(ifn, "ath0") == 0 ||
		    strcmp(ifn, "wlan0") == 0 || strncmp(ifn, "phy0", 4U) == 0))
		return 0U;
	if (dev && (strstr(dev, "1_2") != NULL || strcmp(dev, "wifi1") == 0 ||
		    strcmp(dev, "radio1") == 0))
		return 1U;
	return 0U;
}

static void parse_sys_board(struct zmesh_node_ir *nd, const char *pb, const char *pe)
{
	char s[96];
	const char *rb, *re;

	if (j_get_str(pb, pe, "hostname", s, sizeof(s)) && s[0])
		(void)snprintf(nd->name, sizeof(nd->name), "%.47s", s);
	if (j_get_str(pb, pe, "model", s, sizeof(s)) && s[0])
		(void)snprintf(nd->model, sizeof(nd->model), "%.47s", s);
	if (j_get_str(pb, pe, "board_name", s, sizeof(s)) && s[0])
		(void)snprintf(nd->hw_ver, sizeof(nd->hw_ver), "%.23s", s);
	if (j_find_field(pb, pe, "release", &rb, &re)) {
		if (j_get_str(rb, re, "description", s, sizeof(s)) && s[0]) {
			(void)snprintf(nd->fw_ver, sizeof(nd->fw_ver), "%.31s", s);
			(void)snprintf(nd->vendor, sizeof(nd->vendor), "%s",
				       detect_distro_vendor(s));
		} else if (j_get_str(rb, re, "distribution", s, sizeof(s)) && s[0]) {
			(void)snprintf(nd->vendor, sizeof(nd->vendor), "%s",
				       detect_distro_vendor(s));
		}
	}
}

static bool is_plausible_wifi_ifname(const char *s)
{
	size_t i, len;

	if (!s || !s[0])
		return false;
	len = strlen(s);
	if (len < 3U || len >= 16U)
		return false;
	for (i = 0U; i < len; ++i) {
		unsigned char c = (unsigned char)s[i];
		if (!isalnum(c) && c != '_' && c != '-' && c != '.')
			return false;
	}
	if (strncmp(s, "ath", 3U) == 0 && isdigit((unsigned char)s[3]))
		return true;
	if (strncmp(s, "wlan", 4U) == 0 && isdigit((unsigned char)s[4]))
		return true;
	if (strncmp(s, "rax", 3U) == 0 && isdigit((unsigned char)s[3]))
		return true;
	if (strncmp(s, "rai", 3U) == 0 && isdigit((unsigned char)s[3]))
		return true;
	if (strncmp(s, "ra", 2U) == 0 && isdigit((unsigned char)s[2]))
		return true;
	if (strncmp(s, "wl", 2U) == 0 && isdigit((unsigned char)s[2]))
		return true;
	if (strncmp(s, "phy", 3U) == 0 && isdigit((unsigned char)s[3]) &&
	    strstr(s + 4U, "-ap") != NULL)
		return true;
	return false;
}

ZMESH_NOINLINE
static void parse_uci_wireless(struct owrt_peer *p, struct zmesh_node_ir *nd,
			       const char *pb, const char *pe)
{
	const char *vb, *ve, *cur = NULL, *sb, *se;
	char sec[48];
	struct {
		char    name[32];
		uint8_t band;
	} devs[8];
	size_t dev_cnt = 0U;

	if (!j_find_field(pb, pe, "values", &vb, &ve))
		return;

	/* Pass 1: wifi-device sections -> radio band map */
	nd->caps_mask |= ZMESH_CAP_11R_FT;
	p->is_qca_wifi = false;
	while (j_next_member(vb, ve, &cur, sec, sizeof(sec), &sb, &se)) {
		char stype[24] = "", dev_type[24] = "", band_s[16] = "", hwmode[16] = "", ht[16] = "";
		int ch = 0;
		uint8_t b;
		bool dev_is_qca;
		struct zmesh_radio_ir *r;

		if (!j_get_str(sb, se, ".type", stype, sizeof(stype)) ||
		    strcmp(stype, "wifi-device") != 0)
			continue;
		(void)j_get_str(sb, se, "type", dev_type, sizeof(dev_type));
		(void)j_get_str(sb, se, "band", band_s, sizeof(band_s));
		(void)j_get_str(sb, se, "hwmode", hwmode, sizeof(hwmode));
		(void)j_get_str(sb, se, "htmode", ht, sizeof(ht));
		(void)j_get_int(sb, se, "channel", &ch);
		dev_is_qca = contains_icase(dev_type, "qcawifi") ||
			     (strcasecmp(dev_type, "mac80211") != 0 &&
			      strncmp(sec, "wifi", 4U) == 0);
		if (dev_is_qca)
			p->is_qca_wifi = true;
		b = infer_band_hint(band_s, ch, hwmode, sec, NULL);
		if (dev_cnt < 8U) {
			(void)snprintf(devs[dev_cnt].name, sizeof(devs[dev_cnt].name), "%.31s", sec);
			devs[dev_cnt].band = b;
			dev_cnt++;
		}
		r = ensure_band_radio(nd, b);
		if (r) {
			if (ch > 0)
				r->channel = (uint8_t)ch;
			if (ht[0])
				(void)snprintf(r->htmode, sizeof(r->htmode), "%.11s", ht);
			if (strcasecmp(dev_type, "mtwifi") == 0 ||
			    strcasecmp(dev_type, "rtwifi") == 0 ||
			    strncasecmp(sec, "mt", 2U) == 0)
				r->dialect = ZMESH_DIALECT_MTWIFI_LOGAN;
			else if (dev_is_qca)
				r->dialect = ZMESH_DIALECT_QCAWIFI_CFG80211;
			else
				r->dialect = ZMESH_DIALECT_NL80211;
		}
	}
	if (p->is_qca_wifi)
		nd->caps_mask &= (uint16_t)~ZMESH_CAP_11R_FT;

	/* Pass 2: wifi-iface mode='ap' sections */
	cur = NULL;
	while (j_next_member(vb, ve, &cur, sec, sizeof(sec), &sb, &se)) {
		char stype[24] = "", mode[16] = "", dev[32] = "", ifn[16] = "", ssid[33] = "";
		uint8_t b = 0U;
		bool found_b = false;
		size_t i;
		struct zmesh_radio_ir *r;

		if (!j_get_str(sb, se, ".type", stype, sizeof(stype)) ||
		    strcmp(stype, "wifi-iface") != 0)
			continue;
		if (j_get_str(sb, se, "mode", mode, sizeof(mode)) && strcmp(mode, "ap") != 0)
			continue;
		(void)j_get_str(sb, se, "device", dev, sizeof(dev));
		(void)j_get_str(sb, se, "ifname", ifn, sizeof(ifn));
		(void)j_get_str(sb, se, "ssid", ssid, sizeof(ssid));
		{
			const char *eff_ifn = ifn[0] ? ifn :
					      (is_plausible_wifi_ifname(sec) ? sec : "");

			for (i = 0U; i < dev_cnt; ++i) {
				if (strcmp(devs[i].name, dev) == 0) {
					b = devs[i].band;
					found_b = true;
					break;
				}
			}
			if (!found_b)
				b = infer_band_hint(NULL, 0, NULL, dev, eff_ifn);

			if (b == 0U && !p->uci_sec_2g[0]) {
				(void)snprintf(p->uci_sec_2g, sizeof(p->uci_sec_2g), "%.31s", sec);
				if (eff_ifn[0])
					(void)snprintf(p->ap_if_2g, sizeof(p->ap_if_2g), "%.15s", eff_ifn);
			} else if (b >= 1U && !p->uci_sec_5g[0]) {
				(void)snprintf(p->uci_sec_5g, sizeof(p->uci_sec_5g), "%.31s", sec);
				if (eff_ifn[0])
					(void)snprintf(p->ap_if_5g, sizeof(p->ap_if_5g), "%.15s", eff_ifn);
			}
			r = ensure_band_radio(nd, b == 2U ? 2U : b);
			if (r) {
				if (ssid[0])
					(void)snprintf(r->ssid, sizeof(r->ssid), "%s", ssid);
				if (eff_ifn[0] && !r->ifname[0])
					(void)snprintf(r->ifname, sizeof(r->ifname), "%.15s", eff_ifn);
			}
		}
	}
}

ZMESH_NOINLINE
static void parse_wifi_status(struct owrt_peer *p, struct zmesh_node_ir *nd,
			      const char *pb, const char *pe)
{
	const char *cur = NULL, *rb, *re;
	char rname[32];

	while (j_next_member(pb, pe, &cur, rname, sizeof(rname), &rb, &re)) {
		const char *cb, *ce, *ib, *ie, *icur = NULL, *eb, *ee;
		char band_s[16] = "", hwmode[16] = "", ht[16] = "";
		int ch = 0;
		uint8_t b;
		struct zmesh_radio_ir *r;

		bool dis = false;
		if (j_find_field(rb, re, "config", &cb, &ce)) {
			(void)j_get_str(cb, ce, "band", band_s, sizeof(band_s));
			(void)j_get_str(cb, ce, "hwmode", hwmode, sizeof(hwmode));
			(void)j_get_str(cb, ce, "htmode", ht, sizeof(ht));
			(void)j_get_int(cb, ce, "channel", &ch);
		}
		(void)j_get_bool(rb, re, "disabled", &dis);
		b = infer_band_hint(band_s, ch, hwmode, rname, NULL);
		r = ensure_band_radio(nd, b);
		if (r) {
			r->disabled = dis;
			if (ch > 0)
				r->channel = (uint8_t)ch;
			if (ht[0]) {
				(void)snprintf(r->htmode, sizeof(r->htmode), "%.11s", ht);
				if (strstr(ht, "160"))
					r->bw_mhz = 160U;
				else if (strstr(ht, "80"))
					r->bw_mhz = 80U;
				else if (strstr(ht, "40"))
					r->bw_mhz = 40U;
				else if (strstr(ht, "20"))
					r->bw_mhz = 20U;
			}
		}

		if (j_find_field(rb, re, "interfaces", &ib, &ie)) {
			while (j_next_elem(ib, ie, &icur, &eb, &ee)) {
				char sec[32] = "", ifn[16] = "", mode[16] = "", ssid[33] = "";
				const char *icb, *ice;

				(void)j_get_str(eb, ee, "section", sec, sizeof(sec));
				(void)j_get_str(eb, ee, "ifname", ifn, sizeof(ifn));
				if (j_find_field(eb, ee, "config", &icb, &ice)) {
					(void)j_get_str(icb, ice, "mode", mode, sizeof(mode));
					(void)j_get_str(icb, ice, "ssid", ssid, sizeof(ssid));
				}
				if (mode[0] && strcmp(mode, "ap") != 0)
					continue;
				if (b == 0U) {
					if (ifn[0])
						(void)snprintf(p->ap_if_2g, sizeof(p->ap_if_2g), "%s", ifn);
					else if (!p->ap_if_2g[0] && is_plausible_wifi_ifname(sec))
						(void)snprintf(p->ap_if_2g, sizeof(p->ap_if_2g), "%.15s", sec);
					if (sec[0] && !p->uci_sec_2g[0])
						(void)snprintf(p->uci_sec_2g, sizeof(p->uci_sec_2g), "%s", sec);
				} else {
					if (ifn[0])
						(void)snprintf(p->ap_if_5g, sizeof(p->ap_if_5g), "%s", ifn);
					else if (!p->ap_if_5g[0] && is_plausible_wifi_ifname(sec))
						(void)snprintf(p->ap_if_5g, sizeof(p->ap_if_5g), "%.15s", sec);
					if (sec[0] && !p->uci_sec_5g[0])
						(void)snprintf(p->uci_sec_5g, sizeof(p->uci_sec_5g), "%s", sec);
				}
				if (r) {
					if (ifn[0])
						(void)snprintf(r->ifname, sizeof(r->ifname), "%s", ifn);
					else if (!r->ifname[0] && is_plausible_wifi_ifname(sec))
						(void)snprintf(r->ifname, sizeof(r->ifname), "%.15s", sec);
					if (ssid[0])
						(void)snprintf(r->ssid, sizeof(r->ssid), "%s", ssid);
				}
			}
		}
	}
}

ZMESH_NOINLINE
static void parse_iwinfo_info(struct zmesh_node_ir *nd, uint8_t band,
			      const char *pb, const char *pe)
{
	struct zmesh_radio_ir *r = ensure_band_radio(nd, band);
	char s[48];
	int iv = 0;

	if (!r)
		return;
	if (j_get_str(pb, pe, "bssid", s, sizeof(s))) {
		uint8_t mac[6];
		if (zmesh_parse_mac(s, mac) && !zmesh_mac_is_zero(mac)) {
			memcpy(r->bssid, mac, 6U);
			memcpy(r->ruid, mac, 6U);
			r->bssid_verified = ((mac[0] & 0x01U) == 0U);
		}
	}
	if (j_get_str(pb, pe, "ssid", s, sizeof(s)) && s[0])
		(void)snprintf(r->ssid, sizeof(r->ssid), "%.32s", s);
	if (j_get_int(pb, pe, "channel", &iv) && iv > 0 && iv <= 255)
		r->channel = (uint8_t)iv;
	if (j_get_int(pb, pe, "txpower", &iv) && iv > 0 && iv <= 36)
		r->txpower = (int8_t)iv;
	if (j_get_str(pb, pe, "htmode", s, sizeof(s)) && s[0]) {
		(void)snprintf(r->htmode, sizeof(r->htmode), "%.11s", s);
		if (strstr(s, "160"))
			r->bw_mhz = 160U;
		else if (strstr(s, "80"))
			r->bw_mhz = 80U;
		else if (strstr(s, "40"))
			r->bw_mhz = 40U;
		else if (strstr(s, "20"))
			r->bw_mhz = 20U;
	}
}

static void parse_iwinfo_assoc(const struct zmesh_mod_host_api *host,
			       struct zmesh_node_ir *nd, uint8_t band,
			       const char *pb, const char *pe)
{
	const char *rb, *re, *cur = NULL, *eb, *ee;
	struct zmesh_radio_ir *r = ensure_band_radio(nd, band);
	uint16_t cnt = 0U;

	if (!j_find_field(pb, pe, "results", &rb, &re))
		return;
	while (j_next_elem(rb, re, &cur, &eb, &ee)) {
		char mac_s[24] = "";
		struct zmesh_client_ir cli;
		int sig = 0, conn_s = 0, rate_kbps = 0;
		const char *tb, *te;

		if (!j_get_str(eb, ee, "mac", mac_s, sizeof(mac_s)))
			continue;
		memset(&cli, 0, sizeof(cli));
		if (!zmesh_parse_mac(mac_s, cli.mac) || zmesh_mac_is_zero(cli.mac))
			continue;
		if (r && !zmesh_mac_is_zero(r->bssid))
			memcpy(cli.bssid, r->bssid, 6U);
		(void)snprintf(cli.conn_type, sizeof(cli.conn_type), "wifi");
		(void)snprintf(cli.band, sizeof(cli.band), "%s", band == 0U ? "2.4G" : "5G");
		(void)snprintf(cli.vap_role, sizeof(cli.vap_role), "main");
		cli.source_bit = ZMESH_CLI_SRC_OEM_WIFI;
		if (j_get_int(eb, ee, "signal", &sig) && sig < 0)
			cli.signal_dbm = (int8_t)(sig < -100 ? -100 : sig);
		if (j_get_int(eb, ee, "connected_time", &conn_s) && conn_s > 0)
			cli.online_sec = (uint32_t)conn_s;
		if (j_find_field(eb, ee, "tx", &tb, &te)) {
			bool is_eht = false, is_he = false, is_vht = false, is_ht = false;
			if (j_get_int(tb, te, "rate", &rate_kbps) && rate_kbps > 0) {
				uint32_t m = ((uint32_t)rate_kbps + 500U) / 1000U;
				cli.tx_mbps = (uint16_t)(m > 65535U ? 65535U : m);
			}
			(void)j_get_bool(tb, te, "eht", &is_eht);
			(void)j_get_bool(tb, te, "he", &is_he);
			(void)j_get_bool(tb, te, "vht", &is_vht);
			(void)j_get_bool(tb, te, "ht", &is_ht);
			if (is_eht)
				(void)snprintf(cli.phy_mode, sizeof(cli.phy_mode), "11be");
			else if (is_he)
				(void)snprintf(cli.phy_mode, sizeof(cli.phy_mode), "11ax");
			else if (is_vht)
				(void)snprintf(cli.phy_mode, sizeof(cli.phy_mode), "11ac");
			else if (is_ht)
				(void)snprintf(cli.phy_mode, sizeof(cli.phy_mode), "11n");
		}
		rate_kbps = 0;
		if (j_find_field(eb, ee, "rx", &tb, &te)) {
			if (j_get_int(tb, te, "rate", &rate_kbps) && rate_kbps > 0) {
				uint32_t m = ((uint32_t)rate_kbps + 500U) / 1000U;
				cli.rx_mbps = (uint16_t)(m > 65535U ? 65535U : m);
			}
			if (!cli.phy_mode[0]) {
				bool is_eht = false, is_he = false, is_vht = false, is_ht = false;
				(void)j_get_bool(tb, te, "eht", &is_eht);
				(void)j_get_bool(tb, te, "he", &is_he);
				(void)j_get_bool(tb, te, "vht", &is_vht);
				(void)j_get_bool(tb, te, "ht", &is_ht);
				if (is_eht)
					(void)snprintf(cli.phy_mode, sizeof(cli.phy_mode), "11be");
				else if (is_he)
					(void)snprintf(cli.phy_mode, sizeof(cli.phy_mode), "11ax");
				else if (is_vht)
					(void)snprintf(cli.phy_mode, sizeof(cli.phy_mode), "11ac");
				else if (is_ht)
					(void)snprintf(cli.phy_mode, sizeof(cli.phy_mode), "11n");
			}
		}
		if (host->report_client)
			host->report_client(host->host_ctx, nd->al_mac, &cli);
		cnt++;
	}
	if (r)
		r->sta_count = cnt;
}

static bool is_wired_port_ifname(const char *name, int *group_out, int *num_out)
{
	const char *p = NULL;
	int grp = 9, num = 0;

	if (!name || !name[0] || strchr(name, '.') || strchr(name, '-'))
		return false;
	if (strncmp(name, "wan", 3U) == 0) {
		grp = 0;
		p = name + 3U;
	} else if (strncmp(name, "lan", 3U) == 0 && isdigit((unsigned char)name[3])) {
		grp = 1;
		p = name + 3U;
	} else if (strncmp(name, "port", 4U) == 0 && isdigit((unsigned char)name[4])) {
		grp = 2;
		p = name + 4U;
	} else if (strncmp(name, "eth", 3U) == 0 && isdigit((unsigned char)name[3])) {
		grp = 3;
		p = name + 3U;
	} else if (strncmp(name, "sfp", 3U) == 0) {
		grp = 4;
		p = name + 3U;
	} else {
		return false;
	}
	if (*p) {
		const char *q;
		for (q = p; *q; ++q) {
			if (!isdigit((unsigned char)*q))
				return false;
		}
		num = atoi(p);
	}
	if (group_out)
		*group_out = grp;
	if (num_out)
		*num_out = num;
	return true;
}

ZMESH_NOINLINE
static void parse_netdev_status(struct zmesh_node_ir *nd, const char *pb, const char *pe)
{
	struct zmesh_port_ir tmp[ZMESH_MAX_PORTS];
	int grp[ZMESH_MAX_PORTS], num[ZMESH_MAX_PORTS];
	size_t cnt = 0U, i, j;
	const char *cur = NULL, *db, *de;
	char ifn[32];

	memset(tmp, 0, sizeof(tmp));
	while (cnt < ZMESH_MAX_PORTS &&
	       j_next_member(pb, pe, &cur, ifn, sizeof(ifn), &db, &de)) {
		char dtype[32] = "", spd_s[24] = "";
		bool carrier = false, has_carrier = false, up = false;
		const char *sb, *se, *scur = NULL, *eb, *ee;
		int g = 0, n = 0, spd_i = 0;
		uint32_t max_mbps = 0U;
		struct zmesh_port_ir *pt;

		if (!is_wired_port_ifname(ifn, &g, &n))
			continue;
		if (j_get_str(db, de, "type", dtype, sizeof(dtype))) {
			if (strcasecmp(dtype, "bridge") == 0 ||
			    strcasecmp(dtype, "wireless") == 0 ||
			    strcasecmp(dtype, "vlan") == 0)
				continue;
		}
		has_carrier = j_get_bool(db, de, "carrier", &carrier);
		(void)j_get_bool(db, de, "up", &up);

		pt = &tmp[cnt];
		(void)snprintf(pt->ifname, sizeof(pt->ifname), "%.15s", ifn);
		for (i = 0U; ifn[i] && i + 1U < sizeof(pt->label); ++i)
			pt->label[i] = (char)toupper((unsigned char)ifn[i]);
		pt->label[i] = '\0';
		(void)snprintf(pt->role, sizeof(pt->role), "%s", (g == 0) ? "wan" : "lan");
		pt->up = has_carrier ? carrier : up;

		if (j_get_str(db, de, "speed", spd_s, sizeof(spd_s)) && spd_s[0]) {
			char *ep = NULL;
			long sv = strtol(spd_s, &ep, 10);
			if (pt->up && sv > 0L) {
				pt->speed_mbps = (uint32_t)sv;
				if (ep && (*ep == 'F' || *ep == 'f'))
					(void)snprintf(pt->duplex, sizeof(pt->duplex), "full");
				else if (ep && (*ep == 'H' || *ep == 'h'))
					(void)snprintf(pt->duplex, sizeof(pt->duplex), "half");
			}
		} else if (j_get_int(db, de, "speed", &spd_i) && pt->up && spd_i > 0) {
			pt->speed_mbps = (uint32_t)spd_i;
			(void)snprintf(pt->duplex, sizeof(pt->duplex), "full");
		}

		if (j_find_field(db, de, "link-supported", &sb, &se)) {
			while (j_next_elem(sb, se, &scur, &eb, &ee)) {
				char mode_s[32] = "";
				if (j_val_str(eb, ee, mode_s, sizeof(mode_s))) {
					unsigned long mv = strtoul(mode_s, NULL, 10);
					if (mv > max_mbps && mv <= 100000UL)
						max_mbps = (uint32_t)mv;
				}
			}
		}
		pt->max_speed_mbps = max_mbps ? max_mbps : (pt->speed_mbps ? pt->speed_mbps : 1000U);
		grp[cnt] = g;
		num[cnt] = n;
		cnt++;
	}

	if (cnt == 0U)
		return;

	for (i = 0U; i < cnt; ++i) {
		for (j = i + 1U; j < cnt; ++j) {
			if (grp[j] < grp[i] || (grp[j] == grp[i] && num[j] < num[i])) {
				struct zmesh_port_ir tp = tmp[i];
				int tg = grp[i], tn = num[i];
				tmp[i] = tmp[j];
				grp[i] = grp[j];
				num[i] = num[j];
				tmp[j] = tp;
				grp[j] = tg;
				num[j] = tn;
			}
		}
	}
	for (i = 0U; i < cnt; ++i)
		tmp[i].slot = (uint8_t)(i + 1U);

	memcpy(nd->ports, tmp, cnt * sizeof(tmp[0]));
	nd->port_count = (uint8_t)cnt;
	nd->caps_mask |= ZMESH_CAP_PORTS;
}

static void parse_uci_ap_net(struct owrt_peer *p, const char *pb, const char *pe)
{
	const char *vb = pb, *ve = pe;
	char proto[24] = "", ip[46] = "";

	if (j_find_field(pb, pe, "values", &vb, &ve)) {
		(void)j_get_str(vb, ve, "proto", proto, sizeof(proto));
		(void)j_get_str(vb, ve, "ipaddr", ip, sizeof(ip));
	}
	p->ap_need_lan_dhcp = (proto[0] && strcmp(proto, "dhcp") != 0);
	if (ip[0])
		(void)snprintf(p->ap_lan_ip, sizeof(p->ap_lan_ip), "%s", ip);
}

static void parse_uci_ap_dhcp(struct owrt_peer *p, const struct zmesh_node_ir *nd,
			      const char *pb, const char *pe)
{
	const char *vb = pb, *ve = pe;
	char ign[8] = "", v4[16] = "", v6[16] = "", ra[16] = "";
	bool on_lan_bridge, ipv4_dhcp_off;

	if (j_find_field(pb, pe, "values", &vb, &ve)) {
		(void)j_get_str(vb, ve, "ignore", ign, sizeof(ign));
		(void)j_get_str(vb, ve, "dhcpv4", v4, sizeof(v4));
		(void)j_get_str(vb, ve, "dhcpv6", v6, sizeof(v6));
		(void)j_get_str(vb, ve, "ra", ra, sizeof(ra));
	}
	ipv4_dhcp_off = (strcmp(ign, "1") == 0 && strcmp(v4, "server") != 0);
	p->ap_need_dhcp_off = (!ipv4_dhcp_off ||
			       strcmp(v6, "server") == 0 ||
			       strcmp(ra, "server") == 0);
	p->ap_checked = true;

	/* Safety: only auto-convert when connected on br-lan (fe80 link-local or matching LAN IP).
	 * Preserve already-configured static-IP APs (IPv4 DHCP off & reachable on LAN IPv4) so we
	 * can still disable stray dhcpv6/ra without dropping their management IP and breaking
	 * 2PC uci.confirm when no DHCP reservation exists. */
	if (ipv4_dhcp_off && p->addr_tier < 2U &&
	    p->ap_lan_ip[0] && strcmp(p->ap_lan_ip, nd->mgmt_ip) == 0)
		p->ap_need_lan_dhcp = false;
	on_lan_bridge = (p->addr_tier >= 2U) ||
			(p->ap_lan_ip[0] && strcmp(p->ap_lan_ip, nd->mgmt_ip) == 0);
	if (on_lan_bridge && (p->ap_need_lan_dhcp || p->ap_need_dhcp_off))
		p->pending_ap_mode = true;
}

static void parse_uci_ap_wan(struct owrt_peer *p, const char *pb, const char *pe)
{
	const char *vb = pb, *ve = pe;
	char dev[16] = "", dis[8] = "";

	p->ap_has_wan = false;
	p->ap_wan_dev[0] = '\0';
	if (j_find_field(pb, pe, "values", &vb, &ve)) {
		p->ap_has_wan = true;
		(void)j_get_str(vb, ve, "device", dev, sizeof(dev));
		if (!dev[0])
			(void)j_get_str(vb, ve, "ifname", dev, sizeof(dev));
		(void)j_get_str(vb, ve, "disabled", dis, sizeof(dis));
		if (dev[0] && is_wired_port_ifname(dev, NULL, NULL))
			(void)snprintf(p->ap_wan_dev, sizeof(p->ap_wan_dev), "%s", dev);
		if (strcmp(dis, "1") == 0)
			p->ap_has_wan = false;
	}
}

static void parse_uci_ap_dev(struct owrt_peer *p, const char *pb, const char *pe)
{
	const char *vb, *ve, *cur = NULL, *sb, *se;
	char sec[32];

	p->ap_br_sec[0] = '\0';
	p->ap_br_ports[0] = '\0';
	if (!p->ap_wan_dev[0] || !j_find_field(pb, pe, "values", &vb, &ve))
		return;
	while (j_next_member(vb, ve, &cur, sec, sizeof(sec), &sb, &se)) {
		char dname[24] = "";
		const char *pb2, *pe2, *pcur = NULL, *eb, *ee;
		char list[160] = "";
		size_t pos = 0U;
		bool already = false;

		if (!j_get_str(sb, se, "name", dname, sizeof(dname)) ||
		    strcmp(dname, "br-lan") != 0)
			continue;
		if (!j_find_field(sb, se, "ports", &pb2, &pe2))
			break;
		{
			char ewan[32];
			zmesh_json_escape(ewan, sizeof(ewan), p->ap_wan_dev);
			pos = (size_t)snprintf(list, sizeof(list), "\"%s\"", ewan);
		}
		while (j_next_elem(pb2, pe2, &pcur, &eb, &ee)) {
			char pn[24] = "", epn[32];
			if (!j_val_str(eb, ee, pn, sizeof(pn)) || !pn[0])
				continue;
			if (strcmp(pn, p->ap_wan_dev) == 0) {
				already = true;
				break;
			}
			zmesh_json_escape(epn, sizeof(epn), pn);
			if (pos + strlen(epn) + 4U < sizeof(list))
				pos += (size_t)snprintf(list + pos, sizeof(list) - pos,
							",\"%s\"", epn);
		}
		if (!already && pos > 0U) {
			(void)snprintf(p->ap_br_sec, sizeof(p->ap_br_sec), "%.31s", sec);
			(void)snprintf(p->ap_br_ports, sizeof(p->ap_br_ports), "%s", list);
		}
		break;
	}
}

/* ---- Next-Step Scheduler & HTTP Response Completion ---- */

static enum owrt_rpc_step pick_next_step(struct owrt_peer *p, enum owrt_rpc_step finished)
{
	if (!p->sid[0])
		return OWRT_STEP_LOGIN;

	if (finished == OWRT_STEP_LOGIN) {
		if (p->resume_step != OWRT_STEP_IDLE && p->resume_step != OWRT_STEP_LOGIN) {
			enum owrt_rpc_step rs = p->resume_step;
			p->resume_step = OWRT_STEP_IDLE;
			return rs;
		}
		if (!p->board_done)
			return OWRT_STEP_SYS_BOARD;
	}

	if (p->pending_confirm &&
	    finished != OWRT_STEP_UCI_APPLY &&
	    finished != OWRT_STEP_UCI_CONFIRM)
		return OWRT_STEP_UCI_CONFIRM;

	if (p->pending_reboot) {
		p->pending_reboot = false;
		return OWRT_STEP_REBOOT;
	}

	if (p->pending_act) {
		p->pending_act = false;
		return OWRT_STEP_HOSTAPD_ACT;
	}

	if (finished == OWRT_STEP_HOSTAPD_CLI_NR_RM) {
		if (p->nr_rm_idx < p->nr_prev_cnt[p->nr_band_idx])
			return OWRT_STEP_HOSTAPD_CLI_NR_RM;
		return OWRT_STEP_HOSTAPD_CLI_NR_SET;
	}
	if (finished == OWRT_STEP_HOSTAPD_CLI_NR_SET) {
		if (p->nr_cli_idx < p->nr_count)
			return OWRT_STEP_HOSTAPD_CLI_NR_SET;
		return OWRT_STEP_IDLE;
	}
	if (p->pending_nr_sync && (p->ap_if_2g[0] || p->ap_if_5g[0])) {
		return OWRT_STEP_HOSTAPD_NR_SET;
	}

	if (!p->board_done && finished != OWRT_STEP_SYS_BOARD)
		return OWRT_STEP_SYS_BOARD;

	if (finished == OWRT_STEP_SYS_BOARD)
		return OWRT_STEP_UCI_GET_WIRELESS;
	if (finished == OWRT_STEP_UCI_GET_WIRELESS)
		return OWRT_STEP_WIFI_STATUS;

	if (p->pending_sync && (p->uci_sec_2g[0] || p->uci_sec_5g[0])) {
		bool need_del_ft = p->ft_state_known && (!p->ft_enabled || p->is_qca_wifi);
		if (finished != OWRT_STEP_UCI_SET_2G &&
		    finished != OWRT_STEP_UCI_DEL_FT_2G &&
		    finished != OWRT_STEP_UCI_SET_5G &&
		    finished != OWRT_STEP_UCI_DEL_FT_5G &&
		    finished != OWRT_STEP_UCI_APPLY) {
			if (p->uci_sec_2g[0])
				return OWRT_STEP_UCI_SET_2G;
			return OWRT_STEP_UCI_SET_5G;
		}
		if (finished == OWRT_STEP_UCI_SET_2G) {
			if (need_del_ft)
				return OWRT_STEP_UCI_DEL_FT_2G;
			if (p->uci_sec_5g[0])
				return OWRT_STEP_UCI_SET_5G;
			return OWRT_STEP_UCI_APPLY;
		}
		if (finished == OWRT_STEP_UCI_DEL_FT_2G) {
			if (p->uci_sec_5g[0])
				return OWRT_STEP_UCI_SET_5G;
			return OWRT_STEP_UCI_APPLY;
		}
		if (finished == OWRT_STEP_UCI_SET_5G) {
			if (need_del_ft)
				return OWRT_STEP_UCI_DEL_FT_5G;
			return OWRT_STEP_UCI_APPLY;
		}
		if (finished == OWRT_STEP_UCI_DEL_FT_5G)
			return OWRT_STEP_UCI_APPLY;
	}

	if (finished == OWRT_STEP_WIFI_STATUS) {
		if (p->ap_if_2g[0])
			return OWRT_STEP_IWINFO_2G;
		if (p->ap_if_5g[0])
			return OWRT_STEP_IWINFO_5G;
		return OWRT_STEP_NETDEV_STATUS;
	}
	if (finished == OWRT_STEP_IWINFO_2G) {
		if (p->ap_if_5g[0])
			return OWRT_STEP_IWINFO_5G;
		p->sweep_start_ms = zmesh_mono_ms();
		return OWRT_STEP_ASSOC_2G;
	}
	if (finished == OWRT_STEP_IWINFO_5G) {
		p->sweep_start_ms = zmesh_mono_ms();
		if (p->ap_if_2g[0])
			return OWRT_STEP_ASSOC_2G;
		return OWRT_STEP_ASSOC_5G;
	}
	if (finished == OWRT_STEP_ASSOC_2G) {
		if (p->ap_if_5g[0])
			return OWRT_STEP_ASSOC_5G;
		return OWRT_STEP_NETDEV_STATUS;
	}
	if (finished == OWRT_STEP_ASSOC_5G)
		return OWRT_STEP_NETDEV_STATUS;
	if (finished == OWRT_STEP_NETDEV_STATUS) {
		if (p->is_real_host && !p->ap_checked)
			return OWRT_STEP_UCI_GET_AP_NET;
		return OWRT_STEP_IDLE;
	}
	if (finished == OWRT_STEP_UCI_GET_AP_NET)
		return OWRT_STEP_UCI_GET_AP_DHCP;
	if (finished == OWRT_STEP_UCI_GET_AP_DHCP) {
		if (p->pending_ap_mode)
			return OWRT_STEP_UCI_GET_AP_WAN;
		return OWRT_STEP_IDLE;
	}
	if (finished == OWRT_STEP_UCI_GET_AP_WAN)
		return OWRT_STEP_UCI_GET_AP_DEV;
	if (finished == OWRT_STEP_UCI_GET_AP_DEV) {
		if (p->pending_ap_mode) {
			if (p->ap_need_dhcp_off)
				return OWRT_STEP_AP_SET_DHCP;
			if (p->ap_need_lan_dhcp)
				return OWRT_STEP_AP_DEL_LAN_STATIC;
		}
		return OWRT_STEP_IDLE;
	}
	if (finished == OWRT_STEP_AP_SET_DHCP) {
		if (p->ap_need_lan_dhcp)
			return OWRT_STEP_AP_DEL_LAN_STATIC;
		if (p->ap_has_wan)
			return OWRT_STEP_AP_DISABLE_WAN;
		if (p->ap_br_sec[0])
			return OWRT_STEP_AP_ADD_WAN_PORT;
		p->ap_applying = true;
		return OWRT_STEP_UCI_APPLY;
	}
	if (finished == OWRT_STEP_AP_DEL_LAN_STATIC)
		return OWRT_STEP_AP_SET_LAN_DHCP;
	if (finished == OWRT_STEP_AP_SET_LAN_DHCP) {
		if (p->ap_has_wan)
			return OWRT_STEP_AP_DISABLE_WAN;
		if (p->ap_br_sec[0])
			return OWRT_STEP_AP_ADD_WAN_PORT;
		p->ap_applying = true;
		return OWRT_STEP_UCI_APPLY;
	}
	if (finished == OWRT_STEP_AP_DISABLE_WAN)
		return OWRT_STEP_AP_DISABLE_WAN6;
	if (finished == OWRT_STEP_AP_DISABLE_WAN6) {
		if (p->ap_br_sec[0])
			return OWRT_STEP_AP_ADD_WAN_PORT;
		p->ap_applying = true;
		return OWRT_STEP_UCI_APPLY;
	}
	if (finished == OWRT_STEP_AP_ADD_WAN_PORT) {
		p->ap_applying = true;
		return OWRT_STEP_UCI_APPLY;
	}

	if (finished == OWRT_STEP_IDLE) {
		/* Periodic telemetry poll start */
		if (!p->uci_sec_2g[0] && !p->uci_sec_5g[0])
			return OWRT_STEP_UCI_GET_WIRELESS;
		return OWRT_STEP_WIFI_STATUS;
	}

	return OWRT_STEP_IDLE;
}

/*
 * Check whether p->rx_buf[0..rx_len) holds a complete HTTP/1.1 response.
 * Returns: 1 = complete (*body_out, *body_len_out set), 0 = need more bytes, -1 = invalid.
 */
static int check_http_complete(char *buf, size_t len, bool eof_seen,
			       const char **body_out, size_t *body_len_out)
{
	char *hdr_end = NULL;
	size_t i, hdr_len, clen = 0U;
	bool has_clen = false, is_chunked = false;

	for (i = 0U; i + 3U < len; ++i) {
		if (buf[i] == '\r' && buf[i + 1U] == '\n' &&
		    buf[i + 2U] == '\r' && buf[i + 3U] == '\n') {
			hdr_end = buf + i + 4U;
			break;
		}
	}
	if (!hdr_end)
		return eof_seen ? -1 : 0;

	hdr_len = (size_t)(hdr_end - buf);
	for (i = 0U; i + 15U < hdr_len; ++i) {
		if (i == 0U || buf[i - 1U] == '\n') {
			if (strncasecmp(buf + i, "Content-Length:", 15U) == 0) {
				const char *v = buf + i + 15U;
				char *ep = NULL;
				unsigned long cl_ul;
				while (v < hdr_end && (*v == ' ' || *v == '\t'))
					v++;
				if (v >= hdr_end || !isdigit((unsigned char)*v))
					return -1;
				errno = 0;
				cl_ul = strtoul(v, &ep, 10);
				if (ep == v || errno == ERANGE || cl_ul > (unsigned long)OWRT_RX_CAP)
					return -1;
				clen = (size_t)cl_ul;
				has_clen = true;
			} else if (i + 18U < hdr_len &&
				   strncasecmp(buf + i, "Transfer-Encoding:", 18U) == 0) {
				const char *v = buf + i + 18U;
				while (v < hdr_end && *v != '\r' && *v != '\n') {
					if (v + 7 <= hdr_end && strncasecmp(v, "chunked", 7U) == 0) {
						is_chunked = true;
						break;
					}
					v++;
				}
			}
		}
	}

	if (is_chunked) {
		/* Decode RFC 7230 Transfer-Encoding: chunked in-place once final 0-chunk arrives */
		size_t rem = len - hdr_len;
		const char *p = hdr_end;
		const char *end = hdr_end + rem;
		const char *scan = p;
		bool complete = false;

		while (scan < end) {
			const char *crlf = NULL;
			char *ep = NULL;
			unsigned long csz;
			size_t avail;

			for (const char *q = scan; q + 1 < end; ++q) {
				if (q[0] == '\r' && q[1] == '\n') {
					crlf = q;
					break;
				}
			}
			if (!crlf)
				break;
			if (!isxdigit((unsigned char)*scan))
				return -1;
			errno = 0;
			csz = strtoul(scan, &ep, 16);
			if (ep == scan || errno == ERANGE || csz > (unsigned long)OWRT_RX_CAP)
				return -1;
			scan = crlf + 2;
			if (csz == 0UL) {
				if (scan + 2 <= end)
					complete = true;
				break;
			}
			avail = (size_t)(end - scan);
			if (avail < 2U || (size_t)csz > avail - 2U)
				break;
			scan += (size_t)csz + 2U;
		}
		if (!complete)
			return eof_seen ? -1 : 0;

		/* Compact chunk payloads in-place into hdr_end */
		{
			char *dst = hdr_end;
			const char *src = hdr_end;
			while (src < end) {
				const char *crlf = NULL;
				char *ep = NULL;
				unsigned long csz;
				size_t rem_c;
				for (const char *q = src; q + 1 < end; ++q) {
					if (q[0] == '\r' && q[1] == '\n') {
						crlf = q;
						break;
					}
				}
				if (!crlf || !isxdigit((unsigned char)*src))
					return -1;
				errno = 0;
				csz = strtoul(src, &ep, 16);
				if (ep == src || errno == ERANGE || csz > (unsigned long)OWRT_RX_CAP)
					return -1;
				src = crlf + 2;
				if (csz == 0UL)
					break;
				rem_c = (size_t)(end - src);
				if (rem_c < 2U || (size_t)csz > rem_c - 2U)
					return -1;
				if (dst != src)
					memmove(dst, src, (size_t)csz);
				dst += (size_t)csz;
				src += (size_t)csz + 2U;
			}
			*dst = '\0';
			*body_out = hdr_end;
			*body_len_out = (size_t)(dst - hdr_end);
			return 1;
		}
	}

	if (has_clen) {
		if (len - hdr_len < clen)
			return eof_seen ? -1 : 0;
		*body_out = hdr_end;
		*body_len_out = clen;
		return 1;
	}
	if (!eof_seen)
		return 0;
	*body_out = hdr_end;
	*body_len_out = len - hdr_len;
	return 1;
}

ZMESH_NOINLINE
static void handle_rpc_response(struct owrt_peer *p,
				const struct zmesh_mod_host_api *host,
				const struct zmesh_node_cred *cred,
				struct zmesh_node_ir *nd,
				const char *body, size_t body_len)
{
	const char *jb = body, *je = body + body_len;
	const char *eb, *ee, *rb, *re;
	enum owrt_rpc_step done_step = p->step;
	enum owrt_rpc_step next_step;
	int err_code = 0, ubus_rc = -1;
	const char *rcur = NULL, *v0b = NULL, *v0e = NULL, *v1b = NULL, *v1e = NULL;

	close_peer_fd(p);
	p->step = OWRT_STEP_IDLE;
	nd->online = true;
	nd->last_seen_ms = host->now_ms;
	nd->rx_packets++;

	/* 1. JSON-RPC top-level error (e.g. -32002 Access denied, -32000 Object not found) */
	if (j_find_field(jb, je, "error", &eb, &ee)) {
		(void)j_get_int(eb, ee, "code", &err_code);
		if (err_code == -32002 && done_step != OWRT_STEP_LOGIN && !p->relogin_tried) {
			p->sid[0] = '\0';
			p->relogin_tried = true;
			p->resume_step = done_step;
			(void)start_rpc_step(p, host, cred, OWRT_STEP_LOGIN);
			return;
		}
		if (err_code == -32000 && done_step == OWRT_STEP_HOSTAPD_ACT) {
			(void)start_rpc_step(p, host, cred, OWRT_STEP_HOSTAPD_CLI_ACT);
			return;
		}
		if (err_code == -32000 && done_step == OWRT_STEP_HOSTAPD_NR_SET) {
			p->nr_rm_idx = 0U;
			p->nr_cli_idx = 0U;
			if (!start_rpc_step(p, host, cred, OWRT_STEP_HOSTAPD_CLI_NR_RM)) {
				if (!start_rpc_step(p, host, cred, OWRT_STEP_HOSTAPD_CLI_NR_SET)) {
					owrt_record_band_nr_snapshot(p, host, p->nr_band_idx);
					owrt_advance_nr_band(p);
					if (p->pending_nr_sync)
						(void)start_rpc_step(p, host, cred, OWRT_STEP_HOSTAPD_NR_SET);
				}
			}
			return;
		}
		if (err_code == -32002) {
			p->auth_locked = true;
			nd->need_re_pair = true;
			nd->encrypted_ready = false;
			(void)snprintf(nd->tx_status, sizeof(nd->tx_status), "auth_failed");
		} else if (done_step == OWRT_STEP_NETDEV_STATUS) {
			p->last_poll_ms = host->now_ms;
		}
		return;
	}

	/* 2. ubus result tuple: "result": [ <ubus_rc>, { ... } ] */
	if (!j_find_field(jb, je, "result", &rb, &re) ||
	    !j_next_elem(rb, re, &rcur, &v0b, &v0e) ||
	    !j_val_int(v0b, v0e, &ubus_rc)) {
		return;
	}
	(void)j_next_elem(rb, re, &rcur, &v1b, &v1e);

	if (ubus_rc == 6) {
		/* FG-ZIR-08: Permission denied -> lock if login itself failed, else re-login once */
		if (done_step == OWRT_STEP_LOGIN || p->relogin_tried) {
			p->sid[0] = '\0';
			p->auth_locked = true;
			nd->need_re_pair = true;
			nd->encrypted_ready = false;
			(void)snprintf(nd->tx_status, sizeof(nd->tx_status), "auth_failed");
			return;
		}
		p->sid[0] = '\0';
		p->relogin_tried = true;
		p->resume_step = done_step;
		(void)start_rpc_step(p, host, cred, OWRT_STEP_LOGIN);
		return;
	}

	if (ubus_rc != 0) {
		if (done_step == OWRT_STEP_HOSTAPD_ACT) {
			(void)start_rpc_step(p, host, cred, OWRT_STEP_HOSTAPD_CLI_ACT);
		} else if (done_step == OWRT_STEP_HOSTAPD_NR_SET) {
			p->nr_rm_idx = 0U;
			p->nr_cli_idx = 0U;
			if (!start_rpc_step(p, host, cred, OWRT_STEP_HOSTAPD_CLI_NR_RM)) {
				if (!start_rpc_step(p, host, cred, OWRT_STEP_HOSTAPD_CLI_NR_SET)) {
					owrt_record_band_nr_snapshot(p, host, p->nr_band_idx);
					owrt_advance_nr_band(p);
					if (p->pending_nr_sync)
						(void)start_rpc_step(p, host, cred, OWRT_STEP_HOSTAPD_NR_SET);
				}
			}
		} else if (done_step == OWRT_STEP_NETDEV_STATUS) {
			p->last_poll_ms = host->now_ms;
		} else if (done_step >= OWRT_STEP_UCI_GET_AP_NET &&
			   done_step <= OWRT_STEP_AP_ADD_WAN_PORT) {
			if (done_step == OWRT_STEP_UCI_GET_AP_NET ||
			    done_step == OWRT_STEP_UCI_GET_AP_DHCP) {
				p->ap_checked = true;
				p->last_poll_ms = host->now_ms;
				return;
			}
			next_step = pick_next_step(p, done_step);
			if (next_step != OWRT_STEP_IDLE)
				(void)start_rpc_step(p, host, cred, next_step);
			else
				p->last_poll_ms = host->now_ms;
		}
		return;
	}

	p->relogin_tried = false;

	switch (done_step) {
	case OWRT_STEP_LOGIN:
		if (!v1b || !j_get_str(v1b, v1e, "ubus_rpc_session", p->sid, sizeof(p->sid)) ||
		    strlen(p->sid) < 16U) {
			p->sid[0] = '\0';
			p->auth_locked = true;
			nd->need_re_pair = true;
			(void)snprintf(nd->tx_status, sizeof(nd->tx_status), "auth_failed");
			return;
		}
		p->auth_locked = false;
		nd->need_re_pair = false;
		nd->encrypted_ready = true;
		if (cred && cred->host[0] &&
		    strncmp(cred->host, "twin:", 5U) != 0 &&
		    strncmp(cred->host, "unix:", 5U) != 0 &&
		    strchr(cred->host, ':') == NULL) {
			(void)snprintf(nd->mgmt_ip, sizeof(nd->mgmt_ip), "%.45s", cred->host);
		}
		(void)snprintf(nd->tx_status, sizeof(nd->tx_status), "authenticated");
		break;

	case OWRT_STEP_SYS_BOARD:
		if (v1b)
			parse_sys_board(nd, v1b, v1e);
		p->board_done = true;
		break;

	case OWRT_STEP_UCI_GET_WIRELESS:
		if (v1b)
			parse_uci_wireless(p, nd, v1b, v1e);
		break;

	case OWRT_STEP_WIFI_STATUS:
		if (v1b)
			parse_wifi_status(p, nd, v1b, v1e);
		if (p->used_default_pass && !p->auto_synced && host->ssid[0] &&
		    (p->uci_sec_2g[0] || p->uci_sec_5g[0])) {
			bool need_sync = false;
			size_t ri;
			for (ri = 0U; ri < nd->radio_count && ri < ZMESH_MAX_RADIOS; ++ri) {
				const char *want = "";

				zmesh_host_band_cred(host, nd->radios[ri].band, &want, NULL, NULL);
				if (strcmp(nd->radios[ri].ssid, want) != 0) {
					need_sync = true;
					break;
				}
			}
			p->auto_synced = true;
			if (need_sync)
				p->pending_sync = true;
		}
		break;

	case OWRT_STEP_IWINFO_2G:
		if (v1b)
			parse_iwinfo_info(nd, 0U, v1b, v1e);
		break;

	case OWRT_STEP_IWINFO_5G:
		if (v1b)
			parse_iwinfo_info(nd, 1U, v1b, v1e);
		break;

	case OWRT_STEP_ASSOC_2G:
		if (v1b)
			parse_iwinfo_assoc(host, nd, 0U, v1b, v1e);
		if (!p->ap_if_5g[0] && host->prune_node_clients && p->sweep_start_ms > 0ULL)
			host->prune_node_clients(host->host_ctx, nd->al_mac,
						 ZMESH_CLI_SRC_OEM_WIFI, p->sweep_start_ms);
		break;

	case OWRT_STEP_ASSOC_5G:
		if (v1b)
			parse_iwinfo_assoc(host, nd, 1U, v1b, v1e);
		if (host->prune_node_clients && p->sweep_start_ms > 0ULL)
			host->prune_node_clients(host->host_ctx, nd->al_mac,
						 ZMESH_CLI_SRC_OEM_WIFI, p->sweep_start_ms);
		break;

	case OWRT_STEP_NETDEV_STATUS:
		if (v1b)
			parse_netdev_status(nd, v1b, v1e);
		if (p->is_real_host) {
			char lease_ip[46] = "";
			if ((!zmesh_mac_is_zero(p->link_mac) &&
			     lookup_dhcp_lease_ipv4(p->link_mac, lease_ip, sizeof(lease_ip))) ||
			    lookup_dhcp_lease_ipv4(nd->al_mac, lease_ip, sizeof(lease_ip))) {
				if (lease_ip[0])
					(void)snprintf(nd->mgmt_ip, sizeof(nd->mgmt_ip), "%s",
						       lease_ip);
			}
		}
		if (nd->encrypted_ready &&
		    (strcmp(nd->tx_status, "conn_refused") == 0 ||
		     strcmp(nd->tx_status, "conn_failed") == 0 ||
		     strcmp(nd->tx_status, "rpc_timeout") == 0 ||
		     strcmp(nd->tx_status, "authenticated") == 0)) {
			bool all_match = (host->ssid[0] != '\0' && nd->radio_count > 0U);
			size_t ri;
			for (ri = 0U; ri < nd->radio_count && ri < ZMESH_MAX_RADIOS; ++ri) {
				const char *want = "";

				zmesh_host_band_cred(host, nd->radios[ri].band, &want, NULL, NULL);
				if (strcmp(nd->radios[ri].ssid, want) != 0) {
					all_match = false;
					break;
				}
			}
			(void)snprintf(nd->tx_status, sizeof(nd->tx_status), "%s",
				       all_match ? "synced" : "authenticated");
		}
		break;

	case OWRT_STEP_UCI_GET_AP_NET:
		if (v1b)
			parse_uci_ap_net(p, v1b, v1e);
		break;

	case OWRT_STEP_UCI_GET_AP_DHCP:
		if (v1b)
			parse_uci_ap_dhcp(p, nd, v1b, v1e);
		break;

	case OWRT_STEP_UCI_GET_AP_WAN:
		if (v1b)
			parse_uci_ap_wan(p, v1b, v1e);
		break;

	case OWRT_STEP_UCI_GET_AP_DEV:
		if (v1b)
			parse_uci_ap_dev(p, v1b, v1e);
		break;

	case OWRT_STEP_AP_SET_DHCP:
	case OWRT_STEP_AP_DEL_LAN_STATIC:
	case OWRT_STEP_AP_SET_LAN_DHCP:
	case OWRT_STEP_AP_DISABLE_WAN:
	case OWRT_STEP_AP_DISABLE_WAN6:
	case OWRT_STEP_AP_ADD_WAN_PORT:
	case OWRT_STEP_UCI_SET_2G:
	case OWRT_STEP_UCI_DEL_FT_2G:
	case OWRT_STEP_UCI_SET_5G:
	case OWRT_STEP_UCI_DEL_FT_5G:
		break;

	case OWRT_STEP_UCI_APPLY:
		p->pending_sync = false;
		p->pending_ap_mode = false;
		p->pending_confirm = true;
		if (p->ap_applying)
			p->next_allowed_ms = host->now_ms + 2500ULL;
		(void)snprintf(nd->tx_status, sizeof(nd->tx_status), "2pc_applied");
		break;

	case OWRT_STEP_UCI_CONFIRM:
		p->pending_confirm = false;
		p->last_poll_ms = 0ULL;
		if (p->ap_applying) {
			p->ap_applying = false;
			p->next_allowed_ms = host->now_ms + 2000ULL;
		}
		(void)snprintf(nd->tx_status, sizeof(nd->tx_status), "synced");
		break;

	case OWRT_STEP_HOSTAPD_ACT:
	case OWRT_STEP_HOSTAPD_CLI_ACT:
		(void)snprintf(nd->tx_status, sizeof(nd->tx_status),
			       p->act_is_kick ? "kicked" : "steered");
		break;

	case OWRT_STEP_HOSTAPD_NR_SET:
		owrt_record_band_nr_snapshot(p, host, p->nr_band_idx);
		owrt_advance_nr_band(p);
		break;

	case OWRT_STEP_HOSTAPD_CLI_NR_RM:
		if (start_rpc_step(p, host, cred, OWRT_STEP_HOSTAPD_CLI_NR_RM))
			return;
		if (start_rpc_step(p, host, cred, OWRT_STEP_HOSTAPD_CLI_NR_SET))
			return;
		owrt_record_band_nr_snapshot(p, host, p->nr_band_idx);
		owrt_advance_nr_band(p);
		break;

	case OWRT_STEP_HOSTAPD_CLI_NR_SET:
		if (start_rpc_step(p, host, cred, OWRT_STEP_HOSTAPD_CLI_NR_SET))
			return;
		owrt_record_band_nr_snapshot(p, host, p->nr_band_idx);
		owrt_advance_nr_band(p);
		break;

	case OWRT_STEP_REBOOT:
		(void)snprintf(nd->tx_status, sizeof(nd->tx_status), "rebooting");
		break;

	default:
		break;
	}

	next_step = pick_next_step(p, done_step);
	if (next_step != OWRT_STEP_IDLE)
		(void)start_rpc_step(p, host, cred, next_step);
	else
		p->last_poll_ms = host->now_ms;
}

static bool lookup_arp_ipv4(const uint8_t mac[6], char *out, size_t cap)
{
	FILE *fp;
	char line[256], want[18];

	if (!mac || !out || cap < 8U)
		return false;
	out[0] = '\0';
	zmesh_format_mac(mac, want);
	fp = fopen("/proc/net/arp", "r");
	if (!fp)
		return false;
	while (fgets(line, sizeof(line), fp) != NULL) {
		char ip[46] = "", hw[32] = "", dev[32] = "";
		unsigned int hwtype = 0U, flags = 0U;
		if (sscanf(line, "%45s 0x%x 0x%x %31s %*s %31s",
			   ip, &hwtype, &flags, hw, dev) == 5 &&
		    (flags & 0x02U) != 0U) {
			size_t i;
			for (i = 0U; hw[i]; ++i)
				hw[i] = (char)tolower((unsigned char)hw[i]);
			if (strcmp(hw, want) == 0) {
				(void)snprintf(out, cap, "%s", ip);
				(void)fclose(fp);
				return true;
			}
		}
	}
	(void)fclose(fp);
	return false;
}

static bool lookup_dhcp_lease_ipv4(const uint8_t mac[6], char *out, size_t cap)
{
	FILE *fp;
	char line[256], want[18];

	if (!mac || !out || cap < 8U)
		return false;
	out[0] = '\0';
	zmesh_format_mac(mac, want);
	fp = fopen("/tmp/dhcp.leases", "r");
	if (!fp)
		return false;
	while (fgets(line, sizeof(line), fp) != NULL) {
		char hw[32] = "", ip[46] = "";
		if (sscanf(line, "%*s %31s %45s", hw, ip) == 2 && ip[0]) {
			size_t i;
			for (i = 0U; hw[i]; ++i)
				hw[i] = (char)tolower((unsigned char)hw[i]);
			if (strcmp(hw, want) == 0 && strchr(ip, ':') == NULL) {
				(void)snprintf(out, cap, "%s", ip);
				(void)fclose(fp);
				return true;
			}
		}
	}
	(void)fclose(fp);
	return false;
}

static void advance_addr_tier(struct owrt_peer *p,
			      const struct zmesh_node_cred *cred,
			      const struct zmesh_node_ir *nd,
			      uint64_t now_ms)
{
	if (strncmp(cred->host, "twin:", 5U) != 0 &&
	    strncmp(cred->host, "unix:", 5U) != 0 && !zmesh_mac_is_zero(nd->al_mac)) {
		if (p->addr_tier == 0U) {
			bool hit = lookup_arp_ipv4(nd->al_mac, p->arp_ip, sizeof(p->arp_ip));
			if (!hit && !zmesh_mac_is_zero(p->link_mac))
				hit = lookup_arp_ipv4(p->link_mac, p->arp_ip, sizeof(p->arp_ip));
			if (hit && strcmp(p->arp_ip, nd->mgmt_ip) != 0) {
				p->addr_tier = 1U;
				p->next_allowed_ms = p->board_done ? (now_ms + 1000ULL) : now_ms;
				return;
			}
			p->addr_tier = 2U;
			p->next_allowed_ms = p->board_done ? (now_ms + 1000ULL) : now_ms;
			return;
		}
		if (p->addr_tier == 1U) {
			p->addr_tier = 2U;
			p->next_allowed_ms = p->board_done ? (now_ms + 1000ULL) : now_ms;
			return;
		}
		if (p->addr_tier == 2U && !zmesh_mac_is_zero(p->link_mac) &&
		    memcmp(p->link_mac, nd->al_mac, 6U) != 0) {
			p->addr_tier = 3U;
			p->next_allowed_ms = p->board_done ? (now_ms + 1000ULL) : now_ms;
			return;
		}
		/* Wrap tier -> 0 with retry backoff so recovered IPv4 / link changes re-probe */
		p->addr_tier = 0U;
	}
	p->next_allowed_ms = now_ms + OWRT_RETRY_BACKOFF_MS;
}

ZMESH_NOINLINE
static void pump_peer_once(struct owrt_peer *p,
			   const struct zmesh_mod_host_api *host,
			   const struct zmesh_node_cred *cred,
			   struct zmesh_node_ir *nd,
			   int wait_ms)
{
	struct pollfd pfd;
	int prc;

	if (p->fd < 0)
		return;

	if (host->now_ms > p->req_start_ms &&
	    host->now_ms - p->req_start_ms > OWRT_RPC_TIMEOUT_MS) {
		close_peer_fd(p);
		p->step = OWRT_STEP_IDLE;
		advance_addr_tier(p, cred, nd, host->now_ms);
		(void)snprintf(nd->tx_status, sizeof(nd->tx_status), "rpc_timeout");
		return;
	}

	pfd.fd = p->fd;
	pfd.events = (p->connecting || p->tx_off < p->tx_len) ? POLLOUT : POLLIN;
	pfd.revents = 0;
	prc = poll(&pfd, 1U, wait_ms);
	if (prc <= 0)
		return;

	if ((pfd.revents & (POLLERR | POLLNVAL)) != 0) {
		close_peer_fd(p);
		p->step = OWRT_STEP_IDLE;
		advance_addr_tier(p, cred, nd, host->now_ms);
		(void)snprintf(nd->tx_status, sizeof(nd->tx_status), "conn_refused");
		return;
	}

	if (p->connecting && (pfd.revents & POLLOUT) != 0) {
		int serr = 0;
		socklen_t slen = (socklen_t)sizeof(serr);
		if (getsockopt(p->fd, SOL_SOCKET, SO_ERROR, &serr, &slen) != 0 || serr != 0) {
			close_peer_fd(p);
			p->step = OWRT_STEP_IDLE;
			advance_addr_tier(p, cred, nd, host->now_ms);
			(void)snprintf(nd->tx_status, sizeof(nd->tx_status), "conn_failed");
			return;
		}
		p->connecting = false;
	}

	if (!p->connecting && p->tx_off < p->tx_len && (pfd.revents & POLLOUT) != 0) {
#ifdef MSG_NOSIGNAL
		ssize_t w = send(p->fd, p->tx_buf + p->tx_off, p->tx_len - p->tx_off, MSG_NOSIGNAL);
#else
		ssize_t w = send(p->fd, p->tx_buf + p->tx_off, p->tx_len - p->tx_off, 0);
#endif
		if (w < 0) {
			if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
				return;
			close_peer_fd(p);
			p->step = OWRT_STEP_IDLE;
			p->next_allowed_ms = host->now_ms + OWRT_RETRY_BACKOFF_MS;
			return;
		}
		p->tx_off += (size_t)w;
		if (p->tx_off >= p->tx_len)
			zmesh_wipe_secret(p->tx_buf, sizeof(p->tx_buf));
		return;
	}

	if (!p->connecting && p->tx_off >= p->tx_len &&
	    (pfd.revents & (POLLIN | POLLHUP)) != 0) {
		bool eof_seen = false;
		const char *body = NULL;
		size_t body_len = 0U;
		int hrc;

		while (p->rx_len + 1U < sizeof(p->rx_buf)) {
			ssize_t r = recv(p->fd, p->rx_buf + p->rx_len,
					 sizeof(p->rx_buf) - 1U - p->rx_len, 0);
			if (r > 0) {
				p->rx_len += (size_t)r;
				p->rx_buf[p->rx_len] = '\0';
			} else if (r == 0) {
				eof_seen = true;
				break;
			} else {
				if (errno == EINTR)
					continue;
				if (errno == EAGAIN || errno == EWOULDBLOCK)
					break;
				close_peer_fd(p);
				p->step = OWRT_STEP_IDLE;
				return;
			}
		}

		hrc = check_http_complete(p->rx_buf, p->rx_len, eof_seen, &body, &body_len);
		if (hrc == 1) {
			handle_rpc_response(p, host, cred, nd, body, body_len);
		} else if (hrc < 0 || p->rx_len + 1U >= sizeof(p->rx_buf)) {
			close_peer_fd(p);
			p->step = OWRT_STEP_IDLE;
		}
	}
}

static void drive_peer(const struct zmesh_mod_host_api *host, struct zmesh_node_ir *nd)
{
	struct owrt_peer *p;
	struct zmesh_node_cred cred;
	uint8_t chash[ZMESH_HASH256_BYTES];
	unsigned burst;

	if (!host || !nd || strcmp(nd->proto_id, "owrt_ubus") != 0)
		return;
	if (host->is_node_unbound && host->is_node_unbound(host->host_ctx, nd->al_mac))
		return;
	if (!host->get_node_cred ||
	    !host->get_node_cred(host->host_ctx, nd->al_mac, nd->mgmt_ip, &cred) ||
	    !cred.host[0]) {
		return;
	}

	p = get_or_alloc_peer(nd->al_mac);
	if (!p)
		return;
	p->is_real_host = (strncmp(cred.host, "twin:", 5U) != 0 &&
			   strncmp(cred.host, "unix:", 5U) != 0);

	if (cred.has_explicit)
		p->used_default_pass = false;

	if (p->addr_tier == 1U && p->arp_ip[0] &&
	    strncmp(cred.host, "twin:", 5U) != 0 && strncmp(cred.host, "unix:", 5U) != 0) {
		(void)snprintf(cred.host, sizeof(cred.host), "%s", p->arp_ip);
	} else if (p->addr_tier == 2U && strncmp(cred.host, "twin:", 5U) != 0 &&
		   strncmp(cred.host, "unix:", 5U) != 0) {
		if (strncasecmp(p->lldp_ipv6, "fe80:", 5U) == 0) {
			if (strchr(p->lldp_ipv6, '%') != NULL)
				(void)snprintf(cred.host, sizeof(cred.host), "%s", p->lldp_ipv6);
			else
				(void)snprintf(cred.host, sizeof(cred.host), "%.37s%%br-lan",
					       p->lldp_ipv6);
		} else {
			const uint8_t *m = !zmesh_mac_is_zero(p->link_mac) ? p->link_mac : nd->al_mac;
			if (!zmesh_mac_is_zero(m)) {
				(void)snprintf(cred.host, sizeof(cred.host),
					       "fe80::%02x%02x:%02xff:fe%02x:%02x%02x%%br-lan",
					       (unsigned)(m[0] ^ 0x02U), (unsigned)m[1], (unsigned)m[2],
					       (unsigned)m[3], (unsigned)m[4], (unsigned)m[5]);
			}
		}
	} else if (p->addr_tier == 3U && strncmp(cred.host, "twin:", 5U) != 0 &&
		   strncmp(cred.host, "unix:", 5U) != 0 && !zmesh_mac_is_zero(nd->al_mac)) {
		const uint8_t *m = nd->al_mac;
		(void)snprintf(cred.host, sizeof(cred.host),
			       "fe80::%02x%02x:%02xff:fe%02x:%02x%02x%%br-lan",
			       (unsigned)(m[0] ^ 0x02U), (unsigned)m[1], (unsigned)m[2],
			       (unsigned)m[3], (unsigned)m[4], (unsigned)m[5]);
	}

	compute_cred_hash(&cred, chash);
	if (!p->has_cred_hash || memcmp(p->cred_hash, chash, sizeof(chash)) != 0) {
		memcpy(p->cred_hash, chash, sizeof(chash));
		p->has_cred_hash = true;
		p->auth_locked = false;
		p->sid[0] = '\0';
		nd->need_re_pair = false;
	}
	zmesh_wipe_secret(chash, sizeof(chash));

	if (p->auth_locked) {
		zmesh_wipe_secret(&cred, sizeof(cred));
		return;
	}

	/* If idle, check if periodic poll or pending action is due */
	if (p->fd < 0 && host->now_ms >= p->next_allowed_ms) {
		bool explicit_action = p->pending_confirm || p->pending_sync ||
				       p->pending_act || p->pending_reboot;
		bool urgent = explicit_action || !p->board_done;
		bool poll_due = (p->last_poll_ms == 0ULL) ||
				(host->now_ms - p->last_poll_ms >= OWRT_POLL_PERIOD_MS);
		/* Initiate login only for explicit per-peer credentials, active sessions, or admin/roam actions */
		if ((urgent || poll_due) && (cred.has_explicit ||
					     p->sid[0] ||
					     explicit_action ||
					     strcmp(nd->tx_status, "adopting") == 0)) {
			enum owrt_rpc_step stp = pick_next_step(p, OWRT_STEP_IDLE);
			if (stp != OWRT_STEP_IDLE && !start_rpc_step(p, host, &cred, stp))
				advance_addr_tier(p, &cred, nd, host->now_ms);
		}
	}

	/*
	 * Fast non-blocking burst pump: advances immediately over local LAN / AF_UNIX
	 * while returning in < 1ms if remote host is unreachable (EINPROGRESS/EAGAIN).
	 */
	for (burst = 0U; burst < 16U && p->fd >= 0; ++burst) {
		int prev_fd = p->fd;
		size_t prev_tx = p->tx_off, prev_rx = p->rx_len;
		bool prev_conn = p->connecting;
		enum owrt_rpc_step prev_step = p->step;

		pump_peer_once(p, host, &cred, nd, (burst == 0U) ? 0 : 1);
		if (p->fd == prev_fd && p->tx_off == prev_tx &&
		    p->rx_len == prev_rx && p->connecting == prev_conn &&
		    p->step == prev_step)
			break;
	}

	zmesh_wipe_secret(&cred, sizeof(cred));
}

static void owrt_ubus_on_tick(const struct zmesh_mod_host_api *host,
			      struct zmesh_node_ir *nodes, size_t node_count)
{
	size_t i;

	if (!host || !nodes)
		return;
	for (i = 0U; i < node_count; ++i) {
		if (strcmp(nodes[i].proto_id, "owrt_ubus") == 0)
			drive_peer(host, &nodes[i]);
	}
}

static const char *pick_peer_ap_if(const struct owrt_peer *p, uint8_t band)
{
	if (band == 0U && p->ap_if_2g[0])
		return p->ap_if_2g;
	if (p->ap_if_5g[0])
		return p->ap_if_5g;
	if (p->ap_if_2g[0])
		return p->ap_if_2g;
	return "ath0";
}

static const char *resolve_peer_ap_if(const struct owrt_peer *p,
				      const struct zmesh_node_ir *target,
				      const uint8_t src_bssid[6],
				      uint8_t fallback_band)
{
	uint8_t r;

	if (src_bssid && !zmesh_mac_is_zero(src_bssid)) {
		if (!zmesh_mac_is_zero(p->nr_vap_bssid[0]) &&
		    memcmp(p->nr_vap_bssid[0], src_bssid, 6U) == 0 &&
		    p->ap_if_2g[0])
			return p->ap_if_2g;
		if (!zmesh_mac_is_zero(p->nr_vap_bssid[1]) &&
		    memcmp(p->nr_vap_bssid[1], src_bssid, 6U) == 0 &&
		    p->ap_if_5g[0])
			return p->ap_if_5g;
		if (target) {
			for (r = 0U; r < target->radio_count && r < ZMESH_MAX_RADIOS; ++r) {
				if (!zmesh_mac_is_zero(target->radios[r].bssid) &&
				    memcmp(target->radios[r].bssid, src_bssid, 6U) == 0) {
					if (target->radios[r].ifname[0])
						return target->radios[r].ifname;
					return pick_peer_ap_if(p, target->radios[r].band);
				}
			}
		}
	}
	return pick_peer_ap_if(p, fallback_band);
}

static zmesh_err_t owrt_ubus_exec_action(const struct zmesh_mod_host_api *host,
					 struct zmesh_node_ir *target,
					 const struct zmesh_action_ir *act)
{
	struct owrt_peer *p;

	if (!host || !target || !act)
		return ZMESH_ERR_INVAL;
	if (strcmp(target->proto_id, "owrt_ubus") != 0)
		return ZMESH_ERR_UNSUPPORTED;

	p = get_or_alloc_peer(target->al_mac);
	if (!p)
		return ZMESH_ERR_NOMEM;

	switch (act->kind) {
	case ZMESH_ACT_ADOPT:
		p->auth_locked = false;
		p->next_allowed_ms = 0ULL;
		target->need_re_pair = false;
		drive_peer(host, target);
		return ZMESH_OK;

	case ZMESH_ACT_UNBIND:
		wipe_peer(p);
		return ZMESH_OK;

	case ZMESH_ACT_WIRELESS_SYNC:
		p->pending_sync = true;
		p->next_allowed_ms = 0ULL;
		drive_peer(host, target);
		return ZMESH_OK;

	case ZMESH_ACT_STEER:
	case ZMESH_ACT_KICK: {
		uint8_t ci;
		p->pending_act = true;
		p->act_is_kick = (act->kind == ZMESH_ACT_KICK);
		memcpy(p->act_sta, act->sta_mac, 6U);
		memcpy(p->act_src_bssid, act->src_bssid, 6U);
		memcpy(p->act_bssid, act->target_bssid, 6U);
		p->act_channel = act->channel;
		p->act_steer_flags = act->steer_flags;
		p->act_cand_count = (act->cand_count > ZMESH_MAX_BTM_CANDS) ?
				    ZMESH_MAX_BTM_CANDS : act->cand_count;
		memset(p->act_cand_nr_hex, 0, sizeof(p->act_cand_nr_hex));
		for (ci = 0U; ci < p->act_cand_count; ++ci) {
			(void)snprintf(p->act_cand_nr_hex[ci], sizeof(p->act_cand_nr_hex[ci]),
				       "%s", act->cand_nr_hex[ci]);
		}
		p->act_timer = act->disassoc_timer ? act->disassoc_timer : 100U;
		(void)snprintf(p->act_ifname, sizeof(p->act_ifname), "%s",
			       resolve_peer_ap_if(p, target, act->src_bssid, act->band));
		p->next_allowed_ms = 0ULL;
		drive_peer(host, target);
		return ZMESH_OK;
	}

	case ZMESH_ACT_SYNC_NR: {
		uint8_t ncopy = (act->nr_count > ZMESH_MAX_NR_ENTRIES) ?
				ZMESH_MAX_NR_ENTRIES : act->nr_count;
		uint8_t ri;
		if (ncopy > 0U && !act->nr_entries)
			return ZMESH_ERR_INVAL;
		p->nr_count = ncopy;
		if (ncopy > 0U)
			memcpy(p->nr_entries, act->nr_entries,
			       (size_t)ncopy * sizeof(p->nr_entries[0]));
		memset(p->nr_vap_bssid, 0, sizeof(p->nr_vap_bssid));
		memset(p->nr_vap_ssid, 0, sizeof(p->nr_vap_ssid));
		for (ri = 0U; ri < target->radio_count && ri < ZMESH_MAX_RADIOS; ++ri) {
			uint8_t b = target->radios[ri].band;
			if (b < 2U) {
				memcpy(p->nr_vap_bssid[b], target->radios[ri].bssid, 6U);
				(void)snprintf(p->nr_vap_ssid[b], sizeof(p->nr_vap_ssid[b]),
					       "%s", target->radios[ri].ssid);
			}
		}
		p->pending_nr_sync = true;
		p->nr_band_idx = p->ap_if_2g[0] ? 0U : 1U;
		p->nr_rm_idx = 0U;
		p->nr_cli_idx = 0U;
		p->next_allowed_ms = 0ULL;
		drive_peer(host, target);
		return ZMESH_OK;
	}

	case ZMESH_ACT_SYNC_FT:
		p->ft_state_known = true;
		p->ft_enabled = act->ft_enable;
		p->ft_mdid = act->mdid ? act->mdid : 0x5A4DU;
		p->pending_sync = true;
		p->next_allowed_ms = 0ULL;
		drive_peer(host, target);
		return ZMESH_OK;

	case ZMESH_ACT_REBOOT:
		p->pending_reboot = true;
		p->next_allowed_ms = 0ULL;
		drive_peer(host, target);
		return ZMESH_OK;

	default:
		return ZMESH_ERR_UNSUPPORTED;
	}
}

static const struct zmesh_proto_ops g_owrt_ubus_ops = {
	.match_frame  = owrt_ubus_match,
	.decode_to_ir = owrt_ubus_decode,
	.lower_intent = NULL,
	.lower_roam   = NULL,
	.on_rx_cmdu   = NULL,
	.on_tick      = owrt_ubus_on_tick,
	.exec_action  = owrt_ubus_exec_action
};

static const struct zmesh_mod_desc g_owrt_ubus_desc = {
	.abi_version = ZMESH_MOD_ABI_VERSION,
	.struct_size = sizeof(struct zmesh_mod_desc),
	.kind        = ZMESH_MOD_KIND_PROTOCOL,
	.id          = "owrt_ubus",
	.name        = "Agentless QWRT / OpenWrt (LLDP + HTTP ubus JSON-RPC)",
	.version     = "1.0.0",
	.vendor      = "QWRT / OpenWrt",
	.ethertype   = ZMESH_ETH_P_LLDP,
	.oui         = { 0x00, 0x00, 0x00 },
	.has_oui     = false,
	.caps        = ZMESH_MOD_CAP_AGENTLESS_L3 | ZMESH_MOD_CAP_ROAM_BTM,
	.proto_ops   = &g_owrt_ubus_ops
};

#ifdef ZMESH_MOD_BUILTIN
const struct zmesh_mod_desc *zmesh_mod_owrt_ubus_desc(void)
{
	return &g_owrt_ubus_desc;
}
#else
const struct zmesh_mod_desc *zmesh_mod_get_desc(void)
{
	return &g_owrt_ubus_desc;
}
#endif
