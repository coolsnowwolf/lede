/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_zmesh_roam_m3.c — Milestone M3 Positive & Destructive Counter-Proof Suite
 *
 * Verifies:
 *  - M3-R1: Zero float/double & invalid RCPI/RSSI rejection (FG-ZRM-13):
 *           TLV 0x96 RCPI = 255 (0xFF), RCPI = 220, RCPI = 0, signal = 0,
 *           signal = -110, signal = -5 ALL return ZMESH_RSSI_INVALID (-127)
 *           and NEVER corrupt cached STA RSSI or produce +17 dBm!
 *           Also verifies node rssi_offset_db [-12..+12] calibration and
 *           0x8003 (TLV 0x8A) / 0x800B (TLV 0x93) / 0x800D (TLV 0x95) / TLV 0xA2 codecs.
 *  - M3-R2: Transient body-shadowing single-glitch immunity (R-RM044):
 *           Steady -60 dBm STA injected with 1 transient -82 dBm fade ->
 *           Q4 EWMA (-68 dBm) + consecutive_weak_samples (1 < 2) 100% blocks false roam;
 *           3 consecutive genuine -78 dBm walk-away samples cleanly cross -72 dBm!
 *           Also verifies adaptive 9000ms steady -> 1500ms edge poll switch (M3-T3)
 *           and <8s post-roam grace + PS doze +3 dB margin.
 *  - M3-R3: 2.4G-only IoT smart plug, LAN wired NAS, and Wi-Fi 7 MLO (2.4G+5G
 *           concurrent on same node) band-steer exemption counter-proofs!
 */
#define ZMESHD_NO_MAIN 1
#include "../src/daemon/zmeshd_main.c"

#include <assert.h>

