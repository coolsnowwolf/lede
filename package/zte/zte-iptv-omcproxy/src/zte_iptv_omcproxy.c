// SPDX-License-Identifier: GPL-2.0-only
/*
 * zte-iptv-omcproxy: Lightweight pure-fw4 IGMPv1/v2/v3 & MLDv1/v2 Multicast Proxy
 *
 * Uses Linux kernel MRT_INIT (VIFF_USE_IFINDEX) / MRT6_INIT multicast forwarding
 * cache + kernel MCAST_JOIN_GROUP upstream proxy subscriptions + downstream
 * IGMPv2/v3 & MLDv2 querier with zero external library dependencies.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <ifaddrs.h>
#include <inttypes.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/icmp6.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#include <linux/mroute.h>
#include <linux/mroute6.h>

#define MAX_DOWNLINKS		8
#define MAX_GROUPS_V4		256
#define MAX_MFC_V4		512
#define MAX_GROUPS_V6		128
#define MAX_MFC_V6		256

/* The kernel holds an unresolved (source, group) entry for 10 s and reports it
 * once. A report that comes before the first join is kept that long.
 */
#define MAX_PENDING		32
#define PENDING_HOLD_SEC	11

#define IGMP_TYPE_QUERY		0x11
#define IGMP_TYPE_V1_REPORT	0x12
#define IGMP_TYPE_V2_REPORT	0x16
#define IGMP_TYPE_V2_LEAVE	0x17
#define IGMP_TYPE_V3_REPORT	0x22

#define IGMPV3_MODE_IS_INCLUDE		1
#define IGMPV3_MODE_IS_EXCLUDE		2
#define IGMPV3_CHANGE_TO_INCLUDE	3
#define IGMPV3_CHANGE_TO_EXCLUDE	4
#define IGMPV3_ALLOW_NEW_SOURCES	5
#define IGMPV3_BLOCK_OLD_SOURCES	6

#ifndef MLD_LISTENER_QUERY
#define MLD_LISTENER_QUERY	130
#endif
#ifndef MLD2_LISTENER_REPORT
#define MLD2_LISTENER_REPORT	143
#endif

struct downlink_iface {
	char name[IFNAMSIZ];
	int ifindex;
	vifi_t vif4;
	mifi_t mif6;
	struct in_addr addr4;
	struct in6_addr addr6_ll;
	bool has_addr6_ll;
};

struct group_v4 {
	bool used;
	struct in_addr grp;
	uint32_t down_mask;
	uint64_t expire_sec[MAX_DOWNLINKS];
	bool upstream_joined;
};

struct mfc_v4 {
	bool used;
	struct in_addr src;
	struct in_addr grp;
	uint64_t last_active_sec;
	unsigned long last_pkts;
};

struct group_v6 {
	bool used;
	struct in6_addr grp;
	uint32_t down_mask;
	uint64_t expire_sec[MAX_DOWNLINKS];
	bool upstream_joined;
};

struct mfc_v6 {
	bool used;
	struct in6_addr src;
	struct in6_addr grp;
	uint64_t last_active_sec;
	unsigned long last_pkts;
};

struct pending_v4 {
	struct in_addr src;
	struct in_addr grp;
	uint64_t expire_sec; /* 0 = free */
};

struct pending_v6 {
	struct in6_addr src;
	struct in6_addr grp;
	uint64_t expire_sec; /* 0 = free */
};

struct omc_ctx {
	char up_name[IFNAMSIZ];
	int up_ifindex;
	char igmp_up_name[IFNAMSIZ];
	int igmp_up_ifindex;
	vifi_t up_vif4;
	mifi_t up_mif6;

	struct downlink_iface downs[MAX_DOWNLINKS];
	int num_downs;

	bool quickleave;
	bool force_igmpv2;
	int query_interval;
	int robustness;
	int ipv6_min_scope; /* 0 = disabled, 0x05 = site, 0x08 = org, 0x0e = global */
	const char *status_path;

	int ep_fd;
	int tmr_fd;
	int igmp_fd;
	int up_sub4_fd;
	int mld_fd;
	int up_sub6_fd;

	uint64_t start_mono;
	uint64_t next_query_sec;
	int startup_queries_left;

	struct group_v4 groups4[MAX_GROUPS_V4];
	struct mfc_v4 mfcs4[MAX_MFC_V4];
	struct group_v6 groups6[MAX_GROUPS_V6];
	struct mfc_v6 mfcs6[MAX_MFC_V6];
	struct pending_v4 pending4[MAX_PENDING];
	struct pending_v6 pending6[MAX_PENDING];
};

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig)
{
	(void)sig;
	g_stop = 1;
}

static uint64_t mono_sec(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec;
}

static uint16_t inet_cksum(const void *data, size_t len)
{
	const uint8_t *p = (const uint8_t *)data;
	uint32_t sum = 0;

	while (len > 1) {
		sum += ((uint32_t)p[0] << 8) | p[1];
		p += 2;
		len -= 2;
	}
	if (len == 1)
		sum += ((uint32_t)p[0] << 8);
	while (sum >> 16)
		sum = (sum & 0xffffU) + (sum >> 16);
	return htons((uint16_t)(~sum & 0xffffU));
}

static bool is_proxyable_v4_group(struct in_addr grp)
{
	uint32_t h = ntohl(grp.s_addr);

	/* Must be 224.0.0.0/4, excluding 224.0.0.0/24 link-local and 239.255.255.250 SSDP */
	if ((h & 0xf0000000U) != 0xe0000000U)
		return false;
	if ((h & 0xffffff00U) == 0xe0000000U)
		return false;
	if (h == 0xeffffffaU) /* 239.255.255.250 SSDP */
		return false;
	return true;
}

static bool is_proxyable_v6_group(const struct in6_addr *grp, int min_scope)
{
	int scope;

	if (min_scope <= 0)
		return false;
	if (grp->s6_addr[0] != 0xffU)
		return false;
	scope = grp->s6_addr[1] & 0x0fU;
	if (scope < min_scope)
		return false;
	/* Skip SSDP v6 ff0x::c */
	if (grp->s6_addr[15] == 0x0cU) {
		bool mid_zero = true;
		for (int i = 2; i < 15; i++) {
			if (grp->s6_addr[i] != 0) {
				mid_zero = false;
				break;
			}
		}
		if (mid_zero)
			return false;
	}
	return true;
}

static void fetch_iface_ipv4(const char *ifname, struct in_addr *out)
{
	struct ifreq ifr;
	int fd;

	out->s_addr = 0;
	fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return;
	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
	if (ioctl(fd, SIOCGIFADDR, &ifr) == 0) {
		const struct sockaddr_in *sin = (const struct sockaddr_in *)&ifr.ifr_addr;
		*out = sin->sin_addr;
	}
	close(fd);
}

static int find_downlink_by_ifindex(const struct omc_ctx *ctx, int ifindex)
{
	for (int i = 0; i < ctx->num_downs; i++) {
		if (ctx->downs[i].ifindex == ifindex)
			return i;
	}
	return -1;
}

static uint64_t group_hold_time(const struct omc_ctx *ctx)
{
	uint64_t t = (uint64_t)ctx->robustness * (uint64_t)ctx->query_interval + 10ULL;
	return t < 30ULL ? 30ULL : t;
}

