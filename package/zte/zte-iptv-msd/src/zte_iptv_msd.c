// SPDX-License-Identifier: GPL-2.0-only
/*
 * zte-iptv-msd: Ultra-lightweight Multicast / FCC / RTSP to HTTP Unicast Hub
 *
 * Combines msd_lite (shared power-of-2 ring-buffer hub, 188B MPEG-TS sync
 * precache burst, slow-client protection, periodic IGMP rejoin) with rtp2httpd
 * (Telecom/Unicom/ZTE/Huawei FCC fast channel change FMT 2/3/4/5, automatic
 * RTP depacketization, and 302-redirect-capable RTSP TCP-interleaved replay).
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <sys/uio.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#define MAX_CLIENTS_CAP		128
#define MAX_HUBS		64
#define BATCH_PKTS		64
#define MAX_UDP_PKT		1600
#define TX_COALESCE_BYTES	(16U * 1024U)
#define TX_COALESCE_MS		8ULL
#define MCAST_PACE_NS		4000000L
#define TX_CHUNK_MAX		(128U * 1024U)
#define HTTP_REQ_MAX		2048
#define HTTP_HDR_OUT_MAX	1024
#define RTSP_BUF_MAX		8192
#define RTSP_RING_SIZE		(512U * 1024U)

enum ep_kind {
	EP_LISTEN = 1,
	EP_TIMER,
	EP_PACE,
	EP_HUB_MCAST,
	EP_HUB_FCC_RTP,
	EP_HUB_FCC_RTCP,
	EP_CLIENT_HTTP,
	EP_CLIENT_RTSP,
};

#define EP_GEN_MASK ((1ULL << 40) - 1ULL)

static inline uint64_t ep_make_token(enum ep_kind kind, uint16_t slot, uint64_t gen)
{
	return ((uint64_t)((unsigned int)kind & 0xffU) << 56) |
	       ((uint64_t)slot << 40) |
	       (gen & EP_GEN_MASK);
}

static inline enum ep_kind ep_token_kind(uint64_t tok)
{
	return (enum ep_kind)((tok >> 56) & 0xffU);
}

static inline uint16_t ep_token_slot(uint64_t tok)
{
	return (uint16_t)((tok >> 40) & 0xffffU);
}

static inline uint64_t ep_token_gen(uint64_t tok)
{
	return tok & EP_GEN_MASK;
}

enum fcc_state {
	FCC_OFF = 0,
	FCC_REQ_SENT,
	FCC_UNICAST,
	FCC_SYNCING,
	FCC_MCAST_ACTIVE,
};

struct msd_ctx;
struct http_client;

struct channel_hub {
	bool used;
	uint16_t slot;
	struct msd_ctx *ctx;

	struct in_addr mcast_addr;
	uint16_t mcast_port;
	struct in_addr fcc_srv_addr;
	uint16_t fcc_srv_port;

	enum fcc_state fcc_st;
	int mcast_fd;
	int igmp_fd;
	int fcc_rtp_fd;
	int fcc_rtcp_fd;
	uint16_t fcc_cli_port;
	uint64_t mcast_gen;
	uint64_t fcc_rtp_gen;
	uint64_t fcc_rtcp_gen;

	bool mcast_joined;
	bool mcast_paced;
	bool have_seq;
	uint16_t last_seq;
	int fcc_redirects;
	uint64_t fcc_start_ms;
	uint64_t fcc_fallback_ms;
	uint64_t next_rejoin_ms;
	uint64_t next_join_retry_ms;
	int join_fail_count;

	uint8_t *ring;
	size_t ring_size;
	size_t ring_mask;
	uint64_t write_pos;

	uint64_t total_bytes;
	uint64_t window_bytes;
	uint32_t bitrate_kbps;
	int client_count;
	struct http_client *clients_head;
	size_t pending_tx_bytes;
	uint64_t pending_since_ms;
};

enum rtsp_state {
	RTSP_NONE = 0,
	RTSP_CONNECTING,
	RTSP_OPTIONS,
	RTSP_DESCRIBE,
	RTSP_SETUP,
	RTSP_PLAY,
	RTSP_STREAMING,
};

struct rtsp_proxy {
	enum rtsp_state st;
	int fd;
	char host[128];
	uint16_t port;
	char uri[512];
	char setup_uri[512];
	char session_id[128];
	int cseq;
	int redirects;
	uint64_t deadline_ms;

	char tx_buf[1024];
	size_t tx_len;
	size_t tx_sent;

	uint8_t rx_buf[RTSP_BUF_MAX];
	size_t rx_len;

	uint8_t *ring;
	size_t ring_mask;
	uint64_t write_pos;
};

enum cli_mode {
	CLI_READING_REQ = 0,
	CLI_STATIC_RESP,
	CLI_HUB_STREAM,
	CLI_RTSP_STREAM,
};

struct http_client {
	bool used;
	uint16_t slot;
	struct msd_ctx *ctx;
	enum cli_mode mode;
	int fd;
	uint64_t http_gen;
	uint64_t rtsp_gen;
	uint32_t ep_events;
	struct sockaddr_in peer;
	uint64_t connected_ms;
	uint64_t last_active_ms;
	uint64_t bytes_sent;
	char req_label[96];

	char req_buf[HTTP_REQ_MAX];
	size_t req_len;

	char hdr_buf[HTTP_HDR_OUT_MAX];
	size_t hdr_len;
	size_t hdr_sent;

	char *static_body;
	size_t static_len;
	size_t static_sent;

	struct channel_hub *hub;
	struct http_client *hub_prev;
	struct http_client *hub_next;
	uint64_t read_pos;

	struct rtsp_proxy *rtsp;
};

struct msd_ctx {
	char bind_ip[64];
	uint16_t bind_port;
	char mcast_ifname[IFNAMSIZ];
	int mcast_ifindex;
	char igmp_ifname[IFNAMSIZ];
	int igmp_ifindex;
	char ucast_ifname[IFNAMSIZ];
	int ucast_ifindex;
	struct in_addr ucast_local_ip;

	size_t ring_bytes;
	size_t precache_bytes;
	int rcvbuf_bytes;
	int max_clients;
	bool drop_slow;
	int rejoin_sec;

	bool enable_fcc;
	struct in_addr def_fcc_addr;
	uint16_t def_fcc_port;
	uint32_t fcc_timeout_ms;

	bool enable_rtsp;
	char rtsp_ua[96];
	char token[96];
	const char *status_path;

	int ep_fd;
	int listen_fd;
	int tmr_fd;
	int pace_fd;
	uint64_t ep_gen;

	uint64_t start_ms;
	uint64_t last_rate_ms;
	int active_clients;
	int pending_flush_hubs;
	int paced_hubs;

	struct channel_hub hubs[MAX_HUBS];
	struct http_client clients[MAX_CLIENTS_CAP];
};

static uint8_t g_rx_bufs[BATCH_PKTS][MAX_UDP_PKT];
static struct iovec g_rx_iovs[BATCH_PKTS];
static struct mmsghdr g_rx_msgs[BATCH_PKTS];

static void init_rx_batch(void)
{
	memset(g_rx_msgs, 0, sizeof(g_rx_msgs));
	for (int i = 0; i < BATCH_PKTS; i++) {
		g_rx_iovs[i].iov_base = g_rx_bufs[i];
		g_rx_iovs[i].iov_len = MAX_UDP_PKT;
		g_rx_msgs[i].msg_hdr.msg_iov = &g_rx_iovs[i];
		g_rx_msgs[i].msg_hdr.msg_iovlen = 1;
	}
}

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig)
{
	(void)sig;
	g_stop = 1;
}

static uint64_t mono_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static size_t round_pow2(size_t v)
{
	size_t p = 65536U;

	while (p < v && p < (32U * 1024U * 1024U))
		p <<= 1;
	return p;
}

static uint64_t next_ep_gen(struct msd_ctx *ctx)
{
	ctx->ep_gen = (ctx->ep_gen + 1ULL) & EP_GEN_MASK;
	if (ctx->ep_gen == 0ULL)
		ctx->ep_gen = 1ULL;
	return ctx->ep_gen;
}

static void refresh_iface_indices(struct msd_ctx *ctx)
{
	if (ctx->mcast_ifname[0])
		ctx->mcast_ifindex = (int)if_nametoindex(ctx->mcast_ifname);
	if (ctx->igmp_ifname[0])
		ctx->igmp_ifindex = (int)if_nametoindex(ctx->igmp_ifname);
	else
		ctx->igmp_ifindex = 0;
	ctx->ucast_local_ip.s_addr = 0;
	if (ctx->ucast_ifname[0]) {
		ctx->ucast_ifindex = (int)if_nametoindex(ctx->ucast_ifname);
		int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
		if (fd >= 0) {
			struct ifreq ifr;
			memset(&ifr, 0, sizeof(ifr));
			snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ctx->ucast_ifname);
			if (ioctl(fd, SIOCGIFADDR, &ifr) == 0) {
				const struct sockaddr_in *sin =
					(const struct sockaddr_in *)&ifr.ifr_addr;
				ctx->ucast_local_ip = sin->sin_addr;
			}
			close(fd);
		}
	}
}

static void ep_update_client(struct http_client *c, uint32_t events)
{
	if (c->fd < 0 || c->ep_events == events || c->http_gen == 0)
		return;
	struct epoll_event ev = {
		.events = events,
		.data.u64 = ep_make_token(EP_CLIENT_HTTP, c->slot, c->http_gen),
	};
	if (epoll_ctl(c->ctx->ep_fd, EPOLL_CTL_MOD, c->fd, &ev) == 0)
		c->ep_events = events;
}

static void close_client(struct http_client *c);
static void hub_release_if_unused(struct channel_hub *h);

/* ==================== RTP Depacketizer & Ring Buffer ==================== */

static size_t strip_rtp_payload(const uint8_t *pkt, size_t len,
				uint16_t *seq_out, bool *has_seq)
{
	*has_seq = false;
	if (len == 0)
		return 0;

	/* Direct raw MPEG-TS over UDP */
	if (pkt[0] == 0x47U && (len < 188U || len % 188U == 0 ||
	    (len >= 189U && pkt[188] == 0x47U))) {
		return 0;
	}

	if (len <= 12U || (pkt[0] & 0xc0U) != 0x80U)
		return 0;

	uint8_t cc = pkt[0] & 0x0fU;
	bool ext = (pkt[0] & 0x10U) != 0;
	bool pad = (pkt[0] & 0x20U) != 0;
	size_t hdr = 12U + (size_t)cc * 4U;

	if (len <= hdr)
		return len;
	if (ext) {
		if (len < hdr + 4U)
			return len;
		uint16_t ext_words = ((uint16_t)pkt[hdr + 2] << 8) | pkt[hdr + 3];
		hdr += 4U + (size_t)ext_words * 4U;
		if (len <= hdr)
			return len;
	}
	if (pad) {
		uint8_t pad_len = pkt[len - 1];
		if (pad_len == 0 || hdr + pad_len >= len)
			return len;
	}

	*seq_out = (uint16_t)(((uint16_t)pkt[2] << 8) | pkt[3]);
	*has_seq = true;
	return hdr;
}

static void ring_write_bytes(uint8_t *ring, size_t ring_size, size_t ring_mask,
			     uint64_t *write_pos, const uint8_t *data, size_t len)
{
	if (len == 0 || !ring)
		return;
	if (len > ring_size) {
		data += (len - ring_size);
		len = ring_size;
	}
	size_t off = (size_t)(*write_pos & ring_mask);
	size_t first = ring_size - off;
	if (first >= len) {
		memcpy(ring + off, data, len);
	} else {
		memcpy(ring + off, data, first);
		memcpy(ring, data + first, len - first);
	}
	*write_pos += len;
}

static void flush_client_stream(struct http_client *c);

static void hub_attach_client(struct channel_hub *h, struct http_client *c)
{
	c->hub = h;
	c->hub_prev = NULL;
	c->hub_next = h->clients_head;
	if (h->clients_head)
		h->clients_head->hub_prev = c;
	h->clients_head = c;
	h->client_count++;
}

static void hub_detach_client(struct channel_hub *h, struct http_client *c)
{
	if (!h || !c || c->hub != h)
		return;
	if (c->hub_prev)
		c->hub_prev->hub_next = c->hub_next;
	else if (h->clients_head == c)
		h->clients_head = c->hub_next;
	if (c->hub_next)
		c->hub_next->hub_prev = c->hub_prev;
	c->hub_prev = NULL;
	c->hub_next = NULL;
	c->hub = NULL;
	if (h->client_count > 0)
		h->client_count--;
}

