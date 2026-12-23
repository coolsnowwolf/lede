/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_zmesh_agent.c — ASAN/UBSAN Test Suite for zmesh-agent Base Framework:
 *  1. Verifies clean 0-preset-backend base behavior
 *  2. Verifies standard commercial EasyMesh R2 + WSC M1-M2 interoperability
 *     (any third-party EasyMesh Controller discovers & configures zmesh-agent!)
 *  3. Verifies automatic upgrade to ZMesh-Ext v1 (OUI 02:5A:4D) + HMAC-SHA256
 *     + 2PC rollback when talking to zmeshd
 */
#include "zmesh_agent.h"
#include "zmesh_crypto.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char g_last_ssid[33];
static uint32_t g_last_rollback_tx = 0U;
static unsigned g_flush_calls = 0U;
static uint8_t g_last_flushed_sta[6];
static char g_last_flushed_if[16];

static zmesh_err_t mock_probe(struct zmesh_radio_ir *out)
{
	memset(out, 0, sizeof(*out));
	out->band = 1U;
	out->channel = 36U;
	out->bw_mhz = 80U;
	out->dialect = ZMESH_DIALECT_NL80211;
	snprintf(out->ifname, sizeof(out->ifname), "phy0-ap0");
	return ZMESH_OK;
}

static zmesh_err_t mock_apply(const struct zmesh_intent_ir *intent,
			      char *log_buf, size_t log_sz)
{
	snprintf(g_last_ssid, sizeof(g_last_ssid), "%s", intent->ssid);
	if (log_buf && log_sz > 0U)
		snprintf(log_buf, log_sz, "mock applied %s", intent->ssid);
	return ZMESH_OK;
}

static zmesh_err_t mock_btm(const struct zmesh_roam_req_ir *req,
			    char *log_buf, size_t log_sz)
{
	(void)req;
	if (log_buf && log_sz > 0U)
		snprintf(log_buf, log_sz, "mock btm ok");
	return ZMESH_OK;
}

static zmesh_err_t mock_rollback(uint32_t tx_id, char *log_buf, size_t log_sz)
{
	g_last_rollback_tx = tx_id;
	if (log_buf && log_sz > 0U)
		snprintf(log_buf, log_sz, "mock rollback %u", (unsigned)tx_id);
	return ZMESH_OK;
}

static zmesh_err_t mock_flush_sta(const uint8_t sta_mac[6], const char *old_ifname,
				  char *log_buf, size_t log_sz)
{
	g_flush_calls++;
	memcpy(g_last_flushed_sta, sta_mac, 6U);
	snprintf(g_last_flushed_if, sizeof(g_last_flushed_if), "%s",
		 old_ifname ? old_ifname : "");
	if (log_buf && log_sz > 0U)
		snprintf(log_buf, log_sz, "mock flush ok");
	return ZMESH_OK;
}

static const struct zmesh_agent_backend_ops g_mock_backend = {
	.id           = "mock_dev",
	.name         = "Mock Target Device Backend",
	.probe_radio  = mock_probe,
	.apply_intent = mock_apply,
	.send_btm     = mock_btm,
	.rollback     = mock_rollback,
	.flush_sta    = mock_flush_sta
};

static void test_zero_backend_base(void)
{
	struct zmesh_agent_ctx *ag = calloc(1U, sizeof(*ag));
	struct zmesh_radio_ir radio;
	char json[512];

	assert(ag != NULL);
	zmesh_agent_init(ag, "br-lan", "/tmp/zmesh-agent");
	zmesh_agent_register_builtins(ag);
	assert(ag->backend_count == 0U);
	assert(zmesh_agent_probe_radio(ag, &radio) == ZMESH_ERR_UNSUPPORTED);
	assert(zmesh_agent_list_backends_json(ag, json, sizeof(json)) > 20U);
	assert(strstr(json, "\"backends\":[]") != NULL);
	free(ag);
	printf("[PASS] zmesh-agent 0-preset-backend base verified\n");
}

static void test_commercial_easymesh_interop(void)
{
	struct zmesh_agent_ctx *ag = calloc(1U, sizeof(*ag));
	uint8_t tx[1536], reply[1536];
	size_t tx_len = 0U, rep_len = 0U;
	uint8_t third_party_ctrl[6] = { 0xAC, 0x84, 0xC6, 0x01, 0x02, 0x03 };
	struct zmesh_cmdu_hdr hdr;
	struct zmesh_tlv_index tlvs;

	assert(ag != NULL);
	zmesh_agent_init(ag, "br-lan", "/tmp/zmesh-agent");
	assert(zmesh_agent_register_backend(ag, &g_mock_backend) == ZMESH_OK);

	/* 1. Agent broadcasts Discovery + AP-Autoconfig Search */
	assert(zmesh_agent_build_discovery(ag, tx, sizeof(tx), &tx_len) == ZMESH_OK);
	assert(zmesh_cmdu_parse(tx, tx_len, &hdr, &tlvs) == ZMESH_OK);
	assert(hdr.msg_type == ZMESH_CMDU_TOPO_DISCOVERY);
	assert(zmesh_tlv_find(&tlvs, ZMESH_TLV_AL_MAC) != NULL);

	/* 2. Third-party commercial EasyMesh Controller replies WITHOUT 02:5A:4D */
	assert(zmesh_1905_build_autocfg_resp(tx, sizeof(tx), &tx_len, 10U,
					     ZMESH_1905_BAND_5G, NULL) == ZMESH_OK);
	assert(zmesh_agent_handle_cmdu(ag, third_party_ctrl, tx, tx_len,
				       reply, sizeof(reply), &rep_len) == ZMESH_OK);
	/* Must stay in standard EasyMesh mode */
	assert(ag->proto_mode == ZMESH_PROTO_MODE_EASYMESH_STD);
	assert(ag->controller_pinned);

#ifndef ZMESH_NO_WSC
	/* 3. Agent automatically emitted WSC M1 -> Commercial Controller replies with M2 */
	{
		struct zmesh_wsc_session *reg = calloc(1U, sizeof(*reg));
		struct zmesh_intent_ir ctrl_intent;
		const struct zmesh_tlv_span *wsc;
		uint8_t m2_cmdu[1536];
		size_t m2_len = 0U;

		assert(reg != NULL && rep_len > ZMESH_1905_HDR_LEN);
		assert(zmesh_cmdu_parse(reply, rep_len, &hdr, &tlvs) == ZMESH_OK);
		assert(hdr.msg_type == ZMESH_CMDU_AP_AUTOCFG_WSC);
		wsc = zmesh_tlv_find(&tlvs, ZMESH_TLV_WSC);
		assert(wsc != NULL);

		assert(zmesh_wsc_parse_m1_tlv(wsc->val, wsc->len, reg) == ZMESH_OK);
		memset(&ctrl_intent, 0, sizeof(ctrl_intent));
		snprintf(ctrl_intent.ssid, sizeof(ctrl_intent.ssid), "ISP-EasyMesh-5G");
		snprintf(ctrl_intent.passphrase, sizeof(ctrl_intent.passphrase), "CommercialKey99");
		assert(zmesh_wsc_build_m2_cmdu(reg, third_party_ctrl, &ctrl_intent, 11U, NULL,
					       m2_cmdu, sizeof(m2_cmdu), &m2_len) == ZMESH_OK);

		memset(g_last_ssid, 0, sizeof(g_last_ssid));
		assert(zmesh_agent_handle_cmdu(ag, third_party_ctrl, m2_cmdu, m2_len,
					       reply, sizeof(reply), &rep_len) == ZMESH_OK);
		assert(ag->wsc_completed == 1U);
		assert(strcmp(g_last_ssid, "ISP-EasyMesh-5G") == 0);
		zmesh_wsc_session_clear(reg);
		free(reg);
		printf("[PASS] Commercial EasyMesh R2 + WSC M1-M2 onboarding verified\n");
	}
#else
	assert(rep_len == 0U);
	printf("[PASS] -DZMESH_NO_WSC pruned EasyMesh discovery verified\n");
#endif

	free(ag);
}