static void upstream_join_v4(struct omc_ctx *ctx, struct group_v4 *g, bool join)
{
	struct group_req gr;
	struct sockaddr_in *sin;

	if (ctx->up_sub4_fd < 0)
		return;
	if (join && g->upstream_joined)
		return;
	if (!join && !g->upstream_joined)
		return;

	memset(&gr, 0, sizeof(gr));
	gr.gr_interface = (uint32_t)ctx->igmp_up_ifindex;
	sin = (struct sockaddr_in *)&gr.gr_group;
	sin->sin_family = AF_INET;
	sin->sin_addr = g->grp;

	if (setsockopt(ctx->up_sub4_fd, IPPROTO_IP,
		       join ? MCAST_JOIN_GROUP : MCAST_LEAVE_GROUP,
		       &gr, sizeof(gr)) == 0) {
		g->upstream_joined = join;
	} else if (join && errno == EADDRINUSE) {
		g->upstream_joined = true;
	} else if (!join) {
		g->upstream_joined = false;
	} else {
		char gbuf[INET_ADDRSTRLEN];

		inet_ntop(AF_INET, &g->grp, gbuf, sizeof(gbuf));
		syslog(LOG_WARNING, "MCAST_JOIN_GROUP %s on %s failed: %s",
		       gbuf, ctx->igmp_up_name, strerror(errno));
	}
}

static void program_mfc_v4(struct omc_ctx *ctx, struct in_addr src,
			   struct in_addr grp, uint32_t down_mask, bool del)
{
	struct mfcctl mc;

	if (ctx->igmp_fd < 0)
		return;
	memset(&mc, 0, sizeof(mc));
	mc.mfcc_origin = src;
	mc.mfcc_mcastgrp = grp;
	mc.mfcc_parent = ctx->up_vif4;

	if (!del && down_mask != 0) {
		for (int i = 0; i < ctx->num_downs; i++) {
			if (down_mask & (1U << i))
				mc.mfcc_ttls[ctx->downs[i].vif4] = 1;
		}
		(void)setsockopt(ctx->igmp_fd, IPPROTO_IP, MRT_ADD_MFC, &mc, sizeof(mc));
	} else {
		(void)setsockopt(ctx->igmp_fd, IPPROTO_IP, MRT_DEL_MFC, &mc, sizeof(mc));
	}
}

static void sync_group_mfcs_v4(struct omc_ctx *ctx, struct group_v4 *g)
{
	for (int i = 0; i < MAX_MFC_V4; i++) {
		if (!ctx->mfcs4[i].used || ctx->mfcs4[i].grp.s_addr != g->grp.s_addr)
			continue;
		if (g->down_mask == 0) {
			program_mfc_v4(ctx, ctx->mfcs4[i].src, g->grp, 0, true);
			ctx->mfcs4[i].used = false;
		} else {
			program_mfc_v4(ctx, ctx->mfcs4[i].src, g->grp, g->down_mask, false);
		}
	}
}

static struct group_v4 *find_or_create_group_v4(struct omc_ctx *ctx,
						struct in_addr grp, bool create)
{
	int free_idx = -1;

	for (int i = 0; i < MAX_GROUPS_V4; i++) {
		if (ctx->groups4[i].used) {
			if (ctx->groups4[i].grp.s_addr == grp.s_addr)
				return &ctx->groups4[i];
		} else if (free_idx < 0) {
			free_idx = i;
		}
	}
	if (!create || free_idx < 0)
		return NULL;

	memset(&ctx->groups4[free_idx], 0, sizeof(ctx->groups4[free_idx]));
	ctx->groups4[free_idx].used = true;
	ctx->groups4[free_idx].grp = grp;
	return &ctx->groups4[free_idx];
}

static void send_igmp_query(struct omc_ctx *ctx, int dl_idx, struct in_addr grp,
			    uint8_t max_resp_code)
{
	struct downlink_iface *dl = &ctx->downs[dl_idx];
	uint8_t pkt[12];
	struct sockaddr_in dst;

	if (ctx->igmp_fd < 0)
		return;

	memset(pkt, 0, sizeof(pkt));
	pkt[0] = IGMP_TYPE_QUERY;
	pkt[1] = max_resp_code;
	memcpy(&pkt[4], &grp.s_addr, 4);

	size_t qlen = 8;
	if (!ctx->force_igmpv2) {
		/* IGMPv3 12-byte query (QRV + QQIC, 0 sources) */
		uint8_t qrv = (uint8_t)(ctx->robustness > 7 ? 7 : ctx->robustness);
		uint8_t qqic = (uint8_t)(ctx->query_interval > 127 ? 125 : ctx->query_interval);
		pkt[8] = qrv;
		pkt[9] = qqic;
		qlen = 12;
	}
	uint16_t csum = inet_cksum(pkt, qlen);
	memcpy(&pkt[2], &csum, 2);

	struct ip_mreqn mreq;
	memset(&mreq, 0, sizeof(mreq));
	mreq.imr_ifindex = dl->ifindex;
	mreq.imr_address = dl->addr4;
	(void)setsockopt(ctx->igmp_fd, IPPROTO_IP, IP_MULTICAST_IF, &mreq, sizeof(mreq));

	memset(&dst, 0, sizeof(dst));
	dst.sin_family = AF_INET;
	dst.sin_addr.s_addr = grp.s_addr ? grp.s_addr : htonl(0xe0000001U); /* 224.0.0.1 */
	(void)sendto(ctx->igmp_fd, pkt, qlen, 0, (struct sockaddr *)&dst, sizeof(dst));
}

static void add_mfc_v4(struct omc_ctx *ctx, struct in_addr src,
		       struct in_addr grp, uint32_t down_mask)
{
	int slot = -1;

	for (int i = 0; i < MAX_MFC_V4; i++) {
		if (ctx->mfcs4[i].used) {
			if (ctx->mfcs4[i].src.s_addr == src.s_addr &&
			    ctx->mfcs4[i].grp.s_addr == grp.s_addr) {
				slot = i;
				break;
			}
		} else if (slot < 0) {
			slot = i;
		}
	}
	if (slot < 0)
		return;

	ctx->mfcs4[slot].used = true;
	ctx->mfcs4[slot].src = src;
	ctx->mfcs4[slot].grp = grp;
	ctx->mfcs4[slot].last_active_sec = mono_sec();
	ctx->mfcs4[slot].last_pkts = 0;
	program_mfc_v4(ctx, src, grp, down_mask, false);
}

/* No client yet: keep the source, as the kernel will not report it again */
static void remember_pending_v4(struct omc_ctx *ctx, struct in_addr src,
				struct in_addr grp)
{
	int slot = 0;

	for (int i = 0; i < MAX_PENDING; i++) {
		if (ctx->pending4[i].src.s_addr == src.s_addr &&
		    ctx->pending4[i].grp.s_addr == grp.s_addr) {
			slot = i;
			break;
		}
		if (ctx->pending4[i].expire_sec < ctx->pending4[slot].expire_sec)
			slot = i;
	}
	ctx->pending4[slot].src = src;
	ctx->pending4[slot].grp = grp;
	ctx->pending4[slot].expire_sec = mono_sec() + PENDING_HOLD_SEC;
}

static void resolve_pending_v4(struct omc_ctx *ctx, const struct group_v4 *g)
{
	uint64_t now = mono_sec();

	for (int i = 0; i < MAX_PENDING; i++) {
		if (!ctx->pending4[i].expire_sec ||
		    ctx->pending4[i].grp.s_addr != g->grp.s_addr)
			continue;
		if (now <= ctx->pending4[i].expire_sec)
			add_mfc_v4(ctx, ctx->pending4[i].src, g->grp, g->down_mask);
		ctx->pending4[i].expire_sec = 0;
	}
}

