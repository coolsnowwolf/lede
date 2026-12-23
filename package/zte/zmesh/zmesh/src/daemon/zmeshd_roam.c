/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmeshd_roam.c — Cross-Platform Roaming Telemetry, Q4 EWMA & 256-Slot STA LRU Engine
 *
 * Strictly zero floating-point arithmetic, zero external libraries, stack-frame < 800 B.
 */
#include "zmeshd_roam.h"

#include <stdio.h>
#include <string.h>

#ifndef ZMESH_NOINLINE
#define ZMESH_NOINLINE __attribute__((noinline))
#endif

void zmeshd_roam_init(struct zmeshd_roam_engine *eng)
{
	if (!eng)
		return;
	memset(eng, 0, sizeof(*eng));
}

struct zmesh_sta_track_entry *
zmeshd_roam_find_sta(struct zmeshd_roam_engine *eng, const uint8_t sta_mac[6])
{
	size_t i;

	if (!eng || !sta_mac || zmesh_mac_is_zero(sta_mac))
		return NULL;
	for (i = 0U; i < ZMESH_STA_CACHE_SLOTS; ++i) {
		if (eng->sta_cache[i].used &&
		    memcmp(eng->sta_cache[i].mac, sta_mac, 6U) == 0)
			return &eng->sta_cache[i];
	}
	return NULL;
}

const struct zmesh_sta_track_entry *
zmeshd_roam_find_sta_const(const struct zmeshd_roam_engine *eng, const uint8_t sta_mac[6])
{
	size_t i;

	if (!eng || !sta_mac || zmesh_mac_is_zero(sta_mac))
		return NULL;
	for (i = 0U; i < ZMESH_STA_CACHE_SLOTS; ++i) {
		if (eng->sta_cache[i].used &&
		    memcmp(eng->sta_cache[i].mac, sta_mac, 6U) == 0)
			return &eng->sta_cache[i];
	}
	return NULL;
}

static struct zmesh_sta_track_entry *
find_or_alloc_sta_lru(struct zmeshd_roam_engine *eng, const uint8_t sta_mac[6], uint64_t now_ms)
{
	size_t i, free_i = ZMESH_STA_CACHE_SLOTS, oldest = 0U;
	struct zmesh_sta_track_entry *e;

	e = zmeshd_roam_find_sta(eng, sta_mac);
	if (e)
		return e;

	for (i = 0U; i < ZMESH_STA_CACHE_SLOTS; ++i) {
		if (!eng->sta_cache[i].used) {
			free_i = i;
			break;
		}
		if (eng->sta_cache[i].last_seen_ms < eng->sta_cache[oldest].last_seen_ms)
			oldest = i;
	}
	if (free_i == ZMESH_STA_CACHE_SLOTS)
		free_i = oldest;

	e = &eng->sta_cache[free_i];
	memset(e, 0, sizeof(*e));
	e->used = true;
	memcpy(e->mac, sta_mac, 6U);
	e->last_norm_dbm = ZMESH_RSSI_INVALID;
	e->assoc_since_ms = now_ms;
	e->last_seen_ms = now_ms;
	return e;
}

static uint8_t parse_band_idx(const char *band_s)
{
	if (!band_s || !band_s[0])
		return 1U;
	if (strstr(band_s, "6") != NULL)
		return 2U;
	if (strstr(band_s, "2") != NULL)
		return 0U;
	return 1U;
}

int8_t zmeshd_roam_smoothed_dbm(const struct zmesh_sta_track_entry *e)
{
	int q4;

	if (!e || !e->used || !e->has_rssi)
		return ZMESH_RSSI_INVALID;
	q4 = (int)e->rssi_q4;
	/* Round to nearest integer dBm (negative Q4 values) */
	if (q4 < 0)
		return (int8_t)((q4 - 8) / 16);
	return (int8_t)((q4 + 8) / 16);
}

int8_t zmeshd_roam_effective_weak_thr(const struct zmesh_sta_track_entry *e,
				      int8_t thr_2g_dbm, int8_t thr_5g_dbm)
{
	int thr;

	if (!e)
		return thr_5g_dbm;
	thr = (e->band == 0U) ? (int)thr_2g_dbm : (int)thr_5g_dbm;
	/*
	 * M3-T4: Low-throughput PS doze compensation (+3 dB margin):
	 * When an idle phone enters 802.11 Power-Save doze (1x1 low rate <= 6 Mbps
	 * while signal is not in critical <= -84 dBm cliff), lower the trigger floor
	 * by 3 dB (e.g. -72 -> -75 dBm) so sleeping phones aren't spuriously bounced.
	 */
	if (e->tx_mbps > 0U && e->tx_mbps <= 6U && e->rx_mbps <= 6U &&
	    e->has_rssi && zmeshd_roam_smoothed_dbm(e) > -84) {
		thr -= 3;
	}
	if (thr < -95)
		thr = -95;
	return (int8_t)thr;
}

