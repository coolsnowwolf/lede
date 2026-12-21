/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmesh_1905.c — Zero-dependency IEEE 1905.1a / EasyMesh R2 / WSC M1-M2 /
 *                ZMesh-Ext v1 (OUI 02:5A:4D) / UDP Fallback Wire Codec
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

zmesh_err_t zmesh_ext_put_roam(struct zmesh_cmdu_writer *w,
			       const struct zmesh_roam_req_ir *req, uint8_t flags)
{
	uint8_t body[16];

	if (!req)
		return ZMESH_ERR_INVAL;
	memcpy(body, req->sta_mac, 6U);
	memcpy(body + 6, req->dst_bssid, 6U);
	body[12] = req->dst_channel;
	body[13] = 0x01U; /* BTM imminent */
	put_be16(body + 14, req->disassoc_timer);
	return put_ext_tlv(w, ZMESH_EXT_SUB_ROAM_STEER, flags, body, (uint16_t)sizeof(body));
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
	if (!payload || !out || len < 16U)
		return ZMESH_ERR_PARSE;
	memset(out, 0, sizeof(*out));
	memcpy(out->sta_mac, payload, 6U);
	memcpy(out->dst_bssid, payload + 6, 6U);
	out->dst_channel    = payload[12];
	out->disassoc_timer = get_be16(payload + 14);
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
	body[0] = 1U;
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

zmesh_err_t zmesh_1905_build_topo_query(uint8_t *buf, size_t cap, size_t *out_len,
					uint16_t mid)
{
	struct zmesh_cmdu_writer w;
	uint8_t prof = ZMESH_MAP_PROFILE_R2;

	zmesh_cmdu_init(&w, buf, cap, ZMESH_CMDU_TOPO_QUERY, mid,
			ZMESH_1905_FLAG_LAST_FRAG);
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_MULTIAP_PROFILE, &prof, 1U);
	return zmesh_cmdu_finish(&w, out_len);
}

static struct zmesh_radio_ir *find_or_add_radio(struct zmesh_node_ir *node,
						const uint8_t ruid[6])
{
	uint8_t i;

	if (!node || !ruid || zmesh_mac_is_zero(ruid))
		return NULL;
	for (i = 0U; i < node->radio_count && i < ZMESH_MAX_RADIOS; ++i) {
		if (memcmp(node->radios[i].ruid, ruid, 6U) == 0 ||
		    memcmp(node->radios[i].bssid, ruid, 6U) == 0) {
			node->radios[i].present = true;
			return &node->radios[i];
		}
	}
	if (node->radio_count >= ZMESH_MAX_RADIOS)
		return NULL;
	i = node->radio_count++;
	memset(&node->radios[i], 0, sizeof(node->radios[i]));
	memcpy(node->radios[i].ruid, ruid, 6U);
	node->radios[i].present = true;
	return &node->radios[i];
}

static uint16_t opclass_to_bw_mhz(uint8_t oc)
{
	switch (oc) {
	case 81U: case 82U:
	case 115U: case 118U: case 121U: case 124U: case 125U:
	case 131U:
		return 20U;
	case 83U: case 84U:
	case 116U: case 117U: case 119U: case 120U:
	case 122U: case 123U: case 126U: case 127U:
	case 132U:
		return 40U;
	case 128U: case 133U:
		return 80U;
	case 129U: case 130U: case 134U: case 135U:
		return 160U;
	case 137U:
		return 320U;
	default:
		return 0U;
	}
}

static void fill_radio_htmode(struct zmesh_radio_ir *r, uint16_t mtype)
{
	const char *pfx = "HE";

	if (!r || r->bw_mhz == 0U)
		return;
	if (mtype == 0x0109U || r->bw_mhz >= 320U)
		pfx = "EHT";
	else if (mtype == 0x0108U)
		pfx = "HE";
	else if (mtype == 0x0105U)
		pfx = "VHT";
	else if (mtype == 0x0103U || mtype == 0x0104U)
		pfx = "HT";
	(void)snprintf(r->htmode, sizeof(r->htmode), "%s%u", pfx, (unsigned)r->bw_mhz);
}

void zmesh_1905_extract_topo_tlvs(const struct zmesh_tlv_index *tlvs,
				  struct zmesh_node_ir *node)
{
	uint16_t ti;
	uint8_t ri;
	bool has_oper_bss = false;

	if (!tlvs || !node)
		return;

	/* Pre-pass: register canonical physical RUIDs from 0x83 AP Operational BSS first */
	for (ti = 0U; ti < tlvs->count; ++ti) {
		const struct zmesh_tlv_span *t = &tlvs->items[ti];
		if (t->type == ZMESH_TLV_AP_OPER_BSS && t->len >= 1U) {
			size_t pos = 1U;
			uint8_t nrad = t->val[0];
			uint8_t r_idx;
			has_oper_bss = true;
			for (r_idx = 0U; r_idx < nrad && pos + 7U <= t->len; ++r_idx) {
				const uint8_t *ruid = t->val + pos;
				uint8_t nbss = t->val[pos + 6U];
				uint8_t bi;
				struct zmesh_radio_ir *r = find_or_add_radio(node, ruid);
				pos += 7U;
				if (r)
					r->present = true;
				for (bi = 0U; bi < nbss && pos + 7U <= t->len; ++bi) {
					const uint8_t *bssid = t->val + pos;
					uint8_t slen = t->val[pos + 6U];
					pos += 7U;
					if (pos + slen > t->len)
						break;
					if (r) {
						if (zmesh_mac_is_zero(r->bssid) &&
						    !zmesh_mac_is_zero(bssid))
							memcpy(r->bssid, bssid, 6U);
						if (!r->ssid[0] && slen > 0U) {
							size_t cpy = slen < 32U ? slen : 32U;
							memcpy(r->ssid, t->val + pos, cpy);
							r->ssid[cpy] = '\0';
							if (!zmesh_mac_is_zero(bssid))
								memcpy(r->bssid, bssid, 6U);
						}
					}
					pos += slen;
				}
			}
		}
	}

