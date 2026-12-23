/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmesh_mod_abi.h — Hybrid Module ABI for zmeshd-ir
 *
 * Supports:
 *  1. Compile-time builtin registration (zero overhead for small-flash targets)
 *  2. Runtime dlopen() loading of shared modules in /usr/lib/zmesh/modules (zmeshd only;
 *     zmesh-agent is always built with -DZMESH_STATIC_ONLY)
 *  3. Declarative JSON device profiles in /usr/share/zmesh/profiles
 */
#ifndef ZMESH_MOD_ABI_H
#define ZMESH_MOD_ABI_H

#include <poll.h>

#include "zmesh_ir.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * v2: struct zmesh_mod_host_api gained bridge_if, is_agent_role, the
 * split-band 5G/5GH credentials, is_controller, the fronthaul table
 * pointer and peer_admitted.
 * v3: struct zmesh_mod_host_api gained run_dir, conf_gen, mgmt_only,
 * fttr_master, mesh_enabled and drop_client; struct zmesh_proto_ops gained
 * ipc_call, fill_pollfds and on_pollfds.
 *
 * validate_desc() refuses modules of every other version: zmeshd reads the
 * v3 ops out of the module, and a v3 module reads the v3 host members.
 *
 * Layout rule: new members of zmesh_mod_host_api, zmesh_proto_ops and the
 * structs they point to are appended at the end, never inserted or
 * reordered, and every such change bumps this version. zmeshd_ir.c locks
 * the LP64 offsets.
 */
#define ZMESH_MOD_ABI_VERSION   3U
#define ZMESH_MOD_ENTRY_SYMBOL  "zmesh_mod_get_desc"

typedef enum {
	ZMESH_MOD_KIND_PROTOCOL = 1,
	ZMESH_MOD_KIND_EXT_HUB  = 2
} zmesh_mod_kind_t;

#define ZMESH_MOD_CAP_EASYMESH     (1U << 0)
#define ZMESH_MOD_CAP_OEM_VENDOR   (1U << 1)
#define ZMESH_MOD_CAP_ROAM_BTM     (1U << 2)
#define ZMESH_MOD_CAP_OTA          (1U << 3)
#define ZMESH_MOD_CAP_ZMESH_EXT    (1U << 4)
#define ZMESH_MOD_CAP_EXPERIMENTAL (1U << 5)
#define ZMESH_MOD_CAP_AGENTLESS_L3 (1U << 6)

struct zmesh_node_cred {
	char     host[128];     /* IPv4 address or "unix:/path/to/sock" */
	uint16_t port;          /* Default 80 for owrt_ubus, 7788 for aimesh */
	char     username[32];  /* Default "root" */
	char     password[65];  /* RPCD / admin password */
	bool     has_explicit;
};

struct zmesh_rx_frame {
	uint16_t                    ethertype;
	uint8_t                     src_mac[6];
	uint8_t                     dst_mac[6];
	uint8_t                     oui[3];
	bool                        has_oui;
	uint16_t                    msg_type;
	const uint8_t              *payload;
	size_t                      payload_len;
	const struct zmesh_tlv_index *tlvs;
};

struct zmesh_tx_frame {
	uint16_t ethertype;
	uint8_t  dst_mac[6];
	uint8_t  buf[1536];
	size_t   len;
};

/*
 * Local fronthaul as the controller hands it to agents, per radio band
 * (0 = 2.4G, 1 = 5G, 2 = 6G). bss[] is in the order of the WSC TLVs of the
 * M2 for that band, so bss[i] is what an agent knows as SSID index i.
 */
#define ZMESH_HOST_BANDS         3U
#define ZMESH_HOST_BSS_MAX       4U
#define ZMESH_HOST_ACL_MAX       256U

#define ZMESH_HOST_BSS_PRIMARY   0U
#define ZMESH_HOST_BSS_GUEST     1U
#define ZMESH_HOST_BSS_IOT       2U

#define ZMESH_HOST_ACL_OFF       0U
#define ZMESH_HOST_ACL_ALLOW     1U
#define ZMESH_HOST_ACL_DENY      2U

struct zmesh_host_bss {
	char     ssid[33];
	char     passphrase[65];
	uint8_t  akm_mask;       /* ZMESH_AKM_* */
	uint8_t  kind;           /* ZMESH_HOST_BSS_* */
	bool     hidden;
	uint8_t  acl_policy;     /* ZMESH_HOST_ACL_*, OFF while acl_cnt == 0 */
};

struct zmesh_host_band {
	uint8_t               bss_count;
	struct zmesh_host_bss bss[ZMESH_HOST_BSS_MAX];
};