struct zmesh_sta_track_entry *
zmeshd_roam_observe_sta(struct zmeshd_roam_engine *eng,
			const uint8_t owner_al[6],
			int8_t node_rssi_offset_db,
			const struct zmesh_client_ir *cli,
			int8_t weak_thr_2g_dbm,
			int8_t weak_thr_5g_dbm,
			uint64_t now_ms)
{
	struct zmesh_sta_track_entry *e;
	bool is_wired, owner_changed, bssid_changed;
	uint8_t band, active_bands = 0U, b;
	int8_t norm;

	if (!eng || !owner_al || !cli || zmesh_mac_is_zero(cli->mac))
		return NULL;

	e = find_or_alloc_sta_lru(eng, cli->mac, now_ms);
	e->last_seen_ms = now_ms;

	is_wired = ((cli->source_bit & ZMESH_CLI_SRC_OEM_WIRED) != 0U) ||
		   (strcmp(cli->conn_type, "wired") == 0);
	e->is_wired = is_wired;
	if (is_wired) {
		memcpy(e->owner_al, owner_al, 6U);
		memset(e->bssid, 0, 6U);
		e->is_mlo_active = false;
		e->consecutive_weak_samples = 0U;
		return e;
	}

	band = parse_band_idx(cli->band);
	if (cli->band[0] && band >= 1U)
		e->cap_flags |= ZMESH_STA_CAP_DUAL_BAND;
	if (cli->btm_capable)
		e->cap_flags |= ZMESH_STA_CAP_BTM;
	if (cli->rrm_capable)
		e->cap_flags |= ZMESH_STA_CAP_RRM;

	owner_changed = (!zmesh_mac_is_zero(e->owner_al) &&
			 memcmp(e->owner_al, owner_al, 6U) != 0);
	/* Prevent dying ghost STA on old AP from hijacking owner_al back during post-roam window */
	if (owner_changed && e->has_rssi && cli->signal_dbm != 0 &&
	    now_ms >= e->assoc_since_ms && (now_ms - e->assoc_since_ms) < 6000ULL) {
		int8_t cand_norm = zmesh_sanitize_rssi_dbm((int)cli->signal_dbm,
							   (int)node_rssi_offset_db);
		int8_t cur_sm = zmeshd_roam_smoothed_dbm(e);
		if (cand_norm != ZMESH_RSSI_INVALID && cur_sm != ZMESH_RSSI_INVALID &&
		    ((cand_norm <= -82 && cur_sm >= -75) || (int)cand_norm + 12 < (int)cur_sm)) {
			return e;
		}
	}
	if (owner_changed || zmesh_mac_is_zero(e->owner_al)) {
		memcpy(e->owner_al, owner_al, 6U);
		memset(e->band_bssid_on_owner, 0, sizeof(e->band_bssid_on_owner));
		memset(e->band_seen_ms_on_owner, 0, sizeof(e->band_seen_ms_on_owner));
		e->is_mlo_active = false;
		e->assoc_since_ms = now_ms;
		e->has_rssi = false;
		e->consecutive_weak_samples = 0U;
		e->critical_low_since_ms = 0ULL;
		if (e->btm_inflight) {
			e->btm_inflight = false;
			e->reject_streak = 0U;
			e->cooldown_until_ms = now_ms + ZMESH_ROAM_ACCEPT_LOCK_MS;
			eng->btm_accepted++;
		}
	}

	/*
	 * Track per-band activity on this owner node to detect Wi-Fi 7 MLO (R-RM103).
	 * A BSS of unknown band (Guest) is no second link.
	 */
	if (cli->band[0] && band < 3U && !zmesh_mac_is_zero(cli->bssid)) {
		memcpy(e->band_bssid_on_owner[band], cli->bssid, 6U);
		e->band_seen_ms_on_owner[band] = now_ms;
	}
	for (b = 0U; b < 3U; ++b) {
		if (!zmesh_mac_is_zero(e->band_bssid_on_owner[b]) &&
		    now_ms >= e->band_seen_ms_on_owner[b] &&
		    now_ms - e->band_seen_ms_on_owner[b] <= ZMESH_ROAM_MLO_WINDOW_MS) {
			active_bands++;
		}
	}
	e->is_mlo_active = (active_bands >= 2U);

	bssid_changed = (!zmesh_mac_is_zero(cli->bssid) &&
			 !zmesh_mac_is_zero(e->bssid) &&
			 memcmp(e->bssid, cli->bssid, 6U) != 0);
	if (!zmesh_mac_is_zero(cli->bssid)) {
		if (!e->is_mlo_active || band >= e->band || zmesh_mac_is_zero(e->bssid)) {
			memcpy(e->bssid, cli->bssid, 6U);
			e->band = band;
		}
		if (bssid_changed && !e->is_mlo_active) {
			e->assoc_since_ms = now_ms;
			e->has_rssi = false;
			e->consecutive_weak_samples = 0U;
			e->critical_low_since_ms = 0ULL;
			if (e->btm_inflight) {
				e->btm_inflight = false;
				e->reject_streak = 0U;
				e->cooldown_until_ms = now_ms + ZMESH_ROAM_ACCEPT_LOCK_MS;
				eng->btm_accepted++;
			}
		}
	} else {
		e->band = band;
	}

	if (cli->tx_mbps > 0U)
		e->tx_mbps = cli->tx_mbps;
	if (cli->rx_mbps > 0U)
		e->rx_mbps = cli->rx_mbps;

	/* Sanitize raw RSSI + node rssi_offset_db; zero-float Q4 EWMA (alpha = 3/8) */
	if (cli->signal_dbm != 0) {
		norm = zmesh_sanitize_rssi_dbm((int)cli->signal_dbm, (int)node_rssi_offset_db);
		if (norm == ZMESH_RSSI_INVALID) {
			eng->invalid_rssi_dropped++;
		} else {
			int16_t sample_q4 = (int16_t)((int)norm * 16);
			int8_t eff_thr;
			int8_t sm_dbm;

			e->last_norm_dbm = norm;
			eff_thr = zmeshd_roam_effective_weak_thr(e, weak_thr_2g_dbm, weak_thr_5g_dbm);
			if (!e->has_rssi) {
				e->rssi_q4 = sample_q4;
				e->has_rssi = true;
			} else if ((int)norm <= (int)eff_thr - 6 &&
				   (int)e->rssi_q4 - (int)sample_q4 >= 128) {
				/* Steep cliff plunge (>= 8 dB into <= thr - 6 dB): fast 7/8 tracking */
				int num = (int)e->rssi_q4 + 7 * (int)sample_q4;
				e->rssi_q4 = (int16_t)((num < 0) ? ((num - 4) / 8) : ((num + 4) / 8));
			} else if ((int)norm <= (int)eff_thr &&
				   (int)e->rssi_q4 - (int)sample_q4 >= 128) {
				/* Fast walk drop (>= 8 dB into weak zone): asymmetric 6/8 tracking */
				int num = 2 * (int)e->rssi_q4 + 6 * (int)sample_q4;
				e->rssi_q4 = (int16_t)((num < 0) ? ((num - 4) / 8) : ((num + 4) / 8));
			} else {
				/* Exact integer Q4 EWMA: (5 * prev + 3 * sample) / 8 */
				int num = 5 * (int)e->rssi_q4 + 3 * (int)sample_q4;
				e->rssi_q4 = (int16_t)((num < 0) ? ((num - 4) / 8) : ((num + 4) / 8));
			}

			if (norm <= eff_thr) {
				if (e->consecutive_weak_samples < 250U)
					e->consecutive_weak_samples++;
			} else {
				e->consecutive_weak_samples = 0U;
			}

			sm_dbm = zmeshd_roam_smoothed_dbm(e);
			/*
			 * M4-T2 / M4-R3: Signal recovery >= -62 dBm unlocks rejection exponential
			 * backoff immediately while preserving any 30s post-accept stability lock!
			 */
			if (e->reject_streak > 0U && sm_dbm >= -62) {
				e->reject_streak = 0U;
				if (!e->btm_inflight)
					e->cooldown_until_ms = 0ULL;
			}

			/* Track critical cliff (<= -84 dBm after Soft BTM reject, <= -86 dBm, or low rate) for Phase-2 Hard BTM */
			if (sm_dbm <= -84 &&
			    (e->reject_streak > 0U || sm_dbm <= -86 ||
			     ((e->tx_mbps > 0U || e->rx_mbps > 0U) &&
			      e->tx_mbps <= 24U && e->rx_mbps <= 24U))) {
				if (e->critical_low_since_ms == 0ULL)
					e->critical_low_since_ms = now_ms;
			} else {
				e->critical_low_since_ms = 0ULL;
			}
		}
	}

	return e;
}