	for (ti = 0U; ti < tlvs->count; ++ti) {
		const struct zmesh_tlv_span *t = &tlvs->items[ti];

		if (t->type == 0x15U && t->len >= 192U) {
			/* IEEE 1905.1 Device Identification TLV: 64B name, 64B vendor, 64B model */
			char tmp[65];
			memcpy(tmp, t->val, 64U);
			tmp[64] = '\0';
			if (tmp[0] && !node->name[0])
				(void)snprintf(node->name, sizeof(node->name), "%.47s", tmp);
			memcpy(tmp, t->val + 64U, 64U);
			tmp[64] = '\0';
			if (tmp[0] && !node->vendor[0])
				(void)snprintf(node->vendor, sizeof(node->vendor), "%.31s", tmp);
			memcpy(tmp, t->val + 128U, 64U);
			tmp[64] = '\0';
			if (tmp[0])
				(void)snprintf(node->model, sizeof(node->model), "%.47s", tmp);
		} else if (t->type == ZMESH_TLV_DEVICE_INFO && t->len >= 7U) {
			size_t pos = 7U;
			uint8_t nif = t->val[6];
			uint8_t k;

			if (zmesh_mac_is_zero(node->al_mac))
				memcpy(node->al_mac, t->val, 6U);
			for (k = 0U; k < nif && pos + 9U <= t->len; ++k) {
				const uint8_t *imac = t->val + pos;
				uint16_t mtype = get_be16(t->val + pos + 6U);
				uint8_t mlen = t->val[pos + 8U];
				pos += 9U;
				if (pos + mlen > t->len)
					break;
				if (mtype >= 0x0100U && mtype <= 0x010FU) {
					uint8_t det_band = 1U;
					uint8_t det_ch = 0U;
					uint16_t det_bw = 0U;
					struct zmesh_radio_ir *r = NULL;
					uint8_t ri;

					if (mtype <= 0x0101U || mtype == 0x0103U)
						det_band = 0U;
					else if (mtype == 0x0102U || mtype == 0x0104U ||
						 mtype == 0x0105U)
						det_band = 1U;
					if (mlen >= 10U) {
						uint8_t bw_code = t->val[pos + 7U];
						det_ch = t->val[pos + 8U];
						if (bw_code == 0U) det_bw = 20U;
						else if (bw_code == 1U) det_bw = 40U;
						else if (bw_code == 2U) det_bw = 80U;
						else if (bw_code == 3U || bw_code == 4U) det_bw = 160U;
						else if (bw_code >= 5U) det_bw = 320U;
						if (det_ch > 0U && mtype >= 0x0108U)
							det_band = (det_ch <= 14U) ? 0U : 1U;
					}
					/* Match canonical RUID (exact or LAA/multi-VAP base MAC) */
					for (ri = 0U; ri < node->radio_count && ri < ZMESH_MAX_RADIOS; ++ri) {
						const uint8_t *ru = node->radios[ri].ruid;
						const uint8_t *bs = node->radios[ri].bssid;
						if (memcmp(ru, imac, 6U) == 0 ||
						    memcmp(bs, imac, 6U) == 0 ||
						    ((ru[0] & 0xF0U) == (imac[0] & 0xF0U) &&
						     memcmp(ru + 1U, imac + 1U, 5U) == 0) ||
						    (mlen >= 6U &&
						     (memcmp(ru, t->val + pos, 6U) == 0 ||
						      memcmp(bs, t->val + pos, 6U) == 0 ||
						      ((ru[0] & 0xF0U) == (t->val[pos] & 0xF0U) &&
						       memcmp(ru + 1U, t->val + pos + 1U, 5U) == 0)))) {
							r = &node->radios[ri];
							break;
						}
					}
					if (!r && !has_oper_bss) {
						for (ri = 0U; ri < node->radio_count && ri < ZMESH_MAX_RADIOS; ++ri) {
							if (node->radios[ri].band == det_band) {
								r = &node->radios[ri];
								break;
							}
						}
						if (!r)
							r = find_or_add_radio(node, imac);
					}
					if (r) {
						r->present = true;
						r->band = det_band;
						if (mlen >= 10U) {
							if (zmesh_mac_is_zero(r->bssid))
								memcpy(r->bssid, t->val + pos, 6U);
							if (det_bw > r->bw_mhz)
								r->bw_mhz = det_bw;
							if (det_ch > 0U && r->channel == 0U)
								r->channel = det_ch;
							fill_radio_htmode(r, mtype);
						}
					}
				}
				pos += mlen;
			}
		} else if (t->type == ZMESH_TLV_AP_OPER_BSS && t->len >= 1U) {
			size_t pos = 1U;
			uint8_t nrad = t->val[0];
			uint8_t r_idx;

			for (r_idx = 0U; r_idx < nrad && pos + 7U <= t->len; ++r_idx) {
				const uint8_t *ruid = t->val + pos;
				uint8_t nbss = t->val[pos + 6U];
				uint8_t bi;
				struct zmesh_radio_ir *r = find_or_add_radio(node, ruid);
				pos += 7U;
				if (r)
					r->present = true;
				for (bi = 0U; bi < nbss && pos + 7U <= t->len; ++bi) {
					const uint8_t *bssid = t->val + pos;
					uint8_t slen = t->val[pos + 6U];
					pos += 7U;
					if (pos + slen > t->len)
						break;
					if (r) {
						if (zmesh_mac_is_zero(r->bssid) &&
						    !zmesh_mac_is_zero(bssid))
							memcpy(r->bssid, bssid, 6U);
						if (!r->ssid[0] && slen > 0U) {
							size_t cpy = slen < 32U ? slen : 32U;
							memcpy(r->ssid, t->val + pos, cpy);
							r->ssid[cpy] = '\0';
							if (!zmesh_mac_is_zero(bssid))
								memcpy(r->bssid, bssid, 6U);
						}
					}
					pos += slen;
				}
			}
		} else if (t->type == ZMESH_TLV_AP_RADIO_BASIC_CAPS && t->len >= 8U) {
			struct zmesh_radio_ir *r = find_or_add_radio(node, t->val);
			if (r) {
				uint8_t noc = t->val[7];
				size_t pos = 8U;
				uint8_t oi;
				bool has_2g = false, has_5g = false, has_6g = false;
				uint16_t max_bw = 0U;

				r->present = true;
				for (oi = 0U; oi < noc && pos + 3U <= t->len; ++oi) {
					uint8_t oc = t->val[pos];
					int8_t txp = (int8_t)t->val[pos + 1U];
					uint8_t nno = t->val[pos + 2U];
					uint16_t oc_bw = opclass_to_bw_mhz(oc);
					pos += 3U;
					if (pos + nno > t->len)
						break;
					if (oc >= 131U && oc <= 137U)
						has_6g = true;
					else if (oc >= 115U && oc <= 130U)
						has_5g = true;
					else if (oc >= 81U && oc <= 84U)
						has_2g = true;
					if (oc_bw > max_bw)
						max_bw = oc_bw;
					if (txp > 0 && txp <= 36 && txp > r->txpower)
						r->txpower = txp;
					pos += nno;
				}
				if (has_6g)
					r->band = 2U;
				else if (has_5g)
					r->band = 1U;
				else if (has_2g)
					r->band = 0U;
				if (r->bw_mhz == 0U && max_bw > 0U)
					r->bw_mhz = max_bw;
				if (!r->htmode[0] && r->bw_mhz > 0U)
					fill_radio_htmode(r, 0U);
			}
		} else if (t->type == 0x8FU && t->len >= 8U) {
			/* Operating Channel Report TLV (Multi-AP 17.2.17) */
			struct zmesh_radio_ir *r = find_or_add_radio(node, t->val);
			if (r) {
				uint8_t noc = t->val[6];
				size_t pos = 7U;
				uint8_t oi;
				uint16_t best_bw = 0U;

				r->present = true;
				for (oi = 0U; oi < noc && pos + 2U <= t->len; ++oi) {
					uint8_t oc = t->val[pos];
					uint8_t ch = t->val[pos + 1U];
					uint16_t bw = opclass_to_bw_mhz(oc);
					pos += 2U;
					if (oc >= 131U && oc <= 137U)
						r->band = 2U;
					else if (oc >= 115U && oc <= 130U)
						r->band = 1U;
					else if (oc >= 81U && oc <= 84U)
						r->band = 0U;
					if (ch > 0U && r->channel == 0U)
						r->channel = ch;
					if (bw > best_bw)
						best_bw = bw;
				}
				if (best_bw > 0U) {
					r->bw_mhz = best_bw;
					fill_radio_htmode(r, 0U);
				}
				if (pos < t->len) {
					int8_t txp = (int8_t)t->val[pos];
					if (txp > 0 && txp <= 36)
						r->txpower = txp;
				}
			}
		} else if (t->type == ZMESH_TLV_AP_METRICS && t->len >= 9U) {
			/* AP Metrics TLV (Multi-AP 17.2.22): 6B BSSID, 1B util, 2B sta_cnt */
			struct zmesh_radio_ir *r = find_or_add_radio(node, t->val);
			if (r) {
				r->chan_util_pct =
					(uint8_t)(((uint16_t)t->val[6] * 100U + 127U) / 255U);
				r->sta_count = get_be16(t->val + 7U);
			}
		}
	}

