/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmeshd_datapath.c — L0 Reactive Sub-Millisecond Roaming Datapath Engine
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "zmeshd_datapath.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#ifdef __linux__
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <linux/ioctl.h>
#include <linux/neighbour.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#endif

#if defined(__GNUC__) || defined(__clang__)
#define ZMESH_NOINLINE __attribute__((noinline))
#else
#define ZMESH_NOINLINE
#endif

#define ZMESH_ETH_P_RARP     0x8035U
#define ZMESH_NPU_DEV_PATH   "/dev/zx279133-ctl"
#define ZMESH_NPU_IOC_MAGIC  'N'
#define ZMESH_NPU_IOC_ROAM_NR 0x0bU

#ifndef NUD_PERMANENT
#define NUD_PERMANENT 0x80U
#endif
#ifndef NUD_NOARP
#define NUD_NOARP     0x40U
#endif


void zmeshd_datapath_init(struct zmeshd_datapath *dp, const char *bridge, bool fast_offload)
{
	if (!dp)
		return;
	memset(dp, 0, sizeof(*dp));
	(void)snprintf(dp->bridge, sizeof(dp->bridge), "%s",
		       (bridge && bridge[0]) ? bridge : "br-lan");
	(void)snprintf(dp->sysfs_root, sizeof(dp->sysfs_root), "/sys/class/net");
	dp->nl_ev_fd = -1;
	dp->nl_cmd_fd = -1;
	dp->npu_fd = -1;
	dp->fast_offload = fast_offload;
}

