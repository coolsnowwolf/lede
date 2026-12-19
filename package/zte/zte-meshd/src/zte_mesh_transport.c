/* SPDX-License-Identifier: GPL-2.0-only */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <linux/ioctl.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <linux/types.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <libubox/blobmsg_json.h>
#include <libubox/uloop.h>
#include <libubus.h>

#include "zte_mesh_crypto.h"
#include "zte_mesh_1905.h"
#include "zte_mesh_lldp.h"

#if defined(__has_include) && __has_include(<linux/zte_npu_ctl.h>)
#include <linux/zte_npu_ctl.h>
#else
#define ZTE_NPU_CTL_IOC_MAGIC		'N'
#define ZTE_NPU_MESH_ROAM_F_ALL_BACKHAUL	(1U << 0)

struct zte_npu_mesh_roam_req {
	__u8  sta_mac[6];
	__u16 vid;
	__u32 new_ifindex;
	__u32 flags;
	__u32 flushed_fdb;
	__u32 flushed_flows;
};

#define ZTE_NPU_CTL_IOC_MESH_ROAM \
	_IOWR(ZTE_NPU_CTL_IOC_MAGIC, 0x0b, struct zte_npu_mesh_roam_req)
#endif

_Static_assert(sizeof(struct zte_npu_mesh_roam_req) == 24,
	       "zte_npu_mesh_roam_req ABI size must be 24 bytes");

#define ZTE_NPU_CTL_DEV		"/dev/zx279133-ctl"
#define MESH_MCAST_GRP		"239.255.76.15"
#define MESH_PORT		17615
#define MAX_PKT			16384
#define REPLAY_SLOTS		128
#define REPLAY_WIN_SEC		35LL
#define MESH_MAX_PEERS		32
#define DIAG_RING_SIZE		24U

static const uint8_t I1905_MCAST_ADDR[6] = { 0x01, 0x80, 0xC2, 0x00, 0x00, 0x13 };
static const uint8_t LLDP_MCAST_ADDR[6]  = { 0x01, 0x80, 0xC2, 0x00, 0x00, 0x0E };

static int64_t mono_sec(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
		return (int64_t)ts.tv_sec;
	return 0;
}

static int hex_nibble(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

static bool parse_mac_any(const char *s, uint8_t out[6], bool allow_mcast)
{
	uint8_t nibs[12];
	unsigned int n = 0;
	uint8_t or_all = 0;

	if (!s)
		return false;
	for (const char *p = s; *p; p++) {
		if (*p == ':' || *p == '-')
			continue;
		int v = hex_nibble(*p);
		if (v < 0 || n >= 12U)
			return false;
		nibs[n++] = (uint8_t)v;
	}
	if (n != 12U)
		return false;
	for (unsigned int i = 0; i < 6U; i++) {
		out[i] = (uint8_t)((nibs[i * 2U] << 4) | nibs[i * 2U + 1U]);
		or_all |= out[i];
	}
	if (or_all == 0U)
		return false;
	if (!allow_mcast && (out[0] & 0x01U))
		return false;
	return true;
}

static bool parse_unicast_mac(const char *s, __u8 out[6])
{
	return parse_mac_any(s, out, false);
}

struct replay_slot {
	uint64_t fp;
	int64_t exp_mono;
};

struct peer_replay_state {
	bool used;
	uint32_t ip_be;
	uint64_t boot_nonce;
	uint32_t max_seq;
	uint64_t win_bitmap;
	uint64_t retired_nonces[8];
	unsigned int retired_idx;
	int64_t last_rx_mono;
};

struct diag_entry {
	bool used;
	int64_t ts_mono;
	char src_mac[18];
	char ifname[16];
	char stage[36];
	char detail[168];
};

static int g_sock = -1;
static int g_l2_sock = -1;
static int g_lldp_sock = -1;
static int g_nl_sock = -1;
static int g_npu_fd = -1;
static int g_lan_ifindex;
static int g_wan_eth_ifindex;
static int g_joined_ifindex;
static uint32_t g_joined_ip_be;
static int g_l2_mcast_ifindex;
static int g_l2_mcast_wan_ifindex;
static int g_lldp_joined_ifs[16];
static unsigned int g_lldp_joined_cnt;
static int g_last_nl_ifindex;
static int64_t g_last_lldp_tx_mono = -100;
static char g_ifname[IFNAMSIZ] = "br-lan";
static char g_wan_eth_ifname[IFNAMSIZ] = "";
static struct uloop_fd g_ufd;
static struct uloop_fd g_l2_ufd;
static struct uloop_fd g_lldp_ufd;
static struct uloop_fd g_nl_ufd;
static struct uloop_timeout g_l2_timer;
static struct uloop_timeout g_nl_debounce_timer;
static struct ubus_auto_conn g_ubus_auto;
static struct ubus_context *g_ubus;
static bool g_ubus_connected;
static char g_token[128] = "";
static int64_t g_pair_until_mono;
static uint64_t g_boot_nonce;
static uint32_t g_tx_seq;
static struct replay_slot g_replay[REPLAY_SLOTS];
static unsigned int g_replay_idx;
static struct peer_replay_state g_peers[MESH_MAX_PEERS];
static struct i1905_ctx g_i1905;
static struct lldp_ctx g_lldp;

/* Sanitized OEM handshake diagnostic ring buffer (S1-PRE-15) */
static struct diag_entry g_diag_ring[DIAG_RING_SIZE];
static unsigned int g_diag_idx;

static void record_diag_entry(const uint8_t src_mac[6], const char *ifname,
			      const char *stage, const char *detail)
{
	struct diag_entry *e = &g_diag_ring[g_diag_idx++ % DIAG_RING_SIZE];

	memset(e, 0, sizeof(*e));
	e->used = true;
	e->ts_mono = mono_sec();
	if (src_mac)
		snprintf(e->src_mac, sizeof(e->src_mac), "%02x:%02x:%02x:%02x:%02x:%02x",
			 src_mac[0], src_mac[1], src_mac[2],
			 src_mac[3], src_mac[4], src_mac[5]);
	snprintf(e->ifname, sizeof(e->ifname), "%.*s",
		 (int)(sizeof(e->ifname) - 1U), ifname ? ifname : g_ifname);
	snprintf(e->stage, sizeof(e->stage), "%.*s",
		 (int)(sizeof(e->stage) - 1U), stage ? stage : "diag");
	snprintf(e->detail, sizeof(e->detail), "%.*s",
		 (int)(sizeof(e->detail) - 1U), detail ? detail : "");
}

static void seed_session_nonce(void)
{
	uint64_t rnd = 0;

	(void)zm_csprng((uint8_t *)&rnd, sizeof(rnd));
	if (rnd == 0) {
		struct timespec ts = { 0, 0 };
		(void)clock_gettime(CLOCK_MONOTONIC, &ts);
		rnd = ((uint64_t)ts.tv_sec << 32) ^ (uint64_t)ts.tv_nsec ^
		      ((uint64_t)getpid() << 16);
	}
	g_boot_nonce = (rnd & 0x3fffffffffffffffULL) | 1ULL;
	g_tx_seq = 0U;
}

static bool read_if_hwaddr(const char *ifn, uint8_t mac[6])
{
	struct ifreq ifr;
	int s = (g_sock >= 0) ? g_sock : socket(AF_INET, SOCK_DGRAM | O_CLOEXEC, 0);
	bool ok = false;

	if (s < 0)
		return false;
	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifn);
	if (ioctl(s, SIOCGIFHWADDR, &ifr) == 0) {
		memcpy(mac, ifr.ifr_hwaddr.sa_data, 6);
		ok = (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) != 0;
	}
	if (s != g_sock)
		close(s);
	return ok;
}

static uint32_t read_if_ipv4_be(const char *ifn, uint8_t ip4_out[4])
{
	struct ifreq ifr;

	memset(ip4_out, 0, 4);
	if (g_sock < 0)
		return 0;
	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifn);
	ifr.ifr_addr.sa_family = AF_INET;
	if (ioctl(g_sock, SIOCGIFADDR, &ifr) == 0) {
		struct sockaddr_in *sin = (struct sockaddr_in *)&ifr.ifr_addr;
		memcpy(ip4_out, &sin->sin_addr.s_addr, 4);
		return sin->sin_addr.s_addr;
	}
	return 0;
}

static uint32_t read_if_speed_mbps(const char *ifn)
{
	char path[128], buf[32];
	int fd;
	ssize_t n;

	if (!ifn || !ifn[0])
		return 0U;
	snprintf(path, sizeof(path), "/sys/class/net/%.64s/carrier", ifn);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd >= 0) {
		n = read(fd, buf, sizeof(buf) - 1);
		close(fd);
		if (n > 0 && buf[0] == '0')
			return 0U;
	}
	snprintf(path, sizeof(path), "/sys/class/net/%.64s/speed", ifn);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return 0U;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return 0U;
	buf[n] = '\0';
	long v = strtol(buf, NULL, 10);
	if (v <= 0 || v > 100000L)
		return 0U;
	return (uint32_t)v;
}

static bool peer_seq_check_and_record(uint32_t ip_be, uint64_t rx_nonce,
				      uint32_t rx_seq, const char *hmac64,
				      int64_t now_mono)
{
	uint64_t fp = 0;
	struct peer_replay_state *p = NULL;
	int lru_idx = 0;
	int64_t oldest = INT64_MAX;

	if (rx_nonce == 0 || rx_seq == 0)
		return true;

	for (int i = 0; i < 16; i++) {
		int v = hex_nibble(hmac64[i]);
		fp = (fp << 4) | (uint64_t)(v >= 0 ? v : 0);
	}
	if (fp == 0)
		fp = 1ULL;

	for (int i = 0; i < REPLAY_SLOTS; i++) {
		if (g_replay[i].exp_mono >= now_mono && g_replay[i].fp == fp)
			return true;
	}

	for (int i = 0; i < MESH_MAX_PEERS; i++) {
		if (g_peers[i].used && g_peers[i].ip_be == ip_be) {
			p = &g_peers[i];
			break;
		}
		if (!g_peers[i].used) {
			lru_idx = i;
			oldest = -1;
		} else if (oldest >= 0 && g_peers[i].last_rx_mono < oldest) {
			oldest = g_peers[i].last_rx_mono;
			lru_idx = i;
		}
	}

	if (!p) {
		p = &g_peers[lru_idx];
		memset(p, 0, sizeof(*p));
		p->used = true;
		p->ip_be = ip_be;
		p->boot_nonce = rx_nonce;
		p->max_seq = rx_seq;
		p->win_bitmap = 1ULL;
	} else {
		for (int r = 0; r < 8; r++) {
			if (p->retired_nonces[r] == rx_nonce)
				return true;
		}
		if (rx_nonce == p->boot_nonce) {
			if (rx_seq > p->max_seq) {
				uint32_t shift = rx_seq - p->max_seq;
				p->win_bitmap = (shift >= 64U) ? 1ULL :
						((p->win_bitmap << shift) | 1ULL);
				p->max_seq = rx_seq;
			} else {
				uint32_t diff = p->max_seq - rx_seq;
				if (diff >= 64U || (p->win_bitmap & (1ULL << diff)))
					return true;
				p->win_bitmap |= (1ULL << diff);
			}
		} else {
			if (rx_seq > 128U && (now_mono - p->last_rx_mono) <= 8LL)
				return true;
			p->retired_nonces[p->retired_idx++ & 7U] = p->boot_nonce;
			p->boot_nonce = rx_nonce;
			p->max_seq = rx_seq;
			p->win_bitmap = 1ULL;
		}
	}

	p->last_rx_mono = now_mono;
	g_replay[g_replay_idx & (REPLAY_SLOTS - 1U)].fp = fp;
	g_replay[g_replay_idx & (REPLAY_SLOTS - 1U)].exp_mono = now_mono + REPLAY_WIN_SEC;
	g_replay_idx++;
	return false;
}

static void join_l2_multicast(int ifidx, int *joined_slot)
{
	struct packet_mreq mr;

	if (g_l2_sock < 0 || ifidx == *joined_slot)
		return;
	if (*joined_slot > 0) {
		memset(&mr, 0, sizeof(mr));
		mr.mr_ifindex = *joined_slot;
		mr.mr_type = PACKET_MR_MULTICAST;
		mr.mr_alen = 6;
		memcpy(mr.mr_address, I1905_MCAST_ADDR, 6);
		(void)setsockopt(g_l2_sock, SOL_PACKET, PACKET_DROP_MEMBERSHIP,
				 &mr, sizeof(mr));
		*joined_slot = 0;
	}
	if (ifidx > 0) {
		memset(&mr, 0, sizeof(mr));
		mr.mr_ifindex = ifidx;
		mr.mr_type = PACKET_MR_MULTICAST;
		mr.mr_alen = 6;
		memcpy(mr.mr_address, I1905_MCAST_ADDR, 6);
		if (setsockopt(g_l2_sock, SOL_PACKET, PACKET_ADD_MEMBERSHIP,
			       &mr, sizeof(mr)) == 0)
			*joined_slot = ifidx;
	}
}

/*
 * Join 01:80:C2:00:00:0E on each bridge slave port so 0x88CC LLDP frames
 * (consumed at bridge slave ports by IEEE 802.1D) are always received (S1-PRE-13).
 */
static void refresh_lldp_slave_mcast(void)
{
	char dir_path[128];
	DIR *d;
	struct dirent *de;

	if (g_lldp_sock < 0)
		return;
	snprintf(dir_path, sizeof(dir_path), "/sys/class/net/%s/brif", g_ifname);
	d = opendir(dir_path);
	if (!d)
		return;
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		int sidx = (int)if_nametoindex(de->d_name);
		if (sidx <= 0)
			continue;
		bool already = false;
		for (unsigned int i = 0; i < g_lldp_joined_cnt; i++) {
			if (g_lldp_joined_ifs[i] == sidx) {
				already = true;
				break;
			}
		}
		if (!already && g_lldp_joined_cnt < 16U) {
			struct packet_mreq mr;
			memset(&mr, 0, sizeof(mr));
			mr.mr_ifindex = sidx;
			mr.mr_type = PACKET_MR_MULTICAST;
			mr.mr_alen = 6;
			memcpy(mr.mr_address, LLDP_MCAST_ADDR, 6);
			if (setsockopt(g_lldp_sock, SOL_PACKET, PACKET_ADD_MEMBERSHIP,
				       &mr, sizeof(mr)) == 0)
				g_lldp_joined_ifs[g_lldp_joined_cnt++] = sidx;
		}
	}
	closedir(d);
}

static void refresh_lan_multicast(bool force_rebind)
{
	int ifidx;
	uint8_t ip4[4];
	uint32_t cur_ip_be;
	struct ip_mreqn mreq;

	ifidx = (int)if_nametoindex(g_ifname);
	g_lan_ifindex = ifidx;
	g_i1905.default_ifindex = ifidx;

	g_wan_eth_ifindex = g_wan_eth_ifname[0] ?
			    (int)if_nametoindex(g_wan_eth_ifname) : 0;
	g_i1905.wan_ifindex = g_wan_eth_ifindex;

	join_l2_multicast(ifidx, &g_l2_mcast_ifindex);
	join_l2_multicast(g_wan_eth_ifindex, &g_l2_mcast_wan_ifindex);
	refresh_lldp_slave_mcast();

	if (g_sock < 0 || ifidx <= 0)
		return;

	cur_ip_be = read_if_ipv4_be(g_ifname, ip4);
	memcpy(g_i1905.ipv4, ip4, 4);

	if (!force_rebind && ifidx == g_joined_ifindex && cur_ip_be == g_joined_ip_be)
		return;

	if (g_joined_ifindex > 0) {
		memset(&mreq, 0, sizeof(mreq));
		inet_pton(AF_INET, MESH_MCAST_GRP, &mreq.imr_multiaddr);
		mreq.imr_ifindex = g_joined_ifindex;
		(void)setsockopt(g_sock, IPPROTO_IP, IP_DROP_MEMBERSHIP,
				 &mreq, sizeof(mreq));
		g_joined_ifindex = 0;
	}

	memset(&mreq, 0, sizeof(mreq));
	inet_pton(AF_INET, MESH_MCAST_GRP, &mreq.imr_multiaddr);
	mreq.imr_ifindex = ifidx;
	(void)setsockopt(g_sock, IPPROTO_IP, IP_MULTICAST_IF, &mreq, sizeof(mreq));
	if (setsockopt(g_sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) == 0) {
		g_joined_ifindex = ifidx;
		g_joined_ip_be = cur_ip_be;
	}
}

