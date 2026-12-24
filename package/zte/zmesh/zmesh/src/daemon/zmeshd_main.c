/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmeshd_main.c — ZMesh Controller Resident Daemon (Pure POSIX C11)
 *
 * Strict architectural boundary:
 *  - Zero vendor protocol code or OUI hardcoding (delegated strictly to zmeshd-ir)
 *  - Zero external shared library dependencies (libubus / libjson-c / libopenssl)
 *  - Linux AF_PACKET + BPF L2 1905.1 I/O + L0 NETLINK_ROUTE reactive roam datapath
 *  - Automatic 1905.1 Topology Discovery / AP-Autoconfig / WSC M1->M2 Registrar
 *  - Platform-neutral Unix Domain Socket JSON-RPC 2.0 + non-blocking roam.d hooks
 *  - All functions strictly <= 1536 B stack frame on AArch64 GCC 14.3.0 -Os
 */
#include "zmesh_1905.h"
#include "zmeshd_datapath.h"
#include "zmeshd_ipc.h"
#include "zmeshd_ir.h"
#include "zmeshd_local_hapd.h"
#include "zmeshd_net.h"
#include "zmeshd_roam.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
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

#if defined(__GNUC__) || defined(__clang__)
#define ZMESH_NOINLINE __attribute__((noinline))
#else
#define ZMESH_NOINLINE
#endif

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
#define ZMESH_UNBIND_HOLD_MS         3600000ULL
#define ZMESHD_CONF_MAX              262144U
#define ZMESH_MAX_HOOK_PROCS         4U
#define ZMESH_NR_DEBOUNCE_MS         3000ULL
/* Unicast Renews to a node that has not fetched the Wi-Fi profile (renew_tick) */
#define ZMESH_RENEW_TRIES_EXT        10U  /* zmesh-agent */
#define ZMESH_RENEW_TRIES_STD        3U   /* any other 1905 agent */
#define ZMESH_RENEW_WAIT_MS          10000U
#define ZMESH_RENEW_HEARD_MS         (ZMESH_TOPO_QUERY_INTERVAL_MS + 5000ULL)
#define ZMESH_RENEW_2G               0x01U  /* as WSC RF Bands */
#define ZMESH_RENEW_5G               0x02U
#define ZMESH_RENEW_BANDS            (ZMESH_RENEW_2G | ZMESH_RENEW_5G)

typedef enum {
	ZMESH_11R_OFF  = 0,
	ZMESH_11R_ON   = 1,
	ZMESH_11R_AUTO = 2
} zmesh_11r_mode_t;

struct zmeshd_roam_cfg {
	bool             smart_connect;
	bool             mlo_enable;
	bool             band_steering;
	bool             roam_11k;
	bool             roam_11v;
	zmesh_11r_mode_t roam_11r_mode;
	uint16_t         mobility_domain;
	bool             ft_over_ds;
	int8_t           roam_rssi_2g;
	int8_t           roam_rssi_5g;
	int8_t           roam_rssi_threshold;
	int8_t           roam_hysteresis;
	uint16_t         roam_cooldown_sec;
	bool             roam_auto_steer;
	bool             roam_force;
	bool             fast_roam_offload;
};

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

/* Has the node fetched the current Wi-Fi profile? See renew_tick(). */
struct zmesh_node_renew {
	uint8_t  bands;     /* ZMESH_RENEW_BANDS it got an M2 for since the profile was loaded */
	bool     all_bss;   /* stock ZTE: with zte_acd its M2s carry Guest and IoT too */
	bool     bh;        /* its M2s carry the wireless backhaul settings */
	bool     online;    /* as of the last tick */
	uint8_t  tries;     /* unicast Renews since the profile was loaded */
	uint64_t next_ms;
};

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_reload = 0;

struct zmeshd_state {
	struct zmeshd_ir_ctx       ir;
	struct zmeshd_net          net;
	struct zmeshd_datapath     dp;
	struct zmeshd_local_hapd   local_hapd;
	struct zmeshd_roam_engine  roam;
	struct zmeshd_roam_cfg     roam_cfg;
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
	bool                       cli_psk_set;
	bool                       cli_ubus_pass_set;
	bool                       wps_gate;
	char                       trusted_ports[8][16];
	size_t                     trusted_port_count;
	uint8_t                    enrolled[ZMESH_MAX_NODES][6];
	size_t                     enrolled_count;
	char                       enroll_path[160];
	uint8_t                    wsc_deny_macs[4][6];
	uint64_t                   wsc_deny_ts[4];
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
	uint8_t                    tx_frag_buf[4096];
	uint8_t                    topo_resp_tlvs[4096];
	struct zmesh_nr_entry_ir   nr_scratch[ZMESH_MAX_NR_ENTRIES];
	uint32_t                   last_topo_nr_sig;
	uint64_t                   nr_dirty_since_ms;
	bool                       nr_sync_pending;
	bool                       effective_11r;
	bool                       has_hetero_11r;
	bool                       boot_had_hetero;
	bool                       ft_state_inited;
	bool                       allow_local_wifi_exec;
	bool                       ft_files_persisted;
	bool                       last_persisted_11r;
	bool                       last_persisted_hetero;
	uint16_t                   last_persisted_mdid;
	char                       ft_block_reason[64];
	char                       last_persisted_reason[64];
	char                       ft_runtime_path[160];
	char                       cluster_state_path[160];
	int8_t                     node_ft_pushed[ZMESH_MAX_NODES];
	uint16_t                   node_ft_mdid[ZMESH_MAX_NODES];
	struct zmesh_node_renew    node_renew[ZMESH_MAX_NODES]; /* parallel to nodes[] */
	uint32_t                   profile_crc; /* names and keys node_renew[] is about */
	uint32_t                   profile_crc_all; /* the same with what zte_acd adds */
	uint32_t                   profile_crc_bh; /* wireless backhaul settings */
	uint64_t                   ft_transitions;
	uint64_t                   last_hapd_poll_ms;
	uint64_t                   nr_sync_pushes;
	struct zmesh_node_ir       nodes[ZMESH_MAX_NODES];
	struct zmesh_remote_sta    node_clients[ZMESH_MAX_NODES][ZMESH_MAX_REMOTE_CLIENTS];
	uint8_t                    node_client_cnt[ZMESH_MAX_NODES];
	size_t                     node_count;
	struct zmesh_intent_ir     intent;

	/*
	 * Fronthaul handed to agents: per-band BSS list in M2 TLV order and
	 * the primary BSS policy, read by OEM modules through the host API.
	 * fh.band[] is rebuilt from intent + fh_cfg by fronthaul_rebuild().
	 */
	struct zmesh_host_fronthaul fh;
	struct {
		char                   essid_suffix[17]; /* split-band 5G default suffix */
		struct zmesh_host_bss  guest;    /* ssid[0] == 0: off */
		struct zmesh_host_bss  iot;      /* ssid[0] == 0: off */
		bool                   hidden;
		uint8_t                acl_policy;
		/*
		 * zte_acd (default off): stock ZTE agents get the multi-BSS M2
		 * with their own M1 Manufacturer, which starts their ACD
		 * vendor queries, and answers to those. Off: neither, every
		 * agent gets the single-TLV M2 and ACD queries are ignored.
		 */
		bool                   zte_acd;
	} fh_cfg;
	uint8_t                    m2_tlv_buf[2560];
	struct zmesh_intent_ir     m2_intents[ZMESH_HOST_BSS_MAX];

	/* Async roam.d child PID slots (WNOHANG reaped, capped at 4) */
	pid_t                      hook_pids[ZMESH_MAX_HOOK_PROCS];
	uint64_t                   hook_drops;

	/* Off-stack scratch buffers keeping all functions <= 1536 B stack frame */
	uint8_t                    rx_pkt_buf[1600];
	struct zmesh_tlv_index     rx_tlvs;
	struct zmesh_ir_event      rx_ev;
	struct zmesh_node_ir       rx_wnode;
	struct zmesh_tx_frame      rpc_tx;
	char                       rpc_hex_buf[3200];

	uint64_t                   rpc_count;
	uint64_t                   roam_events;
	uint64_t                   roam_hooks_ran;
	char                       last_roam_mac[20];
	uint64_t                   last_roam_ms;
	uint64_t                   wsc_handshakes;
	uint64_t                   sync_count;
	/* For modules (host API): runtime dir, reload count, unit state */
	char                       run_dir[160];
	uint32_t                   conf_gen;
	bool                       fttr_master;
	/*
	 * Mesh off, zmeshd runs only for modules that manage devices on their
	 * own sockets (--mgmt-only): no 1905 L2/UDP, no datapath, no local
	 * hostapd, no Renew; IPC and module poll entries only.
	 */
	bool                       mgmt_only;
	struct zmesh_wsc_backhaul  bh;	/* for the slaves, present: not wired only */
};

static void on_signal(int sig)
{
	if (sig == SIGHUP)
		g_reload = 1;
	else if (sig == SIGCHLD)
		(void)0; /* Interrupt poll() so main loop reaps exited children immediately */
	else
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
		return 0x03U;
	if (strcasecmp(enc, "sae") == 0 || strcasecmp(enc, "wpa3") == 0)
		return 0x02U;
	if (strcasecmp(enc, "none") == 0 || strcasecmp(enc, "open") == 0)
		return 0x04U;
	if (strcasecmp(enc, "psk2") == 0 || strncasecmp(enc, "psk2+", 5U) == 0 ||
	    strcasecmp(enc, "psk-mixed") == 0 || strcasecmp(enc, "wpa2") == 0)
		return 0x01U;
	return 0x03U;
}

static void init_default_roam_cfg(struct zmeshd_roam_cfg *rc)
{
	memset(rc, 0, sizeof(*rc));
	rc->smart_connect       = true;
	rc->mlo_enable          = true;
	rc->band_steering       = true;
	rc->roam_11k            = true;
	rc->roam_11v            = true;
	rc->roam_11r_mode       = ZMESH_11R_AUTO;
	rc->mobility_domain     = 0x5A4DU;
	rc->ft_over_ds          = false;
	rc->roam_rssi_2g        = -78;
	rc->roam_rssi_5g        = -74;
	rc->roam_rssi_threshold = -74;
	rc->roam_hysteresis     = 8;
	rc->roam_cooldown_sec   = 45U;
	rc->roam_auto_steer     = true;
	rc->roam_force          = false;
	rc->fast_roam_offload   = true;
}

static void fh_bss_set(struct zmesh_host_bss *b, const char *ssid,
		       const char *pass, uint8_t akm, uint8_t kind)
{
	memset(b, 0, sizeof(*b));
	(void)snprintf(b->ssid, sizeof(b->ssid), "%.32s", ssid ? ssid : "");
	/* An open BSS holds no key: split-band 5G could inherit the 2.4G one */
	if (pass && (akm & ZMESH_AKM_OPEN) == 0U)
		(void)snprintf(b->passphrase, sizeof(b->passphrase), "%.64s", pass);
	b->akm_mask = akm;
	b->kind = kind;
}

/*
 * Rebuild the per-band BSS lists from the intent and the fronthaul config,
 * in the layout sync-local-wifi.uc gives the local radios: primary on every
 * band; with dual-band unification off (intent.split_band) 5G takes
 * ssid_5g / passphrase_5g / encryption_5g, falling back to ssid + suffix,
 * the 2.4G key and encryption, and 6G takes the 5gh values, falling back
 * to the 5G ones and ssid + "-6G". Guest on 2.4G and 5G, IoT on 2.4G only.
 * Hidden and the MAC ACL apply to the primary BSS only.
 */
static void fh_primary_set(const struct zmeshd_state *st, unsigned int b,
			   struct zmesh_host_bss *p)
{
	const struct zmesh_intent_ir *in = &st->intent;
	const char *ssid = in->ssid, *pass = in->passphrase;
	uint8_t akm = in->akm_mask;
	char dflt[33];

	if (in->split_band && b >= 1U) {
		if (b == 2U && in->ssid_5gh[0])
			ssid = in->ssid_5gh;
		else if (in->ssid_5g[0])
			ssid = in->ssid_5g;
		else {
			const char *sfx = (b == 2U) ? "-6G" : st->fh_cfg.essid_suffix;

			(void)snprintf(dflt, sizeof(dflt), "%.*s%s",
				       (int)(32U - strlen(sfx)), in->ssid, sfx);
			ssid = dflt;
		}
		if (b == 2U && in->passphrase_5gh[0])
			pass = in->passphrase_5gh;
		else if (in->passphrase_5g[0])
			pass = in->passphrase_5g;
		if (b == 2U && in->akm_mask_5gh != 0U)
			akm = in->akm_mask_5gh;
		else if (in->akm_mask_5g != 0U)
			akm = in->akm_mask_5g;
	}
	fh_bss_set(p, ssid, pass, akm, ZMESH_HOST_BSS_PRIMARY);
}

static void fronthaul_rebuild(struct zmeshd_state *st)
{
	unsigned int b;

	for (b = 0U; b < ZMESH_HOST_BANDS; ++b) {
		struct zmesh_host_band *hb = &st->fh.band[b];
		struct zmesh_host_bss *p = &hb->bss[0];

		memset(hb, 0, sizeof(*hb));
		fh_primary_set(st, b, p);
		p->hidden = st->fh_cfg.hidden;
		p->acl_policy = (st->fh.acl_cnt > 0U) ? st->fh_cfg.acl_policy :
							 ZMESH_HOST_ACL_OFF;
		hb->bss_count = 1U;
		if (b <= 1U && st->fh_cfg.guest.ssid[0] != '\0')
			hb->bss[hb->bss_count++] = st->fh_cfg.guest;
		if (b == 0U && st->fh_cfg.iot.ssid[0] != '\0')
			hb->bss[hb->bss_count++] = st->fh_cfg.iot;
	}
}

static uint8_t extra_bss_akm(const char *key)
{
	/* sync-local-wifi.uc: psk2 with a key of 8+ chars, else open */
	return (key && strlen(key) >= 8U) ? ZMESH_AKM_PSK2 : ZMESH_AKM_OPEN;
}

/*
 * Fronthaul keys of zmeshd.json. zmeshd.init always writes them, so a
 * reload clears what was removed from UCI.
 */
static void load_fronthaul_config(struct zmeshd_state *st, const char *buf)
{
	char s[80], k[80];
	int iv = 0;
	bool bv = false;
	const char *am;

	memset(&st->fh_cfg, 0, sizeof(st->fh_cfg));
	if (!json_get_str(buf, "essid_suffix", s, sizeof(s)))
		s[0] = '\0';
	(void)snprintf(st->fh_cfg.essid_suffix, sizeof(st->fh_cfg.essid_suffix), "%.16s",
		       s[0] ? s : "-5G");
	if (json_get_str(buf, "guest_ssid", s, sizeof(s)) && s[0]) {
		if (!json_get_str(buf, "guest_key", k, sizeof(k)))
			k[0] = '\0';
		fh_bss_set(&st->fh_cfg.guest, s, k, extra_bss_akm(k), ZMESH_HOST_BSS_GUEST);
	}
	if (json_get_str(buf, "iot_ssid", s, sizeof(s)) && s[0]) {
		if (!json_get_str(buf, "iot_key", k, sizeof(k)))
			k[0] = '\0';
		fh_bss_set(&st->fh_cfg.iot, s, k, extra_bss_akm(k), ZMESH_HOST_BSS_IOT);
	}
	if (json_get_bool(buf, "hidden", &bv))
		st->fh_cfg.hidden = bv;
	st->fh.wifi5_compat = (json_get_bool(buf, "wifi5_compat", &bv) && bv);
	st->fh_cfg.zte_acd = (json_get_bool(buf, "zte_acd", &bv) && bv);
	st->fh.beacon_int_ms = 100U;
	if (json_get_int(buf, "beacon_interval", &iv) && iv >= 20 && iv <= 1000)
		st->fh.beacon_int_ms = (uint16_t)iv;
	st->fh_cfg.acl_policy = ZMESH_HOST_ACL_OFF;
	if (json_get_str(buf, "acl_mode", s, sizeof(s))) {
		if (strcmp(s, "allow") == 0)
			st->fh_cfg.acl_policy = ZMESH_HOST_ACL_ALLOW;
		else if (strcmp(s, "deny") == 0)
			st->fh_cfg.acl_policy = ZMESH_HOST_ACL_DENY;
	}

	st->fh.acl_cnt = 0U;
	st->fh.acl_cfg_cnt = 0U;
	am = json_find_key_val(buf, "acl_macs");
	if (am && *am == '[') {
		const char *q = am + 1;
		unsigned int bad = 0U;

		for (;;) {
			const char *qs, *qe;
			uint8_t mac[6];
			char ms[24];
			size_t len;

			while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r' || *q == ',')
				q++;
			if (*q != '"')
				break;
			qs = q + 1;
			qe = strchr(qs, '"');
			if (!qe)
				break;
			len = (size_t)(qe - qs);
			q = qe + 1;
			if (len >= sizeof(ms)) {
				bad++;
				continue;
			}
			memcpy(ms, qs, len);
			ms[len] = '\0';
			if (!zmesh_parse_mac(ms, mac)) {
				bad++;
				continue;
			}
			if (st->fh.acl_cfg_cnt < 0xFFFFU)
				st->fh.acl_cfg_cnt++;
			if (st->fh.acl_cnt < ZMESH_HOST_ACL_MAX)
				memcpy(st->fh.acl_macs[st->fh.acl_cnt++], mac, 6U);
		}
		if (bad)
			fprintf(stderr, "zmeshd: acl_macs: %u entries are not MAC addresses, ignored\n",
				bad);
		if (st->fh.acl_cfg_cnt > st->fh.acl_cnt)
			fprintf(stderr,
				"zmeshd: acl_macs: %u entries configured, only the first %u are "
				"mirrored to agents (limit %u)\n",
				(unsigned)st->fh.acl_cfg_cnt, (unsigned)st->fh.acl_cnt,
				(unsigned)ZMESH_HOST_ACL_MAX);
	}
	zmesh_wipe_secret(k, sizeof(k));
	fronthaul_rebuild(st);
}

ZMESH_NOINLINE
static bool load_json_config(struct zmeshd_state *st, const char *conf_path)
{
	FILE *fp;
	char *buf;
	size_t n, buf_sz;
	long fsz;
	char s[160];
	int iv = 0;
	bool bv = false;

	if (!st || !conf_path || !conf_path[0])
		return false;
	fp = fopen(conf_path, "rb");
	if (!fp)
		return false;
	/*
	 * Read the whole file: a fixed window would silently drop every key
	 * past it once a long ACL list is in the file.
	 */
	if (fseek(fp, 0L, SEEK_END) != 0 || (fsz = ftell(fp)) < 0L ||
	    fseek(fp, 0L, SEEK_SET) != 0) {
		(void)fclose(fp);
		return false;
	}
	if ((unsigned long)fsz > ZMESHD_CONF_MAX) {
		fprintf(stderr, "zmeshd: %s is %ld bytes, over the %u byte limit; not loaded\n",
			conf_path, fsz, (unsigned)ZMESHD_CONF_MAX);
		(void)fclose(fp);
		return false;
	}
	buf_sz = (size_t)fsz + 1U;
	buf = (char *)malloc(buf_sz);
	if (!buf) {
		(void)fclose(fp);
		return false;
	}
	n = fread(buf, 1U, buf_sz - 1U, fp);
	(void)fclose(fp);
	buf[n] = '\0';

	if (json_get_str(buf, "role", s, sizeof(s)) && s[0]) {
		if (strcmp(s, "agent") == 0)
			st->role = ZMESH_ROLE_AGENT;
		else if (strcmp(s, "auto") == 0)
			st->role = ZMESH_ROLE_AUTO;
		else
			st->role = ZMESH_ROLE_CONTROLLER;
	}
	if (json_get_str(buf, "bridge", s, sizeof(s)) && s[0])
		(void)snprintf(st->bridge, sizeof(st->bridge), "%.31s", s);
	if (json_get_str(buf, "ssid", s, sizeof(s)) && s[0])
		(void)snprintf(st->intent.ssid, sizeof(st->intent.ssid), "%.32s", s);
	if (!st->cli_psk_set && json_get_str(buf, "passphrase", s, sizeof(s)))
		(void)snprintf(st->intent.passphrase, sizeof(st->intent.passphrase), "%.64s", s);
	if (json_get_str(buf, "encryption", s, sizeof(s)) && s[0])
		st->intent.akm_mask = parse_encryption_akm(s);
	if (json_get_str(buf, "ssid_5g", s, sizeof(s)))
		(void)snprintf(st->intent.ssid_5g, sizeof(st->intent.ssid_5g), "%.32s", s);
	if (json_get_str(buf, "passphrase_5g", s, sizeof(s)))
		(void)snprintf(st->intent.passphrase_5g, sizeof(st->intent.passphrase_5g), "%.64s", s);
	if (json_get_str(buf, "encryption_5g", s, sizeof(s)))
		st->intent.akm_mask_5g = s[0] ? parse_encryption_akm(s) : 0U;
	if (json_get_str(buf, "ssid_5gh", s, sizeof(s)))
		(void)snprintf(st->intent.ssid_5gh, sizeof(st->intent.ssid_5gh), "%.32s", s);
	if (json_get_str(buf, "passphrase_5gh", s, sizeof(s)))
		(void)snprintf(st->intent.passphrase_5gh, sizeof(st->intent.passphrase_5gh), "%.64s", s);
	if (json_get_str(buf, "encryption_5gh", s, sizeof(s)))
		st->intent.akm_mask_5gh = s[0] ? parse_encryption_akm(s) : 0U;
	if (!st->cli_ubus_pass_set && json_get_str(buf, "ubus_pass", s, sizeof(s)))
		(void)snprintf(st->default_pass, sizeof(st->default_pass), "%.64s", s);
	if (json_get_str(buf, "mod_dir", s, sizeof(s)) && s[0])
		(void)snprintf(st->mod_dir, sizeof(st->mod_dir), "%.159s", s);
	if (json_get_str(buf, "profile_dir", s, sizeof(s)) && s[0])
		(void)snprintf(st->profile_dir, sizeof(st->profile_dir), "%.159s", s);
	if (json_get_str(buf, "hook_dir", s, sizeof(s)) && s[0])
		(void)snprintf(st->hook_dir, sizeof(st->hook_dir), "%.159s", s);

	if (json_get_bool(buf, "fttr_master", &bv))
		st->fttr_master = bv;
	if (json_get_bool(buf, "mgmt_only", &bv) && bv)
		st->mgmt_only = true;
	if (json_get_bool(buf, "smart_connect", &bv)) {
		st->roam_cfg.smart_connect = bv;
		st->intent.split_band = !bv;
	}
	if (json_get_bool(buf, "mlo_enable", &bv))
		st->roam_cfg.mlo_enable = bv;
	if (json_get_bool(buf, "band_steering", &bv)) {
		st->roam_cfg.band_steering = bv;
		st->intent.band_steering = bv;
	}
	if (json_get_bool(buf, "roam_11k", &bv)) {
		st->roam_cfg.roam_11k = bv;
		st->intent.roam_11k = bv;
	}
	if (json_get_bool(buf, "roam_11v", &bv)) {
		st->roam_cfg.roam_11v = bv;
		st->intent.roam_11v = bv;
	}
	if (json_get_str(buf, "roam_11r", s, sizeof(s)) && s[0]) {
		if (strcasecmp(s, "auto") == 0)
			st->roam_cfg.roam_11r_mode = ZMESH_11R_AUTO;
		else if (strcmp(s, "1") == 0 || strcasecmp(s, "true") == 0 || strcasecmp(s, "on") == 0)
			st->roam_cfg.roam_11r_mode = ZMESH_11R_ON;
		else
			st->roam_cfg.roam_11r_mode = ZMESH_11R_OFF;
	} else if (json_get_bool(buf, "roam_11r", &bv)) {
		st->roam_cfg.roam_11r_mode = bv ? ZMESH_11R_ON : ZMESH_11R_OFF;
	}
	st->intent.roam_11r = (st->roam_cfg.roam_11r_mode == ZMESH_11R_ON);

	if (json_get_str(buf, "mobility_domain", s, sizeof(s)) && s[0]) {
		unsigned long md = strtoul(s, NULL, 16);
		if (md > 0UL && md <= 0xFFFFUL)
			st->roam_cfg.mobility_domain = (uint16_t)md;
	}
	if (json_get_bool(buf, "ft_over_ds", &bv))
		st->roam_cfg.ft_over_ds = bv;
	if (json_get_int(buf, "roam_rssi_2g", &iv) && iv >= -100 && iv <= -30)
		st->roam_cfg.roam_rssi_2g = (int8_t)iv;
	if (json_get_int(buf, "roam_rssi_5g", &iv) && iv >= -100 && iv <= -30)
		st->roam_cfg.roam_rssi_5g = (int8_t)iv;
	if (json_get_int(buf, "roam_rssi_threshold", &iv) && iv >= -100 && iv <= -30)
		st->roam_cfg.roam_rssi_threshold = (int8_t)iv;
	if (json_get_int(buf, "roam_hysteresis", &iv) && iv >= 2 && iv <= 25)
		st->roam_cfg.roam_hysteresis = (int8_t)iv;
	if (json_get_int(buf, "roam_cooldown", &iv) && iv >= 5 && iv <= 3600)
		st->roam_cfg.roam_cooldown_sec = (uint16_t)iv;
	if (json_get_bool(buf, "roam_auto_steer", &bv))
		st->roam_cfg.roam_auto_steer = bv;
	if (json_get_bool(buf, "roam_force", &bv))
		st->roam_cfg.roam_force = bv;
	if (json_get_bool(buf, "fast_roam_offload", &bv))
		st->roam_cfg.fast_roam_offload = bv;
	if (json_get_bool(buf, "wps_gate_1905", &bv))
		st->wps_gate = bv;
	{
		const char *tp = strstr(buf, "\"trusted_ports\"");
		if (tp) {
			const char *lb = strchr(tp + 15, '[');
			const char *rb = lb ? strchr(lb, ']') : NULL;
			st->trusted_port_count = 0U;
			if (lb && rb) {
				const char *q = lb + 1;
				while (q < rb && st->trusted_port_count < 8U) {
					const char *qs = strchr(q, '"');
					const char *qe;
					size_t len;
					if (!qs || qs >= rb)
						break;
					qs++;
					qe = strchr(qs, '"');
					if (!qe || qe >= rb)
						break;
					len = (size_t)(qe - qs);
					if (len > 0U && len < sizeof(st->trusted_ports[0])) {
						memcpy(st->trusted_ports[st->trusted_port_count], qs, len);
						st->trusted_ports[st->trusted_port_count][len] = '\0';
						st->trusted_port_count++;
					}
					q = qe + 1;
				}
			}
		}
	}

	memset(&st->bh, 0, sizeof(st->bh));
	if (json_get_str(buf, "backhaul_policy", s, sizeof(s)))
		st->bh.mode = strcmp(s, "auto") == 0 ? ZMESH_BH_MODE_AUTO :
			      strcmp(s, "wireless") == 0 ? ZMESH_BH_MODE_WIRELESS :
			      ZMESH_BH_MODE_WIRED;
	if (json_get_int(buf, "backhaul_channel", &iv) && iv > 0 && iv <= 255)
		st->bh.channel = (uint8_t)iv;
	if (json_get_str(buf, "mesh_id", s, sizeof(s)))
		(void)snprintf(st->bh.mesh_id, sizeof(st->bh.mesh_id), "%.32s", s);
	if (json_get_str(buf, "mesh_key", s, sizeof(s)))
		(void)snprintf(st->bh.key, sizeof(st->bh.key), "%.63s", s);
	st->bh.present = st->bh.mode != ZMESH_BH_MODE_WIRED &&
			 zmesh_bh_channel_ok(st->bh.channel) && st->bh.mesh_id[0] &&
			 strlen(st->bh.key) >= 8U;
	if (st->bh.mode != ZMESH_BH_MODE_WIRED && !st->bh.present)
		fprintf(stderr, "zmeshd: wireless backhaul not usable: channel %u has to be 36-48 or 149-165, the key 8 characters or longer\n",
			(unsigned)st->bh.channel);
	if (!st->bh.present)
		zmesh_wipe_secret(&st->bh, sizeof(st->bh));

	load_fronthaul_config(st, buf);

	st->dp.fast_offload = st->roam_cfg.fast_roam_offload;
	zmesh_wipe_secret(s, sizeof(s));
	zmesh_wipe_secret(buf, buf_sz);
	free(buf);
	return true;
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
	    /* zte_oem 1905 frames: protocol version, not the device model */
	    strncmp(m, "ZTE-OEM-v", 9U) == 0 ||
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

/*
 * Forget what FT state node idx was last sent. zmeshd_reconcile_ft_state()
 * only sends FT_CONFIG when the wanted state differs from this cache, so it
 * must be cleared whenever the node may have lost the FT settings: a WSC M2
 * (an agent that reboots or re-enrols applies the M2 with 11r off, as M2 has
 * no 11r attribute), an agent dropping offline, or a fresh slot.
 */
static void ft_push_forget(struct zmeshd_state *st, size_t idx)
{
	if (!st || idx >= ZMESH_MAX_NODES)
		return;
	st->node_ft_pushed[idx] = -1;
	st->node_ft_mdid[idx]   = 0U;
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
		/* Global fallback must never trigger unsolicited passive-LLDP ubus logins. */
		out->has_explicit = false;
		return true;
	}
	return false;
}

