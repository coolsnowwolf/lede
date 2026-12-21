/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmeshd_main.c — ZMesh Controller Resident Daemon (Pure POSIX C11)
 *
 * Strict architectural boundary:
 *  - Zero vendor protocol code or OUI hardcoding (delegated strictly to zmeshd-ir)
 *  - Zero OpenWrt ubus/uci/NPU dependencies
 *  - Linux AF_PACKET + BPF L2 1905.1 I/O (+ optional UDP fallback)
 *  - Automatic 1905.1 Topology Discovery / AP-Autoconfig / WSC M1->M2 Registrar
 *  - Platform-neutral Unix Domain Socket JSON-RPC 2.0 + generic roam.d hooks
 */
#include "zmesh_1905.h"
#include "zmeshd_ipc.h"
#include "zmeshd_ir.h"
#include "zmeshd_net.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

/* Standard EasyMesh TLV 0x96 helper provided by zmesh_1905.c */
extern bool zmesh_1905_parse_sta_link_metrics(const uint8_t *val, size_t len,
					      struct zmesh_client_ir *out);

#define ZMESH_BEACON_INTERVAL_MS     10000ULL
#define ZMESH_TOPO_QUERY_INTERVAL_MS 30000ULL
#define ZMESH_NODE_TIMEOUT_MS        60000ULL
#define ZMESH_TICK_INTERVAL_MS       500ULL
#define ZMESH_MAX_REMOTE_CLIENTS     64U
#define ZMESH_REASM_SLOTS            8U
#define ZMESH_REASM_BUF_SZ           16384U
#define ZMESH_REASM_TIMEOUT_MS       4000ULL
#define ZMESH_1905_FRAG_MAX          1470U

struct zmesh_remote_sta {
	struct zmesh_client_ir info;
	uint64_t               last_seen_ms;
	uint8_t                source_mask;
};

struct zmesh_cmdu_reasm {
	bool     active;
	uint8_t  src_mac[6];
	uint16_t msg_type;
	uint16_t mid;
	uint8_t  next_fid;
	uint64_t ts_ms;
	size_t   len;
	size_t   mid_tlv_rem;
	uint8_t  buf[ZMESH_REASM_BUF_SZ];
};

#define ZMESH_UNBIND_HOLD_MS         3600000ULL

struct zmesh_cred_entry {
	bool                   used;
	uint8_t                al_mac[6];
	struct zmesh_node_cred cred;
};

struct zmesh_unbind_entry {
	bool     active;
	uint8_t  al_mac[6];
	uint64_t until_ms;
};

static volatile sig_atomic_t g_stop = 0;

struct zmeshd_state {
	struct zmeshd_ir_ctx       ir;
	struct zmeshd_net          net;
	struct zmesh_wsc_session   wsc_sess;
	char                       sock_path[160];
	char                       conf_path[160];
	char                       mod_dir[160];
	char                       profile_dir[160];
	char                       hook_dir[160];
	char                       bridge[32];
	char                       local_ip[46];
	char                       default_user[32];
	char                       default_pass[65];
	struct zmesh_cred_entry    creds[ZMESH_MAX_NODES];
	struct zmesh_unbind_entry  unbound[ZMESH_MAX_NODES];
	uint64_t                   last_ip_refresh_ms;
	uint16_t                   udp_port;
	zmesh_role_t               role;
	uint64_t                   boot_ms;
	uint64_t                   last_beacon_ms;
	uint64_t                   last_topo_query_ms;
	uint64_t                   last_tick_ms;
	uint64_t                   pair_until_ms;
	uint16_t                   mid_seq;
	struct zmesh_cmdu_reasm    reasm[ZMESH_REASM_SLOTS];
	uint8_t                    tx_frag_buf[1536];
	struct zmesh_node_ir       nodes[ZMESH_MAX_NODES];
	struct zmesh_remote_sta    node_clients[ZMESH_MAX_NODES][ZMESH_MAX_REMOTE_CLIENTS];
	uint8_t                    node_client_cnt[ZMESH_MAX_NODES];
	size_t                     node_count;
	struct zmesh_intent_ir     intent;
	uint64_t                   rpc_count;
	uint64_t                   roam_events;
	uint64_t                   roam_hooks_ran;
	char                       last_roam_mac[20];
	uint64_t                   last_roam_ms;
	uint64_t                   wsc_handshakes;
	uint64_t                   sync_count;
};

static void on_signal(int sig)
{
	(void)sig;
	g_stop = 1;
}

static void ensure_parent_dir(const char *path)
{
	char tmp[160];
	char *slash;

	if (!path || strlen(path) >= sizeof(tmp))
		return;
	(void)snprintf(tmp, sizeof(tmp), "%s", path);
	slash = strrchr(tmp, '/');
	if (slash && slash != tmp) {
		*slash = '\0';
		(void)mkdir(tmp, 0755);
	}
}

static const char *json_find_key_val(const char *json, const char *key)
{
	char pat[64];
	const char *cur, *p;
	size_t pat_len;

	if (!json || !key || !key[0])
		return NULL;
	(void)snprintf(pat, sizeof(pat), "\"%s\"", key);
	pat_len = strlen(pat);
	cur = json;
	while ((p = strstr(cur, pat)) != NULL) {
		const char *after = p + pat_len;
		while (*after == ' ' || *after == '\t')
			after++;
		if (*after == ':') {
			after++;
			while (*after == ' ' || *after == '\t')
				after++;
			return after;
		}
		cur = p + pat_len;
	}
	return NULL;
}

static bool json_get_str(const char *json, const char *key, char *out, size_t out_sz)
{
	const char *p, *q;
	size_t n = 0U;

	if (!out || out_sz == 0U)
		return false;
	p = json_find_key_val(json, key);
	if (!p || *p != '"')
		return false;
	p++;
	for (q = p; *q && *q != '"'; ++q) {
		if (*q == '\\' && q[1])
			++q;
		if (n + 1U < out_sz)
			out[n++] = *q;
	}
	out[n] = '\0';
	return (*q == '"');
}

static bool json_get_int(const char *json, const char *key, int *out)
{
	const char *p;
	char *end = NULL;
	long v;

	if (!out)
		return false;
	p = json_find_key_val(json, key);
	if (!p)
		return false;
	if (*p == '"')
		p++;
	v = strtol(p, &end, 10);
	if (end == p)
		return false;
	*out = (int)v;
	return true;
}

static bool json_get_bool(const char *json, const char *key, bool *out)
{
	const char *p;

	if (!out)
		return false;
	p = json_find_key_val(json, key);
	if (!p)
		return false;
	if (*p == '"')
		p++;
	if (strncmp(p, "true", 4U) == 0 || *p == '1') {
		*out = true;
		return true;
	}
	if (strncmp(p, "false", 5U) == 0 || *p == '0') {
		*out = false;
		return true;
	}
	return false;
}

static uint8_t parse_encryption_akm(const char *enc)
{
	if (!enc || !enc[0] || strcasecmp(enc, "sae-mixed") == 0 ||
	    strcasecmp(enc, "psk2+sae") == 0 || strcasecmp(enc, "wpa2+wpa3") == 0)
		return 0x03U; /* bit0=WPA2-PSK | bit1=SAE/WPA3 */
	if (strcasecmp(enc, "sae") == 0 || strcasecmp(enc, "wpa3") == 0)
		return 0x02U; /* bit1=SAE/WPA3 */
	if (strcasecmp(enc, "none") == 0 || strcasecmp(enc, "open") == 0)
		return 0x04U; /* bit2=OPEN */
	if (strcasecmp(enc, "psk2") == 0 || strncasecmp(enc, "psk2+", 5U) == 0 ||
	    strcasecmp(enc, "psk-mixed") == 0 || strcasecmp(enc, "wpa2") == 0)
		return 0x01U; /* bit0=WPA2-PSK */
	return 0x03U;
}

static const char *band_name(uint8_t b)
{
	if (b == 0U) return "2.4G";
	if (b == 2U) return "6G";
	return "5G";
}

static void get_bridge_ipv4(const char *ifname, char out[46])
{
	int fd;
	struct ifreq ifr;
	struct sockaddr_in *sin;

	out[0] = '\0';
	if (!ifname || !ifname[0])
		return;
	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0)
		return;
	memset(&ifr, 0, sizeof(ifr));
	(void)snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%.15s", ifname);
	if (ioctl(fd, SIOCGIFADDR, &ifr) == 0 && ifr.ifr_addr.sa_family == AF_INET) {
		sin = (struct sockaddr_in *)(void *)&ifr.ifr_addr;
		(void)inet_ntop(AF_INET, &sin->sin_addr, out, 46U);
	}
	(void)close(fd);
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

static size_t decode_hex(const char *hex, uint8_t *out, size_t out_cap)
{
	size_t i = 0U, n = 0U;

	if (!hex || !out)
		return 0U;
	while (hex[i] && hex[i + 1U] && n < out_cap) {
		int hi = hex_nibble(hex[i]);
		int lo = hex_nibble(hex[i + 1U]);
		if (hi < 0 || lo < 0)
			return 0U;
		out[n++] = (uint8_t)((hi << 4) | lo);
		i += 2U;
	}
	return n;
}

static void send_topo_query_to(struct zmeshd_state *st, const uint8_t dst_mac[6])
{
	uint8_t buf[128];
	size_t len = 0U;

	if (!st || !st->net.l2_active || !dst_mac)
		return;
	if (zmesh_1905_build_topo_query(buf, sizeof(buf), &len, ++st->mid_seq) == ZMESH_OK) {
		(void)zmeshd_net_send_l2(&st->net, dst_mac, ZMESH_ETH_P_1905, buf, len);
	}
}

static bool is_generic_model_name(const char *m)
{
	size_t len;

	if (!m || !m[0])
		return true;
	if (strncmp(m, "EasyMesh-", 9U) == 0 ||
	    strncmp(m, "agent:", 6U) == 0 ||
	    strcmp(m, "ZMesh-Ext-v1") == 0)
		return true;
	len = strlen(m);
	if (len >= 6U && strcmp(m + len - 6U, "-Agent") == 0)
		return true;
	return false;
}

static int find_node_idx(const struct zmeshd_state *st, const uint8_t al_mac[6])
{
	size_t i;

	if (!st || !al_mac || zmesh_mac_is_zero(al_mac))
		return -1;
	for (i = 0U; i < st->node_count; ++i) {
		if (memcmp(st->nodes[i].al_mac, al_mac, 6U) == 0)
			return (int)i;
	}
	return -1;
}

static int find_node_idx_by_host(const struct zmeshd_state *st, const char *host_str)
{
	size_t i;

	if (!st || !host_str || !host_str[0])
		return -1;
	for (i = 0U; i < st->node_count; ++i) {
		if (st->nodes[i].mgmt_ip[0] && strcmp(st->nodes[i].mgmt_ip, host_str) == 0)
			return (int)i;
	}
	return -1;
}

static bool host_is_node_unbound(void *host_ctx, const uint8_t al_mac[6])
{
	struct zmeshd_state *st = (struct zmeshd_state *)host_ctx;
	uint64_t now_ms;
	size_t i;

	if (!st || !al_mac || zmesh_mac_is_zero(al_mac))
		return false;
	now_ms = zmesh_mono_ms();
	for (i = 0U; i < ZMESH_MAX_NODES; ++i) {
		if (!st->unbound[i].active)
			continue;
		if (now_ms >= st->unbound[i].until_ms) {
			st->unbound[i].active = false;
			continue;
		}
		if (memcmp(st->unbound[i].al_mac, al_mac, 6U) == 0)
			return true;
	}
	return false;
}

static void clear_node_unbound(struct zmeshd_state *st, const uint8_t al_mac[6])
{
	size_t i;

	if (!st || !al_mac)
		return;
	for (i = 0U; i < ZMESH_MAX_NODES; ++i) {
		if (st->unbound[i].active &&
		    memcmp(st->unbound[i].al_mac, al_mac, 6U) == 0)
			st->unbound[i].active = false;
	}
}

static void mark_node_unbound(struct zmeshd_state *st, const uint8_t al_mac[6])
{
	size_t i, slot = 0U;
	uint64_t now_ms = zmesh_mono_ms();

	if (!st || !al_mac || zmesh_mac_is_zero(al_mac))
		return;
	for (i = 0U; i < ZMESH_MAX_NODES; ++i) {
		if (st->unbound[i].active &&
		    memcmp(st->unbound[i].al_mac, al_mac, 6U) == 0) {
			st->unbound[i].until_ms = now_ms + ZMESH_UNBIND_HOLD_MS;
			return;
		}
	}
	for (i = 0U; i < ZMESH_MAX_NODES; ++i) {
		if (!st->unbound[i].active || now_ms >= st->unbound[i].until_ms) {
			slot = i;
			break;
		}
	}
	st->unbound[slot].active = true;
	memcpy(st->unbound[slot].al_mac, al_mac, 6U);
	st->unbound[slot].until_ms = now_ms + ZMESH_UNBIND_HOLD_MS;
}

static void set_node_cred(struct zmeshd_state *st,
			  const uint8_t al_mac[6],
			  const char *host_str,
			  uint16_t port,
			  const char *user,
			  const char *pass)
{
	size_t i, free_idx = ZMESH_MAX_NODES;

	if (!st)
		return;
	for (i = 0U; i < ZMESH_MAX_NODES; ++i) {
		if (!st->creds[i].used) {
			if (free_idx == ZMESH_MAX_NODES)
				free_idx = i;
			continue;
		}
		if ((al_mac && !zmesh_mac_is_zero(al_mac) &&
		     memcmp(st->creds[i].al_mac, al_mac, 6U) == 0) ||
		    (host_str && host_str[0] && st->creds[i].cred.host[0] &&
		     strcmp(st->creds[i].cred.host, host_str) == 0)) {
			free_idx = i;
			break;
		}
	}
	if (free_idx == ZMESH_MAX_NODES)
		free_idx = 0U;

	zmesh_wipe_secret(&st->creds[free_idx], sizeof(st->creds[free_idx]));
	st->creds[free_idx].used = true;
	if (al_mac)
		memcpy(st->creds[free_idx].al_mac, al_mac, 6U);
	if (host_str && host_str[0])
		(void)snprintf(st->creds[free_idx].cred.host,
			       sizeof(st->creds[free_idx].cred.host), "%s", host_str);
	st->creds[free_idx].cred.port = port ? port : 80U;
	(void)snprintf(st->creds[free_idx].cred.username,
		       sizeof(st->creds[free_idx].cred.username),
		       "%s", (user && user[0]) ? user : st->default_user);
	(void)snprintf(st->creds[free_idx].cred.password,
		       sizeof(st->creds[free_idx].cred.password),
		       "%s", pass ? pass : st->default_pass);
	st->creds[free_idx].cred.has_explicit = true;
}

