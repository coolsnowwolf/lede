/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * FTTR link events of zte-pond: /tmp/zte-pon-fttr.state and the
 * "zte-pon" hotplug subsystem (/etc/hotplug.d/zte-pon/).
 *
 * fttr_ready: the ONU is in service (O5, datapath service_ready) behind an
 *             OLT that set an OLT-G equipment ID (ME 131 attribute 2).
 *             Sent again when the ID or the authentication result changes.
 * fttr_down:  that state ended (link loss, MIB reset, mode change, daemon
 *             stop or restart).
 *
 * Both write the state file first, then run the hotplug scripts (when
 * /etc/hotplug.d/zte-pon exists) with:
 *   ACTION=fttr_ready|fttr_down
 *   IFNAME=<PON netdev>             PON_MODE=<pon.main.mode string>
 *   OLT_EQUIPMENT_ID=<OLT-G id>     AUTH_STATUS=1|0
 * The state file holds the same KEY=VALUE lines. All values are limited to
 * [A-Za-z0-9._:-] and OLT_EQUIPMENT_ID to 20 bytes. AUTH_STATUS=1 when the
 * OLT reported authentication OK (ME 256 attr 12 / ME 65530 / ME 65529 = 1)
 * or never reported it; 0 for any other value, and always 0 on fttr_down.
 */
#ifndef ZTE_FTTR_EVENT_H
#define ZTE_FTTR_EVENT_H

#include <stdbool.h>
#include <stddef.h>

#ifndef ZTE_PON_FTTR_STATE_PATH
#define ZTE_PON_FTTR_STATE_PATH	"/tmp/zte-pon-fttr.state"
#endif
#ifndef ZTE_HOTPLUG_CALL
#define ZTE_HOTPLUG_CALL	"/sbin/hotplug-call"
#endif
/* No scripts installed for the subsystem: no fork at all */
#ifndef ZTE_HOTPLUG_DIR
#define ZTE_HOTPLUG_DIR		"/etc/hotplug.d/zte-pon"
#endif

#define ZTE_FTTR_OLT_ID_MAX	20U

enum zte_fttr_event {
	ZTE_FTTR_EV_NONE = 0,
	ZTE_FTTR_EV_READY = 1,
	ZTE_FTTR_EV_DOWN = 2,
};

struct zte_fttr_event_state {
	bool ready;
	bool auth_ok;
	char olt_id[ZTE_FTTR_OLT_ID_MAX + 1U];
};

/* Keep only [A-Za-z0-9._:-], at most max_len bytes */
void zte_fttr_sanitize_token(const char *src, char *dst, size_t dst_sz,
			     size_t max_len);

/*
 * Daemon start: a state file left by a previous instance (crash, respawn)
 * that still says fttr_ready is turned into fttr_down, hotplug included.
 */
enum zte_fttr_event zte_fttr_event_start(struct zte_fttr_event_state *st,
					 const char *ifname, const char *mode);

/*
 * Compare the live state with the last one reported; on a change write the
 * state file and run the hotplug scripts. Cheap when nothing changed, so it
 * can run on every main loop pass.
 */
enum zte_fttr_event zte_fttr_event_sync(struct zte_fttr_event_state *st,
					bool in_service, const char *olt_id_raw,
					int auth_status, const char *ifname,
					const char *mode);

/* Daemon stop: report fttr_down when fttr_ready was the last event */
enum zte_fttr_event zte_fttr_event_stop(struct zte_fttr_event_state *st,
					const char *ifname, const char *mode);

#endif
