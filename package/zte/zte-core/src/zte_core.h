/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef ZTE_CORE_H
#define ZTE_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/ioctl.h>

#ifdef __linux__
#include <linux/types.h>
#else
typedef uint8_t  __u8;
typedef uint16_t __u16;
typedef uint32_t __u32;
typedef uint64_t __u64;
typedef int32_t  __s32;
#endif

#if defined(__has_include) && __has_include(<linux/zte_npu_ctl.h>)
#include <linux/zte_npu_ctl.h>
#else
#define ZTE_NPU_CTL_VERSION		2U
#define ZTE_NPU_CTL_MAX_CLIENTS		32U
#define ZTE_NPU_CTL_MAX_FLOWS_BATCH	4096U
#define ZTE_NPU_QOS_MAX_SHAPERS		64U
#define ZTE_NPU_QOS_MAX_SCHEDS		8U
#define ZTE_NPU_WAN_MAX_PORTS		8U

#define ZTE_NPU_SQM_MAX_WL_BATCH	512U
#define ZTE_NPU_SQM_MAX_APPHIT_BATCH	64U
#define ZTE_NPU_SQM_MAX_FCAP_BATCH	1024U
#define ZTE_NPU_SQM_MAX_CLIENT_BATCH	256U
#define ZTE_NPU_SQM_MAX_PORT_BATCH	512U
#define ZTE_NPU_SQM_MAX_MAC_BATCH	256U
#define ZTE_NPU_SQM_MAC_TOP_APPS	24U
#define ZTE_NPU_SQM_MAC_SLOTS_48	48U
#define ZTE_NPU_SQM_MAX_MPOL_BATCH	64U
#define ZTE_NPU_SQM_RULE_APPS_MAX	8U
#define ZTE_NPU_SQM_MAX_AUDIT_BATCH	64U
#define ZTE_NPU_SQM_MAX_CMD_BYTES	65536U

struct zte_npu_client_entry {
	__u8  mac[6];
	__u8  slot;
	__u8  programmed;
	__s32 error;
	__u32 burst_bytes;
	__u64 upload_bps;
	__u64 download_bps;
};

struct zte_npu_clients_resp {
	__u32 version;
	__u32 count;
	__u32 capacity;
	__u32 experimental_enabled;
	struct zte_npu_client_entry entries[ZTE_NPU_CTL_MAX_CLIENTS];
};

struct zte_npu_client_req {
	__u8  mac[6];
	__u16 reserved;
	__u32 burst_bytes;
	__u32 reserved2;
	__u64 upload_bps;
	__u64 download_bps;
};

#define ZTE_NPU_FLOW_F_UPSTREAM		(1U << 0)
#define ZTE_NPU_FLOW_F_LAN_ROUTED	(1U << 1)
#define ZTE_NPU_FLOW_F_IN_DDR		(1U << 2)
#define ZTE_NPU_FLOW_F_HAS_STAT		(1U << 3)
#define ZTE_NPU_FLOW_F_POLICE_SET	(1U << 4)
#define ZTE_NPU_FLOW_F_STAT_SHARED	(1U << 5)

struct zte_npu_flow_record {
	__u8  key[16];
	__u32 flags;
	__u16 queue;
	__u16 meter_bucket;
	__u64 packets;
	__u64 bytes;
};

struct zte_npu_flows_req {
	__u32 version;
	__u32 max_records;
	__u32 count;
	__u32 total_zcam;
	__u32 total_ddr;
	__u32 reserved;
	__u64 records_ptr;
};

