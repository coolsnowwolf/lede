/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * proto_aimesh.c — Agentless QMesh (QWRT R26.12.20+) & ASUS AiMesh Protocol Module
 *
 * Zero-injection controller-side driver (zmesh-mod-aimesh):
 *  - L2 Discovery: IEEE 802.1AB LLDP (0x88CC) with Org TLV Type 127 OUI F8:32:E4
 *    (score 92 > owrt_ubus 75 > easymesh 60; FG-ZIR-03).
 *  - L3 UDP 9999 Discovery: Exact 512-byte IBOX_COMM_PKT (0x0C/0x15-0x16/0x1F,
 *    0x8082 magic at +0x110, raw 6B unicast MAC at +0xF9; FG-ZIR-14).
 *  - L3 TCP/UDP 7788 cfg_mnt Engine:
 *      * 12-byte big-endian TLV framing [type, len, crc32_raw0(seed=0)] (FG-ZIR-11)
 *      * Exact TLV IDs 0x01..0x38 (FG-ZIR-12)
 *      * RSA-2048 SPKI PEM + PKCS#1 v1.5 REQ_NC + AES-256-ECB RES_NC +
 *        SK = SHA256(KM[32] || NC[32] || NS[32]) handshake (FG-ZIR-13, FG-ZIR-15)
 *      * Encrypted JSON RSP_JOIN / RSP_GKEY / RSP_RPT / REQ_NTF wireless sync,
 *        REQ_STALIST / REQ_CLIENTLIST / REQ_WEVENT STA telemetry, RAST 802.11v
 *        roam steering, and ctrl_led / reboot / leave node lifecycle actions.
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
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define AIMESH_PORT_DISCOVERY  9999U
#define AIMESH_PORT_CFGMNT     7788U
#define AIMESH_IBOX_PKT_LEN    512U
#define AIMESH_TLV_HDR_LEN     12U
#define AIMESH_MAX_TLV_BODY    8192U
#define AIMESH_MAX_TCP_CONNS   16U
#define AIMESH_PROBE_PERIOD_MS 10000ULL
#define AIMESH_CONN_TIMEOUT_MS 15000ULL

/* Exact cfg_mnt outer TLV types verified from libcfgmnt.so disassembly (FG-ZIR-12) */
#define CM_TLV_REQ_KU             0x01U
#define CM_TLV_RES_KU             0x02U
#define CM_TLV_REQ_NC             0x03U
#define CM_TLV_RES_NC             0x04U
#define CM_TLV_REP_OK             0x05U
#define CM_TLV_ACK_OK             0x06U
#define CM_TLV_RES_NAK            0x07U
#define CM_TLV_REQ_CHK            0x08U
#define CM_TLV_RSP_CHK            0x09U
#define CM_TLV_ACK_CHK            0x0AU
#define CM_TLV_REQ_NTF            0x0DU
#define CM_TLV_RSP_NTF            0x0EU
#define CM_TLV_REQ_JOIN           0x0FU
#define CM_TLV_RSP_JOIN           0x10U
#define CM_TLV_ACK_JOIN           0x11U
#define CM_TLV_REQ_RPT            0x12U
#define CM_TLV_RSP_RPT            0x13U
#define CM_TLV_REQ_GKEY           0x14U
#define CM_TLV_RSP_GKEY           0x15U
#define CM_TLV_ACK_GKEY           0x16U
#define CM_TLV_REQ_WEVENT         0x19U
#define CM_TLV_RSP_WEVENT         0x1AU
#define CM_TLV_REQ_STALIST        0x1BU
#define CM_TLV_RSP_STALIST        0x1CU
#define CM_TLV_REQ_CLIENTLIST     0x24U
#define CM_TLV_RSP_CLIENTLIST     0x25U
#define CM_TLV_REQ_CHANGED_CONFIG 0x37U
#define CM_TLV_RSP_CHANGED_CONFIG 0x38U

/* Inner sub-TLV IDs for key exchange */
#define CM_SUB_KM                 0x01U
#define CM_SUB_PUB_OR_NC          0x02U
#define CM_SUB_NS                 0x03U

struct aimesh_node_sess {
	bool     in_use;
	uint8_t  al_mac[6];
	char     peer_ip[46];
	bool     has_sk;
	uint8_t  sk[32];
	uint32_t synced_cfg_ver;
	bool     pending_sync;
};

struct aimesh_tcp_conn {
	int      fd;
	char     peer_ip[46];
	uint64_t created_ms;
	uint64_t last_io_ms;
	bool     has_sk;
	bool     handshake_done;
	uint8_t  sk[32];
	uint8_t  peer_mac[6];
	size_t   rx_len;
	size_t   tx_len;
	size_t   tx_off;
	uint8_t  rx_buf[AIMESH_TLV_HDR_LEN + AIMESH_MAX_TLV_BODY];
	uint8_t  tx_buf[AIMESH_TLV_HDR_LEN + AIMESH_MAX_TLV_BODY];
};

struct aimesh_runtime {
	bool                     crypto_ready;
	struct zmesh_rsa2048_key rsa_key;
	char                     spki_pem[640];
	size_t                   spki_pem_len;
	char                     group_key_hex[65];
	uint8_t                  gk[32];
	uint32_t                 cfg_ver;
	uint8_t                  last_intent_hash[32];
	bool                     auth_peers_loaded;
	uint8_t                  auth_peers[ZMESH_MAX_NODES][6];
	size_t                   auth_peer_count;

	bool                     net_attempted;
	bool                     test_mode;
	int                      udp_disc_fd;  /* UDP 9999 */
	int                      udp_cm_fd;    /* UDP 7788 */
	int                      tcp_cm_lfd;   /* TCP 7788 listener */
	uint64_t                 last_probe_ms;
	uint32_t                 ibox_seq;
	uint64_t                 rsa_win_ms;
	uint32_t                 rsa_win_cnt;

	uint8_t                  udp_scratch[2048];
	char                     json_scratch[1536];
	struct aimesh_node_sess  sessions[ZMESH_MAX_NODES];
	struct aimesh_tcp_conn   conns[AIMESH_MAX_TCP_CONNS];
};

static struct aimesh_runtime *g_am = NULL;

/* ---- Endian & 12-Byte cfg_mnt TLV Framing (FG-ZIR-11) ---- */

static uint32_t am_get_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static void am_put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static const char *am_state_dir(void)
{
	const char *env = getenv("ZMESH_STATE_DIR");
	return (env && env[0]) ? env : "/etc/zmesh";
}

static void am_load_auth_peers(struct aimesh_runtime *am)
{
	char path[256], line[64];
	FILE *fp;

	if (!am || am->auth_peers_loaded)
		return;
	am->auth_peers_loaded = true;
	am->auth_peer_count = 0U;
	(void)snprintf(path, sizeof(path), "%s/aimesh_peers.list", am_state_dir());
	fp = fopen(path, "r");
	if (!fp)
		return;
	while (am->auth_peer_count < ZMESH_MAX_NODES && fgets(line, sizeof(line), fp)) {
		uint8_t mac[6];
		if (zmesh_parse_mac(line, mac) && !zmesh_mac_is_zero(mac) && (mac[0] & 1U) == 0U) {
			memcpy(am->auth_peers[am->auth_peer_count], mac, 6U);
			am->auth_peer_count++;
		}
	}
	(void)fclose(fp);
}

static void am_save_auth_peers(const struct aimesh_runtime *am)
{
	char dir[224], path[256], tmp[272];
	int fd;
	FILE *fp;
	size_t i;

	if (!am)
		return;
	(void)snprintf(dir, sizeof(dir), "%s", am_state_dir());
	(void)mkdir(dir, 0700);
	(void)snprintf(path, sizeof(path), "%s/aimesh_peers.list", dir);
	(void)snprintf(tmp, sizeof(tmp), "%s/aimesh_peers.list.tmp", dir);
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		return;
	fp = fdopen(fd, "w");
	if (!fp) {
		(void)close(fd);
		(void)unlink(tmp);
		return;
	}
	for (i = 0U; i < am->auth_peer_count; ++i) {
		(void)fprintf(fp, "%02X:%02X:%02X:%02X:%02X:%02X\n",
			      (unsigned)am->auth_peers[i][0], (unsigned)am->auth_peers[i][1],
			      (unsigned)am->auth_peers[i][2], (unsigned)am->auth_peers[i][3],
			      (unsigned)am->auth_peers[i][4], (unsigned)am->auth_peers[i][5]);
	}
	(void)fclose(fp);
	(void)rename(tmp, path);
}

static bool am_is_auth_peer(struct aimesh_runtime *am, const uint8_t mac[6])
{
	size_t i;

	if (!am || !mac || zmesh_mac_is_zero(mac))
		return false;
	am_load_auth_peers(am);
	for (i = 0U; i < am->auth_peer_count; ++i) {
		if (memcmp(am->auth_peers[i], mac, 6U) == 0)
			return true;
	}
	return false;
}

static void am_record_auth_peer(struct aimesh_runtime *am, const uint8_t mac[6])
{
	if (!am || !mac || zmesh_mac_is_zero(mac) || (mac[0] & 1U) != 0U)
		return;
	if (am_is_auth_peer(am, mac))
		return;
	if (am->auth_peer_count >= ZMESH_MAX_NODES)
		return;
	memcpy(am->auth_peers[am->auth_peer_count], mac, 6U);
	am->auth_peer_count++;
	am_save_auth_peers(am);
}

