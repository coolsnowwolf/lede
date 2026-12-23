/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * proto_zte_oem.c — ZTE OEM EasyMesh Extension Translator (OUI 00:19:C6)
 * Wire format: IEEE 1905.1 TLV 0x0B -> OUI(00:19:C6) | ver(01/02) | b/s | cls | sub
 * Strictly wire-level protocol translator (zero SoC/NPU dependency).
 *
 * As controller it also answers the ZTE ACD vendor queries of stock ZTE
 * EasyMesh agents (G1615 multiapd): an agent that gets no reply goes back
 * to AP-Autoconfig Search. Layouts follow the stock server and client in
 * the G1615 multiapd (source/acd/vendor_wlan_func.c, vendor_message.c,
 * acd_client.c).
 */
#include "zmesh_1905.h"
#include "zmesh_mod_abi.h"
#ifdef ZMESH_ZTE_ROOMPON
#include "zte_roompon/zte_roompon.h"
#endif

#include <stdio.h>
#include <string.h>

static const uint8_t ZTE_OUI[3] = { 0x00, 0x19, 0xC6 };
static uint16_t g_zte_mid = 200U;

/*
 * ACD vendor message: TLV 0x0B value = OUI(3) | 0x01 | band | msgtype |
 * sub-TLVs (type u8, length be16, value). band: 0 = 2.4G, 1 = 5G (stock
 * IEEE1905_BCARD_MAX is 2). msgtype 0 = band config, 1 = per-SSID config
 * (one query per SSID index), 2 = MAC ACL.
 */
#define ZTE_ACD_VER          0x01U
#define ZTE_ACD_HDR_LEN      6U
#define ZTE_ACD_BANDS        2U
#define ZTE_ACD_SSID_MAX     4U      /* stock SSID index 0..3 */
#define ZTE_ACD_MAX_HOP      4U
#define ZTE_ACD_ACL_LIMIT    64U     /* stock agent default ("ACL Limit") */
/*
 * The limit counts the entries of the whole agent, both bands together:
 * the stock client (acdcSetAclConf) takes a band's list and, when the other
 * band leaves too little room, deletes the other band's list. Both bands
 * get the same list here, so each may take half of it.
 */
#define ZTE_ACD_ACL_PER_BAND (ZTE_ACD_ACL_LIMIT / ZTE_ACD_BANDS)
#define ZTE_ACD_TLV_FILL     0x3CAU  /* stock server stops filling a TLV past this */
#define ZTE_ACD_TLV_VMAX     0x3FFU  /* stock client drops longer vendor TLVs */
#define ZTE_ACD_RSP_TLVS     4U      /* stock client reads at most 4 per CMDU */
#define ZTE_ACD_MAC_STR      17U
#define ZTE_ACD_ACL_ENTRY    (4U + 3U + ZTE_ACD_MAC_STR + 9U)

/* sub-TLV types */
#define ZTE_ACD_T_BEACON     0x07U
#define ZTE_ACD_T_SSID_IDX   0x0BU
#define ZTE_ACD_T_SSID_EN    0x0CU
#define ZTE_ACD_T_HIDE       0x0DU
#define ZTE_ACD_T_ACL_POL    0x11U
#define ZTE_ACD_T_ACL_IDX    0x14U
#define ZTE_ACD_T_ACL_NAME   0x15U
#define ZTE_ACD_T_ACL_MAC    0x16U
#define ZTE_ACD_T_MAX_HOP    0x19U
#define ZTE_ACD_T_ACL_LIMIT  0x1BU
#define ZTE_ACD_T_BAND_NUM   0x1CU
#define ZTE_ACD_T_BSS_NUM    0x1DU

/* Parsed query; every field validated against the stock client layout */
struct zte_acd_query {
	uint8_t  band;
	uint8_t  msgtype;
	uint8_t  ssid_idx;     /* msgtype 1; stock default 0 */
	uint32_t bss_num;      /* agent BSS count on this band */
	uint32_t acl_limit;    /* msgtype 2; entries over all bands */
	uint32_t band_num;     /* msgtype 2; bands sharing acl_limit */
};