static void wipe_node_cred(struct zmeshd_state *st,
			   const uint8_t al_mac[6],
			   const char *host_str)
{
	size_t i;

	if (!st)
		return;
	for (i = 0U; i < ZMESH_MAX_NODES; ++i) {
		if (!st->creds[i].used)
			continue;
		if ((al_mac && !zmesh_mac_is_zero(al_mac) &&
		     memcmp(st->creds[i].al_mac, al_mac, 6U) == 0) ||
		    (host_str && host_str[0] && st->creds[i].cred.host[0] &&
		     strcmp(st->creds[i].cred.host, host_str) == 0)) {
			zmesh_wipe_secret(&st->creds[i], sizeof(st->creds[i]));
		}
	}
}

static bool host_get_node_cred(void *host_ctx,
			       const uint8_t al_mac[6],
			       const char *mgmt_ip,
			       struct zmesh_node_cred *out)
{
	struct zmeshd_state *st = (struct zmeshd_state *)host_ctx;
	size_t i;

	if (!st || !out)
		return false;
	memset(out, 0, sizeof(*out));
	for (i = 0U; i < ZMESH_MAX_NODES; ++i) {
		if (!st->creds[i].used)
			continue;
		if ((al_mac && !zmesh_mac_is_zero(al_mac) &&
		     memcmp(st->creds[i].al_mac, al_mac, 6U) == 0) ||
		    (mgmt_ip && mgmt_ip[0] && st->creds[i].cred.host[0] &&
		     strcmp(st->creds[i].cred.host, mgmt_ip) == 0)) {
			*out = st->creds[i].cred;
			if (!out->host[0] && mgmt_ip && mgmt_ip[0])
				(void)snprintf(out->host, sizeof(out->host), "%s", mgmt_ip);
			return true;
		}
	}
	if (mgmt_ip && mgmt_ip[0]) {
		(void)snprintf(out->host, sizeof(out->host), "%s", mgmt_ip);
		out->port = 80U;
		(void)snprintf(out->username, sizeof(out->username), "%s",
			       st->default_user[0] ? st->default_user : "root");
		(void)snprintf(out->password, sizeof(out->password), "%s", st->default_pass);
		out->has_explicit = (st->default_pass[0] != '\0');
		return true;
	}
	return false;
}

static int upsert_node_idx(struct zmeshd_state *st,
			   const struct zmesh_node_ir *in,
			   bool *is_new_out)
{
	int idx;

	if (is_new_out)
		*is_new_out = false;
	if (!st || !in || zmesh_mac_is_zero(in->al_mac) ||
	    (!zmesh_mac_is_zero(st->net.local_mac) &&
	     memcmp(in->al_mac, st->net.local_mac, 6U) == 0))
		return -1;
	if (host_is_node_unbound(st, in->al_mac)) {
		if (zmesh_mono_ms() < st->pair_until_ms)
			clear_node_unbound(st, in->al_mac);
		else
			return -1;
	}
	idx = find_node_idx(st, in->al_mac);
	if (idx >= 0) {
		struct zmesh_node_ir *dst = &st->nodes[idx];
		if (in->name[0])
			(void)snprintf(dst->name, sizeof(dst->name), "%s", in->name);
		if (in->vendor[0])
			(void)snprintf(dst->vendor, sizeof(dst->vendor), "%s", in->vendor);
		if (in->model[0] && (!dst->model[0] || !is_generic_model_name(in->model)))
			(void)snprintf(dst->model, sizeof(dst->model), "%s", in->model);
		if (in->serial_number[0])
			(void)snprintf(dst->serial_number, sizeof(dst->serial_number), "%s",
				       in->serial_number);
		if (in->proto_id[0] &&
		    (!dst->proto_id[0] || !dst->encrypted_ready ||
		     strcmp(dst->proto_id, in->proto_id) == 0))
			(void)snprintf(dst->proto_id, sizeof(dst->proto_id), "%s", in->proto_id);
		if (in->profile_id[0])
			(void)snprintf(dst->profile_id, sizeof(dst->profile_id), "%s", in->profile_id);
		if (in->mgmt_ip[0] &&
		    (!dst->mgmt_ip[0] ||
		     (strncmp(dst->mgmt_ip, "unix:", 5U) != 0 &&
		      !(dst->encrypted_ready && strcmp(dst->proto_id, "owrt_ubus") == 0 &&
			strchr(dst->mgmt_ip, ':') == NULL))))
			(void)snprintf(dst->mgmt_ip, sizeof(dst->mgmt_ip), "%s", in->mgmt_ip);
		if (in->fw_ver[0])
			(void)snprintf(dst->fw_ver, sizeof(dst->fw_ver), "%s", in->fw_ver);
		if (in->hw_ver[0])
			(void)snprintf(dst->hw_ver, sizeof(dst->hw_ver), "%s", in->hw_ver);
		if (in->eth_layout[0])
			(void)snprintf(dst->eth_layout, sizeof(dst->eth_layout), "%s", in->eth_layout);
		if (in->tx_status[0])
			(void)snprintf(dst->tx_status, sizeof(dst->tx_status), "%s", in->tx_status);
		dst->role = in->role;
		dst->backhaul = in->backhaul;
		if (in->hops > 0U)
			dst->hops = in->hops;
		if (in->link_rssi_dbm < 0)
			dst->link_rssi_dbm = in->link_rssi_dbm;
		if (in->link_tx_mbps > 0U)
			dst->link_tx_mbps = in->link_tx_mbps;
		if (in->link_rx_mbps > 0U)
			dst->link_rx_mbps = in->link_rx_mbps;
		dst->caps_mask |= in->caps_mask;
		if (in->light_state >= 0)
			dst->light_state = in->light_state;
		dst->ssh_managed = dst->ssh_managed || in->ssh_managed;
		dst->encrypted_ready = dst->encrypted_ready || in->encrypted_ready;
		dst->online = true;
		dst->rx_packets++;
		dst->last_seen_ms = zmesh_mono_ms();
		if (in->radio_count > 0U) {
			uint8_t r;
			for (r = 0U; r < in->radio_count && r < ZMESH_MAX_RADIOS; ++r) {
				const struct zmesh_radio_ir *sr = &in->radios[r];
				struct zmesh_radio_ir *dr = NULL;
				uint8_t k;
				for (k = 0U; k < dst->radio_count && k < ZMESH_MAX_RADIOS; ++k) {
					if ((!zmesh_mac_is_zero(sr->ruid) &&
					     memcmp(dst->radios[k].ruid, sr->ruid, 6U) == 0) ||
					    (zmesh_mac_is_zero(sr->ruid) && dst->radios[k].band == sr->band)) {
						dr = &dst->radios[k];
						break;
					}
				}
				if (!dr && dst->radio_count < ZMESH_MAX_RADIOS) {
					dr = &dst->radios[dst->radio_count++];
					*dr = *sr;
					continue;
				}
				if (dr) {
					dr->present = true;
					dr->band = sr->band;
					if (!zmesh_mac_is_zero(sr->ruid))
						memcpy(dr->ruid, sr->ruid, 6U);
					if (!zmesh_mac_is_zero(sr->bssid))
						memcpy(dr->bssid, sr->bssid, 6U);
					if (sr->channel > 0U)
						dr->channel = sr->channel;
					if (sr->bw_mhz > 0U)
						dr->bw_mhz = sr->bw_mhz;
					if (sr->htmode[0])
						(void)snprintf(dr->htmode, sizeof(dr->htmode), "%s", sr->htmode);
					if (sr->txpower != 0)
						dr->txpower = sr->txpower;
					if (sr->power_level[0])
						(void)snprintf(dr->power_level, sizeof(dr->power_level), "%s", sr->power_level);
					if (sr->txpower_label[0])
						(void)snprintf(dr->txpower_label, sizeof(dr->txpower_label), "%s", sr->txpower_label);
					if (sr->ssid[0])
						(void)snprintf(dr->ssid, sizeof(dr->ssid), "%s", sr->ssid);
					if (sr->chan_util_pct > 0U)
						dr->chan_util_pct = sr->chan_util_pct;
				}
			}
		}
		if (in->port_count > 0U) {
			uint8_t p;
			dst->port_count = in->port_count;
			for (p = 0U; p < in->port_count && p < ZMESH_MAX_PORTS; ++p)
				dst->ports[p] = in->ports[p];
		}
		return idx;
	}
	if (st->node_count >= ZMESH_MAX_NODES)
		return -1;
	st->nodes[st->node_count] = *in;
	st->nodes[st->node_count].online = true;
	st->nodes[st->node_count].rx_packets = 1U;
	st->nodes[st->node_count].last_seen_ms = zmesh_mono_ms();
	st->node_client_cnt[st->node_count] = 0U;
	if (is_new_out)
		*is_new_out = true;
	return (int)(st->node_count++);
}

/* ---- Vendor-agnostic zmesh_mod_host_api callbacks ---- */

static int host_send_l2(void *host_ctx, const uint8_t dst_mac[6], uint16_t ethertype,
			const uint8_t *payload, size_t len)
{
	struct zmeshd_state *st = (struct zmeshd_state *)host_ctx;

	if (!st)
		return (int)ZMESH_ERR_INVAL;
	return (int)zmeshd_net_send_l2(&st->net, dst_mac, ethertype, payload, len);
}

static int host_send_cmdu_frag(void *host_ctx, const uint8_t dst_mac[6],
			       uint16_t msg_type, uint16_t mid, uint8_t flags,
			       const uint8_t *tlv_buf, size_t tlv_len)
{
	struct zmeshd_state *st = (struct zmeshd_state *)host_ctx;
	size_t effective_len = tlv_len;
	size_t off = 0U, tlv_rem = 0U;
	uint8_t fid = 0U;

	if (!st || !dst_mac || (!tlv_buf && tlv_len > 0U))
		return (int)ZMESH_ERR_INVAL;

	/* Trim trailing TLV-aligned EOM if caller already included one */
	if (tlv_buf && tlv_len >= 3U) {
		size_t p = 0U;
		while (p + 3U <= tlv_len) {
			uint8_t t = tlv_buf[p];
			uint16_t tl = (uint16_t)(((uint16_t)tlv_buf[p + 1U] << 8) |
						 (uint16_t)tlv_buf[p + 2U]);
			if (t == ZMESH_TLV_EOM && tl == 0U) {
				effective_len = p;
				break;
			}
			if (p + 3U + (size_t)tl > tlv_len)
				break;
			p += 3U + (size_t)tl;
		}
	}

	do {
		size_t rem = effective_len - off;
		size_t chunk = rem;
		bool is_last;
		uint8_t fflags;
		uint8_t *frame = st->tx_frag_buf;
		zmesh_err_t rc;

		if (rem > ZMESH_1905_FRAG_MAX) {
			if (tlv_rem >= ZMESH_1905_FRAG_MAX) {
				chunk = ZMESH_1905_FRAG_MAX;
				tlv_rem -= chunk;
			} else {
				size_t scan = tlv_rem;
				size_t last_tlv_end = tlv_rem;
				tlv_rem = 0U;

				while (scan + 3U <= rem && scan <= ZMESH_1905_FRAG_MAX) {
					uint16_t tl = (uint16_t)(
						((uint16_t)tlv_buf[off + scan + 1U] << 8) |
						(uint16_t)tlv_buf[off + scan + 2U]);
					size_t next = scan + 3U + (size_t)tl;
					if (next <= ZMESH_1905_FRAG_MAX && next <= rem) {
						last_tlv_end = next;
						scan = next;
					} else {
						break;
					}
				}
				if (last_tlv_end > 0U) {
					chunk = last_tlv_end;
				} else {
					/* Single TLV larger than fragment MTU: hard split */
					uint16_t tl = (uint16_t)(
						((uint16_t)tlv_buf[off + 1U] << 8) |
						(uint16_t)tlv_buf[off + 2U]);
					size_t tlv_total = 3U + (size_t)tl;
					chunk = ZMESH_1905_FRAG_MAX;
					if (tlv_total > chunk && tlv_total <= rem)
						tlv_rem = tlv_total - chunk;
					else
						tlv_rem = rem - chunk;
				}
			}
		} else {
			tlv_rem = 0U;
		}

		is_last = (off + chunk >= effective_len);
		if (!is_last && fid == 255U)
			return (int)ZMESH_ERR_NOSPC;
		fflags = is_last ? (uint8_t)(flags | ZMESH_1905_FLAG_LAST_FRAG)
				 : (uint8_t)(flags & (uint8_t)(~ZMESH_1905_FLAG_LAST_FRAG));

		frame[0] = 0x00U;
		frame[1] = 0x00U;
		frame[2] = (uint8_t)((msg_type >> 8) & 0xFFU);
		frame[3] = (uint8_t)(msg_type & 0xFFU);
		frame[4] = (uint8_t)((mid >> 8) & 0xFFU);
		frame[5] = (uint8_t)(mid & 0xFFU);
		frame[6] = fid;
		frame[7] = fflags;
		if (chunk > 0U)
			memcpy(frame + ZMESH_1905_HDR_LEN, tlv_buf + off, chunk);
		frame[ZMESH_1905_HDR_LEN + chunk] = ZMESH_TLV_EOM;
		frame[ZMESH_1905_HDR_LEN + chunk + 1U] = 0x00U;
		frame[ZMESH_1905_HDR_LEN + chunk + 2U] = 0x00U;

		rc = zmeshd_net_send_l2(&st->net, dst_mac, ZMESH_ETH_P_1905,
					frame, ZMESH_1905_HDR_LEN + chunk + 3U);
		if (rc != ZMESH_OK)
			return (int)rc;

		off += chunk;
		fid++;
	} while (off < effective_len);

	return (int)ZMESH_OK;
}