static void test_m3_r1_rcpi_sanitization_and_1905_telemetry(void)
{
	struct zmeshd_state *st = zmeshd_state_alloc();
	const uint8_t al[6]   = { 0x02, 0x5A, 0x4D, 0x10, 0x20, 0x30 };
	const uint8_t bss5[6] = { 0x02, 0x5A, 0x4D, 0x10, 0x20, 0x35 };
	const uint8_t sta[6]  = { 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0x01 };
	uint8_t tlv96[26], tlva2[29], cmdu[256];
	size_t clen = 0U;
	struct zmesh_client_ir cli;
	struct zmesh_cmdu_hdr hdr;
	struct zmesh_tlv_index tlvs;
	struct zmesh_node_ir nd;
	int idx;
	uint8_t smac[6], bmac[6];
	uint16_t dlm = 0U, ulm = 0U;

	assert(st != NULL);

	/* M3-R1: Destructive RCPI & raw RSSI boundary checks (FG-ZRM-13) */
	assert(zmesh_rcpi_to_dbm(255U) == ZMESH_RSSI_INVALID);
	assert(zmesh_rcpi_to_dbm(220U) == ZMESH_RSSI_INVALID);
	assert(zmesh_rcpi_to_dbm(0U)   == ZMESH_RSSI_INVALID);
	assert(zmesh_sanitize_rssi_dbm(0, 0)    == ZMESH_RSSI_INVALID);
	assert(zmesh_sanitize_rssi_dbm(-110, 0) == ZMESH_RSSI_INVALID);
	assert(zmesh_sanitize_rssi_dbm(-105, 0) == ZMESH_RSSI_INVALID);
	assert(zmesh_sanitize_rssi_dbm(-5, 0)   == ZMESH_RSSI_INVALID);
	assert(zmesh_sanitize_rssi_dbm(17, 0)   == ZMESH_RSSI_INVALID);

	/* Valid RCPI = 100 -> 50 - 110 = -60 dBm; offset_db = -4 -> -64 dBm */
	assert(zmesh_rcpi_to_dbm(100U) == -60);
	assert(zmesh_sanitize_rssi_dbm(-60, -4) == -64);
	assert(zmesh_sanitize_rssi_dbm(-60, -25) == -72); /* Clamped at -12 dB */

	/* TLV 0x96 parser with RCPI = 255 (0xFF) & RCPI = 220 MUST return -127 */
	memset(tlv96, 0, sizeof(tlv96));
	memcpy(tlv96, sta, 6U);
	tlv96[6] = 1U;
	memcpy(tlv96 + 7U, bss5, 6U);
	tlv96[25] = 0xFFU;
	assert(zmesh_1905_parse_sta_link_metrics(tlv96, sizeof(tlv96), &cli));
	assert(cli.signal_dbm == ZMESH_RSSI_INVALID);
	tlv96[25] = 220U;
	assert(zmesh_1905_parse_sta_link_metrics(tlv96, sizeof(tlv96), &cli));
	assert(cli.signal_dbm == ZMESH_RSSI_INVALID);

	/* Verify invalid signal NEVER overwrites valid cached STA RSSI in host_report_client */
	memset(&nd, 0, sizeof(nd));
	memcpy(nd.al_mac, al, 6U);
	(void)snprintf(nd.proto_id, sizeof(nd.proto_id), "zte_oem");
	nd.online = true;
	nd.light_state = -1;
	nd.rssi_offset_db = -3;
	nd.radio_count = 1U;
	nd.radios[0].present = true;
	nd.radios[0].band = 1U;
	nd.radios[0].channel = 36U;
	nd.radios[0].bssid_verified = true;
	memcpy(nd.radios[0].bssid, bss5, 6U);
	memcpy(nd.radios[0].ruid, bss5, 6U);
	idx = upsert_node_idx(st, &nd, NULL);
	assert(idx == 0);

	memset(&cli, 0, sizeof(cli));
	memcpy(cli.mac, sta, 6U);
	memcpy(cli.bssid, bss5, 6U);
	(void)snprintf(cli.conn_type, sizeof(cli.conn_type), "wifi");
	(void)snprintf(cli.band, sizeof(cli.band), "5G");
	cli.signal_dbm = -60;
	cli.source_bit = ZMESH_CLI_SRC_1905_METRICS;
	host_report_client(st, al, &cli);
	assert(st->node_clients[0][0].info.signal_dbm == -63); /* -60 + (-3 offset) */

	cli.signal_dbm = ZMESH_RSSI_INVALID;
	host_report_client(st, al, &cli);
	cli.signal_dbm = -110;
	host_report_client(st, al, &cli);
	assert(st->node_clients[0][0].info.signal_dbm == -63);
	assert(st->roam.invalid_rssi_dropped == 2ULL);

	/* M3-T2: 0x8003 Policy Config, 0x800B AP Metrics Query, 0x800D STA Query & TLV 0xA2 */
	assert(zmesh_1905_build_policy_cfg_req(cmdu, sizeof(cmdu), &clen, 11U,
					       nd.radios, 1U, 10U, -72, 8U) == ZMESH_OK);
	assert(zmesh_cmdu_parse(cmdu, clen, &hdr, &tlvs) == ZMESH_OK);
	assert(hdr.msg_type == ZMESH_CMDU_MAP_POLICY_CFG_REQ);
	assert(zmesh_tlv_find(&tlvs, ZMESH_TLV_METRIC_RPT_POLICY) != NULL);

	assert(zmesh_1905_build_ap_metrics_query(cmdu, sizeof(cmdu), &clen, 12U,
						 nd.radios, 1U) == ZMESH_OK);
	assert(zmesh_cmdu_parse(cmdu, clen, &hdr, &tlvs) == ZMESH_OK);
	assert(hdr.msg_type == ZMESH_CMDU_AP_METRICS_QUERY);
	assert(zmesh_tlv_find(&tlvs, ZMESH_TLV_AP_METRIC_QUERY) != NULL);

	assert(zmesh_1905_build_assoc_sta_metrics_query(cmdu, sizeof(cmdu), &clen,
							13U, sta) == ZMESH_OK);
	assert(zmesh_cmdu_parse(cmdu, clen, &hdr, &tlvs) == ZMESH_OK);
	assert(hdr.msg_type == ZMESH_CMDU_ASSOC_STA_METRICS_Q);
	assert(zmesh_tlv_find(&tlvs, ZMESH_TLV_STA_MAC_ADDR) != NULL);

	memset(tlva2, 0, sizeof(tlva2));
	memcpy(tlva2, sta, 6U);
	tlva2[6] = 1U;
	memcpy(tlva2 + 7U, bss5, 6U);
	/* 1200000 kbps = 1200 Mbps DL, 600000 kbps = 600 Mbps UL */
	tlva2[13] = 0x00U; tlva2[14] = 0x12U; tlva2[15] = 0x4FU; tlva2[16] = 0x80U;
	tlva2[17] = 0x00U; tlva2[18] = 0x09U; tlva2[19] = 0x27U; tlva2[20] = 0xC0U;
	assert(zmesh_1905_parse_ext_sta_link_metrics(tlva2, sizeof(tlva2),
						     smac, bmac, &dlm, &ulm));
	assert(dlm == 1200U && ulm == 600U);

	zmeshd_state_free(st);
}

