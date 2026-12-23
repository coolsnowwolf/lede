/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef ZTE_POND_H
#define ZTE_POND_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <syslog.h>
#include <sys/types.h>
#include <linux/zte_pon.h>

#include "fttr_event.h"

#ifndef ZTE_PON_IOC_GET_DIAG_SNAP
#define ZTE_PON_DIAG_SNAP_VERSION	1U
#define ZTE_PON_DIAG_SCALAR_COUNT	176U

struct zte_pon_diag_flow {
	__u16 alloc_id;
	__u16 gem_id;
	__u16 uni_vid;
	__u16 ani_vid;
	__u8  vlan_act;
	__u8  tcont_idx;
	__u8  multicast;
	__u8  aes_enable;
	__s16 tx_slot;
	__s16 rx_slot;
	__u32 ugem_cnt[4];
	__u32 drsmt_cnt[2];
};

struct zte_pon_diag_snap {
	__u32 version;
	__u32 flags;
	__u64 irq_cnt;
	__u64 omci_tx_packets;
	__u64 omci_tx_drops;
	__u32 flow_count;
	__u32 scalar_count;
	__u8  last_omci_hdr[8];
	__u32 scalars[ZTE_PON_DIAG_SCALAR_COUNT];
	struct zte_pon_diag_flow flows[ZTE_PON_MAX_FLOWS];
};

#define ZTE_PON_IOC_GET_DIAG_SNAP	_IOR(ZTE_PON_IOC_MAGIC, 0x07, struct zte_pon_diag_snap)
#endif

#ifndef ZTE_PON_IOC_GET_L2BR
#define ZTE_PON_L2BR_STATUS_VERSION	2U
#define ZTE_PON_MAX_L2BR_SLOTS		4U

struct zte_pon_l2br_slot_info {
	__u8  active;
	__u8  vlan_filtered;
	__u8  vlan_act;
	__u8  pon_pcp;
	__u8  lan_pcp;
	__u8  tcont_idx;
	__u8  lan_port_mask;
	__u8  lan_tag_mask;
	__u16 br_vid;
	__u16 uni_vid;
	__u16 wire_vid;
	__u16 mcast_vid;
	__u16 lan_vid;
	__u16 gem_id;
	__u16 usch_qid;
	__u16 pon_tci;
	__u16 lan_tci;
	__u16 fdb_learned;
	__u16 fdb_hw_active;
	__s16 tx_mon_slot;
	__s16 rx_mon_slot;
	__u16 reserved;
	__u32 ugem_cnt[4];
	__u32 drsmt_cnt[2];
	char  br_name[16];
	char  pon_ifname[16];
	char  mcast_ifname[16];
	char  lan_ports[64];
};

struct zte_pon_l2br_status {
	__u32 version;
	__u8  ppu_armed;
	__u8  vid_key_active;
	__u8  active_wan_port;
	__u8  active_count;
	__u16 fdb_cache_used;
	__u16 fdb_hw_programmed;
	__u32 sdet_pon_in_ok;
	__u32 sdet_pon_eop_out;
	__u32 pon_sta_tx_pkts;
	__u32 pon_sta_rx_pkts;
	struct zte_pon_l2br_slot_info slots[ZTE_PON_MAX_L2BR_SLOTS];
};

#define ZTE_PON_IOC_GET_L2BR		_IOR(ZTE_PON_IOC_MAGIC, 0x08, struct zte_pon_l2br_status)
#endif

#ifndef ZTE_PON_IOC_GET_EPON_INFO
#define ZTE_PON_EPON_INFO_VERSION	1U
#define ZTE_PON_EPON_CTRL_F_FEC_TX	(1U << 0)
#define ZTE_PON_EPON_CTRL_F_FEC_RX	(1U << 1)
#define ZTE_PON_EPON_CTRL_F_SILENCE	(1U << 2)
#define ZTE_PON_EPON_CTRL_F_WAN_EN	(1U << 3)

struct zte_pon_epon_churning {
	__u8  llid_idx;
	__u8  key_idx;
	__u8  key_len;
	__u8  mode;
	__u8  key[16];
};

