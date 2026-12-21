/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmesh_agent_modules.c — Compile-time backend module registration hook.
 *
 * Registers enabled controlled-router hardware compatibility layers.
 * Guarded by per-module build macros so minimal/0-backend builds remain clean.
 */
#include "zmesh_agent.h"

void zmesh_agent_register_builtins(struct zmesh_agent_ctx *ag)
{
	if (!ag)
		return;
#ifdef ZMESH_AGENT_MOD_ZWRT
	(void)zmesh_agent_register_backend(ag, zmesh_agent_backend_zwrt_ops());
#endif
#ifdef ZMESH_AGENT_MOD_QWRT
	(void)zmesh_agent_register_backend(ag, zmesh_agent_backend_qwrt_ops());
#endif
}