void zmeshd_roam_notify_sta_left(struct zmeshd_roam_engine *eng,
				 const uint8_t owner_al[6],
				 const uint8_t sta_mac[6],
				 const uint8_t left_bssid[6])
{
	struct zmesh_sta_track_entry *e;
	uint8_t b, active_bands = 0U;

	e = zmeshd_roam_find_sta(eng, sta_mac);
	if (!e || (owner_al && memcmp(e->owner_al, owner_al, 6U) != 0))
		return;
	for (b = 0U; b < 3U; ++b) {
		if (zmesh_mac_is_zero(left_bssid) ||
		    memcmp(e->band_bssid_on_owner[b], left_bssid, 6U) == 0) {
			memset(e->band_bssid_on_owner[b], 0, 6U);
			e->band_seen_ms_on_owner[b] = 0ULL;
		} else if (!zmesh_mac_is_zero(e->band_bssid_on_owner[b])) {
			active_bands++;
		}
	}
	e->is_mlo_active = (active_bands >= 2U);
}

bool zmeshd_roam_is_sta_weak_ready(const struct zmesh_sta_track_entry *e,
				   int8_t thr_2g_dbm, int8_t thr_5g_dbm,
				   uint64_t now_ms)
{
	int8_t sm, thr;

	if (!e || !e->used || e->is_wired || !e->has_rssi)
		return false;
	if (now_ms >= e->assoc_since_ms &&
	    now_ms - e->assoc_since_ms < ZMESH_ROAM_ASSOC_GRACE_MS)
		return false;
	sm = zmeshd_roam_smoothed_dbm(e);
	thr = zmeshd_roam_effective_weak_thr(e, thr_2g_dbm, thr_5g_dbm);
	if (sm > thr)
		return false;
	if (e->consecutive_weak_samples >= 2U)
		return true;
	/* Fast-walk steep cliff (<= thr - 5 dB): trigger 5G Soft BTM on 1st weak sample */
	return (e->consecutive_weak_samples >= 1U && (int)sm <= (int)thr - 5);
}

