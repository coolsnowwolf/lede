/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_zte_oem_acd.c — ZTE ACD vendor query responder (proto_zte_oem.c)
 *
 * Drives the module through its descriptor with a capturing host. Reply
 * layouts are the stock G1615 multiapd server ones (acdsGetBandConf,
 * acdsGetSSIDConf, acdsGetAclConf); queries are what its client builds
 * (acdcBuildFreqBandQry, acdcGetSSIDConf, acdcGetAclConf).
 */
#include "zmesh_1905.h"
#include "zmeshd_ir.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

const struct zmesh_mod_desc *zmesh_mod_zte_oem_desc(void);

static const uint8_t AGENT[6]   = { 0x02, 0x00, 0x00, 0x00, 0x16, 0x15 };
static const uint8_t STRANGER[6] = { 0x02, 0x00, 0x00, 0x00, 0x99, 0x99 };

struct cap_host {
	unsigned int sends;
	uint8_t      dst[6];
	uint16_t     msg_type;
	uint16_t     mid;
	uint8_t      buf[8192];
	size_t       len;
	bool         unbound;
	bool         denied;
	int          send_rc;
	struct zmesh_node_ir node;
};

static int cap_send(void *ctx, const uint8_t dst[6], uint16_t msg_type, uint16_t mid,
		    uint8_t flags, const uint8_t *tlv, size_t len)
{
	struct cap_host *c = ctx;

	(void)flags;
	assert(len <= sizeof(c->buf));
	c->sends++;
	memcpy(c->dst, dst, 6U);
	c->msg_type = msg_type;
	c->mid = mid;
	memcpy(c->buf, tlv, len);
	c->len = len;
	return c->send_rc;
}

static struct zmesh_node_ir *cap_find(void *ctx, const uint8_t al[6])
{
	struct cap_host *c = ctx;

	return memcmp(al, AGENT, 6U) == 0 ? &c->node : NULL;
}

static bool cap_unbound(void *ctx, const uint8_t al[6])
{
	struct cap_host *c = ctx;

	(void)al;
	return c->unbound;
}

static bool cap_admitted(void *ctx, const uint8_t mac[6])
{
	struct cap_host *c = ctx;

	(void)mac;
	return !c->denied;
}

static struct zmesh_host_fronthaul g_fh;
static struct cap_host g_cap;
static struct zmesh_mod_host_api g_host;
static const struct zmesh_proto_ops *g_ops;

static void bss(struct zmesh_host_bss *b, const char *ssid, uint8_t kind,
		bool hidden, uint8_t acl)
{
	memset(b, 0, sizeof(*b));
	(void)snprintf(b->ssid, sizeof(b->ssid), "%s", ssid);
	b->kind = kind;
	b->hidden = hidden;
	b->acl_policy = acl;
}

static void setup(unsigned int nacl)
{
	unsigned int i;

	memset(&g_fh, 0, sizeof(g_fh));
	memset(&g_cap, 0, sizeof(g_cap));
	memset(&g_host, 0, sizeof(g_host));
	g_fh.beacon_int_ms = 200U;
	/* 2.4G: primary, guest, iot; 5G: primary, guest (sync-local-wifi layout) */
	bss(&g_fh.band[0].bss[0], "Home", ZMESH_HOST_BSS_PRIMARY, true,
	    nacl ? ZMESH_HOST_ACL_ALLOW : ZMESH_HOST_ACL_OFF);
	bss(&g_fh.band[0].bss[1], "Guest", ZMESH_HOST_BSS_GUEST, false, ZMESH_HOST_ACL_OFF);
	bss(&g_fh.band[0].bss[2], "IoT", ZMESH_HOST_BSS_IOT, false, ZMESH_HOST_ACL_OFF);
	g_fh.band[0].bss_count = 3U;
	bss(&g_fh.band[1].bss[0], "Home-5G", ZMESH_HOST_BSS_PRIMARY, true,
	    nacl ? ZMESH_HOST_ACL_ALLOW : ZMESH_HOST_ACL_OFF);
	bss(&g_fh.band[1].bss[1], "Guest", ZMESH_HOST_BSS_GUEST, false, ZMESH_HOST_ACL_OFF);
	g_fh.band[1].bss_count = 2U;
	for (i = 0U; i < nacl && i < ZMESH_HOST_ACL_MAX; ++i) {
		uint8_t m[6] = { 0x02, 0x10, 0x00, 0x00, (uint8_t)(i >> 8), (uint8_t)i };

		memcpy(g_fh.acl_macs[g_fh.acl_cnt++], m, 6U);
	}
	g_fh.acl_cfg_cnt = (uint16_t)nacl;

	g_cap.send_rc = 0;
	g_host.host_ctx = &g_cap;
	g_host.send_cmdu_frag = cap_send;
	g_host.find_node = cap_find;
	g_host.is_node_unbound = cap_unbound;
	g_host.peer_admitted = cap_admitted;
	g_host.is_controller = true;
	g_host.fronthaul = &g_fh;
	g_host.now_ms = 1000U;
}

