/* SPDX-License-Identifier: GPL-2.0-only */
#include "zmesh_common.h"
#include "zmesh_ir.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

uint64_t zmesh_mono_ms(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return 0ULL;
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

void zmesh_format_mac(const uint8_t mac[6], char out[18])
{
	if (!mac || !out)
		return;
	(void)snprintf(out, 18U, "%02x:%02x:%02x:%02x:%02x:%02x",
		       mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static int hex_val(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return 10 + (c - 'a');
	if (c >= 'A' && c <= 'F')
		return 10 + (c - 'A');
	return -1;
}

bool zmesh_parse_mac(const char *str, uint8_t out[6])
{
	size_t i;

	if (!str || !out)
		return false;
	for (i = 0U; i < 6U; ++i) {
		int hi = hex_val(str[i * 3U]);
		int lo = hex_val(str[i * 3U + 1U]);

		if (hi < 0 || lo < 0)
			return false;
		if (i < 5U && str[i * 3U + 2U] != ':' && str[i * 3U + 2U] != '-')
			return false;
		out[i] = (uint8_t)((hi << 4) | lo);
	}
	return str[17] == '\0';
}

bool zmesh_mac_is_zero(const uint8_t mac[6])
{
	return !mac || (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) == 0U;
}

zmesh_err_t zmesh_tlv_scan(const uint8_t *buf, size_t len, struct zmesh_tlv_index *idx)
{
	size_t pos = 0U;

	if (!idx)
		return ZMESH_ERR_INVAL;
	memset(idx, 0, sizeof(*idx));
	if (!buf && len > 0U)
		return ZMESH_ERR_INVAL;

	while (pos + 3U <= len) {
		uint8_t t = buf[pos];
		uint16_t l = (uint16_t)(((uint16_t)buf[pos + 1U] << 8) | buf[pos + 2U]);

		pos += 3U;
		if (pos + l > len)
			return ZMESH_ERR_PARSE;

		if (t == 0x00U && l == 0U)
			break; /* End-of-Message TLV */

		if (idx->count < ZMESH_MAX_TLVS) {
			idx->items[idx->count].type = t;
			idx->items[idx->count].len = l;
			idx->items[idx->count].val = &buf[pos];
			idx->count++;
		} else {
			idx->truncated = true;
		}
		pos += l;
	}
	return ZMESH_OK;
}

size_t zmesh_json_escape(char *dst, size_t dst_sz, const char *src)
{
	size_t out = 0U;
	const unsigned char *p = (const unsigned char *)(src ? src : "");

	if (!dst || dst_sz == 0U)
		return 0U;

	while (*p && out + 2U < dst_sz) {
		unsigned char c = *p++;

		if (c == '"' || c == '\\') {
			if (out + 3U >= dst_sz)
				break;
			dst[out++] = '\\';
			dst[out++] = (char)c;
		} else if (c == '\n') {
			if (out + 3U >= dst_sz)
				break;
			dst[out++] = '\\';
			dst[out++] = 'n';
		} else if (c == '\r') {
			if (out + 3U >= dst_sz)
				break;
			dst[out++] = '\\';
			dst[out++] = 'r';
		} else if (c == '\t') {
			if (out + 3U >= dst_sz)
				break;
			dst[out++] = '\\';
			dst[out++] = 't';
		} else if (c < 0x20U) {
			/* drop raw control characters */
		} else {
			dst[out++] = (char)c;
		}
	}
	dst[out] = '\0';
	return out;
}

const char *zmesh_dialect_name(zmesh_dialect_t d)
{
	switch (d) {
	case ZMESH_DIALECT_NL80211:          return "nl80211";
	case ZMESH_DIALECT_MTWIFI_JEDI:      return "mtwifi_jedi";
	case ZMESH_DIALECT_MTWIFI_LOGAN:     return "mtwifi_logan";
	case ZMESH_DIALECT_QCAWIFI_CFG80211: return "qcawifi_cfg80211";
	case ZMESH_DIALECT_QCAWIFI_WEXT:     return "qcawifi_wext";
	case ZMESH_DIALECT_BRCM_WL:          return "brcm_wl";
	case ZMESH_DIALECT_RTK_8192CD:       return "rtk_8192cd";
	default:                             return "none";
	}
}

zmesh_dialect_t zmesh_dialect_from_name(const char *name)
{
	if (!name)
		return ZMESH_DIALECT_NONE;
	if (strcmp(name, "nl80211") == 0)          return ZMESH_DIALECT_NL80211;
	if (strcmp(name, "mtwifi_jedi") == 0)      return ZMESH_DIALECT_MTWIFI_JEDI;
	if (strcmp(name, "mtwifi_logan") == 0)     return ZMESH_DIALECT_MTWIFI_LOGAN;
	if (strcmp(name, "qcawifi_cfg80211") == 0) return ZMESH_DIALECT_QCAWIFI_CFG80211;
	if (strcmp(name, "qcawifi_wext") == 0)     return ZMESH_DIALECT_QCAWIFI_WEXT;
	if (strcmp(name, "brcm_wl") == 0)          return ZMESH_DIALECT_BRCM_WL;
	if (strcmp(name, "rtk_8192cd") == 0)       return ZMESH_DIALECT_RTK_8192CD;
	return ZMESH_DIALECT_NONE;
}

const char *zmesh_role_name(zmesh_role_t r)
{
	switch (r) {
	case ZMESH_ROLE_CONTROLLER: return "controller";
	case ZMESH_ROLE_AGENT:      return "agent";
	case ZMESH_ROLE_AUTO:       return "auto";
	default:                    return "unknown";
	}
}