#define ZTE_NPU_QOS_F_SQM_ENABLED	(1U << 0)
#define ZTE_NPU_QOS_F_POLICE_ENABLED	(1U << 1)
#define ZTE_NPU_QOS_F_MAC_LIMIT_ENABLED	(1U << 2)
#define ZTE_NPU_QOS_F_NAT66_ENABLED	(1U << 3)
#define ZTE_NPU_QOS_F_4IN6_PPPOE_ENABLED (1U << 4)
#define ZTE_NPU_QOS_F_QUEUE_SPLIT	(1U << 5)
#define ZTE_NPU_QOS_F_ALL_MASK		(ZTE_NPU_QOS_F_SQM_ENABLED | \
					 ZTE_NPU_QOS_F_POLICE_ENABLED | \
					 ZTE_NPU_QOS_F_MAC_LIMIT_ENABLED | \
					 ZTE_NPU_QOS_F_NAT66_ENABLED | \
					 ZTE_NPU_QOS_F_4IN6_PPPOE_ENABLED | \
					 ZTE_NPU_QOS_F_QUEUE_SPLIT)

struct zte_npu_qos_shaper_entry {
	char  ifname[16];
	__u8  port;
	__u8  queue;
	__u8  applied;
	__u8  uncertain;
	__u8  bdp_red;
	__u8  reserved[3];
	__u32 rate_kbps;
	__u32 nominal_kbps;
	__u32 fill_time;
	__u32 fill;
	__u32 cap_raw;
	__u64 owner;
	__u64 clock_hz;
};

struct zte_npu_qos_sched_entry {
	char  ifname[16];
	__u8  port;
	__u8  strict_queue;
	__u8  applied;
	__u8  uncertain;
	__u32 reserved;
	__u64 owner;
	__u32 weights[8];
};

struct zte_npu_qos_status {
	__u32 version;
	__u32 flags;
	__u32 seddr_mb;
	__u32 plcr_buckets;
	__u32 shaper_count;
	__u32 sched_count;
	struct zte_npu_qos_shaper_entry shapers[ZTE_NPU_QOS_MAX_SHAPERS];
	struct zte_npu_qos_sched_entry  scheds[ZTE_NPU_QOS_MAX_SCHEDS];
};

#define ZTE_NPU_QOS_OP_SET_SHAPER	1U
#define ZTE_NPU_QOS_OP_CLEAR_SHAPER	2U
#define ZTE_NPU_QOS_OP_SET_SCHED	3U
#define ZTE_NPU_QOS_OP_CLEAR_SCHED	4U
#define ZTE_NPU_QOS_OP_SET_FLAGS	5U

struct zte_npu_qos_op_req {
	__u32 version;
	__u32 op;
	char  ifname[16];
	__u8  queue;
	__u8  strict_queue;
	__u16 reserved;
	__u32 rate_kbps;
	__u32 cap_raw;
	__u32 flags_mask;
	__u32 flags_val;
	__u32 reserved2;
	__u32 weights[8];
};

#define ZTE_NPU_WAN_OP_GET		0U
#define ZTE_NPU_WAN_OP_SYNC		1U
#define ZTE_NPU_WAN_OP_SET_ONE		2U

struct zte_npu_wan_ports_req {
	__u32 version;
	__u32 op;
	__u32 count;
	__u32 active_count;
	__u32 wan_enable;
	__u32 has_pon_port;
	char  ifnames[ZTE_NPU_WAN_MAX_PORTS][16];
	char  active_ifnames[ZTE_NPU_WAN_MAX_PORTS][16];
};

struct zte_npu_sqm_wl_entry {
	__u8  family;
	__u8  prefixlen;
	__u16 pad;
	__u8  addr[16];
};

struct zte_npu_sqm_app_hit {
	__u8  kind;
	__u8  queue;
	__u16 app_id;
	__u32 hits;
	char  name[64];
};

struct zte_npu_sqm_flow_cap_entry {
	__u32 id;
	__u32 flows;
	__u32 ttl_s;
	__u8  scope;
	__u8  family;
	__u8  proto;
	__u8  has_peer;
	__u16 lport;
	__u16 pport;
	__u8  cat_id;
	__u8  pad0;
	__u16 app_id;
	__u8  mac[6];
	__u16 pad1;
	__u8  lan_addr[16];
	__u8  peer_addr[16];
	__u64 up_kbps;
	__u64 down_kbps;
};

struct zte_npu_sqm_client_entry {
	__u8  family;
	__u8  active;
	__u8  reason;
	__u8  pad;
	__u16 fanout;
	__u16 pad2;
	__u32 bt_hits;
	__u32 ttl_s;
	__u8  addr[16];
};