static void msd_update_pace_timer(struct msd_ctx *ctx)
{
	if (!ctx || ctx->pace_fd < 0)
		return;
	struct itimerspec its;
	memset(&its, 0, sizeof(its));
	if (ctx->paced_hubs > 0) {
		its.it_interval.tv_nsec = MCAST_PACE_NS;
		its.it_value.tv_nsec = MCAST_PACE_NS;
	}
	(void)timerfd_settime(ctx->pace_fd, 0, &its, NULL);
}

static void hub_set_mcast_paced(struct channel_hub *h, bool paced)
{
	if (!h || !h->ctx || h->mcast_paced == paced)
		return;
	if (paced) {
		if (h->mcast_fd < 0 || h->mcast_gen == 0)
			return;
		struct epoll_event ev = {
			.events = 0,
			.data.u64 = ep_make_token(EP_HUB_MCAST, h->slot, h->mcast_gen),
		};
		if (epoll_ctl(h->ctx->ep_fd, EPOLL_CTL_MOD, h->mcast_fd, &ev) < 0)
			return;
		h->mcast_paced = true;
		h->ctx->paced_hubs++;
		if (h->ctx->paced_hubs == 1)
			msd_update_pace_timer(h->ctx);
	} else {
		h->mcast_paced = false;
		if (h->ctx->paced_hubs > 0)
			h->ctx->paced_hubs--;
		if (h->mcast_fd >= 0 && h->mcast_gen != 0) {
			struct epoll_event ev = {
				.events = EPOLLIN,
				.data.u64 = ep_make_token(EP_HUB_MCAST, h->slot, h->mcast_gen),
			};
			(void)epoll_ctl(h->ctx->ep_fd, EPOLL_CTL_MOD, h->mcast_fd, &ev);
		}
		if (h->ctx->paced_hubs == 0)
			msd_update_pace_timer(h->ctx);
	}
}

static void hub_clear_pending_tx(struct channel_hub *h)
{
	if (h->pending_tx_bytes > 0) {
		h->pending_tx_bytes = 0;
		h->pending_since_ms = 0;
		if (h->ctx && h->ctx->pending_flush_hubs > 0)
			h->ctx->pending_flush_hubs--;
	}
}

static void hub_append_ts(struct channel_hub *h, const uint8_t *data, size_t len)
{
	if (len == 0)
		return;
	ring_write_bytes(h->ring, h->ring_size, h->ring_mask, &h->write_pos, data, len);
	h->total_bytes += len;
	h->window_bytes += len;
}

static void hub_flush_clients(struct channel_hub *h)
{
	hub_clear_pending_tx(h);

	struct http_client *c = h->clients_head;
	while (c) {
		struct http_client *next = c->hub_next;
		if (c->used && c->mode == CLI_HUB_STREAM && c->hub == h)
			flush_client_stream(c);
		c = next;
	}
}

static int flush_pending_hubs(struct msd_ctx *ctx, bool force_all)
{
	if (ctx->pending_flush_hubs <= 0)
		return 1000;

	uint64_t now = mono_ms();
	int next_wait = (int)TX_COALESCE_MS;
	int remaining = 0;

	for (int i = 0; i < MAX_HUBS; i++) {
		struct channel_hub *h = &ctx->hubs[i];
		if (!h->used || h->pending_tx_bytes == 0)
			continue;
		uint64_t elapsed = now >= h->pending_since_ms ? (now - h->pending_since_ms) : TX_COALESCE_MS;
		if (force_all || elapsed >= TX_COALESCE_MS) {
			hub_flush_clients(h);
		} else {
			int rem = (int)(TX_COALESCE_MS - elapsed);
			if (rem < 1)
				rem = 1;
			if (rem < next_wait)
				next_wait = rem;
			remaining++;
		}
	}

	ctx->pending_flush_hubs = remaining;
	return remaining > 0 ? next_wait : 1000;
}

/* ==================== FCC State Machine & Multicast Socket ==================== */

static void hub_close_fcc(struct channel_hub *h, bool send_term)
{
	if (send_term && h->fcc_rtcp_fd >= 0 && h->fcc_srv_addr.s_addr != 0) {
		/* RTCP Generic RTPFB PT=205 FMT=5 (FCC Stop / Termination) */
		uint8_t pkt[16];
		memset(pkt, 0, sizeof(pkt));
		pkt[0] = 0x80U | 5U; /* V=2, FMT=5 */
		pkt[1] = 205U;       /* RTPFB */
		pkt[2] = 0;
		pkt[3] = 3;          /* 3 dwords = 16 bytes */
		memcpy(&pkt[8], &h->mcast_addr.s_addr, 4);
		pkt[12] = h->have_seq ? 0 : 1;
		pkt[14] = (uint8_t)(h->last_seq >> 8);
		pkt[15] = (uint8_t)(h->last_seq & 0xffU);

		struct sockaddr_in dst = {
			.sin_family = AF_INET,
			.sin_port = htons(h->fcc_srv_port),
			.sin_addr = h->fcc_srv_addr,
		};
		(void)sendto(h->fcc_rtcp_fd, pkt, sizeof(pkt), MSG_DONTWAIT,
			     (struct sockaddr *)&dst, sizeof(dst));
	}

	if (h->fcc_rtp_fd >= 0) {
		(void)epoll_ctl(h->ctx->ep_fd, EPOLL_CTL_DEL, h->fcc_rtp_fd, NULL);
		close(h->fcc_rtp_fd);
		h->fcc_rtp_fd = -1;
	}
	h->fcc_rtp_gen = 0;
	if (h->fcc_rtcp_fd >= 0) {
		(void)epoll_ctl(h->ctx->ep_fd, EPOLL_CTL_DEL, h->fcc_rtcp_fd, NULL);
		close(h->fcc_rtcp_fd);
		h->fcc_rtcp_fd = -1;
	}
	h->fcc_rtcp_gen = 0;
}

static int hub_join_igmp_control(struct channel_hub *h)
{
	struct msd_ctx *ctx = h->ctx;

	if (h->igmp_fd >= 0)
		return 0;
	if (!ctx->igmp_ifname[0] ||
	    strcmp(ctx->igmp_ifname, ctx->mcast_ifname) == 0 ||
	    ctx->igmp_ifindex <= 0)
		return 0;

	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;

	if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE,
		       ctx->igmp_ifname,
		       (socklen_t)strlen(ctx->igmp_ifname)) < 0) {
		syslog(LOG_WARNING, "IGMP control bind(%s) failed: %s",
		       ctx->igmp_ifname, strerror(errno));
		close(fd);
		return -1;
	}

	struct ip_mreqn mr;
	memset(&mr, 0, sizeof(mr));
	mr.imr_multiaddr = h->mcast_addr;
	mr.imr_ifindex = ctx->igmp_ifindex;
	if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP,
		       &mr, sizeof(mr)) < 0 && errno != EADDRINUSE) {
		char mstr[INET_ADDRSTRLEN];
		inet_ntop(AF_INET, &h->mcast_addr, mstr, sizeof(mstr));
		syslog(LOG_WARNING, "IGMP control join %s on %s failed: %s",
		       mstr, ctx->igmp_ifname, strerror(errno));
		close(fd);
		return -1;
	}

	h->igmp_fd = fd;
	return 0;
}

static int hub_join_multicast(struct channel_hub *h)
{
	bool created_fd = false;

	if (h->mcast_joined && h->mcast_fd >= 0) {
		if (h->igmp_fd < 0) {
			refresh_iface_indices(h->ctx);
			(void)hub_join_igmp_control(h);
		}
		return 0;
	}

	refresh_iface_indices(h->ctx);
	if (h->mcast_fd < 0) {
		int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
		if (fd < 0)
			return -1;
		int one = 1;
		(void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#ifdef SO_REUSEPORT
		(void)setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
#endif
		int rcv = h->ctx->rcvbuf_bytes;
		(void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof(rcv));
#ifdef IP_MULTICAST_ALL
		int zero = 0;
		(void)setsockopt(fd, IPPROTO_IP, IP_MULTICAST_ALL, &zero, sizeof(zero));
#endif
		if (h->ctx->mcast_ifname[0]) {
			(void)setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE,
					 h->ctx->mcast_ifname,
					 (socklen_t)strlen(h->ctx->mcast_ifname));
		}

		struct sockaddr_in baddr = {
			.sin_family = AF_INET,
			.sin_port = htons(h->mcast_port),
			.sin_addr = h->mcast_addr,
		};
		if (bind(fd, (struct sockaddr *)&baddr, sizeof(baddr)) < 0) {
			baddr.sin_addr.s_addr = htonl(INADDR_ANY);
			if (bind(fd, (struct sockaddr *)&baddr, sizeof(baddr)) < 0) {
				close(fd);
				return -1;
			}
		}

		uint64_t gen = next_ep_gen(h->ctx);
		struct epoll_event ev = {
			.events = EPOLLIN,
			.data.u64 = ep_make_token(EP_HUB_MCAST, h->slot, gen),
		};
		if (epoll_ctl(h->ctx->ep_fd, EPOLL_CTL_ADD, fd, &ev) < 0) {
			close(fd);
			return -1;
		}
		h->mcast_fd = fd;
		h->mcast_gen = gen;
		created_fd = true;
	}

	struct group_req gr;
	memset(&gr, 0, sizeof(gr));
	gr.gr_interface = h->ctx->mcast_ifindex > 0 ? (uint32_t)h->ctx->mcast_ifindex : 0U;
	struct sockaddr_in *gsin = (struct sockaddr_in *)&gr.gr_group;
	gsin->sin_family = AF_INET;
	gsin->sin_addr = h->mcast_addr;

	bool joined = false;
	if (setsockopt(h->mcast_fd, IPPROTO_IP, MCAST_JOIN_GROUP, &gr, sizeof(gr)) == 0 ||
	    errno == EADDRINUSE) {
		joined = true;
	} else {
		struct ip_mreqn mr;
		memset(&mr, 0, sizeof(mr));
		mr.imr_multiaddr = h->mcast_addr;
		mr.imr_ifindex = h->ctx->mcast_ifindex;
		if (setsockopt(h->mcast_fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mr, sizeof(mr)) == 0 ||
		    errno == EADDRINUSE) {
			joined = true;
		}
	}
	if (!joined) {
		char mstr[INET_ADDRSTRLEN];
		inet_ntop(AF_INET, &h->mcast_addr, mstr, sizeof(mstr));
		syslog(LOG_WARNING, "multicast join %s:%u on %s failed: %s",
		       mstr, (unsigned int)h->mcast_port,
		       h->ctx->mcast_ifname[0] ? h->ctx->mcast_ifname : "any",
		       strerror(errno));
		if (created_fd) {
			(void)epoll_ctl(h->ctx->ep_fd, EPOLL_CTL_DEL, h->mcast_fd, NULL);
			close(h->mcast_fd);
			h->mcast_fd = -1;
			h->mcast_gen = 0;
		}
		h->mcast_joined = false;
		return -1;
	}

	if (h->igmp_fd < 0)
		(void)hub_join_igmp_control(h);

	h->mcast_joined = true;
	h->join_fail_count = 0;
	h->next_join_retry_ms = 0;
	if (h->ctx->rejoin_sec > 0)
		h->next_rejoin_ms = mono_ms() + (uint64_t)h->ctx->rejoin_sec * 1000ULL;
	return 0;
}

static void hub_send_fcc_request(struct channel_hub *h)
{
	/* Telecom / Unicom / ZTE / Huawei FCC Request: RTCP PT=205, FMT=2 (40 bytes) */
	uint8_t pkt[40] = { 0 };
	pkt[0] = 0x80U | 2U; /* V=2, P=0, FMT=2 */
	pkt[1] = 205U;       /* Transport layer FB (RTPFB) */
	pkt[2] = 0;
	pkt[3] = 9;          /* 9 dwords = 40 bytes */
	/* Media SSRC = multicast group IP */
	memcpy(&pkt[8], &h->mcast_addr.s_addr, 4);
	/* FCI: Version=0(4B), fcc_client_port(2B), mcast_port(2B), mcast_ip(4B), ext(16B) */
	pkt[16] = (uint8_t)(h->fcc_cli_port >> 8);
	pkt[17] = (uint8_t)(h->fcc_cli_port & 0xffU);
	pkt[18] = (uint8_t)(h->mcast_port >> 8);
	pkt[19] = (uint8_t)(h->mcast_port & 0xffU);
	memcpy(&pkt[20], &h->mcast_addr.s_addr, 4);

	struct sockaddr_in dst = {
		.sin_family = AF_INET,
		.sin_port = htons(h->fcc_srv_port),
		.sin_addr = h->fcc_srv_addr,
	};
	(void)sendto(h->fcc_rtcp_fd, pkt, sizeof(pkt), MSG_DONTWAIT,
		     (struct sockaddr *)&dst, sizeof(dst));
}