	/* Ensure every discovered radio has consistent bw_mhz & htmode */
	for (ri = 0U; ri < node->radio_count && ri < ZMESH_MAX_RADIOS; ++ri) {
		struct zmesh_radio_ir *r = &node->radios[ri];
		if (!r->present)
			continue;
		if (r->bw_mhz == 0U)
			r->bw_mhz = (r->band == 0U) ? 20U : 80U;
		if (!r->htmode[0])
			fill_radio_htmode(r, 0U);
	}
}

/*
 * Standard EasyMesh TLV 0x96 (Associated STA Link Metrics, Multi-AP 17.2.24):
 *   6B STA MAC + 1B num_bssid + N * (6B BSSID + 4B delta_ms + 4B dl_rate + 4B ul_rate + 1B ul_rcpi)
 */
bool zmesh_1905_parse_sta_link_metrics(const uint8_t *val, size_t len,
				       struct zmesh_client_ir *out)
{
	uint8_t nbss, rcpi;
	uint32_t dl, ul;

	if (!val || !out || len < 7U)
		return false;
	nbss = val[6];
	if (nbss == 0U || len < 26U)
		return false;

	memset(out, 0, sizeof(*out));
	memcpy(out->mac, val, 6U);
	memcpy(out->bssid, val + 7U, 6U);
	(void)snprintf(out->conn_type, sizeof(out->conn_type), "wifi");
	out->source_bit = ZMESH_CLI_SRC_1905_METRICS;

	dl = get_be32(val + 17U);
	ul = get_be32(val + 21U);
	if (dl > 20000U)
		dl = (dl + 500U) / 1000U;
	if (ul > 20000U)
		ul = (ul + 500U) / 1000U;
	if (dl > 65535U)
		dl = 65535U;
	if (ul > 65535U)
		ul = 65535U;
	out->tx_mbps = (uint16_t)dl;
	out->rx_mbps = (uint16_t)ul;

	rcpi = val[25];
	if (rcpi > 0U && rcpi <= 220U) {
		int dbm = (int)(rcpi / 2U) - 110;
		if (dbm < -100)
			dbm = -100;
		else if (dbm > -10)
			dbm = -10;
		out->signal_dbm = (int8_t)dbm;
	}
	return true;
}