static void am_forget_auth_peer(struct aimesh_runtime *am, const uint8_t mac[6])
{
	size_t i;

	if (!am || !mac || zmesh_mac_is_zero(mac))
		return;
	am_load_auth_peers(am);
	for (i = 0U; i < am->auth_peer_count; ++i) {
		if (memcmp(am->auth_peers[i], mac, 6U) == 0) {
			if (i + 1U < am->auth_peer_count)
				memmove(am->auth_peers[i], am->auth_peers[i + 1U],
					(am->auth_peer_count - i - 1U) * 6U);
			am->auth_peer_count--;
			am_save_auth_peers(am);
			return;
		}
	}
}

static size_t cm_tlv_pack(uint8_t *out, size_t out_cap,
			  uint32_t type, const void *val, size_t len)
{
	uint32_t crc;

	if (!out || out_cap < AIMESH_TLV_HDR_LEN + len || (!val && len > 0U))
		return 0U;
	crc = zmesh_crc32_raw0(0U, val, len);
	am_put_be32(out + 0U, type);
	am_put_be32(out + 4U, (uint32_t)len);
	am_put_be32(out + 8U, crc);
	if (len > 0U)
		memcpy(out + AIMESH_TLV_HDR_LEN, val, len);
	return AIMESH_TLV_HDR_LEN + len;
}

/*
 * Returns: 1 = valid full TLV parsed (*consumed_out set), 0 = need more stream bytes,
 *         -1 = malformed length or CRC32_raw0 mismatch (FG-ZIR-11).
 */
static int cm_tlv_unpack(const uint8_t *buf, size_t avail, size_t max_body,
			 uint32_t *type_out, const uint8_t **val_out,
			 size_t *len_out, size_t *consumed_out)
{
	uint32_t t, l, crc, calc;

	if (!buf)
		return -1;
	if (avail < AIMESH_TLV_HDR_LEN)
		return 0;
	t = am_get_be32(buf + 0U);
	l = am_get_be32(buf + 4U);
	crc = am_get_be32(buf + 8U);
	if ((size_t)l > max_body)
		return -1;
	if (avail < AIMESH_TLV_HDR_LEN + (size_t)l)
		return 0;
	calc = zmesh_crc32_raw0(0U, buf + AIMESH_TLV_HDR_LEN, (size_t)l);
	if (calc != crc)
		return -1;
	*type_out = t;
	*val_out = buf + AIMESH_TLV_HDR_LEN;
	*len_out = (size_t)l;
	*consumed_out = AIMESH_TLV_HDR_LEN + (size_t)l;
	return 1;
}

/* ---- Lightweight JSON Helpers ---- */

static bool am_contains_icase(const char *hay, const char *needle)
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

static const char *am_find_json_val(const char *json, size_t jlen, const char *key)
{
	char pat[64];
	size_t plen, i;

	if (!json || !key || !key[0])
		return NULL;
	if (snprintf(pat, sizeof(pat), "\"%s\"", key) >= (int)sizeof(pat))
		return NULL;
	plen = strlen(pat);
	if (jlen < plen + 2U)
		return NULL;

	for (i = 0U; i + plen < jlen; ++i) {
		if (memcmp(json + i, pat, plen) == 0) {
			size_t k = i + plen;
			while (k < jlen && (json[k] == ' ' || json[k] == '\t' ||
					    json[k] == '\r' || json[k] == '\n'))
				k++;
			if (k < jlen && json[k] == ':') {
				k++;
				while (k < jlen && (json[k] == ' ' || json[k] == '\t' ||
						    json[k] == '\r' || json[k] == '\n'))
					k++;
				return json + k;
			}
		}
	}
	return NULL;
}

static bool am_json_str(const char *json, size_t jlen, const char *key,
			char *out, size_t out_cap)
{
	const char *p = am_find_json_val(json, jlen, key);
	const char *end = json + jlen;
	size_t n = 0U;

	if (!p || p >= end || *p != '"' || !out || out_cap == 0U)
		return false;
	p++;
	while (p < end && *p != '"') {
		if (*p == '\\' && p + 1 < end)
			p++;
		if (n + 1U < out_cap)
			out[n++] = *p;
		p++;
	}
	out[n] = '\0';
	return (p < end && *p == '"');
}

static bool am_json_int(const char *json, size_t jlen, const char *key, int *out)
{
	const char *p = am_find_json_val(json, jlen, key);
	const char *end = json + jlen;
	char tmp[32];
	size_t n = 0U;
	char *ep = NULL;
	long v;

	if (!p || p >= end || !out)
		return false;
	if (*p == '"')
		p++;
	while (p < end && n + 1U < sizeof(tmp) &&
	       (*p == '-' || (*p >= '0' && *p <= '9')))
		tmp[n++] = *p++;
	if (n == 0U)
		return false;
	tmp[n] = '\0';
	v = strtol(tmp, &ep, 10);
	if (ep == tmp)
		return false;
	*out = (int)v;
	return true;
}

static void format_mac_upper(const uint8_t mac[6], char out[18])
{
	(void)snprintf(out, 18U, "%02X:%02X:%02X:%02X:%02X:%02X",
		       mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

/* ---- Runtime Initialization & Cleanup ---- */

static void close_tcp_conn(struct aimesh_tcp_conn *c)
{
	if (!c)
		return;
	if (c->fd >= 0)
		(void)close(c->fd);
	zmesh_wipe_secret(c->sk, sizeof(c->sk));
	memset(c, 0, sizeof(*c));
	c->fd = -1;
}

static struct aimesh_runtime *ensure_runtime(void)
{
	size_t i;

	if (!g_am) {
		g_am = (struct aimesh_runtime *)calloc(1U, sizeof(*g_am));
		if (!g_am)
			return NULL;
		g_am->udp_disc_fd = -1;
		g_am->udp_cm_fd = -1;
		g_am->tcp_cm_lfd = -1;
		g_am->cfg_ver = 1U;
		for (i = 0U; i < AIMESH_MAX_TCP_CONNS; ++i)
			g_am->conns[i].fd = -1;
	}
	if (!g_am->crypto_ready) {
		uint8_t rnd[32];
		if (zmesh_rsa2048_keygen(&g_am->rsa_key) != 0)
			return NULL;
		if (zmesh_rsa2048_export_spki_pem(&g_am->rsa_key,
						  g_am->spki_pem, sizeof(g_am->spki_pem),
						  &g_am->spki_pem_len) != 0)
			return NULL;
		zmesh_rng_bytes(rnd, sizeof(rnd));
		for (i = 0U; i < 32U; ++i)
			(void)snprintf(g_am->group_key_hex + i * 2U, 3U, "%02x", rnd[i]);
		zmesh_hash256_oneshot(g_am->group_key_hex, 64U, g_am->gk);
		zmesh_wipe_secret(rnd, sizeof(rnd));
		g_am->crypto_ready = true;
	}
	return g_am;
}

static int open_nonblock_udp(uint16_t port, bool allow_bcast, const char *bind_if)
{
	int fd, one = 1, fl;
	struct sockaddr_in sin;

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0)
		return -1;
	(void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, (socklen_t)sizeof(one));
	if (allow_bcast)
		(void)setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, (socklen_t)sizeof(one));
#ifdef SO_BINDTODEVICE
	if (bind_if && bind_if[0])
		(void)setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, bind_if,
				 (socklen_t)strlen(bind_if) + 1U);
#else
	(void)bind_if;
#endif
	fl = fcntl(fd, F_GETFL, 0);
	if (fl >= 0)
		(void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_addr.s_addr = htonl(INADDR_ANY);
	sin.sin_port = htons(port);
	if (bind(fd, (struct sockaddr *)&sin, (socklen_t)sizeof(sin)) != 0) {
		(void)close(fd);
		return -1;
	}
	return fd;
}

static int open_nonblock_tcp_listener(uint16_t port, const char *bind_if)
{
	int fd, one = 1, fl;
	struct sockaddr_in sin;

	fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;
	(void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, (socklen_t)sizeof(one));
#ifdef SO_BINDTODEVICE
	if (bind_if && bind_if[0])
		(void)setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, bind_if,
				 (socklen_t)strlen(bind_if) + 1U);
#else
	(void)bind_if;
#endif
	fl = fcntl(fd, F_GETFL, 0);
	if (fl >= 0)
		(void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_addr.s_addr = htonl(INADDR_ANY);
	sin.sin_port = htons(port);
	if (bind(fd, (struct sockaddr *)&sin, (socklen_t)sizeof(sin)) != 0 ||
	    listen(fd, 8) != 0) {
		(void)close(fd);
		return -1;
	}
	return fd;
}

static void ensure_aimesh_sockets(struct aimesh_runtime *am,
				  const struct zmesh_mod_host_api *host)
{
	const char *bind_if = (host && host->bridge_if[0]) ? host->bridge_if : NULL;

	if (!am || am->test_mode || am->net_attempted)
		return;
	if (host && host->is_agent_role)
		return;
	am->net_attempted = true;
	am->udp_disc_fd = open_nonblock_udp(AIMESH_PORT_DISCOVERY, true, bind_if);
	am->udp_cm_fd = open_nonblock_udp(AIMESH_PORT_CFGMNT, true, bind_if);
	am->tcp_cm_lfd = open_nonblock_tcp_listener(AIMESH_PORT_CFGMNT, bind_if);
}

