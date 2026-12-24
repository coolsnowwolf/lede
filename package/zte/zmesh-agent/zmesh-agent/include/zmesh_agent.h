/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmesh_agent.h — Controlled Router Micro-Agent Base Framework (zmesh-agent)
 *
 * Positioning:
 *  - Universal EasyMesh R2 + WSC M1-M2 (default, optional -DZMESH_NO_WSC) +
 *    ZMesh-Ext v1 (OUI 02:5A:4D) micro-agent base for routers deployed via SSH
 *    that cannot join Mesh via native OEM protocols.
 *  - Automatically interoperates with ANY third-party EasyMesh Controller out
 *    of the box, and upgrades to ZMesh Enhanced mode when paired with zmeshd.
 *  - Built strictly with -DZMESH_STATIC_ONLY (zero dlopen, minimal static size).
 */
#ifndef ZMESH_AGENT_H
#define ZMESH_AGENT_H

#include "zmesh_1905.h"

#ifdef __cplusplus
extern "C" {
#endif

#if defined(ZMESH_AGENT_MOD_QWRT_QCOM) && !defined(ZMESH_AGENT_MOD_QWRT)
#define ZMESH_AGENT_MOD_QWRT 1
#endif
#if defined(ZMESH_AGENT_MOD_QWRT) && !defined(ZMESH_AGENT_MOD_QWRT_QCOM)
#define ZMESH_AGENT_MOD_QWRT_QCOM 1
#endif

#define ZMESH_AGENT_MAX_BACKENDS   16U
#define ZMESH_AGENT_MAX_ACL_BLOCKS 16U

/*
 * Controller pin lifetime: a pinned controller not heard for this long no
 * longer blocks another one. 3 x the 60 s IEEE 1905.1 topology discovery
 * period, the slowest periodic frame a controller has to send (zmeshd: 10 s
 * discovery, 30 s topology query).
 */
#define ZMESH_AGENT_CTRL_PIN_TIMEOUT_MS 180000ULL

/* How long a configured agent asks its own controller for the config again */
#define ZMESH_AGENT_CONFIG_DUE_MS       120000ULL

struct zmesh_acl_block_slot {
	bool     active;
	uint8_t  sta_mac[6];
	char     ifname[16];
	uint64_t expire_ms;
};

struct zmesh_agent_backend_ops {
	const char *id;
	const char *name;

	/* Core mandatory ops (100% backward-compatible with v1.0 base contract) */
	zmesh_err_t (*probe_radio)(struct zmesh_radio_ir *out);
	zmesh_err_t (*apply_intent)(const struct zmesh_intent_ir *intent,
				    char *log_buf, size_t log_sz);
	zmesh_err_t (*send_btm)(const struct zmesh_roam_req_ir *req,
				char *log_buf, size_t log_sz);
	zmesh_err_t (*rollback)(uint32_t tx_id, char *log_buf, size_t log_sz);

	/* Extended multi-radio, 2PC, preemption, telemetry & backhaul ops (NULL-safe) */
	zmesh_err_t (*probe_radios)(struct zmesh_radio_ir *radios, size_t max_radios,
				    size_t *count_out, char *vendor_out, size_t vendor_sz,
				    char *model_out, size_t model_sz);
	zmesh_err_t (*collect_stas)(struct zmesh_sta_metric_ir *stas, size_t max_stas,
				    size_t *count_out);
	zmesh_err_t (*preempt)(bool restore, char *log_buf, size_t log_sz);
	zmesh_err_t (*confirm_2pc)(uint32_t tx_id, char *log_buf, size_t log_sz);
	zmesh_err_t (*flush_sta)(const uint8_t sta_mac[6], const char *old_ifname,
				 char *log_buf, size_t log_sz);
	zmesh_err_t (*assoc_ctrl)(const uint8_t sta_mac[6], const char *ifname,
				  bool block_sta, char *log_buf, size_t log_sz);
	zmesh_backhaul_tier_t (*detect_backhaul)(const uint8_t ctrl_mac[6],
						 char *uplink_if, size_t if_sz);
	zmesh_err_t (*probe_ports)(struct zmesh_port_ir *ports, size_t max_ports,
				   size_t *count_out);
	zmesh_err_t (*sync_neighbors)(const struct zmesh_nr_entry_ir *entries,
				      size_t count, char *log_buf, size_t log_sz);
};

struct zmesh_agent_ctx {
	uint8_t                               al_mac[6];
	uint8_t                               controller_mac[6];
	bool                                  controller_pinned;
	bool                                  controller_pin_stale; /* another MAC may take over */
	uint64_t                              controller_seen_ms;   /* last frame from controller_mac */
	bool                                  controller_new;       /* took over, no config from it yet */
	bool                                  config_due;           /* our config may be old, ask again */
	uint64_t                              config_due_ms;        /* since when */
	bool                                  configured;
	bool                                  verbose;
	char                                  lan_bridge[16];
	char                                  work_dir[96];
	char                                  dev_name[48];
	char                                  vendor[32];
	char                                  model[48];
	char                                  gpon_sn[24];
	char                                  active_backend[32];
	const struct zmesh_agent_backend_ops *backends[ZMESH_AGENT_MAX_BACKENDS];
	size_t                                backend_count;

	/* Cached multi-radio & associated client state */
	struct zmesh_radio_ir                 radios[ZMESH_MAX_RADIOS];
	size_t                                radio_count;
	struct zmesh_sta_metric_ir            stas[ZMESH_MAX_AGENT_STAS];
	size_t                                sta_count;
	struct zmesh_port_ir                  ports[ZMESH_MAX_PORTS];
	size_t                                port_count;

	/* Dual-mode protocol state (Standard EasyMesh R2 <-> ZMesh-Ext v1) */
	zmesh_proto_mode_t                    proto_mode;
	uint32_t                              controller_ext_caps;
	uint32_t                              last_ext_seq;
	uint8_t                               ext_psk[64];
	size_t                                ext_psk_len;
	uint16_t                              mid_seq;
	uint64_t                              boot_ms;
	struct zmesh_intent_ir                current_intent;
	struct zmesh_intent_ir                band_intents[3];
	bool                                  band_intent_valid[3];

	/* 2PC Dead-Man's Switch & WSC inflight state */
	bool                                  pending_2pc_armed;
	uint32_t                              pending_tx_id;
	uint16_t                              pending_deadline_sec;
	uint64_t                              pending_armed_ms;
	uint64_t                              wsc_inflight_until_ms;
	struct zmesh_tlv_index                rx_tlvs;
	struct zmesh_acl_block_slot           acl_blocks[ZMESH_AGENT_MAX_ACL_BLOCKS];
	struct zmesh_nr_entry_ir              rx_nr_entries[ZMESH_MAX_NR_ENTRIES];
	size_t                                rx_nr_count;
	char                                  last_log[160];

#ifndef ZMESH_NO_WSC
	struct zmesh_wsc_session              wsc;
#endif
	/* Wireless backhaul settings of the last M2 (none: mode wired) */
	bool                                  backhaul_capable;
	bool                                  backhaul_new;
	struct zmesh_wsc_backhaul             backhaul;
	uint64_t                              rx_frames;
	uint64_t                              tx_frames;
	uint64_t                              wsc_completed;
	uint64_t                              ext_upgrades;
	uint64_t                              intents_applied;
	uint64_t                              btms_dispatched;
	uint64_t                              nr_syncs_applied;
	uint64_t                              rollbacks_run;
	uint64_t                              commits_run;
};

void        zmesh_agent_init(struct zmesh_agent_ctx *ag,
			     const char *bridge, const char *work_dir);
void        zmesh_agent_set_psk(struct zmesh_agent_ctx *ag,
				const uint8_t *psk, size_t psk_len);

/* Register compile-time enabled target backend modules */
void        zmesh_agent_register_builtins(struct zmesh_agent_ctx *ag);

zmesh_err_t zmesh_agent_register_backend(struct zmesh_agent_ctx *ag,
					 const struct zmesh_agent_backend_ops *ops);
zmesh_err_t zmesh_agent_select_backend(struct zmesh_agent_ctx *ag, const char *id);
const struct zmesh_agent_backend_ops *
	    zmesh_agent_find_backend(const struct zmesh_agent_ctx *ag, const char *id);

zmesh_err_t zmesh_agent_probe_radio(struct zmesh_agent_ctx *ag,
				    struct zmesh_radio_ir *out);
zmesh_err_t zmesh_agent_refresh_telemetry(struct zmesh_agent_ctx *ag);
zmesh_err_t zmesh_agent_preempt(struct zmesh_agent_ctx *ag, bool restore,
				char *log_buf, size_t log_sz);
zmesh_err_t zmesh_agent_apply_intent(struct zmesh_agent_ctx *ag,
				     const struct zmesh_intent_ir *intent,
				     char *log_buf, size_t log_sz);
zmesh_err_t zmesh_agent_confirm_2pc(struct zmesh_agent_ctx *ag, uint32_t tx_id,
				    char *log_buf, size_t log_sz);
zmesh_err_t zmesh_agent_dispatch_btm(struct zmesh_agent_ctx *ag,
				     const struct zmesh_roam_req_ir *req,
				     char *log_buf, size_t log_sz);
zmesh_err_t zmesh_agent_flush_sta(struct zmesh_agent_ctx *ag,
				  const uint8_t sta_mac[6], const char *old_ifname,
				  char *log_buf, size_t log_sz);
zmesh_err_t zmesh_agent_sync_neighbors(struct zmesh_agent_ctx *ag,
				       const struct zmesh_nr_entry_ir *entries,
				       size_t count, char *log_buf, size_t log_sz);
zmesh_err_t zmesh_agent_rollback(struct zmesh_agent_ctx *ag, uint32_t tx_id,
				 char *log_buf, size_t log_sz);
void        zmesh_agent_tick(struct zmesh_agent_ctx *ag, uint64_t now_ms);
/* Let the next AP-Autoconfig Response/Renew replace the pinned controller */
void        zmesh_agent_expire_controller_pin(struct zmesh_agent_ctx *ag);
/* No longer an agent (yield): expire the pin and forget that we are configured */
void        zmesh_agent_release_controller(struct zmesh_agent_ctx *ag);
/* Whether to send AP-Autoconfig Search: no config yet, not from this controller, or maybe old */
bool        zmesh_agent_needs_search(const struct zmesh_agent_ctx *ag);
/* The same, but not while an M1 waits for its M2 */
bool        zmesh_agent_search_due(const struct zmesh_agent_ctx *ag, uint64_t now_ms);

/* Dual-mode EasyMesh R2 + ZMesh-Ext v1 wire protocol engine */
uint32_t    zmesh_agent_local_ext_caps(const struct zmesh_agent_ctx *ag);
zmesh_err_t zmesh_agent_build_discovery(struct zmesh_agent_ctx *ag,
					uint8_t *out, size_t out_cap, size_t *out_len);
zmesh_err_t zmesh_agent_build_autocfg_search(struct zmesh_agent_ctx *ag, uint8_t band,
					     uint8_t *out, size_t out_cap, size_t *out_len);
zmesh_err_t zmesh_agent_handle_cmdu(struct zmesh_agent_ctx *ag,
				    const uint8_t src_mac[6],
				    const uint8_t *cmdu, size_t cmdu_len,
				    uint8_t *reply_buf, size_t reply_cap,
				    size_t *reply_len);

size_t      zmesh_agent_list_backends_json(const struct zmesh_agent_ctx *ag,
					   char *out, size_t out_sz);
size_t      zmesh_agent_dump_status_json(const struct zmesh_agent_ctx *ag,
					 char *out, size_t out_sz);

/* Built-in unified QWRT device backend descriptor (+ legacy qwrt-qcom symbol alias) */
#ifdef ZMESH_AGENT_MOD_QWRT
const struct zmesh_agent_backend_ops *zmesh_agent_backend_qwrt_ops(void);
const struct zmesh_agent_backend_ops *zmesh_agent_backend_qwrt_qcom_ops(void);
#endif
#ifdef ZMESH_AGENT_MOD_ZWRT
const struct zmesh_agent_backend_ops *zmesh_agent_backend_zwrt_ops(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* ZMESH_AGENT_H */