static void handle_downlink_join_v4(struct omc_ctx *ctx, int dl_idx, struct in_addr grp)
{
	struct group_v4 *g;
	uint32_t old_mask;

	if (!is_proxyable_v4_group(grp))
		return;
	g = find_or_create_group_v4(ctx, grp, true);
	if (!g)
		return;

	old_mask = g->down_mask;
	g->down_mask |= (1U << dl_idx);
	g->expire_sec[dl_idx] = mono_sec() + group_hold_time(ctx);

	if (!g->upstream_joined)
		upstream_join_v4(ctx, g, true);
	if (g->down_mask != old_mask) {
		sync_group_mfcs_v4(ctx, g);
		resolve_pending_v4(ctx, g);
	}
}

static void handle_downlink_leave_v4(struct omc_ctx *ctx, int dl_idx, struct in_addr grp)
{
	struct group_v4 *g = find_or_create_group_v4(ctx, grp, false);

	if (!g || !(g->down_mask & (1U << dl_idx)))
		return;

	if (ctx->quickleave) {
		g->down_mask &= ~(1U << dl_idx);
		g->expire_sec[dl_idx] = 0;
		sync_group_mfcs_v4(ctx, g);
		if (g->down_mask == 0) {
			upstream_join_v4(ctx, g, false);
			g->used = false;
		}
	} else {
		/* Group-specific query + short last-member timer (3s) */
		uint64_t short_exp = mono_sec() + 3ULL;
		if (g->expire_sec[dl_idx] > short_exp)
			g->expire_sec[dl_idx] = short_exp;
		send_igmp_query(ctx, dl_idx, grp, 10); /* 1.0s max resp */
	}
}

static void handle_nocache_v4(struct omc_ctx *ctx, const struct igmpmsg *im)
{
	struct group_v4 *g;

	if (im->im_vif != ctx->up_vif4)
		return;
	if (!is_proxyable_v4_group(im->im_dst))
		return;

	g = find_or_create_group_v4(ctx, im->im_dst, false);
	if (!g || g->down_mask == 0) {
		remember_pending_v4(ctx, im->im_src, im->im_dst);
		return;
	}
	add_mfc_v4(ctx, im->im_src, im->im_dst, g->down_mask);
}

static void process_igmp_packet(struct omc_ctx *ctx, const uint8_t *buf,
				size_t len, int rx_ifindex)
{
	if (len < sizeof(struct iphdr))
		return;

	const struct iphdr *iph = (const struct iphdr *)buf;
	if (iph->protocol == 0) {
		/* Kernel ipmr upcall */
		if (len >= sizeof(struct igmpmsg)) {
			const struct igmpmsg *im = (const struct igmpmsg *)buf;
			if (im->im_msgtype == IGMPMSG_NOCACHE)
				handle_nocache_v4(ctx, im);
		}
		return;
	}
	if (iph->protocol != IPPROTO_IGMP)
		return;

	int dl_idx = find_downlink_by_ifindex(ctx, rx_ifindex);
	if (dl_idx < 0)
		return;

	size_t ihl = (size_t)iph->ihl * 4U;
	if (ihl < 20U || len < ihl + 8U)
		return;

	const uint8_t *igmp = buf + ihl;
	size_t ilen = len - ihl;
	uint8_t type = igmp[0];

	if (type == IGMP_TYPE_V1_REPORT || type == IGMP_TYPE_V2_REPORT) {
		struct in_addr grp;
		memcpy(&grp.s_addr, &igmp[4], 4);
		handle_downlink_join_v4(ctx, dl_idx, grp);
	} else if (type == IGMP_TYPE_V2_LEAVE) {
		struct in_addr grp;
		memcpy(&grp.s_addr, &igmp[4], 4);
		handle_downlink_leave_v4(ctx, dl_idx, grp);
	} else if (type == IGMP_TYPE_V3_REPORT && ilen >= 8U) {
		uint16_t nrec = ((uint16_t)igmp[6] << 8) | igmp[7];
		size_t off = 8U;
		for (uint16_t r = 0; r < nrec && off + 8U <= ilen; r++) {
			uint8_t rtype = igmp[off];
			uint8_t aux_words = igmp[off + 1];
			uint16_t nsrc = ((uint16_t)igmp[off + 2] << 8) | igmp[off + 3];
			struct in_addr grp;
			memcpy(&grp.s_addr, &igmp[off + 4], 4);

			size_t rec_len = 8U + (size_t)nsrc * 4U + (size_t)aux_words * 4U;
			if (off + rec_len > ilen)
				break;

			if ((rtype == IGMPV3_MODE_IS_INCLUDE ||
			     rtype == IGMPV3_CHANGE_TO_INCLUDE) && nsrc == 0) {
				handle_downlink_leave_v4(ctx, dl_idx, grp);
			} else if (rtype == IGMPV3_BLOCK_OLD_SOURCES && nsrc > 0) {
				/* Keep group alive unless explicit TO_IN({}) arrives */
			} else {
				handle_downlink_join_v4(ctx, dl_idx, grp);
			}
			off += rec_len;
		}
	}
}

static struct cmsghdr *safe_cmsg_nxthdr(struct msghdr *msg, struct cmsghdr *cmsg)
{
	unsigned char *end = (unsigned char *)msg->msg_control + msg->msg_controllen;
	unsigned char *nxt = (unsigned char *)cmsg + CMSG_ALIGN(cmsg->cmsg_len);
	if (cmsg->cmsg_len < sizeof(struct cmsghdr))
		return NULL;
	if (nxt + sizeof(struct cmsghdr) > end)
		return NULL;
	struct cmsghdr *nh = (struct cmsghdr *)nxt;
	if (nxt + CMSG_ALIGN(nh->cmsg_len) > end)
		return NULL;
	return nh;
}

static void on_igmp_readable(struct omc_ctx *ctx)
{
	uint8_t buf[2048];
	uint8_t cbuf[128];

	for (;;) {
		struct iovec iov = { .iov_base = buf, .iov_len = sizeof(buf) };
		struct msghdr msg = {
			.msg_iov = &iov,
			.msg_iovlen = 1,
			.msg_control = cbuf,
			.msg_controllen = sizeof(cbuf),
		};
		ssize_t n = recvmsg(ctx->igmp_fd, &msg, MSG_DONTWAIT);
		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
				break;
			break;
		}
		int rx_ifindex = 0;
		for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm; cm = safe_cmsg_nxthdr(&msg, cm)) {
			if (cm->cmsg_level == IPPROTO_IP && cm->cmsg_type == IP_PKTINFO) {
				const struct in_pktinfo *pi = (const struct in_pktinfo *)CMSG_DATA(cm);
				rx_ifindex = pi->ipi_ifindex;
			}
		}
		process_igmp_packet(ctx, buf, (size_t)n, rx_ifindex);
	}
}

/* ==================== IPv6 MLDv1/v2 Support ==================== */

static void upstream_join_v6(struct omc_ctx *ctx, struct group_v6 *g, bool join)
{
	struct ipv6_mreq mr;

	if (ctx->up_sub6_fd < 0)
		return;
	if (join && g->upstream_joined)
		return;
	if (!join && !g->upstream_joined)
		return;

	memset(&mr, 0, sizeof(mr));
	mr.ipv6mr_multiaddr = g->grp;
	mr.ipv6mr_interface = (unsigned int)ctx->igmp_up_ifindex;
	if (setsockopt(ctx->up_sub6_fd, IPPROTO_IPV6,
		       join ? IPV6_ADD_MEMBERSHIP : IPV6_DROP_MEMBERSHIP,
		       &mr, sizeof(mr)) == 0) {
		g->upstream_joined = join;
	} else if (join && errno == EADDRINUSE) {
		g->upstream_joined = true;
	} else if (!join) {
		g->upstream_joined = false;
	} else {
		char gbuf[INET6_ADDRSTRLEN];

		inet_ntop(AF_INET6, &g->grp, gbuf, sizeof(gbuf));
		syslog(LOG_WARNING, "IPV6_ADD_MEMBERSHIP %s on %s failed: %s",
		       gbuf, ctx->igmp_up_name, strerror(errno));
	}
}