/* Reply buffer: static to keep the rx path stack small (single-threaded) */
static uint8_t g_acd_rsp[ZTE_ACD_RSP_TLVS * (3U + ZTE_ACD_TLV_VMAX)];
static uint64_t g_acd_acl_warn_ms[ZTE_ACD_BANDS];
static uint64_t g_acd_drop_warn_ms;

static uint16_t zte_rd_be16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t zte_rd_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void zte_wr_be16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)(v & 0xFFU);
}

static void zte_wr_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)((v >> 16) & 0xFFU);
	p[2] = (uint8_t)((v >> 8) & 0xFFU);
	p[3] = (uint8_t)(v & 0xFFU);
}

/*
 * Validate and read an ACD query (vendor TLV value v[0..l)). Returns false
 * on anything the stock client would not send: wrong header, a sub-TLV
 * running past the value, or a known sub-TLV of the wrong length. Unknown
 * sub-TLVs are skipped, as the stock server does.
 */
static bool zte_acd_parse_query(const uint8_t *v, size_t l, struct zte_acd_query *q)
{
	size_t p = ZTE_ACD_HDR_LEN;

	if (!v || !q || l < ZTE_ACD_HDR_LEN || l > ZTE_ACD_TLV_VMAX ||
	    memcmp(v, ZTE_OUI, 3U) != 0 || v[3] != ZTE_ACD_VER ||
	    v[4] >= ZTE_ACD_BANDS || v[5] > 0x02U)
		return false;
	memset(q, 0, sizeof(*q));
	q->band = v[4];
	q->msgtype = v[5];
	q->bss_num = ZTE_ACD_SSID_MAX;     /* stock server default */
	q->acl_limit = ZTE_ACD_ACL_LIMIT;
	q->band_num = ZTE_ACD_BANDS;

	while (p < l) {
		uint8_t t;
		uint16_t sl;
		const uint8_t *sv;

		if (l - p < 3U)
			return false;
		t = v[p];
		sl = zte_rd_be16(v + p + 1U);
		if ((size_t)sl > l - p - 3U)
			return false;
		sv = v + p + 3U;
		/* sub-TLVs of another msgtype are skipped like unknown ones */
		if (t == ZTE_ACD_T_SSID_IDX && q->msgtype == 0x01U) {
			if (sl != 1U)
				return false;
			q->ssid_idx = sv[0];
		} else if (t == ZTE_ACD_T_BSS_NUM && q->msgtype != 0x00U) {
			if (sl != 1U)
				return false;
			q->bss_num = sv[0];
		} else if (t == ZTE_ACD_T_ACL_LIMIT && q->msgtype == 0x02U) {
			if (sl != 4U)
				return false;
			q->acl_limit = zte_rd_be32(sv);
		} else if (t == ZTE_ACD_T_BAND_NUM && q->msgtype == 0x02U) {
			if (sl != 4U)
				return false;
			q->band_num = zte_rd_be32(sv);
		}
		p += 3U + (size_t)sl;
	}
	return true;
}

static size_t zte_put_sub(uint8_t *p, uint8_t type, const void *val, uint16_t len)
{
	p[0] = type;
	zte_wr_be16(p + 1, len);
	if (len)
		memcpy(p + 3, val, len);
	return 3U + (size_t)len;
}

static size_t zte_put_sub_u8(uint8_t *p, uint8_t type, uint8_t v)
{
	return zte_put_sub(p, type, &v, 1U);
}

static size_t zte_put_sub_u32(uint8_t *p, uint8_t type, uint32_t v)
{
	uint8_t b[4];

	zte_wr_be32(b, v);
	return zte_put_sub(p, type, b, 4U);
}

/* Start a vendor TLV at rsp+off with the query header; returns value offset */
static size_t zte_acd_tlv_open(size_t off, const uint8_t hdr6[ZTE_ACD_HDR_LEN])
{
	g_acd_rsp[off] = ZMESH_TLV_VENDOR_SPECIFIC;
	memcpy(g_acd_rsp + off + 3U, hdr6, ZTE_ACD_HDR_LEN);
	return off + 3U + ZTE_ACD_HDR_LEN;
}