/* ---- Digital-Twin Test Socket Injection Hooks (Zero Production Cost) ---- */

void zmesh_aimesh_attach_test_sockets(int udp9999_fd, int udp7788_fd)
{
	struct aimesh_runtime *am = ensure_runtime();
	int fl;

	if (!am)
		return;
	if (am->udp_disc_fd >= 0)
		(void)close(am->udp_disc_fd);
	if (am->udp_cm_fd >= 0)
		(void)close(am->udp_cm_fd);
	am->test_mode = true;
	am->net_attempted = true;
	am->udp_disc_fd = udp9999_fd;
	am->udp_cm_fd = udp7788_fd;
	if (udp9999_fd >= 0) {
		fl = fcntl(udp9999_fd, F_GETFL, 0);
		if (fl >= 0)
			(void)fcntl(udp9999_fd, F_SETFL, fl | O_NONBLOCK);
	}
	if (udp7788_fd >= 0) {
		fl = fcntl(udp7788_fd, F_GETFL, 0);
		if (fl >= 0)
			(void)fcntl(udp7788_fd, F_SETFL, fl | O_NONBLOCK);
	}
}

void zmesh_aimesh_get_test_gk(uint8_t gk_out[32])
{
	struct aimesh_runtime *am = ensure_runtime();
	if (am && gk_out)
		memcpy(gk_out, am->gk, 32U);
}

int zmesh_aimesh_accept_test_tcp(int stream_fd, const char *peer_ip)
{
	struct aimesh_runtime *am = ensure_runtime();
	size_t i;
	int fl;

	if (!am || stream_fd < 0)
		return -1;
	am->test_mode = true;
	fl = fcntl(stream_fd, F_GETFL, 0);
	if (fl >= 0)
		(void)fcntl(stream_fd, F_SETFL, fl | O_NONBLOCK);
	for (i = 0U; i < AIMESH_MAX_TCP_CONNS; ++i) {
		if (am->conns[i].fd < 0) {
			close_tcp_conn(&am->conns[i]);
			am->conns[i].fd = stream_fd;
			am->conns[i].created_ms = zmesh_mono_ms();
			am->conns[i].last_io_ms = am->conns[i].created_ms;
			(void)snprintf(am->conns[i].peer_ip, sizeof(am->conns[i].peer_ip),
				       "%s", (peer_ip && peer_ip[0]) ? peer_ip : "192.168.1.3");
			return 0;
		}
	}
	return -1;
}

/* ---- Session Lookup ---- */

static struct aimesh_node_sess *find_or_alloc_sess(struct aimesh_runtime *am,
						   const uint8_t al_mac[6])
{
	size_t i, free_i = ZMESH_MAX_NODES;

	if (!am || !al_mac || zmesh_mac_is_zero(al_mac))
		return NULL;
	for (i = 0U; i < ZMESH_MAX_NODES; ++i) {
		if (am->sessions[i].in_use &&
		    memcmp(am->sessions[i].al_mac, al_mac, 6U) == 0)
			return &am->sessions[i];
		if (!am->sessions[i].in_use && free_i == ZMESH_MAX_NODES)
			free_i = i;
	}
	if (free_i == ZMESH_MAX_NODES)
		return NULL;
	memset(&am->sessions[free_i], 0, sizeof(am->sessions[free_i]));
	am->sessions[free_i].in_use = true;
	memcpy(am->sessions[free_i].al_mac, al_mac, 6U);
	return &am->sessions[free_i];
}

static void refresh_cfg_ver(struct aimesh_runtime *am,
			    const struct zmesh_mod_host_api *host)
{
	struct zmesh_hash256_state st;
	uint8_t dig[32];

	zmesh_hash256_reset(&st);
	zmesh_hash256_feed(&st, host->ssid, strlen(host->ssid));
	zmesh_hash256_feed(&st, "|", 1U);
	zmesh_hash256_feed(&st, host->passphrase, strlen(host->passphrase));
	zmesh_hash256_feed(&st, &host->akm_mask, 1U);
	zmesh_hash256_finish(&st, dig);

	if (memcmp(am->last_intent_hash, dig, 32U) != 0) {
		memcpy(am->last_intent_hash, dig, 32U);
		am->cfg_ver++;
	}
}

/* ---- L2 LLDP Match & Decode (FG-ZIR-02, FG-ZIR-03) ---- */

static int aimesh_match(const struct zmesh_rx_frame *rx)
{
	struct zmesh_lldp_info lldp;

	if (!rx || rx->ethertype != ZMESH_ETH_P_LLDP || !rx->payload)
		return 0;
	if (zmesh_lldp_parse(rx->payload, rx->payload_len, &lldp) != ZMESH_OK)
		return 0;
	if (lldp.has_aimesh_oui)
		return 92; /* Outscores owrt_ubus (75) and easymesh (60) */
	return 0;
}

static zmesh_err_t aimesh_decode(const struct zmesh_rx_frame *rx,
				 struct zmesh_ir_event *ev)
{
	struct zmesh_lldp_info lldp;
	bool is_qwrt;

	if (!rx || !ev)
		return ZMESH_ERR_INVAL;
	if (zmesh_lldp_parse(rx->payload, rx->payload_len, &lldp) != ZMESH_OK ||
	    !lldp.has_aimesh_oui)
		return ZMESH_ERR_UNSUPPORTED;

	memset(ev, 0, sizeof(*ev));
	ev->kind = ZMESH_IR_EV_NODE_SEEN;
	memcpy(ev->src_mac, rx->src_mac, 6U);

	if (lldp.has_chassis_mac)
		memcpy(ev->node.al_mac, lldp.chassis_mac, 6U);
	else if (lldp.has_port_mac)
		memcpy(ev->node.al_mac, lldp.port_mac, 6U);
	else
		memcpy(ev->node.al_mac, rx->src_mac, 6U);

	is_qwrt = am_contains_icase(lldp.sys_descr, "QWRT") ||
		  am_contains_icase(lldp.sys_name, "QWRT");
	(void)snprintf(ev->source_proto, sizeof(ev->source_proto), "aimesh");
	(void)snprintf(ev->node.proto_id, sizeof(ev->node.proto_id), "aimesh");
	(void)snprintf(ev->node.vendor, sizeof(ev->node.vendor), "%s",
		       is_qwrt ? "QWRT (QMesh)" : "ASUS AiMesh");
	if (lldp.sys_name[0])
		(void)snprintf(ev->node.name, sizeof(ev->node.name), "%.47s", lldp.sys_name);
	if (lldp.sys_descr[0])
		(void)snprintf(ev->node.fw_ver, sizeof(ev->node.fw_ver), "%.31s", lldp.sys_descr);
	if (lldp.mgmt_ipv4[0])
		(void)snprintf(ev->node.mgmt_ip, sizeof(ev->node.mgmt_ip), "%s", lldp.mgmt_ipv4);

	ev->node.role = ZMESH_ROLE_AGENT;
	ev->node.backhaul = ZMESH_LINK_WIRED;
	ev->node.hops = 1U;
	ev->node.light_state = -1;
	ev->node.online = true;
	ev->node.caps_mask = ZMESH_CAP_LED | ZMESH_CAP_LOCATE | ZMESH_CAP_REBOOT |
			     ZMESH_CAP_RADIO_OVERRIDE | ZMESH_CAP_STEER | ZMESH_CAP_KICK;
	(void)snprintf(ev->summary, sizeof(ev->summary),
		       "AiMesh LLDP F8:32:E4 (%.24s ip=%.32s)",
		       ev->node.vendor,
		       ev->node.mgmt_ip[0] ? ev->node.mgmt_ip : "none");
	return ZMESH_OK;
}

/* ---- UDP 9999 IBOX_COMM_PKT Discovery (FG-ZIR-14) ---- */

static bool sanitize_ibox_str(const uint8_t *raw, size_t max_n, char *out, size_t out_cap)
{
	size_t i, n = 0U;

	for (i = 0U; i < max_n && raw[i] != 0U; ++i) {
		uint8_t c = raw[i];
		/* FG-ZIR-14: reject non-printable ASCII and HTML/XSS angle brackets */
		if (c < 0x20U || c > 0x7EU || c == '<' || c == '>')
			return false;
		if (n + 1U < out_cap)
			out[n++] = (char)c;
	}
	out[n] = '\0';
	return true;
}

