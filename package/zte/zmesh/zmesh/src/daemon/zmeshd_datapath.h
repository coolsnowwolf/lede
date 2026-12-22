/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmeshd_datapath.h — L0 Reactive Sub-Millisecond Roaming Datapath Engine
 *
 * Implements:
 *  1. Non-blocking Linux NETLINK_ROUTE (RTNLGRP_NEIGH | RTNLGRP_LINK) listener
 *     detecting AF_BRIDGE FDB port migrations and hot-plugged bridge slaves.
 *  2. Native <40us AF_BRIDGE RTM_DELNEIGH (NTF_MASTER | NTF_SELF) stale FDB flush.
 *  3. Zero-fork /sys/class/net/<br>/brforward binary FDB port resolver.
 *  4. ZX279133 NPU /dev/zx279133-ctl ZTE_NPU_CTL_IOC_MESH_ROAM ('N', 0x0b)
 *     single-STA FDB + flow flush (strictly flags=0, NEVER ALL_BACKHAUL; FG-ZRM-26).
 *  5. Per-slave-port IEEE 802.3 RARP (0x8035, op=3, eth.h_source=sta_mac)
 *     excluding new_ifindex and pure local non-WDS AP VAPs (FG-ZRM-03, FG-ZRM-27).
 */
#ifndef ZMESHD_DATAPATH_H
#define ZMESHD_DATAPATH_H

#include "zmesh_common.h"
#include "zmeshd_net.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ZMESHD_DP_PORT_CACHE_SZ  128U
#define ZMESHD_DP_IDEM_CACHE_SZ  32U
#define ZMESHD_DP_IDEM_WINDOW_MS 250ULL
#define ZMESHD_DP_NL_BUF_SZ      4096U

/* Exact ABI mirror of ZWRT 737/739 kernel patch struct zte_npu_mesh_roam_req (24B) */
struct zmesh_npu_roam_req_abi {
	uint8_t  sta_mac[6];
	uint16_t vid;
	uint32_t new_ifindex;
	uint32_t flags;         /* MUST ALWAYS be 0 for single-STA roam (FG-ZRM-26) */
	uint32_t flushed_fdb;   /* out */
	uint32_t flushed_flows; /* out */
};

_Static_assert(sizeof(struct zmesh_npu_roam_req_abi) == 24U,
	       "ZTE NPU 0x0b struct zmesh_npu_roam_req_abi must be 24 bytes");

#ifndef NTF_SELF
#define NTF_SELF   0x02U
#endif
#ifndef NTF_MASTER
#define NTF_MASTER 0x04U
#endif

/* Linux /sys/class/net/<br>/brforward binary record (16 bytes) */
struct zmesh_br_fdb_rec {
	uint8_t  mac_addr[6];
	uint8_t  port_no;
	uint8_t  is_local;
	uint32_t ageing_timer_value;
	uint8_t  port_hi;
	uint8_t  pad0;
	uint16_t unused;
};

_Static_assert(sizeof(struct zmesh_br_fdb_rec) == 16U,
	       "Linux brforward FDB record must be 16 bytes");

typedef int (*zmeshd_npu_roam_hook_fn)(const struct zmesh_npu_roam_req_abi *req,
				       uint32_t *flushed_fdb_out,
				       uint32_t *flushed_flows_out,
				       void *ctx);

typedef void (*zmeshd_rarp_tx_hook_fn)(int out_ifindex, const char *out_ifname,
				       const uint8_t *frame, size_t frame_len,
				       void *ctx);

typedef void (*zmeshd_fdb_del_hook_fn)(const uint8_t sta_mac[6], uint32_t old_ifindex,
				       uint8_t ndm_flags, void *ctx);

typedef bool (*zmeshd_mac_ignore_fn)(const uint8_t mac[6], void *ctx);

typedef void (*zmeshd_port_roam_cb_fn)(const uint8_t sta_mac[6],
				       uint32_t old_ifindex, const char *old_ifname,
				       uint32_t new_ifindex, const char *new_ifname,
				       void *ctx);

struct zmesh_sta_port_slot {
	bool     used;
	uint8_t  sta_mac[6];
	uint32_t ifindex;
	char     ifname[16];
	uint64_t ts_ms;
};

struct zmesh_roam_idem_slot {
	bool     used;
	uint8_t  sta_mac[6];
	uint8_t  bssid[6];
	uint32_t new_ifindex;
	uint64_t ts_ms;
};

struct zmeshd_datapath {
	char                        bridge[32];
	char                        sysfs_root[160];
	int                         nl_ev_fd;
	int                         nl_cmd_fd;
	int                         npu_fd;
	bool                        npu_probed_absent;
	bool                        fast_offload;
	uint32_t                    nl_seq;