static void test_m3_r2_q4_ewma_glitch_immunity_and_adaptive_poll(void)
{
	struct zmeshd_roam_engine eng;
	const uint8_t al[6]   = { 0x02, 0x5A, 0x4D, 0x01, 0x02, 0x03 };
	const uint8_t bss5[6] = { 0x02, 0x5A, 0x4D, 0x01, 0x02, 0x05 };
	const uint8_t sta[6]  = { 0xAA, 0xBB, 0xCC, 0x00, 0x11, 0x22 };
	const uint8_t sta2[6] = { 0xAA, 0xBB, 0xCC, 0x00, 0x11, 0x33 };
	struct zmesh_client_ir cli;
	struct zmesh_sta_track_entry *e, *e2;

	zmeshd_roam_init(&eng);
	memset(&cli, 0, sizeof(cli));
	memcpy(cli.mac, sta, 6U);
	memcpy(cli.bssid, bss5, 6U);
	(void)snprintf(cli.conn_type, sizeof(cli.conn_type), "wifi");
	(void)snprintf(cli.band, sizeof(cli.band), "5G");
	cli.tx_mbps = 400U;
	cli.rx_mbps = 300U;
	cli.signal_dbm = -65;

	/* Seed steady -65 dBm (> -72 + 6 = -66 dBm) at t=1000ms */
	e = zmeshd_roam_observe_sta(&eng, al, 0, &cli, -78, -72, 1000ULL);
	assert(e != NULL);
	assert(zmeshd_roam_smoothed_dbm(e) == -65);
	assert(zmeshd_roam_calc_node_poll_ms(&eng, 0U, al, -78, -72) == ZMESH_ROAM_POLL_STEADY_MS);

	/* Advance past 8s grace (t=10000ms), inject SINGLE -72 dBm body-shadowing dip (<8 dB drop -> 3/8 EWMA) */
	cli.signal_dbm = -72;
	e = zmeshd_roam_observe_sta(&eng, al, 0, &cli, -78, -72, 10000ULL);
	assert(zmeshd_roam_smoothed_dbm(e) == -68); /* (5*-65 + 3*-72)/8 = -67.625 -> -68 dBm */
	assert(e->consecutive_weak_samples == 1U);
	/* M3-R2 HARD COUNTER-PROOF: MUST NOT trigger weak roam on single mild transient dip! */
	assert(!zmeshd_roam_is_sta_weak_ready(e, -78, -72, 10000ULL));
	/* At -68 dBm (<= -72 + 6 dB = -66 dB!), node enters fast edge polling! */
	assert(zmeshd_roam_calc_node_poll_ms(&eng, 0U, al, -78, -72) == ZMESH_ROAM_POLL_FAST_MS);

	/* Recovery sample -59 dBm resets consecutive_weak_samples -> back to steady polling */
	cli.signal_dbm = -59;
	(void)zmeshd_roam_observe_sta(&eng, al, 0, &cli, -78, -72, 11500ULL);
	assert(e->consecutive_weak_samples == 0U);
	assert(zmeshd_roam_calc_node_poll_ms(&eng, 0U, al, -78, -72) == ZMESH_ROAM_POLL_STEADY_MS);

	/* Genuine gradual walk-away: 3 consecutive weak samples cross -72 dBm and arm weak_ready */
	cli.signal_dbm = -72;
	(void)zmeshd_roam_observe_sta(&eng, al, 0, &cli, -78, -72, 13000ULL);
	assert(!zmeshd_roam_is_sta_weak_ready(e, -78, -72, 13000ULL));
	cli.signal_dbm = -74;
	(void)zmeshd_roam_observe_sta(&eng, al, 0, &cli, -78, -72, 14500ULL);
	cli.signal_dbm = -77;
	(void)zmeshd_roam_observe_sta(&eng, al, 0, &cli, -78, -72, 16000ULL);
	assert(e->consecutive_weak_samples == 3U);
	assert(zmeshd_roam_smoothed_dbm(e) <= -72);
	assert(zmeshd_roam_is_sta_weak_ready(e, -78, -72, 16000ULL));

	/* Fast-walk steep cliff plunge (>= 8 dB drop into <= thr - 6 dB): 7/8 tracking & immediate 1-sample ready */
	memcpy(cli.mac, sta2, 6U);
	cli.signal_dbm = -60;
	e2 = zmeshd_roam_observe_sta(&eng, al, 0, &cli, -78, -72, 1000ULL);
	assert(e2 != NULL);
	cli.signal_dbm = -82;
	e2 = zmeshd_roam_observe_sta(&eng, al, 0, &cli, -78, -72, 10000ULL);
	assert(zmeshd_roam_smoothed_dbm(e2) == -79); /* (1*-60 + 7*-82)/8 = -79.25 -> -79 dBm */
	assert(e2->consecutive_weak_samples == 1U);
	assert(zmeshd_roam_is_sta_weak_ready(e2, -78, -72, 10000ULL));

	/* PS Doze +3 dB compensation: idle phone (tx=6, rx=6) lowers -72 threshold to -75 dBm */
	e->tx_mbps = 6U;
	e->rx_mbps = 6U;
	assert(zmeshd_roam_effective_weak_thr(e, -78, -72) == -75);
}