struct zte_pon_epon_ctrl {
	__u32 flags;
	__u8  fec_tx;
	__u8  fec_rx;
	__u8  wan_en;
	__u8  reserved;
	__u32 silence_sec;
};

struct zte_pon_epon_info {
	__u32 version;
	__u8  pon_mode;
	__u8  llid_idx;
	__u8  registered;
	__u8  ds_sync;
	__u8  fec_rx_en;
	__u8  fec_tx_en;
	__u8  churning_active;
	__u8  churning_key_idx;
	__u16 assigned_llid;
	__u16 reserved;
	__u8  mac_addr[6];
	__u8  pad[2];
	__u32 mpcp_rx_disgate;
	__u32 mpcp_rx_norgate;
	__u32 mpcp_rx_register;
	__u32 mpcp_tx_reg_req;
	__u32 mpcp_tx_reg_ack;
	__u32 mpcp_tx_report;
	__u32 fec_ok_blocks;
	__u32 fec_corr_cwds;
	__u32 fec_uncorr_blks;
	__u32 rx_crc32_errs;
	__u32 rx_oam_cnt;
	__u32 tx_oam_cnt;
	__u32 mpcp_nack_cnt;
	__u32 mpcp_dereg_cnt;
	__u32 churning_keys_set;
	__u32 reg_state_reg;
	__u32 dn_sync_reg;
	__u32 los_reg;
	__u32 eop_err_cnt;
	__u32 l1_recov_cnt;
	__u32 l2_recov_cnt;
	__u32 uopc_pre_gap;
	__u32 uopc_fifo_sel0;
	__u32 red_fec_en;
};

#define ZTE_PON_IOC_SET_EPON_CHURNING	_IOW(ZTE_PON_IOC_MAGIC, 0x09, struct zte_pon_epon_churning)
#define ZTE_PON_IOC_SET_EPON_CTRL	_IOW(ZTE_PON_IOC_MAGIC, 0x0a, struct zte_pon_epon_ctrl)
#define ZTE_PON_IOC_GET_EPON_INFO	_IOR(ZTE_PON_IOC_MAGIC, 0x0b, struct zte_pon_epon_info)
#endif

#define ZTE_POND_VERSION		"2.0.0"
#define ZTE_PON_SOCK_PATH		"/var/run/zte-pond.sock"
#define ZTE_PON_FACTORY_CACHE		"/tmp/zte-pon-factory"
#define ZTE_PON_CALIB_LOCK		"/var/lock/zte-pon-calib.lock"
#define ZTE_PON_CALIB_STATE		"/var/run/zte-pon-calib.state"
#define ZTE_PON_PEERS_FILE		"/etc/zte-pon-peers"
#define ZTE_PON_PEERS_LOCK		"/var/lock/zte-pon-peers.lock"

#define ZTE_MAX_MIBS			512U
#define ZTE_MAX_ATTRS			16U
#define ZTE_MAX_SCALAR_LEN		28U
#define ZTE_MAX_TABLE_SLOTS		128U
#define ZTE_MAX_TABLE_ROWS		64U
#define ZTE_MAX_ROW_LEN			24U
#define ZTE_MAX_SNAP_BYTES		4096U
#define ZTE_MAX_UPLOAD_RECS		1024U
#define ZTE_MAX_AVC_QUEUE		16U
#define ZTE_MAX_TEST_RES_QUEUE		4U
#define ZTE_MAX_EVENTS			64U

/* Dynamic bounds-checked string builder */
struct zte_strbuf {
	char *buf;
	size_t len;
	size_t cap;
	bool oom;
};

void sb_init(struct zte_strbuf *sb, size_t initial_cap);
void sb_free(struct zte_strbuf *sb);
void sb_puts(struct zte_strbuf *sb, const char *s);
void sb_put_json_str(struct zte_strbuf *sb, const char *s);
void sb_appendf(struct zte_strbuf *sb, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));

