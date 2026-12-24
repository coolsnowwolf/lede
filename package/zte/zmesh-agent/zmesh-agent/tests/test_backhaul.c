/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_backhaul.c — zmesh_backhaul.c on simulated slaves
 *
 * Node 0 is the controller: its mesh0 is always in the bridge and nothing is
 * isolated. The other nodes run the state machine. Wires connect two ports.
 * After every step the network is searched for a loop: a frame that comes back
 * to where it was goes round for ever.
 */
#undef NDEBUG
#include "zmesh_backhaul.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define NODES  4
#define PORTS  4
#define WIRES  8
#define STEP   50U

struct sim_port {
	bool     used;
	bool     isolated;
	uint32_t changes;
	bool     carrier;
	int      wire;		/* -1: nothing plugged in */
	bool     keep_carrier;	/* a switch in between: always up */
};

struct sim_node {
	struct sim_port port[PORTS];
	const char     *name[PORTS];
	bool            mesh, attached, mesh_iso;
	int             ups, downs, attaches;
	struct zmesh_backhaul bh;
	uint64_t        ctrl_seen;
	int             ctrl_port;
	bool            alive;
};

struct sim_wire { bool used, cut; int n[2], p[2]; };

static struct sim_node N[NODES];
static struct sim_wire W[WIRES];
static uint64_t now;
static bool ctrl_silent;	/* zmeshd stopped, bridge works */
static bool mesh_broken;
static bool debug;
static unsigned int loops;	/* steps with a loop */
static const uint8_t ctrl_mac[6] = { 0x02, 0, 0, 0, 0, 1 };

static int ifidx(int n, int p) { return n * 10 + p + 1; }
#define MESH_IDX(n) ((n) * 10 + 9)

static struct sim_node *me(void *priv) { return priv; }

static size_t s_ports(void *priv, struct zmesh_bh_port *out, size_t max)
{
	struct sim_node *n = me(priv);
	size_t k = 0;

	for (int p = 0; p < PORTS && k < max; p++) {
		if (!n->port[p].used)
			continue;
		memset(&out[k], 0, sizeof(out[k]));
		(void)snprintf(out[k].name, sizeof(out[k].name), "%s", n->name[p]);
		out[k].ifindex  = ifidx((int)(n - N), p);
		out[k].carrier  = n->port[p].carrier;
		out[k].changes  = n->port[p].changes;
		out[k].isolated = n->port[p].isolated;
		k++;
	}
	return k;
}

static void s_mesh(void *priv, struct zmesh_bh_mesh *out)
{
	struct sim_node *n = me(priv);

	memset(out, 0, sizeof(*out));
	if (!n->mesh)
		return;
	out->ifindex  = MESH_IDX((int)(n - N));
	out->running  = true;
	out->attached = n->attached;
	out->isolated = n->mesh_iso;
}

static bool s_isolate(void *priv, const char *name, bool on)
{
	struct sim_node *n = me(priv);

	for (int p = 0; p < PORTS; p++)
		if (n->port[p].used && strcmp(n->name[p], name) == 0)
			n->port[p].isolated = on;
	return true;
}

static bool s_attach(void *priv, bool on)
{
	struct sim_node *n = me(priv);

	if (on && !n->mesh)
		return false;
	if (on)
		n->attaches++;
	n->attached = on;
	n->mesh_iso = on;
	return true;
}

static bool s_helper(void *priv, bool up)
{
	struct sim_node *n = me(priv);

	n->mesh = up;
	if (up)
		n->ups++;
	else
		n->downs++;
	return true;
}

static bool s_uplink(void *priv, const uint8_t ctrl[6], char *name, size_t sz)
{
	const struct sim_node *n = me(priv);

	(void)ctrl;
	if (n->ctrl_port >= PORTS)
		return false;
	(void)snprintf(name, sz, "%s", n->name[n->ctrl_port]);
	return true;
}

static void s_moved(void *priv) { (void)priv; }

/* ---- the network: a frame enters node n by port p (PORTS: mesh0) ---- */