static struct zmesh_node_ir *host_find_node(void *host_ctx, const uint8_t al_mac[6])
{
	struct zmeshd_state *st = (struct zmeshd_state *)host_ctx;
	int idx = find_node_idx(st, al_mac);

	return (idx >= 0) ? &st->nodes[idx] : NULL;
}

static struct zmesh_node_ir *host_find_or_add_node(void *host_ctx,
						   const uint8_t al_mac[6],
						   const char *proto_id)
{
	struct zmeshd_state *st = (struct zmeshd_state *)host_ctx;
	struct zmesh_node_ir *nd;
	int idx;

	if (!st || !al_mac || zmesh_mac_is_zero(al_mac))
		return NULL;
	if (host_is_node_unbound(st, al_mac)) {
		if (zmesh_mono_ms() < st->pair_until_ms)
			clear_node_unbound(st, al_mac);
		else
			return NULL;
	}
	idx = find_node_idx(st, al_mac);
	if (idx >= 0) {
		nd = &st->nodes[idx];
		if (proto_id && proto_id[0] &&
		    (!nd->proto_id[0] || !nd->encrypted_ready ||
		     strcmp(nd->proto_id, proto_id) == 0))
			(void)snprintf(nd->proto_id, sizeof(nd->proto_id), "%s", proto_id);
		nd->online = true;
		nd->rx_packets++;
		nd->last_seen_ms = zmesh_mono_ms();
		return nd;
	}
	if (st->node_count >= ZMESH_MAX_NODES)
		return NULL;
	nd = &st->nodes[st->node_count];
	memset(nd, 0, sizeof(*nd));
	memcpy(nd->al_mac, al_mac, 6U);
	if (proto_id && proto_id[0])
		(void)snprintf(nd->proto_id, sizeof(nd->proto_id), "%s", proto_id);
	nd->role = ZMESH_ROLE_AGENT;
	nd->light_state = -1;
	nd->online = true;
	nd->rx_packets = 1U;
	nd->last_seen_ms = zmesh_mono_ms();
	st->node_client_cnt[st->node_count] = 0U;
	st->node_count++;
	return nd;
}

static void host_report_client(void *host_ctx, const uint8_t node_al[6],
			       const struct zmesh_client_ir *cli)
{
	struct zmeshd_state *st = (struct zmeshd_state *)host_ctx;
	int idx;
	uint8_t c, cnt;
	uint64_t now_ms;
	bool is_oem;
	struct zmesh_remote_sta *slot = NULL;

	if (!st || !node_al || !cli || zmesh_mac_is_zero(cli->mac))
		return;
	idx = find_node_idx(st, node_al);
	if (idx < 0)
		return;

	now_ms = zmesh_mono_ms();
	is_oem = (cli->source_bit & (ZMESH_CLI_SRC_OEM_WIFI | ZMESH_CLI_SRC_OEM_WIRED)) != 0U;
	cnt = st->node_client_cnt[idx];

	for (c = 0U; c < cnt && c < ZMESH_MAX_REMOTE_CLIENTS; ++c) {
		if (memcmp(st->node_clients[idx][c].info.mac, cli->mac, 6U) == 0) {
			slot = &st->node_clients[idx][c];
			break;
		}
	}

	if (slot) {
		struct zmesh_client_ir *dst = &slot->info;

		slot->last_seen_ms = now_ms;
		slot->source_mask |= cli->source_bit;
		dst->source_bit |= cli->source_bit;

		if (is_oem) {
			if (cli->conn_type[0])
				(void)snprintf(dst->conn_type, sizeof(dst->conn_type), "%s",
					       cli->conn_type);
			if (cli->band[0])
				(void)snprintf(dst->band, sizeof(dst->band), "%s", cli->band);
			(void)snprintf(dst->port_label, sizeof(dst->port_label), "%s",
				       cli->port_label);
			if (cli->source_bit & ZMESH_CLI_SRC_OEM_WIRED) {
				memcpy(dst->bssid, cli->bssid, 6U);
				(void)snprintf(dst->vap_role, sizeof(dst->vap_role), "%s",
					       cli->vap_role);
			} else {
				if (!zmesh_mac_is_zero(cli->bssid))
					memcpy(dst->bssid, cli->bssid, 6U);
				if (cli->vap_role[0])
					(void)snprintf(dst->vap_role, sizeof(dst->vap_role),
						       "%s", cli->vap_role);
			}
		} else {
			if (!zmesh_mac_is_zero(cli->bssid))
				memcpy(dst->bssid, cli->bssid, 6U);
			if (cli->conn_type[0] && !dst->conn_type[0])
				(void)snprintf(dst->conn_type, sizeof(dst->conn_type), "%s",
					       cli->conn_type);
			if (cli->band[0] &&
			    (!dst->band[0] ||
			     (slot->source_mask &
			      (ZMESH_CLI_SRC_OEM_WIFI | ZMESH_CLI_SRC_OEM_WIRED)) == 0U))
				(void)snprintf(dst->band, sizeof(dst->band), "%s", cli->band);
			if (cli->vap_role[0] && !dst->vap_role[0])
				(void)snprintf(dst->vap_role, sizeof(dst->vap_role), "%s",
					       cli->vap_role);
			if (cli->port_label[0] && !dst->port_label[0])
				(void)snprintf(dst->port_label, sizeof(dst->port_label), "%s",
					       cli->port_label);
		}

		if (cli->ip[0])
			(void)snprintf(dst->ip, sizeof(dst->ip), "%s", cli->ip);
		if (cli->hostname[0])
			(void)snprintf(dst->hostname, sizeof(dst->hostname), "%s", cli->hostname);
		if (cli->phy_mode[0])
			(void)snprintf(dst->phy_mode, sizeof(dst->phy_mode), "%s", cli->phy_mode);
		if (cli->signal_dbm < 0)
			dst->signal_dbm = cli->signal_dbm;
		if (cli->tx_mbps > 0U)
			dst->tx_mbps = cli->tx_mbps;
		if (cli->rx_mbps > 0U)
			dst->rx_mbps = cli->rx_mbps;
		if (cli->online_sec > 0U)
			dst->online_sec = cli->online_sec;
		return;
	}

	if (cnt < ZMESH_MAX_REMOTE_CLIENTS) {
		slot = &st->node_clients[idx][cnt];
		st->node_client_cnt[idx] = (uint8_t)(cnt + 1U);
	} else {
		uint8_t oldest = 0U;
		for (c = 1U; c < ZMESH_MAX_REMOTE_CLIENTS; ++c) {
			if (st->node_clients[idx][c].last_seen_ms <
			    st->node_clients[idx][oldest].last_seen_ms)
				oldest = c;
		}
		slot = &st->node_clients[idx][oldest];
	}

	memset(slot, 0, sizeof(*slot));
	slot->info = *cli;
	if (!slot->info.conn_type[0])
		(void)snprintf(slot->info.conn_type, sizeof(slot->info.conn_type), "wifi");
	slot->last_seen_ms = now_ms;
	slot->source_mask = cli->source_bit;
}

static void host_prune_node_clients(void *host_ctx, const uint8_t node_al[6],
				    uint8_t source_mask, uint64_t min_seen_ms)
{
	struct zmeshd_state *st = (struct zmeshd_state *)host_ctx;
	int idx;
	uint8_t c = 0U;

	if (!st || !node_al)
		return;
	idx = find_node_idx(st, node_al);
	if (idx < 0)
		return;

	while (c < st->node_client_cnt[idx]) {
		struct zmesh_remote_sta *sta = &st->node_clients[idx][c];
		bool match = (source_mask == 0U) || ((sta->source_mask & source_mask) != 0U);

		if (match && sta->last_seen_ms < min_seen_ms) {
			uint8_t rem = (uint8_t)(st->node_client_cnt[idx] - c - 1U);
			if (rem > 0U) {
				memmove(&st->node_clients[idx][c],
					&st->node_clients[idx][c + 1U],
					(size_t)rem * sizeof(st->node_clients[idx][0]));
			}
			st->node_client_cnt[idx]--;
		} else {
			c++;
		}
	}
}

static uint16_t host_next_mid(void *host_ctx)
{
	struct zmeshd_state *st = (struct zmeshd_state *)host_ctx;

	if (!st)
		return 1U;
	if (++st->mid_seq == 0U)
		st->mid_seq = 1U;
	return st->mid_seq;
}

static void build_host_api(struct zmeshd_state *st, struct zmesh_mod_host_api *host)
{
	uint64_t now_ms = zmesh_mono_ms();

	memset(host, 0, sizeof(*host));
	memcpy(host->local_al_mac, st->net.local_mac, 6U);
	(void)snprintf(host->ssid, sizeof(host->ssid), "%s", st->intent.ssid);
	(void)snprintf(host->passphrase, sizeof(host->passphrase), "%s", st->intent.passphrase);
	host->akm_mask = st->intent.akm_mask;

	if (!st->local_ip[0] || now_ms < st->last_ip_refresh_ms ||
	    now_ms - st->last_ip_refresh_ms >= 2000ULL) {
		get_bridge_ipv4(st->bridge, st->local_ip);
		st->last_ip_refresh_ms = now_ms;
	}
	(void)snprintf(host->local_ip, sizeof(host->local_ip), "%s", st->local_ip);

	host->now_ms = now_ms;
	host->pairing_open = (now_ms < st->pair_until_ms);
	host->host_ctx = st;

	host->send_l2 = host_send_l2;
	host->send_cmdu_frag = host_send_cmdu_frag;
	host->find_or_add_node = host_find_or_add_node;
	host->find_node = host_find_node;
	host->report_client = host_report_client;
	host->prune_node_clients = host_prune_node_clients;
	host->next_mid = host_next_mid;
	host->get_node_cred = host_get_node_cred;
	host->is_node_unbound = host_is_node_unbound;
}

/* ---- IEEE 1905.1a Multi-Fragment Reassembly ---- */

static size_t strip_nonlast_frag_eom(const uint8_t *frag, size_t frag_len,
				     size_t *mid_tlv_rem_io)
{
	size_t p = 0U;

	if (*mid_tlv_rem_io > 0U) {
		size_t data_len = frag_len;
		if (data_len >= 3U && frag[data_len - 3U] == 0U &&
		    frag[data_len - 2U] == 0U && frag[data_len - 1U] == 0U)
			data_len -= 3U;
		if (*mid_tlv_rem_io > data_len) {
			*mid_tlv_rem_io -= data_len;
			return data_len;
		}
		p = *mid_tlv_rem_io;
		*mid_tlv_rem_io = 0U;
	}

	while (p + 3U <= frag_len) {
		uint8_t t = frag[p];
		uint16_t tl = (uint16_t)(((uint16_t)frag[p + 1U] << 8) |
					 (uint16_t)frag[p + 2U]);
		if (t == ZMESH_TLV_EOM && tl == 0U)
			return p;
		if (p + 3U + (size_t)tl > frag_len) {
			size_t data_len = frag_len;
			if (data_len >= 3U && frag[data_len - 3U] == 0U &&
			    frag[data_len - 2U] == 0U && frag[data_len - 1U] == 0U)
				data_len -= 3U;
			if (p + 3U + (size_t)tl > data_len)
				*mid_tlv_rem_io = (p + 3U + (size_t)tl) - data_len;
			return data_len;
		}
		p += 3U + (size_t)tl;
	}

	if (frag_len >= 3U && frag[frag_len - 3U] == 0U &&
	    frag[frag_len - 2U] == 0U && frag[frag_len - 1U] == 0U)
		return frag_len - 3U;
	return frag_len;
}

/*
 * Returns: 1 = complete (out_buf and out_len valid), 0 = buffered awaiting more, -1 = error.
 */
static int cmdu_reassemble(struct zmeshd_state *st, const uint8_t src_mac[6],
			   const struct zmesh_cmdu_hdr *hdr,
			   const uint8_t *frag, size_t frag_len,
			   const uint8_t **out_buf, size_t *out_len)
{
	uint64_t now_ms = zmesh_mono_ms();
	struct zmesh_cmdu_reasm *slot = NULL;
	struct zmesh_cmdu_reasm *free_slot = NULL;
	struct zmesh_cmdu_reasm *oldest_slot = &st->reasm[0];
	size_t i, add_len;
	bool is_last = (hdr->flags & ZMESH_1905_FLAG_LAST_FRAG) != 0U;

	for (i = 0U; i < ZMESH_REASM_SLOTS; ++i) {
		struct zmesh_cmdu_reasm *s = &st->reasm[i];
		if (s->active && now_ms > s->ts_ms &&
		    now_ms - s->ts_ms > ZMESH_REASM_TIMEOUT_MS)
			s->active = false;
		if (s->active &&
		    memcmp(s->src_mac, src_mac, 6U) == 0 &&
		    s->msg_type == hdr->msg_type &&
		    s->mid == hdr->mid) {
			slot = s;
		}
		if (!s->active && !free_slot)
			free_slot = s;
		if (s->ts_ms < oldest_slot->ts_ms)
			oldest_slot = s;
	}

	if (hdr->fid == 0U) {
		if (!slot)
			slot = free_slot ? free_slot : oldest_slot;
		slot->active = false;
		slot->mid_tlv_rem = 0U;
		add_len = strip_nonlast_frag_eom(frag, frag_len, &slot->mid_tlv_rem);
		if (add_len > ZMESH_REASM_BUF_SZ)
			return -1;
		memcpy(slot->src_mac, src_mac, 6U);
		slot->msg_type = hdr->msg_type;
		slot->mid = hdr->mid;
		slot->next_fid = 1U;
		slot->ts_ms = now_ms;
		slot->len = add_len;
		if (add_len > 0U)
			memcpy(slot->buf, frag, add_len);
		slot->active = true;
		return 0;
	}

	if (!slot)
		return -1;
	if (hdr->fid < slot->next_fid)
		return 0; /* Duplicate fragment */
	if (hdr->fid != slot->next_fid) {
		slot->active = false;
		return -1;
	}

	add_len = is_last ? frag_len : strip_nonlast_frag_eom(frag, frag_len, &slot->mid_tlv_rem);
	if (slot->len + add_len > ZMESH_REASM_BUF_SZ) {
		slot->active = false;
		return -1;
	}
	if (add_len > 0U)
		memcpy(slot->buf + slot->len, frag, add_len);
	slot->len += add_len;
	slot->next_fid++;
	slot->ts_ms = now_ms;

	if (!is_last)
		return 0;

	slot->active = false;
	*out_buf = slot->buf;
	*out_len = slot->len;
	return 1;
}

