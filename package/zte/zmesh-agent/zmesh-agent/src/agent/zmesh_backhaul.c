/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmesh_backhaul.c — when a slave uses the wireless backhaul, and which wired
 * ports may be connected to it. No system calls, see zmesh_backhaul_sys.c.
 */
#include "zmesh_backhaul.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define PROBE_F_UPLINK 0x01U	/* the sender will not open this port */
#define PROBE_F_WIRED  0x02U	/* the sender has a wired path elsewhere */

static const uint8_t probe_magic[4] = { 'Z', 'M', 'B', 'H' };

const char *zmesh_bh_state_name(const struct zmesh_backhaul *bh)
{
	static const char *const name[] = { "off", "wired", "listen", "wireless" };

	return name[bh->state];
}

void zmesh_bh_init(struct zmesh_backhaul *bh, const struct zmesh_bh_ops *ops,
		   void *priv, const uint8_t id[6], uint32_t nonce)
{
	memset(bh, 0, sizeof(*bh));
	bh->ops   = ops;
	bh->priv  = priv;
	bh->nonce = nonce;
	memcpy(bh->id, id, 6U);
}

static bool since(uint64_t now, uint64_t then, uint64_t ms)
{
	return then == 0ULL || now >= then + ms;
}

static struct zmesh_bh_slot *slot_by_index(struct zmesh_backhaul *bh, int ifindex)
{
	size_t i;

	for (i = 0U; i < bh->slots; ++i)
		if (bh->slot[i].p.ifindex == ifindex)
			return &bh->slot[i];
	return NULL;
}

static bool slot_shut(struct zmesh_backhaul *bh, struct zmesh_bh_slot *s, bool on)
{
	if (s->user)
		return true;
	if (!bh->ops->isolate(bh->priv, s->p.name, on))
		return false;
	s->shut       = on;
	s->p.isolated = on;
	return true;
}

static bool slot_close(struct zmesh_backhaul *bh, struct zmesh_bh_slot *s, uint64_t now)
{
	s->open     = false;
	s->since_ms = now;
	return slot_shut(bh, s, true);
}

/* Another slave with mesh0 is on the wire behind s */
static bool slot_trunk(const struct zmesh_bh_slot *s, uint64_t now)
{
	return !since(now, s->peer_ms, ZMESH_BH_WINDOW_MS);
}

/* May s be connected to the mesh? */
static bool slot_free(const struct zmesh_bh_slot *s, uint64_t now)
{
	return s->p.carrier && !s->uplink && !s->user &&
	       since(now, s->since_ms, ZMESH_BH_WINDOW_MS) &&
	       since(now, s->echo_ms, ZMESH_BH_WINDOW_MS) &&
	       since(now, s->first_ms, ZMESH_BH_WINDOW_MS);
}

/* The fibre leads to the controller and nowhere else */
static bool is_uplink(const struct zmesh_backhaul *bh, const char *name)
{
	return strncmp(name, "pon", 3U) == 0 || strcmp(name, bh->uplink) == 0;
}

/*
 * Read the wired ports. While mesh0 is open, or in the guard (active),
 * every port that changes is closed at once; false: a port was not closed that had to be.
 */
static bool ports_sync(struct zmesh_backhaul *bh, uint64_t now, bool active)
{
	struct zmesh_bh_port cur[ZMESH_BH_MAX_PORTS + 1U];
	size_t n = bh->ops->ports(bh->priv, cur, ZMESH_BH_MAX_PORTS + 1U);
	bool ok = true;
	size_t i, k;

	bh->overflow = n > ZMESH_BH_MAX_PORTS;
	if (bh->overflow)
		n = ZMESH_BH_MAX_PORTS;
	for (i = 0U, k = 0U; i < bh->slots; ++i) {
		size_t c;

		for (c = 0U; c < n; ++c)
			if (cur[c].ifindex == bh->slot[i].p.ifindex)
				break;
		if (c == n)
			continue;
		if (i != k)
			bh->slot[k] = bh->slot[i];
		k++;
	}
	bh->slots = k;

	for (i = 0U; i < n; ++i) {
		struct zmesh_bh_slot *s = slot_by_index(bh, cur[i].ifindex);

		if (!s) {
			s = &bh->slot[bh->slots++];
			memset(s, 0, sizeof(*s));
			s->user     = !active && cur[i].isolated;
			s->uplink   = is_uplink(bh, cur[i].name);
			s->since_ms = now;
		} else if (s->p.changes != cur[i].changes || s->p.carrier != cur[i].carrier) {
			/* A cable that was pulled may lead elsewhere now */
			s->uplink   = strncmp(cur[i].name, "pon", 3U) == 0;
			s->since_ms = now;
			s->echo_ms  = 0ULL;
			s->peer_ms  = 0ULL;
			s->first_ms = 0ULL;
			if (active && s->open)
				cur[i].isolated = slot_close(bh, s, now);
		}
		if (active && !s->open && !cur[i].isolated)
			ok = false;
		s->p = cur[i];
	}
	return ok;
}