typedef void (*visit_fn)(int n, int p, void *arg);

static bool wire_up(const struct sim_wire *w)
{
	return w->used && !w->cut;
}

static int wire_peer(int n, int p, int *pp)
{
	int w = N[n].port[p].wire, side;

	if (w < 0 || !wire_up(&W[w]))
		return -1;
	side = (W[w].n[0] == n && W[w].p[0] == p) ? 1 : 0;
	*pp = W[w].p[side];
	return W[w].n[side];
}

static bool seen[NODES][PORTS + 1];

static bool mesh_on(int n) { return N[n].mesh && !(mesh_broken && n == 0); }

static void walk(int n, int p, visit_fn fn, void *arg);

/* A frame leaves node n by port p */
static void leave_by(int n, int p, visit_fn fn, void *arg)
{
	int m, q;

	if (p < PORTS) {
		m = wire_peer(n, p, &q);
		if (m >= 0)
			walk(m, q, fn, arg);
		return;
	}
	for (m = 0; mesh_on(n) && m < NODES; m++)
		if (m != n && mesh_on(m))
			walk(m, PORTS, fn, arg);
}

static void forward(int n, int p, visit_fn fn, void *arg)
{
	bool in_iso = p < PORTS ? N[n].port[p].isolated : N[n].mesh_iso;

	if (p == PORTS && !N[n].attached)
		return;
	for (int q = 0; q <= PORTS; q++) {
		bool out_iso = q < PORTS ? N[n].port[q].isolated : N[n].mesh_iso;

		if (q == p || (q < PORTS && !N[n].port[q].used) ||
		    (q == PORTS && !N[n].attached) || (in_iso && out_iso))
			continue;
		leave_by(n, q, fn, arg);
	}
}

static void walk(int n, int p, visit_fn fn, void *arg)
{
	if (seen[n][p])
		return;
	seen[n][p] = true;
	if (fn)
		fn(n, p, arg);
	forward(n, p, fn, arg);
}

/*
 * Does a frame that comes in by a mesh0 get there again? (Two fibres and a
 * cable between two slaves are a loop too, but not one of ours.)
 */
static bool has_loop(void)
{
	for (int n = 0; n < NODES; n++) {
		if (!N[n].alive || !mesh_on(n))
			continue;
		memset(seen, 0, sizeof(seen));
		forward(n, PORTS, NULL, NULL);
		if (seen[n][PORTS])
			return true;
	}
	return false;
}

struct tx { const uint8_t *f; size_t len; };

static void deliver(int n, int p, const uint8_t *f, size_t len)
{
	if (n == 0)
		return;
	zmesh_bh_rx(&N[n].bh, now, p < PORTS ? ifidx(n, p) : MESH_IDX(n), f, len);
	if (memcmp(f + 6, ctrl_mac, 6) == 0 && (p < PORTS || N[n].attached)) {
		N[n].ctrl_seen = now;
		N[n].ctrl_port = p;
	}
}

/* What arrives in this step is handled at its end */
static struct { uint8_t f[64]; size_t len; int n, p; } rxq[4096];
static size_t rxn;

static void collect(int n, int p, void *arg)
{
	const struct tx *t = arg;

	assert(rxn < sizeof(rxq) / sizeof(rxq[0]) && t->len <= sizeof(rxq[0].f));
	memcpy(rxq[rxn].f, t->f, t->len);
	rxq[rxn].len = t->len;
	rxq[rxn].n   = n;
	rxq[rxn++].p = p;
}

static void flood(int n, int p, const uint8_t *f, size_t len)
{
	struct tx t = { f, len };

	memset(seen, 0, sizeof(seen));
	leave_by(n, p, collect, &t);
}

static void s_probe(void *priv, int ifindex, const uint8_t *f, size_t len)
{
	flood((int)(me(priv) - N), ifindex % 10 - 1, f, len);
}

static const struct zmesh_bh_ops ops = {
	s_ports, s_mesh, s_isolate, s_attach, s_probe, s_helper, s_uplink, s_moved
};