int zmesh_aimesh_parse_ibox_pkt(const struct zmesh_mod_host_api *host,
				const uint8_t *pkt, size_t pkt_len,
				const char *sender_ip)
{
	char prod[33], ssid[33];
	const uint8_t *mac;
	uint8_t op_mode;
	struct zmesh_node_ir *nd;
	struct aimesh_runtime *am;

	/* Strict 5-invariant validation (FG-ZIR-14) */
	if (!host || !pkt || pkt_len != AIMESH_IBOX_PKT_LEN)
		return -1;
	if (pkt[0] != 0x0CU || (pkt[1] != 0x16U && pkt[1] != 0x15U) || pkt[2] != 0x1FU)
		return -1;
	if (pkt[0x110] != 0x82U || pkt[0x111] != 0x80U)
		return -1;

	mac = pkt + 0xF9U;
	if (zmesh_mac_is_zero(mac) || (mac[0] & 0x01U) != 0U)
		return -1;
	if (!zmesh_mac_is_zero(host->local_al_mac) &&
	    memcmp(mac, host->local_al_mac, 6U) == 0)
		return 0;

	if (!sanitize_ibox_str(pkt + 0xA8U, 32U, prod, sizeof(prod)) || !prod[0])
		return -1;
	if (!sanitize_ibox_str(pkt + 0xC8U, 32U, ssid, sizeof(ssid)))
		return -1;

	op_mode = pkt[0xFFU];
	if (op_mode == 4U)
		return 0; /* Foreign CAP router; do not hijack */

	if (host->is_node_unbound && host->is_node_unbound(host->host_ctx, mac) &&
	    !host->pairing_open)
		return 0;

	if (!host->find_or_add_node)
		return -1;
	nd = host->find_or_add_node(host->host_ctx, mac, "aimesh");
	if (!nd)
		return -1;

	(void)snprintf(nd->proto_id, sizeof(nd->proto_id), "aimesh");
	(void)snprintf(nd->vendor, sizeof(nd->vendor), "%s",
		       am_contains_icase(prod, "QWRT") ? "QWRT (QMesh)" : "ASUS AiMesh");
	if (!nd->model[0] || strcmp(nd->model, "QWRT") == 0)
		(void)snprintf(nd->model, sizeof(nd->model), "%s", prod);
	if (!nd->name[0])
		(void)snprintf(nd->name, sizeof(nd->name), "%s", prod);
	if (sender_ip && sender_ip[0])
		(void)snprintf(nd->mgmt_ip, sizeof(nd->mgmt_ip), "%s", sender_ip);
	nd->caps_mask |= ZMESH_CAP_LED | ZMESH_CAP_LOCATE | ZMESH_CAP_REBOOT |
			 ZMESH_CAP_RADIO_OVERRIDE | ZMESH_CAP_STEER | ZMESH_CAP_KICK;
	if (!nd->tx_status[0])
		(void)snprintf(nd->tx_status, sizeof(nd->tx_status), "discovered");

	am = ensure_runtime();
	if (am) {
		struct aimesh_node_sess *s = find_or_alloc_sess(am, mac);
		if (s && sender_ip && sender_ip[0])
			(void)snprintf(s->peer_ip, sizeof(s->peer_ip), "%s", sender_ip);
	}
	return 1;
}

static void send_ibox_discovery_probe(struct aimesh_runtime *am)
{
	uint8_t pkt[AIMESH_IBOX_PKT_LEN];
	uint32_t seq;

	if (!am || am->udp_disc_fd < 0)
		return;
	memset(pkt, 0, sizeof(pkt));
	seq = ++am->ibox_seq;
	pkt[0] = 0x0CU; /* SERVICE_ID_IBOX_INFO */
	pkt[1] = 0x15U; /* PACKET_TYPE_CMD */
	pkt[2] = 0x1FU; /* CMD_ID_GETINFO */
	pkt[3] = 0x00U;
	pkt[4] = (uint8_t)(seq & 0xFFU);
	pkt[5] = (uint8_t)((seq >> 8) & 0xFFU);
	pkt[6] = (uint8_t)((seq >> 16) & 0xFFU);
	pkt[7] = (uint8_t)((seq >> 24) & 0xFFU);

	if (am->test_mode) {
		(void)send(am->udp_disc_fd, pkt, sizeof(pkt), 0);
	} else {
		struct sockaddr_in bcast;
		memset(&bcast, 0, sizeof(bcast));
		bcast.sin_family = AF_INET;
		bcast.sin_port = htons(AIMESH_PORT_DISCOVERY);
		bcast.sin_addr.s_addr = htonl(INADDR_BROADCAST);
		(void)sendto(am->udp_disc_fd, pkt, sizeof(pkt), 0,
			     (struct sockaddr *)&bcast, (socklen_t)sizeof(bcast));
	}
}

/* ---- cfg_mnt Encrypted JSON Builders & Parsers ---- */

static const char *akm_to_aimesh_auth(uint8_t akm_mask, const char *pass)
{
	if (!pass || !pass[0] || (akm_mask & ZMESH_AKM_OPEN) != 0U)
		return "open";
	if ((akm_mask & ZMESH_AKM_PSK2_SAE) == ZMESH_AKM_PSK2_SAE)
		return "psk2sae";
	if ((akm_mask & ZMESH_AKM_SAE) != 0U)
		return "sae";
	return "psk2";
}

static size_t build_wireless_cfg_json(const struct aimesh_runtime *am,
				      const struct zmesh_mod_host_api *host,
				      bool is_rpt,
				      char *out, size_t out_cap)
{
	char essid[80], epsk[160];
	const char *auth = akm_to_aimesh_auth(host->akm_mask, host->passphrase);
	const char *crypto = (strcmp(auth, "open") == 0) ? "none" : "aes";
	int n;

	zmesh_json_escape(essid, sizeof(essid), host->ssid[0] ? host->ssid : "ZMesh");
	zmesh_json_escape(epsk, sizeof(epsk), host->passphrase);
	n = snprintf(out, out_cap,
		     "{\"%s\":\"1\",\"cfg_ver\":\"%u\",\"cfg_all\":\"1\","
		     "\"WIRELESS0\":{\"ssid\":\"%s\",\"wpa_psk\":\"%s\","
		     "\"auth_mode_x\":\"%s\",\"crypto\":\"%s\"},"
		     "\"WIRELESS1\":{\"ssid\":\"%s\",\"wpa_psk\":\"%s\","
		     "\"auth_mode_x\":\"%s\",\"crypto\":\"%s\"},"
		     "\"action_script\":\"restart_wireless\"}",
		     is_rpt ? "cfg_status" : "status",
		     (unsigned)am->cfg_ver,
		     essid, epsk, auth, crypto,
		     essid, epsk, auth, crypto);
	zmesh_wipe_secret(epsk, sizeof(epsk));
	if (n <= 0 || (size_t)n >= out_cap)
		return 0U;
	return (size_t)n;
}

static size_t pack_encrypted_cm_tlv(const uint8_t key32[32],
				    uint32_t tlv_type,
				    const char *json_str,
				    uint8_t *out, size_t out_cap)
{
	size_t ct_len = 0U;
	size_t pt_len;
	uint32_t crc;

	if (!out || !json_str || out_cap <= AIMESH_TLV_HDR_LEN)
		return 0U;
	/* Include trailing NUL byte to match libcfgmnt C string decryption expectations */
	pt_len = strlen(json_str) + 1U;
	if (zmesh_ecb256_seal_padded(key32, (const uint8_t *)json_str, pt_len,
				     out + AIMESH_TLV_HDR_LEN,
				     out_cap - AIMESH_TLV_HDR_LEN, &ct_len) != 0)
		return 0U;
	crc = zmesh_crc32_raw0(0U, out + AIMESH_TLV_HDR_LEN, ct_len);
	am_put_be32(out + 0U, tlv_type);
	am_put_be32(out + 4U, (uint32_t)ct_len);
	am_put_be32(out + 8U, crc);
	return AIMESH_TLV_HDR_LEN + ct_len;
}

static void parse_aimesh_radios_from_join(struct zmesh_node_ir *nd,
					  const char *jb, size_t jlen)
{
	char b2[24] = "", b5[24] = "";
	int ch2 = 6, ch5 = 36;
	struct zmesh_radio_ir *r0, *r1;

	(void)am_json_str(jb, jlen, "ap2g", b2, sizeof(b2));
	(void)am_json_str(jb, jlen, "ap5g", b5, sizeof(b5));
	(void)am_json_int(jb, jlen, "ch2g", &ch2);
	(void)am_json_int(jb, jlen, "ch5g", &ch5);

	if (nd->radio_count < 2U)
		nd->radio_count = 2U;

	r0 = &nd->radios[0];
	r0->present = true;
	r0->band = 0U;
	r0->channel = (uint8_t)(ch2 > 0 ? ch2 : 6);
	r0->bw_mhz = 40U;
	(void)snprintf(r0->htmode, sizeof(r0->htmode), "HE40");
	if (!b2[0] || !zmesh_parse_mac(b2, r0->bssid)) {
		memcpy(r0->bssid, nd->al_mac, 6U);
		r0->bssid_verified = false; /* FG-ZRM-10: guessed BSSID from AL MAC */
	} else {
		r0->bssid_verified = ((r0->bssid[0] & 0x01U) == 0U &&
				      !zmesh_mac_is_zero(r0->bssid));
	}
	memcpy(r0->ruid, r0->bssid, 6U);

	r1 = &nd->radios[1];
	r1->present = true;
	r1->band = 1U;
	r1->channel = (uint8_t)(ch5 > 14 ? ch5 : 149);
	r1->bw_mhz = 80U;
	(void)snprintf(r1->htmode, sizeof(r1->htmode), "HE80");
	if (!b5[0] || !zmesh_parse_mac(b5, r1->bssid)) {
		memcpy(r1->bssid, nd->al_mac, 6U);
		r1->bssid[5] ^= 0x01U;
		r1->bssid_verified = false; /* FG-ZRM-10: guessed BSSID (bssid[5]^=1) */
	} else {
		r1->bssid_verified = ((r1->bssid[0] & 0x01U) == 0U &&
				      !zmesh_mac_is_zero(r1->bssid));
	}
	memcpy(r1->ruid, r1->bssid, 6U);
}

