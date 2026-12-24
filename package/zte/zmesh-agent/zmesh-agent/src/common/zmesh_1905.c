/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmesh_1905.c — Zero-dependency IEEE 1905.1a / EasyMesh R2 / WSC M1-M2 /
 *                ZMesh-Ext v1 (OUI 02:5A:4D) / UDP Fallback Wire Codec
 *
 * Strictly zero heap allocation, zero float/double, all stack frames < 700 B.
 */
#include "zmesh_1905.h"

#include <stdio.h>
#include <string.h>

const uint8_t ZMESH_1905_MCAST_MAC[6] = { 0x01, 0x80, 0xC2, 0x00, 0x00, 0x13 };
const uint8_t ZMESH_EXT_OUI[3]        = { ZMESH_EXT_OUI_0, ZMESH_EXT_OUI_1, ZMESH_EXT_OUI_2 };

static uint16_t get_be16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t get_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static void put_be16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)((v >> 8) & 0xFFU);
	p[1] = (uint8_t)(v & 0xFFU);
}

static void put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)((v >> 24) & 0xFFU);
	p[1] = (uint8_t)((v >> 16) & 0xFFU);
	p[2] = (uint8_t)((v >> 8) & 0xFFU);
	p[3] = (uint8_t)(v & 0xFFU);
}

uint8_t zmesh_channel_to_opclass_20m(uint8_t ch, uint8_t band)
{
	if (band == 2U)
		return 131U;
	if (band == 0U || (ch >= 1U && ch <= 14U))
		return (ch == 14U) ? 82U : 81U;
	if (ch >= 36U && ch <= 48U)
		return 115U;
	if (ch >= 52U && ch <= 64U)
		return 118U;
	if (ch >= 100U && ch <= 144U)
		return 121U;
	if (ch >= 149U && ch <= 177U)
		return 125U;
	return 115U;
}

static uint8_t radio_wide_opclass(const struct zmesh_radio_ir *r, uint8_t *center_ch_out)
{
	uint8_t ch = r->channel ? r->channel : ((r->band == 0U) ? 6U : 36U);
	uint8_t cch = ch;

	if (r->band == 2U) {
		if (center_ch_out)
			*center_ch_out = ch;
		if (r->bw_mhz >= 320U) return 137U;
		if (r->bw_mhz >= 160U) return 134U;
		if (r->bw_mhz >= 80U)  return 133U;
		if (r->bw_mhz >= 40U)  return 132U;
		return 131U;
	}
	if (r->band == 0U || ch <= 14U) {
		if (center_ch_out)
			*center_ch_out = ch;
		return (r->bw_mhz >= 40U) ? ((ch <= 7U) ? 83U : 84U) : 81U;
	}
	if (r->bw_mhz >= 160U) {
		if (ch >= 36U && ch <= 64U)
			cch = 50U;
		else if (ch >= 100U && ch <= 128U)
			cch = 114U;
		else if (ch >= 149U && ch <= 177U)
			cch = 163U;
		if (center_ch_out)
			*center_ch_out = cch;
		return 129U;
	}
	if (r->bw_mhz >= 80U) {
		if (ch >= 36U && ch <= 48U)       cch = 42U;
		else if (ch >= 52U && ch <= 64U)  cch = 58U;
		else if (ch >= 100U && ch <= 112U) cch = 106U;
		else if (ch >= 116U && ch <= 128U) cch = 122U;
		else if (ch >= 132U && ch <= 144U) cch = 138U;
		else if (ch >= 149U && ch <= 161U) cch = 155U;
		if (center_ch_out)
			*center_ch_out = cch;
		return 128U;
	}
	if (r->bw_mhz >= 40U) {
		if (center_ch_out)
			*center_ch_out = ch;
		if (ch <= 48U)  return 116U;
		if (ch <= 64U)  return 119U;
		if (ch <= 144U) return 122U;
		return 126U;
	}
	if (center_ch_out)
		*center_ch_out = ch;
	return zmesh_channel_to_opclass_20m(ch, r->band);
}

void zmesh_cmdu_init(struct zmesh_cmdu_writer *w, uint8_t *buf, size_t cap,
		     uint16_t msg_type, uint16_t mid, uint8_t flags)
{
	if (!w)
		return;
	memset(w, 0, sizeof(*w));
	w->buf = buf;
	w->cap = cap;
	if (!buf || cap < ZMESH_1905_HDR_LEN + 3U) {
		w->overflow = true;
		return;
	}
	buf[0] = 0x00U; /* Message Version = 0 (IEEE 1905.1) */
	buf[1] = 0x00U; /* Reserved */
	put_be16(buf + 2, msg_type);
	put_be16(buf + 4, mid);
	buf[6] = 0x00U; /* Fragment ID = 0 */
	buf[7] = flags;
	w->len = ZMESH_1905_HDR_LEN;
}

zmesh_err_t zmesh_cmdu_put_tlv(struct zmesh_cmdu_writer *w, uint8_t type,
			       const uint8_t *val, uint16_t val_len)
{
	if (!w || w->overflow)
		return ZMESH_ERR_NOSPC;
	if (val_len > 0U && !val)
		return ZMESH_ERR_INVAL;
	if (w->len + 3U + (size_t)val_len + 3U > w->cap) {
		w->overflow = true;
		return ZMESH_ERR_NOSPC;
	}
	w->buf[w->len++] = type;
	put_be16(w->buf + w->len, val_len);
	w->len += 2U;
	if (val_len > 0U) {
		memcpy(w->buf + w->len, val, val_len);
		w->len += val_len;
	}
	return ZMESH_OK;
}

zmesh_err_t zmesh_cmdu_put_vendor_tlv(struct zmesh_cmdu_writer *w, const uint8_t oui[3],
				      const uint8_t *body, uint16_t body_len)
{
	uint16_t total;

	if (!w || w->overflow || !oui)
		return ZMESH_ERR_INVAL;
	if (body_len > 0U && !body)
		return ZMESH_ERR_INVAL;
	if (body_len > 65532U)
		return ZMESH_ERR_NOSPC;
	total = (uint16_t)(3U + body_len);
	if (w->len + 3U + (size_t)total + 3U > w->cap) {
		w->overflow = true;
		return ZMESH_ERR_NOSPC;
	}
	w->buf[w->len++] = ZMESH_TLV_VENDOR_SPECIFIC;
	put_be16(w->buf + w->len, total);
	w->len += 2U;
	memcpy(w->buf + w->len, oui, 3U);
	w->len += 3U;
	if (body_len > 0U) {
		memcpy(w->buf + w->len, body, body_len);
		w->len += body_len;
	}
	return ZMESH_OK;
}

zmesh_err_t zmesh_cmdu_finish(struct zmesh_cmdu_writer *w, size_t *out_len)
{
	if (!w || w->overflow || w->len + 3U > w->cap)
		return ZMESH_ERR_NOSPC;
	w->buf[w->len++] = ZMESH_TLV_EOM;
	w->buf[w->len++] = 0x00U;
	w->buf[w->len++] = 0x00U;
	if (out_len)
		*out_len = w->len;
	return ZMESH_OK;
}

zmesh_err_t zmesh_cmdu_parse(const uint8_t *buf, size_t len,
			     struct zmesh_cmdu_hdr *hdr,
			     struct zmesh_tlv_index *tlvs)
{
	if (!buf || len < ZMESH_1905_HDR_LEN || !hdr || !tlvs)
		return ZMESH_ERR_PARSE;
	hdr->version  = buf[0];
	hdr->msg_type = get_be16(buf + 2);
	hdr->mid      = get_be16(buf + 4);
	hdr->fid      = buf[6];
	hdr->flags    = buf[7];
	return zmesh_tlv_scan(buf + ZMESH_1905_HDR_LEN, len - ZMESH_1905_HDR_LEN, tlvs);
}

const struct zmesh_tlv_span *
zmesh_tlv_find(const struct zmesh_tlv_index *tlvs, uint8_t type)
{
	uint16_t i;

	if (!tlvs)
		return NULL;
	for (i = 0U; i < tlvs->count; ++i) {
		if (tlvs->items[i].type == type)
			return &tlvs->items[i];
	}
	return NULL;
}

const struct zmesh_tlv_span *
zmesh_tlv_find_vendor(const struct zmesh_tlv_index *tlvs, const uint8_t oui[3])
{
	uint16_t i;

	if (!tlvs || !oui)
		return NULL;
	for (i = 0U; i < tlvs->count; ++i) {
		if (tlvs->items[i].type == ZMESH_TLV_VENDOR_SPECIFIC &&
		    tlvs->items[i].len >= 3U &&
		    memcmp(tlvs->items[i].val, oui, 3U) == 0) {
			return &tlvs->items[i];
		}
	}
	return NULL;
}

/* ---------------- ZMesh-Ext v1 (OUI 02:5A:4D) ---------------- */

static zmesh_err_t put_ext_tlv(struct zmesh_cmdu_writer *w, zmesh_ext_subtype_t sub,
			       uint8_t flags, const uint8_t *payload, uint16_t plen)
{
	uint16_t total;

	if (!w || w->overflow)
		return ZMESH_ERR_NOSPC;
	if (plen > 0U && !payload)
		return ZMESH_ERR_INVAL;
	if (plen > 65500U)
		return ZMESH_ERR_NOSPC;
	total = (uint16_t)(ZMESH_EXT_HDR_LEN + plen);
	if (w->len + 3U + (size_t)total + 3U > w->cap) {
		w->overflow = true;
		return ZMESH_ERR_NOSPC;
	}
	w->buf[w->len++] = ZMESH_TLV_VENDOR_SPECIFIC;
	put_be16(w->buf + w->len, total);
	w->len += 2U;
	w->buf[w->len++] = ZMESH_EXT_OUI_0;
	w->buf[w->len++] = ZMESH_EXT_OUI_1;
	w->buf[w->len++] = ZMESH_EXT_OUI_2;
	w->buf[w->len++] = ZMESH_EXT_MAGIC;
	w->buf[w->len++] = ZMESH_EXT_VERSION;
	w->buf[w->len++] = (uint8_t)sub;
	w->buf[w->len++] = flags;
	if (plen > 0U) {
		memcpy(w->buf + w->len, payload, plen);
		w->len += plen;
	}
	return ZMESH_OK;
}

zmesh_err_t zmesh_ext_put_caps(struct zmesh_cmdu_writer *w,
			       const struct zmesh_ext_caps_msg *caps, uint8_t flags)
{
	uint8_t body[7 + 32];
	size_t blen;

	if (!caps)
		return ZMESH_ERR_INVAL;
	blen = strnlen(caps->backend_id, sizeof(caps->backend_id) - 1U);
	put_be32(body, caps->caps_bitmap);
	body[4] = caps->role;
	body[5] = caps->proto_mode;
	body[6] = (uint8_t)blen;
	if (blen > 0U)
		memcpy(body + 7, caps->backend_id, blen);
	return put_ext_tlv(w, ZMESH_EXT_SUB_CAPS, flags, body, (uint16_t)(7U + blen));
}

zmesh_err_t zmesh_ext_put_intent(struct zmesh_cmdu_writer *w,
				 const struct zmesh_intent_ir *intent, uint8_t flags)
{
	uint8_t body[12 + 32 + 64];
	size_t slen, plen;
	uint8_t rflags = 0U;
	size_t off = 0U;

	if (!intent)
		return ZMESH_ERR_INVAL;
	slen = strnlen(intent->ssid, 32U);
	plen = strnlen(intent->passphrase, 64U);
	if (intent->band_steering)
		rflags |= 0x01U;
	if (intent->roam_11k)
		rflags |= 0x02U;
	if (intent->roam_11v)
		rflags |= 0x04U;
	if (intent->roam_11r)
		rflags |= 0x08U;

	put_be32(body + off, intent->tx_id);
	off += 4U;
	body[off++] = intent->akm_mask;
	body[off++] = intent->channel_2g;
	body[off++] = intent->channel_5g;
	body[off++] = rflags;
	body[off++] = (uint8_t)slen;
	if (slen > 0U) {
		memcpy(body + off, intent->ssid, slen);
		off += slen;
	}
	body[off++] = (uint8_t)plen;
	if (plen > 0U) {
		memcpy(body + off, intent->passphrase, plen);
		off += plen;
	}
	return put_ext_tlv(w, ZMESH_EXT_SUB_INTENT_DELTA, flags, body, (uint16_t)off);
}

zmesh_err_t zmesh_ext_put_2pc(struct zmesh_cmdu_writer *w,
			      const struct zmesh_ext_2pc_msg *msg, uint8_t flags)
{
	uint8_t body[8];

	if (!msg)
		return ZMESH_ERR_INVAL;
	put_be32(body, msg->tx_id);
	body[4] = msg->phase;
	body[5] = msg->err_code;
	put_be16(body + 6, msg->deadline_sec);
	return put_ext_tlv(w, ZMESH_EXT_SUB_2PC_CTRL, flags, body, (uint16_t)sizeof(body));
}

