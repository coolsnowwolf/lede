/* SPDX-License-Identifier: GPL-2.0-only */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "zte_mesh_lldp.h"

static void lldp_sanitize_text(const uint8_t *src, size_t len, char *dst, size_t cap)
{
	size_t o = 0;

	if (cap == 0)
		return;
	for (size_t i = 0; i < len && o + 1U < cap; ) {
		uint8_t c = src[i];
		if (c == 0)
			break;
		if (c == '"' || c == '\\') {
			dst[o++] = '_';
			i++;
		} else if (c >= 0x20U && c <= 0x7eU) {
			dst[o++] = (char)c;
			i++;
		} else if ((c & 0xE0U) == 0xC0U && i + 1U < len &&
			   (src[i + 1U] & 0xC0U) == 0x80U) {
			if (o + 2U >= cap)
				break;
			dst[o++] = (char)src[i++];
			dst[o++] = (char)src[i++];
		} else if ((c & 0xF0U) == 0xE0U && i + 2U < len &&
			   (src[i + 1U] & 0xC0U) == 0x80U &&
			   (src[i + 2U] & 0xC0U) == 0x80U) {
			if (o + 3U >= cap)
				break;
			dst[o++] = (char)src[i++];
			dst[o++] = (char)src[i++];
			dst[o++] = (char)src[i++];
		} else {
			i++;
		}
	}
	dst[o] = '\0';
}

/* Map IANA MAU Type (IEEE 802.3 §79.3.1 TLV 127 OUI 00:12:0F Subtype 1) to speed/duplex */
static void lldp_decode_8023_mau(uint16_t mau, uint16_t adv_cap,
				 uint32_t *mbps_out, uint8_t *duplex_out)
{
	uint32_t spd = 0;
	uint8_t dup = 0;

	switch (mau) {
	case 10U: case 12U:
		spd = 10U; dup = 1U; break;
	case 11U: case 13U:
		spd = 10U; dup = 2U; break;
	case 15U: case 17U: case 19U:
		spd = 100U; dup = 1U; break;
	case 16U: case 18U: case 20U:
		spd = 100U; dup = 2U; break;
	case 21U: case 23U: case 25U: case 27U: case 29U:
		spd = 1000U; dup = 1U; break;
	case 22U: case 24U: case 26U: case 28U: case 30U:
		spd = 1000U; dup = 2U; break;
	case 67U:
		spd = 2500U; dup = 2U; break;
	case 68U:
		spd = 5000U; dup = 2U; break;
	case 33U: case 34U: case 35U: case 36U: case 37U:
	case 38U: case 39U: case 40U: case 41U: case 54U:
		spd = 10000U; dup = 2U; break;
	default:
		break;
	}

	if (spd == 0U && adv_cap != 0U) {
		if (adv_cap & 0x8000U) { spd = 1000U; dup = 2U; }
		else if (adv_cap & 0x0100U) { spd = 100U; dup = 2U; }
		else if (adv_cap & 0x0200U) { spd = 100U; dup = 1U; }
	}
	if (spd > 0U) {
		*mbps_out = spd;
		*duplex_out = dup;
	}
}

void lldp_init(struct lldp_ctx *ctx)
{
	if (ctx)
		memset(ctx, 0, sizeof(*ctx));
}

void lldp_prune_stale(struct lldp_ctx *ctx, int64_t now_mono)
{
	if (!ctx)
		return;
	for (unsigned int i = 0; i < LLDP_MAX_NEIGHBORS; i++) {
		struct lldp_neighbor *n = &ctx->peers[i];
		if (!n->used)
			continue;
		int64_t max_age = (n->ttl_sec > 0 && n->ttl_sec < 300) ?
				  (int64_t)n->ttl_sec + 15 : 135;
		if ((now_mono - n->last_seen_mono) > max_age)
			memset(n, 0, sizeof(*n));
	}
}

