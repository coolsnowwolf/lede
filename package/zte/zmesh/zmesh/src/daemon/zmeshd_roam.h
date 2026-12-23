/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmeshd_roam.h — Cross-Platform Roaming Telemetry, Q4 EWMA, 256-Slot STA LRU
 *                 & Multi-Factor Arbitrator Engine (M3 + M4 + M5)
 *
 * Strict invariants:
 *  - Zero floating-point arithmetic (pure Q4 fixed-point EWMA: 1 dBm = 16 units)
 *  - Zero stack frames > 1536 B on AArch64 GCC 14.3.0 -Os
 *  - Rejects RCPI >= 220 / 0xFF and RSSI 0 / > -10 / <= -105 as ZMESH_RSSI_INVALID (-127)
 *  - Protects 2.4G-only IoT devices, wired clients, Wi-Fi 7 MLO STAs, and <8s post-roam grace
 */
#ifndef ZMESHD_ROAM_H
#define ZMESHD_ROAM_H

#include "zmesh_1905.h"
#include "zmesh_ir.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ZMESH_STA_CACHE_SLOTS        256U
#define ZMESH_ROAM_POLL_FAST_MS      1000ULL
#define ZMESH_ROAM_POLL_STEADY_MS    2000ULL
#define ZMESH_ROAM_ASSOC_GRACE_MS    8000ULL
#define ZMESH_ROAM_MLO_WINDOW_MS     4500ULL
#define ZMESH_ROAM_ACCEPT_LOCK_MS    10000ULL
#define ZMESH_ROAM_INFLIGHT_WAIT_MS  12000ULL
#define ZMESH_ROAM_HARD_DWELL_MS     6000ULL
#define ZMESH_ROAM_BACKOFF_1_MS      45000ULL
#define ZMESH_ROAM_BACKOFF_2_MS      120000ULL
#define ZMESH_ROAM_BACKOFF_3_MS      1800000ULL
#define ZMESH_ROAM_ADJ_SLOTS         (ZMESH_MAX_NODES + 1U) /* slot 0 = controller, 1..16 = nodes */
#define ZMESH_ROAM_TRACE_RING_SZ     16U
#define ZMESH_ROAM_MAX_CAND_POOL     64U
#define ZMESH_ROAM_MAX_PLANS_TICK    2U

/* Learned STA capability bitmask */
#define ZMESH_STA_CAP_DUAL_BAND      (1U << 0) /* Ever associated on 5G/6G */
#define ZMESH_STA_CAP_BTM            (1U << 1) /* 802.11v BSS Transition capable */
#define ZMESH_STA_CAP_RRM            (1U << 2) /* 802.11k RRM capable */

struct zmesh_sta_track_entry {
	bool     used;
	uint8_t  mac[6];
	uint8_t  owner_al[6];
	uint8_t  bssid[6];
	uint8_t  band;            /* 0=2.4G, 1=5G, 2=6G */
	bool     is_wired;
	bool     is_mlo_active;   /* Concurrent multi-band on same node (Wi-Fi 7 MLO) */
	uint8_t  cap_flags;       /* ZMESH_STA_CAP_* */
	bool     has_rssi;
	int16_t  rssi_q4;         /* Smoothed RSSI * 16 (zero float) */
	int8_t   last_norm_dbm;
	uint8_t  consecutive_weak_samples;
	uint16_t tx_mbps;
	uint16_t rx_mbps;

	uint8_t  band_bssid_on_owner[3][6];
	uint64_t band_seen_ms_on_owner[3];

	uint64_t assoc_since_ms;
	uint64_t last_seen_ms;

	/* M4: Two-phase Soft->Hard BTM & 45s->120s->1800s exponential backoff state */
	uint64_t cooldown_until_ms;
	uint8_t  reject_streak;
	uint64_t critical_low_since_ms;
	bool     btm_inflight;
	bool     btm_was_hard;
	uint64_t btm_sent_ms;
	uint8_t  btm_target_bssid[6];
};

struct zmesh_node_tel_sched {
	bool     policy_pushed;
	bool     edge_fast_mode;
	uint64_t last_policy_ms;
	uint64_t last_poll_ms;
};

struct zmesh_roam_trace_item {
	uint64_t ts_ms;
	uint8_t  sta_mac[6];
	uint8_t  src_al[6];
	uint8_t  dst_al[6];
	uint8_t  src_bssid[6];
	uint8_t  dst_bssid[6];
	int8_t   rssi_dbm;
	char     action[20]; /* "reactive_roam", "soft_btm", "hard_btm", "btm_accept", "btm_reject" */
};