/* ---------------- L2 AF_PACKET (0x893A & 0x88CC) Callbacks ---------------- */

static int l2_eth_tx_cb(void *priv, int ifindex, const uint8_t dst_mac[6],
			const uint8_t *payload, size_t payload_len)
{
	uint8_t frame[1528];
	struct sockaddr_ll sll;
	int out_if = (ifindex > 0) ? ifindex : g_lan_ifindex;

	(void)priv;
	if (g_l2_sock < 0 || out_if <= 0 || payload_len > 1500U)
		return -ENETDOWN;

	memcpy(frame, dst_mac, 6);
	memcpy(frame + 6, g_i1905.al_mac, 6);
	frame[12] = (uint8_t)(ETH_P_1905_1 >> 8);
	frame[13] = (uint8_t)(ETH_P_1905_1 & 0xffU);
	memcpy(frame + 14, payload, payload_len);

	memset(&sll, 0, sizeof(sll));
	sll.sll_family = AF_PACKET;
	sll.sll_protocol = htons(ETH_P_1905_1);
	sll.sll_ifindex = out_if;
	sll.sll_halen = 6;
	memcpy(sll.sll_addr, dst_mac, 6);

	if (sendto(g_l2_sock, frame, 14U + payload_len, 0,
		   (struct sockaddr *)&sll, sizeof(sll)) < 0)
		return -errno;
	return 0;
}

static void l2_event_to_ubus_cb(void *priv, const char *event_type,
				const uint8_t src_mac[6], const char *ifname,
				const char *json_payload)
{
	static struct blob_buf b;
	static struct blob_buf l2_jb;
	static char l2_wire[2048];
	static char l2_sign[2048];
	char mac_s[18];
	uint32_t id = 0;

	(void)priv;
	if (strcmp(event_type, "oem_diag") == 0) {
		record_diag_entry(src_mac, ifname, "1905", json_payload);
		return;
	}

	if (strcmp(event_type, "zml2_l2_cmd") == 0) {
		if (!g_token[0] || !json_payload || !src_mac ||
		    !g_ubus_connected || !g_ubus || g_ubus->sock.fd < 0)
			return;
		size_t wlen = strlen(json_payload);
		if (wlen < 80U || wlen >= sizeof(l2_wire) ||
		    strncmp(json_payload, "ZWRT1|", 6) != 0)
			return;
		memcpy(l2_wire, json_payload, wlen + 1U);

		char *p1 = strchr(l2_wire + 6, '|');
		if (!p1)
			return;
		*p1 = '\0';
		char *end_nonce = NULL;
		errno = 0;
		unsigned long long rx_nonce = strtoull(l2_wire + 6, &end_nonce, 10);
		if (errno != 0 || !end_nonce || *end_nonce != '\0' || rx_nonce == 0ULL)
			return;

		char *p2 = strchr(p1 + 1, '|');
		if (!p2)
			return;
		*p2 = '\0';
		char *end_seq = NULL;
		errno = 0;
		unsigned long seq_ul = strtoul(p1 + 1, &end_seq, 10);
		if (errno != 0 || !end_seq || *end_seq != '\0' ||
		    seq_ul == 0UL || seq_ul > UINT32_MAX)
			return;

		char *p3 = strchr(p2 + 1, '|');
		if (!p3)
			return;
		*p3 = '\0';
		const char *rx_hmac = p2 + 1;
		const char *body = p3 + 1;

		char calc_hmac[65];
		int sl = snprintf(l2_sign, sizeof(l2_sign), "%llu|%s|%s",
				  rx_nonce, p1 + 1, body);
		if (sl <= 0 || (size_t)sl >= sizeof(l2_sign))
			return;
		zm_hmac_sha256_hex(g_token, l2_sign, calc_hmac);
		if (!zm_const_time_eq_hex64(rx_hmac, calc_hmac))
			return;

		uint32_t syn_ip = htonl(0x7F000000U |
					((uint32_t)src_mac[3] << 16) |
					((uint32_t)src_mac[4] << 8) |
					(uint32_t)src_mac[5]);
		if (peer_seq_check_and_record(syn_ip, (uint64_t)rx_nonce,
					      (uint32_t)seq_ul, rx_hmac, mono_sec()))
			return;

		blob_buf_init(&l2_jb, 0);
		if (!blobmsg_add_json_from_string(&l2_jb, body))
			return;

		snprintf(mac_s, sizeof(mac_s), "%02x:%02x:%02x:%02x:%02x:%02x",
			 src_mac[0], src_mac[1], src_mac[2],
			 src_mac[3], src_mac[4], src_mac[5]);
		blob_buf_init(&b, 0);
		blobmsg_add_string(&b, "src_ip", "0.0.0.0");
		blobmsg_add_string(&b, "src_mac", mac_s);
		blobmsg_add_u8(&b, "pair_mode", 0);
		blobmsg_add_string(&b, "payload", body);
		if (ubus_lookup_id(g_ubus, "zte.mesh", &id) == 0)
			(void)ubus_invoke(g_ubus, id, "on_frame", b.head, NULL, NULL, 200);
		return;
	}

	if (!g_ubus_connected || !g_ubus || g_ubus->sock.fd < 0)
		return;
	snprintf(mac_s, sizeof(mac_s), "%02x:%02x:%02x:%02x:%02x:%02x",
		 src_mac[0], src_mac[1], src_mac[2],
		 src_mac[3], src_mac[4], src_mac[5]);

	if (g_i1905.pair_until_mono == 0)
		g_pair_until_mono = 0;

	blob_buf_init(&b, 0);
	blobmsg_add_string(&b, "event", event_type);
	blobmsg_add_string(&b, "src_mac", mac_s);
	blobmsg_add_string(&b, "rx_ifname", ifname ? ifname : g_ifname);
	blobmsg_add_string(&b, "payload", json_payload ? json_payload : "{}");
	if (ubus_lookup_id(g_ubus, "zte.mesh", &id) == 0)
		(void)ubus_invoke(g_ubus, id, "on_l2_event", b.head, NULL, NULL, 400);
}

static bool is_wireless_netdev(const char *ifn)
{
	char p1[128], p2[128];

	if (!ifn || !ifn[0])
		return false;
	if (strcmp(ifn, "mesh0") == 0 || strcmp(ifn, "bat0") == 0 ||
	    strncmp(ifn, "zmesh_", 6) == 0 || strstr(ifn, ".sta") != NULL ||
	    strncmp(ifn, "phy", 3) == 0 || strncmp(ifn, "wlan", 4) == 0 ||
	    strncmp(ifn, "apcli", 5) == 0 || strncmp(ifn, "ra", 2) == 0 ||
	    strncmp(ifn, "ath", 3) == 0 || strncmp(ifn, "wds", 3) == 0 ||
	    strncmp(ifn, "mld", 3) == 0)
		return true;
	snprintf(p1, sizeof(p1), "/sys/class/net/%s/phy80211", ifn);
	snprintf(p2, sizeof(p2), "/sys/class/net/%s/wireless", ifn);
	return access(p1, F_OK) == 0 || access(p2, F_OK) == 0;
}

static bool bridge_has_wireless_port(const char *br_ifn)
{
	char dir_path[128];
	DIR *d;
	struct dirent *de;
	bool found = false;

	snprintf(dir_path, sizeof(dir_path), "/sys/class/net/%s/brif", br_ifn);
	d = opendir(dir_path);
	if (!d)
		return false;
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		if (is_wireless_netdev(de->d_name)) {
			found = true;
			break;
		}
	}
	closedir(d);
	return found;
}

struct l2_port_hint {
	bool used;
	uint8_t mac[6];
	bool is_wireless;
	int64_t ts_mono;
};

#define L2_PORT_HINT_MAX	32U
static struct l2_port_hint g_l2_port_hints[L2_PORT_HINT_MAX];
static unsigned int g_l2_port_hint_idx;

static void record_l2_port_hint(const uint8_t mac[6], bool is_wireless, int64_t now)
{
	for (unsigned int i = 0; i < L2_PORT_HINT_MAX; i++) {
		if (g_l2_port_hints[i].used &&
		    memcmp(g_l2_port_hints[i].mac, mac, 6) == 0) {
			g_l2_port_hints[i].is_wireless = is_wireless;
			g_l2_port_hints[i].ts_mono = now;
			return;
		}
	}
	unsigned int slot = g_l2_port_hint_idx++ % L2_PORT_HINT_MAX;
	g_l2_port_hints[slot].used = true;
	memcpy(g_l2_port_hints[slot].mac, mac, 6);
	g_l2_port_hints[slot].is_wireless = is_wireless;
	g_l2_port_hints[slot].ts_mono = now;
}

static int lookup_fdb_port_wired(const char *br_ifn, const uint8_t mac[6], bool *is_wireless_out)
{
	char fdb_path[128], dir_path[128], pno_path[416], pbuf[32];
	uint8_t fdb[4096];
	int fd, port_no = -1;
	ssize_t n;
	DIR *d;
	struct dirent *de;

	snprintf(fdb_path, sizeof(fdb_path), "/sys/class/net/%s/brforward", br_ifn);
	fd = open(fdb_path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	while ((n = read(fd, fdb, sizeof(fdb))) > 0) {
		for (ssize_t off = 0; off + 16 <= n; off += 16) {
			if (fdb[off + 7] != 0)
				continue;
			if (memcmp(fdb + off, mac, 6) == 0) {
				port_no = (int)fdb[off + 6] | ((int)fdb[off + 12] << 8);
				break;
			}
		}
		if (port_no > 0)
			break;
	}
	close(fd);
	if (port_no <= 0)
		return -1;

	snprintf(dir_path, sizeof(dir_path), "/sys/class/net/%s/brif", br_ifn);
	d = opendir(dir_path);
	if (!d)
		return -1;
	int found = -1;
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		snprintf(pno_path, sizeof(pno_path), "%s/%s/port_no", dir_path, de->d_name);
		int pfd = open(pno_path, O_RDONLY | O_CLOEXEC);
		if (pfd < 0)
			continue;
		ssize_t pn = read(pfd, pbuf, sizeof(pbuf) - 1);
		close(pfd);
		if (pn <= 0)
			continue;
		pbuf[pn] = '\0';
		if ((int)strtoul(pbuf, NULL, 0) == port_no) {
			*is_wireless_out = is_wireless_netdev(de->d_name);
			found = 0;
			break;
		}
	}
	closedir(d);
	return found;
}

static bool lookup_l2_is_wired(const uint8_t mac[6], int rx_ifindex,
			       const char *rx_ifname, int64_t now)
{
	if (g_wan_eth_ifindex > 0 && rx_ifindex == g_wan_eth_ifindex)
		return !is_wireless_netdev(rx_ifname);

	for (unsigned int i = 0; i < L2_PORT_HINT_MAX; i++) {
		if (g_l2_port_hints[i].used &&
		    (now - g_l2_port_hints[i].ts_mono) <= 15 &&
		    memcmp(g_l2_port_hints[i].mac, mac, 6) == 0)
			return !g_l2_port_hints[i].is_wireless;
	}

	bool fdb_wireless = false;
	if (lookup_fdb_port_wired(g_ifname, mac, &fdb_wireless) == 0) {
		record_l2_port_hint(mac, fdb_wireless, now);
		return !fdb_wireless;
	}

	return !bridge_has_wireless_port(g_ifname);
}

static bool is_allowed_l2_rx_if(int rx_ifindex, char ifn_out[IFNAMSIZ])
{
	ifn_out[0] = '\0';
	if (rx_ifindex <= 0 || !if_indextoname((unsigned int)rx_ifindex, ifn_out))
		return false;
	if (strcmp(ifn_out, "lo") == 0 ||
	    strncmp(ifn_out, "pon.", 4) == 0 ||
	    strncmp(ifn_out, "pppoe-", 6) == 0)
		return false;
	if (strcmp(ifn_out, "pon") == 0) {
		char pon_br[128];
		snprintf(pon_br, sizeof(pon_br), "/sys/class/net/%s/brif/pon", g_ifname);
		return access(pon_br, F_OK) == 0;
	}
	if (rx_ifindex == g_lan_ifindex)
		return true;
	if (g_wan_eth_ifindex > 0 && rx_ifindex == g_wan_eth_ifindex &&
	    (g_i1905.is_unconfigured_agent || !g_i1905.is_established_ctrl ||
	     g_i1905.role_tier <= ZWRT_TIER_AUTO_STANDALONE))
		return true;
	char sys_path[128];
	snprintf(sys_path, sizeof(sys_path), "/sys/class/net/%s/brif/%s",
		 g_ifname, ifn_out);
	return access(sys_path, F_OK) == 0;
}

static void l2_rx_cb(struct uloop_fd *u, unsigned int events)
{
	uint8_t buf[2048];

	(void)u;
	if (!(events & ULOOP_READ) || g_l2_sock < 0)
		return;

	while (1) {
		struct sockaddr_ll sll;
		socklen_t slen = sizeof(sll);
		char rx_ifn[IFNAMSIZ];

		memset(&sll, 0, sizeof(sll));
		ssize_t n = recvfrom(g_l2_sock, buf, sizeof(buf), 0,
				     (struct sockaddr *)&sll, &slen);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (n < 14 + 11 || sll.sll_pkttype == PACKET_OUTGOING)
			continue;
		uint16_t etype = (uint16_t)(((uint16_t)buf[12] << 8) | buf[13]);
		if (etype != ETH_P_1905_1)
			continue;
		if (!is_allowed_l2_rx_if(sll.sll_ifindex, rx_ifn))
			continue;

		int64_t now = mono_sec();
		if (g_lan_ifindex > 0 && sll.sll_ifindex != g_lan_ifindex &&
		    sll.sll_ifindex != g_wan_eth_ifindex) {
			record_l2_port_hint(buf + 6, is_wireless_netdev(rx_ifn), now);
			continue;
		}

		bool is_wired = lookup_l2_is_wired(buf + 6, sll.sll_ifindex, rx_ifn, now);
		i1905_rx_packet(&g_i1905, sll.sll_ifindex, rx_ifn, is_wired,
				buf + 6, buf, buf + 14, (size_t)(n - 14), now);
	}
}

