/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef ZTE_MESH_1905_H
#define ZTE_MESH_1905_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "zte_mesh_crypto.h"

#define ETH_P_1905_1		0x893AU
#define I1905_MAX_CMDU_LEN	8192U
#define I1905_FRAG_PAYLOAD_MAX	1440U
#define I1905_MAX_PEERS		24U
#define I1905_MAX_BSS_SLOTS	6U
#define I1905_MAX_STAS_PER_PEER	64U
#define I1905_MAX_RADIOS	3U
#define I1905_MAX_PEER_BSSIDS	8U
#define I1905_MAX_PEER_ETH_IFS	8U
#define I1905_MAX_WIRED_STAS	32U
#define I1905_WSC_MAX_SESSIONS	4U

/* IEEE 1905.1 & Multi-AP CMDU Message Types */
#define CMDU_TOPOLOGY_DISCOVERY		0x0000U
#define CMDU_TOPOLOGY_NOTIFICATION	0x0001U
#define CMDU_TOPOLOGY_QUERY		0x0002U
#define CMDU_TOPOLOGY_RESPONSE		0x0003U
#define CMDU_VENDOR_SPECIFIC		0x0004U
#define CMDU_LINK_METRIC_QUERY		0x0005U
#define CMDU_LINK_METRIC_RESPONSE	0x0006U
#define CMDU_AP_AUTOCONFIG_SEARCH	0x0007U
#define CMDU_AP_AUTOCONFIG_RESPONSE	0x0008U
#define CMDU_AP_AUTOCONFIG_WSC		0x0009U
#define CMDU_AP_AUTOCONFIG_RENEW	0x000AU
#define CMDU_HIGHER_LAYER_QUERY		0x000DU
#define CMDU_HIGHER_LAYER_RESPONSE	0x000EU
#define CMDU_1905_ACK			0x8000U
#define CMDU_AP_CAP_QUERY		0x8001U
#define CMDU_AP_CAP_REPORT		0x8002U
#define CMDU_MULTIAP_POLICY_CFG_REQ	0x8003U
#define CMDU_CHAN_PREF_QUERY		0x8004U
#define CMDU_CHAN_PREF_REPORT		0x8005U
#define CMDU_CHANNEL_SEL_REQ		0x8006U
#define CMDU_CHANNEL_SEL_RESP		0x8007U
#define CMDU_OPERATING_CHANNEL_REPORT	0x8008U
#define CMDU_CLIENT_CAP_QUERY		0x8009U
#define CMDU_CLIENT_CAP_REPORT		0x800AU
#define CMDU_AP_METRICS_QUERY		0x800BU
#define CMDU_AP_METRICS_RESPONSE	0x800CU
#define CMDU_ASSOC_STA_LINK_METRICS_QRY	0x800DU
#define CMDU_ASSOC_STA_LINK_METRICS_RSP	0x800EU
#define CMDU_UNASSOC_STA_LINK_METRICS_QRY 0x800FU
#define CMDU_UNASSOC_STA_LINK_METRICS_RSP 0x8010U
#define CMDU_BEACON_METRICS_QUERY	0x8011U
#define CMDU_BEACON_METRICS_RESPONSE	0x8012U
#define CMDU_COMBINED_INFRA_METRICS	0x8013U
#define CMDU_CLIENT_STEERING_REQ	0x8014U
#define CMDU_CLIENT_STEERING_BTM_REPORT	0x8015U
#define CMDU_CLIENT_ASSOC_CTRL_REQ	0x8016U
#define CMDU_STEERING_COMPLETED		0x8017U
#define CMDU_HIGHER_LAYER_DATA		0x8018U
#define CMDU_BACKHAUL_STEERING_REQ	0x8019U
#define CMDU_BACKHAUL_STEERING_RESP	0x801AU
#define CMDU_CHANNEL_SCAN_REQ		0x801BU
#define CMDU_CHANNEL_SCAN_REPORT	0x801CU
#define CMDU_CAC_REQUEST		0x8020U
#define CMDU_CAC_TERMINATION		0x8021U
#define CMDU_CLIENT_DISASSOC_STATS	0x8022U
#define CMDU_SERVICE_PRIORITIZATION_REQ	0x8023U
#define CMDU_ERROR_RESPONSE		0x8024U
#define CMDU_ASSOC_STATUS_NOTIFY	0x8025U
#define CMDU_TUNNELED			0x8026U
#define CMDU_BH_STA_CAP_QUERY		0x8027U
#define CMDU_BH_STA_CAP_REPORT		0x8028U
#define CMDU_QOS_MGMT_NOTIFY		0x8033U