void zte_secure_zero(void *ptr, size_t len);
uint64_t zte_mono_ms(void);
bool zte_hex_to_bytes(const char *hex, uint8_t *out, size_t out_len);
void zte_bytes_to_hex(const uint8_t *in, size_t in_len, char *out, bool upper);
bool zte_parse_sn_8b(const char *s, uint8_t sn8[8]);
void zte_format_sn_8b(const uint8_t sn8[8], char *out, size_t out_sz);
bool zte_parse_mac_str(const char *s, uint8_t mac[6]);
bool zte_is_calib_lock_active(void);
bool zte_bosa_calib_status_ok(const char *status);
bool zte_bosa_is_calibrated(int bus);
int zte_find_pon_i2c_bus(void);
int zte_find_gpon_i2c_bus(void);
bool zte_has_dual_bob_optics(void);
uint8_t zte_default_pon_mode(void);
bool zte_has_aux_bob_epon(void);
bool zte_mode_uses_aux_bob(int mode);
int zte_detect_active_pon_mode(const char *pon_cfg_path);
int zte_find_active_pon_i2c_bus(int mode_hint);
bool zte_read_bosa_ddm_raw(int bus_override, uint8_t a2_60[10], int *bus_out);

/* Mode / tuning helpers */
uint8_t zte_mode_from_str(const char *s);
const char *zte_mode_to_str(uint8_t mode);
bool zte_mode_is_epon(uint8_t mode);
uint8_t zte_tx_mode_from_str(const char *s);
const char *zte_tx_mode_to_str(uint8_t mode);
uint8_t zte_ik_mode_from_str(const char *s);
const char *zte_ik_mode_to_str(uint8_t mode);
const char *zte_onu_state_str(uint8_t state, uint8_t mode);
const char *zte_auth_meaning_str(int status);

/* Factory identity parsed from mtd4 ("parameter tags" TAGH0201) */
struct zte_factory_info {
	char param_part[32];
	char model[64];
	char hw_ver[32];
	char sn[20];
	char vendor_id[8];
	char vssn[16];
	char regid[80];
	char loid[32];
	char loid_passwd[24];
	char mac[24];
	bool valid;
};

int zte_parse_paramtag_buf(const uint8_t *buf, size_t len,
			   struct zte_factory_info *out);
int zte_load_factory_info(struct zte_factory_info *out, bool force_refresh);
int zte_find_mtd_dev(const char *part_name, char *dev_out, size_t dev_sz,
		     char *idx_out, size_t idx_sz);
bool zte_mtd_has_jffs2(const char *mtd_dev);
bool zte_mtd_jffs2_is_clean(const char *part_name);
int zte_stage_jffs2_calib(const char *part_name, const char *stage_dir);
uint8_t *zte_extract_jffs2_buf(const uint8_t *buf, size_t len,
			       const char *target_name, size_t *out_size);
int zte_stage_concat_jffs2_calib(const char *part_a, const char *part_b,
				 const char *stage_dir);
void zte_cleanup_staged_dir(const char *stage_dir);

enum zte_enh_row_mode {
	ZTE_ENH_ROW_ZTE17		= 0, /* 17B OLT row + AES-CMAC-128 (ITU 16B auto-fallback) */
	ZTE_ENH_ROW_ITU16		= 1, /* 16B OLT row + AES-CMAC-128 (ZTE 17B auto-fallback) */
	ZTE_ENH_ROW_AUTO		= 2, /* Auto by OLT vendor + ME 332 Attr 1 crypto caps */
	ZTE_ENH_ROW_ITU_HMAC_SHA256	= 3, /* ITU-T G.988 16B + HMAC-SHA-256 (Huawei MA5800) */
};

const char *zte_enh_mode_to_str(enum zte_enh_row_mode mode);

enum zte_esc_crypto {
	ZTE_ESC_CRYPTO_AES_CMAC_128	= 1, /* ITU-T G.988 §9.13.11 bit 1 (0x01) */
	ZTE_ESC_CRYPTO_HMAC_SHA256	= 2, /* ITU-T G.988 §9.13.11 bit 2 (0x02) */
};

enum zte_enh_psk_src {
	ZTE_PSK_SN_SN		= 0, /* SN[0..7] || SN[0..7] */
	ZTE_PSK_ZERO		= 1, /* 16 zero bytes */
	ZTE_PSK_CUSTOM		= 2, /* 16-byte custom hex PSK */
};