static void dump(void)
{
	for (int n = 0; debug && n < NODES; n++) {
		if (!N[n].alive)
			continue;
		fprintf(stderr, "%llu n%d %s att%d ", (unsigned long long)now, n,
			zmesh_bh_state_name(&N[n].bh), N[n].attached);
		for (int p = 0; p < PORTS; p++)
			fprintf(stderr, " %d%d", N[n].port[p].carrier, N[n].port[p].isolated);
		fprintf(stderr, "\n");
	}
}

static void check_loop(void)
{
	if (!has_loop())
		return;
	loops++;
	dump();
}

static void step(void)
{
	bool changed[NODES] = { false };

	now += STEP;
	for (int n = 0; n < NODES; n++)
		for (int p = 0; p < PORTS; p++) {
			struct sim_port *sp = &N[n].port[p];
			bool up = sp->used && (sp->keep_carrier ||
					       (sp->wire >= 0 && wire_up(&W[sp->wire])));

			if (up != sp->carrier) {
				sp->carrier = up;
				sp->changes++;
				changed[n] = true;	/* wakes the main loop */
			}
		}
	/* Before any state machine has run: what the kernel does alone */
	check_loop();
	if (!ctrl_silent && now % 10000U == 0U) {
		uint8_t f[64] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

		memcpy(f + 6, ctrl_mac, 6);
		f[12] = 0x89;
		f[13] = 0x3A;
		for (int p = 0; p <= PORTS; p++)
			if (p == PORTS || N[0].port[p].used)
				flood(0, p, f, sizeof(f));
	}
	for (int n = 1; n < NODES; n++)
		if (N[n].alive && (changed[n] || now % 250U == (uint64_t)n * STEP))
			zmesh_bh_tick(&N[n].bh, now, N[n].ctrl_seen);
	check_loop();
	for (size_t i = 0; i < rxn; i++)
		deliver(rxq[i].n, rxq[i].p, rxq[i].f, rxq[i].len);
	rxn = 0;
	check_loop();
}

static void run(unsigned int ms)
{
	for (unsigned int t = 0; t < ms; t += STEP)
		step();
}

static struct zmesh_bh_cfg conf(uint8_t mode)
{
	struct zmesh_bh_cfg c = { .mode = mode, .channel = 36 };

	memcpy(c.ctrl, ctrl_mac, 6);
	strcpy(c.mesh_id, "test-mesh");
	strcpy(c.key, "0123456789abcdef");
	return c;
}

static void setup(int slaves, uint8_t mode)
{
	static const char *const names[PORTS] = { "pon", "lan1", "lan2", "lan3" };

	memset(N, 0, sizeof(N));
	memset(W, 0, sizeof(W));
	now = 100000U;
	loops = 0;
	ctrl_silent = mesh_broken = false;
	for (int n = 0; n < NODES; n++) {
		uint8_t id[6] = { 0x02, 0, 0, 0, 0, (uint8_t)(n + 1) };
		struct zmesh_bh_cfg c = conf(mode);

		for (int p = 0; p < PORTS; p++) {
			N[n].port[p].used = n <= slaves;
			N[n].port[p].wire = -1;
			N[n].name[p] = names[p];
		}
		N[n].alive = n <= slaves;
		zmesh_bh_init(&N[n].bh, &ops, &N[n], id, 1000U + (uint32_t)n);
		N[n].bh.verbose = debug;
		if (n > 0 && n <= slaves)
			zmesh_bh_set_cfg(&N[n].bh, &c, now);
	}
	N[0].mesh = N[0].attached = true;
}

static int wire(int n, int p, int m, int q)
{
	int w = 0;

	while (W[w].used)
		w++;
	W[w] = (struct sim_wire){ true, false, { n, m }, { p, q } };
	N[n].port[p].wire = w;
	N[m].port[q].wire = w;
	return w;
}

#define STATE(n) (N[n].bh.state)