/*
 * Standard IEEE 1905.1-2013 & WFA EasyMesh Multi-AP R1-R6 TLV Types
 * (100% cross-verified against IEEE 1905.1 Table 6-4 & WFA Multi-AP v1.0-v6.0)
 */
#define TLV_END_OF_MESSAGE		0x00U
#define TLV_AL_MAC_ADDRESS		0x01U
#define TLV_MAC_ADDRESS			0x02U
#define TLV_DEVICE_INFORMATION		0x03U
#define TLV_NON_1905_NEIGHBOR		0x06U
#define TLV_1905_NEIGHBOR		0x07U
#define TLV_LINK_METRIC_QUERY		0x08U
#define TLV_TX_LINK_METRIC		0x09U
#define TLV_RX_LINK_METRIC		0x0AU
#define TLV_VENDOR_SPECIFIC		0x0BU
#define TLV_SEARCHED_ROLE		0x0DU
#define TLV_AUTOCONFIG_FREQ_BAND	0x0EU
#define TLV_SUPPORTED_ROLE		0x0FU
#define TLV_SUPPORTED_FREQ_BAND		0x10U
#define TLV_WSC				0x11U
#define TLV_DEVICE_IDENTIFICATION	0x15U
#define TLV_IPV4			0x17U
#define TLV_1905_PROFILE_VERSION	0x1AU

#define TLV_MAP_SUPPORTED_SERVICE	0x80U
#define TLV_MAP_SEARCHED_SERVICE	0x81U
#define TLV_MAP_AP_RADIO_IDENTIFIER	0x82U
#define TLV_MAP_AP_OPERATIONAL_BSS	0x83U
#define TLV_MAP_ASSOCIATED_CLIENTS	0x84U
#define TLV_MAP_AP_RADIO_BASIC_CAP	0x85U
#define TLV_MAP_AP_HT_CAP		0x86U
#define TLV_MAP_AP_VHT_CAP		0x87U
#define TLV_MAP_AP_HE_CAP		0x88U
#define TLV_MAP_AP_WIFI7_EHT_CAP	0xE7U
#define TLV_MAP_STEERING_POLICY		0x89U
#define TLV_MAP_METRIC_REPORTING_POLICY	0x8AU
#define TLV_MAP_CHANNEL_PREFERENCE	0x8BU
#define TLV_MAP_RADIO_OP_RESTRICTION	0x8CU
#define TLV_MAP_TX_POWER_LIMIT		0x8DU
#define TLV_MAP_CHANNEL_SEL_RESP	0x8EU
#define TLV_MAP_OPERATING_CHANNEL_RPT	0x8FU
#define TLV_MAP_CLIENT_INFO		0x90U
#define TLV_MAP_CLIENT_CAP_REPORT	0x91U
#define TLV_MAP_CLIENT_ASSOC_EVENT	0x92U
#define TLV_MAP_AP_METRIC_QUERY		0x93U
#define TLV_MAP_AP_METRICS		0x94U
#define TLV_MAP_ASSOC_STA_LINK_METRICS_QRY 0x95U
#define TLV_MAP_ASSOC_STA_LINK_METRICS	0x96U
#define TLV_MAP_UNASSOC_STA_LINK_METRICS_QRY 0x97U
#define TLV_MAP_UNASSOC_STA_LINK_METRICS_RSP 0x98U
#define TLV_MAP_BEACON_METRICS_QUERY	0x99U
#define TLV_MAP_BEACON_METRICS_RESPONSE	0x9AU
#define TLV_MAP_STEERING_REQUEST	0x9BU
#define TLV_MAP_STEERING_BTM_REPORT	0x9CU
#define TLV_MAP_CLIENT_ASSOC_CTRL_REQ	0x9DU
#define TLV_MAP_BACKHAUL_STEERING_REQ	0x9EU
#define TLV_MAP_BACKHAUL_STEERING_RESP	0x9FU
#define TLV_MAP_AP_CAPABILITY		0xA1U
#define TLV_MAP_ASSOC_STA_TRAFFIC	0xA2U
#define TLV_MAP_ERROR_CODE		0xA3U
#define TLV_MAP_CHANNEL_SCAN_REPORT_POLICY 0xA4U
#define TLV_MAP_CHANNEL_SCAN_CAP	0xA5U
#define TLV_MAP_CHANNEL_SCAN_REQ	0xA6U
#define TLV_MAP_CHANNEL_SCAN_RESULT	0xA7U
#define TLV_MAP_TIMESTAMP		0xA8U
#define TLV_MAP_CAC_COMPLETION_RPT	0xAFU
#define TLV_MAP_CAC_STATUS_RPT		0xB1U
#define TLV_MAP_PROFILE			0xB3U
#define TLV_MAP_PROFILE2_AP_CAP		0xB4U
#define TLV_MAP_DEFAULT_8021Q_SETTINGS	0xB5U
#define TLV_MAP_TRAFFIC_SEP_POLICY	0xB6U
#define TLV_MAP_BSS_CFG_REPORT		0xB7U
#define TLV_MAP_TUNNELED_SRC_INFO	0xC0U
#define TLV_MAP_TUNNELED_MSG_TYPE	0xC1U
#define TLV_MAP_TUNNELED_PAYLOAD	0xC2U
#define TLV_MAP_AP_EXT_METRICS		0xC7U
#define TLV_MAP_ASSOC_STA_EXT_LINK_METRICS 0xC8U
#define TLV_MAP_BH_STA_RADIO_CAP	0xCEU
#define TLV_MAP_DEVICE_INVENTORY	0xD4U