static void test_zmesh_ext_auto_upgrade_and_2pc(void)
{
	struct zmesh_agent_ctx *ag = calloc(1U, sizeof(*ag));
	struct zmesh_ext_caps_msg ctrl_caps;
	struct zmesh_cmdu_writer w;
	struct zmesh_cmdu_hdr hdr;
	struct zmesh_tlv_index tlvs;
	struct zmesh_intent_ir intent;
	struct zmesh_ext_2pc_msg rb;
	uint8_t tx[1536], reply[1536];
	size_t tx_len = 0U, rep_len = 0U;
	const uint8_t zmeshd_mac[6] = { 0x02, 0x5A, 0x4D, 0x00, 0x00, 0x01 };
	const uint8_t psk[] = "pair-secret-2026";
	const uint8_t nonce[8] = { 9, 8, 7, 6, 5, 4, 3, 2 };

	assert(ag != NULL);
	zmesh_agent_init(ag, "br-lan", "/tmp/zmesh-agent");
	zmesh_agent_set_psk(ag, psk, sizeof(psk) - 1U);
	assert(zmesh_agent_register_backend(ag, &g_mock_backend) == ZMESH_OK);

	/* 1. zmeshd replies with 02:5A:4D EXT_CAPS -> agent auto-upgrades to ZMESH_EXT */
	memset(&ctrl_caps, 0, sizeof(ctrl_caps));
	ctrl_caps.caps_bitmap = ZMESH_EXT_CAP_EASYMESH_R2 | ZMESH_EXT_CAP_CONTROLLER_READY |
				ZMESH_EXT_CAP_IR_DELTA | ZMESH_EXT_CAP_2PC_ROLLBACK;
	assert(zmesh_1905_build_autocfg_resp(tx, sizeof(tx), &tx_len, 20U,
					     ZMESH_1905_BAND_5G, &ctrl_caps) == ZMESH_OK);
	assert(zmesh_agent_handle_cmdu(ag, zmeshd_mac, tx, tx_len,
				       reply, sizeof(reply), &rep_len) == ZMESH_OK);
	assert(ag->proto_mode == ZMESH_PROTO_MODE_ZMESH_EXT);
	assert(ag->ext_upgrades == 1U);

	/* 2. Signed ZMesh-Ext v1 EXT_INTENT_DELTA -> applies & returns 2PC ACK */
	memset(&intent, 0, sizeof(intent));
	intent.tx_id = 88U;
	snprintf(intent.ssid, sizeof(intent.ssid), "ZMesh-Enhanced-6G");
	zmesh_cmdu_init(&w, tx, sizeof(tx), ZMESH_CMDU_VENDOR_SPECIFIC, 21U,
			ZMESH_1905_FLAG_LAST_FRAG);
	assert(zmesh_ext_put_intent(&w, &intent, ZMESH_EXT_FLAG_ACK_REQ) == ZMESH_OK);
	assert(zmesh_ext_sign_cmdu(&w, psk, sizeof(psk) - 1U, 1U, nonce) == ZMESH_OK);
	assert(zmesh_cmdu_finish(&w, &tx_len) == ZMESH_OK);

	assert(zmesh_agent_handle_cmdu(ag, zmeshd_mac, tx, tx_len,
				       reply, sizeof(reply), &rep_len) == ZMESH_OK);
	assert(strcmp(g_last_ssid, "ZMesh-Enhanced-6G") == 0);
	assert(rep_len > ZMESH_1905_HDR_LEN);
	assert(zmesh_cmdu_parse(reply, rep_len, &hdr, &tlvs) == ZMESH_OK);
	assert(zmesh_ext_find_sub(&tlvs, ZMESH_EXT_SUB_2PC_CTRL, NULL, NULL) != NULL);

	/* 3. Replay of seq=1 must be rejected */
	assert(zmesh_agent_handle_cmdu(ag, zmeshd_mac, tx, tx_len,
				       reply, sizeof(reply), &rep_len) == ZMESH_ERR_AUTH);

	/* 4. Signed 2PC ROLLBACK (seq=2) invokes rollback hook */
	memset(&rb, 0, sizeof(rb));
	rb.tx_id = 88U;
	rb.phase = ZMESH_2PC_ROLLBACK;
	zmesh_cmdu_init(&w, tx, sizeof(tx), ZMESH_CMDU_VENDOR_SPECIFIC, 22U,
			ZMESH_1905_FLAG_LAST_FRAG);
	assert(zmesh_ext_put_2pc(&w, &rb, 0U) == ZMESH_OK);
	assert(zmesh_ext_sign_cmdu(&w, psk, sizeof(psk) - 1U, 2U, nonce) == ZMESH_OK);
	assert(zmesh_cmdu_finish(&w, &tx_len) == ZMESH_OK);
	assert(zmesh_agent_handle_cmdu(ag, zmeshd_mac, tx, tx_len,
				       reply, sizeof(reply), &rep_len) == ZMESH_OK);
	assert(g_last_rollback_tx == 88U && ag->rollbacks_run == 1U);

	/* 5. Signed 0x09 ROAM_FLUSH (seq=3) flushes local VAPs while skipping new_bssid */
	{
		struct zmesh_ext_roam_flush_msg fl_msg;
		struct zmesh_client_assoc_ev cev;
		const uint8_t sta_mac[6] = { 0x66, 0x55, 0x44, 0x33, 0x22, 0x11 };
		const uint8_t peer_al[6] = { 0x02, 0x5A, 0x4D, 0xAA, 0xBB, 0xCC };
		const uint8_t bss0[6]    = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x50 };
		const uint8_t bss1[6]    = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x51 };

		/* Verify 0x0001 TLV 0x92 helper round-trip */
		assert(zmesh_1905_build_topo_notif_assoc(tx, sizeof(tx), &tx_len, 99U, ag->al_mac,
							 sta_mac, bss0, true) == ZMESH_OK);
		assert(zmesh_cmdu_parse(tx, tx_len, &hdr, &tlvs) == ZMESH_OK);
		assert(hdr.msg_type == ZMESH_CMDU_TOPO_NOTIFICATION);
		assert(zmesh_1905_parse_client_assoc_event(&tlvs, NULL, &cev) == ZMESH_OK);
		assert(cev.joined);
		assert(memcmp(cev.al_mac, ag->al_mac, 6U) == 0);
		assert(memcmp(cev.sta_mac, sta_mac, 6U) == 0);
		assert(memcmp(cev.bssid, bss0, 6U) == 0);


		ag->radio_count = 2U;
		snprintf(ag->radios[0].ifname, sizeof(ag->radios[0].ifname), "phy0-ap0");
		memcpy(ag->radios[0].bssid, bss0, 6U);
		snprintf(ag->radios[1].ifname, sizeof(ag->radios[1].ifname), "phy1-ap0");
		memcpy(ag->radios[1].bssid, bss1, 6U);
		ag->sta_count = 1U;
		memcpy(ag->stas[0].mac, sta_mac, 6U);

		memset(&fl_msg, 0, sizeof(fl_msg));
		memcpy(fl_msg.sta_mac, sta_mac, 6U);
		memcpy(fl_msg.new_owner_al, peer_al, 6U);
		memcpy(fl_msg.new_bssid, bss1, 6U);
		g_flush_calls = 0U;

		zmesh_cmdu_init(&w, tx, sizeof(tx), ZMESH_CMDU_VENDOR_SPECIFIC, 23U,
				ZMESH_1905_FLAG_LAST_FRAG);
		assert(zmesh_ext_put_roam_flush(&w, &fl_msg, 0U) == ZMESH_OK);
		assert(zmesh_ext_sign_cmdu(&w, psk, sizeof(psk) - 1U, 3U, nonce) == ZMESH_OK);
		assert(zmesh_cmdu_finish(&w, &tx_len) == ZMESH_OK);
		assert(zmesh_agent_handle_cmdu(ag, zmeshd_mac, tx, tx_len,
					       reply, sizeof(reply), &rep_len) == ZMESH_OK);
		assert(g_flush_calls == 1U);
		assert(strcmp(g_last_flushed_if, "phy0-ap0") == 0);
		assert(memcmp(g_last_flushed_sta, sta_mac, 6U) == 0);
		assert(ag->sta_count == 0U);
	}

	/* #393 counterproof: pinned controller cannot be hijacked or spoof-steered by rogue MAC */
	{
		const uint8_t rogue[6] = { 0xDE, 0xAD, 0xBE, 0xEF, 0x00, 0x01 };
		uint8_t spoof[128];
		size_t slen = 0U;
		struct zmesh_cmdu_writer sw;
		struct zmesh_roam_req_ir sroam;

		assert(zmesh_1905_build_autocfg_resp(spoof, sizeof(spoof), &slen, 30U,
						     ZMESH_1905_BAND_5G, NULL) == ZMESH_OK);
		assert(zmesh_agent_handle_cmdu(ag, rogue, spoof, slen,
					       reply, sizeof(reply), &rep_len) == ZMESH_ERR_AUTH);
		assert(memcmp(ag->controller_mac, zmeshd_mac, 6U) == 0);

		zmesh_cmdu_init(&sw, spoof, sizeof(spoof), ZMESH_CMDU_AP_AUTOCFG_RENEW, 31U,
				ZMESH_1905_FLAG_LAST_FRAG);
		assert(zmesh_cmdu_finish(&sw, &slen) == ZMESH_OK);
		assert(zmesh_agent_handle_cmdu(ag, rogue, spoof, slen,
					       reply, sizeof(reply), &rep_len) == ZMESH_ERR_AUTH);
		assert(memcmp(ag->controller_mac, zmeshd_mac, 6U) == 0);

		memset(&sroam, 0, sizeof(sroam));
		assert(zmesh_1905_build_client_steer(spoof, sizeof(spoof), &slen, 32U, &sroam) == ZMESH_OK);
		assert(zmesh_agent_handle_cmdu(ag, rogue, spoof, slen,
					       reply, sizeof(reply), &rep_len) == ZMESH_ERR_AUTH);
		assert(zmesh_agent_handle_cmdu(ag, zmeshd_mac, spoof, slen,
					       reply, sizeof(reply), &rep_len) == ZMESH_OK);

		zmesh_cmdu_init(&sw, spoof, sizeof(spoof), ZMESH_CMDU_CLIENT_ASSOC_CTRL, 33U,
				ZMESH_1905_FLAG_LAST_FRAG);
		assert(zmesh_cmdu_finish(&sw, &slen) == ZMESH_OK);
		assert(zmesh_agent_handle_cmdu(ag, rogue, spoof, slen,
					       reply, sizeof(reply), &rep_len) == ZMESH_ERR_AUTH);
		assert(zmesh_agent_handle_cmdu(ag, zmeshd_mac, spoof, slen,
					       reply, sizeof(reply), &rep_len) == ZMESH_OK);
	}

	free(ag);
	printf("[PASS] ZMesh-Ext v1 auto-upgrade + HMAC anti-replay + 2PC + 0x09 ROAM_FLUSH + #393 controller-pinning verified\n");
}

