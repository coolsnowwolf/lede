/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Host test of "zte-ponctl omci-dump --redact" (needs the linux/zte_pon.h of
 * the target kernel in the include path):
 *   cc -std=gnu11 -D_GNU_SOURCE -Wall -Wextra -Werror test_omci_redact.c \
 *      ../src/uci_cfg.c ../src/pon_peers.c -lm
 */
#include <assert.h>

#define main ponctl_main
#include "../src/ponctl.c"
#undef main

#define PW	"Secret123456"

static struct zte_pon_omci_cap_entry e;
static char out[2U * 64U + sizeof(PDU_REDACTED)];

static void frame(uint8_t mt, uint8_t dev, uint16_t me)
{
	memset(&e, 0, sizeof(e));
	e.len = 48U;
	memset(&e.pdu[40], 0xeeU, 8U);	/* trailer and MIC */
	e.pdu[2] = mt;
	e.pdu[3] = dev;
	e.pdu[4] = (uint8_t)(me >> 8);
	e.pdu[5] = (uint8_t)me;
}

static void be16(unsigned int at, uint16_t v)
{
	e.pdu[at] = (uint8_t)(v >> 8);
	e.pdu[at + 1U] = (uint8_t)v;
}

/* kept: bytes still shown; the rest of the frame is gone, the MIC included */
static void expect(size_t kept)
{
	pdu_hex(&e, 64U, true, out);
	assert(strlen(out) == 2U * kept + strlen(PDU_REDACTED));
	assert(!strcmp(&out[2U * kept], PDU_REDACTED));
	pdu_hex(&e, 24U, true, out);
	if (kept < 24U)
		assert(!strcmp(&out[2U * kept], PDU_REDACTED));
	/* Without the option nothing is hidden */
	pdu_hex(&e, 64U, false, out);
	assert(strlen(out) == 2U * e.len && !strchr(out, '*'));
}

static void expect_all(void)
{
	pdu_hex(&e, 64U, true, out);
	assert(strlen(out) == 2U * e.len && !strchr(out, '*'));
}

static void test_get(void)
{
	static const struct {
		uint16_t me, loid, pw;
	} t[] = {
		{ 256U, 0x0040U, 0x0020U },
		{ 65529U, 0x4000U, 0x2000U },
		{ 65530U, 0x4000U, 0x2000U },
	};

	for (unsigned int i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		frame(0x29U, 0x0aU, t[i].me);
		be16(9U, t[i].pw);
		memcpy(&e.pdu[11], PW, 12U);
		expect(11U);
		/* The LOID is no secret, nor is the request */
		be16(9U, t[i].loid);
		expect_all();
		frame(0x49U, 0x0aU, t[i].me);
		be16(8U, t[i].pw);
		expect_all();
		/* Extended message set, both attributes at once */
		frame(0x29U, 0x0bU, t[i].me);
		be16(11U, (uint16_t)(t[i].loid | t[i].pw));
		memcpy(&e.pdu[41], PW, 12U);
		e.len = 60U;
		expect(17U);
	}
	/* The same mask in another ME means something else */
	frame(0x29U, 0x0aU, 257U);
	be16(9U, 0x2020U);
	expect_all();
}

static void test_set_avc(void)
{
	frame(0x48U, 0x0aU, 65529U);
	be16(8U, 0x2000U);
	memcpy(&e.pdu[10], PW, 12U);
	expect(10U);
	frame(0x48U, 0x0aU, 65530U);
	be16(8U, 0x1000U);	/* authentication status */
	expect_all();
	frame(0x11U, 0x0aU, 256U);
	be16(8U, 0x0020U);
	expect(10U);
}

static void test_upload(void)
{
	frame(0x2eU, 0x0aU, 2U);
	be16(8U, 256U);
	be16(12U, 0x0038U);
	memcpy(&e.pdu[14], PW, 12U);
	expect(14U);
	be16(12U, 0x0040U);
	expect_all();
	be16(8U, 0U);		/* end of the MIB */
	be16(12U, 0U);
	expect_all();

	/* Extended: the second record is the one */
	frame(0x2eU, 0x0bU, 2U);
	be16(10U, 4U);
	be16(12U, 257U);
	be16(16U, 0x2000U);
	be16(22U, 12U);
	be16(24U, 65530U);
	be16(28U, 0x2000U);
	memcpy(&e.pdu[30], PW, 12U);
	expect(30U);
	/* A length that runs out of the frame */
	be16(10U, 0xffffU);
	expect_all();
}

static void test_oam(void)
{
	static const uint8_t head[] = {
		0x01U, 0x80U, 0xc2U, 0, 0, 0x02U, 0, 0, 0, 0, 0, 0,
		0x88U, 0x09U, 0x03U, 0, 0x50U, 0xfeU, 0x11U, 0x11U, 0x11U,
		0x05U, 0x02U, 0, 37U, 0x01U
	};

	memset(&e, 0, sizeof(e));
	e.len = 62U;
	memcpy(e.pdu, head, sizeof(head));
	memcpy(&e.pdu[50], PW, 12U);
	pdu_hex(&e, 64U, true, out);
	assert(!strcmp(&out[100], PDU_REDACTED));
	e.pdu[25] = 0x02U;	/* a refusal has neither */
	expect_all();
}

int main(void)
{
	test_get();
	test_set_avc();
	test_upload();
	test_oam();
	/* Runts, and a frame longer than what was captured */
	for (unsigned int i = 0; i < 64U; i++) {
		frame(0x29U, 0x0aU, 65530U);
		be16(9U, 0x2000U);
		e.len = (uint16_t)i;
		pdu_hex(&e, 64U, true, out);
	}
	e.len = 1980U;
	pdu_hex(&e, 64U, true, out);
	assert(strlen(out) == 22U + strlen(PDU_REDACTED));
	printf("test_omci_redact: all passed\n");
	return 0;
}