static int roam_hex_val(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return 10 + (c - 'a');
	if (c >= 'A' && c <= 'F')
		return 10 + (c - 'A');
	return -1;
}

static bool roam_decode_cand16(const char *hx, uint8_t def_pref, uint8_t out16[16])
{
	size_t hlen, nbytes, i;

	if (!hx)
		return false;
	hlen = strlen(hx);
	if (hlen >= 32U)
		nbytes = 16U;
	else if (hlen >= 26U)
		nbytes = 13U;
	else
		return false;

	for (i = 0U; i < nbytes; ++i) {
		int hi = roam_hex_val(hx[i * 2U]);
		int lo = roam_hex_val(hx[i * 2U + 1U]);
		if (hi < 0 || lo < 0)
			return false;
		out16[i] = (uint8_t)((hi << 4) | lo);
	}
	if (nbytes == 13U) {
		out16[13] = 0x03U;
		out16[14] = 0x01U;
		out16[15] = def_pref;
	}
	return true;
}

static void roam_encode_cand32(const uint8_t in16[16], char out34[34])
{
	static const char hd[] = "0123456789abcdef";
	size_t i;

	for (i = 0U; i < 16U; ++i) {
		out34[i * 2U]      = hd[(in16[i] >> 4) & 0x0FU];
		out34[i * 2U + 1U] = hd[in16[i] & 0x0FU];
	}
	out34[32] = '\0';
}

zmesh_err_t zmesh_ext_put_roam(struct zmesh_cmdu_writer *w,
			       const struct zmesh_roam_req_ir *req, uint8_t flags)
{
	static const uint8_t prefs[3] = { 0xFFU, 0xC8U, 0x96U };
	uint8_t body[24U + ZMESH_MAX_BTM_CANDS * 16U];
	bool is_soft;
	uint8_t wflags, opc, ccnt = 0U, i;
	uint16_t timer_tu;

	if (!req)
		return ZMESH_ERR_INVAL;
	is_soft = ((req->steer_flags & ZMESH_STEER_F_SOFT) != 0U) &&
		  ((req->steer_flags & ZMESH_STEER_F_HARD) == 0U);
	if (is_soft) {
		wflags = 0x02U | 0x04U;
		timer_tu = 0U;
	} else {
		wflags = 0x01U | 0x02U | (((req->steer_flags & ZMESH_STEER_F_HARD) != 0U) ? 0x08U : 0U);
		timer_tu = req->disassoc_timer ? req->disassoc_timer : 100U;
	}
	opc = req->dst_op_class ? req->dst_op_class :
	      zmesh_calc_global_opclass((req->dst_channel <= 14U) ? 0U : 1U,
					req->dst_channel ? req->dst_channel : 36U, 20U);

	memcpy(body, req->sta_mac, 6U);
	memcpy(body + 6U, req->dst_bssid, 6U);
	body[12] = req->dst_channel;
	body[13] = wflags;
	put_be16(body + 14U, timer_tu);
	memcpy(body + 16U, req->src_bssid, 6U);
	body[22] = opc;
	for (i = 0U; i < req->cand_count && i < ZMESH_MAX_BTM_CANDS; ++i) {
		if (roam_decode_cand16(req->cand_nr_hex[i], prefs[i], body + 24U + ccnt * 16U))
			ccnt++;
	}
	body[23] = ccnt;
	return put_ext_tlv(w, ZMESH_EXT_SUB_ROAM_STEER, flags, body,
			   (uint16_t)(24U + (size_t)ccnt * 16U));
}

zmesh_err_t zmesh_ext_put_telemetry(struct zmesh_cmdu_writer *w,
				    const struct zmesh_ext_telemetry_msg *tel, uint8_t flags)
{
	uint8_t body[10];

	if (!tel)
		return ZMESH_ERR_INVAL;
	body[0] = tel->radio_count;
	body[1] = tel->sta_count;
	put_be16(body + 2, tel->chan_util);
	body[4] = (uint8_t)tel->min_rcpi;
	body[5] = tel->link_tier;
	put_be32(body + 6, tel->uptime_s);
	return put_ext_tlv(w, ZMESH_EXT_SUB_TELEMETRY, flags, body, (uint16_t)sizeof(body));
}

const uint8_t *zmesh_ext_find_sub(const struct zmesh_tlv_index *tlvs,
				  zmesh_ext_subtype_t sub,
				  uint8_t *flags_out, size_t *payload_len_out)
{
	uint16_t i;

	if (!tlvs)
		return NULL;
	for (i = 0U; i < tlvs->count; ++i) {
		const struct zmesh_tlv_span *s = &tlvs->items[i];

		if (s->type != ZMESH_TLV_VENDOR_SPECIFIC || s->len < ZMESH_EXT_HDR_LEN)
			continue;
		if (memcmp(s->val, ZMESH_EXT_OUI, 3U) != 0)
			continue;
		if (s->val[3] != ZMESH_EXT_MAGIC || s->val[4] != ZMESH_EXT_VERSION)
			continue;
		if (s->val[5] != (uint8_t)sub)
			continue;
		if (flags_out)
			*flags_out = s->val[6];
		if (payload_len_out)
			*payload_len_out = (size_t)s->len - ZMESH_EXT_HDR_LEN;
		return s->val + ZMESH_EXT_HDR_LEN;
	}
	return NULL;
}

zmesh_err_t zmesh_ext_parse_caps(const uint8_t *payload, size_t len,
				 struct zmesh_ext_caps_msg *out)
{
	size_t blen;

	if (!payload || !out || len < 7U)
		return ZMESH_ERR_PARSE;
	memset(out, 0, sizeof(*out));
	out->caps_bitmap = get_be32(payload);
	out->role        = payload[4];
	out->proto_mode  = payload[5];
	blen             = payload[6];
	if (7U + blen > len)
		return ZMESH_ERR_PARSE;
	if (blen >= sizeof(out->backend_id))
		blen = sizeof(out->backend_id) - 1U;
	if (blen > 0U)
		memcpy(out->backend_id, payload + 7, blen);
	out->backend_id[blen] = '\0';
	return ZMESH_OK;
}

zmesh_err_t zmesh_ext_parse_intent(const uint8_t *payload, size_t len,
				   struct zmesh_intent_ir *out)
{
	size_t off = 0U, slen, plen;
	uint8_t rflags;

	if (!payload || !out || len < 10U)
		return ZMESH_ERR_PARSE;
	memset(out, 0, sizeof(*out));
	out->tx_id      = get_be32(payload + off);
	off += 4U;
	out->akm_mask   = payload[off++];
	out->channel_2g = payload[off++];
	out->channel_5g = payload[off++];
	rflags          = payload[off++];
	out->band_steering = (rflags & 0x01U) != 0U;
	out->roam_11k      = (rflags & 0x02U) != 0U;
	out->roam_11v      = (rflags & 0x04U) != 0U;
	out->roam_11r      = (rflags & 0x08U) != 0U;

	slen = payload[off++];
	if (slen > 32U || off + slen + 1U > len)
		return ZMESH_ERR_PARSE;
	if (slen > 0U) {
		memcpy(out->ssid, payload + off, slen);
		off += slen;
	}
	out->ssid[slen] = '\0';

	plen = payload[off++];
	if (plen > 64U || off + plen > len)
		return ZMESH_ERR_PARSE;
	if (plen > 0U)
		memcpy(out->passphrase, payload + off, plen);
	out->passphrase[plen] = '\0';
	return ZMESH_OK;
}

zmesh_err_t zmesh_ext_parse_2pc(const uint8_t *payload, size_t len,
				struct zmesh_ext_2pc_msg *out)
{
	if (!payload || !out || len < 8U)
		return ZMESH_ERR_PARSE;
	out->tx_id        = get_be32(payload);
	out->phase        = payload[4];
	out->err_code     = payload[5];
	out->deadline_sec = get_be16(payload + 6);
	return ZMESH_OK;
}

zmesh_err_t zmesh_ext_parse_roam(const uint8_t *payload, size_t len,
				 struct zmesh_roam_req_ir *out)
{
	uint8_t wflags;

	if (!payload || !out || len < 16U)
		return ZMESH_ERR_PARSE;
	memset(out, 0, sizeof(*out));
	memcpy(out->sta_mac, payload, 6U);
	memcpy(out->dst_bssid, payload + 6U, 6U);
	out->dst_channel    = payload[12];
	wflags              = payload[13];
	out->disassoc_timer = get_be16(payload + 14U);
	if ((wflags & 0x01U) == 0U)
		out->steer_flags = ZMESH_STEER_F_SOFT;
	else if ((wflags & 0x08U) != 0U)
		out->steer_flags = ZMESH_STEER_F_HARD;

	if (len >= 24U) {
		uint8_t raw_cnt = payload[23];
		uint8_t c = 0U;
		memcpy(out->src_bssid, payload + 16U, 6U);
		out->dst_op_class = payload[22];
		while (c < raw_cnt && c < ZMESH_MAX_BTM_CANDS &&
		       (24U + (size_t)(c + 1U) * 16U) <= len) {
			roam_encode_cand32(payload + 24U + (size_t)c * 16U,
					   out->cand_nr_hex[c]);
			c++;
		}
		out->cand_count = c;
	}
	return ZMESH_OK;
}

zmesh_err_t zmesh_ext_parse_telemetry(const uint8_t *payload, size_t len,
				      struct zmesh_ext_telemetry_msg *out)
{
	if (!payload || !out || len < 10U)
		return ZMESH_ERR_PARSE;
	out->radio_count = payload[0];
	out->sta_count   = payload[1];
	out->chan_util   = get_be16(payload + 2);
	out->min_rcpi    = (int8_t)payload[4];
	out->link_tier   = payload[5];
	out->uptime_s    = get_be32(payload + 6);
	return ZMESH_OK;
}

zmesh_err_t zmesh_ext_put_ports(struct zmesh_cmdu_writer *w,
				const struct zmesh_port_ir *ports,
				size_t port_count, uint8_t flags)
{
	uint8_t body[320];
	size_t off = 2U, i;
	uint8_t cnt = 0U;

	if (!w || (!ports && port_count > 0U))
		return ZMESH_ERR_INVAL;
	body[0] = 1U; /* v1 port-state format */
	for (i = 0U; i < port_count && i < ZMESH_MAX_PORTS; ++i) {
		const struct zmesh_port_ir *p = &ports[i];
		size_t nlen = strnlen(p->ifname, 15U);
		uint8_t pflags = 0U;
		uint16_t spd = (p->speed_mbps > 65535U) ? 65535U : (uint16_t)p->speed_mbps;
		uint16_t mspd = (p->max_speed_mbps > 65535U) ? 65535U : (uint16_t)p->max_speed_mbps;

		if (off + 7U + nlen > sizeof(body))
			break;
		if (p->up)
			pflags |= 0x01U;
		if (p->is_uplink)
			pflags |= 0x02U;
		if (strcmp(p->ifname, "fttr0") == 0 || strcmp(p->ifname, "pon") == 0)
			pflags |= 0x04U;
		if (strcmp(p->duplex, "full") == 0)
			pflags |= 0x08U;
		if (strcmp(p->role, "wan") == 0)
			pflags |= 0x10U;
		body[off] = p->slot;
		body[off + 1U] = pflags;
		put_be16(body + off + 2U, spd);
		put_be16(body + off + 4U, mspd);
		body[off + 6U] = (uint8_t)nlen;
		if (nlen > 0U)
			memcpy(body + off + 7U, p->ifname, nlen);
		off += 7U + nlen;
		cnt++;
	}
	body[1] = cnt;
	return put_ext_tlv(w, ZMESH_EXT_SUB_PORT_STATE, flags, body, (uint16_t)off);
}

zmesh_err_t zmesh_1905_append_port_state(uint8_t *buf, size_t cap, size_t *io_len,
					 const struct zmesh_port_ir *ports,
					 size_t port_count,
					 const char *opt_serial)
{
	struct zmesh_cmdu_writer w;
	size_t cur;
	zmesh_err_t rc = ZMESH_OK;

	if (!buf || !io_len)
		return ZMESH_OK;
	cur = *io_len;
	if (cur < 11U || cur > cap)
		return ZMESH_ERR_INVAL;
	/* Strip trailing End-of-Message TLV (0x00 0x00 0x00) if present */
	if (buf[cur - 3U] == 0x00U && buf[cur - 2U] == 0x00U && buf[cur - 1U] == 0x00U)
		cur -= 3U;
	w.buf = buf;
	w.cap = cap;
	w.len = cur;
	w.overflow = false;
	if (ports && port_count > 0U)
		rc = zmesh_ext_put_ports(&w, ports, port_count, 0U);
	if (rc == ZMESH_OK && opt_serial && opt_serial[0] != '\0') {
		size_t slen = strnlen(opt_serial, 31U);
		rc = put_ext_tlv(&w, ZMESH_EXT_SUB_SERIAL, 0U,
				 (const uint8_t *)opt_serial, (uint16_t)slen);
	}
	if (rc != ZMESH_OK)
		return rc;
	return zmesh_cmdu_finish(&w, io_len);
}