bool zmeshd_roam_can_band_steer_up(const struct zmesh_sta_track_entry *e,
				   const char *node_proto_id,
				   uint64_t now_ms)
{
	if (!e || !e->used || e->is_wired || e->is_mlo_active)
		return false;
	if (e->band != 0U)
		return false;
	/* FG-ZRM-18 (M3-R3): NEVER band-steer 2.4G-only IoT devices that never proved 5G/6G! */
	if ((e->cap_flags & ZMESH_STA_CAP_DUAL_BAND) == 0U)
		return false;
	/* R-RM052: Skip same-node band-steering on platforms with native local bsd */
	if (node_proto_id &&
	    (strcmp(node_proto_id, "tplink_tpds") == 0 ||
	     strcmp(node_proto_id, "aimesh") == 0))
		return false;
	if (now_ms >= e->assoc_since_ms &&
	    now_ms - e->assoc_since_ms < ZMESH_ROAM_ASSOC_GRACE_MS)
		return false;
	if (e->cooldown_until_ms > now_ms)
		return false;
	/* Require strong 2.4G signal (>= -62 dBm) so 5G at same node won't be below cliff */
	return e->has_rssi && zmeshd_roam_smoothed_dbm(e) >= -62;
}

uint64_t zmeshd_roam_calc_node_poll_ms(struct zmeshd_roam_engine *eng,
				       size_t node_idx,
				       const uint8_t node_al[6],
				       int8_t thr_2g_dbm, int8_t thr_5g_dbm)
{
	size_t i;
	bool edge = false;

	if (!eng || !node_al)
		return ZMESH_ROAM_POLL_STEADY_MS;

	for (i = 0U; i < ZMESH_STA_CACHE_SLOTS; ++i) {
		const struct zmesh_sta_track_entry *e = &eng->sta_cache[i];
		int8_t sm, thr;
		if (!e->used || e->is_wired || !e->has_rssi)
			continue;
		if (memcmp(e->owner_al, node_al, 6U) != 0)
			continue;
		sm = zmeshd_roam_smoothed_dbm(e);
		thr = (e->band == 0U) ? thr_2g_dbm : thr_5g_dbm;
		/* R-RM046 / M3-T3: <= roam_rssi + 6 dB enters fast edge telemetry mode */
		if ((int)sm <= (int)thr + 6) {
			edge = true;
			break;
		}
	}
	if (node_idx < ZMESH_MAX_NODES)
		eng->node_sched[node_idx].edge_fast_mode = edge;
	return edge ? ZMESH_ROAM_POLL_FAST_MS : ZMESH_ROAM_POLL_STEADY_MS;
}

void zmeshd_roam_push_trace(struct zmeshd_roam_engine *eng,
			    uint64_t now_ms, const char *action,
			    const uint8_t sta_mac[6],
			    const uint8_t src_al[6], const uint8_t src_bssid[6],
			    const uint8_t dst_al[6], const uint8_t dst_bssid[6],
			    int8_t rssi_dbm)
{
	struct zmesh_roam_trace_item *it;

	if (!eng)
		return;
	it = &eng->recent_events[eng->trace_head];
	memset(it, 0, sizeof(*it));
	it->ts_ms = now_ms;
	if (sta_mac)
		memcpy(it->sta_mac, sta_mac, 6U);
	if (src_al)
		memcpy(it->src_al, src_al, 6U);
	if (dst_al)
		memcpy(it->dst_al, dst_al, 6U);
	if (src_bssid)
		memcpy(it->src_bssid, src_bssid, 6U);
	if (dst_bssid)
		memcpy(it->dst_bssid, dst_bssid, 6U);
	it->rssi_dbm = rssi_dbm;
	(void)snprintf(it->action, sizeof(it->action), "%.19s", action ? action : "roam");

	eng->trace_head = (uint8_t)((eng->trace_head + 1U) % ZMESH_ROAM_TRACE_RING_SZ);
	if (eng->trace_count < ZMESH_ROAM_TRACE_RING_SZ)
		eng->trace_count++;
}

