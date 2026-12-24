/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmesh_ir.h — Canonical Intermediate Representation (zmesh-ir)
 * Shared contract between zmeshd, zmeshd-ir translator modules, and zmesh-agent.
 */
#ifndef ZMESH_IR_H
#define ZMESH_IR_H

#include "zmesh_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Unified AKM bitmask shared across zmeshd, WSC M2, ZMesh-Ext v1, and zmesh-agent */
#define ZMESH_AKM_PSK2           0x01U  /* WPA2-PSK (CCMP) */
#define ZMESH_AKM_SAE            0x02U  /* WPA3-SAE */
#define ZMESH_AKM_PSK2_SAE       0x03U  /* WPA2-PSK + WPA3-SAE Mixed (sae-mixed) */
#define ZMESH_AKM_OPEN           0x04U  /* Open / None */
#define ZMESH_AKM_OWE            0x08U  /* Opportunistic Wireless Encryption */

typedef enum {
	ZMESH_ROLE_CONTROLLER   = 0,
	ZMESH_ROLE_AGENT        = 1,
	ZMESH_ROLE_AUTO         = 2
} zmesh_role_t;

typedef enum {
	ZMESH_LINK_WIRED        = 0,
	ZMESH_LINK_WIFI_4ADDR   = 1,
	ZMESH_LINK_WIFI_MTK_IE  = 2,
	ZMESH_LINK_L2TUN        = 3,
	ZMESH_LINK_80211S       = 4
} zmesh_backhaul_tier_t;

typedef enum {
	ZMESH_DIALECT_NONE      = 0,
	ZMESH_DIALECT_NL80211,
	ZMESH_DIALECT_MTWIFI_JEDI,
	ZMESH_DIALECT_MTWIFI_LOGAN,
	ZMESH_DIALECT_QCAWIFI_CFG80211,
	ZMESH_DIALECT_QCAWIFI_WEXT,
	ZMESH_DIALECT_BRCM_WL,
	ZMESH_DIALECT_RTK_8192CD
} zmesh_dialect_t;

typedef enum {
	ZMESH_IR_EV_NONE        = 0,
	ZMESH_IR_EV_NODE_SEEN,
	ZMESH_IR_EV_TOPO_UPDATE,
	ZMESH_IR_EV_AP_AUTOCFG,
	ZMESH_IR_EV_STA_ROAM,
	ZMESH_IR_EV_OEM_TELEMETRY
} zmesh_ir_event_kind_t;

/* Node capability bitmask (platform-agnostic) */
#define ZMESH_CAP_LED            (1U << 0)
#define ZMESH_CAP_REBOOT         (1U << 1)
#define ZMESH_CAP_RADIO_OVERRIDE (1U << 2)
#define ZMESH_CAP_UPGRADE        (1U << 3)
#define ZMESH_CAP_STEER          (1U << 4)
#define ZMESH_CAP_KICK           (1U << 5)
#define ZMESH_CAP_PORTS          (1U << 6)
#define ZMESH_CAP_LOCATE         (1U << 7)
#define ZMESH_CAP_11R_FT         (1U << 8)

#define ZMESH_MAX_PORTS          12U
#define ZMESH_MAX_NR_ENTRIES     12U
#define ZMESH_MAX_BTM_CANDS      3U

/* Steering mode flags (0 = default/legacy imminent BTM for 100% backward compat) */
#define ZMESH_STEER_F_SOFT       (1U << 0)  /* Phase-1 Soft BTM: disassoc_imminent=0 */
#define ZMESH_STEER_F_HARD       (1U << 1)  /* Phase-2 Hard BTM: disassoc_imminent=1 */

struct zmesh_nr_entry_ir {
	uint8_t  bssid[6];
	char     ssid[33];
	uint8_t  op_class;
	uint8_t  channel;
	uint8_t  band;
	uint16_t bw_mhz;
	char     nr_hex26[28];   /* 13-byte headless Neighbor Report body (FG-ZRM-08/09) */
	char     btm_hex32[34];  /* 16-byte Neighbor Report body + 03 01 <pref> */
};