static void zte_acd_tlv_close(size_t off, size_t end)
{
	zte_wr_be16(g_acd_rsp + off + 1U, (uint16_t)(end - off - 3U));
}

/*
 * msgtype 0, stock acdsGetBandConf: 0x05 TxPower, 0x07 beacon interval,
 * 0x19 max hop, 0x55 STA bind. TxPower is left out: it would override the
 * agent's own radio power with a value zmeshd does not manage, and the
 * agent only applies it when present. 0x55 is left out too: the stock
 * client (acdcSetBandConf) records "controller supports STA bind" when it
 * is present and clears that flag when it is absent, and zmeshd has no
 * STA bind.
 */
static size_t zte_acd_build_band(const struct zmesh_host_fronthaul *fh,
				 const uint8_t hdr6[ZTE_ACD_HDR_LEN])
{
	size_t e = zte_acd_tlv_open(0U, hdr6);
	uint16_t bint = fh->beacon_int_ms;

	if (bint < 20U || bint > 1000U)
		bint = 100U;
	e += zte_put_sub_u32(g_acd_rsp + e, ZTE_ACD_T_BEACON, bint);
	e += zte_put_sub_u32(g_acd_rsp + e, ZTE_ACD_T_MAX_HOP, ZTE_ACD_MAX_HOP);
	zte_acd_tlv_close(0U, e);
	return e;
}

/*
 * msgtype 1, stock acdsGetSSIDConf: 0x0B index, 0x0C enable, 0x11 ACL
 * policy, 0x0D hide (19 bytes). The index is the ordinal of the WSC TLV in
 * the M2 of that band (zmeshd wsc_m2_per_band() sends them from the same
 * table). An index we did not hand out gets the header alone, which the
 * stock client logs as "Your Controller dont have this SSID" and leaves the
 * SSID as it is; an explicit enable = 0 would switch it off.
 */
static size_t zte_acd_build_ssid(const struct zmesh_host_fronthaul *fh,
				 const struct zte_acd_query *q,
				 const uint8_t hdr6[ZTE_ACD_HDR_LEN])
{
	const struct zmesh_host_band *hb = &fh->band[q->band];
	size_t e = zte_acd_tlv_open(0U, hdr6);

	if (q->bss_num != 0U && q->ssid_idx < ZTE_ACD_SSID_MAX &&
	    q->ssid_idx < hb->bss_count && hb->bss_count <= ZMESH_HOST_BSS_MAX) {
		const struct zmesh_host_bss *b = &hb->bss[q->ssid_idx];

		e += zte_put_sub_u8(g_acd_rsp + e, ZTE_ACD_T_SSID_IDX, q->ssid_idx);
		e += zte_put_sub_u8(g_acd_rsp + e, ZTE_ACD_T_SSID_EN, 1U);
		e += zte_put_sub_u32(g_acd_rsp + e, ZTE_ACD_T_ACL_POL,
				     (b->acl_policy <= ZMESH_HOST_ACL_DENY) ?
				     b->acl_policy : ZMESH_HOST_ACL_OFF);
		e += zte_put_sub_u8(g_acd_rsp + e, ZTE_ACD_T_HIDE, b->hidden ? 1U : 0U);
	}
	zte_acd_tlv_close(0U, e);
	return e;
}

/* Entries one band may get so that the lists of all bands fit the agent */
static uint32_t zte_acd_acl_cap(const struct zte_acd_query *q)
{
	uint32_t bands = (q->band_num >= 1U && q->band_num <= ZTE_ACD_BANDS) ?
			 q->band_num : ZTE_ACD_BANDS;
	uint32_t cap = q->acl_limit / bands;

	return (cap > ZTE_ACD_ACL_PER_BAND) ? ZTE_ACD_ACL_PER_BAND : cap;
}

/*
 * msgtype 2, stock acdsGetAclConf: repeated {0x14 SSID index, 0x15 name,
 * 0x16 MAC} over at most 4 vendor TLVs, a TLV being closed once it passes
 * 0x3CA bytes, at most zte_acd_acl_cap() entries. The agent replaces
 * the band's ACL with this list (stock acdcSetAclConf), so the list cannot
 * be paged over several replies; what does not fit is reported instead.
 */