static const char *resolve_band_for_bssid(const struct zmesh_node_ir *nd,
					  const uint8_t bssid[6])
{
	uint8_t r;

	if (!nd || !bssid || zmesh_mac_is_zero(bssid))
		return "";
	for (r = 0U; r < nd->radio_count && r < ZMESH_MAX_RADIOS; ++r) {
		const struct zmesh_radio_ir *rd = &nd->radios[r];
		if ((!zmesh_mac_is_zero(rd->bssid) && memcmp(rd->bssid, bssid, 6U) == 0) ||
		    (!zmesh_mac_is_zero(rd->ruid) && memcmp(rd->ruid, bssid, 6U) == 0))
			return band_name(rd->band);
	}
	return "";
}

static void parse_assoc_clients_tlv(struct zmeshd_state *st, int idx,
				    const struct zmesh_tlv_index *tlvs)
{
	const struct zmesh_tlv_span *t;
	const struct zmesh_node_ir *nd;
	size_t pos;
	uint8_t nbss, bi;
	uint64_t sweep_ts;

	if (!st || idx < 0 || (size_t)idx >= st->node_count || !tlvs)
		return;
	t = zmesh_tlv_find(tlvs, ZMESH_TLV_ASSOC_CLIENTS);
	if (!t || t->len < 1U)
		return;

	nd = &st->nodes[idx];
	sweep_ts = zmesh_mono_ms();
	nbss = t->val[0];
	pos = 1U;
	for (bi = 0U; bi < nbss && pos + 8U <= t->len; ++bi) {
		const uint8_t *bssid = t->val + pos;
		uint16_t nsta = (uint16_t)(((uint16_t)t->val[pos + 6U] << 8) | t->val[pos + 7U]);
		uint16_t si;
		const char *bname = resolve_band_for_bssid(nd, bssid);

		pos += 8U;
		for (si = 0U; si < nsta && pos + 8U <= t->len; ++si) {
			struct zmesh_client_ir cli;
			memset(&cli, 0, sizeof(cli));
			memcpy(cli.mac, t->val + pos, 6U);
			memcpy(cli.bssid, bssid, 6U);
			(void)snprintf(cli.conn_type, sizeof(cli.conn_type), "wifi");
			if (bname[0])
				(void)snprintf(cli.band, sizeof(cli.band), "%s", bname);
			cli.online_sec = (uint32_t)(
				((uint16_t)t->val[pos + 6U] << 8) | t->val[pos + 7U]);
			cli.source_bit = ZMESH_CLI_SRC_1905_ASSOC;
			host_report_client(st, nd->al_mac, &cli);
			pos += 8U;
		}
	}

	/* Prune stale pure-1905 clients not seen in this 0x84 snapshot */
	{
		uint8_t c = 0U;
		while (c < st->node_client_cnt[idx]) {
			struct zmesh_remote_sta *sta = &st->node_clients[idx][c];
			bool has_oem = (sta->source_mask &
					(ZMESH_CLI_SRC_OEM_WIFI | ZMESH_CLI_SRC_OEM_WIRED)) != 0U;
			if (!has_oem && (sta->source_mask & ZMESH_CLI_SRC_1905_ASSOC) != 0U &&
			    sta->last_seen_ms < sweep_ts) {
				uint8_t rem = (uint8_t)(st->node_client_cnt[idx] - c - 1U);
				if (rem > 0U) {
					memmove(&st->node_clients[idx][c],
						&st->node_clients[idx][c + 1U],
						(size_t)rem * sizeof(st->node_clients[idx][0]));
				}
				st->node_client_cnt[idx]--;
			} else {
				c++;
			}
		}
	}
}

static void parse_sta_link_metrics_tlvs(struct zmeshd_state *st, int idx,
					const struct zmesh_tlv_index *tlvs)
{
	uint16_t ti;

	if (!st || idx < 0 || (size_t)idx >= st->node_count || !tlvs)
		return;
	for (ti = 0U; ti < tlvs->count; ++ti) {
		const struct zmesh_tlv_span *t = &tlvs->items[ti];
		struct zmesh_client_ir cli;
		const char *bname;

		if (t->type != ZMESH_TLV_ASSOC_STA_LINK_METRIC)
			continue;
		if (!zmesh_1905_parse_sta_link_metrics(t->val, t->len, &cli))
			continue;
		bname = resolve_band_for_bssid(&st->nodes[idx], cli.bssid);
		if (bname[0])
			(void)snprintf(cli.band, sizeof(cli.band), "%s", bname);
		host_report_client(st, st->nodes[idx].al_mac, &cli);
	}
}

static void age_nodes(struct zmeshd_state *st, uint64_t now_ms)
{
	size_t i;

	for (i = 0U; i < st->node_count; ++i) {
		if (st->nodes[i].online &&
		    now_ms > st->nodes[i].last_seen_ms &&
		    now_ms - st->nodes[i].last_seen_ms > ZMESH_NODE_TIMEOUT_MS) {
			st->nodes[i].online = false;
		}
	}
}

static void fill_ctrl_ext_caps(const struct zmeshd_state *st,
			       struct zmesh_ext_caps_msg *caps,
			       bool *has_ext)
{
	*has_ext = zmeshd_ir_has_capability(&st->ir, ZMESH_MOD_CAP_ZMESH_EXT);
	if (!*has_ext)
		return;
	memset(caps, 0, sizeof(*caps));
	caps->caps_bitmap = ZMESH_EXT_CAP_EASYMESH_R2 |
			    ZMESH_EXT_CAP_WSC_M1M2 |
			    ZMESH_EXT_CAP_IR_DELTA |
			    ZMESH_EXT_CAP_2PC_ROLLBACK |
			    ZMESH_EXT_CAP_ROAM_STEER |
			    ZMESH_EXT_CAP_CONTROLLER_READY;
	if (st->net.udp_active)
		caps->caps_bitmap |= ZMESH_EXT_CAP_UDP_FALLBACK;
	caps->role = (uint8_t)st->role;
	caps->proto_mode = ZMESH_PROTO_MODE_ZMESH_EXT;
	(void)snprintf(caps->backend_id, sizeof(caps->backend_id), "zmeshd");
}

static void send_periodic_discovery(struct zmeshd_state *st)
{
	uint8_t buf[512];
	size_t len = 0U;
	struct zmesh_ext_caps_msg ext;
	bool has_ext = false;

	fill_ctrl_ext_caps(st, &ext, &has_ext);
	if (zmesh_1905_build_discovery(buf, sizeof(buf), &len, ++st->mid_seq,
				       st->net.local_mac, st->net.local_mac,
				       has_ext ? &ext : NULL) == ZMESH_OK) {
		(void)zmeshd_net_send_l2(&st->net, ZMESH_1905_MCAST_MAC,
					 ZMESH_ETH_P_1905, buf, len);
	}
}

static zmesh_err_t process_rx_cmdu(struct zmeshd_state *st,
				   const uint8_t src_mac[6], const uint8_t dst_mac[6],
				   uint16_t ethertype,
				   const uint8_t *payload, size_t payload_len,
				   struct zmesh_ir_event *ev_out)
{
	struct zmesh_cmdu_hdr hdr;
	struct zmesh_tlv_index tlvs;
	struct zmesh_rx_frame rx;
	struct zmesh_ir_event ev;
	const struct zmesh_tlv_span *vt = NULL;
	const uint8_t *tlv_buf = NULL;
	size_t tlv_len = 0U;
	zmesh_err_t rc;
	uint16_t i;

	if (!st || !payload || payload_len < ZMESH_1905_HDR_LEN)
		return ZMESH_ERR_PARSE;
	if (!zmesh_mac_is_zero(st->net.local_mac) &&
	    memcmp(src_mac, st->net.local_mac, 6U) == 0)
		return ZMESH_OK;

	memset(&hdr, 0, sizeof(hdr));
	memset(&rx, 0, sizeof(rx));
	rx.ethertype   = ethertype;
	rx.payload     = payload;
	rx.payload_len = payload_len;
	memcpy(rx.src_mac, src_mac, 6U);
	memcpy(rx.dst_mac, dst_mac, 6U);

	if (ethertype == ZMESH_ETH_P_1905) {
		struct zmesh_mod_host_api host;

		hdr.version  = payload[0];
		hdr.msg_type = (uint16_t)(((uint16_t)payload[2] << 8) | (uint16_t)payload[3]);
		hdr.mid      = (uint16_t)(((uint16_t)payload[4] << 8) | (uint16_t)payload[5]);
		hdr.fid      = payload[6];
		hdr.flags    = payload[7];

		if (hdr.fid == 0U && (hdr.flags & ZMESH_1905_FLAG_LAST_FRAG) != 0U) {
			/* Fast path: single-frame CMDU, zero extra copy */
			tlv_buf = payload + ZMESH_1905_HDR_LEN;
			tlv_len = payload_len - ZMESH_1905_HDR_LEN;
		} else {
			int rrc = cmdu_reassemble(st, src_mac, &hdr,
						  payload + ZMESH_1905_HDR_LEN,
						  payload_len - ZMESH_1905_HDR_LEN,
						  &tlv_buf, &tlv_len);
			if (rrc == 0) {
				if (ev_out)
					(void)snprintf(ev_out->summary, sizeof(ev_out->summary),
						       "fragment buffered");
				return ZMESH_OK;
			}
			if (rrc < 0)
				return ZMESH_ERR_PARSE;
		}

		/* Dispatch to stateful protocol modules before baseline 1905 path */
		build_host_api(st, &host);
		if (zmeshd_ir_dispatch_rx_cmdu(&st->ir, &host, src_mac, hdr.msg_type,
					       hdr.mid, hdr.flags, tlv_buf, tlv_len) > 0) {
			if (ev_out) {
				ev_out->kind = ZMESH_IR_EV_OEM_TELEMETRY;
				(void)snprintf(ev_out->summary, sizeof(ev_out->summary),
					       "handled by module");
			}
			return ZMESH_OK;
		}

		rc = zmesh_tlv_scan(tlv_buf, tlv_len, &tlvs);
		if (rc != ZMESH_OK)
			return rc;
		rx.msg_type = hdr.msg_type;
		rx.tlvs     = &tlvs;

		for (i = 0U; i < tlvs.count; ++i) {
			if (tlvs.items[i].type == ZMESH_TLV_VENDOR_SPECIFIC &&
			    tlvs.items[i].len >= 3U) {
				vt = &tlvs.items[i];
				memcpy(rx.oui, vt->val, 3U);
				rx.has_oui = true;
				break;
			}
		}
	}

	rc = zmeshd_ir_translate_rx(&st->ir, &rx, &ev);
	if (rc == ZMESH_OK) {
		bool is_new = false;
		int idx = upsert_node_idx(st, &ev.node, &is_new);
		if (idx >= 0 && ethertype == ZMESH_ETH_P_1905) {
			parse_assoc_clients_tlv(st, idx, &tlvs);
			if (hdr.msg_type == ZMESH_CMDU_ASSOC_STA_METRICS_R ||
			    hdr.msg_type == ZMESH_CMDU_AP_METRICS_RESP)
				parse_sta_link_metrics_tlvs(st, idx, &tlvs);
			if (is_new && st->role == ZMESH_ROLE_CONTROLLER)
				send_topo_query_to(st, src_mac);
		}
		if (ev_out)
			*ev_out = ev;
	}

