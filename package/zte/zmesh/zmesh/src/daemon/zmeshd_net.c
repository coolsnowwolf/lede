/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmeshd_net.c — Linux AF_PACKET + Dynamic Classic BPF & UDP Fallback ("ZM19")
 *
 * Zero external dependencies. On Linux, installs a classic BPF filter
 * (SO_ATTACH_FILTER) accepting ONLY IEEE 1905.1 (0x893A), LLDP (0x88CC), and
 * any additional EtherTypes registered by loaded zmeshd-ir modules.
 * Gracefully degrades to IPC-only mode when CAP_NET_RAW or bridge is unavailable.
 */
#include "zmeshd_net.h"
#include "zmesh_1905.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifdef __linux__
#include <dirent.h>
#include <linux/filter.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <sys/ioctl.h>
#endif

void zmeshd_net_init(struct zmeshd_net *net, const char *bridge, uint16_t udp_port)
{
	if (!net)
		return;
	memset(net, 0, sizeof(*net));
	net->l2_fd = -1;
	net->udp_fd = -1;
	net->udp_port = udp_port;
	(void)snprintf(net->bridge, sizeof(net->bridge), "%s",
		       (bridge && bridge[0]) ? bridge : "br-lan");
	/* Deterministic locally-administered fallback AL-MAC until NIC MAC is read */
	net->local_mac[0] = 0x02U;
	net->local_mac[1] = 0x5AU;
	net->local_mac[2] = 0x4DU;
	net->local_mac[3] = 0x00U;
	net->local_mac[4] = 0x00U;
	net->local_mac[5] = 0x01U;
}

void zmeshd_net_refresh_slaves(struct zmeshd_net *net)
{
	if (!net)
		return;
#ifdef __linux__
	{
		static const uint8_t lldp_mcast[6] = { 0x01, 0x80, 0xC2, 0x00, 0x00, 0x0E };
		struct packet_mreq mreq;
		unsigned int cur_idx;
		char brif_dir[96];
		DIR *d;

		cur_idx = if_nametoindex(net->bridge);
		if (cur_idx > 0U && (int)cur_idx != net->ifindex)
			net->ifindex = (int)cur_idx;

		memset(&mreq, 0, sizeof(mreq));
		mreq.mr_type = PACKET_MR_MULTICAST;
		mreq.mr_alen = 6U;

		if (net->l2_fd >= 0 && net->ifindex > 0) {
			mreq.mr_ifindex = net->ifindex;
			memcpy(mreq.mr_address, ZMESH_1905_MCAST_MAC, 6U);
			(void)setsockopt(net->l2_fd, SOL_PACKET, PACKET_ADD_MEMBERSHIP,
					 &mreq, sizeof(mreq));
			memcpy(mreq.mr_address, lldp_mcast, 6U);
			(void)setsockopt(net->l2_fd, SOL_PACKET, PACKET_ADD_MEMBERSHIP,
					 &mreq, sizeof(mreq));
		} else {
			memcpy(mreq.mr_address, lldp_mcast, 6U);
		}

		net->slave_count = 0U;
		memset(net->slave_ifidx, 0, sizeof(net->slave_ifidx));
		memset(net->slave_ifname, 0, sizeof(net->slave_ifname));
		(void)snprintf(brif_dir, sizeof(brif_dir), "/sys/class/net/%.15s/brif", net->bridge);
		d = opendir(brif_dir);
		if (d) {
			struct dirent *de;
			while ((de = readdir(d)) != NULL && net->slave_count < ZMESHD_NET_MAX_SLAVES) {
				unsigned int sidx;
				if (de->d_name[0] == '.')
					continue;
				sidx = if_nametoindex(de->d_name);
				if (sidx == 0U)
					continue;
				(void)snprintf(net->slave_ifname[net->slave_count],
					       sizeof(net->slave_ifname[0]), "%.15s", de->d_name);
				net->slave_ifidx[net->slave_count++] = (int)sidx;
				if (net->l2_fd >= 0) {
					mreq.mr_ifindex = (int)sidx;
					(void)setsockopt(net->l2_fd, SOL_PACKET,
							 PACKET_ADD_MEMBERSHIP,
							 &mreq, sizeof(mreq));
				}
			}
			(void)closedir(d);
		}
	}
#endif
}