struct zte_npu_sqm_port_entry {
	__u8  family;
	__u8  source;
	__u16 port;
	__u32 hits;
	__u32 ttl_s;
	__u32 pad;
	__u8  addr[16];
};

struct zte_npu_sqm_qstat {
	__s32 flows;
	__u32 pad;
	__u64 pkts;
	__u64 bytes;
};

struct zte_npu_sqm_snap_req {
	__u32 version;
	__u8  enabled;
	__u8  sensitivity;
	__u8  ds_bt_mode;
	__u8  ds_bt_active;
	__u8  trust_dscp;
	__u8  wash_dscp_up;
	__u8  wash_dscp_down;
	__u8  hi_prio_level;
	__u32 obs_pkts;
	__u32 fanout_thresh;
	__u32 port_ttl;
	__u32 p2p_ttl;
	__u32 udp_game_max_pps;
	__u32 ack_demote_ratio;
	__u32 domain_rules;
	__u32 sig_rules;
	__s32 active_probes;
	__u32 whitelist_count;
	__u32 learned_ports;
	__u32 active_p2p_clients;
	__u32 policy_gen;
	__u32 flow_caps;
	__u32 cap_buckets;
	__u32 cap_buckets_max;
	__u32 seddr_mb;
	__u32 probes_max;
	__u32 custom_rules;
	__u64 ds_bt_rate_kbps;
	__u64 ds_bulk_rate_kbps;
	__u64 elephant_mb;
	__u64 port_hw_hits;
	char  wan_dev[16];
	__u64 counters[16];
	struct zte_npu_sqm_qstat queues[8];

	__u32 max_whitelist;
	__u32 out_whitelist;
	__u64 whitelist_ptr;

	__u32 max_app_hits;
	__u32 out_app_hits;
	__u64 app_hits_ptr;

	__u32 max_flow_caps;
	__u32 out_flow_caps;
	__u64 flow_caps_ptr;

	__u32 max_clients;
	__u32 out_clients;
	__u64 clients_ptr;

	__u32 max_ports;
	__u32 out_ports;
	__u64 ports_ptr;
};

struct zte_npu_sqm_cmd_req {
	__u32 version;
	__u32 flags;
	__u32 len;
	__u32 reserved;
	__u64 buf_ptr;
};

struct zte_npu_sqm_mac_app {
	__u8  cat_id;
	__u8  queue;
	__u16 app_id;
	__u32 hits;
	__u32 active_sec;
	__u32 pad;
	__u64 bytes;
};

struct zte_npu_sqm_mac_rec {
	__u8  mac[6];
	__u8  policy_state;
	__u8  is_p2p;
	__u32 ipv4_be;
	__u32 idle_sec;
	__u64 rx_bytes;
	__u64 tx_bytes;
	__u64 rx_pkts;
	__u64 tx_pkts;
	__u64 slot_bytes[ZTE_NPU_SQM_MAC_SLOTS_48];
	struct zte_npu_sqm_mac_app apps[ZTE_NPU_SQM_MAC_TOP_APPS];
};

struct zte_npu_sqm_mac_rule_rec {
	__u8  mac[6];
	__u8  action;
	__u8  days_mask;
	__u16 start_min;
	__u16 end_min;
	__u8  active_now;
	__u8  flags;
	__u16 cat_mask;
	__u16 app_ids[ZTE_NPU_SQM_RULE_APPS_MAX];
	__u32 quota_min;
	__u32 quota_mb;
	__u32 used_sec;
	__u32 used_mb;
	__u64 up_kbps;
	__u64 down_kbps;
};

struct zte_npu_sqm_audit_rec {
	__u32 age_sec;
	__u8  mac[6];
	__u8  event;
	__u8  cat_id;
	__u16 app_id;
	__u16 action_val;
	__u64 bytes_or_lim;
};