static int create_fcc_udp_socket(const struct msd_ctx *ctx, bool set_rcvbuf)
{
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	if (set_rcvbuf) {
		int rcv = ctx->rcvbuf_bytes;
		(void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof(rcv));
	}
	if (ctx->ucast_ifname[0]) {
		(void)setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE,
				 ctx->ucast_ifname, (socklen_t)strlen(ctx->ucast_ifname));
	}
	return fd;
}

static int hub_start_fcc(struct channel_hub *h)
{
	refresh_iface_indices(h->ctx);
	int rtp_fd = -1;
	int rtcp_fd = -1;

	/* Bind even RTP port + odd RTCP port (P, P+1) within 32000..51998 */
	uint16_t base_port = (uint16_t)(32000U + ((mono_ms() * 2U) % 20000U));
	base_port &= ~1U;
	bool bound = false;
	for (int tries = 0; tries < 32; tries++) {
		if (rtp_fd < 0)
			rtp_fd = create_fcc_udp_socket(h->ctx, true);
		if (rtcp_fd < 0)
			rtcp_fd = create_fcc_udp_socket(h->ctx, false);
		if (rtp_fd < 0 || rtcp_fd < 0)
			break;

		struct sockaddr_in sa = {
			.sin_family = AF_INET,
			.sin_addr = h->ctx->ucast_local_ip,
			.sin_port = htons(base_port),
		};
		if (bind(rtp_fd, (struct sockaddr *)&sa, sizeof(sa)) == 0) {
			sa.sin_port = htons((uint16_t)(base_port + 1U));
			if (bind(rtcp_fd, (struct sockaddr *)&sa, sizeof(sa)) == 0) {
				bound = true;
				break;
			}
			/* rtp_fd is already bound to base_port: recreate before next try */
			close(rtp_fd);
			rtp_fd = -1;
		}
		base_port = (uint16_t)(32000U + (((unsigned int)(base_port - 32000U) + 2U) % 20000U));
	}
	if (!bound) {
		if (rtp_fd >= 0) close(rtp_fd);
		if (rtcp_fd >= 0) close(rtcp_fd);
		return -1;
	}

	uint64_t rtp_gen = next_ep_gen(h->ctx);
	uint64_t rtcp_gen = next_ep_gen(h->ctx);
	struct epoll_event ev1 = {
		.events = EPOLLIN,
		.data.u64 = ep_make_token(EP_HUB_FCC_RTP, h->slot, rtp_gen),
	};
	if (epoll_ctl(h->ctx->ep_fd, EPOLL_CTL_ADD, rtp_fd, &ev1) < 0) {
		close(rtp_fd);
		close(rtcp_fd);
		return -1;
	}

	struct epoll_event ev2 = {
		.events = EPOLLIN,
		.data.u64 = ep_make_token(EP_HUB_FCC_RTCP, h->slot, rtcp_gen),
	};
	if (epoll_ctl(h->ctx->ep_fd, EPOLL_CTL_ADD, rtcp_fd, &ev2) < 0) {
		(void)epoll_ctl(h->ctx->ep_fd, EPOLL_CTL_DEL, rtp_fd, NULL);
		close(rtp_fd);
		close(rtcp_fd);
		return -1;
	}

	h->fcc_rtp_fd = rtp_fd;
	h->fcc_rtcp_fd = rtcp_fd;
	h->fcc_cli_port = base_port;
	h->fcc_rtp_gen = rtp_gen;
	h->fcc_rtcp_gen = rtcp_gen;

	uint64_t now = mono_ms();
	h->fcc_st = FCC_REQ_SENT;
	h->fcc_start_ms = now;
	h->fcc_fallback_ms = now + 450ULL;
	hub_send_fcc_request(h);
	return 0;
}

static void hub_on_udp_readable(struct channel_hub *h, int fd, bool is_fcc)
{
	uint64_t gen = is_fcc ? h->fcc_rtp_gen : h->mcast_gen;
	size_t total_pkts = 0;

	if (!h->used || !h->ring || fd < 0 || gen == 0)
		return;

	for (;;) {
		if (!h->used || !h->ring ||
		    (is_fcc ? (h->fcc_rtp_fd != fd || h->fcc_rtp_gen != gen)
			    : (h->mcast_fd != fd || h->mcast_gen != gen)))
			return;
		int n = recvmmsg(fd, g_rx_msgs, BATCH_PKTS, MSG_DONTWAIT, NULL);
		if (n <= 0)
			break;
		total_pkts += (size_t)n;

		size_t batch_bytes = 0;
		for (int i = 0; i < n; i++) {
			size_t plen = g_rx_msgs[i].msg_len;
			const uint8_t *pkt = g_rx_bufs[i];
			g_rx_msgs[i].msg_hdr.msg_flags = 0;
			uint16_t seq = 0;
			bool has_seq = false;

			size_t hdr = strip_rtp_payload(pkt, plen, &seq, &has_seq);
			if (hdr >= plen)
				continue;

			size_t pay_len = plen - hdr;

			if (is_fcc) {
				if (h->fcc_st == FCC_REQ_SENT)
					h->fcc_st = FCC_UNICAST;
				if (has_seq) {
					h->last_seq = seq;
					h->have_seq = true;
				}
				hub_append_ts(h, pkt + hdr, pay_len);
				batch_bytes += pay_len;
			} else {
				/* Multicast packet arrived */
				if (h->fcc_st != FCC_OFF && h->fcc_st != FCC_MCAST_ACTIVE) {
					if (has_seq && h->have_seq) {
						int16_t diff = (int16_t)(seq - h->last_seq);
						if (diff <= 0 && diff > -2000)
							continue; /* Deduplicate overlap */
					}
					hub_close_fcc(h, true);
					h->fcc_st = FCC_MCAST_ACTIVE;
				}
				if (has_seq) {
					h->last_seq = seq;
					h->have_seq = true;
				}
				hub_append_ts(h, pkt + hdr, pay_len);
				batch_bytes += pay_len;
			}
		}

		if (batch_bytes > 0) {
			if (is_fcc) {
				/* Keep FCC fast-channel-change burst at zero added latency */
				hub_flush_clients(h);
			} else {
				size_t flush_lim = h->ring_size / 4U;
				if (flush_lim > TX_COALESCE_BYTES)
					flush_lim = TX_COALESCE_BYTES;
				if (h->pending_tx_bytes + batch_bytes >= flush_lim) {
					hub_flush_clients(h);
				} else {
					uint64_t now = mono_ms();
					if (h->pending_tx_bytes == 0) {
						h->pending_since_ms = now;
						h->ctx->pending_flush_hubs++;
					}
					h->pending_tx_bytes += batch_bytes;
					if ((now - h->pending_since_ms) >= TX_COALESCE_MS)
						hub_flush_clients(h);
				}
			}
			/* hub_flush_clients -> flush_client_stream may close last client & release h */
			if (!h->used || !h->ring ||
			    (is_fcc ? (h->fcc_rtp_fd != fd || h->fcc_rtp_gen != gen)
				    : (h->mcast_fd != fd || h->mcast_gen != gen)))
				return;
		}
		if (n < BATCH_PKTS)
			break;
	}

	if (!is_fcc && h->used && h->ring && h->mcast_fd == fd && h->mcast_gen == gen) {
		if (total_pkts > 0 &&
		    (h->fcc_st == FCC_OFF || h->fcc_st == FCC_MCAST_ACTIVE)) {
			hub_set_mcast_paced(h, true);
		} else if (total_pkts == 0 && h->mcast_paced) {
			hub_set_mcast_paced(h, false);
		}
	}
}

static uint32_t read_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void hub_on_fcc_rtcp(struct channel_hub *h)
{
	uint8_t buf[512];
	char mstr[INET_ADDRSTRLEN];

	inet_ntop(AF_INET, &h->mcast_addr, mstr, sizeof(mstr));

	for (;;) {
		ssize_t n = recv(h->fcc_rtcp_fd, buf, sizeof(buf), MSG_DONTWAIT);
		if (n < 0)
			break;
		if (n < 12)
			continue;
		if (buf[1] != 205U)
			continue;
		uint8_t fmt = buf[0] & 0x1fU;

		if (fmt == 3U && n >= 36) {
			/* Standard 36-byte Huawei/ZTE/Unicom FMT=3 FCC Response */
			uint8_t result = buf[12];
			uint8_t action = buf[13];
			uint16_t sig_port = (uint16_t)(((uint16_t)buf[14] << 8) | buf[15]);
			uint16_t media_port = (uint16_t)(((uint16_t)buf[16] << 8) | buf[17]);
			struct in_addr server_ip;
			memcpy(&server_ip.s_addr, &buf[20], 4);
			uint32_t valid_time = read_be32(&buf[24]);
			uint32_t speed = read_be32(&buf[28]);
			uint32_t speed_after_sync = read_be32(&buf[32]);
			char sstr[INET_ADDRSTRLEN];
			inet_ntop(AF_INET, &server_ip, sstr, sizeof(sstr));

			if (result != 0U) {
				syslog(LOG_NOTICE,
				       "FCC FMT=3 rejected group=%s:%u result=%u action=%u server=%s; falling back to multicast",
				       mstr, (unsigned int)h->mcast_port,
				       (unsigned int)result, (unsigned int)action, sstr);
				hub_close_fcc(h, false);
				h->fcc_st = FCC_MCAST_ACTIVE;
				(void)hub_join_multicast(h);
				return;
			}

			if (action == 3U) {
				/* Redirect to media FCC server */
				if (h->fcc_redirects < 3 && server_ip.s_addr != 0) {
					h->fcc_srv_addr = server_ip;
					if (sig_port > 0)
						h->fcc_srv_port = sig_port;
					h->fcc_redirects++;
					h->fcc_fallback_ms = mono_ms() + 450ULL;
					syslog(LOG_INFO,
					       "FCC redirect #%d group=%s:%u to %s:%u valid_time=%" PRIu32,
					       h->fcc_redirects, mstr, (unsigned int)h->mcast_port,
					       sstr, (unsigned int)h->fcc_srv_port, valid_time);
					hub_send_fcc_request(h);
				} else {
					syslog(LOG_NOTICE,
					       "FCC redirect aborted group=%s:%u redirects=%d server=%s; falling back to multicast",
					       mstr, (unsigned int)h->mcast_port,
					       h->fcc_redirects, sstr);
					hub_close_fcc(h, false);
					h->fcc_st = FCC_MCAST_ACTIVE;
					(void)hub_join_multicast(h);
					return;
				}
			} else if (action == 2U) {
				/* Accept unicast burst; record media server endpoint for later FMT=5 */
				if (server_ip.s_addr != 0)
					h->fcc_srv_addr = server_ip;
				if (sig_port > 0)
					h->fcc_srv_port = sig_port;
				if (h->fcc_st == FCC_REQ_SENT)
					h->fcc_fallback_ms = mono_ms() + 450ULL;
				syslog(LOG_INFO,
				       "FCC accepted unicast burst group=%s:%u server=%s:%u media_port=%u valid_time=%" PRIu32 " speed=%" PRIu32 " speed_after_sync=%" PRIu32,
				       mstr, (unsigned int)h->mcast_port,
				       sstr, (unsigned int)h->fcc_srv_port,
				       (unsigned int)media_port, valid_time,
				       speed, speed_after_sync);
			} else {
				/* action == 1 (join multicast directly) or unsupported action */
				syslog(LOG_NOTICE,
				       "FCC FMT=3 action=%u group=%s:%u server=%s; falling back to multicast",
				       (unsigned int)action, mstr, (unsigned int)h->mcast_port, sstr);
				hub_close_fcc(h, false);
				h->fcc_st = FCC_MCAST_ACTIVE;
				(void)hub_join_multicast(h);
				return;
			}
		} else if (fmt == 3U && n >= 20) {
			/* Legacy non-36B FMT=3 fallback redirect parsing */
			uint8_t result = buf[12];
			if (result != 0 && result != 1) {
				hub_close_fcc(h, false);
				h->fcc_st = FCC_MCAST_ACTIVE;
				(void)hub_join_multicast(h);
				return;
			}
			if (h->fcc_redirects < 3) {
				uint16_t new_sig_port = (uint16_t)(((uint16_t)buf[14] << 8) | buf[15]);
				struct in_addr new_ip;
				memcpy(&new_ip.s_addr, &buf[16], 4);
				if (new_ip.s_addr != 0 && new_ip.s_addr != h->fcc_srv_addr.s_addr) {
					h->fcc_srv_addr = new_ip;
					if (new_sig_port > 0)
						h->fcc_srv_port = new_sig_port;
					h->fcc_redirects++;
					h->fcc_fallback_ms = mono_ms() + 450ULL;
					hub_send_fcc_request(h);
				}
			}
		} else if (fmt == 4U) {
			/* FMT=4: Sync Notification -> Join multicast group now! */
			h->fcc_st = FCC_SYNCING;
			(void)hub_join_multicast(h);
		} else {
			syslog(LOG_NOTICE,
			       "FCC RTCP unexpected fmt=%u pt=%u bytes=%zd group=%s:%u",
			       (unsigned int)fmt, (unsigned int)buf[1], n,
			       mstr, (unsigned int)h->mcast_port);
		}
	}
}