/* Exact-size heap copy so ASan sees any read past the CMDU */
static int feed(const uint8_t *src, const uint8_t *tlvs, size_t len, uint16_t mid)
{
	uint8_t *b = malloc(len ? len : 1U);
	int rc;

	assert(b);
	if (len)
		memcpy(b, tlvs, len);
	rc = g_ops->on_rx_cmdu(&g_host, src, ZMESH_CMDU_VENDOR_SPECIFIC, mid, 0x80U, b, len);
	free(b);
	return rc;
}

/* CMDU TLV stream holding one ACD query: vendor TLV + EOM */
static size_t mk_query(uint8_t *out, uint8_t band, uint8_t type,
		       const uint8_t *sub, size_t sub_len)
{
	size_t vl = 6U + sub_len, o = 0U;

	out[o++] = ZMESH_TLV_VENDOR_SPECIFIC;
	out[o++] = (uint8_t)(vl >> 8);
	out[o++] = (uint8_t)vl;
	out[o++] = 0x00; out[o++] = 0x19; out[o++] = 0xC6;
	out[o++] = 0x01; out[o++] = band; out[o++] = type;
	if (sub_len)
		memcpy(out + o, sub, sub_len);
	o += sub_len;
	out[o++] = 0x00; out[o++] = 0x00; out[o++] = 0x00;
	return o;
}

static const uint8_t *sub_find(const uint8_t *v, size_t l, uint8_t t, uint16_t *sl)
{
	size_t p = 6U;

	while (p + 3U <= l) {
		uint16_t n = (uint16_t)((v[p + 1] << 8) | v[p + 2]);

		assert(p + 3U + n <= l);
		if (v[p] == t) {
			*sl = n;
			return v + p + 3U;
		}
		p += 3U + n;
	}
	return NULL;
}

static uint32_t be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/* Check reply framing; returns the number of vendor TLVs */
static unsigned int check_reply(uint8_t band, uint8_t type, uint16_t mid)
{
	size_t p = 0U;
	unsigned int n = 0U;

	assert(g_cap.sends == 1U);
	assert(memcmp(g_cap.dst, AGENT, 6U) == 0);
	assert(g_cap.msg_type == ZMESH_CMDU_VENDOR_SPECIFIC);
	assert(g_cap.mid == mid);
	while (p < g_cap.len) {
		uint16_t l;

		assert(p + 3U <= g_cap.len);
		l = (uint16_t)((g_cap.buf[p + 1] << 8) | g_cap.buf[p + 2]);
		assert(g_cap.buf[p] == ZMESH_TLV_VENDOR_SPECIFIC);
		assert(l >= 6U && l <= 0x3FFU);
		assert(p + 3U + l <= g_cap.len);
		assert(memcmp(g_cap.buf + p + 3U, "\x00\x19\xC6\x01", 4U) == 0);
		assert(g_cap.buf[p + 7U] == band && g_cap.buf[p + 8U] == type);
		n++;
		p += 3U + l;
	}
	assert(n >= 1U && n <= 4U);
	return n;
}