/* Feed one plain CMDU of the given type; returns what the agent answered */
static zmesh_err_t feed_cmdu(struct zmesh_agent_ctx *ag, const uint8_t src[6], uint16_t type)
{
	static uint16_t mid = 500U;
	uint8_t tx[256], reply[1536];
	size_t tx_len = 0U, rep_len = 0U;
	struct zmesh_cmdu_writer w;
	struct zmesh_roam_req_ir roam;

	mid++;
	if (type == ZMESH_CMDU_AP_AUTOCFG_RESP) {
		assert(zmesh_1905_build_autocfg_resp(tx, sizeof(tx), &tx_len, mid,
						     ZMESH_1905_BAND_5G, NULL) == ZMESH_OK);
	} else if (type == ZMESH_CMDU_AP_AUTOCFG_RENEW) {
		assert(zmesh_1905_build_autocfg_renew(tx, sizeof(tx), &tx_len, mid, src,
						      ZMESH_1905_BAND_5G) == ZMESH_OK);
	} else if (type == ZMESH_CMDU_TOPO_DISCOVERY) {
		assert(zmesh_1905_build_discovery(tx, sizeof(tx), &tx_len, mid,
						  src, src, NULL) == ZMESH_OK);
	} else if (type == ZMESH_CMDU_CLIENT_STEER_REQ) {
		memset(&roam, 0, sizeof(roam));
		assert(zmesh_1905_build_client_steer(tx, sizeof(tx), &tx_len, mid,
						     &roam) == ZMESH_OK);
	} else {
		zmesh_cmdu_init(&w, tx, sizeof(tx), type, mid, ZMESH_1905_FLAG_LAST_FRAG);
		assert(zmesh_cmdu_finish(&w, &tx_len) == ZMESH_OK);
	}
	return zmesh_agent_handle_cmdu(ag, src, tx, tx_len, reply, sizeof(reply), &rep_len);
}