struct zmesh_port_ir {
	uint8_t  slot;           /* 1-based physical port slot */
	char     ifname[16];     /* e.g. "port1", "lan1" */
	char     label[16];      /* e.g. "WAN/LAN1", "LAN2" */
	char     role[12];       /* "wan", "lan", "uplink" */
	bool     up;
	bool     is_uplink;
	uint32_t speed_mbps;
	uint32_t max_speed_mbps;
	char     duplex[8];      /* "full", "half", "" */
};

struct zmesh_radio_ir {
	uint8_t         ruid[6];
	uint8_t         bssid[6];
	bool            bssid_verified; /* FG-ZRM-10: true only when verified unicast AP MAC */
	uint8_t         band;           /* 0=2.4G, 1=5G, 2=6G */
	uint8_t         channel;
	uint16_t        bw_mhz;
	uint8_t         max_nss;
	int8_t          txpower;
	uint8_t         chan_util_pct;
	bool            disabled;
	bool            present;
	uint16_t        sta_count;
	uint32_t        nr_hash;
	zmesh_dialect_t dialect;
	char            ifname[16];
	char            htmode[12];
	char            ssid[33];
	char            power_level[16];   /* "high", "middle", "low", "" */
	char            txpower_label[16]; /* human-readable level or "" */
};

struct zmesh_node_ir {
	uint8_t               al_mac[6];
	uint8_t               parent_mac[6];
	char                  name[48];
	char                  vendor[32];
	char                  model[48];
	char                  serial_number[32];
	char                  proto_id[32];
	char                  profile_id[48];
	char                  mgmt_ip[46];
	char                  fw_ver[32];
	char                  hw_ver[24];
	char                  backhaul_port[16];
	char                  rx_ifname[16];
	zmesh_role_t          role;
	zmesh_backhaul_tier_t backhaul;
	uint8_t               link_tier;	/* what the node reports + 1, 0: nothing */
	uint8_t               hops;
	int8_t                link_rssi_dbm;
	int8_t                rssi_offset_db;
	uint16_t              link_tx_mbps;
	uint16_t              link_rx_mbps;
	int8_t                light_state; /* -1=unknown, 0=off, 1=on */
	uint16_t              caps_mask;
	bool                  ssh_managed;
	bool                  online;
	uint64_t              last_seen_ms;
	uint32_t              rx_packets;
	uint32_t              nr_pushed_hash;
	uint8_t               radio_count;
	struct zmesh_radio_ir radios[ZMESH_MAX_RADIOS];
	uint8_t               port_count;
	struct zmesh_port_ir  ports[ZMESH_MAX_PORTS];
	char                  eth_layout[24];
	bool                  encrypted_ready;
	bool                  need_re_pair;
	char                  tx_status[16];
};

/* Client telemetry source bitmask */
#define ZMESH_CLI_SRC_1905_ASSOC   (1U << 0)
#define ZMESH_CLI_SRC_1905_METRICS (1U << 1)
#define ZMESH_CLI_SRC_OEM_WIFI     (1U << 2)
#define ZMESH_CLI_SRC_OEM_WIRED    (1U << 3)
#define ZMESH_CLI_SRC_LOCAL_HAPD   (1U << 4)

struct zmesh_client_ir {
	uint8_t  mac[6];
	uint8_t  bssid[6];
	char     ip[46];
	char     hostname[64];
	char     conn_type[12];   /* "wifi" or "wired" */
	char     band[12];        /* "2.4G", "5G", "6G", "LAN" */
	char     vap_role[16];    /* "main", "guest" */
	char     port_label[16];  /* e.g. "LAN", "LAN2" */
	char     phy_mode[16];    /* e.g. "11ax", "11ac", "eth" */
	int8_t   signal_dbm;      /* negative dBm (-100..-10), 0=unknown */
	uint16_t tx_mbps;
	uint16_t rx_mbps;
	uint32_t online_sec;
	uint8_t  source_bit;      /* ZMESH_CLI_SRC_* */
	bool     btm_capable;
	bool     rrm_capable;
	uint16_t roam_count;
};

