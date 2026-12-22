/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmeshd_net.h — Linux AF_PACKET + Classic BPF & Optional UDP Fallback I/O
 */
#ifndef ZMESHD_NET_H
#define ZMESHD_NET_H

#include "zmesh_common.h"
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ZMESHD_NET_MAX_SLAVES 16U

struct zmeshd_net {
	int      l2_fd;
	int      udp_fd;
	int      ifindex;
	int      slave_ifidx[ZMESHD_NET_MAX_SLAVES];
	char     slave_ifname[ZMESHD_NET_MAX_SLAVES][16];
	size_t   slave_count;
	uint8_t  local_mac[6];
	char     bridge[32];
	uint16_t udp_port;
	bool     l2_active;
	bool     udp_active;
	uint64_t rx_frames;
	uint64_t tx_frames;
	uint64_t tx_errors;
	/* Off-stack I/O scratch buffers (FG-ZRM-37: keeps all stack frames <= 1536 B) */
	uint8_t  tx_buf[1600];
	uint8_t  rx_buf[1600];
};

void        zmeshd_net_init(struct zmeshd_net *net, const char *bridge, uint16_t udp_port);
zmesh_err_t zmeshd_net_open(struct zmeshd_net *net,
			    const uint16_t *extra_ethertypes, size_t extra_count);
void        zmeshd_net_close(struct zmeshd_net *net);

/* Dynamically re-enumerate bridge slave ports & re-join LLDP multicast (FG-ZRM-36) */
void        zmeshd_net_refresh_slaves(struct zmeshd_net *net);

zmesh_err_t zmeshd_net_send_l2(struct zmeshd_net *net,
			       const uint8_t dst_mac[6], uint16_t ethertype,
			       const uint8_t *payload, size_t payload_len);

/* Receive one L2 Ethernet frame (returns payload after 14B eth header) */
ssize_t     zmeshd_net_recv_l2(struct zmeshd_net *net,
			       uint8_t src_mac_out[6], uint8_t dst_mac_out[6],
			       uint16_t *ethertype_out,
			       uint8_t *payload_out, size_t payload_cap);

/* Receive one UDP fallback encapsulated 1905.1 CMDU ("ZM19") */
ssize_t     zmeshd_net_recv_udp(struct zmeshd_net *net,
				uint8_t src_al_mac_out[6],
				uint8_t *cmdu_out, size_t cmdu_cap);

#ifdef __cplusplus
}
#endif

#endif /* ZMESHD_NET_H */
