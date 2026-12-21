/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * proto_zml2.c — ZMesh Native L2 Protocol Module (ZML2)
 * Wire format: IEEE 1905.1 CMDU 0x0004, TLV 0x0B -> OUI(3) | "ZML2"(4) | sub(0xF1..0xF6)
 */
#include "zmesh_1905.h"
#include "zmesh_mod_abi.h"

#include <stdio.h>
#include <string.h>

static uint16_t g_zml2_mid = 300U;

static const struct zmesh_tlv_span *find_zml2_tlv(const struct zmesh_tlv_index *tlvs)
{
	uint16_t i;

	if (!tlvs)
		return NULL;
	for (i = 0U; i < tlvs->count; ++i) {
		const struct zmesh_tlv_span *s = &tlvs->items[i];

		if (s->type == ZMESH_TLV_VENDOR_SPECIFIC && s->len >= 8U &&
		    memcmp(s->val + 3, "ZML2", 4U) == 0)
			return s;
	}
	return NULL;
}

static int zml2_match(const struct zmesh_rx_frame *rx)
{
	if (!rx || rx->ethertype != ZMESH_ETH_P_1905)
		return 0;
	if (rx->tlvs && find_zml2_tlv(rx->tlvs))
		return 95;
	if (rx->payload && rx->payload_len >= 8U &&
	    memcmp(rx->payload + 3, "ZML2", 4U) == 0)
		return 95;
	return 0;
}

static zmesh_err_t zml2_decode(const struct zmesh_rx_frame *rx,
			       struct zmesh_ir_event *ev)
{
	const struct zmesh_tlv_span *zt;
	uint8_t sub = 0xF1U;

	if (!rx || !ev)
		return ZMESH_ERR_INVAL;
	memset(ev, 0, sizeof(*ev));
	memcpy(ev->src_mac, rx->src_mac, 6U);
	memcpy(ev->node.al_mac, rx->src_mac, 6U);

	zt = find_zml2_tlv(rx->tlvs);
	if (zt && zt->len >= 8U) {
		sub = zt->val[7];
		if ((sub == 0xF2U || sub == 0xF3U || sub == 0xF4U) && zt->len >= 14U)
			memcpy(ev->node.al_mac, zt->val + 8, 6U);
	}

	ev->kind = (sub == 0xF1U) ? ZMESH_IR_EV_NODE_SEEN : ZMESH_IR_EV_AP_AUTOCFG;
	(void)snprintf(ev->source_proto, sizeof(ev->source_proto), "zml2");
	(void)snprintf(ev->node.vendor, sizeof(ev->node.vendor), "ZMesh");
	(void)snprintf(ev->node.model, sizeof(ev->node.model), "ZML2-Peer");
	(void)snprintf(ev->node.proto_id, sizeof(ev->node.proto_id), "zml2");
	ev->node.role = ZMESH_ROLE_AGENT;
	ev->node.backhaul = ZMESH_LINK_WIRED;
	ev->node.online = true;
	ev->node.last_seen_ms = zmesh_mono_ms();
	(void)snprintf(ev->summary, sizeof(ev->summary),
		       "ZML2 L2 frame sub 0x%02x", (unsigned)sub);
	return ZMESH_OK;
}

static zmesh_err_t zml2_lower_intent(const struct zmesh_node_ir *target,
				     const struct zmesh_intent_ir *intent,
				     struct zmesh_tx_frame *tx_out)
{
	struct zmesh_cmdu_writer w;
	uint8_t body[256];
	char js[180], essid[72];
	int jlen;

	if (!target || !intent || !tx_out)
		return ZMESH_ERR_INVAL;
	memset(tx_out, 0, sizeof(*tx_out));
	tx_out->ethertype = ZMESH_ETH_P_1905;
	memcpy(tx_out->dst_mac, ZMESH_1905_MCAST_MAC, 6U);

	zmesh_json_escape(essid, sizeof(essid), intent->ssid);
	jlen = snprintf(js, sizeof(js), "{\"tx\":%u,\"ssid\":\"%s\",\"r11k\":%d,\"r11v\":%d}",
			(unsigned)intent->tx_id, essid,
			intent->roam_11k ? 1 : 0, intent->roam_11v ? 1 : 0);
	if (jlen < 0 || (size_t)jlen > sizeof(body) - 7U)
		return ZMESH_ERR_NOSPC;

	memcpy(body, "ZML2", 4U);
	body[4] = 0xF1U; /* Announce / broadcast sync */
	body[5] = (uint8_t)(((unsigned)jlen >> 8) & 0xFFU);
	body[6] = (uint8_t)((unsigned)jlen & 0xFFU);
	memcpy(body + 7, js, (size_t)jlen);

	zmesh_cmdu_init(&w, tx_out->buf, sizeof(tx_out->buf),
			ZMESH_CMDU_VENDOR_SPECIFIC, g_zml2_mid++,
			ZMESH_1905_FLAG_LAST_FRAG | ZMESH_1905_FLAG_RELAY);
	(void)zmesh_cmdu_put_vendor_tlv(&w, ZMESH_EXT_OUI, body, (uint16_t)(7U + (size_t)jlen));
	return zmesh_cmdu_finish(&w, &tx_out->len);
}

static zmesh_err_t zml2_lower_roam(const struct zmesh_node_ir *target,
				   const struct zmesh_roam_req_ir *req,
				   struct zmesh_tx_frame *tx_out)
{
	if (!target || !req || !tx_out)
		return ZMESH_ERR_INVAL;
	memset(tx_out, 0, sizeof(*tx_out));
	tx_out->ethertype = ZMESH_ETH_P_1905;
	memcpy(tx_out->dst_mac, target->al_mac, 6U);
	return zmesh_1905_build_client_steer(tx_out->buf, sizeof(tx_out->buf), &tx_out->len,
					     g_zml2_mid++, req);
}

static const struct zmesh_proto_ops g_zml2_ops = {
	.match_frame  = zml2_match,
	.decode_to_ir = zml2_decode,
	.lower_intent = zml2_lower_intent,
	.lower_roam   = zml2_lower_roam
};

static const struct zmesh_mod_desc g_zml2_desc = {
	.abi_version = ZMESH_MOD_ABI_VERSION,
	.struct_size = sizeof(struct zmesh_mod_desc),
	.kind        = ZMESH_MOD_KIND_PROTOCOL,
	.id          = "zml2",
	.name        = "ZMesh Native L2 (ZML2)",
	.version     = "1.0.0",
	.vendor      = "ZMesh",
	.ethertype   = ZMESH_ETH_P_1905,
	.oui         = { ZMESH_EXT_OUI_0, ZMESH_EXT_OUI_1, ZMESH_EXT_OUI_2 },
	.has_oui     = true,
	.caps        = ZMESH_MOD_CAP_EASYMESH | ZMESH_MOD_CAP_ROAM_BTM | ZMESH_MOD_CAP_OTA,
	.proto_ops   = &g_zml2_ops
};

#ifdef ZMESH_MOD_BUILTIN
const struct zmesh_mod_desc *zmesh_mod_zml2_desc(void)
{
	return &g_zml2_desc;
}
#else
const struct zmesh_mod_desc *zmesh_mod_get_desc(void)
{
	return &g_zml2_desc;
}
#endif