static void assert_only_pinned(struct zmesh_agent_ctx *ag, const uint8_t pinned[6],
			       const uint8_t other[6])
{
	static const uint16_t types[] = {
		ZMESH_CMDU_AP_AUTOCFG_RESP, ZMESH_CMDU_AP_AUTOCFG_RENEW,
		ZMESH_CMDU_CLIENT_STEER_REQ, ZMESH_CMDU_CLIENT_ASSOC_CTRL,
	};
	size_t i;

	for (i = 0U; i < sizeof(types) / sizeof(types[0]); ++i) {
		assert(feed_cmdu(ag, other, types[i]) == ZMESH_ERR_AUTH);
		assert(memcmp(ag->controller_mac, pinned, 6U) == 0);
	}
}

static void test_controller_pin_timeout(void)
{
	struct zmesh_agent_ctx *ag = calloc(1U, sizeof(*ag));
	const uint8_t ctrl_a[6] = { 0x02, 0x00, 0x5E, 0x00, 0x00, 0x0A };
	const uint8_t ctrl_b[6] = { 0x02, 0x00, 0x5E, 0x00, 0x00, 0x0B };
	const uint8_t psk[] = "pair-secret-2026";
	const uint64_t T = ZMESH_AGENT_CTRL_PIN_TIMEOUT_MS;
	uint64_t seen;

	assert(ag != NULL);
	zmesh_agent_init(ag, "br-lan", "/tmp/zmesh-agent");
	assert(zmesh_agent_register_backend(ag, &g_mock_backend) == ZMESH_OK);

	/* Nothing pinned: the timeout has nothing to act on */
	zmesh_agent_tick(ag, zmesh_mono_ms() + 10ULL * T);
	assert(!ag->controller_pinned && !ag->controller_pin_stale);

	/* Pin A; B is rejected, also right before the timeout */
	assert(feed_cmdu(ag, ctrl_a, ZMESH_CMDU_AP_AUTOCFG_RESP) == ZMESH_OK);
	assert(ag->controller_pinned && memcmp(ag->controller_mac, ctrl_a, 6U) == 0);
	assert_only_pinned(ag, ctrl_a, ctrl_b);
	seen = ag->controller_seen_ms;
	zmesh_agent_tick(ag, seen + T - 1ULL);
	assert(!ag->controller_pin_stale);
	assert_only_pinned(ag, ctrl_a, ctrl_b);

	/* Frames from B do not keep the pin of A alive */
	(void)feed_cmdu(ag, ctrl_b, ZMESH_CMDU_TOPO_DISCOVERY);
	assert(ag->controller_seen_ms == seen);

	/* A silent past the timeout, then back with a discovery: live again */
	zmesh_agent_tick(ag, seen + T);
	assert(ag->controller_pin_stale);
	assert(feed_cmdu(ag, ctrl_a, ZMESH_CMDU_TOPO_DISCOVERY) == ZMESH_OK);
	assert(!ag->controller_pin_stale);
	assert_only_pinned(ag, ctrl_a, ctrl_b);

	/* Stale: A can still steer; B cannot steer until it has taken the pin over */
	zmesh_agent_tick(ag, ag->controller_seen_ms + T);
	assert(feed_cmdu(ag, ctrl_b, ZMESH_CMDU_CLIENT_STEER_REQ) == ZMESH_ERR_AUTH);
	assert(feed_cmdu(ag, ctrl_b, ZMESH_CMDU_CLIENT_ASSOC_CTRL) == ZMESH_ERR_AUTH);
	assert(ag->controller_pin_stale);
	assert(feed_cmdu(ag, ctrl_a, ZMESH_CMDU_CLIENT_STEER_REQ) == ZMESH_OK);
	assert(!ag->controller_pin_stale);

	/* Takeover by Response; now A is the one rejected */
	zmesh_agent_tick(ag, ag->controller_seen_ms + T);
	assert(feed_cmdu(ag, ctrl_b, ZMESH_CMDU_AP_AUTOCFG_RESP) == ZMESH_OK);
	assert(memcmp(ag->controller_mac, ctrl_b, 6U) == 0 && !ag->controller_pin_stale);
	assert(feed_cmdu(ag, ctrl_b, ZMESH_CMDU_CLIENT_STEER_REQ) == ZMESH_OK);
	assert_only_pinned(ag, ctrl_b, ctrl_a);

	/* Takeover by Renew after an explicit release (role reset) */
	zmesh_agent_expire_controller_pin(ag);
	assert(feed_cmdu(ag, ctrl_a, ZMESH_CMDU_AP_AUTOCFG_RENEW) == ZMESH_OK);
	assert(memcmp(ag->controller_mac, ctrl_a, 6U) == 0);
	assert_only_pinned(ag, ctrl_a, ctrl_b);

	/* With a pairing key an unsigned vendor frame does not keep the pin alive */
	zmesh_agent_set_psk(ag, psk, sizeof(psk) - 1U);
	zmesh_agent_tick(ag, ag->controller_seen_ms + T);
	assert(ag->controller_pin_stale);
	assert(feed_cmdu(ag, ctrl_a, ZMESH_CMDU_VENDOR_SPECIFIC) != ZMESH_OK);
	assert(ag->controller_pin_stale);

	free(ag);
	printf("[PASS] Controller pin: live pin rejects others, silent controller can be replaced\n");
}