static void send_probes(struct zmesh_backhaul *bh, uint64_t now)
{
	uint8_t f[ZMESH_BH_PROBE_LEN];
	bool wired = false;
	size_t i;

	if (now < bh->probe_ms + ZMESH_BH_PROBE_MS)
		return;
	bh->probe_ms = now;
	if (bh->state == ZMESH_BH_WIRED)
		for (i = 0U; i < bh->slots; ++i)
			if (bh->slot[i].p.carrier && !slot_trunk(&bh->slot[i], now) &&
			    !since(now, bh->slot[i].echo_ms, ZMESH_BH_PATH_MS))
				wired = true;
	for (i = 0U; i < bh->slots; ++i) {
		const struct zmesh_bh_slot *s = &bh->slot[i];
		bool tell = bh->state == ZMESH_BH_WIRED && slot_trunk(s, now);

		if (!s->p.carrier || (tell && !wired))
			continue;
		memset(f, 0, sizeof(f));
		memset(f, 0xFF, 6U);
		/* Not our own MAC: no bridge on the way may move that one */
		f[6] = 0x02U;
		f[7] = 0x5AU;
		f[8] = 0x4DU;
		memcpy(f + 9, bh->id + 3, 3U);
		f[12] = (uint8_t)(ZMESH_BH_ETHERTYPE >> 8);
		f[13] = (uint8_t)(ZMESH_BH_ETHERTYPE & 0xFFU);
		memcpy(f + 14, probe_magic, 4U);
		memcpy(f + 18, bh->id, 6U);
		memcpy(f + 24, &bh->nonce, 4U);
		memcpy(f + 28, &s->p.ifindex, 4U);
		f[32] = tell ? PROBE_F_WIRED :
			(s->uplink || s->user) ? PROBE_F_UPLINK : 0U;
		bh->ops->probe(bh->priv, s->p.ifindex, f, sizeof(f));
	}
}

/*
 * While mesh0 is closed: close what could connect another slave with
 * mesh0 to a second path, or open everything when there is no such slave.
 */
static void guard(struct zmesh_backhaul *bh, uint64_t now)
{
	bool on = false;
	size_t i;

	for (i = 0U; i < bh->slots; ++i)
		if (slot_trunk(&bh->slot[i], now))
			on = true;
	for (i = 0U; i < bh->slots; ++i) {
		struct zmesh_bh_slot *s = &bh->slot[i];

		/* What has a carrier when it starts is in use: the probes test it */
		s->open = s->p.carrier && !s->uplink && !slot_trunk(s, now) &&
			  (!bh->guard || s->open || slot_free(s, now));
		if (s->shut != (on && !s->open) || (s->shut && !s->p.isolated))
			(void)slot_shut(bh, s, on && !s->open);
	}
	bh->guard = on;
}

/* mesh0 is closed first, only then the wired ports are opened */
static void close_mesh(struct zmesh_backhaul *bh, uint64_t now)
{
	(void)bh->ops->attach(bh->priv, false);
	bh->guard = true;
	guard(bh, now);
	bh->ops->moved(bh->priv);
}

static void enter(struct zmesh_backhaul *bh, enum zmesh_bh_state state, uint64_t now,
		  const char *why)
{
	if (bh->state == ZMESH_BH_ACTIVE && state != ZMESH_BH_ACTIVE)
		close_mesh(bh, now);
	if (state != bh->state) {
		bh->state = state;
		if (bh->verbose)
			fprintf(stderr, "zmesh-agent: backhaul %s: %s\n",
				zmesh_bh_state_name(bh), why);
	}
	bh->base_ms = now;
	bh->win_ms  = 0ULL;
	bh->poll_ms = 0ULL;
}