zmesh_err_t zmesh_ext_parse_ports(const uint8_t *payload, size_t len,
				  struct zmesh_port_ir *ports, size_t max_ports,
				  size_t *count_out)
{
	size_t off = 2U, out_n = 0U;
	uint8_t cnt, i;

	if (!payload || !ports || !count_out || len < 2U || payload[0] != 1U)
		return ZMESH_ERR_PARSE;
	cnt = payload[1];
	for (i = 0U; i < cnt && off + 7U <= len && out_n < max_ports; ++i) {
		struct zmesh_port_ir *p = &ports[out_n];
		uint8_t pflags = payload[off + 1U];
		uint8_t nlen = payload[off + 6U];
		size_t j;

		if (off + 7U + nlen > len)
			break;
		memset(p, 0, sizeof(*p));
		p->slot           = payload[off];
		p->up             = (pflags & 0x01U) != 0U;
		p->is_uplink      = (pflags & 0x02U) != 0U;
		p->speed_mbps     = get_be16(payload + off + 2U);
		p->max_speed_mbps = get_be16(payload + off + 4U);
		if (nlen >= sizeof(p->ifname))
			nlen = (uint8_t)(sizeof(p->ifname) - 1U);
		memcpy(p->ifname, payload + off + 7U, nlen);
		p->ifname[nlen] = '\0';
		if ((pflags & 0x04U) != 0U) {
			memcpy(p->ifname, "fttr0", 6U);
			memcpy(p->label, "FTTR0", 6U);
			memcpy(p->role, "uplink", 7U);
			p->is_uplink = true;
		} else {
			for (j = 0U; j < nlen && j + 1U < sizeof(p->label); ++j) {
				char c = p->ifname[j];
				p->label[j] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
			}
			p->label[j] = '\0';
			if (p->is_uplink)
				memcpy(p->role, "uplink", 7U);
			else if ((pflags & 0x10U) != 0U)
				memcpy(p->role, "wan", 4U);
			else
				memcpy(p->role, "lan", 4U);
		}
		if ((pflags & 0x08U) != 0U)
			memcpy(p->duplex, "full", 5U);
		off += 7U + payload[off + 6U];
		out_n++;
	}
	*count_out = out_n;
	return ZMESH_OK;
}

zmesh_err_t zmesh_ext_sign_cmdu(struct zmesh_cmdu_writer *w,
				const uint8_t *psk, size_t psk_len,
				uint32_t seq, const uint8_t nonce[8])
{
	uint8_t body[4 + 8 + 16];
	uint8_t tag[ZMESH_HASH256_BYTES];
	struct zmesh_span spans[2];

	if (!w || w->overflow || !psk || psk_len == 0U || !nonce)
		return ZMESH_ERR_INVAL;
	put_be32(body, seq);
	memcpy(body + 4, nonce, 8U);

	spans[0].ptr = w->buf;
	spans[0].n   = w->len;
	spans[1].ptr = body;
	spans[1].n   = 12U;
	zmesh_mac256_spans(psk, psk_len, spans, 2U, tag);
	memcpy(body + 12, tag, 16U);
	zmesh_wipe_secret(tag, sizeof(tag));

	return put_ext_tlv(w, ZMESH_EXT_SUB_AUTH_MAC, ZMESH_EXT_FLAG_SIGNED,
			   body, (uint16_t)sizeof(body));
}

zmesh_err_t zmesh_ext_verify_cmdu(const uint8_t *cmdu_buf, size_t cmdu_len,
				  const struct zmesh_tlv_index *tlvs,
				  const uint8_t *psk, size_t psk_len,
				  uint32_t last_seen_seq, uint32_t *new_seq_out)
{
	uint8_t flags = 0U;
	size_t plen = 0U;
	const uint8_t *auth;
	size_t tlv_start;
	uint32_t seq;
	uint8_t tag[ZMESH_HASH256_BYTES];
	struct zmesh_span spans[2];
	int ok;

	if (!cmdu_buf || !tlvs || !psk || psk_len == 0U)
		return ZMESH_ERR_INVAL;
	auth = zmesh_ext_find_sub(tlvs, ZMESH_EXT_SUB_AUTH_MAC, &flags, &plen);
	if (!auth || plen < 28U)
		return ZMESH_ERR_AUTH;
	if (auth < cmdu_buf + ZMESH_1905_HDR_LEN + 3U + ZMESH_EXT_HDR_LEN ||
	    auth > cmdu_buf + cmdu_len)
		return ZMESH_ERR_PARSE;

	seq = get_be32(auth);
	if (seq <= last_seen_seq)
		return ZMESH_ERR_AUTH;

	tlv_start = (size_t)(auth - cmdu_buf) - (3U + ZMESH_EXT_HDR_LEN);
	spans[0].ptr = cmdu_buf;
	spans[0].n   = tlv_start;
	spans[1].ptr = auth;
	spans[1].n   = 12U;
	zmesh_mac256_spans(psk, psk_len, spans, 2U, tag);
	ok = zmesh_consttime_eq(tag, auth + 12, 16U);
	zmesh_wipe_secret(tag, sizeof(tag));
	if (!ok)
		return ZMESH_ERR_AUTH;

	if (new_seq_out)
		*new_seq_out = seq;
	return ZMESH_OK;
}

/* ---------------- Standard 1905.1 / EasyMesh R2 Builders ---------------- */

zmesh_err_t zmesh_1905_build_ack(uint8_t *buf, size_t cap, size_t *out_len, uint16_t mid)
{
	struct zmesh_cmdu_writer w;

	zmesh_cmdu_init(&w, buf, cap, ZMESH_CMDU_1905_ACK, mid, ZMESH_1905_FLAG_LAST_FRAG);
	return zmesh_cmdu_finish(&w, out_len);
}

zmesh_err_t zmesh_1905_build_discovery(uint8_t *buf, size_t cap, size_t *out_len,
				       uint16_t mid, const uint8_t al_mac[6],
				       const uint8_t if_mac[6],
				       const struct zmesh_ext_caps_msg *opt_ext)
{
	struct zmesh_cmdu_writer w;

	if (!al_mac || !if_mac)
		return ZMESH_ERR_INVAL;
	zmesh_cmdu_init(&w, buf, cap, ZMESH_CMDU_TOPO_DISCOVERY, mid,
			ZMESH_1905_FLAG_LAST_FRAG | ZMESH_1905_FLAG_RELAY);
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_AL_MAC, al_mac, 6U);
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_MAC_ADDR, if_mac, 6U);
	if (opt_ext)
		(void)zmesh_ext_put_caps(&w, opt_ext, 0U);
	return zmesh_cmdu_finish(&w, out_len);
}

/* Isolated small-frame helpers (<256 B stack each) for multi-radio 0x0003 */
static void put_topo_device_info(struct zmesh_cmdu_writer *w,
				 const uint8_t al_mac[6],
				 const struct zmesh_radio_ir *radios,
				 size_t radio_count)
{
	uint8_t dev_info[128];
	size_t off = 7U, i;
	uint8_t nif = 1U;

	memset(dev_info, 0, sizeof(dev_info));
	memcpy(dev_info, al_mac, 6U);
	/* Interface 0: IEEE 802.3ab Gigabit Ethernet LAN bridge */
	memcpy(dev_info + off, al_mac, 6U);
	dev_info[off + 6U] = 0x00U;
	dev_info[off + 7U] = 0x01U;
	dev_info[off + 8U] = 0x00U;
	off += 9U;

	for (i = 0U; radios && i < radio_count && i < ZMESH_MAX_RADIOS; ++i) {
		const struct zmesh_radio_ir *r = &radios[i];
		const uint8_t *imac;
		uint8_t bw_code = 2U;

		if (r->aux_iot || off + 19U > sizeof(dev_info))
			continue;
		imac = !zmesh_mac_is_zero(r->bssid) ? r->bssid : r->ruid;
		if (zmesh_mac_is_zero(imac))
			continue;
		if (r->bw_mhz <= 20U)       bw_code = 0U;
		else if (r->bw_mhz <= 40U)  bw_code = 1U;
		else if (r->bw_mhz <= 80U)  bw_code = 2U;
		else if (r->bw_mhz <= 160U) bw_code = 3U;
		else                        bw_code = 5U;

		memcpy(dev_info + off, imac, 6U);
		dev_info[off + 6U] = 0x01U;
		dev_info[off + 7U] = (r->bw_mhz >= 320U) ? 0x09U : 0x08U; /* 802.11ax/be */
		dev_info[off + 8U] = 10U;
		memcpy(dev_info + off + 9U, imac, 6U);
		dev_info[off + 15U] = 0x00U; /* Role = AP */
		dev_info[off + 16U] = bw_code;
		dev_info[off + 17U] = r->channel ? r->channel : ((r->band == 0U) ? 1U : 36U);
		dev_info[off + 18U] = r->channel;
		off += 19U;
		nif++;
	}
	dev_info[6] = nif;
	(void)zmesh_cmdu_put_tlv(w, ZMESH_TLV_DEVICE_INFO, dev_info, (uint16_t)off);
}

static void put_topo_device_id(struct zmesh_cmdu_writer *w,
			       const char *dev_name,
			       const char *vendor,
			       const char *model)
{
	uint8_t dev_id[192];

	if ((!dev_name || !dev_name[0]) && (!vendor || !vendor[0]) && (!model || !model[0]))
		return;
	memset(dev_id, 0, sizeof(dev_id));
	if (dev_name && dev_name[0])
		memcpy(dev_id, dev_name, strnlen(dev_name, 63U));
	if (vendor && vendor[0])
		memcpy(dev_id + 64U, vendor, strnlen(vendor, 63U));
	if (model && model[0])
		memcpy(dev_id + 128U, model, strnlen(model, 63U));
	(void)zmesh_cmdu_put_tlv(w, ZMESH_TLV_DEVICE_ID, dev_id, (uint16_t)sizeof(dev_id));
}

static void put_topo_oper_bss(struct zmesh_cmdu_writer *w,
			      const struct zmesh_radio_ir *radios,
			      size_t radio_count)
{
	uint8_t bss_buf[220];
	size_t off = 1U, i;
	uint8_t nrad = 0U;

	if (!radios || radio_count == 0U)
		return;
	for (i = 0U; i < radio_count && i < ZMESH_MAX_RADIOS; ++i) {
		const struct zmesh_radio_ir *r = &radios[i];
		const uint8_t *bssid;
		size_t slen;

		if (r->aux_iot || zmesh_mac_is_zero(r->ruid))
			continue;
		bssid = !zmesh_mac_is_zero(r->bssid) ? r->bssid : r->ruid;
		slen = strnlen(r->ssid, 32U);
		if (off + 14U + slen > sizeof(bss_buf))
			break;
		memcpy(bss_buf + off, r->ruid, 6U);
		off += 6U;
		bss_buf[off++] = 1U; /* 1 primary operational BSS on this radio */
		memcpy(bss_buf + off, bssid, 6U);
		off += 6U;
		bss_buf[off++] = (uint8_t)slen;
		if (slen > 0U) {
			memcpy(bss_buf + off, r->ssid, slen);
			off += slen;
		}
		nrad++;
	}
	if (nrad > 0U) {
		bss_buf[0] = nrad;
		(void)zmesh_cmdu_put_tlv(w, ZMESH_TLV_AP_OPER_BSS, bss_buf, (uint16_t)off);
	}
}

static void put_topo_assoc_clients(struct zmesh_cmdu_writer *w,
				   const struct zmesh_radio_ir *radios,
				   size_t radio_count,
				   const struct zmesh_sta_metric_ir *stas,
				   size_t sta_count)
{
	uint8_t cli_buf[320];
	size_t off = 1U, i, j;
	uint8_t nbss = 0U;

	if (!radios || radio_count == 0U || !stas || sta_count == 0U)
		return;
	for (i = 0U; i < radio_count && i < ZMESH_MAX_RADIOS; ++i) {
		const uint8_t *bssid = !zmesh_mac_is_zero(radios[i].bssid) ?
				       radios[i].bssid : radios[i].ruid;
		size_t hdr_pos;
		uint16_t nsta = 0U;

		if (radios[i].aux_iot || zmesh_mac_is_zero(bssid))
			continue;
		if (off + 8U > sizeof(cli_buf))
			break;
		hdr_pos = off;
		memcpy(cli_buf + off, bssid, 6U);
		off += 8U;
		for (j = 0U; j < sta_count && j < ZMESH_MAX_AGENT_STAS; ++j) {
			bool match = (memcmp(stas[j].bssid, bssid, 6U) == 0) ||
				     (radios[i].ifname[0] &&
				      strcmp(stas[j].ifname, radios[i].ifname) == 0);
			if (!match)
				continue;
			if (off + 8U > sizeof(cli_buf))
				break;
			memcpy(cli_buf + off, stas[j].mac, 6U);
			put_be16(cli_buf + off + 6U,
				 (uint16_t)(stas[j].online_sec > 65535U ? 65535U : stas[j].online_sec));
			off += 8U;
			nsta++;
		}
		if (nsta == 0U) {
			off = hdr_pos;
		} else {
			put_be16(cli_buf + hdr_pos + 6U, nsta);
			nbss++;
		}
	}
	if (nbss > 0U) {
		cli_buf[0] = nbss;
		(void)zmesh_cmdu_put_tlv(w, ZMESH_TLV_ASSOC_CLIENTS, cli_buf, (uint16_t)off);
	}
}