#ifndef ZMESH_NO_WSC
/* A Renew and its M2: one WSC run, and no Search during or after it */
static void test_renew_one_wsc(void)
{
	struct zmesh_agent_ctx *ag = calloc(1U, sizeof(*ag));
	struct zmesh_wsc_session *reg = calloc(1U, sizeof(*reg));
	const uint8_t ctrl[6] = { 0x02, 0x00, 0x5E, 0x00, 0x00, 0x0A };
	uint8_t tx[1536], reply[1536];
	size_t tx_len = 0U, rep_len = 0U;
	struct zmesh_intent_ir in;
	struct zmesh_cmdu_hdr hdr;
	struct zmesh_tlv_index tlvs;
	const struct zmesh_tlv_span *wsc;
	uint64_t applied;
	char log_buf[128];

	assert(ag != NULL && reg != NULL);
	memset(&in, 0, sizeof(in));
	(void)snprintf(in.ssid, sizeof(in.ssid), "Mesh-Test");
	(void)snprintf(in.passphrase, sizeof(in.passphrase), "mesh-test-key");
	in.akm_mask = ZMESH_AKM_PSK2;
	zmesh_agent_init(ag, "br-lan", "/tmp/zmesh-agent");
	assert(zmesh_agent_register_backend(ag, &g_mock_backend) == ZMESH_OK);
	assert(zmesh_agent_apply_intent(ag, &in, log_buf, sizeof(log_buf)) == ZMESH_OK);
	applied = ag->intents_applied;

	/* The first Renew of the pair gets the M1, the second one nothing */
	assert(zmesh_1905_build_autocfg_renew(tx, sizeof(tx), &tx_len, 30U, ctrl,
					      ZMESH_1905_BAND_24G) == ZMESH_OK);
	assert(zmesh_agent_handle_cmdu(ag, ctrl, tx, tx_len, reply, sizeof(reply),
				       &rep_len) == ZMESH_OK);
	assert(zmesh_cmdu_parse(reply, rep_len, &hdr, &tlvs) == ZMESH_OK);
	assert(hdr.msg_type == ZMESH_CMDU_AP_AUTOCFG_WSC);
	wsc = zmesh_tlv_find(&tlvs, ZMESH_TLV_WSC);
	assert(wsc && zmesh_wsc_parse_m1_tlv(wsc->val, wsc->len, reg) == ZMESH_OK);
	assert(!zmesh_agent_search_due(ag, zmesh_mono_ms()));
	assert(zmesh_1905_build_autocfg_renew(tx, sizeof(tx), &tx_len, 31U, ctrl,
					      ZMESH_1905_BAND_5G) == ZMESH_OK);
	assert(zmesh_agent_handle_cmdu(ag, ctrl, tx, tx_len, reply, sizeof(reply),
				       &rep_len) == ZMESH_OK && rep_len == 0U);
	assert(!zmesh_agent_search_due(ag, zmesh_mono_ms()));

	(void)snprintf(in.ssid, sizeof(in.ssid), "Mesh-New");
	assert(zmesh_wsc_build_m2_cmdu(reg, ctrl, &in, 32U, NULL, tx, sizeof(tx),
				       &tx_len) == ZMESH_OK);
	assert(zmesh_agent_handle_cmdu(ag, ctrl, tx, tx_len, reply, sizeof(reply),
				       &rep_len) == ZMESH_OK && rep_len == 0U);
	assert(ag->intents_applied == applied + 1U && strcmp(g_last_ssid, "Mesh-New") == 0);
	assert(!zmesh_agent_needs_search(ag));
	assert(!zmesh_agent_search_due(ag, zmesh_mono_ms() + 60000ULL));

	zmesh_wsc_session_clear(reg);
	free(reg);
	free(ag);
	printf("[PASS] Renew: one WSC run, no Search next to it\n");
}
#endif

/*
 * Search goes on until a config arrived from the pinned controller. A
 * replacement that sent its only Renew while the old pin was live would never
 * be asked otherwise, nor the controller of an agent that rejoins after an
 * unbind.
 */