static void program_mfc_v6(struct omc_ctx *ctx, const struct in6_addr *src,
			   const struct in6_addr *grp, uint32_t down_mask, bool del)
{
	struct mf6cctl mc;

	if (ctx->mld_fd < 0)
		return;
	memset(&mc, 0, sizeof(mc));
	mc.mf6cc_origin.sin6_family = AF_INET6;
	mc.mf6cc_origin.sin6_addr = *src;
	mc.mf6cc_mcastgrp.sin6_family = AF_INET6;
	mc.mf6cc_mcastgrp.sin6_addr = *grp;
	mc.mf6cc_parent = ctx->up_mif6;

	if (!del && down_mask != 0) {
		for (int i = 0; i < ctx->num_downs; i++) {
			if (down_mask & (1U << i))
				IF_SET(ctx->downs[i].mif6, &mc.mf6cc_ifset);
		}
		(void)setsockopt(ctx->mld_fd, IPPROTO_IPV6, MRT6_ADD_MFC, &mc, sizeof(mc));
	} else {
		(void)setsockopt(ctx->mld_fd, IPPROTO_IPV6, MRT6_DEL_MFC, &mc, sizeof(mc));
	}
}

static void sync_group_mfcs_v6(struct omc_ctx *ctx, struct group_v6 *g)
{
	for (int i = 0; i < MAX_MFC_V6; i++) {
		if (!ctx->mfcs6[i].used ||
		    memcmp(&ctx->mfcs6[i].grp, &g->grp, sizeof(g->grp)) != 0)
			continue;
		if (g->down_mask == 0) {
			program_mfc_v6(ctx, &ctx->mfcs6[i].src, &g->grp, 0, true);
			ctx->mfcs6[i].used = false;
		} else {
			program_mfc_v6(ctx, &ctx->mfcs6[i].src, &g->grp, g->down_mask, false);
		}
	}
}

static struct group_v6 *find_or_create_group_v6(struct omc_ctx *ctx,
						const struct in6_addr *grp, bool create)
{
	int free_idx = -1;

	for (int i = 0; i < MAX_GROUPS_V6; i++) {
		if (ctx->groups6[i].used) {
			if (memcmp(&ctx->groups6[i].grp, grp, sizeof(*grp)) == 0)
				return &ctx->groups6[i];
		} else if (free_idx < 0) {
			free_idx = i;
		}
	}
	if (!create || free_idx < 0)
		return NULL;

	memset(&ctx->groups6[free_idx], 0, sizeof(ctx->groups6[free_idx]));
	ctx->groups6[free_idx].used = true;
	ctx->groups6[free_idx].grp = *grp;
	return &ctx->groups6[free_idx];
}

static void fetch_iface_ipv6_ll(const char *ifname, struct in6_addr *out, bool *has_out)
{
	struct ifaddrs *ifa = NULL;

	memset(out, 0, sizeof(*out));
	*has_out = false;
	if (!ifname || !*ifname || getifaddrs(&ifa) < 0)
		return;

	for (struct ifaddrs *p = ifa; p != NULL; p = p->ifa_next) {
		if (!p->ifa_name || !p->ifa_addr ||
		    p->ifa_addr->sa_family != AF_INET6 ||
		    strcmp(p->ifa_name, ifname) != 0)
			continue;
		const struct sockaddr_in6 *sa6 = (const struct sockaddr_in6 *)p->ifa_addr;
		if (IN6_IS_ADDR_LINKLOCAL(&sa6->sin6_addr)) {
			*out = sa6->sin6_addr;
			*has_out = true;
			break;
		}
	}
	freeifaddrs(ifa);
}

static uint8_t encode_qqic(int qi)
{
	if (qi < 1)
		return 1;
	if (qi < 128)
		return (uint8_t)qi;
	if (qi >= 31744)
		return 0xffU;
	unsigned int exp = 0;
	unsigned int val = (unsigned int)qi >> 3;
	while (val >= 32U && exp < 7U) {
		val >>= 1;
		exp++;
	}
	return (uint8_t)(0x80U | (exp << 4) | (val & 0x0fU));
}

static void send_mld_query(struct omc_ctx *ctx, int dl_idx,
			   const struct in6_addr *grp, uint16_t max_resp_ms)
{
	if (ctx->mld_fd < 0 || dl_idx < 0 || dl_idx >= ctx->num_downs)
		return;
	struct downlink_iface *dl = &ctx->downs[dl_idx];
	if (!dl->has_addr6_ll || dl->ifindex <= 0)
		return;
	if (max_resp_ms >= 32768U)
		max_resp_ms = 32767U;

	/* RFC 3810 MLDv2 Listener Query (28 bytes, kernel computes ICMPv6 checksum) */
	uint8_t pkt[28];
	memset(pkt, 0, sizeof(pkt));
	pkt[0] = MLD_LISTENER_QUERY;
	pkt[1] = 0;
	pkt[4] = (uint8_t)(max_resp_ms >> 8);
	pkt[5] = (uint8_t)(max_resp_ms & 0xffU);
	memcpy(&pkt[8], grp, 16);
	int qrv = ctx->robustness;
	if (qrv < 1)
		qrv = 2;
	else if (qrv > 7)
		qrv = 7;
	pkt[24] = (uint8_t)qrv;
	pkt[25] = encode_qqic(ctx->query_interval);

	struct sockaddr_in6 dst;
	memset(&dst, 0, sizeof(dst));
	dst.sin6_family = AF_INET6;
	dst.sin6_scope_id = (uint32_t)dl->ifindex;
	if (IN6_IS_ADDR_UNSPECIFIED(grp))
		inet_pton(AF_INET6, "ff02::1", &dst.sin6_addr);
	else
		dst.sin6_addr = *grp;

	struct iovec iov = {
		.iov_base = pkt,
		.iov_len = sizeof(pkt),
	};
	union {
		struct cmsghdr hdr;
		uint8_t buf[CMSG_SPACE(sizeof(struct in6_pktinfo))];
	} cmsg_u;
	memset(&cmsg_u, 0, sizeof(cmsg_u));

	struct msghdr msg;
	memset(&msg, 0, sizeof(msg));
	msg.msg_name = &dst;
	msg.msg_namelen = sizeof(dst);
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = cmsg_u.buf;
	msg.msg_controllen = sizeof(cmsg_u.buf);

	struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
	cm->cmsg_level = IPPROTO_IPV6;
	cm->cmsg_type = IPV6_PKTINFO;
	cm->cmsg_len = CMSG_LEN(sizeof(struct in6_pktinfo));
	struct in6_pktinfo pi;
	memset(&pi, 0, sizeof(pi));
	pi.ipi6_ifindex = (unsigned int)dl->ifindex;
	pi.ipi6_addr = dl->addr6_ll;
	memcpy(CMSG_DATA(cm), &pi, sizeof(pi));

	(void)sendmsg(ctx->mld_fd, &msg, MSG_DONTWAIT);
}