static void lldp_rx_cb(struct uloop_fd *u, unsigned int events)
{
	uint8_t buf[1600];

	(void)u;
	if (!(events & ULOOP_READ) || g_lldp_sock < 0)
		return;

	while (1) {
		struct sockaddr_ll sll;
		socklen_t slen = sizeof(sll);
		char rx_ifn[IFNAMSIZ];

		memset(&sll, 0, sizeof(sll));
		ssize_t n = recvfrom(g_lldp_sock, buf, sizeof(buf), 0,
				     (struct sockaddr *)&sll, &slen);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (n < 14 + 6 || sll.sll_pkttype == PACKET_OUTGOING)
			continue;
		uint16_t etype = (uint16_t)(((uint16_t)buf[12] << 8) | buf[13]);
		if (etype != ETH_P_LLDP_8021AB)
			continue;
		if (!is_allowed_l2_rx_if(sll.sll_ifindex, rx_ifn))
			continue;

		int64_t now = mono_sec();
		if (lldp_rx_packet(&g_lldp, sll.sll_ifindex, rx_ifn,
				   g_i1905.al_mac, buf + 6,
				   buf + 14, (size_t)(n - 14), now) &&
		    now < g_i1905.diag_until_mono) {
			record_diag_entry(buf + 6, rx_ifn, "lldp_0x88cc", "LLDP neighbor frame parsed");
		}
	}
}

static void lldp_periodic_tx(int64_t now)
{
	char dir_path[128];
	DIR *d;
	struct dirent *de;
	uint8_t frame[512];

	if (g_lldp_sock < 0 || !g_i1905.enabled || (now - g_last_lldp_tx_mono) < 30)
		return;
	g_last_lldp_tx_mono = now;

	snprintf(dir_path, sizeof(dir_path), "/sys/class/net/%s/brif", g_ifname);
	d = opendir(dir_path);
	if (!d)
		return;

	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		int sidx = (int)if_nametoindex(de->d_name);
		if (sidx <= 0)
			continue;
		uint32_t pspeed = is_wireless_netdev(de->d_name) ? 0U :
				  read_if_speed_mbps(de->d_name);
		size_t plen = lldp_build_frame(g_i1905.al_mac, de->d_name,
					       g_i1905.hostname, g_i1905.model,
					       g_i1905.ipv4, g_i1905.is_controller,
					       !g_i1905.is_wired_ac, pspeed, 120U,
					       frame + 14U, sizeof(frame) - 14U);
		if (plen == 0)
			continue;
		memcpy(frame, LLDP_MCAST_ADDR, 6);
		memcpy(frame + 6U, g_i1905.al_mac, 6);
		frame[12] = (uint8_t)(ETH_P_LLDP_8021AB >> 8);
		frame[13] = (uint8_t)(ETH_P_LLDP_8021AB & 0xffU);
		size_t wire_len = 14U + plen;
		if (wire_len < 60U) {
			memset(frame + wire_len, 0, 60U - wire_len);
			wire_len = 60U;
		}
		struct sockaddr_ll sll;
		memset(&sll, 0, sizeof(sll));
		sll.sll_family = AF_PACKET;
		sll.sll_protocol = htons(ETH_P_LLDP_8021AB);
		sll.sll_ifindex = sidx;
		sll.sll_halen = 6;
		memcpy(sll.sll_addr, LLDP_MCAST_ADDR, 6);
		(void)sendto(g_lldp_sock, frame, wire_len, 0,
			     (struct sockaddr *)&sll, sizeof(sll));
	}
	closedir(d);
}

static void nl_debounce_cb(struct uloop_timeout *t)
{
	static struct blob_buf b;
	char ifn[IFNAMSIZ] = "";
	uint32_t id = 0;

	(void)t;
	refresh_lan_multicast(false);
	if (g_last_nl_ifindex > 0)
		(void)if_indextoname((unsigned int)g_last_nl_ifindex, ifn);
	if (!g_ubus_connected || !g_ubus || g_ubus->sock.fd < 0)
		return;
	blob_buf_init(&b, 0);
	blobmsg_add_string(&b, "event", "port_link_change");
	blobmsg_add_string(&b, "src_mac", "00:00:00:00:00:00");
	blobmsg_add_string(&b, "rx_ifname", ifn[0] ? ifn : g_ifname);
	blobmsg_add_string(&b, "payload", "{}");
	if (ubus_lookup_id(g_ubus, "zte.mesh", &id) == 0)
		(void)ubus_invoke(g_ubus, id, "on_l2_event", b.head, NULL, NULL, 250);
}

static void nl_rx_cb(struct uloop_fd *u, unsigned int events)
{
	uint8_t buf[4096];
	bool trigger = false;

	(void)u;
	if (!(events & ULOOP_READ) || g_nl_sock < 0)
		return;
	while (1) {
		ssize_t n = recv(g_nl_sock, buf, sizeof(buf), 0);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (errno == ENOBUFS) {
				trigger = true;
				continue;
			}
			break;
		}
		if (n == 0)
			break;
		unsigned int rem = (unsigned int)n;
		for (struct nlmsghdr *nh = (struct nlmsghdr *)buf;
		     NLMSG_OK(nh, rem); nh = NLMSG_NEXT(nh, rem)) {
			if (nh->nlmsg_type == NLMSG_DONE || nh->nlmsg_type == NLMSG_ERROR)
				break;
			if ((nh->nlmsg_type == RTM_NEWLINK || nh->nlmsg_type == RTM_DELLINK) &&
			    nh->nlmsg_len >= NLMSG_LENGTH(sizeof(struct ifinfomsg))) {
				struct ifinfomsg *ifi = (struct ifinfomsg *)NLMSG_DATA(nh);
				char rx_ifn[IFNAMSIZ];
				if (is_allowed_l2_rx_if(ifi->ifi_index, rx_ifn) ||
				    (g_wan_eth_ifindex > 0 && ifi->ifi_index == g_wan_eth_ifindex)) {
					if (!is_wireless_netdev(rx_ifn)) {
						g_last_nl_ifindex = ifi->ifi_index;
						trigger = true;
					}
				}
			}
		}
	}
	if (trigger)
		uloop_timeout_set(&g_nl_debounce_timer, 400);
}

static void l2_periodic_cb(struct uloop_timeout *t)
{
	int64_t now = mono_sec();

	refresh_lan_multicast(false);
	lldp_prune_stale(&g_lldp, now);
	lldp_periodic_tx(now);
	i1905_periodic_tick(&g_i1905, now);
	uloop_timeout_set(t, i1905_has_pending_acks(&g_i1905) ? 500 :
			  ((now < g_i1905.pair_until_mono) ? 1500 : 2500));
}

/* ---------------- IPv4 Authenticated Control Channel ---------------- */

enum {
	J_TYPE,
	__J_MAX,
};

static const struct blobmsg_policy json_hdr_pol[__J_MAX] = {
	[J_TYPE] = { .name = "type", .type = BLOBMSG_TYPE_STRING },
};

static void udp_rx_cb(struct uloop_fd *u, unsigned int events)
{
	static struct blob_buf jb;
	static struct blob_buf b;
	static char buf[MAX_PKT], sign_in[MAX_PKT];

	(void)u;
	if (!(events & ULOOP_READ))
		return;

	refresh_lan_multicast(false);

	while (1) {
		struct sockaddr_in src;
		uint8_t cbuf[CMSG_SPACE(sizeof(struct in_pktinfo))];
		struct iovec iov = {
			.iov_base = buf,
			.iov_len = sizeof(buf) - 1,
		};
		struct msghdr mh = {
			.msg_name = &src,
			.msg_namelen = sizeof(src),
			.msg_iov = &iov,
			.msg_iovlen = 1,
			.msg_control = cbuf,
			.msg_controllen = sizeof(cbuf),
		};
		int rx_ifindex = 0;

		memset(&src, 0, sizeof(src));
		ssize_t n = recvmsg(g_sock, &mh, 0);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (n == 0 || (mh.msg_flags & MSG_TRUNC))
			continue;

		for (struct cmsghdr *cm = CMSG_FIRSTHDR(&mh); cm;
		     cm = CMSG_NXTHDR(&mh, cm)) {
			if (cm->cmsg_level == IPPROTO_IP &&
			    cm->cmsg_type == IP_PKTINFO &&
			    cm->cmsg_len >= CMSG_LEN(sizeof(struct in_pktinfo))) {
				struct in_pktinfo pki;

				memcpy(&pki, CMSG_DATA(cm), sizeof(pki));
				rx_ifindex = pki.ipi_ifindex;
			}
		}
		if (g_lan_ifindex > 0 && rx_ifindex > 0 &&
		    rx_ifindex != g_lan_ifindex)
			continue;

		buf[n] = '\0';
		if (strncmp(buf, "ZWRT1|", 6) != 0)
			continue;

		char *p1 = strchr(buf + 6, '|');
		if (!p1) continue;
		*p1 = '\0';
		char *end_nonce = NULL;
		errno = 0;
		unsigned long long rx_nonce = strtoull(buf + 6, &end_nonce, 10);
		if (errno != 0 || !end_nonce || *end_nonce != '\0' || rx_nonce == 0ULL)
			continue;

		char *p2 = strchr(p1 + 1, '|');
		if (!p2) continue;
		*p2 = '\0';
		char *end_seq = NULL;
		errno = 0;
		unsigned long seq_ul = strtoul(p1 + 1, &end_seq, 10);
		if (errno != 0 || !end_seq || *end_seq != '\0' ||
		    seq_ul == 0UL || seq_ul > UINT32_MAX)
			continue;

		char *p3 = strchr(p2 + 1, '|');
		if (!p3) continue;
		*p3 = '\0';
		const char *rx_hmac = p2 + 1;
		const char *json_body = p3 + 1;

		struct blob_attr *jtb[__J_MAX];
		blob_buf_init(&jb, 0);
		if (!blobmsg_add_json_from_string(&jb, json_body))
			continue;
		blobmsg_parse(json_hdr_pol, __J_MAX, jtb,
			      blob_data(jb.head), blob_len(jb.head));
		if (!jtb[J_TYPE])
			continue;
		const char *mtype = blobmsg_get_string(jtb[J_TYPE]);
		bool is_pair_msg = (strcmp(mtype, "pair_req") == 0 ||
				    strcmp(mtype, "pair_offer") == 0);

		int64_t now_mono = mono_sec();
		bool pair_open = (now_mono < g_pair_until_mono) && is_pair_msg;

		if (!pair_open) {
			if (!g_token[0])
				continue;
			char calc_hmac[65];
			int sl = snprintf(sign_in, sizeof(sign_in), "%llu|%s|%s",
					  rx_nonce, p1 + 1, json_body);
			if (sl <= 0 || (size_t)sl >= sizeof(sign_in))
				continue;
			zm_hmac_sha256_hex(g_token, sign_in, calc_hmac);
			if (!zm_const_time_eq_hex64(rx_hmac, calc_hmac))
				continue;
			if (peer_seq_check_and_record(src.sin_addr.s_addr,
						      (uint64_t)rx_nonce,
						      (uint32_t)seq_ul,
						      rx_hmac, now_mono))
				continue;
		}

		if (!g_ubus_connected || !g_ubus || g_ubus->sock.fd < 0)
			continue;

		char ip_str[INET_ADDRSTRLEN] = {0};
		inet_ntop(AF_INET, &src.sin_addr, ip_str, sizeof(ip_str));
		blob_buf_init(&b, 0);
		blobmsg_add_string(&b, "src_ip", ip_str);
		blobmsg_add_u8(&b, "pair_mode", pair_open);
		blobmsg_add_string(&b, "payload", json_body);
		uint32_t id = 0;
		if (ubus_lookup_id(g_ubus, "zte.mesh", &id) == 0)
			(void)ubus_invoke(g_ubus, id, "on_frame", b.head, NULL, NULL, 200);
	}
}

/* ---------------- ubus Methods on zte.mesh.net ---------------- */

enum {
	SEND_DST,
	SEND_JSON,
	SEND_ALSO_L2,
	__SEND_MAX,
};

static const struct blobmsg_policy send_pol[__SEND_MAX] = {
	[SEND_DST]     = { .name = "dst_ip",  .type = BLOBMSG_TYPE_STRING },
	[SEND_JSON]    = { .name = "payload", .type = BLOBMSG_TYPE_STRING },
	[SEND_ALSO_L2] = { .name = "also_l2", .type = BLOBMSG_TYPE_BOOL },
};

static int net_send(struct ubus_context *ctx, struct ubus_object *obj,
		    struct ubus_request_data *req, const char *method,
		    struct blob_attr *msg)
{
	struct blob_attr *tb[__SEND_MAX];
	static struct blob_buf b;
	static char sign_in[MAX_PKT], wire[MAX_PKT];
	char mac[65];
	int rc = 0;
	bool l2_sent = false;

	(void)obj; (void)method;
	blobmsg_parse(send_pol, __SEND_MAX, tb, blob_data(msg), blob_len(msg));
	const char *dst = tb[SEND_DST] ? blobmsg_get_string(tb[SEND_DST]) : MESH_MCAST_GRP;
	const char *body = tb[SEND_JSON] ? blobmsg_get_string(tb[SEND_JSON]) : "{}";
	bool also_l2 = tb[SEND_ALSO_L2] && blobmsg_get_bool(tb[SEND_ALSO_L2]);

	refresh_lan_multicast(false);

	if (++g_tx_seq == 0U) {
		seed_session_nonce();
		g_tx_seq = 1U;
	}

	unsigned long long nonce_ull = (unsigned long long)g_boot_nonce;
	uint32_t seq = g_tx_seq;
	int sl = snprintf(sign_in, sizeof(sign_in), "%llu|%u|%s", nonce_ull, seq, body);
	if (sl <= 0 || (size_t)sl >= sizeof(sign_in)) {
		rc = -EMSGSIZE;
	} else {
		zm_hmac_sha256_hex(g_token, sign_in, mac);
		int wlen = snprintf(wire, sizeof(wire), "ZWRT1|%llu|%u|%s|%s",
				    nonce_ull, seq, mac, body);
		if (wlen <= 0 || (size_t)wlen >= sizeof(wire)) {
			rc = -EMSGSIZE;
		} else {
			struct sockaddr_in sin = {
				.sin_family = AF_INET,
				.sin_port = htons(MESH_PORT),
			};
			if (inet_pton(AF_INET, dst[0] ? dst : MESH_MCAST_GRP,
				      &sin.sin_addr) != 1)
				rc = -EINVAL;
			else if (sendto(g_sock, wire, (size_t)wlen, 0,
					(struct sockaddr *)&sin, sizeof(sin)) < 0)
				rc = -errno;
		}
		if (also_l2 && g_token[0] != '\0' && strlen(body) <= 1150U) {
			if (i1905_send_zwrt_l2_signed_cmd(&g_i1905, g_token,
							  g_boot_nonce, seq, body) == 0) {
				l2_sent = true;
				if (rc < 0)
					rc = 0;
			}
		}
	}

	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", rc == 0);
	blobmsg_add_u8(&b, "l2_sent", l2_sent);
	if (rc < 0)
		blobmsg_add_u32(&b, "code", (uint32_t)(-rc));
	return ubus_send_reply(ctx, req, b.head);
}

enum {
	BSS_ENABLED,
	BSS_BAND_MASK,
	BSS_BACKHAUL,
	BSS_SSID,
	BSS_KEY,
	BSS_ENCRYPTION,
	BSS_HIDDEN,
	__BSS_MAX,
};

static const struct blobmsg_policy bss_slot_pol[__BSS_MAX] = {
	[BSS_ENABLED]    = { .name = "enabled",     .type = BLOBMSG_TYPE_BOOL },
	[BSS_BAND_MASK]  = { .name = "band_mask",   .type = BLOBMSG_TYPE_INT32 },
	[BSS_BACKHAUL]   = { .name = "is_backhaul", .type = BLOBMSG_TYPE_BOOL },
	[BSS_SSID]       = { .name = "ssid",        .type = BLOBMSG_TYPE_STRING },
	[BSS_KEY]        = { .name = "key",         .type = BLOBMSG_TYPE_STRING },
	[BSS_ENCRYPTION] = { .name = "encryption",  .type = BLOBMSG_TYPE_STRING },
	[BSS_HIDDEN]     = { .name = "hidden",      .type = BLOBMSG_TYPE_BOOL },
};