static struct channel_hub *get_or_create_hub(struct msd_ctx *ctx,
					     struct in_addr mcast_addr,
					     uint16_t mcast_port,
					     struct in_addr fcc_addr,
					     uint16_t fcc_port)
{
	int free_idx = -1;

	for (int i = 0; i < MAX_HUBS; i++) {
		struct channel_hub *h = &ctx->hubs[i];
		if (h->used) {
			if (h->mcast_addr.s_addr == mcast_addr.s_addr &&
			    h->mcast_port == mcast_port) {
				if (h->fcc_st == FCC_MCAST_ACTIVE && !h->mcast_joined) {
					if (hub_join_multicast(h) < 0 && h->client_count == 0) {
						hub_release_if_unused(h);
						return NULL;
					}
				}
				return h;
			}
		} else if (free_idx < 0) {
			free_idx = i;
		}
	}
	if (free_idx < 0)
		return NULL;

	struct channel_hub *h = &ctx->hubs[free_idx];
	memset(h, 0, sizeof(*h));
	h->ring = malloc(ctx->ring_bytes);
	if (!h->ring)
		return NULL;

	h->used = true;
	h->slot = (uint16_t)free_idx;
	h->ctx = ctx;
	h->mcast_addr = mcast_addr;
	h->mcast_port = mcast_port;
	h->fcc_srv_addr = fcc_addr;
	h->fcc_srv_port = fcc_port;
	h->mcast_fd = -1;
	h->igmp_fd = -1;
	h->fcc_rtp_fd = -1;
	h->fcc_rtcp_fd = -1;
	h->ring_size = ctx->ring_bytes;
	h->ring_mask = ctx->ring_bytes - 1U;

	if (ctx->enable_fcc && fcc_addr.s_addr != 0 && fcc_port > 0) {
		if (hub_start_fcc(h) < 0) {
			h->fcc_st = FCC_MCAST_ACTIVE;
			if (hub_join_multicast(h) < 0) {
				hub_release_if_unused(h);
				return NULL;
			}
		}
	} else {
		h->fcc_st = FCC_MCAST_ACTIVE;
		if (hub_join_multicast(h) < 0) {
			hub_release_if_unused(h);
			return NULL;
		}
	}
	return h;
}

static void hub_release_if_unused(struct channel_hub *h)
{
	if (!h || !h->used || h->client_count > 0)
		return;
	hub_clear_pending_tx(h);
	hub_set_mcast_paced(h, false);
	h->clients_head = NULL;
	hub_close_fcc(h, h->fcc_st == FCC_UNICAST || h->fcc_st == FCC_SYNCING);
	if (h->igmp_fd >= 0) {
		close(h->igmp_fd);
		h->igmp_fd = -1;
	}
	if (h->mcast_fd >= 0) {
		(void)epoll_ctl(h->ctx->ep_fd, EPOLL_CTL_DEL, h->mcast_fd, NULL);
		close(h->mcast_fd);
		h->mcast_fd = -1;
	}
	h->mcast_gen = 0;
	h->mcast_joined = false;
	free(h->ring);
	h->ring = NULL;
	h->used = false;
}

static bool parse_port_strict(const char *s, uint16_t *port_out)
{
	if (!s || !isdigit((unsigned char)s[0]))
		return false;
	char *endp = NULL;
	errno = 0;
	long v = strtol(s, &endp, 10);
	if (errno != 0 || !endp || *endp != '\0' || v <= 0 || v > 65535)
		return false;
	*port_out = (uint16_t)v;
	return true;
}

/* ==================== RTSP TCP-Interleaved Replay Proxy ==================== */

static bool parse_rtsp_url(const char *raw, char *host, size_t hsz,
			   uint16_t *port_out, char *uri, size_t usz)
{
	const char *p = raw;

	if (strncasecmp(p, "rtsp://", 7) == 0)
		p += 7;
	else if (*p == '/')
		p++;

	const char *slash = strchr(p, '/');
	size_t hostport_len = slash ? (size_t)(slash - p) : strlen(p);
	if (hostport_len == 0 || hostport_len >= 160U)
		return false;

	char hp[160];
	memcpy(hp, p, hostport_len);
	hp[hostport_len] = '\0';

	char *colon = strchr(hp, ':');
	uint16_t port = 554;
	if (colon) {
		*colon++ = '\0';
		if (!parse_port_strict(colon, &port))
			return false;
	}
	size_t hlen = strlen(hp);
	if (hlen == 0 || hlen >= hsz)
		return false;

	memcpy(host, hp, hlen + 1U);
	*port_out = port;
	snprintf(uri, usz, "rtsp://%s:%u%s", host, (unsigned int)port, slash ? slash : "/");
	return true;
}

static void rtsp_close(struct http_client *c)
{
	struct rtsp_proxy *r = c->rtsp;
	c->rtsp_gen = 0;
	if (!r)
		return;
	if (r->fd >= 0) {
		(void)epoll_ctl(c->ctx->ep_fd, EPOLL_CTL_DEL, r->fd, NULL);
		close(r->fd);
		r->fd = -1;
	}
	free(r->ring);
	free(r);
	c->rtsp = NULL;
}

static void rtsp_queue_cmd(struct http_client *c, const char *method,
			   const char *target_uri, const char *extra_hdrs)
{
	struct rtsp_proxy *r = c->rtsp;
	r->cseq++;
	r->tx_sent = 0;
	r->tx_len = (size_t)snprintf(r->tx_buf, sizeof(r->tx_buf),
		"%s %s RTSP/1.0\r\n"
		"CSeq: %d\r\n"
		"User-Agent: %s\r\n"
		"%s%s%s"
		"%s"
		"\r\n",
		method, target_uri, r->cseq, c->ctx->rtsp_ua,
		r->session_id[0] ? "Session: " : "",
		r->session_id[0] ? r->session_id : "",
		r->session_id[0] ? "\r\n" : "",
		extra_hdrs ? extra_hdrs : "");

	struct epoll_event ev = {
		.events = EPOLLIN | EPOLLOUT,
		.data.u64 = ep_make_token(EP_CLIENT_RTSP, c->slot, c->rtsp_gen),
	};
	(void)epoll_ctl(c->ctx->ep_fd, EPOLL_CTL_MOD, r->fd, &ev);
}

static int rtsp_connect(struct http_client *c)
{
	struct rtsp_proxy *r = c->rtsp;
	struct in_addr addr;

	if (inet_pton(AF_INET, r->host, &addr) != 1)
		return -1;

	int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;

	int one = 1;
	(void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	if (c->ctx->ucast_ifname[0]) {
		(void)setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE,
				 c->ctx->ucast_ifname,
				 (socklen_t)strlen(c->ctx->ucast_ifname));
	}

	struct sockaddr_in dst = {
		.sin_family = AF_INET,
		.sin_port = htons(r->port),
		.sin_addr = addr,
	};
	if (connect(fd, (struct sockaddr *)&dst, sizeof(dst)) < 0 && errno != EINPROGRESS) {
		close(fd);
		return -1;
	}

	uint64_t gen = next_ep_gen(c->ctx);
	struct epoll_event ev = {
		.events = EPOLLIN | EPOLLOUT,
		.data.u64 = ep_make_token(EP_CLIENT_RTSP, c->slot, gen),
	};
	if (epoll_ctl(c->ctx->ep_fd, EPOLL_CTL_ADD, fd, &ev) < 0) {
		close(fd);
		return -1;
	}

	r->fd = fd;
	r->st = RTSP_CONNECTING;
	r->rx_len = 0;
	r->tx_len = 0;
	r->tx_sent = 0;
	r->deadline_ms = mono_ms() + 8000ULL;
	c->rtsp_gen = gen;
	return 0;
}

