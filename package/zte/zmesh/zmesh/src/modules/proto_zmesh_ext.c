/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * proto_zmesh_ext.c — Optional ZMesh-Ext v1 Translator Module (OUI 02:5A:4D)
 *
 * Provides enhanced ZMesh-Ext v1 wire translation for fxfall/zmesh-agent peers
 * (such as qwrt-qcom) on top of standard IEEE 1905.1a / EasyMesh R2.
 * Can be completely omitted in pure-OEM pruned builds.
 */
#include "zmesh_1905.h"
#include "zmesh_mod_abi.h"

#include <stdio.h>
#include <string.h>

static uint16_t g_ext_mid = 500U;

static int zmesh_ext_match(const struct zmesh_rx_frame *rx)
{
	if (!rx || rx->ethertype != ZMESH_ETH_P_1905)
		return 0;
	if (rx->tlvs) {
		if (zmesh_ext_find_sub(rx->tlvs, ZMESH_EXT_SUB_CAPS, NULL, NULL) ||
		    zmesh_ext_find_sub(rx->tlvs, ZMESH_EXT_SUB_2PC_CTRL, NULL, NULL) ||
		    zmesh_ext_find_sub(rx->tlvs, ZMESH_EXT_SUB_TELEMETRY, NULL, NULL) ||
		    zmesh_ext_find_sub(rx->tlvs, ZMESH_EXT_SUB_INTENT_DELTA, NULL, NULL) ||
		    zmesh_ext_find_sub(rx->tlvs, ZMESH_EXT_SUB_ROAM_STEER, NULL, NULL))
			return 96;
	}
	if (rx->has_oui && memcmp(rx->oui, ZMESH_EXT_OUI, 3U) == 0 &&
	    rx->payload && rx->payload_len >= ZMESH_EXT_HDR_LEN &&
	    rx->payload[3] == ZMESH_EXT_MAGIC && rx->payload[4] == ZMESH_EXT_VERSION)
		return 96;
	return 0;
}

static zmesh_err_t zmesh_ext_decode(const struct zmesh_rx_frame *rx,
				    struct zmesh_ir_event *ev)
{
	const struct zmesh_tlv_span *al, *dev;
	const uint8_t *p;
	size_t plen = 0U;
	struct zmesh_ext_caps_msg caps;
	struct zmesh_ext_2pc_msg tpc;
	struct zmesh_ext_telemetry_msg tel;

	if (!rx || !ev)
		return ZMESH_ERR_INVAL;
	memset(ev, 0, sizeof(*ev));
	memcpy(ev->src_mac, rx->src_mac, 6U);
	memcpy(ev->node.al_mac, rx->src_mac, 6U);
	ev->node.role = ZMESH_ROLE_AGENT;
	ev->node.ssh_managed = true;
	ev->node.online = true;
	ev->node.caps_mask |= ZMESH_CAP_STEER;
	ev->node.light_state = -1;
	ev->node.last_seen_ms = zmesh_mono_ms();
	(void)snprintf(ev->source_proto, sizeof(ev->source_proto), "zmesh_ext");
	(void)snprintf(ev->node.vendor, sizeof(ev->node.vendor), "ZMesh-Agent");
	(void)snprintf(ev->node.model, sizeof(ev->node.model), "ZMesh-Ext-v1");
	(void)snprintf(ev->node.proto_id, sizeof(ev->node.proto_id), "zmesh_ext");