static void go_listen(struct zmesh_backhaul *bh, uint64_t now, const char *why)
{
	enter(bh, ZMESH_BH_LISTEN, now, why);
	bh->want_down = false;
	bh->ensure_ms = 0ULL;
	bh->heard_ms  = 0ULL;
}

static void go_wired(struct zmesh_backhaul *bh, uint64_t now, const char *why)
{
	/*
	 * mesh0 moves the 5 GHz channel, so do not come back at once when it
	 * was not needed (the controller was silent, not away).
	 */
	if (bh->state == ZMESH_BH_LISTEN) {
		bh->hold_ms = bh->hold_ms ? bh->hold_ms * 2ULL : ZMESH_BH_HOLD_MIN_MS;
		if (bh->hold_ms > ZMESH_BH_HOLD_MAX_MS)
			bh->hold_ms = ZMESH_BH_HOLD_MAX_MS;
		bh->hold_until_ms = now + bh->hold_ms;
	} else {
		bh->hold_ms = 0ULL;
		bh->hold_until_ms = 0ULL;
	}
	enter(bh, ZMESH_BH_WIRED, now, why);
	bh->want_down = true;
	bh->uplink_down_ms = 0ULL;
}

void zmesh_bh_stop(struct zmesh_backhaul *bh, uint64_t now)
{
	size_t i;

	zmesh_wipe_secret(&bh->cfg, sizeof(bh->cfg));
	if (bh->state == ZMESH_BH_OFF)
		return;
	enter(bh, ZMESH_BH_OFF, now, "not wanted");
	for (i = 0U; i < bh->slots; ++i)
		if (bh->slot[i].shut)
			(void)slot_shut(bh, &bh->slot[i], false);
	bh->slots = 0U;
	bh->guard = false;
	bh->want_down = true;
	bh->hold_ms = 0ULL;
	bh->hold_until_ms = 0ULL;
}

void zmesh_bh_set_cfg(struct zmesh_backhaul *bh, const struct zmesh_bh_cfg *cfg,
		      uint64_t now)
{
	bool moved, same_ctrl;

	if (!zmesh_bh_cfg_valid(cfg) || cfg->mode == ZMESH_BH_MODE_WIRED) {
		zmesh_bh_stop(bh, now);
		return;
	}
	moved = cfg->channel != bh->cfg.channel ||
		strcmp(cfg->mesh_id, bh->cfg.mesh_id) != 0 ||
		strcmp(cfg->key, bh->cfg.key) != 0;
	same_ctrl = memcmp(cfg->ctrl, bh->cfg.ctrl, 6U) == 0;
	bh->cfg = *cfg;
	if (!same_ctrl)
		bh->uplink[0] = '\0';
	if (bh->state == ZMESH_BH_OFF)
		enter(bh, ZMESH_BH_WIRED, now, "set up");
	if (cfg->mode == ZMESH_BH_MODE_WIRELESS && bh->state == ZMESH_BH_WIRED)
		go_listen(bh, now, "wireless only");
	else if (moved && bh->state >= ZMESH_BH_LISTEN)
		go_listen(bh, now, "new settings");
}