zmesh_err_t zmesh_1905_build_topo_resp_full(uint8_t *buf, size_t cap, size_t *out_len,
					    uint16_t mid, const uint8_t al_mac[6],
					    uint8_t map_service,
					    const char *dev_name,
					    const char *vendor,
					    const char *model,
					    const struct zmesh_radio_ir *radios,
					    size_t radio_count,
					    const struct zmesh_sta_metric_ir *stas,
					    size_t sta_count,
					    const struct zmesh_ext_caps_msg *opt_ext,
					    const struct zmesh_ext_telemetry_msg *opt_tel)
{
	struct zmesh_cmdu_writer w;
	uint8_t svc[2];
	uint8_t prof = ZMESH_MAP_PROFILE_R2;

	if (!al_mac)
		return ZMESH_ERR_INVAL;
	svc[0] = 1U;
	svc[1] = map_service;

	zmesh_cmdu_init(&w, buf, cap, ZMESH_CMDU_TOPO_RESPONSE, mid,
			ZMESH_1905_FLAG_LAST_FRAG);
	put_topo_device_info(&w, al_mac, radios, radio_count);
	put_topo_device_id(&w, dev_name, vendor, model);
	put_topo_oper_bss(&w, radios, radio_count);
	put_topo_assoc_clients(&w, radios, radio_count, stas, sta_count);
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_SUPPORTED_SERVICE, svc, 2U);
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_MULTIAP_PROFILE, &prof, 1U);
	if (opt_ext)
		(void)zmesh_ext_put_caps(&w, opt_ext, 0U);
	if (opt_tel)
		(void)zmesh_ext_put_telemetry(&w, opt_tel, 0U);
	return zmesh_cmdu_finish(&w, out_len);
}

zmesh_err_t zmesh_1905_build_topo_resp(uint8_t *buf, size_t cap, size_t *out_len,
				       uint16_t mid, const uint8_t al_mac[6],
				       uint8_t map_service,
				       const struct zmesh_ext_caps_msg *opt_ext)
{
	return zmesh_1905_build_topo_resp_full(buf, cap, out_len, mid, al_mac,
					       map_service, NULL, NULL, NULL,
					       NULL, 0U, NULL, 0U, opt_ext, NULL);
}

zmesh_err_t zmesh_1905_build_ap_cap_report(uint8_t *buf, size_t cap, size_t *out_len,
					   uint16_t mid,
					   const struct zmesh_radio_ir *radios,
					   size_t radio_count)
{
	struct zmesh_cmdu_writer w;
	uint8_t ap_cap = 0xC0U; /* Unassociated STA link metrics on/off-chan capable */
	/* FG-MIR-035 verified Profile-2 AP Cap layout: [0]=max_prio,[1]=0,[2]=cap_bits(KiB=0x40),[3]=max_vids */
	uint8_t p2_cap[4] = { 0U, 0U, 0x40U, 8U };
	size_t i;

	zmesh_cmdu_init(&w, buf, cap, ZMESH_CMDU_AP_CAP_REPORT, mid,
			ZMESH_1905_FLAG_LAST_FRAG);
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_AP_CAP, &ap_cap, 1U);

	for (i = 0U; radios && i < radio_count && i < ZMESH_MAX_RADIOS; ++i) {
		const struct zmesh_radio_ir *r = &radios[i];
		uint8_t rcap[32];
		size_t off = 8U;
		uint8_t noc = 0U;
		uint8_t txp = (uint8_t)((r->txpower_dbm > 0) ? r->txpower_dbm : 23);

		if (r->aux_iot || zmesh_mac_is_zero(r->ruid))
			continue;
		memcpy(rcap, r->ruid, 6U);
		rcap[6] = 4U; /* max BSS */
		/* FG-MIR-031 / FG-QWRT-006: Advertise only physical subband OpClasses! */
		if (r->band == 0U) {
			rcap[off++] = 81U; rcap[off++] = txp; rcap[off++] = 0U; noc++;
			if (r->bw_mhz >= 40U) {
				rcap[off++] = 83U; rcap[off++] = txp; rcap[off++] = 0U; noc++;
			}
		} else if (r->band == 2U) {
			rcap[off++] = 131U; rcap[off++] = txp; rcap[off++] = 0U; noc++;
			if (r->bw_mhz >= 80U) {
				rcap[off++] = 133U; rcap[off++] = txp; rcap[off++] = 0U; noc++;
			}
			if (r->bw_mhz >= 160U) {
				rcap[off++] = 134U; rcap[off++] = txp; rcap[off++] = 0U; noc++;
			}
		} else {
			bool has_low = (r->subband_mask == 0U) ||
				       ((r->subband_mask & ZMESH_SUBBAND_5GL) != 0U);
			bool has_high = (r->subband_mask == 0U) ||
					((r->subband_mask & ZMESH_SUBBAND_5GH) != 0U);
			if (has_low) {
				rcap[off++] = 115U; rcap[off++] = txp; rcap[off++] = 0U; noc++;
				rcap[off++] = 118U; rcap[off++] = txp; rcap[off++] = 0U; noc++;
			}
			if (has_high) {
				rcap[off++] = 121U; rcap[off++] = txp; rcap[off++] = 0U; noc++;
				rcap[off++] = 125U; rcap[off++] = txp; rcap[off++] = 0U; noc++;
			}
			if (r->bw_mhz >= 80U) {
				rcap[off++] = 128U; rcap[off++] = txp; rcap[off++] = 0U; noc++;
			}
			if (r->bw_mhz >= 160U) {
				rcap[off++] = 129U; rcap[off++] = txp; rcap[off++] = 0U; noc++;
			}
		}
		rcap[7] = noc;
		(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_AP_RADIO_BASIC_CAPS, rcap, (uint16_t)off);
	}
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_PROFILE2_AP_CAP, p2_cap, 4U);
	return zmesh_cmdu_finish(&w, out_len);
}

zmesh_err_t zmesh_1905_build_chan_sel_resp(uint8_t *buf, size_t cap, size_t *out_len,
					   uint16_t mid,
					   const struct zmesh_radio_ir *radios,
					   size_t radio_count)
{
	struct zmesh_cmdu_writer w;
	size_t i;

	zmesh_cmdu_init(&w, buf, cap, ZMESH_CMDU_CHAN_SEL_RESP, mid,
			ZMESH_1905_FLAG_LAST_FRAG);
	for (i = 0U; radios && i < radio_count && i < ZMESH_MAX_RADIOS; ++i) {
		uint8_t resp[7];

		if (radios[i].aux_iot || zmesh_mac_is_zero(radios[i].ruid))
			continue;
		memcpy(resp, radios[i].ruid, 6U);
		resp[6] = 0x00U; /* 0x00 = Accept */
		(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_CHAN_SEL_RESP, resp, 7U);
	}
	return zmesh_cmdu_finish(&w, out_len);
}

zmesh_err_t zmesh_1905_build_oper_chan_report(uint8_t *buf, size_t cap, size_t *out_len,
					      uint16_t mid,
					      const struct zmesh_radio_ir *radios,
					      size_t radio_count)
{
	struct zmesh_cmdu_writer w;
	size_t i;

	zmesh_cmdu_init(&w, buf, cap, ZMESH_CMDU_OPER_CHAN_REPORT, mid,
			ZMESH_1905_FLAG_LAST_FRAG);
	for (i = 0U; radios && i < radio_count && i < ZMESH_MAX_RADIOS; ++i) {
		const struct zmesh_radio_ir *r = &radios[i];
		uint8_t rpt[14];
		uint8_t ch = r->channel ? r->channel : ((r->band == 0U) ? 1U : 36U);
		uint8_t oc20 = zmesh_channel_to_opclass_20m(ch, r->band);
		uint8_t cch = ch;
		uint8_t oc_wide = radio_wide_opclass(r, &cch);
		size_t off = 7U;

		if (r->aux_iot || zmesh_mac_is_zero(r->ruid))
			continue;
		memcpy(rpt, r->ruid, 6U);
		/* INV-PRPL-03: Pair 20MHz primary OpClass + Wide OpClass when bw >= 40MHz */
		rpt[off++] = oc20;
		rpt[off++] = ch;
		if (oc_wide != oc20) {
			rpt[6] = 2U;
			rpt[off++] = oc_wide;
			rpt[off++] = cch;
		} else {
			rpt[6] = 1U;
		}
		rpt[off++] = (uint8_t)((r->txpower_dbm > 0) ? r->txpower_dbm : 23);
		(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_OPER_CHAN_REPORT, rpt, (uint16_t)off);
	}
	return zmesh_cmdu_finish(&w, out_len);
}

zmesh_err_t zmesh_1905_build_ap_metrics_resp(uint8_t *buf, size_t cap, size_t *out_len,
					     uint16_t mid,
					     const struct zmesh_radio_ir *radios,
					     size_t radio_count,
					     const struct zmesh_sta_metric_ir *stas,
					     size_t sta_count)
{
	struct zmesh_cmdu_writer w;
	size_t i, j;

	zmesh_cmdu_init(&w, buf, cap, ZMESH_CMDU_AP_METRICS_RESP, mid,
			ZMESH_1905_FLAG_LAST_FRAG);
	for (i = 0U; radios && i < radio_count && i < ZMESH_MAX_RADIOS; ++i) {
		const struct zmesh_radio_ir *r = &radios[i];
		const uint8_t *bssid = !zmesh_mac_is_zero(r->bssid) ? r->bssid : r->ruid;
		uint8_t apm[13];
		uint8_t r2m[10];
		uint16_t nsta = 0U;

		if (r->aux_iot || zmesh_mac_is_zero(bssid))
			continue;
		for (j = 0U; stas && j < sta_count; ++j) {
			if (memcmp(stas[j].bssid, bssid, 6U) == 0 ||
			    (r->ifname[0] && strcmp(stas[j].ifname, r->ifname) == 0))
				nsta++;
		}
		/* TLV 0x94 AP Metrics: BSSID(6) + Util(1) + STAs(2) + ESP_Mask(1, AC_BE=0x80) + ESP_BE(3) */
		memcpy(apm, bssid, 6U);
		apm[6] = 25U; /* ~10% baseline utilization */
		put_be16(apm + 7U, nsta);
		apm[9]  = 0x80U; /* INV-PRPL-04: include AC_BE */
		apm[10] = 0xF9U;
		apm[11] = 0x40U;
		apm[12] = 0x00U;
		(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_AP_METRICS, apm, 13U);

		/* TLV 0xC6 Profile-2 Radio Metrics (10B): RUID(6) + Noise(1) + Tx(1) + RxSelf(1) + RxOther(1) */
		memcpy(r2m, r->ruid, 6U);
		r2m[6] = 20U; /* -90 dBm noise floor */
		r2m[7] = 10U;
		r2m[8] = 5U;
		r2m[9] = 5U;
		(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_PROFILE2_RADIO_METRIC, r2m, 10U);
	}

	for (j = 0U; stas && j < sta_count && j < ZMESH_MAX_AGENT_STAS; ++j) {
		uint8_t slm[26];

		memcpy(slm, stas[j].mac, 6U);
		slm[6] = 1U;
		memcpy(slm + 7U, stas[j].bssid, 6U);
		put_be32(slm + 13U, 50U); /* 50ms measurement age */
		put_be32(slm + 17U, (uint32_t)stas[j].tx_mbps);
		put_be32(slm + 21U, (uint32_t)stas[j].rx_mbps);
		slm[25] = stas[j].rcpi ? stas[j].rcpi : 120U;
		(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_ASSOC_STA_LINK_METRIC, slm, 26U);
	}
	return zmesh_cmdu_finish(&w, out_len);
}

zmesh_err_t zmesh_1905_build_autocfg_search(uint8_t *buf, size_t cap, size_t *out_len,
					    uint16_t mid, const uint8_t al_mac[6],
					    uint8_t band,
					    const struct zmesh_ext_caps_msg *opt_ext)
{
	struct zmesh_cmdu_writer w;
	uint8_t role = ZMESH_1905_ROLE_REGISTRAR;
	uint8_t svc[2] = { 1U, ZMESH_MAP_SVC_CONTROLLER };
	uint8_t prof = ZMESH_MAP_PROFILE_R2;

	if (!al_mac)
		return ZMESH_ERR_INVAL;
	zmesh_cmdu_init(&w, buf, cap, ZMESH_CMDU_AP_AUTOCFG_SEARCH, mid,
			ZMESH_1905_FLAG_LAST_FRAG | ZMESH_1905_FLAG_RELAY);
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_AL_MAC, al_mac, 6U);
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_SEARCHED_ROLE, &role, 1U);
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_AUTOCFG_FREQ_BAND, &band, 1U);
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_SEARCHED_SERVICE, svc, 2U);
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_MULTIAP_PROFILE, &prof, 1U);
	if (opt_ext)
		(void)zmesh_ext_put_caps(&w, opt_ext, 0U);
	return zmesh_cmdu_finish(&w, out_len);
}

