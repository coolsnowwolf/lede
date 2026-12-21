/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmesh_backend_zwrt.h — Native ZWRT OpenWrt 25.12 (mac80211 / mt76 / UCI / ubus) backend.
 *
 * Implements struct zmesh_agent_backend_ops for ZWRT boards (ZX279133 / ZX279132 /
 * G7615AV5 / SR1010 / MT7916 / MT7992) with zero external library dependencies,
 * idempotent UCI updates, async wifi reload, detached setsid() 2PC dead-man
 * rollback, and pure-integer STA/backhaul telemetry.
 */
#ifndef ZMESH_BACKEND_ZWRT_H
#define ZMESH_BACKEND_ZWRT_H

#include "zmesh_agent.h"

#ifdef __cplusplus
extern "C" {
#endif

const struct zmesh_agent_backend_ops *zmesh_agent_backend_zwrt_ops(void);

/* Configure work_dir, dry_run, deadman timeout override, and bridge name */
void zmesh_zwrt_set_work_dir(const char *work_dir);
void zmesh_zwrt_set_options(bool dry_run, uint16_t deadman_sec_override, const char *bridge);

/* Test/sandbox hook: override filesystem root ("" = live "/" root) */
void zmesh_zwrt_set_root_prefix(const char *root_prefix);

#ifdef __cplusplus
}
#endif

#endif /* ZMESH_BACKEND_ZWRT_H */