	/* Standard Controller EasyMesh R2 + WSC M1->M2 automatic responder */
	if (ethertype == ZMESH_ETH_P_1905 && st->role == ZMESH_ROLE_CONTROLLER) {
		uint8_t *txbuf = st->tx_frag_buf;
		size_t txlen = 0U;
		struct zmesh_ext_caps_msg ext;
		bool has_ext = false;

		fill_ctrl_ext_caps(st, &ext, &has_ext);

		if (hdr.msg_type == ZMESH_CMDU_AP_AUTOCFG_SEARCH) {
			const struct zmesh_tlv_span *fb =
				zmesh_tlv_find(&tlvs, ZMESH_TLV_AUTOCFG_FREQ_BAND);
			uint8_t band = (fb && fb->len >= 1U) ? fb->val[0] : ZMESH_1905_BAND_5G;
			if (zmesh_1905_build_autocfg_resp(txbuf, sizeof(st->tx_frag_buf), &txlen,
							  hdr.mid, band,
							  has_ext ? &ext : NULL) == ZMESH_OK) {
				(void)zmeshd_net_send_l2(&st->net, src_mac, ZMESH_ETH_P_1905,
							 txbuf, txlen);
			}
		} else if (hdr.msg_type == ZMESH_CMDU_TOPO_QUERY) {
			if (zmesh_1905_build_topo_resp(txbuf, sizeof(st->tx_frag_buf), &txlen,
						       hdr.mid, st->net.local_mac,
						       ZMESH_MAP_SVC_CONTROLLER,
						       has_ext ? &ext : NULL) == ZMESH_OK) {
				(void)zmeshd_net_send_l2(&st->net, src_mac, ZMESH_ETH_P_1905,
							 txbuf, txlen);
			}
		}
#ifndef ZMESH_NO_WSC
		else if (hdr.msg_type == ZMESH_CMDU_AP_AUTOCFG_WSC) {
			const struct zmesh_tlv_span *wsc = zmesh_tlv_find(&tlvs, ZMESH_TLV_WSC);
			const struct zmesh_tlv_span *rbc = zmesh_tlv_find(&tlvs, ZMESH_TLV_AP_RADIO_BASIC_CAPS);
			const struct zmesh_tlv_span *rid = zmesh_tlv_find(&tlvs, ZMESH_TLV_AP_RADIO_ID);
			const uint8_t *ruid = (rbc && rbc->len >= 6U) ? rbc->val :
					      ((rid && rid->len >= 6U) ? rid->val : st->net.local_mac);

			if (wsc && zmesh_wsc_parse_m1_tlv(wsc->val, wsc->len, &st->wsc_sess) == ZMESH_OK) {
				struct zmesh_node_ir wnode;
				memset(&wnode, 0, sizeof(wnode));
				memcpy(wnode.al_mac,
				       !zmesh_mac_is_zero(st->wsc_sess.enrollee_mac) ?
				       st->wsc_sess.enrollee_mac : src_mac, 6U);
				wnode.role = ZMESH_ROLE_AGENT;
				wnode.backhaul = ZMESH_LINK_WIRED;
				wnode.light_state = -1;
				if (st->wsc_sess.peer_vendor[0])
					(void)snprintf(wnode.vendor, sizeof(wnode.vendor), "%s",
						       st->wsc_sess.peer_vendor);
				if (st->wsc_sess.peer_model[0])
					(void)snprintf(wnode.model, sizeof(wnode.model), "%s",
						       st->wsc_sess.peer_model);
				if (st->wsc_sess.peer_serial[0])
					(void)snprintf(wnode.serial_number,
						       sizeof(wnode.serial_number), "%s",
						       st->wsc_sess.peer_serial);
				(void)upsert_node_idx(st, &wnode, NULL);
				fprintf(stderr,
					"zmeshd: WSC M1 rx src=%02x:%02x:%02x:%02x:%02x:%02x ruid=%02x:%02x:%02x:%02x:%02x:%02x(%s) auth=0x%04x rf=0x%02x m1=%zu\n",
					src_mac[0], src_mac[1], src_mac[2], src_mac[3], src_mac[4], src_mac[5],
					ruid[0], ruid[1], ruid[2], ruid[3], ruid[4], ruid[5],
					(rbc && rbc->len >= 6U) ? "0x85" : ((rid && rid->len >= 6U) ? "0x82" : "fallback"),
					(unsigned)st->wsc_sess.peer_auth_flags,
					(unsigned)st->wsc_sess.peer_rf_bands,
					st->wsc_sess.m1_len);
				if (zmesh_wsc_build_m2_cmdu(&st->wsc_sess, ruid, &st->intent,
							    hdr.mid, NULL,
							    txbuf, sizeof(st->tx_frag_buf),
							    &txlen) == ZMESH_OK) {
					fprintf(stderr, "zmeshd: WSC M2 tx len=%zu ssid=%s akm=0x%x\n",
						txlen, st->intent.ssid, (unsigned)st->intent.akm_mask);
					(void)zmeshd_net_send_l2(&st->net, src_mac, ZMESH_ETH_P_1905,
								 txbuf, txlen);
					st->wsc_handshakes++;
					if (zmesh_1905_build_topo_query(txbuf,
									sizeof(st->tx_frag_buf),
									&txlen,
									++st->mid_seq) == ZMESH_OK) {
						(void)zmeshd_net_send_l2(&st->net, src_mac,
									 ZMESH_ETH_P_1905,
									 txbuf, txlen);
					}
				}
				zmesh_wsc_session_clear(&st->wsc_sess);
			}
		}
#endif
	}
	return rc;
}

/*
 * Platform-neutral roam.d hook dispatcher.
 * External platform packages (hardware acceleration / flow offload)
 * drop executable scripts into /usr/libexec/zmesh/hooks.d/roam.d/.
 */
static int run_roam_hooks(const struct zmeshd_state *st,
			  const char *sta_mac, const char *dst_bssid)
{
	DIR *dir;
	struct dirent *de;
	int executed = 0;

	if (!st || !st->hook_dir[0] || !sta_mac)
		return 0;
	dir = opendir(st->hook_dir);
	if (!dir)
		return 0;

	while ((de = readdir(dir)) != NULL) {
		char full[320];
		struct stat sb;
		pid_t pid;

		if (de->d_name[0] == '.')
			continue;
		if (snprintf(full, sizeof(full), "%s/%s", st->hook_dir, de->d_name) >=
		    (int)sizeof(full))
			continue;
		if (stat(full, &sb) != 0 || !S_ISREG(sb.st_mode) || (sb.st_mode & 0111) == 0)
			continue;

		pid = fork();
		if (pid == 0) {
			char *argv[5];
			argv[0] = full;
			argv[1] = (char *)sta_mac;
			argv[2] = (char *)(dst_bssid ? dst_bssid : "");
			argv[3] = (char *)st->bridge;
			argv[4] = NULL;
			execv(full, argv);
			_exit(127);
		} else if (pid > 0) {
			int status = 0;
			(void)waitpid(pid, &status, 0);
			executed++;
		}
	}
	(void)closedir(dir);
	return executed;
}

static const char *backhaul_name(zmesh_backhaul_tier_t b)
{
	switch (b) {
	case ZMESH_LINK_WIRED:      return "ethernet";
	case ZMESH_LINK_WIFI_4ADDR: return "wifi_4addr";
	case ZMESH_LINK_WIFI_MTK_IE:return "wifi_ie";
	case ZMESH_LINK_L2TUN:      return "l2tun";
	default:                    return "ethernet";
	}
}

static size_t format_nodes_json(const struct zmeshd_state *st, char *out, size_t out_sz)
{
	size_t pos = 0U, i;
	int n;

	if (!st || !out || out_sz < 16U)
		return 0U;
	n = snprintf(out, out_sz, "{\"count\":%zu,\"nodes\":[", st->node_count);
	if (n < 0 || (size_t)n >= out_sz - 4U)
		return 0U;
	pos = (size_t)n;

	for (i = 0U; i < st->node_count; ++i) {
		const struct zmesh_node_ir *nd = &st->nodes[i];
		size_t node_start = pos;
		bool trunc = false;
		char mac[18], ename[96], evend[64], emod[96], eproto[64], eprof[96];
		char efw[64], ehw[48], eip[64], elay[48], etxst[32], esn[64];
		uint8_t p, r, c;

		zmesh_format_mac(nd->al_mac, mac);
		zmesh_json_escape(ename, sizeof(ename), nd->name);
		zmesh_json_escape(evend, sizeof(evend), nd->vendor);
		zmesh_json_escape(emod, sizeof(emod), nd->model);
		zmesh_json_escape(esn, sizeof(esn), nd->serial_number);
		zmesh_json_escape(eproto, sizeof(eproto), nd->proto_id);
		zmesh_json_escape(eprof, sizeof(eprof), nd->profile_id);
		zmesh_json_escape(efw, sizeof(efw), nd->fw_ver);
		zmesh_json_escape(ehw, sizeof(ehw), nd->hw_ver);
		zmesh_json_escape(eip, sizeof(eip), nd->mgmt_ip);
		zmesh_json_escape(elay, sizeof(elay), nd->eth_layout);
		zmesh_json_escape(etxst, sizeof(etxst), nd->tx_status);

		n = snprintf(out + pos, out_sz - pos,
			     "%s{\"node_id\":\"%s\",\"al_mac\":\"%s\",\"name\":\"%s\","
			     "\"vendor\":\"%s\",\"model\":\"%s\",\"serial_number\":\"%s\",\"gpon_sn\":\"%s\",\"proto_id\":\"%s\","
			     "\"profile_id\":\"%s\",\"ip\":\"%s\",\"fw_ver\":\"%s\","
			     "\"hw_ver\":\"%s\",\"eth_layout\":\"%s\",\"role\":\"%s\","
			     "\"backhaul_type\":\"%s\",\"hops\":%u,\"link_rssi_dbm\":%d,"
			     "\"link_tx_mbps\":%u,\"link_rx_mbps\":%u,\"light_state\":%d,"
			     "\"encrypted_ready\":%s,\"need_re_pair\":%s,\"tx_status\":\"%s\","
			     "\"ssh_managed\":%s,\"online\":%s,\"rx_packets\":%u,"
			     "\"last_seen_ms\":%llu,"
			     "\"capabilities\":{\"led\":%s,\"locate\":%s,\"reboot\":%s,"
			     "\"radio_cfg\":%s,\"radio_override\":%s,\"upgrade\":%s,"
			     "\"firmware_upgrade\":%s,\"ports\":%s,\"steer\":%s,\"kick\":%s},"
			     "\"ports\":[",
			     (i > 0U) ? "," : "", mac, mac, ename,
			     evend, emod, esn, esn, eproto,
			     eprof, eip, efw,
			     ehw, elay, zmesh_role_name(nd->role),
			     backhaul_name(nd->backhaul),
			     (unsigned)(nd->hops ? nd->hops : 1U),
			     (int)nd->link_rssi_dbm,
			     (unsigned)nd->link_tx_mbps, (unsigned)nd->link_rx_mbps,
			     (int)nd->light_state,
			     nd->encrypted_ready ? "true" : "false",
			     nd->need_re_pair ? "true" : "false",
			     etxst,
			     nd->ssh_managed ? "true" : "false",
			     nd->online ? "true" : "false",
			     (unsigned)nd->rx_packets,
			     (unsigned long long)nd->last_seen_ms,
			     (nd->caps_mask & ZMESH_CAP_LED) ? "true" : "false",
			     (nd->caps_mask & ZMESH_CAP_LOCATE) ? "true" : "false",
			     (nd->caps_mask & ZMESH_CAP_REBOOT) ? "true" : "false",
			     (nd->caps_mask & ZMESH_CAP_RADIO_OVERRIDE) ? "true" : "false",
			     (nd->caps_mask & ZMESH_CAP_RADIO_OVERRIDE) ? "true" : "false",
			     (nd->caps_mask & ZMESH_CAP_UPGRADE) ? "true" : "false",
			     (nd->caps_mask & ZMESH_CAP_UPGRADE) ? "true" : "false",
			     (nd->caps_mask & ZMESH_CAP_PORTS) ? "true" : "false",
			     (nd->caps_mask & ZMESH_CAP_STEER) ? "true" : "false",
			     (nd->caps_mask & ZMESH_CAP_KICK) ? "true" : "false");
		if (n < 0 || (size_t)n >= out_sz - pos - 8U) {
			pos = node_start;
			out[pos] = '\0';
			break;
		}
		pos += (size_t)n;

		for (p = 0U; p < nd->port_count && p < ZMESH_MAX_PORTS; ++p) {
			const struct zmesh_port_ir *pt = &nd->ports[p];
			char eif[32], elbl[32], erole[24], edup[16];
			zmesh_json_escape(eif, sizeof(eif), pt->ifname);
			zmesh_json_escape(elbl, sizeof(elbl), pt->label);
			zmesh_json_escape(erole, sizeof(erole), pt->role);
			zmesh_json_escape(edup, sizeof(edup), pt->duplex);
			n = snprintf(out + pos, out_sz - pos,
				     "%s{\"slot\":%u,\"ifname\":\"%s\",\"label\":\"%s\","
				     "\"role\":\"%s\",\"up\":%s,\"is_uplink\":%s,"
				     "\"speed_mbps\":%u,\"max_speed_mbps\":%u,\"duplex\":\"%s\"}",
				     (p > 0U) ? "," : "", (unsigned)pt->slot, eif, elbl,
				     erole, pt->up ? "true" : "false",
				     pt->is_uplink ? "true" : "false",
				     (unsigned)pt->speed_mbps, (unsigned)pt->max_speed_mbps, edup);
			if (n < 0 || (size_t)n >= out_sz - pos - 8U) {
				trunc = true;
				break;
			}
			pos += (size_t)n;
		}
		if (trunc) {
			pos = node_start;
			out[pos] = '\0';
			break;
		}

		n = snprintf(out + pos, out_sz - pos, "],\"radios\":[");
		if (n < 0 || (size_t)n >= out_sz - pos - 8U) {
			pos = node_start;
			out[pos] = '\0';
			break;
		}
		pos += (size_t)n;

		for (r = 0U; r < nd->radio_count && r < ZMESH_MAX_RADIOS; ++r) {
			const struct zmesh_radio_ir *rd = &nd->radios[r];
			char ruid_s[18], bssid_s[18], essid[72], eht[24], epwr[32], etxlbl[32];
			zmesh_format_mac(rd->ruid, ruid_s);
			zmesh_format_mac(rd->bssid, bssid_s);
			zmesh_json_escape(essid, sizeof(essid), rd->ssid);
			zmesh_json_escape(eht, sizeof(eht), rd->htmode);
			zmesh_json_escape(epwr, sizeof(epwr), rd->power_level);
			zmesh_json_escape(etxlbl, sizeof(etxlbl), rd->txpower_label);
			n = snprintf(out + pos, out_sz - pos,
				     "%s{\"ruid\":\"%s\",\"bssid\":\"%s\",\"band\":\"%s\","
				     "\"channel\":%u,\"bw_mhz\":%u,\"htmode\":\"%s\","
				     "\"txpower\":%d,\"power_level\":\"%s\","
				     "\"txpower_label\":\"%s\",\"chan_util_pct\":%u,"
				     "\"sta_count\":%u,\"disabled\":%s,\"ssid\":\"%s\"}",
				     (r > 0U) ? "," : "", ruid_s, bssid_s, band_name(rd->band),
				     (unsigned)rd->channel, (unsigned)rd->bw_mhz, eht,
				     (int)rd->txpower, epwr, etxlbl,
				     (unsigned)rd->chan_util_pct, (unsigned)rd->sta_count,
				     rd->disabled ? "true" : "false", essid);
			if (n < 0 || (size_t)n >= out_sz - pos - 8U) {
				trunc = true;
				break;
			}
			pos += (size_t)n;
		}
		if (trunc) {
			pos = node_start;
			out[pos] = '\0';
			break;
		}

		n = snprintf(out + pos, out_sz - pos, "],\"clients\":[");
		if (n < 0 || (size_t)n >= out_sz - pos - 8U) {
			pos = node_start;
			out[pos] = '\0';
			break;
		}
		pos += (size_t)n;

		for (c = 0U; c < st->node_client_cnt[i] && c < ZMESH_MAX_REMOTE_CLIENTS; ++c) {
			const struct zmesh_client_ir *ci = &st->node_clients[i][c].info;
			char smac[18], sbss[18], cip[64], chost[128], ctype[24];
			char cband[24], cvap[32], cport[32], cphy[32];
			zmesh_format_mac(ci->mac, smac);
			zmesh_format_mac(ci->bssid, sbss);
			zmesh_json_escape(cip, sizeof(cip), ci->ip);
			zmesh_json_escape(chost, sizeof(chost), ci->hostname);
			zmesh_json_escape(ctype, sizeof(ctype),
					  ci->conn_type[0] ? ci->conn_type : "wifi");
			zmesh_json_escape(cband, sizeof(cband), ci->band);
			zmesh_json_escape(cvap, sizeof(cvap), ci->vap_role);
			zmesh_json_escape(cport, sizeof(cport), ci->port_label);
			zmesh_json_escape(cphy, sizeof(cphy), ci->phy_mode);
			n = snprintf(out + pos, out_sz - pos,
				     "%s{\"mac\":\"%s\",\"bssid\":\"%s\",\"ip\":\"%s\","
				     "\"hostname\":\"%s\",\"conn_type\":\"%s\",\"band\":\"%s\","
				     "\"vap_role\":\"%s\",\"port_label\":\"%s\",\"phy_mode\":\"%s\","
				     "\"signal\":%d,\"tx_mbps\":%u,\"rx_mbps\":%u,\"online_sec\":%u}",
				     (c > 0U) ? "," : "", smac, sbss, cip,
				     chost, ctype, cband, cvap, cport, cphy,
				     (int)ci->signal_dbm, (unsigned)ci->tx_mbps,
				     (unsigned)ci->rx_mbps, (unsigned)ci->online_sec);
			if (n < 0 || (size_t)n >= out_sz - pos - 8U) {
				trunc = true;
				break;
			}
			pos += (size_t)n;
		}
		if (trunc) {
			pos = node_start;
			out[pos] = '\0';
			break;
		}

		n = snprintf(out + pos, out_sz - pos, "]}");
		if (n < 0 || (size_t)n >= out_sz - pos - 4U) {
			pos = node_start;
			out[pos] = '\0';
			break;
		}
		pos += (size_t)n;
	}
	if (pos + 3U <= out_sz) {
		memcpy(out + pos, "]}", 3U);
		pos += 2U;
	}
	return pos;
}