zmesh_err_t zmesh_1905_build_autocfg_resp(uint8_t *buf, size_t cap, size_t *out_len,
					  uint16_t mid, uint8_t band,
					  const struct zmesh_ext_caps_msg *opt_ext)
{
	struct zmesh_cmdu_writer w;
	uint8_t role = ZMESH_1905_ROLE_REGISTRAR;
	uint8_t svc[2] = { 1U, ZMESH_MAP_SVC_CONTROLLER };
	uint8_t prof = ZMESH_MAP_PROFILE_R2;

	zmesh_cmdu_init(&w, buf, cap, ZMESH_CMDU_AP_AUTOCFG_RESP, mid,
			ZMESH_1905_FLAG_LAST_FRAG);
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_SUPPORTED_ROLE, &role, 1U);
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_SUPPORTED_FREQ_BAND, &band, 1U);
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_SUPPORTED_SERVICE, svc, 2U);
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_MULTIAP_PROFILE, &prof, 1U);
	if (opt_ext)
		(void)zmesh_ext_put_caps(&w, opt_ext, 0U);
	return zmesh_cmdu_finish(&w, out_len);
}

zmesh_err_t zmesh_1905_build_autocfg_renew(uint8_t *buf, size_t cap, size_t *out_len,
					   uint16_t mid, const uint8_t al_mac[6],
					   uint8_t band)
{
	struct zmesh_cmdu_writer w;
	uint8_t role = ZMESH_1905_ROLE_REGISTRAR;

	if (!al_mac)
		return ZMESH_ERR_INVAL;
	zmesh_cmdu_init(&w, buf, cap, ZMESH_CMDU_AP_AUTOCFG_RENEW, mid,
			ZMESH_1905_FLAG_LAST_FRAG | ZMESH_1905_FLAG_RELAY);
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_AL_MAC, al_mac, 6U);
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_SUPPORTED_ROLE, &role, 1U);
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_SUPPORTED_FREQ_BAND, &band, 1U);
	return zmesh_cmdu_finish(&w, out_len);
}

zmesh_err_t zmesh_1905_build_client_steer(uint8_t *buf, size_t cap, size_t *out_len,
					  uint16_t mid, const struct zmesh_roam_req_ir *req)
{
	struct zmesh_cmdu_writer w;
	uint8_t steer[28];
	uint8_t op_class, ch;
	bool is_soft;
	uint16_t timer_tu;

	if (!req)
		return ZMESH_ERR_INVAL;
	ch = req->dst_channel ? req->dst_channel : 36U;
	op_class = req->dst_op_class ? req->dst_op_class :
		   zmesh_calc_global_opclass((ch <= 14U) ? 0U : 1U, ch, 20U);
	is_soft = ((req->steer_flags & ZMESH_STEER_F_SOFT) != 0U) &&
		  ((req->steer_flags & ZMESH_STEER_F_HARD) == 0U);
	timer_tu = is_soft ? 0U : (req->disassoc_timer ? req->disassoc_timer : 100U);
	memcpy(steer, req->src_bssid, 6U);
	steer[6] = is_soft ? 0xA0U : 0xE0U;
	put_be16(steer + 7, 0U);
	put_be16(steer + 9, timer_tu);
	steer[11] = 1U;
	memcpy(steer + 12, req->sta_mac, 6U);
	steer[18] = 1U;
	memcpy(steer + 19, req->dst_bssid, 6U);
	steer[25] = op_class;
	steer[26] = ch;

	zmesh_cmdu_init(&w, buf, cap, ZMESH_CMDU_CLIENT_STEER_REQ, mid,
			ZMESH_1905_FLAG_LAST_FRAG);
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_STEERING_REQ, steer, 27U);
	return zmesh_cmdu_finish(&w, out_len);
}

zmesh_err_t zmesh_1905_build_btm_report(uint8_t *buf, size_t cap, size_t *out_len,
					uint16_t mid,
					const struct zmesh_btm_report_ev *ev)
{
	struct zmesh_cmdu_writer w;
	uint8_t rpt[19];
	uint16_t rlen = 13U;

	if (!buf || !out_len || !ev)
		return ZMESH_ERR_INVAL;
	memcpy(rpt, ev->src_bssid, 6U);
	memcpy(rpt + 6U, ev->sta_mac, 6U);
	rpt[12] = ev->status_code;
	if (ev->has_target_bssid && !zmesh_mac_is_zero(ev->target_bssid)) {
		memcpy(rpt + 13U, ev->target_bssid, 6U);
		rlen = 19U;
	}
	zmesh_cmdu_init(&w, buf, cap, ZMESH_CMDU_CLIENT_STEER_BTM, mid,
			ZMESH_1905_FLAG_LAST_FRAG);
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_STEERING_BTM_RPT, rpt, rlen);
	return zmesh_cmdu_finish(&w, out_len);
}

zmesh_err_t zmesh_1905_parse_btm_report(const struct zmesh_tlv_index *tlvs,
					struct zmesh_btm_report_ev *out)
{
	const struct zmesh_tlv_span *sp;

	if (!tlvs || !out)
		return ZMESH_ERR_INVAL;
	sp = zmesh_tlv_find(tlvs, ZMESH_TLV_STEERING_BTM_RPT);
	if (!sp || sp->len < 13U)
		return ZMESH_ERR_NOENT;
	memset(out, 0, sizeof(*out));
	memcpy(out->src_bssid, sp->val, 6U);
	memcpy(out->sta_mac, sp->val + 6U, 6U);
	out->status_code = sp->val[12];
	if (sp->len >= 19U && !zmesh_mac_is_zero(sp->val + 13U)) {
		memcpy(out->target_bssid, sp->val + 13U, 6U);
		out->has_target_bssid = true;
	}
	return ZMESH_OK;
}

/* ---------------- WSC 2.0 M1-M2 (Optional -DZMESH_NO_WSC) ---------------- */
#ifndef ZMESH_NO_WSC

#define WSC_ATTR_AUTH_TYPE         0x1003U
#define WSC_ATTR_AUTH_TYPE_FLAGS   0x1004U
#define WSC_ATTR_AUTHENTICATOR     0x1005U
#define WSC_ATTR_CREDENTIAL        0x100EU
#define WSC_ATTR_ENCR_TYPE         0x100FU
#define WSC_ATTR_ENCR_TYPE_FLAGS   0x1010U
#define WSC_ATTR_ENCR_SETTINGS     0x1018U
#define WSC_ATTR_ENROLLEE_NONCE    0x101AU
#define WSC_ATTR_KEY_WRAP_AUTH     0x101EU
#define WSC_ATTR_MAC_ADDR          0x1020U
#define WSC_ATTR_MANUFACTURER      0x1021U
#define WSC_ATTR_MSG_TYPE          0x1022U
#define WSC_ATTR_MODEL_NAME        0x1023U
#define WSC_ATTR_NETWORK_KEY       0x1027U
#define WSC_ATTR_PUBLIC_KEY        0x1032U
#define WSC_ATTR_REGISTRAR_NONCE   0x1039U
#define WSC_ATTR_RF_BANDS          0x103CU
#define WSC_ATTR_SERIAL_NUMBER     0x1042U
#define WSC_ATTR_SSID              0x1045U
#define WSC_ATTR_UUID_E            0x1047U
#define WSC_ATTR_UUID_R            0x1048U
#define WSC_ATTR_VENDOR_EXT        0x1049U
#define WSC_ZMESH_BACKHAUL         0x01U	/* vendor extension, OUI 02:5A:4D */
#define WSC_ATTR_VERSION           0x104AU

#define WSC_MSG_M1                 0x04U
#define WSC_MSG_M2                 0x05U

/* WFA EasyMesh R2+ WSC AuthType bits: 0x0001=Open, 0x0020=WPA2-PSK, 0x0040=SAE */
#define WSC_AUTH_OPEN              0x0001U
#define WSC_AUTH_WPA2PSK           0x0020U
#define WSC_AUTH_SAE               0x0040U
#define WSC_AUTH_WPA2PSK_SAE       0x0060U

static bool wsc_put_attr(uint8_t *buf, size_t cap, size_t *off,
			 uint16_t attr, const void *val, uint16_t len)
{
	if (!buf || !off || *off + 4U + (size_t)len > cap)
		return false;
	put_be16(buf + *off, attr);
	put_be16(buf + *off + 2U, len);
	*off += 4U;
	if (len > 0U && val)
		memcpy(buf + *off, val, len);
	*off += len;
	return true;
}

static bool wsc_put_u8(uint8_t *buf, size_t cap, size_t *off, uint16_t attr, uint8_t v)
{
	return wsc_put_attr(buf, cap, off, attr, &v, 1U);
}

static bool wsc_put_u16(uint8_t *buf, size_t cap, size_t *off, uint16_t attr, uint16_t v)
{
	uint8_t tmp[2];
	put_be16(tmp, v);
	return wsc_put_attr(buf, cap, off, attr, tmp, 2U);
}

static const uint8_t *wsc_find_attr(const uint8_t *buf, size_t len,
				    uint16_t target, uint16_t *alen_out)
{
	size_t off = 0U;

	while (off + 4U <= len) {
		uint16_t t = get_be16(buf + off);
		uint16_t l = get_be16(buf + off + 2U);

		off += 4U;
		if (off + l > len)
			return NULL;
		if (t == target) {
			if (alen_out)
				*alen_out = l;
			return buf + off;
		}
		off += l;
	}
	return NULL;
}

static char g_wsc_vendor[32] = "ZWRT";
static char g_wsc_model[48]  = "ZMesh-Agent";
static char g_wsc_serial[24] = "";

static void copy_wsc_str(char *dst, size_t cap, const char *src)
{
	size_t n;

	if (!dst || cap == 0U || !src || !src[0])
		return;
	n = strnlen(src, cap - 1U);
	memcpy(dst, src, n);
	dst[n] = '\0';
}

void zmesh_wsc_set_device_info(const char *vendor, const char *model, const char *serial)
{
	copy_wsc_str(g_wsc_vendor, sizeof(g_wsc_vendor), vendor);
	copy_wsc_str(g_wsc_model,  sizeof(g_wsc_model),  model);
	copy_wsc_str(g_wsc_serial, sizeof(g_wsc_serial), serial);
}

void zmesh_wsc_session_clear(struct zmesh_wsc_session *sess)
{
	if (!sess)
		return;
	zmesh_wipe_secret(sess, sizeof(*sess));
}

