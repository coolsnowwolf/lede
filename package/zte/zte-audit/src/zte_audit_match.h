// SPDX-License-Identifier: GPL-2.0-only
/*
 * zte_audit_match.h - dependency-free audit rule/export helpers.
 *
 * Shared by zte_auditd.c (target build) and tests/test_audit_match.c
 * (host-side unit tests).  Only libc is used so host CI can compile it
 * without libubox/libubus/zte_core or a cross toolchain.
 */
#ifndef ZTE_AUDIT_MATCH_H
#define ZTE_AUDIT_MATCH_H

#include <arpa/inet.h>
#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

enum zaudit_rule_field {
	ZAUDIT_RF_HOST = 0,
	ZAUDIT_RF_EXTRA,
	ZAUDIT_RF_MAC,
	ZAUDIT_RF_IP,
	ZAUDIT_RF_PROTO,
	ZAUDIT_RF_ACTION,
	ZAUDIT_RF_L4,
	ZAUDIT_RF_PORT,
	ZAUDIT_RF_CLIENT,
};

enum zaudit_rule_match {
	ZAUDIT_RM_CONTAINS = 0,
	ZAUDIT_RM_EXACT,
	ZAUDIT_RM_SUFFIX,
	ZAUDIT_RM_PREFIX,
	ZAUDIT_RM_GLOB,
	ZAUDIT_RM_CIDR,
	ZAUDIT_RM_RANGE,
};

static inline uint32_t zaudit_crc32_update(uint32_t state, const void *data,
					   size_t len)
{
	const uint8_t *p = (const uint8_t *)data;
	uint32_t crc = state;

	for (size_t i = 0; i < len; i++) {
		crc ^= p[i];
		for (int b = 0; b < 8; b++)
			crc = (crc >> 1) ^ (0xedb88320U & (-(crc & 1U)));
	}
	return crc;
}

static inline bool zaudit_glob_match(const char *s, const char *p);

/* Case-insensitive contains / exact / prefix / suffix / glob matching. */
static inline bool zaudit_str_match(const char *hay, const char *needle,
				    uint8_t mode)
{
	size_t hlen, nlen;

	if (mode == ZAUDIT_RM_GLOB)
		return zaudit_glob_match(hay, needle);
	if (!needle || !needle[0])
		return true;
	if (!hay || !hay[0])
		return false;
	hlen = strlen(hay);
	nlen = strlen(needle);
	if (mode == ZAUDIT_RM_EXACT)
		return hlen == nlen && !strncasecmp(hay, needle, nlen);
	if (mode == ZAUDIT_RM_PREFIX)
		return hlen >= nlen && !strncasecmp(hay, needle, nlen);
	if (mode == ZAUDIT_RM_SUFFIX)
		return hlen >= nlen &&
		       !strncasecmp(hay + (hlen - nlen), needle, nlen);
	for (size_t i = 0; i + nlen <= hlen; i++) {
		if (!strncasecmp(hay + i, needle, nlen))
			return true;
	}
	return false;
}

/* Iterative '*'/'?' glob, no recursion and no allocation. */
static inline bool zaudit_glob_match(const char *s, const char *p)
{
	const char *star = NULL, *ss = NULL;

	if (!s || !p)
		return false;
	while (*s) {
		if (*p == '?' ||
		    tolower((unsigned char)*p) == tolower((unsigned char)*s)) {
			p++;
			s++;
			continue;
		}
		if (*p == '*') {
			star = p++;
			ss = s;
			continue;
		}
		if (star) {
			p = star + 1;
			s = ++ss;
			continue;
		}
		return false;
	}
	while (*p == '*')
		p++;
	return *p == '\0';
}

/* Parse "A.B.C.D/N" or "IPv6/N"; canonicalizes the network bytes. */
static inline bool zaudit_parse_cidr(const char *s, uint8_t *family,
				     uint8_t net[16], uint8_t *prefix)
{
	char addr[64], *slash;
	size_t alen;
	unsigned long bits;
	char *end = NULL;
	uint8_t fam, bytes, left;

	if (!s || !*s || !(slash = strchr(s, '/')))
		return false;
	alen = (size_t)(slash - s);
	if (alen == 0 || alen >= sizeof(addr))
		return false;
	memcpy(addr, s, alen);
	addr[alen] = '\0';
	memset(net, 0, 16);
	if (inet_pton(AF_INET, addr, net) == 1)
		fam = (uint8_t)AF_INET;
	else if (inet_pton(AF_INET6, addr, net) == 1)
		fam = (uint8_t)AF_INET6;
	else
		return false;
	if (!isdigit((unsigned char)slash[1]))
		return false;
	bits = strtoul(slash + 1, &end, 10);
	if (!end || *end || bits > (fam == (uint8_t)AF_INET ? 32UL : 128UL))
		return false;
	bytes = (uint8_t)(fam == (uint8_t)AF_INET ? 4 : 16);
	left = (uint8_t)bits;
	for (int i = 0; i < bytes; i++) {
		uint8_t mask = (left >= 8U) ? 0xffU :
			       (uint8_t)(0xffU << (8U - left));

		net[i] &= mask;
		left = (left > 8U) ? (uint8_t)(left - 8U) : 0U;
	}
	*family = fam;
	*prefix = (uint8_t)bits;
	return true;
}