enum zte_mcast_gem {
	ZTE_MCAST_GEM_AUTO	= 0, /* apply a multicast GEM flow only when the host receives it */
	ZTE_MCAST_GEM_ON	= 1, /* always apply it */
	ZTE_MCAST_GEM_OFF	= 2, /* never apply it */
};

enum zte_mgmt_vlan {
	ZTE_MGMT_VLAN_AUTO	= 0, /* only behind a ZWRT FTTR master, with fttr_slave on */
	ZTE_MGMT_VLAN_OFF	= 1, /* never */
	ZTE_MGMT_VLAN_ANY	= 2, /* any OLT's IP host provisioning */
};

enum zte_mgmt_mode {
	ZTE_MGMT_NONE		= 0,
	ZTE_MGMT_DHCP		= 1,
	ZTE_MGMT_STATIC		= 2,
};

/* Management host the OLT provisioned: ME 134 + ME 47 tp_type 4 + ME 84 */
struct zte_mgmt_state {
	uint8_t mode; /* enum zte_mgmt_mode */
	bool trusted; /* ZWRT FTTR master and fttr_slave on: ssh/LuCI open on the host */
	uint16_t vid;
	uint16_t iphost_eid;
	uint8_t ip[4];
	uint8_t mask[4];
	uint8_t gw[4];
};

/* Unified UCI configuration (/etc/config/pon + legacy fallback) */
struct zte_uci_cfg {
	bool enabled;
	bool enabled_set;
	char enabled_raw[24]; /* raw pon.main.enabled ("" when absent) */
	/*
	 * SN provenance, diagnostics only (raw values, never masked):
	 * sn_source is where sn_bytes (OMCI serial, enh-sec PSK) came from:
	 * "uci", "factory", "mac-derived" or "vendor-only" (no MAC found,
	 * suffix 00000000). sn_rejected holds a configured SN that did not
	 * parse, sn_rejected_from says whether it came from "uci" or
	 * "factory". sn_omci is sn_bytes in text form.
	 */
	char sn_source[16];
	char sn_rejected[20];
	char sn_rejected_from[16];
	char sn_omci[20];
	uint8_t led_los; /* 0 = always/on (default), 1 = auto, 2 = off */
	uint8_t pon_mode;
	char mode_str[24];
	char netdev[16];
	char sn[20];
	uint8_t sn_bytes[8];
	char pon_mac[24];
	uint8_t pon_mac_bytes[6];
	bool pon_mac_set;
	bool pon_mac_invalid;
	char regid[76];
	char loid[28];
	char loid_passwd[16];
	uint8_t omci_tx_mode;
	bool omci_tx_mode_set;
	uint8_t omci_ik_mode;
	bool omci_ik_mode_set;
	char vendor_id[8];
	char equipment_id[24];
	char onu_model[8];
	char hw_ver[16];
	char sw_ver_a[16];
	char sw_ver_b[16];
	bool sw_ver_a_explicit;
	bool sw_ver_b_explicit;
	char operator_id[8];
	uint8_t omcc_ver;
	bool omcc_ver_explicit;
	int i2c_bus; /* -1 = auto-detect */
	double ddm_tx_offset_db;
	double ddm_rx_offset_db;
	bool ddm_tx_offset_explicit;
	bool ddm_rx_offset_explicit;
	bool enh_sec_enable;
	enum zte_enh_row_mode enh_row_mode;
	enum zte_enh_psk_src enh_psk_src;
	uint8_t enh_custom_psk[16];
	bool enh_psk_invalid;
	char oam_profile[16];
	char epon_auth_mode[16];
	uint8_t ctc_oui[3];
	uint8_t ge_ports;
	uint8_t mcast_gem; /* enum zte_mcast_gem */
	bool olt_time; /* set the clock from the OLT */
	bool olt_time_utc; /* interpret OLT Synchronize Time as UTC */
	uint8_t mgmt_vlan; /* enum zte_mgmt_vlan, pon.main.mgmt_vlan */
	/* The LOID reported to a ZWRT FTTR master instead of the carrier one
	 * (pon.main.fttr_loid / fttr_loid_password). Only with fttr_slave on:
	 * the OLT-G equipment ID alone is set by whoever runs the OLT.
	 */
	bool fttr_slave;
	char fttr_loid[28];
	char fttr_loid_passwd[16];
};

