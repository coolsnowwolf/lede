// SPDX-License-Identifier: GPL-2.0-only
/*
 * zte-auditd: ZWRT ZX279133/ZX279132 NPU-Coordinated Zero-Polling Audit Daemon
 *
 * Wakes strictly via poll(EPOLLIN) on /dev/zx279133-ctl (0% idle CPU),
 * aggregates 160-byte kernel L7 behavior records in bounded static memory,
 * streams <=96 KiB UBIFS power-cut-safe snapshots in <3 KiB stack chunks,
 * and serves ubus RPCs ("zte.audit") to LuCI without fork/openssl/sqlite/libm.
 */

#include <arpa/inet.h>
#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <libubox/blobmsg.h>
#include <libubox/uloop.h>
#include <libubus.h>

#include <linux/zte_npu_ctl.h>
#include <zte_core.h>

static_assert(sizeof(struct zte_npu_audit_rec) == 160,
	      "struct zte_npu_audit_rec must be 160 bytes");
static_assert(sizeof(struct zte_npu_audit_op_req) == 128,
	      "struct zte_npu_audit_op_req must be 128 bytes");

#define ZAUDIT_UCI_PATH		"/etc/config/zte_audit"
#define ZAUDIT_PERSIST_DIR	"/etc/zte-audit"
#define ZAUDIT_PERSIST_FILE	"/etc/zte-audit/audit.zba"
#define ZAUDIT_PERSIST_TMP	"/etc/zte-audit/.audit.zba.tmp"
#define ZAUDIT_DHCP_LEASES	"/tmp/dhcp.leases"
#define ZAUDIT_NPU_DEV		"/dev/zx279133-ctl"

#define ZAUDIT_MAX_HIST_CAP	4096U
#define ZAUDIT_MAX_CLIENTS	128U
#define ZAUDIT_MAX_DOMAINS	512U
#define ZAUDIT_MAX_LEASES	256U
#define ZAUDIT_PERSIST_MAX_RECS	512U
#define ZAUDIT_PERSIST_CHUNK	16U     /* 16 * 168 B = 2.6 KiB micro-stack */
#define ZAUDIT_PERSIST_MAX_BYTES 98304U /* Hard <= 96 KiB cap (Issue #50) */
#define ZAUDIT_MAGIC		0x3141425aU /* "ZBA1" */
#define ZAUDIT_FMT_VERSION	1U

struct zaudit_entry {
	uint64_t first_ts;
	uint64_t last_ts;
	uint32_t hits;
	uint8_t  mac[6];
	uint8_t  family;
	uint8_t  l4proto;
	uint8_t  l7proto;
	uint8_t  action;
	uint8_t  flags;
	uint8_t  cat_id;
	uint16_t lan_port;
	uint16_t peer_port;
	uint16_t app_id;
	uint16_t aux_u16;
	uint8_t  lan_addr[16];
	uint8_t  peer_addr[16];
	char     host[ZTE_NPU_AUDIT_HOST_LEN];
	char     extra[ZTE_NPU_AUDIT_EXTRA_LEN];
};

struct zaudit_client {
	bool     used;
	uint8_t  mac[6];
	uint8_t  family;
	uint8_t  pad;
	uint8_t  last_ip[16];
	uint64_t last_ts;
	uint64_t total_hits;
	uint64_t dns_hits;
	uint64_t web_hits;
	uint64_t quic_hits;
	uint64_t block_hits;
	char     top_host[ZTE_NPU_AUDIT_HOST_LEN];
};

struct zaudit_domain {
	bool     used;
	char     host[ZTE_NPU_AUDIT_HOST_LEN];
	uint64_t last_ts;
	uint64_t hits;
	uint64_t dns_hits;
	uint64_t tls_hits;
	uint64_t quic_hits;
	uint64_t block_hits;
	uint8_t  last_mac[6];
};

struct zaudit_lease {
	uint8_t  mac[6];
	uint32_t ipv4_be;
	char     hostname[48];
};

struct zaudit_zba_hdr {
	uint32_t magic;
	uint32_t version;
	uint32_t count;
	uint32_t crc32;
	uint64_t saved_ts;
	uint64_t dedup_merged;
};

struct zaudit_cfg {
	bool     enabled;
	bool     log_dns;
	bool     log_l4;
	bool     quic_decrypt;
	bool     persist;
	uint32_t quic_budget_pps;
	uint32_t dedup_window_sec;
	uint32_t max_records;
	uint32_t persist_interval_sec;
};

static struct zaudit_cfg g_cfg;
static struct zaudit_entry g_hist[ZAUDIT_MAX_HIST_CAP];
static uint32_t g_hist_head;
static uint32_t g_hist_count;
static uint64_t g_dedup_merged;
static uint64_t g_persisted_events;
static uint64_t g_ech_hits;
static uint64_t g_pq_2pkt_hits;
static uint64_t g_cursor_seq;
static bool g_dirty;

static struct zaudit_client g_clients[ZAUDIT_MAX_CLIENTS];
static struct zaudit_domain g_domains[ZAUDIT_MAX_DOMAINS];
static struct zaudit_lease g_leases[ZAUDIT_MAX_LEASES];
static uint32_t g_lease_count;
static time_t g_lease_mtime;
static off_t g_lease_size;
static bool g_lease_loaded;

static struct uloop_fd g_ctl_ufd;
static struct uloop_timeout g_persist_timer;
static struct ubus_auto_conn g_ubus_conn;
static struct blob_buf g_bb;

static uint32_t zaudit_crc32_update(uint32_t state, const void *data, size_t len)
{
	const uint8_t *p = (const uint8_t *)data;
	uint32_t crc = state;

	for (size_t i = 0; i < len; i++) {
		crc ^= p[i];
		for (int b = 0; b < 8; b++)
			crc = (crc >> 1) ^ (0xedb88320U & (-(crc & 1U)));
	}
	return crc;
}

static bool zaudit_write_full(int fd, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	size_t left = len;

	while (left > 0) {
		ssize_t n = write(fd, p, left);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}
		if (n == 0)
			return false;
		p += (size_t)n;
		left -= (size_t)n;
	}
	return true;
}

static bool zaudit_read_full(int fd, void *buf, size_t len)
{
	uint8_t *p = (uint8_t *)buf;
	size_t left = len;

	while (left > 0) {
		ssize_t n = read(fd, p, left);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}
		if (n == 0)
			return false;
		p += (size_t)n;
		left -= (size_t)n;
	}
	return true;
}

static bool zaudit_mac_is_zero(const uint8_t mac[6])
{
	return (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) == 0;
}

