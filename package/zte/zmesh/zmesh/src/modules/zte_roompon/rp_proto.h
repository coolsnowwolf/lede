/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * RoomPON: the ZTE FTTR master/slave protocol over IP (stock-derived).
 *
 * Evidence (stock binaries, Hex-Rays, live CMCC G1615 V3.0.6P2T2 pcap):
 *  - frame: u32 BE length (type byte + payload) + u8 type + payload
 *    (AV5 /bin/fttr lm_Post_resp 0x186ec, PA_JSON_Sender_to_PlugC 0x1d754;
 *     G1615 /bin/fttr PA_JSON_Sender_to_PlugC 0x1835c).
 *  - type 1 JSON text, or type 1 + leading 0x00 + zlib JSON (incl. NUL) from
 *    stock PA_JSON_Sender_to_PlugC(compress=1) + fttr_fill_compressed_json_buf
 *    (stock lm_Post_resp overwrites buf[0..3] with fd before checking buf[4]==0,
 *    and PA_JSON_Sender_to_PlugC sends strlen(json)+5 bytes, zero-padding the
 *    tail after the compressed frame). Legacy type 0 + zlib JSON is also
 *    accepted. Type 2 is binary event.
 *  - slave -> master binary: MAC[6] + u32 BE event + body
 *    (G1615 notify_roompon_slave_event_buf 0x1885c).
 *  - master -> slave binary: u32 BE event + body + u16 BE sequence
 *    (AV5 FTTR_Binary_Msg_Send 0x1f458, sequence 1..10001 at 0x1e79c).
 *  - event ids: the master's numbering, AV5 V3.0.6P3N3 /bin/fttr name table
 *    0x2bab4 (0..46). The G1615 V3.0.6P3N4 table 0x45934 agrees for 0..45
 *    (it adds 46-48 and has CUSTOMIZE_END at 49); both ends map ids by name
 *    through MasterCapInStr, so the master's own numbers go on the wire.
 */
#ifndef ZTE_ROOMPON_PROTO_H
#define ZTE_ROOMPON_PROTO_H

#include <stddef.h>
#include <stdint.h>

#define RP_PORT_MASTER		23003
#define RP_PORT_SLAVE		23002

#define RP_TYPE_ZLIB		0
#define RP_TYPE_JSON		1
#define RP_TYPE_BINARY		2

/* Stock master refuses frames over 16 KiB (lm_Post_resp); allow some slack. */
#define RP_MAX_FRAME		(64 * 1024)
/* Stock inflates into 32 KiB (AV5 fttr.c 0x1d4xx uncompress(.., 0x8000)). */
#define RP_MAX_INFLATE		(256 * 1024)

enum rp_event {
	RP_EV_CUSTOMIZE_START = 0,
	RP_EV_REPORT_SLAVE_BR0_ADDRESS = 1,
	RP_EV_REPORT_SLAVE_STA_INFO = 2,
	RP_EV_IPTVBIND = 3,
	RP_EV_WEBLOGINUSERPASS = 4,
	RP_EV_WANLEDSTATUS = 5,
	RP_EV_SLAVE_BR0_UP = 6,
	RP_EV_IPTV_BIND_SET = 7,
	RP_EV_SLAVE_OPTICAL = 8,
	RP_EV_WLAN_RADIO_SET = 9,
	RP_EV_WLAN_RADIO_GET = 10,
	RP_EV_WEB_MASTER_SYNCHRONIZE_SLAVE = 11,
	RP_EV_ZSCP_ALARM = 12,
	RP_EV_MASTEROUI_ANDSN = 13,
	RP_EV_LINKINFO = 14,
	RP_EV_REPORT_STA_INFO_S_TO_M = 15,
	RP_EV_ZSCP_OPERESP = 16,
	RP_EV_ZSCP_OPEREQ = 17,
	RP_EV_WLAN_SET = 18,
	RP_EV_PORT_VLAN_SET = 19,
	RP_EV_PORT_VLAN_REPORT = 20,
	RP_EV_DHCP_FILTER_SET = 21,
	RP_EV_SLAVE_BOSA = 22,
	RP_EV_PORT_ISOLATE = 23,
	RP_EV_MF_ALARM = 30,
	RP_EV_MF_CMDREQ = 31,
	RP_EV_MF_CMDRESP = 32,
	RP_EV_MF_REPORT = 33,
	RP_EV_REPORT_SLAVE_CAP = 34,
	RP_EV_MF_PERF_DATA = 35,
	RP_EV_SLAVE_TSERVER = 36,
	RP_EV_SLAVE_UPLINKTYPE = 38,
	RP_EV_SLAVE_DEVRESTART = 39,
	RP_EV_NET_LOCK_SET = 41,
	RP_EV_WLAN_RSSIOPS_SET = 42,
	RP_EV_WLAN_RSSIENABLE_SET = 43,
	/*
	 * ZSCP performance data (GPB = protobuf-c), request/answer: the master
	 * sends u32 BE field id, the slave answers MAC[6] + u32 BE field id +
	 * packed message (G1615 zxscp_gpb_Pd_Msg_Proc, FTTR_ASEND_Slave_to_Master
	 * (44, ..); AV5 mqttd gpb_pd_get_slave_onu_perf_data 0x319ec).
	 */
	RP_EV_ZSCP_PERF_DATA = 44,
	RP_EV_PON_DISTANCE_SET = 45,
	RP_EV_CUSTOMIZE_END = 46,
	RP_EV_MAX = 47,
};