const char *zte_get_net_cfg_path(void);
bool zte_uci_read_netdev_mac(const char *net_cfg_path, const char *ifname,
			     uint8_t mac_out[6], bool *invalid_out);
int zte_load_uci_cfg(const char *pon_cfg_path, const char *legacy_zte_cfg_path,
		     const struct zte_factory_info *fac,
		     struct zte_uci_cfg *out);

/* Compact pooled table storage for OMCI table attributes */
struct zte_omci_row {
	uint8_t key[8];
	uint8_t key_len;
	uint8_t data[ZTE_MAX_ROW_LEN];
	uint8_t data_len;
};

struct zte_omci_table {
	bool used;
	uint8_t row_count;
	struct zte_omci_row rows[ZTE_MAX_TABLE_ROWS];
};

struct zte_omci_attr {
	bool present;
	bool writable;
	bool is_table;
	bool upload;
	uint8_t len; /* scalar length or table row length */
	int16_t tbl_idx; /* -1 for scalar, 0..ZTE_MAX_TABLE_SLOTS-1 for table */
	uint8_t val[ZTE_MAX_SCALAR_LEN];
};

struct zte_omci_me {
	bool used;
	bool olt_created;
	uint16_t class_id;
	uint16_t entity_id;
	struct zte_omci_attr attrs[ZTE_MAX_ATTRS + 1]; /* 1..16 */
};

struct zte_omci_upload_rec {
	uint16_t class_id;
	uint16_t entity_id;
	uint16_t mask;
	uint8_t vals[26];
	uint8_t val_len;
};

struct zte_omci_avc {
	uint16_t class_id;
	uint16_t entity_id;
	uint16_t mask;
	uint8_t val[28];
	uint8_t val_len;
};

struct zte_omci_test_res {
	uint16_t tci;
	uint8_t dev_id;
	uint16_t class_id;
	uint16_t entity_id;
	uint8_t body[28];
	uint8_t body_len;
};

struct zte_pond_event {
	uint32_t seq;
	uint64_t ts_ms;
	char type[24];
	char detail[160];
};

struct zte_pond_last_tx {
	bool valid;
	uint16_t tci;
	uint16_t class_id;
	uint16_t entity_id;
	uint8_t action;
	uint8_t result;
};

struct zte_cfg_file_stat {
	bool valid;
	dev_t dev;
	ino_t ino;
	time_t mtime_sec;
	long mtime_nsec;
};

/* Daemon runtime context (~110 KB flat BSS/heap, zero dynamic fragmentation) */
#define ZTE_OAM_MAX_PORTS       8U
#define ZTE_OAM_VLAN_RAW_MAX    127U
#define ZTE_OAM_MCAST_CTRL_MAX  124U

struct zte_oam_ctc_port {
	uint8_t eth_port_pause;
	uint32_t port_loop_detect;
	uint32_t phy_admin_state;
	uint32_t autoneg_admin_state;
	uint8_t vlan_raw[ZTE_OAM_VLAN_RAW_MAX];
	uint8_t vlan_raw_len;
	uint16_t mcast_vids[16];
	uint8_t mcast_vid_cnt;
	uint8_t mcast_tag_oper[127];
	uint8_t mcast_tag_oper_len;
	uint8_t mcast_ctrl_type;
	uint8_t mcast_ctrl_count;
	uint8_t mcast_ctrl_rec_len;
	uint8_t mcast_ctrl_entries[ZTE_OAM_MCAST_CTRL_MAX];
	uint8_t mcast_ctrl_len;
	uint8_t group_num_max;
};

/* Time for the Reboot response to leave before the link goes down */
#define ZTE_OLT_REBOOT_DELAY_MS		500ULL
/* An OLT which keeps asking must not keep the line down (OMCI + OAM) */
#define ZTE_OLT_REBOOT_MAX		3U
#define ZTE_OLT_REBOOT_WINDOW_MS	(10ULL * 60ULL * 1000ULL)

struct zte_olt_reboot_guard {
	uint64_t since_ms;	/* first Reboot of the current window */
	unsigned int count;
};

struct zte_pond_ctx {
	struct zte_factory_info fac;
	struct zte_uci_cfg cfg;