static int proto_specificity_tier(const struct zmeshd_ir_ctx *ir, const char *proto_id)
{
	const struct zmeshd_ir_mod_entry *m;
	uint32_t caps;

	if (!ir || !proto_id || !proto_id[0])
		return -1;
	m = zmeshd_ir_find_module(ir, proto_id);
	if (!m || !m->desc)
		return 1;
	caps = m->desc->caps;
	if ((caps & ZMESH_MOD_CAP_ZMESH_EXT) != 0U)
		return 4;
	if ((caps & ZMESH_MOD_CAP_OEM_VENDOR) != 0U)
		return 3;
	if ((caps & ZMESH_MOD_CAP_OTA) != 0U)
		return 2;
	if ((caps & ZMESH_MOD_CAP_EASYMESH) != 0U)
		return 1;
	return 0;
}

static bool can_override_node_proto(const struct zmeshd_state *st,
				    const struct zmesh_node_ir *dst,
				    const char *new_proto)
{
	if (!new_proto || !new_proto[0])
		return false;
	if (!dst->proto_id[0] || strcmp(dst->proto_id, new_proto) == 0)
		return true;
	if (dst->encrypted_ready)
		return false;
	return proto_specificity_tier(&st->ir, new_proto) >=
	       proto_specificity_tier(&st->ir, dst->proto_id);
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
		if (can_override_node_proto(st, dst, in->proto_id))
			(void)snprintf(dst->proto_id, sizeof(dst->proto_id), "%s", in->proto_id);
		if (in->profile_id[0])
			(void)snprintf(dst->profile_id, sizeof(dst->profile_id), "%s", in->profile_id);
		if (in->rssi_offset_db != 0)
			dst->rssi_offset_db = in->rssi_offset_db;
		else if (dst->profile_id[0] && dst->rssi_offset_db == 0) {
			const struct zmesh_device_profile *pf =
				zmeshd_ir_find_profile(&st->ir, dst->profile_id);
			if (pf)
				dst->rssi_offset_db = pf->rssi_offset_db;
		}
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
		/* Only the node itself knows; other frames say wired */
		if (in->link_tier != 0U)
			dst->link_tier = in->link_tier;
		dst->backhaul = dst->link_tier != 0U ?
				(zmesh_backhaul_tier_t)(dst->link_tier - 1U) : in->backhaul;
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
					if (dr->band == 0U && dr->channel > 14U)
						dr->band = 1U;
					continue;
				}
				if (dr) {
					dr->present = true;
					if (sr->band != 0U || dr->channel <= 14U)
						dr->band = sr->band;
					if (!zmesh_mac_is_zero(sr->ruid))
						memcpy(dr->ruid, sr->ruid, 6U);
					if (!zmesh_mac_is_zero(sr->bssid)) {
						memcpy(dr->bssid, sr->bssid, 6U);
						if (sr->bssid_verified)
							dr->bssid_verified = true;
					}
					if (sr->channel > 0U)
						dr->channel = sr->channel;
					if (dr->band == 0U && dr->channel > 14U)
						dr->band = 1U;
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
	memset(&st->node_renew[st->node_count], 0, sizeof(st->node_renew[0]));
	ft_push_forget(st, st->node_count);
	if (is_new_out)
		*is_new_out = true;
	return (int)(st->node_count++);
}

/* ---- Non-blocking roam.d Hook Engine (FG-ZRM-01) ---- */

static void reap_roam_hooks(struct zmeshd_state *st)
{
	size_t i;
	int status = 0;
	pid_t r;

	if (!st)
		return;
	/* Reap all exited children (roam.d hooks and async sync-local-wifi) */
	while ((r = waitpid(-1, &status, WNOHANG)) > 0) {
		for (i = 0U; i < ZMESH_MAX_HOOK_PROCS; ++i) {
			if (st->hook_pids[i] == r)
				st->hook_pids[i] = 0;
		}
	}
	if (r < 0 && errno == ECHILD) {
		for (i = 0U; i < ZMESH_MAX_HOOK_PROCS; ++i)
			st->hook_pids[i] = 0;
	}
}

ZMESH_NOINLINE
static int run_roam_hooks(struct zmeshd_state *st,
			  const char *sta_mac, const char *dst_bssid,
			  const char *old_ifname, const char *new_ifname)
{
	DIR *dir;
	struct dirent *de;
	int executed = 0;
	const char *dst_s = dst_bssid ? dst_bssid : "";
	const char *old_s = old_ifname ? old_ifname : "";
	const char *new_s = new_ifname ? new_ifname : "";

	if (!st || !st->hook_dir[0] || !sta_mac || !sta_mac[0])
		return 0;

	reap_roam_hooks(st);
	dir = opendir(st->hook_dir);
	if (!dir)
		return 0;

	while ((de = readdir(dir)) != NULL) {
		char full[320];
		struct stat sb;
		size_t slot = ZMESH_MAX_HOOK_PROCS, k;
		pid_t pid;

		if (de->d_name[0] == '.')
			continue;
		if (snprintf(full, sizeof(full), "%s/%s", st->hook_dir, de->d_name) >=
		    (int)sizeof(full))
			continue;
		if (stat(full, &sb) != 0 || !S_ISREG(sb.st_mode) || (sb.st_mode & 0111) == 0)
			continue;

		reap_roam_hooks(st);
		for (k = 0U; k < ZMESH_MAX_HOOK_PROCS; ++k) {
			if (st->hook_pids[k] <= 0) {
				slot = k;
				break;
			}
		}
		if (slot == ZMESH_MAX_HOOK_PROCS) {
			st->hook_drops++;
			break;
		}

		pid = fork();
		if (pid == 0) {
			char *argv[5];
			(void)signal(SIGINT, SIG_DFL);
			(void)signal(SIGTERM, SIG_DFL);
			(void)signal(SIGPIPE, SIG_DFL);
			(void)setenv("ZMESH_STA_MAC", sta_mac, 1);
			(void)setenv("ZMESH_DST_BSSID", dst_s, 1);
			(void)setenv("ZMESH_OLD_IFNAME", old_s, 1);
			(void)setenv("ZMESH_NEW_IFNAME", new_s, 1);
			(void)setenv("ZMESH_BRIDGE", st->bridge, 1);
			(void)setenv("ZMESH_IFNAME", old_s, 1);
			argv[0] = full;
			argv[1] = (char *)sta_mac;
			argv[2] = (char *)dst_s;
			argv[3] = st->bridge;
			argv[4] = NULL;
			execv(full, argv);
			_exit(127);
		} else if (pid > 0) {
			int st_code = 0;
			if (waitpid(pid, &st_code, WNOHANG) == 0)
				st->hook_pids[slot] = pid;
			executed++;
		}
	}
	(void)closedir(dir);
	return executed;
}

/* ---- Vendor-agnostic zmesh_mod_host_api callbacks ---- */

static void build_host_api(struct zmeshd_state *st, struct zmesh_mod_host_api *host);
#ifndef ZMESH_NO_WSC
static bool host_peer_admitted(void *host_ctx, const uint8_t src_mac[6]);
#endif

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
		if (can_override_node_proto(st, nd, proto_id))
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
	memset(&st->node_renew[st->node_count], 0, sizeof(st->node_renew[0]));
	ft_push_forget(st, st->node_count);
	st->node_count++;
	return nd;
}

ZMESH_NOINLINE
static void handle_logical_sta_roam(struct zmeshd_state *st,
				    const uint8_t sta_mac[6],
				    const uint8_t old_owner_al[6],
				    const uint8_t old_bssid[6],
				    const uint8_t new_owner_al[6],
				    const uint8_t new_bssid[6],
				    uint64_t now_ms)
{
	uint32_t old_ifidx = 0U, new_ifidx = 0U;
	char old_ifn[16] = "", new_ifn[16] = "";
	char sta_s[18], bss_s[18] = "";
	int old_idx, hooks;

	(void)old_bssid;
	if (!st || !sta_mac)
		return;

	if (!zmeshd_datapath_get_sta_port(&st->dp, sta_mac, &old_ifidx,
					  old_ifn, sizeof(old_ifn)) &&
	    old_owner_al && !zmesh_mac_is_zero(old_owner_al)) {
		(void)zmeshd_datapath_lookup_fdb_port(&st->dp, &st->net, old_owner_al,
						      &old_ifidx, old_ifn, sizeof(old_ifn));
	}
	if (new_owner_al && !zmesh_mac_is_zero(new_owner_al)) {
		(void)zmeshd_datapath_lookup_fdb_port(&st->dp, &st->net, new_owner_al,
						      &new_ifidx, new_ifn, sizeof(new_ifn));
	}

	/* Execute L0 flush (respects 250ms idempotency; flushes NPU 0x0b even if old_ifidx == new_ifidx) */
	(void)zmeshd_datapath_exec_roam_flush(&st->dp, &st->net, sta_mac, new_bssid,
					      old_ifidx, old_ifn, new_ifidx, new_ifn, now_ms);

	/* Dispatch remote 0x09 ROAM_FLUSH or local DEAUTHENTICATE to evict ghost STA on old owner */
	if (old_owner_al && memcmp(old_owner_al, st->net.local_mac, 6U) == 0) {
		bool same_owner = (new_owner_al &&
				   memcmp(new_owner_al, st->net.local_mac, 6U) == 0);
		if (!same_owner ||
		    (old_bssid && new_bssid && !zmesh_mac_is_zero(old_bssid) &&
		     memcmp(old_bssid, new_bssid, 6U) != 0)) {
			(void)zmeshd_local_hapd_del_client(&st->local_hapd, NULL,
							   old_bssid, sta_mac);
		}
	}
	old_idx = old_owner_al ? find_node_idx(st, old_owner_al) : -1;
	if (old_idx >= 0 && st->nodes[old_idx].online) {
		struct zmesh_mod_host_api hapi;
		struct zmesh_action_ir ract;

		build_host_api(st, &hapi);
		memset(&ract, 0, sizeof(ract));
		ract.kind = ZMESH_ACT_ROAM_FLUSH;
		memcpy(ract.sta_mac, sta_mac, 6U);
		if (new_owner_al)
			memcpy(ract.new_owner_al, new_owner_al, 6U);
		if (new_bssid)
			memcpy(ract.target_bssid, new_bssid, 6U);
		(void)zmeshd_ir_exec_action(&st->ir, &hapi, &st->nodes[old_idx], &ract);
	}

	{
		int new_idx = new_owner_al ? find_node_idx(st, new_owner_al) : -1;
		int src_slot = (old_owner_al && memcmp(old_owner_al, st->net.local_mac, 6U) == 0) ?
			       0 : ((old_idx >= 0) ? (old_idx + 1) : -1);
		int dst_slot = (new_owner_al && memcmp(new_owner_al, st->net.local_mac, 6U) == 0) ?
			       0 : ((new_idx >= 0) ? (new_idx + 1) : -1);
		zmeshd_roam_record_transition(&st->roam, src_slot, dst_slot, sta_mac,
					      old_owner_al, old_bssid,
					      new_owner_al, new_bssid, now_ms);
	}

	zmesh_format_mac(sta_mac, sta_s);
	if (new_bssid && !zmesh_mac_is_zero(new_bssid))
		zmesh_format_mac(new_bssid, bss_s);
	st->roam_events++;
	(void)snprintf(st->last_roam_mac, sizeof(st->last_roam_mac), "%.17s", sta_s);
	st->last_roam_ms = now_ms;
	hooks = run_roam_hooks(st, sta_s, bss_s, old_ifn, new_ifn);
	if (hooks > 0)
		st->roam_hooks_ran += (uint64_t)hooks;
}

static bool node_has_verified_radio_bssids(const struct zmesh_node_ir *nd)
{
	uint8_t r;

	if (!nd)
		return false;
	for (r = 0U; r < nd->radio_count && r < ZMESH_MAX_RADIOS; ++r) {
		const struct zmesh_radio_ir *rd = &nd->radios[r];
		if ((rd->bssid_verified && zmesh_is_verified_unicast_bssid(rd->bssid)) ||
		    zmesh_is_verified_unicast_bssid(rd->bssid) ||
		    zmesh_is_verified_unicast_bssid(rd->ruid))
			return true;
	}
	return false;
}

static bool node_matches_radio_bssid(const struct zmesh_node_ir *nd,
				     const uint8_t bssid[6])
{
	uint8_t r;

	if (!nd || !bssid || zmesh_mac_is_zero(bssid))
		return false;
	for (r = 0U; r < nd->radio_count && r < ZMESH_MAX_RADIOS; ++r) {
		const struct zmesh_radio_ir *rd = &nd->radios[r];
		if ((!zmesh_mac_is_zero(rd->bssid) && memcmp(rd->bssid, bssid, 6U) == 0) ||
		    (!zmesh_mac_is_zero(rd->ruid) && memcmp(rd->ruid, bssid, 6U) == 0))
			return true;
	}
	return false;
}

/*
 * Copy a string field of a client record. The compiler knows the size of the
 * local copy in host_report_client() and rejects snprintf("%s") from it
 * (-Wformat-truncation).
 */
static void copy_field(char *dst, size_t cap, const char *src)
{
	size_t n = strnlen(src, cap - 1U);

	memcpy(dst, src, n);
	dst[n] = '\0';
}