/* Name of an event id in the G1615 numbering, NULL for a gap. */
const char *rp_event_name(unsigned int id);
/* Id for a name ("ID_FTTR_..." or "<n>/ID_FTTR_..."), -1 if unknown. */
int rp_event_by_name(const char *name);

/*
 * Event ids the stock pair exchanges as raw structs: 1-23, 30-35, 44, 45
 * (G1615 P3N4 list 0x6965c, AV5 master list 0x426a4).
 */
extern const uint8_t rp_binary_cmpt_default[];
extern const size_t rp_binary_cmpt_default_len;

#define RP_FRAME_F_STOCK_ZLIB	0x01	/* type 1 + 0x00 + zlib (stock wire) */

struct rp_frame {
	uint8_t type;
	uint8_t flags;
	const uint8_t *payload;
	size_t len;
};

/*
 * Parse one frame from buf. Returns the number of bytes used (>0), 0 when
 * more data is needed, or -1 when the stream is invalid (length 0 or over
 * max_frame). Stock compressed JSON frames (type 1 with leading 0x00 byte)
 * are normalized to RP_TYPE_ZLIB with RP_FRAME_F_STOCK_ZLIB set.
 */
int rp_frame_parse(const uint8_t *buf, size_t len, size_t max_frame,
		   struct rp_frame *out);

/*
 * Expected trailing NUL pad bytes sent by stock PA_JSON_Sender_to_PlugC when
 * compressing a plain_len-byte JSON string into a frame_wire_len-byte frame.
 */
size_t rp_stock_zlib_pad_len(size_t plain_len, size_t frame_wire_len);

/* Write a frame header (5 bytes) for a payload of plen bytes. */
void rp_frame_header(uint8_t hdr[5], uint8_t type, size_t plen);

/*
 * Inflate a type 0 payload into a NUL-terminated string. Returns a malloc'd
 * buffer and its strlen in *outlen, or NULL on error or when the result
 * would be over max_out.
 */
char *rp_inflate(const uint8_t *in, size_t inlen, size_t max_out,
		 size_t *outlen);

/* Deflate a NUL-terminated string (NUL included, as stock does). */
uint8_t *rp_deflate(const char *str, size_t *outlen);

/* Slave -> master binary event. */
struct rp_sevent {
	uint8_t mac[6];
	uint32_t event;
	const uint8_t *body;
	size_t len;
};
int rp_sevent_parse(const uint8_t *p, size_t len, struct rp_sevent *out);

/*
 * Master -> slave binary event payload: u32 BE event + body + u16 BE seq.
 * Returns a malloc'd buffer of *outlen bytes.
 */
uint8_t *rp_mevent_build(uint32_t event, const void *body, size_t blen,
			 uint16_t seq, size_t *outlen);

/* Parse a master -> slave payload (used by the tests and the mock). */
int rp_mevent_parse(const uint8_t *p, size_t len, uint32_t *event,
		    const uint8_t **body, size_t *blen, uint16_t *seq);

/* Registration pushes, stock layouts (AV5 FTTR_reg_event_deal_with 0x15d44). */
#define RP_MESHCFG_LEN		672	/* AV5 0x22b94 */
#define RP_MESHCFG_ENABLE_OFF	124	/* G1615 0x205e4 reads this byte */
#define RP_OUISN_LEN		74	/* AV5 0x21cec: OUI[9] + SN[65] */
#define RP_LINKINFO_LEN		32	/* AV5 0x1c658: "1;" */

