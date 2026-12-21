/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmeshd_ir_builtins.c — Compile-time pruned builtin module registration.
 * Only modules enabled via ZMESH_BUILTIN_MOD_* are compiled and linked.
 */
#include "zmeshd_ir.h"

void zmeshd_ir_register_builtins(struct zmeshd_ir_ctx *ctx)
{
	if (!ctx)
		return;

#ifdef ZMESH_BUILTIN_MOD_EASYMESH
	(void)zmeshd_ir_register_builtin(ctx, zmesh_mod_easymesh_desc());
#endif
#ifdef ZMESH_BUILTIN_MOD_TPLINK_TPDS
	(void)zmeshd_ir_register_builtin(ctx, zmesh_mod_tplink_tpds_desc());
#endif
#ifdef ZMESH_BUILTIN_MOD_ZTE_OEM
	(void)zmeshd_ir_register_builtin(ctx, zmesh_mod_zte_oem_desc());
#endif
#ifdef ZMESH_BUILTIN_MOD_ZML2
	(void)zmeshd_ir_register_builtin(ctx, zmesh_mod_zml2_desc());
#endif
#ifdef ZMESH_BUILTIN_MOD_ZMESH_EXT
	(void)zmeshd_ir_register_builtin(ctx, zmesh_mod_zmesh_ext_desc());
#endif
#ifdef ZMESH_BUILTIN_MOD_OWRT_UBUS
	(void)zmeshd_ir_register_builtin(ctx, zmesh_mod_owrt_ubus_desc());
#endif
#ifdef ZMESH_BUILTIN_MOD_AIMESH
	(void)zmeshd_ir_register_builtin(ctx, zmesh_mod_aimesh_desc());
#endif
}

bool zmeshd_ir_has_capability(const struct zmeshd_ir_ctx *ctx, uint32_t cap_bit)
{
	size_t i;

	if (!ctx)
		return false;
	for (i = 0U; i < ctx->module_count; ++i) {
		if (ctx->modules[i].enabled && ctx->modules[i].desc &&
		    (ctx->modules[i].desc->caps & cap_bit) != 0U)
			return true;
	}
	return false;
}

size_t zmeshd_ir_collect_ethertypes(const struct zmeshd_ir_ctx *ctx,
				    uint16_t *out, size_t max_out)
{
	size_t i, j, count = 0U;

	if (!ctx || !out || max_out == 0U)
		return 0U;
	for (i = 0U; i < ctx->module_count && count < max_out; ++i) {
		uint16_t et;
		bool dup = false;

		if (!ctx->modules[i].enabled || !ctx->modules[i].desc)
			continue;
		et = ctx->modules[i].desc->ethertype;
		if (et == 0U)
			continue;
		for (j = 0U; j < count; ++j) {
			if (out[j] == et) {
				dup = true;
				break;
			}
		}
		if (!dup)
			out[count++] = et;
	}
	return count;
}