static void tick_wired(struct zmesh_backhaul *bh, uint64_t now, uint64_t ctrl_seen)
{
	uint64_t last = ctrl_seen > bh->base_ms ? ctrl_seen : bh->base_ms;
	char name[16] = "";
	bool down;
	size_t i;

	if (bh->guard || zmesh_bh_need_tap(bh, now)) {
		(void)ports_sync(bh, now, bh->guard);
		for (i = 0U; i < bh->slots; ++i)
			if (now < last + 3000ULL && ctrl_seen == last &&
			    strcmp(bh->slot[i].p.name, bh->uplink) == 0 &&
			    !slot_trunk(&bh->slot[i], now))
				bh->slot[i].echo_ms = now;
		guard(bh, now);
		if (bh->guard)
			send_probes(bh, now);
	}
	if (now < bh->poll_ms + 1000ULL)
		return;
	bh->poll_ms = now;
	if (now >= bh->base_ms + 3U * ZMESH_BH_HOLD_MAX_MS)
		bh->hold_ms = 0ULL;
	(void)ports_sync(bh, now, bh->guard);
	if (now < last + 15000ULL && ctrl_seen >= bh->base_ms &&
	    bh->ops->uplink(bh->priv, bh->cfg.ctrl, name, sizeof(name)))
		memcpy(bh->uplink, name, sizeof(bh->uplink));

	down = true;
	for (i = 0U; i < bh->slots && down; ++i)
		down = !bh->slot[i].p.carrier;
	for (i = 0U; i < bh->slots; ++i)
		if (strcmp(bh->slot[i].p.name, bh->uplink) == 0)
			down = !bh->slot[i].p.carrier;
	if (!down || ctrl_seen > bh->uplink_down_ms)
		bh->uplink_down_ms = down ? now : 0ULL;

	if (bh->uplink_down_ms && now >= bh->uplink_down_ms + ZMESH_BH_CARRIER_MS)
		go_listen(bh, now, "uplink down");
	else if (now >= bh->hold_until_ms && now >= last + ZMESH_BH_LOST_MS)
		go_listen(bh, now, "controller not heard");
	else
		return;
	/* The controller may come back there without a carrier change */
	for (i = 0U; i < bh->slots; ++i)
		bh->slot[i].uplink = is_uplink(bh, bh->slot[i].p.name);
}

/* The helper goes one step at a time, first the channel and then mesh0 */
static void ensure_mesh(struct zmesh_backhaul *bh, uint64_t now, bool running)
{
	if (now < bh->ensure_ms)
		return;
	if (bh->ops->helper(bh->priv, true))
		bh->ensure_ms = now + (running ? ZMESH_BH_ENSURE_MS : ZMESH_BH_STEP_MS);
}

static void activate(struct zmesh_backhaul *bh, uint64_t now)
{
	size_t i;

	for (i = 0U; i < bh->slots; ++i) {
		struct zmesh_bh_slot *s = &bh->slot[i];

		s->open = slot_free(s, now);
		if (!slot_shut(bh, s, !s->open))
			break;
	}
	if (i < bh->slots || bh->overflow || !bh->ops->attach(bh->priv, true)) {
		close_mesh(bh, now);
		bh->win_ms = 0ULL;
		return;
	}
	enter(bh, ZMESH_BH_ACTIVE, now, "no wired path");
	bh->ops->moved(bh->priv);
}

static void tick_listen(struct zmesh_backhaul *bh, uint64_t now, uint64_t ctrl_seen)
{
	struct zmesh_bh_mesh m = { 0 };

	/* mesh0 is closed: what came through the bridge came by wire */
	if (bh->cfg.mode == ZMESH_BH_MODE_AUTO && ctrl_seen > bh->base_ms + 1000ULL) {
		go_wired(bh, now, "controller heard by wire");
		return;
	}
	(void)ports_sync(bh, now, bh->guard);
	guard(bh, now);
	bh->ops->mesh(bh->priv, &m);
	ensure_mesh(bh, now, m.running);
	bh->mesh_ifindex = m.ifindex;
	if (m.ifindex)
		(void)bh->ops->attach(bh->priv, false);
	/*
	 * Probes prove something only while the way from the controller to
	 * mesh0 works.
	 */
	if (!m.running || since(now, bh->heard_ms, ZMESH_BH_LOST_MS)) {
		bh->win_ms = 0ULL;
		return;
	}
	if (bh->win_ms == 0ULL)
		bh->win_ms = now;
	send_probes(bh, now);
	if (now >= bh->win_ms + ZMESH_BH_WINDOW_MS)
		activate(bh, now);
}

static void tick_active(struct zmesh_backhaul *bh, uint64_t now)
{
	struct zmesh_bh_mesh m = { 0 };
	size_t i;

	bh->ops->mesh(bh->priv, &m);
	if (!m.running || !m.attached || !m.isolated || m.ifindex != bh->mesh_ifindex) {
		go_listen(bh, now, "mesh0 changed");
		return;
	}
	if (!ports_sync(bh, now, true) || bh->overflow) {
		go_listen(bh, now, "bridge ports changed");
		return;
	}
	if (since(now, bh->heard_ms, ZMESH_BH_LOST_MS)) {
		go_listen(bh, now, "controller not heard on mesh0");
		return;
	}
	ensure_mesh(bh, now, true);
	send_probes(bh, now);
	for (i = 0U; i < bh->slots; ++i) {
		struct zmesh_bh_slot *s = &bh->slot[i];

		if (!s->open && slot_free(s, now) && slot_shut(bh, s, false))
			s->open = true;
	}
}