	int pon_fd;
	int sock_fd;
	dev_t sock_dev;
	ino_t sock_ino;
	uint64_t next_sock_check_ms;
	int oam_fd;
	int oam_ifindex;
	uint64_t next_oam_open_ms;
	uint64_t next_mac_poll_ms;
	uint64_t next_epon_rereg_ms;
	struct zte_cfg_file_stat pon_cfg_stat;
	struct zte_cfg_file_stat net_cfg_stat;
	bool prev_uci_mac_set;
	uint8_t prev_uci_mac[6];
	bool epon_reg_mac_valid;
	uint8_t epon_reg_mac[6];
	uint8_t local_mac[6];
	bool local_mac_live; /* local_mac read from the PON netdev */

	uint32_t last_state_seq;
	uint8_t last_onu_state;
	uint16_t last_onu_id;
	bool channel_available;
	char backend_state[32];

	/* OMCI MIB & compact table pool */
	struct zte_omci_me mibs[ZTE_MAX_MIBS];
	size_t mib_count;
	struct zte_omci_table tables[ZTE_MAX_TABLE_SLOTS];
	uint8_t mib_data_sync;

	/* MIB Upload & GetNext snapshots */
	struct zte_omci_upload_rec upload_recs[ZTE_MAX_UPLOAD_RECS];
	size_t upload_count;
	bool has_table_snap;
	uint16_t snap_class_id;
	uint16_t snap_entity_id;
	uint16_t snap_mask;
	uint8_t snap_bytes[ZTE_MAX_SNAP_BYTES];
	size_t snap_len;

	/* Autonomous AVC & Test Result queues */
	struct zte_omci_avc avcs[ZTE_MAX_AVC_QUEUE];
	size_t avc_head;
	size_t avc_count;
	uint16_t avc_seq;
	struct zte_omci_test_res test_results[ZTE_MAX_TEST_RES_QUEUE];
	size_t test_res_head;
	size_t test_res_count;

	uint64_t rx_messages;
	uint64_t tx_messages;
	uint64_t parse_errors;
	struct zte_pond_last_tx last_tx;

	/* OLT identity & auth */
	char olt_vendor_id[8];
	char olt_equipment_id[24];
	char olt_version[18];
	/* The OLT set OLT-G equipment ID "ZWRT-FTTR" since the ONU entered O5.
	 * Unlike olt_equipment_id it survives the OLT's own MIB reset.
	 */
	bool olt_is_zwrt_fttr;
	int auth_status; /* -1=unreported, 0=init, 1=ok, 2=loid_err, 3=pwd_err, 4=conflict */
	bool auth_status_dirty;
	/* Last FTTR link event reported (fttr_event.c) */
	struct zte_fttr_event_state fttr_evt;

	/* ME 332 Enhanced Security Control */
	enum zte_enh_row_mode esc_active_mode;
	enum zte_esc_crypto esc_active_crypto;
	uint8_t esc_auth_state; /* 1=init, 2=chal_ready, 3=success, 4=failed, 5=err */
	bool esc_msk_active;
	bool esc_pending_msk_push;
	uint8_t esc_pending_msk[16];
	uint8_t esc_msk_name[16];

	/* Debounced datapath state */
	bool datapath_dirty;
	uint64_t datapath_first_dirty_ms;
	uint64_t datapath_due_ms;
	uint64_t next_subif_poll_ms;
	uint32_t subif_vlan_hash;

	struct zte_pon_flow flows[ZTE_PON_MAX_FLOWS];
	uint32_t flow_count;
	bool service_ready;
	uint16_t active_alloc_id;
	uint16_t active_gem_id;
	uint16_t tcont_count;
	uint16_t gem_port_count;
	uint16_t gem_iwtp_count;
	uint16_t vlan_rule_count;
	uint16_t unicast_vids[16];
	uint8_t unicast_vid_cnt;
	uint16_t mcast_vids[16];
	uint8_t mcast_vid_cnt;
	uint16_t igmp_vids[16];
	uint8_t igmp_vid_cnt;