static uint8_t parse_band_str(const char *s)
{
	if (!s || !s[0])
		return 1U;
	if (strcasecmp(s, "2g") == 0 || strcasecmp(s, "2.4g") == 0 ||
	    strcasecmp(s, "24g") == 0 || strcmp(s, "0") == 0)
		return 0U;
	if (strcasecmp(s, "6g") == 0 || strcmp(s, "2") == 0)
		return 2U;
	return 1U;
}

static zmesh_action_kind_t parse_action_kind(const char *act)
{
	if (!act)
		return ZMESH_ACT_NONE;
	if (strcmp(act, "led_on") == 0)        return ZMESH_ACT_LED_ON;
	if (strcmp(act, "led_off") == 0)       return ZMESH_ACT_LED_OFF;
	if (strcmp(act, "reboot") == 0)        return ZMESH_ACT_REBOOT;
	if (strcmp(act, "locate") == 0)        return ZMESH_ACT_LOCATE;
	if (strcmp(act, "txpower") == 0)       return ZMESH_ACT_TXPOWER;
	if (strcmp(act, "radio_cfg") == 0)     return ZMESH_ACT_RADIO_CFG;
	if (strcmp(act, "wireless_sync") == 0) return ZMESH_ACT_WIRELESS_SYNC;
	if (strcmp(act, "kick") == 0)          return ZMESH_ACT_KICK;
	if (strcmp(act, "block") == 0)         return ZMESH_ACT_BLOCK;
	if (strcmp(act, "unblock") == 0)       return ZMESH_ACT_UNBLOCK;
	if (strcmp(act, "steer") == 0)         return ZMESH_ACT_STEER;
	return ZMESH_ACT_NONE;
}

static const char *err_to_str(zmesh_err_t rc)
{
	switch (rc) {
	case ZMESH_OK:              return "";
	case ZMESH_ERR_UNSUPPORTED: return "unsupported";
	case ZMESH_ERR_INVAL:       return "invalid argument";
	case ZMESH_ERR_NOENT:       return "not found";
	case ZMESH_ERR_AUTH:        return "not authenticated";
	case ZMESH_ERR_IO:          return "io error";
	case ZMESH_ERR_NOSPC:       return "no space";
	default:                    return "action failed";
	}
}

static bool broadcast_autocfg_renew(struct zmeshd_state *st)
{
	static const uint8_t bands[2] = { ZMESH_1905_BAND_24G, ZMESH_1905_BAND_5G };
	uint8_t txbuf[256];
	size_t txlen = 0U;
	size_t i;
	bool ok = false;

	if (!st || st->role == ZMESH_ROLE_AGENT || st->net.l2_fd < 0)
		return false;
	for (i = 0U; i < 2U; ++i) {
		if (zmesh_1905_build_autocfg_renew(txbuf, sizeof(txbuf), &txlen,
						   ++st->mid_seq, st->net.local_mac,
						   bands[i]) == ZMESH_OK) {
			if (zmeshd_net_send_l2(&st->net, ZMESH_1905_MCAST_MAC, ZMESH_ETH_P_1905,
					       txbuf, txlen) == ZMESH_OK)
				ok = true;
		}
	}
	return ok;
}

