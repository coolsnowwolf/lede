/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Host test of loid_auth.c (no I/O there):
 *   cc -std=gnu11 -Wall -Wextra -Werror -I../src test_loid_auth.c ../src/loid_auth.c
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "zte_fttrd.h"

static void get_ok(uint8_t c[32], uint16_t mask, const char *val, unsigned int n)
{
	memset(c, 0, 32);
	c[1] = (uint8_t)(mask >> 8);
	c[2] = (uint8_t)mask;
	memcpy(&c[3], val, n);
}

static void test_parse_get(void)
{
	uint8_t c[32], out[FTTR_LOID_LEN];
	const uint16_t m = 0x4000U;

	/* Clean reply */
	get_ok(c, m, "subGateway\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 24);
	assert(fttr_loid_parse_get(c, m, out, 24) == 1);
	assert(!memcmp(out, "subGateway", 11));

	/* Stale padding and masks filled in with result 0: value still taken */
	get_ok(c, m, "subGateway\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 24);
	c[27] = 0xaaU;
	c[28] = 0x40U;
	c[31] = 0x01U;
	assert(fttr_loid_parse_get(c, m, out, 24) == 1);
	assert(!memcmp(out, "subGateway", 11));

	/* 12 byte password, rest of the frame not zero */
	get_ok(c, 0x2000U, "0000000000  ", 12);
	memset(&c[15], 0x55, 17);
	assert(fttr_loid_parse_get(c, 0x2000U, out, 12) == 1);
	assert(!memcmp(out, "0000000000  ", 12));

	/* Wrong mask echoed: no evidence */
	get_ok(c, 0x2000U, "x", 1);
	assert(fttr_loid_parse_get(c, m, out, 24) == -1);

	/* Not supported / unknown ME / unknown instance, with or without junk */
	for (uint8_t r = 2U; r <= 5U; r++) {
		if (r == 3U)
			continue;
		memset(c, 0, sizeof(c));
		c[0] = r;
		assert(fttr_loid_parse_get(c, m, out, 24) == 0);
		c[1] = 0x40U;
		c[20] = 0x11U;
		assert(fttr_loid_parse_get(c, m, out, 24) == 0);
	}
	/* Result 3 (parameter error) is no evidence */
	memset(c, 0, sizeof(c));
	c[0] = 3U;
	assert(fttr_loid_parse_get(c, m, out, 24) == -1);

	/* Result 9: unsupported attribute vs failed one */
	memset(c, 0, sizeof(c));
	c[0] = 9U;
	c[28] = 0x40U;
	assert(fttr_loid_parse_get(c, m, out, 24) == 0);
	c[28] = 0x60U;		/* other bits too */
	c[5] = 0x7fU;		/* junk */
	assert(fttr_loid_parse_get(c, m, out, 24) == 0);
	c[30] = 0x40U;		/* also in the execution mask: failed */
	assert(fttr_loid_parse_get(c, m, out, 24) == -1);
	memset(c, 0, sizeof(c));
	c[0] = 9U;
	c[30] = 0x40U;
	assert(fttr_loid_parse_get(c, m, out, 24) == -1);
	memset(c, 0, sizeof(c));
	c[0] = 9U;
	assert(fttr_loid_parse_get(c, m, out, 24) == -1);

	/* Bounds */
	assert(fttr_loid_parse_get(c, m, out, 0) == -1);
	assert(fttr_loid_parse_get(c, m, out, 26) == -1);
	assert(fttr_loid_parse_get(c, 0, out, 24) == -1);
}

static void test_loid_check(void)
{
	uint8_t raw[FTTR_LOID_LEN], norm[FTTR_LOID_LEN], want[FTTR_LOID_LEN] = { 0 };
	char out[FTTR_LOID_LEN + 1];

	memcpy(want, "subGateway", 10);

	memset(raw, 0, sizeof(raw));
	memcpy(raw, "subGateway", 10);
	assert(fttr_loid_check(raw, norm, out));
	assert(!memcmp(norm, want, sizeof(want)) && !strcmp(out, "subGateway"));

	/* Space padded */
	memset(raw, ' ', sizeof(raw));
	memcpy(raw, "subGateway", 10);
	assert(fttr_loid_check(raw, norm, out));
	assert(!memcmp(norm, want, sizeof(want)) && !strcmp(out, "subGateway"));

	/* Stale bytes after the NUL */
	memset(raw, 0xa5, sizeof(raw));
	memcpy(raw, "subGateway", 11);
	assert(fttr_loid_check(raw, norm, out));
	assert(!memcmp(norm, want, sizeof(want)));

	/* In place */
	memset(raw, ' ', sizeof(raw));
	memcpy(raw, "subGateway", 10);
	assert(fttr_loid_check(raw, raw, out));
	assert(!memcmp(raw, want, sizeof(want)));

	/* Full 24 characters */
	memcpy(raw, "ABCDEFGHIJKLMNOPQRSTUVWX", 24);
	assert(fttr_loid_check(raw, norm, out) && strlen(out) == 24);

	/* Empty, all spaces, all 0xff, control character inside */
	memset(raw, 0, sizeof(raw));
	assert(!fttr_loid_check(raw, norm, out));
	memset(raw, ' ', sizeof(raw));
	assert(!fttr_loid_check(raw, norm, out));
	memset(raw, 0xff, sizeof(raw));
	assert(!fttr_loid_check(raw, norm, out));
	memset(raw, 0, sizeof(raw));
	memcpy(raw, "sub\x01Gateway", 11);
	assert(!fttr_loid_check(raw, norm, out));
	assert(!strcmp(out, "sub"));
}

static void test_parse_set(void)
{
	uint8_t c[32];

	memset(c, 0, sizeof(c));
	assert(fttr_loid_parse_set(c));
	/* Result 0 with stale bytes in the masks and the padding */
	memset(&c[1], 0x55, sizeof(c) - 1U);
	assert(fttr_loid_parse_set(c));
	for (unsigned int r = 1; r < 256U; r++) {
		c[0] = (uint8_t)r;
		assert(!fttr_loid_parse_set(c));
	}
}

static void test_cfg_and_decide(void)
{
	struct fttr_cfg cfg;
	struct fttr_loid_opts o;
	uint8_t raw[FTTR_LOID_LEN], loid[FTTR_LOID_LEN], pw[FTTR_LOID_PW_LEN];
	char out[FTTR_LOID_LEN + 1];
	bool ok;

	memset(&o, 0, sizeof(o));
	memset(&cfg, 0, sizeof(cfg));
	assert(!fttr_loid_parse_cfg(&cfg, &o) && cfg.loid_mode == FTTR_LOID_LEGACY);

	/* ct_fttr, loid_pw: a space padded slave passes */
	o.auth = "loid_pw";
	assert(!fttr_loid_parse_cfg(&cfg, &o));
	memset(raw, ' ', sizeof(raw));
	memcpy(raw, "subGateway", 10);
	ok = fttr_loid_check(raw, loid, out);
	memset(pw, ' ', sizeof(pw));
	memcpy(pw, "0000000000", 10);
	(void)fttr_loid_field_norm(pw, FTTR_LOID_PW_LEN, pw);
	assert(fttr_loid_decide(&cfg, loid, ok, fttr_loid_pw_equal(pw, cfg.loid_pw), false) == 1U);

	/* Right password, NUL then stale bytes: the stale bytes are dropped */
	memset(pw, 0x33, sizeof(pw));
	memcpy(pw, "0000000000", 11);
	(void)fttr_loid_field_norm(pw, FTTR_LOID_PW_LEN, pw);
	assert(fttr_loid_decide(&cfg, loid, ok, fttr_loid_pw_equal(pw, cfg.loid_pw), false) == 1U);

	/* Wrong password, NUL then stale bytes */
	memset(pw, 0x33, sizeof(pw));
	memcpy(pw, "000000000", 10);
	(void)fttr_loid_field_norm(pw, FTTR_LOID_PW_LEN, pw);
	assert(fttr_loid_decide(&cfg, loid, ok, fttr_loid_pw_equal(pw, cfg.loid_pw), false) == 3U);

	/* Wrong LOID */
	memset(raw, 0, sizeof(raw));
	memcpy(raw, "subGatewayX", 11);
	ok = fttr_loid_check(raw, loid, out);
	assert(fttr_loid_decide(&cfg, loid, ok, true, false) == 2U);

	/* Custom LOID with trailing spaces in uci matches a NUL padded one */
	o.profile = "custom";
	o.loid = "LOID123  ";
	o.password = "pw ";
	o.dup_check = "1";
	assert(!fttr_loid_parse_cfg(&cfg, &o));
	assert(cfg.loid_pw_set && cfg.loid_dup_check);
	memset(raw, 0, sizeof(raw));
	memcpy(raw, "LOID123", 7);
	ok = fttr_loid_check(raw, loid, out);
	memset(pw, 0, sizeof(pw));
	memcpy(pw, "pw", 2);
	assert(fttr_loid_decide(&cfg, loid, ok, fttr_loid_pw_equal(pw, cfg.loid_pw), false) == 1U);
	assert(fttr_loid_decide(&cfg, loid, ok, true, true) == 4U);

	/* A LOID of spaces only is empty */
	o.loid = "   ";
	assert(fttr_loid_parse_cfg(&cfg, &o) && cfg.loid_invalid);
	assert(fttr_loid_decide(&cfg, loid, ok, true, false) == 0U);

	/* Checking a password needs one; checking the LOID alone does not */
	o.loid = "LOID123";
	o.password = NULL;
	assert(fttr_loid_parse_cfg(&cfg, &o) && cfg.loid_invalid);
	o.password = "  ";
	assert(fttr_loid_parse_cfg(&cfg, &o) && cfg.loid_invalid);
	assert(fttr_loid_decide(&cfg, loid, ok, true, false) == 0U);
	o.auth = "loid";
	assert(!fttr_loid_parse_cfg(&cfg, &o) && !cfg.loid_invalid);

	/* A stored password that is too long matters in loid_pw mode only */
	o.password = "0123456789abcdef";
	assert(!fttr_loid_parse_cfg(&cfg, &o) && !cfg.loid_pw_set);
	o.auth = "loid_pw";
	assert(fttr_loid_parse_cfg(&cfg, &o) && cfg.loid_invalid);

	/* accept_any takes anything, an empty LOID setting included */
	o.auth = "accept_any";
	o.loid = "";
	assert(!fttr_loid_parse_cfg(&cfg, &o));
	memset(raw, 0xff, sizeof(raw));
	ok = fttr_loid_check(raw, loid, out);
	assert(!ok && fttr_loid_decide(&cfg, loid, ok, false, false) == 1U);

	/* Unknown mode never opens up */
	o.auth = "bogus";
	assert(fttr_loid_parse_cfg(&cfg, &o) && cfg.loid_invalid &&
	       cfg.loid_mode == FTTR_LOID_ONLY);
}

/* One slave admitted (0), others refused; which ones retry once it is gone */
static void test_loid_released(void)
{
	static struct fttr_ctx ctx;

	ctx.cfg.loid_mode = FTTR_LOID_ONLY;
	ctx.cfg.loid_retry_sec = 30U;
	for (int i = 0; i < 6; i++) {
		struct fttr_onu *o = &ctx.onus[i];

		o->present = true;
		o->online = true;
		o->auth_loid_ok = true;
		memcpy(o->auth_loid, "LOID123", 7);
		o->auth_state = i ? FTTR_AUTH_REJECTED : FTTR_AUTH_OK;
		o->auth_status = i ? 4U : 1U;
		o->auth_backoff = 480U;
		o->auth_retry_mono = 1000 + i;
	}
	ctx.onus[2].auth_status = 3U;		/* password wrong */
	ctx.onus[3].online = false;
	ctx.onus[4].auth_loid[0] = 'X';		/* another LOID */

	/* A refused slave going away frees nothing */
	fttr_loid_released(&ctx, &ctx.onus[5]);
	for (int i = 0; i < 6; i++)
		assert(ctx.onus[i].auth_retry_mono == 1000 + i);

	/* Nor does one whose LOID is not known (still ranging) */
	ctx.onus[0].auth_loid_ok = false;
	fttr_loid_released(&ctx, &ctx.onus[0]);
	assert(ctx.onus[1].auth_retry_mono == 1001);
	ctx.onus[0].auth_loid_ok = true;

	fttr_loid_released(&ctx, &ctx.onus[0]);
	for (int i = 0; i < 6; i++) {
		const bool retry = i == 1 || i == 5;

		assert(ctx.onus[i].auth_retry_mono == (retry ? 0 : 1000 + i));
		assert(ctx.onus[i].auth_backoff == (retry ? 30U : 480U));
	}
}

int main(void)
{
	test_parse_get();
	test_parse_set();
	test_loid_check();
	test_cfg_and_decide();
	test_loid_released();
	printf("test_loid_auth: all passed\n");
	return 0;
}
