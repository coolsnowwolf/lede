/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmesh_common.h — Shared zero-dependency POSIX C11 primitives for
 * both controller (zmeshd / zmeshd-ir) and controlled agent (zmesh-agent).
 */
#ifndef ZMESH_COMMON_H
#define ZMESH_COMMON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ZMESH_VERSION_STR       "1.0.0"
#define ZMESH_ETH_P_1905        0x893AU
#define ZMESH_ETH_P_LLDP        0x88CCU
#define ZMESH_UDP_FALLBACK_PORT 19051U
#define ZMESH_MAX_TLVS          64U
#define ZMESH_MAX_NODES         64U
#define ZMESH_MAX_RADIOS        4U
#define ZMESH_MAX_VAPS          16U

typedef enum {
	ZMESH_OK                = 0,
	ZMESH_ERR_INVAL         = -1,
	ZMESH_ERR_NOMEM         = -2,
	ZMESH_ERR_NOSPC         = -3,
	ZMESH_ERR_NOENT         = -4,
	ZMESH_ERR_EXIST         = -5,
	ZMESH_ERR_ABI_MISMATCH  = -6,
	ZMESH_ERR_DLOPEN        = -7,
	ZMESH_ERR_UNSUPPORTED   = -8,
	ZMESH_ERR_IO            = -9,
	ZMESH_ERR_PARSE         = -10,
	ZMESH_ERR_AUTH          = -11
} zmesh_err_t;

struct zmesh_tlv_span {
	uint8_t        type;
	uint16_t       len;
	const uint8_t *val;
};

struct zmesh_tlv_index {
	struct zmesh_tlv_span items[ZMESH_MAX_TLVS];
	uint16_t              count;
	bool                  truncated;
};

uint64_t zmesh_mono_ms(void);
void     zmesh_format_mac(const uint8_t mac[6], char out[18]);
bool     zmesh_parse_mac(const char *str, uint8_t out[6]);
bool     zmesh_mac_is_zero(const uint8_t mac[6]);

/*
 * Single-pass zero-copy IEEE 1905.1 TLV indexer (stops on End-of-Message TLV 0x00).
 * Operates strictly on caller's RX buffer with zero dynamic allocations.
 */
zmesh_err_t zmesh_tlv_scan(const uint8_t *buf, size_t len, struct zmesh_tlv_index *idx);

/* Safe JSON string escaper; returns bytes written excluding NUL. */
size_t zmesh_json_escape(char *dst, size_t dst_sz, const char *src);

#ifdef __cplusplus
}
#endif

#endif /* ZMESH_COMMON_H */