int lldp_forget_neighbor(struct lldp_ctx *ctx, const uint8_t mac[6])
{
	if (!ctx || !mac)
		return -EINVAL;
	for (unsigned int i = 0; i < LLDP_MAX_NEIGHBORS; i++) {
		if (!ctx->peers[i].used)
			continue;
		if (memcmp(ctx->peers[i].chassis_mac, mac, 6) == 0 ||
		    memcmp(ctx->peers[i].src_mac, mac, 6) == 0)
			memset(&ctx->peers[i], 0, sizeof(ctx->peers[i]));
	}
	return 0;
}

bool lldp_rx_packet(struct lldp_ctx *ctx, int rx_ifindex, const char *rx_ifname,
		    const uint8_t local_mac[6], const uint8_t src_mac[6],
		    const uint8_t *payload, size_t payload_len, int64_t now_mono)
{
	uint8_t chassis_mac[6];
	bool has_chassis = false, has_port = false, has_ttl = false;
	uint16_t ttl = 120, caps_sup = 0, caps_en = 0;
	uint32_t link_mbps = 0;
	uint8_t duplex = 0;
	char port_id[36] = { 0 }, sys_name[68] = { 0 }, sys_desc[96] = { 0 }, ipv4[16] = { 0 };
	size_t off = 0;

	if (!ctx || !src_mac || !payload || payload_len < 6U)
		return false;
	if (local_mac && memcmp(src_mac, local_mac, 6) == 0)
		return false;

	memcpy(chassis_mac, src_mac, 6);

	while (off + 2U <= payload_len) {
		uint16_t hdr = (uint16_t)(((uint16_t)payload[off] << 8) | payload[off + 1U]);
		uint8_t tlv_type = (uint8_t)((hdr >> 9) & 0x7FU);
		uint16_t tlv_len = (uint16_t)(hdr & 0x01FFU);

		off += 2U;
		if (off + tlv_len > payload_len)
			return false;
		const uint8_t *v = payload + off;
		off += tlv_len;

		if (tlv_type == 0U)
			break; /* End Of LLDPDU */

		switch (tlv_type) {
		case 1U: /* Chassis ID */
			if (tlv_len >= 2U) {
				has_chassis = true;
				if (v[0] == 4U && tlv_len == 7U)
					memcpy(chassis_mac, v + 1U, 6);
			}
			break;
		case 2U: /* Port ID */
			if (tlv_len >= 2U) {
				has_port = true;
				if (v[0] == 3U && tlv_len == 7U)
					snprintf(port_id, sizeof(port_id),
						 "%02x:%02x:%02x:%02x:%02x:%02x",
						 v[1], v[2], v[3], v[4], v[5], v[6]);
				else
					lldp_sanitize_text(v + 1U, tlv_len - 1U,
							   port_id, sizeof(port_id));
			}
			break;
		case 3U: /* Time To Live */
			if (tlv_len == 2U) {
				has_ttl = true;
				ttl = (uint16_t)(((uint16_t)v[0] << 8) | v[1]);
			}
			break;
		case 5U: /* System Name */
			lldp_sanitize_text(v, tlv_len, sys_name, sizeof(sys_name));
			break;
		case 6U: /* System Description */
			lldp_sanitize_text(v, tlv_len, sys_desc, sizeof(sys_desc));
			break;
		case 7U: /* System Capabilities */
			if (tlv_len >= 4U) {
				caps_sup = (uint16_t)(((uint16_t)v[0] << 8) | v[1]);
				caps_en  = (uint16_t)(((uint16_t)v[2] << 8) | v[3]);
			}
			break;
		case 8U: /* Management Address: [0]=addr_str_len (5 for IPv4), [1]=1(IPv4), [2..5]=ip */
			if (tlv_len >= 6U && v[0] >= 5U && v[1] == 1U &&
			    (v[2] != 0 || v[3] != 0 || v[4] != 0 || v[5] != 0) &&
			    v[2] != 127U && !(v[2] == 169U && v[3] == 254U)) {
				snprintf(ipv4, sizeof(ipv4), "%u.%u.%u.%u",
					 v[2], v[3], v[4], v[5]);
			}
			break;
		case 127U: /* IEEE 802.3 Organizationally Specific: OUI 00:12:0F Subtype 1 MAC/PHY */
			if (tlv_len >= 9U &&
			    v[0] == 0x00U && v[1] == 0x12U && v[2] == 0x0FU && v[3] == 0x01U) {
				uint16_t adv = (uint16_t)(((uint16_t)v[5] << 8) | v[6]);
				uint16_t mau = (uint16_t)(((uint16_t)v[7] << 8) | v[8]);
				lldp_decode_8023_mau(mau, adv, &link_mbps, &duplex);
			}
			break;
		default:
			break;
		}
	}

	if (!has_chassis || !has_port || !has_ttl)
		return false;
	if (local_mac && memcmp(chassis_mac, local_mac, 6) == 0)
		return false;

	if (ttl == 0) {
		(void)lldp_forget_neighbor(ctx, chassis_mac);
		return true;
	}

	int free_idx = -1, oldest_idx = 0;
	int64_t oldest_ts = INT64_MAX;
	struct lldp_neighbor *slot = NULL;

	for (unsigned int i = 0; i < LLDP_MAX_NEIGHBORS; i++) {
		if (ctx->peers[i].used &&
		    memcmp(ctx->peers[i].chassis_mac, chassis_mac, 6) == 0) {
			slot = &ctx->peers[i];
			break;
		}
		if (!ctx->peers[i].used && free_idx < 0)
			free_idx = (int)i;
		else if (ctx->peers[i].used && ctx->peers[i].last_seen_mono < oldest_ts) {
			oldest_ts = ctx->peers[i].last_seen_mono;
			oldest_idx = (int)i;
		}
	}

	if (!slot) {
		slot = &ctx->peers[(free_idx >= 0) ? free_idx : oldest_idx];
		memset(slot, 0, sizeof(*slot));
		slot->used = true;
		memcpy(slot->chassis_mac, chassis_mac, 6);
		slot->first_seen_mono = now_mono;
	}

	memcpy(slot->src_mac, src_mac, 6);
	slot->rx_ifindex = rx_ifindex;
	if (rx_ifname && rx_ifname[0])
		snprintf(slot->rx_ifname, sizeof(slot->rx_ifname), "%.*s",
			 (int)(sizeof(slot->rx_ifname) - 1U), rx_ifname);
	if (port_id[0])
		snprintf(slot->port_id, sizeof(slot->port_id), "%.*s",
			 (int)(sizeof(slot->port_id) - 1U), port_id);
	if (sys_name[0])
		snprintf(slot->sys_name, sizeof(slot->sys_name), "%.*s",
			 (int)(sizeof(slot->sys_name) - 1U), sys_name);
	if (sys_desc[0])
		snprintf(slot->sys_desc, sizeof(slot->sys_desc), "%.*s",
			 (int)(sizeof(slot->sys_desc) - 1U), sys_desc);
	if (ipv4[0])
		snprintf(slot->ipv4, sizeof(slot->ipv4), "%.*s",
			 (int)(sizeof(slot->ipv4) - 1U), ipv4);
	if (caps_sup != 0 || caps_en != 0) {
		slot->caps_supported = caps_sup;
		slot->caps_enabled = caps_en;
	}
	if (link_mbps > 0U) {
		slot->link_mbps = link_mbps;
		slot->duplex = duplex;
	}
	slot->ttl_sec = ttl;
	slot->last_seen_mono = now_mono;
	return true;
}