static void test_abi(void)
{
	struct zmeshd_ir_ctx ctx;
	struct zmesh_mod_desc d = *zmesh_mod_zte_oem_desc();

	assert(ZMESH_MOD_ABI_VERSION == 3U);
	assert(d.abi_version == ZMESH_MOD_ABI_VERSION);
	zmeshd_ir_init(&ctx);
	d.abi_version = 1U;
	assert(zmeshd_ir_register_builtin(&ctx, &d) == ZMESH_ERR_ABI_MISMATCH);
	d.abi_version = 2U;
	assert(zmeshd_ir_register_builtin(&ctx, &d) == ZMESH_ERR_ABI_MISMATCH);
	d.abi_version = ZMESH_MOD_ABI_VERSION;
	assert(zmeshd_ir_register_builtin(&ctx, &d) == ZMESH_OK);
	zmeshd_ir_destroy(&ctx);
	printf("[PASS] ABI v3: v1 and v2 descriptors refused, v3 accepted\n");
}

static void test_band(void)
{
	uint8_t q[64];
	size_t n;
	uint16_t sl;
	const uint8_t *v;

	setup(0U);
	n = mk_query(q, 1U, 0U, NULL, 0U);
	assert(feed(AGENT, q, n, 0x1234U) == 0);
	assert(check_reply(1U, 0U, 0x1234U) == 1U);
	v = g_cap.buf + 3U;
	assert(((g_cap.buf[1] << 8) | g_cap.buf[2]) == 6 + 7 + 7);
	assert((v = sub_find(g_cap.buf + 3U, g_cap.len - 3U, 0x07U, &sl)) && sl == 4U && be32(v) == 200U);
	assert((v = sub_find(g_cap.buf + 3U, g_cap.len - 3U, 0x19U, &sl)) && sl == 4U && be32(v) == 4U);
	assert(!sub_find(g_cap.buf + 3U, g_cap.len - 3U, 0x05U, &sl));
	assert(!sub_find(g_cap.buf + 3U, g_cap.len - 3U, 0x55U, &sl));
	printf("[PASS] msgtype 0: beacon + max hop, band/MID echoed\n");
}

static void ssid_q(uint8_t band, uint8_t idx, uint8_t bssn, uint16_t mid)
{
	uint8_t sub[8] = { 0x0B, 0x00, 0x01, idx, 0x1D, 0x00, 0x01, bssn };
	uint8_t q[64];
	size_t n = mk_query(q, band, 1U, sub, sizeof(sub));

	g_cap.sends = 0U;
	assert(feed(AGENT, q, n, mid) == 0);
	(void)check_reply(band, 1U, mid);
}

static void expect_ssid(uint8_t idx, uint32_t pol, uint8_t hide)
{
	const uint8_t *v = g_cap.buf + 3U;
	size_t l = g_cap.len - 3U;
	const uint8_t *x;
	uint16_t sl;

	assert(((g_cap.buf[1] << 8) | g_cap.buf[2]) == 6 + 19);
	assert((x = sub_find(v, l, 0x0BU, &sl)) && sl == 1U && x[0] == idx);
	assert((x = sub_find(v, l, 0x0CU, &sl)) && sl == 1U && x[0] == 1U);
	assert((x = sub_find(v, l, 0x11U, &sl)) && sl == 4U && be32(x) == pol);
	assert((x = sub_find(v, l, 0x0DU, &sl)) && sl == 1U && x[0] == hide);
	assert(!sub_find(v, l, 0x46U, &sl));
	/* stock order: 0B 0C 11 0D */
	assert(v[6] == 0x0B && v[10] == 0x0C && v[14] == 0x11 && v[21] == 0x0D);
}