static void handle_rpc(struct zmeshd_state *st, const char *req, char *resp, size_t resp_sz)
{
	char method[64] = "";
	char al_mac_s[18];
	uint64_t up_ms = zmesh_mono_ms() - st->boot_ms;

	st->rpc_count++;
	zmesh_format_mac(st->net.local_mac, al_mac_s);

	if (!json_get_str(req, "method", method, sizeof(method))) {
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32600,\"message\":\"missing method\"}}\n");
		return;
	}

	if (strcmp(method, "zmesh.status") == 0 || strcmp(method, "zmesh.dashboard") == 0) {
		char essid[72];
		size_t i, online_cnt = 0U;
		bool ext_avail = zmeshd_ir_has_capability(&st->ir, ZMESH_MOD_CAP_ZMESH_EXT);
		uint64_t now_ms = zmesh_mono_ms();
		unsigned pair_rem = (st->pair_until_ms > now_ms) ?
			(unsigned)((st->pair_until_ms - now_ms) / 1000ULL) : 0U;

		for (i = 0U; i < st->node_count; ++i) {
			if (st->nodes[i].online)
				online_cnt++;
		}
		zmesh_json_escape(essid, sizeof(essid), st->intent.ssid);
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"result\":{"
			       "\"version\":\"%s\",\"role\":\"%s\",\"bridge\":\"%.31s\","
			       "\"al_mac\":\"%s\",\"l2_active\":%s,\"udp_active\":%s,"
			       "\"uptime_ms\":%llu,\"nodes_total\":%zu,\"nodes_online\":%zu,"
			       "\"modules_loaded\":%zu,\"profiles_loaded\":%zu,"
			       "\"zmesh_ext_loaded\":%s,\"zmesh_agent_status\":\"wip\","
			       "\"pair_mode\":\"%s\",\"pair_remaining\":%u,"
			       "\"ssid\":\"%.32s\",\"roam_events\":%llu,"
			       "\"roam_stats\":{\"total\":%llu,\"hooks_executed\":%llu,"
			       "\"last_mac\":\"%s\",\"last_ts_ms\":%llu},"
			       "\"rx_frames\":%llu,\"tx_frames\":%llu,"
			       "\"wsc_handshakes\":%llu,\"rpc_count\":%llu}}\n",
			       ZMESH_VERSION_STR, zmesh_role_name(st->role), st->bridge,
			       al_mac_s,
			       st->net.l2_active ? "true" : "false",
			       st->net.udp_active ? "true" : "false",
			       (unsigned long long)up_ms, st->node_count, online_cnt,
			       st->ir.module_count, st->ir.profile_count,
			       ext_avail ? "true" : "false",
			       pair_rem > 0U ? "wps" : "idle", pair_rem,
			       essid, (unsigned long long)st->roam_events,
			       (unsigned long long)st->roam_events,
			       (unsigned long long)st->roam_hooks_ran,
			       st->last_roam_mac,
			       (unsigned long long)st->last_roam_ms,
			       (unsigned long long)st->net.rx_frames,
			       (unsigned long long)st->net.tx_frames,
			       (unsigned long long)st->wsc_handshakes,
			       (unsigned long long)st->rpc_count);
		return;
	}

	if (strcmp(method, "zmesh.modules.list") == 0) {
		size_t bsz = ZMESH_IPC_MAX_RESP - 64U;
		char *body = malloc(bsz);
		if (!body) {
			(void)snprintf(resp, resp_sz,
				       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32000,\"message\":\"oom\"}}\n");
			return;
		}
		(void)zmeshd_ir_dump_json(&st->ir, body, bsz);
		(void)snprintf(resp, resp_sz, "{\"jsonrpc\":\"2.0\",\"result\":%s}\n", body);
		free(body);
		return;
	}

	if (strcmp(method, "zmesh.modules.reload") == 0) {
		int loaded_mods = zmeshd_ir_scan_module_dir(&st->ir, st->mod_dir);
		int loaded_profs = zmeshd_ir_scan_profile_dir(&st->ir, st->profile_dir);
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"result\":{\"new_modules\":%d,\"new_profiles\":%d,"
			       "\"modules_total\":%zu,\"profiles_total\":%zu}}\n",
			       loaded_mods, loaded_profs, st->ir.module_count, st->ir.profile_count);
		return;
	}

	if (strcmp(method, "zmesh.nodes.list") == 0) {
		size_t bsz = ZMESH_IPC_MAX_RESP - 64U;
		char *body = malloc(bsz);
		if (!body) {
			(void)snprintf(resp, resp_sz,
				       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32000,\"message\":\"oom\"}}\n");
			return;
		}
		(void)format_nodes_json(st, body, bsz);
		(void)snprintf(resp, resp_sz, "{\"jsonrpc\":\"2.0\",\"result\":%s}\n", body);
		free(body);
		return;
	}

	if (strcmp(method, "zmesh.sync") == 0) {
		char ssid[33] = "", psk[65] = "", enc[32] = "";
		struct zmesh_mod_host_api host;
		struct zmesh_action_ir sync_act;
		size_t i, sent = 0U;

		if (json_get_str(req, "ssid", ssid, sizeof(ssid)) && ssid[0])
			(void)snprintf(st->intent.ssid, sizeof(st->intent.ssid), "%s", ssid);
		if (json_get_str(req, "passphrase", psk, sizeof(psk)))
			(void)snprintf(st->intent.passphrase, sizeof(st->intent.passphrase), "%s", psk);
		if (json_get_str(req, "encryption", enc, sizeof(enc)) && enc[0])
			st->intent.akm_mask = parse_encryption_akm(enc);
		st->intent.tx_id++;
		st->sync_count++;

		build_host_api(st, &host);
		memset(&sync_act, 0, sizeof(sync_act));
		sync_act.kind = ZMESH_ACT_WIRELESS_SYNC;

		for (i = 0U; i < st->node_count; ++i) {
			struct zmesh_tx_frame tx;
			bool node_sent = false;
			if (!st->nodes[i].online)
				continue;
			if (zmeshd_ir_exec_action(&st->ir, &host, &st->nodes[i], &sync_act) == ZMESH_OK)
				node_sent = true;
			if (zmeshd_ir_lower_intent(&st->ir, &st->nodes[i], &st->intent, &tx) == ZMESH_OK) {
				if (zmeshd_net_send_l2(&st->net, tx.dst_mac, tx.ethertype,
						       tx.buf, tx.len) == ZMESH_OK)
					node_sent = true;
			}
			if (node_sent)
				sent++;
		}
		if (broadcast_autocfg_renew(st) && sent == 0U)
			sent = 1U;
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":true,\"tx_id\":%u,\"dispatched\":%zu}}\n",
			       (unsigned)st->intent.tx_id, sent);
		return;
	}

	if (strcmp(method, "zmesh.nodes.adopt") == 0) {
		char host_s[128] = "", prof[48] = "", proto[32] = "";
		char user[32] = "", pass[65] = "", mac_s[24] = "";
		int port_iv = 0;
		bool has_l3 = zmeshd_ir_has_capability(&st->ir, ZMESH_MOD_CAP_AGENTLESS_L3);
		bool has_ext = zmeshd_ir_has_capability(&st->ir, ZMESH_MOD_CAP_ZMESH_EXT);

		(void)json_get_str(req, "host", host_s, sizeof(host_s));
		(void)json_get_str(req, "profile", prof, sizeof(prof));
		(void)json_get_str(req, "proto", proto, sizeof(proto));
		(void)json_get_str(req, "username", user, sizeof(user));
		(void)json_get_str(req, "password", pass, sizeof(pass));
		(void)json_get_str(req, "al_mac", mac_s, sizeof(mac_s));
		(void)json_get_int(req, "port", &port_iv);

		if (has_l3 && strcmp(proto, "zmesh_ext") != 0 && host_s[0]) {
			uint8_t adopt_mac[6];
			const char *chosen_proto = proto[0] ? proto : NULL;
			struct zmesh_node_ir *nd;
			struct zmesh_mod_host_api hapi;
			struct zmesh_action_ir act_ir;
			char fmt_mac[18], ehost[160], eproto[64];
			int ex_idx;
			size_t mi;

			if (!chosen_proto) {
				for (mi = 0U; mi < st->ir.module_count; ++mi) {
					const struct zmesh_mod_desc *d = st->ir.modules[mi].desc;
					if (st->ir.modules[mi].enabled && d &&
					    (d->caps & ZMESH_MOD_CAP_AGENTLESS_L3) != 0U) {
						chosen_proto = d->id;
						break;
					}
				}
			}
			if (!chosen_proto || !zmeshd_ir_find_module(&st->ir, chosen_proto)) {
				zmesh_wipe_secret(pass, sizeof(pass));
				(void)snprintf(resp, resp_sz,
					       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32001,\"message\":\"requested agentless protocol module not loaded\"}}\n");
				return;
			}

			ex_idx = find_node_idx_by_host(st, host_s);
			if (mac_s[0] && zmesh_parse_mac(mac_s, adopt_mac)) {
				/* Caller-specified AL-MAC */
			} else if (ex_idx >= 0) {
				memcpy(adopt_mac, st->nodes[ex_idx].al_mac, 6U);
			} else {
				uint8_t hdig[ZMESH_HASH256_BYTES];
				zmesh_hash256_oneshot(host_s, strlen(host_s), hdig);
				adopt_mac[0] = 0x02U;
				adopt_mac[1] = 0x5AU;
				adopt_mac[2] = 0x4FU;
				adopt_mac[3] = hdig[0];
				adopt_mac[4] = hdig[1];
				adopt_mac[5] = hdig[2];
			}

			clear_node_unbound(st, adopt_mac);
			set_node_cred(st, adopt_mac, host_s,
				      (port_iv > 0 && port_iv <= 65535) ? (uint16_t)port_iv : 80U,
				      user[0] ? user : st->default_user,
				      pass[0] ? pass : st->default_pass);
			zmesh_wipe_secret(pass, sizeof(pass));

			nd = host_find_or_add_node(st, adopt_mac, chosen_proto);
			if (!nd) {
				(void)snprintf(resp, resp_sz,
					       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32000,\"message\":\"node table full\"}}\n");
				return;
			}
			(void)snprintf(nd->proto_id, sizeof(nd->proto_id), "%s", chosen_proto);
			(void)snprintf(nd->mgmt_ip, sizeof(nd->mgmt_ip), "%.45s", host_s);
			if (prof[0])
				(void)snprintf(nd->profile_id, sizeof(nd->profile_id), "%s", prof);
			nd->need_re_pair = false;
			(void)snprintf(nd->tx_status, sizeof(nd->tx_status), "adopting");

			build_host_api(st, &hapi);
			memset(&act_ir, 0, sizeof(act_ir));
			act_ir.kind = ZMESH_ACT_ADOPT;
			(void)zmeshd_ir_exec_action(&st->ir, &hapi, nd, &act_ir);

			zmesh_format_mac(nd->al_mac, fmt_mac);
			zmesh_json_escape(ehost, sizeof(ehost), host_s);
			zmesh_json_escape(eproto, sizeof(eproto), nd->proto_id);
			(void)snprintf(resp, resp_sz,
				       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":true,\"status\":\"adopting\","
				       "\"al_mac\":\"%s\",\"host\":\"%s\",\"proto_id\":\"%s\"}}\n",
				       fmt_mac, ehost, eproto);
			return;
		}
		zmesh_wipe_secret(pass, sizeof(pass));
		if (!has_ext) {
			(void)snprintf(resp, resp_sz,
				       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32001,"
				       "\"message\":\"no agentless L3 or zmesh_ext module loaded\"}}\n");
			return;
		}
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"result\":{\"status\":\"wip\","
			       "\"host\":\"%s\",\"profile\":\"%s\","
			       "\"message\":\"zmesh-agent SSH onboarding & ZMesh-Ext v1 integration is under active development\"}}\n",
			       host_s, prof[0] ? prof : "none");
		return;
	}

	if (strcmp(method, "zmesh.roam.trigger") == 0) {
		char sta[24] = "", bssid[24] = "";
		struct zmesh_roam_req_ir rreq;
		struct zmesh_mod_host_api hapi;
		int hooks;
		size_t i, frames = 0U;

		if (!json_get_str(req, "sta_mac", sta, sizeof(sta))) {
			(void)snprintf(resp, resp_sz,
				       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32602,\"message\":\"missing sta_mac\"}}\n");
			return;
		}
		(void)json_get_str(req, "dst_bssid", bssid, sizeof(bssid));
		memset(&rreq, 0, sizeof(rreq));
		(void)zmesh_parse_mac(sta, rreq.sta_mac);
		(void)zmesh_parse_mac(bssid, rreq.dst_bssid);
		rreq.dst_channel = st->intent.channel_5g ? st->intent.channel_5g : 36U;
		rreq.disassoc_timer = 100U;

		build_host_api(st, &hapi);
		for (i = 0U; i < st->node_count; ++i) {
			struct zmesh_tx_frame tx;
			if (!st->nodes[i].online)
				continue;
			if (zmeshd_ir_lower_roam(&st->ir, &st->nodes[i], &rreq, &tx) == ZMESH_OK) {
				if (zmeshd_net_send_l2(&st->net, tx.dst_mac, tx.ethertype,
						       tx.buf, tx.len) == ZMESH_OK)
					frames++;
			} else {
				struct zmesh_action_ir steer_act;
				memset(&steer_act, 0, sizeof(steer_act));
				steer_act.kind = ZMESH_ACT_STEER;
				memcpy(steer_act.sta_mac, rreq.sta_mac, 6U);
				memcpy(steer_act.target_bssid, rreq.dst_bssid, 6U);
				steer_act.channel = rreq.dst_channel;
				steer_act.disassoc_timer = rreq.disassoc_timer;
				if (zmeshd_ir_exec_action(&st->ir, &hapi, &st->nodes[i],
							  &steer_act) == ZMESH_OK)
					frames++;
			}
		}

		st->roam_events++;
		hooks = run_roam_hooks(st, sta, bssid);
		st->roam_hooks_ran += (uint64_t)(hooks > 0 ? hooks : 0);
		(void)snprintf(st->last_roam_mac, sizeof(st->last_roam_mac), "%.17s", sta);
		st->last_roam_ms = zmesh_mono_ms();
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":true,\"sta_mac\":\"%s\","
			       "\"frames_sent\":%zu,\"hooks_executed\":%d}}\n",
			       sta, frames, hooks);
		return;
	}

	if (strcmp(method, "zmesh.pair") == 0) {
		char act[16] = "start";
		uint64_t now_ms = zmesh_mono_ms();
		(void)json_get_str(req, "action", act, sizeof(act));
		if (strcmp(act, "stop") == 0) {
			st->pair_until_ms = 0ULL;
			(void)snprintf(resp, resp_sz,
				       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":true,\"pair_mode\":\"idle\",\"pair_remaining\":0}}\n");
		} else {
			struct zmesh_mod_host_api hapi;
			st->pair_until_ms = now_ms + 120000ULL;
			send_periodic_discovery(st);
			for (size_t i = 0U; i < st->node_count; ++i)
				send_topo_query_to(st, st->nodes[i].al_mac);
			build_host_api(st, &hapi);
			zmeshd_ir_dispatch_tick(&st->ir, &hapi, st->nodes, st->node_count);
			(void)snprintf(resp, resp_sz,
				       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":true,\"pair_mode\":\"wps\",\"pair_remaining\":120}}\n");
		}
		return;
	}

	if (strcmp(method, "zmesh.node.action") == 0) {
		char mac_s[24] = "", act[24] = "", emac[48], eact[48], eerr[64];
		const char *err_str = "";
		uint8_t mac[6];
		size_t i;
		bool found = false, ok = false;

		if (!json_get_str(req, "al_mac", mac_s, sizeof(mac_s)) ||
		    !json_get_str(req, "action", act, sizeof(act)) ||
		    !zmesh_parse_mac(mac_s, mac)) {
			(void)snprintf(resp, resp_sz,
				       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32602,\"message\":\"invalid al_mac or action\"}}\n");
			return;
		}
		for (i = 0U; i < st->node_count; ++i) {
			if (memcmp(st->nodes[i].al_mac, mac, 6U) == 0) {
				found = true;
				if (strcmp(act, "unbind") == 0) {
					struct zmesh_mod_host_api host;
					struct zmesh_action_ir uact;
					memset(&uact, 0, sizeof(uact));
					uact.kind = ZMESH_ACT_UNBIND;
					build_host_api(st, &host);
					(void)zmeshd_ir_exec_action(&st->ir, &host,
								    &st->nodes[i], &uact);
					wipe_node_cred(st, mac, st->nodes[i].mgmt_ip);
					mark_node_unbound(st, mac);
					if (i + 1U < st->node_count) {
						memmove(&st->nodes[i], &st->nodes[i + 1U],
							(st->node_count - i - 1U) * sizeof(st->nodes[0]));
						memmove(&st->node_clients[i], &st->node_clients[i + 1U],
							(st->node_count - i - 1U) * sizeof(st->node_clients[0]));
						memmove(&st->node_client_cnt[i], &st->node_client_cnt[i + 1U],
							(st->node_count - i - 1U) * sizeof(st->node_client_cnt[0]));
					}
					st->node_count--;
					ok = true;
				} else if (strcmp(act, "query") == 0) {
					send_topo_query_to(st, mac);
					ok = true;
				} else {
					zmesh_action_kind_t kind = parse_action_kind(act);
					if (kind == ZMESH_ACT_NONE) {
						err_str = "unknown action";
					} else {
						struct zmesh_action_ir act_ir;
						struct zmesh_mod_host_api host;
						char sbuf[32] = "";
						int iv = 0;
						bool bv = false;
						zmesh_err_t rc;

						memset(&act_ir, 0, sizeof(act_ir));
						act_ir.kind = kind;
						act_ir.band = 1U;
						if (json_get_str(req, "band", sbuf, sizeof(sbuf)))
							act_ir.band = parse_band_str(sbuf);
						if (json_get_int(req, "channel", &iv) && iv >= 0 && iv <= 255)
							act_ir.channel = (uint8_t)iv;
						(void)json_get_str(req, "htmode", act_ir.htmode,
								   sizeof(act_ir.htmode));
						(void)json_get_str(req, "power_level", act_ir.power_level,
								   sizeof(act_ir.power_level));
						if (json_get_int(req, "txpower", &iv) && iv >= -128 && iv <= 127)
							act_ir.txpower_dbm = (int8_t)iv;
						if (json_get_bool(req, "disabled", &bv))
							act_ir.disabled = bv;
						if (json_get_str(req, "sta_mac", sbuf, sizeof(sbuf)))
							(void)zmesh_parse_mac(sbuf, act_ir.sta_mac);
						if (json_get_str(req, "target_bssid", sbuf, sizeof(sbuf)) ||
						    json_get_str(req, "dst_bssid", sbuf, sizeof(sbuf)))
							(void)zmesh_parse_mac(sbuf, act_ir.target_bssid);
						if (json_get_int(req, "disassoc_timer", &iv) &&
						    iv >= 0 && iv <= 65535)
							act_ir.disassoc_timer = (uint16_t)iv;

						build_host_api(st, &host);
						rc = zmeshd_ir_exec_action(&st->ir, &host,
									   &st->nodes[i], &act_ir);
						if (rc == ZMESH_ERR_UNSUPPORTED &&
						    kind == ZMESH_ACT_STEER) {
							struct zmesh_roam_req_ir rreq;
							struct zmesh_tx_frame tx;
							memset(&rreq, 0, sizeof(rreq));
							memcpy(rreq.sta_mac, act_ir.sta_mac, 6U);
							memcpy(rreq.dst_bssid, act_ir.target_bssid, 6U);
							rreq.dst_channel = act_ir.channel ?
								act_ir.channel :
								(st->intent.channel_5g ? st->intent.channel_5g : 36U);
							rreq.disassoc_timer = act_ir.disassoc_timer ?
								act_ir.disassoc_timer : 100U;
							if (zmeshd_ir_lower_roam(&st->ir, &st->nodes[i],
										 &rreq, &tx) == ZMESH_OK) {
								rc = zmeshd_net_send_l2(&st->net, tx.dst_mac,
											tx.ethertype, tx.buf, tx.len);
							}
						}
						ok = (rc == ZMESH_OK);
						err_str = err_to_str(rc);
					}
				}
				break;
			}
		}
		if (!found)
			err_str = "node not found";
		zmesh_json_escape(emac, sizeof(emac), mac_s);
		zmesh_json_escape(eact, sizeof(eact), act);
		zmesh_json_escape(eerr, sizeof(eerr), err_str);
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":%s,\"al_mac\":\"%s\","
			       "\"action\":\"%s\",\"error\":\"%s\"}}\n",
			       ok ? "true" : "false", emac, eact, eerr);
		return;
	}

	if (strcmp(method, "zmesh.debug.inject_frame") == 0) {
		char src_s[24] = "", et_s[16] = "", hex[3200] = "";
		uint8_t src[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
		uint16_t ethertype = ZMESH_ETH_P_1905;
		int et_iv = 0;
		uint8_t raw[1536];
		size_t rlen;
		struct zmesh_ir_event ev;
		char esum[192];
		zmesh_err_t rc;

		if (!json_get_str(req, "hex", hex, sizeof(hex))) {
			(void)snprintf(resp, resp_sz,
				       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32602,\"message\":\"missing hex\"}}\n");
			return;
		}
		if (json_get_str(req, "src_mac", src_s, sizeof(src_s)))
			(void)zmesh_parse_mac(src_s, src);
		if (json_get_str(req, "ethertype", et_s, sizeof(et_s)) && et_s[0]) {
			unsigned long v = strtoul(et_s, NULL, 0);
			if (v > 0UL && v <= 65535UL)
				ethertype = (uint16_t)v;
		} else if (json_get_int(req, "ethertype", &et_iv) && et_iv > 0 && et_iv <= 65535) {
			ethertype = (uint16_t)et_iv;
		}
		rlen = decode_hex(hex, raw, sizeof(raw));
		if (rlen < ZMESH_1905_HDR_LEN) {
			(void)snprintf(resp, resp_sz,
				       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32602,\"message\":\"invalid frame hex\"}}\n");
			return;
		}
		memset(&ev, 0, sizeof(ev));
		rc = process_rx_cmdu(st, src, st->net.local_mac, ethertype,
				     raw, rlen, &ev);
		zmesh_json_escape(esum, sizeof(esum), ev.summary);
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":%s,\"proto\":\"%s\",\"summary\":\"%s\"}}\n",
			       (rc == ZMESH_OK) ? "true" : "false", ev.source_proto, esum);
		return;
	}

	(void)snprintf(resp, resp_sz,
		       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32601,\"message\":\"unknown method\"}}\n");
}

