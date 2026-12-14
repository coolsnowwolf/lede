/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef ZTE_MESH_LLDP_H
#define ZTE_MESH_LLDP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ETH_P_LLDP_8021AB	0x88CCU
#define LLDP_MAX_NEIGHBORS	24U

/* IEEE 802.1AB System Capabilities Bits */
#define LLDP_CAP_BRIDGE		0x0004U
#define LLDP_CAP_WLAN_AP	0x0008U
#define LLDP_CAP_ROUTER		0x0010U

struct lldp_neighbor {
	bool used;
	uint8_t chassis_mac[6];
	uint8_t src_mac[6];
	int rx_ifindex;
	char rx_ifname[16];
	char port_id[36];
	char sys_name[68];
	char sys_desc[96];
	char ipv4[16];
	uint16_t caps_supported;
	uint16_t caps_enabled;
	uint16_t ttl_sec;
	uint32_t link_mbps;
	uint8_t duplex;		/* 0 = unknown, 1 = half, 2 = full */
	int64_t first_seen_mono;
	int64_t last_seen_mono;
};

struct lldp_ctx {
	struct lldp_neighbor peers[LLDP_MAX_NEIGHBORS];
};

void lldp_init(struct lldp_ctx *ctx);
bool lldp_rx_packet(struct lldp_ctx *ctx, int rx_ifindex, const char *rx_ifname,
		    const uint8_t local_mac[6], const uint8_t src_mac[6],
		    const uint8_t *payload, size_t payload_len, int64_t now_mono);
void lldp_prune_stale(struct lldp_ctx *ctx, int64_t now_mono);
int lldp_forget_neighbor(struct lldp_ctx *ctx, const uint8_t mac[6]);
size_t lldp_build_frame(const uint8_t chassis_mac[6], const char *port_ifname,
			const char *sys_name, const char *sys_desc,
			const uint8_t ipv4[4], bool is_router, bool is_ap,
			uint32_t port_speed_mbps, uint16_t ttl_sec,
			uint8_t *out_payload, size_t out_cap);

#endif /* ZTE_MESH_LLDP_H */