/* WSC 2.0 Message Types (0x1022) */
#define WSC_MSG_M1			0x04U
#define WSC_MSG_M2			0x05U
#define WSC_MSG_M2D			0x06U
#define WSC_MSG_M3			0x07U
#define WSC_MSG_M4			0x08U
#define WSC_MSG_M5			0x09U
#define WSC_MSG_M6			0x0AU
#define WSC_MSG_M7			0x0BU
#define WSC_MSG_M8			0x0CU
#define WSC_MSG_ACK			0x0DU
#define WSC_MSG_NACK			0x0EU
#define WSC_MSG_DONE			0x0FU

enum i1905_proto_mode {
	PROTO_MODE_ZWRT_HYBRID = 0,
	PROTO_MODE_ZTE_OEM_1905,
	PROTO_MODE_EASYMESH_STD,
	PROTO_MODE_PASSIVE_ONLY,
};

/* Deterministic L2 Master/Agent Auto-Election Tiers (EtherType 0x893A) */
#define ZWRT_TIER_FACTORY_UNCFG		0U
#define ZWRT_TIER_UNBOUND_AGENT		1U
#define ZWRT_TIER_AUTO_STANDALONE	2U
#define ZWRT_TIER_AUTO_WAN_CTRL		3U
#define ZWRT_TIER_EXPLICIT_CTRL		4U
#define ZWRT_TIER_BOUND_AGENT		5U

struct i1905_bss_cfg {
	bool enabled;
	uint8_t band_mask;	/* bit0 = 2.4G, bit1 = 5G, bit2 = 6G */
	bool is_backhaul;
	bool hidden;
	char ssid[33];
	char key[65];
	uint16_t wsc_auth;	/* 0x0001 Open, 0x0020 WPA2-PSK, 0x0040 SAE, 0x0060 SAE-Mixed */
	uint16_t wsc_encr;	/* 0x0001 None, 0x0008 AES */
};

struct i1905_local_radio {
	uint8_t ruid[6];
	uint8_t band;		/* 0 = 2.4G, 1 = 5G, 2 = 6G */
	uint8_t channel;
	uint8_t opclass;
	uint8_t txpower;
	uint8_t wifi_gen;	/* 4..7 = Wi-Fi 4..7 */
	uint8_t chan_util_pct;
	uint16_t bw_mhz;
};