static void test_needs_search(void)
{
	struct zmesh_agent_ctx *ag = calloc(1U, sizeof(*ag));
	const uint8_t ctrl_a[6] = { 0x02, 0x00, 0x5E, 0x00, 0x00, 0x0A };
	const uint8_t ctrl_b[6] = { 0x02, 0x00, 0x5E, 0x00, 0x00, 0x0B };
	const uint64_t T = ZMESH_AGENT_CTRL_PIN_TIMEOUT_MS;
	struct zmesh_intent_ir in;
	char log_buf[128];

	assert(ag != NULL);
	memset(&in, 0, sizeof(in));
	(void)snprintf(in.ssid, sizeof(in.ssid), "Mesh-Test");
	(void)snprintf(in.passphrase, sizeof(in.passphrase), "mesh-test-key");
	in.akm_mask = ZMESH_AKM_PSK2;
	assert(!zmesh_agent_needs_search(NULL));
	zmesh_agent_init(ag, "br-lan", "/tmp/zmesh-agent");
	assert(zmesh_agent_register_backend(ag, &g_mock_backend) == ZMESH_OK);

	assert(zmesh_agent_needs_search(ag));
	assert(feed_cmdu(ag, ctrl_a, ZMESH_CMDU_AP_AUTOCFG_RESP) == ZMESH_OK);
	assert(zmesh_agent_needs_search(ag));
	assert(zmesh_agent_apply_intent(ag, &in, log_buf, sizeof(log_buf)) == ZMESH_OK);
	assert(!zmesh_agent_needs_search(ag));

	/* The Renew of B comes too early; A stays silent */
	assert(feed_cmdu(ag, ctrl_b, ZMESH_CMDU_AP_AUTOCFG_RENEW) == ZMESH_ERR_AUTH);
	assert(!zmesh_agent_needs_search(ag));
	zmesh_agent_tick(ag, ag->controller_seen_ms + T);
	assert(zmesh_agent_needs_search(ag));

	/* A back: its config may have changed meanwhile, ask until one arrived */
	assert(feed_cmdu(ag, ctrl_a, ZMESH_CMDU_TOPO_DISCOVERY) == ZMESH_OK);
	assert(!ag->controller_pin_stale && zmesh_agent_needs_search(ag));
	assert(feed_cmdu(ag, ctrl_a, ZMESH_CMDU_TOPO_DISCOVERY) == ZMESH_OK);
	assert(zmesh_agent_needs_search(ag));
	assert_only_pinned(ag, ctrl_a, ctrl_b);
	assert(zmesh_agent_apply_intent(ag, &in, log_buf, sizeof(log_buf)) == ZMESH_OK);
	assert(!zmesh_agent_needs_search(ag));

	/* The same, but A never hands out a config: given up after a while */
	zmesh_agent_tick(ag, ag->controller_seen_ms + T);
	assert(feed_cmdu(ag, ctrl_a, ZMESH_CMDU_TOPO_DISCOVERY) == ZMESH_OK);
	zmesh_agent_tick(ag, ag->config_due_ms + ZMESH_AGENT_CONFIG_DUE_MS - 1ULL);
	assert(zmesh_agent_needs_search(ag));
	zmesh_agent_tick(ag, ag->config_due_ms + ZMESH_AGENT_CONFIG_DUE_MS);
	assert(!ag->controller_pin_stale && !zmesh_agent_needs_search(ag));

	/* A short gap (pin never stale) leaves nothing to ask for */
	zmesh_agent_tick(ag, ag->controller_seen_ms + T - 1ULL);
	assert(feed_cmdu(ag, ctrl_a, ZMESH_CMDU_TOPO_DISCOVERY) == ZMESH_OK);
	assert(!zmesh_agent_needs_search(ag));

	/* A Renew of A: the M1 or M2 after it may get lost */
	assert(feed_cmdu(ag, ctrl_a, ZMESH_CMDU_AP_AUTOCFG_RENEW) == ZMESH_OK);
	assert(zmesh_agent_needs_search(ag));
#ifndef ZMESH_NO_WSC
	/* ... but no Search while the M2 may still come */
	assert(ag->wsc.active && ag->wsc_inflight_until_ms != 0ULL);
	assert(!zmesh_agent_search_due(ag, ag->wsc_inflight_until_ms - 1ULL));
	assert(zmesh_agent_search_due(ag, ag->wsc_inflight_until_ms));
#else
	assert(zmesh_agent_search_due(ag, zmesh_mono_ms()));
#endif

	/* An FT change re-applies the names we had: still waiting */
	{
		uint8_t tx[256], reply[256];
		size_t tx_len = 0U, rep_len = 0U;
		uint64_t applied = ag->intents_applied;
		struct zmesh_ext_ft_config_msg ftc;
		struct zmesh_cmdu_writer w;

		(void)snprintf(ag->current_intent.ssid, sizeof(ag->current_intent.ssid), "Old");
		memset(&ftc, 0, sizeof(ftc));
		ftc.enable = true;
		ftc.mdid = 0x1234U;
		zmesh_cmdu_init(&w, tx, sizeof(tx), ZMESH_CMDU_VENDOR_SPECIFIC, 900U,
				ZMESH_1905_FLAG_LAST_FRAG);
		assert(zmesh_ext_put_ft_config(&w, &ftc, 0U) == ZMESH_OK);
		assert(zmesh_cmdu_finish(&w, &tx_len) == ZMESH_OK);
		assert(zmesh_agent_handle_cmdu(ag, ctrl_a, tx, tx_len, reply,
					       sizeof(reply), &rep_len) == ZMESH_OK);
		assert(ag->intents_applied == applied + 1U);
		assert(zmesh_agent_needs_search(ag));
	}
	assert(zmesh_agent_apply_intent(ag, &in, log_buf, sizeof(log_buf)) == ZMESH_OK);
	assert(!zmesh_agent_needs_search(ag));

	/* B answers the Search: until its config is applied, go on asking */
	zmesh_agent_tick(ag, ag->controller_seen_ms + T);
	assert(feed_cmdu(ag, ctrl_b, ZMESH_CMDU_AP_AUTOCFG_RESP) == ZMESH_OK);
	assert(!ag->controller_pin_stale && zmesh_agent_needs_search(ag));
	assert_only_pinned(ag, ctrl_b, ctrl_a);
	assert(zmesh_agent_apply_intent(ag, &in, log_buf, sizeof(log_buf)) == ZMESH_OK);
	assert(!zmesh_agent_needs_search(ag));

	/* Yield (unbind) and rejoin: also when B is heard before it answers */
	zmesh_agent_release_controller(ag);
	assert(ag->controller_pin_stale && zmesh_agent_needs_search(ag));
	assert(feed_cmdu(ag, ctrl_b, ZMESH_CMDU_TOPO_DISCOVERY) == ZMESH_OK);
	assert(!ag->controller_pin_stale && zmesh_agent_needs_search(ag));
	assert(zmesh_agent_apply_intent(ag, &in, log_buf, sizeof(log_buf)) == ZMESH_OK);
	assert(!zmesh_agent_needs_search(ag));

	free(ag);
	printf("[PASS] Search until the pinned controller has sent a config\n");
}

static struct zmesh_intent_ir g_split_seen[4];
static size_t g_split_seen_cnt = 0U;

static zmesh_err_t split_mock_apply(const struct zmesh_intent_ir *in,
				    char *log_buf, size_t log_sz)
{
	if (g_split_seen_cnt < 4U)
		g_split_seen[g_split_seen_cnt++] = *in;
	if (log_buf && log_sz > 0U)
		(void)snprintf(log_buf, log_sz, "split-ok:%s", in->ssid);
	return ZMESH_OK;
}

static zmesh_err_t split_mock_confirm(uint32_t tx_id, char *log_buf, size_t log_sz)
{
	(void)tx_id;
	if (log_buf && log_sz > 0U)
		(void)snprintf(log_buf, log_sz, "split-confirm");
	return ZMESH_OK;
}

#ifndef ZMESH_NO_WSC
static zmesh_err_t g_split_rc[2];

static zmesh_err_t split_mock_apply_rc(const struct zmesh_intent_ir *in,
				       char *log_buf, size_t log_sz)
{
	(void)split_mock_apply(in, log_buf, log_sz);
	return g_split_rc[(in->band_mask == 0x02U) ? 1 : 0];
}