static int open_ipc_socket(const char *sock_path)
{
	int fd;
	struct sockaddr_un addr;
	size_t plen;

	ensure_parent_dir(sock_path);
	(void)unlink(sock_path);

	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	plen = strlen(sock_path);
	if (plen >= sizeof(addr.sun_path)) {
		(void)close(fd);
		return -1;
	}
	memcpy(addr.sun_path, sock_path, plen + 1U);
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 8) != 0) {
		(void)close(fd);
		return -1;
	}
	(void)chmod(sock_path, 0660);
	return fd;
}

static void write_all(int fd, const char *buf, size_t len)
{
	size_t off = 0U;

	while (off < len) {
		ssize_t w = send(fd, buf + off, len - off, 0);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (w == 0)
			break;
		off += (size_t)w;
	}
}

static void serve_client(struct zmeshd_state *st, int cfd)
{
	char *req = malloc(ZMESH_IPC_MAX_REQ);
	char *resp = malloc(ZMESH_IPC_MAX_RESP);
	ssize_t n;

	if (!req || !resp) {
		free(req);
		free(resp);
		return;
	}
	do {
		n = recv(cfd, req, ZMESH_IPC_MAX_REQ - 1U, 0);
	} while (n < 0 && errno == EINTR);
	if (n > 0) {
		req[n] = '\0';
		resp[0] = '\0';
		handle_rpc(st, req, resp, ZMESH_IPC_MAX_RESP);
		write_all(cfd, resp, strlen(resp));
	}
	free(req);
	free(resp);
}

static void print_usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s [options]\n"
		"  --sock <path>         Unix JSON-RPC socket (default %s)\n"
		"  --mod-dir <dir>       Dynamic .so modules dir (default %s)\n"
		"  --profile-dir <dir>   JSON device profiles dir (default %s)\n"
		"  --hook-dir <dir>      Roam hooks dir (default %s)\n"
		"  --bridge <ifname>     LAN bridge interface (default br-lan)\n"
		"  --role <role>         controller | agent | auto\n"
		"  --ssid <ssid>         Cluster Wi-Fi SSID (default ZMesh)\n"
		"  --psk <passphrase>    Cluster Wi-Fi WPA2/WPA3 passphrase\n"
		"  --encryption <mode>   sae-mixed | psk2 | sae | none (default sae-mixed)\n"
		"  --ubus-user <user>    Default OpenWrt/QWRT ubus username (default root)\n"
		"  --ubus-pass <pass>    Default OpenWrt/QWRT ubus password\n"
		"  --udp-port <port>     Optional UDP fallback port (0=disabled, e.g. 19051)\n"
		"  --dump-modules        Print loaded modules & profiles JSON and exit\n",
		prog, ZMESH_DEFAULT_SOCK_PATH, ZMESH_DEFAULT_MOD_DIR,
		ZMESH_DEFAULT_PROFILE_DIR, ZMESH_DEFAULT_HOOK_DIR);
}

int main(int argc, char **argv)
{
	struct zmeshd_state *st;
	int i, lfd;
	bool dump_only = false;
	uint16_t extra_ets[16];
	size_t extra_cnt;

	st = calloc(1U, sizeof(*st));
	if (!st)
		return 1;

	zmeshd_ir_init(&st->ir);
	(void)snprintf(st->sock_path, sizeof(st->sock_path), "%s", ZMESH_DEFAULT_SOCK_PATH);
	(void)snprintf(st->conf_path, sizeof(st->conf_path), "%s", ZMESH_DEFAULT_CONF_PATH);
	(void)snprintf(st->mod_dir, sizeof(st->mod_dir), "%s", ZMESH_DEFAULT_MOD_DIR);
	(void)snprintf(st->profile_dir, sizeof(st->profile_dir), "%s", ZMESH_DEFAULT_PROFILE_DIR);
	(void)snprintf(st->hook_dir, sizeof(st->hook_dir), "%s", ZMESH_DEFAULT_HOOK_DIR);
	(void)snprintf(st->bridge, sizeof(st->bridge), "br-lan");
	(void)snprintf(st->default_user, sizeof(st->default_user), "root");
	st->role = ZMESH_ROLE_CONTROLLER;
	st->boot_ms = zmesh_mono_ms();
	(void)snprintf(st->intent.ssid, sizeof(st->intent.ssid), "ZMesh");
	st->intent.akm_mask = parse_encryption_akm("sae-mixed");
	st->intent.channel_2g = 6U;
	st->intent.channel_5g = 36U;
	st->intent.band_steering = true;
	st->intent.roam_11k = true;
	st->intent.roam_11v = true;

	for (i = 1; i < argc; ++i) {
		if (strcmp(argv[i], "--sock") == 0 && i + 1 < argc)
			(void)snprintf(st->sock_path, sizeof(st->sock_path), "%s", argv[++i]);
		else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc)
			(void)snprintf(st->conf_path, sizeof(st->conf_path), "%s", argv[++i]);
		else if (strcmp(argv[i], "--mod-dir") == 0 && i + 1 < argc)
			(void)snprintf(st->mod_dir, sizeof(st->mod_dir), "%s", argv[++i]);
		else if (strcmp(argv[i], "--profile-dir") == 0 && i + 1 < argc)
			(void)snprintf(st->profile_dir, sizeof(st->profile_dir), "%s", argv[++i]);
		else if (strcmp(argv[i], "--hook-dir") == 0 && i + 1 < argc)
			(void)snprintf(st->hook_dir, sizeof(st->hook_dir), "%s", argv[++i]);
		else if (strcmp(argv[i], "--bridge") == 0 && i + 1 < argc)
			(void)snprintf(st->bridge, sizeof(st->bridge), "%s", argv[++i]);
		else if (strcmp(argv[i], "--ssid") == 0 && i + 1 < argc)
			(void)snprintf(st->intent.ssid, sizeof(st->intent.ssid), "%s", argv[++i]);
		else if (strcmp(argv[i], "--psk") == 0 && i + 1 < argc)
			(void)snprintf(st->intent.passphrase, sizeof(st->intent.passphrase), "%s", argv[++i]);
		else if (strcmp(argv[i], "--encryption") == 0 && i + 1 < argc)
			st->intent.akm_mask = parse_encryption_akm(argv[++i]);
		else if (strcmp(argv[i], "--ubus-user") == 0 && i + 1 < argc)
			(void)snprintf(st->default_user, sizeof(st->default_user), "%s", argv[++i]);
		else if (strcmp(argv[i], "--ubus-pass") == 0 && i + 1 < argc)
			(void)snprintf(st->default_pass, sizeof(st->default_pass), "%s", argv[++i]);
		else if (strcmp(argv[i], "--udp-port") == 0 && i + 1 < argc)
			st->udp_port = (uint16_t)atoi(argv[++i]);
		else if (strcmp(argv[i], "--role") == 0 && i + 1 < argc) {
			const char *r = argv[++i];
			if (strcmp(r, "agent") == 0)
				st->role = ZMESH_ROLE_AGENT;
			else if (strcmp(r, "auto") == 0)
				st->role = ZMESH_ROLE_AUTO;
			else
				st->role = ZMESH_ROLE_CONTROLLER;
		} else if (strcmp(argv[i], "--dump-modules") == 0)
			dump_only = true;
		else {
			print_usage(argv[0]);
			zmesh_wipe_secret(st->default_pass, sizeof(st->default_pass));
			zmesh_wipe_secret(st->creds, sizeof(st->creds));
			zmeshd_ir_destroy(&st->ir);
			free(st);
			return 2;
		}
	}

	/* Load hybrid modules (builtin + dynamic .so + declarative JSON profiles) */
	zmeshd_ir_register_builtins(&st->ir);
	(void)zmeshd_ir_scan_module_dir(&st->ir, st->mod_dir);
	(void)zmeshd_ir_scan_profile_dir(&st->ir, st->profile_dir);

	if (dump_only) {
		char *buf = malloc(32768U);
		if (buf) {
			(void)zmeshd_ir_dump_json(&st->ir, buf, 32768U);
			printf("%s\n", buf);
			free(buf);
		}
		zmeshd_ir_destroy(&st->ir);
		free(st);
		return 0;
	}

	extra_cnt = zmeshd_ir_collect_ethertypes(&st->ir, extra_ets, 16U);
	zmeshd_net_init(&st->net, st->bridge, st->udp_port);
	(void)zmeshd_net_open(&st->net, extra_ets, extra_cnt);

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	signal(SIGPIPE, SIG_IGN);

	lfd = open_ipc_socket(st->sock_path);
	if (lfd < 0) {
		fprintf(stderr, "zmeshd: failed to bind %s: %s\n", st->sock_path, strerror(errno));
		zmeshd_net_close(&st->net);
		zmeshd_ir_destroy(&st->ir);
		free(st);
		return 1;
	}

	if (st->role != ZMESH_ROLE_AGENT &&
	    (st->intent.passphrase[0] != '\0' || strcmp(st->intent.ssid, "ZMesh") != 0))
		(void)broadcast_autocfg_renew(st);

	while (!g_stop) {
		struct pollfd pfds[3];
		nfds_t nfds = 0U;
		int idx_ipc = -1, idx_l2 = -1, idx_udp = -1;
		uint64_t now;

		idx_ipc = (int)nfds;
		pfds[nfds].fd = lfd;
		pfds[nfds].events = POLLIN;
		pfds[nfds].revents = 0;
		nfds++;

		if (st->net.l2_active && st->net.l2_fd >= 0) {
			idx_l2 = (int)nfds;
			pfds[nfds].fd = st->net.l2_fd;
			pfds[nfds].events = POLLIN;
			pfds[nfds].revents = 0;
			nfds++;
		}
		if (st->net.udp_active && st->net.udp_fd >= 0) {
			idx_udp = (int)nfds;
			pfds[nfds].fd = st->net.udp_fd;
			pfds[nfds].events = POLLIN;
			pfds[nfds].revents = 0;
			nfds++;
		}

		if (poll(pfds, nfds, 500) > 0) {
			if (idx_ipc >= 0 && (pfds[idx_ipc].revents & POLLIN)) {
				int cfd = accept(lfd, NULL, NULL);
				if (cfd >= 0) {
					serve_client(st, cfd);
					(void)close(cfd);
				}
			}
			if (idx_l2 >= 0 && (pfds[idx_l2].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL))) {
				if (pfds[idx_l2].revents & POLLIN) {
					uint8_t src[6], dst[6], payload[1536];
					uint16_t et = 0U;
					ssize_t rlen = zmeshd_net_recv_l2(&st->net, src, dst, &et,
									  payload, sizeof(payload));
					if (rlen > 0 && memcmp(src, st->net.local_mac, 6U) != 0)
						(void)process_rx_cmdu(st, src, dst, et, payload, (size_t)rlen, NULL);
				}
				if (pfds[idx_l2].revents & (POLLERR | POLLHUP | POLLNVAL)) {
					int serr = 0;
					socklen_t slen = sizeof(serr);
					(void)getsockopt(st->net.l2_fd, SOL_SOCKET, SO_ERROR, &serr, &slen);
					if (pfds[idx_l2].revents & (POLLHUP | POLLNVAL) ||
					    serr == ENETDOWN || serr == ENXIO || serr == ENODEV) {
						zmeshd_net_close(&st->net);
						zmeshd_net_init(&st->net, st->bridge, st->udp_port);
						(void)zmeshd_net_open(&st->net, extra_ets, extra_cnt);
					}
					(void)poll(NULL, 0, 100);
				}
			}
			if (idx_udp >= 0 && (pfds[idx_udp].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL))) {
				if (pfds[idx_udp].revents & POLLIN) {
					uint8_t src_al[6], cmdu[1536];
					ssize_t clen = zmeshd_net_recv_udp(&st->net, src_al, cmdu, sizeof(cmdu));
					if (clen > 0 && memcmp(src_al, st->net.local_mac, 6U) != 0)
						(void)process_rx_cmdu(st, src_al, st->net.local_mac,
								      ZMESH_ETH_P_1905, cmdu, (size_t)clen, NULL);
				}
				if (pfds[idx_udp].revents & (POLLERR | POLLHUP | POLLNVAL)) {
					int serr = 0;
					socklen_t slen = sizeof(serr);
					(void)getsockopt(st->net.udp_fd, SOL_SOCKET, SO_ERROR, &serr, &slen);
					(void)poll(NULL, 0, 100);
				}
			}
		}

		now = zmesh_mono_ms();
		if (now - st->last_tick_ms >= ZMESH_TICK_INTERVAL_MS) {
			struct zmesh_mod_host_api host;
			build_host_api(st, &host);
			zmeshd_ir_dispatch_tick(&st->ir, &host, st->nodes, st->node_count);
			st->last_tick_ms = now;
		}
		if (st->net.l2_active && now - st->last_beacon_ms >= ZMESH_BEACON_INTERVAL_MS) {
			send_periodic_discovery(st);
			st->last_beacon_ms = now;
		}
		if (st->net.l2_active && st->role == ZMESH_ROLE_CONTROLLER &&
		    now - st->last_topo_query_ms >= ZMESH_TOPO_QUERY_INTERVAL_MS) {
			size_t ni;
			for (ni = 0U; ni < st->node_count; ++ni) {
				if (st->nodes[ni].online)
					send_topo_query_to(st, st->nodes[ni].al_mac);
			}
			st->last_topo_query_ms = now;
		}
		age_nodes(st, now);
	}

	(void)close(lfd);
	(void)unlink(st->sock_path);
	zmeshd_net_close(&st->net);
	zmesh_wsc_session_clear(&st->wsc_sess);
	zmesh_wipe_secret(st->default_pass, sizeof(st->default_pass));
	zmesh_wipe_secret(st->creds, sizeof(st->creds));
	zmeshd_ir_destroy(&st->ir);
	free(st);
	return 0;
}
