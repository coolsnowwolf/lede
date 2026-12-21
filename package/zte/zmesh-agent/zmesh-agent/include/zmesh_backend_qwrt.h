/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmesh_backend_qwrt.h — Unified QWRT Multi-SoC Wi-Fi & Bridge Compatibility API
 *
 * Unifies QWRT Qualcomm (QSDK 12.x qcawificfg80211 / wifiX / athX / NSS-ECM),
 * QWRT MediaTek (mtwifi / mt_dbdc / l1profile.dat / raX / raxX / apcliX / PPE),
 * and Airoha AN7581 (an7581-bsp-eth + MT7916/7992) into one zero-dependency
 * compatibility layer ("qwrt", with seamless "qwrt-qcom" / "qwrt-mtk" aliases),
 * absorbing verified mechanisms from QWRT R26.12.20 QMesh.
 */
#ifndef ZMESH_BACKEND_QWRT_H
#define ZMESH_BACKEND_QWRT_H

#include "zmesh_agent.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ZMESH_QWRT_DEADMAN_DISABLE 0xFFFFU

typedef enum {
	ZMESH_QWRT_FAM_NONE  = 0,
	ZMESH_QWRT_FAM_QCOM  = 1, /* Qualcomm IPQ / QCN (qcawificfg80211) */
	ZMESH_QWRT_FAM_MTK   = 2, /* MediaTek Filogic / JEDI (mtwifi / mt_dbdc) */
	ZMESH_QWRT_FAM_MIXED = 3  /* Hybrid multi-vendor board */
} zmesh_qwrt_family_t;

struct zmesh_qwrt_board_info {
	char                distro_id[24];
	char                distro_rev[48];
	char                board_name[48];
	char                qca_board[32];
	char                wpad_varrun[48];
	char                wpa_global_ctrl[64];
	char                l1profile_path[48];
	char                lan_bridge[16];
	zmesh_qwrt_family_t family;
	bool                is_qwrt;
	bool                has_cfg80211tool;
	bool                has_cfg80211tool_mesh;
	bool                has_hostapd_cli;
	bool                has_wpa_cli;
	bool                has_wifitool;
	bool                has_wlanconfig;
	bool                has_iwpriv;
	bool                has_mwctl;
	bool                has_ecm;
	bool                has_nss_bridge_mgr;
	bool                has_hyfi_bridge;
	bool                has_mt_wifi;
	bool                has_mt7916_ap;
	bool                has_mtk_hnat;
	bool                has_an7581_eth;
	bool                has_qmesh;
	uint8_t             qcom_radio_count;
	uint8_t             mtk_radio_count;
	uint8_t             radio_count;
};

const struct zmesh_agent_backend_ops *zmesh_agent_backend_qwrt_ops(void);
const struct zmesh_agent_backend_ops *zmesh_agent_backend_qwrt_qcom_ops(void);

/* Configure sysroot ("" on real target; mock root path in host digital twin) */
void        zmesh_qwrt_set_sysroot(const char *sysroot);
void        zmesh_qwrt_set_work_dir(const char *work_dir);
void        zmesh_qwrt_set_options(bool dry_run, bool persist_uci,
				   uint16_t deadman_sec_override,
				   const char *lan_bridge);

/* Query detailed QWRT board, driver family & capability fingerprint */
zmesh_err_t zmesh_qwrt_inspect_board(struct zmesh_qwrt_board_info *out);
size_t      zmesh_qwrt_probe_json(char *out, size_t out_sz);
const char *zmesh_qwrt_last_journal(void);

/* Pure-integer QSDK 12.x `wlanconfig` & MTK `iwpriv/mwctl stainfo` STA parsers */
uint32_t    zmesh_qwrt_parse_rate_kbps(const char *token);
int8_t      zmesh_qwrt_calibrate_rssi(int raw_val, bool has_explicit_neg);
uint8_t     zmesh_qwrt_rssi_to_rcpi(int8_t rssi_dbm);
size_t      zmesh_qwrt_parse_wlanconfig_sta(const char *text,
					    const char *ifname,
					    const uint8_t bssid[6],
					    uint8_t band,
					    struct zmesh_sta_metric_ir *out,
					    size_t max_out);
size_t      zmesh_qwrt_parse_mtk_stainfo(const char *text,
					 const char *ifname,
					 const uint8_t bssid[6],
					 uint8_t band,
					 struct zmesh_sta_metric_ir *out,
					 size_t max_out);

/*
 * Cross-SoC zero-fork Linux bridge FDB (`brforward`) & 4-driver Ethernet
 * (`nss-dp`, `mtk_soc_eth`, `mt7530-mdio`, `an7581-bsp-eth`) backhaul truth
 * detector & PPE-safe wired/wireless loop reconciler (absorbed from QMesh).
 */
zmesh_backhaul_tier_t zmesh_qwrt_detect_backhaul(const uint8_t ctrl_mac[6],
						 char *uplink_if, size_t if_sz);
zmesh_err_t zmesh_qwrt_reconcile_backhaul_loop(const uint8_t ctrl_mac[6],
					       char *log_buf, size_t log_sz);

/* Unified 4-address wireless backhaul bSTA (QCA wds/4addr) & ApCli (MTK mwds) */
zmesh_err_t zmesh_qwrt_setup_bsta(const char *parent_wifi,
				  const char *bsta_ifname,
				  const char *ssid,
				  const char *passphrase,
				  uint8_t akm_mask,
				  char *log_buf, size_t log_sz);

/* Optional Beacon/ProbeResp Vendor IE helper (`wlanconfig <athX> vendorie`) */
zmesh_err_t zmesh_qwrt_set_vendor_ie(const char *ifname,
				     bool enable,
				     const char *oui_hex6,
				     const char *payload_hex,
				     char *log_buf, size_t log_sz);

/* Direct AF_UNIX SOCK_DGRAM hostapd control-socket exchange helper */
bool        zmesh_qwrt_hapd_exchange_fd(int fd, const char *cmd,
					char *reply_out, size_t reply_cap);

#ifdef __cplusplus
}
#endif

#endif /* ZMESH_BACKEND_QWRT_H */