/* The M2 builder here names no band: add RF Bands and authenticate again */
static uint16_t m2_add_band(const struct zmesh_wsc_session *reg, uint8_t band,
			    const struct zmesh_tlv_span *m2, uint8_t *out, size_t cap)
{
	const uint8_t rf[5] = { 0x10, 0x3C, 0x00, 0x01, band };
	size_t n = (size_t)m2->len - 12U;	/* the Authenticator is the last attribute */
	struct zmesh_span spans[2];
	uint8_t tag[ZMESH_HASH256_BYTES];

	assert(m2->len > 12U && n + sizeof(rf) + 12U <= cap);
	assert(m2->val[n] == 0x10U && m2->val[n + 1U] == 0x05U);
	memcpy(out, m2->val, n);
	memcpy(out + n, rf, sizeof(rf));
	memcpy(out + n + sizeof(rf), m2->val + n, 4U);
	n += sizeof(rf);
	spans[0].ptr = reg->m1_raw;
	spans[0].n   = reg->m1_len;
	spans[1].ptr = out;
	spans[1].n   = n;
	zmesh_mac256_spans(reg->auth_key, sizeof(reg->auth_key), spans, 2U, tag);
	memcpy(out + n + 4U, tag, 8U);
	return (uint16_t)(n + 12U);
}

/* Renew, M1, and an M2 with one WSC TLV per band */
static void split_renew(struct zmesh_agent_ctx *ag, const uint8_t ctrl[6],
			const char *ssid_2g, const char *ssid_5g)
{
	static uint8_t tx[4096], m2[2048], band_m2[1024], reply[1536];
	struct zmesh_wsc_session *reg = calloc(1U, sizeof(*reg));
	size_t tx_len = 0U, m2_len = 0U, rep_len = 0U;
	struct zmesh_tlv_index tlvs;
	const struct zmesh_tlv_span *wsc;
	struct zmesh_cmdu_writer w;
	struct zmesh_cmdu_hdr hdr;
	struct zmesh_intent_ir in;
	uint8_t b;

	assert(reg != NULL);
	assert(zmesh_1905_build_autocfg_renew(tx, sizeof(tx), &tx_len, 40U, ctrl,
					      ZMESH_1905_BAND_24G) == ZMESH_OK);
	assert(zmesh_agent_handle_cmdu(ag, ctrl, tx, tx_len, reply, sizeof(reply),
				       &rep_len) == ZMESH_OK);
	assert(zmesh_cmdu_parse(reply, rep_len, &hdr, &tlvs) == ZMESH_OK);
	wsc = zmesh_tlv_find(&tlvs, ZMESH_TLV_WSC);
	assert(wsc && zmesh_wsc_parse_m1_tlv(wsc->val, wsc->len, reg) == ZMESH_OK);

	zmesh_cmdu_init(&w, tx, sizeof(tx), ZMESH_CMDU_AP_AUTOCFG_WSC, 41U,
			ZMESH_1905_FLAG_LAST_FRAG);
	for (b = 0U; b < 2U; ++b) {
		memset(&in, 0, sizeof(in));
		(void)snprintf(in.ssid, sizeof(in.ssid), "%s", b ? ssid_5g : ssid_2g);
		(void)snprintf(in.passphrase, sizeof(in.passphrase), "mesh-test-key");
		in.akm_mask = ZMESH_AKM_PSK2;
		assert(zmesh_wsc_build_m2_cmdu(reg, ctrl, &in, 41U, NULL, m2, sizeof(m2),
					       &m2_len) == ZMESH_OK);
		assert(zmesh_cmdu_parse(m2, m2_len, &hdr, &tlvs) == ZMESH_OK);
		wsc = zmesh_tlv_find(&tlvs, ZMESH_TLV_WSC);
		assert(wsc != NULL);
		m2_len = m2_add_band(reg, (uint8_t)(1U << b), wsc, band_m2, sizeof(band_m2));
		assert(zmesh_cmdu_put_tlv(&w, ZMESH_TLV_WSC, band_m2,
					  (uint16_t)m2_len) == ZMESH_OK);
	}
	assert(zmesh_cmdu_finish(&w, &tx_len) == ZMESH_OK);
	g_split_seen_cnt = 0U;
	assert(zmesh_agent_handle_cmdu(ag, ctrl, tx, tx_len, reply, sizeof(reply),
				       &rep_len) == ZMESH_OK);
	assert(g_split_seen_cnt == 2U);
	assert(g_split_seen[0].band_mask == 0x01U && g_split_seen[1].band_mask == 0x02U);
	assert(strcmp(g_split_seen[0].ssid, ssid_2g) == 0);
	assert(strcmp(g_split_seen[1].ssid, ssid_5g) == 0);
	zmesh_wsc_session_clear(reg);
	free(reg);
}

/* The per-band state and "config fetched" agree after a repeated Renew */
static void test_split_band_renew(void)
{
	struct zmesh_agent_ctx *ag = calloc(1U, sizeof(*ag));
	struct zmesh_agent_backend_ops ops = g_mock_backend;
	const uint8_t ctrl[6] = { 0x02, 0x00, 0x5E, 0x00, 0x00, 0x0A };
	struct zmesh_intent_ir seen[2];
	uint64_t due_ms;
	size_t b;

	assert(ag != NULL);
	ops.apply_intent = split_mock_apply_rc;
	ops.confirm_2pc = split_mock_confirm;
	zmesh_agent_init(ag, "br-lan", "/tmp/zmesh-agent");
	assert(zmesh_agent_register_backend(ag, &ops) == ZMESH_OK);

	split_renew(ag, ctrl, "Home-2G", "Home-5G");
	assert(ag->configured && !zmesh_agent_needs_search(ag));

	/* The same again after an FT change: each band gets the very same config */
	for (b = 0U; b < 2U; ++b) {
		ag->band_intents[b].roam_11r = true;
		ag->band_intents[b].mdid = 0x1234U;
	}
	ag->current_intent.roam_11r = true;
	ag->current_intent.mdid = 0x1234U;
	memcpy(seen, ag->band_intents, sizeof(seen));
	split_renew(ag, ctrl, "Home-2G", "Home-5G");
	assert(!zmesh_agent_needs_search(ag));
	assert(ag->band_intent_valid[0] && ag->band_intent_valid[1] && !ag->band_intent_valid[2]);
	for (b = 0U; b < 2U; ++b) {
		seen[b].tx_id = ag->band_intents[b].tx_id;
		assert(memcmp(&seen[b], &ag->band_intents[b], sizeof(seen[b])) == 0);
		assert(memcmp(&seen[b], &g_split_seen[b], sizeof(seen[b])) == 0);
	}

	/* One band fails, first or last: not fetched, and the two minutes run on */
	for (b = 0U; b < 2U; ++b) {
		g_split_rc[b] = ZMESH_ERR_IO;
		split_renew(ag, ctrl, "New-2G", "New-5G");
		assert(zmesh_agent_needs_search(ag));
		due_ms = ag->config_due_ms;
		zmesh_agent_tick(ag, due_ms + ZMESH_AGENT_CONFIG_DUE_MS);
		assert(!zmesh_agent_needs_search(ag));
		g_split_rc[b] = ZMESH_OK;
	}
	split_renew(ag, ctrl, "New-2G", "New-5G");
	assert(!zmesh_agent_needs_search(ag));

	/* A band this unit has no radio for is nothing to ask for again */
	g_split_rc[1] = ZMESH_ERR_NOENT;
	split_renew(ag, ctrl, "New-2G", "New-5G");
	assert(!zmesh_agent_needs_search(ag));
	g_split_rc[1] = ZMESH_OK;

	free(ag);
	printf("[PASS] Split-band Renew: same config per band, a failed band is asked for again\n");
}
#endif