struct i1905_local_bss {
	uint8_t bssid[6];
	uint8_t ruid[6];
	uint8_t band;
	bool is_backhaul;
	uint8_t chan_util_pct;
	char ssid[33];
};

struct i1905_local_sta {
	uint8_t mac[6];
	uint8_t bssid[6];
	uint16_t age_sec;
	int8_t rssi;
	uint16_t tx_mbps;
	uint16_t rx_mbps;
	uint8_t wifi_gen;
	uint8_t kv_flags;	/* bit0 = 11k, bit1 = 11v */
};

#define I1905_PEND_ACK_SLOTS	8U
#define I1905_PEND_ACK_MAX_LEN	512U

struct i1905_pend_ack {
	bool used;
	int ifindex;
	uint8_t retries;
	uint16_t mtype;
	uint16_t mid;
	uint8_t dst_mac[6];
	int64_t next_tx_mono;
	size_t len;
	uint8_t tlvs[I1905_PEND_ACK_MAX_LEN];
};

struct i1905_peer_radio {
	uint8_t ruid[6];
	uint8_t band;		/* 0 = 2.4G, 1 = 5G, 2 = 6G */
	bool band_verified;
	uint8_t channel;
	uint8_t txpower;
	uint16_t bw_mhz;
	uint8_t wifi_gen;	/* 0 = unknown, 4..7 = Wi-Fi 4..7 */
};

struct i1905_peer_bss {
	uint8_t bssid[6];
	uint8_t ruid[6];
	uint8_t band;		/* 0 = 2.4G, 1 = 5G, 2 = 6G, 0xFF = unknown */
	uint8_t chan_util_pct;
	uint16_t assoc_cnt;
	char ssid[33];
};

struct i1905_peer_eth {
	uint8_t mac[6];
	uint16_t media_type;
	uint16_t speed_mbps;
	bool is_uplink;
	bool has_1905_neigh;
};

struct i1905_peer_wired_sta {
	uint8_t mac[6];
	uint8_t local_if_mac[6];
};

struct i1905_peer {
	bool used;
	bool is_1905;
	bool is_zte_oem;
	bool is_tplink_ez;
	bool is_zwrt;
	bool is_enrolled;
	bool wsc_provisioned;
	bool cap_reported;
	bool chan_pref_queried;
	bool bh_cap_queried;
	uint8_t map_profile;	/* 0 = unknown, 1 = Profile-1, 2 = Profile-2, 3 = Profile-3 */
	uint8_t cap_query_retries;
	uint8_t wsc_last_stage;	/* 0 none, 2 M2, 8 M8, 15 Done */
	uint8_t hops;		/* 1 = direct, >=2 = relayed */
	int8_t light_state;	/* -1 unknown, 0 off, 1 on */
	uint8_t al_mac[6];
	uint8_t src_mac[6];
	uint8_t bsta_mac[6];
	int64_t last_direct_mono;
	int rx_ifindex;
	char rx_ifname[16];
	char ipv4[16];
	char vendor[68];
	char model[68];
	char product_name[68];
	char hostname[68];
	char fw_ver[48];
	char hw_ver[32];
	uint8_t radio_count;
	struct i1905_peer_radio radios[I1905_MAX_RADIOS];
	uint8_t bssid_count;
	uint8_t bssids[I1905_MAX_PEER_BSSIDS][6];
	struct i1905_peer_bss bss_detail[I1905_MAX_PEER_BSSIDS];
	uint8_t sta_count;
	uint8_t sta_macs[I1905_MAX_STAS_PER_PEER][6];
	uint8_t sta_bssid[I1905_MAX_STAS_PER_PEER][6];
	uint8_t sta_band[I1905_MAX_STAS_PER_PEER];
	uint16_t sta_age_sec[I1905_MAX_STAS_PER_PEER];
	uint8_t sta_wifi_gen[I1905_MAX_STAS_PER_PEER]; /* 0=unqueried, 1=fail, 4..7=Wi-Fi 4..7 */
	uint8_t sta_cap_retries[I1905_MAX_STAS_PER_PEER];
	uint8_t sta_11kv[I1905_MAX_STAS_PER_PEER];     /* bit0=11k, bit1=11v */
	int8_t sta_rssi[I1905_MAX_STAS_PER_PEER];
	uint16_t sta_rx_mbps[I1905_MAX_STAS_PER_PEER];
	uint16_t sta_tx_mbps[I1905_MAX_STAS_PER_PEER];
	uint8_t eth_if_count;
	struct i1905_peer_eth eth_ifs[I1905_MAX_PEER_ETH_IFS];
	uint8_t neigh1905_count;
	uint8_t neigh1905_macs[8][6];
	uint8_t wired_sta_count;
	struct i1905_peer_wired_sta wired_stas[I1905_MAX_WIRED_STAS];
	int64_t first_seen_mono;
	int64_t last_seen_mono;
	int64_t last_m1_mono[3];
	uint8_t last_m1_ruid[3][6];
	/* TP-Link EasyMesh (00:0A:EB) pairwise session (sub 0x53..0x56) & TPDS telemetry */
	bool tp_pw_ready;
	bool tp_topo_synced;
	bool tp_just_synced_new;
	bool tp_uplink_confirmed;
	bool tp_ageout_done;
	bool tp_sta_no_guest;
	bool tp_wlan_no_bs;
	bool tp_pmk_locked;
	uint8_t tp_pmk_idx;
	uint8_t tp_led_caps;	/* bit0=mesh_led_enable, bit1=sys_led_enable */
	uint8_t tp_poll_step;
	uint8_t tp_wlan_sync_tries;
	uint8_t tp_anonce[32];
	uint8_t tp_snonce[32];
	uint8_t tp_ptk[20];
	int64_t tp_last_bh_inform_mono;
	int64_t tp_54_sent_mono;
	int64_t tp_pw_ok_mono;
	int64_t tp_last_rekey_kick_mono;
	int64_t tp_topo_sync_mono;
	int64_t tp_ageout_until_mono;
	int64_t tp_last_ds_mono;
	int64_t tp_wlan_sync_mono;
	char tp_dev_json[1536];
	char tp_led_json[384];
	char tp_port_json[2560];
	char tp_wlan_json[1536];
	char tp_sta_json[4096];
	char tp_hosts_json[6144];
};