static void add_mfc_v6(struct omc_ctx *ctx, const struct in6_addr *src,
		       const struct in6_addr *grp, uint32_t down_mask)
{
	int slot = -1;

	for (int i = 0; i < MAX_MFC_V6; i++) {
		if (ctx->mfcs6[i].used) {
			if (memcmp(&ctx->mfcs6[i].src, src, sizeof(*src)) == 0 &&
			    memcmp(&ctx->mfcs6[i].grp, grp, sizeof(*grp)) == 0) {
				slot = i;
				break;
			}
		} else if (slot < 0) {
			slot = i;
		}
	}
	if (slot < 0)
		return;

	ctx->mfcs6[slot].used = true;
	ctx->mfcs6[slot].src = *src;
	ctx->mfcs6[slot].grp = *grp;
	ctx->mfcs6[slot].last_active_sec = mono_sec();
	program_mfc_v6(ctx, src, grp, down_mask, false);
}

static void remember_pending_v6(struct omc_ctx *ctx, const struct in6_addr *src,
				const struct in6_addr *grp)
{
	int slot = 0;

	for (int i = 0; i < MAX_PENDING; i++) {
		if (memcmp(&ctx->pending6[i].src, src, sizeof(*src)) == 0 &&
		    memcmp(&ctx->pending6[i].grp, grp, sizeof(*grp)) == 0) {
			slot = i;
			break;
		}
		if (ctx->pending6[i].expire_sec < ctx->pending6[slot].expire_sec)
			slot = i;
	}
	ctx->pending6[slot].src = *src;
	ctx->pending6[slot].grp = *grp;
	ctx->pending6[slot].expire_sec = mono_sec() + PENDING_HOLD_SEC;
}

static void resolve_pending_v6(struct omc_ctx *ctx, const struct group_v6 *g)
{
	uint64_t now = mono_sec();

	for (int i = 0; i < MAX_PENDING; i++) {
		if (!ctx->pending6[i].expire_sec ||
		    memcmp(&ctx->pending6[i].grp, &g->grp, sizeof(g->grp)) != 0)
			continue;
		if (now <= ctx->pending6[i].expire_sec)
			add_mfc_v6(ctx, &ctx->pending6[i].src, &g->grp, g->down_mask);
		ctx->pending6[i].expire_sec = 0;
	}
}

static void handle_downlink_join_v6(struct omc_ctx *ctx, int dl_idx,
				    const struct in6_addr *grp)
{
	if (!is_proxyable_v6_group(grp, ctx->ipv6_min_scope))
		return;
	struct group_v6 *g = find_or_create_group_v6(ctx, grp, true);
	if (!g)
		return;
	uint32_t old_mask = g->down_mask;
	g->down_mask |= (1U << dl_idx);
	g->expire_sec[dl_idx] = mono_sec() + group_hold_time(ctx);
	if (!g->upstream_joined)
		upstream_join_v6(ctx, g, true);
	if (g->down_mask != old_mask) {
		sync_group_mfcs_v6(ctx, g);
		resolve_pending_v6(ctx, g);
	}
}

static void handle_downlink_leave_v6(struct omc_ctx *ctx, int dl_idx,
				     const struct in6_addr *grp)
{
	struct group_v6 *g = find_or_create_group_v6(ctx, grp, false);
	if (!g || !(g->down_mask & (1U << dl_idx)))
		return;
	if (ctx->quickleave) {
		g->down_mask &= ~(1U << dl_idx);
		g->expire_sec[dl_idx] = 0;
		sync_group_mfcs_v6(ctx, g);
		if (g->down_mask == 0) {
			upstream_join_v6(ctx, g, false);
			g->used = false;
		}
	} else {
		uint64_t short_exp = mono_sec() + 3ULL;
		if (g->expire_sec[dl_idx] > short_exp)
			g->expire_sec[dl_idx] = short_exp;
		if (!ctx->downs[dl_idx].has_addr6_ll)
			fetch_iface_ipv6_ll(ctx->downs[dl_idx].name,
					    &ctx->downs[dl_idx].addr6_ll,
					    &ctx->downs[dl_idx].has_addr6_ll);
		send_mld_query(ctx, dl_idx, grp, 1000); /* 1.0s MASQ */
	}
}

static void on_mld_readable(struct omc_ctx *ctx)
{
	uint8_t buf[2048];
	uint8_t cbuf[128];

	if (ctx->mld_fd < 0)
		return;

	for (;;) {
		struct iovec iov = { .iov_base = buf, .iov_len = sizeof(buf) };
		struct msghdr msg = {
			.msg_iov = &iov,
			.msg_iovlen = 1,
			.msg_control = cbuf,
			.msg_controllen = sizeof(cbuf),
		};
		ssize_t n = recvmsg(ctx->mld_fd, &msg, MSG_DONTWAIT);
		if (n < 0)
			break;

		if ((size_t)n >= sizeof(struct mrt6msg) && buf[0] == 0) {
			const struct mrt6msg *m6 = (const struct mrt6msg *)buf;
			if (m6->im6_msgtype == MRT6MSG_NOCACHE && m6->im6_mif == ctx->up_mif6) {
				struct group_v6 *g = find_or_create_group_v6(ctx, &m6->im6_dst, false);
				if (g && g->down_mask != 0)
					add_mfc_v6(ctx, &m6->im6_src, &m6->im6_dst, g->down_mask);
				else if (is_proxyable_v6_group(&m6->im6_dst, ctx->ipv6_min_scope))
					remember_pending_v6(ctx, &m6->im6_src, &m6->im6_dst);
			}
			continue;
		}

		int rx_ifindex = 0;
		for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm; cm = safe_cmsg_nxthdr(&msg, cm)) {
			if (cm->cmsg_level == IPPROTO_IPV6 && cm->cmsg_type == IPV6_PKTINFO) {
				const struct in6_pktinfo *pi = (const struct in6_pktinfo *)CMSG_DATA(cm);
				rx_ifindex = (int)pi->ipi6_ifindex;
			}
		}
		int dl_idx = find_downlink_by_ifindex(ctx, rx_ifindex);
		if (dl_idx < 0 || n < 24)
			continue;

		uint8_t type = buf[0];
		if (type == MLD_LISTENER_REPORT) {
			struct in6_addr grp;
			memcpy(&grp, &buf[8], 16);
			handle_downlink_join_v6(ctx, dl_idx, &grp);
		} else if (type == MLD_LISTENER_REDUCTION) {
			struct in6_addr grp;
			memcpy(&grp, &buf[8], 16);
			handle_downlink_leave_v6(ctx, dl_idx, &grp);
		} else if (type == MLD2_LISTENER_REPORT && n >= 28) {
			uint16_t nrec = ((uint16_t)buf[6] << 8) | buf[7];
			size_t off = 8U;
			for (uint16_t r = 0; r < nrec && off + 20U <= (size_t)n; r++) {
				uint8_t rtype = buf[off];
				uint8_t aux_words = buf[off + 1];
				uint16_t nsrc = ((uint16_t)buf[off + 2] << 8) | buf[off + 3];
				struct in6_addr grp;
				memcpy(&grp, &buf[off + 4], 16);
				size_t rlen = 20U + (size_t)nsrc * 16U + (size_t)aux_words * 4U;
				if (off + rlen > (size_t)n)
					break;
				if ((rtype == IGMPV3_MODE_IS_INCLUDE ||
				     rtype == IGMPV3_CHANGE_TO_INCLUDE) && nsrc == 0)
					handle_downlink_leave_v6(ctx, dl_idx, &grp);
				else
					handle_downlink_join_v6(ctx, dl_idx, &grp);
				off += rlen;
			}
		}
	}
}