static bool lldp_put_tlv(uint8_t *buf, size_t cap, size_t *off,
			 uint8_t type, const void *val, uint16_t len)
{
	if (len > 511U || *off + 2U + len > cap)
		return false;
	uint16_t hdr = (uint16_t)(((uint16_t)(type & 0x7FU) << 9) | (len & 0x01FFU));
	buf[*off] = (uint8_t)(hdr >> 8);
	buf[*off + 1U] = (uint8_t)hdr;
	if (len > 0 && val)
		memcpy(buf + *off + 2U, val, len);
	*off += 2U + len;
	return true;
}

size_t lldp_build_frame(const uint8_t chassis_mac[6], const char *port_ifname,
			const char *sys_name, const char *sys_desc,
			const uint8_t ipv4[4], bool is_router, bool is_ap,
			uint32_t port_speed_mbps, uint16_t ttl_sec,
			uint8_t *out_payload, size_t out_cap)
{
	uint8_t ch_val[7], port_val[20], ttl_val[2], cap_val[4], mgmt_val[12], phy_val[9];
	size_t off = 0, plen;

	if (!chassis_mac || !out_payload || out_cap < 80U)
		return 0;

	ch_val[0] = 4U; /* MAC address */
	memcpy(ch_val + 1U, chassis_mac, 6);
	if (!lldp_put_tlv(out_payload, out_cap, &off, 1U, ch_val, 7U))
		return 0;

	const char *pstr = (port_ifname && port_ifname[0]) ? port_ifname : "br-lan";
	plen = strlen(pstr);
	if (plen > 18U)
		plen = 18U;
	port_val[0] = 5U; /* Interface name */
	memcpy(port_val + 1U, pstr, plen);
	if (!lldp_put_tlv(out_payload, out_cap, &off, 2U, port_val, (uint16_t)(1U + plen)))
		return 0;

	ttl_val[0] = (uint8_t)(ttl_sec >> 8);
	ttl_val[1] = (uint8_t)ttl_sec;
	if (!lldp_put_tlv(out_payload, out_cap, &off, 3U, ttl_val, 2U))
		return 0;

	if (sys_name && sys_name[0]) {
		size_t sl = strlen(sys_name);
		if (sl > 64U)
			sl = 64U;
		if (!lldp_put_tlv(out_payload, out_cap, &off, 5U, sys_name, (uint16_t)sl))
			return 0;
	}
	if (sys_desc && sys_desc[0]) {
		size_t dl = strlen(sys_desc);
		if (dl > 80U)
			dl = 80U;
		if (!lldp_put_tlv(out_payload, out_cap, &off, 6U, sys_desc, (uint16_t)dl))
			return 0;
	}

	uint16_t caps = LLDP_CAP_BRIDGE |
			(is_ap ? LLDP_CAP_WLAN_AP : 0U) |
			(is_router ? LLDP_CAP_ROUTER : 0U);
	cap_val[0] = (uint8_t)(caps >> 8);
	cap_val[1] = (uint8_t)caps;
	cap_val[2] = (uint8_t)(caps >> 8);
	cap_val[3] = (uint8_t)caps;
	if (!lldp_put_tlv(out_payload, out_cap, &off, 7U, cap_val, 4U))
		return 0;

	if (ipv4 && (ipv4[0] | ipv4[1] | ipv4[2] | ipv4[3]) != 0) {
		memset(mgmt_val, 0, sizeof(mgmt_val));
		mgmt_val[0] = 5U; /* subtype(1) + ipv4(4) */
		mgmt_val[1] = 1U; /* IPv4 */
		memcpy(mgmt_val + 2U, ipv4, 4);
		mgmt_val[6] = 1U; /* Unknown interface numbering */
		if (!lldp_put_tlv(out_payload, out_cap, &off, 8U, mgmt_val, 12U))
			return 0;
	}

	if (port_speed_mbps > 0U) {
		uint16_t mau = 30U; /* 1000BaseTFD */
		if (port_speed_mbps >= 10000U) mau = 54U;
		else if (port_speed_mbps >= 5000U) mau = 68U;
		else if (port_speed_mbps >= 2500U) mau = 67U;
		else if (port_speed_mbps == 100U) mau = 16U;
		else if (port_speed_mbps == 10U) mau = 11U;
		phy_val[0] = 0x00U; phy_val[1] = 0x12U; phy_val[2] = 0x0FU;
		phy_val[3] = 0x01U; /* MAC/PHY Configuration/Status */
		phy_val[4] = 0x03U; /* Auto-neg supported & enabled */
		phy_val[5] = 0x80U; phy_val[6] = 0x01U;
		phy_val[7] = (uint8_t)(mau >> 8);
		phy_val[8] = (uint8_t)mau;
		if (!lldp_put_tlv(out_payload, out_cap, &off, 127U, phy_val, 9U))
			return 0;
	}

	/* End Of LLDPDU TLV (type=0, len=0) */
	if (!lldp_put_tlv(out_payload, out_cap, &off, 0U, NULL, 0U))
		return 0;

	return off;
}