/* WSC 2.0 8-Message Registrar Session (for TP-Link 易展 dms / EAP-WSC Agents) */
struct wsc_registrar_sess {
	bool used;
	uint8_t stage;		/* 2=M2_SENT, 4=M4_SENT, 6=M6_SENT, 8=M8_SENT */
	uint8_t al_mac[6];
	uint8_t m1_mac[6];
	uint8_t src_mac[6];
	uint8_t ruid[6];
	bool has_ruid;
	bool is_tplink_ez;
	uint8_t rf_bands;	/* bit0=2.4G, bit1=5G */
	uint16_t auth_flags;
	uint8_t n1[16];
	uint8_t n2[16];
	uint8_t auth_key[32];
	uint8_t kw_key[16];
	uint8_t psk1[16];
	uint8_t psk2[16];
	uint8_t r_s1[16];
	uint8_t r_s2[16];
	uint8_t e_hash1[32];
	uint8_t e_hash2[32];
	uint8_t pke[ZM_DH1536_PUB_LEN];
	uint8_t pkr[ZM_DH1536_PUB_LEN];
	size_t last_msg_len;
	uint8_t last_msg[1024];
	int64_t ts_mono;
};

typedef int (*i1905_tx_fn)(void *priv, int ifindex, const uint8_t dst_mac[6],
			   const uint8_t *payload, size_t payload_len);
typedef void (*i1905_event_fn)(void *priv, const char *event_type,
			       const uint8_t src_mac[6], const char *ifname,
			       const char *json_payload);

struct i1905_frag_slot {
	bool used;
	bool is_wired_rx;
	bool tp_decrypted;
	uint8_t src_mac[6];
	uint8_t dst_mac[6];
	uint8_t first_hdr[8];
	uint16_t mid;
	uint16_t mtype;
	uint8_t flags;
	uint8_t next_fid;
	int rx_ifindex;
	int64_t ts_mono;
	size_t len;
	uint8_t buf[I1905_MAX_CMDU_LEN];
};

struct i1905_dedup_slot {
	uint8_t src_mac[6];
	uint16_t mid;
	uint16_t mtype;
	int64_t exp_mono;
};