static void rtsp_on_event(struct http_client *c, uint32_t events)
{
	struct rtsp_proxy *r = c->rtsp;
	uint64_t gen = c->rtsp_gen;
	if (!c->used || !r || r->fd < 0 || gen == 0)
		return;

	if (events & (EPOLLERR | EPOLLHUP)) {
		close_client(c);
		return;
	}

	if (r->st == RTSP_CONNECTING && (events & EPOLLOUT)) {
		int err = 0;
		socklen_t elen = sizeof(err);
		if (getsockopt(r->fd, SOL_SOCKET, SO_ERROR, &err, &elen) < 0 || err != 0) {
			close_client(c);
			return;
		}
		r->st = RTSP_OPTIONS;
		snprintf(r->setup_uri, sizeof(r->setup_uri), "%s", r->uri);
		rtsp_queue_cmd(c, "OPTIONS", r->uri, NULL);
	}

	if ((events & EPOLLOUT) && r->tx_sent < r->tx_len) {
		ssize_t n = send(r->fd, r->tx_buf + r->tx_sent,
				 r->tx_len - r->tx_sent, MSG_NOSIGNAL | MSG_DONTWAIT);
		if (n < 0) {
			if (errno != EAGAIN && errno != EWOULDBLOCK) {
				close_client(c);
				return;
			}
		} else {
			r->tx_sent += (size_t)n;
			if (r->tx_sent >= r->tx_len) {
				struct epoll_event ev = {
					.events = EPOLLIN,
					.data.u64 = ep_make_token(EP_CLIENT_RTSP, c->slot, gen),
				};
				(void)epoll_ctl(c->ctx->ep_fd, EPOLL_CTL_MOD, r->fd, &ev);
			}
		}
	}

	if (!(events & EPOLLIN))
		return;

	for (;;) {
		if (!c->used || c->rtsp != r || c->rtsp_gen != gen || r->fd < 0)
			return;
		if (r->rx_len >= sizeof(r->rx_buf) - 1U)
			break;
		ssize_t n = recv(r->fd, r->rx_buf + r->rx_len,
				 sizeof(r->rx_buf) - 1U - r->rx_len, MSG_DONTWAIT);
		if (n == 0) {
			close_client(c);
			return;
		}
		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			close_client(c);
			return;
		}
		r->rx_len += (size_t)n;
		r->rx_buf[r->rx_len] = '\0';

		size_t rx_off = 0;
		bool rtsp_dirty = false;
		while (rx_off < r->rx_len) {
			uint8_t *cur = r->rx_buf + rx_off;
			size_t avail = r->rx_len - rx_off;
			if (cur[0] == '$') {
				/* RTP/RTCP TCP interleaved frame: '$' + ch + 2B len */
				if (avail < 4U)
					break;
				uint8_t ch = cur[1];
				uint16_t flen = (uint16_t)(((uint16_t)cur[2] << 8) | cur[3]);
				if (flen > RTSP_BUF_MAX - 8U) {
					close_client(c);
					return;
				}
				if (avail < 4U + (size_t)flen)
					break;

				if (ch == 0 && flen > 0) {
					const uint8_t *pkt = cur + 4U;
					uint16_t seq = 0;
					bool has_seq = false;
					size_t hdr = strip_rtp_payload(pkt, flen, &seq, &has_seq);
					if (hdr < flen) {
						ring_write_bytes(r->ring, RTSP_RING_SIZE, r->ring_mask,
								 &r->write_pos, pkt + hdr, flen - hdr);
						rtsp_dirty = true;
					}
				}
				rx_off += 4U + (size_t)flen;
				continue;
			}

			if (rx_off > 0) {
				size_t rem = r->rx_len - rx_off;
				if (rem > 0)
					memmove(r->rx_buf, r->rx_buf + rx_off, rem);
				r->rx_len = rem;
				r->rx_buf[r->rx_len] = '\0';
				rx_off = 0;
				if (rtsp_dirty) {
					rtsp_dirty = false;
					flush_client_stream(c);
					if (!c->used || c->rtsp != r || c->rtsp_gen != gen)
						return;
				}
			}

			if (r->st == RTSP_STREAMING && r->rx_buf[0] == 0x47U) {
				ring_write_bytes(r->ring, RTSP_RING_SIZE, r->ring_mask,
						 &r->write_pos, r->rx_buf, r->rx_len);
				r->rx_len = 0;
				flush_client_stream(c);
				if (!c->used || c->rtsp != r || c->rtsp_gen != gen)
					return;
				break;
			}

			char *hdr_end = strstr((char *)r->rx_buf, "\r\n\r\n");
			if (!hdr_end)
				break;

			size_t hlen = (size_t)(hdr_end - (char *)r->rx_buf) + 4U;
			int status_code = 0;
			(void)sscanf((char *)r->rx_buf, "RTSP/%*s %d", &status_code);

			size_t content_len = 0;
			char location[512] = "";
			char *line = (char *)r->rx_buf;
			while (line < hdr_end) {
				char *nl = strstr(line, "\r\n");
				if (!nl || nl > hdr_end)
					break;
				if (strncasecmp(line, "Content-Length:", 15) == 0) {
					content_len = (size_t)strtoul(line + 15, NULL, 10);
				} else if (strncasecmp(line, "Location:", 9) == 0) {
					const char *v = line + 9;
					while (*v == ' ') v++;
					size_t l = (size_t)(nl - v);
					if (l >= sizeof(location)) l = sizeof(location) - 1U;
					memcpy(location, v, l);
					location[l] = '\0';
				} else if (strncasecmp(line, "Session:", 8) == 0) {
					const char *v = line + 8;
					while (*v == ' ') v++;
					size_t l = (size_t)(nl - v);
					const char *semi = memchr(v, ';', l);
					if (semi) l = (size_t)(semi - v);
					if (l >= sizeof(r->session_id)) l = sizeof(r->session_id) - 1U;
					memcpy(r->session_id, v, l);
					r->session_id[l] = '\0';
				}
				line = nl + 2;
			}

			if (r->rx_len < hlen + content_len)
				break;

			/* Handle 301/302 Redirect from IPTV EPG/EDS */
			if ((status_code == 301 || status_code == 302) && location[0] && r->redirects < 4) {
				r->redirects++;
				c->rtsp_gen = 0;
				(void)epoll_ctl(c->ctx->ep_fd, EPOLL_CTL_DEL, r->fd, NULL);
				close(r->fd);
				r->fd = -1;
				r->session_id[0] = '\0';
				if (!parse_rtsp_url(location, r->host, sizeof(r->host),
						    &r->port, r->uri, sizeof(r->uri)) ||
				    rtsp_connect(c) < 0) {
					close_client(c);
					return;
				}
				return;
			}

			if (status_code < 200 || status_code >= 300) {
				close_client(c);
				return;
			}

			/* Extract a=control track if SDP returned on DESCRIBE */
			if (r->st == RTSP_DESCRIBE && content_len > 0) {
				char *sdp = (char *)r->rx_buf + hlen;
				char saved = sdp[content_len];
				sdp[content_len] = '\0';
				char *ctrl = strstr(sdp, "a=control:");
				if (ctrl) {
					ctrl += 10;
					while (*ctrl == ' ') ctrl++;
					char *eol = strpbrk(ctrl, "\r\n");
					size_t cl = eol ? (size_t)(eol - ctrl) : strlen(ctrl);
					if (cl > 0 && cl < 256U && ctrl[0] != '*') {
						if (strncasecmp(ctrl, "rtsp://", 7) == 0) {
							snprintf(r->setup_uri, sizeof(r->setup_uri), "%.*s", (int)cl, ctrl);
						} else {
							char base[512];
							snprintf(base, sizeof(base), "%s", r->uri);
							char *q = strchr(base, '?');
							if (q) *q = '\0';
							size_t base_max = sizeof(r->setup_uri) - cl - 2U;
							snprintf(r->setup_uri, sizeof(r->setup_uri), "%.*s/%.*s",
								 (int)base_max, base, (int)cl, ctrl);
						}
					}
				}
				sdp[content_len] = saved;
			}

			size_t total = hlen + content_len;
			memmove(r->rx_buf, r->rx_buf + total, r->rx_len - total);
			r->rx_len -= total;
			r->rx_buf[r->rx_len] = '\0';

			if (r->st == RTSP_OPTIONS) {
				r->st = RTSP_DESCRIBE;
				rtsp_queue_cmd(c, "DESCRIBE", r->uri, "Accept: application/sdp\r\n");
			} else if (r->st == RTSP_DESCRIBE) {
				r->st = RTSP_SETUP;
				rtsp_queue_cmd(c, "SETUP", r->setup_uri,
					       "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n");
			} else if (r->st == RTSP_SETUP) {
				r->st = RTSP_PLAY;
				rtsp_queue_cmd(c, "PLAY", r->uri, "Range: npt=0.000-\r\n");
			} else if (r->st == RTSP_PLAY) {
				r->st = RTSP_STREAMING;
				r->deadline_ms = 0;
			}
		}

		if (rx_off > 0) {
			size_t rem = r->rx_len - rx_off;
			if (rem > 0)
				memmove(r->rx_buf, r->rx_buf + rx_off, rem);
			r->rx_len = rem;
			r->rx_buf[r->rx_len] = '\0';
		}
		if (rtsp_dirty) {
			flush_client_stream(c);
			if (!c->used || c->rtsp != r || c->rtsp_gen != gen)
				return;
		}
	}
}

/* ==================== HTTP Server & Stream Fan-Out ==================== */

static void send_http_error(struct http_client *c, int code, const char *msg)
{
	c->mode = CLI_STATIC_RESP;
	c->hdr_sent = 0;
	c->hdr_len = (size_t)snprintf(c->hdr_buf, sizeof(c->hdr_buf),
		"HTTP/1.1 %d %s\r\n"
		"Content-Type: text/plain; charset=utf-8\r\n"
		"Content-Length: %zu\r\n"
		"Connection: close\r\n\r\n%s",
		code, msg, strlen(msg), msg);
	ep_update_client(c, EPOLLOUT);
}

static void buf_appendf(char *buf, size_t cap, size_t *pos, const char *fmt, ...)
{
	if (*pos >= cap)
		return;
	size_t rem = cap - *pos;
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf + *pos, rem, fmt, ap);
	va_end(ap);
	if (n <= 0)
		return;
	if ((size_t)n >= rem)
		*pos = cap - 1U;
	else
		*pos += (size_t)n;
}

static void json_append_escaped(char *buf, size_t cap, size_t *pos, const char *s)
{
	if (!s)
		return;
	for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
		unsigned char ch = *p;
		switch (ch) {
		case '"':  buf_appendf(buf, cap, pos, "\\\""); break;
		case '\\': buf_appendf(buf, cap, pos, "\\\\"); break;
		case '\b': buf_appendf(buf, cap, pos, "\\b"); break;
		case '\f': buf_appendf(buf, cap, pos, "\\f"); break;
		case '\n': buf_appendf(buf, cap, pos, "\\n"); break;
		case '\r': buf_appendf(buf, cap, pos, "\\r"); break;
		case '\t': buf_appendf(buf, cap, pos, "\\t"); break;
		default:
			if (ch < 0x20U)
				buf_appendf(buf, cap, pos, "\\u%04x", (unsigned int)ch);
			else if (*pos + 1U < cap) {
				buf[(*pos)++] = (char)ch;
				buf[*pos] = '\0';
			}
			break;
		}
	}
}

static char *render_status_payload(struct msd_ctx *ctx, bool as_html, size_t *out_len)
{
	size_t cap = 16384U;
	char *buf = malloc(cap);
	if (!buf)
		return NULL;
	buf[0] = '\0';
	size_t pos = 0;
	uint64_t now = mono_ms();
	uint64_t up_sec = (now - ctx->start_ms) / 1000ULL;

	int active_hubs = 0;
	uint32_t total_kbps = 0;
	for (int i = 0; i < MAX_HUBS; i++) {
		if (ctx->hubs[i].used) {
			active_hubs++;
			total_kbps += ctx->hubs[i].bitrate_kbps;
		}
	}

	const char *eff_igmp_json = ctx->igmp_ifname[0] ? ctx->igmp_ifname : ctx->mcast_ifname;

	if (!as_html) {
		buf_appendf(buf, cap, &pos,
			"{\"running\":true,\"pid\":%d,\"uptime\":%" PRIu64 ",\"port\":%u,\"mcast_iface\":\"",
			(int)getpid(), up_sec, (unsigned int)ctx->bind_port);
		json_append_escaped(buf, cap, &pos, ctx->mcast_ifname);
		buf_appendf(buf, cap, &pos, "\",\"igmp_iface\":\"");
		json_append_escaped(buf, cap, &pos, eff_igmp_json);
		buf_appendf(buf, cap, &pos, "\",\"ucast_iface\":\"");
		json_append_escaped(buf, cap, &pos, ctx->ucast_ifname);
		buf_appendf(buf, cap, &pos,
			"\",\"ring_kb\":%zu,\"precache_kb\":%zu,"
			"\"active_channels\":%d,\"active_clients\":%d,\"total_kbps\":%u,\"channels\":[",
			ctx->ring_bytes / 1024U, ctx->precache_bytes / 1024U,
			active_hubs, ctx->active_clients, total_kbps);

		int first = 1;
		for (int i = 0; i < MAX_HUBS && pos + 512U < cap; i++) {
			struct channel_hub *h = &ctx->hubs[i];
			if (!h->used)
				continue;
			char mstr[INET_ADDRSTRLEN];
			inet_ntop(AF_INET, &h->mcast_addr, mstr, sizeof(mstr));
			const char *fcc_lbl = (h->fcc_st == FCC_UNICAST || h->fcc_st == FCC_REQ_SENT) ? "fcc_burst" :
					      (h->fcc_st == FCC_SYNCING ? "fcc_sync" : "multicast");
			buf_appendf(buf, cap, &pos,
				"%s{\"group\":\"%s:%u\",\"mode\":\"%s\",\"clients\":%d,"
				"\"kbps\":%u,\"bytes\":%" PRIu64 "}",
				first ? "" : ",", mstr, (unsigned int)h->mcast_port,
				fcc_lbl, h->client_count, h->bitrate_kbps, h->total_bytes);
			first = 0;
		}

		buf_appendf(buf, cap, &pos, "],\"clients\":[");
		first = 1;
		for (int i = 0; i < ctx->max_clients && pos + 512U < cap; i++) {
			struct http_client *c = &ctx->clients[i];
			if (!c->used || (c->mode != CLI_HUB_STREAM && c->mode != CLI_RTSP_STREAM))
				continue;
			char pstr[INET_ADDRSTRLEN];
			inet_ntop(AF_INET, &c->peer.sin_addr, pstr, sizeof(pstr));
			buf_appendf(buf, cap, &pos, "%s{\"ip\":\"%s\",\"stream\":\"",
				    first ? "" : ",", pstr);
			json_append_escaped(buf, cap, &pos, c->req_label);
			buf_appendf(buf, cap, &pos,
				"\",\"type\":\"%s\",\"uptime\":%" PRIu64 ",\"bytes\":%" PRIu64 "}",
				c->mode == CLI_RTSP_STREAM ? "rtsp" : "mcast",
				(uint64_t)((now - c->connected_ms) / 1000U), c->bytes_sent);
			first = 0;
		}
		buf_appendf(buf, cap, &pos, "]}\n");
	} else {
		buf_appendf(buf, cap, &pos,
			"<!doctype html><html><head><meta charset='utf-8'>"
			"<title>zte-iptv-msd Status</title>"
			"<style>body{font-family:system-ui,sans-serif;max-width:860px;margin:24px auto;padding:0 16px}"
			"table{width:100%%;border-collapse:collapse;margin-top:12px}"
			"th,td{border:1px solid #ddd;padding:8px;text-align:left;font-size:14px}</style></head><body>"
			"<h2>zte-iptv-msd Stream Hub</h2>"
			"<p>Uptime: %" PRIu64 "s &middot; Multicast IF: <b>%s</b> &middot; IGMP IF: <b>%s</b> &middot; Unicast/FCC IF: <b>%s</b> "
			"&middot; Active Channels: <b>%d</b> &middot; Clients: <b>%d</b> &middot; Bitrate: <b>%.2f Mbps</b></p>"
			"<table><tr><th>Channel / Target</th><th>State</th><th>Clients</th><th>Bitrate</th><th>Transferred</th></tr>",
			up_sec, ctx->mcast_ifname[0] ? ctx->mcast_ifname : "any",
			eff_igmp_json[0] ? eff_igmp_json : "any",
			ctx->ucast_ifname[0] ? ctx->ucast_ifname : "any",
			active_hubs, ctx->active_clients, (double)total_kbps / 1000.0);

		for (int i = 0; i < MAX_HUBS && pos + 512U < cap; i++) {
			struct channel_hub *h = &ctx->hubs[i];
			if (!h->used)
				continue;
			char mstr[INET_ADDRSTRLEN];
			inet_ntop(AF_INET, &h->mcast_addr, mstr, sizeof(mstr));
			buf_appendf(buf, cap, &pos,
				"<tr><td>%s:%u</td><td>%s</td><td>%d</td><td>%.2f Mbps</td><td>%.2f MiB</td></tr>",
				mstr, (unsigned int)h->mcast_port,
				h->fcc_st == FCC_MCAST_ACTIVE ? "Multicast" : "FCC Fast-Burst",
				h->client_count, (double)h->bitrate_kbps / 1000.0,
				(double)h->total_bytes / 1048576.0);
		}
		buf_appendf(buf, cap, &pos, "</table></body></html>\n");
	}

	*out_len = pos;
	return buf;
}