void zmeshd_roam_record_transition(struct zmeshd_roam_engine *eng,
				   int src_slot, int dst_slot,
				   const uint8_t sta_mac[6],
				   const uint8_t src_al[6], const uint8_t src_bssid[6],
				   const uint8_t dst_al[6], const uint8_t dst_bssid[6],
				   uint64_t now_ms)
{
	const struct zmesh_sta_track_entry *e;
	int8_t rssi = ZMESH_RSSI_INVALID;

	if (!eng)
		return;
	if (src_slot >= 0 && src_slot < (int)ZMESH_ROAM_ADJ_SLOTS &&
	    dst_slot >= 0 && dst_slot < (int)ZMESH_ROAM_ADJ_SLOTS &&
	    src_slot != dst_slot) {
		/* M4-T1 / R-RM051: Learn physical spatial adjacency (+2 per roam, capped at +6 dB) */
		int w_fwd = (int)eng->adj_roam_weight[src_slot][dst_slot] + 2;
		int w_rev = (int)eng->adj_roam_weight[dst_slot][src_slot] + 2;
		eng->adj_roam_weight[src_slot][dst_slot] = (int8_t)(w_fwd > 6 ? 6 : w_fwd);
		eng->adj_roam_weight[dst_slot][src_slot] = (int8_t)(w_rev > 6 ? 6 : w_rev);
	}
	{
		struct zmesh_sta_track_entry *me = zmeshd_roam_find_sta(eng, sta_mac);
		if (me && me->btm_inflight) {
			me->btm_inflight = false;
			me->reject_streak = 0U;
			me->cooldown_until_ms = now_ms + ZMESH_ROAM_ACCEPT_LOCK_MS;
			eng->btm_accepted++;
		}
	}
	e = zmeshd_roam_find_sta_const(eng, sta_mac);
	if (e && e->has_rssi)
		rssi = zmeshd_roam_smoothed_dbm(e);
	zmeshd_roam_push_trace(eng, now_ms, "reactive_roam",
			       sta_mac, src_al, src_bssid, dst_al, dst_bssid, rssi);
}

static void roam_apply_reject_backoff(struct zmeshd_roam_engine *eng,
				      struct zmesh_sta_track_entry *e,
				      const uint8_t opt_target[6],
				      uint64_t now_ms)
{
	uint64_t wait_ms;

	e->btm_inflight = false;
	if (e->reject_streak < 10U)
		e->reject_streak++;
	if (e->reject_streak == 1U)
		wait_ms = ZMESH_ROAM_BACKOFF_1_MS; /* 45s */
	else if (e->reject_streak == 2U)
		wait_ms = ZMESH_ROAM_BACKOFF_2_MS; /* 120s */
	else
		wait_ms = ZMESH_ROAM_BACKOFF_3_MS; /* 1800s (30m) */
	e->cooldown_until_ms = now_ms + wait_ms;
	eng->btm_rejected++;
	zmeshd_roam_push_trace(eng, now_ms, "btm_reject",
			       e->mac, e->owner_al, e->bssid,
			       e->owner_al, opt_target ? opt_target : e->btm_target_bssid,
			       zmeshd_roam_smoothed_dbm(e));
}

void zmeshd_roam_mark_btm_sent(struct zmeshd_roam_engine *eng,
			       const uint8_t sta_mac[6],
			       const uint8_t src_al[6], const uint8_t src_bssid[6],
			       const uint8_t dst_al[6], const uint8_t dst_bssid[6],
			       bool is_hard, uint64_t now_ms)
{
	struct zmesh_sta_track_entry *e;
	int8_t rssi = ZMESH_RSSI_INVALID;

	if (!eng || !sta_mac)
		return;
	e = zmeshd_roam_find_sta(eng, sta_mac);
	if (e) {
		e->btm_inflight = true;
		e->btm_was_hard = is_hard;
		e->btm_sent_ms  = now_ms;
		if (dst_bssid)
			memcpy(e->btm_target_bssid, dst_bssid, 6U);
		if (e->has_rssi)
			rssi = zmeshd_roam_smoothed_dbm(e);
	}
	if (is_hard)
		eng->hard_btm_sent++;
	else
		eng->soft_btm_sent++;
	zmeshd_roam_push_trace(eng, now_ms, is_hard ? "hard_btm" : "soft_btm",
			       sta_mac, src_al, src_bssid, dst_al, dst_bssid, rssi);
}

