/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmesh_agent_net.c — Linux AF_PACKET (0x893A + Classic BPF) & UDP Fallback ("ZM19")
 *
 * Designed for zero-dependency deployment on QWRT / OpenWrt Linux routers and
 * host digital-twin integration tests:
 *  - Linux L2: AF_PACKET SOCK_RAW bound to LAN bridge, 4-instruction Classic BPF
 *    accepting ONLY EtherType 0x893A, PACKET_ADD_MEMBERSHIP for 01:80:C2:00:00:13,
 *    and SIOCGIFHWADDR real bridge AL-MAC binding (FG-QWRT-013).
 *  - UDP Fallback: Non-blocking UDP socket encapsulating raw 1905.1 CMDUs in
 *    14-byte "ZM19" headers (100% wire-compatible with zmeshd_net.c).
 *  - Zero >1536B stack frames: all 1600B frame buffers live in struct zmesh_agent_net.
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "zmesh_agent_net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __linux__
#include <linux/filter.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <sys/ioctl.h>
#endif

void zmesh_agent_net_init(struct zmesh_agent_net *net,
			  const char *bridge,
			  uint16_t udp_port,
			  const char *controller_ip)
{
	if (!net)
		return;
	memset(net, 0, sizeof(*net));
	net->l2_fd    = -1;
	net->udp_fd   = -1;
	net->udp_port = udp_port;
	(void)snprintf(net->bridge, sizeof(net->bridge), "%s",
		       (bridge && bridge[0]) ? bridge : "br-lan");

	if (controller_ip && controller_ip[0]) {
		uint16_t dst_port = udp_port ? udp_port : ZMESH_UDP_FALLBACK_PORT;
		memset(&net->ctrl_udp_addr, 0, sizeof(net->ctrl_udp_addr));
		net->ctrl_udp_addr.sin_family = AF_INET;
		net->ctrl_udp_addr.sin_port   = htons(dst_port);
		if (inet_pton(AF_INET, controller_ip, &net->ctrl_udp_addr.sin_addr) == 1)
			net->has_ctrl_udp = true;
	}
}

void zmesh_agent_net_attach_fds(struct zmesh_agent_net *net,
				const uint8_t local_al_mac[6],
				int l2_dgram_fd,
				int udp_dgram_fd)
{
	int flags;

	if (!net)
		return;
	if (local_al_mac)
		memcpy(net->local_mac, local_al_mac, 6U);
	if (l2_dgram_fd >= 0) {
		flags = fcntl(l2_dgram_fd, F_GETFL, 0);
		if (flags >= 0)
			(void)fcntl(l2_dgram_fd, F_SETFL, flags | O_NONBLOCK);
		net->l2_fd     = l2_dgram_fd;
		net->l2_active = true;
	}
	if (udp_dgram_fd >= 0) {
		flags = fcntl(udp_dgram_fd, F_GETFL, 0);
		if (flags >= 0)
			(void)fcntl(udp_dgram_fd, F_SETFL, flags | O_NONBLOCK);
		net->udp_fd           = udp_dgram_fd;
		net->udp_active       = true;
		net->udp_connected_fd = true;
	}
}

#ifdef __linux__
static void attach_1905_bpf(int fd)
{
	/*
	 * 4-instruction Classic BPF filter: accept ONLY IEEE 1905.1 (0x893A).
	 * Prevents bridged high-rate LAN/Wi-Fi data traffic from waking user space.
	 */
	struct sock_filter insns[4] = {
		BPF_STMT(BPF_LD | BPF_H | BPF_ABS, 12),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, ZMESH_ETH_P_1905, 1, 0),
		BPF_STMT(BPF_RET | BPF_K, 0),
		BPF_STMT(BPF_RET | BPF_K, 1600)
	};
	struct sock_fprog prog;

	prog.len    = 4U;
	prog.filter = insns;
	(void)setsockopt(fd, SOL_SOCKET, SO_ATTACH_FILTER, &prog, sizeof(prog));
}

