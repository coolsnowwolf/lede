/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * proto_zte_oem.c — ZTE OEM EasyMesh Extension Translator (OUI 00:19:C6)
 * Wire format: IEEE 1905.1 TLV 0x0B -> OUI(00:19:C6) | ver(01/02) | b/s | cls | sub
 * Strictly wire-level protocol translator (zero SoC/NPU dependency).
 */
#include "zmesh_1905.h"
#include "zmesh_mod_abi.h"

#include <stdio.h>
#include <string.h>

static const uint8_t ZTE_OUI[3] = { 0x00, 0x19, 0xC6 };
static uint16_t g_zte_mid = 200U;

static bool is_zml2_payload(const struct zmesh_tlv_span *vt)
{
	return vt && vt->len >= 7U && memcmp(vt->val + 3, "ZML2", 4U) == 0;
}

static int zte_oem_match(const struct zmesh_rx_frame *rx)
{
	const struct zmesh_tlv_span *vt;

	if (!rx || rx->ethertype != ZMESH_ETH_P_1905)
		return 0;
	if (rx->tlvs) {
		vt = zmesh_tlv_find_vendor(rx->tlvs, ZTE_OUI);
		if (vt && !is_zml2_payload(vt))
			return 90;
	}
	if (rx->has_oui && memcmp(rx->oui, ZTE_OUI, 3U) == 0) {
		if (rx->payload_len >= 7U && rx->payload &&
		    memcmp(rx->payload + 3, "ZML2", 4U) == 0)
			return 0;
		return 90;
	}
	return 0;
}

static zmesh_err_t zte_oem_decode(const struct zmesh_rx_frame *rx,
				  struct zmesh_ir_event *ev)
{
	const struct zmesh_tlv_span *al, *vt;
	uint8_t ver = 0U, cls = 0U;

	if (!rx || !ev)
		return ZMESH_ERR_INVAL;
	memset(ev, 0, sizeof(*ev));
	memcpy(ev->src_mac, rx->src_mac, 6U);
	memcpy(ev->node.al_mac, rx->src_mac, 6U);

	if (rx->tlvs) {
		al = zmesh_tlv_find(rx->tlvs, ZMESH_TLV_AL_MAC);
		if (al && al->len >= 6U)
			memcpy(ev->node.al_mac, al->val, 6U);
		vt = zmesh_tlv_find_vendor(rx->tlvs, ZTE_OUI);
		if (vt && vt->len >= 6U) {
			ver = vt->val[3];
			cls = vt->val[5];
		}
		zmesh_1905_extract_topo_tlvs(rx->tlvs, &ev->node);
	}

	ev->kind = (rx->msg_type == ZMESH_CMDU_VENDOR_SPECIFIC) ?
		   ZMESH_IR_EV_OEM_TELEMETRY : ZMESH_IR_EV_NODE_SEEN;
	(void)snprintf(ev->source_proto, sizeof(ev->source_proto), "zte_oem");
	(void)snprintf(ev->node.vendor, sizeof(ev->node.vendor), "ZTE");
	if (!ev->node.model[0])
		(void)snprintf(ev->node.model, sizeof(ev->node.model), "ZTE-OEM-v%u", (unsigned)ver);
	(void)snprintf(ev->node.proto_id, sizeof(ev->node.proto_id), "zte_oem");
	ev->node.role = ZMESH_ROLE_AGENT;
	ev->node.light_state = -1;
	ev->node.caps_mask |= ZMESH_CAP_STEER;
	ev->node.backhaul = ZMESH_LINK_WIRED;
	ev->node.online = true;
	ev->node.last_seen_ms = zmesh_mono_ms();
	(void)snprintf(ev->summary, sizeof(ev->summary),
		       "ZTE OEM 00:19:C6 CMDU 0x%04x v%u cls 0x%02x",
		       (unsigned)rx->msg_type, (unsigned)ver, (unsigned)cls);
	return ZMESH_OK;
}

static zmesh_err_t zte_oem_lower_intent(const struct zmesh_node_ir *target,
					const struct zmesh_intent_ir *intent,
					struct zmesh_tx_frame *tx_out)
{
	struct zmesh_cmdu_writer w;
	uint8_t body[64];
	size_t slen;

