/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_zmesh_controller.c — ASAN/UBSAN Verification Suite for zmeshd-ir,
 * IEEE 1905.1a / EasyMesh R2, WSC 2.0 M1-M2, OEM modules, ZMesh-Ext v1 & UDP.
 */
#include "zmesh_1905.h"
#include "zmeshd_ir.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void test_wsc_m1_m2_roundtrip(void)
{
	struct zmesh_wsc_session *enrollee = calloc(1U, sizeof(*enrollee));
	struct zmesh_wsc_session *registrar = calloc(1U, sizeof(*registrar));
	uint8_t cmdu_m1[1536], cmdu_m2[1536];
	size_t m1_len = 0U, m2_len = 0U;
	uint8_t al_mac[6] = { 0x02, 0xAA, 0xBB, 0xCC, 0xDD, 0x01 };
	uint8_t ruid[6]   = { 0x02, 0xAA, 0xBB, 0xCC, 0xDD, 0x02 };
	struct zmesh_cmdu_hdr hdr;
	struct zmesh_tlv_index tlvs;
	const struct zmesh_tlv_span *wsc;
	struct zmesh_intent_ir in_intent, out_intent;

	assert(enrollee && registrar);
	memset(&in_intent, 0, sizeof(in_intent));
	snprintf(in_intent.ssid, sizeof(in_intent.ssid), "ZMesh-Home-5G");
	snprintf(in_intent.passphrase, sizeof(in_intent.passphrase), "SuperSecretKey2026!");

	/* 1. Enrollee builds WSC M1 */
	assert(zmesh_wsc_build_m1_cmdu(enrollee, al_mac, ruid, 10U, NULL,
				       cmdu_m1, sizeof(cmdu_m1), &m1_len) == ZMESH_OK);
	assert(zmesh_cmdu_parse(cmdu_m1, m1_len, &hdr, &tlvs) == ZMESH_OK);
	assert(hdr.msg_type == ZMESH_CMDU_AP_AUTOCFG_WSC);
	wsc = zmesh_tlv_find(&tlvs, ZMESH_TLV_WSC);
	assert(wsc != NULL);

	/* 2. Registrar parses M1 & builds encrypted M2 */
	assert(zmesh_wsc_parse_m1_tlv(wsc->val, wsc->len, registrar) == ZMESH_OK);
	assert(zmesh_wsc_build_m2_cmdu(registrar, ruid, &in_intent, 10U, NULL,
				       cmdu_m2, sizeof(cmdu_m2), &m2_len) == ZMESH_OK);

	/* 3. Enrollee parses M2 & verifies Authenticator + KeyWrapAuth + Credentials */
	assert(zmesh_cmdu_parse(cmdu_m2, m2_len, &hdr, &tlvs) == ZMESH_OK);
	wsc = zmesh_tlv_find(&tlvs, ZMESH_TLV_WSC);
	assert(wsc != NULL);
	assert(zmesh_wsc_parse_m2_tlv(enrollee, wsc->val, wsc->len, &out_intent) == ZMESH_OK);
	assert(strcmp(out_intent.ssid, "ZMesh-Home-5G") == 0);
	assert(strcmp(out_intent.passphrase, "SuperSecretKey2026!") == 0);

	/* 4. Tamper test: flip 1 bit inside M2 WSC payload -> must reject with ZMESH_ERR_AUTH */
	cmdu_m2[ZMESH_1905_HDR_LEN + 9U + 15U] ^= 0x01U;
	assert(zmesh_cmdu_parse(cmdu_m2, m2_len, &hdr, &tlvs) == ZMESH_OK);
	wsc = zmesh_tlv_find(&tlvs, ZMESH_TLV_WSC);
	assert(wsc != NULL);
	assert(zmesh_wsc_parse_m2_tlv(enrollee, wsc->val, wsc->len, &out_intent) == ZMESH_ERR_AUTH);

	zmesh_wsc_session_clear(enrollee);
	zmesh_wsc_session_clear(registrar);
	free(enrollee);
	free(registrar);
	printf("[PASS] WSC 2.0 M1-M2 DH-1536 + AES-128-CBC + Authenticator + Tamper Reject\n");
}