static void parse_aimesh_stalist(const struct zmesh_mod_host_api *host,
				 struct zmesh_node_ir *nd,
				 const char *jb, size_t jlen)
{
	/*
	 * Supports both QWRT QMesh sta_list array entries and ASUS WEVENT/CLIENTLIST:
	 * {"mac":"<node_mac>","sta_list":[{"sta":"AA:...","band":"5G","rssi":-54,"tx":1201,"rx":867}]}
	 */
	const char *arr = strstr(jb, "\"sta_list\"");
	const char *p = arr ? strchr(arr, '[') : jb;
	const char *end = jb + jlen;
	uint64_t sweep_ms = host->now_ms;
	unsigned found = 0U;

	if (!p)
		p = jb;

	while (p < end) {
		const char *ob = memchr(p, '{', (size_t)(end - p));
		const char *oe;
		int depth = 1;
		const char *q;
		char smac[24] = "", sband[12] = "", sip[46] = "", shost[64] = "";
		int rssi = 0, tx = 0, rx = 0, online = 0;
		struct zmesh_client_ir cli;

		if (!ob)
			break;
		q = ob + 1;
		while (q < end && depth > 0) {
			if (*q == '"') {
				q++;
				while (q < end && *q != '"') {
					if (*q == '\\' && q + 1 < end)
						q++;
					q++;
				}
			} else if (*q == '{') {
				depth++;
			} else if (*q == '}') {
				depth--;
			}
			q++;
		}
		oe = q;
		p = (ob == jb) ? (ob + 1) : oe;

		if (!am_json_str(ob, (size_t)(oe - ob), "sta", smac, sizeof(smac)) &&
		    !am_json_str(ob, (size_t)(oe - ob), "sta_mac", smac, sizeof(smac))) {
			if (arr && am_json_str(ob, (size_t)(oe - ob), "mac", smac, sizeof(smac))) {
				/* Inside sta_list[], "mac" is STA MAC */
			} else {
				continue;
			}
		}

		memset(&cli, 0, sizeof(cli));
		if (!zmesh_parse_mac(smac, cli.mac) || zmesh_mac_is_zero(cli.mac) ||
		    memcmp(cli.mac, nd->al_mac, 6U) == 0)
			continue;

		(void)am_json_str(ob, (size_t)(oe - ob), "band", sband, sizeof(sband));
		(void)am_json_str(ob, (size_t)(oe - ob), "ip", sip, sizeof(sip));
		(void)am_json_str(ob, (size_t)(oe - ob), "hostname", shost, sizeof(shost));
		(void)am_json_int(ob, (size_t)(oe - ob), "rssi", &rssi);
		if (!am_json_int(ob, (size_t)(oe - ob), "tx_rate", &tx))
			(void)am_json_int(ob, (size_t)(oe - ob), "tx", &tx);
		if (!am_json_int(ob, (size_t)(oe - ob), "rx_rate", &rx))
			(void)am_json_int(ob, (size_t)(oe - ob), "rx", &rx);
		(void)am_json_int(ob, (size_t)(oe - ob), "online", &online);

		(void)snprintf(cli.conn_type, sizeof(cli.conn_type),
			       (strcasecmp(sband, "wired") == 0 || strcasecmp(sband, "LAN") == 0)
			       ? "wired" : "wifi");
		(void)snprintf(cli.band, sizeof(cli.band), "%s",
			       sband[0] ? sband : "5G");
		(void)snprintf(cli.vap_role, sizeof(cli.vap_role), "main");
		if (sip[0])
			(void)snprintf(cli.ip, sizeof(cli.ip), "%s", sip);
		if (shost[0])
			(void)snprintf(cli.hostname, sizeof(cli.hostname), "%s", shost);
		if (rssi < 0)
			cli.signal_dbm = (int8_t)(rssi < -100 ? -100 : rssi);
		if (tx > 0)
			cli.tx_mbps = (uint16_t)(tx > 65535 ? 65535 : tx);
		if (rx > 0)
			cli.rx_mbps = (uint16_t)(rx > 65535 ? 65535 : rx);
		if (online > 0)
			cli.online_sec = (uint32_t)online;
		cli.source_bit = (strcmp(cli.conn_type, "wired") == 0)
			? ZMESH_CLI_SRC_OEM_WIRED : ZMESH_CLI_SRC_OEM_WIFI;

		if (nd->radio_count >= 2U && strstr(cli.band, "2") != NULL)
			memcpy(cli.bssid, nd->radios[0].bssid, 6U);
		else if (nd->radio_count >= 2U)
			memcpy(cli.bssid, nd->radios[1].bssid, 6U);

		if (host->report_client)
			host->report_client(host->host_ctx, nd->al_mac, &cli);
		found++;
	}

	if (arr && found > 0U && host->prune_node_clients && sweep_ms > 0ULL)
		host->prune_node_clients(host->host_ctx, nd->al_mac,
					 ZMESH_CLI_SRC_OEM_WIFI, sweep_ms);
}

/* ---- TCP 7788 Handshake & Encrypted Message Processor ---- */