static size_t zte_acd_build_acl(const struct zmesh_mod_host_api *host,
				const struct zte_acd_query *q,
				const uint8_t hdr6[ZTE_ACD_HDR_LEN],
				const uint8_t src_mac[6])
{
	const struct zmesh_host_fronthaul *fh = host->fronthaul;
	const struct zmesh_host_band *hb = &fh->band[q->band];
	size_t toff = 0U, e = zte_acd_tlv_open(0U, hdr6);
	unsigned int ntlv = 1U, sent = 0U, want = 0U, si, mi;
	unsigned int nslot = hb->bss_count;
	const uint32_t cap = zte_acd_acl_cap(q);

	if (nslot > ZMESH_HOST_BSS_MAX)
		nslot = ZMESH_HOST_BSS_MAX;
	if (nslot > q->bss_num)
		nslot = (unsigned int)q->bss_num;
	for (si = 0U; si < nslot; si++) {
		const struct zmesh_host_bss *b = &hb->bss[si];
		unsigned int cnt = fh->acl_cnt;

		if (b->acl_policy == ZMESH_HOST_ACL_OFF)
			continue;
		if (cnt > ZMESH_HOST_ACL_MAX)
			cnt = ZMESH_HOST_ACL_MAX;
		want += (fh->acl_cfg_cnt > cnt) ? fh->acl_cfg_cnt : cnt;
		for (mi = 0U; mi < cnt; mi++) {
			const uint8_t *m = fh->acl_macs[mi];
			char name[ZTE_ACD_MAC_STR + 1U];

			if (sent >= cap)
				break;
			if (e - toff - 3U > ZTE_ACD_TLV_FILL) {
				if (ntlv >= ZTE_ACD_RSP_TLVS)
					break;
				zte_acd_tlv_close(toff, e);
				toff = e;
				e = zte_acd_tlv_open(toff, hdr6);
				ntlv++;
			}
			zmesh_format_mac(m, name);
			e += zte_put_sub_u8(g_acd_rsp + e, ZTE_ACD_T_ACL_IDX, (uint8_t)si);
			e += zte_put_sub(g_acd_rsp + e, ZTE_ACD_T_ACL_NAME, name,
					 (uint16_t)ZTE_ACD_MAC_STR);
			e += zte_put_sub(g_acd_rsp + e, ZTE_ACD_T_ACL_MAC, m, 6U);
			sent++;
		}
	}
	zte_acd_tlv_close(toff, e);

	if (want > sent) {
		uint64_t now = host->now_ms;
		uint64_t *warn_ms = &g_acd_acl_warn_ms[q->band];

		if (*warn_ms == 0U || now < *warn_ms || now - *warn_ms >= 60000U) {
			char who[18];

			*warn_ms = now ? now : 1U;
			zmesh_format_mac(src_mac, who);
			fprintf(stderr,
				"zte_oem: ACD ACL to %s band %u: %u of %u entries sent "
				"(at most %u per band, agent limit %u for all bands); the "
				"rest are not applied on that agent\n",
				who, (unsigned)q->band, sent, want,
				(unsigned)cap, (unsigned)q->acl_limit);
		}
	}
	return e;
}

/*
 * Answer the first ACD query TLV of a vendor CMDU from a known, bound node
 * that the host's WSC gate admits,
 * echoing its MID (the stock client drops replies with another MID). One
 * reply per CMDU at most. The frame then continues to the normal IR path
 * (returns 0) so the node stays fresh in the table.
 */