void rp_build_meshcfg(uint8_t out[RP_MESHCFG_LEN], int mesh_enable);
void rp_build_ouisn(uint8_t out[RP_OUISN_LEN], const char *oui, const char *sn);
void rp_build_linkinfo(uint8_t out[RP_LINKINFO_LEN]);
/* Stock sends the int in host order; both ends are little-endian ARM. */
void rp_build_wanled(uint8_t out[4], int on);

/* MAC helpers: "AABBCCDDEEFF", "aa:bb:..", "AA-BB-.." */
int rp_mac_parse(const char *s, uint8_t mac[6]);
void rp_mac_fmt12(const uint8_t mac[6], char out[13]);
void rp_mac_fmt17(const uint8_t mac[6], char out[18]);

/* Hex string <-> bytes for raw pushes from UCI and the push op. */
uint8_t *rp_hex_decode(const char *hex, size_t *outlen);

/* Stock firmware image check for SET_SFU_UPGRADE (own design guard). */
int rp_check_stock_image(const uint8_t *hdr, size_t len, const char *model);

/*
 * ZSCP over RoomPON: requests in event 17 (master -> slave, same binary
 * frame as event 31), answers in event 16 (slave -> master, new session
 * to 23003). Handled inside the G1615 /bin/fttr (zscp_slave_recv_cmd_req
 * sub_29D60), so it works without mf_mqtt. Request:
 *   {"id":"<str>","jsonrpc":"2.0","parameter":{"CmdType":"..",
 *    "SequenceId":"..", <op fields, all JSON strings>}}
 * ("parameter" is lowercase: strcmp in sub_28590/sub_284FC; values must
 * be strings: sub_2844C accepts cJSON strings only.)
 * Answer body: JSON text, or 0x00 + zlib(JSON) when the text is 16256
 * bytes or more (sub_29D60 tail). Correlation is by "id",
 * result.CmdType and result.SequenceId; success is result.Status "0".
 */

/*
 * Event 16 body to a NUL-terminated JSON text (malloc'd), inflating the
 * 0x00 + zlib form. NULL on an empty, bad or oversized body.
 */
char *rp_zscp_body_text(const uint8_t *b, size_t len, size_t max_out,
			size_t *outlen);

/*
 * Build a ZSCP request. kv holds nkv key/value string pairs (2 * nkv
 * pointers) added to "parameter" after CmdType and SequenceId. Returns
 * a malloc'd JSON text without a trailing NUL on the wire (send strlen).
 */
char *rp_zscp_req_build(const char *id, const char *cmd, const char *seq,
			const char *const *kv, size_t nkv);

/*
 * Check SET_FSU_WLAN_SSID_INFO fields before sending them (G1615
 * zscp_wlan_ssidinfo_set sub_3929C). Returns 0, or -1 with *err set to
 * a static message. Refuses what the slave would refuse, and a PWD
 * without a non-open ENCRYPT, which the slave silently ignores while
 * still answering success.
 */
int rp_zscp_check_ssid_set(const char *const *kv, size_t nkv, const char **err);

/*
 * ZSCP SET_FSU_WLAN_RADIO_INFO fields (G1615 0x3705c): RadioType 2.4G or
 * 5G (ALL is refused there), Enable, TransmitPower, Standard (StandardList
 * spelling), Channel, FrequencyWidth. Returns 0 or -1 with *err.
 */
int rp_zscp_check_radio_set(const char *const *kv, size_t nkv, const char **err);

/* "ALL", "2.4G" or "5G" for a RadioType in any case, NULL otherwise. */
const char *rp_radio_type_norm(const char *v);

/*
 * Check MF fields before sending (as the G1615 mf_mqtt handlers do): kv
 * holds string pairs, keys in canonical spelling.
 * ssid_max is the highest SSIDIndex (4 * WLAN count, 8 on the G1615).
 * GET commands pass unless a RadioType is malformed. Returns 0 or -1 with
 * *err set to a static message.
 */
int rp_mf_check(const char *cmd, const char *const *kv, size_t nkv, int ssid_max,
		const char **err);

/*
 * Event 44 answer body: MAC[6] + u32 BE field id + packed GPB message.
 * Returns 0 and the field id and the message, -1 when too short.
 */
int rp_perf_parse(const uint8_t *b, size_t len, uint32_t *field,
		  const uint8_t **msg, size_t *mlen);

#endif