zmesh_err_t zmesh_1905_build_topo_resp(uint8_t *buf, size_t cap, size_t *out_len,
				       uint16_t mid, const uint8_t al_mac[6],
				       uint8_t map_service,
				       const struct zmesh_ext_caps_msg *opt_ext)
{
	struct zmesh_cmdu_writer w;
	uint8_t dev_info[17];
	uint8_t svc[2];
	uint8_t prof = ZMESH_MAP_PROFILE_R2;

	if (!al_mac)
		return ZMESH_ERR_INVAL;
	memset(dev_info, 0, sizeof(dev_info));
	memcpy(dev_info, al_mac, 6U);
	dev_info[6] = 1U; /* 1 local interface */
	memcpy(dev_info + 7, al_mac, 6U);
	dev_info[13] = 0x00U;
	dev_info[14] = 0x01U; /* IEEE 802.3ab Gigabit Ethernet */
	dev_info[15] = 0x00U; /* media-specific len = 0 */

	svc[0] = 1U;
	svc[1] = map_service;

	zmesh_cmdu_init(&w, buf, cap, ZMESH_CMDU_TOPO_RESPONSE, mid,
			ZMESH_1905_FLAG_LAST_FRAG);
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_DEVICE_INFO, dev_info, 16U);
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_SUPPORTED_SERVICE, svc, 2U);
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_MULTIAP_PROFILE, &prof, 1U);
	if (opt_ext)
		(void)zmesh_ext_put_caps(&w, opt_ext, 0U);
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
	uint8_t op_class;

	if (!req)
		return ZMESH_ERR_INVAL;
	op_class = (req->dst_channel <= 14U) ? 81U : 115U;
	/* Multi-AP Steering Request TLV (0x9B):
	 * BSSID(6) + Mode(1, mandate=0x80|abridged=0x20) + Window(2) + Disassoc(2)
	 * + STA_Count(1) + STA_MAC(6) + Target_Count(1) + Target_BSSID(6) + OpClass(1) + Ch(1)
	 */
	memcpy(steer, req->src_bssid, 6U);
	steer[6] = 0xE0U; /* Request Mode=Mandate, Disassoc Imminent, Abridged */
	put_be16(steer + 7, 0U);
	put_be16(steer + 9, req->disassoc_timer);
	steer[11] = 1U;
	memcpy(steer + 12, req->sta_mac, 6U);
	steer[18] = 1U;
	memcpy(steer + 19, req->dst_bssid, 6U);
	steer[25] = op_class;
	steer[26] = req->dst_channel;

	zmesh_cmdu_init(&w, buf, cap, ZMESH_CMDU_CLIENT_STEER_REQ, mid,
			ZMESH_1905_FLAG_LAST_FRAG);
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_STEERING_REQ, steer, 27U);
	return zmesh_cmdu_finish(&w, out_len);
}

/* ---------------- WSC 2.0 M1-M2 (Optional -DZMESH_NO_WSC) ---------------- */
#ifndef ZMESH_NO_WSC

#define WSC_ATTR_ASSOC_STATE       0x1002U
#define WSC_ATTR_AUTH_TYPE         0x1003U
#define WSC_ATTR_AUTH_TYPE_FLAGS   0x1004U
#define WSC_ATTR_AUTHENTICATOR     0x1005U
#define WSC_ATTR_CONFIG_METHODS    0x1008U
#define WSC_ATTR_CONFIG_ERROR      0x1009U
#define WSC_ATTR_CONN_TYPE_FLAGS   0x100DU
#define WSC_ATTR_CREDENTIAL        0x100EU
#define WSC_ATTR_ENCR_TYPE         0x100FU
#define WSC_ATTR_ENCR_TYPE_FLAGS   0x1010U
#define WSC_ATTR_DEVICE_NAME       0x1011U
#define WSC_ATTR_DEV_PASS_ID       0x1012U
#define WSC_ATTR_ENCR_SETTINGS     0x1018U
#define WSC_ATTR_ENROLLEE_NONCE    0x101AU
#define WSC_ATTR_KEY_WRAP_AUTH     0x101EU
#define WSC_ATTR_MAC_ADDR          0x1020U
#define WSC_ATTR_MANUFACTURER      0x1021U
#define WSC_ATTR_MSG_TYPE          0x1022U
#define WSC_ATTR_MODEL_NAME        0x1023U
#define WSC_ATTR_MODEL_NUMBER      0x1024U
#define WSC_ATTR_NET_INDEX         0x1026U
#define WSC_ATTR_NETWORK_KEY       0x1027U
#define WSC_ATTR_NET_KEY_INDEX     0x1028U
#define WSC_ATTR_OS_VERSION        0x102DU
#define WSC_ATTR_PUBLIC_KEY        0x1032U
#define WSC_ATTR_REGISTRAR_NONCE   0x1039U
#define WSC_ATTR_RF_BANDS          0x103CU
#define WSC_ATTR_SERIAL_NUMBER     0x1042U
#define WSC_ATTR_SSID              0x1045U
#define WSC_ATTR_UUID_E            0x1047U
#define WSC_ATTR_UUID_R            0x1048U
#define WSC_ATTR_VENDOR_EXT        0x1049U
#define WSC_ATTR_VERSION           0x104AU
#define WSC_ATTR_PRIM_DEV_TYPE     0x1054U