	uint16_t                    slave_port_no[ZMESHD_NET_MAX_SLAVES];
	struct zmesh_sta_port_slot  sta_ports[ZMESHD_DP_PORT_CACHE_SZ];
	struct zmesh_roam_idem_slot idem[ZMESHD_DP_IDEM_CACHE_SZ];
	uint8_t                     nl_rx_buf[ZMESHD_DP_NL_BUF_SZ];

	/* Observability counters */
	uint64_t                    reactive_migrations;
	uint64_t                    npu_roam_flushes;
	uint64_t                    npu_flushed_fdb;
	uint64_t                    npu_flushed_flows;
	uint64_t                    fdb_flushes;
	uint64_t                    rarp_sent;
	uint64_t                    idem_suppressed;

	/* Injectable callbacks for daemon coupling & offline unit testing */
	zmeshd_mac_ignore_fn        ignore_mac_cb;
	void                       *ignore_mac_ctx;
	zmeshd_port_roam_cb_fn      on_port_roam_cb;
	void                       *on_port_roam_ctx;
	zmeshd_npu_roam_hook_fn     npu_hook;
	void                       *npu_hook_ctx;
	zmeshd_rarp_tx_hook_fn      rarp_hook;
	void                       *rarp_hook_ctx;
	zmeshd_fdb_del_hook_fn      fdb_del_hook;
	void                       *fdb_del_hook_ctx;
};

void zmeshd_datapath_init(struct zmeshd_datapath *dp, const char *bridge, bool fast_offload);
zmesh_err_t zmeshd_datapath_open(struct zmeshd_datapath *dp, struct zmeshd_net *net);
void zmeshd_datapath_close(struct zmeshd_datapath *dp);

void zmeshd_datapath_sync_bridge_ports(struct zmeshd_datapath *dp, const struct zmeshd_net *net);

/* Drain non-blocking RTNLGRP_NEIGH / RTNLGRP_LINK socket events */
void zmeshd_datapath_pump_netlink(struct zmeshd_datapath *dp, struct zmeshd_net *net,
				  uint64_t now_ms);

/* Deterministic FDB event injector (shared by Linux Netlink & unit tests) */
bool zmeshd_datapath_handle_fdb_learn(struct zmeshd_datapath *dp, struct zmeshd_net *net,
				      const uint8_t sta_mac[6], uint32_t new_ifindex,
				      const char *opt_ifname, uint16_t ndm_state,
				      uint64_t now_ms);

/* Resolve a MAC's current bridge port via /sys/class/net/<br>/brforward (zero fork) */
bool zmeshd_datapath_lookup_fdb_port(struct zmeshd_datapath *dp, const struct zmeshd_net *net,
				     const uint8_t mac[6], uint32_t *ifindex_out,
				     char *ifname_out, size_t ifname_cap);

/* Look up or update STA's tracked bridge port in L0 cache */
bool zmeshd_datapath_get_sta_port(const struct zmeshd_datapath *dp, const uint8_t sta_mac[6],
				  uint32_t *ifindex_out, char *ifname_out, size_t ifname_cap);

void zmeshd_datapath_record_sta_port(struct zmeshd_datapath *dp, const uint8_t sta_mac[6],
				     uint32_t ifindex, const char *ifname, uint64_t now_ms);

/*
 * Execute full L0 roam flush pipeline with 250ms (sta_mac, new_bssid, new_ifindex) idempotency:
 *   1. Native RTM_DELNEIGH (NTF_MASTER | NTF_SELF) on old_ifindex (if old != 0 && old != new)
 *   2. ZTE NPU ioctl('N', 0x0b) with flags=0 and new_ifindex (if fast_offload)
 *   3. 60B 0x8035 RARP (eth.h_source=sta_mac) out bridge slaves except new_ifindex & local APs
 * Returns true if flush executed, false if suppressed by 250ms idempotency window.
 */
bool zmeshd_datapath_exec_roam_flush(struct zmeshd_datapath *dp, struct zmeshd_net *net,
				     const uint8_t sta_mac[6], const uint8_t new_bssid[6],
				     uint32_t old_ifindex, const char *old_ifname,
				     uint32_t new_ifindex, const char *new_ifname,
				     uint64_t now_ms);

/* Check whether an interface name is a pure local non-WDS wireless fronthaul AP VAP */
bool zmeshd_datapath_is_pure_local_ap_if(const char *ifname);

#ifdef __cplusplus
}
#endif

#endif /* ZMESHD_DATAPATH_H */