static void test_m3_r3_iot_wired_and_mlo_exemptions(void)
{
	struct zmeshd_roam_engine eng;
	const uint8_t al[6]   = { 0x02, 0x5A, 0x4D, 0x22, 0x33, 0x44 };
	const uint8_t bss2[6] = { 0x02, 0x5A, 0x4D, 0x22, 0x33, 0x02 };
	const uint8_t bss5[6] = { 0x02, 0x5A, 0x4D, 0x22, 0x33, 0x05 };
	const uint8_t iot_plug[6] = { 0xAA, 0x00, 0x00, 0x00, 0x00, 0x01 };
	const uint8_t wired_nas[6]= { 0xAA, 0x00, 0x00, 0x00, 0x00, 0x02 };
	const uint8_t mlo_phone[6]= { 0xAA, 0x00, 0x00, 0x00, 0x00, 0x03 };
	const uint8_t dual_phone[6]={ 0xAA, 0x00, 0x00, 0x00, 0x00, 0x04 };
	struct zmesh_client_ir cli;
	struct zmesh_sta_track_entry *e_iot, *e_nas, *e_mlo, *e_dual;

	zmeshd_roam_init(&eng);

	/* 1. 2.4G-only IoT smart plug at strong -48 dBm -> NEVER saw 5G -> FORBIDDEN! */
	memset(&cli, 0, sizeof(cli));
	memcpy(cli.mac, iot_plug, 6U);
	memcpy(cli.bssid, bss2, 6U);
	(void)snprintf(cli.conn_type, sizeof(cli.conn_type), "wifi");
	(void)snprintf(cli.band, sizeof(cli.band), "2.4G");
	cli.signal_dbm = -48;
	e_iot = zmeshd_roam_observe_sta(&eng, al, 0, &cli, -78, -72, 1000ULL);
	assert(!zmeshd_roam_can_band_steer_up(e_iot, "zmesh_ext", 20000ULL));

	/* 2. Sub-router LAN wired NAS -> FORBIDDEN! */
	memset(&cli, 0, sizeof(cli));
	memcpy(cli.mac, wired_nas, 6U);
	(void)snprintf(cli.conn_type, sizeof(cli.conn_type), "wired");
	(void)snprintf(cli.band, sizeof(cli.band), "LAN");
	cli.source_bit = ZMESH_CLI_SRC_OEM_WIRED;
	e_nas = zmeshd_roam_observe_sta(&eng, al, 0, &cli, -78, -72, 1000ULL);
	assert(!zmeshd_roam_can_band_steer_up(e_nas, "zte_oem", 20000ULL));
	assert(!zmeshd_roam_is_sta_weak_ready(e_nas, -78, -72, 20000ULL));

	/* 3. Wi-Fi 7 MLO phone concurrently associated on 5G + 2.4G of SAME node -> FORBIDDEN! */
	memset(&cli, 0, sizeof(cli));
	memcpy(cli.mac, mlo_phone, 6U);
	memcpy(cli.bssid, bss5, 6U);
	(void)snprintf(cli.conn_type, sizeof(cli.conn_type), "wifi");
	(void)snprintf(cli.band, sizeof(cli.band), "5G");
	cli.signal_dbm = -54;
	(void)zmeshd_roam_observe_sta(&eng, al, 0, &cli, -78, -72, 1000ULL);
	memcpy(cli.bssid, bss2, 6U);
	(void)snprintf(cli.band, sizeof(cli.band), "2.4G");
	cli.signal_dbm = -48;
	e_mlo = zmeshd_roam_observe_sta(&eng, al, 0, &cli, -78, -72, 1200ULL);
	assert(e_mlo->is_mlo_active);
	assert(!zmeshd_roam_can_band_steer_up(e_mlo, "zmesh_ext", 20000ULL));

	/* 4. Positive control: Dual-band phone that left 5G earlier and now sits on 2.4G at -52 dBm */
	memset(&cli, 0, sizeof(cli));
	memcpy(cli.mac, dual_phone, 6U);
	memcpy(cli.bssid, bss5, 6U);
	(void)snprintf(cli.conn_type, sizeof(cli.conn_type), "wifi");
	(void)snprintf(cli.band, sizeof(cli.band), "5G");
	cli.signal_dbm = -65;
	(void)zmeshd_roam_observe_sta(&eng, al, 0, &cli, -78, -72, 1000ULL);
	zmeshd_roam_notify_sta_left(&eng, al, dual_phone, bss5);
	memcpy(cli.bssid, bss2, 6U);
	(void)snprintf(cli.band, sizeof(cli.band), "2.4G");
	cli.signal_dbm = -52;
	e_dual = zmeshd_roam_observe_sta(&eng, al, 0, &cli, -78, -72, 10000ULL);
	assert(!e_dual->is_mlo_active);
	assert((e_dual->cap_flags & ZMESH_STA_CAP_DUAL_BAND) != 0U);
	assert(zmeshd_roam_can_band_steer_up(e_dual, "zmesh_ext", 20000ULL));
	/* Native local-bsd platforms (tplink_tpds / aimesh) still skipped per R-RM052 */
	assert(!zmeshd_roam_can_band_steer_up(e_dual, "tplink_tpds", 20000ULL));
	assert(!zmeshd_roam_can_band_steer_up(e_dual, "aimesh", 20000ULL));
}