static void clean(int n)
{
	assert(!N[n].attached && !N[n].mesh);
	for (int p = 0; p < PORTS; p++)
		assert(!N[n].port[p].isolated);
}

static void test_fibre_cut_and_back(bool carrier_stays)
{
	uint64_t t;
	int w;

	setup(1, ZMESH_BH_MODE_AUTO);
	w = wire(0, 0, 1, 0);
	N[1].port[0].keep_carrier = carrier_stays;
	run(120000);
	assert(STATE(1) == ZMESH_BH_WIRED && N[1].ups == 0);
	W[w].cut = true;
	t = now;
	while (STATE(1) != ZMESH_BH_ACTIVE && now < t + 90000U)
		step();
	assert(STATE(1) == ZMESH_BH_ACTIVE);
	assert(now - t <= (carrier_stays ? 60000U : 30000U));
	assert(N[1].port[0].isolated);		/* the fibre stays closed */
	assert(N[1].mesh_iso);
	run(200000);
	assert(STATE(1) == ZMESH_BH_ACTIVE);
	W[w].cut = false;
	t = now;
	while (STATE(1) != ZMESH_BH_WIRED && now < t + 10000U)
		step();
	assert(STATE(1) == ZMESH_BH_WIRED && now - t <= 1000U);
	run(5000);
	clean(1);
	/* Again, with a flapping fibre */
	for (int i = 0; i < 40; i++) {
		W[w].cut = !W[w].cut;
		run(700U + 1300U * (unsigned int)i);
	}
	W[w].cut = false;
	run(60000);
	assert(STATE(1) == ZMESH_BH_WIRED);
	clean(1);
	assert(loops == 0);
}

/* zmeshd stopped, the fibre works: nothing may be closed or attached */
static void test_controller_silent(void)
{
	setup(1, ZMESH_BH_MODE_AUTO);
	(void)wire(0, 0, 1, 0);
	run(60000);
	ctrl_silent = true;
	for (int i = 0; i < 40000; i++) {
		step();
		assert(!N[1].port[0].isolated && !N[1].attached);
	}
	assert(N[1].attaches == 0 && N[1].ups > 0);
	ctrl_silent = false;
	run(20000);
	assert(STATE(1) == ZMESH_BH_WIRED);
	clean(1);
	assert(loops == 0);
}

/* The way through the mesh does not work: no conclusion from missing echoes */
static void test_no_mesh_path(void)
{
	int w;

	setup(1, ZMESH_BH_MODE_AUTO);
	w = wire(0, 0, 1, 0);
	run(60000);
	mesh_broken = true;
	W[w].cut = true;
	run(300000);
	assert(STATE(1) == ZMESH_BH_LISTEN && N[1].attaches == 0);
	assert(!N[1].port[0].isolated && !N[1].port[1].isolated);
	mesh_broken = false;
	run(20000);
	assert(STATE(1) == ZMESH_BH_ACTIVE);
	mesh_broken = true;
	run(40000);
	assert(STATE(1) == ZMESH_BH_LISTEN && !N[1].attached);
	mesh_broken = false;
	W[w].cut = false;
	run(12000);
	assert(STATE(1) == ZMESH_BH_WIRED);
	run(1000);
	clean(1);
	assert(loops == 0);
}

/* A client port opens after the test, a cable to the controller never does */
static void test_ports(void)
{
	int w;

	setup(1, ZMESH_BH_MODE_WIRELESS);
	run(15000);
	assert(STATE(1) == ZMESH_BH_ACTIVE);
	assert(N[1].port[1].isolated && N[1].port[2].isolated);
	N[1].port[1].keep_carrier = true;	/* a PC */
	run(1000);
	assert(N[1].port[1].isolated);
	run(3000);
	assert(!N[1].port[1].isolated);
	w = wire(0, 2, 1, 2);
	run(20000);
	assert(N[1].port[2].isolated && STATE(1) == ZMESH_BH_ACTIVE);
	/* The switch behind lan1 keeps the carrier and gets a cable to the controller */
	assert(loops == 0);
	N[1].port[1].wire = -1;
	(void)wire(0, 3, 1, 1);
	run(ZMESH_BH_PROBE_MS + 500U);
	assert(N[1].port[1].isolated);
	assert(loops > 0 && loops * STEP / 2U <= 1000U);	/* the one known gap */
	loops = 0;
	run(30000);
	assert(N[1].port[1].isolated && loops == 0);
	(void)w;
}