	/* Management VLAN host, run through /usr/libexec/zte-pon-mgmt */
	struct zte_mgmt_state mgmt_want;
	struct zte_mgmt_state mgmt_applied;
	bool mgmt_applied_valid;
	bool mgmt_dirty;
	pid_t mgmt_pid;
	uint64_t mgmt_none_since_ms;
	uint64_t mgmt_retry_ms;
	uint64_t next_mgmt_sync_ms;
	uint64_t next_mgmt_addr_ms;
	uint64_t mgmt_reassert_ms; /* next repeat of an unchanged "up" */
	uint16_t mgmt_report_eid; /* ME 134 whose attrs 9..11 we filled, 0 = none */

	/* EPON OAM state */
	bool oam_remote_seen;
	bool oam_remote_stable;
	bool oam_discovery_complete;
	bool oam_ctc_supported;
	uint8_t oam_ctc_version;
	uint8_t oam_olt_mac[6];
	uint8_t oam_peer_local[16];
	bool oam_peer_local_valid;
	uint16_t oam_local_rev;
	bool oam_churning_valid;
	uint8_t oam_churning_last_req_idx;
	uint8_t oam_churning_key_idx;
	uint8_t oam_churning_key[9];
	uint32_t oam_churning_cnt;
	uint64_t oam_disc_done_ms;
	uint64_t oam_remote_stable_ms;
	uint64_t oam_last_rx_ms;
	uint64_t next_oam_keepalive_ms;
	uint64_t epon_o5_since_ms;
	bool last_epon_cnt_valid;
	uint32_t last_epon_reg_ack;
	uint32_t last_epon_dereg_cnt;

	/* Per-session CTC 3.0 extended attribute state (reset on OAM reset) */
	struct {
		bool initialized;
		uint8_t service_sla[127];
		uint8_t service_sla_len;
		uint32_t holdover_state;
		uint32_t holdover_time_ms;
		uint8_t active_pon_if;
		uint8_t mcast_switch;
		uint32_t fast_leave_admin_state;
		struct zte_oam_ctc_port ports[ZTE_OAM_MAX_PORTS];
	} oam_ctc;

	/* Optional board-agnostic optical status LEDs (sysfs :pon / :los / :net) */
	char led_pon_dir[160];
	char led_los_dir[160];
	char led_net_dir[160];
	int8_t led_pon_mode;
	int8_t led_los_mode;
	int8_t led_net_mode;
	bool led_pon_uci_owned;
	bool led_los_uci_owned;
	bool led_net_uci_owned;
	uint64_t next_led_poll_ms;
	uint64_t next_led_own_check_ms;
	uint64_t next_peers_sync_ms;
	/* OMCI Reboot or CTC ResetONU, answered but not carried out yet */
	uint64_t olt_reboot_due_ms;	/* 0 = none */
	struct zte_olt_reboot_guard olt_reboot_guard;
	bool pon_ever_up;
	bool led_in_use_cached;
	uint64_t next_led_in_use_ms;

	/* Event ring */
	struct zte_pond_event events[ZTE_MAX_EVENTS];
	uint32_t event_seq;
};

/* Event logging */
void zte_pond_log_event(struct zte_pond_ctx *ctx, const char *type,
			const char *fmt, ...)
	__attribute__((format(printf, 3, 4)));
void zte_pond_log_event_prio(struct zte_pond_ctx *ctx, int prio,
			     const char *type, const char *fmt, ...)
	__attribute__((format(printf, 4, 5)));

/* AES-128, AES-CMAC (RFC 4493) & HMAC-SHA-256 (RFC 2104 / ITU-T G.988 9.13.11) */
void zte_aes128_encrypt(const uint8_t key[16], const uint8_t in[16],
			uint8_t out[16]);
void zte_aes128_cmac(const uint8_t key[16], const uint8_t *msg, size_t len,
		     uint8_t mac[16]);
void zte_sha256(const uint8_t *msg, size_t len, uint8_t digest[32]);
void zte_hmac_sha256(const uint8_t *key, size_t key_len,
		     const uint8_t *msg, size_t len, uint8_t mac[32]);

/*
 * ONUs seen on this PON port (pon_peers.c). All return 0 or a negative errno,
 * -ENOTTY when the kernel driver does not keep the list.
 */
int zte_peers_sync(int pon_fd, bool flush);
int zte_peers_show(int pon_fd, bool as_json);
int zte_peers_clear(int pon_fd);