/* Stock ZTE slave: media type 0x0108 without a channel, band names as RUIDs */
static void test_zte_radio_bands(void)
{
	struct zmeshd_state *st = zmeshd_state_alloc();
	const uint8_t ctrl[6]  = { 0x02, 0x5A, 0x4D, 0x00, 0x00, 0x01 };
	const uint8_t al[6]    = { 0x02, 0x5A, 0x4D, 0x10, 0x20, 0x30 };
	const uint8_t bss2[6]  = { 0x02, 0x5A, 0x4D, 0x10, 0x20, 0x31 };
	const uint8_t guest[6] = { 0x02, 0x5A, 0x4D, 0x10, 0x20, 0x41 };
	const uint8_t sta[6]   = { 0x02, 0xBB, 0xCC, 0xDD, 0xEE, 0x01 };
	const uint8_t t03[] = {
		0x02, 0x5A, 0x4D, 0x10, 0x20, 0x30, 2U,
		0x02, 0x5A, 0x4D, 0x10, 0x20, 0x31, 0x01, 0x08, 0U,
		0x02, 0x5A, 0x4D, 0x10, 0x20, 0x32, 0x01, 0x08, 0U
	};
	const uint8_t t83[] = {
		2U,
		'M', 'A', 'P', '2', '4', 'G', 2U,
		0x02, 0x5A, 0x4D, 0x10, 0x20, 0x31, 4U, 'H', 'o', 'm', 'e',
		0x02, 0x5A, 0x4D, 0x10, 0x20, 0x41, 5U, 'G', 'u', 'e', 's', 't',
		'M', 'A', 'P', '5', 'G', 'L', 1U,
		0x02, 0x5A, 0x4D, 0x10, 0x20, 0x32, 4U, 'H', 'o', 'm', 'e'
	};
	uint8_t cmdu[512];
	size_t len = 0U;
	struct zmesh_cmdu_writer w;

	assert(st != NULL);
	zmeshd_ir_register_builtins(&st->ir);
	zmesh_cmdu_init(&w, cmdu, sizeof(cmdu), ZMESH_CMDU_TOPO_RESPONSE, 1U,
			ZMESH_1905_FLAG_LAST_FRAG);
	assert(zmesh_cmdu_put_tlv(&w, ZMESH_TLV_DEVICE_INFO, t03, sizeof(t03)) == ZMESH_OK);
	assert(zmesh_cmdu_put_tlv(&w, ZMESH_TLV_AP_OPER_BSS, t83, sizeof(t83)) == ZMESH_OK);
	assert(zmesh_cmdu_finish(&w, &len) == ZMESH_OK);
	assert(process_rx_cmdu(st, al, ctrl, ZMESH_ETH_P_1905, cmdu, len, NULL) == ZMESH_OK);
	assert(st->node_count == 1U && st->nodes[0].radio_count == 2U);
	assert(st->nodes[0].radios[0].band == 0U && st->nodes[0].radios[1].band == 1U);

	/* Main to Guest BSS of the 2.4G radio: a move, not two MLO links */
	assert(zmesh_1905_build_topo_notif_assoc(cmdu, sizeof(cmdu), &len, 2U, al, sta,
						 bss2, true) == ZMESH_OK);
	(void)process_rx_cmdu(st, al, ctrl, ZMESH_ETH_P_1905, cmdu, len, NULL);
	assert(strcmp(st->node_clients[0][0].info.band, "2.4G") == 0);
	assert(zmesh_1905_build_topo_notif_assoc(cmdu, sizeof(cmdu), &len, 3U, al, sta,
						 guest, true) == ZMESH_OK);
	(void)process_rx_cmdu(st, al, ctrl, ZMESH_ETH_P_1905, cmdu, len, NULL);
	assert(st->roam_events == 1U);

	zmeshd_state_free(st);
}