#define WSC_MSG_M1                 0x04U
#define WSC_MSG_M2                 0x05U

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
	    !wsc_put_attr(sess->m1_raw, sizeof(sess->m1_raw), &off, WSC_ATTR_VENDOR_EXT,
			  wfa_ext_v2, sizeof(wfa_ext_v2))) {
		return ZMESH_ERR_NOSPC;
	}
	sess->m1_len = off;
	sess->active = true;

	zmesh_cmdu_init(&w, buf, cap, ZMESH_CMDU_AP_AUTOCFG_WSC, mid, ZMESH_1905_FLAG_LAST_FRAG);
	(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_AP_RADIO_ID, ruid, 6U);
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
		a = wsc_find_attr(wsc_val, wsc_len, WSC_ATTR_AUTH_TYPE_FLAGS, &al);
		if (a && al == 2U)
			sess->peer_auth_flags = get_be16(a);
		a = wsc_find_attr(wsc_val, wsc_len, WSC_ATTR_ENCR_TYPE_FLAGS, &al);
		if (a && al == 2U)
			sess->peer_encr_flags = get_be16(a);
		a = wsc_find_attr(wsc_val, wsc_len, WSC_ATTR_RF_BANDS, &al);
		if (a && al == 1U)
			sess->peer_rf_bands = a[0];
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
	static const uint8_t wfa_map_ext[6] = { 0x00, 0x37, 0x2A, 0x06, 0x01, 0x20 };
	static const uint8_t wfa_ver2_ext[6] = { 0x00, 0x37, 0x2A, 0x00, 0x01, 0x20 };
	static const uint8_t prim_dev[8] = { 0x00, 0x06, 0x00, 0x50, 0xF2, 0x04, 0x00, 0x01 };
	static const uint8_t os_ver[4] = { 0x80, 0x00, 0x00, 0x00 };
	uint8_t uuid_r[16];
	uint8_t iv[16];
	uint8_t kwa[ZMESH_HASH256_BYTES];
	uint8_t auth_tag[ZMESH_HASH256_BYTES];
	struct zmesh_span spans[2];
	struct zmesh_cmdu_writer w;
	uint8_t *plain = NULL;
	uint8_t *enc  = NULL;
	size_t plain_off = 0U, enc_len = 0U, m2_off = 0U;
	size_t slen, plen;
	uint16_t auth_type, encr_type, auth_flags_m2;
	uint8_t rf_bands;
	bool peer_has_sae;

	if (!sess || !sess->active || !ruid || !intent || !buf)
		return ZMESH_ERR_INVAL;

	/* Generate Registrar DH keypair + nonce, derive AuthKey & KeyWrapKey */
	zmesh_rng_bytes(sess->dh_priv, sizeof(sess->dh_priv));
	zmesh_rng_bytes(sess->nonce_r, sizeof(sess->nonce_r));
	zmesh_rng_bytes(iv, sizeof(iv));
	if (zmesh_dh1536_pubkey(sess->dh_priv, sess->dh_pub) != 0 ||
	    zmesh_dh1536_shared(sess->dh_priv, sess->peer_pub, sess->dh_shared) != 0)
		return ZMESH_ERR_IO;

	zmesh_wsc_kdf_keys(sess->dh_shared, sess->nonce_e, sess->enrollee_mac,
			   sess->nonce_r, sess->auth_key, sess->wrap_key);

	/* Partition sess->scratch[768]: [0..255] flat ConfigData+KWA, [256..767] iv+ciphertext */
	plain = sess->scratch;
	enc   = sess->scratch + 256U;
	memset(sess->scratch, 0, sizeof(sess->scratch));

	slen = strnlen(intent->ssid, 32U);
	plen = strnlen(intent->passphrase, 64U);
	/* Negotiate SAE against peer M1 AuthTypeFlags (E6-033: OEM R1 agents reject 0x0040/0x0060) */
	peer_has_sae = (sess->peer_auth_flags == 0U) || ((sess->peer_auth_flags & 0x0040U) != 0U);
	if (plen == 0U || (intent->akm_mask & ZMESH_AKM_OPEN) != 0U) {
		auth_type = 0x0001U;
		encr_type = 0x0001U;
	} else if ((intent->akm_mask & ZMESH_AKM_PSK2_SAE) == ZMESH_AKM_PSK2_SAE) {
		auth_type = peer_has_sae ? 0x0060U : 0x0020U;
		encr_type = 0x0008U;
	} else if ((intent->akm_mask & ZMESH_AKM_SAE) != 0U) {
		auth_type = peer_has_sae ? 0x0040U : 0x0020U;
		encr_type = 0x0008U;
	} else {
		auth_type = 0x0020U;
		encr_type = 0x0008U;
	}
	auth_flags_m2 = peer_has_sae ? 0x0063U : 0x0023U;
	rf_bands = (sess->peer_rf_bands != 0U) ? sess->peer_rf_bands : 0x03U;

	/* WFA Multi-AP §17.2.2 Table 31: flat ConfigData inside Encrypted Settings + KWA */
	if (!wsc_put_attr(plain, 240U, &plain_off, WSC_ATTR_SSID, intent->ssid, (uint16_t)slen) ||
	    !wsc_put_u16(plain, 240U, &plain_off, WSC_ATTR_AUTH_TYPE, auth_type) ||
	    !wsc_put_u16(plain, 240U, &plain_off, WSC_ATTR_ENCR_TYPE, encr_type) ||
	    !wsc_put_attr(plain, 240U, &plain_off, WSC_ATTR_NETWORK_KEY, intent->passphrase, (uint16_t)plen) ||
	    !wsc_put_attr(plain, 240U, &plain_off, WSC_ATTR_MAC_ADDR, sess->enrollee_mac, 6U) ||
	    !wsc_put_attr(plain, 240U, &plain_off, WSC_ATTR_VENDOR_EXT, wfa_map_ext, sizeof(wfa_map_ext)))
		return ZMESH_ERR_NOSPC;

	zmesh_mac256_oneshot(sess->auth_key, sizeof(sess->auth_key), plain, plain_off, kwa);
	if (!wsc_put_attr(plain, 256U, &plain_off, WSC_ATTR_KEY_WRAP_AUTH, kwa, 8U))
		return ZMESH_ERR_NOSPC;
	zmesh_wipe_secret(kwa, sizeof(kwa));

	memcpy(enc, iv, 16U);
	if (zmesh_cbc128_seal_padded(sess->wrap_key, iv, plain, plain_off,
				     enc + 16U, 288U, &enc_len) != 0)
		return ZMESH_ERR_IO;

	/* Build M2 directly inside destination buffer after reserving CMDU + TLV header space */
	if (cap < ZMESH_1905_HDR_LEN + 9U + 3U + 768U)
		return ZMESH_ERR_NOSPC;

	/* Reuse tail of output buffer temporarily to assemble WSC M2 (zero large stack array) */
	{
		uint8_t *m2 = buf + cap - 768U;
		size_t m2_cap = 768U;

		memset(uuid_r, 0xA5U, sizeof(uuid_r));
		memcpy(uuid_r + 10, ruid, 6U);

		if (!wsc_put_u8(m2, m2_cap, &m2_off, WSC_ATTR_VERSION, 0x10U) ||
		    !wsc_put_u8(m2, m2_cap, &m2_off, WSC_ATTR_MSG_TYPE, WSC_MSG_M2) ||
		    !wsc_put_attr(m2, m2_cap, &m2_off, WSC_ATTR_ENROLLEE_NONCE, sess->nonce_e, 16U) ||
		    !wsc_put_attr(m2, m2_cap, &m2_off, WSC_ATTR_REGISTRAR_NONCE, sess->nonce_r, 16U) ||
		    !wsc_put_attr(m2, m2_cap, &m2_off, WSC_ATTR_UUID_R, uuid_r, 16U) ||
		    !wsc_put_attr(m2, m2_cap, &m2_off, WSC_ATTR_PUBLIC_KEY, sess->dh_pub, ZMESH_MODP1536_LEN) ||
		    !wsc_put_u16(m2, m2_cap, &m2_off, WSC_ATTR_AUTH_TYPE_FLAGS, auth_flags_m2) ||
		    !wsc_put_u16(m2, m2_cap, &m2_off, WSC_ATTR_ENCR_TYPE_FLAGS, 0x0009U) ||
		    !wsc_put_u8(m2, m2_cap, &m2_off, WSC_ATTR_CONN_TYPE_FLAGS, 0x01U) ||
		    !wsc_put_u16(m2, m2_cap, &m2_off, WSC_ATTR_CONFIG_METHODS, 0x0108U) ||
		    !wsc_put_attr(m2, m2_cap, &m2_off, WSC_ATTR_MANUFACTURER, "ZWRT", 4U) ||
		    !wsc_put_attr(m2, m2_cap, &m2_off, WSC_ATTR_MODEL_NAME, "ZWRT", 4U) ||
		    !wsc_put_attr(m2, m2_cap, &m2_off, WSC_ATTR_MODEL_NUMBER, "1.0", 3U) ||
		    !wsc_put_attr(m2, m2_cap, &m2_off, WSC_ATTR_SERIAL_NUMBER, "ZWRT0001", 8U) ||
		    !wsc_put_attr(m2, m2_cap, &m2_off, WSC_ATTR_PRIM_DEV_TYPE, prim_dev, sizeof(prim_dev)) ||
		    !wsc_put_attr(m2, m2_cap, &m2_off, WSC_ATTR_DEVICE_NAME, "ZWRT-Controller", 15U) ||
		    !wsc_put_u8(m2, m2_cap, &m2_off, WSC_ATTR_RF_BANDS, rf_bands) ||
		    !wsc_put_u16(m2, m2_cap, &m2_off, WSC_ATTR_ASSOC_STATE, 0x0000U) ||
		    !wsc_put_u16(m2, m2_cap, &m2_off, WSC_ATTR_CONFIG_ERROR, 0x0000U) ||
		    !wsc_put_u16(m2, m2_cap, &m2_off, WSC_ATTR_DEV_PASS_ID, 0x0000U) ||
		    !wsc_put_attr(m2, m2_cap, &m2_off, WSC_ATTR_OS_VERSION, os_ver, sizeof(os_ver)) ||
		    !wsc_put_attr(m2, m2_cap, &m2_off, WSC_ATTR_VENDOR_EXT, wfa_ver2_ext, sizeof(wfa_ver2_ext)) ||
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

		/* Assemble final 1905.1 CMDU at start of buf (ensure no overlap: header+ruid+m2 < cap-768) */
		if (ZMESH_1905_HDR_LEN + 9U + 3U + m2_off + 64U > cap - 768U) {
			/* Fallback: copy via memmove-safe path only when cap is tight */
			return ZMESH_ERR_NOSPC;
		}
		zmesh_cmdu_init(&w, buf, cap, ZMESH_CMDU_AP_AUTOCFG_WSC, mid, ZMESH_1905_FLAG_LAST_FRAG);
		(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_AP_RADIO_ID, ruid, 6U);
		(void)zmesh_cmdu_put_tlv(&w, ZMESH_TLV_WSC, m2, (uint16_t)m2_off);
		if (opt_ext)
			(void)zmesh_ext_put_caps(&w, opt_ext, 0U);
		return zmesh_cmdu_finish(&w, out_len);
	}
}