void zmeshd_datapath_sync_bridge_ports(struct zmeshd_datapath *dp, const struct zmeshd_net *net)
{
	size_t i;

	if (!dp || !net)
		return;
	memset(dp->slave_port_no, 0, sizeof(dp->slave_port_no));
	for (i = 0U; i < net->slave_count && i < ZMESHD_NET_MAX_SLAVES; ++i) {
		char path[256], buf[32];
		int fd;
		ssize_t n;

		if (!net->slave_ifname[i][0])
			continue;
		if (snprintf(path, sizeof(path), "%s/%s/brif/%s/port_no",
			     dp->sysfs_root, dp->bridge, net->slave_ifname[i]) >= (int)sizeof(path))
			continue;
		fd = open(path, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			continue;
		n = read(fd, buf, sizeof(buf) - 1U);
		(void)close(fd);
		if (n > 0) {
			unsigned long v;
			buf[n] = '\0';
			v = strtoul(buf, NULL, 0);
			if (v > 0UL && v <= 65535UL)
				dp->slave_port_no[i] = (uint16_t)v;
		}
	}
}

zmesh_err_t zmeshd_datapath_open(struct zmeshd_datapath *dp, struct zmeshd_net *net)
{
	if (!dp)
		return ZMESH_ERR_INVAL;
	if (net)
		zmeshd_datapath_sync_bridge_ports(dp, net);

#ifdef __linux__
	{
		struct sockaddr_nl sa;
		int fd, fl, rcvbuf = 262144;

		fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
		if (fd >= 0) {
			fl = fcntl(fd, F_GETFL, 0);
			if (fl >= 0)
				(void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
			(void)fcntl(fd, F_SETFD, FD_CLOEXEC);
			(void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
			memset(&sa, 0, sizeof(sa));
			sa.nl_family = AF_NETLINK;
			sa.nl_groups = RTMGRP_LINK | RTMGRP_NEIGH;
			if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0)
				dp->nl_ev_fd = fd;
			else
				(void)close(fd);
		}

		fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
		if (fd >= 0) {
			fl = fcntl(fd, F_GETFL, 0);
			if (fl >= 0)
				(void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
			(void)fcntl(fd, F_SETFD, FD_CLOEXEC);
			memset(&sa, 0, sizeof(sa));
			sa.nl_family = AF_NETLINK;
			if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0)
				dp->nl_cmd_fd = fd;
			else
				(void)close(fd);
		}
	}
#endif
	return ZMESH_OK;
}

void zmeshd_datapath_close(struct zmeshd_datapath *dp)
{
	if (!dp)
		return;
	if (dp->nl_ev_fd >= 0) {
		(void)close(dp->nl_ev_fd);
		dp->nl_ev_fd = -1;
	}
	if (dp->nl_cmd_fd >= 0) {
		(void)close(dp->nl_cmd_fd);
		dp->nl_cmd_fd = -1;
	}
	if (dp->npu_fd >= 0) {
		(void)close(dp->npu_fd);
		dp->npu_fd = -1;
	}
}

bool zmeshd_datapath_is_pure_local_ap_if(const char *ifname)
{
	if (!ifname || !ifname[0])
		return false;
	/* Never exclude WDS / 4addr / Mesh backhaul virtual interfaces */
	if (strstr(ifname, "wds") != NULL ||
	    strstr(ifname, ".sta") != NULL ||
	    strncasecmp(ifname, "apcli", 5U) == 0 ||
	    strncasecmp(ifname, "mesh", 4U) == 0 ||
	    strncasecmp(ifname, "fttr", 4U) == 0)
		return false;
	/* OpenWrt 25.12 mac80211 / MTK / QCA local AP VAP naming */
	if (strncmp(ifname, "phy", 3U) == 0 && strstr(ifname, "-ap") != NULL)
		return true;
	if (strncmp(ifname, "wlan", 4U) == 0 && isdigit((unsigned char)ifname[4]))
		return true;
	if (strncmp(ifname, "ath", 3U) == 0 && isdigit((unsigned char)ifname[3]))
		return true;
	if (strncmp(ifname, "rax", 3U) == 0 && isdigit((unsigned char)ifname[3]))
		return true;
	if (strncmp(ifname, "ra", 2U) == 0 && isdigit((unsigned char)ifname[2]))
		return true;
	return false;
}

static const char *resolve_slave_ifname(const struct zmeshd_net *net, uint32_t ifindex,
					char *tmp_buf, size_t tmp_cap)
{
	size_t i;

	if (net && ifindex > 0U) {
		for (i = 0U; i < net->slave_count && i < ZMESHD_NET_MAX_SLAVES; ++i) {
			if ((uint32_t)net->slave_ifidx[i] == ifindex && net->slave_ifname[i][0])
				return net->slave_ifname[i];
		}
	}
	if (ifindex > 0U && tmp_buf && tmp_cap >= IF_NAMESIZE) {
		if (if_indextoname((unsigned int)ifindex, tmp_buf) != NULL)
			return tmp_buf;
	}
	if (tmp_buf && tmp_cap > 0U)
		tmp_buf[0] = '\0';
	return "";
}

ZMESH_NOINLINE
bool zmeshd_datapath_lookup_fdb_port(struct zmeshd_datapath *dp, const struct zmeshd_net *net,
				     const uint8_t mac[6], uint32_t *ifindex_out,
				     char *ifname_out, size_t ifname_cap)
{
	char path[256];
	struct zmesh_br_fdb_rec recs[64];
	int fd;
	ssize_t n;

	if (ifindex_out)
		*ifindex_out = 0U;
	if (ifname_out && ifname_cap > 0U)
		ifname_out[0] = '\0';
	if (!dp || !net || !mac || zmesh_mac_is_zero(mac))
		return false;

	/* First check live L0 cache */
	if (zmeshd_datapath_get_sta_port(dp, mac, ifindex_out, ifname_out, ifname_cap) &&
	    ifindex_out && *ifindex_out > 0U)
		return true;

	if (snprintf(path, sizeof(path), "%s/%s/brforward", dp->sysfs_root, dp->bridge) >=
	    (int)sizeof(path))
		return false;
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;

	while ((n = read(fd, recs, sizeof(recs))) >= (ssize_t)sizeof(recs[0])) {
		size_t cnt = (size_t)n / sizeof(recs[0]);
		size_t i, k;
		for (i = 0U; i < cnt; ++i) {
			uint16_t pno;
			if (recs[i].is_local != 0U)
				continue;
			if (memcmp(recs[i].mac_addr, mac, 6U) != 0)
				continue;
			pno = (uint16_t)(((uint16_t)recs[i].port_hi << 8) | recs[i].port_no);
			for (k = 0U; k < net->slave_count && k < ZMESHD_NET_MAX_SLAVES; ++k) {
				if (dp->slave_port_no[k] == pno && net->slave_ifidx[k] > 0) {
					if (ifindex_out)
						*ifindex_out = (uint32_t)net->slave_ifidx[k];
					if (ifname_out && ifname_cap > 0U)
						(void)snprintf(ifname_out, ifname_cap, "%s",
							       net->slave_ifname[k]);
					(void)close(fd);
					return true;
				}
			}
		}
	}
	(void)close(fd);
	return false;
}

bool zmeshd_datapath_get_sta_port(const struct zmeshd_datapath *dp, const uint8_t sta_mac[6],
				  uint32_t *ifindex_out, char *ifname_out, size_t ifname_cap)
{
	size_t i;

	if (!dp || !sta_mac)
		return false;
	for (i = 0U; i < ZMESHD_DP_PORT_CACHE_SZ; ++i) {
		if (dp->sta_ports[i].used &&
		    memcmp(dp->sta_ports[i].sta_mac, sta_mac, 6U) == 0) {
			if (ifindex_out)
				*ifindex_out = dp->sta_ports[i].ifindex;
			if (ifname_out && ifname_cap > 0U)
				(void)snprintf(ifname_out, ifname_cap, "%s",
					       dp->sta_ports[i].ifname);
			return true;
		}
	}
	return false;
}

void zmeshd_datapath_record_sta_port(struct zmeshd_datapath *dp, const uint8_t sta_mac[6],
				     uint32_t ifindex, const char *ifname, uint64_t now_ms)
{
	size_t i, slot = ZMESHD_DP_PORT_CACHE_SZ, oldest = 0U;

	if (!dp || !sta_mac || zmesh_mac_is_zero(sta_mac) || ifindex == 0U)
		return;
	for (i = 0U; i < ZMESHD_DP_PORT_CACHE_SZ; ++i) {
		if (dp->sta_ports[i].used &&
		    memcmp(dp->sta_ports[i].sta_mac, sta_mac, 6U) == 0) {
			slot = i;
			break;
		}
		if (!dp->sta_ports[i].used && slot == ZMESHD_DP_PORT_CACHE_SZ)
			slot = i;
		if (dp->sta_ports[i].ts_ms < dp->sta_ports[oldest].ts_ms)
			oldest = i;
	}
	if (slot == ZMESHD_DP_PORT_CACHE_SZ)
		slot = oldest;
	dp->sta_ports[slot].used = true;
	memcpy(dp->sta_ports[slot].sta_mac, sta_mac, 6U);
	dp->sta_ports[slot].ifindex = ifindex;
	(void)snprintf(dp->sta_ports[slot].ifname, sizeof(dp->sta_ports[slot].ifname),
		       "%s", ifname ? ifname : "");
	dp->sta_ports[slot].ts_ms = now_ms;
}

static bool check_and_mark_idempotent(struct zmeshd_datapath *dp,
				      const uint8_t sta_mac[6],
				      const uint8_t new_bssid[6],
				      uint32_t new_ifindex,
				      uint64_t now_ms)
{
	static const uint8_t zero_mac[6] = { 0, 0, 0, 0, 0, 0 };
	const uint8_t *bss = new_bssid ? new_bssid : zero_mac;
	size_t i, free_i = ZMESHD_DP_IDEM_CACHE_SZ, oldest = 0U;

	for (i = 0U; i < ZMESHD_DP_IDEM_CACHE_SZ; ++i) {
		struct zmesh_roam_idem_slot *s = &dp->idem[i];
		if (!s->used) {
			if (free_i == ZMESHD_DP_IDEM_CACHE_SZ)
				free_i = i;
			continue;
		}
		if (s->ts_ms < dp->idem[oldest].ts_ms)
			oldest = i;
		if (memcmp(s->sta_mac, sta_mac, 6U) != 0)
			continue;
		if (now_ms >= s->ts_ms && now_ms - s->ts_ms < ZMESHD_DP_IDEM_WINDOW_MS) {
			bool same_if = (s->new_ifindex == new_ifindex) ||
				       (s->new_ifindex == 0U) || (new_ifindex == 0U);
			bool same_bss = (memcmp(s->bssid, bss, 6U) == 0) ||
					zmesh_mac_is_zero(s->bssid) ||
					zmesh_mac_is_zero(bss);
			if (same_if && same_bss) {
				if (zmesh_mac_is_zero(s->bssid) && !zmesh_mac_is_zero(bss))
					memcpy(s->bssid, bss, 6U);
				if (s->new_ifindex == 0U && new_ifindex != 0U)
					s->new_ifindex = new_ifindex;
				dp->idem_suppressed++;
				return true;
			}
		}
	}

	if (free_i == ZMESHD_DP_IDEM_CACHE_SZ)
		free_i = oldest;
	dp->idem[free_i].used = true;
	memcpy(dp->idem[free_i].sta_mac, sta_mac, 6U);
	memcpy(dp->idem[free_i].bssid, bss, 6U);
	dp->idem[free_i].new_ifindex = new_ifindex;
	dp->idem[free_i].ts_ms = now_ms;
	return false;
}

static void send_fdb_del_one(struct zmeshd_datapath *dp, const uint8_t sta_mac[6],
			     uint32_t old_ifindex, uint8_t ndm_flags)
{
	if (dp->fdb_del_hook)
		dp->fdb_del_hook(sta_mac, old_ifindex, ndm_flags, dp->fdb_del_hook_ctx);

#ifdef __linux__
	if (dp->nl_cmd_fd >= 0) {
		struct {
			struct nlmsghdr nl;
			struct ndmsg    nd;
			struct rtattr   rta;
			uint8_t         mac[6];
			uint8_t         pad[2];
		} req;
		struct sockaddr_nl dst;

		memset(&req, 0, sizeof(req));
		req.nl.nlmsg_len   = NLMSG_LENGTH(sizeof(struct ndmsg)) + RTA_SPACE(6U);
		req.nl.nlmsg_type  = RTM_DELNEIGH;
		req.nl.nlmsg_flags = NLM_F_REQUEST;
		req.nl.nlmsg_seq   = ++dp->nl_seq;

		req.nd.ndm_family  = AF_BRIDGE;
		req.nd.ndm_ifindex = (int)old_ifindex;
		req.nd.ndm_state   = NUD_NOARP;
		req.nd.ndm_flags   = ndm_flags;

		req.rta.rta_type   = NDA_LLADDR;
		req.rta.rta_len    = RTA_LENGTH(6U);
		memcpy(req.mac, sta_mac, 6U);

		memset(&dst, 0, sizeof(dst));
		dst.nl_family = AF_NETLINK;
		(void)sendto(dp->nl_cmd_fd, &req, req.nl.nlmsg_len, 0,
			     (struct sockaddr *)&dst, sizeof(dst));
	}
#endif
}

static void invoke_npu_roam_flush(struct zmeshd_datapath *dp,
				  const uint8_t sta_mac[6],
				  uint32_t new_ifindex)
{
	struct zmesh_npu_roam_req_abi req;

	if (!dp || !dp->fast_offload)
		return;

	memset(&req, 0, sizeof(req));
	memcpy(req.sta_mac, sta_mac, 6U);
	req.vid         = 0U;
	req.new_ifindex = new_ifindex;
	req.flags       = 0U; /* FG-ZRM-26: STRICTLY 0 — NEVER set ALL_BACKHAUL! */

	if (dp->npu_hook) {
		uint32_t fdb = 0U, flows = 0U;
		if (dp->npu_hook(&req, &fdb, &flows, dp->npu_hook_ctx) == 0) {
			dp->npu_roam_flushes++;
			dp->npu_flushed_fdb += fdb;
			dp->npu_flushed_flows += flows;
		}
		return;
	}

#ifdef __linux__
	if (dp->npu_fd < 0 && !dp->npu_probed_absent) {
		dp->npu_fd = open(ZMESH_NPU_DEV_PATH, O_RDWR | O_CLOEXEC);
		if (dp->npu_fd < 0 && (errno == ENOENT || errno == ENODEV || errno == ENXIO))
			dp->npu_probed_absent = true;
	}
	if (dp->npu_fd >= 0) {
		unsigned long cmd = (unsigned long)_IOWR(ZMESH_NPU_IOC_MAGIC,
							 ZMESH_NPU_IOC_ROAM_NR,
							 struct zmesh_npu_roam_req_abi);
		if (ioctl(dp->npu_fd, cmd, &req) == 0) {
			dp->npu_roam_flushes++;
			dp->npu_flushed_fdb += req.flushed_fdb;
			dp->npu_flushed_flows += req.flushed_flows;
		}
	}
#endif
}

static void send_rarp_except_port(struct zmeshd_datapath *dp, struct zmeshd_net *net,
				  const uint8_t sta_mac[6], uint32_t new_ifindex)
{
	uint8_t frame[60];
	size_t i;

	if (!dp || !net || !sta_mac)
		return;

	/* Construct 60B IEEE 802.3 RARP (0x8035, op=3) with eth.h_source = sta_mac (FG-ZRM-03) */
	memset(frame, 0, sizeof(frame));
	memset(frame, 0xFF, 6U);
	memcpy(frame + 6U, sta_mac, 6U);
	frame[12] = 0x80U;
	frame[13] = 0x35U;
	frame[14] = 0x00U;
	frame[15] = 0x01U; /* ARPHRD_ETHER */
	frame[16] = 0x08U;
	frame[17] = 0x00U; /* ETH_P_IP */
	frame[18] = 0x06U; /* ar_hln */
	frame[19] = 0x04U; /* ar_pln */
	frame[20] = 0x00U;
	frame[21] = 0x03U; /* ARPOP_RREQUEST (3) */
	memcpy(frame + 22U, sta_mac, 6U); /* ar_sha = sta_mac */
	memcpy(frame + 32U, sta_mac, 6U); /* ar_tha = sta_mac */

	for (i = 0U; i < net->slave_count && i < ZMESHD_NET_MAX_SLAVES; ++i) {
		int sidx = net->slave_ifidx[i];
		const char *sif = net->slave_ifname[i];

		if (sidx <= 0)
			continue;
		/* FG-ZRM-27: NEVER transmit RARP back into new_ifindex (e.g. fttr0 / lan port) */
		if (new_ifindex > 0U && (uint32_t)sidx == new_ifindex)
			continue;
		/* Skip pure local non-WDS wireless fronthaul AP VAPs */
		if (zmeshd_datapath_is_pure_local_ap_if(sif))
			continue;

		if (dp->rarp_hook) {
			dp->rarp_hook(sidx, sif, frame, sizeof(frame), dp->rarp_hook_ctx);
			dp->rarp_sent++;
			continue;
		}

#ifdef __linux__
		if (net->l2_active && net->l2_fd >= 0) {
			struct sockaddr_ll sll;
			memset(&sll, 0, sizeof(sll));
			sll.sll_family   = AF_PACKET;
			sll.sll_ifindex  = sidx;
			sll.sll_halen    = 6U;
			sll.sll_protocol = htons(ZMESH_ETH_P_RARP);
			memset(sll.sll_addr, 0xFF, 6U);
			if (sendto(net->l2_fd, frame, sizeof(frame), 0,
				   (struct sockaddr *)&sll, sizeof(sll)) >= 0) {
				dp->rarp_sent++;
				net->tx_frames++;
			}
		}
#endif
	}
}

ZMESH_NOINLINE
bool zmeshd_datapath_exec_roam_flush(struct zmeshd_datapath *dp, struct zmeshd_net *net,
				     const uint8_t sta_mac[6], const uint8_t new_bssid[6],
				     uint32_t old_ifindex, const char *old_ifname,
				     uint32_t new_ifindex, const char *new_ifname,
				     uint64_t now_ms)
{
	if (!dp || !sta_mac || zmesh_mac_is_zero(sta_mac) || (sta_mac[0] & 0x01U) != 0U)
		return false;
	(void)old_ifname;

	if (check_and_mark_idempotent(dp, sta_mac, new_bssid, new_ifindex, now_ms))
		return false;

	if (new_ifindex > 0U)
		zmeshd_datapath_record_sta_port(dp, sta_mac, new_ifindex, new_ifname, now_ms);

	if (old_ifindex > 0U && old_ifindex != new_ifindex) {
		send_fdb_del_one(dp, sta_mac, old_ifindex, NTF_MASTER);
		send_fdb_del_one(dp, sta_mac, old_ifindex, NTF_SELF);
		dp->fdb_flushes++;
	}

	invoke_npu_roam_flush(dp, sta_mac, new_ifindex);
	send_rarp_except_port(dp, net, sta_mac, new_ifindex);
	return true;
}

ZMESH_NOINLINE
bool zmeshd_datapath_handle_fdb_learn(struct zmeshd_datapath *dp, struct zmeshd_net *net,
				      const uint8_t sta_mac[6], uint32_t new_ifindex,
				      const char *opt_ifname, uint16_t ndm_state,
				      uint64_t now_ms)
{
	uint32_t prev_ifindex = 0U;
	char prev_ifname[16] = "";
	char res_buf[IF_NAMESIZE];
	const char *new_ifname;

	if (!dp || !sta_mac || new_ifindex == 0U ||
	    zmesh_mac_is_zero(sta_mac) || (sta_mac[0] & 0x01U) != 0U)
		return false;
	/* Ignore permanent local bridge/port own MACs */
	if ((ndm_state & NUD_PERMANENT) != 0U)
		return false;
	if (net && !zmesh_mac_is_zero(net->local_mac) &&
	    memcmp(sta_mac, net->local_mac, 6U) == 0)
		return false;
	if (dp->ignore_mac_cb && dp->ignore_mac_cb(sta_mac, dp->ignore_mac_ctx))
		return false;

	/* Verify new_ifindex is actually a slave of our bridge (when slave list is populated) */
	if (net && net->slave_count > 0U) {
		size_t i;
		bool is_slave = false;
		for (i = 0U; i < net->slave_count && i < ZMESHD_NET_MAX_SLAVES; ++i) {
			if ((uint32_t)net->slave_ifidx[i] == new_ifindex) {
				is_slave = true;
				break;
			}
		}
		if (!is_slave)
			return false;
	}

	new_ifname = (opt_ifname && opt_ifname[0]) ?
		     opt_ifname : resolve_slave_ifname(net, new_ifindex, res_buf, sizeof(res_buf));

	if (!zmeshd_datapath_get_sta_port(dp, sta_mac, &prev_ifindex,
					  prev_ifname, sizeof(prev_ifname))) {
		zmeshd_datapath_record_sta_port(dp, sta_mac, new_ifindex, new_ifname, now_ms);
		return false;
	}

	if (prev_ifindex == 0U || prev_ifindex == new_ifindex) {
		zmeshd_datapath_record_sta_port(dp, sta_mac, new_ifindex, new_ifname, now_ms);
		return false;
	}

	/* Sub-millisecond physical bridge port jump detected! */
	dp->reactive_migrations++;
	(void)zmeshd_datapath_exec_roam_flush(dp, net, sta_mac, NULL,
					      prev_ifindex, prev_ifname,
					      new_ifindex, new_ifname, now_ms);
	if (dp->on_port_roam_cb) {
		dp->on_port_roam_cb(sta_mac, prev_ifindex, prev_ifname,
				    new_ifindex, new_ifname, dp->on_port_roam_ctx);
	}
	return true;
}

ZMESH_NOINLINE
void zmeshd_datapath_pump_netlink(struct zmeshd_datapath *dp, struct zmeshd_net *net,
				  uint64_t now_ms)
{
#ifdef __linux__
	unsigned rounds;

	if (!dp || dp->nl_ev_fd < 0)
		return;

	for (rounds = 0U; rounds < 32U; ++rounds) {
		ssize_t n = recv(dp->nl_ev_fd, dp->nl_rx_buf, sizeof(dp->nl_rx_buf), 0);
		struct nlmsghdr *nlh;
		unsigned int rem;
		bool need_slave_refresh = false;

		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (errno == ENOBUFS) {
				/* Kernel netlink socket ring overflowed: resync slaves and continue */
				if (net) {
					(void)zmeshd_net_refresh_slaves(net);
					zmeshd_datapath_sync_bridge_ports(dp, net);
				}
				continue;
			}
			break;
		}
		if (n == 0)
			break;

		rem = (unsigned int)n;
		for (nlh = (struct nlmsghdr *)(void *)dp->nl_rx_buf;
		     NLMSG_OK(nlh, rem);
		     nlh = NLMSG_NEXT(nlh, rem)) {
			if (nlh->nlmsg_type == NLMSG_DONE || nlh->nlmsg_type == NLMSG_ERROR)
				break;

			if (nlh->nlmsg_type == RTM_NEWLINK || nlh->nlmsg_type == RTM_DELLINK) {
				need_slave_refresh = true;
				continue;
			}

			if (nlh->nlmsg_type == RTM_NEWNEIGH &&
			    nlh->nlmsg_len >= NLMSG_LENGTH(sizeof(struct ndmsg))) {
				const struct ndmsg *nd = (const struct ndmsg *)NLMSG_DATA(nlh);
				const struct rtattr *rta;
				int rta_len;
				const uint8_t *lladdr = NULL;
				uint32_t master_idx = 0U;

				if (nd->ndm_family != AF_BRIDGE || nd->ndm_ifindex <= 0)
					continue;
				rta = (const struct rtattr *)((const uint8_t *)nd +
							      NLMSG_ALIGN(sizeof(*nd)));
				rta_len = (int)nlh->nlmsg_len -
					  (int)NLMSG_SPACE(sizeof(*nd));
				for (; rta_len > 0 && RTA_OK(rta, rta_len);
				     rta = RTA_NEXT(rta, rta_len)) {
					if (rta->rta_type == NDA_LLADDR &&
					    RTA_PAYLOAD(rta) >= 6U)
						lladdr = (const uint8_t *)RTA_DATA(rta);
					else if (rta->rta_type == NDA_MASTER &&
						 RTA_PAYLOAD(rta) >= 4U)
						memcpy(&master_idx, RTA_DATA(rta), 4U);
				}
				if (!lladdr)
					continue;
				if (master_idx > 0U && net && net->ifindex > 0 &&
				    (int)master_idx != net->ifindex)
					continue;
				(void)zmeshd_datapath_handle_fdb_learn(
					dp, net, lladdr, (uint32_t)nd->ndm_ifindex,
					NULL, nd->ndm_state, now_ms);
			}
		}

		if (need_slave_refresh && net) {
			(void)zmeshd_net_refresh_slaves(net);
			zmeshd_datapath_sync_bridge_ports(dp, net);
		}
	}
#else
	(void)dp;
	(void)net;
	(void)now_ms;
#endif
}