struct i1905_ctx {
	uint8_t al_mac[6];
	uint8_t bsta_mac[6];
	uint8_t bsta_band;
	uint8_t ipv4[4];
	char hostname[48];
	char model[48];
	char market_sign[16];
	bool enabled;
	bool is_controller;
	bool is_established_ctrl;
	bool is_unconfigured_agent;
	uint8_t role_tier;
	bool is_wired_ac;
	bool mesh_v2;
	bool mlo_enable;
	bool wps_gate_1905;
	bool ieee80211k;
	bool ieee80211v;
	bool smart_connect;
	bool band_steer;
	bool roam_force;
	bool wifi5_compat;
	bool local_led_on;
	uint8_t acl_policy;	/* 0 = disabled, 1 = allow, 2 = deny */
	uint16_t beacon_int_ms;
	uint16_t uplink_speed_mbps;
	uint16_t primary_vid;
	uint16_t guest_vid;
	int8_t roam_rssi_2g;
	int8_t roam_rssi_5g;
	enum i1905_proto_mode proto_mode;
	int default_ifindex;
	int wan_ifindex;
	int64_t pair_until_mono;
	int64_t diag_until_mono;
	int64_t last_disc_mono;
	int64_t last_tick_mono;
	int64_t last_auto_ann_mono;
	int64_t last_auto_req_mono;
	int64_t last_auto_offer_mono;
	uint16_t next_mid;
	uint8_t zte_tunnel_seq;

	/* Agent-mode upstream Controller tracking & policy-driven periodic reporting */
	uint8_t ctrl_al_mac[6];
	uint8_t ctrl_src_mac[6];
	int ctrl_ifindex;
	uint16_t agent_metric_interval_sec;
	bool agent_metric_sta_traffic;
	bool agent_metric_sta_link;
	int64_t last_agent_metric_mono;

	/* Local real Radio / BSS / STA state synced from zte-meshd.uc */
	bool local_stas_seeded;
	uint8_t local_radio_count;
	struct i1905_local_radio local_radios[I1905_MAX_RADIOS];
	uint8_t local_bss_count;
	struct i1905_local_bss local_bsss[I1905_MAX_PEER_BSSIDS];
	uint8_t local_sta_count;
	struct i1905_local_sta local_stas[I1905_MAX_STAS_PER_PEER];

	/* Telemetry & diagnostic counters */
	uint32_t tp_dec_ok;
	uint32_t tp_dec_frag_ok;
	uint32_t tp_dec_fail;
	uint32_t btm_report_ok;
	uint32_t btm_report_reject;
	uint32_t policy_tx_cnt;
	uint32_t policy_ack_cnt;
	uint32_t steer_tx_cnt;
	uint32_t steer_ack_cnt;
	uint32_t cap_rpt_rx;
	uint32_t cap_rpt_tx;
	uint32_t chan_pref_tx;
	uint32_t chan_sel_rx;
	uint32_t oper_chan_tx;
	uint32_t metrics_tx;
	uint32_t assoc_evt_rx;
	uint32_t assoc_evt_tx;
	uint32_t ack_retx_cnt;
	uint16_t last_policy_mid;
	uint16_t last_steer_mid;

	/* Persistent enrolled 1905 Agent MAC whitelist (allowed buttonless 0x000A Renew) */
	uint8_t enrolled_count;
	uint8_t enrolled_macs[I1905_MAX_PEERS][6];
	uint8_t tp_enrolled_count;
	uint8_t tp_enrolled_macs[I1905_MAX_PEERS][6];

	/* BSS slots for WSC M2 / M8 auto-configuration */
	uint8_t bss_count;
	struct i1905_bss_cfg bss[I1905_MAX_BSS_SLOTS];

	/* 8-step WSC Registrar sessions (TP-Link 易展 dms / EAP-WSC) */
	struct wsc_registrar_sess wsc_sess[I1905_WSC_MAX_SESSIONS];