bool zmesh_bh_need_tap(const struct zmesh_backhaul *bh, uint64_t now)
{
	return bh->state >= ZMESH_BH_LISTEN ||
	       (bh->state == ZMESH_BH_WIRED && !since(now, bh->foreign_ms, 10000ULL));
}

void zmesh_bh_tick(struct zmesh_backhaul *bh, uint64_t now, uint64_t ctrl_seen)
{
	if (bh->want_down && bh->ops->helper(bh->priv, false))
		bh->want_down = false;
	switch (bh->state) {
	case ZMESH_BH_OFF:
		break;
	case ZMESH_BH_WIRED:
		tick_wired(bh, now, ctrl_seen);
		break;
	case ZMESH_BH_LISTEN:
		tick_listen(bh, now, ctrl_seen);
		break;
	case ZMESH_BH_ACTIVE:
		tick_active(bh, now);
		break;
	}
}

/* s has a wired path to the controller or the mesh */
static void path_found(struct zmesh_backhaul *bh, struct zmesh_bh_slot *s,
		       uint64_t now, const char *why)
{
	s->echo_ms = now;
	if (bh->state == ZMESH_BH_WIRED)
		return;
	if (bh->state == ZMESH_BH_ACTIVE && s->open)
		(void)slot_close(bh, s, now);
	if (bh->cfg.mode == ZMESH_BH_MODE_AUTO)
		go_wired(bh, now, why);
	else
		s->uplink = true;
}

void zmesh_bh_rx(struct zmesh_backhaul *bh, uint64_t now, int ifindex,
		 const uint8_t *frame, size_t len)
{
	struct zmesh_bh_slot *s;
	bool from_ctrl, on_mesh;
	uint16_t type;

	if (bh->state == ZMESH_BH_OFF || len < 14U)
		return;
	on_mesh   = bh->mesh_ifindex != 0 && ifindex == bh->mesh_ifindex;
	s         = on_mesh ? NULL : slot_by_index(bh, ifindex);
	from_ctrl = memcmp(frame + 6, bh->cfg.ctrl, 6U) == 0;
	type      = (uint16_t)((frame[12] << 8) | frame[13]);

	if (type != ZMESH_BH_ETHERTYPE) {
		if (!from_ctrl)
			return;
		if (on_mesh)
			bh->heard_ms = now;
		else if (s && !(bh->state == ZMESH_BH_WIRED && slot_trunk(s, now)))
			path_found(bh, s, now, "controller heard by wire");
		return;
	}
	if (len < 33U || memcmp(frame + 14, probe_magic, 4U) != 0)
		return;
	if (memcmp(frame + 18, bh->id, 6U) == 0) {
		int from;

		if (memcmp(frame + 24, &bh->nonce, 4U) != 0 ||
		    !(on_mesh || (s && bh->state == ZMESH_BH_WIRED && slot_trunk(s, now))))
			return;
		memcpy(&from, frame + 28, 4U);
		if (from != ifindex)
			s = slot_by_index(bh, from);
		if (s && from != ifindex)
			path_found(bh, s, now, "wired path");
		return;
	}
	if ((frame[32] & PROBE_F_WIRED) != 0U) {
		if (s && bh->state >= ZMESH_BH_LISTEN)
			path_found(bh, s, now, "wired slave found");
		return;
	}
	bh->foreign_ms = now;
	if (!s || (frame[32] & PROBE_F_UPLINK) != 0U)
		return;
	s->peer_ms = now;
	if (bh->state != ZMESH_BH_ACTIVE)
		guard(bh, now);
	/*
	 * Another slave with mesh0 is on this wire. If both opened, there would
	 * be a loop, and closed ports send no echo: the lower ID goes first.
	 */
	if (memcmp(frame + 18, bh->id, 6U) < 0) {
		s->first_ms = now;
		if (bh->state == ZMESH_BH_ACTIVE && s->open)
			(void)slot_close(bh, s, now);
	}
}