static int zte_oem_on_rx_cmdu(const struct zmesh_mod_host_api *host,
			      const uint8_t src_mac[6], uint16_t msg_type,
			      uint16_t mid, uint8_t flags,
			      const uint8_t *tlv_buf, size_t tlv_len)
{
	struct zte_acd_query q;
	size_t p = 0U, rlen = 0U;
	const uint8_t *qv = NULL;
	int rc;

	(void)flags;
	/* fronthaul is NULL while zmesh.global.zte_acd is 0: no ACD at all */
	if (!host || !host->is_controller || !host->fronthaul || !host->send_cmdu_frag ||
	    msg_type != ZMESH_CMDU_VENDOR_SPECIFIC || !tlv_buf || !src_mac)
		return 0;

	while (p < tlv_len) {
		uint8_t t;
		uint16_t l;

		if (tlv_len - p < 3U)
			return 0;
		t = tlv_buf[p];
		l = zte_rd_be16(tlv_buf + p + 1U);
		if ((size_t)l > tlv_len - p - 3U)
			return 0;
		if (t == ZMESH_TLV_EOM)
			break;
		if (t == ZMESH_TLV_VENDOR_SPECIFIC && l >= 4U &&
		    memcmp(tlv_buf + p + 3U, ZTE_OUI, 3U) == 0 &&
		    tlv_buf[p + 6U] == ZTE_ACD_VER) {
			if (!zte_acd_parse_query(tlv_buf + p + 3U, l, &q))
				return 0;
			qv = tlv_buf + p + 3U;
			break;
		}
		p += 3U + (size_t)l;
	}
	if (!qv)
		return 0;
	/*
	 * Only nodes we track (keyed by AL MAC = 1905 source), have not
	 * unbound and the WSC gate admits; the ACL reply lists client MACs.
	 */
	{
		const char *why = NULL;

		if (!host->find_node || !host->find_node(host->host_ctx, src_mac))
			why = "unknown node";
		else if (host->is_node_unbound &&
			 host->is_node_unbound(host->host_ctx, src_mac))
			why = "unbound";
		else if (host->peer_admitted &&
			 !host->peer_admitted(host->host_ctx, src_mac))
			why = "not admitted by the WSC gate";
		if (why) {
			uint64_t now = host->now_ms;

			if (g_acd_drop_warn_ms == 0U || now < g_acd_drop_warn_ms ||
			    now - g_acd_drop_warn_ms >= 60000U) {
				char who[18];

				g_acd_drop_warn_ms = now ? now : 1U;
				zmesh_format_mac(src_mac, who);
				fprintf(stderr, "zte_oem: ACD query type %u band %u from %s "
					"not answered: %s\n", (unsigned)q.msgtype,
					(unsigned)q.band, who, why);
			}
			return 0;
		}
	}

	if (q.msgtype == 0x00U)
		rlen = zte_acd_build_band(host->fronthaul, qv);
	else if (q.msgtype == 0x01U)
		rlen = zte_acd_build_ssid(host->fronthaul, &q, qv);
	else
		rlen = zte_acd_build_acl(host, &q, qv, src_mac);
	if (rlen == 0U)
		return 0;
	rc = host->send_cmdu_frag(host->host_ctx, src_mac, ZMESH_CMDU_VENDOR_SPECIFIC,
				  mid, 0U, g_acd_rsp, rlen);
	if (rc != 0) {
		char who[18];

		zmesh_format_mac(src_mac, who);
		fprintf(stderr, "zte_oem: ACD reply type %u band %u to %s failed (%d)\n",
			(unsigned)q.msgtype, (unsigned)q.band, who, rc);
	}
	return 0;
}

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
	.lower_roam   = zte_oem_lower_roam,
	.on_rx_cmdu   = zte_oem_on_rx_cmdu,
#ifdef ZMESH_ZTE_ROOMPON
	/* stock ZTE FTTR slaves over RoomPON (src/modules/zte_roompon) */
	.on_tick      = zte_roompon_tick,
	.exec_action  = zte_roompon_exec_action,
	.ipc_call     = zte_roompon_ipc,
	.fill_pollfds = zte_roompon_fill_pollfds,
	.on_pollfds   = zte_roompon_on_pollfds,
#endif
};

static const struct zmesh_mod_desc g_zte_oem_desc = {
	.abi_version = ZMESH_MOD_ABI_VERSION,
	.struct_size = sizeof(struct zmesh_mod_desc),
	.kind        = ZMESH_MOD_KIND_PROTOCOL,
	.id          = "zte_oem",
	.name        = "ZTE OEM 1905 Extensions",
	.version     = "1.1.0",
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