static void align_precache_ts(const uint8_t *ring, size_t ring_mask,
			      uint64_t *read_pos, uint64_t write_pos)
{
	uint64_t max_scan = write_pos > *read_pos ? (write_pos - *read_pos) : 0;
	if (max_scan > 376ULL)
		max_scan = 376ULL;
	for (uint64_t i = 0; i + 188ULL < max_scan; i++) {
		uint64_t p = *read_pos + i;
		if (ring[p & ring_mask] == 0x47U && ring[(p + 188ULL) & ring_mask] == 0x47U) {
			*read_pos = p;
			return;
		}
	}
}

static void flush_client_stream(struct http_client *c)
{
	if (!c->used || c->fd < 0)
		return;

	if (c->mode == CLI_STATIC_RESP) {
		while (c->hdr_sent < c->hdr_len ||
		       (c->static_body && c->static_sent < c->static_len)) {
			struct iovec iov[2];
			int iovcnt = 0;
			size_t hdr_rem = c->hdr_len - c->hdr_sent;
			size_t body_rem = (c->static_body && c->static_sent < c->static_len)
					  ? (c->static_len - c->static_sent) : 0;
			if (hdr_rem > 0) {
				iov[iovcnt].iov_base = c->hdr_buf + c->hdr_sent;
				iov[iovcnt].iov_len = hdr_rem;
				iovcnt++;
			}
			if (body_rem > 0) {
				iov[iovcnt].iov_base = c->static_body + c->static_sent;
				iov[iovcnt].iov_len = body_rem;
				iovcnt++;
			}
			struct msghdr msg = {
				.msg_iov = iov,
				.msg_iovlen = (size_t)iovcnt,
			};
			ssize_t n = sendmsg(c->fd, &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
			if (n <= 0) {
				if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
					ep_update_client(c, EPOLLIN | EPOLLOUT | EPOLLRDHUP);
					return;
				}
				close_client(c);
				return;
			}
			size_t rem = (size_t)n;
			if (hdr_rem > 0) {
				size_t adv = rem < hdr_rem ? rem : hdr_rem;
				c->hdr_sent += adv;
				rem -= adv;
			}
			if (rem > 0 && body_rem > 0) {
				size_t adv = rem < body_rem ? rem : body_rem;
				c->static_sent += adv;
			}
		}
		close_client(c);
		return;
	}

	uint8_t *ring = NULL;
	size_t ring_size = 0, ring_mask = 0;
	uint64_t write_pos = 0;
	bool steady_mcast = false;

	if (c->mode == CLI_HUB_STREAM && c->hub) {
		ring = c->hub->ring;
		ring_size = c->hub->ring_size;
		ring_mask = c->hub->ring_mask;
		write_pos = c->hub->write_pos;
		steady_mcast = (c->hub->fcc_st == FCC_OFF ||
				c->hub->fcc_st == FCC_MCAST_ACTIVE);
	} else if (c->mode == CLI_RTSP_STREAM && c->rtsp) {
		ring = c->rtsp->ring;
		ring_size = RTSP_RING_SIZE;
		ring_mask = c->rtsp->ring_mask;
		write_pos = c->rtsp->write_pos;
	} else {
		return;
	}

	if (write_pos > c->read_pos && (write_pos - c->read_pos) > ring_size) {
		if (c->ctx->drop_slow && c->bytes_sent > 0) {
			close_client(c);
			return;
		}
		c->read_pos = write_pos - (ring_size / 2U);
		align_precache_ts(ring, ring_mask, &c->read_pos, write_pos);
	}

	bool sent_any = false;
	while (c->hdr_sent < c->hdr_len || c->read_pos < write_pos) {
		struct iovec iov[3];
		int iovcnt = 0;
		size_t hdr_rem = c->hdr_len - c->hdr_sent;
		size_t avail = c->read_pos < write_pos ? (size_t)(write_pos - c->read_pos) : 0;
		size_t to_send = avail > TX_CHUNK_MAX ? TX_CHUNK_MAX : avail;

		if (hdr_rem > 0) {
			iov[iovcnt].iov_base = c->hdr_buf + c->hdr_sent;
			iov[iovcnt].iov_len = hdr_rem;
			iovcnt++;
		}
		if (to_send > 0) {
			size_t off = (size_t)(c->read_pos & ring_mask);
			size_t first = ring_size - off;
			if (first >= to_send) {
				iov[iovcnt].iov_base = ring + off;
				iov[iovcnt].iov_len = to_send;
				iovcnt++;
			} else {
				iov[iovcnt].iov_base = ring + off;
				iov[iovcnt].iov_len = first;
				iovcnt++;
				iov[iovcnt].iov_base = ring;
				iov[iovcnt].iov_len = to_send - first;
				iovcnt++;
			}
		}

		int flags = MSG_NOSIGNAL | MSG_DONTWAIT;
		/*
		 * Pack full-MSS TCP segments during multi-chunk bursts and steady-state
		 * multicast streaming; keep first-frame precache & FCC bursts un-corked
		 * for instant channel switching.
		 */
		if (avail > to_send ||
		    (steady_mcast && hdr_rem == 0 && c->bytes_sent > 0))
			flags |= MSG_MORE;

		struct msghdr msg = {
			.msg_iov = iov,
			.msg_iovlen = (size_t)iovcnt,
		};
		ssize_t n = sendmsg(c->fd, &msg, flags);
		if (n <= 0) {
			if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
				if (sent_any)
					c->last_active_ms = mono_ms();
				ep_update_client(c, EPOLLIN | EPOLLOUT | EPOLLRDHUP);
				return;
			}
			close_client(c);
			return;
		}
		sent_any = true;
		size_t rem = (size_t)n;
		if (hdr_rem > 0) {
			size_t adv = rem < hdr_rem ? rem : hdr_rem;
			c->hdr_sent += adv;
			rem -= adv;
		}
		if (rem > 0) {
			c->read_pos += (uint64_t)rem;
			c->bytes_sent += (uint64_t)rem;
		}
	}

	if (sent_any)
		c->last_active_ms = mono_ms();
	ep_update_client(c, EPOLLIN | EPOLLRDHUP);
}

static bool extract_query_param(const char *query, const char *key,
				char *out, size_t out_sz)
{
	if (!query || !*query)
		return false;
	size_t klen = strlen(key);
	const char *p = query;
	while (*p) {
		if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
			p += klen + 1U;
			const char *amp = strchr(p, '&');
			size_t vlen = amp ? (size_t)(amp - p) : strlen(p);
			if (vlen >= out_sz)
				vlen = out_sz - 1U;
			memcpy(out, p, vlen);
			out[vlen] = '\0';
			return true;
		}
		const char *amp = strchr(p, '&');
		if (!amp)
			break;
		p = amp + 1U;
	}
	return false;
}

static bool parse_ip_port(const char *s, struct in_addr *ip_out, uint16_t *port_out)
{
	if (!s || !*s)
		return false;
	if (*s == '@')
		s++;
	if (strlen(s) >= 96U)
		return false;
	char tmp[96];
	snprintf(tmp, sizeof(tmp), "%s", s);
	char *colon = strchr(tmp, ':');
	if (!colon)
		return false;
	*colon++ = '\0';
	uint16_t p = 0;
	if (!parse_port_strict(colon, &p))
		return false;
	if (inet_pton(AF_INET, tmp, ip_out) != 1)
		return false;
	*port_out = p;
	return true;
}

static void handle_http_request(struct http_client *c)
{
	char method[16] = "", url[1024] = "";
	if (sscanf(c->req_buf, "%15s %1023s", method, url) != 2) {
		send_http_error(c, 400, "Bad Request\n");
		return;
	}

	bool is_head = (strcasecmp(method, "HEAD") == 0);
	if (!is_head && strcasecmp(method, "GET") != 0) {
		send_http_error(c, 405, "Method Not Allowed\n");
		return;
	}

	char path[1024];
	snprintf(path, sizeof(path), "%s", url);
	char *query = strchr(path, '?');
	if (query)
		*query++ = '\0';

	if (c->ctx->token[0]) {
		char qtok[96] = "";
		if ((!extract_query_param(query, "token", qtok, sizeof(qtok)) &&
		     !extract_query_param(query, "r2h-token", qtok, sizeof(qtok))) ||
		    strcmp(qtok, c->ctx->token) != 0) {
			send_http_error(c, 403, "Forbidden (Invalid Token)\n");
			return;
		}
	}

	if (strcmp(path, "/status") == 0 || strcmp(path, "/status.json") == 0) {
		bool html = (strcmp(path, "/status") == 0);
		size_t blen = 0;
		c->static_body = render_status_payload(c->ctx, html, &blen);
		if (!c->static_body) {
			send_http_error(c, 500, "Out of memory\n");
			return;
		}
		c->static_len = is_head ? 0 : blen;
		c->static_sent = 0;
		c->mode = CLI_STATIC_RESP;
		c->hdr_sent = 0;
		c->hdr_len = (size_t)snprintf(c->hdr_buf, sizeof(c->hdr_buf),
			"HTTP/1.1 200 OK\r\n"
			"Content-Type: %s; charset=utf-8\r\n"
			"Cache-Control: no-store\r\n"
			"Content-Length: %zu\r\n"
			"Connection: close\r\n\r\n",
			html ? "text/html" : "application/json", blen);
		flush_client_stream(c);
		return;
	}

	/* Route 1: /udp/<ip:port>, /rtp/<ip:port>, or /fcc/<fcc_ip:port>/<mcast_ip:port> */
	if (strncmp(path, "/udp/", 5) == 0 || strncmp(path, "/rtp/", 5) == 0 ||
	    strncmp(path, "/fcc/", 5) == 0) {
		struct in_addr m_ip = { .s_addr = 0 }, f_ip = c->ctx->def_fcc_addr;
		uint16_t m_port = 0, f_port = c->ctx->def_fcc_port;

		if (strncmp(path, "/fcc/", 5) == 0) {
			const char *rest = path + 5;
			const char *slash = strchr(rest, '/');
			if (!slash) {
				send_http_error(c, 400, "Invalid /fcc/<srv>/<mcast> URL\n");
				return;
			}
			char fpart[96];
			size_t fl = (size_t)(slash - rest);
			if (fl >= sizeof(fpart)) fl = sizeof(fpart) - 1U;
			memcpy(fpart, rest, fl);
			fpart[fl] = '\0';
			if (!parse_ip_port(fpart, &f_ip, &f_port) ||
			    !parse_ip_port(slash + 1, &m_ip, &m_port)) {
				send_http_error(c, 400, "Invalid FCC or multicast address\n");
				return;
			}
		} else {
			if (!parse_ip_port(path + 5, &m_ip, &m_port)) {
				send_http_error(c, 400, "Expected /rtp/<group_ip>:<port>\n");
				return;
			}
			char fcc_q[96] = "";
			if (extract_query_param(query, "fcc", fcc_q, sizeof(fcc_q)))
				(void)parse_ip_port(fcc_q, &f_ip, &f_port);
		}

		if ((ntohl(m_ip.s_addr) & 0xf0000000U) != 0xe0000000U) {
			send_http_error(c, 400, "Address is not an IPv4 multicast group\n");
			return;
		}

		if (is_head) {
			c->mode = CLI_STATIC_RESP;
			c->hdr_len = (size_t)snprintf(c->hdr_buf, sizeof(c->hdr_buf),
				"HTTP/1.1 200 OK\r\nContent-Type: video/mp2t\r\nConnection: close\r\n\r\n");
			flush_client_stream(c);
			return;
		}

		struct channel_hub *h = get_or_create_hub(c->ctx, m_ip, m_port, f_ip, f_port);
		if (!h) {
			send_http_error(c, 503, "Unable to join multicast stream\n");
			return;
		}

		hub_attach_client(h, c);
		c->mode = CLI_HUB_STREAM;
		{
			char mstr[INET_ADDRSTRLEN];
			inet_ntop(AF_INET, &m_ip, mstr, sizeof(mstr));
			if (strncmp(path, "/fcc/", 5) == 0 && f_ip.s_addr != 0 && f_port > 0) {
				char fstr[INET_ADDRSTRLEN];
				inet_ntop(AF_INET, &f_ip, fstr, sizeof(fstr));
				snprintf(c->req_label, sizeof(c->req_label), "%s:%u/%s:%u",
					 fstr, (unsigned int)f_port, mstr, (unsigned int)m_port);
			} else {
				snprintf(c->req_label, sizeof(c->req_label), "%s:%u",
					 mstr, (unsigned int)m_port);
			}
		}

		uint64_t avail = h->write_pos > h->ring_size ? h->ring_size : h->write_pos;
		uint64_t back = avail < c->ctx->precache_bytes ? avail : c->ctx->precache_bytes;
		c->read_pos = h->write_pos - back;
		if (back >= 376ULL)
			align_precache_ts(h->ring, h->ring_mask, &c->read_pos, h->write_pos);

		c->hdr_sent = 0;
		c->hdr_len = (size_t)snprintf(c->hdr_buf, sizeof(c->hdr_buf),
			"HTTP/1.1 200 OK\r\n"
			"Server: zte-iptv-msd/1.0\r\n"
			"Content-Type: video/mp2t\r\n"
			"Cache-Control: no-cache, no-store\r\n"
			"Pragma: no-cache\r\n"
			"TransferMode.DLNA.ORG: Streaming\r\n"
			"Connection: close\r\n\r\n");
		flush_client_stream(c);
		return;
	}

	/* Route 2: /rtsp/<host>[:<port>]/<path>[?<query>] */
	if (strncmp(path, "/rtsp/", 6) == 0 && c->ctx->enable_rtsp) {
		char full_target[HTTP_REQ_MAX];
		if (query && *query)
			snprintf(full_target, sizeof(full_target), "%.1024s?%.900s", path + 6, query);
		else
			snprintf(full_target, sizeof(full_target), "%.1900s", path + 6);

		struct rtsp_proxy *r = calloc(1, sizeof(*r));
		if (!r) {
			send_http_error(c, 500, "Out of memory\n");
			return;
		}
		r->fd = -1;
		r->ring = malloc(RTSP_RING_SIZE);
		r->ring_mask = RTSP_RING_SIZE - 1U;
		if (!r->ring || !parse_rtsp_url(full_target, r->host, sizeof(r->host),
						&r->port, r->uri, sizeof(r->uri))) {
			free(r->ring);
			free(r);
			send_http_error(c, 400, "Invalid RTSP target URL\n");
			return;
		}

		c->rtsp = r;
		if (rtsp_connect(c) < 0) {
			rtsp_close(c);
			send_http_error(c, 502, "Failed connecting to upstream RTSP server\n");
			return;
		}

		c->mode = CLI_RTSP_STREAM;
		c->read_pos = 0;
		snprintf(c->req_label, sizeof(c->req_label), "rtsp://%.75s:%u", r->host, (unsigned int)r->port);
		c->hdr_sent = 0;
		c->hdr_len = (size_t)snprintf(c->hdr_buf, sizeof(c->hdr_buf),
			"HTTP/1.1 200 OK\r\n"
			"Server: zte-iptv-msd/1.0\r\n"
			"Content-Type: video/mp2t\r\n"
			"Cache-Control: no-cache\r\n"
			"Connection: close\r\n\r\n");
		flush_client_stream(c);
		return;
	}

	send_http_error(c, 404, "Not Found. Use /rtp/<group>:<port>, /udp/<group>:<port>, /rtsp/..., or /status\n");
}