static inline bool zaudit_ip_in_cidr(uint8_t family, const uint8_t addr[16],
				      const uint8_t net[16], uint8_t prefix)
{
	uint8_t bytes, left;

	if (family != (uint8_t)AF_INET && family != (uint8_t)AF_INET6)
		return false;
	bytes = (uint8_t)(family == (uint8_t)AF_INET ? 4 : 16);
	left = prefix;
	for (int i = 0; i < bytes; i++) {
		uint8_t mask = (left >= 8U) ? 0xffU :
			       (uint8_t)(0xffU << (8U - left));

		if ((addr[i] & mask) != (net[i] & mask))
			return false;
		left = (left > 8U) ? (uint8_t)(left - 8U) : 0U;
	}
	return true;
}

/* Parse "lo-hi" or a single port; outputs host-independent 1..65535 values. */
static inline bool zaudit_parse_port_range(const char *s, uint16_t *lo,
					    uint16_t *hi)
{
	char *dash, *end = NULL;
	unsigned long a, b;

	if (!s || !*s)
		return false;
	a = strtoul(s, &end, 10);
	if (!end || a < 1UL || a > 65535UL)
		return false;
	dash = end;
	while (*dash == ' ' || *dash == '\t')
		dash++;
	if (*dash != '-') {
		if (*dash)
			return false;
		*lo = *hi = (uint16_t)a;
		return true;
	}
	b = strtoul(dash + 1, &end, 10);
	if (!end || *end || b < 1UL || b > 65535UL || b < a)
		return false;
	*lo = (uint16_t)a;
	*hi = (uint16_t)b;
	return true;
}

/* "HH:MM-HH:MM" in minutes from local midnight; wrap-around is allowed. */
static inline bool zaudit_parse_time_window(const char *s, uint16_t *start_min,
					     uint16_t *end_min)
{
	unsigned int h1, m1, h2, m2;
	char tail[8];

	if (!s || !*s)
		return false;
	if (sscanf(s, "%u:%u-%u:%u%7s", &h1, &m1, &h2, &m2, tail) != 4)
		return false;
	if (h1 > 23U || h2 > 23U || m1 > 59U || m2 > 59U)
		return false;
	*start_min = (uint16_t)(h1 * 60U + m1);
	*end_min = (uint16_t)(h2 * 60U + m2);
	return true;
}

static inline bool zaudit_time_in_window(uint16_t now_min, uint16_t start_min,
					 uint16_t end_min)
{
	if (start_min == end_min)
		return true;
	if (start_min < end_min)
		return now_min >= start_min && now_min < end_min;
	return now_min >= start_min || now_min < end_min;
}

static inline uint16_t zaudit_local_minute(uint64_t epoch)
{
	time_t t = (time_t)epoch;
	struct tm tm;

	if (!localtime_r(&t, &tm))
		return 0;
	return (uint16_t)(tm.tm_hour * 60 + tm.tm_min);
}

/* Escape a C string for embedding into JSONL / webhook JSON payloads. */
static inline size_t zaudit_json_escape(const char *in, char *out,
					 size_t out_sz)
{
	size_t n = 0;

	if (!out_sz)
		return 0;
	for (; in && *in && n + 6 < out_sz - 1; in++) {
		unsigned char c = (unsigned char)*in;

		if (c == '"' || c == '\\') {
			out[n++] = '\\';
			out[n++] = (char)c;
		} else if (c < 0x20U) {
			n += (size_t)snprintf(out + n, out_sz - n, "\\u%04x", c);
		} else {
			out[n++] = (char)c;
		}
	}
	out[n] = '\0';
	return n;
}

#endif /* ZTE_AUDIT_MATCH_H */