zmesh_err_t zmesh_wsc_parse_m2_tlv(struct zmesh_wsc_session *sess,
				   const uint8_t *wsc_val, size_t wsc_len,
				   struct zmesh_intent_ir *intent_out)
{
	const uint8_t *mtype, *ne, *nr, *pub, *enc, *auth;
	const uint8_t *ssid, *psk, *kwa_attr;
	uint16_t l = 0U, enc_l = 0U, ssid_l = 0U, psk_l = 0U, kwa_l = 0U;
	uint8_t tag[ZMESH_HASH256_BYTES];
	struct zmesh_span spans[2];
	size_t plain_len = 0U;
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

	/* Verify M2 Authenticator over M1 || M2_before_auth_attr */
	spans[0].ptr = sess->m1_raw;
	spans[0].n   = sess->m1_len;
	spans[1].ptr = wsc_val;
	spans[1].n   = (size_t)(auth - wsc_val) - 4U;
	zmesh_mac256_spans(sess->auth_key, sizeof(sess->auth_key), spans, 2U, tag);
	ok = zmesh_consttime_eq(tag, auth, 8U);
	zmesh_wipe_secret(tag, sizeof(tag));
	if (!ok)
		return ZMESH_ERR_AUTH;

	/* Decrypt Encrypted Settings into sess->scratch */
	memset(sess->scratch, 0, sizeof(sess->scratch));
	if (zmesh_cbc128_open_padded(sess->wrap_key, enc, enc + 16U, (size_t)enc_l - 16U,
				     sess->scratch, sizeof(sess->scratch), &plain_len) != 0)
		return ZMESH_ERR_AUTH;