static void test_ssid(void)
{
	setup(3U);
	ssid_q(0U, 0U, 3U, 1U);
	expect_ssid(0U, ZMESH_HOST_ACL_ALLOW, 1U);
	ssid_q(0U, 1U, 3U, 2U);
	expect_ssid(1U, 0U, 0U);
	ssid_q(0U, 2U, 3U, 3U);
	expect_ssid(2U, 0U, 0U);
	ssid_q(1U, 0U, 2U, 4U);
	expect_ssid(0U, ZMESH_HOST_ACL_ALLOW, 1U);
	ssid_q(1U, 1U, 2U, 5U);
	expect_ssid(1U, 0U, 0U);
	/* IoT is 2.4G only: index 2 on 5G is not ours -> header only */
	ssid_q(1U, 2U, 3U, 6U);
	assert(g_cap.len == 3U + 6U);
	ssid_q(0U, 3U, 4U, 7U);
	assert(g_cap.len == 3U + 6U);
	ssid_q(0U, 0U, 0U, 8U);
	assert(g_cap.len == 3U + 6U);
	/* ACL policy is off while the list is empty */
	setup(0U);
	ssid_q(0U, 0U, 1U, 9U);
	expect_ssid(0U, 0U, 1U);
	printf("[PASS] msgtype 1: per-band SSID index incl. Guest/IoT, unknown index -> header only\n");
}

static unsigned int acl_q(uint8_t band, uint32_t limit, uint8_t bssn, uint16_t mid)
{
	uint8_t sub[18] = { 0x1B, 0x00, 0x04, 0, 0, 0, 0,
			    0x1C, 0x00, 0x04, 0, 0, 0, 2,
			    0x1D, 0x00, 0x01, bssn };
	uint8_t q[64];
	size_t n, p = 0U;
	unsigned int entries = 0U, ntlv;

	sub[3] = (uint8_t)(limit >> 24); sub[4] = (uint8_t)(limit >> 16);
	sub[5] = (uint8_t)(limit >> 8);  sub[6] = (uint8_t)limit;
	n = mk_query(q, band, 2U, sub, sizeof(sub));
	g_cap.sends = 0U;
	assert(feed(AGENT, q, n, mid) == 0);
	ntlv = check_reply(band, 2U, mid);
	while (p < g_cap.len) {
		uint16_t l = (uint16_t)((g_cap.buf[p + 1] << 8) | g_cap.buf[p + 2]);
		const uint8_t *v = g_cap.buf + p + 3U;
		size_t s = 6U;

		assert(l - 6U <= 0x3CAU + 33U);
		while (s < l) {
			assert(v[s] == 0x14 && v[s + 1] == 0 && v[s + 2] == 1 && v[s + 3] == 0);
			assert(v[s + 4] == 0x15 && v[s + 5] == 0 && v[s + 6] == 17);
			assert(v[s + 24] == 0x16 && v[s + 25] == 0 && v[s + 26] == 6);
			assert(v[s + 27] == 0x02 && v[s + 28] == 0x10);
			s += 33U;
			entries++;
		}
		assert(s == l);
		p += 3U + l;
	}
	(void)ntlv;
	return entries;
}

/* acl_q() with stderr captured: want in the log, or no log line (NULL) */
static unsigned int acl_q_log(uint8_t band, uint32_t limit, uint8_t bssn, uint16_t mid,
			      const char *want)
{
	char log[512];
	FILE *tmp = tmpfile();
	int saved = dup(STDERR_FILENO);
	unsigned int n;
	size_t r;

	assert(tmp && saved >= 0);
	(void)fflush(stderr);
	assert(dup2(fileno(tmp), STDERR_FILENO) >= 0);
	n = acl_q(band, limit, bssn, mid);
	(void)fflush(stderr);
	assert(dup2(saved, STDERR_FILENO) >= 0);
	(void)close(saved);
	rewind(tmp);
	r = fread(log, 1U, sizeof(log) - 1U, tmp);
	log[r] = '\0';
	(void)fclose(tmp);
	if (want)
		assert(strstr(log, want) != NULL);
	else
		assert(r == 0U);
	return n;
}