/* A port is taken out and put back (network reload): the flag is lost */
static void test_flag_lost(void)
{
	int w;

	setup(1, ZMESH_BH_MODE_AUTO);
	w = wire(0, 0, 1, 0);
	run(20000);
	W[w].cut = true;
	run(40000);
	assert(STATE(1) == ZMESH_BH_ACTIVE);
	N[1].port[0].isolated = false;
	run(250);
	assert(STATE(1) == ZMESH_BH_LISTEN && !N[1].attached);
	run(20000);
	assert(STATE(1) == ZMESH_BH_ACTIVE && N[1].port[0].isolated);
	/* wifi reload removed mesh0 */
	N[1].mesh = N[1].attached = N[1].mesh_iso = false;
	run(20000);
	assert(STATE(1) == ZMESH_BH_ACTIVE && N[1].attached);
	/* new port */
	N[1].port[3].used = false;
	run(1000);
	N[1].port[3].used = true;
	N[1].port[3].isolated = false;
	run(250);
	assert(!N[1].attached);
	run(20000);
	assert(STATE(1) == ZMESH_BH_ACTIVE && N[1].port[3].isolated);
	assert(loops == 0);
}

/* Two or three slaves, each with its fibre, cables between them */
static void test_slaves(int n, uint8_t mode)
{
	int f[NODES] = { 0 }, c12, c23 = -1;
	uint32_t rnd = 12345;

	setup(n, mode);
	for (int i = 1; i <= n; i++)
		f[i] = wire(0, i, i, 0);
	run(60000);
	for (int i = 1; i <= n; i++)
		W[f[i]].cut = true;
	run(60000);
	for (int i = 1; i <= n; i++)
		assert(STATE(i) == ZMESH_BH_ACTIVE);
	c12 = wire(1, 1, 2, 1);
	if (n > 2)
		c23 = wire(2, 2, 3, 2);
	run(60000);
	assert(loops == 0);
	if (mode == ZMESH_BH_MODE_AUTO) {
		/* One of the two has mesh0, the other is wired to it */
		assert(STATE(1) == ZMESH_BH_ACTIVE && STATE(2) == ZMESH_BH_WIRED);
		assert(!N[1].port[1].isolated);
	}
	/* Pull and plug everything, at least 100 ms apart */
	for (int i = 0; i < 3000; i++) {
		int k;

		rnd = rnd * 1103515245U + 12345U;
		k = (int)((rnd >> 16) % 5U);
		if (k < n)
			W[f[k + 1]].cut = !W[f[k + 1]].cut;
		else if (k == 3)
			W[c12].cut = !W[c12].cut;
		else if (c23 >= 0)
			W[c23].cut = !W[c23].cut;
		run(100U + (rnd >> 20) % 40000U * ((rnd >> 18) & 1U));
		assert(loops == 0);
		if (i % 50 == 49) {
			/* Whatever is plugged in: everybody reaches the controller */
			run(150000);
			for (int m = 1; m <= n; m++) {
				if (now - N[m].ctrl_seen > 10000U)
					dump();
				assert(now - N[m].ctrl_seen <= 10000U);
			}
		}
	}
	for (int i = 1; i <= n; i++)
		W[f[i]].cut = false;
	W[c12].cut = true;
	if (c23 >= 0)
		W[c23].cut = true;
	run(120000);
	for (int i = 1; i <= n; i++) {
		if (mode == ZMESH_BH_MODE_AUTO) {
			assert(STATE(i) == ZMESH_BH_WIRED);
			clean(i);
		} else {
			assert(STATE(i) == ZMESH_BH_ACTIVE && N[i].port[0].isolated);
		}
	}
	assert(loops == 0);
}