void zmeshd_roam_on_btm_report(struct zmeshd_roam_engine *eng,
			       const uint8_t sta_mac[6],
			       uint8_t status_code,
			       const uint8_t opt_target_bssid[6],
			       uint64_t now_ms)
{
	struct zmesh_sta_track_entry *e;

	if (!eng || !sta_mac)
		return;
	e = zmeshd_roam_find_sta(eng, sta_mac);
	if (!e)
		return;

	if (status_code == 0U) {
		e->btm_inflight = false;
		e->reject_streak = 0U;
		e->cooldown_until_ms = now_ms + ZMESH_ROAM_ACCEPT_LOCK_MS;
		eng->btm_accepted++;
		zmeshd_roam_push_trace(eng, now_ms, "btm_accept",
				       sta_mac, e->owner_al, e->bssid,
				       e->owner_al,
				       (opt_target_bssid && !zmesh_mac_is_zero(opt_target_bssid)) ?
				       opt_target_bssid : e->btm_target_bssid,
				       zmeshd_roam_smoothed_dbm(e));
	} else {
		roam_apply_reject_backoff(eng, e, opt_target_bssid, now_ms);
	}
}

void zmeshd_roam_on_datapath_roam(struct zmeshd_roam_engine *eng,
				  const uint8_t sta_mac[6],
				  uint64_t now_ms)
{
	struct zmesh_sta_track_entry *e;

	if (!eng || !sta_mac)
		return;
	e = zmeshd_roam_find_sta(eng, sta_mac);
	if (!e || !e->btm_inflight)
		return;
	e->btm_inflight = false;
	e->reject_streak = 0U;
	e->cooldown_until_ms = now_ms + ZMESH_ROAM_ACCEPT_LOCK_MS;
	eng->btm_accepted++;
	zmeshd_roam_push_trace(eng, now_ms, "btm_accept",
			       sta_mac, e->owner_al, e->bssid,
			       e->owner_al, e->btm_target_bssid,
			       zmeshd_roam_smoothed_dbm(e));
}

int16_t zmeshd_roam_score_bss(const struct zmeshd_roam_engine *eng,
			      const struct zmesh_sta_track_entry *sta,
			      uint8_t src_slot,
			      int8_t cur_rssi_dbm,
			      bool is_current_bss,
			      const struct zmesh_roam_cand_bss *cand)
{
	int est_rssi, band_bonus, util_pen, bh_pen, adj_bonus = 0;

	if (!eng || !sta || !cand)
		return -1000;

	if (is_current_bss) {
		est_rssi = (int)cur_rssi_dbm;
	} else if (cand->est_sta_rssi_dbm != ZMESH_RSSI_INVALID) {
		est_rssi = (int)cand->est_sta_rssi_dbm;
	} else if (cand->slot == src_slot) {
		est_rssi = (int)cur_rssi_dbm - 6; /* Intra-node 2.4G -> 5G propagation delta */
	} else {
		est_rssi = -60; /* Cross-node baseline when no 11k Beacon Report available (R-RM058) */
	}

	band_bonus = (((sta->cap_flags & ZMESH_STA_CAP_DUAL_BAND) != 0U) && cand->band >= 1U) ? 6 : 0;
	util_pen   = (int)(cand->chan_util_pct / 5U);
	bh_pen     = (cand->backhaul == ZMESH_LINK_WIRED) ? 0 : ((cand->hops >= 2U) ? 10 : 5);

	if (!is_current_bss && cand->slot != src_slot &&
	    src_slot < ZMESH_ROAM_ADJ_SLOTS && cand->slot < ZMESH_ROAM_ADJ_SLOTS) {
		adj_bonus = (int)eng->adj_roam_weight[src_slot][cand->slot];
		if (adj_bonus < 0)
			adj_bonus = 0;
		else if (adj_bonus > 6)
			adj_bonus = 6;
	}

	return (int16_t)(est_rssi + band_bonus - util_pen - bh_pen + adj_bonus);
}

static const struct zmesh_roam_cand_bss *
find_current_cand_bss(const struct zmesh_roam_cand_bss *cands,
		      size_t cand_count,
		      const struct zmesh_sta_track_entry *e)
{
	size_t i;

	for (i = 0U; i < cand_count; ++i) {
		if (!zmesh_mac_is_zero(e->bssid) &&
		    memcmp(cands[i].bssid, e->bssid, 6U) == 0)
			return &cands[i];
	}
	for (i = 0U; i < cand_count; ++i) {
		if (memcmp(cands[i].owner_al, e->owner_al, 6U) == 0 &&
		    cands[i].band == e->band)
			return &cands[i];
	}
	return NULL;
}