ZMESH_NOINLINE
static void host_report_client(void *host_ctx, const uint8_t node_al[6],
			       const struct zmesh_client_ir *cli)
{
	struct zmeshd_state *st = (struct zmeshd_state *)host_ctx;
	struct zmesh_client_ir clean_cli;
	int idx;
	size_t k;
	uint8_t c, cnt;
	uint64_t now_ms;
	bool is_oem, is_wired;
	struct zmesh_remote_sta *slot = NULL;
	char prev_hostname[64] = "";
	char prev_ip[46] = "";
	uint16_t prev_roam_cnt = 0U;
	uint8_t prev_owner_al[6] = { 0, 0, 0, 0, 0, 0 };
	uint8_t prev_bssid[6] = { 0, 0, 0, 0, 0, 0 };
	bool roamed_cross_node = false;

	if (!st || !node_al || !cli || zmesh_mac_is_zero(cli->mac))
		return;
	idx = find_node_idx(st, node_al);
	if (idx < 0)
		return;

	clean_cli = *cli;
	cli = &clean_cli;
	now_ms = zmesh_mono_ms();
	is_oem = (cli->source_bit & (ZMESH_CLI_SRC_OEM_WIFI | ZMESH_CLI_SRC_OEM_WIRED)) != 0U;
	is_wired = ((cli->source_bit & ZMESH_CLI_SRC_OEM_WIRED) != 0U) ||
		   (strcmp(cli->conn_type, "wired") == 0);

	/* Drop bogus/unverified wireless BSSIDs before updating roam state or client table */
	if (!is_wired && !zmesh_mac_is_zero(clean_cli.bssid)) {
		if (!zmesh_is_verified_unicast_bssid(clean_cli.bssid)) {
			memset(clean_cli.bssid, 0, 6U);
			st->roam.unknown_bssid_dropped++;
		} else if (clean_cli.source_bit == ZMESH_CLI_SRC_1905_METRICS &&
			   node_has_verified_radio_bssids(&st->nodes[idx]) &&
			   !node_matches_radio_bssid(&st->nodes[idx], clean_cli.bssid)) {
			memset(clean_cli.bssid, 0, 6U);
			st->roam.unknown_bssid_dropped++;
		}
	}

	/* Cross-node ghost STA preemption (FG-ZRM-02, M1-T5) */
	if (!is_wired) {
		for (k = 0U; k < st->node_count; ++k) {
			uint8_t j = 0U;
			if ((int)k == idx)
				continue;
			while (j < st->node_client_cnt[k]) {
				struct zmesh_remote_sta *old_s = &st->node_clients[k][j];
				if (memcmp(old_s->info.mac, cli->mac, 6U) == 0) {
					if (old_s->info.hostname[0] && !prev_hostname[0])
						(void)snprintf(prev_hostname, sizeof(prev_hostname),
							       "%s", old_s->info.hostname);
					if (old_s->info.ip[0] && !prev_ip[0])
						(void)snprintf(prev_ip, sizeof(prev_ip),
							       "%s", old_s->info.ip);
					if (old_s->info.roam_count > prev_roam_cnt)
						prev_roam_cnt = old_s->info.roam_count;
					memcpy(prev_owner_al, st->nodes[k].al_mac, 6U);
					memcpy(prev_bssid, old_s->info.bssid, 6U);
					roamed_cross_node = true;

					if (j + 1U < st->node_client_cnt[k]) {
						memmove(&st->node_clients[k][j],
							&st->node_clients[k][j + 1U],
							(size_t)(st->node_client_cnt[k] - j - 1U) *
							sizeof(st->node_clients[k][0]));
					}
					st->node_client_cnt[k]--;
				} else {
					j++;
				}
			}
		}
		{
			uint8_t lc = 0U;
			while (lc < st->local_hapd.client_count) {
				if (memcmp(st->local_hapd.clients[lc].mac, cli->mac, 6U) == 0) {
					int8_t loc_sig = st->local_hapd.clients[lc].signal_dbm;
					int8_t rem_sig = zmesh_sanitize_rssi_dbm(
						(int)cli->signal_dbm,
						(int)st->nodes[idx].rssi_offset_db);
					/* If local AP is healthy and remote report is a weak ghost, flush remote instead! */
					if (loc_sig != 0 && rem_sig != ZMESH_RSSI_INVALID &&
					    ((rem_sig <= -80 && (int)loc_sig >= (int)rem_sig + 10) ||
					     (rem_sig <= -70 && (int)loc_sig >= (int)rem_sig + 15))) {
						if (st->nodes[idx].online) {
							struct zmesh_mod_host_api hapi;
							struct zmesh_action_ir ract;
							build_host_api(st, &hapi);
							memset(&ract, 0, sizeof(ract));
							ract.kind = ZMESH_ACT_ROAM_FLUSH;
							memcpy(ract.sta_mac, cli->mac, 6U);
							memcpy(ract.new_owner_al, st->net.local_mac, 6U);
							memcpy(ract.target_bssid, st->local_hapd.clients[lc].bssid, 6U);
							(void)zmeshd_ir_exec_action(&st->ir, &hapi,
										    &st->nodes[idx], &ract);
						}
						return;
					}
					if (!roamed_cross_node) {
						memcpy(prev_owner_al, st->net.local_mac, 6U);
						memcpy(prev_bssid, st->local_hapd.clients[lc].bssid, 6U);
						roamed_cross_node = true;
					}
					if (lc + 1U < st->local_hapd.client_count) {
						memmove(&st->local_hapd.clients[lc],
							&st->local_hapd.clients[lc + 1U],
							(size_t)(st->local_hapd.client_count - lc - 1U) *
							sizeof(st->local_hapd.clients[0]));
					}
					st->local_hapd.client_count--;
				} else {
					lc++;
				}
			}
		}
	}

	cnt = st->node_client_cnt[idx];
	for (c = 0U; c < cnt && c < ZMESH_MAX_REMOTE_CLIENTS; ++c) {
		if (memcmp(st->node_clients[idx][c].info.mac, cli->mac, 6U) == 0) {
			slot = &st->node_clients[idx][c];
			break;
		}
	}

	if (slot) {
		struct zmesh_client_ir *dst = &slot->info;
		struct zmesh_sta_track_entry *tr =
			zmeshd_roam_observe_sta(&st->roam, node_al,
						st->nodes[idx].rssi_offset_db, cli,
						st->roam_cfg.roam_rssi_2g,
						st->roam_cfg.roam_rssi_5g, now_ms);
		bool has_valid_rssi = (cli->signal_dbm != 0 &&
				       zmesh_sanitize_rssi_dbm((int)cli->signal_dbm,
							       (int)st->nodes[idx].rssi_offset_db) !=
					       ZMESH_RSSI_INVALID);
		bool same_node_band_roam = (!is_wired &&
					    !(tr && tr->is_mlo_active) &&
					    zmesh_is_verified_unicast_bssid(dst->bssid) &&
					    zmesh_is_verified_unicast_bssid(cli->bssid) &&
					    memcmp(dst->bssid, cli->bssid, 6U) != 0 &&
					    (cli->source_bit != ZMESH_CLI_SRC_1905_METRICS ||
					     has_valid_rssi));
		uint8_t old_bss_local[6];

		if (same_node_band_roam)
			memcpy(old_bss_local, dst->bssid, 6U);

		slot->last_seen_ms = now_ms;
		slot->source_mask |= cli->source_bit;
		dst->source_bit |= cli->source_bit;

		if (is_oem) {
			if (cli->conn_type[0])
				copy_field(dst->conn_type, sizeof(dst->conn_type), cli->conn_type);
			if (cli->band[0])
				copy_field(dst->band, sizeof(dst->band), cli->band);
			copy_field(dst->port_label, sizeof(dst->port_label), cli->port_label);
			if (cli->source_bit & ZMESH_CLI_SRC_OEM_WIRED) {
				memcpy(dst->bssid, cli->bssid, 6U);
				copy_field(dst->vap_role, sizeof(dst->vap_role), cli->vap_role);
			} else {
				if (!zmesh_mac_is_zero(cli->bssid))
					memcpy(dst->bssid, cli->bssid, 6U);
				if (cli->vap_role[0])
					copy_field(dst->vap_role, sizeof(dst->vap_role), cli->vap_role);
			}
		} else {
			if (!zmesh_mac_is_zero(cli->bssid))
				memcpy(dst->bssid, cli->bssid, 6U);
			if (cli->conn_type[0] && !dst->conn_type[0])
				copy_field(dst->conn_type, sizeof(dst->conn_type), cli->conn_type);
			if (cli->band[0] &&
			    (same_node_band_roam || !dst->band[0] ||
			     (slot->source_mask &
			      (ZMESH_CLI_SRC_OEM_WIFI | ZMESH_CLI_SRC_OEM_WIRED)) == 0U))
				copy_field(dst->band, sizeof(dst->band), cli->band);
			if (cli->vap_role[0] && !dst->vap_role[0])
				copy_field(dst->vap_role, sizeof(dst->vap_role), cli->vap_role);
			if (cli->port_label[0] && !dst->port_label[0])
				copy_field(dst->port_label, sizeof(dst->port_label), cli->port_label);
		}

		if (cli->ip[0])
			copy_field(dst->ip, sizeof(dst->ip), cli->ip);
		else if (prev_ip[0] && !dst->ip[0])
			copy_field(dst->ip, sizeof(dst->ip), prev_ip);
		if (cli->hostname[0])
			copy_field(dst->hostname, sizeof(dst->hostname), cli->hostname);
		else if (prev_hostname[0] && !dst->hostname[0])
			copy_field(dst->hostname, sizeof(dst->hostname), prev_hostname);
		if (cli->phy_mode[0])
			copy_field(dst->phy_mode, sizeof(dst->phy_mode), cli->phy_mode);
		{
			int8_t san = zmesh_sanitize_rssi_dbm((int)cli->signal_dbm,
							     (int)st->nodes[idx].rssi_offset_db);
			if (san != ZMESH_RSSI_INVALID)
				dst->signal_dbm = san;
		}
		if (cli->tx_mbps > 0U)
			dst->tx_mbps = cli->tx_mbps;
		if (cli->rx_mbps > 0U)
			dst->rx_mbps = cli->rx_mbps;
		if (cli->online_sec > 0U)
			dst->online_sec = cli->online_sec;

		if (roamed_cross_node) {
			dst->roam_count = (uint16_t)(prev_roam_cnt + 1U);
			handle_logical_sta_roam(st, cli->mac, prev_owner_al, prev_bssid,
						node_al, dst->bssid, now_ms);
		} else if (same_node_band_roam) {
			dst->roam_count++;
			handle_logical_sta_roam(st, cli->mac, node_al, old_bss_local,
						node_al, dst->bssid, now_ms);
		}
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
	{
		int8_t san = zmesh_sanitize_rssi_dbm((int)cli->signal_dbm,
						     (int)st->nodes[idx].rssi_offset_db);
		slot->info.signal_dbm = (san != ZMESH_RSSI_INVALID) ? san : 0;
	}
	if (!slot->info.conn_type[0])
		(void)snprintf(slot->info.conn_type, sizeof(slot->info.conn_type), "wifi");
	if (prev_hostname[0] && !slot->info.hostname[0])
		copy_field(slot->info.hostname, sizeof(slot->info.hostname), prev_hostname);
	if (prev_ip[0] && !slot->info.ip[0])
		copy_field(slot->info.ip, sizeof(slot->info.ip), prev_ip);
	slot->last_seen_ms = now_ms;
	slot->source_mask = cli->source_bit;
	(void)zmeshd_roam_observe_sta(&st->roam, node_al,
				      st->nodes[idx].rssi_offset_db, cli,
				      st->roam_cfg.roam_rssi_2g,
				      st->roam_cfg.roam_rssi_5g, now_ms);

	if (roamed_cross_node) {
		slot->info.roam_count = (uint16_t)(prev_roam_cnt + 1U);
		handle_logical_sta_roam(st, cli->mac, prev_owner_al, prev_bssid,
					node_al, slot->info.bssid, now_ms);
	}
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

static void host_drop_client(void *host_ctx, const uint8_t node_al[6],
			     const uint8_t sta_mac[6], uint8_t source_mask)
{
	struct zmeshd_state *st = (struct zmeshd_state *)host_ctx;
	int idx;
	uint8_t c;

	if (!st || !node_al || !sta_mac)
		return;
	idx = find_node_idx(st, node_al);
	if (idx < 0)
		return;
	for (c = 0U; c < st->node_client_cnt[idx]; ++c) {
		struct zmesh_remote_sta *sta = &st->node_clients[idx][c];

		if (memcmp(sta->info.mac, sta_mac, 6U) != 0)
			continue;
		if ((sta->source_mask & source_mask) == 0U)
			return;
		sta->source_mask &= (uint8_t)~source_mask;
		if (sta->source_mask != 0U)
			return;
		st->node_client_cnt[idx]--;
		memmove(sta, sta + 1,
			(size_t)(st->node_client_cnt[idx] - c) * sizeof(*sta));
		return;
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
	host->drop_client = host_drop_client;
	host->next_mid = host_next_mid;
	host->get_node_cred = host_get_node_cred;
	host->is_node_unbound = host_is_node_unbound;

	(void)snprintf(host->bridge_if, sizeof(host->bridge_if), "%.31s", st->bridge);
	host->is_agent_role = (st->role == ZMESH_ROLE_AGENT);
	host->split_band = st->intent.split_band;
	(void)snprintf(host->ssid_5g, sizeof(host->ssid_5g), "%s", st->intent.ssid_5g);
	(void)snprintf(host->passphrase_5g, sizeof(host->passphrase_5g), "%s", st->intent.passphrase_5g);
	host->akm_mask_5g = st->intent.akm_mask_5g;
	(void)snprintf(host->ssid_5gh, sizeof(host->ssid_5gh), "%s", st->intent.ssid_5gh);
	(void)snprintf(host->passphrase_5gh, sizeof(host->passphrase_5gh), "%s", st->intent.passphrase_5gh);
	host->akm_mask_5gh = st->intent.akm_mask_5gh;
	fronthaul_rebuild(st);
	host->is_controller = (st->role == ZMESH_ROLE_CONTROLLER);
	/* No table, no ACD answers: with zte_acd off the queries are ignored */
	host->fronthaul = st->fh_cfg.zte_acd ? &st->fh : NULL;
#ifndef ZMESH_NO_WSC
	host->peer_admitted = host_peer_admitted;
#endif
	host->run_dir = st->run_dir;
	host->conf_gen = st->conf_gen;
	host->fttr_master = st->fttr_master;
	host->mgmt_only = st->mgmt_only;
	host->mesh_enabled = !st->mgmt_only;
	if (st->mgmt_only) {
		host->is_controller = false;
		host->fronthaul = NULL;
	}
}

/* ---- L0 Datapath Callbacks ---- */

static bool dp_should_ignore_mac(const uint8_t mac[6], void *ctx)
{
	const struct zmeshd_state *st = (const struct zmeshd_state *)ctx;
	size_t i;
	uint8_t r;

	if (!st || !mac)
		return false;
	if (!zmesh_mac_is_zero(st->net.local_mac) &&
	    memcmp(mac, st->net.local_mac, 6U) == 0)
		return true;
	for (r = 0U; r < ZMESHD_LOCAL_MAX_VAPS; ++r) {
		if (st->local_hapd.radios[r].present &&
		    !zmesh_mac_is_zero(st->local_hapd.radios[r].bssid) &&
		    memcmp(mac, st->local_hapd.radios[r].bssid, 6U) == 0)
			return true;
	}
	for (i = 0U; i < st->node_count; ++i) {
		if (memcmp(mac, st->nodes[i].al_mac, 6U) == 0)
			return true;
		for (r = 0U; r < st->nodes[i].radio_count && r < ZMESH_MAX_RADIOS; ++r) {
			if ((!zmesh_mac_is_zero(st->nodes[i].radios[r].bssid) &&
			     memcmp(mac, st->nodes[i].radios[r].bssid, 6U) == 0) ||
			    (!zmesh_mac_is_zero(st->nodes[i].radios[r].ruid) &&
			     memcmp(mac, st->nodes[i].radios[r].ruid, 6U) == 0))
				return true;
		}
	}
	return false;
}

static void broadcast_remote_roam_flush(struct zmeshd_state *st,
					const uint8_t sta_mac[6],
					const uint8_t new_bssid[6])
{
	struct zmesh_mod_host_api hapi;
	struct zmesh_action_ir ract;
	size_t i;

	if (!st || !sta_mac || zmesh_mac_is_zero(sta_mac))
		return;
	build_host_api(st, &hapi);
	memset(&ract, 0, sizeof(ract));
	ract.kind = ZMESH_ACT_ROAM_FLUSH;
	memcpy(ract.sta_mac, sta_mac, 6U);
	memcpy(ract.new_owner_al, st->net.local_mac, 6U);
	if (new_bssid && !zmesh_mac_is_zero(new_bssid))
		memcpy(ract.target_bssid, new_bssid, 6U);
	for (i = 0U; i < st->node_count && i < ZMESH_MAX_NODES; ++i) {
		if (!st->nodes[i].online)
			continue;
		if (strcmp(st->nodes[i].proto_id, "zmesh_ext") != 0)
			continue;
		(void)zmeshd_ir_exec_action(&st->ir, &hapi, &st->nodes[i], &ract);
	}
}

static void dp_on_port_roam(const uint8_t sta_mac[6],
			    uint32_t old_ifindex, const char *old_ifname,
			    uint32_t new_ifindex, const char *new_ifname,
			    void *ctx)
{
	struct zmeshd_state *st = (struct zmeshd_state *)ctx;
	char sta_s[18];
	int hooks;

	(void)old_ifindex;
	(void)new_ifindex;
	if (!st || !sta_mac)
		return;
	zmesh_format_mac(sta_mac, sta_s);
	st->roam_events++;
	(void)snprintf(st->last_roam_mac, sizeof(st->last_roam_mac), "%.17s", sta_s);
	st->last_roam_ms = zmesh_mono_ms();
	if (old_ifname && new_ifname && old_ifname[0] && new_ifname[0] &&
	    strcmp(old_ifname, new_ifname) != 0)
		zmeshd_roam_on_datapath_roam(&st->roam, sta_mac, st->last_roam_ms);
	if (old_ifname && old_ifname[0] &&
	    (!new_ifname || strcmp(old_ifname, new_ifname) != 0)) {
		size_t vi;
		for (vi = 0U; vi < ZMESHD_LOCAL_MAX_VAPS; ++vi) {
			if (st->local_hapd.vaps[vi].active &&
			    strcmp(st->local_hapd.vaps[vi].ifname, old_ifname) == 0) {
				(void)zmeshd_local_hapd_del_client(&st->local_hapd,
								   old_ifname, NULL, sta_mac);
				break;
			}
		}
	}
	if (new_ifname && new_ifname[0] &&
	    (!old_ifname || strcmp(old_ifname, new_ifname) != 0)) {
		size_t vi;
		for (vi = 0U; vi < ZMESHD_LOCAL_MAX_VAPS; ++vi) {
			if (st->local_hapd.vaps[vi].active &&
			    strcmp(st->local_hapd.vaps[vi].ifname, new_ifname) == 0) {
				broadcast_remote_roam_flush(st, sta_mac, NULL);
				break;
			}
		}
	}
	hooks = run_roam_hooks(st, sta_s, "", old_ifname, new_ifname);
	if (hooks > 0)
		st->roam_hooks_ran += (uint64_t)hooks;
}

ZMESH_NOINLINE
static void on_local_hapd_sta_ev(const uint8_t sta_mac[6],
				 const uint8_t bssid[6],
				 const char *ifname,
				 bool connected,
				 void *ctx)
{
	struct zmeshd_state *st = (struct zmeshd_state *)ctx;
	size_t k;
	uint8_t c;

	if (!st || !sta_mac || zmesh_mac_is_zero(sta_mac))
		return;

	if (connected) {
		uint8_t prev_owner_al[6] = { 0, 0, 0, 0, 0, 0 };
		uint8_t prev_bssid[6]    = { 0, 0, 0, 0, 0, 0 };
		bool roamed = false;

		for (k = 0U; k < st->node_count; ++k) {
			uint8_t j = 0U;
			while (j < st->node_client_cnt[k]) {
				if (memcmp(st->node_clients[k][j].info.mac, sta_mac, 6U) == 0) {
					memcpy(prev_owner_al, st->nodes[k].al_mac, 6U);
					memcpy(prev_bssid, st->node_clients[k][j].info.bssid, 6U);
					roamed = true;
					if (j + 1U < st->node_client_cnt[k]) {
						memmove(&st->node_clients[k][j],
							&st->node_clients[k][j + 1U],
							(size_t)(st->node_client_cnt[k] - j - 1U) *
							sizeof(st->node_clients[k][0]));
					}
					st->node_client_cnt[k]--;
				} else {
					j++;
				}
			}
		}
		for (c = 0U; c < st->local_hapd.client_count; ++c) {
			if (memcmp(st->local_hapd.clients[c].mac, sta_mac, 6U) == 0) {
				if (!zmesh_mac_is_zero(st->local_hapd.clients[c].bssid) &&
				    memcmp(st->local_hapd.clients[c].bssid, bssid, 6U) != 0) {
					memcpy(prev_owner_al, st->net.local_mac, 6U);
					memcpy(prev_bssid, st->local_hapd.clients[c].bssid, 6U);
					roamed = true;
				}
				memcpy(st->local_hapd.clients[c].bssid, bssid, 6U);
				break;
			}
		}
		if (c == st->local_hapd.client_count &&
		    st->local_hapd.client_count < ZMESHD_LOCAL_MAX_STAS) {
			struct zmesh_client_ir *nc = &st->local_hapd.clients[st->local_hapd.client_count++];
			memset(nc, 0, sizeof(*nc));
			memcpy(nc->mac, sta_mac, 6U);
			memcpy(nc->bssid, bssid, 6U);
			(void)snprintf(nc->conn_type, sizeof(nc->conn_type), "wifi");
			nc->source_bit = ZMESH_CLI_SRC_LOCAL_HAPD;
		}
		if (roamed) {
			uint32_t new_idx = (ifname && ifname[0]) ? if_nametoindex(ifname) : 0U;
			if (new_idx > 0U)
				zmeshd_datapath_record_sta_port(&st->dp, sta_mac, new_idx, ifname,
								zmesh_mono_ms());
			handle_logical_sta_roam(st, sta_mac, prev_owner_al, prev_bssid,
						st->net.local_mac, bssid, zmesh_mono_ms());
		} else {
			/* Always evict remote ghost STA even if node_clients missed fast roam */
			broadcast_remote_roam_flush(st, sta_mac, bssid);
		}
	} else {
		c = 0U;
		while (c < st->local_hapd.client_count) {
			if (memcmp(st->local_hapd.clients[c].mac, sta_mac, 6U) == 0 &&
			    (zmesh_mac_is_zero(bssid) ||
			     memcmp(st->local_hapd.clients[c].bssid, bssid, 6U) == 0)) {
				if (c + 1U < st->local_hapd.client_count) {
					memmove(&st->local_hapd.clients[c],
						&st->local_hapd.clients[c + 1U],
						(size_t)(st->local_hapd.client_count - c - 1U) *
						sizeof(st->local_hapd.clients[0]));
				}
				st->local_hapd.client_count--;
			} else {
				c++;
			}
		}
	}
}

static void on_local_hapd_btm_resp(const uint8_t sta_mac[6],
				   const uint8_t src_bssid[6],
				   uint8_t status_code,
				   const uint8_t target_bssid[6],
				   void *ctx)
{
	struct zmeshd_state *st = (struct zmeshd_state *)ctx;

	(void)src_bssid;
	if (!st || !sta_mac)
		return;
	zmeshd_roam_on_btm_report(&st->roam, sta_mac, status_code,
				  target_bssid, zmesh_mono_ms());
}

/* ---- M2: Global 802.11k Neighbor Report Synthesis & 3s Debounced Push ---- */

static uint32_t nr_crc32_step(uint32_t crc, const void *data, size_t len)
{
	const uint8_t *p = (const uint8_t *)data;
	size_t i;
	int b;

	for (i = 0U; i < len; ++i) {
		crc ^= (uint32_t)p[i];
		for (b = 0; b < 8; ++b)
			crc = (crc & 1U) ? ((crc >> 1) ^ 0xEDB88320U) : (crc >> 1);
	}
	return crc;
}

static const char *effective_radio_ssid(const struct zmeshd_state *st,
					const struct zmesh_radio_ir *r)
{
	if (r->ssid[0])
		return r->ssid;
	if (st->roam_cfg.smart_connect && st->intent.ssid[0])
		return st->intent.ssid;
	return "";
}

static bool nr_cand_already_listed(const struct zmesh_nr_entry_ir *list,
				   size_t cnt, const uint8_t bssid[6])
{
	size_t i;
	for (i = 0U; i < cnt; ++i) {
		if (memcmp(list[i].bssid, bssid, 6U) == 0)
			return true;
	}
	return false;
}

static void nr_try_append_radio(const struct zmeshd_state *st,
				const struct zmesh_radio_ir *r,
				bool node_has_11r,
				const uint8_t *exclude_bssid,
				const char *require_ssid,
				uint8_t want_high_band,
				struct zmesh_nr_entry_ir *out,
				size_t max_out,
				size_t *cnt_io)
{
	const char *cssid;
	bool is_high, is_he, md_11r;
	struct zmesh_nr_entry_ir *dst;

	if (*cnt_io >= max_out || !r->present || r->disabled || r->channel == 0U)
		return;
	if (!r->bssid_verified || !zmesh_is_verified_unicast_bssid(r->bssid))
		return;
	if (exclude_bssid && memcmp(r->bssid, exclude_bssid, 6U) == 0)
		return;
	cssid = effective_radio_ssid(st, r);
	if (!cssid[0])
		return;
	if (require_ssid && strcmp(cssid, require_ssid) != 0)
		return;
	is_high = (r->band >= 1U);
	if ((want_high_band != 0U) != is_high)
		return;
	if (nr_cand_already_listed(out, *cnt_io, r->bssid))
		return;

	dst = &out[*cnt_io];
	memset(dst, 0, sizeof(*dst));
	memcpy(dst->bssid, r->bssid, 6U);
	(void)snprintf(dst->ssid, sizeof(dst->ssid), "%s", cssid);
	dst->band     = r->band;
	dst->channel  = r->channel;
	dst->bw_mhz   = r->bw_mhz;
	dst->op_class = zmesh_calc_global_opclass(r->band, r->channel, r->bw_mhz);
	is_he  = (!r->htmode[0] || strncmp(r->htmode, "HE", 2U) == 0 ||
		  strncmp(r->htmode, "EHT", 3U) == 0);
	md_11r = (st->effective_11r && node_has_11r);
	if (zmesh_build_11k_nr_body(r->bssid, r->band, r->channel, r->bw_mhz,
				    is_he, md_11r, false, 0U,
				    NULL, 0U, dst->nr_hex26, sizeof(dst->nr_hex26)) != 13U)
		return;
	(void)zmesh_build_11k_nr_body(r->bssid, r->band, r->channel, r->bw_mhz,
				      is_he, md_11r, true, 0xFFU,
				      NULL, 0U, dst->btm_hex32, sizeof(dst->btm_hex32));
	(*cnt_io)++;
}

ZMESH_NOINLINE
static size_t zmeshd_synthesize_nr_for_radio(const struct zmeshd_state *st,
					     const uint8_t self_bssid[6],
					     const char *self_ssid,
					     uint8_t self_band,
					     struct zmesh_nr_entry_ir *out,
					     size_t max_out,
					     uint32_t *hash_out)
{
	size_t cnt = 0U, i;
	uint8_t pass, r;
	uint32_t crc = 0xFFFFFFFFU;

	(void)self_band;
	if (!st || !out || max_out == 0U || !self_ssid || !self_ssid[0]) {
		if (hash_out)
			*hash_out = 1U;
		return 0U;
	}

	/* Pass 0: 5G/6G same-SSID candidates first (R-RM030); Pass 1: 2.4G fallback */
	for (pass = 0U; pass < 2U; ++pass) {
		uint8_t want_high = (pass == 0U) ? 1U : 0U;
		for (r = 0U; r < ZMESHD_LOCAL_MAX_VAPS; ++r) {
			nr_try_append_radio(st, &st->local_hapd.radios[r], true,
					    self_bssid, self_ssid, want_high,
					    out, max_out, &cnt);
		}
		for (i = 0U; i < st->node_count; ++i) {
			const struct zmesh_node_ir *nd = &st->nodes[i];
			bool nd_11r;
			if (!nd->online)
				continue;
			nd_11r = ((nd->caps_mask & ZMESH_CAP_11R_FT) != 0U) ||
				 (strcmp(nd->proto_id, "owrt_ubus") == 0);
			for (r = 0U; r < nd->radio_count && r < ZMESH_MAX_RADIOS; ++r) {
				nr_try_append_radio(st, &nd->radios[r], nd_11r,
						    self_bssid, self_ssid, want_high,
						    out, max_out, &cnt);
			}
		}
	}

	for (i = 0U; i < cnt; ++i) {
		crc = nr_crc32_step(crc, out[i].nr_hex26, 26U);
		crc = nr_crc32_step(crc, out[i].ssid, strlen(out[i].ssid));
	}
	crc ^= 0xFFFFFFFFU;
	if (hash_out)
		*hash_out = crc ? crc : 1U;
	return cnt;
}

ZMESH_NOINLINE
static size_t zmeshd_synthesize_nr_for_node(const struct zmeshd_state *st,
					    const struct zmesh_node_ir *target_nd,
					    struct zmesh_nr_entry_ir *out,
					    size_t max_out,
					    uint32_t *hash_out)
{
	size_t cnt = 0U, i;
	uint8_t tr, pass, r;
	uint32_t crc = 0xFFFFFFFFU;

	for (pass = 0U; pass < 2U; ++pass) {
		uint8_t want_high = (pass == 0U) ? 1U : 0U;
		uint8_t nslots = target_nd->radio_count ? target_nd->radio_count : 1U;
		for (tr = 0U; tr < nslots && tr < ZMESH_MAX_RADIOS; ++tr) {
			const char *req_ssid = (tr < target_nd->radio_count) ?
				effective_radio_ssid(st, &target_nd->radios[tr]) : st->intent.ssid;
			if (!req_ssid[0])
				continue;
			for (r = 0U; r < ZMESHD_LOCAL_MAX_VAPS; ++r)
				nr_try_append_radio(st, &st->local_hapd.radios[r], true,
						    NULL, req_ssid, want_high, out, max_out, &cnt);
			for (i = 0U; i < st->node_count; ++i) {
				const struct zmesh_node_ir *nd = &st->nodes[i];
				bool nd_11r;
				if (!nd->online)
					continue;
				nd_11r = ((nd->caps_mask & ZMESH_CAP_11R_FT) != 0U) ||
					 (strcmp(nd->proto_id, "owrt_ubus") == 0);
				for (r = 0U; r < nd->radio_count && r < ZMESH_MAX_RADIOS; ++r) {
					/* Same-node cross-band same-SSID candidates included; module excludes self VAP BSSID */
					nr_try_append_radio(st, &nd->radios[r], nd_11r,
							    NULL, req_ssid, want_high, out, max_out, &cnt);
				}
			}
		}
	}
	for (i = 0U; i < cnt; ++i) {
		crc = nr_crc32_step(crc, out[i].nr_hex26, 26U);
		crc = nr_crc32_step(crc, out[i].ssid, strlen(out[i].ssid));
	}
	crc ^= 0xFFFFFFFFU;
	if (hash_out)
		*hash_out = crc ? crc : 1U;
	return cnt;
}

static uint32_t compute_cluster_nr_topo_sig(const struct zmeshd_state *st)
{
	uint32_t crc = 0xFFFFFFFFU;
	size_t i;
	uint8_t r, flags;

	flags = (uint8_t)((st->roam_cfg.roam_11k ? 1U : 0U) |
			  (st->effective_11r ? 2U : 0U) |
			  (st->roam_cfg.smart_connect ? 4U : 0U));
	crc = nr_crc32_step(crc, &flags, 1U);
	crc = nr_crc32_step(crc, st->intent.ssid, strlen(st->intent.ssid));
	for (r = 0U; r < ZMESHD_LOCAL_MAX_VAPS; ++r) {
		const struct zmesh_radio_ir *rad = &st->local_hapd.radios[r];
		if (!rad->present || rad->disabled || !rad->bssid_verified)
			continue;
		crc = nr_crc32_step(crc, rad->bssid, 6U);
		crc = nr_crc32_step(crc, &rad->channel, 1U);
		crc = nr_crc32_step(crc, rad->ssid, strlen(rad->ssid));
	}
	for (i = 0U; i < st->node_count; ++i) {
		const struct zmesh_node_ir *nd = &st->nodes[i];
		uint8_t on = nd->online ? 1U : 0U;
		crc = nr_crc32_step(crc, nd->al_mac, 6U);
		crc = nr_crc32_step(crc, &on, 1U);
		if (!nd->online)
			continue;
		for (r = 0U; r < nd->radio_count && r < ZMESH_MAX_RADIOS; ++r) {
			const struct zmesh_radio_ir *rad = &nd->radios[r];
			if (!rad->present || rad->disabled || !rad->bssid_verified)
				continue;
			crc = nr_crc32_step(crc, rad->bssid, 6U);
			crc = nr_crc32_step(crc, &rad->channel, 1U);
			crc = nr_crc32_step(crc, rad->ssid, strlen(rad->ssid));
		}
	}
	crc ^= 0xFFFFFFFFU;
	return crc ? crc : 1U;
}

ZMESH_NOINLINE
static void zmeshd_reconcile_11k_neighbors(struct zmeshd_state *st,
					   uint64_t now_ms, bool force_now)
{
	uint32_t sig;
	uint8_t r;
	size_t i;
	struct zmesh_mod_host_api hapi;

	if (!st || st->role == ZMESH_ROLE_AGENT || !st->roam_cfg.roam_11k)
		return;
	sig = compute_cluster_nr_topo_sig(st);
	if (sig != st->last_topo_nr_sig) {
		st->last_topo_nr_sig = sig;
		st->nr_dirty_since_ms = now_ms;
		st->nr_sync_pending = true;
	}
	if (!force_now) {
		if (!st->nr_sync_pending)
			return;
		if (now_ms >= st->nr_dirty_since_ms &&
		    now_ms - st->nr_dirty_since_ms < ZMESH_NR_DEBOUNCE_MS)
			return;
	}
	st->nr_sync_pending = false;

	/* 1. Push to controller's local hostapd VAPs */
	for (r = 0U; r < ZMESHD_LOCAL_MAX_VAPS; ++r) {
		struct zmesh_radio_ir *rad = &st->local_hapd.radios[r];
		const char *essid;
		uint32_t h = 0U;
		size_t cnt;
		if (!st->local_hapd.vaps[r].active || !rad->present || rad->disabled)
			continue;
		essid = effective_radio_ssid(st, rad);
		cnt = zmeshd_synthesize_nr_for_radio(st, rad->bssid, essid, rad->band,
						     st->nr_scratch, ZMESH_MAX_NR_ENTRIES, &h);
		if (st->local_hapd.vaps[r].last_nr_hash != h) {
			if (zmeshd_local_hapd_sync_neighbors(&st->local_hapd, r,
							     st->nr_scratch, cnt) == ZMESH_OK) {
				st->local_hapd.vaps[r].last_nr_hash = h;
				rad->nr_hash = h;
				st->nr_sync_pushes++;
			}
		}
	}

	/* 2. Push to whitebox / agentless remote nodes supporting ZMESH_ACT_SYNC_NR */
	build_host_api(st, &hapi);
	for (i = 0U; i < st->node_count; ++i) {
		struct zmesh_node_ir *nd = &st->nodes[i];
		uint32_t nh = 0U;
		size_t cnt;
		struct zmesh_action_ir act;
		if (!nd->online)
			continue;
		if (strcmp(nd->proto_id, "owrt_ubus") != 0 &&
		    strcmp(nd->proto_id, "zmesh_ext") != 0)
			continue;
		cnt = zmeshd_synthesize_nr_for_node(st, nd, st->nr_scratch,
						    ZMESH_MAX_NR_ENTRIES, &nh);
		if (nd->nr_pushed_hash != nh) {
			memset(&act, 0, sizeof(act));
			act.kind = ZMESH_ACT_SYNC_NR;
			act.nr_entries = st->nr_scratch;
			act.nr_count   = (uint8_t)cnt;
			if (zmeshd_ir_exec_action(&st->ir, &hapi, nd, &act) == ZMESH_OK) {
				nd->nr_pushed_hash = nh;
				st->nr_sync_pushes++;
			}
		}
	}
}

/* ---- M5: Dynamic roam_11r='auto' Gating, 60s Boot Convergence & FT State Persistence ---- */

#define ZMESH_FT_BOOT_GRACE_MS 60000ULL

static const char *roam_11r_mode_str(zmesh_11r_mode_t m)
{
	if (m == ZMESH_11R_AUTO)
		return "auto";
	return (m == ZMESH_11R_ON) ? "1" : "0";
}

static bool zmeshd_node_is_closed_mtwifi(const struct zmeshd_state *st,
					 const struct zmesh_node_ir *nd)
{
	uint8_t r;
	size_t pi;

	if (!nd)
		return false;
	for (r = 0U; r < nd->radio_count && r < ZMESH_MAX_RADIOS; ++r) {
		if (nd->radios[r].dialect == ZMESH_DIALECT_MTWIFI_JEDI ||
		    nd->radios[r].dialect == ZMESH_DIALECT_MTWIFI_LOGAN)
			return true;
	}
	if (nd->profile_id[0]) {
		if (strncasecmp(nd->profile_id, "mtwifi", 6U) == 0)
			return true;
		if (st) {
			for (pi = 0U; pi < st->ir.profile_count; ++pi) {
				const struct zmesh_device_profile *pf = &st->ir.profiles[pi];
				if (strcmp(pf->id, nd->profile_id) == 0 &&
				    (pf->dialect == ZMESH_DIALECT_MTWIFI_JEDI ||
				     pf->dialect == ZMESH_DIALECT_MTWIFI_LOGAN))
					return true;
			}
		}
	}
	return false;
}

static bool zmeshd_node_is_qca_wifi(const struct zmeshd_state *st,
				    const struct zmesh_node_ir *nd)
{
	uint8_t r;
	size_t pi;

	if (!nd)
		return false;
	for (r = 0U; r < nd->radio_count && r < ZMESH_MAX_RADIOS; ++r) {
		if (nd->radios[r].dialect == ZMESH_DIALECT_QCAWIFI_CFG80211 ||
		    nd->radios[r].dialect == ZMESH_DIALECT_QCAWIFI_WEXT)
			return true;
	}
	if (nd->profile_id[0] && st) {
		for (pi = 0U; pi < st->ir.profile_count; ++pi) {
			const struct zmesh_device_profile *pf = &st->ir.profiles[pi];
			if (strcmp(pf->id, nd->profile_id) == 0 &&
			    (pf->dialect == ZMESH_DIALECT_QCAWIFI_CFG80211 ||
			     pf->dialect == ZMESH_DIALECT_QCAWIFI_WEXT))
				return true;
		}
	}
	return false;
}

static bool zmeshd_eval_node_11r_cap(const struct zmeshd_state *st,
				     struct zmesh_node_ir *nd,
				     char *reason_out, size_t reason_sz)
{
	bool is_whitebox = (strcmp(nd->proto_id, "zmesh_ext") == 0 ||
			    strcmp(nd->proto_id, "owrt_ubus") == 0);
	bool has_sae = ((st->intent.akm_mask & ZMESH_AKM_SAE) != 0U);

	if (!is_whitebox) {
		nd->caps_mask &= (uint16_t)~ZMESH_CAP_11R_FT;
		if (reason_out && reason_sz > 0U)
			(void)snprintf(reason_out, reason_sz, "hetero_proto:%.31s",
				       nd->proto_id[0] ? nd->proto_id : "unknown");
		return false;
	}
	if (zmeshd_node_is_closed_mtwifi(st, nd) && has_sae) {
		/* FG-ZRM-20 / M5-T1: Closed-source .dat mtwifi lacks hostapd wildcard R0KH FT-SAE */
		nd->caps_mask &= (uint16_t)~ZMESH_CAP_11R_FT;
		if (reason_out && reason_sz > 0U)
			(void)snprintf(reason_out, reason_sz, "mtwifi_sae_unsupported");
		return false;
	}
	if (strcmp(nd->proto_id, "owrt_ubus") == 0 && zmeshd_node_is_qca_wifi(st, nd)) {
		/* QWRT QSDK qcawificfg80211 hostapd.sh fails VAP start when ieee80211r=1 lacks nas_identifier */
		nd->caps_mask &= (uint16_t)~ZMESH_CAP_11R_FT;
		if (reason_out && reason_sz > 0U)
			(void)snprintf(reason_out, reason_sz, "qcawifi_11r_unsupported");
		return false;
	}
	nd->caps_mask |= ZMESH_CAP_11R_FT;
	return true;
}

ZMESH_NOINLINE
static void zmeshd_load_cluster_ft_state(struct zmeshd_state *st)
{
	FILE *fp;
	char buf[512];
	size_t n;
	bool had_h = false;

	if (!st || !st->cluster_state_path[0])
		return;
	fp = fopen(st->cluster_state_path, "rb");
	if (!fp)
		return;
	n = fread(buf, 1U, sizeof(buf) - 1U, fp);
	(void)fclose(fp);
	buf[n] = '\0';
	if (json_get_bool(buf, "had_hetero_nodes", &had_h))
		st->boot_had_hetero = had_h;
}

ZMESH_NOINLINE
static void zmeshd_write_ft_json_files(struct zmeshd_state *st)
{
	uint16_t mdid = st->roam_cfg.mobility_domain ? st->roam_cfg.mobility_domain : 0x5A4DU;
	char ereason[96], tmp[192];
	FILE *fp;

	if (st->ft_files_persisted &&
	    st->last_persisted_11r == st->effective_11r &&
	    st->last_persisted_hetero == st->has_hetero_11r &&
	    st->last_persisted_mdid == mdid &&
	    strcmp(st->last_persisted_reason, st->ft_block_reason) == 0)
		return;

	zmesh_json_escape(ereason, sizeof(ereason), st->ft_block_reason);
	if (st->ft_runtime_path[0]) {
		ensure_parent_dir(st->ft_runtime_path);
		(void)snprintf(tmp, sizeof(tmp), "%.159s.tmp", st->ft_runtime_path);
		fp = fopen(tmp, "wb");
		if (fp) {
			fprintf(fp,
				"{\n"
				"  \"effective_11r\": %s,\n"
				"  \"roam_11r_mode\": \"%s\",\n"
				"  \"mdid\": \"%04x\",\n"
				"  \"has_hetero_nodes\": %s,\n"
				"  \"ft_block_reason\": \"%s\"\n"
				"}\n",
				st->effective_11r ? "true" : "false",
				roam_11r_mode_str(st->roam_cfg.roam_11r_mode),
				(unsigned)mdid,
				st->has_hetero_11r ? "true" : "false",
				ereason);
			(void)fclose(fp);
			(void)rename(tmp, st->ft_runtime_path);
		}
	}
	if (st->cluster_state_path[0]) {
		bool persist_hetero = st->has_hetero_11r ||
			(strcmp(st->ft_block_reason, "boot_grace_hetero") == 0);
		ensure_parent_dir(st->cluster_state_path);
		(void)snprintf(tmp, sizeof(tmp), "%.159s.tmp", st->cluster_state_path);
		fp = fopen(tmp, "wb");
		if (fp) {
			fprintf(fp,
				"{\n"
				"  \"had_hetero_nodes\": %s,\n"
				"  \"last_effective_11r\": %s,\n"
				"  \"ft_block_reason\": \"%s\"\n"
				"}\n",
				persist_hetero ? "true" : "false",
				st->effective_11r ? "true" : "false",
				ereason);
			(void)fclose(fp);
			(void)rename(tmp, st->cluster_state_path);
		}
	}
	st->ft_files_persisted = true;
	st->last_persisted_11r = st->effective_11r;
	st->last_persisted_hetero = st->has_hetero_11r;
	st->last_persisted_mdid = mdid;
	(void)snprintf(st->last_persisted_reason, sizeof(st->last_persisted_reason),
		       "%s", st->ft_block_reason);
}

static void spawn_local_wifi_sync_nonblocking(const struct zmeshd_state *st)
{
	pid_t pid;

	if (!st || !st->allow_local_wifi_exec)
		return;
	if (access("/usr/libexec/zmesh/sync-local-wifi", X_OK) != 0)
		return;
	pid = fork();
	if (pid == 0) {
		char *av[2] = { "/usr/libexec/zmesh/sync-local-wifi", NULL };
		char *ev[2] = { "PATH=/usr/sbin:/sbin:/usr/bin:/bin", NULL };
		(void)setsid();
		execve(av[0], av, ev);
		_exit(127);
	}
}

ZMESH_NOINLINE
static void zmeshd_reconcile_ft_state(struct zmeshd_state *st, uint64_t now_ms)
{
	bool enc_allows_ft, has_hetero = false, want_11r = false, flipped = false;
	char blocker[48] = "none";
	uint16_t mdid;
	size_t i;
	struct zmesh_mod_host_api hapi;

	if (!st || st->role == ZMESH_ROLE_AGENT)
		return;

	mdid = st->roam_cfg.mobility_domain ? st->roam_cfg.mobility_domain : 0x5A4DU;
	enc_allows_ft = ((st->intent.akm_mask & (ZMESH_AKM_OPEN | ZMESH_AKM_OWE)) == 0U);

	for (i = 0U; i < st->node_count && i < ZMESH_MAX_NODES; ++i) {
		struct zmesh_node_ir *nd = &st->nodes[i];
		char rbuf[48] = "";
		if (host_is_node_unbound(st, nd->al_mac))
			continue;
		/*
		 * M5-T1 / M5-R3: Keep bound hetero child nodes counted even during brief
		 * transient offline flaps so effective_11r never oscillates 0->1->0!
		 */
		if (!zmeshd_eval_node_11r_cap(st, nd, rbuf, sizeof(rbuf))) {
			if (!has_hetero) {
				has_hetero = true;
				(void)snprintf(blocker, sizeof(blocker), "%s", rbuf);
			}
		}
	}
	if (has_hetero)
		st->boot_had_hetero = true;

	if (st->roam_cfg.roam_11r_mode == ZMESH_11R_OFF) {
		want_11r = false;
		(void)snprintf(st->ft_block_reason, sizeof(st->ft_block_reason),
			       "disabled_by_config");
	} else if (!enc_allows_ft) {
		want_11r = false;
		(void)snprintf(st->ft_block_reason, sizeof(st->ft_block_reason),
			       "encryption_open");
	} else if (st->roam_cfg.roam_11r_mode == ZMESH_11R_ON) {
		want_11r = true;
		if (has_hetero)
			(void)snprintf(st->ft_block_reason, sizeof(st->ft_block_reason),
				       "forced_on_with_hetero:%.36s", blocker);
		else
			(void)snprintf(st->ft_block_reason, sizeof(st->ft_block_reason),
				       "forced_on");
	} else {
		/* ZMESH_11R_AUTO */
		if (has_hetero) {
			want_11r = false;
			(void)snprintf(st->ft_block_reason, sizeof(st->ft_block_reason),
				       "%s", blocker);
		} else if (st->boot_had_hetero && now_ms >= st->boot_ms &&
			   (now_ms - st->boot_ms) < ZMESH_FT_BOOT_GRACE_MS) {
			want_11r = false;
			(void)snprintf(st->ft_block_reason, sizeof(st->ft_block_reason),
				       "boot_grace_hetero");
		} else {
			want_11r = true;
			(void)snprintf(st->ft_block_reason, sizeof(st->ft_block_reason), "none");
		}
	}

	flipped = (!st->ft_state_inited || st->effective_11r != want_11r ||
		   st->intent.mdid != mdid);
	if (st->ft_state_inited && st->effective_11r != want_11r)
		st->ft_transitions++;

	st->ft_state_inited = true;
	st->has_hetero_11r = has_hetero;
	st->effective_11r = want_11r;
	st->intent.roam_11r = want_11r;
	st->intent.mdid = mdid;

	zmeshd_write_ft_json_files(st);

	if (flipped) {
		st->nr_sync_pending = true;
		st->nr_dirty_since_ms = now_ms;
		spawn_local_wifi_sync_nonblocking(st);
	}

	build_host_api(st, &hapi);
	for (i = 0U; i < st->node_count && i < ZMESH_MAX_NODES; ++i) {
		struct zmesh_node_ir *nd = &st->nodes[i];
		struct zmesh_action_ir act;
		int8_t want_i8 = want_11r ? 1 : 0;
		if (!nd->online)
			continue;
		if (strcmp(nd->proto_id, "zmesh_ext") != 0 &&
		    strcmp(nd->proto_id, "owrt_ubus") != 0)
			continue;
		/* For closed-source mtwifi under SAE, force child FT=0 even if forced_on */
		if ((nd->caps_mask & ZMESH_CAP_11R_FT) == 0U)
			want_i8 = 0;
		if (st->node_ft_pushed[i] == want_i8 && st->node_ft_mdid[i] == mdid)
			continue;
		memset(&act, 0, sizeof(act));
		act.kind      = ZMESH_ACT_SYNC_FT;
		act.ft_enable = (want_i8 != 0);
		act.mdid      = mdid;
		if (zmeshd_ir_exec_action(&st->ir, &hapi, nd, &act) == ZMESH_OK) {
			st->node_ft_pushed[i] = want_i8;
			st->node_ft_mdid[i]   = mdid;
		}
	}
}

/* ---- M4: Unicast 7-Protocol Steering Dispatch & Multi-Factor Arbitrator ---- */

static bool is_verified_local_radio_bssid(const struct zmeshd_state *st,
					  const uint8_t mac[6])
{
	uint8_t r;

	if (!st || !mac)
		return false;
	for (r = 0U; r < ZMESHD_LOCAL_MAX_VAPS; ++r) {
		const struct zmesh_radio_ir *rad = &st->local_hapd.radios[r];
		if (rad->present && !rad->disabled && rad->bssid_verified &&
		    memcmp(rad->bssid, mac, 6U) == 0)
			return true;
	}
	return false;
}

static bool is_valid_wireless_steer_target(const struct zmeshd_state *st,
					   const uint8_t dst_bssid[6])
{
	if (!st || !zmesh_is_verified_unicast_bssid(dst_bssid))
		return false;
	/* FG-ZRM-17 / M4-R1: Reject controller br-lan MAC unless explicitly a verified VAP BSSID */
	if (!zmesh_mac_is_zero(st->net.local_mac) &&
	    memcmp(dst_bssid, st->net.local_mac, 6U) == 0 &&
	    !is_verified_local_radio_bssid(st, dst_bssid))
		return false;
	return true;
}

static size_t zmeshd_collect_roam_cand_pool(struct zmeshd_state *st)
{
	size_t cnt = 0U, ni;
	uint8_t r;

	if (!st)
		return 0U;
	for (r = 0U; r < ZMESHD_LOCAL_MAX_VAPS && cnt < ZMESH_ROAM_MAX_CAND_POOL; ++r) {
		const struct zmesh_radio_ir *rad = &st->local_hapd.radios[r];
		const char *essid;
		struct zmesh_roam_cand_bss *cb;
		if (!rad->present || rad->disabled || rad->channel == 0U ||
		    !rad->bssid_verified || !zmesh_is_verified_unicast_bssid(rad->bssid))
			continue;
		essid = effective_radio_ssid(st, rad);
		if (!essid[0])
			continue;
		cb = &st->roam.cand_pool[cnt++];
		memset(cb, 0, sizeof(*cb));
		cb->slot = 0U;
		memcpy(cb->owner_al, st->net.local_mac, 6U);
		memcpy(cb->bssid, rad->bssid, 6U);
		(void)snprintf(cb->ssid, sizeof(cb->ssid), "%s", essid);
		(void)snprintf(cb->proto_id, sizeof(cb->proto_id), "local_hapd");
		cb->band = rad->band;
		cb->channel = rad->channel;
		cb->bw_mhz = rad->bw_mhz ? rad->bw_mhz : 80U;
		cb->op_class = zmesh_calc_global_opclass(rad->band, rad->channel, cb->bw_mhz);
		cb->chan_util_pct = rad->chan_util_pct;
		cb->backhaul = ZMESH_LINK_WIRED;
		cb->hops = 0U;
		cb->is_he = (!rad->htmode[0] || strncmp(rad->htmode, "HE", 2U) == 0 ||
			     strncmp(rad->htmode, "EHT", 3U) == 0);
		cb->has_11r = true;
		cb->est_sta_rssi_dbm = ZMESH_RSSI_INVALID;
	}

	for (ni = 0U; ni < st->node_count && ni < ZMESH_MAX_NODES; ++ni) {
		const struct zmesh_node_ir *nd = &st->nodes[ni];
		bool nd_11r;
		if (!nd->online)
			continue;
		nd_11r = ((nd->caps_mask & ZMESH_CAP_11R_FT) != 0U) ||
			 (strcmp(nd->proto_id, "owrt_ubus") == 0);
		for (r = 0U; r < nd->radio_count && r < ZMESH_MAX_RADIOS &&
		     cnt < ZMESH_ROAM_MAX_CAND_POOL; ++r) {
			const struct zmesh_radio_ir *rad = &nd->radios[r];
			const char *essid;
			struct zmesh_roam_cand_bss *cb;
			if (!rad->present || rad->disabled || rad->channel == 0U ||
			    !rad->bssid_verified || !zmesh_is_verified_unicast_bssid(rad->bssid))
				continue;
			essid = effective_radio_ssid(st, rad);
			if (!essid[0])
				continue;
			cb = &st->roam.cand_pool[cnt++];
			memset(cb, 0, sizeof(*cb));
			cb->slot = (uint8_t)(ni + 1U);
			memcpy(cb->owner_al, nd->al_mac, 6U);
			memcpy(cb->bssid, rad->bssid, 6U);
			(void)snprintf(cb->ssid, sizeof(cb->ssid), "%s", essid);
			(void)snprintf(cb->proto_id, sizeof(cb->proto_id), "%.19s", nd->proto_id);
			cb->band = rad->band;
			cb->channel = rad->channel;
			cb->bw_mhz = rad->bw_mhz ? rad->bw_mhz : 80U;
			cb->op_class = zmesh_calc_global_opclass(rad->band, rad->channel, cb->bw_mhz);
			cb->chan_util_pct = rad->chan_util_pct;
			cb->backhaul = nd->backhaul;
			cb->hops = nd->hops ? nd->hops : ((nd->backhaul == ZMESH_LINK_WIRED) ? 0U : 1U);
			cb->is_he = (!rad->htmode[0] || strncmp(rad->htmode, "HE", 2U) == 0 ||
				     strncmp(rad->htmode, "EHT", 3U) == 0);
			cb->has_11r = nd_11r;
			cb->est_sta_rssi_dbm = ZMESH_RSSI_INVALID;
		}
	}
	return cnt;
}

static void resolve_verified_node_src_bssid(const struct zmesh_node_ir *nd,
					    const uint8_t hint_bssid[6],
					    uint8_t hint_band,
					    uint8_t out_bssid[6])
{
	uint8_t r;

	if (hint_bssid && zmesh_is_verified_unicast_bssid(hint_bssid)) {
		memcpy(out_bssid, hint_bssid, 6U);
		return;
	}
	if (nd) {
		for (r = 0U; r < nd->radio_count && r < ZMESH_MAX_RADIOS; ++r) {
			if (nd->radios[r].band == hint_band && nd->radios[r].bssid_verified &&
			    zmesh_is_verified_unicast_bssid(nd->radios[r].bssid)) {
				memcpy(out_bssid, nd->radios[r].bssid, 6U);
				return;
			}
		}
		for (r = 0U; r < nd->radio_count && r < ZMESH_MAX_RADIOS; ++r) {
			if (nd->radios[r].bssid_verified &&
			    zmesh_is_verified_unicast_bssid(nd->radios[r].bssid)) {
				memcpy(out_bssid, nd->radios[r].bssid, 6U);
				return;
			}
		}
	}
	memset(out_bssid, 0, 6U);
}

static bool zmeshd_locate_sta_owner(const struct zmeshd_state *st,
				    const uint8_t sta_mac[6],
				    uint8_t *slot_out,
				    uint8_t src_bssid_out[6],
				    uint8_t *band_out)
{
	uint8_t lc, c;
	size_t ni;
	int best_node = -1;
	uint64_t best_seen = 0ULL;
	uint8_t best_bssid[6] = { 0 };
	uint8_t best_band = 1U;
	const struct zmesh_sta_track_entry *tr;

	if (!st || !sta_mac || zmesh_mac_is_zero(sta_mac))
		return false;

	for (lc = 0U; lc < st->local_hapd.client_count; ++lc) {
		const struct zmesh_client_ir *cl = &st->local_hapd.clients[lc];
		if (memcmp(cl->mac, sta_mac, 6U) == 0 &&
		    strcmp(cl->conn_type, "wired") != 0) {
			*slot_out = 0U;
			memcpy(src_bssid_out, cl->bssid, 6U);
			*band_out = (strcmp(cl->band, "2.4G") == 0) ? 0U :
				    ((strcmp(cl->band, "6G") == 0) ? 2U : 1U);
			return true;
		}
	}

	for (ni = 0U; ni < st->node_count && ni < ZMESH_MAX_NODES; ++ni) {
		const struct zmesh_node_ir *nd = &st->nodes[ni];
		if (!nd->online)
			continue;
		for (c = 0U; c < st->node_client_cnt[ni] && c < ZMESH_MAX_REMOTE_CLIENTS; ++c) {
			const struct zmesh_remote_sta *rs = &st->node_clients[ni][c];
			if (memcmp(rs->info.mac, sta_mac, 6U) == 0 &&
			    strcmp(rs->info.conn_type, "wired") != 0) {
				if (best_node < 0 || rs->last_seen_ms >= best_seen) {
					uint8_t b = (strcmp(rs->info.band, "2.4G") == 0) ? 0U :
						    ((strcmp(rs->info.band, "6G") == 0) ? 2U : 1U);
					best_node = (int)ni;
					best_seen = rs->last_seen_ms;
					best_band = b;
					resolve_verified_node_src_bssid(nd, rs->info.bssid, b, best_bssid);
				}
			}
		}
	}
	if (best_node >= 0) {
		*slot_out = (uint8_t)(best_node + 1);
		memcpy(src_bssid_out, best_bssid, 6U);
		*band_out = best_band;
		return true;
	}

	tr = zmeshd_roam_find_sta_const(&st->roam, sta_mac);
	if (tr && !tr->is_wired && !zmesh_mac_is_zero(tr->owner_al)) {
		if (!zmesh_mac_is_zero(st->net.local_mac) &&
		    memcmp(tr->owner_al, st->net.local_mac, 6U) == 0) {
			*slot_out = 0U;
			memcpy(src_bssid_out, tr->bssid, 6U);
			*band_out = tr->band;
			return true;
		}
		for (ni = 0U; ni < st->node_count && ni < ZMESH_MAX_NODES; ++ni) {
			if (st->nodes[ni].online &&
			    memcmp(st->nodes[ni].al_mac, tr->owner_al, 6U) == 0) {
				*slot_out = (uint8_t)(ni + 1U);
				resolve_verified_node_src_bssid(&st->nodes[ni], tr->bssid,
								tr->band, src_bssid_out);
				*band_out = tr->band;
				return true;
			}
		}
	}
	return false;
}

ZMESH_NOINLINE
static zmesh_err_t zmeshd_dispatch_unicast_steer(struct zmeshd_state *st,
						 uint8_t src_slot,
						 uint8_t src_band,
						 const uint8_t dst_owner_al[6],
						 const struct zmesh_roam_req_ir *rreq,
						 uint64_t now_ms)
{
	struct zmesh_mod_host_api hapi;
	struct zmesh_action_ir act;
	struct zmesh_node_ir *nd;
	const uint8_t *src_al;
	bool is_hard;
	uint8_t ci;
	zmesh_err_t rc;

	if (!st || !rreq)
		return ZMESH_ERR_INVAL;
	if (!is_valid_wireless_steer_target(st, rreq->dst_bssid))
		return ZMESH_ERR_INVAL;

	is_hard = ((rreq->steer_flags & ZMESH_STEER_F_HARD) != 0U);
	if (src_slot == 0U) {
		rc = zmeshd_local_hapd_send_btm(&st->local_hapd, rreq);
		src_al = st->net.local_mac;
	} else {
		size_t idx = (size_t)(src_slot - 1U);
		if (idx >= st->node_count || !st->nodes[idx].online)
			return ZMESH_ERR_NOENT;
		nd = &st->nodes[idx];
		src_al = nd->al_mac;

		memset(&act, 0, sizeof(act));
		act.kind           = ZMESH_ACT_STEER;
		act.band           = src_band;
		act.channel        = rreq->dst_channel;
		memcpy(act.sta_mac, rreq->sta_mac, 6U);
		memcpy(act.src_bssid, rreq->src_bssid, 6U);
		memcpy(act.target_bssid, rreq->dst_bssid, 6U);
		act.disassoc_timer = rreq->disassoc_timer;
		act.steer_flags    = rreq->steer_flags;
		act.cand_count     = (rreq->cand_count > ZMESH_MAX_BTM_CANDS) ?
				     ZMESH_MAX_BTM_CANDS : rreq->cand_count;
		for (ci = 0U; ci < act.cand_count; ++ci) {
			(void)snprintf(act.cand_nr_hex[ci], sizeof(act.cand_nr_hex[ci]),
				       "%s", rreq->cand_nr_hex[ci]);
		}

		build_host_api(st, &hapi);
		rc = zmeshd_ir_exec_action(&st->ir, &hapi, nd, &act);
		if (rc == ZMESH_ERR_UNSUPPORTED) {
			rc = zmeshd_ir_lower_roam(&st->ir, nd, rreq, &st->rpc_tx);
			if (rc == ZMESH_OK) {
				rc = zmeshd_net_send_l2(&st->net, st->rpc_tx.dst_mac,
							st->rpc_tx.ethertype,
							st->rpc_tx.buf, st->rpc_tx.len);
			}
		}
	}

	if (rc == ZMESH_OK) {
		zmeshd_roam_mark_btm_sent(&st->roam, rreq->sta_mac,
					  src_al, rreq->src_bssid,
					  dst_owner_al ? dst_owner_al : src_al,
					  rreq->dst_bssid, is_hard, now_ms);
	}
	return rc;
}

ZMESH_NOINLINE
static void zmeshd_run_roam_arbitrator_tick(struct zmeshd_state *st, uint64_t now_ms)
{
	size_t ccnt, pcnt, p;

	if (!st || st->role != ZMESH_ROLE_CONTROLLER || !st->roam_cfg.roam_11v)
		return;
	ccnt = zmeshd_collect_roam_cand_pool(st);
	pcnt = zmeshd_roam_arbitrate(&st->roam, st->roam.cand_pool, ccnt,
				     st->roam_cfg.roam_auto_steer,
				     st->roam_cfg.band_steering,
				     st->roam_cfg.roam_rssi_2g,
				     st->roam_cfg.roam_rssi_5g,
				     st->roam_cfg.roam_hysteresis,
				     st->effective_11r, now_ms,
				     st->roam.plan_scratch,
				     ZMESH_ROAM_MAX_PLANS_TICK);
	for (p = 0U; p < pcnt; ++p) {
		const struct zmesh_roam_steer_plan *pl = &st->roam.plan_scratch[p];
		(void)zmeshd_dispatch_unicast_steer(st, pl->src_slot, pl->src_band,
						    pl->dst_owner_al, &pl->req, now_ms);
	}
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
		return 0;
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

ZMESH_NOINLINE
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

ZMESH_NOINLINE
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

		if (t->type == ZMESH_TLV_ASSOC_STA_LINK_METRIC) {
			if (!zmesh_1905_parse_sta_link_metrics(t->val, t->len, &cli))
				continue;
			bname = resolve_band_for_bssid(&st->nodes[idx], cli.bssid);
			if (bname[0])
				(void)snprintf(cli.band, sizeof(cli.band), "%s", bname);
			host_report_client(st, st->nodes[idx].al_mac, &cli);
		} else if (t->type == ZMESH_TLV_EXT_ASSOC_STA_METRIC) {
			uint8_t smac[6], bmac[6];
			uint16_t dlm = 0U, ulm = 0U;
			uint8_t c, cnt;
			if (!zmesh_1905_parse_ext_sta_link_metrics(t->val, t->len,
								   smac, bmac, &dlm, &ulm))
				continue;
			/*
			 * TLV 0xC8 carries DL/UL rates only (no RSSI). Update rates in-place
			 * on already-tracked STAs without altering BSSID or triggering roam.
			 */
			if (node_has_verified_radio_bssids(&st->nodes[idx]) &&
			    !node_matches_radio_bssid(&st->nodes[idx], bmac)) {
				st->roam.unknown_bssid_dropped++;
				continue;
			}
			cnt = st->node_client_cnt[idx];
			for (c = 0U; c < cnt && c < ZMESH_MAX_REMOTE_CLIENTS; ++c) {
				struct zmesh_remote_sta *rs = &st->node_clients[idx][c];
				if (memcmp(rs->info.mac, smac, 6U) != 0)
					continue;
				if (dlm > 0U)
					rs->info.tx_mbps = dlm;
				if (ulm > 0U)
					rs->info.rx_mbps = ulm;
				rs->last_seen_ms = zmesh_mono_ms();
				{
					struct zmesh_sta_track_entry *tr =
						zmeshd_roam_find_sta(&st->roam, smac);
					if (tr && memcmp(tr->owner_al, st->nodes[idx].al_mac, 6U) == 0) {
						if (dlm > 0U)
							tr->tx_mbps = dlm;
						if (ulm > 0U)
							tr->rx_mbps = ulm;
					}
				}
				break;
			}
		}
	}
}

/*
 * Handle IEEE 1905.1 0x0001 Topology Notification + WFA Multi-AP TLV 0x92
 * Client Association Event with out-of-order Left guard (M1-T5, M1-R4).
 */
ZMESH_NOINLINE
static void handle_rx_topo_notification(struct zmeshd_state *st,
					const uint8_t src_mac[6],
					const struct zmesh_tlv_index *tlvs)
{
	struct zmesh_client_assoc_ev cev;
	struct zmesh_node_ir *nd;

	if (zmesh_1905_parse_client_assoc_event(tlvs, src_mac, &cev) != ZMESH_OK)
		return;
	if (zmesh_mac_is_zero(cev.al_mac) || zmesh_mac_is_zero(cev.sta_mac))
		return;

	nd = host_find_node(st, cev.al_mac);
	if (!nd && cev.joined)
		nd = host_find_or_add_node(st, cev.al_mac, "easymesh");
	if (!nd)
		return;

	if (cev.joined) {
		struct zmesh_client_ir cli;
		const char *bname = resolve_band_for_bssid(nd, cev.bssid);

		memset(&cli, 0, sizeof(cli));
		memcpy(cli.mac, cev.sta_mac, 6U);
		memcpy(cli.bssid, cev.bssid, 6U);
		(void)snprintf(cli.conn_type, sizeof(cli.conn_type), "wifi");
		if (bname[0])
			(void)snprintf(cli.band, sizeof(cli.band), "%s", bname);
		cli.source_bit = ZMESH_CLI_SRC_1905_ASSOC;
		host_report_client(st, nd->al_mac, &cli);
	} else {
		/*
		 * Out-of-order Left guard (R-RM003, M1-R4):
		 * ONLY inspect the reporting node (cev.al_mac), and ONLY remove if
		 * the recorded BSSID on that node still matches cev.bssid!
		 * Never touch a STA that already joined another node or band.
		 */
		int idx = find_node_idx(st, cev.al_mac);
		uint8_t c = 0U;

		if (idx < 0)
			return;
		zmeshd_roam_notify_sta_left(&st->roam, cev.al_mac, cev.sta_mac, cev.bssid);
		while (c < st->node_client_cnt[idx]) {
			struct zmesh_remote_sta *sta = &st->node_clients[idx][c];
			if (memcmp(sta->info.mac, cev.sta_mac, 6U) == 0 &&
			    (zmesh_mac_is_zero(cev.bssid) ||
			     zmesh_mac_is_zero(sta->info.bssid) ||
			     memcmp(sta->info.bssid, cev.bssid, 6U) == 0)) {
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

static void age_nodes(struct zmeshd_state *st, uint64_t now_ms)
{
	size_t i;

	for (i = 0U; i < st->node_count; ++i) {
		if (st->nodes[i].online &&
		    now_ms > st->nodes[i].last_seen_ms &&
		    now_ms - st->nodes[i].last_seen_ms > ZMESH_NODE_TIMEOUT_MS) {
			st->nodes[i].online = false;
			/*
			 * An OpenWrt node keeps its settings in UCI. Sending FT
			 * again would write the whole Wi-Fi profile there and
			 * restart its Wi-Fi.
			 */
			if (strcmp(st->nodes[i].proto_id, "owrt_ubus") != 0)
				ft_push_forget(st, i);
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

/* Is there a Wi-Fi profile to hand out? Not on a unit nobody has set up. */
static bool profile_is_set(const struct zmeshd_state *st)
{
	return st->intent.passphrase[0] != '\0' || strcmp(st->intent.ssid, "ZMesh") != 0;
}

#ifndef ZMESH_NO_WSC
static bool enrolled_has(const struct zmeshd_state *st, const uint8_t mac[6])
{
	size_t i;

	if (!st || !mac || zmesh_mac_is_zero(mac))
		return false;
	for (i = 0U; i < st->enrolled_count; ++i) {
		if (memcmp(st->enrolled[i], mac, 6U) == 0)
			return true;
	}
	return false;
}

ZMESH_NOINLINE
static void enrolled_save(const struct zmeshd_state *st)
{
	char dir[160], tmp[180], line[24];
	char *slash;
	int fd;
	size_t i;

	if (!st || !st->enroll_path[0])
		return;
	(void)snprintf(dir, sizeof(dir), "%s", st->enroll_path);
	slash = strrchr(dir, '/');
	if (slash && slash != dir) {
		*slash = '\0';
		(void)mkdir(dir, 0700);
	}
	(void)snprintf(tmp, sizeof(tmp), "%.168s.tmp", st->enroll_path);
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		return;
	for (i = 0U; i < st->enrolled_count; ++i) {
		int n = snprintf(line, sizeof(line), "%02x:%02x:%02x:%02x:%02x:%02x\n",
				 st->enrolled[i][0], st->enrolled[i][1], st->enrolled[i][2],
				 st->enrolled[i][3], st->enrolled[i][4], st->enrolled[i][5]);
		if (n > 0 && write(fd, line, (size_t)n) != (ssize_t)n) {
			(void)close(fd);
			(void)unlink(tmp);
			return;
		}
	}
	if (close(fd) != 0) {
		(void)unlink(tmp);
		return;
	}
	(void)rename(tmp, st->enroll_path);
}

ZMESH_NOINLINE
static __attribute__((unused)) void enrolled_load(struct zmeshd_state *st)
{
	FILE *fp;
	char line[64];

	if (!st || !st->enroll_path[0])
		return;
	fp = fopen(st->enroll_path, "r");
	if (!fp)
		return;
	while (fgets(line, sizeof(line), fp) && st->enrolled_count < ZMESH_MAX_NODES) {
		uint8_t mac[6];
		char *nl = strpbrk(line, "\r\n");
		if (nl)
			*nl = '\0';
		if (zmesh_parse_mac(line, mac) && !zmesh_mac_is_zero(mac) &&
		    !enrolled_has(st, mac)) {
			memcpy(st->enrolled[st->enrolled_count++], mac, 6U);
		}
	}
	fclose(fp);
}

ZMESH_NOINLINE
static void enrolled_add(struct zmeshd_state *st, const uint8_t mac[6])
{
	if (!st || !mac || zmesh_mac_is_zero(mac) || enrolled_has(st, mac))
		return;
	if (st->enrolled_count >= ZMESH_MAX_NODES)
		return;
	memcpy(st->enrolled[st->enrolled_count++], mac, 6U);
	enrolled_save(st);
}

ZMESH_NOINLINE
static void enrolled_remove(struct zmeshd_state *st, const uint8_t mac[6])
{
	size_t i;

	if (!st || !mac)
		return;
	for (i = 0U; i < st->enrolled_count; ++i) {
		if (memcmp(st->enrolled[i], mac, 6U) == 0) {
			if (i + 1U < st->enrolled_count) {
				memmove(st->enrolled[i], st->enrolled[i + 1U],
					(st->enrolled_count - i - 1U) * 6U);
			}
			st->enrolled_count--;
			enrolled_save(st);
			return;
		}
	}
}

static bool wsc_is_trusted_port(const struct zmeshd_state *st, const char *ifname)
{
	size_t i;

	if (!st || !ifname || !ifname[0])
		return false;
	for (i = 0U; i < st->trusted_port_count; ++i) {
		if (strcmp(st->trusted_ports[i], ifname) == 0)
			return true;
	}
	return false;
}

ZMESH_NOINLINE
static bool wsc_bridge_port_of_mac(const char *bridge, const uint8_t mac[6],
				   char *port_out, size_t port_sz)
{
	const char *sys_root = getenv("ZMESH_SYSFS_ROOT");
	char path[256], buf[32];
	unsigned long max_age_cs = 30000UL;
	uint16_t found_port = 0U;
	bool found = false;
	FILE *fp;
	DIR *dir;
	struct dirent *de;

	if (!bridge || !bridge[0] || !mac || !port_out || port_sz < 2U)
		return false;
	if (!sys_root)
		sys_root = "";
	port_out[0] = '\0';

	(void)snprintf(path, sizeof(path), "%.96s/sys/class/net/%.31s/bridge/ageing_time",
		       sys_root, bridge);
	fp = fopen(path, "r");
	if (fp) {
		if (fgets(buf, sizeof(buf), fp)) {
			unsigned long v = strtoul(buf, NULL, 10);
			if (v > 0UL)
				max_age_cs = v;
		}
		fclose(fp);
	}

	(void)snprintf(path, sizeof(path), "%.96s/sys/class/net/%.31s/brforward",
		       sys_root, bridge);
	fp = fopen(path, "rb");
	if (!fp)
		return false;
	for (;;) {
		uint8_t rec[16];
		uint32_t age_cs = 0U;
		if (fread(rec, 1U, sizeof(rec), fp) != sizeof(rec))
			break;
		if (memcmp(rec, mac, 6U) != 0)
			continue;
		if (rec[7] != 0U) /* is_local */
			continue;
		memcpy(&age_cs, rec + 8, sizeof(age_cs));
		if ((unsigned long)age_cs >= max_age_cs)
			continue;
		found_port = (uint16_t)rec[6] | (uint16_t)((uint16_t)rec[12] << 8);
		found = (found_port > 0U);
		if (found)
			break;
	}
	fclose(fp);
	if (!found)
		return false;

	(void)snprintf(path, sizeof(path), "%.96s/sys/class/net/%.31s/brif",
		       sys_root, bridge);
	dir = opendir(path);
	if (!dir)
		return false;
	while ((de = readdir(dir)) != NULL) {
		char ppath[320];
		FILE *pfp;
		unsigned long pno;

		if (de->d_name[0] == '.')
			continue;
		(void)snprintf(ppath, sizeof(ppath), "%.240s/%.48s/port_no", path, de->d_name);
		pfp = fopen(ppath, "r");
		if (!pfp)
			continue;
		if (fgets(buf, sizeof(buf), pfp)) {
			pno = strtoul(buf, NULL, 0);
			if (pno == (unsigned long)found_port) {
				size_t nl = strnlen(de->d_name, port_sz - 1U);

				memcpy(port_out, de->d_name, nl);
				port_out[nl] = '\0';
				fclose(pfp);
				closedir(dir);
				return true;
			}
		}
		fclose(pfp);
	}
	closedir(dir);
	return false;
}

/* Ours without a pairing window: gate off, enrolled, or on a trusted bridge port */
static bool wsc_peer_is_ours(const struct zmeshd_state *st, const uint8_t src_mac[6])
{
	char port[32];

	if (!st->wps_gate || enrolled_has(st, src_mac))
		return true;
	return st->trusted_port_count > 0U &&
	       wsc_bridge_port_of_mac(st->bridge, src_mac, port, sizeof(port)) &&
	       wsc_is_trusted_port(st, port);
}

/*
 * Would the WSC gate admit src_mac right now? Same rules as wsc_m1_admit()
 * without its side effects (no enrolment, no logging): gate off, pairing
 * window open, enrolled, or seen on a trusted bridge port.
 */
static bool host_peer_admitted(void *host_ctx, const uint8_t src_mac[6])
{
	struct zmeshd_state *st = (struct zmeshd_state *)host_ctx;

	if (!st || !src_mac)
		return false;
	if (st->pair_until_ms > 0ULL && zmesh_mono_ms() < st->pair_until_ms)
		return true;
	return wsc_peer_is_ours(st, src_mac);
}

ZMESH_NOINLINE
static bool wsc_m1_admit(struct zmeshd_state *st, const uint8_t src_mac[6],
			 const uint8_t enrollee_mac[6], const char **reason_out)
{
	const uint8_t *target = (enrollee_mac && !zmesh_mac_is_zero(enrollee_mac)) ?
				enrollee_mac : src_mac;
	uint64_t now = zmesh_mono_ms();
	bool pairing_open = (st->pair_until_ms > 0ULL && now < st->pair_until_ms);
	char port[32];
	size_t i, slot = 0U;
	uint64_t oldest_ts = UINT64_MAX;
	bool should_log = true;

	if (!st->wps_gate) {
		if (reason_out)
			*reason_out = "gate_off";
		return true;
	}
	if (pairing_open) {
		enrolled_add(st, target);
		if (reason_out)
			*reason_out = "pairing";
		return true;
	}
	if (enrolled_has(st, target) || enrolled_has(st, src_mac)) {
		if (reason_out)
			*reason_out = "enrolled";
		return true;
	}
	if (st->trusted_port_count > 0U &&
	    wsc_bridge_port_of_mac(st->bridge, src_mac, port, sizeof(port)) &&
	    wsc_is_trusted_port(st, port)) {
		enrolled_add(st, target);
		if (reason_out)
			*reason_out = "trusted_port";
		return true;
	}

	/* 4-slot per-MAC rate limiter (10s window) to avoid log flood */
	for (i = 0U; i < 4U; ++i) {
		if (st->wsc_deny_ts[i] != 0ULL &&
		    memcmp(st->wsc_deny_macs[i], src_mac, 6U) == 0) {
			if (now < st->wsc_deny_ts[i] + 10000ULL)
				should_log = false;
			else
				st->wsc_deny_ts[i] = now;
			slot = 4U;
			break;
		}
		if (st->wsc_deny_ts[i] < oldest_ts) {
			oldest_ts = st->wsc_deny_ts[i];
			slot = i;
		}
	}
	if (slot < 4U) {
		memcpy(st->wsc_deny_macs[slot], src_mac, 6U);
		st->wsc_deny_ts[slot] = now;
	}
	if (should_log) {
		fprintf(stderr,
			"zmeshd: WSC M1 rejected (wps_gate_1905=1, pairing closed) src=%02x:%02x:%02x:%02x:%02x:%02x\n",
			src_mac[0], src_mac[1], src_mac[2], src_mac[3], src_mac[4], src_mac[5]);
	}
	if (reason_out)
		*reason_out = "denied";
	return false;
}

/*
 * Stock ZTE agents (G1615 multiapd) send one M1 per radio band and learn
 * one fronthaul BSS per WSC TLV of the M2, in TLV order; that order is the
 * "SSID index" of their ACD vendor queries (proto_zte_oem.c). Answer such
 * an M1 with every BSS of that band from st->fh, so the M2 and the ACD
 * replies come from the same table. A peer counts as ZTE by its M1
 * manufacturer, a ZTE OUI TLV in the M1, or an earlier ZTE OUI frame.
 * Other agents, and M1s naming several bands (zmesh-agent sends 0x03),
 * keep the single-TLV M2, and so does everyone with zte_acd off. Returns
 * true when sent.
 */
static bool wsc_peer_is_zte(const struct zmeshd_state *st, const uint8_t src_mac[6],
			    const struct zmesh_tlv_index *tlvs)
{
	static const uint8_t zte_oui[3] = { 0x00, 0x19, 0xC6 };
	const struct zmesh_tlv_span *vt;
	int idx;

	if (strncasecmp(st->wsc_sess.peer_vendor, "ZTE", 3U) == 0)
		return true;
	/* ZTE OUI vendor TLV in the M1 CMDU (not a ZWRT "ZML2" one) */
	vt = tlvs ? zmesh_tlv_find_vendor(tlvs, zte_oui) : NULL;
	if (vt && !(vt->len >= 7U && memcmp(vt->val + 3, "ZML2", 4U) == 0))
		return true;
	/* Node already seen through ZTE OUI frames (zte_oem sets vendor "ZTE") */
	idx = find_node_idx(st, src_mac);
	return idx >= 0 && strcmp(st->nodes[idx].vendor, "ZTE") == 0;
}

/*
 * M2 Manufacturer for a stock ZTE agent. multiapd (acd_client.c) enters
 * its ACD vendor phase after the M2 only when the M2 Manufacturer equals
 * (strcmp) an entry of its ZTE manufacturer list, which holds its own
 * manufacturer; with any other value it skips the vendor phase and
 * enables its SSIDs by default. So echo the agent's own M1 Manufacturer;
 * when the M1 carried none, keep "ZWRT" (NULL).
 */
static const char *wsc_m2_manufacturer(const struct zmeshd_state *st)
{
	return st->wsc_sess.peer_vendor[0] ? st->wsc_sess.peer_vendor : NULL;
}

/*
 * One intent per BSS of fronthaul band @band, in table order. Each already
 * holds that band's credentials, so split_band is cleared: otherwise
 * wsc_build_m2_attrs() would swap every BSS (Guest, IoT) for the primary
 * 5G SSID on a 5G M1. Returns the BSS count, 0 when there is none.
 */
static unsigned int wsc_band_intents(struct zmeshd_state *st, unsigned int band,
				     struct zmesh_intent_ir *in)
{
	const struct zmesh_host_band *hb;
	unsigned int i;

	fronthaul_rebuild(st);
	hb = &st->fh.band[band];
	if (hb->bss_count == 0U || hb->bss_count > ZMESH_HOST_BSS_MAX)
		return 0U;
	for (i = 0U; i < hb->bss_count; ++i) {
		in[i] = st->intent;
		(void)snprintf(in[i].ssid, sizeof(in[i].ssid), "%s", hb->bss[i].ssid);
		(void)snprintf(in[i].passphrase, sizeof(in[i].passphrase), "%s",
			       hb->bss[i].passphrase);
		in[i].akm_mask = hb->bss[i].akm_mask;
		in[i].split_band = false;
	}
	return hb->bss_count;
}

static bool wsc_m2_per_band(struct zmeshd_state *st, const uint8_t src_mac[6],
			    const uint8_t ruid[6], uint16_t mid,
			    const struct zmesh_tlv_index *tlvs)
{
	struct zmesh_intent_ir *in = st->m2_intents;
	uint8_t rf = st->wsc_sess.peer_rf_bands;
	unsigned int band, n;
	size_t len = 0U;
	int rc;

	if (!st->fh_cfg.zte_acd || !wsc_peer_is_zte(st, src_mac, tlvs))
		return false;
	/* WSC RF Bands: 0x01 2.4G, 0x02 5G (stock ACD knows only these two) */
	if (rf == 0x01U)
		band = 0U;
	else if (rf == 0x02U)
		band = 1U;
	else
		return false;
	n = wsc_band_intents(st, band, in);
	if (n == 0U)
		return false;
	if (zmesh_wsc_build_m2_tlvs(&st->wsc_sess, ruid, in, n, rf, wsc_m2_manufacturer(st),
				    st->m2_tlv_buf, sizeof(st->m2_tlv_buf), &len) != ZMESH_OK) {
		zmesh_wipe_secret(in, sizeof(st->m2_intents));
		return false;
	}
	zmesh_wipe_secret(in, sizeof(st->m2_intents));
	rc = host_send_cmdu_frag(st, src_mac, ZMESH_CMDU_AP_AUTOCFG_WSC, mid, 0U,
				 st->m2_tlv_buf, len);
	zmesh_wipe_secret(st->m2_tlv_buf, len);
	fprintf(stderr, "zmeshd: WSC M2 tx band=%s bss=%u len=%zu acd=%d rc=%d\n",
		band_name((uint8_t)band), n, len, wsc_m2_manufacturer(st) != NULL, rc);
	return rc == (int)ZMESH_OK;
}

static bool wsc_m1_has_cap(const struct zmesh_tlv_index *tlvs, uint32_t cap)
{
	struct zmesh_ext_caps_msg caps;
	size_t plen = 0U;
	const uint8_t *p = zmesh_ext_find_sub(tlvs, ZMESH_EXT_SUB_CAPS, NULL, &plen);

	return p && zmesh_ext_parse_caps(p, plen, &caps) == ZMESH_OK &&
	       (caps.caps_bitmap & cap) != 0U;
}

/*
 * zmesh-agent sends one M1 for all its radios. With different names or keys
 * for 2.4G and 5G a single WSC TLV would put the 2.4G ones on every radio, so
 * an agent that says it takes one TLV per band gets two: 2.4G, and 5G with 6G
 * (a third one does not fit the frame). Fills in[] and rf[], returns false
 * when one TLV is right.
 */
static bool wsc_m2_split(const struct zmeshd_state *st, const struct zmesh_tlv_index *tlvs,
			 struct zmesh_intent_ir in[2], uint8_t rf[2])
{
	const struct zmesh_intent_ir *cfg = &st->intent;
	uint8_t bands = st->wsc_sess.peer_rf_bands;

	if (bands == 0U)
		bands = 0x03U;
	if (!cfg->split_band || !cfg->ssid_5g[0] ||
	    (bands & 0x01U) == 0U || (bands & 0x06U) == 0U)
		return false;
	if (!wsc_m1_has_cap(tlvs, ZMESH_EXT_CAP_WSC_PER_BAND))
		return false;

	in[0] = *cfg;
	in[0].split_band = false;
	in[1] = in[0];
	(void)snprintf(in[1].ssid, sizeof(in[1].ssid), "%s", cfg->ssid_5g);
	if (cfg->passphrase_5g[0])
		(void)snprintf(in[1].passphrase, sizeof(in[1].passphrase), "%s",
			       cfg->passphrase_5g);
	if (cfg->akm_mask_5g != 0U)
		in[1].akm_mask = cfg->akm_mask_5g;
	rf[0] = 0x01U;
	rf[1] = bands & 0x06U;
	return true;
}

/* Node idx got an M2 for @bands: no more Renews for these (renew_tick) */
static void renew_note_m2(struct zmeshd_state *st, int idx, uint8_t bands)
{
	uint64_t next = zmesh_mono_ms() + ZMESH_RENEW_WAIT_MS;
	struct zmesh_node_renew *r;

	if (idx < 0)
		return;
	r = &st->node_renew[idx];
	r->bands  |= bands;
	r->all_bss = bands != ZMESH_RENEW_BANDS;
	/* The M1 of the other band may be on its way */
	if (r->next_ms < next)
		r->next_ms = next;
}

/*
 * An M2 for @bands went out to node widx: count it, send FT again (the agent
 * applies the M2 with 11r off) and ask for the topology. Whether the M2
 * arrived is not known: asking again after a lost one is up to the agent.
 */
static void wsc_m2_sent(struct zmeshd_state *st, const uint8_t src_mac[6], int widx,
			uint8_t bands)
{
	uint8_t *txbuf = st->tx_frag_buf;
	size_t txlen = 0U;
	int sidx = find_node_idx(st, src_mac);

	st->wsc_handshakes++;
	/* An M1 may name another MAC than its sender: that one is done as well */
	if (sidx >= 0 && widx != sidx)
		renew_note_m2(st, widx, ZMESH_RENEW_BANDS);
	renew_note_m2(st, sidx >= 0 ? sidx : widx, bands);
	if (widx >= 0)
		ft_push_forget(st, (size_t)widx);
	if (zmesh_1905_build_topo_query(txbuf, sizeof(st->tx_frag_buf),
					&txlen, ++st->mid_seq) == ZMESH_OK)
		(void)zmeshd_net_send_l2(&st->net, src_mac, ZMESH_ETH_P_1905,
					 txbuf, txlen);
}

ZMESH_NOINLINE
static void handle_rx_wsc_m1(struct zmeshd_state *st, const uint8_t src_mac[6],
			     uint16_t mid, const struct zmesh_tlv_index *tlvs)
{
	const struct zmesh_tlv_span *wsc = zmesh_tlv_find(tlvs, ZMESH_TLV_WSC);
	const struct zmesh_tlv_span *rbc = zmesh_tlv_find(tlvs, ZMESH_TLV_AP_RADIO_BASIC_CAPS);
	const struct zmesh_tlv_span *rid = zmesh_tlv_find(tlvs, ZMESH_TLV_AP_RADIO_ID);
	const uint8_t *ruid = (rbc && rbc->len >= 6U) ? rbc->val :
			      ((rid && rid->len >= 6U) ? rid->val : st->net.local_mac);
	uint8_t *txbuf = st->tx_frag_buf;
	size_t txlen = 0U;
	int widx;
	uint8_t bands = ZMESH_RENEW_BANDS;
	const char *admit_reason = NULL;
	uint8_t rf[2];

	if (!wsc || zmesh_wsc_parse_m1_tlv(wsc->val, wsc->len, &st->wsc_sess) != ZMESH_OK)
		return;

	if (!wsc_m1_admit(st, src_mac, st->wsc_sess.enrollee_mac, &admit_reason)) {
		zmesh_wsc_session_clear(&st->wsc_sess);
		return;
	}

	memset(&st->rx_wnode, 0, sizeof(st->rx_wnode));
	memcpy(st->rx_wnode.al_mac,
	       !zmesh_mac_is_zero(st->wsc_sess.enrollee_mac) ?
	       st->wsc_sess.enrollee_mac : src_mac, 6U);
	st->rx_wnode.role = ZMESH_ROLE_AGENT;
	st->rx_wnode.backhaul = ZMESH_LINK_WIRED;
	st->rx_wnode.light_state = -1;
	if (st->wsc_sess.peer_vendor[0])
		(void)snprintf(st->rx_wnode.vendor, sizeof(st->rx_wnode.vendor), "%s",
			       st->wsc_sess.peer_vendor);
	if (st->wsc_sess.peer_model[0])
		(void)snprintf(st->rx_wnode.model, sizeof(st->rx_wnode.model), "%s",
			       st->wsc_sess.peer_model);
	if (st->wsc_sess.peer_serial[0])
		(void)snprintf(st->rx_wnode.serial_number, sizeof(st->rx_wnode.serial_number),
			       "%s", st->wsc_sess.peer_serial);
	widx = upsert_node_idx(st, &st->rx_wnode, NULL);
	/*
	 * An M2 with the untouched profile would open a network "ZMesh" on the
	 * agent, bridged into this LAN. Once a profile is set, renew_tick() asks
	 * the node for a new M1.
	 */
	if (!profile_is_set(st)) {
		fprintf(stderr, "zmeshd: WSC M1 from %02x:%02x:%02x:%02x:%02x:%02x not answered, no Wi-Fi profile set\n",
			src_mac[0], src_mac[1], src_mac[2], src_mac[3], src_mac[4], src_mac[5]);
		zmesh_wsc_session_clear(&st->wsc_sess);
		return;
	}
	/* Stock ZTE runs WSC per band; other agents answer any Renew for all radios */
	if ((st->wsc_sess.peer_rf_bands == ZMESH_RENEW_2G ||
	     st->wsc_sess.peer_rf_bands == ZMESH_RENEW_5G) && wsc_peer_is_zte(st, src_mac, tlvs))
		bands = st->wsc_sess.peer_rf_bands;

	fprintf(stderr,
		"zmeshd: WSC M1 rx src=%02x:%02x:%02x:%02x:%02x:%02x ruid=%02x:%02x:%02x:%02x:%02x:%02x(%s) auth=0x%04x rf=0x%02x m1=%zu\n",
		src_mac[0], src_mac[1], src_mac[2], src_mac[3], src_mac[4], src_mac[5],
		ruid[0], ruid[1], ruid[2], ruid[3], ruid[4], ruid[5],
		(rbc && rbc->len >= 6U) ? "0x85" : ((rid && rid->len >= 6U) ? "0x82" : "fallback"),
		(unsigned)st->wsc_sess.peer_auth_flags,
		(unsigned)st->wsc_sess.peer_rf_bands,
		st->wsc_sess.m1_len);

	/* With the gate off nobody has admitted this node: no key for it */
	if (st->wps_gate && wsc_m1_has_cap(tlvs, ZMESH_EXT_CAP_BACKHAUL)) {
		int sidx = find_node_idx(st, src_mac);

		st->wsc_sess.bh = st->bh;
		if (sidx >= 0 || widx >= 0)
			st->node_renew[sidx >= 0 ? sidx : widx].bh = true;
	}

	if (wsc_m2_per_band(st, src_mac, ruid, mid, tlvs)) {
		wsc_m2_sent(st, src_mac, widx, bands);
	} else if (wsc_m2_split(st, tlvs, st->m2_intents, rf)) {
		if (zmesh_wsc_build_m2_multi_cmdu(&st->wsc_sess, ruid, st->m2_intents, rf, 2U,
						  mid, NULL, txbuf, sizeof(st->tx_frag_buf),
						  &txlen) == ZMESH_OK) {
			fprintf(stderr, "zmeshd: WSC M2 tx len=%zu ssid=%s, rf=0x%02x ssid=%s\n",
				txlen, st->m2_intents[0].ssid, (unsigned)rf[1],
				st->m2_intents[1].ssid);
			(void)zmeshd_net_send_l2(&st->net, src_mac, ZMESH_ETH_P_1905, txbuf, txlen);
			wsc_m2_sent(st, src_mac, widx, ZMESH_RENEW_BANDS);
		}
		zmesh_wipe_secret(st->m2_intents, sizeof(st->m2_intents));
	} else if (zmesh_wsc_build_m2_cmdu(&st->wsc_sess, ruid, &st->intent, mid, NULL,
				    txbuf, sizeof(st->tx_frag_buf), &txlen) == ZMESH_OK) {
		const char *log_ssid = st->intent.ssid;
		uint8_t log_akm = st->intent.akm_mask;

		if (st->intent.split_band) {
			if (st->wsc_sess.peer_rf_bands == 0x04U && st->intent.ssid_5gh[0]) {
				log_ssid = st->intent.ssid_5gh;
				if (st->intent.akm_mask_5gh != 0U)
					log_akm = st->intent.akm_mask_5gh;
			} else if ((st->wsc_sess.peer_rf_bands == 0x02U ||
				    st->wsc_sess.peer_rf_bands == 0x04U) &&
				   st->intent.ssid_5g[0]) {
				log_ssid = st->intent.ssid_5g;
				if (st->intent.akm_mask_5g != 0U)
					log_akm = st->intent.akm_mask_5g;
			}
		}
		fprintf(stderr, "zmeshd: WSC M2 tx len=%zu ssid=%s akm=0x%x\n",
			txlen, log_ssid, (unsigned)log_akm);
		(void)zmeshd_net_send_l2(&st->net, src_mac, ZMESH_ETH_P_1905, txbuf, txlen);
		wsc_m2_sent(st, src_mac, widx, bands);
	}
	zmesh_wsc_session_clear(&st->wsc_sess);
}
#endif

ZMESH_NOINLINE
static zmesh_err_t process_rx_cmdu(struct zmeshd_state *st,
				   const uint8_t src_mac[6], const uint8_t dst_mac[6],
				   uint16_t ethertype,
				   const uint8_t *payload, size_t payload_len,
				   struct zmesh_ir_event *ev_out)
{
	struct zmesh_cmdu_hdr hdr;
	struct zmesh_rx_frame rx;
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

		rc = zmesh_tlv_scan(tlv_buf, tlv_len, &st->rx_tlvs);
		if (rc != ZMESH_OK)
			return rc;
		rx.msg_type = hdr.msg_type;
		rx.tlvs     = &st->rx_tlvs;

		for (i = 0U; i < st->rx_tlvs.count; ++i) {
			if (st->rx_tlvs.items[i].type == ZMESH_TLV_VENDOR_SPECIFIC &&
			    st->rx_tlvs.items[i].len >= 3U) {
				vt = &st->rx_tlvs.items[i];
				memcpy(rx.oui, vt->val, 3U);
				rx.has_oui = true;
				break;
			}
		}

		if (hdr.msg_type == ZMESH_CMDU_TOPO_NOTIFICATION)
			handle_rx_topo_notification(st, src_mac, &st->rx_tlvs);
		else if (hdr.msg_type == ZMESH_CMDU_CLIENT_STEER_BTM) {
			struct zmesh_btm_report_ev bev;
			if (zmesh_1905_parse_btm_report(&st->rx_tlvs, &bev) == ZMESH_OK) {
				zmeshd_roam_on_btm_report(
					&st->roam, bev.sta_mac, bev.status_code,
					bev.has_target_bssid ? bev.target_bssid : NULL,
					zmesh_mono_ms());
			}
			return ZMESH_OK;
		} else if (hdr.msg_type == ZMESH_CMDU_AP_METRICS_RESP ||
			   hdr.msg_type == ZMESH_CMDU_ASSOC_STA_METRICS_R) {
			int midx = find_node_idx(st, src_mac);
			if (midx >= 0) {
				st->nodes[midx].last_seen_ms = zmesh_mono_ms();
				parse_sta_link_metrics_tlvs(st, midx, &st->rx_tlvs);
			}
			return ZMESH_OK;
		}
	}

	rc = zmeshd_ir_translate_rx(&st->ir, &rx, &st->rx_ev);
	if (rc == ZMESH_OK) {
		bool is_new = false;
		int idx = upsert_node_idx(st, &st->rx_ev.node, &is_new);
		if (idx >= 0 && ethertype == ZMESH_ETH_P_1905) {
			parse_assoc_clients_tlv(st, idx, &st->rx_tlvs);
			if (hdr.msg_type == ZMESH_CMDU_ASSOC_STA_METRICS_R ||
			    hdr.msg_type == ZMESH_CMDU_AP_METRICS_RESP)
				parse_sta_link_metrics_tlvs(st, idx, &st->rx_tlvs);
			if (is_new && st->role == ZMESH_ROLE_CONTROLLER &&
			    strcmp(st->nodes[idx].proto_id, "tplink_tpds") != 0)
				send_topo_query_to(st, src_mac);
		}
		if (ev_out)
			*ev_out = st->rx_ev;
	}

	if (ethertype == ZMESH_ETH_P_1905 && st->role == ZMESH_ROLE_CONTROLLER) {
		uint8_t *txbuf = st->tx_frag_buf;
		size_t txlen = 0U;
		struct zmesh_ext_caps_msg ext;
		bool has_ext = false;

		fill_ctrl_ext_caps(st, &ext, &has_ext);

		if (hdr.msg_type == ZMESH_CMDU_AP_AUTOCFG_SEARCH) {
			const struct zmesh_tlv_span *fb =
				zmesh_tlv_find(&st->rx_tlvs, ZMESH_TLV_AUTOCFG_FREQ_BAND);
			uint8_t band = (fb && fb->len >= 1U) ? fb->val[0] : ZMESH_1905_BAND_5G;
			if (zmesh_1905_build_autocfg_resp(txbuf, sizeof(st->tx_frag_buf), &txlen,
							  hdr.mid, band,
							  has_ext ? &ext : NULL) == ZMESH_OK) {
				(void)zmeshd_net_send_l2(&st->net, src_mac, ZMESH_ETH_P_1905,
							 txbuf, txlen);
			}
		} else if (hdr.msg_type == ZMESH_CMDU_TOPO_QUERY) {
			/* host_send_cmdu_frag() uses st->tx_frag_buf as its frame
			 * buffer, so build the TLV template in st->topo_resp_tlvs
			 * (kept in zmeshd_state rather than stack to stay under
			 * -Wframe-larger-than=1536) to avoid memcpy() overlap. */
			if (zmesh_1905_build_ctrl_topo_resp_tlvs(
					st->topo_resp_tlvs, sizeof(st->topo_resp_tlvs), &txlen,
					st->net.local_mac,
					st->local_hapd.radios, st->local_hapd.radio_count,
					st->local_hapd.clients, st->local_hapd.client_count,
					has_ext ? &ext : NULL) == ZMESH_OK) {
				(void)host_send_cmdu_frag(st, src_mac, ZMESH_CMDU_TOPO_RESPONSE,
							  hdr.mid, 0U, st->topo_resp_tlvs, txlen);
			}
		}
#ifndef ZMESH_NO_WSC
		else if (hdr.msg_type == ZMESH_CMDU_AP_AUTOCFG_WSC) {
			handle_rx_wsc_m1(st, src_mac, hdr.mid, &st->rx_tlvs);
		}
#endif
	}
	return rc;
}

static const char *backhaul_name(zmesh_backhaul_tier_t b)
{
	switch (b) {
	case ZMESH_LINK_WIRED:      return "ethernet";
	case ZMESH_LINK_WIFI_4ADDR: return "wifi_4addr";
	case ZMESH_LINK_WIFI_MTK_IE:return "wifi_ie";
	case ZMESH_LINK_L2TUN:      return "l2tun";
	case ZMESH_LINK_80211S:     return "80211s";
	default:                    return "ethernet";
	}
}

ZMESH_NOINLINE
static bool append_node_clients_json(const struct zmesh_remote_sta *clients,
				     uint8_t cnt, char *out, size_t out_sz,
				     size_t *pos_io)
{
	size_t pos = *pos_io;
	uint8_t c;

	for (c = 0U; c < cnt && c < ZMESH_MAX_REMOTE_CLIENTS; ++c) {
		const struct zmesh_client_ir *ci = &clients[c].info;
		char smac[18], sbss[18], cip[64], chost[128], ctype[24];
		char cband[24], cvap[32], cport[32], cphy[32];
		int n;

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
			     "\"signal\":%d,\"tx_mbps\":%u,\"rx_mbps\":%u,"
			     "\"online_sec\":%u,\"roam_count\":%u}",
			     (c > 0U) ? "," : "", smac, sbss, cip,
			     chost, ctype, cband, cvap, cport, cphy,
			     (int)ci->signal_dbm, (unsigned)ci->tx_mbps,
			     (unsigned)ci->rx_mbps, (unsigned)ci->online_sec,
			     (unsigned)ci->roam_count);
		if (n < 0 || (size_t)n >= out_sz - pos - 8U)
			return false;
		pos += (size_t)n;
	}
	*pos_io = pos;
	return true;
}

ZMESH_NOINLINE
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
		uint8_t p, r;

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

		if (!append_node_clients_json(st->node_clients[i], st->node_client_cnt[i],
					      out, out_sz, &pos)) {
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

/*
 * role=auto: nothing resolves it to controller or agent. The 1905 registrar
 * parts (Search and WSC M1 answers, topology and telemetry polling) only run
 * on role=controller, so such a unit sends no Renew either: agents would pin
 * it as their controller and send M1s nobody answers.
 */
static bool send_autocfg_renew(struct zmeshd_state *st, const uint8_t dst_mac[6], uint8_t rf)
{
	static const uint8_t bands[2] = { ZMESH_1905_BAND_24G, ZMESH_1905_BAND_5G };
	static const uint8_t rf_bit[2] = { ZMESH_RENEW_2G, ZMESH_RENEW_5G };
	uint8_t txbuf[256];
	size_t txlen = 0U;
	size_t i;
	bool ok = false;

	if (!st || st->role != ZMESH_ROLE_CONTROLLER || st->net.l2_fd < 0)
		return false;
	for (i = 0U; i < 2U; ++i) {
		if ((rf & rf_bit[i]) == 0U)
			continue;
		if (zmesh_1905_build_autocfg_renew(txbuf, sizeof(txbuf), &txlen,
						   ++st->mid_seq, st->net.local_mac,
						   bands[i]) == ZMESH_OK) {
			/* A unicast CMDU is not relayed */
			if ((dst_mac[0] & 0x01U) == 0U)
				txbuf[7] &= (uint8_t)~ZMESH_1905_FLAG_RELAY;
			if (zmeshd_net_send_l2(&st->net, dst_mac, ZMESH_ETH_P_1905,
					       txbuf, txlen) == ZMESH_OK)
				ok = true;
		}
	}
	return ok;
}

static bool broadcast_autocfg_renew(struct zmeshd_state *st)
{
	return send_autocfg_renew(st, ZMESH_1905_MCAST_MAC, ZMESH_RENEW_BANDS);
}

#ifndef ZMESH_NO_WSC
/*
 * The Wi-Fi profile was loaded or synced: when the names, keys or encryption
 * are not the ones from before, every node has to fetch them again. Guest,
 * IoT, hidden and the ACL only reach stock ZTE nodes (all_bss), and only with
 * zte_acd on.
 */
static void renew_profile_loaded(struct zmeshd_state *st)
{
	uint32_t crc = 0xFFFFFFFFU, crc_all, crc_bh;
	bool changed;
	size_t i;

	fronthaul_rebuild(st);
	for (i = 0U; i < ZMESH_HOST_BANDS; ++i) {
		const struct zmesh_host_bss *p = &st->fh.band[i].bss[0];

		crc = nr_crc32_step(crc, p->ssid, sizeof(p->ssid));
		crc = nr_crc32_step(crc, p->passphrase, sizeof(p->passphrase));
		crc = nr_crc32_step(crc, &p->akm_mask, sizeof(p->akm_mask));
	}
	crc_all = !st->fh_cfg.zte_acd ? crc :
		  nr_crc32_step(0xFFFFFFFFU, &st->fh, sizeof(st->fh));
	crc_bh = nr_crc32_step(0xFFFFFFFFU, &st->bh, sizeof(st->bh));
	changed = crc != st->profile_crc;
	for (i = 0U; i < ZMESH_MAX_NODES; ++i) {
		if (changed || (crc_all != st->profile_crc_all && st->node_renew[i].all_bss) ||
		    (crc_bh != st->profile_crc_bh && st->node_renew[i].bh))
			memset(&st->node_renew[i], 0, sizeof(st->node_renew[i]));
	}
	st->profile_crc     = crc;
	st->profile_crc_all = crc_all;
	st->profile_crc_bh  = crc_bh;
}

/* A 1905 agent whose M1 comes to handle_rx_wsc_m1() and would be answered */
static bool renew_node_ok(struct zmeshd_state *st, const struct zmesh_node_ir *nd)
{
	/* tplink_tpds pairs on its own; owrt_ubus and aimesh are no 1905 agents */
	if (nd->role == ZMESH_ROLE_CONTROLLER ||
	    (strcmp(nd->proto_id, "easymesh") != 0 &&
	     strcmp(nd->proto_id, "zte_oem") != 0 &&
	     strcmp(nd->proto_id, "zmesh_ext") != 0))
		return false;
	return !host_is_node_unbound(st, nd->al_mac) && wsc_peer_is_ours(st, nd->al_mac);
}

/*
 * The multicast Renew at start and on a sync goes out once. A node that was
 * away or lost it would keep the old Wi-Fi until the next one, so ask every
 * online node that has got no M2 since the profile was loaded again, by
 * unicast: nodes that are up to date must not see it, a Renew makes any agent
 * redo WSC. A stock ZTE agent that has fetched one band is asked for the other
 * one only. Stock ZTE controllers do the same (up to three times, 5 s apart),
 * prplMesh sends unicast Renews too, and agents of both, and zmesh-agent, do
 * not look at the destination.
 *
 * Waits 10 s, 30 s, 60 s, then 5 min; 10 s at least after coming online. An
 * agent that never answers, or whose M1 matches no node, gets ZMESH_RENEW_TRIES_*
 * of them per profile. Coming online does not start the count again: a node
 * heard about once a minute goes offline and online all the time. None goes to
 * a node that was silent for a while, so an absence does not use them up. One
 * node per tick, so several do not run WSC at the same moment.
 */
static void renew_tick(struct zmeshd_state *st, uint64_t now_ms)
{
	static const uint32_t wait_ms[4] = { ZMESH_RENEW_WAIT_MS, 30000U, 60000U, 300000U };
	bool sent = false;
	char mac_s[18];
	size_t i;

	if (st->role != ZMESH_ROLE_CONTROLLER || !st->net.l2_active || !profile_is_set(st))
		return;
	for (i = 0U; i < st->node_count; ++i) {
		const struct zmesh_node_ir *nd = &st->nodes[i];
		struct zmesh_node_renew *r = &st->node_renew[i];
		unsigned int max;

		if (!nd->online) {
			r->online = false;
			continue;
		}
		if (!r->online) {
			r->online = true;
			if (r->next_ms < now_ms + wait_ms[0])
				r->next_ms = now_ms + wait_ms[0];
		}
		max = (strcmp(nd->proto_id, "zmesh_ext") == 0) ?
		      ZMESH_RENEW_TRIES_EXT : ZMESH_RENEW_TRIES_STD;
		if (sent || r->bands == ZMESH_RENEW_BANDS || r->tries >= max ||
		    now_ms < r->next_ms || now_ms > nd->last_seen_ms + ZMESH_RENEW_HEARD_MS)
			continue;
		if (!renew_node_ok(st, nd)) {
			r->next_ms = now_ms + wait_ms[0];
			continue;
		}
		r->tries++;
		r->next_ms = now_ms + wait_ms[r->tries < 3U ? r->tries : 3U];
		zmesh_format_mac(nd->al_mac, mac_s);
		fprintf(stderr, "zmeshd: %s has not fetched the current Wi-Fi profile (bands 0x%02x), Renew %u/%u\n",
			mac_s, (unsigned)r->bands, (unsigned)r->tries, max);
		(void)send_autocfg_renew(st, nd->al_mac, ZMESH_RENEW_BANDS & (uint8_t)~r->bands);
		sent = true;
	}
}
#endif

/* ---- Stack-Isolated JSON-RPC Method Handlers (FG-ZRM-37) ---- */

ZMESH_NOINLINE
static void rpc_handle_status(struct zmeshd_state *st, char *resp, size_t resp_sz)
{
	char al_mac_s[18], essid[72];
	size_t i, online_cnt = 0U;
	bool ext_avail = zmeshd_ir_has_capability(&st->ir, ZMESH_MOD_CAP_ZMESH_EXT);
	uint64_t now_ms = zmesh_mono_ms();
	uint64_t up_ms = now_ms - st->boot_ms;
	unsigned pair_rem = (st->pair_until_ms > now_ms) ?
		(unsigned)((st->pair_until_ms - now_ms) / 1000ULL) : 0U;

	zmesh_format_mac(st->net.local_mac, al_mac_s);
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
		       "\"ssid\":\"%s\",\"roam_events\":%llu,"
		       "\"roam_stats\":{\"total\":%llu,\"hooks_executed\":%llu,"
		       "\"reactive_migrations\":%llu,\"npu_roam_flushes\":%llu,"
		       "\"fdb_flushes\":%llu,\"rarp_sent\":%llu,"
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
		       (unsigned long long)st->dp.reactive_migrations,
		       (unsigned long long)st->dp.npu_roam_flushes,
		       (unsigned long long)st->dp.fdb_flushes,
		       (unsigned long long)st->dp.rarp_sent,
		       st->last_roam_mac,
		       (unsigned long long)st->last_roam_ms,
		       (unsigned long long)st->net.rx_frames,
		       (unsigned long long)st->net.tx_frames,
		       (unsigned long long)st->wsc_handshakes,
		       (unsigned long long)st->rpc_count);
}

ZMESH_NOINLINE
static void rpc_handle_reload(struct zmeshd_state *st, char *resp, size_t resp_sz)
{
	bool ok = load_json_config(st, st->conf_path);
	int loaded_mods = zmeshd_ir_scan_module_dir(&st->ir, st->mod_dir);
	int loaded_profs = zmeshd_ir_scan_profile_dir(&st->ir, st->profile_dir);
	const char *m11r;

#ifndef ZMESH_NO_WSC
	renew_profile_loaded(st);
#endif
	zmeshd_reconcile_ft_state(st, zmesh_mono_ms());
	m11r = roam_11r_mode_str(st->roam_cfg.roam_11r_mode);

	(void)snprintf(resp, resp_sz,
		       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":%s,\"roam_11r\":\"%s\","
		       "\"effective_11r\":%s,\"ft_block_reason\":\"%s\","
		       "\"roam_hysteresis\":%d,\"roam_auto_steer\":%s,\"fast_roam_offload\":%s,"
		       "\"new_modules\":%d,\"new_profiles\":%d}}\n",
		       ok ? "true" : "false", m11r,
		       st->effective_11r ? "true" : "false", st->ft_block_reason,
		       (int)st->roam_cfg.roam_hysteresis,
		       st->roam_cfg.roam_auto_steer ? "true" : "false",
		       st->roam_cfg.fast_roam_offload ? "true" : "false",
		       loaded_mods, loaded_profs);
}

/*
 * May Wi-Fi names and keys be pushed to this node? Not while the user has
 * unbound it, and a 1905 agent only once the WSC gate admits it, the same as
 * for its M1. tplink_tpds, owrt_ubus and aimesh nodes are adopted on their own.
 */
static bool node_may_get_profile(struct zmeshd_state *st, const struct zmesh_node_ir *nd)
{
	if (host_is_node_unbound(st, nd->al_mac))
		return false;
	if (strcmp(nd->proto_id, "tplink_tpds") == 0 ||
	    strcmp(nd->proto_id, "owrt_ubus") == 0 ||
	    strcmp(nd->proto_id, "aimesh") == 0 ||
	    strcmp(nd->proto_id, "zml2") == 0)
		return true;
#ifndef ZMESH_NO_WSC
	return host_peer_admitted(st, nd->al_mac);
#else
	return true;
#endif
}

ZMESH_NOINLINE
static void rpc_handle_sync(struct zmeshd_state *st, const char *req, char *resp, size_t resp_sz)
{
	char ssid[33] = "", psk[65] = "", enc[32] = "";
	char ssid5[33] = "", psk5[65] = "", enc5[32] = "";
	bool sc = true;
	struct zmesh_mod_host_api host;
	struct zmesh_action_ir sync_act;
	size_t i, sent = 0U, skipped = 0U;

	if (json_get_str(req, "ssid", ssid, sizeof(ssid)) && ssid[0])
		(void)snprintf(st->intent.ssid, sizeof(st->intent.ssid), "%s", ssid);
	if (json_get_str(req, "passphrase", psk, sizeof(psk)))
		(void)snprintf(st->intent.passphrase, sizeof(st->intent.passphrase), "%s", psk);
	if (json_get_str(req, "encryption", enc, sizeof(enc)) && enc[0])
		st->intent.akm_mask = parse_encryption_akm(enc);
	if (json_get_bool(req, "smart_connect", &sc)) {
		st->roam_cfg.smart_connect = sc;
		st->intent.split_band = !sc;
	}
	if (json_get_str(req, "ssid_5g", ssid5, sizeof(ssid5)))
		(void)snprintf(st->intent.ssid_5g, sizeof(st->intent.ssid_5g), "%s", ssid5);
	if (json_get_str(req, "passphrase_5g", psk5, sizeof(psk5)))
		(void)snprintf(st->intent.passphrase_5g, sizeof(st->intent.passphrase_5g), "%s", psk5);
	if (json_get_str(req, "encryption_5g", enc5, sizeof(enc5)))
		st->intent.akm_mask_5g = enc5[0] ? parse_encryption_akm(enc5) : 0U;
	zmeshd_reconcile_ft_state(st, zmesh_mono_ms());
	st->intent.tx_id++;
	st->sync_count++;

	build_host_api(st, &host);
	memset(&sync_act, 0, sizeof(sync_act));
	sync_act.kind = ZMESH_ACT_WIRELESS_SYNC;

	for (i = 0U; i < st->node_count; ++i) {
		bool node_sent = false;
		if (!st->nodes[i].online)
			continue;
		if (!node_may_get_profile(st, &st->nodes[i])) {
			skipped++;
			continue;
		}
		if (zmeshd_ir_exec_action(&st->ir, &host, &st->nodes[i], &sync_act) == ZMESH_OK)
			node_sent = true;
		/* LuCI syncs also when it binds a node or changes the ACL */
		if (profile_is_set(st) &&
		    zmeshd_ir_lower_intent(&st->ir, &st->nodes[i], &st->intent, &st->rpc_tx) == ZMESH_OK) {
			if (zmeshd_net_send_l2(&st->net, st->rpc_tx.dst_mac, st->rpc_tx.ethertype,
					       st->rpc_tx.buf, st->rpc_tx.len) == ZMESH_OK)
				node_sent = true;
		}
		if (node_sent)
			sent++;
	}
	if ((sent > 0U || skipped == 0U) && broadcast_autocfg_renew(st) && sent == 0U)
		sent = 1U;
#ifndef ZMESH_NO_WSC
	renew_profile_loaded(st);
#endif
	(void)snprintf(resp, resp_sz,
		       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":true,\"tx_id\":%u,\"dispatched\":%zu,\"not_admitted\":%zu}}\n",
		       (unsigned)st->intent.tx_id, sent, skipped);
}

ZMESH_NOINLINE
static void rpc_handle_nodes_adopt(struct zmeshd_state *st, const char *req,
				   char *resp, size_t resp_sz)
{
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
}

ZMESH_NOINLINE
static void rpc_handle_roam_trigger(struct zmeshd_state *st, const char *req,
				    char *resp, size_t resp_sz)
{
	static const uint8_t prefs[3] = { 0xFFU, 0xC8U, 0x96U };
	char sta[24] = "", bssid[24] = "", mode_s[16] = "", esta[48];
	struct zmesh_roam_req_ir rreq;
	uint8_t src_slot = 0U, src_band = 1U, dst_owner_al[6] = { 0 };
	bool force_hard = false;
	size_t ccnt, ci;
	int tmr_iv = 0, hooks;
	uint64_t now_ms = zmesh_mono_ms();
	zmesh_err_t rc;

	if (!json_get_str(req, "sta_mac", sta, sizeof(sta)) ||
	    memset(&rreq, 0, sizeof(rreq)) == NULL ||
	    !zmesh_parse_mac(sta, rreq.sta_mac) ||
	    zmesh_mac_is_zero(rreq.sta_mac)) {
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32602,\"message\":\"invalid sta_mac\"}}\n");
		return;
	}
	zmesh_json_escape(esta, sizeof(esta), sta);

	if ((!json_get_str(req, "dst_bssid", bssid, sizeof(bssid)) &&
	     !json_get_str(req, "target_bssid", bssid, sizeof(bssid))) ||
	    !zmesh_parse_mac(bssid, rreq.dst_bssid) ||
	    !is_valid_wireless_steer_target(st, rreq.dst_bssid)) {
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":false,\"sta_mac\":\"%s\","
			       "\"error\":\"invalid_target_bssid\",\"frames_sent\":0}}\n", esta);
		return;
	}

	/* FG-ZRM-06 / M4-R1: Locate unique owning AP; NEVER blind-broadcast across cluster! */
	if (!zmeshd_locate_sta_owner(st, rreq.sta_mac, &src_slot, rreq.src_bssid, &src_band)) {
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":false,\"sta_mac\":\"%s\","
			       "\"error\":\"sta_not_associated\",\"frames_sent\":0}}\n", esta);
		return;
	}

	if (json_get_str(req, "mode", mode_s, sizeof(mode_s)) && strcasecmp(mode_s, "hard") == 0)
		force_hard = true;
	else if (json_get_bool(req, "force", &force_hard) && force_hard)
		;
	else
		force_hard = st->roam_cfg.roam_force;

	rreq.steer_flags = force_hard ? ZMESH_STEER_F_HARD : ZMESH_STEER_F_SOFT;
	if (json_get_int(req, "disassoc_timer", &tmr_iv) && tmr_iv >= 0 && tmr_iv <= 65535)
		rreq.disassoc_timer = (uint16_t)tmr_iv;
	else
		rreq.disassoc_timer = force_hard ? 100U : 0U;

	rreq.dst_channel = st->intent.channel_5g ? st->intent.channel_5g : 36U;
	ccnt = zmeshd_collect_roam_cand_pool(st);
	for (ci = 0U; ci < ccnt; ++ci) {
		const struct zmesh_roam_cand_bss *cb = &st->roam.cand_pool[ci];
		if (memcmp(cb->bssid, rreq.dst_bssid, 6U) == 0) {
			rreq.dst_channel = cb->channel;
			rreq.dst_op_class = cb->op_class;
			memcpy(dst_owner_al, cb->owner_al, 6U);
			if (zmesh_build_11k_nr_body(cb->bssid, cb->band, cb->channel,
						    cb->bw_mhz, cb->is_he,
						    st->effective_11r && cb->has_11r,
						    true, prefs[0], NULL, 0U,
						    rreq.cand_nr_hex[0],
						    sizeof(rreq.cand_nr_hex[0])) == 16U) {
				rreq.cand_count = 1U;
			}
			break;
		}
	}
	if (rreq.dst_op_class == 0U)
		rreq.dst_op_class = zmesh_calc_global_opclass(
			(rreq.dst_channel <= 14U) ? 0U : 1U, rreq.dst_channel, 80U);
	if (rreq.cand_count == 0U) {
		if (zmesh_build_11k_nr_body(rreq.dst_bssid,
					    (rreq.dst_channel <= 14U) ? 0U : 1U,
					    rreq.dst_channel, 80U, true, false,
					    true, prefs[0], NULL, 0U,
					    rreq.cand_nr_hex[0],
					    sizeof(rreq.cand_nr_hex[0])) == 16U)
			rreq.cand_count = 1U;
	}
	for (ci = 0U; ci < ccnt && rreq.cand_count < ZMESH_MAX_BTM_CANDS; ++ci) {
		const struct zmesh_roam_cand_bss *cb = &st->roam.cand_pool[ci];
		if (memcmp(cb->bssid, rreq.dst_bssid, 6U) == 0 ||
		    memcmp(cb->bssid, rreq.src_bssid, 6U) == 0)
			continue;
		if (cb->band < 1U)
			continue;
		if (st->intent.ssid[0] && strcmp(cb->ssid, st->intent.ssid) != 0)
			continue;
		if (zmesh_build_11k_nr_body(cb->bssid, cb->band, cb->channel,
					    cb->bw_mhz, cb->is_he,
					    st->effective_11r && cb->has_11r,
					    true, prefs[rreq.cand_count], NULL, 0U,
					    rreq.cand_nr_hex[rreq.cand_count],
					    sizeof(rreq.cand_nr_hex[0])) == 16U) {
			rreq.cand_count++;
		}
	}

	rc = zmeshd_dispatch_unicast_steer(st, src_slot, src_band, dst_owner_al, &rreq, now_ms);
	if (rc != ZMESH_OK) {
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":false,\"sta_mac\":\"%s\","
			       "\"error\":\"%s\",\"frames_sent\":0}}\n",
			       esta, err_to_str(rc));
		return;
	}

	st->roam_events++;
	hooks = run_roam_hooks(st, sta, bssid, "", "");
	st->roam_hooks_ran += (uint64_t)(hooks > 0 ? hooks : 0);
	(void)snprintf(st->last_roam_mac, sizeof(st->last_roam_mac), "%.17s", sta);
	st->last_roam_ms = now_ms;
	(void)snprintf(resp, resp_sz,
		       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":true,\"sta_mac\":\"%s\","
		       "\"src_slot\":%u,\"mode\":\"%s\",\"frames_sent\":1,\"hooks_executed\":%d}}\n",
		       esta, (unsigned)src_slot, force_hard ? "hard" : "soft", hooks);
}

ZMESH_NOINLINE
static void format_roam_status_json(struct zmeshd_state *st, char *out, size_t out_sz)
{
	size_t off = 0U, ccnt, i, tracked = 0U;
	uint16_t mdid;
	uint8_t r;
	char ereason[96], mac1[18], mac2[18], mac3[18], mac4[18], mac5[18];

	if (!st || !out || out_sz < 256U)
		return;
	zmeshd_reconcile_ft_state(st, zmesh_mono_ms());
	mdid = st->roam_cfg.mobility_domain ? st->roam_cfg.mobility_domain : 0x5A4DU;
	zmesh_json_escape(ereason, sizeof(ereason), st->ft_block_reason);
	for (i = 0U; i < ZMESH_STA_CACHE_SLOTS; ++i) {
		if (st->roam.sta_cache[i].used)
			tracked++;
	}

	off += (size_t)snprintf(
		out + off, out_sz - off,
		"{\"effective_11r\":%s,\"roam_11r_mode\":\"%s\",\"mdid\":\"%04x\","
		"\"has_hetero_nodes\":%s,\"ft_block_reason\":\"%s\",\"ft_transitions\":%llu,"
		"\"roam_11k\":%s,\"roam_11v\":%s,\"band_steering\":%s,"
		"\"roam_auto_steer\":%s,\"roam_hysteresis\":%d,"
		"\"roam_rssi_2g\":%d,\"roam_rssi_5g\":%d,\"fast_roam_offload\":%s,"
		"\"local_radios\":[",
		st->effective_11r ? "true" : "false",
		roam_11r_mode_str(st->roam_cfg.roam_11r_mode),
		(unsigned)mdid,
		st->has_hetero_11r ? "true" : "false",
		ereason,
		(unsigned long long)st->ft_transitions,
		st->roam_cfg.roam_11k ? "true" : "false",
		st->roam_cfg.roam_11v ? "true" : "false",
		st->roam_cfg.band_steering ? "true" : "false",
		st->roam_cfg.roam_auto_steer ? "true" : "false",
		(int)st->roam_cfg.roam_hysteresis,
		(int)st->roam_cfg.roam_rssi_2g,
		(int)st->roam_cfg.roam_rssi_5g,
		st->roam_cfg.fast_roam_offload ? "true" : "false");

	{
		bool first = true;
		for (r = 0U; r < ZMESHD_LOCAL_MAX_VAPS && off + 256U < out_sz; ++r) {
			const struct zmesh_radio_ir *rad = &st->local_hapd.radios[r];
			char essid[68];
			if (!rad->present || rad->disabled)
				continue;
			zmesh_format_mac(rad->bssid, mac1);
			zmesh_json_escape(essid, sizeof(essid), effective_radio_ssid(st, rad));
			off += (size_t)snprintf(
				out + off, out_sz - off,
				"%s{\"ifname\":\"%s\",\"bssid\":\"%s\",\"ssid\":\"%s\","
				"\"band\":%u,\"channel\":%u,\"bw_mhz\":%u,"
				"\"chan_util_pct\":%u,\"nr_hash\":%u}",
				first ? "" : ",", rad->ifname, mac1, essid,
				(unsigned)rad->band, (unsigned)rad->channel,
				(unsigned)rad->bw_mhz, (unsigned)rad->chan_util_pct,
				(unsigned)rad->nr_hash);
			first = false;
		}
	}

	off += (size_t)snprintf(out + off, out_sz - off, "],\"nr_candidates\":[");
	ccnt = zmeshd_collect_roam_cand_pool(st);
	for (i = 0U; i < ccnt && off + 320U < out_sz; ++i) {
		const struct zmesh_roam_cand_bss *cb = &st->roam.cand_pool[i];
		char essid[68], nr26[28] = "", btm32[34] = "";
		zmesh_format_mac(cb->owner_al, mac1);
		zmesh_format_mac(cb->bssid, mac2);
		zmesh_json_escape(essid, sizeof(essid), cb->ssid);
		(void)zmesh_build_11k_nr_body(cb->bssid, cb->band, cb->channel, cb->bw_mhz,
					      cb->is_he, st->effective_11r && cb->has_11r,
					      false, 0U, NULL, 0U, nr26, sizeof(nr26));
		(void)zmesh_build_11k_nr_body(cb->bssid, cb->band, cb->channel, cb->bw_mhz,
					      cb->is_he, st->effective_11r && cb->has_11r,
					      true, 0xFFU, NULL, 0U, btm32, sizeof(btm32));
		off += (size_t)snprintf(
			out + off, out_sz - off,
			"%s{\"slot\":%u,\"owner_al\":\"%s\",\"proto_id\":\"%s\","
			"\"bssid\":\"%s\",\"ssid\":\"%s\",\"band\":%u,\"channel\":%u,"
			"\"op_class\":%u,\"has_11r\":%s,\"nr_hex26\":\"%s\",\"btm_hex32\":\"%s\"}",
			(i == 0U) ? "" : ",", (unsigned)cb->slot, mac1, cb->proto_id,
			mac2, essid, (unsigned)cb->band, (unsigned)cb->channel,
			(unsigned)cb->op_class, cb->has_11r ? "true" : "false",
			nr26, btm32);
	}

	off += (size_t)snprintf(
		out + off, out_sz - off,
		"],\"datapath\":{\"reactive_migrations\":%llu,\"roam_events\":%llu,"
		"\"npu_available\":%s,\"npu_roam_flushes\":%llu,"
		"\"npu_flushed_fdb\":%llu,\"npu_flushed_flows\":%llu,"
		"\"fdb_flushes\":%llu,\"rarp_sent\":%llu,\"idem_suppressed\":%llu},"
		"\"steering\":{\"soft_btm_sent\":%llu,\"hard_btm_sent\":%llu,"
		"\"btm_accepted\":%llu,\"btm_rejected\":%llu,"
		"\"nr_sync_pushes\":%llu,\"telemetry_queries_sent\":%llu,"
		"\"tracked_stas\":%zu,\"invalid_rssi_dropped\":%llu,"
		"\"unknown_bssid_dropped\":%llu},"
		"\"recent_events\":[",
		(unsigned long long)st->dp.reactive_migrations,
		(unsigned long long)st->roam_events,
		(st->dp.npu_fd >= 0 || st->dp.npu_hook != NULL) ? "true" : "false",
		(unsigned long long)st->dp.npu_roam_flushes,
		(unsigned long long)st->dp.npu_flushed_fdb,
		(unsigned long long)st->dp.npu_flushed_flows,
		(unsigned long long)st->dp.fdb_flushes,
		(unsigned long long)st->dp.rarp_sent,
		(unsigned long long)st->dp.idem_suppressed,
		(unsigned long long)st->roam.soft_btm_sent,
		(unsigned long long)st->roam.hard_btm_sent,
		(unsigned long long)st->roam.btm_accepted,
		(unsigned long long)st->roam.btm_rejected,
		(unsigned long long)st->nr_sync_pushes,
		(unsigned long long)st->roam.telemetry_queries_sent,
		tracked,
		(unsigned long long)st->roam.invalid_rssi_dropped,
		(unsigned long long)st->roam.unknown_bssid_dropped);

	{
		uint8_t k, cnt = st->roam.trace_count;
		bool first = true;
		if (cnt > ZMESH_ROAM_TRACE_RING_SZ)
			cnt = ZMESH_ROAM_TRACE_RING_SZ;
		for (k = 0U; k < cnt && off + 280U < out_sz; ++k) {
			uint8_t idx = (uint8_t)((st->roam.trace_head + ZMESH_ROAM_TRACE_RING_SZ - 1U - k) %
						ZMESH_ROAM_TRACE_RING_SZ);
			const struct zmesh_roam_trace_item *ev = &st->roam.recent_events[idx];
			zmesh_format_mac(ev->sta_mac, mac1);
			zmesh_format_mac(ev->src_al, mac2);
			zmesh_format_mac(ev->src_bssid, mac3);
			zmesh_format_mac(ev->dst_al, mac4);
			zmesh_format_mac(ev->dst_bssid, mac5);
			off += (size_t)snprintf(
				out + off, out_sz - off,
				"%s{\"ts_ms\":%llu,\"action\":\"%s\",\"sta_mac\":\"%s\","
				"\"src_al\":\"%s\",\"src_bssid\":\"%s\","
				"\"dst_al\":\"%s\",\"dst_bssid\":\"%s\",\"rssi_dbm\":%d}",
				first ? "" : ",",
				(unsigned long long)ev->ts_ms, ev->action,
				mac1, mac2, mac3, mac4, mac5, (int)ev->rssi_dbm);
			first = false;
		}
	}
	(void)snprintf(out + off, out_sz - off, "]}");
}

ZMESH_NOINLINE
static void rpc_handle_pair(struct zmeshd_state *st, const char *req, char *resp, size_t resp_sz)
{
	char act[16] = "start";
	uint64_t now_ms = zmesh_mono_ms();

	(void)json_get_str(req, "action", act, sizeof(act));
	if (strcmp(act, "stop") == 0) {
		st->pair_until_ms = 0ULL;
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":true,\"pair_mode\":\"idle\",\"pair_remaining\":0}}\n");
	} else {
		struct zmesh_mod_host_api hapi;
		size_t i;

		st->pair_until_ms = now_ms + 120000ULL;
		send_periodic_discovery(st);
		for (i = 0U; i < st->node_count; ++i)
			send_topo_query_to(st, st->nodes[i].al_mac);
		build_host_api(st, &hapi);
		zmeshd_ir_dispatch_tick(&st->ir, &hapi, st->nodes, st->node_count);
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":true,\"pair_mode\":\"wps\",\"pair_remaining\":120}}\n");
	}
}

ZMESH_NOINLINE
static void rpc_handle_node_action(struct zmeshd_state *st, const char *req,
				   char *resp, size_t resp_sz)
{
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
#ifndef ZMESH_NO_WSC
				enrolled_remove(st, mac);
#endif
				if (i + 1U < st->node_count) {
					memmove(&st->nodes[i], &st->nodes[i + 1U],
						(st->node_count - i - 1U) * sizeof(st->nodes[0]));
					memmove(&st->node_clients[i], &st->node_clients[i + 1U],
						(st->node_count - i - 1U) * sizeof(st->node_clients[0]));
					memmove(&st->node_client_cnt[i], &st->node_client_cnt[i + 1U],
						(st->node_count - i - 1U) * sizeof(st->node_client_cnt[0]));
					memmove(&st->node_ft_pushed[i], &st->node_ft_pushed[i + 1U],
						(st->node_count - i - 1U) * sizeof(st->node_ft_pushed[0]));
					memmove(&st->node_ft_mdid[i], &st->node_ft_mdid[i + 1U],
						(st->node_count - i - 1U) * sizeof(st->node_ft_mdid[0]));
					memmove(&st->node_renew[i], &st->node_renew[i + 1U],
						(st->node_count - i - 1U) * sizeof(st->node_renew[0]));
				}
				st->node_count--;
				/* Explicit user unbind clears boot hetero latch so 11r can recover immediately */
				st->boot_had_hetero = false;
				zmeshd_reconcile_ft_state(st, zmesh_mono_ms());
				ok = true;
			} else if (strcmp(act, "query") == 0) {
				send_topo_query_to(st, mac);
				ok = true;
			} else {
				zmesh_action_kind_t kind = parse_action_kind(act);
				if (kind == ZMESH_ACT_NONE) {
					err_str = "unknown action";
				} else if (kind == ZMESH_ACT_WIRELESS_SYNC &&
					   !node_may_get_profile(st, &st->nodes[i])) {
					err_str = "node is not admitted";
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
					if (json_get_str(req, "src_bssid", sbuf, sizeof(sbuf)))
						(void)zmesh_parse_mac(sbuf, act_ir.src_bssid);
					if (json_get_str(req, "target_bssid", sbuf, sizeof(sbuf)) ||
					    json_get_str(req, "dst_bssid", sbuf, sizeof(sbuf)))
						(void)zmesh_parse_mac(sbuf, act_ir.target_bssid);
					if (json_get_int(req, "disassoc_timer", &iv) &&
					    iv >= 0 && iv <= 65535)
						act_ir.disassoc_timer = (uint16_t)iv;
					if (kind == ZMESH_ACT_STEER && act_ir.steer_flags == 0U)
						act_ir.steer_flags = st->roam_cfg.roam_force ?
							ZMESH_STEER_F_HARD : ZMESH_STEER_F_SOFT;

					build_host_api(st, &host);
					rc = zmeshd_ir_exec_action(&st->ir, &host,
								   &st->nodes[i], &act_ir);
					if (rc == ZMESH_ERR_UNSUPPORTED &&
					    kind == ZMESH_ACT_STEER) {
						struct zmesh_roam_req_ir rreq;
						memset(&rreq, 0, sizeof(rreq));
						memcpy(rreq.sta_mac, act_ir.sta_mac, 6U);
						resolve_verified_node_src_bssid(
							&st->nodes[i], act_ir.src_bssid,
							act_ir.band, rreq.src_bssid);
						memcpy(rreq.dst_bssid, act_ir.target_bssid, 6U);
						rreq.dst_channel = act_ir.channel ?
							act_ir.channel :
							(st->intent.channel_5g ? st->intent.channel_5g : 36U);
						rreq.disassoc_timer = act_ir.disassoc_timer;
						rreq.steer_flags = act_ir.steer_flags;
						if (zmeshd_ir_lower_roam(&st->ir, &st->nodes[i],
									 &rreq, &st->rpc_tx) == ZMESH_OK) {
							rc = zmeshd_net_send_l2(&st->net, st->rpc_tx.dst_mac,
										st->rpc_tx.ethertype,
										st->rpc_tx.buf, st->rpc_tx.len);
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
}

ZMESH_NOINLINE
static void rpc_handle_inject_frame(struct zmeshd_state *st, const char *req,
				    char *resp, size_t resp_sz)
{
	char src_s[24] = "", et_s[16] = "", esum[192];
	uint8_t src[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
	uint16_t ethertype = ZMESH_ETH_P_1905;
	int et_iv = 0;
	size_t rlen;
	zmesh_err_t rc;

	if (!json_get_str(req, "hex", st->rpc_hex_buf, sizeof(st->rpc_hex_buf))) {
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
	rlen = decode_hex(st->rpc_hex_buf, st->rx_pkt_buf, 1536U);
	if (rlen < ZMESH_1905_HDR_LEN) {
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32602,\"message\":\"invalid frame hex\"}}\n");
		return;
	}
	memset(&st->rx_ev, 0, sizeof(st->rx_ev));
	rc = process_rx_cmdu(st, src, st->net.local_mac, ethertype,
			     st->rx_pkt_buf, rlen, NULL);
	zmesh_json_escape(esum, sizeof(esum), st->rx_ev.summary);
	(void)snprintf(resp, resp_sz,
		       "{\"jsonrpc\":\"2.0\",\"result\":{\"ok\":%s,\"proto\":\"%s\",\"summary\":\"%s\"}}\n",
		       (rc == ZMESH_OK) ? "true" : "false", st->rx_ev.source_proto, esum);
}

/*
 * zmesh.mod.call: {"method":"zmesh.mod.call","module":"<id>","params":{..}}.
 * The module gets the whole request and answers the "result" value.
 */
ZMESH_NOINLINE
static void rpc_handle_mod_call(struct zmeshd_state *st, const char *req,
				char *resp, size_t resp_sz)
{
	struct zmesh_mod_host_api host;
	char mod[48];
	size_t bsz;
	char *body;
	int n;

	if (!json_get_str(req, "module", mod, sizeof(mod)) || !mod[0]) {
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32602,\"message\":\"missing module\"}}\n");
		return;
	}
	if (resp_sz < 128U)
		return;
	bsz = resp_sz - 64U;
	body = (char *)malloc(bsz);
	if (!body) {
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32000,\"message\":\"oom\"}}\n");
		return;
	}
	build_host_api(st, &host);
	n = zmeshd_ir_mod_call(&st->ir, &host, mod, req, strlen(req), body, bsz);
	if (n < 0 || !body[0]) {
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":%d,\"message\":\"%s\"}}\n",
			       n == ZMESH_ERR_NOENT ? -32601 : -32000,
			       n == ZMESH_ERR_NOENT ? "no such module" :
			       n == ZMESH_ERR_UNSUPPORTED ? "module has no RPC" : "module call failed");
	} else {
		(void)snprintf(resp, resp_sz, "{\"jsonrpc\":\"2.0\",\"result\":%s}\n", body);
	}
	free(body);
}

ZMESH_NOINLINE
static void handle_rpc(struct zmeshd_state *st, const char *req, char *resp, size_t resp_sz)
{
	char method[64] = "";

	st->rpc_count++;
	if (!json_get_str(req, "method", method, sizeof(method))) {
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32600,\"message\":\"missing method\"}}\n");
		return;
	}

	/*
	 * Management-only (Mesh off): the daemon serves its modules only. Mesh
	 * calls get -32002, so callers (LuCI, the WPS button) see Mesh as not
	 * running rather than an empty controller.
	 */
	if (st->mgmt_only && strcmp(method, "zmesh.mod.call") != 0 &&
	    strcmp(method, "zmesh.modules.list") != 0) {
		(void)snprintf(resp, resp_sz,
			       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32002,"
			       "\"message\":\"management-only mode (Mesh off)\"}}\n");
		return;
	}

	if (strcmp(method, "zmesh.status") == 0 || strcmp(method, "zmesh.dashboard") == 0) {
		rpc_handle_status(st, resp, resp_sz);
		return;
	}
	if (strcmp(method, "zmesh.reload") == 0) {
		rpc_handle_reload(st, resp, resp_sz);
		return;
	}
	if (strcmp(method, "zmesh.modules.list") == 0) {
		size_t bsz = ZMESH_IPC_MAX_RESP - 64U;
		char *body = (char *)malloc(bsz);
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
		char *body = (char *)malloc(bsz);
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
		rpc_handle_sync(st, req, resp, resp_sz);
		return;
	}
	if (strcmp(method, "zmesh.nodes.adopt") == 0) {
		rpc_handle_nodes_adopt(st, req, resp, resp_sz);
		return;
	}
	if (strcmp(method, "zmesh.roam.trigger") == 0) {
		rpc_handle_roam_trigger(st, req, resp, resp_sz);
		return;
	}
	if (strcmp(method, "zmesh.roam.status") == 0) {
		size_t bsz = ZMESH_IPC_MAX_RESP - 64U;
		char *body = (char *)malloc(bsz);
		if (!body) {
			(void)snprintf(resp, resp_sz,
				       "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32000,\"message\":\"oom\"}}\n");
			return;
		}
		format_roam_status_json(st, body, bsz);
		(void)snprintf(resp, resp_sz, "{\"jsonrpc\":\"2.0\",\"result\":%s}\n", body);
		free(body);
		return;
	}
	if (strcmp(method, "zmesh.pair") == 0) {
		rpc_handle_pair(st, req, resp, resp_sz);
		return;
	}
	if (strcmp(method, "zmesh.node.action") == 0) {
		rpc_handle_node_action(st, req, resp, resp_sz);
		return;
	}
	if (strcmp(method, "zmesh.debug.inject_frame") == 0) {
		rpc_handle_inject_frame(st, req, resp, resp_sz);
		return;
	}
	if (strcmp(method, "zmesh.mod.call") == 0) {
		rpc_handle_mod_call(st, req, resp, resp_sz);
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
	(void)fcntl(fd, F_SETFD, FD_CLOEXEC);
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
	char *req = (char *)malloc(ZMESH_IPC_MAX_REQ);
	char *resp = (char *)malloc(ZMESH_IPC_MAX_RESP);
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
		"  --config <path>       JSON runtime config (default %s)\n"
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
		"  --mgmt-only           Mesh off: only IPC and module device management\n"
		"  --dump-modules        Print loaded modules & profiles JSON and exit\n",
		prog, ZMESH_DEFAULT_SOCK_PATH, ZMESH_DEFAULT_CONF_PATH,
		ZMESH_DEFAULT_MOD_DIR, ZMESH_DEFAULT_PROFILE_DIR, ZMESH_DEFAULT_HOOK_DIR);
}

/* Modules keep their files next to the IPC socket (/var/run/zmesh). */
static void set_run_dir(struct zmeshd_state *st)
{
	char *slash;

	(void)snprintf(st->run_dir, sizeof(st->run_dir), "%s", st->sock_path);
	slash = strrchr(st->run_dir, '/');
	if (slash && slash != st->run_dir)
		*slash = '\0';
	else
		(void)snprintf(st->run_dir, sizeof(st->run_dir), "/var/run/zmesh");
}

/*
 * Management-only loop (Mesh off): the IPC socket and the module poll
 * entries, nothing that talks 1905 or touches Wi-Fi. Module timers run
 * from on_pollfds; on_tick is not called (no node table to work on).
 */
static void run_mgmt_only(struct zmeshd_state *st, int lfd)
{
	fprintf(stderr, "zmeshd: management-only mode (Mesh off): no 1905, no Wi-Fi\n");
	while (!g_stop) {
		struct pollfd pfds[1U + ZMESHD_IR_MAX_MOD_PFDS];
		struct zmesh_mod_host_api host;
		size_t mcnt, i;
		int tmo = 500, prc;

		if (g_reload) {
			g_reload = 0;
			(void)load_json_config(st, st->conf_path);
			st->conf_gen++;
		}
		pfds[0].fd = lfd;
		pfds[0].events = POLLIN;
		pfds[0].revents = 0;
		mcnt = zmeshd_ir_fill_pollfds(&st->ir, pfds + 1, ZMESHD_IR_MAX_MOD_PFDS, &tmo);
		if (tmo < 0 || tmo > 500)
			tmo = 500;
		prc = poll(pfds, (nfds_t)(1U + mcnt), tmo);
		if (prc <= 0)
			for (i = 0U; i < 1U + mcnt; ++i)
				pfds[i].revents = 0;
		build_host_api(st, &host);
		zmeshd_ir_dispatch_pollfds(&st->ir, &host, pfds + 1, mcnt);
		if (pfds[0].revents & POLLIN) {
			int cfd = accept(lfd, NULL, NULL);

			if (cfd >= 0) {
				serve_client(st, cfd);
				(void)close(cfd);
			}
		}
		reap_roam_hooks(st);
	}
}

static struct zmeshd_state *zmeshd_state_alloc(void)
{
	struct zmeshd_state *st = (struct zmeshd_state *)calloc(1U, sizeof(*st));

	if (!st)
		return NULL;
	zmeshd_ir_init(&st->ir);
	init_default_roam_cfg(&st->roam_cfg);
	(void)snprintf(st->sock_path, sizeof(st->sock_path), "%s", ZMESH_DEFAULT_SOCK_PATH);
	(void)snprintf(st->run_dir, sizeof(st->run_dir), "/var/run/zmesh");
	(void)snprintf(st->conf_path, sizeof(st->conf_path), "%s", ZMESH_DEFAULT_CONF_PATH);
	(void)snprintf(st->mod_dir, sizeof(st->mod_dir), "%s", ZMESH_DEFAULT_MOD_DIR);
	(void)snprintf(st->profile_dir, sizeof(st->profile_dir), "%s", ZMESH_DEFAULT_PROFILE_DIR);
	(void)snprintf(st->hook_dir, sizeof(st->hook_dir), "%s", ZMESH_DEFAULT_HOOK_DIR);
	(void)snprintf(st->bridge, sizeof(st->bridge), "br-lan");
	(void)snprintf(st->default_user, sizeof(st->default_user), "root");
	(void)snprintf(st->ft_block_reason, sizeof(st->ft_block_reason), "none");
	st->wps_gate = true;
	{
		const char *sdir = getenv("ZMESH_STATE_DIR");
		(void)snprintf(st->enroll_path, sizeof(st->enroll_path), "%s/enrolled",
			       (sdir && sdir[0]) ? sdir : "/etc/zmesh");
	}
	memset(st->node_ft_pushed, -1, sizeof(st->node_ft_pushed));
#ifndef ZMESHD_NO_MAIN
	(void)snprintf(st->ft_runtime_path, sizeof(st->ft_runtime_path),
		       "/var/run/zmesh/ft_runtime.json");
	(void)snprintf(st->cluster_state_path, sizeof(st->cluster_state_path),
		       "/etc/zmesh/roam_cluster_state.json");
	st->allow_local_wifi_exec = true;
#endif
	st->role = ZMESH_ROLE_CONTROLLER;
	st->boot_ms = zmesh_mono_ms();
	(void)snprintf(st->intent.ssid, sizeof(st->intent.ssid), "ZMesh");
	st->intent.akm_mask = parse_encryption_akm("sae-mixed");
	st->intent.channel_2g = 6U;
	st->intent.channel_5g = 36U;
	st->intent.band_steering = true;
	st->intent.roam_11k = true;
	st->intent.roam_11v = true;
	st->intent.mdid = 0x5A4DU;

	zmeshd_datapath_init(&st->dp, st->bridge, st->roam_cfg.fast_roam_offload);
	st->dp.ignore_mac_cb = dp_should_ignore_mac;
	st->dp.ignore_mac_ctx = st;
	st->dp.on_port_roam_cb = dp_on_port_roam;
	st->dp.on_port_roam_ctx = st;
	zmeshd_local_hapd_init(&st->local_hapd, "/var/run/hostapd", "/var/run/zmesh");
	st->local_hapd.on_sta_ev = on_local_hapd_sta_ev;
	st->local_hapd.on_btm_resp = on_local_hapd_btm_resp;
	st->local_hapd.cb_ctx = st;
	zmeshd_roam_init(&st->roam);
	return st;
}

static void zmeshd_state_free(struct zmeshd_state *st)
{
	if (!st)
		return;
	reap_roam_hooks(st);
	zmeshd_local_hapd_close(&st->local_hapd);
	zmeshd_datapath_close(&st->dp);
	zmeshd_net_close(&st->net);
#ifndef ZMESH_NO_WSC
	zmesh_wsc_session_clear(&st->wsc_sess);
#endif
	zmesh_wipe_secret(st->default_pass, sizeof(st->default_pass));
	zmesh_wipe_secret(st->creds, sizeof(st->creds));
	zmeshd_ir_destroy(&st->ir);
	free(st);
}

#ifndef ZMESHD_NO_MAIN
int main(int argc, char **argv)
{
	struct zmeshd_state *st;
	int i, lfd;
	bool dump_only = false;
	uint16_t extra_ets[16];
	size_t extra_cnt;

	st = zmeshd_state_alloc();
	if (!st)
		return 1;

	/* Pass 1: Locate --config early so explicit CLI flags override JSON defaults */
	for (i = 1; i + 1 < argc; ++i) {
		if (strcmp(argv[i], "--config") == 0)
			(void)snprintf(st->conf_path, sizeof(st->conf_path), "%s", argv[++i]);
	}
	(void)load_json_config(st, st->conf_path);
#ifndef ZMESH_NO_WSC
	enrolled_load(st);
#endif

	/* Pass 2: Apply CLI arguments */
	for (i = 1; i < argc; ++i) {
		if (strcmp(argv[i], "--sock") == 0 && i + 1 < argc)
			(void)snprintf(st->sock_path, sizeof(st->sock_path), "%s", argv[++i]);
		else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc)
			++i;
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
		else if (strcmp(argv[i], "--psk") == 0 && i + 1 < argc) {
			(void)snprintf(st->intent.passphrase, sizeof(st->intent.passphrase), "%s", argv[++i]);
			st->cli_psk_set = true;
		} else if (strcmp(argv[i], "--encryption") == 0 && i + 1 < argc)
			st->intent.akm_mask = parse_encryption_akm(argv[++i]);
		else if (strcmp(argv[i], "--ubus-user") == 0 && i + 1 < argc)
			(void)snprintf(st->default_user, sizeof(st->default_user), "%s", argv[++i]);
		else if (strcmp(argv[i], "--ubus-pass") == 0 && i + 1 < argc) {
			(void)snprintf(st->default_pass, sizeof(st->default_pass), "%s", argv[++i]);
			st->cli_ubus_pass_set = true;
		} else if (strcmp(argv[i], "--udp-port") == 0 && i + 1 < argc)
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
		else if (strcmp(argv[i], "--mgmt-only") == 0)
			st->mgmt_only = true;
		else {
			print_usage(argv[0]);
			zmeshd_state_free(st);
			return 2;
		}
	}

	set_run_dir(st);

	zmeshd_ir_register_builtins(&st->ir);
	(void)zmeshd_ir_scan_module_dir(&st->ir, st->mod_dir);
	(void)zmeshd_ir_scan_profile_dir(&st->ir, st->profile_dir);

	if (dump_only) {
		char *buf = (char *)malloc(32768U);
		if (buf) {
			(void)zmeshd_ir_dump_json(&st->ir, buf, 32768U);
			printf("%s\n", buf);
			free(buf);
		}
		zmeshd_state_free(st);
		return 0;
	}

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	signal(SIGHUP, on_signal);
	signal(SIGPIPE, SIG_IGN);
	{
		struct sigaction sa_chld;
		memset(&sa_chld, 0, sizeof(sa_chld));
		sa_chld.sa_handler = on_signal;
		sigemptyset(&sa_chld.sa_mask);
		sa_chld.sa_flags = SA_NOCLDSTOP;
		(void)sigaction(SIGCHLD, &sa_chld, NULL);
	}

	if (st->mgmt_only) {
		/* sockets stay closed (-1); only the fields are set */
		zmeshd_net_init(&st->net, st->bridge, st->udp_port);
		lfd = open_ipc_socket(st->sock_path);
		if (lfd < 0) {
			fprintf(stderr, "zmeshd: failed to bind %s: %s\n", st->sock_path,
				strerror(errno));
			zmeshd_state_free(st);
			return 1;
		}
		run_mgmt_only(st, lfd);
		(void)close(lfd);
		(void)unlink(st->sock_path);
		zmeshd_state_free(st);
		return 0;
	}

	zmeshd_load_cluster_ft_state(st);
	zmeshd_reconcile_ft_state(st, st->boot_ms);
	(void)snprintf(st->dp.bridge, sizeof(st->dp.bridge), "%s", st->bridge);
	extra_cnt = zmeshd_ir_collect_ethertypes(&st->ir, extra_ets, 16U);
	zmeshd_net_init(&st->net, st->bridge, st->udp_port);
	(void)zmeshd_net_open(&st->net, extra_ets, extra_cnt);
	(void)zmeshd_datapath_open(&st->dp, &st->net);

	lfd = open_ipc_socket(st->sock_path);
	if (lfd < 0) {
		fprintf(stderr, "zmeshd: failed to bind %s: %s\n", st->sock_path, strerror(errno));
		zmeshd_state_free(st);
		return 1;
	}

	if (st->role == ZMESH_ROLE_CONTROLLER &&
	    (st->intent.passphrase[0] != '\0' || strcmp(st->intent.ssid, "ZMesh") != 0))
		(void)broadcast_autocfg_renew(st);
#ifndef ZMESH_NO_WSC
	renew_profile_loaded(st);
#endif

	while (!g_stop) {
		struct pollfd pfds[4U + ZMESHD_LOCAL_MAX_VAPS + ZMESHD_IR_MAX_MOD_PFDS];
		int hapd_fds[ZMESHD_LOCAL_MAX_VAPS];
		size_t hapd_fd_cnt = 0U, hi, mod_pfd_cnt;
		nfds_t nfds = 0U, hapd_pfd_base = 0U, mod_pfd_base;
		int idx_ipc = -1, idx_l2 = -1, idx_udp = -1, idx_nl = -1;
		int poll_tmo = 500, prc;
		uint64_t now;

		if (g_reload) {
			g_reload = 0;
			(void)load_json_config(st, st->conf_path);
			st->conf_gen++;
#ifndef ZMESH_NO_WSC
			enrolled_load(st);
			renew_profile_loaded(st);
#endif
		}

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
		if (st->dp.nl_ev_fd >= 0) {
			idx_nl = (int)nfds;
			pfds[nfds].fd = st->dp.nl_ev_fd;
			pfds[nfds].events = POLLIN;
			pfds[nfds].revents = 0;
			nfds++;
		}
		hapd_pfd_base = nfds;
		hapd_fd_cnt = zmeshd_local_hapd_fill_pfds(&st->local_hapd, hapd_fds,
							  ZMESHD_LOCAL_MAX_VAPS);
		for (hi = 0U; hi < hapd_fd_cnt; ++hi) {
			pfds[nfds].fd = hapd_fds[hi];
			pfds[nfds].events = POLLIN;
			pfds[nfds].revents = 0;
			nfds++;
		}
		mod_pfd_base = nfds;
		mod_pfd_cnt = zmeshd_ir_fill_pollfds(&st->ir, pfds + nfds,
						     ZMESHD_IR_MAX_MOD_PFDS, &poll_tmo);
		nfds += mod_pfd_cnt;
		if (poll_tmo < 0 || poll_tmo > 500)
			poll_tmo = 500;

		prc = poll(pfds, nfds, poll_tmo);
		{
			struct zmesh_mod_host_api mhost;

			/* Module sockets and timers; also when nothing was ready. */
			build_host_api(st, &mhost);
			if (prc <= 0)
				for (hi = 0U; hi < mod_pfd_cnt; ++hi)
					pfds[mod_pfd_base + hi].revents = 0;
			zmeshd_ir_dispatch_pollfds(&st->ir, &mhost, pfds + mod_pfd_base,
						   mod_pfd_cnt);
		}
		if (prc > 0) {
			now = zmesh_mono_ms();
			if (idx_nl >= 0 && (pfds[idx_nl].revents & POLLIN))
				zmeshd_datapath_pump_netlink(&st->dp, &st->net, now);
			for (hi = 0U; hi < hapd_fd_cnt; ++hi) {
				if (pfds[hapd_pfd_base + hi].revents &
				    (POLLIN | POLLERR | POLLHUP | POLLNVAL)) {
					zmeshd_local_hapd_pump_events(&st->local_hapd);
					break;
				}
			}

			if (idx_ipc >= 0 && (pfds[idx_ipc].revents & POLLIN)) {
				int cfd = accept(lfd, NULL, NULL);
				if (cfd >= 0) {
					serve_client(st, cfd);
					(void)close(cfd);
				}
			}
			if (idx_l2 >= 0 && (pfds[idx_l2].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL))) {
				if (pfds[idx_l2].revents & POLLIN) {
					uint8_t src[6], dst[6];
					uint16_t et = 0U;
					ssize_t rlen = zmeshd_net_recv_l2(&st->net, src, dst, &et,
									  st->rx_pkt_buf, 1536U);
					if (rlen > 0 && memcmp(src, st->net.local_mac, 6U) != 0)
						(void)process_rx_cmdu(st, src, dst, et,
								      st->rx_pkt_buf, (size_t)rlen, NULL);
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
						zmeshd_datapath_sync_bridge_ports(&st->dp, &st->net);
					}
					(void)poll(NULL, 0, 100);
				}
			}
			if (idx_udp >= 0 && (pfds[idx_udp].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL))) {
				if (pfds[idx_udp].revents & POLLIN) {
					uint8_t src_al[6];
					ssize_t clen = zmeshd_net_recv_udp(&st->net, src_al,
									   st->rx_pkt_buf, 1536U);
					if (clen > 0 && memcmp(src_al, st->net.local_mac, 6U) != 0)
						(void)process_rx_cmdu(st, src_al, st->net.local_mac,
								      ZMESH_ETH_P_1905,
								      st->rx_pkt_buf, (size_t)clen, NULL);
				}
				if (pfds[idx_udp].revents & (POLLERR | POLLHUP | POLLNVAL)) {
					int serr = 0;
					socklen_t slen = sizeof(serr);
					(void)getsockopt(st->net.udp_fd, SOL_SOCKET, SO_ERROR, &serr, &slen);
					(void)poll(NULL, 0, 100);
				}
			}
		}

		reap_roam_hooks(st);
		now = zmesh_mono_ms();
		{
			uint64_t hapd_iv = zmeshd_roam_calc_node_poll_ms(
				&st->roam, ZMESH_MAX_NODES, st->net.local_mac,
				st->roam_cfg.roam_rssi_2g, st->roam_cfg.roam_rssi_5g);
			if (hapd_iv <= ZMESH_ROAM_POLL_FAST_MS)
				hapd_iv = 1000ULL;
			else if (hapd_iv > 2000ULL)
				hapd_iv = 2000ULL;
			if (st->last_hapd_poll_ms == 0ULL || now - st->last_hapd_poll_ms >= hapd_iv) {
				uint8_t lc;
				zmeshd_local_hapd_poll(&st->local_hapd, now);
				for (lc = 0U; lc < st->local_hapd.client_count; ++lc) {
					(void)zmeshd_roam_observe_sta(
						&st->roam, st->net.local_mac, 0,
						&st->local_hapd.clients[lc],
						st->roam_cfg.roam_rssi_2g,
						st->roam_cfg.roam_rssi_5g, now);
				}
				st->last_hapd_poll_ms = now;
			}
		}
		if (now - st->last_tick_ms >= ZMESH_TICK_INTERVAL_MS) {
			struct zmesh_mod_host_api host;
			size_t ni;
			build_host_api(st, &host);
			zmeshd_ir_dispatch_tick(&st->ir, &host, st->nodes, st->node_count);
			zmeshd_reconcile_ft_state(st, now);
			zmeshd_reconcile_11k_neighbors(st, now, false);
			if (st->net.l2_active && st->role == ZMESH_ROLE_CONTROLLER) {
				for (ni = 0U; ni < st->node_count; ++ni) {
					struct zmesh_node_ir *nd = &st->nodes[ni];
					struct zmesh_node_tel_sched *sc = &st->roam.node_sched[ni];
					uint64_t poll_iv;
					size_t ql = 0U;
					if (!nd->online)
						continue;
					if (strcmp(nd->proto_id, "easymesh") != 0 &&
					    strcmp(nd->proto_id, "zte_oem") != 0 &&
					    strcmp(nd->proto_id, "zmesh_ext") != 0)
						continue;
					if (!sc->policy_pushed && nd->radio_count > 0U) {
						if (zmesh_1905_build_policy_cfg_req(
								st->tx_frag_buf, sizeof(st->tx_frag_buf),
								&ql, host_next_mid(st),
								nd->radios, nd->radio_count, 10U,
								st->roam_cfg.roam_rssi_5g,
								(uint8_t)st->roam_cfg.roam_hysteresis) == ZMESH_OK) {
							(void)zmeshd_net_send_l2(&st->net, nd->al_mac,
										 ZMESH_ETH_P_1905,
										 st->tx_frag_buf, ql);
							sc->policy_pushed = true;
							sc->last_policy_ms = now;
							st->roam.telemetry_queries_sent++;
						}
					}
					poll_iv = zmeshd_roam_calc_node_poll_ms(
						&st->roam, ni, nd->al_mac,
						st->roam_cfg.roam_rssi_2g, st->roam_cfg.roam_rssi_5g);
					if (sc->last_poll_ms == 0ULL || now - sc->last_poll_ms >= poll_iv) {
						uint8_t ci;
						if (nd->radio_count > 0U &&
						    zmesh_1905_build_ap_metrics_query(
								st->tx_frag_buf, sizeof(st->tx_frag_buf),
								&ql, host_next_mid(st),
								nd->radios, nd->radio_count) == ZMESH_OK) {
							(void)zmeshd_net_send_l2(&st->net, nd->al_mac,
										 ZMESH_ETH_P_1905,
										 st->tx_frag_buf, ql);
							st->roam.telemetry_queries_sent++;
						}
						for (ci = 0U; ci < st->node_client_cnt[ni]; ++ci) {
							const struct zmesh_client_ir *cl =
								&st->node_clients[ni][ci].info;
							if (strcmp(cl->conn_type, "wired") == 0)
								continue;
							if (zmesh_1905_build_assoc_sta_metrics_query(
									st->tx_frag_buf,
									sizeof(st->tx_frag_buf),
									&ql, host_next_mid(st),
									cl->mac) == ZMESH_OK) {
								(void)zmeshd_net_send_l2(&st->net,
											 nd->al_mac,
											 ZMESH_ETH_P_1905,
											 st->tx_frag_buf,
											 ql);
								st->roam.telemetry_queries_sent++;
							}
						}
						sc->last_poll_ms = now;
					}
				}
			}
#ifndef ZMESH_NO_WSC
			renew_tick(st, now);
#endif
			zmeshd_run_roam_arbitrator_tick(st, now);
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
				if (st->nodes[ni].online &&
				    strcmp(st->nodes[ni].proto_id, "tplink_tpds") != 0)
					send_topo_query_to(st, st->nodes[ni].al_mac);
			}
			st->last_topo_query_ms = now;
		}
		age_nodes(st, now);
	}

	(void)close(lfd);
	(void)unlink(st->sock_path);
	zmeshd_state_free(st);
	return 0;
}
#else
__attribute__((unused))
static void zmeshd_no_main_keep_refs(void)
{
	(void)on_signal;
	(void)age_nodes;
	(void)open_ipc_socket;
	(void)serve_client;
	(void)print_usage;
	(void)set_run_dir;
	(void)run_mgmt_only;
	(void)zmeshd_load_cluster_ft_state;
	(void)zmeshd_reconcile_11k_neighbors;
	(void)zmeshd_run_roam_arbitrator_tick;
#ifndef ZMESH_NO_WSC
	(void)renew_tick;
#endif
}
#endif /* !ZMESHD_NO_MAIN */