static zmesh_err_t open_linux_l2_socket(struct zmesh_agent_net *net)
{
	int fd, flags;
	struct ifreq ifr;
	struct sockaddr_ll sll;
	struct packet_mreq mreq;

	fd = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
	if (fd < 0)
		return ZMESH_ERR_IO;

	memset(&ifr, 0, sizeof(ifr));
	(void)snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%.15s", net->bridge);
	if (ioctl(fd, SIOCGIFINDEX, &ifr) < 0) {
		(void)close(fd);
		return ZMESH_ERR_NOENT;
	}
	net->ifindex = ifr.ifr_ifindex;

	if (ioctl(fd, SIOCGIFHWADDR, &ifr) == 0)
		memcpy(net->local_mac, ifr.ifr_hwaddr.sa_data, 6U);

	attach_1905_bpf(fd);

	memset(&sll, 0, sizeof(sll));
	sll.sll_family   = AF_PACKET;
	sll.sll_protocol = htons(ETH_P_ALL);
	sll.sll_ifindex  = net->ifindex;
	if (bind(fd, (struct sockaddr *)&sll, sizeof(sll)) < 0) {
		(void)close(fd);
		return ZMESH_ERR_IO;
	}

	memset(&mreq, 0, sizeof(mreq));
	mreq.mr_ifindex = net->ifindex;
	mreq.mr_type    = PACKET_MR_MULTICAST;
	mreq.mr_alen    = 6U;
	memcpy(mreq.mr_address, ZMESH_1905_MCAST_MAC, 6U);
	(void)setsockopt(fd, SOL_PACKET, PACKET_ADD_MEMBERSHIP, &mreq, sizeof(mreq));

	flags = fcntl(fd, F_GETFL, 0);
	if (flags >= 0)
		(void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);

	net->l2_fd     = fd;
	net->l2_active = true;
	return ZMESH_OK;
}
#endif /* __linux__ */

static zmesh_err_t open_udp_socket(struct zmesh_agent_net *net)
{
	int fd, one = 1, flags;
	struct sockaddr_in sin;
	socklen_t slen = sizeof(sin);

	if (net->udp_port == 0U && !net->has_ctrl_udp)
		return ZMESH_ERR_UNSUPPORTED;

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0)
		return ZMESH_ERR_IO;

	(void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	(void)setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));

	memset(&sin, 0, sizeof(sin));
	sin.sin_family      = AF_INET;
	sin.sin_addr.s_addr = htonl(INADDR_ANY);
	sin.sin_port        = htons(net->udp_port);
	if (bind(fd, (struct sockaddr *)&sin, sizeof(sin)) < 0) {
		sin.sin_port = htons(0U);
		if (bind(fd, (struct sockaddr *)&sin, sizeof(sin)) < 0) {
			(void)close(fd);
			return ZMESH_ERR_IO;
		}
	}
	if (getsockname(fd, (struct sockaddr *)&sin, &slen) == 0)
		net->udp_port = ntohs(sin.sin_port);

	flags = fcntl(fd, F_GETFL, 0);
	if (flags >= 0)
		(void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);

	net->udp_fd     = fd;
	net->udp_active = true;
	return ZMESH_OK;
}

zmesh_err_t zmesh_agent_net_open(struct zmesh_agent_net *net,
				 struct zmesh_agent_ctx *ag)
{
	zmesh_err_t l2_rc = ZMESH_ERR_UNSUPPORTED;
	zmesh_err_t udp_rc;

	if (!net)
		return ZMESH_ERR_INVAL;
	if (ag)
		memcpy(net->local_mac, ag->al_mac, 6U);

#ifdef __linux__
	l2_rc = open_linux_l2_socket(net);
	if (l2_rc == ZMESH_OK && ag && !zmesh_mac_is_zero(net->local_mac))
		memcpy(ag->al_mac, net->local_mac, 6U);
#endif
	udp_rc = open_udp_socket(net);
	if (l2_rc == ZMESH_OK || udp_rc == ZMESH_OK)
		return ZMESH_OK;
	return l2_rc;
}

void zmesh_agent_net_close(struct zmesh_agent_net *net)
{
	if (!net)
		return;
	if (net->l2_fd >= 0) {
		(void)close(net->l2_fd);
		net->l2_fd = -1;
	}
	if (net->udp_fd >= 0) {
		(void)close(net->udp_fd);
		net->udp_fd = -1;
	}
	net->ifindex          = 0;
	net->l2_active        = false;
	net->udp_active       = false;
	net->udp_connected_fd = false;
}

bool zmesh_agent_net_check_reopen_l2(struct zmesh_agent_net *net,
				     struct zmesh_agent_ctx *ag)
{
#ifdef __linux__
	unsigned int cur_idx;

	if (!net || !net->bridge[0])
		return false;
	cur_idx = if_nametoindex(net->bridge);
	if (cur_idx == 0U)
		return false;
	if (net->l2_active && net->l2_fd >= 0 && (unsigned int)net->ifindex == cur_idx)
		return false;
	if (net->l2_fd >= 0) {
		(void)close(net->l2_fd);
		net->l2_fd = -1;
	}
	net->ifindex   = 0;
	net->l2_active = false;
	if (open_linux_l2_socket(net) == ZMESH_OK) {
		if (ag && !zmesh_mac_is_zero(net->local_mac))
			memcpy(ag->al_mac, net->local_mac, 6U);
		return true;
	}
#else
	(void)net;
	(void)ag;
#endif
	return false;
}

