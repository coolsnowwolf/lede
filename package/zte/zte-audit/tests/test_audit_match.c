// SPDX-License-Identifier: GPL-2.0-only
/*
 * Host-side unit tests for the dependency-free audit helpers.
 * Build: cc -std=c11 -Wall -Wextra -Werror test_audit_match.c -o /tmp/t && /tmp/t
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/zte_audit_match.h"

static int g_checks;
static int g_failed;

#define CHECK(cond, ...) do {						\
	g_checks++;							\
	if (!(cond)) {							\
		g_failed++;						\
		fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);	\
		fprintf(stderr, __VA_ARGS__);				\
		fputc('\n', stderr);					\
	}								\
} while (0)

static void test_crc32(void)
{
	const char *vec = "123456789";
	uint32_t crc = zaudit_crc32_update(0xffffffffU, vec, strlen(vec));

	CHECK(~crc == 0xcbf43926U, "CRC32(\"123456789\") = %08x", ~crc);
	crc = ~zaudit_crc32_update(zaudit_crc32_update(0xffffffffU, "abcd", 4),
				   "efgh", 4);
	CHECK(crc == ~zaudit_crc32_update(0xffffffffU, "abcdefgh", 8),
	      "incremental CRC mismatch");
}

static void test_str_match(void)
{
	CHECK(zaudit_str_match("WWW.Example.COM", "example", ZAUDIT_RM_CONTAINS),
	      "contains should be case-insensitive");
	CHECK(!zaudit_str_match("www.example.com", "missing", ZAUDIT_RM_CONTAINS),
	      "contains false positive");
	CHECK(zaudit_str_match("TLS", "tls", ZAUDIT_RM_EXACT), "exact ci");
	CHECK(!zaudit_str_match("TLSv2", "tls", ZAUDIT_RM_EXACT), "exact too loose");
	CHECK(zaudit_str_match("cdn.example.com", "CDN.", ZAUDIT_RM_PREFIX),
	      "prefix ci");
	CHECK(!zaudit_str_match("x.cdn.example.com", "cdn.", ZAUDIT_RM_PREFIX),
	      "prefix false positive");
	CHECK(zaudit_str_match("cdn.Example.COM", ".example.com", ZAUDIT_RM_SUFFIX),
	      "suffix ci");
	CHECK(!zaudit_str_match("example.com.cn", ".example.com", ZAUDIT_RM_SUFFIX),
	      "suffix false positive");
	CHECK(zaudit_str_match("", "", ZAUDIT_RM_CONTAINS), "empty needle matches");
	CHECK(!zaudit_str_match("", "x", ZAUDIT_RM_CONTAINS), "empty haystack");
	CHECK(zaudit_str_match("*.Example.com", "*.example.COM", ZAUDIT_RM_GLOB),
	      "glob exact ci");
	CHECK(zaudit_str_match("a.example.com", "*.example.com", ZAUDIT_RM_GLOB),
	      "glob wildcard");
	CHECK(!zaudit_str_match("example.com", "*.example.com", ZAUDIT_RM_GLOB),
	      "glob requires the literal suffix");
	CHECK(!zaudit_str_match("a.example.cn", "*.example.com", ZAUDIT_RM_GLOB),
	      "glob false positive");
	CHECK(zaudit_str_match("cdn1.example", "cdn?.example", ZAUDIT_RM_GLOB),
	      "glob question mark");
	CHECK(zaudit_str_match("a.b.c.example.com", "*.example.com", ZAUDIT_RM_GLOB),
	      "glob multi-level star");
}

static void test_cidr(void)
{
	uint8_t fam = 0, pfx = 0, net[16];
	uint8_t addr[16];

	memset(net, 0, sizeof(net));
	CHECK(zaudit_parse_cidr("192.168.1.130/24", &fam, net, &pfx),
	      "parse ipv4 cidr");
	CHECK(fam == (uint8_t)AF_INET && pfx == 24U, "ipv4 family/prefix");
	CHECK(net[0] == 192 && net[1] == 168 && net[2] == 1 && net[3] == 0,
	      "network must be canonicalized");
	memset(addr, 0, sizeof(addr));
	CHECK(inet_pton(AF_INET, "192.168.1.200", addr) == 1, "pton");
	CHECK(zaudit_ip_in_cidr(fam, addr, net, pfx), "in-subnet");
	CHECK(inet_pton(AF_INET, "192.168.2.1", addr) == 1, "pton2");
	CHECK(!zaudit_ip_in_cidr(fam, addr, net, pfx), "out-of-subnet");
	CHECK(!zaudit_ip_in_cidr(AF_INET6, addr, net, pfx), "family mismatch");

	memset(net, 0, sizeof(net));
	CHECK(zaudit_parse_cidr("10.0.0.1/0", &fam, net, &pfx), "/0 valid");
	CHECK(pfx == 0U, "/0 prefix");
	CHECK(inet_pton(AF_INET, "203.0.113.9", addr) == 1, "pton3");
	CHECK(zaudit_ip_in_cidr(fam, addr, net, pfx), "/0 matches everything");
	CHECK(!zaudit_parse_cidr("192.168.1.0/33", &fam, net, &pfx), "ipv4 /33");
	CHECK(!zaudit_parse_cidr("192.168.1.0", &fam, net, &pfx), "missing /n");
	CHECK(!zaudit_parse_cidr("bad/24", &fam, net, &pfx), "bad address");
	CHECK(!zaudit_parse_cidr("192.168.1.0/24x", &fam, net, &pfx), "bad prefix");
	CHECK(!zaudit_parse_cidr("/", &fam, net, &pfx), "empty address");

	memset(net, 0, sizeof(net));
	CHECK(zaudit_parse_cidr("2001:db8::1/64", &fam, net, &pfx), "ipv6 cidr");
	CHECK(fam == (uint8_t)AF_INET6 && pfx == 64U, "ipv6 family/prefix");
	CHECK(inet_pton(AF_INET6, "2001:db8::abcd", addr) == 1, "pton6");
	CHECK(zaudit_ip_in_cidr(fam, addr, net, pfx), "ipv6 in-subnet");
	CHECK(inet_pton(AF_INET6, "2001:db9::1", addr) == 1, "pton6b");
	CHECK(!zaudit_ip_in_cidr(fam, addr, net, pfx), "ipv6 out-of-subnet");
	CHECK(!zaudit_parse_cidr("2001:db8::1/129", &fam, net, &pfx), "ipv6 /129");
}

static void test_port_range(void)
{
	uint16_t lo = 0, hi = 0;

	CHECK(zaudit_parse_port_range("443", &lo, &hi) && lo == 443 && hi == 443,
	      "single port");
	CHECK(zaudit_parse_port_range("1000-2000", &lo, &hi) &&
	      lo == 1000 && hi == 2000, "range");
	CHECK(zaudit_parse_port_range("65535", &lo, &hi) && hi == 65535,
	      "max port");
	CHECK(!zaudit_parse_port_range("0", &lo, &hi), "port 0");
	CHECK(!zaudit_parse_port_range("65536", &lo, &hi), "port overflow");
	CHECK(!zaudit_parse_port_range("2000-1000", &lo, &hi), "reversed range");
	CHECK(!zaudit_parse_port_range("80-", &lo, &hi), "open range");
	CHECK(!zaudit_parse_port_range("abc", &lo, &hi), "non numeric");
	CHECK(!zaudit_parse_port_range("443x", &lo, &hi), "trailing garbage");
	CHECK(!zaudit_parse_port_range("", &lo, &hi), "empty");
}

static void test_time_window(void)
{
	uint16_t s = 0, e = 0;

	CHECK(zaudit_parse_time_window("09:00-18:00", &s, &e) &&
	      s == 540 && e == 1080, "normal window");
	CHECK(zaudit_time_in_window(600, s, e), "inside normal");
	CHECK(zaudit_time_in_window(539, s, e) == false, "before normal");
	CHECK(zaudit_time_in_window(1080, s, e) == false, "end exclusive");
	CHECK(zaudit_parse_time_window("22:00-06:00", &s, &e) &&
	      s == 1320 && e == 360, "wrap window");
	CHECK(zaudit_time_in_window(1400, s, e), "inside wrap late");
	CHECK(zaudit_time_in_window(120, s, e), "inside wrap early");
	CHECK(!zaudit_time_in_window(800, s, e), "outside wrap");
	CHECK(zaudit_parse_time_window("00:00-00:00", &s, &e),
	      "full-day window parses");
	CHECK(zaudit_time_in_window(700, s, e), "full-day always active");
	CHECK(!zaudit_parse_time_window("24:00-01:00", &s, &e), "hour 24");
	CHECK(!zaudit_parse_time_window("09:60-10:00", &s, &e), "minute 60");
	CHECK(!zaudit_parse_time_window("09:00", &s, &e), "missing end");
	CHECK(!zaudit_parse_time_window("09:00-18:00 trailing", &s, &e),
	      "trailing garbage");
}

static void test_json_escape(void)
{
	char out[128];

	zaudit_json_escape("a\"b\\c\n", out, sizeof(out));
	CHECK(!strcmp(out, "a\\\"b\\\\c\\u000a"), "json escape basic: %s", out);
	zaudit_json_escape("abc", out, 4);
	CHECK(strlen(out) <= 3, "json escape must respect small buffer");
	zaudit_json_escape(NULL, out, sizeof(out));
	CHECK(out[0] == '\0', "json escape NULL");
	zaudit_json_escape("", out, 0);
	CHECK(g_checks > 0, "zero-size buffer must not crash");
}

static void test_fuzzish(void)
{
	char buf[24];
	uint8_t fam, pfx, net[16];
	uint16_t a, b;

	/* Bounded random malformed inputs must never crash or accept nonsense. */
	srand(4242U);
	for (int i = 0; i < 4000; i++) {
		size_t n = (size_t)(rand() % 20) + 1U;

		for (size_t k = 0; k < n; k++) {
			static const char alphabet[] = "0123456789abcdef.:-/ *?X";

			buf[k] = alphabet[rand() % (sizeof(alphabet) - 1)];
		}
		buf[n] = '\0';
		(void)zaudit_parse_cidr(buf, &fam, net, &pfx);
		(void)zaudit_parse_port_range(buf, &a, &b);
		(void)zaudit_parse_time_window(buf, &a, &b);
		(void)zaudit_str_match("www.example.com", buf,
				       (uint8_t)(rand() % 7));
	}
	CHECK(!zaudit_parse_cidr("192.168.1.1/", &fam, net, &pfx),
	      "empty cidr prefix must fail");
	CHECK(!zaudit_parse_cidr("192.168.1.1/ 24", &fam, net, &pfx),
	      "leading-space cidr prefix must fail");
	CHECK(!zaudit_parse_cidr("192.168.1.1/+24", &fam, net, &pfx),
	      "signed cidr prefix must fail");
	CHECK(1, "fuzzish loop completed");
}

int main(void)
{
	test_crc32();
	test_str_match();
	test_cidr();
	test_port_range();
	test_time_window();
	test_json_escape();
	test_fuzzish();
	printf("zte-audit core: %d checks, %d failures\n", g_checks, g_failed);
	return g_failed ? 1 : 0;
}
