/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * proto_easymesh.c — WFA EasyMesh R1-R3+ / IEEE 1905.1a Protocol Module
 * Supports both compile-time builtin and runtime dlopen() .so loading.
 */
#include "zmesh_1905.h"
#include "zmesh_mod_abi.h"

#include <stdio.h>
#include <string.h>

static uint16_t g_em_mid = 1U;

static int easymesh_match(const struct zmesh_rx_frame *rx)
{
	if (!rx || rx->ethertype != ZMESH_ETH_P_1905)
		return 0;
	return 60; /* Baseline EasyMesh score; specific OUI modules override with >=85 */
}

static zmesh_err_t easymesh_decode(const struct zmesh_rx_frame *rx,
				   struct zmesh_ir_event *ev)
{
	const struct zmesh_tlv_span *al, *dev, *svc, *prof;
	uint8_t map_ver = 1U;

	if (!rx || !ev)
		return ZMESH_ERR_INVAL;
	memset(ev, 0, sizeof(*ev));
	memcpy(ev->src_mac, rx->src_mac, 6U);
	memcpy(ev->node.al_mac, rx->src_mac, 6U);

	if (rx->tlvs) {
		al = zmesh_tlv_find(rx->tlvs, ZMESH_TLV_AL_MAC);
		if (al && al->len >= 6U)
			memcpy(ev->node.al_mac, al->val, 6U);
		else {
			dev = zmesh_tlv_find(rx->tlvs, ZMESH_TLV_DEVICE_INFO);
			if (dev && dev->len >= 6U)
				memcpy(ev->node.al_mac, dev->val, 6U);
		}
		svc = zmesh_tlv_find(rx->tlvs, ZMESH_TLV_SUPPORTED_SERVICE);
		if (svc && svc->len >= 2U && svc->val[0] >= 1U &&
		    svc->val[1] == ZMESH_MAP_SVC_CONTROLLER)
			ev->node.role = ZMESH_ROLE_CONTROLLER;
		else
			ev->node.role = ZMESH_ROLE_AGENT;

		prof = zmesh_tlv_find(rx->tlvs, ZMESH_TLV_MULTIAP_PROFILE);
		if (prof && prof->len >= 1U)
			map_ver = prof->val[0];
		zmesh_1905_extract_topo_tlvs(rx->tlvs, &ev->node);
	} else {
		ev->node.role = ZMESH_ROLE_AGENT;
	}
	ev->node.caps_mask |= ZMESH_CAP_STEER;
	ev->node.light_state = -1;

	switch (rx->msg_type) {
	case ZMESH_CMDU_TOPO_RESPONSE:
		ev->kind = ZMESH_IR_EV_TOPO_UPDATE;
		break;
	case ZMESH_CMDU_AP_AUTOCFG_SEARCH:
	case ZMESH_CMDU_AP_AUTOCFG_RESP:
	case ZMESH_CMDU_AP_AUTOCFG_WSC:
	case ZMESH_CMDU_AP_AUTOCFG_RENEW:
		ev->kind = ZMESH_IR_EV_AP_AUTOCFG;
		break;
	case ZMESH_CMDU_CLIENT_STEER_BTM:
		ev->kind = ZMESH_IR_EV_STA_ROAM;
		break;
	default:
		ev->kind = ZMESH_IR_EV_NODE_SEEN;
		break;
	}

	(void)snprintf(ev->source_proto, sizeof(ev->source_proto), "easymesh");
	(void)snprintf(ev->node.vendor, sizeof(ev->node.vendor), "WFA EasyMesh");
	(void)snprintf(ev->node.model, sizeof(ev->node.model), "EasyMesh-R%u", (unsigned)map_ver);
	(void)snprintf(ev->node.proto_id, sizeof(ev->node.proto_id), "easymesh");
	ev->node.backhaul = ZMESH_LINK_WIRED;
	ev->node.online = true;
	ev->node.last_seen_ms = zmesh_mono_ms();
	(void)snprintf(ev->summary, sizeof(ev->summary),
		       "1905.1 CMDU 0x%04x (R%u)", (unsigned)rx->msg_type, (unsigned)map_ver);
	return ZMESH_OK;
}

static zmesh_err_t easymesh_lower_intent(const struct zmesh_node_ir *target,
					 const struct zmesh_intent_ir *intent,
					 struct zmesh_tx_frame *tx_out)
{
	uint8_t band;

	if (!target || !intent || !tx_out)
		return ZMESH_ERR_INVAL;
	memset(tx_out, 0, sizeof(*tx_out));
	tx_out->ethertype = ZMESH_ETH_P_1905;
	memcpy(tx_out->dst_mac, ZMESH_1905_MCAST_MAC, 6U);
	band = (intent->channel_5g > 0U) ? ZMESH_1905_BAND_5G : ZMESH_1905_BAND_24G;
	return zmesh_1905_build_autocfg_renew(tx_out->buf, sizeof(tx_out->buf), &tx_out->len,
					      g_em_mid++, target->al_mac, band);
}

static zmesh_err_t easymesh_lower_roam(const struct zmesh_node_ir *target,
				       const struct zmesh_roam_req_ir *req,
				       struct zmesh_tx_frame *tx_out)
{
	if (!target || !req || !tx_out)
		return ZMESH_ERR_INVAL;
	memset(tx_out, 0, sizeof(*tx_out));
	tx_out->ethertype = ZMESH_ETH_P_1905;
	memcpy(tx_out->dst_mac, target->al_mac, 6U);
	return zmesh_1905_build_client_steer(tx_out->buf, sizeof(tx_out->buf), &tx_out->len,
					     g_em_mid++, req);
}

static const struct zmesh_proto_ops g_easymesh_ops = {
	.match_frame  = easymesh_match,
	.decode_to_ir = easymesh_decode,
	.lower_intent = easymesh_lower_intent,
	.lower_roam   = easymesh_lower_roam
};

static const struct zmesh_mod_desc g_easymesh_desc = {
	.abi_version = ZMESH_MOD_ABI_VERSION,
	.struct_size = sizeof(struct zmesh_mod_desc),
	.kind        = ZMESH_MOD_KIND_PROTOCOL,
	.id          = "easymesh",
	.name        = "WFA EasyMesh R1-R3+ (IEEE 1905.1a)",
	.version     = "1.0.0",
	.vendor      = "WFA",
	.ethertype   = ZMESH_ETH_P_1905,
	.oui         = { 0x00, 0x00, 0x00 },
	.has_oui     = false,
	.caps        = ZMESH_MOD_CAP_EASYMESH | ZMESH_MOD_CAP_ROAM_BTM,
	.proto_ops   = &g_easymesh_ops
};

#ifdef ZMESH_MOD_BUILTIN
const struct zmesh_mod_desc *zmesh_mod_easymesh_desc(void)
{
	return &g_easymesh_desc;
}
#else
const struct zmesh_mod_desc *zmesh_mod_get_desc(void)
{
	return &g_easymesh_desc;
}
#endif