zmesh_err_t zmesh_agent_net_send_udp_to(struct zmesh_agent_net *net,
					const uint8_t local_al_mac[6],
					const struct sockaddr_in *dst,
					const uint8_t *cmdu, size_t cmdu_len)
{
	size_t pkt_len = 0U;
	zmesh_err_t rc;
	ssize_t n;

	if (!net || !net->udp_active || net->udp_fd < 0 || !local_al_mac || !cmdu)
		return ZMESH_ERR_INVAL;
	if (!net->udp_connected_fd && !dst)
		return ZMESH_ERR_INVAL;

	rc = zmesh_udp_encap(local_al_mac, 0U, cmdu, cmdu_len,
			     net->tx_raw, sizeof(net->tx_raw), &pkt_len);
	if (rc != ZMESH_OK)
		return rc;

	if (net->udp_connected_fd || !dst || dst->sin_family != AF_INET) {
		n = send(net->udp_fd, net->tx_raw, pkt_len, 0);
	} else {
		n = sendto(net->udp_fd, net->tx_raw, pkt_len, 0,
			   (const struct sockaddr *)dst, sizeof(*dst));
	}
	if (n < 0) {
		net->tx_errors++;
		return ZMESH_ERR_IO;
	}
	net->udp_tx++;
	return ZMESH_OK;
}

zmesh_err_t zmesh_agent_net_send_cmdu(struct zmesh_agent_net *net,
				      const uint8_t local_al_mac[6],
				      const uint8_t dst_mac[6],
				      const uint8_t *cmdu, size_t cmdu_len,
				      bool also_udp)
{
	zmesh_err_t rc = ZMESH_OK;
	bool sent_any = false;

	if (!net || !local_al_mac || !dst_mac || !cmdu ||
	    cmdu_len < ZMESH_1905_HDR_LEN || cmdu_len > sizeof(net->tx_raw) - 14U)
		return ZMESH_ERR_INVAL;

	if (net->l2_active && net->l2_fd >= 0) {
		size_t flen = 14U + cmdu_len;
		ssize_t n;

		memcpy(net->tx_raw, dst_mac, 6U);
		memcpy(net->tx_raw + 6U, local_al_mac, 6U);
		net->tx_raw[12] = (uint8_t)((ZMESH_ETH_P_1905 >> 8) & 0xFFU);
		net->tx_raw[13] = (uint8_t)(ZMESH_ETH_P_1905 & 0xFFU);
		memcpy(net->tx_raw + 14U, cmdu, cmdu_len);
		if (flen < 60U) {
			memset(net->tx_raw + flen, 0, 60U - flen);
			flen = 60U;
		}

#ifdef __linux__
		if (net->ifindex > 0) {
			struct sockaddr_ll sll;
			memset(&sll, 0, sizeof(sll));
			sll.sll_family  = AF_PACKET;
			sll.sll_ifindex = net->ifindex;
			sll.sll_halen   = 6U;
			memcpy(sll.sll_addr, dst_mac, 6U);
			n = sendto(net->l2_fd, net->tx_raw, flen, 0,
				   (struct sockaddr *)&sll, sizeof(sll));
		} else {
			n = send(net->l2_fd, net->tx_raw, flen, 0);
		}
#else
		n = send(net->l2_fd, net->tx_raw, flen, 0);
#endif
		if (n < 0) {
			net->tx_errors++;
			rc = ZMESH_ERR_IO;
		} else {
			net->l2_tx++;
			sent_any = true;
		}
	}

	if (net->udp_active && (also_udp || !net->l2_active)) {
		if (net->udp_connected_fd) {
			if (zmesh_agent_net_send_udp_to(net, local_al_mac, NULL,
							cmdu, cmdu_len) == ZMESH_OK)
				sent_any = true;
		} else if (net->has_ctrl_udp) {
			if (zmesh_agent_net_send_udp_to(net, local_al_mac,
							&net->ctrl_udp_addr,
							cmdu, cmdu_len) == ZMESH_OK)
				sent_any = true;
		} else if (net->has_last_udp_peer) {
			if (zmesh_agent_net_send_udp_to(net, local_al_mac,
							&net->last_udp_peer,
							cmdu, cmdu_len) == ZMESH_OK)
				sent_any = true;
		}
	}

	return sent_any ? ZMESH_OK : rc;
}

