/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmeshd_local_hapd.h — Zero-libubus Native AF_UNIX hostapd Control Adapter
 *
 * Connects directly to /var/run/hostapd/<ifname> via non-blocking POSIX
 * AF_UNIX SOCK_DGRAM sockets (with injectable socketpair() twin support for
 * sandbox-safe ASan/UBSan tests, FG-ZRM-12, FG-ZRM-38, R-RM135):
 *  - Polls STATUS + STA-FIRST / STA-NEXT (BSSID, UTF-8 SSID, channel, bw, RSSI, 11v/11k caps)
 *  - Subscribes via ATTACH for real-time AP-STA-CONNECTED / DISCONNECTED / BSS-TM-RESP
 *  - Pushes 802.11k Neighbor Reports via SET_NEIGHBOR (hex SSID) + differential REMOVE_NEIGHBOR
 *  - Dispatches 802.11v Soft/Hard BSS_TM_REQ
 *  - Unlinks temporary client .sock files on close/reconnect (zero orphan leak)
 */
#ifndef ZMESHD_LOCAL_HAPD_H
#define ZMESHD_LOCAL_HAPD_H

#include "zmesh_1905.h"
#include "zmesh_ir.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ZMESHD_LOCAL_MAX_VAPS   ZMESH_MAX_RADIOS
#define ZMESHD_LOCAL_MAX_STAS   64U

typedef void (*zmeshd_hapd_sta_ev_fn)(const uint8_t sta_mac[6],
				      const uint8_t bssid[6],
				      const char *ifname,
				      bool connected,
				      void *ctx);

typedef void (*zmeshd_hapd_btm_resp_fn)(const uint8_t sta_mac[6],
					const uint8_t src_bssid[6],
					uint8_t status_code,
					const uint8_t target_bssid[6],
					void *ctx);

struct zmeshd_hapd_vap {
	bool     active;
	bool     attached;
	bool     is_twin;
	char     ifname[16];
	int      cmd_fd;
	int      ev_fd;
	char     cmd_sock_path[108];
	char     ev_sock_path[108];
	uint8_t  pushed_bssids[ZMESH_MAX_NR_ENTRIES][6];
	uint8_t  pushed_count;
	uint32_t last_nr_hash;
};

struct zmeshd_local_hapd {
	char                    ctrl_dir[96];    /* Default: /var/run/hostapd */
	char                    client_dir[96];  /* Default: /var/run/zmesh */
	struct zmeshd_hapd_vap  vaps[ZMESHD_LOCAL_MAX_VAPS];
	struct zmesh_radio_ir   radios[ZMESHD_LOCAL_MAX_VAPS];
	uint8_t                 radio_count;
	struct zmesh_client_ir  clients[ZMESHD_LOCAL_MAX_STAS];
	uint8_t                 client_count;
	uint64_t                last_scan_ms;
	uint64_t                last_poll_ms;

	/* Off-stack scratch buffers keep all AArch64 frames < 900 B */
	char                    cmd_buf[768];
	char                    rx_buf[2048];
	char                    sta_buf[2048];

	/* Counters */
	uint64_t                nr_set_calls;
	uint64_t                nr_remove_calls;
	uint64_t                btm_sent;
	uint64_t                reconnects;

	/* Event callbacks */
	zmeshd_hapd_sta_ev_fn   on_sta_ev;
	zmeshd_hapd_btm_resp_fn on_btm_resp;
	void                   *cb_ctx;
};

void zmeshd_local_hapd_init(struct zmeshd_local_hapd *lh,
			    const char *ctrl_dir,
			    const char *client_dir);
void zmeshd_local_hapd_close(struct zmeshd_local_hapd *lh);

/* Inject pre-connected AF_UNIX socketpair() fds for sandbox-safe unit tests (FG-ZRM-38) */
int  zmeshd_local_hapd_inject_twin_vap(struct zmeshd_local_hapd *lh,
				       const char *ifname,
				       int cmd_fd, int ev_fd,
				       const char *opt_cmd_sock_path,
				       const char *opt_ev_sock_path);

/* Discover / reconnect /var/run/hostapd/<ifname> sockets and poll STATUS + STAs */
void zmeshd_local_hapd_poll(struct zmeshd_local_hapd *lh, uint64_t now_ms);

/* Fill pollfd slots for ATTACH event fds (returns count added, up to max_slots) */
size_t zmeshd_local_hapd_fill_pfds(const struct zmeshd_local_hapd *lh,
				   int *fds_out, size_t max_slots);

/* Drain non-blocking ATTACH events (AP-STA-CONNECTED / DISCONNECTED / BSS-TM-RESP) */
void zmeshd_local_hapd_pump_events(struct zmeshd_local_hapd *lh);

/* Differential 802.11k Neighbor Report sync (REMOVE_NEIGHBOR stale + SET_NEIGHBOR hex SSID) */
zmesh_err_t zmeshd_local_hapd_sync_neighbors(struct zmeshd_local_hapd *lh,
					     uint8_t radio_idx,
					     const struct zmesh_nr_entry_ir *entries,
					     size_t count);

/* Send 802.11v BSS_TM_REQ to a locally associated STA */
zmesh_err_t zmeshd_local_hapd_send_btm(struct zmeshd_local_hapd *lh,
				       const struct zmesh_roam_req_ir *req);

/* Evict a ghost/roamed STA from local hostapd VAP(s) and local client cache */
zmesh_err_t zmeshd_local_hapd_del_client(struct zmeshd_local_hapd *lh,
					 const char *opt_ifname,
					 const uint8_t opt_bssid[6],
					 const uint8_t sta_mac[6]);

/* Encode raw SSID bytes as lowercase hex string (immune to spaces, quotes & UTF-8; FG-ZRM-22) */
void zmesh_ssid_to_hex(const char *ssid, char *hex_out, size_t hex_cap);

#ifdef __cplusplus
}
#endif

#endif /* ZMESHD_LOCAL_HAPD_H */