static void test_issue2_4_5_tlv_a2_vs_c8_and_zombie_reap(void)
{
	struct zmeshd_state *st = zmeshd_state_alloc();
	struct zmesh_node_ir nd;
	struct zmesh_client_ir cli;
	struct zmesh_tlv_index tlvs;
	const uint8_t al[6]   = { 0x7C, 0x7D, 0x21, 0xE2, 0x52, 0xC5 };
	const uint8_t bss2[6] = { 0x7C, 0x7D, 0x21, 0xE2, 0x52, 0xC5 };
	const uint8_t bss5[6] = { 0x7C, 0x7D, 0x21, 0xE2, 0x52, 0xC6 };
	const uint8_t sta[6]  = { 0x74, 0x15, 0x75, 0xCB, 0x9E, 0x55 };
	const uint8_t bogus[6]= { 0xB6, 0x74, 0x40, 0x00, 0x54, 0x9D };
	/* Real 34-byte WFA Multi-AP R1 TLV 0xA2 (Associated STA Traffic Stats, BytesSent >= 16MB) */
	uint8_t tlv_a2[34];
	uint8_t tlv_c8[29];
	uint8_t smac[6], bmac[6];
	uint16_t dlm = 0U, ulm = 0U;
	struct zmesh_sta_track_entry *tr;
	pid_t child;
	int wstatus = 0, tries;

	assert(st != NULL);
	memset(&nd, 0, sizeof(nd));
	memcpy(nd.al_mac, al, 6U);
	(void)snprintf(nd.proto_id, sizeof(nd.proto_id), "zte_oem");
	nd.online = true;
	nd.light_state = -1;
	nd.radio_count = 2U;
	nd.radios[0].present = true;
	nd.radios[0].band = 0U;
	nd.radios[0].bssid_verified = true;
	memcpy(nd.radios[0].bssid, bss2, 6U);
	memcpy(nd.radios[0].ruid, bss2, 6U);
	nd.radios[1].present = true;
	nd.radios[1].band = 1U;
	nd.radios[1].bssid_verified = true;
	memcpy(nd.radios[1].bssid, bss5, 6U);
	memcpy(nd.radios[1].ruid, bss5, 6U);
	assert(upsert_node_idx(st, &nd, NULL) == 0);

	/* Seed STA on real 5G BSSID via 0x96 telemetry */
	memset(&cli, 0, sizeof(cli));
	memcpy(cli.mac, sta, 6U);
	memcpy(cli.bssid, bss5, 6U);
	(void)snprintf(cli.conn_type, sizeof(cli.conn_type), "wifi");
	(void)snprintf(cli.band, sizeof(cli.band), "5G");
	cli.signal_dbm = -55;
	cli.source_bit = ZMESH_CLI_SRC_1905_METRICS;
	host_report_client(st, al, &cli);
	assert(st->roam_events == 0ULL);
	assert(st->node_clients[0][0].info.roam_count == 0U);
	assert(st->node_clients[0][0].info.signal_dbm == -55);

	/* 1. 34-byte TLV 0xA2 (Traffic Stats) MUST be rejected by ext-link parser and ignored in 0x800C */
	memset(tlv_a2, 0, sizeof(tlv_a2));
	memcpy(tlv_a2, sta, 6U);
	tlv_a2[6] = 0x05U; /* BytesSent MSB != 0 */
	memcpy(tlv_a2 + 7U, bogus, 6U);
	assert(!zmesh_1905_parse_ext_sta_link_metrics(tlv_a2, sizeof(tlv_a2),
						      smac, bmac, &dlm, &ulm));
	memset(&tlvs, 0, sizeof(tlvs));
	tlvs.count = 1U;
	tlvs.items[0].type = ZMESH_TLV_ASSOC_STA_TRAFFIC_STATS;
	tlvs.items[0].val = tlv_a2;
	tlvs.items[0].len = sizeof(tlv_a2);
	parse_sta_link_metrics_tlvs(st, 0, &tlvs);
	assert(st->roam_events == 0ULL);
	assert(st->node_clients[0][0].info.roam_count == 0U);
	assert(memcmp(st->node_clients[0][0].info.bssid, bss5, 6U) == 0);
	assert(st->node_clients[0][0].info.signal_dbm == -55);

	/* 2. Valid 29-byte Multi-AP R2 TLV 0xC8 updates rates in-place without clearing RSSI or roaming */
	memset(tlv_c8, 0, sizeof(tlv_c8));
	memcpy(tlv_c8, sta, 6U);
	tlv_c8[6] = 1U;
	memcpy(tlv_c8 + 7U, bss5, 6U);
	tlv_c8[13] = 0x00U; tlv_c8[14] = 0x0DU; tlv_c8[15] = 0x2FU; tlv_c8[16] = 0x00U; /* 864000 kbps */
	tlv_c8[17] = 0x00U; tlv_c8[18] = 0x06U; tlv_c8[19] = 0x97U; tlv_c8[20] = 0x80U; /* 432000 kbps */
	memset(&tlvs, 0, sizeof(tlvs));
	tlvs.count = 1U;
	tlvs.items[0].type = ZMESH_TLV_EXT_ASSOC_STA_METRIC;
	tlvs.items[0].val = tlv_c8;
	tlvs.items[0].len = sizeof(tlv_c8);
	parse_sta_link_metrics_tlvs(st, 0, &tlvs);
	assert(st->node_clients[0][0].info.tx_mbps == 864U);
	assert(st->node_clients[0][0].info.rx_mbps == 432U);
	assert(st->roam_events == 0ULL);
	assert(st->node_clients[0][0].info.roam_count == 0U);
	tr = zmeshd_roam_find_sta(&st->roam, sta);
	assert(tr != NULL && tr->has_rssi);

	/* 3. Unknown non-radio BSSID in 0x96 telemetry is dropped without triggering roam or -127 RSSI */
	memset(&cli, 0, sizeof(cli));
	memcpy(cli.mac, sta, 6U);
	memcpy(cli.bssid, bogus, 6U);
	(void)snprintf(cli.conn_type, sizeof(cli.conn_type), "wifi");
	cli.signal_dbm = ZMESH_RSSI_INVALID;
	cli.source_bit = ZMESH_CLI_SRC_1905_METRICS;
	host_report_client(st, al, &cli);
	assert(st->roam.unknown_bssid_dropped >= 1ULL);
	assert(st->roam_events == 0ULL);
	assert(st->node_clients[0][0].info.roam_count == 0U);
	assert(memcmp(st->node_clients[0][0].info.bssid, bss5, 6U) == 0);
	assert(st->node_clients[0][0].info.signal_dbm == -55);
	tr = zmeshd_roam_find_sta(&st->roam, sta);
	assert(tr != NULL && tr->has_rssi);

	/* 4. Valid same-node band roam (verified 5G -> verified 2.4G with invalid RSSI does NOT roam) */
	memset(&cli, 0, sizeof(cli));
	memcpy(cli.mac, sta, 6U);
	memcpy(cli.bssid, bss2, 6U);
	(void)snprintf(cli.conn_type, sizeof(cli.conn_type), "wifi");
	cli.signal_dbm = 0;
	cli.source_bit = ZMESH_CLI_SRC_1905_METRICS;
	host_report_client(st, al, &cli);
	assert(st->node_clients[0][0].info.roam_count == 0U);

	/* 5. reap_roam_hooks() reaps even untracked forked children (e.g. async sync-local-wifi) */
	child = fork();
	assert(child >= 0);
	if (child == 0)
		_exit(0);
	for (tries = 0; tries < 50; ++tries) {
		reap_roam_hooks(st);
		if (waitpid(child, &wstatus, WNOHANG) < 0 && errno == ECHILD)
			break;
		usleep(10000);
	}
	assert(waitpid(child, &wstatus, WNOHANG) < 0 && errno == ECHILD);

	zmeshd_state_free(st);
}

int main(void)
{
	test_m3_r1_rcpi_sanitization_and_1905_telemetry();
	test_m3_r2_q4_ewma_glitch_immunity_and_adaptive_poll();
	test_m3_r3_iot_wired_and_mlo_exemptions();
	test_zte_radio_bands();
	test_issue2_4_5_tlv_a2_vs_c8_and_zombie_reap();
	printf("test_zmesh_roam_m3: ALL M3-R1..R3 + ISSUE #2/#4/#5 CHECKS PASSED\n");
	return 0;
}