ssize_t zmesh_agent_net_recv_l2(struct zmesh_agent_net *net,
				uint8_t src_mac_out[6],
				uint8_t *cmdu_out, size_t cmdu_cap)
{
	ssize_t n;
	uint16_t et;
	size_t clen;

	if (!net || !net->l2_active || net->l2_fd < 0 || !cmdu_out)
		return -1;
	n = recv(net->l2_fd, net->rx_raw, sizeof(net->rx_raw), 0);
	if (n < 14 + (ssize_t)ZMESH_1905_HDR_LEN)
		return -1;

	/* Drop looped-back frames originating from our own AL-MAC */
	if (memcmp(net->rx_raw + 6U, net->local_mac, 6U) == 0)
		return 0;

	et = (uint16_t)(((uint16_t)net->rx_raw[12] << 8) | (uint16_t)net->rx_raw[13]);
	if (et != ZMESH_ETH_P_1905)
		return 0;

	if (src_mac_out)
		memcpy(src_mac_out, net->rx_raw + 6U, 6U);
	clen = (size_t)n - 14U;
	if (clen > cmdu_cap)
		return 0;
	memcpy(cmdu_out, net->rx_raw + 14U, clen);
	net->l2_rx++;
	return (ssize_t)clen;
}

ssize_t zmesh_agent_net_recv_udp(struct zmesh_agent_net *net,
				 uint8_t src_al_mac_out[6],
				 struct sockaddr_in *peer_out,
				 uint8_t *cmdu_out, size_t cmdu_cap)
{
	struct sockaddr_in peer;
	socklen_t plen = sizeof(peer);
	ssize_t n;
	const uint8_t *cmdu = NULL;
	size_t clen = 0U;
	uint8_t src_mac[6];

	if (!net || !net->udp_active || net->udp_fd < 0 || !cmdu_out)
		return -1;
	memset(&peer, 0, sizeof(peer));
	if (net->udp_connected_fd) {
		n = recv(net->udp_fd, net->rx_raw, sizeof(net->rx_raw), 0);
	} else {
		n = recvfrom(net->udp_fd, net->rx_raw, sizeof(net->rx_raw), 0,
			     (struct sockaddr *)&peer, &plen);
	}
	if (n <= 0)
		return -1;

	if (zmesh_udp_decap(net->rx_raw, (size_t)n, src_mac, NULL, &cmdu, &clen) != ZMESH_OK)
		return 0;
	if (!zmesh_mac_is_zero(net->local_mac) &&
	    memcmp(src_mac, net->local_mac, 6U) == 0)
		return 0;
	if (clen > cmdu_cap)
		return 0;

	if (!net->udp_connected_fd && peer.sin_family == AF_INET) {
		net->last_udp_peer     = peer;
		net->has_last_udp_peer = true;
	}
	if (src_al_mac_out)
		memcpy(src_al_mac_out, src_mac, 6U);
	if (peer_out)
		*peer_out = peer;
	memcpy(cmdu_out, cmdu, clen);
	net->udp_rx++;
	return (ssize_t)clen;
}

static void ensure_dir_0700(const char *dir)
{
	char tmp[160];
	size_t i, len;

	if (!dir || !dir[0])
		return;
	len = strlen(dir);
	if (len >= sizeof(tmp))
		return;
	memcpy(tmp, dir, len + 1U);
	for (i = 1U; i < len; ++i) {
		if (tmp[i] == '/') {
			tmp[i] = '\0';
			(void)mkdir(tmp, 0700);
			tmp[i] = '/';
		}
	}
	(void)mkdir(tmp, 0700);
}

zmesh_err_t zmesh_agent_write_status_file(const struct zmesh_agent_ctx *ag,
					  char *scratch_buf, size_t scratch_sz)
{
	char tmp_path[144], fin_path[144];
	size_t jlen, off = 0U;
	int fd, n;

	if (!ag || !scratch_buf || scratch_sz < 256U || !ag->work_dir[0])
		return ZMESH_ERR_INVAL;

	ensure_dir_0700(ag->work_dir);
	n = snprintf(tmp_path, sizeof(tmp_path), "%s/status.json.tmp", ag->work_dir);
	if (n <= 0 || (size_t)n >= sizeof(tmp_path))
		return ZMESH_ERR_NOSPC;
	n = snprintf(fin_path, sizeof(fin_path), "%s/status.json", ag->work_dir);
	if (n <= 0 || (size_t)n >= sizeof(fin_path))
		return ZMESH_ERR_NOSPC;

	jlen = zmesh_agent_dump_status_json(ag, scratch_buf, scratch_sz);
	if (jlen == 0U)
		return ZMESH_ERR_IO;

	fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		return ZMESH_ERR_IO;
	while (off < jlen) {
		ssize_t w = write(fd, scratch_buf + off, jlen - off);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			(void)close(fd);
			(void)unlink(tmp_path);
			return ZMESH_ERR_IO;
		}
		off += (size_t)w;
	}
	(void)close(fd);
	if (rename(tmp_path, fin_path) != 0) {
		(void)unlink(tmp_path);
		return ZMESH_ERR_IO;
	}
	return ZMESH_OK;
}