enum {
	CFG_TOKEN,
	CFG_PAIR_SEC,
	CFG_DIAG_SEC,
	CFG_IFNAME,
	CFG_WAN_IFNAME,
	CFG_AL_MAC,
	CFG_HOSTNAME,
	CFG_MODEL,
	CFG_MARKET_SIGN,
	CFG_PROTO_MODE,
	CFG_ENABLED,
	CFG_IS_CTRL,
	CFG_IS_EST_CTRL,
	CFG_IS_UNCFG_AGENT,
	CFG_ROLE_TIER,
	CFG_IS_WIRED_AC,
	CFG_MESH_V2,
	CFG_MLO_EN,
	CFG_WPS_GATE_1905,
	CFG_ENROLLED_MACS,
	CFG_TP_ENROLLED_MACS,
	CFG_BEACON_INT,
	CFG_ROAM_2G,
	CFG_ROAM_5G,
	CFG_IEEE80211K,
	CFG_IEEE80211V,
	CFG_SMART_CONNECT,
	CFG_TP_TOKEN_SSID,
	CFG_TP_TOKEN_SSIDS,
	CFG_BAND_STEER,
	CFG_ROAM_FORCE,
	CFG_WIFI5_COMPAT,
	CFG_LOCAL_LED_ON,
	CFG_ACL_POLICY,
	CFG_BSTA_MAC,
	CFG_BSTA_BAND,
	CFG_UPLINK_MBPS,
	CFG_PRIMARY_VID,
	CFG_GUEST_VID,
	CFG_LOCAL_RADIOS,
	CFG_LOCAL_BSSS,
	CFG_LOCAL_STAS,
	CFG_ONBOARD_BUNDLE,
	CFG_BSS_SLOTS,
	CFG_REBIND,
	__CFG_MAX
};

enum {
	LRAD_RUID,
	LRAD_BAND,
	LRAD_CH,
	LRAD_OPCLS,
	LRAD_TXP,
	LRAD_GEN,
	LRAD_UTIL,
	LRAD_BW,
	__LRAD_MAX,
};

static const struct blobmsg_policy lrad_pol[__LRAD_MAX] = {
	[LRAD_RUID]  = { .name = "ruid",          .type = BLOBMSG_TYPE_STRING },
	[LRAD_BAND]  = { .name = "band",          .type = BLOBMSG_TYPE_INT32 },
	[LRAD_CH]    = { .name = "channel",       .type = BLOBMSG_TYPE_INT32 },
	[LRAD_OPCLS] = { .name = "opclass",       .type = BLOBMSG_TYPE_INT32 },
	[LRAD_TXP]   = { .name = "txpower",       .type = BLOBMSG_TYPE_INT32 },
	[LRAD_GEN]   = { .name = "wifi_gen",      .type = BLOBMSG_TYPE_INT32 },
	[LRAD_UTIL]  = { .name = "chan_util_pct", .type = BLOBMSG_TYPE_INT32 },
	[LRAD_BW]    = { .name = "bw_mhz",        .type = BLOBMSG_TYPE_INT32 },
};

enum {
	LBSS_BSSID,
	LBSS_RUID,
	LBSS_BAND,
	LBSS_BACKHAUL,
	LBSS_UTIL,
	LBSS_SSID,
	__LBSS_MAX,
};

static const struct blobmsg_policy lbss_pol[__LBSS_MAX] = {
	[LBSS_BSSID]    = { .name = "bssid",         .type = BLOBMSG_TYPE_STRING },
	[LBSS_RUID]     = { .name = "ruid",          .type = BLOBMSG_TYPE_STRING },
	[LBSS_BAND]     = { .name = "band",          .type = BLOBMSG_TYPE_INT32 },
	[LBSS_BACKHAUL] = { .name = "is_backhaul",   .type = BLOBMSG_TYPE_BOOL },
	[LBSS_UTIL]     = { .name = "chan_util_pct", .type = BLOBMSG_TYPE_INT32 },
	[LBSS_SSID]     = { .name = "ssid",          .type = BLOBMSG_TYPE_STRING },
};

enum {
	LSTA_MAC,
	LSTA_BSSID,
	LSTA_AGE,
	LSTA_RSSI,
	LSTA_TX,
	LSTA_RX,
	LSTA_GEN,
	LSTA_KV,
	__LSTA_MAX,
};

static const struct blobmsg_policy lsta_pol[__LSTA_MAX] = {
	[LSTA_MAC]   = { .name = "mac",      .type = BLOBMSG_TYPE_STRING },
	[LSTA_BSSID] = { .name = "bssid",    .type = BLOBMSG_TYPE_STRING },
	[LSTA_AGE]   = { .name = "age_sec",  .type = BLOBMSG_TYPE_INT32 },
	[LSTA_RSSI]  = { .name = "rssi",     .type = BLOBMSG_TYPE_INT32 },
	[LSTA_TX]    = { .name = "tx_mbps",  .type = BLOBMSG_TYPE_INT32 },
	[LSTA_RX]    = { .name = "rx_mbps",  .type = BLOBMSG_TYPE_INT32 },
	[LSTA_GEN]   = { .name = "wifi_gen", .type = BLOBMSG_TYPE_INT32 },
	[LSTA_KV]    = { .name = "kv_flags", .type = BLOBMSG_TYPE_INT32 },
};

static const struct blobmsg_policy cfg_pol[__CFG_MAX] = {
	[CFG_TOKEN]          = { .name = "token",                 .type = BLOBMSG_TYPE_STRING },
	[CFG_PAIR_SEC]       = { .name = "pair_sec",              .type = BLOBMSG_TYPE_INT32 },
	[CFG_DIAG_SEC]       = { .name = "diag_sec",              .type = BLOBMSG_TYPE_INT32 },
	[CFG_IFNAME]         = { .name = "ifname",                .type = BLOBMSG_TYPE_STRING },
	[CFG_WAN_IFNAME]     = { .name = "wan_eth_ifname",        .type = BLOBMSG_TYPE_STRING },
	[CFG_AL_MAC]         = { .name = "al_mac",                .type = BLOBMSG_TYPE_STRING },
	[CFG_HOSTNAME]       = { .name = "hostname",              .type = BLOBMSG_TYPE_STRING },
	[CFG_MODEL]          = { .name = "model",                 .type = BLOBMSG_TYPE_STRING },
	[CFG_MARKET_SIGN]    = { .name = "market_sign",           .type = BLOBMSG_TYPE_STRING },
	[CFG_PROTO_MODE]     = { .name = "proto_mode",            .type = BLOBMSG_TYPE_STRING },
	[CFG_ENABLED]        = { .name = "enabled",               .type = BLOBMSG_TYPE_BOOL },
	[CFG_IS_CTRL]        = { .name = "is_controller",         .type = BLOBMSG_TYPE_BOOL },
	[CFG_IS_EST_CTRL]    = { .name = "is_established_ctrl",   .type = BLOBMSG_TYPE_BOOL },
	[CFG_IS_UNCFG_AGENT] = { .name = "is_unconfigured_agent", .type = BLOBMSG_TYPE_BOOL },
	[CFG_ROLE_TIER]      = { .name = "role_tier",             .type = BLOBMSG_TYPE_INT32 },
	[CFG_IS_WIRED_AC]    = { .name = "is_wired_ac",           .type = BLOBMSG_TYPE_BOOL },
	[CFG_MESH_V2]        = { .name = "mesh_v2",               .type = BLOBMSG_TYPE_BOOL },
	[CFG_MLO_EN]         = { .name = "mlo_enable",            .type = BLOBMSG_TYPE_BOOL },
	[CFG_WPS_GATE_1905]    = { .name = "wps_gate_1905",         .type = BLOBMSG_TYPE_BOOL },
	[CFG_ENROLLED_MACS]    = { .name = "enrolled_macs",         .type = BLOBMSG_TYPE_ARRAY },
	[CFG_TP_ENROLLED_MACS] = { .name = "tp_enrolled_macs",      .type = BLOBMSG_TYPE_ARRAY },
	[CFG_BEACON_INT]       = { .name = "beacon_int",            .type = BLOBMSG_TYPE_INT32 },
	[CFG_ROAM_2G]          = { .name = "roam_rssi_2g",          .type = BLOBMSG_TYPE_INT32 },
	[CFG_ROAM_5G]          = { .name = "roam_rssi_5g",          .type = BLOBMSG_TYPE_INT32 },
	[CFG_IEEE80211K]       = { .name = "ieee80211k",            .type = BLOBMSG_TYPE_BOOL },
	[CFG_IEEE80211V]       = { .name = "ieee80211v",            .type = BLOBMSG_TYPE_BOOL },
	[CFG_SMART_CONNECT]    = { .name = "smart_connect",         .type = BLOBMSG_TYPE_BOOL },
	[CFG_TP_TOKEN_SSID]    = { .name = "tp_token_ssid",         .type = BLOBMSG_TYPE_STRING },
	[CFG_TP_TOKEN_SSIDS]   = { .name = "tp_token_ssids",        .type = BLOBMSG_TYPE_ARRAY },
	[CFG_BAND_STEER]       = { .name = "band_steer",            .type = BLOBMSG_TYPE_BOOL },
	[CFG_ROAM_FORCE]       = { .name = "roam_force",            .type = BLOBMSG_TYPE_BOOL },
	[CFG_WIFI5_COMPAT]     = { .name = "wifi5_compat",          .type = BLOBMSG_TYPE_BOOL },
	[CFG_LOCAL_LED_ON]     = { .name = "local_led_on",          .type = BLOBMSG_TYPE_BOOL },
	[CFG_ACL_POLICY]       = { .name = "acl_policy",            .type = BLOBMSG_TYPE_INT32 },
	[CFG_BSTA_MAC]         = { .name = "bsta_mac",              .type = BLOBMSG_TYPE_STRING },
	[CFG_BSTA_BAND]        = { .name = "bsta_band",             .type = BLOBMSG_TYPE_INT32 },
	[CFG_UPLINK_MBPS]      = { .name = "uplink_speed_mbps",     .type = BLOBMSG_TYPE_INT32 },
	[CFG_PRIMARY_VID]      = { .name = "primary_vid",           .type = BLOBMSG_TYPE_INT32 },
	[CFG_GUEST_VID]        = { .name = "guest_vid",             .type = BLOBMSG_TYPE_INT32 },
	[CFG_LOCAL_RADIOS]     = { .name = "local_radios",          .type = BLOBMSG_TYPE_ARRAY },
	[CFG_LOCAL_BSSS]       = { .name = "local_bsss",            .type = BLOBMSG_TYPE_ARRAY },
	[CFG_LOCAL_STAS]       = { .name = "local_stas",            .type = BLOBMSG_TYPE_ARRAY },
	[CFG_ONBOARD_BUNDLE]   = { .name = "onboard_bundle",        .type = BLOBMSG_TYPE_STRING },
	[CFG_BSS_SLOTS]        = { .name = "bss_slots",             .type = BLOBMSG_TYPE_ARRAY },
	[CFG_REBIND]           = { .name = "rebind",                .type = BLOBMSG_TYPE_BOOL },
};

static int net_configure(struct ubus_context *ctx, struct ubus_object *obj,
			 struct ubus_request_data *req, const char *method,
			 struct blob_attr *msg)
{
	struct blob_attr *tb[__CFG_MAX];
	static struct blob_buf b;
	int64_t now_mono = mono_sec();
	bool force_rebind = false;

	(void)obj; (void)method;
	blobmsg_parse(cfg_pol, __CFG_MAX, tb, blob_data(msg), blob_len(msg));