static void write_status_json(struct omc_ctx *ctx)
{
	char tmp_path[256];
	FILE *fp;
	uint64_t now = mono_sec();
	int active_grp = 0, active_mfc = 0;
	unsigned long total_pkts = 0, total_bytes = 0;

	if (!ctx->status_path || !*ctx->status_path)
		return;
	snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", ctx->status_path);
	fp = fopen(tmp_path, "w");
	if (!fp)
		return;

	for (int i = 0; i < MAX_GROUPS_V4; i++)
		if (ctx->groups4[i].used && ctx->groups4[i].down_mask != 0)
			active_grp++;
	for (int i = 0; i < MAX_GROUPS_V6; i++)
		if (ctx->groups6[i].used && ctx->groups6[i].down_mask != 0)
			active_grp++;

	fprintf(fp, "{\"running\":true,\"pid\":%d,\"uptime\":%" PRIu64 ",\"uplink\":\"%s\",\"igmp_uplink\":\"%s\",\"downlinks\":[",
		(int)getpid(), now - ctx->start_mono, ctx->up_name, ctx->igmp_up_name);
	for (int i = 0; i < ctx->num_downs; i++)
		fprintf(fp, "%s\"%s\"", i > 0 ? "," : "", ctx->downs[i].name);
	fprintf(fp, "],\"igmp_version\":%d,\"quickleave\":%s,\"ipv6_enabled\":%s,\"groups\":[",
		ctx->force_igmpv2 ? 2 : 3,
		ctx->quickleave ? "true" : "false",
		ctx->ipv6_min_scope > 0 ? "true" : "false");

	int first = 1;
	for (int i = 0; i < MAX_GROUPS_V4; i++) {
		if (!ctx->groups4[i].used || ctx->groups4[i].down_mask == 0)
			continue;
		char gbuf[INET_ADDRSTRLEN];
		inet_ntop(AF_INET, &ctx->groups4[i].grp, gbuf, sizeof(gbuf));
		fprintf(fp, "%s{\"family\":\"ipv4\",\"group\":\"%s\",\"downlinks\":[",
			first ? "" : ",", gbuf);
		first = 0;
		int df = 1;
		for (int d = 0; d < ctx->num_downs; d++) {
			if (ctx->groups4[i].down_mask & (1U << d)) {
				fprintf(fp, "%s\"%s\"", df ? "" : ",", ctx->downs[d].name);
				df = 0;
			}
		}
		fprintf(fp, "]}");
	}
	for (int i = 0; i < MAX_GROUPS_V6; i++) {
		if (!ctx->groups6[i].used || ctx->groups6[i].down_mask == 0)
			continue;
		char gbuf[INET6_ADDRSTRLEN];
		inet_ntop(AF_INET6, &ctx->groups6[i].grp, gbuf, sizeof(gbuf));
		fprintf(fp, "%s{\"family\":\"ipv6\",\"group\":\"%s\",\"downlinks\":[",
			first ? "" : ",", gbuf);
		first = 0;
		int df = 1;
		for (int d = 0; d < ctx->num_downs; d++) {
			if (ctx->groups6[i].down_mask & (1U << d)) {
				fprintf(fp, "%s\"%s\"", df ? "" : ",", ctx->downs[d].name);
				df = 0;
			}
		}
		fprintf(fp, "]}");
	}

	fprintf(fp, "],\"routes\":[");
	first = 1;
	for (int i = 0; i < MAX_MFC_V4; i++) {
		if (!ctx->mfcs4[i].used)
			continue;
		struct sioc_sg_req req;
		memset(&req, 0, sizeof(req));
		req.src = ctx->mfcs4[i].src;
		req.grp = ctx->mfcs4[i].grp;
		unsigned long pkts = 0, bytes = 0;
		if (ctx->igmp_fd >= 0 && ioctl(ctx->igmp_fd, SIOCGETSGCNT, &req) == 0) {
			pkts = req.pktcnt;
			bytes = req.bytecnt;
			if (pkts > ctx->mfcs4[i].last_pkts) {
				ctx->mfcs4[i].last_pkts = pkts;
				ctx->mfcs4[i].last_active_sec = now;
			}
		}
		total_pkts += pkts;
		total_bytes += bytes;
		active_mfc++;

		char sbuf[INET_ADDRSTRLEN], gbuf[INET_ADDRSTRLEN];
		inet_ntop(AF_INET, &ctx->mfcs4[i].src, sbuf, sizeof(sbuf));
		inet_ntop(AF_INET, &ctx->mfcs4[i].grp, gbuf, sizeof(gbuf));
		fprintf(fp, "%s{\"family\":\"ipv4\",\"source\":\"%s\",\"group\":\"%s\",\"packets\":%lu,\"bytes\":%lu}",
			first ? "" : ",", sbuf, gbuf, pkts, bytes);
		first = 0;
	}
	fprintf(fp, "],\"active_groups\":%d,\"active_routes\":%d,\"total_packets\":%lu,\"total_bytes\":%lu}\n",
		active_grp, active_mfc, total_pkts, total_bytes);
	fclose(fp);
	(void)rename(tmp_path, ctx->status_path);
}

static void on_periodic_tick(struct omc_ctx *ctx)
{
	uint64_t expirations = 0;
	if (read(ctx->tmr_fd, &expirations, sizeof(expirations)) < 0)
		return;

	uint64_t now = mono_sec();

	/* 1. Periodic IGMP & MLD General Queries on downlinks */
	if (now >= ctx->next_query_sec) {
		struct in_addr zero_grp = { .s_addr = 0 };
		for (int d = 0; d < ctx->num_downs; d++) {
			fetch_iface_ipv4(ctx->downs[d].name, &ctx->downs[d].addr4);
			send_igmp_query(ctx, d, zero_grp, 100); /* 10.0s max resp */
			if (ctx->mld_fd >= 0) {
				fetch_iface_ipv6_ll(ctx->downs[d].name,
						    &ctx->downs[d].addr6_ll,
						    &ctx->downs[d].has_addr6_ll);
				send_mld_query(ctx, d, &in6addr_any, 10000); /* 10.0s max resp */
			}
		}
		if (ctx->startup_queries_left > 0) {
			ctx->startup_queries_left--;
			ctx->next_query_sec = now + 5ULL;
		} else {
			ctx->next_query_sec = now + (uint64_t)ctx->query_interval;
		}
	}

	/* 2. Expire stale IPv4 group memberships & idle MFC entries */
	for (int i = 0; i < MAX_GROUPS_V4; i++) {
		struct group_v4 *g = &ctx->groups4[i];
		if (!g->used)
			continue;
		uint32_t old_mask = g->down_mask;
		for (int d = 0; d < ctx->num_downs; d++) {
			if ((g->down_mask & (1U << d)) && now >= g->expire_sec[d])
				g->down_mask &= ~(1U << d);
		}
		if (g->down_mask != old_mask) {
			sync_group_mfcs_v4(ctx, g);
			if (g->down_mask == 0) {
				upstream_join_v4(ctx, g, false);
				g->used = false;
			}
		}
	}

	for (int i = 0; i < MAX_MFC_V4; i++) {
		if (ctx->mfcs4[i].used && now > ctx->mfcs4[i].last_active_sec + 300ULL) {
			program_mfc_v4(ctx, ctx->mfcs4[i].src, ctx->mfcs4[i].grp, 0, true);
			ctx->mfcs4[i].used = false;
		}
	}

	/* 3. Expire stale IPv6 group memberships */
	for (int i = 0; i < MAX_GROUPS_V6; i++) {
		struct group_v6 *g = &ctx->groups6[i];
		if (!g->used)
			continue;
		uint32_t old_mask = g->down_mask;
		for (int d = 0; d < ctx->num_downs; d++) {
			if ((g->down_mask & (1U << d)) && now >= g->expire_sec[d])
				g->down_mask &= ~(1U << d);
		}
		if (g->down_mask != old_mask) {
			sync_group_mfcs_v6(ctx, g);
			if (g->down_mask == 0) {
				upstream_join_v6(ctx, g, false);
				g->used = false;
			}
		}
	}

	write_status_json(ctx);
}