zmesh_err_t zmesh_wsc_build_m1_cmdu(struct zmesh_wsc_session *sess,
				    const uint8_t al_mac[6], const uint8_t ruid[6],
				    uint16_t mid,
				    const struct zmesh_ext_caps_msg *opt_ext,
				    uint8_t *buf, size_t cap, size_t *out_len)
{
	static const uint8_t wfa_ext_v2[6] = { 0x00, 0x37, 0x2A, 0x00, 0x01, 0x20 };
	uint8_t uuid_e[16];
	struct zmesh_cmdu_writer w;
	size_t off = 0U;

	if (!sess || !al_mac || !ruid || !buf)
		return ZMESH_ERR_INVAL;
	zmesh_wsc_session_clear(sess);
	memcpy(sess->enrollee_mac, al_mac, 6U);
	zmesh_rng_bytes(sess->dh_priv, sizeof(sess->dh_priv));
	zmesh_rng_bytes(sess->nonce_e, sizeof(sess->nonce_e));
	if (zmesh_dh1536_pubkey(sess->dh_priv, sess->dh_pub) != 0)
		return ZMESH_ERR_IO;

	memset(uuid_e, 0x5AU, sizeof(uuid_e));
	memcpy(uuid_e + 10, al_mac, 6U);

	uint8_t basic_cap[11];

	if (!wsc_put_u8(sess->m1_raw, sizeof(sess->m1_raw), &off, WSC_ATTR_VERSION, 0x10U) ||
	    !wsc_put_u8(sess->m1_raw, sizeof(sess->m1_raw), &off, WSC_ATTR_MSG_TYPE, WSC_MSG_M1) ||
	    !wsc_put_attr(sess->m1_raw, sizeof(sess->m1_raw), &off, WSC_ATTR_UUID_E, uuid_e, 16U) ||
	    !wsc_put_attr(sess->m1_raw, sizeof(sess->m1_raw), &off, WSC_ATTR_MAC_ADDR, al_mac, 6U) ||
	    !wsc_put_attr(sess->m1_raw, sizeof(sess->m1_raw), &off, WSC_ATTR_ENROLLEE_NONCE,
			  sess->nonce_e, 16U) ||
	    !wsc_put_attr(sess->m1_raw, sizeof(sess->m1_raw), &off, WSC_ATTR_PUBLIC_KEY,
			  sess->dh_pub, ZMESH_MODP1536_LEN) ||
	    !wsc_put_u16(sess->m1_raw, sizeof(sess->m1_raw), &off, WSC_ATTR_AUTH_TYPE_FLAGS, 0x0063U) ||
	    !wsc_put_u16(sess->m1_raw, sizeof(sess->m1_raw), &off, WSC_ATTR_ENCR_TYPE_FLAGS, 0x0009U) ||
	    !wsc_put_attr(sess->m1_raw, sizeof(sess->m1_raw), &off, WSC_ATTR_MANUFACTURER,
			  g_wsc_vendor, (uint16_t)strlen(g_wsc_vendor)) ||
	    !wsc_put_attr(sess->m1_raw, sizeof(sess->m1_raw), &off, WSC_ATTR_MODEL_NAME,
			  g_wsc_model, (uint16_t)strlen(g_wsc_model)) ||
	    (g_wsc_serial[0] &&
	     !wsc_put_attr(sess->m1_raw, sizeof(sess->m1_raw), &off, WSC_ATTR_SERIAL_NUMBER,
			   g_wsc_serial, (uint16_t)strlen(g_wsc_serial))) ||
	    !wsc_put_u8(sess->m1_raw, sizeof(sess->m1_raw), &off, WSC_ATTR_RF_BANDS, 0x03U) ||
	    !wsc_put_attr(sess->m1_raw, sizeof(sess->m1_raw), &off, WSC_ATTR_VENDOR_EXT,
			  wfa_ext_v2, sizeof(wfa_ext_v2))) {
		return ZMESH_ERR_NOSPC;
	}
	sess->m1_len = off;
	sess->active = true;

	/* IEEE 1905.1 / Multi-AP 0x85 AP Radio Basic Capabilities TLV */
	memcpy(basic_cap, ruid, 6U);
	basic_cap[6]  = 4U;   /* max BSS */
	basic_cap[7]  = 1U;   /* num operating classes */
	basic_cap[8]  = 81U;  /* 2.4G 20MHz */
	basic_cap[9]  = 20U;  /* max tx power dBm */
	basic_cap[10] = 0U;   /* non-operable channels */

	zmesh_cmdu_init(&w, buf, cap, ZMESH_CMDU_AP_AUTOCFG_WSC, mid, ZMESH_1905_FLAG_LAST_FRAG);
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_AP_RADIO_ID, ruid, 6U);
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_AP_RADIO_BASIC_CAPS, basic_cap, sizeof(basic_cap));
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_WSC, sess->m1_raw, (uint16_t)sess->m1_len);
	if (opt_ext)
		(void)zmesh_ext_put_caps(&w, opt_ext, 0U);
	return zmesh_cmdu_finish(&w, out_len);
}

zmesh_err_t zmesh_wsc_parse_m1_tlv(const uint8_t *wsc_val, size_t wsc_len,
				   struct zmesh_wsc_session *sess)
{
	const uint8_t *mtype, *mac, *nonce, *pub;
	uint16_t l = 0U;

	if (!wsc_val || !sess || wsc_len < 32U || wsc_len > sizeof(sess->m1_raw))
		return ZMESH_ERR_PARSE;
	zmesh_wsc_session_clear(sess);

	mtype = wsc_find_attr(wsc_val, wsc_len, WSC_ATTR_MSG_TYPE, &l);
	if (!mtype || l != 1U || mtype[0] != WSC_MSG_M1)
		return ZMESH_ERR_PARSE;

	mac = wsc_find_attr(wsc_val, wsc_len, WSC_ATTR_MAC_ADDR, &l);
	if (!mac || l != 6U)
		return ZMESH_ERR_PARSE;

	nonce = wsc_find_attr(wsc_val, wsc_len, WSC_ATTR_ENROLLEE_NONCE, &l);
	if (!nonce || l != 16U)
		return ZMESH_ERR_PARSE;

	pub = wsc_find_attr(wsc_val, wsc_len, WSC_ATTR_PUBLIC_KEY, &l);
	if (!pub || l != ZMESH_MODP1536_LEN)
		return ZMESH_ERR_PARSE;

	memcpy(sess->enrollee_mac, mac, 6U);
	memcpy(sess->nonce_e, nonce, 16U);
	memcpy(sess->peer_pub, pub, ZMESH_MODP1536_LEN);
	memcpy(sess->m1_raw, wsc_val, wsc_len);
	sess->m1_len = wsc_len;
	{
		const uint8_t *a;
		uint16_t al = 0U;
		a = wsc_find_attr(wsc_val, wsc_len, WSC_ATTR_MANUFACTURER, &al);
		if (a && al > 0U) {
			size_t n = (al < sizeof(sess->peer_vendor) - 1U) ? al : sizeof(sess->peer_vendor) - 1U;
			memcpy(sess->peer_vendor, a, n);
			sess->peer_vendor[n] = '\0';
		}
		a = wsc_find_attr(wsc_val, wsc_len, WSC_ATTR_MODEL_NAME, &al);
		if (a && al > 0U) {
			size_t n = (al < sizeof(sess->peer_model) - 1U) ? al : sizeof(sess->peer_model) - 1U;
			memcpy(sess->peer_model, a, n);
			sess->peer_model[n] = '\0';
		}
		a = wsc_find_attr(wsc_val, wsc_len, WSC_ATTR_SERIAL_NUMBER, &al);
		if (a && al > 0U) {
			size_t n = (al < sizeof(sess->peer_serial) - 1U) ? al : sizeof(sess->peer_serial) - 1U;
			memcpy(sess->peer_serial, a, n);
			sess->peer_serial[n] = '\0';
		}
	}
	sess->active = true;
	return ZMESH_OK;
}

zmesh_err_t zmesh_wsc_build_m2_cmdu(struct zmesh_wsc_session *sess,
				    const uint8_t ruid[6],
				    const struct zmesh_intent_ir *intent,
				    uint16_t mid,
				    const struct zmesh_ext_caps_msg *opt_ext,
				    uint8_t *buf, size_t cap, size_t *out_len)
{
	static const uint8_t wfa_map_ext[9] = { 0x00, 0x37, 0x2A, 0x00, 0x01, 0x20, 0x06, 0x01, 0x60 };
	uint8_t uuid_r[16];
	uint8_t iv[16];
	uint8_t kwa[ZMESH_HASH256_BYTES];
	uint8_t auth_tag[ZMESH_HASH256_BYTES];
	struct zmesh_span spans[2];
	struct zmesh_cmdu_writer w;
	uint8_t *cred = NULL;
	uint8_t *enc  = NULL;
	size_t cred_off = 0U, enc_len = 0U, m2_off = 0U;
	size_t slen, plen;
	uint16_t auth_type, encr_type;

	if (!sess || !sess->active || !ruid || !intent || !buf)
		return ZMESH_ERR_INVAL;

	zmesh_rng_bytes(sess->dh_priv, sizeof(sess->dh_priv));
	zmesh_rng_bytes(sess->nonce_r, sizeof(sess->nonce_r));
	zmesh_rng_bytes(iv, sizeof(iv));
	if (zmesh_dh1536_pubkey(sess->dh_priv, sess->dh_pub) != 0 ||
	    zmesh_dh1536_shared(sess->dh_priv, sess->peer_pub, sess->dh_shared) != 0)
		return ZMESH_ERR_IO;

	zmesh_wsc_kdf_keys(sess->dh_shared, sess->nonce_e, sess->enrollee_mac,
			   sess->nonce_r, sess->auth_key, sess->wrap_key);

	cred = sess->scratch;
	enc  = sess->scratch + 224U;
	memset(sess->scratch, 0, sizeof(sess->scratch));

	slen = strnlen(intent->ssid, 32U);
	plen = strnlen(intent->passphrase, 64U);
	/* FG-QWRT-009: Unified ZMESH_AKM_* <-> WSC_ATTR_AUTH_TYPE encoding */
	if (plen == 0U || (intent->akm_mask & ZMESH_AKM_OPEN) != 0U) {
		auth_type = WSC_AUTH_OPEN;
		encr_type = 0x0001U;
	} else if ((intent->akm_mask & ZMESH_AKM_PSK2_SAE) == ZMESH_AKM_PSK2_SAE) {
		auth_type = WSC_AUTH_WPA2PSK_SAE;
		encr_type = 0x0008U;
	} else if ((intent->akm_mask & ZMESH_AKM_SAE) != 0U) {
		auth_type = WSC_AUTH_SAE;
		encr_type = 0x0008U;
	} else {
		auth_type = WSC_AUTH_WPA2PSK;
		encr_type = 0x0008U;
	}

	if (!wsc_put_attr(cred, 200U, &cred_off, WSC_ATTR_SSID, intent->ssid, (uint16_t)slen) ||
	    !wsc_put_u16(cred, 200U, &cred_off, WSC_ATTR_AUTH_TYPE, auth_type) ||
	    !wsc_put_u16(cred, 200U, &cred_off, WSC_ATTR_ENCR_TYPE, encr_type) ||
	    !wsc_put_attr(cred, 200U, &cred_off, WSC_ATTR_NETWORK_KEY, intent->passphrase, (uint16_t)plen) ||
	    !wsc_put_attr(cred, 200U, &cred_off, WSC_ATTR_MAC_ADDR, sess->enrollee_mac, 6U) ||
	    !wsc_put_attr(cred, 200U, &cred_off, WSC_ATTR_VENDOR_EXT, wfa_map_ext, sizeof(wfa_map_ext)))
		return ZMESH_ERR_NOSPC;

	zmesh_mac256_oneshot(sess->auth_key, sizeof(sess->auth_key), cred, cred_off, kwa);
	if (!wsc_put_attr(cred, 224U, &cred_off, WSC_ATTR_KEY_WRAP_AUTH, kwa, 8U))
		return ZMESH_ERR_NOSPC;
	zmesh_wipe_secret(kwa, sizeof(kwa));

	memcpy(enc, iv, 16U);
	if (zmesh_cbc128_seal_padded(sess->wrap_key, iv, cred, cred_off,
				     enc + 16U, 256U, &enc_len) != 0)
		return ZMESH_ERR_IO;

	if (cap < ZMESH_1905_HDR_LEN + 9U + 3U + 560U)
		return ZMESH_ERR_NOSPC;

	{
		uint8_t *m2 = buf + cap - 560U;
		size_t m2_cap = 560U;

		memset(uuid_r, 0xA5U, sizeof(uuid_r));
		memcpy(uuid_r + 10, ruid, 6U);

		if (!wsc_put_u8(m2, m2_cap, &m2_off, WSC_ATTR_VERSION, 0x10U) ||
		    !wsc_put_u8(m2, m2_cap, &m2_off, WSC_ATTR_MSG_TYPE, WSC_MSG_M2) ||
		    !wsc_put_attr(m2, m2_cap, &m2_off, WSC_ATTR_ENROLLEE_NONCE, sess->nonce_e, 16U) ||
		    !wsc_put_attr(m2, m2_cap, &m2_off, WSC_ATTR_REGISTRAR_NONCE, sess->nonce_r, 16U) ||
		    !wsc_put_attr(m2, m2_cap, &m2_off, WSC_ATTR_UUID_R, uuid_r, 16U) ||
		    !wsc_put_attr(m2, m2_cap, &m2_off, WSC_ATTR_PUBLIC_KEY, sess->dh_pub, ZMESH_MODP1536_LEN) ||
		    !wsc_put_u16(m2, m2_cap, &m2_off, WSC_ATTR_AUTH_TYPE_FLAGS, 0x0063U) ||
		    !wsc_put_u16(m2, m2_cap, &m2_off, WSC_ATTR_ENCR_TYPE_FLAGS, 0x0009U) ||
		    !wsc_put_attr(m2, m2_cap, &m2_off, WSC_ATTR_ENCR_SETTINGS,
				  enc, (uint16_t)(16U + enc_len)))
			return ZMESH_ERR_NOSPC;

		spans[0].ptr = sess->m1_raw;
		spans[0].n   = sess->m1_len;
		spans[1].ptr = m2;
		spans[1].n   = m2_off;
		zmesh_mac256_spans(sess->auth_key, sizeof(sess->auth_key), spans, 2U, auth_tag);
		if (!wsc_put_attr(m2, m2_cap, &m2_off, WSC_ATTR_AUTHENTICATOR, auth_tag, 8U))
			return ZMESH_ERR_NOSPC;
		zmesh_wipe_secret(auth_tag, sizeof(auth_tag));

		if (ZMESH_1905_HDR_LEN + 9U + 3U + m2_off + 64U > cap - 560U)
			return ZMESH_ERR_NOSPC;

		zmesh_cmdu_init(&w, buf, cap, ZMESH_CMDU_AP_AUTOCFG_WSC, mid, ZMESH_1905_FLAG_LAST_FRAG);
		(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_AP_RADIO_ID, ruid, 6U);
		(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_WSC, m2, (uint16_t)m2_off);
		if (opt_ext)
			(void)zmesh_ext_put_caps(&w, opt_ext, 0U);
		return zmesh_cmdu_finish(&w, out_len);
	}
}