static int handle_tcp_cm_tlv(struct aimesh_runtime *am,
			     const struct zmesh_mod_host_api *host,
			     struct aimesh_tcp_conn *c,
			     uint32_t tlv_type,
			     const uint8_t *val, size_t len)
{
	c->tx_len = 0U;
	c->tx_off = 0U;

	if (tlv_type == CM_TLV_REQ_KU) {
		uint8_t inner[AIMESH_TLV_HDR_LEN + 640];
		size_t ilen = cm_tlv_pack(inner, sizeof(inner), CM_SUB_PUB_OR_NC,
					  am->spki_pem, am->spki_pem_len);
		if (ilen == 0U)
			return -1;
		c->tx_len = cm_tlv_pack(c->tx_buf, sizeof(c->tx_buf),
					CM_TLV_RES_KU, inner, ilen);
		return (c->tx_len > 0U) ? 0 : -1;
	}

	if (tlv_type == CM_TLV_REQ_NC) {
		uint8_t pt[128], ns[32], km[32], nc[32], sk_in[96];
		uint8_t res_pt[128], res_ct[160];
		size_t pt_len = 0U, off = 0U, sub_len = 0U, cons = 0U, ct_len = 0U;
		size_t l1, l2;
		uint32_t stype = 0U;
		const uint8_t *sval = NULL;
		bool got_km = false, got_nc = false;

		if (len != ZMESH_RSA2048_BYTES)
			return -1;
		if (!am->test_mode) {
			if (am->rsa_win_ms == 0ULL || host->now_ms < am->rsa_win_ms ||
			    host->now_ms - am->rsa_win_ms >= 1000ULL) {
				am->rsa_win_ms = host->now_ms;
				am->rsa_win_cnt = 0U;
			}
			if (am->rsa_win_cnt >= 4U)
				return -1;
			am->rsa_win_cnt++;
		}
		if (zmesh_rsa2048_priv_decrypt_pkcs1(&am->rsa_key, val,
						     pt, sizeof(pt), &pt_len) != 0)
			return -1;

		while (off < pt_len) {
			if (cm_tlv_unpack(pt + off, pt_len - off, 64U,
					  &stype, &sval, &sub_len, &cons) != 1) {
				zmesh_wipe_secret(pt, sizeof(pt));
				return -1;
			}
			if (stype == CM_SUB_KM && sub_len == 32U) {
				memcpy(km, sval, 32U);
				got_km = true;
			} else if (stype == CM_SUB_PUB_OR_NC && sub_len == 32U) {
				memcpy(nc, sval, 32U);
				got_nc = true;
			}
			off += cons;
		}
		zmesh_wipe_secret(pt, sizeof(pt));
		if (!got_km || !got_nc) {
			zmesh_wipe_secret(km, sizeof(km));
			zmesh_wipe_secret(nc, sizeof(nc));
			return -1;
		}

		/* SK[32] = SHA256(KM[32] || NC[32] || NS[32]) (FG-ZIR-13) */
		zmesh_rng_bytes(ns, sizeof(ns));
		memcpy(sk_in + 0U, km, 32U);
		memcpy(sk_in + 32U, nc, 32U);
		memcpy(sk_in + 64U, ns, 32U);
		zmesh_hash256_oneshot(sk_in, sizeof(sk_in), c->sk);
		c->has_sk = true;
		zmesh_wipe_secret(sk_in, sizeof(sk_in));

		/* RES_NC = AES-256-ECB(key=KM, Inner(0x02, NC[32]) || Inner(0x03, NS[32])) */
		l1 = cm_tlv_pack(res_pt, sizeof(res_pt), CM_SUB_PUB_OR_NC, nc, 32U);
		l2 = cm_tlv_pack(res_pt + l1, sizeof(res_pt) - l1, CM_SUB_NS, ns, 32U);
		if (l1 == 0U || l2 == 0U ||
		    zmesh_ecb256_seal_padded(km, res_pt, l1 + l2,
					     res_ct, sizeof(res_ct), &ct_len) != 0) {
			zmesh_wipe_secret(km, sizeof(km));
			zmesh_wipe_secret(nc, sizeof(nc));
			zmesh_wipe_secret(ns, sizeof(ns));
			zmesh_wipe_secret(res_pt, sizeof(res_pt));
			return -1;
		}
		zmesh_wipe_secret(km, sizeof(km));
		zmesh_wipe_secret(nc, sizeof(nc));
		zmesh_wipe_secret(ns, sizeof(ns));
		zmesh_wipe_secret(res_pt, sizeof(res_pt));

		c->tx_len = cm_tlv_pack(c->tx_buf, sizeof(c->tx_buf),
					CM_TLV_RES_NC, res_ct, ct_len);
		return (c->tx_len > 0U) ? 0 : -1;
	}

	if (tlv_type == CM_TLV_REP_OK) {
		if (!c->has_sk)
			return -1;
		c->handshake_done = true;
		c->tx_len = cm_tlv_pack(c->tx_buf, sizeof(c->tx_buf),
					CM_TLV_ACK_OK, NULL, 0U);
		return (c->tx_len > 0U) ? 0 : -1;
	}

	if (!c->has_sk)
		return -1;

	/* Encrypted JSON messages under SK[32] */
	if (tlv_type == CM_TLV_ACK_JOIN || tlv_type == CM_TLV_ACK_GKEY ||
	    tlv_type == CM_TLV_ACK_CHK) {
		if (!zmesh_mac_is_zero(c->peer_mac) && host->find_node) {
			struct zmesh_node_ir *nd = host->find_node(host->host_ctx, c->peer_mac);
			if (nd && tlv_type == CM_TLV_ACK_JOIN)
				(void)snprintf(nd->tx_status, sizeof(nd->tx_status), "synced");
		}
		return 0;
	}

	{
		char *jbuf;
		char *resp_json;
		size_t jlen = 0U;
		char mac_s[24] = "", model_s[48] = "", fw_s[32] = "", ip_s[46] = "";
		struct zmesh_node_ir *nd = NULL;
		struct aimesh_node_sess *sess = NULL;

		if (len == 0U || (len & 15U) != 0U)
			return -1;
		jbuf = (char *)malloc(AIMESH_MAX_TLV_BODY + 1U);
		resp_json = (char *)malloc(2048U);
		if (!jbuf || !resp_json) {
			free(jbuf);
			free(resp_json);
			return -1;
		}
		if (zmesh_ecb256_open_padded(c->sk, val, len,
					     (uint8_t *)jbuf, AIMESH_MAX_TLV_BODY, &jlen) != 0) {
			free(jbuf);
			free(resp_json);
			return -1;
		}
		jbuf[jlen] = '\0';
		jlen = strnlen(jbuf, jlen);

		if (am_json_str(jbuf, jlen, "mac", mac_s, sizeof(mac_s)) ||
		    am_json_str(jbuf, jlen, "re_mac", mac_s, sizeof(mac_s))) {
			uint8_t pm[6];
			if (zmesh_parse_mac(mac_s, pm) && !zmesh_mac_is_zero(pm) &&
			    (pm[0] & 1U) == 0U) {
				memcpy(c->peer_mac, pm, 6U);
			}
		}

		{
			bool need_auth = (tlv_type == CM_TLV_REQ_JOIN ||
					  tlv_type == CM_TLV_REQ_GKEY ||
					  tlv_type == CM_TLV_REQ_RPT);
			bool peer_authorized = false;
			bool unbound = false;

			if (!zmesh_mac_is_zero(c->peer_mac)) {
				unbound = host->is_node_unbound &&
					  host->is_node_unbound(host->host_ctx, c->peer_mac);
				if (unbound && !host->pairing_open) {
					am_forget_auth_peer(am, c->peer_mac);
					zmesh_wipe_secret(jbuf, AIMESH_MAX_TLV_BODY + 1U);
					free(jbuf);
					free(resp_json);
					return -1;
				}
				if (!unbound) {
					struct zmesh_node_ir *existing = host->find_node
						? host->find_node(host->host_ctx, c->peer_mac) : NULL;
					if ((existing && existing->encrypted_ready) ||
					    am_is_auth_peer(am, c->peer_mac))
						peer_authorized = true;
				}
			}

			if (need_auth && (zmesh_mac_is_zero(c->peer_mac) ||
					  (!peer_authorized && !host->pairing_open))) {
				zmesh_wipe_secret(jbuf, AIMESH_MAX_TLV_BODY + 1U);
				free(jbuf);
				free(resp_json);
				return -1;
			}

			if (!zmesh_mac_is_zero(c->peer_mac)) {
				if (need_auth && (host->pairing_open || peer_authorized))
					am_record_auth_peer(am, c->peer_mac);
				if (host->find_or_add_node)
					nd = host->find_or_add_node(host->host_ctx, c->peer_mac, "aimesh");
				sess = find_or_alloc_sess(am, c->peer_mac);
				if (sess) {
					memcpy(sess->sk, c->sk, 32U);
					sess->has_sk = true;
					if (c->peer_ip[0])
						(void)snprintf(sess->peer_ip, sizeof(sess->peer_ip),
							       "%s", c->peer_ip);
				}
			}
		}

		if (nd) {
			(void)snprintf(nd->proto_id, sizeof(nd->proto_id), "aimesh");
			nd->encrypted_ready = true;
			nd->need_re_pair = false;
			if (c->peer_ip[0] && !nd->mgmt_ip[0])
				(void)snprintf(nd->mgmt_ip, sizeof(nd->mgmt_ip), "%s", c->peer_ip);
			nd->caps_mask |= ZMESH_CAP_LED | ZMESH_CAP_LOCATE | ZMESH_CAP_REBOOT |
					 ZMESH_CAP_RADIO_OVERRIDE | ZMESH_CAP_STEER | ZMESH_CAP_KICK;
		}

		refresh_cfg_ver(am, host);

		switch (tlv_type) {
		case CM_TLV_REQ_JOIN:
			if (nd) {
				if (am_json_str(jbuf, jlen, "model", model_s, sizeof(model_s)) ||
				    am_json_str(jbuf, jlen, "product_id", model_s, sizeof(model_s)) ||
				    am_json_str(jbuf, jlen, "productid", model_s, sizeof(model_s)) ||
				    am_json_str(jbuf, jlen, "frs_model_name", model_s, sizeof(model_s))) {
					(void)snprintf(nd->model, sizeof(nd->model), "%s", model_s);
					if (!nd->name[0])
						(void)snprintf(nd->name, sizeof(nd->name), "%s", model_s);
				}
				if (am_json_str(jbuf, jlen, "fwver", fw_s, sizeof(fw_s)))
					(void)snprintf(nd->fw_ver, sizeof(nd->fw_ver), "%s", fw_s);
				if (am_json_str(jbuf, jlen, "ip", ip_s, sizeof(ip_s)) && ip_s[0]) {
					(void)snprintf(nd->mgmt_ip, sizeof(nd->mgmt_ip), "%s", ip_s);
					if (sess)
						(void)snprintf(sess->peer_ip, sizeof(sess->peer_ip), "%s", ip_s);
				}
				if (!nd->vendor[0])
					(void)snprintf(nd->vendor, sizeof(nd->vendor), "%s",
						       am_contains_icase(nd->model, "QWRT")
						       ? "QWRT (QMesh)" : "ASUS AiMesh");
				parse_aimesh_radios_from_join(nd, jbuf, jlen);
				(void)snprintf(nd->tx_status, sizeof(nd->tx_status), "joined");
			}
			if (build_wireless_cfg_json(am, host, false, resp_json, 2048U) > 0U) {
				if (sess) {
					sess->synced_cfg_ver = am->cfg_ver;
					sess->pending_sync = false;
				}
				if (nd) {
					uint8_t r;
					for (r = 0U; r < nd->radio_count && r < ZMESH_MAX_RADIOS; ++r)
						(void)snprintf(nd->radios[r].ssid,
							       sizeof(nd->radios[r].ssid),
							       "%s", host->ssid);
				}
				c->tx_len = pack_encrypted_cm_tlv(c->sk, CM_TLV_RSP_JOIN,
								  resp_json, c->tx_buf, sizeof(c->tx_buf));
			}
			break;

		case CM_TLV_REQ_GKEY:
			(void)snprintf(resp_json, 2048U,
				       "{\"key\":\"%s\",\"time\":\"86400\"}",
				       am->group_key_hex);
			c->tx_len = pack_encrypted_cm_tlv(c->sk, CM_TLV_RSP_GKEY,
							  resp_json, c->tx_buf, sizeof(c->tx_buf));
			break;

		case CM_TLV_REQ_RPT: {
			int rpt_ver = 0, rssi = 0;
			(void)am_json_int(jbuf, jlen, "cfg_ver", &rpt_ver);
			if (nd && am_json_int(jbuf, jlen, "rssi", &rssi) && rssi < 0) {
				nd->link_rssi_dbm = (int8_t)(rssi < -100 ? -100 : rssi);
				nd->backhaul = ZMESH_LINK_WIFI_4ADDR;
			}
			if ((uint32_t)rpt_ver != am->cfg_ver || (sess && sess->pending_sync)) {
				if (build_wireless_cfg_json(am, host, true, resp_json, 2048U) > 0U) {
					if (sess) {
						sess->synced_cfg_ver = am->cfg_ver;
						sess->pending_sync = false;
					}
					if (nd)
						(void)snprintf(nd->tx_status, sizeof(nd->tx_status), "synced");
					c->tx_len = pack_encrypted_cm_tlv(c->sk, CM_TLV_RSP_RPT,
									  resp_json, c->tx_buf,
									  sizeof(c->tx_buf));
				}
			} else {
				(void)snprintf(resp_json, 2048U,
					       "{\"cfg_status\":\"0\",\"cfg_ver\":\"%u\"}",
					       (unsigned)am->cfg_ver);
				c->tx_len = pack_encrypted_cm_tlv(c->sk, CM_TLV_RSP_RPT,
								  resp_json, c->tx_buf, sizeof(c->tx_buf));
			}
			break;
		}

		case CM_TLV_REQ_STALIST:
		case CM_TLV_REQ_CLIENTLIST:
		case CM_TLV_REQ_WEVENT: {
			uint32_t rtype = (tlv_type == CM_TLV_REQ_STALIST) ? CM_TLV_RSP_STALIST :
					 (tlv_type == CM_TLV_REQ_CLIENTLIST) ? CM_TLV_RSP_CLIENTLIST :
					 CM_TLV_RSP_WEVENT;
			if (nd)
				parse_aimesh_stalist(host, nd, jbuf, jlen);
			(void)snprintf(resp_json, 2048U, "{\"status\":\"0\"}");
			c->tx_len = pack_encrypted_cm_tlv(c->sk, rtype,
							  resp_json, c->tx_buf, sizeof(c->tx_buf));
			break;
		}

		case CM_TLV_REQ_CHK:
		case CM_TLV_REQ_CHANGED_CONFIG: {
			uint32_t rtype = (tlv_type == CM_TLV_REQ_CHK)
				? CM_TLV_RSP_CHK : CM_TLV_RSP_CHANGED_CONFIG;
			(void)snprintf(resp_json, 2048U, "{\"status\":\"0\"}");
			c->tx_len = pack_encrypted_cm_tlv(c->sk, rtype,
							  resp_json, c->tx_buf, sizeof(c->tx_buf));
			break;
		}

		default:
			break;
		}

		zmesh_wipe_secret(jbuf, AIMESH_MAX_TLV_BODY);
		zmesh_wipe_secret(resp_json, 2048U);
		free(jbuf);
		free(resp_json);
	}
	return 0;
}