ZMESH_NOINLINE
static bool evaluate_one_sta_plan(const struct zmeshd_roam_engine *eng,
				  const struct zmesh_sta_track_entry *e,
				  const struct zmesh_roam_cand_bss *cands,
				  size_t cand_count,
				  bool band_steering,
				  int8_t thr_2g_dbm,
				  int8_t thr_5g_dbm,
				  int8_t hysteresis_db,
				  bool effective_11r,
				  uint64_t now_ms,
				  struct zmesh_roam_steer_plan *plan_out)
{
	static const uint8_t prefs[3] = { 0xFFU, 0xC8U, 0x96U };
	const struct zmesh_roam_cand_bss *cur;
	int top_idx[ZMESH_MAX_BTM_CANDS] = { -1, -1, -1 };
	int16_t top_sc[ZMESH_MAX_BTM_CANDS] = { -1000, -1000, -1000 };
	int16_t s_cur;
	int8_t cur_rssi;
	bool has_remote_cand = false, is_cross, is_hard;
	size_t j;
	uint8_t k, out_cnt = 0U;

	cur = find_current_cand_bss(cands, cand_count, e);
	if (!cur || !cur->ssid[0] || cur->slot >= ZMESH_ROAM_ADJ_SLOTS)
		return false;
	if (eng->bucket_slot_used[cur->slot] >= 1U)
		return false;

	cur_rssi = zmeshd_roam_smoothed_dbm(e);
	if (cur_rssi == ZMESH_RSSI_INVALID)
		return false;
	s_cur = zmeshd_roam_score_bss(eng, e, cur->slot, cur_rssi, true, cur);

	for (j = 0U; j < cand_count; ++j) {
		const struct zmesh_roam_cand_bss *cj = &cands[j];
		int16_t sj;

		if (memcmp(cj->bssid, cur->bssid, 6U) == 0)
			continue;
		if (!zmesh_is_verified_unicast_bssid(cj->bssid))
			continue;
		if (strcmp(cj->ssid, cur->ssid) != 0)
			continue;
		/* FG-ZRM-18: Single-band 2.4G IoT must NEVER receive 5G/6G candidate */
		if (cj->band >= 1U && (e->cap_flags & ZMESH_STA_CAP_DUAL_BAND) == 0U)
			continue;
		if (cj->slot == cur->slot) {
			if (!band_steering || e->band != 0U || cj->band < 1U ||
			    cj->chan_util_pct >= 65U ||
			    !zmeshd_roam_can_band_steer_up(e, cur->proto_id, now_ms))
				continue;
		} else {
			has_remote_cand = true;
		}

		sj = zmeshd_roam_score_bss(eng, e, cur->slot, cur_rssi, false, cj);
		if (sj > top_sc[0]) {
			top_sc[2] = top_sc[1]; top_idx[2] = top_idx[1];
			top_sc[1] = top_sc[0]; top_idx[1] = top_idx[0];
			top_sc[0] = sj;        top_idx[0] = (int)j;
		} else if (sj > top_sc[1]) {
			top_sc[2] = top_sc[1]; top_idx[2] = top_idx[1];
			top_sc[1] = sj;        top_idx[1] = (int)j;
		} else if (sj > top_sc[2]) {
			top_sc[2] = sj;        top_idx[2] = (int)j;
		}
	}

	if (top_idx[0] < 0)
		return false;

	is_cross = (cands[top_idx[0]].slot != cur->slot);
	if (is_cross) {
		bool native_bsd = (strcmp(cur->proto_id, "tplink_tpds") == 0 ||
				   strcmp(cur->proto_id, "aimesh") == 0);
		int eff_hyst = (hysteresis_db > 0) ? (int)hysteresis_db : 8;
		if (native_bsd && eff_hyst < 10)
			eff_hyst = 10;
		if (!zmeshd_roam_is_sta_weak_ready(e, thr_2g_dbm, thr_5g_dbm, now_ms))
			return false;
		if (native_bsd && cur_rssi > -74)
			return false;
		if ((int)top_sc[0] - (int)s_cur < eff_hyst)
			return false;
	} else {
		if (top_sc[0] < s_cur)
			return false;
	}

	is_hard = is_cross && has_remote_cand && (cur_rssi <= -84) &&
		  (e->critical_low_since_ms != 0ULL) &&
		  (now_ms >= e->critical_low_since_ms + ZMESH_ROAM_HARD_DWELL_MS);

	memset(plan_out, 0, sizeof(*plan_out));
	plan_out->src_slot         = cur->slot;
	plan_out->dst_slot         = cands[top_idx[0]].slot;
	memcpy(plan_out->src_owner_al, cur->owner_al, 6U);
	memcpy(plan_out->dst_owner_al, cands[top_idx[0]].owner_al, 6U);
	plan_out->src_band         = cur->band;
	plan_out->cur_rssi_dbm     = cur_rssi;
	plan_out->score_cur        = s_cur;
	plan_out->score_best       = top_sc[0];
	plan_out->is_intra_band_up = !is_cross;