#ifdef __linux__
static void attach_ethertype_bpf(int fd, const uint16_t *ets, size_t count)
{
	struct sock_filter insns[24];
	struct sock_fprog prog;
	uint16_t list[10];
	size_t n = 0U, i, j, idx = 0U;

	list[n++] = ZMESH_ETH_P_1905;
	list[n++] = ZMESH_ETH_P_LLDP;
	for (i = 0U; i < count && n < 10U; ++i) {
		bool dup = false;
		if (ets[i] == 0U)
			continue;
		for (j = 0U; j < n; ++j) {
			if (list[j] == ets[i]) {
				dup = true;
				break;
			}
		}
		if (!dup)
			list[n++] = ets[i];
	}

	/* Load EtherType at Ethernet header offset 12 */
	insns[idx++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_H | BPF_ABS, 12);
	for (i = 0U; i < n; ++i) {
		uint8_t jt = (uint8_t)(n - i); /* Jump to accept */
		insns[idx++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K,
							    list[i], jt, 0);
	}
	/* Reject */
	insns[idx++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, 0);
	/* Accept up to 1600 bytes */
	insns[idx++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, 1600);

	prog.len = (unsigned short)idx;
	prog.filter = insns;
	(void)setsockopt(fd, SOL_SOCKET, SO_ATTACH_FILTER, &prog, sizeof(prog));
}

static zmesh_err_t open_linux_l2(struct zmeshd_net *net,
				 const uint16_t *extra_ethertypes, size_t extra_count)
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

	attach_ethertype_bpf(fd, extra_ethertypes, extra_count);

	memset(&sll, 0, sizeof(sll));
	sll.sll_family   = AF_PACKET;
	sll.sll_protocol = htons(ETH_P_ALL);
	/* Bind ifindex=0 so LLDP (01:80:C2:00:00:0E) delivered on bridge slave ports
	 * (not forwarded up to br-lan when group_fwd_mask=0) is still captured.
	 */
	sll.sll_ifindex  = 0;
	if (bind(fd, (struct sockaddr *)&sll, sizeof(sll)) < 0) {
		(void)close(fd);
		return ZMESH_ERR_IO;
	}

	/* Join IEEE 1905.1 L2 multicast group 01:80:C2:00:00:13 on bridge */
	memset(&mreq, 0, sizeof(mreq));
	mreq.mr_ifindex = net->ifindex;
	mreq.mr_type    = PACKET_MR_MULTICAST;
	mreq.mr_alen    = 6U;
	memcpy(mreq.mr_address, ZMESH_1905_MCAST_MAC, 6U);
	(void)setsockopt(fd, SOL_PACKET, PACKET_ADD_MEMBERSHIP, &mreq, sizeof(mreq));

	flags = fcntl(fd, F_GETFL, 0);
	if (flags >= 0)
		(void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);

	net->l2_fd = fd;
	net->l2_active = true;
	zmeshd_net_refresh_slaves(net);
	return ZMESH_OK;
}
#endif /* __linux__ */

static void open_udp_fallback(struct zmeshd_net *net)
{
	int fd, one = 1, flags;
	struct sockaddr_in sin;

	if (net->udp_port == 0U)
		return;
	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0)
		return;
	(void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	memset(&sin, 0, sizeof(sin));
	sin.sin_family      = AF_INET;
	sin.sin_addr.s_addr = htonl(INADDR_ANY);
	sin.sin_port        = htons(net->udp_port);
	if (bind(fd, (struct sockaddr *)&sin, sizeof(sin)) < 0) {
		(void)close(fd);
		return;
	}
	flags = fcntl(fd, F_GETFL, 0);
	if (flags >= 0)
		(void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
	net->udp_fd = fd;
	net->udp_active = true;
}

zmesh_err_t zmeshd_net_open(struct zmeshd_net *net,
			    const uint16_t *extra_ethertypes, size_t extra_count)
{
	zmesh_err_t rc = ZMESH_ERR_UNSUPPORTED;

	if (!net)
		return ZMESH_ERR_INVAL;
#ifdef __linux__
	rc = open_linux_l2(net, extra_ethertypes, extra_count);
#else
	(void)extra_ethertypes;
	(void)extra_count;
#endif
	open_udp_fallback(net);
	return rc;
}

void zmeshd_net_close(struct zmeshd_net *net)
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
	net->l2_active = false;
	net->udp_active = false;
}