struct zmesh_host_fronthaul {
	struct zmesh_host_band band[ZMESH_HOST_BANDS];
	bool     wifi5_compat;
	uint16_t beacon_int_ms;
	/*
	 * MAC ACL of the primary BSS. acl_cfg_cnt is the number of entries
	 * configured; acl_cnt (<= ZMESH_HOST_ACL_MAX) the number held here.
	 * acl_cfg_cnt > acl_cnt means the host already dropped entries.
	 */
	uint16_t acl_cnt;
	uint16_t acl_cfg_cnt;
	uint8_t  acl_macs[ZMESH_HOST_ACL_MAX][6];
};

/*
 * Vendor-agnostic host callback interface passed to stateful/encrypted protocol
 * modules. Allows modules to send L2/fragmented 1905 frames, update Canonical
 * Node IR, and report per-node clients without leaking daemon internals or
 * hardcoding vendor logic in zmeshd core.
 */
struct zmesh_mod_host_api {
	uint8_t  local_al_mac[6];
	char     ssid[33];
	char     passphrase[65];
	uint8_t  akm_mask;          /* bit0=WPA2-PSK, bit1=SAE/WPA3, bit2=OPEN */
	char     local_ip[46];
	uint64_t now_ms;
	bool     pairing_open;
	void    *host_ctx;

	int (*send_l2)(void *host_ctx, const uint8_t dst_mac[6], uint16_t ethertype,
		       const uint8_t *payload, size_t len);
	int (*send_cmdu_frag)(void *host_ctx, const uint8_t dst_mac[6],
			      uint16_t msg_type, uint16_t mid, uint8_t flags,
			      const uint8_t *tlv_buf, size_t tlv_len);
	struct zmesh_node_ir *(*find_or_add_node)(void *host_ctx, const uint8_t al_mac[6],
						  const char *proto_id);
	struct zmesh_node_ir *(*find_node)(void *host_ctx, const uint8_t al_mac[6]);
	void (*report_client)(void *host_ctx, const uint8_t node_al[6],
			      const struct zmesh_client_ir *cli);
	void (*prune_node_clients)(void *host_ctx, const uint8_t node_al[6],
				   uint8_t source_mask, uint64_t min_seen_ms);
	uint16_t (*next_mid)(void *host_ctx);
	bool (*get_node_cred)(void *host_ctx, const uint8_t al_mac[6],
			      const char *mgmt_ip, struct zmesh_node_cred *out);
	bool (*is_node_unbound)(void *host_ctx, const uint8_t al_mac[6]);

	char     bridge_if[32];
	bool     is_agent_role;
	bool     split_band;
	char     ssid_5g[33];
	char     passphrase_5g[65];
	uint8_t  akm_mask_5g;
	char     ssid_5gh[33];
	char     passphrase_5gh[65];
	uint8_t  akm_mask_5gh;

	/* OEM policy answers (zte_oem ACD) */
	bool                               is_controller;
	const struct zmesh_host_fronthaul *fronthaul;  /* NULL: ACD off (zte_acd=0) or mgmt_only */
	/*
	 * Whether the host would admit src_mac as an agent now (with the 1905
	 * WSC gate: pairing window, enrolled, or on a trusted port), for
	 * modules that answer OEM policy queries (ZTE ACD) or manage stock
	 * slaves (RoomPON). NULL: no gate, everyone.
	 */
	bool (*peer_admitted)(void *host_ctx, const uint8_t src_mac[6]);

	/*
	 * v3: daemon state for modules that keep their own config and state
	 * files (RoomPON). run_dir: zmeshd runtime directory
	 * (mode 0700). conf_gen: bumped on every config reload (SIGHUP), so a
	 * module rereads its own file only when it may have changed.
	 * mgmt_only: Mesh is off and zmeshd runs only for module management
	 * (no 1905 L2, no Wi-Fi). fttr_master: this unit is an FTTR master.
	 * mesh_enabled: the Mesh controller is on (false in mgmt_only).
	 */
	const char    *run_dir;
	uint32_t       conf_gen;
	bool           mgmt_only;
	bool           fttr_master;
	bool           mesh_enabled;
	/*
	 * v3: the station left the node: forget it there if one of source_mask
	 * reported it. No roam, nothing is sent.
	 */
	void (*drop_client)(void *host_ctx, const uint8_t node_al[6],
			    const uint8_t sta_mac[6], uint8_t source_mask);
};

/*
 * Fronthaul a module pushes to a node radio of band (0=2.4G, 1=5G, 2=6G;
 * 6G follows 5G). Any out pointer may be NULL.
 */