	memcpy(plan_out->req.sta_mac, e->mac, 6U);
	memcpy(plan_out->req.src_bssid, cur->bssid, 6U);
	memcpy(plan_out->req.dst_bssid, cands[top_idx[0]].bssid, 6U);
	plan_out->req.dst_channel    = cands[top_idx[0]].channel;
	plan_out->req.dst_op_class   = cands[top_idx[0]].op_class;
	plan_out->req.steer_flags    = is_hard ? ZMESH_STEER_F_HARD : ZMESH_STEER_F_SOFT;
	plan_out->req.disassoc_timer = is_hard ? 100U : 0U;

	for (k = 0U; k < ZMESH_MAX_BTM_CANDS; ++k) {
		const struct zmesh_roam_cand_bss *ck;
		bool md_11r;
		if (top_idx[k] < 0)
			break;
		if (k > 0U && top_sc[k] < s_cur && (top_sc[0] - top_sc[k]) > 6)
			continue;
		ck = &cands[top_idx[k]];
		md_11r = effective_11r && cur->has_11r && ck->has_11r;
		if (zmesh_build_11k_nr_body(ck->bssid, ck->band, ck->channel,
					    ck->bw_mhz ? ck->bw_mhz : 80U,
					    ck->is_he, md_11r, true, prefs[out_cnt],
					    NULL, 0U,
					    plan_out->req.cand_nr_hex[out_cnt],
					    sizeof(plan_out->req.cand_nr_hex[0])) == 16U) {
			out_cnt++;
		}
	}
	plan_out->req.cand_count = out_cnt;
	return true;
}

ZMESH_NOINLINE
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
			     size_t max_plans)
{
	size_t i, emitted = 0U;
	bool picked[ZMESH_STA_CACHE_SLOTS];

	if (!eng)
		return 0U;

	/* 1. Reap 8s BTM inflight timeouts into 45s->120s->30m exponential backoff */
	for (i = 0U; i < ZMESH_STA_CACHE_SLOTS; ++i) {
		struct zmesh_sta_track_entry *e = &eng->sta_cache[i];
		if (e->used && e->btm_inflight &&
		    now_ms >= e->btm_sent_ms + ZMESH_ROAM_INFLIGHT_WAIT_MS) {
			roam_apply_reject_backoff(eng, e, NULL, now_ms);
		}
	}

	/* 2. Soft kill-switch (M4-R4): roam_auto_steer=false disables active BTM only */
	if (!roam_auto_steer || !cands || cand_count < 2U || !plans_out || max_plans == 0U)
		return 0U;

	/* 3. Per-500ms token bucket reset (max 2 global, max 1 per source slot, R-RM071) */
	if (eng->bucket_window_ms == 0ULL || now_ms < eng->bucket_window_ms ||
	    now_ms >= eng->bucket_window_ms + 500ULL) {
		eng->bucket_window_ms = now_ms;
		eng->bucket_global_used = 0U;
		memset(eng->bucket_slot_used, 0, sizeof(eng->bucket_slot_used));
	}

	memset(picked, 0, sizeof(picked));
	while (emitted < max_plans && eng->bucket_global_used < ZMESH_ROAM_MAX_PLANS_TICK) {
		int best_sta = -1;
		int16_t weakest_q4 = 32767;

		for (i = 0U; i < ZMESH_STA_CACHE_SLOTS; ++i) {
			const struct zmesh_sta_track_entry *e = &eng->sta_cache[i];
			if (picked[i] || !e->used || e->is_wired || e->is_mlo_active ||
			    !e->has_rssi || e->btm_inflight)
				continue;
			if (now_ms < e->cooldown_until_ms)
				continue;
			if (now_ms >= e->assoc_since_ms &&
			    now_ms - e->assoc_since_ms < ZMESH_ROAM_ASSOC_GRACE_MS)
				continue;
			if (e->rssi_q4 < weakest_q4) {
				weakest_q4 = e->rssi_q4;
				best_sta = (int)i;
			}
		}
		if (best_sta < 0)
			break;
		picked[best_sta] = true;

		if (evaluate_one_sta_plan(eng, &eng->sta_cache[best_sta], cands, cand_count,
					  band_steering, thr_2g_dbm, thr_5g_dbm,
					  hysteresis_db, effective_11r, now_ms,
					  &plans_out[emitted])) {
			uint8_t sslot = plans_out[emitted].src_slot;
			eng->bucket_global_used++;
			if (sslot < ZMESH_ROAM_ADJ_SLOTS)
				eng->bucket_slot_used[sslot]++;
			emitted++;
		}
	}
	return emitted;
}