	if (tb[CFG_TOKEN])
		snprintf(g_token, sizeof(g_token), "%.*s",
			 (int)(sizeof(g_token) - 1U), blobmsg_get_string(tb[CFG_TOKEN]));
	if (tb[CFG_IFNAME]) {
		const char *ifn = blobmsg_get_string(tb[CFG_IFNAME]);
		if (ifn && ifn[0] && strlen(ifn) < sizeof(g_ifname))
			snprintf(g_ifname, sizeof(g_ifname), "%s", ifn);
	}
	if (tb[CFG_WAN_IFNAME]) {
		const char *wif = blobmsg_get_string(tb[CFG_WAN_IFNAME]);
		if (wif && strlen(wif) < sizeof(g_wan_eth_ifname))
			snprintf(g_wan_eth_ifname, sizeof(g_wan_eth_ifname), "%s", wif);
	}
	if (tb[CFG_AL_MAC]) {
		uint8_t m[6];
		if (parse_unicast_mac(blobmsg_get_string(tb[CFG_AL_MAC]), m) &&
		    memcmp(g_i1905.al_mac, m, 6) != 0) {
			memcpy(g_i1905.al_mac, m, 6);
			g_i1905.tp_pmk_valid = false;
		}
	}
	if (tb[CFG_HOSTNAME])
		snprintf(g_i1905.hostname, sizeof(g_i1905.hostname), "%.*s",
			 (int)(sizeof(g_i1905.hostname) - 1U), blobmsg_get_string(tb[CFG_HOSTNAME]));
	if (tb[CFG_MODEL])
		snprintf(g_i1905.model, sizeof(g_i1905.model), "%.*s",
			 (int)(sizeof(g_i1905.model) - 1U), blobmsg_get_string(tb[CFG_MODEL]));
	if (tb[CFG_MARKET_SIGN])
		snprintf(g_i1905.market_sign, sizeof(g_i1905.market_sign), "%.*s",
			 (int)(sizeof(g_i1905.market_sign) - 1U), blobmsg_get_string(tb[CFG_MARKET_SIGN]));
	if (tb[CFG_PROTO_MODE]) {
		const char *pm = blobmsg_get_string(tb[CFG_PROTO_MODE]);
		if (strcmp(pm, "zte_oem_1905") == 0)
			g_i1905.proto_mode = PROTO_MODE_ZTE_OEM_1905;
		else if (strcmp(pm, "easymesh_std") == 0)
			g_i1905.proto_mode = PROTO_MODE_EASYMESH_STD;
		else if (strcmp(pm, "passive") == 0)
			g_i1905.proto_mode = PROTO_MODE_PASSIVE_ONLY;
		else
			g_i1905.proto_mode = PROTO_MODE_ZWRT_HYBRID;
	}
	if (tb[CFG_ENABLED])
		g_i1905.enabled = blobmsg_get_bool(tb[CFG_ENABLED]);
	if (tb[CFG_IS_CTRL])
		g_i1905.is_controller = blobmsg_get_bool(tb[CFG_IS_CTRL]);
	if (tb[CFG_IS_EST_CTRL])
		g_i1905.is_established_ctrl = blobmsg_get_bool(tb[CFG_IS_EST_CTRL]);
	if (tb[CFG_IS_UNCFG_AGENT])
		g_i1905.is_unconfigured_agent = blobmsg_get_bool(tb[CFG_IS_UNCFG_AGENT]);
	if (tb[CFG_ROLE_TIER]) {
		uint32_t rt = blobmsg_get_u32(tb[CFG_ROLE_TIER]);
		g_i1905.role_tier = (rt <= ZWRT_TIER_BOUND_AGENT) ? (uint8_t)rt : 0U;
	}
	if (tb[CFG_IS_WIRED_AC])
		g_i1905.is_wired_ac = blobmsg_get_bool(tb[CFG_IS_WIRED_AC]);
	if (tb[CFG_MESH_V2])
		g_i1905.mesh_v2 = blobmsg_get_bool(tb[CFG_MESH_V2]);
	if (tb[CFG_MLO_EN])
		g_i1905.mlo_enable = blobmsg_get_bool(tb[CFG_MLO_EN]);
	if (tb[CFG_WPS_GATE_1905])
		g_i1905.wps_gate_1905 = blobmsg_get_bool(tb[CFG_WPS_GATE_1905]);
	if (tb[CFG_ENROLLED_MACS]) {
		struct blob_attr *cur;
		size_t rem;
		uint8_t macs[I1905_MAX_PEERS][6];
		uint8_t cnt = 0;

		blobmsg_for_each_attr(cur, tb[CFG_ENROLLED_MACS], rem) {
			if (cnt >= I1905_MAX_PEERS)
				break;
			if (blobmsg_type(cur) == BLOBMSG_TYPE_STRING &&
			    parse_unicast_mac(blobmsg_get_string(cur), macs[cnt]))
				cnt++;
		}
		i1905_set_enrolled_macs(&g_i1905, macs, cnt);
	}
	if (tb[CFG_TP_ENROLLED_MACS]) {
		struct blob_attr *cur;
		size_t rem;
		uint8_t tmacs[I1905_MAX_PEERS][6];
		uint8_t tcnt = 0;

		blobmsg_for_each_attr(cur, tb[CFG_TP_ENROLLED_MACS], rem) {
			if (tcnt >= I1905_MAX_PEERS)
				break;
			if (blobmsg_type(cur) == BLOBMSG_TYPE_STRING &&
			    parse_unicast_mac(blobmsg_get_string(cur), tmacs[tcnt]))
				tcnt++;
		}
		i1905_set_tp_enrolled_macs(&g_i1905, tmacs, tcnt);
	}
	if (tb[CFG_BEACON_INT]) {
		int bi = (int)blobmsg_get_u32(tb[CFG_BEACON_INT]);
		if (bi >= 40 && bi <= 1000)
			g_i1905.beacon_int_ms = (uint16_t)bi;
	}
	if (tb[CFG_ROAM_2G])
		g_i1905.roam_rssi_2g = (int8_t)(int)blobmsg_get_u32(tb[CFG_ROAM_2G]);
	if (tb[CFG_ROAM_5G])
		g_i1905.roam_rssi_5g = (int8_t)(int)blobmsg_get_u32(tb[CFG_ROAM_5G]);
	if (tb[CFG_IEEE80211K])
		g_i1905.ieee80211k = blobmsg_get_bool(tb[CFG_IEEE80211K]);
	if (tb[CFG_IEEE80211V])
		g_i1905.ieee80211v = blobmsg_get_bool(tb[CFG_IEEE80211V]);
	if (tb[CFG_SMART_CONNECT]) {
		bool sc = blobmsg_get_bool(tb[CFG_SMART_CONNECT]);
		if (g_i1905.smart_connect != sc) {
			g_i1905.smart_connect = sc;
			for (unsigned int pi = 0; pi < I1905_MAX_PEERS; pi++) {
				g_i1905.peers[pi].tp_wlan_sync_tries = 0;
				g_i1905.peers[pi].tp_wlan_sync_mono = 0;
			}
		}
	}
	if (tb[CFG_TP_TOKEN_SSID]) {
		const char *ts = blobmsg_get_string(tb[CFG_TP_TOKEN_SSID]);
		if (ts && strncmp(g_i1905.tp_token_ssid, ts, sizeof(g_i1905.tp_token_ssid) - 1U) != 0) {
			snprintf(g_i1905.tp_token_ssid, sizeof(g_i1905.tp_token_ssid),
				 "%.*s", (int)(sizeof(g_i1905.tp_token_ssid) - 1U), ts);
			g_i1905.tp_pmk_valid = false;
			for (unsigned int i = 0; i < I1905_MAX_PEERS; i++) {
				g_i1905.peers[i].tp_pmk_locked = false;
				g_i1905.peers[i].tp_pmk_idx = 0;
				g_i1905.peers[i].tp_54_sent_mono = 0;
			}
		}
	}
	if (tb[CFG_TP_TOKEN_SSIDS]) {
		struct blob_attr *cur;
		size_t rem;
		char cands[6][33];
		uint8_t ccnt = 0;

		memset(cands, 0, sizeof(cands));
		blobmsg_for_each_attr(cur, tb[CFG_TP_TOKEN_SSIDS], rem) {
			if (ccnt >= 6U)
				break;
			if (blobmsg_type(cur) == BLOBMSG_TYPE_STRING) {
				const char *s = blobmsg_get_string(cur);
				if (s && s[0] != '\0') {
					snprintf(cands[ccnt], sizeof(cands[ccnt]),
						 "%.*s", (int)(sizeof(cands[ccnt]) - 1U), s);
					ccnt++;
				}
			}
		}
		i1905_set_tp_token_cands(&g_i1905, cands, ccnt);
	}
	if (tb[CFG_BAND_STEER])
		g_i1905.band_steer = blobmsg_get_bool(tb[CFG_BAND_STEER]);
	if (tb[CFG_ROAM_FORCE])
		g_i1905.roam_force = blobmsg_get_bool(tb[CFG_ROAM_FORCE]);
	if (tb[CFG_WIFI5_COMPAT])
		g_i1905.wifi5_compat = blobmsg_get_bool(tb[CFG_WIFI5_COMPAT]);
	if (tb[CFG_LOCAL_LED_ON])
		g_i1905.local_led_on = blobmsg_get_bool(tb[CFG_LOCAL_LED_ON]);
	if (tb[CFG_ACL_POLICY]) {
		uint32_t ap = blobmsg_get_u32(tb[CFG_ACL_POLICY]);
		g_i1905.acl_policy = (uint8_t)(ap <= 2U ? ap : 0U);
	}
	if (tb[CFG_BSTA_MAC]) {
		uint8_t bm[6];
		const char *bs = blobmsg_get_string(tb[CFG_BSTA_MAC]);
		if (bs && bs[0] && parse_unicast_mac(bs, bm))
			memcpy(g_i1905.bsta_mac, bm, 6U);
		else
			memset(g_i1905.bsta_mac, 0, 6U);
	}
	if (tb[CFG_BSTA_BAND]) {
		uint32_t bb = blobmsg_get_u32(tb[CFG_BSTA_BAND]);
		g_i1905.bsta_band = (uint8_t)(bb <= 2U ? bb : 1U);
	}
	if (tb[CFG_UPLINK_MBPS]) {
		uint32_t sp = blobmsg_get_u32(tb[CFG_UPLINK_MBPS]);
		if (sp >= 10U && sp <= 10000U)
			g_i1905.uplink_speed_mbps = (uint16_t)sp;
	}
	if (tb[CFG_PRIMARY_VID]) {
		uint32_t pv = blobmsg_get_u32(tb[CFG_PRIMARY_VID]);
		g_i1905.primary_vid = (uint16_t)(pv <= 4094U ? pv : 0U);
	}
	if (tb[CFG_GUEST_VID]) {
		uint32_t gv = blobmsg_get_u32(tb[CFG_GUEST_VID]);
		g_i1905.guest_vid = (uint16_t)(gv <= 4094U ? gv : 0U);
	}
	if (tb[CFG_LOCAL_RADIOS] || tb[CFG_LOCAL_BSSS] || tb[CFG_LOCAL_STAS]) {
		struct i1905_local_radio lrs[I1905_MAX_RADIOS];
		struct i1905_local_bss lbs[I1905_MAX_PEER_BSSIDS];
		struct i1905_local_sta lss[I1905_MAX_STAS_PER_PEER];
		uint8_t n_lr = g_i1905.local_radio_count;
		uint8_t n_lb = g_i1905.local_bss_count;
		uint8_t n_ls = g_i1905.local_sta_count;
		struct blob_attr *cur;
		size_t rem;

		memcpy(lrs, g_i1905.local_radios, sizeof(lrs));
		memcpy(lbs, g_i1905.local_bsss, sizeof(lbs));
		memcpy(lss, g_i1905.local_stas, sizeof(lss));

		if (tb[CFG_LOCAL_RADIOS]) {
			n_lr = 0U;
			memset(lrs, 0, sizeof(lrs));
			blobmsg_for_each_attr(cur, tb[CFG_LOCAL_RADIOS], rem) {
				struct blob_attr *rb[__LRAD_MAX];
				if (n_lr >= I1905_MAX_RADIOS)
					break;
				blobmsg_parse(lrad_pol, __LRAD_MAX, rb, blobmsg_data(cur), blobmsg_data_len(cur));
				if (!rb[LRAD_RUID] || !parse_unicast_mac(blobmsg_get_string(rb[LRAD_RUID]), lrs[n_lr].ruid))
					continue;
				lrs[n_lr].band = rb[LRAD_BAND] ? (uint8_t)blobmsg_get_u32(rb[LRAD_BAND]) : 0U;
				lrs[n_lr].channel = rb[LRAD_CH] ? (uint8_t)blobmsg_get_u32(rb[LRAD_CH]) : 0U;
				lrs[n_lr].opclass = rb[LRAD_OPCLS] ? (uint8_t)blobmsg_get_u32(rb[LRAD_OPCLS]) : 0U;
				lrs[n_lr].txpower = rb[LRAD_TXP] ? (uint8_t)blobmsg_get_u32(rb[LRAD_TXP]) : 20U;
				lrs[n_lr].wifi_gen = rb[LRAD_GEN] ? (uint8_t)blobmsg_get_u32(rb[LRAD_GEN]) : 6U;
				lrs[n_lr].chan_util_pct = rb[LRAD_UTIL] ? (uint8_t)blobmsg_get_u32(rb[LRAD_UTIL]) : 0U;
				lrs[n_lr].bw_mhz = rb[LRAD_BW] ? (uint16_t)blobmsg_get_u32(rb[LRAD_BW]) : 80U;
				n_lr++;
			}
		}
		if (tb[CFG_LOCAL_BSSS]) {
			n_lb = 0U;
			memset(lbs, 0, sizeof(lbs));
			blobmsg_for_each_attr(cur, tb[CFG_LOCAL_BSSS], rem) {
				struct blob_attr *bb[__LBSS_MAX];
				if (n_lb >= I1905_MAX_PEER_BSSIDS)
					break;
				blobmsg_parse(lbss_pol, __LBSS_MAX, bb, blobmsg_data(cur), blobmsg_data_len(cur));
				if (!bb[LBSS_BSSID] || !parse_unicast_mac(blobmsg_get_string(bb[LBSS_BSSID]), lbs[n_lb].bssid))
					continue;
				if (!bb[LBSS_RUID] || !parse_unicast_mac(blobmsg_get_string(bb[LBSS_RUID]), lbs[n_lb].ruid))
					memcpy(lbs[n_lb].ruid, lbs[n_lb].bssid, 6U);
				lbs[n_lb].band = bb[LBSS_BAND] ? (uint8_t)blobmsg_get_u32(bb[LBSS_BAND]) : 0U;
				lbs[n_lb].is_backhaul = bb[LBSS_BACKHAUL] && blobmsg_get_bool(bb[LBSS_BACKHAUL]);
				lbs[n_lb].chan_util_pct = bb[LBSS_UTIL] ? (uint8_t)blobmsg_get_u32(bb[LBSS_UTIL]) : 0U;
				if (bb[LBSS_SSID])
					snprintf(lbs[n_lb].ssid, sizeof(lbs[n_lb].ssid), "%.*s",
						 (int)(sizeof(lbs[n_lb].ssid) - 1U), blobmsg_get_string(bb[LBSS_SSID]));
				n_lb++;
			}
		}
		if (tb[CFG_LOCAL_STAS]) {
			n_ls = 0U;
			memset(lss, 0, sizeof(lss));
			blobmsg_for_each_attr(cur, tb[CFG_LOCAL_STAS], rem) {
				struct blob_attr *sb[__LSTA_MAX];
				if (n_ls >= I1905_MAX_STAS_PER_PEER)
					break;
				blobmsg_parse(lsta_pol, __LSTA_MAX, sb, blobmsg_data(cur), blobmsg_data_len(cur));
				if (!sb[LSTA_MAC] || !parse_unicast_mac(blobmsg_get_string(sb[LSTA_MAC]), lss[n_ls].mac))
					continue;
				if (sb[LSTA_BSSID])
					(void)parse_unicast_mac(blobmsg_get_string(sb[LSTA_BSSID]), lss[n_ls].bssid);
				lss[n_ls].age_sec = sb[LSTA_AGE] ? (uint16_t)blobmsg_get_u32(sb[LSTA_AGE]) : 0U;
				lss[n_ls].rssi = sb[LSTA_RSSI] ? (int8_t)(int)blobmsg_get_u32(sb[LSTA_RSSI]) : -65;
				lss[n_ls].tx_mbps = sb[LSTA_TX] ? (uint16_t)blobmsg_get_u32(sb[LSTA_TX]) : 0U;
				lss[n_ls].rx_mbps = sb[LSTA_RX] ? (uint16_t)blobmsg_get_u32(sb[LSTA_RX]) : 0U;
				lss[n_ls].wifi_gen = sb[LSTA_GEN] ? (uint8_t)blobmsg_get_u32(sb[LSTA_GEN]) : 6U;
				lss[n_ls].kv_flags = sb[LSTA_KV] ? (uint8_t)blobmsg_get_u32(sb[LSTA_KV]) : 0U;
				n_ls++;
			}
		}
		i1905_sync_local_state(&g_i1905, lrs, n_lr, lbs, n_lb, lss, n_ls, now_mono);
	}
	if (tb[CFG_ONBOARD_BUNDLE]) {
		const char *ob = blobmsg_get_string(tb[CFG_ONBOARD_BUNDLE]);
		if (ob && strlen(ob) < sizeof(g_i1905.onboard_bundle_json))
			snprintf(g_i1905.onboard_bundle_json,
				 sizeof(g_i1905.onboard_bundle_json), "%s", ob);
	}

	if (tb[CFG_BSS_SLOTS]) {
		struct blob_attr *cur;
		size_t rem;
		uint8_t cnt = 0;

		memset(g_i1905.bss, 0, sizeof(g_i1905.bss));
		blobmsg_for_each_attr(cur, tb[CFG_BSS_SLOTS], rem) {
			struct blob_attr *sb[__BSS_MAX];
			if (cnt >= I1905_MAX_BSS_SLOTS)
				break;
			blobmsg_parse(bss_slot_pol, __BSS_MAX, sb,
				      blobmsg_data(cur), blobmsg_data_len(cur));
			if (!sb[BSS_SSID])
				continue;
			struct i1905_bss_cfg *slot = &g_i1905.bss[cnt++];
			slot->enabled = !sb[BSS_ENABLED] || blobmsg_get_bool(sb[BSS_ENABLED]);
			slot->band_mask = sb[BSS_BAND_MASK] ?
					  (uint8_t)blobmsg_get_u32(sb[BSS_BAND_MASK]) : 0x03U;
			slot->is_backhaul = sb[BSS_BACKHAUL] && blobmsg_get_bool(sb[BSS_BACKHAUL]);
			slot->hidden = sb[BSS_HIDDEN] && blobmsg_get_bool(sb[BSS_HIDDEN]);
			snprintf(slot->ssid, sizeof(slot->ssid), "%.*s",
				 (int)(sizeof(slot->ssid) - 1U), blobmsg_get_string(sb[BSS_SSID]));
			if (sb[BSS_KEY])
				snprintf(slot->key, sizeof(slot->key), "%.*s",
					 (int)(sizeof(slot->key) - 1U), blobmsg_get_string(sb[BSS_KEY]));
			const char *enc = sb[BSS_ENCRYPTION] ? blobmsg_get_string(sb[BSS_ENCRYPTION]) : "sae-mixed";
			if (strcmp(enc, "none") == 0 || slot->key[0] == '\0') {
				slot->wsc_auth = 0x0001U;
				slot->wsc_encr = 0x0001U;
			} else if (strcmp(enc, "sae") == 0) {
				slot->wsc_auth = 0x0040U;
				slot->wsc_encr = 0x0008U;
			} else if (strcmp(enc, "sae-mixed") == 0) {
				slot->wsc_auth = 0x0060U;
				slot->wsc_encr = 0x0008U;
			} else {
				slot->wsc_auth = 0x0020U;
				slot->wsc_encr = 0x0008U;
			}
		}
		g_i1905.bss_count = cnt;
		for (unsigned int pi = 0; pi < I1905_MAX_PEERS; pi++) {
			g_i1905.peers[pi].tp_wlan_sync_tries = 0;
			g_i1905.peers[pi].tp_wlan_sync_mono = 0;
		}
	}