/* FG-ZRM-28: Never collide with ordinals 0..13; append new roaming actions >= 14 */
typedef enum {
	ZMESH_ACT_NONE          = 0,
	ZMESH_ACT_LED_ON        = 1,
	ZMESH_ACT_LED_OFF       = 2,
	ZMESH_ACT_REBOOT        = 3,
	ZMESH_ACT_LOCATE        = 4,
	ZMESH_ACT_TXPOWER       = 5,
	ZMESH_ACT_RADIO_CFG     = 6,
	ZMESH_ACT_WIRELESS_SYNC = 7,
	ZMESH_ACT_KICK          = 8,
	ZMESH_ACT_BLOCK         = 9,
	ZMESH_ACT_UNBLOCK       = 10,
	ZMESH_ACT_STEER         = 11,
	ZMESH_ACT_UNBIND        = 12,
	ZMESH_ACT_ADOPT         = 13,
	ZMESH_ACT_SYNC_NR       = 14,
	ZMESH_ACT_ROAM_FLUSH    = 15,
	ZMESH_ACT_SYNC_FT       = 16
} zmesh_action_kind_t;

struct zmesh_action_ir {
	zmesh_action_kind_t             kind;
	uint8_t                         band;            /* 0=2.4G, 1=5G, 2=6G */
	uint8_t                         channel;         /* 0=auto */
	char                            htmode[16];      /* "auto", "HE20", "HE40", "HE80", "HE160" */
	char                            power_level[16]; /* "high", "middle", "low", "0", "1", "2" */
	int8_t                          txpower_dbm;
	bool                            disabled;
	uint8_t                         sta_mac[6];
	uint8_t                         src_bssid[6];
	uint8_t                         target_bssid[6];
	uint8_t                         new_owner_al[6];
	uint16_t                        disassoc_timer;
	uint8_t                         steer_flags;     /* ZMESH_STEER_F_* */
	uint8_t                         cand_count;
	char                            cand_nr_hex[ZMESH_MAX_BTM_CANDS][34];
	const struct zmesh_nr_entry_ir *nr_entries;
	uint8_t                         nr_count;
	bool                            ft_enable;
	uint16_t                        mdid;
	char                            kh_key_hex[33];
};

struct zmesh_intent_ir {
	uint32_t tx_id;
	char     ssid[33];
	char     passphrase[65];
	uint8_t  akm_mask;
	uint8_t  channel_2g;
	uint8_t  channel_5g;
	bool     band_steering;
	bool     roam_11k;
	bool     roam_11v;
	bool     roam_11r;
	uint16_t mdid;
	bool     split_band;
	char     ssid_5g[33];
	char     passphrase_5g[65];
	uint8_t  akm_mask_5g;
	char     ssid_5gh[33];
	char     passphrase_5gh[65];
	uint8_t  akm_mask_5gh;
};

struct zmesh_roam_req_ir {
	uint8_t  sta_mac[6];
	uint8_t  src_bssid[6];
	uint8_t  dst_bssid[6];
	uint8_t  dst_channel;
	uint8_t  dst_op_class;
	uint16_t disassoc_timer;
	uint8_t  steer_flags;  /* ZMESH_STEER_F_* */
	uint8_t  cand_count;
	char     cand_nr_hex[ZMESH_MAX_BTM_CANDS][34];
	char     ifname[16];
};

struct zmesh_ir_event {
	zmesh_ir_event_kind_t kind;
	char                  source_proto[32];
	uint8_t               src_mac[6];
	struct zmesh_node_ir  node;
	struct zmesh_roam_req_ir roam;
	char                  summary[96];
};

const char *zmesh_dialect_name(zmesh_dialect_t d);
zmesh_dialect_t zmesh_dialect_from_name(const char *name);
const char *zmesh_role_name(zmesh_role_t r);

#ifdef __cplusplus
}
#endif

#endif /* ZMESH_IR_H */
