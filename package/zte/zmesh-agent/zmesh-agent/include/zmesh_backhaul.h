/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmesh_backhaul.h — wireless backhaul (802.11s) of a ZWRT slave
 *
 * mesh0 is made at run time by /usr/libexec/zmesh-backhaul, as a closed port of
 * the LAN bridge: isolated and locked before it is up for the first time. It is
 * open only while no wired path to the controller exists.
 *
 * No loop: mesh0 and every wired port that is not known to be free of a path
 * to the mesh have the bridge flag "isolated", and the bridge never forwards
 * between two isolated ports. A wired port loses the flag ("open") only when
 * probes sent out of it have not come back through the mesh for a while. A
 * port without carrier keeps it, so a cable or fibre that comes back finds
 * the port closed.
 *
 * A slave that is wired to a slave with mesh0 could close a loop just as well
 * when its own fibre comes back. It hears the probes of the other one and does
 * the same with the port they come from in the place of mesh0 ("guard").
 */
#ifndef ZMESH_BACKHAUL_H
#define ZMESH_BACKHAUL_H

#include "zmesh_1905.h"
#include "zmesh_crypto.h"

#define ZMESH_BH_IFNAME        "mesh0"
#define ZMESH_BH_HELPER        "/usr/libexec/zmesh-backhaul"
#define ZMESH_BH_CONF          "/etc/zmesh/backhaul"
#define ZMESH_BH_ETHERTYPE     0x88B6U	/* IEEE 802 local experimental 2 */
#define ZMESH_BH_MAX_PORTS     24U
#define ZMESH_BH_PROBE_LEN     60U

/* The controller sends a 1905 discovery every 10 s */
#define ZMESH_BH_LOST_MS       35000ULL	/* no controller frame: wire is lost */
#define ZMESH_BH_CARRIER_MS    5000ULL	/* the same with the uplink carrier down */
#define ZMESH_BH_WINDOW_MS     3000ULL	/* no echo for this long: port is free */
#define ZMESH_BH_PROBE_MS      500ULL
#define ZMESH_BH_ENSURE_MS     10000ULL
#define ZMESH_BH_STEP_MS       3000ULL
#define ZMESH_BH_PATH_MS       12000ULL	/* controller heard on a wired port */
#define ZMESH_BH_HOLD_MIN_MS   60000ULL
#define ZMESH_BH_HOLD_MAX_MS   600000ULL

struct zmesh_bh_port {
	char     name[16];
	int      ifindex;
	bool     carrier;
	uint32_t changes;	/* carrier_changes */
	bool     isolated;
};

struct zmesh_bh_mesh {
	int  ifindex;		/* 0: does not exist */
	bool running;
	bool attached;		/* open port of our bridge */
	bool isolated;
};

struct zmesh_bh_ops {
	/* Wired ports of the bridge, without mesh0 and the Wi-Fi networks */
	size_t (*ports)(void *priv, struct zmesh_bh_port *out, size_t max);
	void   (*mesh)(void *priv, struct zmesh_bh_mesh *out);
	bool   (*isolate)(void *priv, const char *port, bool on);
	/* Open the port of mesh0, which stays isolated, or close it (again) */
	bool   (*attach)(void *priv, bool on);
	void   (*probe)(void *priv, int ifindex, const uint8_t *frame, size_t len);
	/* Make mesh0 (or check it), remove it; false: still busy, ask again */
	bool   (*helper)(void *priv, bool up);
	/* Port the controller is behind, false: not known */
	bool   (*uplink)(void *priv, const uint8_t ctrl[6], char *name, size_t sz);
	/* The way to the controller has changed */
	void   (*moved)(void *priv);
};

struct zmesh_bh_cfg {
	uint8_t mode;		/* ZMESH_BH_MODE_* */
	uint8_t channel;
	uint8_t ctrl[6];
	char    mesh_id[33];
	char    key[64];
};

enum zmesh_bh_state {
	ZMESH_BH_OFF = 0,
	ZMESH_BH_WIRED,		/* auto: wired path, no mesh0 */
	ZMESH_BH_LISTEN,	/* mesh0 wanted or up, its port closed */
	ZMESH_BH_ACTIVE		/* the port of mesh0 open */
};