	if (tb[CFG_REBIND] && blobmsg_get_bool(tb[CFG_REBIND]))
		force_rebind = true;

	if (tb[CFG_DIAG_SEC]) {
		int dsec = (int)blobmsg_get_u32(tb[CFG_DIAG_SEC]);
		if (dsec > 300)
			dsec = 300;
		g_i1905.diag_until_mono = (dsec > 0) ? (now_mono + (int64_t)dsec) : 0;
	}

	if (tb[CFG_PAIR_SEC]) {
		int sec = (int)blobmsg_get_u32(tb[CFG_PAIR_SEC]);
		if (sec > 600)
			sec = 600;
		g_pair_until_mono = (sec > 0) ? (now_mono + (int64_t)sec) : 0;
		g_i1905.pair_until_mono = g_pair_until_mono;
		if (sec > 0) {
			g_i1905.slave_done_bands = 0;
			uloop_timeout_set(&g_l2_timer, 150);
		}
	}

	refresh_lan_multicast(force_rebind);

	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", true);
	blobmsg_add_u8(&b, "has_token", g_token[0] != '\0');
	blobmsg_add_u8(&b, "l2_ready", g_l2_sock >= 0);
	blobmsg_add_u32(&b, "pair_remaining",
			(g_pair_until_mono > now_mono) ?
			(uint32_t)(g_pair_until_mono - now_mono) : 0U);
	return ubus_send_reply(ctx, req, b.head);
}

enum {
	IACT_CMD,
	IACT_DST_MAC,
	IACT_STA_MAC,
	IACT_CUR_BSSID,
	IACT_TARGET_BSSID,
	IACT_OPCLASS,
	IACT_BAND,
	IACT_CH,
	IACT_BW,
	IACT_TXP,
	IACT_MLO,
	IACT_JOINED,
	IACT_STATUS,
	IACT_VALIDITY,
	IACT_PAYLOAD,
	__IACT_MAX,
};

static const struct blobmsg_policy iact_pol[__IACT_MAX] = {
	[IACT_CMD]          = { .name = "cmd",          .type = BLOBMSG_TYPE_STRING },
	[IACT_DST_MAC]      = { .name = "dst_mac",      .type = BLOBMSG_TYPE_STRING },
	[IACT_STA_MAC]      = { .name = "sta_mac",      .type = BLOBMSG_TYPE_STRING },
	[IACT_CUR_BSSID]    = { .name = "cur_bssid",    .type = BLOBMSG_TYPE_STRING },
	[IACT_TARGET_BSSID] = { .name = "target_bssid", .type = BLOBMSG_TYPE_STRING },
	[IACT_OPCLASS]      = { .name = "opclass",      .type = BLOBMSG_TYPE_INT32 },
	[IACT_BAND]         = { .name = "band",         .type = BLOBMSG_TYPE_INT32 },
	[IACT_CH]           = { .name = "channel",      .type = BLOBMSG_TYPE_INT32 },
	[IACT_BW]           = { .name = "bandwidth",    .type = BLOBMSG_TYPE_INT32 },
	[IACT_TXP]          = { .name = "txpower",      .type = BLOBMSG_TYPE_INT32 },
	[IACT_MLO]          = { .name = "mlo",          .type = BLOBMSG_TYPE_BOOL },
	[IACT_JOINED]       = { .name = "joined",       .type = BLOBMSG_TYPE_BOOL },
	[IACT_STATUS]       = { .name = "status",       .type = BLOBMSG_TYPE_INT32 },
	[IACT_VALIDITY]     = { .name = "validity",     .type = BLOBMSG_TYPE_INT32 },
	[IACT_PAYLOAD]      = { .name = "payload",      .type = BLOBMSG_TYPE_STRING },
};

static int net_i1905_action(struct ubus_context *ctx, struct ubus_object *obj,
			    struct ubus_request_data *req, const char *method,
			    struct blob_attr *msg)
{
	struct blob_attr *tb[__IACT_MAX];
	static struct blob_buf b;
	const char *cmd;
	uint8_t dmac[6], smac[6], tbssid[6], cbssid[6];
	int rc = -EINVAL;

	(void)obj; (void)method;
	blobmsg_parse(iact_pol, __IACT_MAX, tb, blob_data(msg), blob_len(msg));
	cmd = tb[IACT_CMD] ? blobmsg_get_string(tb[IACT_CMD]) : "";

	if (strcmp(cmd, "renew") == 0) {
		rc = i1905_broadcast_renew(&g_i1905);
	} else if (strcmp(cmd, "slave_search") == 0) {
		uint8_t band = tb[IACT_BAND] ? (uint8_t)blobmsg_get_u32(tb[IACT_BAND]) : 0U;
		g_i1905.slave_done_bands = 0;
		rc = i1905_slave_send_autoconfig_search(&g_i1905, band, mono_sec());
	} else if (strcmp(cmd, "oper_chan_report") == 0) {
		rc = i1905_agent_send_oper_chan_report(&g_i1905, mono_sec());
	} else if (strcmp(cmd, "btm_report") == 0 && tb[IACT_CUR_BSSID] && tb[IACT_STA_MAC] &&
		   parse_unicast_mac(blobmsg_get_string(tb[IACT_CUR_BSSID]), cbssid) &&
		   parse_unicast_mac(blobmsg_get_string(tb[IACT_STA_MAC]), smac)) {
		const uint8_t *tgt_p = NULL;
		if (tb[IACT_TARGET_BSSID] &&
		    parse_unicast_mac(blobmsg_get_string(tb[IACT_TARGET_BSSID]), tbssid))
			tgt_p = tbssid;
		uint8_t st = tb[IACT_STATUS] ? (uint8_t)blobmsg_get_u32(tb[IACT_STATUS]) : 0U;
		rc = i1905_agent_send_btm_report(&g_i1905, cbssid, smac, st, tgt_p, mono_sec());
	} else if (strcmp(cmd, "topo_notify") == 0) {
		const uint8_t *sta_p = NULL, *bss_p = NULL;
		if (tb[IACT_STA_MAC] && parse_unicast_mac(blobmsg_get_string(tb[IACT_STA_MAC]), smac))
			sta_p = smac;
		if (tb[IACT_CUR_BSSID] && parse_unicast_mac(blobmsg_get_string(tb[IACT_CUR_BSSID]), cbssid))
			bss_p = cbssid;
		bool joined = !tb[IACT_JOINED] || blobmsg_get_bool(tb[IACT_JOINED]);
		rc = i1905_send_topology_notification(&g_i1905, sta_p, bss_p, joined);
	} else if (strcmp(cmd, "l2_announce") == 0) {
		rc = i1905_send_zwrt_ctrl_announce(&g_i1905);
	} else if (strcmp(cmd, "l2_onboard_req") == 0) {
		rc = i1905_send_zwrt_onboard_req(&g_i1905, NULL, g_lan_ifindex, mono_sec());
		if (g_wan_eth_ifindex > 0 && g_wan_eth_ifindex != g_lan_ifindex)
			(void)i1905_send_zwrt_onboard_req(&g_i1905, NULL,
							  g_wan_eth_ifindex, mono_sec());
	} else if (strcmp(cmd, "l2_cmd") == 0 && tb[IACT_PAYLOAD] && g_token[0] != '\0') {
		const char *body = blobmsg_get_string(tb[IACT_PAYLOAD]);
		if (++g_tx_seq == 0U) {
			seed_session_nonce();
			g_tx_seq = 1U;
		}
		rc = i1905_send_zwrt_l2_signed_cmd(&g_i1905, g_token,
						   g_boot_nonce, g_tx_seq, body);
	} else if (tb[IACT_DST_MAC] &&
		   parse_unicast_mac(blobmsg_get_string(tb[IACT_DST_MAC]), dmac)) {
		if (strcmp(cmd, "policy_cfg") == 0) {
			rc = i1905_send_policy_config(&g_i1905, dmac);
		} else if (strcmp(cmd, "channel_sel") == 0) {
			uint8_t band = tb[IACT_BAND] ? (uint8_t)blobmsg_get_u32(tb[IACT_BAND]) : 0U;
			uint8_t ch = tb[IACT_CH] ? (uint8_t)blobmsg_get_u32(tb[IACT_CH]) : 0U;
			uint16_t bw = tb[IACT_BW] ? (uint16_t)blobmsg_get_u32(tb[IACT_BW]) : 0U;
			uint8_t txp = tb[IACT_TXP] ? (uint8_t)blobmsg_get_u32(tb[IACT_TXP]) : 0U;
			bool restore = (tb[IACT_CH] && ch == 0U);
			rc = i1905_send_channel_selection_ex(&g_i1905, dmac, band, ch, bw, txp, restore);
		} else if ((strcmp(cmd, "acl_block") == 0 || strcmp(cmd, "acl_unblock") == 0) &&
			   tb[IACT_STA_MAC] &&
			   parse_unicast_mac(blobmsg_get_string(tb[IACT_STA_MAC]), smac)) {
			bool is_blk = (strcmp(cmd, "acl_block") == 0);
			if (tb[IACT_VALIDITY]) {
				uint32_t vs = blobmsg_get_u32(tb[IACT_VALIDITY]);
				uint16_t v16 = (vs > 0U && vs <= 65535U) ? (uint16_t)vs : 30U;
				rc = i1905_send_client_acl_ctrl_ex(&g_i1905, dmac, smac, is_blk, v16);
			} else {
				rc = i1905_send_client_acl_ctrl(&g_i1905, dmac, smac, is_blk);
			}
		} else if (strcmp(cmd, "steer") == 0 &&
			   tb[IACT_STA_MAC] &&
			   parse_unicast_mac(blobmsg_get_string(tb[IACT_STA_MAC]), smac)) {
			const uint8_t *cur_p = NULL;
			const uint8_t *tgt_p = NULL;
			if (tb[IACT_CUR_BSSID] &&
			    parse_unicast_mac(blobmsg_get_string(tb[IACT_CUR_BSSID]), cbssid))
				cur_p = cbssid;
			if (tb[IACT_TARGET_BSSID] &&
			    parse_unicast_mac(blobmsg_get_string(tb[IACT_TARGET_BSSID]), tbssid))
				tgt_p = tbssid;
			uint8_t opcls = tb[IACT_OPCLASS] ? (uint8_t)blobmsg_get_u32(tb[IACT_OPCLASS]) : 0U;
			uint8_t ch = tb[IACT_CH] ? (uint8_t)blobmsg_get_u32(tb[IACT_CH]) : 36U;
			rc = i1905_send_client_steering_req(&g_i1905, dmac, cur_p, smac,
							    tgt_p, opcls, ch);
		} else if (strcmp(cmd, "zte_reboot") == 0) {
			rc = i1905_send_zte_node_reboot(&g_i1905, dmac);
		} else if (strcmp(cmd, "zte_light_on") == 0) {
			rc = i1905_send_zte_node_light(&g_i1905, dmac, true);
		} else if (strcmp(cmd, "zte_light_off") == 0) {
			rc = i1905_send_zte_node_light(&g_i1905, dmac, false);
		} else if (strcmp(cmd, "zte_mlo") == 0) {
			bool mlo = !tb[IACT_MLO] || blobmsg_get_bool(tb[IACT_MLO]);
			rc = i1905_send_zte_mlo_sync(&g_i1905, dmac, mlo);
		} else if (strcmp(cmd, "tp_light_on") == 0) {
			rc = i1905_send_tplink_led(&g_i1905, dmac, true);
		} else if (strcmp(cmd, "tp_light_off") == 0) {
			rc = i1905_send_tplink_led(&g_i1905, dmac, false);
		} else if (strcmp(cmd, "tp_txpower") == 0) {
			uint8_t band = tb[IACT_BAND] ? (uint8_t)blobmsg_get_u32(tb[IACT_BAND]) : 0U;
			uint8_t lv = tb[IACT_TXP] ? (uint8_t)blobmsg_get_u32(tb[IACT_TXP]) : 0U;
			rc = i1905_send_tplink_txpower(&g_i1905, dmac, band, lv);
		} else if (strcmp(cmd, "tp_radio_cfg") == 0) {
			uint8_t band = tb[IACT_BAND] ? (uint8_t)blobmsg_get_u32(tb[IACT_BAND]) : 0U;
			int ch = tb[IACT_CH] ? (int)(int32_t)blobmsg_get_u32(tb[IACT_CH]) : -1;
			int bw = tb[IACT_BW] ? (int)(int32_t)blobmsg_get_u32(tb[IACT_BW]) : -1;
			rc = i1905_send_tplink_radio_cfg(&g_i1905, dmac, band, ch, bw);
		} else if (strcmp(cmd, "tp_wifi_sync") == 0) {
			rc = i1905_send_tplink_wireless_config(&g_i1905, dmac);
		} else if (strcmp(cmd, "tp_reboot") == 0) {
			rc = i1905_send_tplink_reboot(&g_i1905, dmac);
		} else if (strcmp(cmd, "forget_peer") == 0) {
			rc = i1905_forget_peer(&g_i1905, dmac);
			(void)lldp_forget_neighbor(&g_lldp, dmac);
		}
	}

	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", rc == 0);
	if (rc < 0)
		blobmsg_add_u32(&b, "code", (uint32_t)(-rc));
	return ubus_send_reply(ctx, req, b.head);
}

static int net_peers_1905(struct ubus_context *ctx, struct ubus_object *obj,
			  struct ubus_request_data *req, const char *method,
			  struct blob_attr *msg)
{
	static struct blob_buf b;
	int64_t now = mono_sec();