struct zte_npu_sqm_mac_snap_req {
	__u32 version;
	__s32 tz_offset_min;
	__u16 cur_slot;
	__u16 cur_wday;
	__u32 cur_min_of_day;
	__u32 max_macs;
	__u32 out_macs;
	__u64 macs_ptr;
	__u32 max_rules;
	__u32 out_rules;
	__u64 rules_ptr;
	__u32 max_audits;
	__u32 out_audits;
	__u64 audits_ptr;
};

#define ZTE_NPU_CTL_IOC_MAGIC		'N'
#define ZTE_NPU_CTL_IOC_GET_CLIENTS	_IOR(ZTE_NPU_CTL_IOC_MAGIC, 0x01, struct zte_npu_clients_resp)
#define ZTE_NPU_CTL_IOC_SET_CLIENT	_IOW(ZTE_NPU_CTL_IOC_MAGIC, 0x02, struct zte_npu_client_req)
#define ZTE_NPU_CTL_IOC_DUMP_FLOWS	_IOWR(ZTE_NPU_CTL_IOC_MAGIC, 0x03, struct zte_npu_flows_req)
#define ZTE_NPU_CTL_IOC_GET_QOS_STATUS	_IOR(ZTE_NPU_CTL_IOC_MAGIC, 0x04, struct zte_npu_qos_status)
#define ZTE_NPU_CTL_IOC_QOS_OP		_IOW(ZTE_NPU_CTL_IOC_MAGIC, 0x05, struct zte_npu_qos_op_req)
#define ZTE_NPU_CTL_IOC_SYNC_WAN_PORTS	_IOWR(ZTE_NPU_CTL_IOC_MAGIC, 0x06, struct zte_npu_wan_ports_req)
#define ZTE_NPU_CTL_IOC_SQM_SNAP	_IOWR(ZTE_NPU_CTL_IOC_MAGIC, 0x07, struct zte_npu_sqm_snap_req)
#define ZTE_NPU_CTL_IOC_SQM_CMD		_IOW(ZTE_NPU_CTL_IOC_MAGIC, 0x08, struct zte_npu_sqm_cmd_req)
#define ZTE_NPU_MESH_ROAM_F_ALL_BACKHAUL	(1U << 0)

struct zte_npu_mesh_roam_req {
	__u8  sta_mac[6];
	__u16 vid;
	__u32 new_ifindex;
	__u32 flags;
	__u32 flushed_fdb;
	__u32 flushed_flows;
};

#define ZTE_NPU_CTL_IOC_SQM_MAC_SNAP	_IOWR(ZTE_NPU_CTL_IOC_MAGIC, 0x09, struct zte_npu_sqm_mac_snap_req)
#define ZTE_NPU_CTL_IOC_MESH_ROAM	_IOWR(ZTE_NPU_CTL_IOC_MAGIC, 0x0b, struct zte_npu_mesh_roam_req)
#endif

#ifndef ZTE_NPU_CTL_IOC_MESH_ROAM
#define ZTE_NPU_MESH_ROAM_F_ALL_BACKHAUL	(1U << 0)
struct zte_npu_mesh_roam_req {
	__u8  sta_mac[6];
	__u16 vid;
	__u32 new_ifindex;
	__u32 flags;
	__u32 flushed_fdb;
	__u32 flushed_flows;
};
#define ZTE_NPU_CTL_IOC_MESH_ROAM	_IOWR(ZTE_NPU_CTL_IOC_MAGIC, 0x0b, struct zte_npu_mesh_roam_req)
#endif

#ifndef ZTE_NPU_QOS_F_QUEUE_SPLIT
#define ZTE_NPU_QOS_F_QUEUE_SPLIT	(1U << 5)
#endif

#ifndef ZTE_NPU_CTL_IOC_GET_QOS_TELEMETRY
#define ZTE_NPU_QOS_TELEM_F_HW_READY	(1U << 0)
#define ZTE_NPU_QOS_TELEM_F_RED_VALID	(1U << 1)