	if (rx->tlvs) {
		al = zmesh_tlv_find(rx->tlvs, ZMESH_TLV_AL_MAC);
		if (al && al->len >= 6U) {
			memcpy(ev->node.al_mac, al->val, 6U);
		} else {
			dev = zmesh_tlv_find(rx->tlvs, ZMESH_TLV_DEVICE_INFO);
			if (dev && dev->len >= 6U)
				memcpy(ev->node.al_mac, dev->val, 6U);
		}

		/*
		 * FG-QWRT-011: Always extract standard IEEE 1905.1 / EasyMesh topology TLVs
		 * (0x03 Device Info, 0x15 Device ID, 0x83 Operational BSS, 0x8F Oper Chan)
		 * BEFORE checking ZMesh-Ext sub-TLVs so multi-radio QWRT state is preserved!
		 */
		zmesh_1905_extract_topo_tlvs(rx->tlvs, &ev->node);

		p = zmesh_ext_find_sub(rx->tlvs, ZMESH_EXT_SUB_TELEMETRY, NULL, &plen);
		if (p && zmesh_ext_parse_telemetry(p, plen, &tel) == ZMESH_OK) {
			if (ev->node.radio_count == 0U && tel.radio_count > 0U)
				ev->node.radio_count = tel.radio_count;
		}

		p = zmesh_ext_find_sub(rx->tlvs, ZMESH_EXT_SUB_PORT_STATE, NULL, &plen);
		if (p) {
			size_t pcnt = 0U;
			if (zmesh_ext_parse_ports(p, plen, ev->node.ports,
						  ZMESH_MAX_PORTS, &pcnt) == ZMESH_OK &&
			    pcnt > 0U) {
				ev->node.port_count = (uint8_t)pcnt;
				ev->node.caps_mask |= ZMESH_CAP_PORTS;
			}
		}

		p = zmesh_ext_find_sub(rx->tlvs, ZMESH_EXT_SUB_SERIAL, NULL, &plen);
		if (p && plen > 0U) {
			size_t n = (plen < sizeof(ev->node.serial_number) - 1U) ?
				   plen : (sizeof(ev->node.serial_number) - 1U);
			memcpy(ev->node.serial_number, p, n);
			ev->node.serial_number[n] = '\0';
		}

		p = zmesh_ext_find_sub(rx->tlvs, ZMESH_EXT_SUB_CAPS, NULL, &plen);
		if (p && zmesh_ext_parse_caps(p, plen, &caps) == ZMESH_OK) {
			ev->kind = (rx->msg_type == ZMESH_CMDU_TOPO_RESPONSE) ?
				   ZMESH_IR_EV_TOPO_UPDATE : ZMESH_IR_EV_NODE_SEEN;
			if (caps.backend_id[0]) {
				(void)snprintf(ev->node.profile_id, sizeof(ev->node.profile_id),
					       "%s", caps.backend_id);
				if (strcmp(ev->node.model, "ZMesh-Ext-v1") == 0) {
					(void)snprintf(ev->node.model, sizeof(ev->node.model),
						       "agent:%s", caps.backend_id);
				}
			}
			(void)snprintf(ev->summary, sizeof(ev->summary),
				       "ZMesh-Ext v1 CAPS=0x%08x mode=%u backend=%s radios=%u",
				       (unsigned)caps.caps_bitmap, (unsigned)caps.proto_mode,
				       caps.backend_id[0] ? caps.backend_id : "none",
				       (unsigned)ev->node.radio_count);
			return ZMESH_OK;
		}

		p = zmesh_ext_find_sub(rx->tlvs, ZMESH_EXT_SUB_2PC_CTRL, NULL, &plen);
		if (p && zmesh_ext_parse_2pc(p, plen, &tpc) == ZMESH_OK) {
			ev->kind = ZMESH_IR_EV_AP_AUTOCFG;
			(void)snprintf(ev->summary, sizeof(ev->summary),
				       "ZMesh-Ext v1 2PC tx=%u phase=%u err=%u",
				       (unsigned)tpc.tx_id, (unsigned)tpc.phase,
				       (unsigned)tpc.err_code);
			return ZMESH_OK;
		}

		p = zmesh_ext_find_sub(rx->tlvs, ZMESH_EXT_SUB_TELEMETRY, NULL, &plen);
		if (p && zmesh_ext_parse_telemetry(p, plen, &tel) == ZMESH_OK) {
			ev->kind = ZMESH_IR_EV_OEM_TELEMETRY;
			(void)snprintf(ev->summary, sizeof(ev->summary),
				       "ZMesh-Ext v1 tel radios=%u stas=%u util=%u",
				       (unsigned)tel.radio_count, (unsigned)tel.sta_count,
				       (unsigned)tel.chan_util);
			return ZMESH_OK;
		}
	}

	ev->kind = ZMESH_IR_EV_NODE_SEEN;
	(void)snprintf(ev->summary, sizeof(ev->summary),
		       "ZMesh-Ext v1 CMDU 0x%04x", (unsigned)rx->msg_type);
	return ZMESH_OK;
}

static zmesh_err_t zmesh_ext_lower_intent(const struct zmesh_node_ir *target,
					  const struct zmesh_intent_ir *intent,
					  struct zmesh_tx_frame *tx_out)
{
	struct zmesh_cmdu_writer w;
	struct zmesh_ext_2pc_msg tpc;

