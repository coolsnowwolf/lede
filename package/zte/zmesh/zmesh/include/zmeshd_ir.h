/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmeshd_ir.h — Controller-side IR Translator & Module Engine (zmeshd-ir)
 * Pure translation layer: zero epoll/poll, zero socket/uci/ubus, zero daemon state.
 */
#ifndef ZMESHD_IR_H
#define ZMESHD_IR_H

#include "zmesh_mod_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ZMESHD_IR_MAX_MODULES   32U
#define ZMESHD_IR_MAX_PROFILES  64U
/* poll entries zmeshd keeps for module sockets (fill_pollfds) */
#define ZMESHD_IR_MAX_MOD_PFDS  48U

struct zmeshd_ir_pfd_span {
	uint16_t mod;
	uint16_t base;
	uint16_t count;
};

struct zmeshd_ir_mod_entry {
	const struct zmesh_mod_desc *desc;
	void                        *dl_handle;
	bool                         is_dynamic;
	bool                         enabled;
	char                         source_path[160];
	uint64_t                     rx_matched;
	uint64_t                     tx_lowered;
};

struct zmeshd_ir_ctx {
	struct zmeshd_ir_mod_entry  modules[ZMESHD_IR_MAX_MODULES];
	size_t                      module_count;
	struct zmesh_device_profile profiles[ZMESHD_IR_MAX_PROFILES];
	size_t                      profile_count;
	/* per-module poll entries handed out by the last fill_pollfds round */
	struct zmeshd_ir_pfd_span   pfd_spans[ZMESHD_IR_MAX_MODULES];
	size_t                      pfd_span_count;
};

void        zmeshd_ir_init(struct zmeshd_ir_ctx *ctx);
void        zmeshd_ir_destroy(struct zmeshd_ir_ctx *ctx);

/*
 * Compile-time registration: registers ONLY the modules selected
 * at build time (pruned per vendor protocol, or full suite).
 * Keeps zmeshd daemon 100% free of vendor/protocol names.
 */
void        zmeshd_ir_register_builtins(struct zmeshd_ir_ctx *ctx);

zmesh_err_t zmeshd_ir_register_builtin(struct zmeshd_ir_ctx *ctx,
				       const struct zmesh_mod_desc *desc);

/* Runtime dlopen plugin loader (no-op under ZMESH_STATIC_ONLY) */
zmesh_err_t zmeshd_ir_load_plugin_file(struct zmeshd_ir_ctx *ctx, const char *path);
int         zmeshd_ir_scan_module_dir(struct zmeshd_ir_ctx *ctx, const char *dir_path);

/* Declarative JSON device profile loader */
zmesh_err_t zmeshd_ir_load_profile_file(struct zmeshd_ir_ctx *ctx, const char *path);
int         zmeshd_ir_scan_profile_dir(struct zmeshd_ir_ctx *ctx, const char *dir_path);

const struct zmeshd_ir_mod_entry *zmeshd_ir_find_module(const struct zmeshd_ir_ctx *ctx,
							const char *id);
const struct zmesh_device_profile *zmeshd_ir_find_profile(const struct zmeshd_ir_ctx *ctx,
							  const char *id);
bool        zmeshd_ir_has_capability(const struct zmeshd_ir_ctx *ctx, uint32_t cap_bit);

/* Collect distinct non-zero EtherTypes required by all enabled modules (for BPF) */
size_t      zmeshd_ir_collect_ethertypes(const struct zmeshd_ir_ctx *ctx,
					 uint16_t *out, size_t max_out);

/* Bidirectional Wire <-> Canonical IR translation */
zmesh_err_t zmeshd_ir_translate_rx(struct zmeshd_ir_ctx *ctx,
				   const struct zmesh_rx_frame *rx,
				   struct zmesh_ir_event *ev_out);
zmesh_err_t zmeshd_ir_lower_intent(struct zmeshd_ir_ctx *ctx,
				   const struct zmesh_node_ir *target,
				   const struct zmesh_intent_ir *intent,
				   struct zmesh_tx_frame *tx_out);
zmesh_err_t zmeshd_ir_lower_roam(struct zmeshd_ir_ctx *ctx,
				 const struct zmesh_node_ir *target,
				 const struct zmesh_roam_req_ir *req,
				 struct zmesh_tx_frame *tx_out);

/* Vendor-agnostic dispatchers for optional stateful module callbacks */
int         zmeshd_ir_dispatch_rx_cmdu(struct zmeshd_ir_ctx *ctx,
				       const struct zmesh_mod_host_api *host,
				       const uint8_t src_mac[6], uint16_t msg_type,
				       uint16_t mid, uint8_t flags,
				       const uint8_t *tlv_buf, size_t tlv_len);
void        zmeshd_ir_dispatch_tick(struct zmeshd_ir_ctx *ctx,
				    const struct zmesh_mod_host_api *host,
				    struct zmesh_node_ir *nodes, size_t node_count);
zmesh_err_t zmeshd_ir_exec_action(struct zmeshd_ir_ctx *ctx,
				  const struct zmesh_mod_host_api *host,
				  struct zmesh_node_ir *target,
				  const struct zmesh_action_ir *act);

/*
 * Module RPC (zmesh.mod.call): hand req to the ipc_call of module_id.
 * Returns the result length, ZMESH_ERR_NOENT when no enabled module has
 * that id, ZMESH_ERR_UNSUPPORTED when it has no ipc_call.
 */
int         zmeshd_ir_mod_call(struct zmeshd_ir_ctx *ctx,
			       const struct zmesh_mod_host_api *host,
			       const char *module_id, const char *req, size_t req_len,
			       char *resp, size_t resp_sz);

/*
 * Module sockets in the daemon poll: fill hands out up to max entries
 * (and may lower *timeout_ms); dispatch gives each module its entries back.
 */
size_t      zmeshd_ir_fill_pollfds(struct zmeshd_ir_ctx *ctx, struct pollfd *pfds,
				   size_t max, int *timeout_ms);
void        zmeshd_ir_dispatch_pollfds(struct zmeshd_ir_ctx *ctx,
				       const struct zmesh_mod_host_api *host,
				       const struct pollfd *pfds, size_t n);

/* Serialize loaded modules & profiles into JSON (for IPC/CLI/LuCI) */
size_t      zmeshd_ir_dump_json(const struct zmeshd_ir_ctx *ctx, char *out, size_t out_sz);

/* Conditional builtin module descriptors (declared only when enabled) */
const struct zmesh_mod_desc *zmesh_mod_easymesh_desc(void);
const struct zmesh_mod_desc *zmesh_mod_tplink_tpds_desc(void);
const struct zmesh_mod_desc *zmesh_mod_zte_oem_desc(void);
const struct zmesh_mod_desc *zmesh_mod_zml2_desc(void);
const struct zmesh_mod_desc *zmesh_mod_zmesh_ext_desc(void);
const struct zmesh_mod_desc *zmesh_mod_owrt_ubus_desc(void);
const struct zmesh_mod_desc *zmesh_mod_aimesh_desc(void);

#ifdef __cplusplus
}
#endif

#endif /* ZMESHD_IR_H */