	(void)obj; (void)method; (void)msg;
	blob_buf_init(&b, 0);
	void *arr = blobmsg_open_array(&b, "peers");
	for (unsigned int i = 0; i < I1905_MAX_PEERS; i++) {
		const struct i1905_peer *p = &g_i1905.peers[i];
		char al_s[18], nid[13];

		if (!p->used)
			continue;
		snprintf(al_s, sizeof(al_s), "%02x:%02x:%02x:%02x:%02x:%02x",
			 p->al_mac[0], p->al_mac[1], p->al_mac[2],
			 p->al_mac[3], p->al_mac[4], p->al_mac[5]);
		snprintf(nid, sizeof(nid), "%02x%02x%02x%02x%02x%02x",
			 p->al_mac[0], p->al_mac[1], p->al_mac[2],
			 p->al_mac[3], p->al_mac[4], p->al_mac[5]);

		void *t = blobmsg_open_table(&b, NULL);
		blobmsg_add_string(&b, "node_id", nid);
		blobmsg_add_string(&b, "al_mac", al_s);
		blobmsg_add_string(&b, "vendor", p->vendor);
		blobmsg_add_string(&b, "model", p->model[0] ? p->model : "IEEE 1905.1 Device");
		blobmsg_add_string(&b, "product_name", p->product_name);
		blobmsg_add_string(&b, "hostname", p->hostname);
		blobmsg_add_string(&b, "fw_ver", p->fw_ver);
		blobmsg_add_string(&b, "hw_ver", p->hw_ver);
		blobmsg_add_string(&b, "ip", p->ipv4);
		blobmsg_add_string(&b, "rx_ifname", p->rx_ifname);
		blobmsg_add_u8(&b, "is_zte_oem", p->is_zte_oem);
		blobmsg_add_u8(&b, "is_tplink_ez", p->is_tplink_ez);
		blobmsg_add_u8(&b, "is_zwrt", p->is_zwrt);
		blobmsg_add_u8(&b, "is_enrolled", p->is_enrolled);
		blobmsg_add_u8(&b, "wsc_provisioned", p->wsc_provisioned);
		blobmsg_add_u8(&b, "cap_reported", p->cap_reported);
		blobmsg_add_u32(&b, "map_profile", p->map_profile);
		if ((p->bsta_mac[0] | p->bsta_mac[1] | p->bsta_mac[2] |
		     p->bsta_mac[3] | p->bsta_mac[4] | p->bsta_mac[5]) != 0U) {
			char bsta_s[18];
			snprintf(bsta_s, sizeof(bsta_s), "%02x:%02x:%02x:%02x:%02x:%02x",
				 p->bsta_mac[0], p->bsta_mac[1], p->bsta_mac[2],
				 p->bsta_mac[3], p->bsta_mac[4], p->bsta_mac[5]);
			blobmsg_add_string(&b, "bsta_mac", bsta_s);
		}
		blobmsg_add_u8(&b, "tp_pw_ready", p->tp_pw_ready);
		blobmsg_add_u8(&b, "tp_topo_synced", p->tp_topo_synced);
		blobmsg_add_u32(&b, "tp_led_caps", p->tp_led_caps);
		blobmsg_add_u32(&b, "hops", p->hops ? p->hops : 1U);
		blobmsg_add_u32(&b, "wsc_stage", p->wsc_last_stage);
		blobmsg_add_u32(&b, "light_state", (uint32_t)(p->light_state + 1));
		blobmsg_add_string(&b, "led_state",
				   p->light_state == 1 ? "on" :
				   (p->light_state == 0 ? "off" : "unknown"));
		blobmsg_add_u32(&b, "age_sec",
				(now >= p->last_seen_mono) ?
				(uint32_t)(now - p->last_seen_mono) : 0U);
		blobmsg_add_u32(&b, "uptime_sec",
				(now >= p->first_seen_mono) ?
				(uint32_t)(now - p->first_seen_mono) : 0U);
		void *rarr = blobmsg_open_array(&b, "radios");
		for (uint8_t r = 0; r < p->radio_count && r < I1905_MAX_RADIOS; r++) {
			char rm[18];
			snprintf(rm, sizeof(rm), "%02x:%02x:%02x:%02x:%02x:%02x",
				 p->radios[r].ruid[0], p->radios[r].ruid[1], p->radios[r].ruid[2],
				 p->radios[r].ruid[3], p->radios[r].ruid[4], p->radios[r].ruid[5]);
			void *rt = blobmsg_open_table(&b, NULL);
			blobmsg_add_string(&b, "ruid", rm);
			blobmsg_add_u32(&b, "band", p->radios[r].band);
			blobmsg_add_u8(&b, "band_verified", p->radios[r].band_verified);
			blobmsg_add_u32(&b, "channel", p->radios[r].channel);
			blobmsg_add_u32(&b, "txpower", p->radios[r].txpower);
			blobmsg_add_u32(&b, "bw_mhz", p->radios[r].bw_mhz);
			blobmsg_add_u32(&b, "wifi_gen", p->radios[r].wifi_gen);
			blobmsg_close_table(&b, rt);
		}
		blobmsg_close_array(&b, rarr);
		void *barr = blobmsg_open_array(&b, "bssids");
		for (uint8_t bi = 0; bi < p->bssid_count && bi < I1905_MAX_PEER_BSSIDS; bi++) {
			char bm[18];
			snprintf(bm, sizeof(bm), "%02x:%02x:%02x:%02x:%02x:%02x",
				 p->bssids[bi][0], p->bssids[bi][1], p->bssids[bi][2],
				 p->bssids[bi][3], p->bssids[bi][4], p->bssids[bi][5]);
			blobmsg_add_string(&b, NULL, bm);
		}
		blobmsg_close_array(&b, barr);
		void *bdarr = blobmsg_open_array(&b, "bss_detail");
		for (uint8_t bi = 0; bi < p->bssid_count && bi < I1905_MAX_PEER_BSSIDS; bi++) {
			char bm[18], rm[18];
			snprintf(bm, sizeof(bm), "%02x:%02x:%02x:%02x:%02x:%02x",
				 p->bss_detail[bi].bssid[0], p->bss_detail[bi].bssid[1],
				 p->bss_detail[bi].bssid[2], p->bss_detail[bi].bssid[3],
				 p->bss_detail[bi].bssid[4], p->bss_detail[bi].bssid[5]);
			snprintf(rm, sizeof(rm), "%02x:%02x:%02x:%02x:%02x:%02x",
				 p->bss_detail[bi].ruid[0], p->bss_detail[bi].ruid[1],
				 p->bss_detail[bi].ruid[2], p->bss_detail[bi].ruid[3],
				 p->bss_detail[bi].ruid[4], p->bss_detail[bi].ruid[5]);
			void *bt = blobmsg_open_table(&b, NULL);
			blobmsg_add_string(&b, "bssid", bm);
			blobmsg_add_string(&b, "ruid", rm);
			blobmsg_add_u32(&b, "band", p->bss_detail[bi].band);
			blobmsg_add_string(&b, "ssid", p->bss_detail[bi].ssid);
			blobmsg_add_u32(&b, "chan_util_pct", p->bss_detail[bi].chan_util_pct);
			blobmsg_add_u32(&b, "assoc_cnt", p->bss_detail[bi].assoc_cnt);
			blobmsg_close_table(&b, bt);
		}
		blobmsg_close_array(&b, bdarr);
		void *carr = blobmsg_open_array(&b, "clients");
		for (uint8_t s = 0; s < p->sta_count && s < I1905_MAX_STAS_PER_PEER; s++) {
			char sm[18];
			snprintf(sm, sizeof(sm), "%02x:%02x:%02x:%02x:%02x:%02x",
				 p->sta_macs[s][0], p->sta_macs[s][1], p->sta_macs[s][2],
				 p->sta_macs[s][3], p->sta_macs[s][4], p->sta_macs[s][5]);
			blobmsg_add_string(&b, NULL, sm);
		}
		blobmsg_close_array(&b, carr);
		void *marr = blobmsg_open_array(&b, "sta_metrics");
		for (uint8_t s = 0; s < p->sta_count && s < I1905_MAX_STAS_PER_PEER; s++) {
			char sm[18];
			if (p->sta_rssi[s] == 0 && p->sta_rx_mbps[s] == 0 && p->sta_tx_mbps[s] == 0)
				continue;
			snprintf(sm, sizeof(sm), "%02x:%02x:%02x:%02x:%02x:%02x",
				 p->sta_macs[s][0], p->sta_macs[s][1], p->sta_macs[s][2],
				 p->sta_macs[s][3], p->sta_macs[s][4], p->sta_macs[s][5]);
			void *mt = blobmsg_open_table(&b, NULL);
			blobmsg_add_string(&b, "mac", sm);
			blobmsg_add_u32(&b, "rssi", (uint32_t)(int32_t)p->sta_rssi[s]);
			blobmsg_add_u32(&b, "rx_mbps", p->sta_rx_mbps[s]);
			blobmsg_add_u32(&b, "tx_mbps", p->sta_tx_mbps[s]);
			blobmsg_close_table(&b, mt);
		}
		blobmsg_close_array(&b, marr);
		void *sarr = blobmsg_open_array(&b, "stas");
		for (uint8_t s = 0; s < p->sta_count && s < I1905_MAX_STAS_PER_PEER; s++) {
			char sm[18], bm[18];
			snprintf(sm, sizeof(sm), "%02x:%02x:%02x:%02x:%02x:%02x",
				 p->sta_macs[s][0], p->sta_macs[s][1], p->sta_macs[s][2],
				 p->sta_macs[s][3], p->sta_macs[s][4], p->sta_macs[s][5]);
			snprintf(bm, sizeof(bm), "%02x:%02x:%02x:%02x:%02x:%02x",
				 p->sta_bssid[s][0], p->sta_bssid[s][1], p->sta_bssid[s][2],
				 p->sta_bssid[s][3], p->sta_bssid[s][4], p->sta_bssid[s][5]);
			void *st = blobmsg_open_table(&b, NULL);
			blobmsg_add_string(&b, "mac", sm);
			blobmsg_add_string(&b, "bssid", bm);
			blobmsg_add_u32(&b, "band", p->sta_band[s]);
			blobmsg_add_u32(&b, "age_sec", p->sta_age_sec[s]);
			blobmsg_add_u32(&b, "wifi_gen", p->sta_wifi_gen[s]);
			blobmsg_add_u32(&b, "kv_flags", p->sta_11kv[s]);
			blobmsg_add_u32(&b, "rssi", (uint32_t)(int32_t)p->sta_rssi[s]);
			blobmsg_add_u32(&b, "rx_mbps", p->sta_rx_mbps[s]);
			blobmsg_add_u32(&b, "tx_mbps", p->sta_tx_mbps[s]);
			blobmsg_close_table(&b, st);
		}
		blobmsg_close_array(&b, sarr);
		void *earr = blobmsg_open_array(&b, "eth_ifs");
		for (uint8_t ei = 0; ei < p->eth_if_count && ei < I1905_MAX_PEER_ETH_IFS; ei++) {
			char em[18];
			snprintf(em, sizeof(em), "%02x:%02x:%02x:%02x:%02x:%02x",
				 p->eth_ifs[ei].mac[0], p->eth_ifs[ei].mac[1],
				 p->eth_ifs[ei].mac[2], p->eth_ifs[ei].mac[3],
				 p->eth_ifs[ei].mac[4], p->eth_ifs[ei].mac[5]);
			void *et = blobmsg_open_table(&b, NULL);
			blobmsg_add_string(&b, "mac", em);
			blobmsg_add_u32(&b, "media_type", p->eth_ifs[ei].media_type);
			blobmsg_add_u32(&b, "speed_mbps", p->eth_ifs[ei].speed_mbps);
			blobmsg_add_u8(&b, "is_uplink", p->eth_ifs[ei].is_uplink);
			blobmsg_add_u8(&b, "has_1905_neigh", p->eth_ifs[ei].has_1905_neigh);
			blobmsg_close_table(&b, et);
		}
		blobmsg_close_array(&b, earr);
		void *narr = blobmsg_open_array(&b, "neigh1905");
		for (uint8_t ni = 0; ni < p->neigh1905_count && ni < 8U; ni++) {
			char nm[18];
			snprintf(nm, sizeof(nm), "%02x:%02x:%02x:%02x:%02x:%02x",
				 p->neigh1905_macs[ni][0], p->neigh1905_macs[ni][1],
				 p->neigh1905_macs[ni][2], p->neigh1905_macs[ni][3],
				 p->neigh1905_macs[ni][4], p->neigh1905_macs[ni][5]);
			blobmsg_add_string(&b, NULL, nm);
		}
		blobmsg_close_array(&b, narr);
		void *warr = blobmsg_open_array(&b, "wired_stas");
		for (uint8_t wi = 0; wi < p->wired_sta_count && wi < I1905_MAX_WIRED_STAS; wi++) {
			char wm[18], lm[18];
			snprintf(wm, sizeof(wm), "%02x:%02x:%02x:%02x:%02x:%02x",
				 p->wired_stas[wi].mac[0], p->wired_stas[wi].mac[1],
				 p->wired_stas[wi].mac[2], p->wired_stas[wi].mac[3],
				 p->wired_stas[wi].mac[4], p->wired_stas[wi].mac[5]);
			snprintf(lm, sizeof(lm), "%02x:%02x:%02x:%02x:%02x:%02x",
				 p->wired_stas[wi].local_if_mac[0], p->wired_stas[wi].local_if_mac[1],
				 p->wired_stas[wi].local_if_mac[2], p->wired_stas[wi].local_if_mac[3],
				 p->wired_stas[wi].local_if_mac[4], p->wired_stas[wi].local_if_mac[5]);
			void *wt = blobmsg_open_table(&b, NULL);
			blobmsg_add_string(&b, "mac", wm);
			blobmsg_add_string(&b, "local_if_mac", lm);
			blobmsg_close_table(&b, wt);
		}
		blobmsg_close_array(&b, warr);
		if (p->tp_dev_json[0])
			blobmsg_add_string(&b, "tp_dev_json", p->tp_dev_json);
		if (p->tp_led_json[0])
			blobmsg_add_string(&b, "tp_led_json", p->tp_led_json);
		if (p->tp_port_json[0])
			blobmsg_add_string(&b, "tp_port_json", p->tp_port_json);
		if (p->tp_wlan_json[0])
			blobmsg_add_string(&b, "tp_wlan_json", p->tp_wlan_json);
		if (p->tp_sta_json[0])
			blobmsg_add_string(&b, "tp_sta_json", p->tp_sta_json);
		if (p->tp_hosts_json[0])
			blobmsg_add_string(&b, "tp_hosts_json", p->tp_hosts_json);
		blobmsg_close_table(&b, t);
	}
	blobmsg_close_array(&b, arr);
	return ubus_send_reply(ctx, req, b.head);
}

static int net_peers_lldp(struct ubus_context *ctx, struct ubus_object *obj,
			  struct ubus_request_data *req, const char *method,
			  struct blob_attr *msg)
{
	static struct blob_buf b;
	int64_t now = mono_sec();

	(void)obj; (void)method; (void)msg;
	lldp_prune_stale(&g_lldp, now);
	blob_buf_init(&b, 0);
	void *arr = blobmsg_open_array(&b, "neighbors");
	for (unsigned int i = 0; i < LLDP_MAX_NEIGHBORS; i++) {
		const struct lldp_neighbor *n = &g_lldp.peers[i];
		char cmac[18], smac[18];

		if (!n->used)
			continue;
		snprintf(cmac, sizeof(cmac), "%02x:%02x:%02x:%02x:%02x:%02x",
			 n->chassis_mac[0], n->chassis_mac[1], n->chassis_mac[2],
			 n->chassis_mac[3], n->chassis_mac[4], n->chassis_mac[5]);
		snprintf(smac, sizeof(smac), "%02x:%02x:%02x:%02x:%02x:%02x",
			 n->src_mac[0], n->src_mac[1], n->src_mac[2],
			 n->src_mac[3], n->src_mac[4], n->src_mac[5]);
		void *t = blobmsg_open_table(&b, NULL);
		blobmsg_add_string(&b, "chassis_mac", cmac);
		blobmsg_add_string(&b, "src_mac", smac);
		blobmsg_add_string(&b, "vendor", i1905_classify_oui_vendor(n->chassis_mac));
		blobmsg_add_string(&b, "rx_ifname", n->rx_ifname);
		blobmsg_add_string(&b, "port_id", n->port_id);
		blobmsg_add_string(&b, "sys_name", n->sys_name);
		blobmsg_add_string(&b, "sys_desc", n->sys_desc);
		blobmsg_add_string(&b, "ip", n->ipv4);
		blobmsg_add_u32(&b, "speed_mbps", n->link_mbps);
		blobmsg_add_u32(&b, "duplex", n->duplex);
		blobmsg_add_u32(&b, "ttl_sec", n->ttl_sec);
		blobmsg_add_u8(&b, "is_bridge", (n->caps_enabled & LLDP_CAP_BRIDGE) != 0);
		blobmsg_add_u8(&b, "is_ap", (n->caps_enabled & LLDP_CAP_WLAN_AP) != 0);
		blobmsg_add_u8(&b, "is_router", (n->caps_enabled & LLDP_CAP_ROUTER) != 0);
		blobmsg_add_u32(&b, "age_sec",
				(now >= n->last_seen_mono) ?
				(uint32_t)(now - n->last_seen_mono) : 0U);
		blobmsg_close_table(&b, t);
	}
	blobmsg_close_array(&b, arr);
	return ubus_send_reply(ctx, req, b.head);
}

