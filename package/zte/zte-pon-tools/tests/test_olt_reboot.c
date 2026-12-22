/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Host test of the OMCI Reboot handling (needs the linux/zte_pon.h of the
 * target kernel in the include path):
 *   cc -std=gnu11 -D_GNU_SOURCE -Wall -Wextra -Werror test_olt_reboot.c \
 *      ../src/uci_cfg.c ../src/omci_mib.c ../src/omci_flow.c -lm
 */
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/zte_pond.h"

void zte_pond_log_event(struct zte_pond_ctx *ctx, const char *type,
			const char *fmt, ...)
{
	(void)ctx;
	(void)type;
	(void)fmt;
}

void zte_pond_log_event_prio(struct zte_pond_ctx *ctx, int prio,
			     const char *type, const char *fmt, ...)
{
	(void)ctx;
	(void)prio;
	(void)type;
	(void)fmt;
}

static size_t send_reboot(struct zte_pond_ctx *ctx, uint8_t dev, uint16_t me,
			  uint16_t inst, uint8_t *tx, size_t cap)
{
	uint8_t rx[48] = { 0 };
	size_t n = 0;

	rx[1] = 0x13;
	rx[2] = 0x40U | 25U;
	rx[3] = dev;
	rx[4] = (uint8_t)(me >> 8);
	rx[5] = (uint8_t)me;
	rx[6] = (uint8_t)(inst >> 8);
	rx[7] = (uint8_t)inst;
	if (dev == 0x0aU)
		rx[43] = 0x28;
	assert(zte_omci_handle_pdu(ctx, rx, dev == 0x0aU ? 48U : 14U,
				   tx, cap, &n) == 0);
	return n;
}

int main(void)
{
	struct zte_olt_reboot_guard g = { 0 };
	struct zte_pond_ctx *ctx = calloc(1, sizeof(*ctx));
	uint8_t tx[ZTE_PON_OMCI_MAX_PDU + 16];
	uint64_t t = 5000U, due;

	assert(ctx);
	ctx->pon_fd = -1;
	zte_omci_mib_reset(ctx);

	/* Baseline and extended: answered with success, link action pending */
	for (int i = 0; i < 2; i++) {
		uint8_t dev = i ? 0x0bU : 0x0aU;
		size_t n;

		ctx->olt_reboot_due_ms = 0;
		n = send_reboot(ctx, dev, 256U, 0U, tx, sizeof(tx));
		assert(n > 8U && tx[2] == (0x20U | 25U) && tx[3] == dev);
		assert(tx[dev == 0x0aU ? 8 : 10] == 0U);
		assert(ctx->olt_reboot_due_ms > zte_mono_ms());
	}
	/* A repeated request does not push the time out */
	due = ctx->olt_reboot_due_ms;
	(void)send_reboot(ctx, 0x0aU, 256U, 0U, tx, sizeof(tx));
	assert(ctx->olt_reboot_due_ms == due);
	/* Not the ONU-G: no link action */
	ctx->olt_reboot_due_ms = 0;
	(void)send_reboot(ctx, 0x0aU, 7U, 0U, tx, sizeof(tx));
	(void)send_reboot(ctx, 0x0aU, 256U, 1U, tx, sizeof(tx));
	assert(ctx->olt_reboot_due_ms == 0U);

	/* Three per window, then refused until the window is over */
	for (unsigned int i = 0; i < ZTE_OLT_REBOOT_MAX; i++)
		assert(zte_olt_reboot_allowed(&g, t + i * 1000U));
	assert(!zte_olt_reboot_allowed(&g, t + 4000U));
	assert(!zte_olt_reboot_allowed(&g, t + ZTE_OLT_REBOOT_WINDOW_MS - 1U));
	assert(zte_olt_reboot_allowed(&g, t + ZTE_OLT_REBOOT_WINDOW_MS));
	assert(g.count == 1U);

	free(ctx);
	puts("olt reboot: ok");
	return 0;
}