static void wsc_parse_backhaul(const uint8_t *p, size_t len, struct zmesh_wsc_backhaul *bh)
{
	static const uint8_t head[4] = { ZMESH_EXT_OUI_0, ZMESH_EXT_OUI_1, ZMESH_EXT_OUI_2,
					 WSC_ZMESH_BACKHAUL };

	while (len >= 4U) {
		uint16_t type = get_be16(p), l = get_be16(p + 2);
		size_t id_l, key_l;

		if ((size_t)l + 4U > len)
			return;
		p += 4;
		len -= 4U;
		if (type == WSC_ATTR_VENDOR_EXT && l >= 7U && memcmp(p, head, 4U) == 0) {
			id_l = p[6];
			if (id_l > 32U || 7U + id_l > l)
				return;
			key_l = (size_t)l - 7U - id_l;
			if (key_l > 63U)
				return;
			memset(bh, 0, sizeof(*bh));
			bh->mode    = p[4];
			bh->channel = p[5];
			memcpy(bh->mesh_id, p + 7, id_l);
			memcpy(bh->key, p + 7 + id_l, key_l);
			bh->present = true;
			return;
		}
		p += l;
		len -= l;
	}
}

zmesh_err_t zmesh_wsc_parse_m2_tlv(struct zmesh_wsc_session *sess,
				   const uint8_t *wsc_val, size_t wsc_len,
				   struct zmesh_intent_ir *intent_out)
{
	const uint8_t *mtype, *ne, *nr, *pub, *enc, *auth;
	const uint8_t *cred_wrap, *plain_ptr, *ssid, *psk, *atype_p, *kwa_attr;
	uint16_t l = 0U, enc_l = 0U, cred_l = 0U, ssid_l = 0U, psk_l = 0U, at_l = 0U, kwa_l = 0U;
	uint8_t tag[ZMESH_HASH256_BYTES];
	struct zmesh_span spans[2];
	size_t plain_len = 0U, parse_len = 0U;
	int ok;

	if (!sess || !sess->active || !wsc_val || !intent_out || wsc_len < 64U)
		return ZMESH_ERR_PARSE;

	mtype = wsc_find_attr(wsc_val, wsc_len, WSC_ATTR_MSG_TYPE, &l);
	if (!mtype || l != 1U || mtype[0] != WSC_MSG_M2)
		return ZMESH_ERR_PARSE;

	ne = wsc_find_attr(wsc_val, wsc_len, WSC_ATTR_ENROLLEE_NONCE, &l);
	if (!ne || l != 16U || !zmesh_consttime_eq(ne, sess->nonce_e, 16U))
		return ZMESH_ERR_AUTH;

	nr = wsc_find_attr(wsc_val, wsc_len, WSC_ATTR_REGISTRAR_NONCE, &l);
	if (!nr || l != 16U)
		return ZMESH_ERR_PARSE;

	pub = wsc_find_attr(wsc_val, wsc_len, WSC_ATTR_PUBLIC_KEY, &l);
	if (!pub || l != ZMESH_MODP1536_LEN)
		return ZMESH_ERR_PARSE;

	enc = wsc_find_attr(wsc_val, wsc_len, WSC_ATTR_ENCR_SETTINGS, &enc_l);
	if (!enc || enc_l < 32U)
		return ZMESH_ERR_PARSE;

	auth = wsc_find_attr(wsc_val, wsc_len, WSC_ATTR_AUTHENTICATOR, &l);
	if (!auth || l != 8U || auth < wsc_val + 4U)
		return ZMESH_ERR_AUTH;

	memcpy(sess->nonce_r, nr, 16U);
	memcpy(sess->peer_pub, pub, ZMESH_MODP1536_LEN);
	if (zmesh_dh1536_shared(sess->dh_priv, sess->peer_pub, sess->dh_shared) != 0)
		return ZMESH_ERR_AUTH;

	zmesh_wsc_kdf_keys(sess->dh_shared, sess->nonce_e, sess->enrollee_mac,
			   sess->nonce_r, sess->auth_key, sess->wrap_key);

	spans[0].ptr = sess->m1_raw;
	spans[0].n   = sess->m1_len;
	spans[1].ptr = wsc_val;
	spans[1].n   = (size_t)(auth - wsc_val) - 4U;
	zmesh_mac256_spans(sess->auth_key, sizeof(sess->auth_key), spans, 2U, tag);
	ok = zmesh_consttime_eq(tag, auth, 8U);
	zmesh_wipe_secret(tag, sizeof(tag));
	if (!ok)
		return ZMESH_ERR_AUTH;

	memset(sess->scratch, 0, sizeof(sess->scratch));
	if (zmesh_cbc128_open_padded(sess->wrap_key, enc, enc + 16U, (size_t)enc_l - 16U,
				     sess->scratch, sizeof(sess->scratch), &plain_len) != 0)
		return ZMESH_ERR_AUTH;

	kwa_attr = wsc_find_attr(sess->scratch, plain_len, WSC_ATTR_KEY_WRAP_AUTH, &kwa_l);
	if (!kwa_attr || kwa_l != 8U || kwa_attr < sess->scratch + 4U)
		return ZMESH_ERR_AUTH;

	zmesh_mac256_oneshot(sess->auth_key, sizeof(sess->auth_key),
			     sess->scratch, (size_t)(kwa_attr - sess->scratch) - 4U, tag);
	ok = zmesh_consttime_eq(tag, kwa_attr, 8U);
	zmesh_wipe_secret(tag, sizeof(tag));
	if (!ok)
		return ZMESH_ERR_AUTH;

	/* Support both flat encrypted attributes AND nested WSC_ATTR_CREDENTIAL (0x100E) from prplMesh/commercial registrars! */
	cred_wrap = wsc_find_attr(sess->scratch, plain_len, WSC_ATTR_CREDENTIAL, &cred_l);
	if (cred_wrap && cred_l >= 8U) {
		plain_ptr = cred_wrap;
		parse_len = cred_l;
	} else {
		plain_ptr = sess->scratch;
		parse_len = plain_len;
	}

	/*
	 * Check WFA Vendor Extension (0x1049, OUI 00:50:F2, subelem 0x06 Multi-AP Ext):
	 * skip Multi-AP Teardown (0x10) and pure-backhaul-only BSS (0x40 without 0x20)
	 * so a hidden backhaul BSS never overwrites the user's fronthaul SSID!
	 */
	{
		uint16_t vlen = 0U;
		const uint8_t *vext = wsc_find_attr(plain_ptr, parse_len,
						    WSC_ATTR_VENDOR_EXT, &vlen);
		if (vext && vlen >= 6U &&
		    vext[0] == 0x00U && vext[1] == 0x37U && vext[2] == 0x2AU) {
			size_t pos = 3U;
			while (pos + 2U <= vlen) {
				uint8_t st = vext[pos];
				uint8_t sl = vext[pos + 1U];
				if (pos + 2U + sl > vlen)
					break;
				if (st == 0x06U && sl >= 1U) {
					uint8_t map_ext = vext[pos + 2U];
					if ((map_ext & 0x10U) != 0U)
						return ZMESH_ERR_UNSUPPORTED;
					if ((map_ext & 0x40U) != 0U &&
					    (map_ext & 0x20U) == 0U)
						return ZMESH_ERR_UNSUPPORTED;
				}
				pos += 2U + (size_t)sl;
			}
		}
	}

	wsc_parse_backhaul(sess->scratch, plain_len, &sess->bh);

	ssid = wsc_find_attr(plain_ptr, parse_len, WSC_ATTR_SSID, &ssid_l);
	if (!ssid || ssid_l == 0U || ssid_l > 32U)
		return ZMESH_ERR_PARSE;

	memset(intent_out, 0, sizeof(*intent_out));
	memcpy(intent_out->ssid, ssid, ssid_l);
	intent_out->ssid[ssid_l] = '\0';

	{
		uint16_t rfl = 0U;
		const uint8_t *rfb = wsc_find_attr(plain_ptr, parse_len, WSC_ATTR_RF_BANDS, &rfl);
		if (!rfb || rfl < 1U)
			rfb = wsc_find_attr(wsc_val, wsc_len, WSC_ATTR_RF_BANDS, &rfl);
		if (rfb && rfl >= 1U)
			intent_out->band_mask = rfb[0] & 0x07U;
	}

	psk = wsc_find_attr(plain_ptr, parse_len, WSC_ATTR_NETWORK_KEY, &psk_l);
	atype_p = wsc_find_attr(plain_ptr, parse_len, WSC_ATTR_AUTH_TYPE, &at_l);
	if (psk && psk_l > 0U && psk_l <= 64U) {
		uint16_t at = (atype_p && at_l == 2U) ? get_be16(atype_p) : WSC_AUTH_WPA2PSK;

		memcpy(intent_out->passphrase, psk, psk_l);
		intent_out->passphrase[psk_l] = '\0';
		/* FG-QWRT-009: Unified ZMESH_AKM_* mapping matching zmeshd */
		if ((at & WSC_AUTH_WPA2PSK_SAE) == WSC_AUTH_WPA2PSK_SAE)
			intent_out->akm_mask = ZMESH_AKM_PSK2_SAE;
		else if ((at & WSC_AUTH_SAE) != 0U)
			intent_out->akm_mask = ZMESH_AKM_SAE;
		else
			intent_out->akm_mask = ZMESH_AKM_PSK2;
	} else {
		intent_out->akm_mask = ZMESH_AKM_OPEN;
	}
	intent_out->roam_11k = true;
	intent_out->roam_11v = true;
	return ZMESH_OK;
}

#endif /* !ZMESH_NO_WSC */

/* ---------------- Optional UDP Fallback ("ZM19") ---------------- */

zmesh_err_t zmesh_udp_encap(const uint8_t al_mac[6], uint8_t flags,
			    const uint8_t *cmdu, size_t cmdu_len,
			    uint8_t *out, size_t out_cap, size_t *out_len)
{
	if (!al_mac || !cmdu || !out || cmdu_len < ZMESH_1905_HDR_LEN || cmdu_len > 65500U)
		return ZMESH_ERR_INVAL;
	if (ZMESH_UDP_ENCAP_HDR_LEN + cmdu_len > out_cap)
		return ZMESH_ERR_NOSPC;
	out[0] = 'Z';
	out[1] = 'M';
	out[2] = '1';
	out[3] = '9';
	out[4] = 1U;
	out[5] = flags;
	put_be16(out + 6, (uint16_t)cmdu_len);
	memcpy(out + 8, al_mac, 6U);
	memcpy(out + ZMESH_UDP_ENCAP_HDR_LEN, cmdu, cmdu_len);
	if (out_len)
		*out_len = ZMESH_UDP_ENCAP_HDR_LEN + cmdu_len;
	return ZMESH_OK;
}

zmesh_err_t zmesh_udp_decap(const uint8_t *pkt, size_t pkt_len,
			    uint8_t al_mac_out[6], uint8_t *flags_out,
			    const uint8_t **cmdu_out, size_t *cmdu_len_out)
{
	uint16_t clen;

	if (!pkt || pkt_len < ZMESH_UDP_ENCAP_HDR_LEN + ZMESH_1905_HDR_LEN)
		return ZMESH_ERR_PARSE;
	if (pkt[0] != 'Z' || pkt[1] != 'M' || pkt[2] != '1' || pkt[3] != '9' || pkt[4] != 1U)
		return ZMESH_ERR_PARSE;
	clen = get_be16(pkt + 6);
	if (clen < ZMESH_1905_HDR_LEN || (size_t)clen + ZMESH_UDP_ENCAP_HDR_LEN > pkt_len)
		return ZMESH_ERR_PARSE;
	if (al_mac_out)
		memcpy(al_mac_out, pkt + 8, 6U);
	if (flags_out)
		*flags_out = pkt[5];
	if (cmdu_out)
		*cmdu_out = pkt + ZMESH_UDP_ENCAP_HDR_LEN;
	if (cmdu_len_out)
		*cmdu_len_out = clen;
	return ZMESH_OK;
}

zmesh_err_t zmesh_1905_build_topo_notif_assoc(uint8_t *buf, size_t cap, size_t *out_len,
					      uint16_t mid, const uint8_t al_mac[6],
					      const uint8_t sta_mac[6],
					      const uint8_t bssid[6], bool joined)
{
	struct zmesh_cmdu_writer w;
	uint8_t ev[13];

	if (!buf || !al_mac || !sta_mac || !bssid)
		return ZMESH_ERR_INVAL;

	memcpy(ev, sta_mac, 6U);
	memcpy(ev + 6U, bssid, 6U);
	ev[12] = joined ? 0x80U : 0x00U;

	zmesh_cmdu_init(&w, buf, cap, ZMESH_CMDU_TOPO_NOTIFICATION, mid,
			(uint8_t)(ZMESH_1905_FLAG_LAST_FRAG | ZMESH_1905_FLAG_RELAY));
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_AL_MAC, al_mac, 6U);
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_CLIENT_ASSOC_EVENT, ev, sizeof(ev));
	return zmesh_cmdu_finish(&w, out_len);
}