/* ---------------- settings file ---------------- */

static bool text_ok(const char *s, size_t min, size_t max)
{
	size_t n = strnlen(s, max + 1U), i;

	if (n < min || n > max)
		return false;
	for (i = 0U; i < n; ++i)
		if ((unsigned char)s[i] < 0x20U || s[i] == 0x7F || s[i] == '"' || s[i] == '\\')
			return false;
	return true;
}

bool zmesh_bh_cfg_valid(const struct zmesh_bh_cfg *cfg)
{
	if (cfg->mode == ZMESH_BH_MODE_WIRED)
		return true;
	return cfg->mode <= ZMESH_BH_MODE_WIRELESS && zmesh_bh_channel_ok(cfg->channel) &&
	       !zmesh_mac_is_zero(cfg->ctrl) &&
	       text_ok(cfg->mesh_id, 1U, 32U) && text_ok(cfg->key, 8U, 63U);
}

bool zmesh_bh_cfg_load(const char *path, struct zmesh_bh_cfg *cfg)
{
	char line[96];
	FILE *fp;

	memset(cfg, 0, sizeof(*cfg));
	fp = fopen(path, "r");
	if (!fp)
		return false;
	while (fgets(line, sizeof(line), fp)) {
		line[strcspn(line, "\n")] = '\0';
		if (strncmp(line, "mode=", 5U) == 0)
			cfg->mode = strcmp(line + 5, "auto") == 0 ? ZMESH_BH_MODE_AUTO :
				    strcmp(line + 5, "wireless") == 0 ?
				    ZMESH_BH_MODE_WIRELESS : ZMESH_BH_MODE_WIRED;
		else if (strncmp(line, "channel=", 8U) == 0)
			cfg->channel = (uint8_t)strtoul(line + 8, NULL, 10);
		else if (strncmp(line, "controller=", 11U) == 0)
			(void)zmesh_parse_mac(line + 11, cfg->ctrl);
		else if (strncmp(line, "mesh_id=", 8U) == 0)
			(void)snprintf(cfg->mesh_id, sizeof(cfg->mesh_id), "%.32s", line + 8);
		else if (strncmp(line, "mesh_key=", 9U) == 0)
			(void)snprintf(cfg->key, sizeof(cfg->key), "%.63s", line + 9);
	}
	(void)fclose(fp);
	zmesh_wipe_secret(line, sizeof(line));
	return cfg->mode != ZMESH_BH_MODE_WIRED && zmesh_bh_cfg_valid(cfg);
}

bool zmesh_bh_cfg_save(const char *path, const struct zmesh_bh_cfg *cfg)
{
	char tmp[160], dir[128], mac[18];
	const char *slash = strrchr(path, '/');
	FILE *fp;
	int fd;
	bool ok;

	if (cfg->mode == ZMESH_BH_MODE_WIRED || !zmesh_bh_cfg_valid(cfg))
		return unlink(path) == 0 || errno == ENOENT;
	if (slash && slash != path && (size_t)(slash - path) < sizeof(dir)) {
		(void)snprintf(dir, sizeof(dir), "%.*s", (int)(slash - path), path);
		(void)mkdir(dir, 0700);
	}
	(void)snprintf(tmp, sizeof(tmp), "%.150s.new", path);
	(void)unlink(tmp);
	fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (fd < 0)
		return false;
	fp = fdopen(fd, "w");
	if (!fp) {
		(void)close(fd);
		return false;
	}
	zmesh_format_mac(cfg->ctrl, mac);
	ok = fprintf(fp, "mode=%s\nchannel=%u\ncontroller=%s\nmesh_id=%s\nmesh_key=%s\n",
		     cfg->mode == ZMESH_BH_MODE_AUTO ? "auto" : "wireless",
		     (unsigned)cfg->channel, mac, cfg->mesh_id, cfg->key) > 0;
	ok = fflush(fp) == 0 && fsync(fd) == 0 && ok;
	ok = fclose(fp) == 0 && ok;
	if (!ok || rename(tmp, path) != 0) {
		(void)unlink(tmp);
		return false;
	}
	return true;
}