static int net_diag_dump(struct ubus_context *ctx, struct ubus_object *obj,
			 struct ubus_request_data *req, const char *method,
			 struct blob_attr *msg)
{
	static struct blob_buf b;
	int64_t now = mono_sec();

	(void)obj; (void)method; (void)msg;
	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "active", now < g_i1905.diag_until_mono);
	blobmsg_add_u8(&b, "local_led_on", g_i1905.local_led_on);
	blobmsg_add_u32(&b, "remaining_sec",
			(g_i1905.diag_until_mono > now) ?
			(uint32_t)(g_i1905.diag_until_mono - now) : 0U);
	blobmsg_add_u32(&b, "tp_dec_ok", g_i1905.tp_dec_ok);
	blobmsg_add_u32(&b, "tp_dec_frag_ok", g_i1905.tp_dec_frag_ok);
	blobmsg_add_u32(&b, "tp_dec_fail", g_i1905.tp_dec_fail);
	blobmsg_add_u32(&b, "btm_report_ok", g_i1905.btm_report_ok);
	blobmsg_add_u32(&b, "btm_report_reject", g_i1905.btm_report_reject);
	blobmsg_add_u32(&b, "policy_tx", g_i1905.policy_tx_cnt);
	blobmsg_add_u32(&b, "policy_ack", g_i1905.policy_ack_cnt);
	blobmsg_add_u32(&b, "steer_tx", g_i1905.steer_tx_cnt);
	blobmsg_add_u32(&b, "steer_ack", g_i1905.steer_ack_cnt);
	blobmsg_add_u32(&b, "cap_rpt_rx", g_i1905.cap_rpt_rx);
	blobmsg_add_u32(&b, "cap_rpt_tx", g_i1905.cap_rpt_tx);
	blobmsg_add_u32(&b, "chan_pref_tx", g_i1905.chan_pref_tx);
	blobmsg_add_u32(&b, "chan_sel_rx", g_i1905.chan_sel_rx);
	blobmsg_add_u32(&b, "oper_chan_tx", g_i1905.oper_chan_tx);
	blobmsg_add_u32(&b, "metrics_tx", g_i1905.metrics_tx);
	blobmsg_add_u32(&b, "assoc_evt_rx", g_i1905.assoc_evt_rx);
	blobmsg_add_u32(&b, "assoc_evt_tx", g_i1905.assoc_evt_tx);
	blobmsg_add_u32(&b, "ack_retx", g_i1905.ack_retx_cnt);
	void *arr = blobmsg_open_array(&b, "entries");
	for (unsigned int k = 0; k < DIAG_RING_SIZE; k++) {
		unsigned int idx = (g_diag_idx + k) % DIAG_RING_SIZE;
		const struct diag_entry *e = &g_diag_ring[idx];
		if (!e->used)
			continue;
		void *t = blobmsg_open_table(&b, NULL);
		blobmsg_add_u32(&b, "age_sec",
				(now >= e->ts_mono) ? (uint32_t)(now - e->ts_mono) : 0U);
		blobmsg_add_string(&b, "src_mac", e->src_mac);
		blobmsg_add_string(&b, "ifname", e->ifname);
		blobmsg_add_string(&b, "stage", e->stage);
		blobmsg_add_string(&b, "detail", e->detail);
		blobmsg_close_table(&b, t);
	}
	blobmsg_close_array(&b, arr);
	return ubus_send_reply(ctx, req, b.head);
}

static int npu_roam_ioctl(struct zte_npu_mesh_roam_req *rreq, bool *hw_npu)
{
	if (g_npu_fd < 0) {
		g_npu_fd = open(ZTE_NPU_CTL_DEV, O_RDWR | O_CLOEXEC);
		if (g_npu_fd < 0) {
			if (errno == ENOENT) {
				*hw_npu = false;
				return 0;
			}
			*hw_npu = true;
			return -errno;
		}
	}

	*hw_npu = true;
	if (ioctl(g_npu_fd, ZTE_NPU_CTL_IOC_MESH_ROAM, rreq) < 0) {
		int err = errno;

		if (err == ENODEV || err == EBADF) {
			close(g_npu_fd);
			g_npu_fd = open(ZTE_NPU_CTL_DEV, O_RDWR | O_CLOEXEC);
			if (g_npu_fd < 0) {
				if (errno == ENOENT) {
					*hw_npu = false;
					return 0;
				}
				return -errno;
			}
			if (ioctl(g_npu_fd, ZTE_NPU_CTL_IOC_MESH_ROAM, rreq) == 0)
				return 0;
			err = errno;
		}
		return -err;
	}
	return 0;
}

enum {
	ROAM_MAC,
	ROAM_IFNAME,
	ROAM_VID,
	ROAM_ALL_BH,
	__ROAM_MAX,
};

static const struct blobmsg_policy roam_pol[__ROAM_MAX] = {
	[ROAM_MAC]    = { .name = "mac",          .type = BLOBMSG_TYPE_STRING },
	[ROAM_IFNAME] = { .name = "ifname",       .type = BLOBMSG_TYPE_STRING },
	[ROAM_VID]    = { .name = "vid",          .type = BLOBMSG_TYPE_INT32 },
	[ROAM_ALL_BH] = { .name = "all_backhaul", .type = BLOBMSG_TYPE_BOOL },
};

static int net_roam_flush(struct ubus_context *ctx, struct ubus_object *obj,
			  struct ubus_request_data *req, const char *method,
			  struct blob_attr *msg)
{
	struct blob_attr *tb[__ROAM_MAX];
	struct zte_npu_mesh_roam_req rreq;
	static struct blob_buf b;
	bool all_bh = false, hw_npu = false;
	int rc = 0;

	(void)obj; (void)method;
	memset(&rreq, 0, sizeof(rreq));
	blobmsg_parse(roam_pol, __ROAM_MAX, tb, blob_data(msg), blob_len(msg));

	if (tb[ROAM_ALL_BH] && blobmsg_get_bool(tb[ROAM_ALL_BH])) {
		all_bh = true;
		rreq.flags |= ZTE_NPU_MESH_ROAM_F_ALL_BACKHAUL;
	}
	if (!all_bh) {
		const char *mac_s = tb[ROAM_MAC] ? blobmsg_get_string(tb[ROAM_MAC]) : NULL;
		if (!parse_unicast_mac(mac_s, rreq.sta_mac))
			rc = -EINVAL;
	}
	if (rc == 0 && tb[ROAM_VID]) {
		int vid = (int)blobmsg_get_u32(tb[ROAM_VID]);
		if (vid > 0 && vid < 4095)
			rreq.vid = (__u16)vid;
	}
	if (rc == 0 && tb[ROAM_IFNAME]) {
		const char *ifn = blobmsg_get_string(tb[ROAM_IFNAME]);
		if (ifn && ifn[0])
			rreq.new_ifindex = (__u32)if_nametoindex(ifn);
	}
	if (rc == 0)
		rc = npu_roam_ioctl(&rreq, &hw_npu);

	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", rc == 0);
	blobmsg_add_u8(&b, "hw_npu", hw_npu);
	blobmsg_add_u32(&b, "flushed_fdb", rreq.flushed_fdb);
	blobmsg_add_u32(&b, "flushed_flows", rreq.flushed_flows);
	if (rc < 0)
		blobmsg_add_u32(&b, "code", (uint32_t)(-rc));
	return ubus_send_reply(ctx, req, b.head);
}

static int net_status(struct ubus_context *ctx, struct ubus_object *obj,
		      struct ubus_request_data *req, const char *method,
		      struct blob_attr *msg)
{
	static struct blob_buf b;
	int64_t now_mono = mono_sec();
	uint32_t p1905_cnt = 0, lldp_cnt = 0;

	(void)obj; (void)method; (void)msg;
	if (g_i1905.pair_until_mono == 0)
		g_pair_until_mono = 0;
	for (unsigned int i = 0; i < I1905_MAX_PEERS; i++) {
		if (g_i1905.peers[i].used && (now_mono - g_i1905.peers[i].last_seen_mono) <= 45)
			p1905_cnt++;
	}
	lldp_prune_stale(&g_lldp, now_mono);
	for (unsigned int i = 0; i < LLDP_MAX_NEIGHBORS; i++) {
		if (g_lldp.peers[i].used)
			lldp_cnt++;
	}

	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", true);
	blobmsg_add_u8(&b, "has_token", g_token[0] != '\0');
	blobmsg_add_u8(&b, "l2_ready", g_l2_sock >= 0);
	blobmsg_add_u8(&b, "lldp_ready", g_lldp_sock >= 0);
	blobmsg_add_u8(&b, "nl_ready", g_nl_sock >= 0);
	blobmsg_add_u8(&b, "local_led_on", g_i1905.local_led_on);
	blobmsg_add_u8(&b, "hw_npu", g_npu_fd >= 0 || access(ZTE_NPU_CTL_DEV, F_OK) == 0);
	blobmsg_add_string(&b, "ifname", g_ifname);
	blobmsg_add_u32(&b, "peer_1905_count", p1905_cnt);
	blobmsg_add_u32(&b, "lldp_count", lldp_cnt);
	blobmsg_add_u32(&b, "pair_remaining",
			(g_pair_until_mono > now_mono) ?
			(uint32_t)(g_pair_until_mono - now_mono) : 0U);
	blobmsg_add_u32(&b, "diag_remaining",
			(g_i1905.diag_until_mono > now_mono) ?
			(uint32_t)(g_i1905.diag_until_mono - now_mono) : 0U);
	return ubus_send_reply(ctx, req, b.head);
}

/* Reserved generic third-party OEM protocol hook (L2 plugin extension point) */
static int net_peers_oem(struct ubus_context *ctx, struct ubus_object *obj,
			 struct ubus_request_data *req, const char *method,
			 struct blob_attr *msg)
{
	static struct blob_buf b;
	void *arr;

	(void)obj; (void)method; (void)msg;
	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", true);
	blobmsg_add_u8(&b, "reserved", true);
	arr = blobmsg_open_array(&b, "oem_peers");
	blobmsg_close_array(&b, arr);
	return ubus_send_reply(ctx, req, b.head);
}

static const struct ubus_method net_methods[] = {
	UBUS_METHOD("send", net_send, send_pol),
	UBUS_METHOD("configure", net_configure, cfg_pol),
	UBUS_METHOD("i1905_action", net_i1905_action, iact_pol),
	UBUS_METHOD_NOARG("peers_1905", net_peers_1905),
	UBUS_METHOD_NOARG("peers_lldp", net_peers_lldp),
	UBUS_METHOD_NOARG("peers_oem", net_peers_oem),
	UBUS_METHOD_NOARG("diag_dump", net_diag_dump),
	UBUS_METHOD("roam_flush", net_roam_flush, roam_pol),
	UBUS_METHOD_NOARG("status", net_status),
};

static struct ubus_object_type net_obj_type =
	UBUS_OBJECT_TYPE("zte.mesh.net", net_methods);

static struct ubus_object net_obj = {
	.name = "zte.mesh.net",
	.type = &net_obj_type,
	.methods = net_methods,
	.n_methods = ARRAY_SIZE(net_methods),
};

static void ubus_on_connect(struct ubus_context *ctx)
{
	g_ubus = ctx;
	g_ubus_connected = true;
	(void)ubus_add_object(ctx, &net_obj);
}

int main(void)
{
	uint8_t init_mac[6] = { 0x02, 0x00, 0x5a, 0x54, 0x45, 0x01 };

	seed_session_nonce();
	uloop_init();

	g_sock = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (g_sock < 0)
		return 1;

	int one = 1, loop = 0, ttl = 1;
	(void)setsockopt(g_sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	(void)setsockopt(g_sock, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
	(void)setsockopt(g_sock, IPPROTO_IP, IP_PKTINFO, &one, sizeof(one));
	(void)setsockopt(g_sock, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop));
	(void)setsockopt(g_sock, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));

	struct sockaddr_in bind_addr = {
		.sin_family = AF_INET,
		.sin_port = htons(MESH_PORT),
		.sin_addr.s_addr = htonl(INADDR_ANY),
	};
	if (bind(g_sock, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) < 0) {
		close(g_sock);
		return 1;
	}

	(void)read_if_hwaddr(g_ifname, init_mac);
	i1905_init(&g_i1905, init_mac, l2_eth_tx_cb, l2_event_to_ubus_cb, NULL);
	lldp_init(&g_lldp);

	g_l2_sock = socket(AF_PACKET, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC,
			   htons(ETH_P_1905_1));
	if (g_l2_sock >= 0) {
		g_l2_ufd.fd = g_l2_sock;
		g_l2_ufd.cb = l2_rx_cb;
		uloop_fd_add(&g_l2_ufd, ULOOP_READ);
	}

	g_lldp_sock = socket(AF_PACKET, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC,
			     htons(ETH_P_LLDP_8021AB));
	if (g_lldp_sock >= 0) {
		g_lldp_ufd.fd = g_lldp_sock;
		g_lldp_ufd.cb = lldp_rx_cb;
		uloop_fd_add(&g_lldp_ufd, ULOOP_READ);
	}

	g_nl_debounce_timer.cb = nl_debounce_cb;
	g_nl_sock = socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC,
			   NETLINK_ROUTE);
	if (g_nl_sock >= 0) {
		struct sockaddr_nl snl;
#ifdef SOL_NETLINK
#ifdef NETLINK_NO_ENOBUFS
		(void)setsockopt(g_nl_sock, SOL_NETLINK, NETLINK_NO_ENOBUFS, &one, sizeof(one));
#endif
#endif
		memset(&snl, 0, sizeof(snl));
		snl.nl_family = AF_NETLINK;
		snl.nl_groups = RTMGRP_LINK;
		if (bind(g_nl_sock, (struct sockaddr *)&snl, sizeof(snl)) == 0) {
			g_nl_ufd.fd = g_nl_sock;
			g_nl_ufd.cb = nl_rx_cb;
			uloop_fd_add(&g_nl_ufd, ULOOP_READ);
		} else {
			close(g_nl_sock);
			g_nl_sock = -1;
		}
	}

	refresh_lan_multicast(true);

	g_ufd.fd = g_sock;
	g_ufd.cb = udp_rx_cb;
	uloop_fd_add(&g_ufd, ULOOP_READ);

	g_ubus_auto.cb = ubus_on_connect;
	ubus_auto_connect(&g_ubus_auto);

	g_l2_timer.cb = l2_periodic_cb;
	uloop_timeout_set(&g_l2_timer, 1500);

	uloop_run();

	uloop_timeout_cancel(&g_nl_debounce_timer);
	ubus_auto_shutdown(&g_ubus_auto);
	zm_memzero_explicit(g_token, sizeof(g_token));
	zm_memzero_explicit(&g_i1905, sizeof(g_i1905));
	if (g_npu_fd >= 0)
		close(g_npu_fd);
	if (g_nl_sock >= 0)
		close(g_nl_sock);
	if (g_lldp_sock >= 0)
		close(g_lldp_sock);
	if (g_l2_sock >= 0)
		close(g_l2_sock);
	close(g_sock);
	uloop_done();
	return 0;
}