struct zmesh_bh_slot {
	struct zmesh_bh_port p;
	bool     open;
	bool     shut;		/* isolated by us */
	bool     uplink;	/* was the way to the controller: stays closed */
	bool     user;		/* isolated by the user: never touched */
	uint64_t since_ms;	/* carrier up or closed since */
	uint64_t echo_ms;	/* last sign of a wired path */
	uint64_t peer_ms;	/* last probe of another slave */
	uint64_t first_ms;	/* the same, of one that goes first */
};

struct zmesh_backhaul {
	const struct zmesh_bh_ops *ops;
	void                *priv;
	bool                 verbose;
	uint8_t              id[6];
	uint32_t             nonce;
	struct zmesh_bh_cfg  cfg;
	enum zmesh_bh_state  state;
	struct zmesh_bh_slot slot[ZMESH_BH_MAX_PORTS];
	size_t               slots;
	bool                 overflow;	/* more ports than slots */
	int                  mesh_ifindex;
	char                 uplink[16];
	uint64_t             uplink_down_ms;
	uint64_t             base_ms;	/* state entered */
	uint64_t             heard_ms;	/* controller heard on mesh0 */
	uint64_t             win_ms;
	uint64_t             probe_ms;
	uint64_t             poll_ms;
	uint64_t             ensure_ms;
	uint64_t             hold_ms;
	uint64_t             hold_until_ms;
	uint64_t             foreign_ms; /* a probe of another slave on any port */
	bool                 guard;
	bool                 want_down;
};

void zmesh_bh_init(struct zmesh_backhaul *bh, const struct zmesh_bh_ops *ops,
		   void *priv, const uint8_t id[6], uint32_t nonce);
void zmesh_bh_set_cfg(struct zmesh_backhaul *bh, const struct zmesh_bh_cfg *cfg,
		      uint64_t now);
/* mesh0 closed, ports as before, mesh0 removed */
void zmesh_bh_stop(struct zmesh_backhaul *bh, uint64_t now);
/* ctrl_seen: last frame of the controller that came through the bridge */
void zmesh_bh_tick(struct zmesh_backhaul *bh, uint64_t now, uint64_t ctrl_seen);
/* A probe, or a 1905 or ARP frame, received on ifindex */
void zmesh_bh_rx(struct zmesh_backhaul *bh, uint64_t now, int ifindex,
		 const uint8_t *frame, size_t len);
/* Is the receiving port of all frames needed, or only whether a probe came? */
bool zmesh_bh_need_tap(const struct zmesh_backhaul *bh, uint64_t now);
const char *zmesh_bh_state_name(const struct zmesh_backhaul *bh);

/* Settings file of the slave and of the helper; mode 0600 */
bool zmesh_bh_cfg_valid(const struct zmesh_bh_cfg *cfg);
bool zmesh_bh_cfg_load(const char *path, struct zmesh_bh_cfg *cfg);
bool zmesh_bh_cfg_save(const char *path, const struct zmesh_bh_cfg *cfg);

/* Live system */
struct zmesh_bh_sys {
	char bridge[16];
	char helper[96];
	char marker[128];	/* exists while mesh0 is ours; ports we have closed */
	char closed[ZMESH_BH_MAX_PORTS][16];
	int  fd;		/* tap: probes, 1905 and ARP on all ports; else probes */
	bool tap;
	int  nl_fd;		/* link changes */
	int  helper_pid;
	bool verbose;
	zmesh_backhaul_tier_t (*detect)(const uint8_t ctrl[6], char *name, size_t sz);
};

extern const struct zmesh_bh_ops zmesh_bh_sys_ops;
void zmesh_bh_sys_init(struct zmesh_bh_sys *sys, const char *bridge,
		       const char *work_dir);
/* Undo what a crashed run has left */
void zmesh_bh_sys_recover(struct zmesh_bh_sys *sys);
void zmesh_bh_sys_sockets(struct zmesh_bh_sys *sys, bool on, bool tap);
void zmesh_bh_sys_rx(struct zmesh_bh_sys *sys, struct zmesh_backhaul *bh);
/* Wait for the helper and remove mesh0 */
void zmesh_bh_sys_exit(struct zmesh_bh_sys *sys);

#endif /* ZMESH_BACKHAUL_H */