zmesh_err_t zmeshd_net_send_l2(struct zmeshd_net *net,
			       const uint8_t dst_mac[6], uint16_t ethertype,
			       const uint8_t *payload, size_t payload_len)
{
	uint8_t *frame;
	size_t flen;

	if (!net || !dst_mac || !payload || payload_len == 0U ||
	    payload_len > 1536U - 14U)
		return ZMESH_ERR_INVAL;
	if (!net->l2_active || net->l2_fd < 0) {
		net->tx_frames++; /* Track logically lowered frames even in IPC-only mode */
		return ZMESH_OK;
	}

	frame = net->tx_buf;
	memcpy(frame, dst_mac, 6U);
	memcpy(frame + 6, net->local_mac, 6U);
	frame[12] = (uint8_t)((ethertype >> 8) & 0xFFU);
	frame[13] = (uint8_t)(ethertype & 0xFFU);
	memcpy(frame + 14, payload, payload_len);
	flen = 14U + payload_len;
	if (flen < 60U) {
		memset(frame + flen, 0, 60U - flen);
		flen = 60U;
	}

#ifdef __linux__
	{
		struct sockaddr_ll sll;
		ssize_t n;

		memset(&sll, 0, sizeof(sll));
		sll.sll_family  = AF_PACKET;
		sll.sll_ifindex = net->ifindex;
		sll.sll_halen   = 6U;
		memcpy(sll.sll_addr, dst_mac, 6U);
		n = sendto(net->l2_fd, frame, flen, 0, (struct sockaddr *)&sll, sizeof(sll));
		if (n < 0 && (errno == ENODEV || errno == ENXIO || errno == ENETDOWN)) {
			int old_idx = net->ifindex;
			zmeshd_net_refresh_slaves(net);
			if (net->ifindex > 0 && net->ifindex != old_idx) {
				sll.sll_ifindex = net->ifindex;
				n = sendto(net->l2_fd, frame, flen, 0,
					   (struct sockaddr *)&sll, sizeof(sll));
			}
		}
		if (n < 0) {
			net->tx_errors++;
			return ZMESH_ERR_IO;
		}
		net->tx_frames++;
		return ZMESH_OK;
	}
#else
	net->tx_frames++;
	return ZMESH_OK;
#endif
}

ssize_t zmeshd_net_recv_l2(struct zmeshd_net *net,
			   uint8_t src_mac_out[6], uint8_t dst_mac_out[6],
			   uint16_t *ethertype_out,
			   uint8_t *payload_out, size_t payload_cap)
{
	uint8_t *frame;
	ssize_t n;
	size_t plen;

	if (!net || !net->l2_active || net->l2_fd < 0 || !payload_out)
		return -1;
	frame = net->rx_buf;
#ifdef __linux__
	{
		struct sockaddr_ll sll;
		socklen_t slen = (socklen_t)sizeof(sll);
		uint16_t et;

		memset(&sll, 0, sizeof(sll));
		n = recvfrom(net->l2_fd, frame, sizeof(net->rx_buf), 0,
			     (struct sockaddr *)&sll, &slen);
		if (n < 14)
			return -1;
		if (sll.sll_pkttype == PACKET_OUTGOING)
			return 0;
		et = (uint16_t)(((uint16_t)frame[12] << 8) | (uint16_t)frame[13]);
		if (et == ZMESH_ETH_P_LLDP) {
			bool ok = (sll.sll_ifindex == net->ifindex);
			size_t i;
			for (i = 0U; !ok && i < net->slave_count; ++i)
				if (sll.sll_ifindex == net->slave_ifidx[i])
					ok = true;
			if (!ok)
				return 0;
		} else if (sll.sll_ifindex != net->ifindex) {
			unsigned int cur_idx = if_nametoindex(net->bridge);
			if (cur_idx > 0U && (int)cur_idx != net->ifindex)
				zmeshd_net_refresh_slaves(net);
			if (sll.sll_ifindex != net->ifindex)
				return 0;
		}
	}
#else
	n = recv(net->l2_fd, frame, sizeof(net->rx_buf), 0);
	if (n < 14)
		return -1;
#endif
	/* Ignore frames looped back from our own local AL-MAC */
	if (memcmp(frame + 6, net->local_mac, 6U) == 0)
		return 0;

	if (dst_mac_out)
		memcpy(dst_mac_out, frame, 6U);
	if (src_mac_out)
		memcpy(src_mac_out, frame + 6, 6U);
	if (ethertype_out)
		*ethertype_out = (uint16_t)(((uint16_t)frame[12] << 8) | (uint16_t)frame[13]);

	plen = (size_t)n - 14U;
	if (plen > payload_cap)
		plen = payload_cap;
	memcpy(payload_out, frame + 14, plen);
	net->rx_frames++;
	return (ssize_t)plen;
}

ssize_t zmeshd_net_recv_udp(struct zmeshd_net *net,
			    uint8_t src_al_mac_out[6],
			    uint8_t *cmdu_out, size_t cmdu_cap)
{
	uint8_t *pkt;
	ssize_t n;
	const uint8_t *cmdu = NULL;
	size_t clen = 0U;

	if (!net || !net->udp_active || net->udp_fd < 0 || !cmdu_out)
		return -1;
	pkt = net->rx_buf;
	n = recv(net->udp_fd, pkt, sizeof(net->rx_buf), 0);
	if (n <= 0)
		return -1;
	if (zmesh_udp_decap(pkt, (size_t)n, src_al_mac_out, NULL, &cmdu, &clen) != ZMESH_OK)
		return 0;
	if (clen > cmdu_cap)
		return 0;
	memcpy(cmdu_out, cmdu, clen);
	net->rx_frames++;
	return (ssize_t)clen;
}