static void pump_tcp_conns(struct aimesh_runtime *am,
			   const struct zmesh_mod_host_api *host)
{
	size_t i;

	if (am->tcp_cm_lfd >= 0) {
		for (;;) {
			struct sockaddr_in peer;
			socklen_t plen = (socklen_t)sizeof(peer);
			int cfd = accept(am->tcp_cm_lfd, (struct sockaddr *)&peer, &plen);
			char ip[46] = "";
			int fl;
			bool placed = false;

			if (cfd < 0)
				break;
			fl = fcntl(cfd, F_GETFL, 0);
			if (fl >= 0)
				(void)fcntl(cfd, F_SETFL, fl | O_NONBLOCK);
			(void)inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof(ip));
			for (i = 0U; i < AIMESH_MAX_TCP_CONNS; ++i) {
				if (am->conns[i].fd < 0) {
					close_tcp_conn(&am->conns[i]);
					am->conns[i].fd = cfd;
					am->conns[i].created_ms = host->now_ms;
					am->conns[i].last_io_ms = host->now_ms;
					(void)snprintf(am->conns[i].peer_ip,
						       sizeof(am->conns[i].peer_ip), "%s", ip);
					placed = true;
					break;
				}
			}
			if (!placed)
				(void)close(cfd);
		}
	}

	for (i = 0U; i < AIMESH_MAX_TCP_CONNS; ++i) {
		struct aimesh_tcp_conn *c = &am->conns[i];
		unsigned burst;

		if (c->fd < 0)
			continue;
		if (host->now_ms > c->last_io_ms &&
		    host->now_ms - c->last_io_ms > AIMESH_CONN_TIMEOUT_MS) {
			close_tcp_conn(c);
			continue;
		}

		for (burst = 0U; burst < 12U && c->fd >= 0; ++burst) {
			bool progress = false;

			if (c->tx_off < c->tx_len) {
				ssize_t w = send(c->fd, c->tx_buf + c->tx_off,
						 c->tx_len - c->tx_off, 0);
				if (w > 0) {
					c->tx_off += (size_t)w;
					c->last_io_ms = host->now_ms;
					progress = true;
					if (c->tx_off >= c->tx_len) {
						c->tx_len = 0U;
						c->tx_off = 0U;
					}
				} else if (w < 0 && errno != EINTR &&
					   errno != EAGAIN && errno != EWOULDBLOCK) {
					close_tcp_conn(c);
					break;
				}
			}

			if (c->fd >= 0 && c->tx_off >= c->tx_len &&
			    c->rx_len < sizeof(c->rx_buf)) {
				ssize_t r = recv(c->fd, c->rx_buf + c->rx_len,
						 sizeof(c->rx_buf) - c->rx_len, 0);
				if (r > 0) {
					c->rx_len += (size_t)r;
					c->last_io_ms = host->now_ms;
					progress = true;
				} else if (r == 0) {
					close_tcp_conn(c);
					break;
				} else if (errno != EINTR && errno != EAGAIN &&
					   errno != EWOULDBLOCK) {
					close_tcp_conn(c);
					break;
				}
			}

			while (c->fd >= 0 && c->tx_len == 0U && c->rx_len >= AIMESH_TLV_HDR_LEN) {
				uint32_t t = 0U;
				const uint8_t *v = NULL;
				size_t l = 0U, cons = 0U;
				int urc = cm_tlv_unpack(c->rx_buf, c->rx_len, AIMESH_MAX_TLV_BODY,
							&t, &v, &l, &cons);
				if (urc == 0)
					break;
				if (urc < 0 || handle_tcp_cm_tlv(am, host, c, t, v, l) != 0) {
					close_tcp_conn(c);
					break;
				}
				if (cons < c->rx_len)
					memmove(c->rx_buf, c->rx_buf + cons, c->rx_len - cons);
				c->rx_len -= cons;
				progress = true;
			}

			if (!progress)
				break;
		}
	}
}

static void pump_udp_sockets(struct aimesh_runtime *am,
			     const struct zmesh_mod_host_api *host)
{
	uint8_t *pkt = am->udp_scratch;
	size_t pkt_cap = sizeof(am->udp_scratch);

	if (am->udp_disc_fd >= 0) {
		for (;;) {
			struct sockaddr_in sin;
			socklen_t slen = (socklen_t)sizeof(sin);
			char ip[46] = "";
			ssize_t n;

			memset(&sin, 0, sizeof(sin));
			n = recvfrom(am->udp_disc_fd, pkt, pkt_cap, 0,
				     (struct sockaddr *)&sin, &slen);
			if (n <= 0)
				break;
			if (sin.sin_family == AF_INET)
				(void)inet_ntop(AF_INET, &sin.sin_addr, ip, sizeof(ip));
			if ((size_t)n == AIMESH_IBOX_PKT_LEN &&
			    pkt[0] == 0x0CU && pkt[1] == 0x15U && pkt[2] == 0x1FU &&
			    !am->test_mode && sin.sin_family == AF_INET) {
				/* Reply to QWRT/AiMesh Node UDP 9999 GETINFO with CAP ACK */
				uint8_t rsp[AIMESH_IBOX_PKT_LEN];
				memset(rsp, 0, sizeof(rsp));
				rsp[0] = 0x0CU;
				rsp[1] = 0x16U;
				rsp[2] = 0x1FU;
				rsp[3] = 0x00U;
				memcpy(rsp + 4U, pkt + 4U, 4U);
				(void)snprintf((char *)rsp + 0x88U, 32U, "255.255.255.0");
				(void)snprintf((char *)rsp + 0xA8U, 32U, "ZWRT");
				(void)snprintf((char *)rsp + 0xC8U, 32U, "%.31s",
					       host->ssid[0] ? host->ssid : "ZMesh");
				memcpy(rsp + 0xF9U, host->local_al_mac, 6U);
				rsp[0xFFU] = 4U; /* CAP controller */
				rsp[0x110U] = 0x82U;
				rsp[0x111U] = 0x80U;
				rsp[0x112U] = 0x88U;
				rsp[0x113U] = 0x00U;
				(void)sendto(am->udp_disc_fd, rsp, sizeof(rsp), 0,
					     (struct sockaddr *)&sin, slen);
			}
			(void)zmesh_aimesh_parse_ibox_pkt(host, pkt, (size_t)n,
							  ip[0] ? ip : "192.168.1.3");
		}
	}

	if (am->udp_cm_fd >= 0) {
		for (;;) {
			struct sockaddr_in sin;
			socklen_t slen = (socklen_t)sizeof(sin);
			uint32_t t = 0U;
			const uint8_t *v = NULL;
			size_t l = 0U, cons = 0U;
			ssize_t n = recvfrom(am->udp_cm_fd, pkt, pkt_cap, 0,
					     (struct sockaddr *)&sin, &slen);
			if (n <= 0)
				break;
			if (cm_tlv_unpack(pkt, (size_t)n, pkt_cap - AIMESH_TLV_HDR_LEN,
					  &t, &v, &l, &cons) == 1 &&
			    t == CM_TLV_RSP_NTF) {
				/* Node acknowledged controller UDP 7788 REQ_NTF */
				(void)v;
			}
		}
	}
}

