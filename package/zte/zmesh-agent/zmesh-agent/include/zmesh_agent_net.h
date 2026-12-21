/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmesh_agent_net.h — Linux AF_PACKET (0x893A + Classic BPF) & UDP Fallback ("ZM19")
 *
 * Provides zero-dependency L2 IEEE 1905.1a raw Ethernet transport and UDP 19051
 * fallback transport for zmesh-agent, keeping all large packet buffers off the
 * call stack (every function stack frame strictly <= 512 B).
 */
#ifndef ZMESH_AGENT_NET_H
#define ZMESH_AGENT_NET_H

#include "zmesh_agent.h"
#include <netinet/in.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

struct zmesh_agent_net {
	int                l2_fd;
	int                udp_fd;
	int                ifindex;
	uint16_t           udp_port;
	bool               l2_active;
	bool               udp_active;
	bool               udp_connected_fd;
	bool               has_ctrl_udp;
	bool               has_last_udp_peer;
	char               bridge[16];
	uint8_t            local_mac[6];
	struct sockaddr_in ctrl_udp_addr;
	struct sockaddr_in last_udp_peer;
	uint64_t           l2_rx;
	uint64_t           l2_tx;
	uint64_t           udp_rx;
	uint64_t           udp_tx;
	uint64_t           tx_errors;
	/* Off-stack packet buffers enforce -Wframe-larger-than=1536 safety */
	uint8_t            rx_raw[1600];
	uint8_t            tx_raw[1600];
};

void        zmesh_agent_net_init(struct zmesh_agent_net *net,
				 const char *bridge,
				 uint16_t udp_port,
				 const char *controller_ip);
zmesh_err_t zmesh_agent_net_open(struct zmesh_agent_net *net,
				 struct zmesh_agent_ctx *ag);
/* Attach pre-connected SOCK_DGRAM descriptors (e.g. AF_UNIX socketpair in digital-twin E2E tests) */
void        zmesh_agent_net_attach_fds(struct zmesh_agent_net *net,
				       const uint8_t local_al_mac[6],
				       int l2_dgram_fd,
				       int udp_dgram_fd);
void        zmesh_agent_net_close(struct zmesh_agent_net *net);

/* Detect bridge ifindex drift (e.g. netifd reload) and reopen Linux L2 AF_PACKET socket */
bool        zmesh_agent_net_check_reopen_l2(struct zmesh_agent_net *net,
					    struct zmesh_agent_ctx *ag);

/* Send a 1905.1 CMDU over L2 (unicast/multicast) and/or configured UDP peer */
zmesh_err_t zmesh_agent_net_send_cmdu(struct zmesh_agent_net *net,
				      const uint8_t local_al_mac[6],
				      const uint8_t dst_mac[6],
				      const uint8_t *cmdu, size_t cmdu_len,
				      bool also_udp);

/* Send a 1905.1 CMDU specifically via UDP "ZM19" to a target sockaddr_in (or connected peer) */
zmesh_err_t zmesh_agent_net_send_udp_to(struct zmesh_agent_net *net,
					const uint8_t local_al_mac[6],
					const struct sockaddr_in *dst,
					const uint8_t *cmdu, size_t cmdu_len);

/* Non-blocking receive of one CMDU from L2 0x893A (returns CMDU len, 0 ignore, -1 empty) */
ssize_t     zmesh_agent_net_recv_l2(struct zmesh_agent_net *net,
				    uint8_t src_mac_out[6],
				    uint8_t *cmdu_out, size_t cmdu_cap);

/* Non-blocking receive of one CMDU from UDP "ZM19" (returns CMDU len, 0 ignore, -1 empty) */
ssize_t     zmesh_agent_net_recv_udp(struct zmesh_agent_net *net,
				     uint8_t src_al_mac_out[6],
				     struct sockaddr_in *peer_out,
				     uint8_t *cmdu_out, size_t cmdu_cap);

/* Atomically write /tmp/zmesh-agent/status.json via .tmp + rename() */
zmesh_err_t zmesh_agent_write_status_file(const struct zmesh_agent_ctx *ag,
					  char *scratch_buf, size_t scratch_sz);

#ifdef __cplusplus
}
#endif

#endif /* ZMESH_AGENT_NET_H */