	if (!target || !intent || !tx_out)
		return ZMESH_ERR_INVAL;
	memset(tx_out, 0, sizeof(*tx_out));
	tx_out->ethertype = ZMESH_ETH_P_1905;
	memcpy(tx_out->dst_mac, target->al_mac, 6U);

	memset(&tpc, 0, sizeof(tpc));
	tpc.tx_id        = intent->tx_id;
	tpc.phase        = ZMESH_2PC_PREPARE;
	tpc.deadline_sec = 45U;

	zmesh_cmdu_init(&w, tx_out->buf, sizeof(tx_out->buf),
			ZMESH_CMDU_VENDOR_SPECIFIC, g_ext_mid++, ZMESH_1905_FLAG_LAST_FRAG);
	(void)zmesh_ext_put_intent(&w, intent, ZMESH_EXT_FLAG_ACK_REQ);
	(void)zmesh_ext_put_2pc(&w, &tpc, ZMESH_EXT_FLAG_ACK_REQ);
	return zmesh_cmdu_finish(&w, &tx_out->len);
}

static zmesh_err_t zmesh_ext_lower_roam(const struct zmesh_node_ir *target,
					const struct zmesh_roam_req_ir *req,
					struct zmesh_tx_frame *tx_out)
{
	struct zmesh_cmdu_writer w;
	uint8_t steer[27];
	uint8_t op_class;

	if (!target || !req || !tx_out)
		return ZMESH_ERR_INVAL;
	memset(tx_out, 0, sizeof(*tx_out));
	tx_out->ethertype = ZMESH_ETH_P_1905;
	memcpy(tx_out->dst_mac, target->al_mac, 6U);

	op_class = (req->dst_channel <= 14U) ? 81U : 115U;
	memcpy(steer, req->src_bssid, 6U);
	steer[6] = 0xE0U;
	steer[7] = 0U;
	steer[8] = 0U;
	steer[9] = (uint8_t)((req->disassoc_timer >> 8) & 0xFFU);
	steer[10] = (uint8_t)(req->disassoc_timer & 0xFFU);
	steer[11] = 1U;
	memcpy(steer + 12, req->sta_mac, 6U);
	steer[18] = 1U;
	memcpy(steer + 19, req->dst_bssid, 6U);
	steer[25] = op_class;
	steer[26] = req->dst_channel;

	zmesh_cmdu_init(&w, tx_out->buf, sizeof(tx_out->buf),
			ZMESH_CMDU_CLIENT_STEER_REQ, g_ext_mid++, ZMESH_1905_FLAG_LAST_FRAG);
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_STEERING_REQ, steer, 27U);
	(void)zmesh_ext_put_roam(&w, req, ZMESH_EXT_FLAG_ACK_REQ);
	return zmesh_cmdu_finish(&w, &tx_out->len);
}

static const struct zmesh_proto_ops g_zmesh_ext_ops = {
	.match_frame  = zmesh_ext_match,
	.decode_to_ir = zmesh_ext_decode,
	.lower_intent = zmesh_ext_lower_intent,
	.lower_roam   = zmesh_ext_lower_roam
};

static const struct zmesh_mod_desc g_zmesh_ext_desc = {
	.abi_version = ZMESH_MOD_ABI_VERSION,
	.struct_size = sizeof(struct zmesh_mod_desc),
	.kind        = ZMESH_MOD_KIND_PROTOCOL,
	.id          = "zmesh_ext",
	.name        = "ZMesh-Ext v1 (zmesh-agent Bridge)",
	.version     = "1.0.0",
	.vendor      = "ZMesh",
	.ethertype   = ZMESH_ETH_P_1905,
	.oui         = { ZMESH_EXT_OUI_0, ZMESH_EXT_OUI_1, ZMESH_EXT_OUI_2 },
	.has_oui     = true,
	.caps        = ZMESH_MOD_CAP_EASYMESH | ZMESH_MOD_CAP_ZMESH_EXT |
		       ZMESH_MOD_CAP_ROAM_BTM | ZMESH_MOD_CAP_EXPERIMENTAL,
	.proto_ops   = &g_zmesh_ext_ops
};

#ifdef ZMESH_MOD_BUILTIN
const struct zmesh_mod_desc *zmesh_mod_zmesh_ext_desc(void)
{
	return &g_zmesh_ext_desc;
}
#else
const struct zmesh_mod_desc *zmesh_mod_get_desc(void)
{
	return &g_zmesh_ext_desc;
}
#endif