/* ---- Active UDP 7788 REQ_NTF Sender ---- */

static zmesh_err_t send_udp_req_ntf(struct aimesh_runtime *am,
				    struct zmesh_node_ir *target,
				    const char *json_payload)
{
	struct aimesh_node_sess *sess = find_or_alloc_sess(am, target->al_mac);
	const uint8_t *key = (sess && sess->has_sk) ? sess->sk : am->gk;
	const char *dst_ip = target->mgmt_ip[0] ? target->mgmt_ip :
			     (sess && sess->peer_ip[0]) ? sess->peer_ip : "";
	uint8_t *pkt = am->udp_scratch;
	size_t plen;

	if (am->udp_cm_fd < 0)
		return ZMESH_ERR_IO;
	plen = pack_encrypted_cm_tlv(key, CM_TLV_REQ_NTF, json_payload,
				     pkt, sizeof(am->udp_scratch));
	if (plen == 0U)
		return ZMESH_ERR_IO;

	if (am->test_mode) {
		ssize_t w = send(am->udp_cm_fd, pkt, plen, 0);
		return (w == (ssize_t)plen) ? ZMESH_OK : ZMESH_ERR_IO;
	}

	{
		struct sockaddr_in sin;
		if (!dst_ip[0])
			return ZMESH_ERR_NOENT;
		memset(&sin, 0, sizeof(sin));
		sin.sin_family = AF_INET;
		sin.sin_port = htons(AIMESH_PORT_CFGMNT);
		if (inet_pton(AF_INET, dst_ip, &sin.sin_addr) != 1)
			return ZMESH_ERR_INVAL;
		if (sendto(am->udp_cm_fd, pkt, plen, 0,
			   (struct sockaddr *)&sin, (socklen_t)sizeof(sin)) < 0)
			return ZMESH_ERR_IO;
	}
	return ZMESH_OK;
}

/* ---- Module Lifecycle Hooks ---- */

static void aimesh_on_tick(const struct zmesh_mod_host_api *host,
			   struct zmesh_node_ir *nodes, size_t node_count)
{
	struct aimesh_runtime *am;

	(void)nodes;
	(void)node_count;
	if (!host || host->is_agent_role)
		return;
	am = ensure_runtime();
	if (!am)
		return;
	ensure_aimesh_sockets(am, host);
	refresh_cfg_ver(am, host);

	if (am->last_probe_ms == 0ULL ||
	    host->now_ms - am->last_probe_ms >= AIMESH_PROBE_PERIOD_MS) {
		send_ibox_discovery_probe(am);
		am->last_probe_ms = host->now_ms;
	}

	pump_udp_sockets(am, host);
	pump_tcp_conns(am, host);
}

static zmesh_err_t aimesh_exec_action(const struct zmesh_mod_host_api *host,
				      struct zmesh_node_ir *target,
				      const struct zmesh_action_ir *act)
{
	struct aimesh_runtime *am;
	struct aimesh_node_sess *sess;
	char *jbuf;
	size_t jcap;
	zmesh_err_t rc;

	if (!host || !target || !act)
		return ZMESH_ERR_INVAL;
	if (host->is_agent_role)
		return ZMESH_ERR_UNSUPPORTED;
	if (strcmp(target->proto_id, "aimesh") != 0)
		return ZMESH_ERR_UNSUPPORTED;
	am = ensure_runtime();
	if (!am)
		return ZMESH_ERR_NOMEM;
	ensure_aimesh_sockets(am, host);
	sess = find_or_alloc_sess(am, target->al_mac);
	jbuf = am->json_scratch;
	jcap = sizeof(am->json_scratch);

	switch (act->kind) {
	case ZMESH_ACT_ADOPT:
		send_ibox_discovery_probe(am);
		pump_udp_sockets(am, host);
		pump_tcp_conns(am, host);
		return ZMESH_OK;

	case ZMESH_ACT_WIRELESS_SYNC: {
		uint8_t r;
		refresh_cfg_ver(am, host);
		if (sess)
			sess->pending_sync = true;
		if (build_wireless_cfg_json(am, host, false, jbuf, jcap) == 0U)
			return ZMESH_ERR_NOSPC;
		rc = send_udp_req_ntf(am, target, jbuf);
		zmesh_wipe_secret(jbuf, jcap);
		if (rc == ZMESH_OK) {
			for (r = 0U; r < target->radio_count && r < ZMESH_MAX_RADIOS; ++r)
				(void)snprintf(target->radios[r].ssid,
					       sizeof(target->radios[r].ssid),
					       "%s", host->ssid);
			(void)snprintf(target->tx_status, sizeof(target->tx_status), "synced");
		}
		return rc;
	}

	case ZMESH_ACT_STEER: {
		char smac[18], tbss[18];
		unsigned blk_sec;

		if (zmesh_mac_is_zero(act->sta_mac) ||
		    !zmesh_is_verified_unicast_bssid(act->target_bssid))
			return ZMESH_ERR_INVAL;
		/* FG-ZRM-16 / M4-R3: Phase-1 Soft -> BLOCK_TIME:0 (zero lockout); Phase-2 Hard -> BLOCK_TIME:3 */
		blk_sec = ((act->steer_flags & ZMESH_STEER_F_HARD) != 0U) ? 3U : 0U;
		format_mac_upper(act->sta_mac, smac);
		format_mac_upper(act->target_bssid, tbss);
		(void)snprintf(jbuf, jcap,
			       "{\"RAST\":{\"EID\":3,\"STA\":\"%s\","
			       "\"TARGET_AP\":\"%s\",\"BLOCK_TIME\":%u}}",
			       smac, tbss, blk_sec);
		rc = send_udp_req_ntf(am, target, jbuf);
		if (rc == ZMESH_OK)
			(void)snprintf(target->tx_status, sizeof(target->tx_status), "steered");
		return rc;
	}

	case ZMESH_ACT_KICK: {
		char smac[18];
		format_mac_upper(act->sta_mac, smac);
		(void)snprintf(jbuf, jcap,
			       "{\"RAST\":{\"EID\":2,\"STA\":\"%s\",\"BLOCK_TIME\":10}}",
			       smac);
		rc = send_udp_req_ntf(am, target, jbuf);
		if (rc == ZMESH_OK)
			(void)snprintf(target->tx_status, sizeof(target->tx_status), "kicked");
		return rc;
	}

	case ZMESH_ACT_LED_ON:
	case ZMESH_ACT_LED_OFF:
	case ZMESH_ACT_LOCATE: {
		bool on = (act->kind != ZMESH_ACT_LED_OFF);
		(void)snprintf(jbuf, jcap,
			       "{\"action_script\":\"ctrl_led\",\"led_val\":\"%u\"}",
			       on ? 1U : 0U);
		rc = send_udp_req_ntf(am, target, jbuf);
		if (rc == ZMESH_OK)
			target->light_state = on ? 1 : 0;
		return rc;
	}

	case ZMESH_ACT_REBOOT:
		(void)snprintf(jbuf, jcap, "{\"action_script\":\"reboot\"}");
		rc = send_udp_req_ntf(am, target, jbuf);
		if (rc == ZMESH_OK)
			(void)snprintf(target->tx_status, sizeof(target->tx_status), "rebooting");
		return rc;

	case ZMESH_ACT_UNBIND:
		(void)snprintf(jbuf, jcap, "{\"action_script\":\"leave\"}");
		(void)send_udp_req_ntf(am, target, jbuf);
		if (sess)
			zmesh_wipe_secret(sess, sizeof(*sess));
		return ZMESH_OK;

	default:
		return ZMESH_ERR_UNSUPPORTED;
	}
}

static const struct zmesh_proto_ops g_aimesh_ops = {
	.match_frame  = aimesh_match,
	.decode_to_ir = aimesh_decode,
	.lower_intent = NULL,
	.lower_roam   = NULL,
	.on_rx_cmdu   = NULL,
	.on_tick      = aimesh_on_tick,
	.exec_action  = aimesh_exec_action
};

static const struct zmesh_mod_desc g_aimesh_desc = {
	.abi_version = ZMESH_MOD_ABI_VERSION,
	.struct_size = sizeof(struct zmesh_mod_desc),
	.kind        = ZMESH_MOD_KIND_PROTOCOL,
	.id          = "aimesh",
	.name        = "Agentless QMesh / ASUS AiMesh (cfg_mnt + asusdiscovery)",
	.version     = "1.0.0",
	.vendor      = "ASUS / QWRT QMesh",
	.ethertype   = ZMESH_ETH_P_LLDP,
	.oui         = { ZMESH_AIMESH_OUI_0, ZMESH_AIMESH_OUI_1, ZMESH_AIMESH_OUI_2 },
	.has_oui     = true,
	.caps        = ZMESH_MOD_CAP_OEM_VENDOR | ZMESH_MOD_CAP_ROAM_BTM |
		       ZMESH_MOD_CAP_AGENTLESS_L3,
	.proto_ops   = &g_aimesh_ops
};

#ifdef ZMESH_MOD_BUILTIN
const struct zmesh_mod_desc *zmesh_mod_aimesh_desc(void)
{
	return &g_aimesh_desc;
}
#else
const struct zmesh_mod_desc *zmesh_mod_get_desc(void)
{
	return &g_aimesh_desc;
}
#endif