static void zaudit_fmt_mac(const uint8_t mac[6], char out[18])
{
	snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X",
		 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static void zaudit_fmt_ip(uint8_t family, const uint8_t addr[16],
			  char *out, size_t out_sz)
{
	out[0] = '\0';
	if (family == AF_INET)
		inet_ntop(AF_INET, addr, out, (socklen_t)out_sz);
	else if (family == AF_INET6)
		inet_ntop(AF_INET6, addr, out, (socklen_t)out_sz);
	if (!out[0])
		snprintf(out, out_sz, "-");
}

static const char *zaudit_l7_name(uint8_t l7, uint8_t flags)
{
	switch (l7) {
	case ZTE_NPU_AUDIT_L7_DNS:
		return "DNS";
	case ZTE_NPU_AUDIT_L7_HTTP:
		return "HTTP";
	case ZTE_NPU_AUDIT_L7_TLS:
		return "TLS";
	case ZTE_NPU_AUDIT_L7_QUIC:
		return (flags & ZTE_NPU_AUDIT_F_QUIC_V2) ? "QUICv2" : "QUIC";
	default:
		return "L4";
	}
}

static const char *zaudit_l4_name(uint8_t l4)
{
	if (l4 == IPPROTO_TCP)
		return "TCP";
	if (l4 == IPPROTO_UDP)
		return "UDP";
	return "IP";
}

static const char *zaudit_action_name(uint8_t act)
{
	return (act == ZTE_NPU_AUDIT_ACT_SQM_BLOCK) ? "SQM_BLOCK" : "ALLOW";
}

/* Incremental /tmp/dhcp.leases (loaded, mtime, size) cache (zero fork) */
static void zaudit_refresh_leases(void)
{
	struct stat st;
	FILE *fp;
	char line[256];

	if (stat(ZAUDIT_DHCP_LEASES, &st) != 0) {
		g_lease_count = 0;
		g_lease_loaded = false;
		return;
	}
	if (g_lease_loaded &&
	    st.st_mtime == g_lease_mtime &&
	    st.st_size == g_lease_size)
		return;

	fp = fopen(ZAUDIT_DHCP_LEASES, "r");
	if (!fp)
		return;

	g_lease_count = 0;
	while (fgets(line, sizeof(line), fp) &&
	       g_lease_count < ZAUDIT_MAX_LEASES) {
		char exp_s[32], mac_s[32], ip_s[64], host_s[64];
		unsigned int m[6];

		if (sscanf(line, "%31s %31s %63s %63s",
			   exp_s, mac_s, ip_s, host_s) != 4)
			continue;
		if (sscanf(mac_s, "%x:%x:%x:%x:%x:%x",
			   &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) != 6)
			continue;

		struct zaudit_lease *ls = &g_leases[g_lease_count++];

		for (int i = 0; i < 6; i++)
			ls->mac[i] = (uint8_t)m[i];
		ls->ipv4_be = 0;
		inet_pton(AF_INET, ip_s, &ls->ipv4_be);
		if (!strcmp(host_s, "*"))
			ls->hostname[0] = '\0';
		else {
			strncpy(ls->hostname, host_s, sizeof(ls->hostname) - 1);
			ls->hostname[sizeof(ls->hostname) - 1] = '\0';
		}
	}
	fclose(fp);
	g_lease_mtime = st.st_mtime;
	g_lease_size = st.st_size;
	g_lease_loaded = true;
}

static const char *zaudit_lookup_hostname(const uint8_t mac[6],
					  uint8_t family,
					  const uint8_t lan_addr[16],
					  uint8_t mac_backfill[6])
{
	uint32_t ip4 = 0;

	if (family == AF_INET)
		memcpy(&ip4, lan_addr, 4);

	if (!zaudit_mac_is_zero(mac)) {
		for (uint32_t i = 0; i < g_lease_count; i++) {
			if (!memcmp(g_leases[i].mac, mac, 6))
				return g_leases[i].hostname;
		}
	}
	if (ip4 != 0) {
		for (uint32_t i = 0; i < g_lease_count; i++) {
			if (g_leases[i].ipv4_be == ip4) {
				if (mac_backfill && zaudit_mac_is_zero(mac_backfill))
					memcpy(mac_backfill, g_leases[i].mac, 6);
				return g_leases[i].hostname;
			}
		}
	}
	return "";
}

static void zaudit_load_uci(void)
{
	struct zc_uci_doc doc = { 0 };
	const struct zc_uci_sec *sec = NULL;

	g_cfg.enabled = false;
	g_cfg.log_dns = true;
	g_cfg.log_l4 = false;
	g_cfg.quic_decrypt = true;
	g_cfg.persist = false;
	g_cfg.quic_budget_pps = 2000U;
	g_cfg.dedup_window_sec = 10U;
	g_cfg.max_records = 2048U;
	g_cfg.persist_interval_sec = 300U;

	if (zc_uci_load(ZAUDIT_UCI_PATH, &doc) == 0) {
		sec = zc_uci_find_named(&doc, "audit", "global");
		if (!sec) {
			for (const struct zc_uci_sec *s = doc.secs; s; s = s->next) {
				if (s->type && !strcmp(s->type, "audit")) {
					sec = s;
					break;
				}
			}
		}
		if (sec) {
			g_cfg.enabled = zc_uci_get_bool(sec, "enabled", false);
			g_cfg.log_dns = zc_uci_get_bool(sec, "log_dns", true);
			g_cfg.log_l4 = zc_uci_get_bool(sec, "log_l4", false);
			g_cfg.quic_decrypt = zc_uci_get_bool(sec, "quic_decrypt", true);
			g_cfg.persist = zc_uci_get_bool(sec, "persist", false);
			g_cfg.quic_budget_pps = zc_uci_get_u32(sec, "quic_budget_pps", 2000U);
			g_cfg.dedup_window_sec = zc_uci_get_u32(sec, "dedup_window_sec", 10U);
			g_cfg.max_records = zc_uci_get_u32(sec, "max_records", 2048U);
			g_cfg.persist_interval_sec =
				zc_uci_get_u32(sec, "persist_interval_sec", 300U);
		}
		zc_uci_free(&doc);
	}

	if (g_cfg.max_records < 128U)
		g_cfg.max_records = 128U;
	if (g_cfg.max_records > ZAUDIT_MAX_HIST_CAP)
		g_cfg.max_records = ZAUDIT_MAX_HIST_CAP;
	if (g_cfg.dedup_window_sec > 120U)
		g_cfg.dedup_window_sec = 120U;
	if (g_cfg.persist_interval_sec < 60U)
		g_cfg.persist_interval_sec = 60U;
	if (g_hist_count > g_cfg.max_records)
		g_hist_count = g_cfg.max_records;
}

static uint32_t zaudit_build_kflags(const struct zaudit_cfg *cfg)
{
	uint32_t f = 0U;

	if (!cfg->enabled)
		return 0U;
	f |= ZTE_NPU_AUDIT_CFG_F_ENABLED;
	if (cfg->log_dns)
		f |= ZTE_NPU_AUDIT_CFG_F_LOG_DNS;
	if (cfg->log_l4)
		f |= ZTE_NPU_AUDIT_CFG_F_LOG_L4;
	if (cfg->quic_decrypt)
		f |= ZTE_NPU_AUDIT_CFG_F_QUIC_DECRYPT;
	return f;
}

static int zaudit_apply_kernel_cfg(int fd, bool force_disable)
{
	struct zte_npu_audit_op_req req;

	memset(&req, 0, sizeof(req));
	req.version = ZTE_NPU_AUDIT_VERSION;
	req.op = ZTE_NPU_AUDIT_OP_SET_CFG;
	req.cfg_flags = force_disable ? 0U : zaudit_build_kflags(&g_cfg);
	req.quic_budget_pps = g_cfg.quic_budget_pps;
	return ioctl(fd, ZTE_NPU_CTL_IOC_AUDIT_OP, &req);
}

static void zaudit_update_client(const struct zaudit_entry *e, uint32_t add_hits)
{
	uint32_t empty_idx = ZAUDIT_MAX_CLIENTS, oldest_idx = 0;
	uint64_t oldest_ts = UINT64_MAX;
	struct zaudit_client *c = NULL;

	if (zaudit_mac_is_zero(e->mac))
		return;

	for (uint32_t i = 0; i < ZAUDIT_MAX_CLIENTS; i++) {
		if (g_clients[i].used && !memcmp(g_clients[i].mac, e->mac, 6)) {
			c = &g_clients[i];
			break;
		}
		if (!g_clients[i].used && empty_idx == ZAUDIT_MAX_CLIENTS)
			empty_idx = i;
		if (g_clients[i].used && g_clients[i].last_ts < oldest_ts) {
			oldest_ts = g_clients[i].last_ts;
			oldest_idx = i;
		}
	}
	if (!c) {
		uint32_t idx = (empty_idx < ZAUDIT_MAX_CLIENTS) ? empty_idx : oldest_idx;

		c = &g_clients[idx];
		memset(c, 0, sizeof(*c));
		c->used = true;
		memcpy(c->mac, e->mac, 6);
	}

	c->family = e->family;
	memcpy(c->last_ip, e->lan_addr, 16);
	if (e->last_ts >= c->last_ts)
		c->last_ts = e->last_ts;
	c->total_hits += add_hits;
	if (e->l7proto == ZTE_NPU_AUDIT_L7_DNS)
		c->dns_hits += add_hits;
	else if (e->l7proto == ZTE_NPU_AUDIT_L7_HTTP ||
		 e->l7proto == ZTE_NPU_AUDIT_L7_TLS)
		c->web_hits += add_hits;
	else if (e->l7proto == ZTE_NPU_AUDIT_L7_QUIC)
		c->quic_hits += add_hits;
	if (e->action == ZTE_NPU_AUDIT_ACT_SQM_BLOCK)
		c->block_hits += add_hits;
	if (e->host[0] && e->l7proto != ZTE_NPU_AUDIT_L7_DNS) {
		strncpy(c->top_host, e->host, sizeof(c->top_host) - 1);
		c->top_host[sizeof(c->top_host) - 1] = '\0';
	} else if (e->host[0] && !c->top_host[0]) {
		strncpy(c->top_host, e->host, sizeof(c->top_host) - 1);
		c->top_host[sizeof(c->top_host) - 1] = '\0';
	}
}

static void zaudit_update_domain(const struct zaudit_entry *e, uint32_t add_hits)
{
	uint32_t empty_idx = ZAUDIT_MAX_DOMAINS, lowest_idx = 0;
	uint64_t lowest_score = UINT64_MAX, lowest_ts = UINT64_MAX;
	struct zaudit_domain *d = NULL;

	if (!e->host[0])
		return;

	for (uint32_t i = 0; i < ZAUDIT_MAX_DOMAINS; i++) {
		if (g_domains[i].used && !strcmp(g_domains[i].host, e->host)) {
			d = &g_domains[i];
			break;
		}
		if (!g_domains[i].used && empty_idx == ZAUDIT_MAX_DOMAINS)
			empty_idx = i;
		if (g_domains[i].used &&
		    (g_domains[i].hits < lowest_score ||
		     (g_domains[i].hits == lowest_score &&
		      g_domains[i].last_ts < lowest_ts))) {
			lowest_score = g_domains[i].hits;
			lowest_ts = g_domains[i].last_ts;
			lowest_idx = i;
		}
	}
	if (!d) {
		uint32_t idx = (empty_idx < ZAUDIT_MAX_DOMAINS) ? empty_idx : lowest_idx;

		d = &g_domains[idx];
		memset(d, 0, sizeof(*d));
		d->used = true;
		strncpy(d->host, e->host, sizeof(d->host) - 1);
		d->host[sizeof(d->host) - 1] = '\0';
	}

	d->hits += add_hits;
	if (e->last_ts >= d->last_ts)
		d->last_ts = e->last_ts;
	memcpy(d->last_mac, e->mac, 6);
	if (e->l7proto == ZTE_NPU_AUDIT_L7_DNS)
		d->dns_hits += add_hits;
	else if (e->l7proto == ZTE_NPU_AUDIT_L7_TLS ||
		 e->l7proto == ZTE_NPU_AUDIT_L7_HTTP)
		d->tls_hits += add_hits;
	else if (e->l7proto == ZTE_NPU_AUDIT_L7_QUIC)
		d->quic_hits += add_hits;
	if (e->action == ZTE_NPU_AUDIT_ACT_SQM_BLOCK)
		d->block_hits += add_hits;
}

static void zaudit_ingest_entry(const struct zaudit_entry *in)
{
	uint32_t cap = g_cfg.max_records ?: 2048U;
	uint32_t scan_lim = g_hist_count < 48U ? g_hist_count : 48U;

	if (in->flags & ZTE_NPU_AUDIT_F_ECH)
		g_ech_hits += in->hits;
	if (in->flags & ZTE_NPU_AUDIT_F_PQ_2PKT)
		g_pq_2pkt_hits += in->hits;

	zaudit_update_client(in, in->hits);
	zaudit_update_domain(in, in->hits);
	g_dirty = true;

	/* Sliding-window session deduplication (recent 48 records, NTP-jump safe) */
	if (g_cfg.dedup_window_sec > 0U) {
		for (uint32_t s = 0; s < scan_lim; s++) {
			uint32_t idx = (g_hist_head + ZAUDIT_MAX_HIST_CAP - 1U - s) %
				       ZAUDIT_MAX_HIST_CAP;
			struct zaudit_entry *cur = &g_hist[idx];
			uint64_t dt = (in->last_ts >= cur->last_ts) ?
				      (in->last_ts - cur->last_ts) :
				      (cur->last_ts - in->last_ts);

			if (dt > g_cfg.dedup_window_sec)
				break;
			if (cur->l7proto == in->l7proto &&
			    cur->action == in->action &&
			    cur->peer_port == in->peer_port &&
			    !memcmp(cur->mac, in->mac, 6) &&
			    ((in->host[0] && !strcmp(cur->host, in->host)) ||
			     (!in->host[0] && !cur->host[0] &&
			      cur->family == in->family &&
			      !memcmp(cur->peer_addr, in->peer_addr, 16)))) {
				cur->hits = (UINT32_MAX - cur->hits < in->hits) ?
					    UINT32_MAX : (cur->hits + in->hits);
				if (in->last_ts > cur->last_ts)
					cur->last_ts = in->last_ts;
				cur->flags |= in->flags;
				if (!cur->app_id && in->app_id) {
					cur->app_id = in->app_id;
					cur->cat_id = in->cat_id;
				}
				g_dedup_merged += in->hits;
				return;
			}
		}
	}

	g_hist[g_hist_head] = *in;
	g_hist_head = (g_hist_head + 1U) % ZAUDIT_MAX_HIST_CAP;
	if (g_hist_count < cap)
		g_hist_count++;
}

static void zaudit_ingest_krec(const struct zte_npu_audit_rec *kr)
{
	struct zaudit_entry e;

	memset(&e, 0, sizeof(e));
	e.first_ts = kr->ts_sec ? kr->ts_sec : (uint64_t)time(NULL);
	e.last_ts = e.first_ts;
	e.hits = 1U;
	memcpy(e.mac, kr->mac, 6);
	e.family = kr->family;
	e.l4proto = kr->l4proto;
	e.l7proto = kr->l7proto;
	e.action = kr->action;
	e.flags = kr->flags;
	e.cat_id = kr->sqm_cat_id;
	e.lan_port = kr->lan_port;
	e.peer_port = kr->peer_port;
	e.app_id = kr->sqm_app_id;
	e.aux_u16 = kr->aux_u16;
	memcpy(e.lan_addr, kr->lan_addr, 16);
	memcpy(e.peer_addr, kr->peer_addr, 16);
	memcpy(e.host, kr->host, sizeof(e.host) - 1);
	e.host[sizeof(e.host) - 1] = '\0';
	memcpy(e.extra, kr->extra, sizeof(e.extra) - 1);
	e.extra[sizeof(e.extra) - 1] = '\0';

	if (zaudit_mac_is_zero(e.mac)) {
		zaudit_refresh_leases();
		zaudit_lookup_hostname(e.mac, e.family, e.lan_addr, e.mac);
	}
	zaudit_ingest_entry(&e);
}

static void zaudit_drain_kernel(int fd)
{
	struct zte_npu_audit_rec batch[ZTE_NPU_AUDIT_MAX_DRAIN];
	struct zte_npu_audit_op_req req;

	if (fd < 0)
		return;
	zaudit_refresh_leases();

	for (int round = 0; round < 32; round++) {
		memset(&req, 0, sizeof(req));
		req.version = ZTE_NPU_AUDIT_VERSION;
		req.op = ZTE_NPU_AUDIT_OP_DRAIN;
		req.cursor_seq = g_cursor_seq;
		req.max_recs = ZTE_NPU_AUDIT_MAX_DRAIN;
		req.recs_ptr = (uint64_t)(uintptr_t)batch;

		if (ioctl(fd, ZTE_NPU_CTL_IOC_AUDIT_OP, &req) != 0)
			break;
		g_cursor_seq = req.cursor_seq;
		for (uint32_t i = 0; i < req.out_recs; i++)
			zaudit_ingest_krec(&batch[i]);
		if (req.out_recs < ZTE_NPU_AUDIT_MAX_DRAIN ||
		    req.cursor_seq >= req.write_seq)
			break;
	}
}

/*
 * UBIFS power-cut-safe atomic snapshot (Issue #199 + Issue #50 <=96 KiB cap),
 * streamed in 2.6 KiB micro-stack chunks (0 heap allocation, <3 KiB stack).
 */
static void zaudit_persist_save(void)
{
	struct zaudit_entry chunk[ZAUDIT_PERSIST_CHUNK];
	struct zaudit_zba_hdr hdr;
	uint32_t to_save, start_off, crc_state = 0xffffffffU;
	int fd, dir_fd;

	if (!g_cfg.persist || !g_dirty)
		return;

	if (mkdir(ZAUDIT_PERSIST_DIR, 0700) != 0 && errno != EEXIST)
		return;

	to_save = g_hist_count;
	if (to_save > ZAUDIT_PERSIST_MAX_RECS)
		to_save = ZAUDIT_PERSIST_MAX_RECS;
	if (sizeof(hdr) + (size_t)to_save * sizeof(chunk[0]) >
	    ZAUDIT_PERSIST_MAX_BYTES)
		to_save = (uint32_t)((ZAUDIT_PERSIST_MAX_BYTES - sizeof(hdr)) /
				     sizeof(chunk[0]));

	start_off = to_save;
	for (uint32_t i = 0; i < to_save; i++) {
		uint32_t idx = (g_hist_head + ZAUDIT_MAX_HIST_CAP - start_off + i) %
			       ZAUDIT_MAX_HIST_CAP;

		crc_state = zaudit_crc32_update(crc_state, &g_hist[idx],
						sizeof(g_hist[idx]));
	}

	memset(&hdr, 0, sizeof(hdr));
	hdr.magic = ZAUDIT_MAGIC;
	hdr.version = ZAUDIT_FMT_VERSION;
	hdr.count = to_save;
	hdr.crc32 = to_save ? ~crc_state : 0U;
	hdr.saved_ts = (uint64_t)time(NULL);
	hdr.dedup_merged = g_dedup_merged;

	fd = open(ZAUDIT_PERSIST_TMP, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0)
		return;

	if (!zaudit_write_full(fd, &hdr, sizeof(hdr))) {
		close(fd);
		unlink(ZAUDIT_PERSIST_TMP);
		return;
	}

	for (uint32_t base = 0; base < to_save; base += ZAUDIT_PERSIST_CHUNK) {
		uint32_t n = to_save - base;

		if (n > ZAUDIT_PERSIST_CHUNK)
			n = ZAUDIT_PERSIST_CHUNK;
		for (uint32_t k = 0; k < n; k++) {
			uint32_t idx = (g_hist_head + ZAUDIT_MAX_HIST_CAP -
					start_off + base + k) %
				       ZAUDIT_MAX_HIST_CAP;

			chunk[k] = g_hist[idx];
		}
		if (!zaudit_write_full(fd, chunk, (size_t)n * sizeof(chunk[0]))) {
			close(fd);
			unlink(ZAUDIT_PERSIST_TMP);
			return;
		}
	}

	if (fsync(fd) != 0) {
		close(fd);
		unlink(ZAUDIT_PERSIST_TMP);
		return;
	}
	close(fd);

	if (rename(ZAUDIT_PERSIST_TMP, ZAUDIT_PERSIST_FILE) != 0) {
		unlink(ZAUDIT_PERSIST_TMP);
		return;
	}

	dir_fd = open(ZAUDIT_PERSIST_DIR, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (dir_fd >= 0) {
		(void)fsync(dir_fd);
		close(dir_fd);
	}
	g_dirty = false;
}

static void zaudit_persist_load(void)
{
	struct zaudit_entry chunk[ZAUDIT_PERSIST_CHUNK];
	struct stat st;
	struct zaudit_zba_hdr hdr;
	size_t body_bytes;
	int fd;

	if (!g_cfg.persist)
		return;
	if (stat(ZAUDIT_PERSIST_FILE, &st) != 0 ||
	    st.st_size < (off_t)sizeof(hdr) ||
	    st.st_size > (off_t)ZAUDIT_PERSIST_MAX_BYTES)
		return;

	fd = open(ZAUDIT_PERSIST_FILE, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	if (!zaudit_read_full(fd, &hdr, sizeof(hdr)) ||
	    hdr.magic != ZAUDIT_MAGIC ||
	    hdr.version != ZAUDIT_FMT_VERSION ||
	    hdr.count > ZAUDIT_PERSIST_MAX_RECS) {
		close(fd);
		return;
	}

	body_bytes = (size_t)hdr.count * sizeof(chunk[0]);
	if ((off_t)(sizeof(hdr) + body_bytes) != st.st_size) {
		close(fd);
		return;
	}

	if (hdr.count > 0U) {
		uint32_t crc_state = 0xffffffffU;
		uint32_t saved_dedup = g_cfg.dedup_window_sec;
		uint64_t loaded_events = 0;

		/* Pass 1: verify full IEEE CRC32 before mutating in-memory tables */
		for (uint32_t base = 0; base < hdr.count; base += ZAUDIT_PERSIST_CHUNK) {
			uint32_t n = hdr.count - base;

			if (n > ZAUDIT_PERSIST_CHUNK)
				n = ZAUDIT_PERSIST_CHUNK;
			if (!zaudit_read_full(fd, chunk, (size_t)n * sizeof(chunk[0]))) {
				close(fd);
				return;
			}
			crc_state = zaudit_crc32_update(crc_state, chunk,
							(size_t)n * sizeof(chunk[0]));
		}
		if (~crc_state != hdr.crc32 ||
		    lseek(fd, (off_t)sizeof(hdr), SEEK_SET) != (off_t)sizeof(hdr)) {
			close(fd);
			return;
		}

		/* Pass 2: stream validated entries into bounded static ring */
		g_cfg.dedup_window_sec = 0U;
		for (uint32_t base = 0; base < hdr.count; base += ZAUDIT_PERSIST_CHUNK) {
			uint32_t n = hdr.count - base;

			if (n > ZAUDIT_PERSIST_CHUNK)
				n = ZAUDIT_PERSIST_CHUNK;
			if (!zaudit_read_full(fd, chunk, (size_t)n * sizeof(chunk[0])))
				break;
			for (uint32_t k = 0; k < n; k++) {
				chunk[k].host[sizeof(chunk[k].host) - 1] = '\0';
				chunk[k].extra[sizeof(chunk[k].extra) - 1] = '\0';
				if (!chunk[k].hits)
					chunk[k].hits = 1U;
				loaded_events += chunk[k].hits;
				zaudit_ingest_entry(&chunk[k]);
			}
		}
		g_cfg.dedup_window_sec = saved_dedup;
		g_persisted_events = loaded_events;
	}
	close(fd);
	g_dedup_merged = hdr.dedup_merged;
	g_dirty = false;
}

static void zaudit_persist_timer_cb(struct uloop_timeout *t)
{
	zaudit_persist_save();
	if (g_cfg.enabled && g_cfg.persist)
		uloop_timeout_set(t, (int)(g_cfg.persist_interval_sec * 1000U));
}

static void zaudit_ctl_fd_cb(struct uloop_fd *u, unsigned int events)
{
	if (events & ULOOP_READ)
		zaudit_drain_kernel(u->fd);
}

/* --- Case-insensitive substring matcher --- */
static bool zaudit_icontains(const char *hay, const char *needle)
{
	size_t nlen;

	if (!needle || !needle[0])
		return true;
	if (!hay || !hay[0])
		return false;
	nlen = strlen(needle);
	for (const char *p = hay; *p; p++) {
		if (strncasecmp(p, needle, nlen) == 0)
			return true;
	}
	return false;
}

/* --- ubus RPC Handlers ("zte.audit") --- */

enum {
	LIST_LIMIT,
	LIST_OFFSET,
	LIST_MAC,
	LIST_PROTO,
	LIST_ACTION,
	LIST_QUERY,
	__LIST_MAX,
};

static const struct blobmsg_policy g_list_policy[__LIST_MAX] = {
	[LIST_LIMIT]  = { .name = "limit",  .type = BLOBMSG_TYPE_INT32 },
	[LIST_OFFSET] = { .name = "offset", .type = BLOBMSG_TYPE_INT32 },
	[LIST_MAC]    = { .name = "mac",    .type = BLOBMSG_TYPE_STRING },
	[LIST_PROTO]  = { .name = "proto",  .type = BLOBMSG_TYPE_STRING },
	[LIST_ACTION] = { .name = "action", .type = BLOBMSG_TYPE_STRING },
	[LIST_QUERY]  = { .name = "q",      .type = BLOBMSG_TYPE_STRING },
};

static int zaudit_ubus_status(struct ubus_context *ctx,
			      struct ubus_object *obj,
			      struct ubus_request_data *req,
			      const char *method,
			      struct blob_attr *msg)
{
	struct zte_npu_audit_op_req kst;
	uint32_t active_clients = 0, unique_domains = 0;

	(void)obj;
	(void)method;
	(void)msg;

	if (g_cfg.enabled)
		zaudit_drain_kernel(g_ctl_ufd.fd);

	memset(&kst, 0, sizeof(kst));
	kst.version = ZTE_NPU_AUDIT_VERSION;
	kst.op = ZTE_NPU_AUDIT_OP_GET_STATUS;
	if (g_ctl_ufd.fd >= 0)
		(void)ioctl(g_ctl_ufd.fd, ZTE_NPU_CTL_IOC_AUDIT_OP, &kst);

	for (uint32_t i = 0; i < ZAUDIT_MAX_CLIENTS; i++)
		if (g_clients[i].used)
			active_clients++;
	for (uint32_t i = 0; i < ZAUDIT_MAX_DOMAINS; i++)
		if (g_domains[i].used)
			unique_domains++;

	blob_buf_init(&g_bb, 0);
	blobmsg_add_u8(&g_bb, "running", g_cfg.enabled ? 1 : 0);
	blobmsg_add_u8(&g_bb, "enabled", g_cfg.enabled ? 1 : 0);
	blobmsg_add_u8(&g_bb, "log_dns", g_cfg.log_dns ? 1 : 0);
	blobmsg_add_u8(&g_bb, "log_l4", g_cfg.log_l4 ? 1 : 0);
	blobmsg_add_u8(&g_bb, "quic_decrypt", g_cfg.quic_decrypt ? 1 : 0);
	blobmsg_add_u8(&g_bb, "persist", g_cfg.persist ? 1 : 0);
	blobmsg_add_u8(&g_bb, "selftest_ok", kst.selftest_ok ? 1 : 0);
	blobmsg_add_u32(&g_bb, "quic_budget_pps", g_cfg.quic_budget_pps);
	blobmsg_add_u32(&g_bb, "dedup_window_sec", g_cfg.dedup_window_sec);
	blobmsg_add_u32(&g_bb, "max_records", g_cfg.max_records);
	blobmsg_add_u32(&g_bb, "stored_records", g_hist_count);
	blobmsg_add_u32(&g_bb, "active_clients", active_clients);
	blobmsg_add_u32(&g_bb, "unique_domains", unique_domains);
	blobmsg_add_u32(&g_bb, "hw_zcam_flows", kst.hw_zcam_flows);
	blobmsg_add_u32(&g_bb, "hw_ddr_flows", kst.hw_ddr_flows);
	blobmsg_add_u32(&g_bb, "ring_capacity", kst.ring_capacity);
	blobmsg_add_u64(&g_bb, "total_events",
			g_persisted_events + (uint64_t)kst.total_events);
	blobmsg_add_u64(&g_bb, "dedup_merged", g_dedup_merged);
	blobmsg_add_u64(&g_bb, "dns_hits", kst.dns_hits);
	blobmsg_add_u64(&g_bb, "http_hits", kst.http_hits);
	blobmsg_add_u64(&g_bb, "tls_hits", kst.tls_hits);
	blobmsg_add_u64(&g_bb, "quic_hits", kst.quic_hits);
	blobmsg_add_u64(&g_bb, "ech_hits", g_ech_hits);
	blobmsg_add_u64(&g_bb, "pq_2pkt_hits", g_pq_2pkt_hits);
	blobmsg_add_u64(&g_bb, "quic_budget_skips", kst.quic_budget_skips);
	blobmsg_add_u64(&g_bb, "sqm_block_hits", kst.sqm_block_hits);
	blobmsg_add_u64(&g_bb, "dropped_ring", kst.dropped_ring);

	return ubus_send_reply(ctx, req, g_bb.head);
}

static int zaudit_ubus_list(struct ubus_context *ctx,
			    struct ubus_object *obj,
			    struct ubus_request_data *req,
			    const char *method,
			    struct blob_attr *msg)
{
	struct blob_attr *tb[__LIST_MAX];
	uint32_t limit = 100U, offset = 0U, matched = 0U, emitted = 0U;
	const char *f_mac = NULL, *f_proto = NULL, *f_act = NULL, *f_q = NULL;
	void *arr;

	(void)obj;
	(void)method;

	if (g_cfg.enabled)
		zaudit_drain_kernel(g_ctl_ufd.fd);
	zaudit_refresh_leases();

	blobmsg_parse(g_list_policy, __LIST_MAX, tb,
		      blob_data(msg), blob_len(msg));
	if (tb[LIST_LIMIT]) {
		int32_t v = (int32_t)blobmsg_get_u32(tb[LIST_LIMIT]);

		limit = (v < 1) ? 1U : ((v > 200) ? 200U : (uint32_t)v);
	}
	if (tb[LIST_OFFSET]) {
		int32_t v = (int32_t)blobmsg_get_u32(tb[LIST_OFFSET]);

		offset = (v < 0) ? 0U : (uint32_t)v;
	}
	if (tb[LIST_MAC])
		f_mac = blobmsg_get_string(tb[LIST_MAC]);
	if (tb[LIST_PROTO])
		f_proto = blobmsg_get_string(tb[LIST_PROTO]);
	if (tb[LIST_ACTION])
		f_act = blobmsg_get_string(tb[LIST_ACTION]);
	if (tb[LIST_QUERY])
		f_q = blobmsg_get_string(tb[LIST_QUERY]);

	blob_buf_init(&g_bb, 0);
	arr = blobmsg_open_array(&g_bb, "records");

	for (uint32_t s = 0; s < g_hist_count; s++) {
		uint32_t idx = (g_hist_head + ZAUDIT_MAX_HIST_CAP - 1U - s) %
			       ZAUDIT_MAX_HIST_CAP;
		const struct zaudit_entry *e = &g_hist[idx];
		char mac_s[18], lip_s[64], pip_s[64];
		const char *pname = zaudit_l7_name(e->l7proto, e->flags);
		const char *aname = zaudit_action_name(e->action);
		const char *hname;

		zaudit_fmt_mac(e->mac, mac_s);
		if (f_mac && f_mac[0] && strcasecmp(mac_s, f_mac) != 0)
			continue;
		if (f_proto && f_proto[0]) {
			if (!strcasecmp(f_proto, "QUIC")) {
				if (e->l7proto != ZTE_NPU_AUDIT_L7_QUIC)
					continue;
			} else if (strcasecmp(pname, f_proto) != 0) {
				continue;
			}
		}
		if (f_act && f_act[0] && strcasecmp(aname, f_act) != 0)
			continue;

		zaudit_fmt_ip(e->family, e->lan_addr, lip_s, sizeof(lip_s));
		zaudit_fmt_ip(e->family, e->peer_addr, pip_s, sizeof(pip_s));
		hname = zaudit_lookup_hostname(e->mac, e->family,
					       e->lan_addr, NULL);

		if (f_q && f_q[0]) {
			if (!zaudit_icontains(e->host, f_q) &&
			    !zaudit_icontains(e->extra, f_q) &&
			    !zaudit_icontains(hname, f_q) &&
			    !zaudit_icontains(mac_s, f_q) &&
			    !zaudit_icontains(lip_s, f_q) &&
			    !zaudit_icontains(pip_s, f_q))
				continue;
		}

		if (matched++ < offset)
			continue;
		if (emitted >= limit)
			continue;

		void *item = blobmsg_open_table(&g_bb, NULL);

		blobmsg_add_u64(&g_bb, "ts", e->last_ts);
		blobmsg_add_u64(&g_bb, "first_ts", e->first_ts);
		blobmsg_add_u32(&g_bb, "hits", e->hits);
		blobmsg_add_string(&g_bb, "mac",
				   zaudit_mac_is_zero(e->mac) ? "-" : mac_s);
		blobmsg_add_string(&g_bb, "hostname", hname);
		blobmsg_add_string(&g_bb, "lan_ip", lip_s);
		blobmsg_add_u32(&g_bb, "lan_port", e->lan_port);
		blobmsg_add_string(&g_bb, "peer_ip", pip_s);
		blobmsg_add_u32(&g_bb, "peer_port", e->peer_port);
		blobmsg_add_string(&g_bb, "l4", zaudit_l4_name(e->l4proto));
		blobmsg_add_string(&g_bb, "proto", pname);
		blobmsg_add_string(&g_bb, "action", aname);
		blobmsg_add_string(&g_bb, "host", e->host);
		blobmsg_add_string(&g_bb, "extra", e->extra);
		blobmsg_add_u32(&g_bb, "cat_id", e->cat_id);
		blobmsg_add_u32(&g_bb, "app_id", e->app_id);
		blobmsg_add_u32(&g_bb, "aux", e->aux_u16);
		blobmsg_add_u8(&g_bb, "ech",
			       (e->flags & ZTE_NPU_AUDIT_F_ECH) ? 1 : 0);
		blobmsg_add_u8(&g_bb, "quic_v2",
			       (e->flags & ZTE_NPU_AUDIT_F_QUIC_V2) ? 1 : 0);
		blobmsg_add_u8(&g_bb, "pq_2pkt",
			       (e->flags & ZTE_NPU_AUDIT_F_PQ_2PKT) ? 1 : 0);
		blobmsg_add_u8(&g_bb, "hw_hash",
			       (e->flags & ZTE_NPU_AUDIT_F_HW_HASH) ? 1 : 0);
		blobmsg_close_table(&g_bb, item);
		emitted++;
	}

	blobmsg_close_array(&g_bb, arr);
	blobmsg_add_u32(&g_bb, "total_matched", matched);
	blobmsg_add_u32(&g_bb, "returned", emitted);

	return ubus_send_reply(ctx, req, g_bb.head);
}

static int zaudit_cmp_client_desc(const void *a, const void *b)
{
	const struct zaudit_client * const *pa = a;
	const struct zaudit_client * const *pb = b;

	if ((*pb)->total_hits != (*pa)->total_hits)
		return ((*pb)->total_hits > (*pa)->total_hits) ? 1 : -1;
	if ((*pb)->last_ts != (*pa)->last_ts)
		return ((*pb)->last_ts > (*pa)->last_ts) ? 1 : -1;
	return 0;
}

static int zaudit_ubus_clients(struct ubus_context *ctx,
			       struct ubus_object *obj,
			       struct ubus_request_data *req,
			       const char *method,
			       struct blob_attr *msg)
{
	const struct zaudit_client *ptrs[ZAUDIT_MAX_CLIENTS];
	uint32_t cnt = 0;
	void *arr;

	(void)obj;
	(void)method;
	(void)msg;

	if (g_cfg.enabled)
		zaudit_drain_kernel(g_ctl_ufd.fd);
	zaudit_refresh_leases();

	for (uint32_t i = 0; i < ZAUDIT_MAX_CLIENTS; i++)
		if (g_clients[i].used)
			ptrs[cnt++] = &g_clients[i];
	if (cnt > 1U)
		qsort(ptrs, cnt, sizeof(ptrs[0]), zaudit_cmp_client_desc);

	blob_buf_init(&g_bb, 0);
	arr = blobmsg_open_array(&g_bb, "clients");
	for (uint32_t i = 0; i < cnt; i++) {
		const struct zaudit_client *c = ptrs[i];
		char mac_s[18], ip_s[64];
		const char *hname;
		void *t = blobmsg_open_table(&g_bb, NULL);

		zaudit_fmt_mac(c->mac, mac_s);
		zaudit_fmt_ip(c->family, c->last_ip, ip_s, sizeof(ip_s));
		hname = zaudit_lookup_hostname(c->mac, c->family,
					       c->last_ip, NULL);

		blobmsg_add_string(&g_bb, "mac", mac_s);
		blobmsg_add_string(&g_bb, "hostname", hname);
		blobmsg_add_string(&g_bb, "last_ip", ip_s);
		blobmsg_add_u64(&g_bb, "last_ts", c->last_ts);
		blobmsg_add_u64(&g_bb, "total_hits", c->total_hits);
		blobmsg_add_u64(&g_bb, "dns_hits", c->dns_hits);
		blobmsg_add_u64(&g_bb, "web_hits", c->web_hits);
		blobmsg_add_u64(&g_bb, "quic_hits", c->quic_hits);
		blobmsg_add_u64(&g_bb, "block_hits", c->block_hits);
		blobmsg_add_string(&g_bb, "top_host", c->top_host);
		blobmsg_close_table(&g_bb, t);
	}
	blobmsg_close_array(&g_bb, arr);
	return ubus_send_reply(ctx, req, g_bb.head);
}

static int zaudit_cmp_domain_desc(const void *a, const void *b)
{
	const struct zaudit_domain * const *pa = a;
	const struct zaudit_domain * const *pb = b;

	if ((*pb)->hits != (*pa)->hits)
		return ((*pb)->hits > (*pa)->hits) ? 1 : -1;
	if ((*pb)->last_ts != (*pa)->last_ts)
		return ((*pb)->last_ts > (*pa)->last_ts) ? 1 : -1;
	return 0;
}

static int zaudit_ubus_domains(struct ubus_context *ctx,
			       struct ubus_object *obj,
			       struct ubus_request_data *req,
			       const char *method,
			       struct blob_attr *msg)
{
	const struct zaudit_domain *ptrs[ZAUDIT_MAX_DOMAINS];
	uint32_t cnt = 0, out_lim;
	void *arr;

	(void)obj;
	(void)method;
	(void)msg;

	if (g_cfg.enabled)
		zaudit_drain_kernel(g_ctl_ufd.fd);

	for (uint32_t i = 0; i < ZAUDIT_MAX_DOMAINS; i++)
		if (g_domains[i].used)
			ptrs[cnt++] = &g_domains[i];
	if (cnt > 1U)
		qsort(ptrs, cnt, sizeof(ptrs[0]), zaudit_cmp_domain_desc);

	out_lim = cnt > 64U ? 64U : cnt;
	blob_buf_init(&g_bb, 0);
	arr = blobmsg_open_array(&g_bb, "domains");
	for (uint32_t i = 0; i < out_lim; i++) {
		const struct zaudit_domain *d = ptrs[i];
		char mac_s[18];
		void *t = blobmsg_open_table(&g_bb, NULL);

		zaudit_fmt_mac(d->last_mac, mac_s);
		blobmsg_add_string(&g_bb, "host", d->host);
		blobmsg_add_u64(&g_bb, "hits", d->hits);
		blobmsg_add_u64(&g_bb, "dns_hits", d->dns_hits);
		blobmsg_add_u64(&g_bb, "tls_hits", d->tls_hits);
		blobmsg_add_u64(&g_bb, "quic_hits", d->quic_hits);
		blobmsg_add_u64(&g_bb, "block_hits", d->block_hits);
		blobmsg_add_u64(&g_bb, "last_ts", d->last_ts);
		blobmsg_add_string(&g_bb, "last_mac",
				   zaudit_mac_is_zero(d->last_mac) ? "-" : mac_s);
		blobmsg_close_table(&g_bb, t);
	}
	blobmsg_close_array(&g_bb, arr);
	return ubus_send_reply(ctx, req, g_bb.head);
}

static int zaudit_ubus_clear(struct ubus_context *ctx,
			     struct ubus_object *obj,
			     struct ubus_request_data *req,
			     const char *method,
			     struct blob_attr *msg)
{
	struct zte_npu_audit_op_req kreq;

	(void)obj;
	(void)method;
	(void)msg;

	if (g_ctl_ufd.fd >= 0) {
		memset(&kreq, 0, sizeof(kreq));
		kreq.version = ZTE_NPU_AUDIT_VERSION;
		kreq.op = ZTE_NPU_AUDIT_OP_CLEAR;
		(void)ioctl(g_ctl_ufd.fd, ZTE_NPU_CTL_IOC_AUDIT_OP, &kreq);
	}

	memset(g_hist, 0, sizeof(g_hist));
	memset(g_clients, 0, sizeof(g_clients));
	memset(g_domains, 0, sizeof(g_domains));
	g_hist_head = 0;
	g_hist_count = 0;
	g_dedup_merged = 0;
	g_persisted_events = 0;
	g_ech_hits = 0;
	g_pq_2pkt_hits = 0;
	g_cursor_seq = 0;
	g_dirty = false;
	unlink(ZAUDIT_PERSIST_TMP);
	unlink(ZAUDIT_PERSIST_FILE);

	blob_buf_init(&g_bb, 0);
	blobmsg_add_u8(&g_bb, "ok", 1);
	return ubus_send_reply(ctx, req, g_bb.head);
}

static int zaudit_ubus_reload(struct ubus_context *ctx,
			      struct ubus_object *obj,
			      struct ubus_request_data *req,
			      const char *method,
			      struct blob_attr *msg)
{
	bool was_enabled = g_cfg.enabled;

	(void)obj;
	(void)method;
	(void)msg;

	/* Drain pending records BEFORE SET_CFG advances priv->audit_seen_seq (D19) */
	if (was_enabled && g_ctl_ufd.fd >= 0)
		zaudit_drain_kernel(g_ctl_ufd.fd);

	zaudit_load_uci();
	if (!g_cfg.enabled) {
		/*
		 * Quiesce kernel hooks & dynamic RAM without uloop_end() so direct
		 * `ubus call zte.audit reload` never triggers a procd respawn loop (D13).
		 */
		zaudit_persist_save();
		if (g_ctl_ufd.fd >= 0)
			(void)zaudit_apply_kernel_cfg(g_ctl_ufd.fd, true);
		g_cursor_seq = 0;
		uloop_timeout_cancel(&g_persist_timer);
	} else {
		if (g_ctl_ufd.fd >= 0) {
			(void)zaudit_apply_kernel_cfg(g_ctl_ufd.fd, false);
			zaudit_drain_kernel(g_ctl_ufd.fd);
		}
		if (g_cfg.persist)
			uloop_timeout_set(&g_persist_timer,
					  (int)(g_cfg.persist_interval_sec * 1000U));
		else
			uloop_timeout_cancel(&g_persist_timer);
	}

	blob_buf_init(&g_bb, 0);
	blobmsg_add_u8(&g_bb, "ok", 1);
	return ubus_send_reply(ctx, req, g_bb.head);
}

static const struct ubus_method g_ubus_methods[] = {
	UBUS_METHOD_NOARG("status",  zaudit_ubus_status),
	UBUS_METHOD("list",          zaudit_ubus_list, g_list_policy),
	UBUS_METHOD_NOARG("clients", zaudit_ubus_clients),
	UBUS_METHOD_NOARG("domains", zaudit_ubus_domains),
	UBUS_METHOD_NOARG("clear",   zaudit_ubus_clear),
	UBUS_METHOD_NOARG("reload",  zaudit_ubus_reload),
};

static struct ubus_object_type g_ubus_obj_type =
	UBUS_OBJECT_TYPE("zte.audit", g_ubus_methods);

static struct ubus_object g_ubus_obj = {
	.name = "zte.audit",
	.type = &g_ubus_obj_type,
	.methods = g_ubus_methods,
	.n_methods = ARRAY_SIZE(g_ubus_methods),
};

static void zaudit_ubus_connect_cb(struct ubus_context *ctx)
{
	(void)ubus_add_object(ctx, &g_ubus_obj);
}

static int zaudit_cli_disable(void)
{
	int fd = zc_npu_ctl_open(true);

	if (fd < 0)
		return 0;
	(void)zaudit_apply_kernel_cfg(fd, true);
	zc_npu_ctl_close(fd);
	return 0;
}

static int zaudit_cli_status(void)
{
	struct zte_npu_audit_op_req req;
	int fd = zc_npu_ctl_open(false);

	if (fd < 0) {
		printf("{\"enabled\":0,\"error\":\"device_unavailable\"}\n");
		return 0;
	}
	memset(&req, 0, sizeof(req));
	req.version = ZTE_NPU_AUDIT_VERSION;
	req.op = ZTE_NPU_AUDIT_OP_GET_STATUS;
	if (ioctl(fd, ZTE_NPU_CTL_IOC_AUDIT_OP, &req) != 0) {
		zc_npu_ctl_close(fd);
		printf("{\"enabled\":0,\"error\":\"ioctl_failed\"}\n");
		return 1;
	}
	zc_npu_ctl_close(fd);
	printf("{\"enabled\":%u,\"selftest_ok\":%u,\"hw_zcam_flows\":%u,"
	       "\"hw_ddr_flows\":%u,\"total_events\":%" PRIu64 ","
	       "\"dns_hits\":%" PRIu64 ",\"http_hits\":%" PRIu64 ","
	       "\"tls_hits\":%" PRIu64 ",\"quic_hits\":%" PRIu64 ","
	       "\"sqm_block_hits\":%" PRIu64 "}\n",
	       (req.cfg_flags & ZTE_NPU_AUDIT_CFG_F_ENABLED) ? 1U : 0U,
	       req.selftest_ok, req.hw_zcam_flows, req.hw_ddr_flows,
	       (uint64_t)req.total_events, (uint64_t)req.dns_hits,
	       (uint64_t)req.http_hits, (uint64_t)req.tls_hits,
	       (uint64_t)req.quic_hits, (uint64_t)req.sqm_block_hits);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc > 1) {
		if (!strcmp(argv[1], "--disable"))
			return zaudit_cli_disable();
		if (!strcmp(argv[1], "--status"))
			return zaudit_cli_status();
	}

	signal(SIGPIPE, SIG_IGN);
	zaudit_load_uci();
	if (!g_cfg.enabled)
		return zaudit_cli_disable();

	zaudit_refresh_leases();
	zaudit_persist_load();

	uloop_init();

	g_ctl_ufd.fd = open(ZAUDIT_NPU_DEV, O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (g_ctl_ufd.fd < 0) {
		fprintf(stderr, "zte-auditd: failed to open %s: %s\n",
			ZAUDIT_NPU_DEV, strerror(errno));
		uloop_done();
		return 1;
	}

	if (zaudit_apply_kernel_cfg(g_ctl_ufd.fd, false) != 0) {
		fprintf(stderr, "zte-auditd: failed to configure kernel audit: %s\n",
			strerror(errno));
		close(g_ctl_ufd.fd);
		uloop_done();
		return 1;
	}

	zaudit_drain_kernel(g_ctl_ufd.fd);
	g_ctl_ufd.cb = zaudit_ctl_fd_cb;
	uloop_fd_add(&g_ctl_ufd, ULOOP_READ);

	g_persist_timer.cb = zaudit_persist_timer_cb;
	if (g_cfg.persist)
		uloop_timeout_set(&g_persist_timer,
				  (int)(g_cfg.persist_interval_sec * 1000U));

	g_ubus_conn.cb = zaudit_ubus_connect_cb;
	ubus_auto_connect(&g_ubus_conn);

	uloop_run();

	zaudit_drain_kernel(g_ctl_ufd.fd);
	zaudit_persist_save();
	(void)zaudit_apply_kernel_cfg(g_ctl_ufd.fd, true);

	ubus_auto_shutdown(&g_ubus_conn);
	uloop_fd_delete(&g_ctl_ufd);
	close(g_ctl_ufd.fd);
	blob_buf_free(&g_bb);
	uloop_done();
	return 0;
}