static int setup_ipv4_mroute(struct omc_ctx *ctx)
{
	int one = 1;
	uint8_t ttl = 1, loop = 0;
	static const uint8_t rtr_alert[4] = { 0x94, 0x04, 0x00, 0x00 };

	ctx->igmp_fd = socket(AF_INET, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_IGMP);
	if (ctx->igmp_fd < 0) {
		syslog(LOG_ERR, "socket(IPPROTO_IGMP) failed: %s", strerror(errno));
		return -1;
	}
	if (setsockopt(ctx->igmp_fd, IPPROTO_IP, MRT_INIT, &one, sizeof(one)) < 0) {
		syslog(LOG_ERR, "MRT_INIT failed (another multicast daemon running?): %s", strerror(errno));
		return -1;
	}
	(void)setsockopt(ctx->igmp_fd, IPPROTO_IP, IP_PKTINFO, &one, sizeof(one));
	(void)setsockopt(ctx->igmp_fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
	(void)setsockopt(ctx->igmp_fd, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop));
	(void)setsockopt(ctx->igmp_fd, IPPROTO_IP, IP_OPTIONS, rtr_alert, sizeof(rtr_alert));

	ctx->up_sub4_fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (ctx->up_sub4_fd < 0)
		return -1;

	/* VIF 0 = uplink (using VIFF_USE_IFINDEX so even unnumbered mcast VLAN works!) */
	ctx->up_vif4 = 0;
	struct vifctl vc;
	memset(&vc, 0, sizeof(vc));
	vc.vifc_vifi = ctx->up_vif4;
	vc.vifc_flags = VIFF_USE_IFINDEX;
	vc.vifc_threshold = 1;
	vc.vifc_lcl_ifindex = ctx->up_ifindex;
	if (setsockopt(ctx->igmp_fd, IPPROTO_IP, MRT_ADD_VIF, &vc, sizeof(vc)) < 0) {
		syslog(LOG_ERR, "MRT_ADD_VIF uplink %s failed: %s", ctx->up_name, strerror(errno));
		return -1;
	}

	/* VIF 1..N = downlinks + join All-Routers (224.0.0.2) & IGMPv3 (224.0.0.22) */
	static const uint32_t router_grps[2] = { 0xe0000002U, 0xe0000016U };
	for (int i = 0; i < ctx->num_downs; i++) {
		ctx->downs[i].vif4 = (vifi_t)(i + 1);
		fetch_iface_ipv4(ctx->downs[i].name, &ctx->downs[i].addr4);

		memset(&vc, 0, sizeof(vc));
		vc.vifc_vifi = ctx->downs[i].vif4;
		vc.vifc_flags = VIFF_USE_IFINDEX;
		vc.vifc_threshold = 1;
		vc.vifc_lcl_ifindex = ctx->downs[i].ifindex;
		if (setsockopt(ctx->igmp_fd, IPPROTO_IP, MRT_ADD_VIF, &vc, sizeof(vc)) < 0) {
			syslog(LOG_ERR, "MRT_ADD_VIF downlink %s failed: %s",
			       ctx->downs[i].name, strerror(errno));
			return -1;
		}

		for (int g = 0; g < 2; g++) {
			struct ip_mreqn mr;
			memset(&mr, 0, sizeof(mr));
			mr.imr_multiaddr.s_addr = htonl(router_grps[g]);
			mr.imr_ifindex = ctx->downs[i].ifindex;
			(void)setsockopt(ctx->igmp_fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mr, sizeof(mr));
		}
	}

	struct epoll_event ev = { .events = EPOLLIN, .data.fd = ctx->igmp_fd };
	return epoll_ctl(ctx->ep_fd, EPOLL_CTL_ADD, ctx->igmp_fd, &ev);
}

static void setup_ipv6_mroute(struct omc_ctx *ctx)
{
	int one = 1;

	if (ctx->ipv6_min_scope <= 0)
		return;

	ctx->mld_fd = socket(AF_INET6, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_ICMPV6);
	if (ctx->mld_fd < 0)
		return;
	if (setsockopt(ctx->mld_fd, IPPROTO_IPV6, MRT6_INIT, &one, sizeof(one)) < 0) {
		close(ctx->mld_fd);
		ctx->mld_fd = -1;
		return;
	}
	(void)setsockopt(ctx->mld_fd, IPPROTO_IPV6, IPV6_RECVPKTINFO, &one, sizeof(one));
	{
		/* RFC 3810 §6.2: MLD queries MUST have Hop Limit=1 and Hop-by-Hop Router Alert (MLD=0) */
		static const uint8_t hbh_ra[8] = { 0, 0, 5, 2, 0, 0, 1, 0 };
		int hops = 1, loop = 0;
		(void)setsockopt(ctx->mld_fd, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, &hops, sizeof(hops));
		(void)setsockopt(ctx->mld_fd, IPPROTO_IPV6, IPV6_MULTICAST_LOOP, &loop, sizeof(loop));
		(void)setsockopt(ctx->mld_fd, IPPROTO_IPV6, IPV6_HOPOPTS, hbh_ra, sizeof(hbh_ra));
	}

	ctx->up_sub6_fd = socket(AF_INET6, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);

	ctx->up_mif6 = 0;
	struct mif6ctl mc;
	memset(&mc, 0, sizeof(mc));
	mc.mif6c_mifi = ctx->up_mif6;
	mc.vifc_threshold = 1;
	mc.mif6c_pifi = (uint16_t)ctx->up_ifindex;
	if (setsockopt(ctx->mld_fd, IPPROTO_IPV6, MRT6_ADD_MIF, &mc, sizeof(mc)) < 0) {
		if (ctx->up_sub6_fd >= 0) {
			close(ctx->up_sub6_fd);
			ctx->up_sub6_fd = -1;
		}
		close(ctx->mld_fd);
		ctx->mld_fd = -1;
		return;
	}

	struct in6_addr mld2_rtrs;
	inet_pton(AF_INET6, "ff02::16", &mld2_rtrs);
	struct in6_addr mld1_rtrs;
	inet_pton(AF_INET6, "ff02::2", &mld1_rtrs);

	for (int i = 0; i < ctx->num_downs; i++) {
		ctx->downs[i].mif6 = (mifi_t)(i + 1);
		fetch_iface_ipv6_ll(ctx->downs[i].name,
				    &ctx->downs[i].addr6_ll,
				    &ctx->downs[i].has_addr6_ll);
		memset(&mc, 0, sizeof(mc));
		mc.mif6c_mifi = ctx->downs[i].mif6;
		mc.vifc_threshold = 1;
		mc.mif6c_pifi = (uint16_t)ctx->downs[i].ifindex;
		(void)setsockopt(ctx->mld_fd, IPPROTO_IPV6, MRT6_ADD_MIF, &mc, sizeof(mc));

		struct ipv6_mreq mr;
		memset(&mr, 0, sizeof(mr));
		mr.ipv6mr_interface = (unsigned int)ctx->downs[i].ifindex;
		mr.ipv6mr_multiaddr = mld2_rtrs;
		(void)setsockopt(ctx->mld_fd, IPPROTO_IPV6, IPV6_ADD_MEMBERSHIP, &mr, sizeof(mr));
		mr.ipv6mr_multiaddr = mld1_rtrs;
		(void)setsockopt(ctx->mld_fd, IPPROTO_IPV6, IPV6_ADD_MEMBERSHIP, &mr, sizeof(mr));
	}

	struct epoll_event ev = { .events = EPOLLIN, .data.fd = ctx->mld_fd };
	(void)epoll_ctl(ctx->ep_fd, EPOLL_CTL_ADD, ctx->mld_fd, &ev);
}