static void test_split_band_ft_reapply(void)
{
	struct zmesh_agent_ctx *ag = calloc(1U, sizeof(*ag));
	struct zmesh_agent_backend_ops ops;
	const uint8_t ctrl_mac[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x66 };
	const uint8_t nonce[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
	struct zmesh_cmdu_writer w;
	struct zmesh_ext_ft_config_msg ftc;
	uint8_t cmdu[512], reply[512];
	size_t clen = 0U, rlen = 0U;
	const uint8_t psk[] = "zmesh-split-ft-psk";

	assert(ag != NULL);
	ops = g_mock_backend;
	ops.name = "split-mock";
	ops.apply_intent = split_mock_apply;
	ops.confirm_2pc = split_mock_confirm;

	g_split_seen_cnt = 0U;
	memset(g_split_seen, 0, sizeof(g_split_seen));

	zmesh_agent_init(ag, "br-lan", "/tmp");
	zmesh_agent_set_psk(ag, psk, sizeof(psk) - 1U);
	assert(zmesh_agent_register_backend(ag, &ops) == ZMESH_OK);

	/* Seed per-band intents (as populated by per-band WSC M2) */
	ag->configured = true;
	ag->band_intent_valid[0] = true;
	ag->band_intents[0].band_mask = 0x01U;
	(void)snprintf(ag->band_intents[0].ssid, sizeof(ag->band_intents[0].ssid), "Home-2G");
	(void)snprintf(ag->band_intents[0].passphrase, sizeof(ag->band_intents[0].passphrase), "Pass2G12345");
	ag->band_intents[0].akm_mask = ZMESH_AKM_PSK2_SAE;
	ag->band_intents[0].mdid = 0x5A4DU;

	ag->band_intent_valid[1] = true;
	ag->band_intents[1].band_mask = 0x02U;
	(void)snprintf(ag->band_intents[1].ssid, sizeof(ag->band_intents[1].ssid), "Home-5G");
	(void)snprintf(ag->band_intents[1].passphrase, sizeof(ag->band_intents[1].passphrase), "Pass5G12345");
	ag->band_intents[1].akm_mask = ZMESH_AKM_PSK2_SAE;
	ag->band_intents[1].mdid = 0x5A4DU;
	ag->current_intent = ag->band_intents[1];

	/* Standalone 0x0B FT toggle must re-apply BOTH 2.4G and 5G with distinct SSIDs */
	memset(&ftc, 0, sizeof(ftc));
	ftc.enable = true;
	ftc.mdid = 0x1234U;
	zmesh_cmdu_init(&w, cmdu, sizeof(cmdu), ZMESH_CMDU_VENDOR_SPECIFIC,
			103U, ZMESH_1905_FLAG_LAST_FRAG);
	assert(zmesh_ext_put_ft_config(&w, &ftc, 0U) == ZMESH_OK);
	assert(zmesh_ext_sign_cmdu(&w, psk, sizeof(psk) - 1U, 3U, nonce) == ZMESH_OK);
	assert(zmesh_cmdu_finish(&w, &clen) == ZMESH_OK);
	assert(zmesh_agent_handle_cmdu(ag, ctrl_mac, cmdu, clen,
				       reply, sizeof(reply), &rlen) == ZMESH_OK);

	assert(g_split_seen_cnt == 2U);
	assert(g_split_seen[0].band_mask == 0x01U);
	assert(strcmp(g_split_seen[0].ssid, "Home-2G") == 0);
	assert(g_split_seen[0].roam_11r && g_split_seen[0].mdid == 0x1234U);
	assert(g_split_seen[1].band_mask == 0x02U);
	assert(strcmp(g_split_seen[1].ssid, "Home-5G") == 0);
	assert(g_split_seen[1].roam_11r && g_split_seen[1].mdid == 0x1234U);

	/* These are the names we had: a config that is due stays due */
	ag->config_due = true;
	ag->config_due_ms = zmesh_mono_ms();
	ftc.mdid = 0x4321U;
	zmesh_cmdu_init(&w, cmdu, sizeof(cmdu), ZMESH_CMDU_VENDOR_SPECIFIC,
			104U, ZMESH_1905_FLAG_LAST_FRAG);
	assert(zmesh_ext_put_ft_config(&w, &ftc, 0U) == ZMESH_OK);
	assert(zmesh_ext_sign_cmdu(&w, psk, sizeof(psk) - 1U, 4U, nonce) == ZMESH_OK);
	assert(zmesh_cmdu_finish(&w, &clen) == ZMESH_OK);
	assert(zmesh_agent_handle_cmdu(ag, ctrl_mac, cmdu, clen,
				       reply, sizeof(reply), &rlen) == ZMESH_OK);
	assert(g_split_seen_cnt == 4U && zmesh_agent_needs_search(ag));

	free(ag);
	printf("[PASS] Split-band per-band intent tracking across 0x0B FT toggle\n");
}

int main(void)
{
	test_zero_backend_base();
	test_commercial_easymesh_interop();
	test_zmesh_ext_auto_upgrade_and_2pc();
	test_controller_pin_timeout();
	test_needs_search();
#ifndef ZMESH_NO_WSC
	test_renew_one_wsc();
#endif
	test_split_band_ft_reapply();
#ifndef ZMESH_NO_WSC
	test_split_band_renew();
#endif
	printf("[PASS] All zmesh-agent tests passed!\n");
	return 0;
}