static void test_acl(void)
{
	setup(10U);
	assert(acl_q(0U, 64U, 3U, 0x40U) == 10U);
	assert(acl_q(1U, 64U, 2U, 0x41U) == 10U);
	/*
	 * The stock limit of 64 is for both bands together: 32 fit on each,
	 * the 33rd is left out on each band and logged, one line per band.
	 */
	setup(32U);
	assert(acl_q_log(0U, 64U, 3U, 0x42U, NULL) == 32U);
	assert(acl_q_log(1U, 64U, 2U, 0x43U, NULL) == 32U);
	setup(33U);
	assert(acl_q_log(0U, 64U, 3U, 0x44U, "band 0: 32 of 33 entries sent") == 32U);
	assert(acl_q_log(1U, 64U, 2U, 0x45U, "band 1: 32 of 33 entries sent") == 32U);
	/* ... at most once a minute per band */
	assert(acl_q_log(1U, 64U, 2U, 0x46U, NULL) == 32U);
	g_host.now_ms += 60000U;
	assert(acl_q_log(1U, 64U, 2U, 0x47U, "band 1: 32 of 33") == 32U);
	/* a larger limit does not raise the cap, a smaller one lowers it */
	setup(200U);
	assert(acl_q(0U, 1000U, 3U, 0x48U) == 32U);
	assert(acl_q(0U, 40U, 3U, 0x49U) == 20U);
	/* host already truncated at ZMESH_HOST_ACL_MAX */
	setup(300U);
	assert(g_fh.acl_cnt == ZMESH_HOST_ACL_MAX && g_fh.acl_cfg_cnt == 300U);
	/* ACL off: empty list clears the agent ACL */
	setup(0U);
	assert(acl_q(0U, 64U, 3U, 0x44U) == 0U);
	assert(g_cap.len == 3U + 6U);
	/* agent reports no BSS: nothing to attach entries to */
	setup(5U);
	assert(acl_q(0U, 64U, 0U, 0x45U) == 0U);
	/* limit 0 */
	setup(5U);
	assert(acl_q(0U, 0U, 3U, 0x46U) == 0U);
	printf("[PASS] msgtype 2: stock ACL layout, 32 per band, dropped entries logged\n");
}

static void expect_silent(const uint8_t *src, const uint8_t *t, size_t n)
{
	g_cap.sends = 0U;
	assert(feed(src, t, n, 7U) == 0);
	assert(g_cap.sends == 0U);
}