zmesh_err_t zmesh_1905_parse_client_assoc_event(const struct zmesh_tlv_index *tlvs,
						const uint8_t fallback_al[6],
						struct zmesh_client_assoc_ev *out)
{
	const struct zmesh_tlv_span *tev, *tal;

	if (!tlvs || !out)
		return ZMESH_ERR_INVAL;
	tev = zmesh_tlv_find(tlvs, ZMESH_TLV_CLIENT_ASSOC_EVENT);
	if (!tev || tev->len < 13U)
		return ZMESH_ERR_NOENT;

	memset(out, 0, sizeof(*out));
	tal = zmesh_tlv_find(tlvs, ZMESH_TLV_AL_MAC);
	if (tal && tal->len >= 6U)
		memcpy(out->al_mac, tal->val, 6U);
	else if (fallback_al)
		memcpy(out->al_mac, fallback_al, 6U);

	memcpy(out->sta_mac, tev->val, 6U);
	memcpy(out->bssid, tev->val + 6U, 6U);
	out->joined = ((tev->val[12] & 0x80U) != 0U);
	return ZMESH_OK;
}

zmesh_err_t zmesh_ext_put_roam_flush(struct zmesh_cmdu_writer *w,
				     const struct zmesh_ext_roam_flush_msg *msg,
				     uint8_t flags)
{
	uint8_t body[4U + 18U];

	if (!w || !msg)
		return ZMESH_ERR_INVAL;
	body[0] = ZMESH_EXT_MAGIC;
	body[1] = ZMESH_EXT_VERSION;
	body[2] = (uint8_t)ZMESH_EXT_SUB_ROAM_FLUSH;
	body[3] = flags;
	memcpy(body + 4U, msg->sta_mac, 6U);
	memcpy(body + 10U, msg->new_owner_al, 6U);
	memcpy(body + 16U, msg->new_bssid, 6U);
	return zmesh_cmdu_put_vendor_tlv(w, ZMESH_EXT_OUI, body, (uint16_t)sizeof(body));
}

zmesh_err_t zmesh_ext_parse_roam_flush(const uint8_t *payload, size_t len,
				       struct zmesh_ext_roam_flush_msg *out)
{
	if (!payload || !out || len < 6U)
		return ZMESH_ERR_PARSE;
	memset(out, 0, sizeof(*out));
	memcpy(out->sta_mac, payload, 6U);
	if (len >= 12U)
		memcpy(out->new_owner_al, payload + 6U, 6U);
	if (len >= 18U)
		memcpy(out->new_bssid, payload + 12U, 6U);
	return ZMESH_OK;
}

bool zmesh_is_verified_unicast_bssid(const uint8_t mac[6])
{
	size_t i, ascii_cnt = 0U;

	if (!mac || zmesh_mac_is_zero(mac))
		return false;
	if ((mac[0] & 0x01U) != 0U)
		return false;
	for (i = 0U; i < 6U; ++i) {
		if (mac[i] >= 0x20U && mac[i] <= 0x7EU)
			ascii_cnt++;
	}
	if (ascii_cnt == 6U)
		return false;
	return true;
}

uint8_t zmesh_calc_global_opclass(uint8_t band, uint8_t ch, uint16_t bw_mhz)
{
	(void)bw_mhz;
	if (band == 2U || (band != 0U && ch > 177U))
		return (ch == 2U) ? 136U : 131U;
	if (band == 0U || (ch >= 1U && ch <= 14U))
		return (ch == 14U) ? 82U : 81U;
	if (ch >= 36U && ch <= 48U)
		return 115U;
	if (ch >= 52U && ch <= 64U)
		return 118U;
	if (ch >= 100U && ch <= 144U)
		return 121U;
	if (ch >= 149U && ch <= 161U)
		return 124U;
	if (ch >= 165U)
		return 125U;
	return 115U;
}

size_t zmesh_build_11k_nr_body(const uint8_t bssid[6], uint8_t band, uint8_t ch,
			       uint16_t bw_mhz, bool is_he, bool is_11r,
			       bool with_pref, uint8_t pref,
			       uint8_t *raw_out, size_t raw_cap,
			       char *hex_out, size_t hex_cap)
{
	static const char hex_lut[] = "0123456789abcdef";
	uint8_t raw[16];
	uint32_t info;
	size_t len = with_pref ? 16U : 13U;
	size_t i;

	if (!bssid || ch == 0U)
		return 0U;

	info = 0x00000002U | 0x00000004U | 0x00000800U | 0x00020000U;
	if (band == 1U)
		info |= 0x00040000U;
	if (is_he)
		info |= 0x00200000U;
	if (is_11r)
		info |= (0x00000008U | 0x00010000U);

	memcpy(raw, bssid, 6U);
	raw[6]  = (uint8_t)(info & 0xFFU);
	raw[7]  = (uint8_t)((info >> 8) & 0xFFU);
	raw[8]  = (uint8_t)((info >> 16) & 0xFFU);
	raw[9]  = (uint8_t)((info >> 24) & 0xFFU);
	raw[10] = zmesh_calc_global_opclass(band, ch, bw_mhz);
	raw[11] = ch;
	raw[12] = is_he ? 14U : ((band == 1U) ? 9U : 7U);
	if (with_pref) {
		raw[13] = 0x03U;
		raw[14] = 0x01U;
		raw[15] = pref;
	}

	if (raw_out) {
		if (raw_cap < len)
			return 0U;
		memcpy(raw_out, raw, len);
	}
	if (hex_out) {
		if (hex_cap < len * 2U + 1U)
			return 0U;
		for (i = 0U; i < len; ++i) {
			hex_out[i * 2U]      = hex_lut[(raw[i] >> 4) & 0x0FU];
			hex_out[i * 2U + 1U] = hex_lut[raw[i] & 0x0FU];
		}
		hex_out[len * 2U] = '\0';
	}
	return len;
}

static int ag_hex_nibble_val(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

static bool ag_decode_hex26_to_13b(const char *hex, uint8_t out[13])
{
	size_t i;
	if (!hex || strlen(hex) < 26U)
		return false;
	for (i = 0U; i < 13U; ++i) {
		int hi = ag_hex_nibble_val(hex[i * 2U]);
		int lo = ag_hex_nibble_val(hex[i * 2U + 1U]);
		if (hi < 0 || lo < 0)
			return false;
		out[i] = (uint8_t)((hi << 4) | lo);
	}
	return true;
}

zmesh_err_t zmesh_ext_put_neighbor_list(struct zmesh_cmdu_writer *w,
					const struct zmesh_nr_entry_ir *entries,
					size_t count, uint8_t flags)
{
	uint8_t body[4U + 1U + ZMESH_MAX_NR_ENTRIES * (6U + 13U + 1U + 32U)];
	size_t off = 5U, i;
	uint8_t written = 0U;

	if (!w || (count > 0U && !entries))
		return ZMESH_ERR_INVAL;
	body[0] = ZMESH_EXT_MAGIC;
	body[1] = ZMESH_EXT_VERSION;
	body[2] = (uint8_t)ZMESH_EXT_SUB_NEIGHBOR_LIST;
	body[3] = flags;

	for (i = 0U; i < count && written < ZMESH_MAX_NR_ENTRIES; ++i) {
		const struct zmesh_nr_entry_ir *e = &entries[i];
		uint8_t nr13[13];
		size_t slen = strnlen(e->ssid, 32U);

		if (!ag_decode_hex26_to_13b(e->nr_hex26, nr13)) {
			if (zmesh_build_11k_nr_body(e->bssid, e->band, e->channel, e->bw_mhz,
						    true, false, false, 0U,
						    nr13, sizeof(nr13), NULL, 0U) != 13U)
				continue;
		}
		if (off + 6U + 13U + 1U + slen > sizeof(body))
			break;
		memcpy(body + off, e->bssid, 6U); off += 6U;
		memcpy(body + off, nr13, 13U);    off += 13U;
		body[off++] = (uint8_t)slen;
		if (slen > 0U) {
			memcpy(body + off, e->ssid, slen);
			off += slen;
		}
		written++;
	}
	body[4] = written;
	return zmesh_cmdu_put_vendor_tlv(w, ZMESH_EXT_OUI, body, (uint16_t)off);
}

zmesh_err_t zmesh_ext_parse_neighbor_list(const uint8_t *payload, size_t len,
					  struct zmesh_nr_entry_ir *entries,
					  size_t max_entries, size_t *count_out)
{
	static const char hex_lut[] = "0123456789abcdef";
	size_t off = 1U, out_n = 0U, i, b;
	uint8_t total;

	if (count_out)
		*count_out = 0U;
	if (!payload || len < 1U || (max_entries > 0U && !entries))
		return ZMESH_ERR_PARSE;
	total = payload[0];
	for (i = 0U; i < (size_t)total; ++i) {
		uint8_t slen;
		if (off + 20U > len)
			return ZMESH_ERR_PARSE;
		slen = payload[off + 19U];
		if (slen > 32U || off + 20U + (size_t)slen > len)
			return ZMESH_ERR_PARSE;
		if (out_n < max_entries) {
			struct zmesh_nr_entry_ir *dst = &entries[out_n];
			const uint8_t *nr13 = payload + off + 6U;
			memset(dst, 0, sizeof(*dst));
			memcpy(dst->bssid, payload + off, 6U);
			dst->op_class = nr13[10];
			dst->channel  = nr13[11];
			dst->band     = (dst->op_class >= 131U) ? 2U : ((dst->channel <= 14U) ? 0U : 1U);
			for (b = 0U; b < 13U; ++b) {
				dst->nr_hex26[b * 2U]      = hex_lut[(nr13[b] >> 4) & 0x0FU];
				dst->nr_hex26[b * 2U + 1U] = hex_lut[nr13[b] & 0x0FU];
				dst->btm_hex32[b * 2U]      = dst->nr_hex26[b * 2U];
				dst->btm_hex32[b * 2U + 1U] = dst->nr_hex26[b * 2U + 1U];
			}
			dst->nr_hex26[26] = '\0';
			memcpy(dst->btm_hex32 + 26U, "0301ff", 7U);
			if (slen > 0U)
				memcpy(dst->ssid, payload + off + 20U, slen);
			dst->ssid[slen] = '\0';
			out_n++;
		}
		off += 20U + (size_t)slen;
	}
	if (count_out)
		*count_out = out_n;
	return ZMESH_OK;
}

bool zmesh_derive_ft_kh_key(const char *passphrase, uint16_t mdid,
			    const char *ssid, char hex32_out[33])
{
	static const char hex_lut[] = "0123456789abcdef";
	char hdr[24];
	int hlen;
	uint8_t tag[ZMESH_HASH256_BYTES];
	struct zmesh_span spans[2];
	size_t klen, slen, i;

	if (hex32_out)
		hex32_out[0] = '\0';
	if (!passphrase || !passphrase[0] || !ssid || !ssid[0] || !hex32_out)
		return false;

	klen = strlen(passphrase);
	slen = strlen(ssid);
	if (mdid == 0U)
		mdid = 0x5A4DU;
	hlen = snprintf(hdr, sizeof(hdr), "ZMESH-FT-KH-v1:%04x:", (unsigned)mdid);
	if (hlen <= 0 || (size_t)hlen >= sizeof(hdr))
		return false;

	spans[0].ptr = hdr;
	spans[0].n   = (size_t)hlen;
	spans[1].ptr = ssid;
	spans[1].n   = slen;

	zmesh_mac256_spans(passphrase, klen, spans, 2U, tag);
	for (i = 0U; i < 16U; ++i) {
		hex32_out[i * 2U]      = hex_lut[(tag[i] >> 4) & 0x0FU];
		hex32_out[i * 2U + 1U] = hex_lut[tag[i] & 0x0FU];
	}
	hex32_out[32] = '\0';
	zmesh_wipe_secret(tag, sizeof(tag));
	return true;
}

zmesh_err_t zmesh_ext_put_ft_config(struct zmesh_cmdu_writer *w,
				    const struct zmesh_ext_ft_config_msg *msg,
				    uint8_t flags)
{
	uint8_t body[4];
	uint16_t mdid;

	if (!w || !msg)
		return ZMESH_ERR_INVAL;
	mdid = msg->mdid ? msg->mdid : 0x5A4DU;
	body[0] = msg->enable ? 1U : 0U;
	put_be16(body + 1U, mdid);
	body[3] = msg->ft_flags;
	return put_ext_tlv(w, ZMESH_EXT_SUB_FT_CONFIG, flags, body, 4U);
}

zmesh_err_t zmesh_ext_parse_ft_config(const uint8_t *payload, size_t len,
				      struct zmesh_ext_ft_config_msg *out)
{
	if (!payload || !out || len < 4U)
		return ZMESH_ERR_PARSE;
	memset(out, 0, sizeof(*out));
	out->enable   = (payload[0] != 0U);
	out->mdid     = get_be16(payload + 1U);
	if (out->mdid == 0U)
		out->mdid = 0x5A4DU;
	out->ft_flags = payload[3];
	return ZMESH_OK;
}