struct zmesh_roam_cand_bss {
	uint8_t               slot;            /* 0 = controller local_hapd, 1..16 = nodes[0..15] */
	uint8_t               owner_al[6];
	uint8_t               bssid[6];
	char                  ssid[33];
	char                  proto_id[20];
	uint8_t               band;            /* 0=2.4G, 1=5G, 2=6G */
	uint8_t               channel;
	uint16_t              bw_mhz;
	uint8_t               op_class;
	uint8_t               chan_util_pct;   /* 0..100 */
	zmesh_backhaul_tier_t backhaul;
	uint8_t               hops;
	bool                  is_he;
	bool                  has_11r;
	int8_t                est_sta_rssi_dbm;/* ZMESH_RSSI_INVALID if unmeasured */
};

struct zmesh_roam_steer_plan {
	uint8_t                  src_slot;
	uint8_t                  dst_slot;
	uint8_t                  src_owner_al[6];
	uint8_t                  dst_owner_al[6];
	uint8_t                  src_band;
	int8_t                   cur_rssi_dbm;
	int16_t                  score_cur;
	int16_t                  score_best;
	bool                     is_intra_band_up;
	struct zmesh_roam_req_ir req;
};

struct zmeshd_roam_engine {
	struct zmesh_sta_track_entry sta_cache[ZMESH_STA_CACHE_SLOTS];
	struct zmesh_node_tel_sched  node_sched[ZMESH_MAX_NODES];
	int8_t                       adj_roam_weight[ZMESH_ROAM_ADJ_SLOTS][ZMESH_ROAM_ADJ_SLOTS];

	/* Off-stack scratch pools keeping all AArch64 stack frames < 700 B */
	struct zmesh_roam_cand_bss   cand_pool[ZMESH_ROAM_MAX_CAND_POOL];
	struct zmesh_roam_steer_plan plan_scratch[ZMESH_ROAM_MAX_PLANS_TICK];

	/* Per-500ms token bucket (max 2 global, max 1 per source slot) */
	uint64_t                     bucket_window_ms;
	uint8_t                      bucket_global_used;
	uint8_t                      bucket_slot_used[ZMESH_ROAM_ADJ_SLOTS];

	/* Observability counters & 16-event circular trace */
	uint64_t                     soft_btm_sent;
	uint64_t                     hard_btm_sent;
	uint64_t                     btm_accepted;
	uint64_t                     btm_rejected;
	uint64_t                     telemetry_queries_sent;
	uint64_t                     invalid_rssi_dropped;
	uint64_t                     unknown_bssid_dropped;
	struct zmesh_roam_trace_item recent_events[ZMESH_ROAM_TRACE_RING_SZ];
	uint8_t                      trace_head;
	uint8_t                      trace_count;
};

void zmeshd_roam_init(struct zmeshd_roam_engine *eng);

struct zmesh_sta_track_entry *
zmeshd_roam_find_sta(struct zmeshd_roam_engine *eng, const uint8_t sta_mac[6]);

const struct zmesh_sta_track_entry *
zmeshd_roam_find_sta_const(const struct zmeshd_roam_engine *eng, const uint8_t sta_mac[6]);

/*
 * Feed a STA observation from any of the 7 protocols into the 256-slot LRU & Q4 EWMA engine.
 * Applies node rssi_offset_db, rejects invalid RSSI (-127 / 0 / > -10 / <= -105),
 * updates Q4 EWMA, consecutive_weak_samples, dual-band capability, PS doze threshold,
 * and Wi-Fi 7 MLO concurrent multi-band detection.
 */
struct zmesh_sta_track_entry *
zmeshd_roam_observe_sta(struct zmeshd_roam_engine *eng,
			const uint8_t owner_al[6],
			int8_t node_rssi_offset_db,
			const struct zmesh_client_ir *cli,
			int8_t weak_thr_2g_dbm,
			int8_t weak_thr_5g_dbm,
			uint64_t now_ms);

/* Notify engine when a STA explicitly leaves a BSSID (clears stale MLO link state) */
void zmeshd_roam_notify_sta_left(struct zmeshd_roam_engine *eng,
				 const uint8_t owner_al[6],
				 const uint8_t sta_mac[6],
				 const uint8_t left_bssid[6]);