struct zte_npu_qos_telemetry {
	__u32 version;
	__u32 flags;
	__u64 mono_ns;
	__u64 ul_tx_bytes;
	__u64 dl_tx_bytes;
	__u32 usch_red_qlen_max;
	__u32 ssch_red_qlen_max;
	__u32 usch_red_qlen_sum;
	__u32 ssch_red_qlen_sum;
	__u32 plcr_active_buckets;
	__u32 plcr_max_buckets;
	__u64 rx_sqm_port_hints;
	__u16 usch_q_blocks[8];
	__u16 ssch_q_blocks[8];
};

#define ZTE_NPU_CTL_IOC_GET_QOS_TELEMETRY \
	_IOR(ZTE_NPU_CTL_IOC_MAGIC, 0x0d, struct zte_npu_qos_telemetry)
#endif

#define ZTE_NPU_CTL_DEV_DEFAULT		"/dev/zx279133-ctl"
/* Dynamic bounds-checked string/JSON builder */
struct zc_buf {
	char *data;
	size_t len;
	size_t cap;
	bool oom;
};

void zc_buf_init(struct zc_buf *b, size_t init_cap);
void zc_buf_free(struct zc_buf *b);
void zc_buf_clear(struct zc_buf *b);
void zc_buf_puts(struct zc_buf *b, const char *s);
void zc_buf_putn(struct zc_buf *b, const char *s, size_t n);
void zc_buf_json_str(struct zc_buf *b, const char *s);
void zc_buf_printf(struct zc_buf *b, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));

/* Integrity & timing utility helpers */
void zc_secure_zero(void *ptr, size_t len);
uint32_t zc_crc32_ieee_update(uint32_t state, const uint8_t *buf, size_t len);
uint32_t zc_crc32_ieee(const uint8_t *buf, size_t len);
uint64_t zc_mono_ns(void);

/* /dev/zx279133-ctl device & mockable ioctl wrapper */
typedef int (*zc_npu_ioctl_fn)(unsigned long req, void *arg);
void zc_set_npu_ioctl_mock(zc_npu_ioctl_fn fn);
void zc_set_root_prefix(const char *prefix);
const char *zc_root_prefix(void);
const char *zc_rel_path(const char *abs_path, char *buf, size_t buf_sz);

int zc_npu_ctl_open(bool writable);
void zc_npu_ctl_close(int fd);
int zc_npu_ctl_ioctl(int fd, unsigned long req, void *arg);
int zc_npu_ctl_call(unsigned long req, void *arg, bool writable);
int zc_npu_sqm_cmd(const char *cmd_text, size_t cmd_len);

/* Lightweight zero-fork UCI configuration parser */
struct zc_uci_opt {
	char *key;
	char *val;
	bool is_list;
	struct zc_uci_opt *next;
};

struct zc_uci_sec {
	char *type;
	char *name;
	struct zc_uci_opt *opts;
	struct zc_uci_sec *next;
};

struct zc_uci_doc {
	struct zc_uci_sec *secs;
};

int zc_uci_load(const char *path, struct zc_uci_doc *doc);
void zc_uci_free(struct zc_uci_doc *doc);
const struct zc_uci_sec *zc_uci_find_named(const struct zc_uci_doc *doc,
					   const char *type, const char *name);
const char *zc_uci_get(const struct zc_uci_sec *sec, const char *key,
		       const char *defval);
bool zc_uci_get_bool(const struct zc_uci_sec *sec, const char *key, bool defval);
uint32_t zc_uci_get_u32(const struct zc_uci_sec *sec, const char *key,
			uint32_t defval);

/* Subprocess helpers (zero temp files) */
int zc_exec_pipe_stdin(char *const argv[], const char *input, size_t input_len);
int zc_exec_capture(char *const argv[], struct zc_buf *out);
int zc_uci_run_batch(const char * const *cmds, size_t count);

/* Shared WAN physical port discovery & standalone utility entry points */
int zte_client_limits_main(int argc, char **argv);
int zx279133_wan_ports_main(int argc, char **argv);
void zc_collect_wan_phys_ports(struct zte_npu_wan_ports_req *req_out);
bool zc_is_usb_wan_ifname(const char *ifname);

#endif /* ZTE_CORE_H */
