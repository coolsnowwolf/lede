/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Host test: when the management VLAN an OLT provisions is accepted, and what
 * the ZWRT marker ME says about it. Built by run_tests.sh.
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

/* Baseline request; returns the result byte, the reply is left in tx */
static uint8_t request(struct zte_pond_ctx *ctx, uint8_t action, uint16_t me,
		       uint16_t inst, const uint8_t *c, size_t len, uint8_t *tx)
{
	uint8_t rx[48] = { 0 };
	size_t n = 0;

	rx[1] = 0x21;
	rx[2] = 0x40U | action;
	rx[3] = 0x0aU;
	rx[4] = (uint8_t)(me >> 8);
	rx[5] = (uint8_t)me;
	rx[6] = (uint8_t)(inst >> 8);
	rx[7] = (uint8_t)inst;
	memcpy(&rx[8], c, len);
	rx[43] = 0x28;
	memset(tx, 0, ZTE_PON_OMCI_MAX_PDU);
	assert(zte_omci_handle_pdu(ctx, rx, sizeof(rx), tx,
				   ZTE_PON_OMCI_MAX_PDU, &n) == 0 && n >= 40U);
	return tx[8];
}

int main(void)
{
	static const struct {
		uint8_t mode;
		bool zwrt, slave, up, trusted, wanted;
	} t[] = {
		{ ZTE_MGMT_VLAN_AUTO, true, true, true, true, true },
		{ ZTE_MGMT_VLAN_AUTO, true, false, false, false, false },
		{ ZTE_MGMT_VLAN_AUTO, false, true, false, false, false },
		{ ZTE_MGMT_VLAN_OFF, true, true, false, false, false },
		{ ZTE_MGMT_VLAN_ANY, true, true, true, true, true },
		{ ZTE_MGMT_VLAN_ANY, true, false, true, false, true },
		{ ZTE_MGMT_VLAN_ANY, false, true, true, false, false },
	};
	static const uint8_t marker[] = { 0xe0, 0x00 };
	static const uint8_t dhcp[] = { 0x80, 0x00, 0x0b };
	uint8_t port[32] = { 0x00, 0x01, 0x30, 0x04, 0x00, 0x00 };
	uint8_t vlan[32] = { 0x0f, 0xa0 };	/* VID 4000 */
	struct zte_pond_ctx *ctx = calloc(1, sizeof(*ctx));
	uint8_t tx[ZTE_PON_OMCI_MAX_PDU + 16];
	struct zte_mgmt_state st;
	uint16_t iphost = 0;

	assert(ctx);
	ctx->pon_fd = -1;
	ctx->cfg.enabled = true;
	ctx->cfg.pon_mode = ZTE_PON_MODE_GPON;
	ctx->channel_available = true;
	zte_omci_mib_reset(ctx);
	for (size_t i = 0; i < ctx->mib_count; i++)
		if (ctx->mibs[i].used && ctx->mibs[i].class_id == 134U) {
			iphost = ctx->mibs[i].entity_id;
			break;
		}
	assert(zte_omci_find_me_const(ctx, 134U, iphost));
	port[4] = (uint8_t)(iphost >> 8);
	port[5] = (uint8_t)iphost;
	vlan[24] = 0x10U;
	vlan[25] = 1U;

	/* As zte-fttrd provisions it */
	assert(request(ctx, 4U, 47U, 0x4101U, port, sizeof(port), tx) == 0U);
	assert(request(ctx, 4U, 84U, 0x4101U, vlan, sizeof(vlan), tx) == 0U);
	assert(request(ctx, 8U, 134U, iphost, dhcp, sizeof(dhcp), tx) == 0U);

	for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		ctx->cfg.mgmt_vlan = t[i].mode;
		ctx->cfg.fttr_slave = t[i].slave;
		ctx->olt_is_zwrt_fttr = t[i].zwrt;

		zte_omci_resolve_mgmt(ctx, &st);
		assert(st.mode == (t[i].up ? ZTE_MGMT_DHCP : ZTE_MGMT_NONE));
		assert(!t[i].up || st.vid == 4000U);
		assert(st.trusted == t[i].trusted);

		/* Only a ZWRT master gets the marker */
		if (request(ctx, 9U, 65450U, 0U, marker, sizeof(marker), tx)) {
			assert(!t[i].zwrt);
			continue;
		}
		assert(t[i].zwrt && !memcmp(&tx[11], "ZWRT", 4));
		assert(tx[16] == (t[i].wanted ? 1U : 0U));
	}

	free(ctx);
	puts("mgmt vlan: ok");
	return 0;
}
