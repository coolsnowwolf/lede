/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmesh_1905.h — Shared IEEE 1905.1a / WFA EasyMesh R2 / WSC M1-M2 /
 *                ZMesh-Ext v1 (OUI 02:5A:4D) / UDP Fallback Wire Codec
 *
 * Pure POSIX C11, zero external library dependencies, stack-frame safe.
 * Shared identically between controller (zmeshd / zmeshd-ir) and zmesh-agent.
 */
#ifndef ZMESH_1905_H
#define ZMESH_1905_H

#include "zmesh_ir.h"
#include "zmesh_crypto.h"

#ifdef __cplusplus
extern "C" {
#endif

/* IEEE 1905.1a CMDU header (8 bytes) */
#define ZMESH_1905_HDR_LEN              8U
#define ZMESH_1905_FLAG_LAST_FRAG       0x80U
#define ZMESH_1905_FLAG_RELAY           0x40U

/* IEEE 1905.1 / EasyMesh R2 Message Types */
#define ZMESH_CMDU_TOPO_DISCOVERY       0x0000U
#define ZMESH_CMDU_TOPO_NOTIFICATION    0x0001U
#define ZMESH_CMDU_TOPO_QUERY           0x0002U
#define ZMESH_CMDU_TOPO_RESPONSE        0x0003U
#define ZMESH_CMDU_VENDOR_SPECIFIC      0x0004U
#define ZMESH_CMDU_LINK_METRIC_QUERY    0x0005U
#define ZMESH_CMDU_LINK_METRIC_RESP     0x0006U
#define ZMESH_CMDU_AP_AUTOCFG_SEARCH    0x0007U
#define ZMESH_CMDU_AP_AUTOCFG_RESP      0x0008U
#define ZMESH_CMDU_AP_AUTOCFG_WSC       0x0009U
#define ZMESH_CMDU_AP_AUTOCFG_RENEW     0x000AU
#define ZMESH_CMDU_1905_ACK             0x8000U
#define ZMESH_CMDU_AP_CAP_QUERY         0x8001U
#define ZMESH_CMDU_AP_CAP_REPORT        0x8002U
#define ZMESH_CMDU_MAP_POLICY_CFG_REQ   0x8003U
#define ZMESH_CMDU_AP_METRICS_QUERY     0x800BU
#define ZMESH_CMDU_AP_METRICS_RESP      0x800CU
#define ZMESH_CMDU_ASSOC_STA_METRICS_Q  0x800DU
#define ZMESH_CMDU_ASSOC_STA_METRICS_R  0x800EU
#define ZMESH_CMDU_CLIENT_STEER_REQ     0x8014U
#define ZMESH_CMDU_CLIENT_STEER_BTM     0x8015U
#define ZMESH_CMDU_HIGHER_LAYER_DATA    0x8018U

/* IEEE 1905.1 / Multi-AP TLV Types */
#define ZMESH_TLV_EOM                   0x00U
#define ZMESH_TLV_AL_MAC                0x01U
#define ZMESH_TLV_MAC_ADDR              0x02U
#define ZMESH_TLV_DEVICE_INFO           0x03U
#define ZMESH_TLV_1905_NEIGHBOR         0x07U
#define ZMESH_TLV_LINK_METRIC_QUERY     0x08U
#define ZMESH_TLV_TX_LINK_METRIC        0x09U
#define ZMESH_TLV_RX_LINK_METRIC        0x0AU
#define ZMESH_TLV_VENDOR_SPECIFIC       0x0BU
#define ZMESH_TLV_LINK_METRIC_RESULT    0x0CU
#define ZMESH_TLV_SEARCHED_ROLE         0x0DU
#define ZMESH_TLV_AUTOCFG_FREQ_BAND     0x0EU
#define ZMESH_TLV_SUPPORTED_ROLE        0x0FU
#define ZMESH_TLV_SUPPORTED_FREQ_BAND   0x10U
#define ZMESH_TLV_WSC                   0x11U
#define ZMESH_TLV_SUPPORTED_SERVICE     0x80U
#define ZMESH_TLV_SEARCHED_SERVICE      0x81U
#define ZMESH_TLV_AP_RADIO_ID           0x82U
#define ZMESH_TLV_AP_OPER_BSS           0x83U
#define ZMESH_TLV_ASSOC_CLIENTS         0x84U
#define ZMESH_TLV_AP_RADIO_BASIC_CAPS   0x85U
#define ZMESH_TLV_METRIC_RPT_POLICY     0x8AU
#define ZMESH_TLV_CLIENT_ASSOC_EVENT    0x92U
#define ZMESH_TLV_AP_METRIC_QUERY       0x93U
#define ZMESH_TLV_AP_METRICS            0x94U
#define ZMESH_TLV_STA_MAC_ADDR          0x95U
#define ZMESH_TLV_ASSOC_STA_LINK_METRIC 0x96U
#define ZMESH_TLV_STEERING_REQ          0x9BU
#define ZMESH_TLV_STEERING_BTM_RPT      0x9EU
#define ZMESH_TLV_AP_CAP                0xA1U
#define ZMESH_TLV_ASSOC_STA_TRAFFIC_STATS 0xA2U
#define ZMESH_TLV_MULTIAP_PROFILE       0xB3U
#define ZMESH_TLV_EXT_ASSOC_STA_METRIC  0xC8U

/* Sentinel for invalid / unavailable RSSI or RCPI (FG-ZRM-13, M3-R1) */
#define ZMESH_RSSI_INVALID              ((int8_t)-127)

/* IEEE 1905.1 Roles & Services */
#define ZMESH_1905_ROLE_REGISTRAR       0x00U
#define ZMESH_1905_BAND_24G             0x00U
#define ZMESH_1905_BAND_5G              0x01U
#define ZMESH_1905_BAND_6G              0x04U
#define ZMESH_MAP_SVC_CONTROLLER        0x00U
#define ZMESH_MAP_SVC_AGENT             0x01U
#define ZMESH_MAP_PROFILE_R2            0x02U

/* ZMesh-Ext v1 (IEEE 802 LAA OUI 02:5A:4D) */
#define ZMESH_EXT_OUI_0                 0x02U
#define ZMESH_EXT_OUI_1                 0x5AU
#define ZMESH_EXT_OUI_2                 0x4DU
#define ZMESH_EXT_MAGIC                 0x5AU
#define ZMESH_EXT_VERSION               0x01U
#define ZMESH_EXT_HDR_LEN               7U  /* OUI(3) + Magic(1) + Ver(1) + SubType(1) + Flags(1) */

#define ZMESH_EXT_FLAG_ACK_REQ          0x01U
#define ZMESH_EXT_FLAG_SIGNED           0x02U
#define ZMESH_EXT_FLAG_UDP_ENCAP        0x04U

/* FG-ZRM-39: 0x08 is ZMESH_EXT_SUB_SERIAL; roaming subtypes start at 0x09 */
typedef enum {
	ZMESH_EXT_SUB_CAPS          = 0x01,
	ZMESH_EXT_SUB_INTENT_DELTA  = 0x02,
	ZMESH_EXT_SUB_2PC_CTRL      = 0x03,
	ZMESH_EXT_SUB_ROAM_STEER    = 0x04,
	ZMESH_EXT_SUB_TELEMETRY     = 0x05,
	ZMESH_EXT_SUB_AUTH_MAC      = 0x06,
	ZMESH_EXT_SUB_PORT_STATE    = 0x07,
	ZMESH_EXT_SUB_SERIAL        = 0x08,
	ZMESH_EXT_SUB_ROAM_FLUSH    = 0x09,
	ZMESH_EXT_SUB_NEIGHBOR_LIST = 0x0A,
	ZMESH_EXT_SUB_FT_CONFIG     = 0x0B
} zmesh_ext_subtype_t;

#define ZMESH_EXT_CAP_EASYMESH_R2       (1U << 0)
#define ZMESH_EXT_CAP_WSC_M1M2          (1U << 1)
#define ZMESH_EXT_CAP_IR_DELTA          (1U << 2)
#define ZMESH_EXT_CAP_2PC_ROLLBACK      (1U << 3)
#define ZMESH_EXT_CAP_ROAM_STEER        (1U << 4)
#define ZMESH_EXT_CAP_MULTI_SSID_VLAN   (1U << 5)
#define ZMESH_EXT_CAP_UDP_FALLBACK      (1U << 6)
#define ZMESH_EXT_CAP_CONTROLLER_READY  (1U << 7)
/* Agent takes one WSC TLV per band in an M2 (RF Bands of the TLV) */
#define ZMESH_EXT_CAP_WSC_PER_BAND      (1U << 8)
/* Agent can use an 802.11s backhaul (zmesh_wsc_backhaul in the M2) */
#define ZMESH_EXT_CAP_BACKHAUL          (1U << 9)

typedef enum {
	ZMESH_2PC_PREPARE  = 1,
	ZMESH_2PC_ACK      = 2,
	ZMESH_2PC_COMMIT   = 3,
	ZMESH_2PC_ROLLBACK = 4,
	ZMESH_2PC_NACK     = 5
} zmesh_2pc_phase_t;

typedef enum {
	ZMESH_PROTO_MODE_EASYMESH_STD = 0,
	ZMESH_PROTO_MODE_ZMESH_EXT    = 1
} zmesh_proto_mode_t;

/* UDP Fallback encapsulation header ("ZM19" + ver + flags + len + al_mac = 14 bytes) */
#define ZMESH_UDP_ENCAP_HDR_LEN         14U

extern const uint8_t ZMESH_1905_MCAST_MAC[6];
extern const uint8_t ZMESH_EXT_OUI[3];

struct zmesh_cmdu_hdr {
	uint8_t  version;
	uint16_t msg_type;
	uint16_t mid;
	uint8_t  fid;
	uint8_t  flags;
};

struct zmesh_cmdu_writer {
	uint8_t *buf;
	size_t   cap;
	size_t   len;
	bool     overflow;
};

struct zmesh_ext_caps_msg {
	uint32_t caps_bitmap;
	uint8_t  role;
	uint8_t  proto_mode;
	char     backend_id[32];
};

struct zmesh_ext_2pc_msg {
	uint32_t tx_id;
	uint8_t  phase;
	uint8_t  err_code;
	uint16_t deadline_sec;
};

struct zmesh_ext_telemetry_msg {
	uint8_t  radio_count;
	uint8_t  sta_count;
	uint16_t chan_util;
	int8_t   min_rcpi;
	uint8_t  link_tier;
	uint32_t uptime_s;
};

struct zmesh_client_assoc_ev {
	uint8_t al_mac[6];
	uint8_t sta_mac[6];
	uint8_t bssid[6];
	bool    joined;
};

struct zmesh_ext_roam_flush_msg {
	uint8_t sta_mac[6];
	uint8_t new_owner_al[6];
	uint8_t new_bssid[6];
};

struct zmesh_btm_report_ev {
	uint8_t src_bssid[6];
	uint8_t sta_mac[6];
	uint8_t status_code;
	bool    has_target_bssid;
	uint8_t target_bssid[6];
};

/*
 * Wireless backhaul settings of the controller, a vendor extension (OUI
 * 02:5A:4D) in the Encrypted Settings of an M2: mode, channel, ID length, ID,
 * key.
 */
#define ZMESH_BH_MODE_WIRED    0U
#define ZMESH_BH_MODE_AUTO     1U	/* wireless while there is no wired path */
#define ZMESH_BH_MODE_WIRELESS 2U

struct zmesh_wsc_backhaul {
	bool    present;
	uint8_t mode;
	uint8_t channel;
	char    mesh_id[33];
	char    key[64];
};

/* No radar channels: a backhaul must not wait for a CAC or leave on a radar */
static inline bool zmesh_bh_channel_ok(uint8_t ch)
{
	return (ch >= 36U && ch <= 48U && ch % 4U == 0U) ||
	       (ch >= 149U && ch <= 165U && ch % 4U == 1U);
}

/*
 * Caller-owned WSC M1-M2 session state (keeps function stack frames < 700 B
 * to satisfy -Wframe-larger-than=1536 on embedded musl targets).
 */
struct zmesh_wsc_session {
	uint8_t dh_priv[ZMESH_MODP1536_LEN];
	uint8_t dh_pub[ZMESH_MODP1536_LEN];
	uint8_t peer_pub[ZMESH_MODP1536_LEN];
	uint8_t dh_shared[ZMESH_MODP1536_LEN];
	uint8_t nonce_e[16];
	uint8_t nonce_r[16];
	uint8_t enrollee_mac[6];
	uint8_t auth_key[32];
	uint8_t wrap_key[16];
	uint8_t m1_raw[768];
	size_t  m1_len;
	uint8_t scratch[768];
	uint16_t peer_auth_flags;
	uint16_t peer_encr_flags;
	uint8_t peer_rf_bands;
	char    peer_vendor[32];
	char    peer_model[48];
	char    peer_serial[32];
	struct zmesh_wsc_backhaul bh; /* M2: to send once, or received */
	bool    active;
};

/* Core CMDU encode/decode */
void        zmesh_cmdu_init(struct zmesh_cmdu_writer *w, uint8_t *buf, size_t cap,
			    uint16_t msg_type, uint16_t mid, uint8_t flags);
zmesh_err_t zmesh_cmdu_put_tlv(struct zmesh_cmdu_writer *w, uint8_t type,
			       const uint8_t *val, uint16_t val_len);
zmesh_err_t zmesh_cmdu_put_vendor_tlv(struct zmesh_cmdu_writer *w, const uint8_t oui[3],
				      const uint8_t *body, uint16_t body_len);
zmesh_err_t zmesh_cmdu_finish(struct zmesh_cmdu_writer *w, size_t *out_len);

zmesh_err_t zmesh_cmdu_parse(const uint8_t *buf, size_t len,
			     struct zmesh_cmdu_hdr *hdr,
			     struct zmesh_tlv_index *tlvs);
const struct zmesh_tlv_span *
	    zmesh_tlv_find(const struct zmesh_tlv_index *tlvs, uint8_t type);
const struct zmesh_tlv_span *
	    zmesh_tlv_find_vendor(const struct zmesh_tlv_index *tlvs, const uint8_t oui[3]);

/* Standard IEEE 1905.1 / EasyMesh R2 CMDU builders */
zmesh_err_t zmesh_1905_build_discovery(uint8_t *buf, size_t cap, size_t *out_len,
				       uint16_t mid, const uint8_t al_mac[6],
				       const uint8_t if_mac[6],
				       const struct zmesh_ext_caps_msg *opt_ext);
zmesh_err_t zmesh_1905_build_topo_resp(uint8_t *buf, size_t cap, size_t *out_len,
				       uint16_t mid, const uint8_t al_mac[6],
				       uint8_t map_service,
				       const struct zmesh_ext_caps_msg *opt_ext);
zmesh_err_t zmesh_1905_build_autocfg_search(uint8_t *buf, size_t cap, size_t *out_len,
					    uint16_t mid, const uint8_t al_mac[6],
					    uint8_t band,
					    const struct zmesh_ext_caps_msg *opt_ext);
zmesh_err_t zmesh_1905_build_autocfg_resp(uint8_t *buf, size_t cap, size_t *out_len,
					  uint16_t mid, uint8_t band,
					  const struct zmesh_ext_caps_msg *opt_ext);
zmesh_err_t zmesh_1905_build_autocfg_renew(uint8_t *buf, size_t cap, size_t *out_len,
					   uint16_t mid, const uint8_t al_mac[6],
					   uint8_t band);
zmesh_err_t zmesh_1905_build_client_steer(uint8_t *buf, size_t cap, size_t *out_len,
					  uint16_t mid, const struct zmesh_roam_req_ir *req);
zmesh_err_t zmesh_1905_build_topo_notif_assoc(uint8_t *buf, size_t cap, size_t *out_len,
					      uint16_t mid, const uint8_t al_mac[6],
					      const uint8_t sta_mac[6],
					      const uint8_t bssid[6], bool joined);
zmesh_err_t zmesh_1905_parse_client_assoc_event(const struct zmesh_tlv_index *tlvs,
						const uint8_t fallback_al[6],
						struct zmesh_client_assoc_ev *out);

/* WSC 2.0 M1-M2 Enrollee & Registrar (omitted when -DZMESH_NO_WSC is set) */
#ifndef ZMESH_NO_WSC
void        zmesh_wsc_session_clear(struct zmesh_wsc_session *sess);
zmesh_err_t zmesh_wsc_build_m1_cmdu(struct zmesh_wsc_session *sess,
				    const uint8_t al_mac[6], const uint8_t ruid[6],
				    uint16_t mid,
				    const struct zmesh_ext_caps_msg *opt_ext,
				    uint8_t *buf, size_t cap, size_t *out_len);
zmesh_err_t zmesh_wsc_parse_m1_tlv(const uint8_t *wsc_val, size_t wsc_len,
				   struct zmesh_wsc_session *sess);
zmesh_err_t zmesh_wsc_build_m2_cmdu(struct zmesh_wsc_session *sess,
				    const uint8_t ruid[6],
				    const struct zmesh_intent_ir *intent,
				    uint16_t mid,
				    const struct zmesh_ext_caps_msg *opt_ext,
				    uint8_t *buf, size_t cap, size_t *out_len);
/*
 * TLV stream (no CMDU header, EOM included) for an M2 CMDU carrying one
 * WSC TLV per entry of intents[0..n), all with RF Bands rf_bands: the
 * agent learns intents[i] as SSID index i of that band. Long streams go
 * out through a fragmenting sender; each WSC TLV is at most 768 bytes.
 * manufacturer: WSC Manufacturer of every M2, NULL or "" for "ZWRT".
 */
zmesh_err_t zmesh_wsc_build_m2_tlvs(struct zmesh_wsc_session *sess,
				    const uint8_t ruid[6],
				    const struct zmesh_intent_ir *intents, size_t n,
				    uint8_t rf_bands, const char *manufacturer,
				    uint8_t *buf, size_t cap, size_t *out_len);
/*
 * M2 with one WSC TLV per entry: TLV i carries intents[i] and RF Bands
 * rf_bands[i] (n <= 2, so the CMDU still fits one 1905 frame).
 */
zmesh_err_t zmesh_wsc_build_m2_multi_cmdu(struct zmesh_wsc_session *sess,
					  const uint8_t ruid[6],
					  const struct zmesh_intent_ir *intents,
					  const uint8_t *rf_bands, size_t n,
					  uint16_t mid,
					  const struct zmesh_ext_caps_msg *opt_ext,
					  uint8_t *buf, size_t cap, size_t *out_len);
zmesh_err_t zmesh_wsc_parse_m2_tlv(struct zmesh_wsc_session *sess,
				   const uint8_t *wsc_val, size_t wsc_len,
				   struct zmesh_intent_ir *intent_out);
#endif

/* ZMesh-Ext v1 (OUI 02:5A:4D) TLV helpers */
zmesh_err_t zmesh_ext_put_caps(struct zmesh_cmdu_writer *w,
			       const struct zmesh_ext_caps_msg *caps, uint8_t flags);
zmesh_err_t zmesh_ext_put_intent(struct zmesh_cmdu_writer *w,
				 const struct zmesh_intent_ir *intent, uint8_t flags);
zmesh_err_t zmesh_ext_put_2pc(struct zmesh_cmdu_writer *w,
			      const struct zmesh_ext_2pc_msg *msg, uint8_t flags);
zmesh_err_t zmesh_ext_put_roam(struct zmesh_cmdu_writer *w,
			       const struct zmesh_roam_req_ir *req, uint8_t flags);
zmesh_err_t zmesh_ext_put_telemetry(struct zmesh_cmdu_writer *w,
				    const struct zmesh_ext_telemetry_msg *tel, uint8_t flags);

const uint8_t *zmesh_ext_find_sub(const struct zmesh_tlv_index *tlvs,
				  zmesh_ext_subtype_t sub,
				  uint8_t *flags_out, size_t *payload_len_out);
zmesh_err_t zmesh_ext_parse_caps(const uint8_t *payload, size_t len,
				 struct zmesh_ext_caps_msg *out);
zmesh_err_t zmesh_ext_parse_intent(const uint8_t *payload, size_t len,
				   struct zmesh_intent_ir *out);
zmesh_err_t zmesh_ext_parse_2pc(const uint8_t *payload, size_t len,
				struct zmesh_ext_2pc_msg *out);
zmesh_err_t zmesh_ext_parse_roam(const uint8_t *payload, size_t len,
				 struct zmesh_roam_req_ir *out);
zmesh_err_t zmesh_ext_parse_telemetry(const uint8_t *payload, size_t len,
				      struct zmesh_ext_telemetry_msg *out);
zmesh_err_t zmesh_ext_put_ports(struct zmesh_cmdu_writer *w,
				const struct zmesh_port_ir *ports,
				size_t port_count, uint8_t flags);
zmesh_err_t zmesh_ext_parse_ports(const uint8_t *payload, size_t len,
				  struct zmesh_port_ir *ports, size_t max_ports,
				  size_t *count_out);
zmesh_err_t zmesh_ext_put_roam_flush(struct zmesh_cmdu_writer *w,
				     const struct zmesh_ext_roam_flush_msg *msg,
				     uint8_t flags);
zmesh_err_t zmesh_ext_parse_roam_flush(const uint8_t *payload, size_t len,
				       struct zmesh_ext_roam_flush_msg *out);

/* M2: IEEE 802.11k Neighbor Report & Annex E Global Operating Class (FG-ZRM-08, 09, 10) */
bool    zmesh_is_verified_unicast_bssid(const uint8_t mac[6]);
uint8_t zmesh_calc_global_opclass(uint8_t band, uint8_t ch, uint16_t bw_mhz);
size_t  zmesh_build_11k_nr_body(const uint8_t bssid[6], uint8_t band, uint8_t ch,
				uint16_t bw_mhz, bool is_he, bool is_11r,
				bool with_pref, uint8_t pref,
				uint8_t *raw_out, size_t raw_cap,
				char *hex_out, size_t hex_cap);

/* M2: ZMesh-Ext v1 SubType 0x0A (ZMESH_EXT_SUB_NEIGHBOR_LIST) */
zmesh_err_t zmesh_ext_put_neighbor_list(struct zmesh_cmdu_writer *w,
					const struct zmesh_nr_entry_ir *entries,
					size_t count, uint8_t flags);
zmesh_err_t zmesh_ext_parse_neighbor_list(const uint8_t *payload, size_t len,
					  struct zmesh_nr_entry_ir *entries,
					  size_t max_entries, size_t *count_out);

/* M2: Fragment-safe Controller Topology Response (0x0003) TLV builder with local 0x83/0x84 */
zmesh_err_t zmesh_1905_build_ctrl_topo_resp_tlvs(uint8_t *tlv_buf, size_t tlv_cap,
						 size_t *tlv_len_out,
						 const uint8_t al_mac[6],
						 const struct zmesh_radio_ir *local_radios,
						 size_t local_radio_count,
						 const struct zmesh_client_ir *local_clients,
						 size_t local_client_count,
						 const struct zmesh_ext_caps_msg *opt_ext);

/* M3: 7-Platform RSSI/RCPI Sanitization & Multi-AP 0x8003/0x800B/0x800D/0xC8 Telemetry */
int8_t      zmesh_rcpi_to_dbm(uint8_t rcpi);
int8_t      zmesh_sanitize_rssi_dbm(int raw_dbm, int offset_db);
bool        zmesh_1905_parse_sta_link_metrics(const uint8_t *val, size_t len,
					      struct zmesh_client_ir *out);
bool        zmesh_1905_parse_ext_sta_link_metrics(const uint8_t *val, size_t len,
						  uint8_t sta_mac_out[6],
						  uint8_t bssid_out[6],
						  uint16_t *dl_mbps_out,
						  uint16_t *ul_mbps_out);
zmesh_err_t zmesh_1905_build_policy_cfg_req(uint8_t *buf, size_t cap, size_t *out_len,
					    uint16_t mid,
					    const struct zmesh_radio_ir *radios,
					    size_t radio_count,
					    uint8_t rpt_interval_sec,
					    int8_t rcpi_thr_dbm,
					    uint8_t rcpi_hyst_db);
zmesh_err_t zmesh_1905_build_ap_metrics_query(uint8_t *buf, size_t cap, size_t *out_len,
					      uint16_t mid,
					      const struct zmesh_radio_ir *radios,
					      size_t radio_count);
zmesh_err_t zmesh_1905_build_assoc_sta_metrics_query(uint8_t *buf, size_t cap,
						     size_t *out_len, uint16_t mid,
						     const uint8_t sta_mac[6]);

/* M4: Multi-AP 0x8015 Client Steering BTM Report (TLV 0x9E) builder & parser */
zmesh_err_t zmesh_1905_build_btm_report(uint8_t *buf, size_t cap, size_t *out_len,
					uint16_t mid,
					const struct zmesh_btm_report_ev *ev);
zmesh_err_t zmesh_1905_parse_btm_report(const struct zmesh_tlv_index *tlvs,
					struct zmesh_btm_report_ev *out);

/* ZMesh-Ext v1 HMAC-SHA256 anti-replay signing & verification */
zmesh_err_t zmesh_ext_sign_cmdu(struct zmesh_cmdu_writer *w,
				const uint8_t *psk, size_t psk_len,
				uint32_t seq, const uint8_t nonce[8]);
zmesh_err_t zmesh_ext_verify_cmdu(const uint8_t *cmdu_buf, size_t cmdu_len,
				  const struct zmesh_tlv_index *tlvs,
				  const uint8_t *psk, size_t psk_len,
				  uint32_t last_seen_seq, uint32_t *new_seq_out);

/* IEEE 1905.1 Topology Query builder & standard Topology Response TLV extractor */
zmesh_err_t zmesh_1905_build_topo_query(uint8_t *buf, size_t cap, size_t *out_len,
					uint16_t mid);
void zmesh_1905_extract_topo_tlvs(const struct zmesh_tlv_index *tlvs,
				  struct zmesh_node_ir *node);

/* Optional UDP fallback encapsulation ("ZM19") */
zmesh_err_t zmesh_udp_encap(const uint8_t al_mac[6], uint8_t flags,
			    const uint8_t *cmdu, size_t cmdu_len,
			    uint8_t *out, size_t out_cap, size_t *out_len);
zmesh_err_t zmesh_udp_decap(const uint8_t *pkt, size_t pkt_len,
			    uint8_t al_mac_out[6], uint8_t *flags_out,
			    const uint8_t **cmdu_out, size_t *cmdu_len_out);

/* IEEE 802.1AB LLDP (0x88CC) zero-copy codec for agentless discovery (Stage Z2) */
#define ZMESH_AIMESH_OUI_0 0xF8U
#define ZMESH_AIMESH_OUI_1 0x32U
#define ZMESH_AIMESH_OUI_2 0xE4U

struct zmesh_lldp_info {
	bool     has_chassis_mac;
	uint8_t  chassis_mac[6];
	bool     has_port_mac;
	uint8_t  port_mac[6];
	char     port_ifname[32];
	bool     has_ttl;
	uint16_t ttl_sec;
	char     sys_name[64];
	char     sys_descr[128];
	char     mgmt_ipv4[16];
	char     mgmt_ipv6[46];
	bool     has_aimesh_oui;     /* Organizationally Specific TLV Type 127 OUI F8:32:E4 */
	uint8_t  aimesh_subtype;
	uint8_t  aimesh_info[64];
	size_t   aimesh_info_len;
};

zmesh_err_t zmesh_lldp_parse(const uint8_t *buf, size_t len,
			     struct zmesh_lldp_info *out);

zmesh_err_t zmesh_lldp_build(uint8_t *buf, size_t cap, size_t *out_len,
			     const uint8_t chassis_mac[6],
			     const char *port_ifname,
			     uint16_t ttl_sec,
			     const char *sys_name,
			     const char *sys_descr,
			     const uint8_t *opt_ipv4_4b,
			     const uint8_t *opt_org_oui3,
			     uint8_t opt_org_subtype,
			     const uint8_t *opt_org_body,
			     size_t opt_org_len);

/* M5: Deterministic Zero-Wire-Key FT-SAE KH Key & ZMesh-Ext SubType 0x0B (4B, FG-ZRM-19, 39) */
struct zmesh_ext_ft_config_msg {
	bool     enable;
	uint16_t mdid;     /* e.g. 0x5A4D -> "5a4d" */
	uint8_t  ft_flags; /* bit0 = ft_over_ds (0) */
};

bool        zmesh_derive_ft_kh_key(const char *passphrase, uint16_t mdid,
				   const char *ssid, char hex32_out[33]);
zmesh_err_t zmesh_ext_put_ft_config(struct zmesh_cmdu_writer *w,
				    const struct zmesh_ext_ft_config_msg *msg,
				    uint8_t flags);
zmesh_err_t zmesh_ext_parse_ft_config(const uint8_t *payload, size_t len,
				      struct zmesh_ext_ft_config_msg *out);

#ifdef __cplusplus
}
#endif

#endif /* ZMESH_1905_H */