/* Record an observed natural/guided roam transition between two topology slots (0=ctrl, 1..16=nodes) */
void zmeshd_roam_record_transition(struct zmeshd_roam_engine *eng,
				   int src_slot, int dst_slot,
				   const uint8_t sta_mac[6],
				   const uint8_t src_al[6], const uint8_t src_bssid[6],
				   const uint8_t dst_al[6], const uint8_t dst_bssid[6],
				   uint64_t now_ms);

/* Return rounded smoothed RSSI in integer dBm, or ZMESH_RSSI_INVALID if unknown */
int8_t zmeshd_roam_smoothed_dbm(const struct zmesh_sta_track_entry *e);

/* Effective weak-signal threshold for a STA (incorporating +3 dB PS doze compensation) */
int8_t zmeshd_roam_effective_weak_thr(const struct zmesh_sta_track_entry *e,
				      int8_t thr_2g_dbm, int8_t thr_5g_dbm);

/* True iff STA is genuinely weak (smoothed <= thr AND consecutive_weak_samples >= 2 AND past 8s grace) */
bool zmeshd_roam_is_sta_weak_ready(const struct zmesh_sta_track_entry *e,
				   int8_t thr_2g_dbm, int8_t thr_5g_dbm,
				   uint64_t now_ms);

/* True iff a 2.4G STA is eligible for same-node 2.4G -> 5G upward band steering (M3-R3) */
bool zmeshd_roam_can_band_steer_up(const struct zmesh_sta_track_entry *e,
				   const char *node_proto_id,
				   uint64_t now_ms);

/* Compute adaptive telemetry poll interval (1500ms edge vs 9000ms steady, M3-T3) */
uint64_t zmeshd_roam_calc_node_poll_ms(struct zmeshd_roam_engine *eng,
				       size_t node_idx,
				       const uint8_t node_al[6],
				       int8_t thr_2g_dbm, int8_t thr_5g_dbm);

/* Record a circular trace event */
void zmeshd_roam_push_trace(struct zmeshd_roam_engine *eng,
			    uint64_t now_ms, const char *action,
			    const uint8_t sta_mac[6],
			    const uint8_t src_al[6], const uint8_t src_bssid[6],
			    const uint8_t dst_al[6], const uint8_t dst_bssid[6],
			    int8_t rssi_dbm);

/* M4: Record outgoing Soft/Hard BTM dispatch & arm 8s inflight watchdog */
void zmeshd_roam_mark_btm_sent(struct zmeshd_roam_engine *eng,
			       const uint8_t sta_mac[6],
			       const uint8_t src_al[6], const uint8_t src_bssid[6],
			       const uint8_t dst_al[6], const uint8_t dst_bssid[6],
			       bool is_hard, uint64_t now_ms);

/* M4: Handle 0x8015 BTM Report (TLV 0x9E) or local BSS-TM-RESP feedback */
void zmeshd_roam_on_btm_report(struct zmeshd_roam_engine *eng,
			       const uint8_t sta_mac[6],
			       uint8_t status_code,
			       const uint8_t opt_target_bssid[6],
			       uint64_t now_ms);

/* M4: Confirm inflight BTM as accepted when datapath FDB migration proves STA roamed */
void zmeshd_roam_on_datapath_roam(struct zmeshd_roam_engine *eng,
				  const uint8_t sta_mac[6],
				  uint64_t now_ms);

/* M4: Pure-integer multi-factor BSS score S_j (zero floating point, R-RM058) */
int16_t zmeshd_roam_score_bss(const struct zmeshd_roam_engine *eng,
			      const struct zmesh_sta_track_entry *sta,
			      uint8_t src_slot,
			      int8_t cur_rssi_dbm,
			      bool is_current_bss,
			      const struct zmesh_roam_cand_bss *cand);

/*
 * M4: Multi-factor anti-ping-pong arbitrator & per-500ms token bucket (max 2 global,
 * max 1 per source slot). Returns number of steering plans emitted [0..max_plans].
 */
size_t zmeshd_roam_arbitrate(struct zmeshd_roam_engine *eng,
			     const struct zmesh_roam_cand_bss *cands,
			     size_t cand_count,
			     bool roam_auto_steer,
			     bool band_steering,
			     int8_t thr_2g_dbm,
			     int8_t thr_5g_dbm,
			     int8_t hysteresis_db,
			     bool effective_11r,
			     uint64_t now_ms,
			     struct zmesh_roam_steer_plan *plans_out,
			     size_t max_plans);

#ifdef __cplusplus
}
#endif

#endif /* ZMESHD_ROAM_H */