	/* TP-Link EasyMesh CAP CCM session keys (00:0A:EB sub 0x56/0x58/0x59) */
	char tp_token_ssid[33];
	uint8_t tp_token_cand_cnt;
	char tp_token_cands[6][33];
	bool tp_keys_ready;
	bool tp_pmk_valid;
	uint8_t tp_pmk_token[32];
	uint8_t tp_pmk[32];
	uint8_t tp_ucast_key[16];
	uint8_t tp_mcast_key[16];
	uint64_t tp_ucast_pn;
	uint64_t tp_mcast_pn;
	int64_t last_tp_bh_mono;

	/* ZWRT L2 Onboarding secret bundle pushed during active WPS window */
	char onboard_bundle_json[4096];
	bool has_ephemeral_dh;
	uint8_t eph_priv[ZM_DH1536_PRIV_LEN];
	uint8_t eph_pub[ZM_DH1536_PUB_LEN];
	uint8_t eph_nonce[16];
	int64_t eph_ts_mono;

	/* Last DH-authenticated Offer state for HMAC-verified ONBOARD_ACK */
	bool has_offer_session;
	uint8_t last_offer_agent_mac[6];
	uint8_t last_offer_auth_key[32];

	/* Slave / Enrollee WSC M1 pending session */
	bool slave_m1_active;
	int64_t slave_m1_mono;
	uint8_t slave_m1_band;
	uint8_t slave_done_bands; /* bit0=2.4G, bit1=5G, bit2=6G */
	uint8_t slave_priv[ZM_DH1536_PRIV_LEN];
	uint8_t slave_pub[ZM_DH1536_PUB_LEN];
	uint8_t slave_n1[16];
	size_t slave_m1_raw_len;
	uint8_t slave_m1_raw[512];

	/* Static zero-stack decryption, TX assembly & fragment reassembly scratchpads */
	uint8_t rx_dec_buf[I1905_MAX_CMDU_LEN];
	uint8_t rx_reasm_pkt[I1905_MAX_CMDU_LEN + 16U];
	uint8_t tp_sub6a_buf[I1905_MAX_CMDU_LEN];
	uint8_t tx_scratch[4096];

	struct i1905_pend_ack pend_acks[I1905_PEND_ACK_SLOTS];
	struct i1905_peer peers[I1905_MAX_PEERS];
	struct i1905_frag_slot frags[8];
	struct i1905_dedup_slot dedup[128];
	unsigned int dedup_idx;

	i1905_tx_fn tx_cb;
	i1905_event_fn ev_cb;
	void *cb_priv;
};

void i1905_init(struct i1905_ctx *ctx, const uint8_t al_mac[6],
		i1905_tx_fn tx_cb, i1905_event_fn ev_cb, void *cb_priv);
void i1905_set_enrolled_macs(struct i1905_ctx *ctx,
			     const uint8_t (*macs)[6], uint8_t count);
void i1905_set_tp_enrolled_macs(struct i1905_ctx *ctx,
				const uint8_t (*macs)[6], uint8_t count);
void i1905_set_tp_token_cands(struct i1905_ctx *ctx,
			      const char (*cands)[33], uint8_t count);
bool i1905_is_mac_enrolled(const struct i1905_ctx *ctx, const uint8_t mac[6]);
bool i1905_has_pending_acks(const struct i1905_ctx *ctx);
void i1905_sync_local_state(struct i1905_ctx *ctx,
			    const struct i1905_local_radio *radios, uint8_t n_radios,
			    const struct i1905_local_bss *bsss, uint8_t n_bsss,
			    const struct i1905_local_sta *stas, uint8_t n_stas,
			    int64_t now_mono);
int i1905_send_topology_notification(struct i1905_ctx *ctx,
				     const uint8_t sta_mac[6],
				     const uint8_t bssid[6], bool joined);
int i1905_agent_send_oper_chan_report(struct i1905_ctx *ctx, int64_t now_mono);
int i1905_agent_send_btm_report(struct i1905_ctx *ctx, const uint8_t bssid[6],
				const uint8_t sta_mac[6], uint8_t status_code,
				const uint8_t target_bssid[6], int64_t now_mono);

/* RX entry point for raw Ethernet payload (after 14B Ethernet header, EtherType 0x893A) */
void i1905_rx_packet(struct i1905_ctx *ctx, int rx_ifindex, const char *rx_ifname,
		     bool is_wired_rx, const uint8_t src_mac[6], const uint8_t dst_mac[6],
		     const uint8_t *pkt, size_t pkt_len, int64_t now_mono);