	if (!target || !intent || !tx_out)
		return ZMESH_ERR_INVAL;
	memset(tx_out, 0, sizeof(*tx_out));
	tx_out->ethertype = ZMESH_ETH_P_1905;
	memcpy(tx_out->dst_mac, target->al_mac, 6U);

	slen = strnlen(intent->ssid, 32U);
	/* ZTE OEM v2 class 0x07 sub 0x4A wireless sync descriptor */
	body[0] = 0x02U; /* version 2 */
	body[1] = 0x00U;
	body[2] = 0x07U; /* class 0x07 */
	body[3] = 0x4AU; /* sub 0x4A */
	body[4] = (uint8_t)slen;
	if (slen > 0U)
		memcpy(body + 5, intent->ssid, slen);

	zmesh_cmdu_init(&w, tx_out->buf, sizeof(tx_out->buf),
			ZMESH_CMDU_VENDOR_SPECIFIC, g_zte_mid++, ZMESH_1905_FLAG_LAST_FRAG);
	(void)zmesh_cmdu_put_vendor_tlv(&w, ZTE_OUI, body, (uint16_t)(5U + slen));
	return zmesh_cmdu_finish(&w, &tx_out->len);
}

static zmesh_err_t zte_oem_lower_roam(const struct zmesh_node_ir *target,
				      const struct zmesh_roam_req_ir *req,
				      struct zmesh_tx_frame *tx_out)
{
	struct zmesh_roam_req_ir safe_req;
	uint8_t r;

	if (!target || !req || !tx_out)
		return ZMESH_ERR_INVAL;
	safe_req = *req;
	/* FG-ZRM-10 / R-RM064: Never send ASCII ruid ("MAP5GL") as src_bssid to ZX279201 mapd */
	if (!zmesh_is_verified_unicast_bssid(safe_req.src_bssid)) {
		bool filled = false;
		for (r = 0U; r < target->radio_count && r < ZMESH_MAX_RADIOS; ++r) {
			if (target->radios[r].bssid_verified &&
			    zmesh_is_verified_unicast_bssid(target->radios[r].bssid)) {
				memcpy(safe_req.src_bssid, target->radios[r].bssid, 6U);
				filled = true;
				break;
			}
		}
		if (!filled && !zmesh_mac_is_zero(req->src_bssid))
			return ZMESH_ERR_INVAL;
	}
	memset(tx_out, 0, sizeof(*tx_out));
	tx_out->ethertype = ZMESH_ETH_P_1905;
	memcpy(tx_out->dst_mac, target->al_mac, 6U);
	return zmesh_1905_build_client_steer(tx_out->buf, sizeof(tx_out->buf), &tx_out->len,
					     g_zte_mid++, &safe_req);
}

static const struct zmesh_proto_ops g_zte_oem_ops = {
	.match_frame  = zte_oem_match,
	.decode_to_ir = zte_oem_decode,
	.lower_intent = zte_oem_lower_intent,
	.lower_roam   = zte_oem_lower_roam
};

static const struct zmesh_mod_desc g_zte_oem_desc = {
	.abi_version = ZMESH_MOD_ABI_VERSION,
	.struct_size = sizeof(struct zmesh_mod_desc),
	.kind        = ZMESH_MOD_KIND_PROTOCOL,
	.id          = "zte_oem",
	.name        = "ZTE OEM 1905 Extensions",
	.version     = "1.0.0",
	.vendor      = "ZTE",
	.ethertype   = ZMESH_ETH_P_1905,
	.oui         = { 0x00, 0x19, 0xC6 },
	.has_oui     = true,
	.caps        = ZMESH_MOD_CAP_EASYMESH | ZMESH_MOD_CAP_OEM_VENDOR | ZMESH_MOD_CAP_ROAM_BTM,
	.proto_ops   = &g_zte_oem_ops
};

#ifdef ZMESH_MOD_BUILTIN
const struct zmesh_mod_desc *zmesh_mod_zte_oem_desc(void)
{
	return &g_zte_oem_desc;
}
#else
const struct zmesh_mod_desc *zmesh_mod_get_desc(void)
{
	return &g_zte_oem_desc;
}
#endif