static int parse_v6_scope(const char *s)
{
	if (!s || !*s || strcmp(s, "none") == 0 || strcmp(s, "0") == 0)
		return 0;
	if (strcmp(s, "realm") == 0)
		return 0x03;
	if (strcmp(s, "admin") == 0)
		return 0x04;
	if (strcmp(s, "site") == 0)
		return 0x05;
	if (strcmp(s, "organization") == 0)
		return 0x08;
	return 0x0e; /* global */
}

int main(int argc, char **argv)
{
	struct omc_ctx ctx;
	int opt;

	memset(&ctx, 0, sizeof(ctx));
	ctx.igmp_fd = -1;
	ctx.up_sub4_fd = -1;
	ctx.mld_fd = -1;
	ctx.up_sub6_fd = -1;
	ctx.ep_fd = -1;
	ctx.tmr_fd = -1;
	ctx.query_interval = 60;
	ctx.robustness = 2;
	ctx.status_path = "/var/run/zte-iptv-omcproxy/status.json";

	while ((opt = getopt(argc, argv, "u:g:d:q:r:s:6:L2h")) != -1) {
		switch (opt) {
		case 'u':
			snprintf(ctx.up_name, sizeof(ctx.up_name), "%s", optarg);
			break;
		case 'g':
			snprintf(ctx.igmp_up_name, sizeof(ctx.igmp_up_name), "%s", optarg);
			break;
		case 'd':
			if (ctx.num_downs < MAX_DOWNLINKS) {
				snprintf(ctx.downs[ctx.num_downs].name,
					 sizeof(ctx.downs[0].name), "%s", optarg);
				ctx.num_downs++;
			}
			break;
		case 'q':
			ctx.query_interval = atoi(optarg);
			if (ctx.query_interval < 10)
				ctx.query_interval = 10;
			if (ctx.query_interval > 600)
				ctx.query_interval = 600;
			break;
		case 'r':
			ctx.robustness = atoi(optarg);
			if (ctx.robustness < 1)
				ctx.robustness = 1;
			if (ctx.robustness > 7)
				ctx.robustness = 7;
			break;
		case 's':
			ctx.status_path = optarg;
			break;
		case '6':
			ctx.ipv6_min_scope = parse_v6_scope(optarg);
			break;
		case 'L':
			ctx.quickleave = true;
			break;
		case '2':
			ctx.force_igmpv2 = true;
			break;
		default:
			fprintf(stderr,
				"Usage: %s -u <uplink> [-g <igmp_uplink>] -d <downlink> [-d <dl2> ...] [-L] [-2] [-6 scope] [-q sec] [-r rob] [-s status.json]\n",
				argv[0]);
			return 1;
		}
	}

	if (!ctx.up_name[0] || ctx.num_downs == 0) {
		fprintf(stderr, "zte-iptv-omcproxy: -u <uplink> and at least one -d <downlink> are required\n");
		return 1;
	}

	openlog("zte-iptv-omcproxy", LOG_PID, LOG_DAEMON);
	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	signal(SIGPIPE, SIG_IGN);

	ctx.up_ifindex = (int)if_nametoindex(ctx.up_name);
	if (ctx.up_ifindex <= 0) {
		syslog(LOG_ERR, "Uplink interface %s does not exist", ctx.up_name);
		return 1;
	}
	if (ctx.igmp_up_name[0]) {
		ctx.igmp_up_ifindex = (int)if_nametoindex(ctx.igmp_up_name);
		if (ctx.igmp_up_ifindex <= 0) {
			syslog(LOG_ERR, "IGMP uplink interface %s does not exist",
			       ctx.igmp_up_name);
			return 1;
		}
	} else {
		snprintf(ctx.igmp_up_name, sizeof(ctx.igmp_up_name), "%s", ctx.up_name);
		ctx.igmp_up_ifindex = ctx.up_ifindex;
	}
	for (int i = 0; i < ctx.num_downs; i++) {
		ctx.downs[i].ifindex = (int)if_nametoindex(ctx.downs[i].name);
		if (ctx.downs[i].ifindex <= 0) {
			syslog(LOG_ERR, "Downlink interface %s does not exist", ctx.downs[i].name);
			return 1;
		}
	}

	ctx.ep_fd = epoll_create1(EPOLL_CLOEXEC);
	if (ctx.ep_fd < 0)
		return 1;

	if (setup_ipv4_mroute(&ctx) < 0)
		return 1;
	setup_ipv6_mroute(&ctx);

	ctx.tmr_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
	if (ctx.tmr_fd < 0)
		return 1;
	struct itimerspec its = {
		.it_interval = { .tv_sec = 2, .tv_nsec = 0 },
		.it_value = { .tv_sec = 1, .tv_nsec = 0 },
	};
	(void)timerfd_settime(ctx.tmr_fd, 0, &its, NULL);
	struct epoll_event tev = { .events = EPOLLIN, .data.fd = ctx.tmr_fd };
	(void)epoll_ctl(ctx.ep_fd, EPOLL_CTL_ADD, ctx.tmr_fd, &tev);

	ctx.start_mono = mono_sec();
	ctx.startup_queries_left = 2;
	ctx.next_query_sec = ctx.start_mono;
	write_status_json(&ctx);

	syslog(LOG_INFO, "Started pure-fw4 multicast proxy: uplink=%s igmp_uplink=%s downlinks=%d igmpv%d quickleave=%d",
	       ctx.up_name, ctx.igmp_up_name, ctx.num_downs, ctx.force_igmpv2 ? 2 : 3, ctx.quickleave ? 1 : 0);

	struct epoll_event events[8];
	while (!g_stop) {
		int n = epoll_wait(ctx.ep_fd, events, 8, 1000);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		for (int i = 0; i < n; i++) {
			int fd = events[i].data.fd;
			if (fd == ctx.igmp_fd)
				on_igmp_readable(&ctx);
			else if (fd == ctx.mld_fd)
				on_mld_readable(&ctx);
			else if (fd == ctx.tmr_fd)
				on_periodic_tick(&ctx);
		}
	}

	if (ctx.status_path && *ctx.status_path)
		unlink(ctx.status_path);
	if (ctx.igmp_fd >= 0) {
		(void)setsockopt(ctx.igmp_fd, IPPROTO_IP, MRT_DONE, NULL, 0);
		close(ctx.igmp_fd);
	}
	if (ctx.up_sub4_fd >= 0)
		close(ctx.up_sub4_fd);
	if (ctx.mld_fd >= 0) {
		(void)setsockopt(ctx.mld_fd, IPPROTO_IPV6, MRT6_DONE, NULL, 0);
		close(ctx.mld_fd);
	}
	if (ctx.up_sub6_fd >= 0)
		close(ctx.up_sub6_fd);
	if (ctx.tmr_fd >= 0)
		close(ctx.tmr_fd);
	if (ctx.ep_fd >= 0)
		close(ctx.ep_fd);
	closelog();
	return 0;
}