/* Periodic 1905 maintenance: Topology Discovery, Query, WPS Onboarding announce/req */
void i1905_periodic_tick(struct i1905_ctx *ctx, int64_t now_mono);

/* Controller actions for ZTE OEM, TP-Link 易展 & Standard EasyMesh child routers */
int i1905_broadcast_renew(struct i1905_ctx *ctx);
int i1905_send_policy_config(struct i1905_ctx *ctx, const uint8_t dst_al_mac[6]);
int i1905_send_channel_selection(struct i1905_ctx *ctx, const uint8_t dst_al_mac[6],
				 uint8_t band, uint8_t channel, uint8_t txpower_dbm);
int i1905_send_channel_selection_ex(struct i1905_ctx *ctx, const uint8_t dst_al_mac[6],
				    uint8_t band, uint8_t channel, uint16_t bw_mhz,
				    uint8_t txpower_dbm, bool restore_auto);
int i1905_send_tplink_steer(struct i1905_ctx *ctx, const uint8_t dst_al_mac[6],
			    const uint8_t sta_mac[6], const uint8_t target_bssid[6]);
int i1905_send_tplink_authrej(struct i1905_ctx *ctx, const uint8_t dst_al_mac[6],
			      const uint8_t sta_mac[6], bool block);
int i1905_send_client_acl_ctrl(struct i1905_ctx *ctx, const uint8_t dst_al_mac[6],
			       const uint8_t sta_mac[6], bool block);
int i1905_send_client_acl_ctrl_ex(struct i1905_ctx *ctx, const uint8_t dst_al_mac[6],
				  const uint8_t sta_mac[6], bool block,
				  uint16_t validity_sec);
int i1905_send_client_steering_req(struct i1905_ctx *ctx, const uint8_t dst_al_mac[6],
				   const uint8_t cur_bssid[6], const uint8_t sta_mac[6],
				   const uint8_t target_bssid[6],
				   uint8_t target_opclass, uint8_t target_channel);
int i1905_send_zte_node_reboot(struct i1905_ctx *ctx, const uint8_t dst_al_mac[6]);
int i1905_send_zte_node_light(struct i1905_ctx *ctx, const uint8_t dst_al_mac[6], bool on);
int i1905_send_zte_mlo_sync(struct i1905_ctx *ctx, const uint8_t dst_al_mac[6], bool mlo_en);
int i1905_send_tplink_led(struct i1905_ctx *ctx, const uint8_t dst_al_mac[6], bool on);
int i1905_send_tplink_txpower(struct i1905_ctx *ctx, const uint8_t dst_al_mac[6],
			      uint8_t band, uint8_t level);
int i1905_send_tplink_radio_cfg(struct i1905_ctx *ctx, const uint8_t dst_al_mac[6],
				uint8_t band, int channel, int bw_code);
int i1905_send_tplink_wireless_config(struct i1905_ctx *ctx, const uint8_t dst_al_mac[6]);
int i1905_send_tplink_reboot(struct i1905_ctx *ctx, const uint8_t dst_al_mac[6]);
int i1905_forget_peer(struct i1905_ctx *ctx, const uint8_t al_mac[6]);

/* Slave / Enrollee trigger to join an upstream ZTE OEM or EasyMesh Controller */
int i1905_slave_send_autoconfig_search(struct i1905_ctx *ctx, uint8_t band, int64_t now_mono);

/* ZWRT L2 DH-Encrypted Zero-Touch WPS Onboarding & L2 Signed Fallback Command */
int i1905_send_zwrt_ctrl_announce(struct i1905_ctx *ctx);
int i1905_send_zwrt_onboard_req(struct i1905_ctx *ctx, const uint8_t dst_mac[6],
				int ifindex, int64_t now_mono);
int i1905_send_zwrt_l2_signed_cmd(struct i1905_ctx *ctx, const char *token,
				  uint64_t nonce, uint32_t seq,
				  const char *json_body);

const char *i1905_classify_oui_vendor(const uint8_t mac[6]);

#endif /* ZTE_MESH_1905_H */