static inline void zmesh_host_band_cred(const struct zmesh_mod_host_api *host,
					uint8_t band, const char **ssid,
					const char **passphrase, uint8_t *akm_mask)
{
	bool hi = (host && host->split_band && band >= 1U &&
		   host->ssid_5g[0] != '\0');

	if (ssid)
		*ssid = !host ? "" : (hi ? host->ssid_5g : host->ssid);
	/* An empty 5G passphrase or zero 5G AKM takes the 2.4G one (as #386) */
	if (passphrase)
		*passphrase = !host ? "" :
			      ((hi && host->passphrase_5g[0]) ? host->passphrase_5g : host->passphrase);
	if (akm_mask)
		*akm_mask = !host ? 0U :
			    ((hi && host->akm_mask_5g != 0U) ? host->akm_mask_5g : host->akm_mask);
	/* An open 5G never inherits the 2.4G passphrase (as #386) */
	if (passphrase && hi &&
	    ((host->akm_mask_5g != 0U ? host->akm_mask_5g : host->akm_mask) & 0x04U) != 0U)
		*passphrase = "";
}

struct zmesh_proto_ops {
	/*
	 * Return match score [0..100]; 0 means this module does not handle the frame.
	 * Highest score wins in zmeshd-ir dispatch.
	 */
	int (*match_frame)(const struct zmesh_rx_frame *rx);

	/* Project wire frame into Canonical IR event (zero heap allocation). */
	zmesh_err_t (*decode_to_ir)(const struct zmesh_rx_frame *rx,
				    struct zmesh_ir_event *ev);

	/* Lower Canonical Intent-IR into vendor/standard wire frame. */
	zmesh_err_t (*lower_intent)(const struct zmesh_node_ir *target,
				    const struct zmesh_intent_ir *intent,
				    struct zmesh_tx_frame *tx_out);

	/* Lower 802.11v / OEM roaming steering request into wire frame. */
	zmesh_err_t (*lower_roam)(const struct zmesh_node_ir *target,
				  const struct zmesh_roam_req_ir *req,
				  struct zmesh_tx_frame *tx_out);

	/*
	 * Optional stateful/encrypted 1905 CMDU hook (invoked after fragment
	 * reassembly). Return >0 if fully handled, 0 to continue normal IR
	 * dispatch, or <0 on error.
	 */
	int (*on_rx_cmdu)(const struct zmesh_mod_host_api *host,
			  const uint8_t src_mac[6], uint16_t msg_type,
			  uint16_t mid, uint8_t flags,
			  const uint8_t *tlv_buf, size_t tlv_len);

	/* Optional periodic controller tick (~500ms) for telemetry polling & keepalives. */
	void (*on_tick)(const struct zmesh_mod_host_api *host,
			struct zmesh_node_ir *nodes, size_t node_count);

	/* Optional direct executor for canonical node/client actions. */
	zmesh_err_t (*exec_action)(const struct zmesh_mod_host_api *host,
				   struct zmesh_node_ir *target,
				   const struct zmesh_action_ir *act);

	/*
	 * v3, all optional. ipc_call: module RPC (zmesh.mod.call). req is
	 * the whole JSON-RPC request text; the module writes one JSON value
	 * (the "result") into resp, NUL-terminated, and returns its length,
	 * or a negative zmesh_err_t. It runs in the zmeshd loop: no blocking.
	 */
	int (*ipc_call)(const struct zmesh_mod_host_api *host, const char *req,
			size_t req_len, char *resp, size_t resp_sz);

	/*
	 * Module sockets in the zmeshd poll: fill_pollfds adds up to max
	 * entries and may lower *timeout_ms to its next timer; on_pollfds gets
	 * the same entries back after every poll (also when none were ready),
	 * so it runs its due timers there. Without them, a module pumps its
	 * sockets from on_tick.
	 */
	size_t (*fill_pollfds)(struct pollfd *pfds, size_t max, int *timeout_ms);
	void (*on_pollfds)(const struct zmesh_mod_host_api *host,
			   const struct pollfd *pfds, size_t n);
};

struct zmesh_mod_desc {
	uint32_t                     abi_version;
	uint32_t                     struct_size;
	zmesh_mod_kind_t             kind;
	const char                  *id;
	const char                  *name;
	const char                  *version;
	const char                  *vendor;
	uint16_t                     ethertype;    /* 0 if multi/UDP */
	uint8_t                      oui[3];
	bool                         has_oui;
	uint32_t                     caps;
	const struct zmesh_proto_ops *proto_ops;
};

typedef const struct zmesh_mod_desc *(*zmesh_mod_get_desc_fn)(void);

/* Declarative JSON device profile (new router models without C recompilation) */
struct zmesh_device_profile {
	char            id[48];
	char            vendor[32];
	char            model[48];
	zmesh_dialect_t dialect;
	char            bridge[16];
	char            preempt_stop[128];
	char            preempt_protect[128];
	char            quirks[128];
	char            source_path[160];
	int8_t          rssi_offset_db;
};

#ifdef __cplusplus
}
#endif

#endif /* ZMESH_MOD_ABI_H */