static void test_settings(void)
{
	struct zmesh_bh_cfg c = conf(ZMESH_BH_MODE_AUTO), d;
	char path[] = "/tmp/zmesh-bh-test-XXXXXX";
	int fd = mkstemp(path);

	assert(fd >= 0);
	(void)close(fd);
	strcpy(c.mesh_id, "a \"quoted\" id=1");
	assert(!zmesh_bh_cfg_valid(&c));
	memset(c.mesh_id, 0, sizeof(c.mesh_id));
	strcpy(c.mesh_id, "a valid id=1");
	assert(zmesh_bh_cfg_save(path, &c) && zmesh_bh_cfg_load(path, &d));
	assert(memcmp(&c, &d, sizeof(c)) == 0);
	{
		struct stat st;

		assert(stat(path, &st) == 0 && (st.st_mode & 0777) == 0600);
	}
	c.channel = 52;		/* radar */
	assert(!zmesh_bh_cfg_valid(&c));
	c.channel = 36;
	strcpy(c.mesh_id, "two\nlines");
	assert(!zmesh_bh_cfg_valid(&c));
	c = conf(ZMESH_BH_MODE_AUTO);
	strcpy(c.key, "short");
	assert(!zmesh_bh_cfg_valid(&c));
	c.mode = ZMESH_BH_MODE_WIRED;
	assert(zmesh_bh_cfg_save(path, &c) && access(path, F_OK) != 0);
	assert(zmesh_bh_cfg_save(path, &c));

	/* Mode wired and unbind remove everything, new settings are used */
	for (int i = 0; i < 2; i++) {
		int w;

		setup(1, ZMESH_BH_MODE_AUTO);
		w = wire(0, 0, 1, 0);
		run(20000);
		W[w].cut = true;
		run(40000);
		assert(STATE(1) == ZMESH_BH_ACTIVE);
		c = conf(ZMESH_BH_MODE_AUTO);
		c.channel = 149;
		zmesh_bh_set_cfg(&N[1].bh, &c, now);
		assert(!N[1].attached && N[1].bh.cfg.channel == 149);
		run(20000);
		assert(STATE(1) == ZMESH_BH_ACTIVE);
		c.mode = ZMESH_BH_MODE_WIRED;
		if (i)
			zmesh_bh_stop(&N[1].bh, now);
		else
			zmesh_bh_set_cfg(&N[1].bh, &c, now);
		run(1000);
		assert(STATE(1) == ZMESH_BH_OFF && N[1].bh.cfg.key[0] == '\0');
		clean(1);
		run(100000);
		assert(STATE(1) == ZMESH_BH_OFF);
		assert(loops == 0);
	}
}

/* Port isolated by the user: neither opened nor changed */
static void test_user_isolated(void)
{
	setup(1, ZMESH_BH_MODE_WIRELESS);
	N[1].port[1].isolated = true;
	N[1].port[1].keep_carrier = true;
	run(40000);
	assert(STATE(1) == ZMESH_BH_ACTIVE && N[1].port[1].isolated);
	zmesh_bh_stop(&N[1].bh, now);
	assert(N[1].port[1].isolated && !N[1].port[2].isolated);
}

int main(int argc, char **argv)
{
	(void)argv;
	debug = argc > 1;
	test_settings();
	test_fibre_cut_and_back(false);
	test_fibre_cut_and_back(true);
	test_controller_silent();
	test_no_mesh_path();
	test_ports();
	test_flag_lost();
	test_user_isolated();
	test_slaves(2, ZMESH_BH_MODE_AUTO);
	test_slaves(3, ZMESH_BH_MODE_AUTO);
	test_slaves(2, ZMESH_BH_MODE_WIRELESS);
	test_slaves(3, ZMESH_BH_MODE_WIRELESS);
	printf("test_backhaul: OK\n");
	return 0;
}