static void on_client_http_event(struct http_client *c, uint32_t events)
{
	if (events & (EPOLLERR | EPOLLHUP | EPOLLRDHUP)) {
		close_client(c);
		return;
	}

	if (c->mode == CLI_READING_REQ && (events & EPOLLIN)) {
		ssize_t n = recv(c->fd, c->req_buf + c->req_len,
				 sizeof(c->req_buf) - 1U - c->req_len, MSG_DONTWAIT);
		if (n <= 0) {
			if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
				return;
			close_client(c);
			return;
		}
		c->req_len += (size_t)n;
		c->req_buf[c->req_len] = '\0';
		if (strstr(c->req_buf, "\r\n\r\n") || strstr(c->req_buf, "\n\n")) {
			handle_http_request(c);
			return;
		}
		if (c->req_len >= sizeof(c->req_buf) - 1U) {
			send_http_error(c, 414, "Request Header Too Large\n");
			return;
		}
	} else if (events & EPOLLIN) {
		/* Detect client disconnect during streaming */
		char tmp[64];
		ssize_t n = recv(c->fd, tmp, sizeof(tmp), MSG_DONTWAIT);
		if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
			close_client(c);
			return;
		}
	}

	if (events & EPOLLOUT)
		flush_client_stream(c);
}

static void close_client(struct http_client *c)
{
	if (!c || !c->used)
		return;
	c->http_gen = 0;
	if (c->fd >= 0) {
		(void)epoll_ctl(c->ctx->ep_fd, EPOLL_CTL_DEL, c->fd, NULL);
		close(c->fd);
		c->fd = -1;
	}
	if (c->hub) {
		struct channel_hub *h = c->hub;
		hub_detach_client(h, c);
		hub_release_if_unused(h);
	}
	if (c->rtsp)
		rtsp_close(c);
	free(c->static_body);
	c->static_body = NULL;
	c->used = false;
	if (c->ctx->active_clients > 0)
		c->ctx->active_clients--;
}