/* OMCI MIB engine (omci_mib.c) */
void zte_omci_mib_reset(struct zte_pond_ctx *ctx);
void zte_omci_refresh_identity(struct zte_pond_ctx *ctx);
const struct zte_omci_me *zte_omci_find_me_const(const struct zte_pond_ctx *ctx,
						 uint16_t class_id,
						 uint16_t entity_id);
const struct zte_omci_table *zte_omci_get_table(const struct zte_pond_ctx *ctx,
						const struct zte_omci_me *me,
						uint8_t attr_idx);
int zte_omci_handle_pdu(struct zte_pond_ctx *ctx, const uint8_t *rx,
			size_t rx_len, uint8_t *tx, size_t tx_cap,
			size_t *tx_len_out);
void zte_olt_reboot_request(struct zte_pond_ctx *ctx);
bool zte_olt_reboot_allowed(struct zte_olt_reboot_guard *g, uint64_t now_ms);
size_t zte_omci_pop_avc_pdu(struct zte_pond_ctx *ctx, uint8_t dev_id,
			    uint8_t *tx, size_t tx_cap);
size_t zte_omci_pop_test_result_pdu(struct zte_pond_ctx *ctx,
				    uint8_t *tx, size_t tx_cap);
const char *zte_omci_me_name(uint16_t class_id);
void zte_omci_set_iphost_current(struct zte_pond_ctx *ctx, uint16_t eid,
				 const uint8_t ip[4], const uint8_t mask[4],
				 const uint8_t gw[4]);
const char *zte_omci_action_name(uint8_t action);

/* OMCI flow graph & JSON status (omci_flow.c) */
bool zte_pon_vlan_subif_exists(const char *netdev, uint16_t vid);
uint32_t zte_pon_scan_subif_hash(const char *netdev);
bool zte_pon_mc_flow_in_use(const struct zte_pond_ctx *ctx,
			    const struct zte_pon_flow *f);
void zte_omci_resolve_flows(struct zte_pond_ctx *ctx);
void zte_omci_resolve_mgmt(const struct zte_pond_ctx *ctx,
			   struct zte_mgmt_state *out);
const char *zte_mgmt_vlan_to_str(uint8_t val);
const char *zte_mgmt_mode_to_str(uint8_t mode);
void zte_pond_format_status_json(const struct zte_pond_ctx *ctx,
				 struct zte_strbuf *sb);
void zte_pond_format_datapath_json(const struct zte_pond_ctx *ctx,
				   struct zte_strbuf *sb);
void zte_pond_format_mib_json(const struct zte_pond_ctx *ctx,
			      struct zte_strbuf *sb);
void zte_pond_format_events_json(const struct zte_pond_ctx *ctx,
				 uint32_t after_seq, struct zte_strbuf *sb);

/* EPON OAM engine (epon_oam.c) */
int zte_oam_open_socket(struct zte_pond_ctx *ctx);
void zte_oam_close_socket(struct zte_pond_ctx *ctx);
void zte_oam_reset_state(struct zte_pond_ctx *ctx);
void zte_oam_process_frame(struct zte_pond_ctx *ctx, const uint8_t *buf, size_t len);
int zte_oam_handle_rx(struct zte_pond_ctx *ctx);
void zte_oam_periodic(struct zte_pond_ctx *ctx, uint64_t now_ms);

/* Multi-call entry points & in-process calibration hooks */
struct zte_pon_bin_calib_res {
	char     chip[16];
	bool     already_calibrated;
	uint32_t wrote;
	uint8_t  apd_head[4];
	uint8_t  a2_60[10];
};

int zte_pond_main(int argc, char **argv);
int zte_ponctl_main(int argc, char **argv);
int zte_pon_calibrate_main(int argc, char **argv);
bool zte_pon_calib_lock_acquire(char *lock_dir, size_t lock_sz,
				bool *owned_out);
void zte_pon_calib_lock_release(const char *lock_dir, bool owned);
int zte_ponctl_calibrate_bin_run(const char *blob_path, int bus, bool force,
				 struct zte_pon_bin_calib_res *res_out);

#endif /* ZTE_POND_H */