	/* Verify KeyWrapAuth inside decrypted settings */
	kwa_attr = wsc_find_attr(sess->scratch, plain_len, WSC_ATTR_KEY_WRAP_AUTH, &kwa_l);
	if (!kwa_attr || kwa_l != 8U || kwa_attr < sess->scratch + 4U)
		return ZMESH_ERR_AUTH;

	zmesh_mac256_oneshot(sess->auth_key, sizeof(sess->auth_key),
			     sess->scratch, (size_t)(kwa_attr - sess->scratch) - 4U, tag);
	ok = zmesh_consttime_eq(tag, kwa_attr, 8U);
	zmesh_wipe_secret(tag, sizeof(tag));
	if (!ok)
		return ZMESH_ERR_AUTH;

	{
		uint16_t cred_l = 0U;
		const uint8_t *cred_p = wsc_find_attr(sess->scratch, plain_len,
						      WSC_ATTR_CREDENTIAL, &cred_l);
		const uint8_t *src = (cred_p && cred_l > 0U) ? cred_p : sess->scratch;
		size_t src_len = (cred_p && cred_l > 0U) ? (size_t)cred_l : plain_len;

		ssid = wsc_find_attr(src, src_len, WSC_ATTR_SSID, &ssid_l);
		if (!ssid || ssid_l == 0U || ssid_l > 32U)
			return ZMESH_ERR_PARSE;

		memset(intent_out, 0, sizeof(*intent_out));
		memcpy(intent_out->ssid, ssid, ssid_l);
		intent_out->ssid[ssid_l] = '\0';

		psk = wsc_find_attr(src, src_len, WSC_ATTR_NETWORK_KEY, &psk_l);
		if (psk && psk_l > 0U && psk_l <= 64U) {
			uint16_t at_l = 0U;
			const uint8_t *at_p = wsc_find_attr(src, src_len, WSC_ATTR_AUTH_TYPE, &at_l);
			uint16_t at = (at_p && at_l == 2U) ? get_be16(at_p) : 0x0020U;
			memcpy(intent_out->passphrase, psk, psk_l);
			intent_out->passphrase[psk_l] = '\0';
			if ((at & 0x0060U) == 0x0060U)
				intent_out->akm_mask = ZMESH_AKM_PSK2_SAE;
			else if ((at & 0x0040U) != 0U)
				intent_out->akm_mask = ZMESH_AKM_SAE;
			else
				intent_out->akm_mask = ZMESH_AKM_PSK2;
		} else {
			intent_out->akm_mask = ZMESH_AKM_OPEN;
		}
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

/* ---------------- IEEE 802.1AB LLDP (0x88CC) Codec (Stage Z2) ---------------- */

static void copy_printable_ascii(char *dst, size_t dst_sz, const uint8_t *src, size_t slen)
{
	size_t i, n = 0U;

	if (!dst || dst_sz == 0U)
		return;
	for (i = 0U; i < slen && n + 1U < dst_sz; ++i) {
		uint8_t c = src[i];
		if (c == 0U)
			break;
		if (c >= 0x20U && c <= 0x7EU)
			dst[n++] = (char)c;
	}
	dst[n] = '\0';
}

zmesh_err_t zmesh_lldp_parse(const uint8_t *buf, size_t len,
			     struct zmesh_lldp_info *out)
{
	size_t off = 0U;

	if (!buf || !out || len < 14U)
		return ZMESH_ERR_PARSE;
	memset(out, 0, sizeof(*out));

	while (off + 2U <= len) {
		uint16_t hdr = get_be16(buf + off);
		uint8_t type = (uint8_t)((hdr >> 9) & 0x7FU);
		uint16_t tlen = (uint16_t)(hdr & 0x01FFU);
		const uint8_t *val;

		off += 2U;
		if (off + (size_t)tlen > len)
			return ZMESH_ERR_PARSE;
		val = buf + off;
		off += (size_t)tlen;

		if (type == 0U) {
			break;
		} else if (type == 1U && tlen >= 2U) {
			if (val[0] == 4U && tlen == 7U &&
			    !zmesh_mac_is_zero(val + 1U) && ((val[1] & 0x01U) == 0U)) {
				memcpy(out->chassis_mac, val + 1U, 6U);
				out->has_chassis_mac = true;
			}
		} else if (type == 2U && tlen >= 2U) {
			if (val[0] == 3U && tlen == 7U &&
			    !zmesh_mac_is_zero(val + 1U) && ((val[1] & 0x01U) == 0U)) {
				memcpy(out->port_mac, val + 1U, 6U);
				out->has_port_mac = true;
			} else if (val[0] == 5U || val[0] == 7U) {
				copy_printable_ascii(out->port_ifname, sizeof(out->port_ifname),
						     val + 1U, (size_t)tlen - 1U);
			}
		} else if (type == 3U && tlen == 2U) {
			out->ttl_sec = get_be16(val);
			out->has_ttl = true;
		} else if (type == 5U && tlen > 0U) {
			copy_printable_ascii(out->sys_name, sizeof(out->sys_name), val, tlen);
		} else if (type == 6U && tlen > 0U) {
			copy_printable_ascii(out->sys_descr, sizeof(out->sys_descr), val, tlen);
		} else if (type == 8U && tlen >= 6U) {
			uint8_t alen = val[0];
			uint8_t sub = val[1];
			if (sub == 1U && alen == 5U && tlen >= 6U && !out->mgmt_ipv4[0]) {
				(void)snprintf(out->mgmt_ipv4, sizeof(out->mgmt_ipv4),
					       "%u.%u.%u.%u",
					       (unsigned)val[2], (unsigned)val[3],
					       (unsigned)val[4], (unsigned)val[5]);
			} else if (sub == 2U && alen == 17U && tlen >= 18U && !out->mgmt_ipv6[0]) {
				(void)snprintf(out->mgmt_ipv6, sizeof(out->mgmt_ipv6),
					       "%02x%02x:%02x%02x:%02x%02x:%02x%02x:"
					       "%02x%02x:%02x%02x:%02x%02x:%02x%02x",
					       val[2], val[3], val[4], val[5],
					       val[6], val[7], val[8], val[9],
					       val[10], val[11], val[12], val[13],
					       val[14], val[15], val[16], val[17]);
			}
		} else if (type == 127U && tlen >= 4U) {
			if (val[0] == ZMESH_AIMESH_OUI_0 &&
			    val[1] == ZMESH_AIMESH_OUI_1 &&
			    val[2] == ZMESH_AIMESH_OUI_2) {
				size_t blen = (size_t)tlen - 4U;
				out->has_aimesh_oui = true;
				out->aimesh_subtype = val[3];
				if (blen > sizeof(out->aimesh_info))
					blen = sizeof(out->aimesh_info);
				if (blen > 0U)
					memcpy(out->aimesh_info, val + 4U, blen);
				out->aimesh_info_len = blen;
			}
		}
	}

	if ((!out->has_chassis_mac && !out->has_port_mac) || !out->has_ttl)
		return ZMESH_ERR_PARSE;
	return ZMESH_OK;
}

static bool lldp_put_tlv(uint8_t *buf, size_t cap, size_t *off,
			 uint8_t type, const void *val, size_t len)
{
	if (!buf || !off || len > 511U || *off + 2U + len > cap)
		return false;
	put_be16(buf + *off, (uint16_t)(((uint16_t)(type & 0x7FU) << 9) | (uint16_t)len));
	*off += 2U;
	if (len > 0U && val) {
		memcpy(buf + *off, val, len);
		*off += len;
	}
	return true;
}

zmesh_err_t zmesh_lldp_build(uint8_t *buf, size_t cap, size_t *out_len,
			     const uint8_t chassis_mac[6],
			     const char *port_ifname,
			     uint16_t ttl_sec,
			     const char *sys_name,
			     const char *sys_descr,
			     const uint8_t *opt_ipv4_4b,
			     const uint8_t *opt_org_oui3,
			     uint8_t opt_org_subtype,
			     const uint8_t *opt_org_body,
			     size_t opt_org_len)
{
	uint8_t tmp[80];
	size_t off = 0U;

	if (!buf || !chassis_mac)
		return ZMESH_ERR_INVAL;

	tmp[0] = 4U;
	memcpy(tmp + 1U, chassis_mac, 6U);
	if (!lldp_put_tlv(buf, cap, &off, 1U, tmp, 7U))
		return ZMESH_ERR_NOSPC;

	if (port_ifname && port_ifname[0]) {
		size_t ilen = strnlen(port_ifname, 31U);
		tmp[0] = 5U;
		memcpy(tmp + 1U, port_ifname, ilen);
		if (!lldp_put_tlv(buf, cap, &off, 2U, tmp, 1U + ilen))
			return ZMESH_ERR_NOSPC;
	} else {
		tmp[0] = 3U;
		memcpy(tmp + 1U, chassis_mac, 6U);
		if (!lldp_put_tlv(buf, cap, &off, 2U, tmp, 7U))
			return ZMESH_ERR_NOSPC;
	}

	put_be16(tmp, ttl_sec);
	if (!lldp_put_tlv(buf, cap, &off, 3U, tmp, 2U))
		return ZMESH_ERR_NOSPC;

	if (sys_name && sys_name[0]) {
		if (!lldp_put_tlv(buf, cap, &off, 5U, sys_name, strnlen(sys_name, 63U)))
			return ZMESH_ERR_NOSPC;
	}

	if (sys_descr && sys_descr[0]) {
		if (!lldp_put_tlv(buf, cap, &off, 6U, sys_descr, strnlen(sys_descr, 127U)))
			return ZMESH_ERR_NOSPC;
	}

	if (opt_ipv4_4b) {
		memset(tmp, 0, 12U);
		tmp[0] = 5U;
		tmp[1] = 1U;
		memcpy(tmp + 2U, opt_ipv4_4b, 4U);
		tmp[6] = 2U;
		tmp[10] = 1U;
		tmp[11] = 0U;
		if (!lldp_put_tlv(buf, cap, &off, 8U, tmp, 12U))
			return ZMESH_ERR_NOSPC;
	}

	if (opt_org_oui3) {
		if (opt_org_len > 64U)
			return ZMESH_ERR_NOSPC;
		memcpy(tmp, opt_org_oui3, 3U);
		tmp[3] = opt_org_subtype;
		if (opt_org_len > 0U && opt_org_body)
			memcpy(tmp + 4U, opt_org_body, opt_org_len);
		if (!lldp_put_tlv(buf, cap, &off, 127U, tmp, 4U + opt_org_len))
			return ZMESH_ERR_NOSPC;
	}

	if (!lldp_put_tlv(buf, cap, &off, 0U, NULL, 0U))
		return ZMESH_ERR_NOSPC;

	if (out_len)
		*out_len = off;
	return ZMESH_OK;
}