static void test_reject(void)
{
	uint8_t q[128], s1[8] = { 0x0B, 0x00, 0x01, 0, 0x1D, 0x00, 0x01, 3 };
	size_t n, cut;

	setup(5U);
	/* version 02 ZTE TLV (topology/autoconfig traffic) */
	n = mk_query(q, 0U, 0U, NULL, 0U);
	q[6] = 0x02;
	expect_silent(AGENT, q, n);
	/* band 2 (60G) and msgtype 3 */
	n = mk_query(q, 2U, 0U, NULL, 0U);
	expect_silent(AGENT, q, n);
	n = mk_query(q, 0U, 3U, NULL, 0U);
	expect_silent(AGENT, q, n);
	/* 0x0B of length 2, 0x1D of length 0 */
	{
		uint8_t bad1[9] = { 0x0B, 0x00, 0x02, 0, 0, 0x1D, 0x00, 0x01, 3 };
		uint8_t bad2[7] = { 0x0B, 0x00, 0x01, 0, 0x1D, 0x00, 0x00 };
		uint8_t bad3[7] = { 0x1B, 0x00, 0x02, 0, 64, 0, 0 };

		n = mk_query(q, 0U, 1U, bad1, sizeof(bad1));
		expect_silent(AGENT, q, n);
		n = mk_query(q, 0U, 1U, bad2, sizeof(bad2));
		expect_silent(AGENT, q, n);
		n = mk_query(q, 0U, 2U, bad3, 5U);
		expect_silent(AGENT, q, n);
	}
	/* sub-TLV running past the vendor TLV */
	n = mk_query(q, 0U, 1U, s1, sizeof(s1));
	q[3 + 6 + 2] = 0x09;
	expect_silent(AGENT, q, n);
	/* every prefix of a valid query, outer length kept (TLV overruns CMDU) */
	n = mk_query(q, 0U, 1U, s1, sizeof(s1));
	for (cut = 0U; cut < n - 3U; ++cut)
		expect_silent(AGENT, q, cut);
	/* every prefix with the vendor TLV length fixed up to the cut */
	for (cut = 4U; cut < 6U + sizeof(s1); ++cut) {
		uint8_t t[64];
		size_t m = mk_query(t, 0U, 1U, s1, sizeof(s1));

		(void)m;
		t[1] = (uint8_t)(cut >> 8);
		t[2] = (uint8_t)cut;
		g_cap.sends = 0U;
		assert(feed(AGENT, t, 3U + cut, 7U) == 0);
		/* only complete sub-TLV boundaries may answer */
		if (g_cap.sends)
			assert(cut == 6U || cut == 10U || cut == 14U);
	}
	/* unknown sender, unbound node, agent role, no fronthaul, send failure */
	n = mk_query(q, 0U, 0U, NULL, 0U);
	expect_silent(STRANGER, q, n);
	g_cap.unbound = true;
	expect_silent(AGENT, q, n);
	g_cap.unbound = false;
	g_cap.denied = true;
	expect_silent(AGENT, q, n);
	g_cap.denied = false;
	g_host.is_controller = false;
	expect_silent(AGENT, q, n);
	g_host.is_controller = true;
	g_host.fronthaul = NULL;
	expect_silent(AGENT, q, n);
	g_host.fronthaul = &g_fh;
	g_cap.send_rc = -5;
	g_cap.sends = 0U;
	assert(feed(AGENT, q, n, 9U) == 0);
	assert(g_cap.sends == 1U);
	g_cap.send_rc = 0;
	/* two queries in one CMDU: one reply (first) only */
	{
		uint8_t two[64];
		size_t a = mk_query(two, 0U, 0U, NULL, 0U) - 3U;
		size_t b = mk_query(two + a, 1U, 0U, NULL, 0U);

		g_cap.sends = 0U;
		assert(feed(AGENT, two, a + b, 11U) == 0);
		assert(g_cap.sends == 1U && g_cap.buf[7] == 0U);
	}
	/* non-vendor CMDU type */
	g_cap.sends = 0U;
	assert(g_ops->on_rx_cmdu(&g_host, AGENT, 0x0007U, 1U, 0x80U, q, n) == 0);
	assert(g_cap.sends == 0U);
	printf("[PASS] malformed / foreign / unauthorised queries get no reply\n");
}

static void test_random(void)
{
	unsigned int i, seed = 0x5eedU;

	setup(70U);
	for (i = 0U; i < 20000U; ++i) {
		uint8_t q[96];
		size_t n, k;

		seed = seed * 1103515245U + 12345U;
		n = mk_query(q, (uint8_t)((seed >> 8) & 1U), (uint8_t)((seed >> 12) % 3U), NULL, 0U);
		n = 3U + (seed >> 16) % 80U;
		for (k = 9U; k < n && k < sizeof(q); ++k) {
			seed = seed * 1103515245U + 12345U;
			q[k] = (uint8_t)(seed >> 16);
		}
		if ((seed & 3U) == 0U) {
			q[1] = (uint8_t)((n - 3U) >> 8);
			q[2] = (uint8_t)(n - 3U);
		}
		g_cap.sends = 0U;
		(void)feed(AGENT, q, n, (uint16_t)i);
		assert(g_cap.sends <= 1U);
	}
	printf("[PASS] 20000 random queries: no crash, at most one reply each\n");
}

int main(void)
{
	const struct zmesh_mod_desc *d = zmesh_mod_zte_oem_desc();

	assert(d && d->proto_ops && d->proto_ops->on_rx_cmdu);
	g_ops = d->proto_ops;
	test_abi();
	test_band();
	test_ssid();
	test_acl();
	test_reject();
	test_random();
	printf("ALL ZTE ACD TESTS PASSED\n");
	return 0;
}