static void on_accept(struct msd_ctx *ctx)
{
	for (;;) {
		struct sockaddr_in peer;
		socklen_t plen = sizeof(peer);
		int fd = accept4(ctx->listen_fd, (struct sockaddr *)&peer, &plen,
				 SOCK_NONBLOCK | SOCK_CLOEXEC);
		if (fd < 0)
			break;

		int slot = -1;
		for (int i = 0; i < ctx->max_clients; i++) {
			if (!ctx->clients[i].used) {
				slot = i;
				break;
			}
		}
		if (slot < 0) {
			static const char busy[] = "HTTP/1.1 503 Max Clients Reached\r\nConnection: close\r\n\r\n";
			(void)send(fd, busy, sizeof(busy) - 1U, MSG_NOSIGNAL | MSG_DONTWAIT);
			close(fd);
			continue;
		}

		int one = 1;
		(void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
		int sndbuf = 524288;
		(void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
#ifdef TCP_NOTSENT_LOWAT
		int lowat = 32768;
		(void)setsockopt(fd, IPPROTO_TCP, TCP_NOTSENT_LOWAT, &lowat, sizeof(lowat));
#endif

		struct http_client *c = &ctx->clients[slot];
		memset(c, 0, sizeof(*c));
		c->used = true;
		c->slot = (uint16_t)slot;
		c->ctx = ctx;
		c->mode = CLI_READING_REQ;
		c->fd = fd;
		c->peer = peer;
		c->connected_ms = mono_ms();
		c->last_active_ms = c->connected_ms;
		c->http_gen = next_ep_gen(ctx);
		c->ep_events = EPOLLIN | EPOLLRDHUP;

		struct epoll_event ev = {
			.events = c->ep_events,
			.data.u64 = ep_make_token(EP_CLIENT_HTTP, c->slot, c->http_gen),
		};
		if (epoll_ctl(ctx->ep_fd, EPOLL_CTL_ADD, fd, &ev) < 0) {
			close(fd);
			c->fd = -1;
			c->http_gen = 0;
			c->used = false;
			continue;
		}
		ctx->active_clients++;
	}
}

static void write_status_file(struct msd_ctx *ctx)
{
	if (!ctx->status_path || !*ctx->status_path)
		return;
	size_t len = 0;
	char *json = render_status_payload(ctx, false, &len);
	if (!json)
		return;

	char tmp[256];
	snprintf(tmp, sizeof(tmp), "%s.tmp", ctx->status_path);
	FILE *fp = fopen(tmp, "w");
	if (fp) {
		(void)fwrite(json, 1, len, fp);
		fclose(fp);
		(void)rename(tmp, ctx->status_path);
	}
	free(json);
}

static void on_timer_tick(struct msd_ctx *ctx)
{
	uint64_t exp = 0;
	if (read(ctx->tmr_fd, &exp, sizeof(exp)) < 0)
		return;

	uint64_t now = mono_ms();
	uint64_t dt_ms = now > ctx->last_rate_ms ? (now - ctx->last_rate_ms) : 0;

	/* 1. FCC timeouts & periodic IGMP rejoin + bitrate window */
	for (int i = 0; i < MAX_HUBS; i++) {
		struct channel_hub *h = &ctx->hubs[i];
		if (!h->used)
			continue;

		if (h->fcc_st == FCC_REQ_SENT && now >= h->fcc_fallback_ms) {
			/* FCC server did not answer within 450ms -> immediate multicast fallback */
			hub_close_fcc(h, false);
			h->fcc_st = FCC_MCAST_ACTIVE;
			if (hub_join_multicast(h) < 0) {
				h->join_fail_count++;
				h->next_join_retry_ms = now + 2000ULL;
			}
		} else if (h->fcc_st == FCC_UNICAST && now >= h->fcc_start_ms + 1200ULL) {
			/* Proactively join multicast if FMT=4 sync wasn't sent yet */
			h->fcc_st = FCC_SYNCING;
			(void)hub_join_multicast(h);
		} else if ((h->fcc_st == FCC_UNICAST || h->fcc_st == FCC_SYNCING) &&
			   now >= h->fcc_start_ms + ctx->fcc_timeout_ms) {
			hub_close_fcc(h, true);
			h->fcc_st = FCC_MCAST_ACTIVE;
			if (hub_join_multicast(h) < 0) {
				h->join_fail_count++;
				h->next_join_retry_ms = now + 2000ULL;
			}
		}

		/* Recover or retire a hub that failed multicast join (e.g. after FCC fallback) */
		if (h->fcc_st == FCC_MCAST_ACTIVE && !h->mcast_joined &&
		    (h->next_join_retry_ms == 0 || now >= h->next_join_retry_ms)) {
			if (hub_join_multicast(h) < 0) {
				h->join_fail_count++;
				if (h->join_fail_count >= 5) {
					char mstr[INET_ADDRSTRLEN];
					inet_ntop(AF_INET, &h->mcast_addr, mstr, sizeof(mstr));
					syslog(LOG_WARNING,
					       "retiring dead channel %s:%u after %d failed multicast joins",
					       mstr, (unsigned int)h->mcast_port, h->join_fail_count);
					for (int ci = 0; ci < ctx->max_clients; ci++) {
						struct http_client *cl = &ctx->clients[ci];
						if (cl->used && cl->hub == h)
							close_client(cl);
					}
					if (h->used && h->client_count == 0)
						hub_release_if_unused(h);
					continue;
				}
				h->next_join_retry_ms = now + 2000ULL;
			}
		}

		if (ctx->rejoin_sec > 0 && h->mcast_joined && h->mcast_fd >= 0 &&
		    now >= h->next_rejoin_ms) {
			refresh_iface_indices(ctx);
			struct group_req gr;
			memset(&gr, 0, sizeof(gr));
			gr.gr_interface = ctx->mcast_ifindex > 0 ? (uint32_t)ctx->mcast_ifindex : 0U;
			struct sockaddr_in *gsin = (struct sockaddr_in *)&gr.gr_group;
			gsin->sin_family = AF_INET;
			gsin->sin_addr = h->mcast_addr;
			(void)setsockopt(h->mcast_fd, IPPROTO_IP, MCAST_LEAVE_GROUP, &gr, sizeof(gr));
			bool rejoined = (setsockopt(h->mcast_fd, IPPROTO_IP, MCAST_JOIN_GROUP, &gr, sizeof(gr)) == 0 ||
					 errno == EADDRINUSE);
			if (!rejoined) {
				struct ip_mreqn mr;
				memset(&mr, 0, sizeof(mr));
				mr.imr_multiaddr = h->mcast_addr;
				mr.imr_ifindex = ctx->mcast_ifindex;
				rejoined = (setsockopt(h->mcast_fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mr, sizeof(mr)) == 0 ||
					    errno == EADDRINUSE);
			}
			if (!rejoined) {
				h->mcast_joined = false;
				h->join_fail_count = 1;
				h->next_join_retry_ms = now + 2000ULL;
			}
			if (h->igmp_fd >= 0 && ctx->igmp_ifindex > 0) {
				struct ip_mreqn mr;
				memset(&mr, 0, sizeof(mr));
				mr.imr_multiaddr = h->mcast_addr;
				mr.imr_ifindex = ctx->igmp_ifindex;
				(void)setsockopt(h->igmp_fd, IPPROTO_IP, IP_DROP_MEMBERSHIP, &mr, sizeof(mr));
				(void)setsockopt(h->igmp_fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mr, sizeof(mr));
			} else if (h->igmp_fd < 0) {
				(void)hub_join_igmp_control(h);
			}
			h->next_rejoin_ms = now + (uint64_t)ctx->rejoin_sec * 1000ULL;
		}

		if (dt_ms >= 1500ULL) {
			h->bitrate_kbps = (uint32_t)((h->window_bytes * 8ULL) / dt_ms);
			h->window_bytes = 0;
		}
	}

	/* 2. Client request & RTSP handshake timeouts */
	for (int i = 0; i < ctx->max_clients; i++) {
		struct http_client *c = &ctx->clients[i];
		if (!c->used)
			continue;
		if (c->mode == CLI_READING_REQ && now > c->connected_ms + 5000ULL) {
			close_client(c);
			continue;
		}
		if (c->mode == CLI_RTSP_STREAM && c->rtsp &&
		    c->rtsp->deadline_ms > 0 && now > c->rtsp->deadline_ms) {
			close_client(c);
			continue;
		}
	}

	if (dt_ms >= 1500ULL) {
		ctx->last_rate_ms = now;
		write_status_file(ctx);
	}
}

int main(int argc, char **argv)
{
	struct msd_ctx ctx;
	int opt;
	int ring_kb = 2048, precache_kb = 512, rcvbuf_kb = 1024;
	int bind_cpu = -1;

	memset(&ctx, 0, sizeof(ctx));
	snprintf(ctx.bind_ip, sizeof(ctx.bind_ip), "0.0.0.0");
	ctx.bind_port = 4022;
	ctx.max_clients = 16;
	ctx.enable_fcc = true;
	ctx.fcc_timeout_ms = 4000U;
	ctx.enable_rtsp = true;
	snprintf(ctx.rtsp_ua, sizeof(ctx.rtsp_ua), "Lavf/60.16.100");
	ctx.status_path = "/var/run/zte-iptv-msd/status.json";
	ctx.ep_fd = -1;
	ctx.listen_fd = -1;
	ctx.tmr_fd = -1;
	ctx.pace_fd = -1;

	while ((opt = getopt(argc, argv, "b:p:m:g:u:R:P:B:c:j:F:T:U:k:s:C:DNXh")) != -1) {
		switch (opt) {
		case 'b':
			snprintf(ctx.bind_ip, sizeof(ctx.bind_ip), "%s", optarg);
			break;
		case 'p':
			ctx.bind_port = (uint16_t)atoi(optarg);
			if (ctx.bind_port == 0)
				ctx.bind_port = 4022;
			break;
		case 'm':
			snprintf(ctx.mcast_ifname, sizeof(ctx.mcast_ifname), "%s", optarg);
			break;
		case 'g':
			snprintf(ctx.igmp_ifname, sizeof(ctx.igmp_ifname), "%s", optarg);
			break;
		case 'u':
			snprintf(ctx.ucast_ifname, sizeof(ctx.ucast_ifname), "%s", optarg);
			break;
		case 'R':
			ring_kb = atoi(optarg);
			break;
		case 'P':
			precache_kb = atoi(optarg);
			break;
		case 'B':
			rcvbuf_kb = atoi(optarg);
			break;
		case 'c':
			ctx.max_clients = atoi(optarg);
			if (ctx.max_clients < 1)
				ctx.max_clients = 1;
			if (ctx.max_clients > MAX_CLIENTS_CAP)
				ctx.max_clients = MAX_CLIENTS_CAP;
			break;
		case 'j':
			ctx.rejoin_sec = atoi(optarg);
			break;
		case 'F':
			(void)parse_ip_port(optarg, &ctx.def_fcc_addr, &ctx.def_fcc_port);
			break;
		case 'T':
			ctx.fcc_timeout_ms = (uint32_t)atoi(optarg);
			if (ctx.fcc_timeout_ms < 1000U)
				ctx.fcc_timeout_ms = 1000U;
			break;
		case 'U':
			snprintf(ctx.rtsp_ua, sizeof(ctx.rtsp_ua), "%s", optarg);
			break;
		case 'k':
			snprintf(ctx.token, sizeof(ctx.token), "%s", optarg);
			break;
		case 's':
			ctx.status_path = optarg;
			break;
		case 'C':
			bind_cpu = atoi(optarg);
			break;
		case 'D':
			ctx.drop_slow = true;
			break;
		case 'N':
			ctx.enable_fcc = false;
			break;
		case 'X':
			ctx.enable_rtsp = false;
			break;
		default:
			fprintf(stderr,
				"Usage: %s [-b ip] [-p port] [-m mcast_if] [-g igmp_if] [-u ucast_if] [-R ring_kb] [-P precache_kb] [-B rcvbuf_kb] [-c max_cli] [-D] [-F fcc_ip:port] [-k token] [-s status.json]\n",
				argv[0]);
			return 1;
		}
	}
	/* SO_REUSEPORT: a second instance would take over part of the clients */
	if (optind < argc) {
		fprintf(stderr, "zte-iptv-msd: unexpected argument '%s', see -h\n",
			argv[optind]);
		return 1;
	}

	if (ring_kb < 256)
		ring_kb = 256;
	if (ring_kb > 32768)
		ring_kb = 32768;
	ctx.ring_bytes = round_pow2((size_t)ring_kb * 1024U);
	ctx.precache_bytes = (size_t)(precache_kb < 0 ? 0 : precache_kb) * 1024U;
	if (ctx.precache_bytes > ctx.ring_bytes / 2U)
		ctx.precache_bytes = ctx.ring_bytes / 2U;
	ctx.rcvbuf_bytes = (rcvbuf_kb < 128 ? 128 : rcvbuf_kb) * 1024;

	if (bind_cpu >= 0 && bind_cpu < 16) {
		cpu_set_t set;
		CPU_ZERO(&set);
		CPU_SET(bind_cpu, &set);
		(void)sched_setaffinity(0, sizeof(set), &set);
	}

	openlog("zte-iptv-msd", LOG_PID, LOG_DAEMON);
	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	signal(SIGPIPE, SIG_IGN);

	refresh_iface_indices(&ctx);

	ctx.ep_fd = epoll_create1(EPOLL_CLOEXEC);
	if (ctx.ep_fd < 0)
		return 1;

	ctx.listen_fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (ctx.listen_fd < 0)
		return 1;
	int one = 1;
	(void)setsockopt(ctx.listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#ifdef SO_REUSEPORT
	(void)setsockopt(ctx.listen_fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
#endif

	struct sockaddr_in laddr;
	memset(&laddr, 0, sizeof(laddr));
	laddr.sin_family = AF_INET;
	laddr.sin_port = htons(ctx.bind_port);
	if (inet_pton(AF_INET, ctx.bind_ip, &laddr.sin_addr) != 1)
		laddr.sin_addr.s_addr = htonl(INADDR_ANY);

	if (bind(ctx.listen_fd, (struct sockaddr *)&laddr, sizeof(laddr)) < 0 ||
	    listen(ctx.listen_fd, 64) < 0) {
		syslog(LOG_ERR, "bind/listen %s:%u failed: %s",
		       ctx.bind_ip, (unsigned int)ctx.bind_port, strerror(errno));
		return 1;
	}

	struct epoll_event lev = {
		.events = EPOLLIN,
		.data.u64 = ep_make_token(EP_LISTEN, 0, next_ep_gen(&ctx)),
	};
	if (epoll_ctl(ctx.ep_fd, EPOLL_CTL_ADD, ctx.listen_fd, &lev) < 0)
		return 1;

	ctx.tmr_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
	if (ctx.tmr_fd < 0)
		return 1;
	struct itimerspec its = {
		.it_interval = { .tv_sec = 0, .tv_nsec = 500000000L },
		.it_value = { .tv_sec = 0, .tv_nsec = 500000000L },
	};
	(void)timerfd_settime(ctx.tmr_fd, 0, &its, NULL);
	struct epoll_event tev = {
		.events = EPOLLIN,
		.data.u64 = ep_make_token(EP_TIMER, 0, next_ep_gen(&ctx)),
	};
	if (epoll_ctl(ctx.ep_fd, EPOLL_CTL_ADD, ctx.tmr_fd, &tev) < 0)
		return 1;

	ctx.pace_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
	if (ctx.pace_fd < 0)
		return 1;
	struct epoll_event pev = {
		.events = EPOLLIN,
		.data.u64 = ep_make_token(EP_PACE, 0, next_ep_gen(&ctx)),
	};
	if (epoll_ctl(ctx.ep_fd, EPOLL_CTL_ADD, ctx.pace_fd, &pev) < 0)
		return 1;

	ctx.start_ms = mono_ms();
	ctx.last_rate_ms = ctx.start_ms;
	write_status_file(&ctx);

	const char *eff_igmp = ctx.igmp_ifname[0] ? ctx.igmp_ifname :
			       (ctx.mcast_ifname[0] ? ctx.mcast_ifname : "any");
	syslog(LOG_INFO, "Started zte-iptv-msd on %s:%u (mcast=%s igmp=%s ucast=%s ring=%zuKiB precache=%zuKiB fcc=%d rtsp=%d)",
	       ctx.bind_ip, (unsigned int)ctx.bind_port,
	       ctx.mcast_ifname[0] ? ctx.mcast_ifname : "any",
	       eff_igmp,
	       ctx.ucast_ifname[0] ? ctx.ucast_ifname : "any",
	       ctx.ring_bytes / 1024U, ctx.precache_bytes / 1024U,
	       ctx.enable_fcc ? 1 : 0, ctx.enable_rtsp ? 1 : 0);

	init_rx_batch();
	struct epoll_event events[32];
	int ep_wait_ms = 1000;
	while (!g_stop) {
		int n = epoll_wait(ctx.ep_fd, events, 32, ep_wait_ms);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		for (int i = 0; i < n; i++) {
			uint64_t tok = events[i].data.u64;
			enum ep_kind kind = ep_token_kind(tok);
			uint16_t slot = ep_token_slot(tok);
			uint64_t gen = ep_token_gen(tok);

			switch (kind) {
			case EP_LISTEN:
				on_accept(&ctx);
				break;
			case EP_TIMER:
				on_timer_tick(&ctx);
				break;
			case EP_PACE: {
				uint64_t exp;
				while (read(ctx.pace_fd, &exp, sizeof(exp)) > 0) {
				}
				for (int j = 0; j < MAX_HUBS && ctx.paced_hubs > 0; j++) {
					struct channel_hub *h = &ctx.hubs[j];
					if (h->used && h->mcast_paced && h->mcast_fd >= 0)
						hub_on_udp_readable(h, h->mcast_fd, false);
				}
				break;
			}
			case EP_HUB_MCAST:
				if (slot < MAX_HUBS) {
					struct channel_hub *h = &ctx.hubs[slot];
					if (h->used && h->mcast_fd >= 0 && h->mcast_gen == gen)
						hub_on_udp_readable(h, h->mcast_fd, false);
				}
				break;
			case EP_HUB_FCC_RTP:
				if (slot < MAX_HUBS) {
					struct channel_hub *h = &ctx.hubs[slot];
					if (h->used && h->fcc_rtp_fd >= 0 && h->fcc_rtp_gen == gen)
						hub_on_udp_readable(h, h->fcc_rtp_fd, true);
				}
				break;
			case EP_HUB_FCC_RTCP:
				if (slot < MAX_HUBS) {
					struct channel_hub *h = &ctx.hubs[slot];
					if (h->used && h->fcc_rtcp_fd >= 0 && h->fcc_rtcp_gen == gen)
						hub_on_fcc_rtcp(h);
				}
				break;
			case EP_CLIENT_HTTP:
				if (slot < (uint16_t)ctx.max_clients) {
					struct http_client *c = &ctx.clients[slot];
					if (c->used && c->fd >= 0 && c->http_gen == gen)
						on_client_http_event(c, events[i].events);
				}
				break;
			case EP_CLIENT_RTSP:
				if (slot < (uint16_t)ctx.max_clients) {
					struct http_client *c = &ctx.clients[slot];
					if (c->used && c->rtsp && c->rtsp->fd >= 0 && c->rtsp_gen == gen)
						rtsp_on_event(c, events[i].events);
				}
				break;
			default:
				break;
			}
		}
		ep_wait_ms = flush_pending_hubs(&ctx, n == 0);
	}

	for (int i = 0; i < ctx.max_clients; i++) {
		if (ctx.clients[i].used)
			close_client(&ctx.clients[i]);
	}
	for (int i = 0; i < MAX_HUBS; i++) {
		if (ctx.hubs[i].used) {
			ctx.hubs[i].client_count = 0;
			hub_release_if_unused(&ctx.hubs[i]);
		}
	}
	if (ctx.status_path && *ctx.status_path)
		unlink(ctx.status_path);
	if (ctx.listen_fd >= 0)
		close(ctx.listen_fd);
	if (ctx.tmr_fd >= 0)
		close(ctx.tmr_fd);
	if (ctx.pace_fd >= 0)
		close(ctx.pace_fd);
	if (ctx.ep_fd >= 0)
		close(ctx.ep_fd);
	closelog();
	return 0;
}