static void test_zmesh_ext_hmac_and_udp(void)
{
	uint8_t cmdu[512], udp_pkt[600];
	size_t cmdu_len = 0U, udp_len = 0U, dec_len = 0U;
	struct zmesh_cmdu_writer w;
	struct zmesh_cmdu_hdr hdr;
	struct zmesh_tlv_index tlvs;
	struct zmesh_intent_ir intent, parsed_intent;
	const uint8_t psk[] = "zmesh-ext-shared-secret";
	const uint8_t nonce[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
	const uint8_t al[6] = { 0x02, 0x5A, 0x4D, 0x00, 0x00, 0x02 };
	uint8_t rx_al[6];
	const uint8_t *dec_cmdu = NULL;
	const uint8_t *p = NULL;
	size_t plen = 0U;
	uint32_t new_seq = 0U;

	memset(&intent, 0, sizeof(intent));
	intent.tx_id = 42U;
	intent.akm_mask = 0x06U;
	intent.channel_2g = 11U;
	intent.channel_5g = 149U;
	intent.roam_11k = true;
	intent.roam_11v = true;
	intent.roam_11r = true;
	snprintf(intent.ssid, sizeof(intent.ssid), "ZMesh-Ext-Net");
	snprintf(intent.passphrase, sizeof(intent.passphrase), "WPA3Passphrase!");

	zmesh_cmdu_init(&w, cmdu, sizeof(cmdu), ZMESH_CMDU_VENDOR_SPECIFIC, 77U,
			ZMESH_1905_FLAG_LAST_FRAG);
	assert(zmesh_ext_put_intent(&w, &intent, ZMESH_EXT_FLAG_ACK_REQ) == ZMESH_OK);
	assert(zmesh_ext_sign_cmdu(&w, psk, sizeof(psk) - 1U, 100U, nonce) == ZMESH_OK);
	assert(zmesh_cmdu_finish(&w, &cmdu_len) == ZMESH_OK);

	/* UDP fallback encap/decap roundtrip */
	assert(zmesh_udp_encap(al, ZMESH_EXT_FLAG_UDP_ENCAP, cmdu, cmdu_len,
			       udp_pkt, sizeof(udp_pkt), &udp_len) == ZMESH_OK);
	assert(zmesh_udp_decap(udp_pkt, udp_len, rx_al, NULL, &dec_cmdu, &dec_len) == ZMESH_OK);
	assert(memcmp(rx_al, al, 6U) == 0 && dec_len == cmdu_len);

	/* Verify HMAC & anti-replay */
	assert(zmesh_cmdu_parse(dec_cmdu, dec_len, &hdr, &tlvs) == ZMESH_OK);
	assert(zmesh_ext_verify_cmdu(dec_cmdu, dec_len, &tlvs, psk, sizeof(psk) - 1U,
				     99U, &new_seq) == ZMESH_OK);
	assert(new_seq == 100U);
	/* Replay must fail */
	assert(zmesh_ext_verify_cmdu(dec_cmdu, dec_len, &tlvs, psk, sizeof(psk) - 1U,
				     100U, &new_seq) == ZMESH_ERR_AUTH);

	p = zmesh_ext_find_sub(&tlvs, ZMESH_EXT_SUB_INTENT_DELTA, NULL, &plen);
	assert(p != NULL);
	assert(zmesh_ext_parse_intent(p, plen, &parsed_intent) == ZMESH_OK);
	assert(parsed_intent.tx_id == 42U && parsed_intent.roam_11r);
	assert(strcmp(parsed_intent.ssid, "ZMesh-Ext-Net") == 0);
	printf("[PASS] ZMesh-Ext v1 HMAC-SHA256 + Anti-Replay + UDP ZM19 Fallback\n");
}

static void test_translator_routing(const char *mod_dir, const char *prof_dir)
{
	struct zmeshd_ir_ctx ctx;
	struct zmesh_cmdu_writer w;
	struct zmesh_cmdu_hdr hdr;
	struct zmesh_tlv_index tlvs;
	struct zmesh_rx_frame rx;
	struct zmesh_ir_event ev;
	struct zmesh_tx_frame tx;
	struct zmesh_intent_ir intent;
	struct zmesh_roam_req_ir roam;
	uint8_t buf[512];
	size_t blen = 0U;
	char json_out[16384];
	const uint8_t tp_oui[3]  = { 0x00, 0x0A, 0xEB };
	const uint8_t zte_oui[3] = { 0x00, 0x19, 0xC6 };
	const uint8_t tp_body[4]  = { 0x6A, 0x00, 0x01, 0x00 };
	const uint8_t zte_body[4] = { 0x02, 0x00, 0x09, 0x40 };
	const uint8_t zml2_body[6] = { 'Z', 'M', 'L', '2', 0xF1, 0x00 };
	const uint8_t src[6] = { 0xAA, 0xBB, 0xCC, 0x11, 0x22, 0x33 };

	zmeshd_ir_init(&ctx);
	zmeshd_ir_register_builtins(&ctx);
	assert(ctx.module_count >= 2U);

#ifndef ZMESH_BUILTIN_MOD_ZMESH_EXT
	assert(!zmeshd_ir_has_capability(&ctx, ZMESH_MOD_CAP_ZMESH_EXT));
	printf("[PASS] Pruned build verified: zmesh_ext excluded cleanly\n");
#endif
#if !defined(ZMESH_BUILTIN_MOD_OWRT_UBUS) && !defined(ZMESH_BUILTIN_MOD_AIMESH)
	assert(!zmeshd_ir_has_capability(&ctx, ZMESH_MOD_CAP_AGENTLESS_L3));
	printf("[PASS] Pruned build verified: owrt_ubus & aimesh excluded cleanly\n");
#endif

	/* Dynamically load remaining .so / .dylib modules + JSON profiles */
	(void)zmeshd_ir_scan_module_dir(&ctx, mod_dir);
	assert(zmeshd_ir_scan_profile_dir(&ctx, prof_dir) >= 3);
	assert(zmeshd_ir_find_module(&ctx, "easymesh") != NULL);
	assert(zmeshd_ir_find_module(&ctx, "tplink_tpds") != NULL);
	assert(zmeshd_ir_find_module(&ctx, "zte_oem") != NULL);
	assert(zmeshd_ir_find_module(&ctx, "zml2") != NULL);
	assert(zmeshd_ir_find_module(&ctx, "zmesh_ext") != NULL);
	assert(zmeshd_ir_find_module(&ctx, "owrt_ubus") != NULL);
	assert(zmeshd_ir_find_module(&ctx, "aimesh") != NULL);
	assert(zmeshd_ir_has_capability(&ctx, ZMESH_MOD_CAP_AGENTLESS_L3));

	/* Verify BPF EtherType collector dynamically picks up both 0x893A and 0x88CC */
	{
		uint16_t etypes[16];
		size_t ecount = zmeshd_ir_collect_ethertypes(&ctx, etypes, 16U);
		size_t ei;
		bool has_1905 = false, has_lldp = false;

		for (ei = 0U; ei < ecount; ++ei) {
			if (etypes[ei] == ZMESH_ETH_P_1905)
				has_1905 = true;
			if (etypes[ei] == ZMESH_ETH_P_LLDP)
				has_lldp = true;
		}
		assert(has_1905 && has_lldp);
	}

	/* Route 0x88CC LLDP frames across builtin/dynamic module boundary */
	{
		const uint8_t ipv4[4] = { 192, 168, 1, 20 };
		const uint8_t asus_oui[3] = { 0xF8, 0x32, 0xE4 };

		assert(zmesh_lldp_build(buf, sizeof(buf), &blen, src, "eth0", 120U,
					"QWRT-AX1800", "QWRT 25.12.2 r26.12.20 @ QWRT",
					ipv4, asus_oui, 0x01U,
					(const uint8_t *)"RE", 2U) == ZMESH_OK);
		memset(&rx, 0, sizeof(rx));
		rx.ethertype = ZMESH_ETH_P_LLDP;
		memcpy(rx.src_mac, src, 6U);
		rx.payload = buf;
		rx.payload_len = blen;
		assert(zmeshd_ir_translate_rx(&ctx, &rx, &ev) == ZMESH_OK);
		assert(strcmp(ev.source_proto, "aimesh") == 0);

		assert(zmesh_lldp_build(buf, sizeof(buf), &blen, src, "eth0", 120U,
					"QWRT-AX1800", "QWRT 25.12.2 r26.12.05 @ QWRT",
					ipv4, NULL, 0U, NULL, 0U) == ZMESH_OK);
		rx.payload_len = blen;
		assert(zmeshd_ir_translate_rx(&ctx, &rx, &ev) == ZMESH_OK);
		assert(strcmp(ev.source_proto, "owrt_ubus") == 0);
	}

	/* Route TP-Link TPDS frame */
	zmesh_cmdu_init(&w, buf, sizeof(buf), ZMESH_CMDU_VENDOR_SPECIFIC, 1U, ZMESH_1905_FLAG_LAST_FRAG);
	assert(zmesh_cmdu_put_vendor_tlv(&w, tp_oui, tp_body, sizeof(tp_body)) == ZMESH_OK);
	assert(zmesh_cmdu_finish(&w, &blen) == ZMESH_OK);
	assert(zmesh_cmdu_parse(buf, blen, &hdr, &tlvs) == ZMESH_OK);
	memset(&rx, 0, sizeof(rx));
	rx.ethertype = ZMESH_ETH_P_1905;
	rx.msg_type = hdr.msg_type;
	rx.tlvs = &tlvs;
	memcpy(rx.src_mac, src, 6U);
	assert(zmeshd_ir_translate_rx(&ctx, &rx, &ev) == ZMESH_OK);
	assert(strcmp(ev.source_proto, "tplink_tpds") == 0);

	/* Route ZTE OEM frame */
	zmesh_cmdu_init(&w, buf, sizeof(buf), ZMESH_CMDU_VENDOR_SPECIFIC, 2U, ZMESH_1905_FLAG_LAST_FRAG);
	assert(zmesh_cmdu_put_vendor_tlv(&w, zte_oui, zte_body, sizeof(zte_body)) == ZMESH_OK);
	assert(zmesh_cmdu_finish(&w, &blen) == ZMESH_OK);
	assert(zmesh_cmdu_parse(buf, blen, &hdr, &tlvs) == ZMESH_OK);
	rx.tlvs = &tlvs;
	assert(zmeshd_ir_translate_rx(&ctx, &rx, &ev) == ZMESH_OK);
	assert(strcmp(ev.source_proto, "zte_oem") == 0);

	/* Route ZML2 frame (must outscore zte_oem even with OUI 00:19:C6!) */
	zmesh_cmdu_init(&w, buf, sizeof(buf), ZMESH_CMDU_VENDOR_SPECIFIC, 3U, ZMESH_1905_FLAG_LAST_FRAG);
	assert(zmesh_cmdu_put_vendor_tlv(&w, zte_oui, zml2_body, sizeof(zml2_body)) == ZMESH_OK);
	assert(zmesh_cmdu_finish(&w, &blen) == ZMESH_OK);
	assert(zmesh_cmdu_parse(buf, blen, &hdr, &tlvs) == ZMESH_OK);
	rx.tlvs = &tlvs;
	assert(zmeshd_ir_translate_rx(&ctx, &rx, &ev) == ZMESH_OK);
	assert(strcmp(ev.source_proto, "zml2") == 0);

	/* Route ZMesh-Ext v1 frame */
	{
		struct zmesh_ext_caps_msg caps;
		memset(&caps, 0, sizeof(caps));
		caps.caps_bitmap = ZMESH_EXT_CAP_EASYMESH_R2 | ZMESH_EXT_CAP_WSC_M1M2;
		snprintf(caps.backend_id, sizeof(caps.backend_id), "none");
		assert(zmesh_1905_build_discovery(buf, sizeof(buf), &blen, 5U, src, src, &caps) == ZMESH_OK);
		assert(zmesh_cmdu_parse(buf, blen, &hdr, &tlvs) == ZMESH_OK);
		rx.msg_type = hdr.msg_type;
		rx.tlvs = &tlvs;
		assert(zmeshd_ir_translate_rx(&ctx, &rx, &ev) == ZMESH_OK);
		assert(strcmp(ev.source_proto, "zmesh_ext") == 0);
	}

	/* Lower intent + roam */
	memset(&intent, 0, sizeof(intent));
	intent.tx_id = 7U;
	snprintf(intent.ssid, sizeof(intent.ssid), "ZMesh-Lab");
	intent.channel_5g = 36U;
	assert(zmeshd_ir_lower_intent(&ctx, &ev.node, &intent, &tx) == ZMESH_OK);
	assert(tx.len > ZMESH_1905_HDR_LEN);

	memset(&roam, 0, sizeof(roam));
	memcpy(roam.sta_mac, src, 6U);
	roam.dst_channel = 36U;
	roam.disassoc_timer = 100U;
	assert(zmeshd_ir_lower_roam(&ctx, &ev.node, &roam, &tx) == ZMESH_OK);
	assert(tx.len > ZMESH_1905_HDR_LEN);

	/* Verify JSON dump includes experimental flag */
	assert(zmeshd_ir_dump_json(&ctx, json_out, sizeof(json_out)) > 64U);
	assert(strstr(json_out, "\"experimental\":true") != NULL);

	zmeshd_ir_destroy(&ctx);
	printf("[PASS] zmeshd-ir hybrid routing + lowering across all 7 modules\n");
}

extern bool zmesh_1905_parse_sta_link_metrics(const uint8_t *val, size_t len,
					      struct zmesh_client_ir *out);

static int g_mock_rx_calls = 0;
static int g_mock_tick_calls = 0;
static int g_mock_action_calls = 0;

static int mock_on_rx_cmdu(const struct zmesh_mod_host_api *host,
			   const uint8_t src_mac[6], uint16_t msg_type,
			   uint16_t mid, uint8_t flags,
			   const uint8_t *tlv_buf, size_t tlv_len)
{
	(void)host; (void)src_mac; (void)mid; (void)flags; (void)tlv_buf; (void)tlv_len;
	if (msg_type == ZMESH_CMDU_VENDOR_SPECIFIC) {
		g_mock_rx_calls++;
		return 1;
	}
	return 0;
}

static void mock_on_tick(const struct zmesh_mod_host_api *host,
			 struct zmesh_node_ir *nodes, size_t node_count)
{
	(void)host; (void)nodes; (void)node_count;
	g_mock_tick_calls++;
}

static zmesh_err_t mock_exec_action(const struct zmesh_mod_host_api *host,
				    struct zmesh_node_ir *target,
				    const struct zmesh_action_ir *act)
{
	(void)host; (void)target;
	if (act->kind == ZMESH_ACT_LED_ON) {
		g_mock_action_calls++;
		return ZMESH_OK;
	}
	return ZMESH_ERR_UNSUPPORTED;
}

static int mock_match_frame(const struct zmesh_rx_frame *rx)
{
	(void)rx;
	return 0;
}

static zmesh_err_t mock_decode_to_ir(const struct zmesh_rx_frame *rx,
				     struct zmesh_ir_event *ev)
{
	(void)rx;
	(void)ev;
	return ZMESH_ERR_UNSUPPORTED;
}

static const struct zmesh_proto_ops g_mock_ops = {
	.match_frame = mock_match_frame,
	.decode_to_ir = mock_decode_to_ir,
	.on_rx_cmdu = mock_on_rx_cmdu,
	.on_tick = mock_on_tick,
	.exec_action = mock_exec_action,
};

static const struct zmesh_mod_desc g_mock_desc = {
	.abi_version = ZMESH_MOD_ABI_VERSION,
	.struct_size = sizeof(struct zmesh_mod_desc),
	.kind = ZMESH_MOD_KIND_PROTOCOL,
	.id = "mock_stateful",
	.name = "Mock Stateful Module",
	.version = "1.0",
	.vendor = "Generic",
	.proto_ops = &g_mock_ops,
};

static void test_stateful_dispatch_and_1905_tlvs(void)
{
	struct zmeshd_ir_ctx ctx;
	struct zmesh_mod_host_api host;
	struct zmesh_node_ir nd;
	struct zmesh_action_ir act;
	const uint8_t mac[6] = { 0x02, 0x10, 0x20, 0x30, 0x40, 0x50 };
	uint8_t buf[256];
	size_t blen = 0U;
	struct zmesh_cmdu_writer w;
	struct zmesh_cmdu_hdr hdr;
	struct zmesh_tlv_index tlvs;
	struct zmesh_client_ir cli;

	zmeshd_ir_init(&ctx);
	assert(zmeshd_ir_register_builtin(&ctx, &g_mock_desc) == ZMESH_OK);
	memset(&host, 0, sizeof(host));
	memset(&nd, 0, sizeof(nd));
	memcpy(nd.al_mac, mac, 6U);
	snprintf(nd.proto_id, sizeof(nd.proto_id), "mock_stateful");

	g_mock_rx_calls = 0;
	g_mock_tick_calls = 0;
	g_mock_action_calls = 0;
	assert(zmeshd_ir_dispatch_rx_cmdu(&ctx, &host, mac, ZMESH_CMDU_VENDOR_SPECIFIC,
					  1U, ZMESH_1905_FLAG_LAST_FRAG, NULL, 0U) == 1);
	assert(g_mock_rx_calls == 1);
	assert(zmeshd_ir_dispatch_rx_cmdu(&ctx, &host, mac, ZMESH_CMDU_TOPO_DISCOVERY,
					  2U, ZMESH_1905_FLAG_LAST_FRAG, NULL, 0U) == 0);
	zmeshd_ir_dispatch_tick(&ctx, &host, &nd, 1U);
	assert(g_mock_tick_calls == 1);

	memset(&act, 0, sizeof(act));
	act.kind = ZMESH_ACT_LED_ON;
	assert(zmeshd_ir_exec_action(&ctx, &host, &nd, &act) == ZMESH_OK);
	assert(g_mock_action_calls == 1);
	act.kind = ZMESH_ACT_REBOOT;
	assert(zmeshd_ir_exec_action(&ctx, &host, &nd, &act) == ZMESH_ERR_UNSUPPORTED);
	zmeshd_ir_destroy(&ctx);

	/* Verify 0x83 + 0x85 radio extraction (present, band, bw_mhz, htmode, ssid) */
	{
		const uint8_t t83[] = {
			1U, 0x02, 0x10, 0x20, 0x30, 0x40, 0x51,
			1U, 0x02, 0x10, 0x20, 0x30, 0x40, 0x52,
			5U, 'Z', 'M', 'e', 's', 'h'
		};
		const uint8_t t85[] = {
			0x02, 0x10, 0x20, 0x30, 0x40, 0x51,
			4U, 1U, 128U, 23U, 0U
		};
		memset(&nd, 0, sizeof(nd));
		zmesh_cmdu_init(&w, buf, sizeof(buf), ZMESH_CMDU_TOPO_RESPONSE, 9U,
				ZMESH_1905_FLAG_LAST_FRAG);
		assert(zmesh_cmdu_put_tlv(&w, ZMESH_TLV_AP_OPER_BSS, t83, sizeof(t83)) == ZMESH_OK);
		assert(zmesh_cmdu_put_tlv(&w, ZMESH_TLV_AP_RADIO_BASIC_CAPS, t85, sizeof(t85)) == ZMESH_OK);
		assert(zmesh_cmdu_finish(&w, &blen) == ZMESH_OK);
		assert(zmesh_cmdu_parse(buf, blen, &hdr, &tlvs) == ZMESH_OK);
		zmesh_1905_extract_topo_tlvs(&tlvs, &nd);
		assert(nd.radio_count == 1U);
		assert(nd.radios[0].present);
		assert(nd.radios[0].band == 1U);
		assert(nd.radios[0].bw_mhz == 80U);
		assert(strcmp(nd.radios[0].htmode, "HE80") == 0);
		assert(strcmp(nd.radios[0].ssid, "ZMesh") == 0);
	}

	/* Verify 0x96 Associated STA Link Metrics parsing */
	{
		const uint8_t t96[26] = {
			0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 1U,
			0x02, 0x10, 0x20, 0x30, 0x40, 0x52,
			0x00, 0x00, 0x00, 0x64,
			0x00, 0x00, 0x03, 0x62, /* 866 Mbps */
			0x00, 0x00, 0x01, 0x90, /* 400 Mbps */
			110U                    /* RCPI 110 -> -55 dBm */
		};
		assert(zmesh_1905_parse_sta_link_metrics(t96, sizeof(t96), &cli));
		assert(cli.tx_mbps == 866U && cli.rx_mbps == 400U && cli.signal_dbm == -55);
	}
	printf("[PASS] Stateful IR dispatch + 1905 TLV 0x83/0x85/0x96 parsing\n");
}

static void test_stage_z2_foundation(void)
{
	/* CP-Z2-01 (FG-ZIR-01): ABI v3 struct size & mismatch rejection */
	{
		struct zmeshd_ir_ctx ctx;
		struct zmesh_mod_desc bad_desc = g_mock_desc;

		assert(sizeof(struct zmesh_proto_ops) == 10U * sizeof(void *));
		zmeshd_ir_init(&ctx);
		bad_desc.struct_size = (uint32_t)(sizeof(struct zmesh_mod_desc) + 8U);
		assert(zmeshd_ir_register_builtin(&ctx, &bad_desc) == ZMESH_ERR_ABI_MISMATCH);
		zmeshd_ir_destroy(&ctx);
	}

	/* CP-Z2-02 (FG-ZIR-11): Raw CRC32 seed=0 vs IEEE 802.3 inverted CRC32 */
	{
		const uint8_t b0 = 0x00U, b1 = 0x01U, bff = 0xFFU;
		static const char nine[] = "123456789";

		assert(zmesh_crc32_raw0(0U, &b0, 1U) == 0x00000000U);
		assert(zmesh_crc32_raw0(0U, &b1, 1U) == 0x77073096U);
		assert(zmesh_crc32_raw0(0U, &bff, 1U) == 0x2D02EF8DU);
		assert(zmesh_crc32(nine, 9U) == 0xCBF43926U);
		/* Counter-proof: standard IEEE CRC32 MUST NOT match cfg_mnt raw0 CRC32 */
		assert(zmesh_crc32_raw0(0U, nine, 9U) != zmesh_crc32(nine, 9U));
	}

	/* CP-Z2-03 (FG-ZIR-13): NIST FIPS 197 Appendix C.3 AES-256 + PKCS#7 counter-proofs */
	{
		static const uint8_t nist_k[32] = {
			0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
			0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F,
			0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
			0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F
		};
		static const uint8_t nist_pt[16] = {
			0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
			0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF
		};
		static const uint8_t nist_ct[16] = {
			0x8E, 0xA2, 0xB7, 0xCA, 0x51, 0x67, 0x45, 0xBF,
			0xEA, 0xFC, 0x49, 0x90, 0x4B, 0x49, 0x60, 0x89
		};
		uint8_t ct[128], pt_out[128], msg88[88];
		size_t ct_len = 0U, pt_len = 0U, i;

		assert(zmesh_ecb256_seal_padded(nist_k, nist_pt, 16U, ct, sizeof(ct), &ct_len) == 0);
		assert(ct_len == 32U);
		assert(memcmp(ct, nist_ct, 16U) == 0);
		assert(zmesh_ecb256_open_padded(nist_k, ct, ct_len, pt_out, sizeof(pt_out), &pt_len) == 0);
		assert(pt_len == 16U && memcmp(pt_out, nist_pt, 16U) == 0);

		/* 88-byte cfg_mnt RES_NC payload -> 96-byte ciphertext */
		for (i = 0U; i < sizeof(msg88); i++)
			msg88[i] = (uint8_t)(0xA5U ^ (uint8_t)i);
		assert(zmesh_ecb256_seal_padded(nist_k, msg88, sizeof(msg88), ct, sizeof(ct), &ct_len) == 0);
		assert(ct_len == 96U);
		assert(zmesh_ecb256_open_padded(nist_k, ct, ct_len, pt_out, sizeof(pt_out), &pt_len) == 0);
		assert(pt_len == 88U && memcmp(pt_out, msg88, 88U) == 0);

		/* Counter-proof: non-block-aligned & padding-corrupted ciphertext must reject */
		assert(zmesh_ecb256_open_padded(nist_k, ct, 95U, pt_out, sizeof(pt_out), &pt_len) != 0);
		ct[95] ^= 0x01U;
		assert(zmesh_ecb256_open_padded(nist_k, ct, 96U, pt_out, sizeof(pt_out), &pt_len) != 0);
	}

	/* CP-Z2-04 (FG-ZIR-13/15): Zero-dep RSA-2048 keygen + SPKI PEM + PKCS#1 v1.5 + tamper */
	{
		struct zmesh_rsa2048_key *kp = calloc(1U, sizeof(*kp));
		char pem[768];
		size_t pem_len = 0U, dec_len = 0U, i;
		uint8_t parsed_n[ZMESH_RSA2048_BYTES];
		uint32_t parsed_e = 0U;
		uint8_t req_nc_pt[88], rsa_ct[ZMESH_RSA2048_BYTES], dec_pt[128], big_ct[ZMESH_RSA2048_BYTES];
		uint8_t oversize[246];

		assert(kp != NULL);
		assert(zmesh_rsa2048_keygen(kp) == 0);
		assert((kp->n[0] & 0x80U) != 0U && (kp->n[255] & 1U) == 1U && kp->e == 65537U);

		assert(zmesh_rsa2048_export_spki_pem(kp, pem, sizeof(pem), &pem_len) == 0);
		assert(strstr(pem, "-----BEGIN PUBLIC KEY-----\nMIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEA") == pem);
		assert(zmesh_rsa2048_import_spki_pem(pem, pem_len, parsed_n, &parsed_e) == 0);
		assert(parsed_e == 65537U && memcmp(parsed_n, kp->n, ZMESH_RSA2048_BYTES) == 0);

		for (i = 0U; i < sizeof(req_nc_pt); i++)
			req_nc_pt[i] = (uint8_t)(i * 3U + 7U);
		assert(zmesh_rsa2048_pub_encrypt_pkcs1(parsed_n, parsed_e,
						       req_nc_pt, sizeof(req_nc_pt), rsa_ct) == 0);
		assert(zmesh_rsa2048_priv_decrypt_pkcs1(kp, rsa_ct,
							dec_pt, sizeof(dec_pt), &dec_len) == 0);
		assert(dec_len == sizeof(req_nc_pt) &&
		       memcmp(dec_pt, req_nc_pt, sizeof(req_nc_pt)) == 0);

		/* Counter-proofs: 1-bit tamper, >=N ciphertext, >245B plaintext, bad PEM */
		rsa_ct[128] ^= 0x01U;
		assert(zmesh_rsa2048_priv_decrypt_pkcs1(kp, rsa_ct,
							dec_pt, sizeof(dec_pt), &dec_len) != 0);
		memset(big_ct, 0xFF, sizeof(big_ct));
		assert(zmesh_rsa2048_priv_decrypt_pkcs1(kp, big_ct,
							dec_pt, sizeof(dec_pt), &dec_len) != 0);
		memset(oversize, 0x42, sizeof(oversize));
		assert(zmesh_rsa2048_pub_encrypt_pkcs1(parsed_n, parsed_e,
						       oversize, sizeof(oversize), rsa_ct) != 0);
		assert(zmesh_rsa2048_import_spki_pem("-----BEGIN PUBLIC KEY-----\nBAD!\n-----END PUBLIC KEY-----\n",
						     57U, parsed_n, &parsed_e) != 0);

		zmesh_wipe_secret(kp, sizeof(*kp));
		free(kp);
	}

	/* CP-Z2-05 (FG-ZIR-02/03): IEEE 802.1AB LLDP codec + truncation/malformed counter-proofs */
	{
		uint8_t pkt[512];
		size_t plen = 0U;
		const uint8_t cmac[6] = { 0x68, 0xDB, 0x54, 0x12, 0x34, 0x56 };
		const uint8_t mcast_mac[6] = { 0x01, 0x80, 0xC2, 0x00, 0x00, 0x0E };
		const uint8_t ipv4[4] = { 192, 168, 1, 2 };
		const uint8_t asus_oui[3] = { 0xF8, 0x32, 0xE4 };
		const uint8_t asus_body[6] = { 'R', 'E', '_', 'Q', 'W', 'R' };
		struct zmesh_lldp_info info;

		assert(zmesh_lldp_build(pkt, sizeof(pkt), &plen, cmac, "eth0", 120U,
					"QWRT-AX1800", "QWRT 25.12.2 r26.12.20 @ QWRT",
					ipv4, asus_oui, 0x01U, asus_body, sizeof(asus_body)) == ZMESH_OK);
		assert(zmesh_lldp_parse(pkt, plen, &info) == ZMESH_OK);
		assert(info.has_chassis_mac && memcmp(info.chassis_mac, cmac, 6U) == 0);
		assert(strcmp(info.port_ifname, "eth0") == 0);
		assert(info.has_ttl && info.ttl_sec == 120U);
		assert(strcmp(info.sys_name, "QWRT-AX1800") == 0);
		assert(strstr(info.sys_descr, "QWRT") != NULL);
		assert(strcmp(info.mgmt_ipv4, "192.168.1.2") == 0);
		assert(info.has_aimesh_oui && info.aimesh_subtype == 0x01U &&
		       info.aimesh_info_len == sizeof(asus_body));

		/* Counter-proof 1: truncated TLV length exceeding packet bounds */
		assert(zmesh_lldp_parse(pkt, plen - 5U, &info) == ZMESH_ERR_PARSE);

		/* Counter-proof 2: multicast Chassis MAC & Port MAC must be rejected */
		assert(zmesh_lldp_build(pkt, sizeof(pkt), &plen, mcast_mac, NULL, 120U,
					"BadSwitch", "Generic", NULL, NULL, 0U, NULL, 0U) == ZMESH_OK);
		assert(zmesh_lldp_parse(pkt, plen, &info) == ZMESH_ERR_PARSE);
	}

	printf("[PASS] Stage Z2 Foundation: ABI v1 + CRC32_raw0 + AES-256-ECB (NIST) + RSA-2048 + LLDP + Counter-Proofs\n");
}

#ifdef ZMESH_BUILTIN_MOD_TPLINK_TPDS
/*
 * A zmeshd (any role) must not make its controller adopt it as a TP-Link RE:
 * the TPDS module then swallows the node's zmesh-agent AP-Autoconfig Search
 * and WSC M1, and the standard M1->M2 registrar never runs.
 */
static struct zmesh_node_ir g_tp_nodes[4];
static size_t g_tp_node_cnt;
static int g_tp_tplink_adds;
static int g_tp_sends;
static uint8_t g_tp_last_disc[512];
static size_t g_tp_last_disc_len;
static uint16_t g_tp_last_tx_type;
static uint16_t g_tp_last_tx_mid;
static uint8_t g_tp_last_tx_tlv[512];
static size_t g_tp_last_tx_len;

static int tp_mock_send_frag(void *ctx, const uint8_t dst[6], uint16_t msg_type,
			     uint16_t mid, uint8_t flags, const uint8_t *tlv, size_t tlv_len)
{
	(void)ctx; (void)dst; (void)flags;
	g_tp_sends++;
	g_tp_last_tx_type = msg_type;
	g_tp_last_tx_mid = mid;
	if (tlv && tlv_len <= sizeof(g_tp_last_tx_tlv)) {
		memcpy(g_tp_last_tx_tlv, tlv, tlv_len);
		g_tp_last_tx_len = tlv_len;
	} else {
		g_tp_last_tx_len = 0U;
	}
	if (msg_type == ZMESH_CMDU_TOPO_DISCOVERY && tlv_len <= sizeof(g_tp_last_disc)) {
		memcpy(g_tp_last_disc, tlv, tlv_len);
		g_tp_last_disc_len = tlv_len;
	}
	return 0;
}

static struct zmesh_node_ir *tp_mock_find_node(void *ctx, const uint8_t al[6])
{
	size_t i;

	(void)ctx;
	for (i = 0U; i < g_tp_node_cnt; ++i)
		if (memcmp(g_tp_nodes[i].al_mac, al, 6U) == 0)
			return &g_tp_nodes[i];
	return NULL;
}

static struct zmesh_node_ir *tp_mock_find_or_add(void *ctx, const uint8_t al[6],
						 const char *proto)
{
	struct zmesh_node_ir *n = tp_mock_find_node(ctx, al);

	if (proto && strcmp(proto, "tplink_tpds") == 0)
		g_tp_tplink_adds++;
	if (!n && g_tp_node_cnt < 4U) {
		n = &g_tp_nodes[g_tp_node_cnt++];
		memset(n, 0, sizeof(*n));
		memcpy(n->al_mac, al, 6U);
	}
	return n;
}

static void tp_mock_host(struct zmesh_mod_host_api *h, const uint8_t al[6],
			 bool controller, uint64_t now_ms)
{
	memset(h, 0, sizeof(*h));
	memcpy(h->local_al_mac, al, 6U);
	h->now_ms = now_ms;
	h->is_controller = controller;
	h->send_cmdu_frag = tp_mock_send_frag;
	h->find_or_add_node = tp_mock_find_or_add;
	h->find_node = tp_mock_find_node;
}

static int tp_feed(struct zmeshd_ir_ctx *ctx, const struct zmesh_mod_host_api *h,
		   const uint8_t src[6], const uint8_t *frame, size_t len)
{
	struct zmesh_cmdu_hdr hdr;
	struct zmesh_tlv_index tlvs;

	assert(zmesh_cmdu_parse(frame, len, &hdr, &tlvs) == ZMESH_OK);
	return zmeshd_ir_dispatch_rx_cmdu(ctx, h, src, hdr.msg_type, hdr.mid,
					  ZMESH_1905_FLAG_LAST_FRAG,
					  frame + ZMESH_1905_HDR_LEN,
					  len - ZMESH_1905_HDR_LEN);
}

static void test_tplink_cap_announce_not_adopted(void)
{
	/* synthetic, locally administered test addresses */
	const uint8_t slave[6] = { 0x02, 0x5A, 0x00, 0x00, 0x00, 0x08 };
	const uint8_t ctrl[6]  = { 0x02, 0x5A, 0x00, 0x00, 0x00, 0x01 };
	const uint8_t re[6]    = { 0x02, 0x5A, 0x00, 0x00, 0x00, 0x2E };
	const uint8_t slave2[6] = { 0x02, 0x5A, 0x00, 0x00, 0x00, 0x09 };
	const uint8_t re2[6]   = { 0x02, 0x5A, 0x00, 0x00, 0x00, 0x2F };
	const uint8_t tp_oui[3] = { 0x00, 0x0A, 0xEB };
	struct zmeshd_ir_ctx ctx;
	struct zmesh_mod_host_api agent_h, ctrl_h;
	struct zmesh_wsc_session *enr = calloc(1U, sizeof(*enr));
	struct zmesh_cmdu_writer w;
	struct zmesh_cmdu_hdr hdr;
	struct zmesh_tlv_index tlvs;
	struct zmesh_rx_frame rx;
	struct zmesh_ir_event ev;
	uint8_t disc[600], buf[1536], srch[256], body[16];
	size_t dlen = 0U, blen = 0U, slen = 0U;

	assert(enr);
	zmeshd_ir_init(&ctx);
	assert(zmeshd_ir_register_builtin(&ctx, zmesh_mod_tplink_tpds_desc()) == ZMESH_OK);
#ifdef ZMESH_BUILTIN_MOD_EASYMESH
	assert(zmeshd_ir_register_builtin(&ctx, zmesh_mod_easymesh_desc()) == ZMESH_OK);
#endif

	/* 1. agent-role zmeshd: no CAP discovery, no TPDS handling at all */
	tp_mock_host(&agent_h, slave, false, 1000U);
	g_tp_sends = 0;
	zmeshd_ir_dispatch_tick(&ctx, &agent_h, NULL, 0U);
	assert(g_tp_sends == 0);

	/* 2. a controller zmeshd still announces itself as TP-Link CAP */
	tp_mock_host(&agent_h, slave, true, 1000U);
	g_tp_last_disc_len = 0U;
	zmeshd_ir_dispatch_tick(&ctx, &agent_h, NULL, 0U);
	assert(g_tp_sends > 0 && g_tp_last_disc_len > 0U);

	/* That announce, as sent by an older zmeshd on the slave, wrapped as a CMDU */
	disc[0] = 0x00U; disc[1] = 0x00U;
	disc[2] = 0x00U; disc[3] = (uint8_t)ZMESH_CMDU_TOPO_DISCOVERY;
	disc[4] = 0x00U; disc[5] = 0x07U; disc[6] = 0x00U;
	disc[7] = ZMESH_1905_FLAG_LAST_FRAG;
	memcpy(disc + ZMESH_1905_HDR_LEN, g_tp_last_disc, g_tp_last_disc_len);
	dlen = ZMESH_1905_HDR_LEN + g_tp_last_disc_len;
	memset(disc + dlen, 0, 3U);
	dlen += 3U;

	/* 3. the controller must not adopt the announcing slave as a TP-Link RE */
	tp_mock_host(&ctrl_h, ctrl, true, 2000U);
	g_tp_tplink_adds = 0;
	assert(tp_feed(&ctx, &ctrl_h, slave, disc, dlen) == 0);
	assert(g_tp_tplink_adds == 0);
	assert(zmesh_cmdu_parse(disc, dlen, &hdr, &tlvs) == ZMESH_OK);
	memset(&rx, 0, sizeof(rx));
	rx.ethertype = ZMESH_ETH_P_1905;
	rx.msg_type = hdr.msg_type;
	rx.tlvs = &tlvs;
	memcpy(rx.src_mac, slave, 6U);
	{
		zmesh_err_t trc = zmeshd_ir_translate_rx(&ctx, &rx, &ev);
		assert(trc != ZMESH_OK || strcmp(ev.source_proto, "tplink_tpds") != 0);
	}

	/* ... so its zmesh-agent Search and WSC M1 go to the standard registrar */
	assert(zmesh_1905_build_autocfg_search(buf, sizeof(buf), &blen, 8U, slave,
					       ZMESH_1905_BAND_5G, NULL) == ZMESH_OK);
	assert(tp_feed(&ctx, &ctrl_h, slave, buf, blen) == 0);
	assert(zmesh_wsc_build_m1_cmdu(enr, slave, slave, 9U, NULL,
				       buf, sizeof(buf), &blen) == ZMESH_OK);
	assert(tp_feed(&ctx, &ctrl_h, slave, buf, blen) == 0);
	zmesh_wsc_session_clear(enr);

	/* 4. a genuine TP-Link RE (0x68 = its CAP's AL) is still adopted */
	zmesh_cmdu_init(&w, buf, sizeof(buf), ZMESH_CMDU_TOPO_DISCOVERY, 10U,
			ZMESH_1905_FLAG_LAST_FRAG);
	assert(zmesh_cmdu_put_tlv(&w, ZMESH_TLV_AL_MAC, re, 6U) == ZMESH_OK);
	body[0] = 0x68U; body[1] = 0x00U; body[2] = 0x06U;
	memcpy(body + 3U, ctrl, 6U);
	assert(zmesh_cmdu_put_vendor_tlv(&w, tp_oui, body, 9U) == ZMESH_OK);
	assert(zmesh_cmdu_finish(&w, &blen) == ZMESH_OK);
	g_tp_tplink_adds = 0;
	(void)tp_feed(&ctx, &ctrl_h, re, buf, blen);
	assert(g_tp_tplink_adds > 0);
	assert(zmesh_1905_build_autocfg_search(buf, sizeof(buf), &blen, 11U, re,
					       ZMESH_1905_BAND_5G, NULL) == ZMESH_OK);
	assert(tp_feed(&ctx, &ctrl_h, re, buf, blen) == 1);

	/*
	 * 5. a second slave whose plain TPDS frame won the race was adopted;
	 *    its next CAP announce releases it
	 */
	zmesh_cmdu_init(&w, buf, sizeof(buf), ZMESH_CMDU_TOPO_DISCOVERY, 12U,
			ZMESH_1905_FLAG_LAST_FRAG);
	assert(zmesh_cmdu_put_tlv(&w, ZMESH_TLV_AL_MAC, slave2, 6U) == ZMESH_OK);
	body[0] = 0x92U; body[1] = 0x00U; body[2] = 0x01U; body[3] = 0x01U;
	assert(zmesh_cmdu_put_vendor_tlv(&w, tp_oui, body, 4U) == ZMESH_OK);
	assert(zmesh_cmdu_finish(&w, &blen) == ZMESH_OK);
	(void)tp_feed(&ctx, &ctrl_h, slave2, buf, blen);
	assert(zmesh_1905_build_autocfg_search(srch, sizeof(srch), &slen, 13U, slave2,
					       ZMESH_1905_BAND_5G, NULL) == ZMESH_OK);
	assert(tp_feed(&ctx, &ctrl_h, slave2, srch, slen) == 1); /* hijacked */

	tp_mock_host(&agent_h, slave2, true, 20000U); /* slave2's own announce */
	g_tp_last_disc_len = 0U;
	zmeshd_ir_dispatch_tick(&ctx, &agent_h, NULL, 0U);
	assert(g_tp_last_disc_len > 0U);
	disc[5] = 0x0EU;
	memcpy(disc + ZMESH_1905_HDR_LEN, g_tp_last_disc, g_tp_last_disc_len);
	dlen = ZMESH_1905_HDR_LEN + g_tp_last_disc_len;
	memset(disc + dlen, 0, 3U);
	dlen += 3U;
	assert(tp_feed(&ctx, &ctrl_h, slave2, disc, dlen) == 0);
	assert(tp_feed(&ctx, &ctrl_h, slave2, srch, slen) == 0); /* released */

	/*
	 * 6. an older zmeshd's encrypted multicast (sub 0x59, undecryptable here)
	 *    must not re-adopt a sender known as CAP
	 */
	zmesh_cmdu_init(&w, buf, sizeof(buf), ZMESH_CMDU_VENDOR_SPECIFIC, 14U,
			ZMESH_1905_FLAG_LAST_FRAG);
	memset(body, 0xA5, sizeof(body));
	body[0] = 0x59U; body[1] = 0x00U; body[2] = 0x06U;
	assert(zmesh_cmdu_put_vendor_tlv(&w, tp_oui, body, 12U) == ZMESH_OK);
	assert(zmesh_cmdu_finish(&w, &blen) == ZMESH_OK);
	ctrl_h.now_ms = 21000U;
	assert(tp_feed(&ctx, &ctrl_h, slave2, buf, blen) == 1);
	assert(tp_feed(&ctx, &ctrl_h, slave2, srch, slen) == 0);

	/* 7. nor does the tick's node-table sync (node still labelled tplink_tpds) */
	memset(&g_tp_nodes[3], 0, sizeof(g_tp_nodes[3]));
	memcpy(g_tp_nodes[3].al_mac, slave2, 6U);
	snprintf(g_tp_nodes[3].proto_id, sizeof(g_tp_nodes[3].proto_id), "tplink_tpds");
	g_tp_nodes[3].online = true;
	zmeshd_ir_dispatch_tick(&ctx, &ctrl_h, &g_tp_nodes[3], 1U);
	assert(tp_feed(&ctx, &ctrl_h, slave2, srch, slen) == 0);

	/* counter-check: the same 0x59 frame from an unknown sender still kicks an RE */
	assert(tp_feed(&ctx, &ctrl_h, re2, buf, blen) == 1);
	assert(zmesh_1905_build_autocfg_search(srch, sizeof(srch), &slen, 15U, re2,
					       ZMESH_1905_BAND_5G, NULL) == ZMESH_OK);
	assert(tp_feed(&ctx, &ctrl_h, re2, srch, slen) == 1);

	/*
	 * 8. the shape seen from an older agent-role zmeshd: sub 0x59 + 0x58 in
	 *    one vendor CMDU, then the node row still labelled tplink_tpds.
	 *    Swallowed, no adoption, its Search still goes to the registrar.
	 */
	zmesh_cmdu_init(&w, buf, sizeof(buf), ZMESH_CMDU_VENDOR_SPECIFIC, 16U,
			ZMESH_1905_FLAG_LAST_FRAG);
	memset(body, 0, sizeof(body));
	body[0] = 0x59U; body[1] = 0x00U; body[2] = 0x0AU;
	assert(zmesh_cmdu_put_vendor_tlv(&w, tp_oui, body, 13U) == ZMESH_OK);
	memset(body, 0xA5, sizeof(body));
	body[0] = 0x58U; body[1] = 0x00U; body[2] = 0x0DU;
	assert(zmesh_cmdu_put_vendor_tlv(&w, tp_oui, body, 16U) == ZMESH_OK);
	assert(zmesh_cmdu_finish(&w, &blen) == ZMESH_OK);
	assert(zmesh_1905_build_autocfg_search(srch, sizeof(srch), &slen, 17U, slave2,
					       ZMESH_1905_BAND_5G, NULL) == ZMESH_OK);
	g_tp_tplink_adds = 0;
	assert(tp_feed(&ctx, &ctrl_h, slave2, buf, blen) == 1);
	zmeshd_ir_dispatch_tick(&ctx, &ctrl_h, &g_tp_nodes[3], 1U);
	assert(g_tp_tplink_adds == 0);
	assert(tp_feed(&ctx, &ctrl_h, slave2, srch, slen) == 0);

	/*
	 * 9. if that unit later acts as an RE of this CAP (plain frame, 0x68 =
	 *    this CAP), it is adopted at once, not after the TTL
	 */
	zmesh_cmdu_init(&w, buf, sizeof(buf), ZMESH_CMDU_TOPO_DISCOVERY, 18U,
			ZMESH_1905_FLAG_LAST_FRAG);
	assert(zmesh_cmdu_put_tlv(&w, ZMESH_TLV_AL_MAC, slave2, 6U) == ZMESH_OK);
	memset(body, 0, sizeof(body));
	body[0] = 0x68U; body[1] = 0x00U; body[2] = 0x06U;
	memcpy(body + 3U, ctrl, 6U);
	assert(zmesh_cmdu_put_vendor_tlv(&w, tp_oui, body, 9U) == ZMESH_OK);
	assert(zmesh_cmdu_finish(&w, &blen) == ZMESH_OK);
	g_tp_tplink_adds = 0;
	(void)tp_feed(&ctx, &ctrl_h, slave2, buf, blen);
	assert(g_tp_tplink_adds > 0);
	assert(tp_feed(&ctx, &ctrl_h, slave2, srch, slen) == 1);

	free(enr);
	zmeshd_ir_destroy(&ctx);
	printf("[PASS] TP-Link TPDS: zmeshd CAP announce not adopted as RE, agent role silent\n");
}

static void test_tplink_topo_link_metric_ap_cap_replies(void)
{
	struct zmeshd_ir_ctx ctx;
	struct zmesh_mod_host_api ctrl_h;
	struct zmesh_cmdu_writer w;
	struct zmesh_tlv_index ridx;
	const struct zmesh_tlv_span *sp;
	const uint8_t ctrl[6]   = { 0x76, 0xE3, 0x36, 0x7B, 0xB7, 0x48 };
	const uint8_t tp_re[6]  = { 0x9C, 0x47, 0x82, 0x6F, 0x2C, 0x7F };
	const uint8_t other[6]  = { 0x02, 0x44, 0x55, 0x66, 0x77, 0x88 };
	const uint8_t tp_oui[3] = { 0x00, 0x0A, 0xEB };
	uint8_t buf[256], body[16], lmq[8];
	size_t blen = 0U;

	memset(g_tp_nodes, 0, sizeof(g_tp_nodes));
	g_tp_node_cnt = 0U;
	g_tp_tplink_adds = 0;

	zmeshd_ir_init(&ctx);
	assert(zmeshd_ir_register_builtin(&ctx, zmesh_mod_tplink_tpds_desc()) == ZMESH_OK);
	tp_mock_host(&ctrl_h, ctrl, true, 50000ULL);

	/* 1. Plaintext 0x0002 with TP-Link sub=0x02 -> consumed + replies TPDS 0x0003 */
	zmesh_cmdu_init(&w, buf, sizeof(buf), ZMESH_CMDU_TOPO_QUERY, 50969U,
			ZMESH_1905_FLAG_LAST_FRAG);
	body[0] = 0x02U; body[1] = 0x00U; body[2] = 0x03U;
	body[3] = 0x00U; body[4] = 0x00U; body[5] = 0x06U;
	assert(zmesh_cmdu_put_vendor_tlv(&w, tp_oui, body, 6U) == ZMESH_OK);
	assert(zmesh_cmdu_finish(&w, &blen) == ZMESH_OK);
	g_tp_last_tx_type = 0U; g_tp_last_tx_mid = 0U; g_tp_last_tx_len = 0U;
	assert(tp_feed(&ctx, &ctrl_h, tp_re, buf, blen) == 1);
	assert(g_tp_last_tx_type == ZMESH_CMDU_TOPO_RESPONSE);
	assert(g_tp_last_tx_mid == 50969U);
	assert(zmesh_tlv_scan(g_tp_last_tx_tlv, g_tp_last_tx_len, &ridx) == ZMESH_OK);
	sp = zmesh_tlv_find(&ridx, ZMESH_TLV_DEVICE_INFO);
	assert(sp != NULL && sp->len == 16U && sp->val[6] == 1U);
	sp = zmesh_tlv_find(&ridx, ZMESH_TLV_1905_NEIGHBOR);
	assert(sp != NULL && sp->len >= 13U && memcmp(sp->val + 6U, tp_re, 6U) == 0);
	sp = zmesh_tlv_find(&ridx, ZMESH_TLV_SUPPORTED_SERVICE);
	assert(sp != NULL && sp->len == 2U && sp->val[0] == 1U && sp->val[1] == ZMESH_MAP_SVC_CONTROLLER);
	sp = zmesh_tlv_find(&ridx, ZMESH_TLV_AP_OPER_BSS);
	assert(sp != NULL && sp->len == 15U && sp->val[0] == 2U &&
	       sp->val[7] == 0U && sp->val[14] == 0U);
	assert(zmesh_tlv_find_vendor(&ridx, tp_oui) != NULL);

	/* 2. Plaintext 0x0002 from non-TP-Link agent -> NOT consumed (falls through) */
	zmesh_cmdu_init(&w, buf, sizeof(buf), ZMESH_CMDU_TOPO_QUERY, 101U,
			ZMESH_1905_FLAG_LAST_FRAG);
	assert(zmesh_cmdu_finish(&w, &blen) == ZMESH_OK);
	assert(tp_feed(&ctx, &ctrl_h, other, buf, blen) == 0);

	/* 3. Link Metric Query (0x0005, specific neighbor + TX&RX) -> 0x0006 with 0x09 + 0x0A */
	zmesh_cmdu_init(&w, buf, sizeof(buf), ZMESH_CMDU_LINK_METRIC_QUERY, 50970U,
			ZMESH_1905_FLAG_LAST_FRAG);
	lmq[0] = 0x01U;
	memcpy(lmq + 1U, tp_re, 6U);
	lmq[7] = 0x02U; /* both TX and RX */
	assert(zmesh_cmdu_put_tlv(&w, ZMESH_TLV_LINK_METRIC_QUERY, lmq, sizeof(lmq)) == ZMESH_OK);
	assert(zmesh_cmdu_finish(&w, &blen) == ZMESH_OK);
	g_tp_last_tx_type = 0U; g_tp_last_tx_mid = 0U; g_tp_last_tx_len = 0U;
	assert(tp_feed(&ctx, &ctrl_h, tp_re, buf, blen) == 1);
	assert(g_tp_last_tx_type == ZMESH_CMDU_LINK_METRIC_RESP);
	assert(g_tp_last_tx_mid == 50970U);
	assert(zmesh_tlv_scan(g_tp_last_tx_tlv, g_tp_last_tx_len, &ridx) == ZMESH_OK);
	sp = zmesh_tlv_find(&ridx, ZMESH_TLV_TX_LINK_METRIC);
	assert(sp != NULL && sp->len == 41U && memcmp(sp->val, ctrl, 6U) == 0 &&
	       memcmp(sp->val + 6U, tp_re, 6U) == 0);
	sp = zmesh_tlv_find(&ridx, ZMESH_TLV_RX_LINK_METRIC);
	assert(sp != NULL && sp->len == 35U && sp->val[34] == 0xFFU);
	assert(zmesh_tlv_find_vendor(&ridx, tp_oui) != NULL);

	/* 4. Link Metric Query for unknown specific neighbor -> 0x0006 with TLV 0x0C */
	zmesh_cmdu_init(&w, buf, sizeof(buf), ZMESH_CMDU_LINK_METRIC_QUERY, 50975U,
			ZMESH_1905_FLAG_LAST_FRAG);
	lmq[0] = 0x01U;
	memcpy(lmq + 1U, other, 6U);
	lmq[7] = 0x02U;
	assert(zmesh_cmdu_put_tlv(&w, ZMESH_TLV_LINK_METRIC_QUERY, lmq, sizeof(lmq)) == ZMESH_OK);
	assert(zmesh_cmdu_finish(&w, &blen) == ZMESH_OK);
	assert(tp_feed(&ctx, &ctrl_h, tp_re, buf, blen) == 1);
	assert(g_tp_last_tx_type == ZMESH_CMDU_LINK_METRIC_RESP);
	assert(zmesh_tlv_scan(g_tp_last_tx_tlv, g_tp_last_tx_len, &ridx) == ZMESH_OK);
	sp = zmesh_tlv_find(&ridx, ZMESH_TLV_LINK_METRIC_RESULT);
	assert(sp != NULL && sp->len == 1U && sp->val[0] == 0x00U);

	/* 5. AP Capability Query (0x8001) -> 0x8002 with TLV 0xA1 + TP common tail */
	zmesh_cmdu_init(&w, buf, sizeof(buf), ZMESH_CMDU_AP_CAP_QUERY, 50971U,
			ZMESH_1905_FLAG_LAST_FRAG);
	assert(zmesh_cmdu_finish(&w, &blen) == ZMESH_OK);
	g_tp_last_tx_type = 0U; g_tp_last_tx_mid = 0U; g_tp_last_tx_len = 0U;
	assert(tp_feed(&ctx, &ctrl_h, tp_re, buf, blen) == 1);
	assert(g_tp_last_tx_type == ZMESH_CMDU_AP_CAP_REPORT);
	assert(g_tp_last_tx_mid == 50971U);
	assert(zmesh_tlv_scan(g_tp_last_tx_tlv, g_tp_last_tx_len, &ridx) == ZMESH_OK);
	sp = zmesh_tlv_find(&ridx, ZMESH_TLV_AP_CAP);
	assert(sp != NULL && sp->len == 1U && sp->val[0] == 0xC0U);
	assert(zmesh_tlv_find(&ridx, 0x85U) != NULL);
	assert(zmesh_tlv_find(&ridx, ZMESH_TLV_MULTIAP_PROFILE) != NULL);
	assert(zmesh_tlv_find(&ridx, 0xD4U) != NULL);
	assert(zmesh_tlv_find_vendor(&ridx, tp_oui) != NULL);

	/* 6. 0x0000 Discovery with TP-Link sub=0x00 probe -> immediate CAP 0x0000 reply */
	zmesh_cmdu_init(&w, buf, sizeof(buf), ZMESH_CMDU_TOPO_DISCOVERY, 50972U,
			ZMESH_1905_FLAG_LAST_FRAG);
	assert(zmesh_cmdu_put_tlv(&w, ZMESH_TLV_AL_MAC, tp_re, 6U) == ZMESH_OK);
	assert(zmesh_cmdu_put_tlv(&w, ZMESH_TLV_MAC_ADDR, tp_re, 6U) == ZMESH_OK);
	body[0] = 0x00U; body[1] = 0x00U; body[2] = 0x00U;
	assert(zmesh_cmdu_put_vendor_tlv(&w, tp_oui, body, 3U) == ZMESH_OK);
	assert(zmesh_cmdu_finish(&w, &blen) == ZMESH_OK);
	g_tp_last_tx_type = 0U; g_tp_last_tx_len = 0U;
	assert(tp_feed(&ctx, &ctrl_h, tp_re, buf, blen) == 1);
	assert(g_tp_last_tx_type == ZMESH_CMDU_TOPO_DISCOVERY);
	assert(zmesh_tlv_scan(g_tp_last_tx_tlv, g_tp_last_tx_len, &ridx) == ZMESH_OK);
	assert(zmesh_tlv_find_vendor(&ridx, tp_oui) != NULL);

	/* 7. 0x0000 Discovery without sub=0x00 -> consumed without spurious 0x0000 echo */
	zmesh_cmdu_init(&w, buf, sizeof(buf), ZMESH_CMDU_TOPO_DISCOVERY, 50973U,
			ZMESH_1905_FLAG_LAST_FRAG);
	assert(zmesh_cmdu_put_tlv(&w, ZMESH_TLV_AL_MAC, tp_re, 6U) == ZMESH_OK);
	assert(zmesh_cmdu_put_tlv(&w, ZMESH_TLV_MAC_ADDR, tp_re, 6U) == ZMESH_OK);
	body[0] = 0x02U; body[1] = 0x00U; body[2] = 0x03U;
	body[3] = 0x00U; body[4] = 0x00U; body[5] = 0x06U;
	assert(zmesh_cmdu_put_vendor_tlv(&w, tp_oui, body, 6U) == ZMESH_OK);
	assert(zmesh_cmdu_finish(&w, &blen) == ZMESH_OK);
	g_tp_last_tx_type = 0U; g_tp_last_tx_len = 0U;
	assert(tp_feed(&ctx, &ctrl_h, tp_re, buf, blen) == 1);
	assert(g_tp_last_tx_type == 0U);

	/* 8. AP Metrics Query (0x800B) -> 0x800C & Assoc STA Metrics Query (0x800D) -> 0x800E */
	zmesh_cmdu_init(&w, buf, sizeof(buf), ZMESH_CMDU_AP_METRICS_QUERY, 50974U,
			ZMESH_1905_FLAG_LAST_FRAG);
	assert(zmesh_cmdu_finish(&w, &blen) == ZMESH_OK);
	g_tp_last_tx_type = 0U; g_tp_last_tx_mid = 0U;
	assert(tp_feed(&ctx, &ctrl_h, tp_re, buf, blen) == 1);
	assert(g_tp_last_tx_type == ZMESH_CMDU_AP_METRICS_RESP && g_tp_last_tx_mid == 50974U);

	zmesh_cmdu_init(&w, buf, sizeof(buf), ZMESH_CMDU_ASSOC_STA_METRICS_Q, 50976U,
			ZMESH_1905_FLAG_LAST_FRAG);
	assert(zmesh_cmdu_finish(&w, &blen) == ZMESH_OK);
	g_tp_last_tx_type = 0U; g_tp_last_tx_mid = 0U;
	assert(tp_feed(&ctx, &ctrl_h, tp_re, buf, blen) == 1);
	assert(g_tp_last_tx_type == ZMESH_CMDU_ASSOC_STA_METRICS_R && g_tp_last_tx_mid == 50976U);

	zmeshd_ir_destroy(&ctx);
	printf("[PASS] TP-Link TPDS: 0x0000(sub=0), 0x0002->0x0003, 0x0005->0x0006, 0x8001->0x8002, 0x800B/D replies\n");
}
#endif

int main(int argc, char **argv)
{
	const char *mod_dir = (argc > 1) ? argv[1] : "/tmp/zmesh-controller-build/modules";
	const char *prof_dir = (argc > 2) ? argv[2] : "src/profiles";

	test_stage_z2_foundation();
	test_wsc_m1_m2_roundtrip();
	test_zmesh_ext_hmac_and_udp();
	test_stateful_dispatch_and_1905_tlvs();
	test_translator_routing(mod_dir, prof_dir);
#ifdef ZMESH_BUILTIN_MOD_TPLINK_TPDS
	test_tplink_cap_announce_not_adopted();
	test_tplink_topo_link_metric_ap_cap_replies();
#endif
	printf("[PASS] All zmesh controller & protocol tests passed!\n");
	return 0;
}
