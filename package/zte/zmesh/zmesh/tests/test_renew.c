/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_renew.c - unicast AP-Autoconfig Renews to nodes that have not fetched
 * the current Wi-Fi profile: when they go out, to whom, and when they end.
 */
#define ZMESHD_NO_MAIN 1
#include "../src/daemon/zmeshd_main.c"

#include <assert.h>

static const uint8_t g_ctrl[6] = { 0x02, 0x00, 0x5E, 0x00, 0x00, 0x01 };
static char g_dir[64], g_conf[96];

static void write_conf(const char *body)
{
	FILE *fp = fopen(g_conf, "w");

	assert(fp);
	fputs(body, fp);
	fclose(fp);
}

/*
 * l2_fd is no socket: every send fails and counts in net.tx_errors, the
 * frame stays in net.tx_buf. renew_tick() must not care that it failed.
 */
static struct zmeshd_state *new_state(void)
{
	struct zmeshd_state *st = zmeshd_state_alloc();

	assert(st);
	zmeshd_ir_register_builtins(&st->ir);
	(void)snprintf(st->conf_path, sizeof(st->conf_path), "%s", g_conf);
	write_conf("{\"ssid\": \"Home\", \"passphrase\": \"pass-2g-1234\"}");
	assert(load_json_config(st, st->conf_path));
	st->net.l2_fd = open("/dev/null", O_WRONLY);
	assert(st->net.l2_fd >= 0);
	st->net.udp_fd = -1;
	st->net.l2_active = true;
	memcpy(st->net.local_mac, g_ctrl, 6U);
	renew_profile_loaded(st);
	return st;
}

static void mk_mac(uint8_t mac[6], uint8_t n)
{
	memset(mac, 0, 6U);
	mac[0] = 0x02U;
	mac[5] = n;
}

/* A Topology Discovery of agent n; ext: it is a zmesh-agent */
static void hear(struct zmeshd_state *st, uint8_t n, bool ext)
{
	struct zmesh_ext_caps_msg caps;
	uint8_t mac[6], buf[256];
	size_t len = 0U;

	mk_mac(mac, n);
	memset(&caps, 0, sizeof(caps));
	caps.role = (uint8_t)ZMESH_ROLE_AGENT;
	(void)snprintf(caps.backend_id, sizeof(caps.backend_id), "zwrt");
	assert(zmesh_1905_build_discovery(buf, sizeof(buf), &len, 1U, mac, mac,
					  ext ? &caps : NULL) == ZMESH_OK);
	(void)process_rx_cmdu(st, mac, ZMESH_1905_MCAST_MAC, ZMESH_ETH_P_1905, buf, len, NULL);
}

/*
 * WSC M1 of enrollee MAC @enr in a frame from agent n; rf: its RF Bands
 * attribute, 0 for none; zte: Manufacturer "ZTE".
 */
static void send_m1_rf(struct zmeshd_state *st, uint8_t n, uint8_t enr, uint8_t rf,
		       bool zte)
{
	const uint8_t attr[12] = { 0x10, 0x3C, 0x00, 0x01, rf,
				   0x10, 0x21, 0x00, 0x03, 'Z', 'T', 'E' };
	const size_t alen = zte ? 12U : 5U;
	struct zmesh_wsc_session *ws = calloc(1U, sizeof(*ws));
	uint8_t mac[6], emac[6], buf[1024];
	size_t len = 0U, i, l;

	assert(ws);
	mk_mac(mac, n);
	mk_mac(emac, enr);
	assert(zmesh_wsc_build_m1_cmdu(ws, emac, emac, 2U, NULL, buf, sizeof(buf), &len) == ZMESH_OK);
	for (i = ZMESH_1905_HDR_LEN; rf != 0U; i += 3U + l) {
		assert(i + 3U <= len && len + alen <= sizeof(buf));
		l = ((size_t)buf[i + 1U] << 8) | buf[i + 2U];
		if (buf[i] != ZMESH_TLV_WSC)
			continue;
		/* Append them to the WSC TLV */
		memmove(buf + i + 3U + l + alen, buf + i + 3U + l, len - (i + 3U + l));
		memcpy(buf + i + 3U + l, attr, alen);
		l += alen;
		buf[i + 1U] = (uint8_t)(l >> 8);
		buf[i + 2U] = (uint8_t)l;
		len += alen;
		break;
	}
	/* No socket: the M2 counts as sent */
	st->net.l2_active = false;
	(void)process_rx_cmdu(st, mac, g_ctrl, ZMESH_ETH_P_1905, buf, len, NULL);
	st->net.l2_active = true;
	free(ws);
}

static void send_m1(struct zmeshd_state *st, uint8_t n, uint8_t enr)
{
	send_m1_rf(st, n, enr, 0U, false);
}

static void enroll(struct zmeshd_state *st, uint8_t n)
{
	uint8_t mac[6];

	mk_mac(mac, n);
	enrolled_add(st, mac);
}

static uint8_t g_rf = ZMESH_RENEW_BANDS; /* bands the next Renews must be for */

/* One tick at @t; true when it sent Renews (one per band), which must be to agent n */
static bool tick(struct zmeshd_state *st, uint64_t t, uint8_t n)
{
	uint64_t before = st->net.tx_frames + st->net.tx_errors;
	const uint8_t *f = st->net.tx_buf;
	struct zmesh_tlv_index tlvs;
	struct zmesh_cmdu_hdr hdr;
	const struct zmesh_tlv_span *fb;
	uint8_t mac[6];

	renew_tick(st, t);
	if (st->net.tx_frames + st->net.tx_errors == before)
		return false;
	assert(st->net.tx_frames + st->net.tx_errors == before + (g_rf == ZMESH_RENEW_BANDS ? 2U : 1U));
	mk_mac(mac, n);
	assert(memcmp(f, mac, 6U) == 0);
	assert(memcmp(f + 6, g_ctrl, 6U) == 0);
	assert(f[14 + 2] == 0x00U && f[14 + 3] == ZMESH_CMDU_AP_AUTOCFG_RENEW);
	assert((f[14 + 7] & ZMESH_1905_FLAG_LAST_FRAG) != 0U);
	assert((f[14 + 7] & ZMESH_1905_FLAG_RELAY) == 0U);
	assert(zmesh_cmdu_parse(f + 14, 46U, &hdr, &tlvs) == ZMESH_OK);
	fb = zmesh_tlv_find(&tlvs, ZMESH_TLV_SUPPORTED_FREQ_BAND);
	assert(fb && fb->len == 1U);
	/* 5G goes last */
	assert(fb->val[0] == ((g_rf & ZMESH_RENEW_5G) != 0U ? ZMESH_1905_BAND_5G :
							    ZMESH_1905_BAND_24G));
	return true;
}

/*
 * Ticks every 500 ms in (*t, *t + ms]; returns how many Renews went to agent
 * n. Nodes that are online are heard all the time.
 */
static unsigned int run(struct zmeshd_state *st, uint64_t *t, uint64_t ms, uint8_t n)
{
	uint64_t end = *t + ms;
	unsigned int cnt = 0U;
	size_t i;

	while (*t < end) {
		*t += 500U;
		for (i = 0U; i < st->node_count; ++i) {
			if (st->nodes[i].online)
				st->nodes[i].last_seen_ms = *t;
		}
		if (tick(st, *t, n))
			cnt++;
	}
	return cnt;
}

static void set_online(struct zmeshd_state *st, bool on)
{
	size_t i;

	for (i = 0U; i < st->node_count; ++i)
		st->nodes[i].online = on;
}

static void state_done(struct zmeshd_state *st)
{
	(void)close(st->net.l2_fd);
	st->net.l2_fd = -1;
	st->net.l2_active = false;
	(void)unlink(st->enroll_path);
	zmeshd_state_free(st);
}

static void test_schedule(void)
{
	struct zmeshd_state *st = new_state();
	uint64_t t = zmesh_mono_ms();
	unsigned int i, n = 0U;
	char resp[512];

	/* zmesh-agent: 10 s, 30 s, 60 s, then every 5 min, ten in all */
	enroll(st, 0x11U);
	hear(st, 0x11U, true);
	assert(st->node_count == 1U && strcmp(st->nodes[0].proto_id, "zmesh_ext") == 0);
	assert(!tick(st, t, 0x11U));
	assert(run(st, &t, 9500U, 0x11U) == 0U);
	assert(run(st, &t, 500U, 0x11U) == 1U);
	assert(run(st, &t, 29500U, 0x11U) == 0U);
	assert(run(st, &t, 500U, 0x11U) == 1U);
	assert(run(st, &t, 59500U, 0x11U) == 0U);
	assert(run(st, &t, 500U, 0x11U) == 1U);
	assert(run(st, &t, 299500U, 0x11U) == 0U);
	assert(run(st, &t, 500U, 0x11U) == 1U);
	assert(run(st, &t, 7200000U, 0x11U) == 6U);

	/* Away while the profile changes: asked 10 s after it is back */
	set_online(st, false);
	write_conf("{\"ssid\": \"Home\", \"passphrase\": \"pass-away-1234\"}");
	rpc_handle_reload(st, resp, sizeof(resp));
	assert(run(st, &t, 3600000U, 0x11U) == 0U);
	set_online(st, true);
	assert(run(st, &t, 10000U, 0x11U) == 0U);
	assert(run(st, &t, 500U, 0x11U) == 1U);

	/* Silent, but not offline yet: that would use up the count for nothing */
	for (i = 0U; i < 240U; ++i) {
		t += 500U;
		if (tick(st, t, 0x11U))
			n++;
	}
	assert(n == 1U && st->node_renew[0].tries == 2U);
	assert(run(st, &t, 500U, 0x11U) == 1U);

	/* Its M1 ends it, also after another absence */
	send_m1(st, 0x11U, 0x11U);
	assert(st->wsc_handshakes == 1U);
	assert(run(st, &t, 7200000U, 0x11U) == 0U);
	set_online(st, false);
	assert(run(st, &t, 60000U, 0x11U) == 0U);
	set_online(st, true);
	assert(run(st, &t, 7200000U, 0x11U) == 0U);

	/* Reload of the same profile: nothing. Another one: asked again */
	rpc_handle_reload(st, resp, sizeof(resp));
	assert(run(st, &t, 3600000U, 0x11U) == 0U);
	write_conf("{\"ssid\": \"Home\", \"passphrase\": \"pass-new-5678\"}");
	rpc_handle_reload(st, resp, sizeof(resp));
	assert(run(st, &t, 11000U, 0x11U) == 1U);
	send_m1(st, 0x11U, 0x11U);
	assert(run(st, &t, 3600000U, 0x11U) == 0U);

	/* A sync RPC has sent the multicast Renew: who misses it is asked again */
	rpc_handle_sync(st, "{\"ssid\":\"Office\"}", resp, sizeof(resp));
	assert(strstr(resp, "\"ok\":true"));
	assert(run(st, &t, 10000U, 0x11U) == 0U);
	assert(run(st, &t, 500U, 0x11U) == 1U);
	send_m1(st, 0x11U, 0x11U);

	/* A sync of the names it has, or a change its M2 does not carry: nothing */
	rpc_handle_sync(st, "{\"ssid\":\"Office\"}", resp, sizeof(resp));
	assert(run(st, &t, 3600000U, 0x11U) == 0U);
	(void)snprintf(st->fh_cfg.guest.ssid, sizeof(st->fh_cfg.guest.ssid), "Guest");
	st->fh_cfg.hidden = true;
	renew_profile_loaded(st);
	assert(run(st, &t, 3600000U, 0x11U) == 0U);

	state_done(st);
	printf("[PASS] Renew again: schedule, end at the M1, new profile, back online\n");
}

/* Heard once a minute, so offline and online all the time: still bounded */
static void test_flapping(void)
{
	static const bool ext[2] = { false, true };
	static const unsigned int max[2] = { ZMESH_RENEW_TRIES_STD, ZMESH_RENEW_TRIES_EXT };
	unsigned int k, i, n;

	for (k = 0U; k < 2U; ++k) {
		struct zmeshd_state *st = new_state();
		uint64_t t = zmesh_mono_ms();

		enroll(st, 0x51U);
		hear(st, 0x51U, ext[k]);
		for (i = 0U, n = 0U; i < 1440U; ++i) {
			set_online(st, true);
			n += run(st, &t, 60500U, 0x51U);
			set_online(st, false);
			n += run(st, &t, 500U, 0x51U);
			/* The waits hold across the flaps */
			assert(i != 4U || n <= 4U);
		}
		assert(n == max[k]);
		state_done(st);
	}
	printf("[PASS] Renew again: a flapping node is not asked without end\n");
}

/* Stock ZTE: one M1 per band, so one band may be missing */
static void test_zte_bands(void)
{
	struct zmeshd_state *st = new_state();
	uint64_t t = zmesh_mono_ms();

	enroll(st, 0x61U);
	hear(st, 0x61U, false);

	/* Only 2.4G came: the 5G Renew again, three in all */
	assert(run(st, &t, 10500U, 0x61U) == 1U);
	send_m1_rf(st, 0x61U, 0x61U, ZMESH_RENEW_2G, true);
	assert(st->wsc_handshakes == 1U && st->node_renew[0].bands == ZMESH_RENEW_2G);
	g_rf = ZMESH_RENEW_5G;
	assert(run(st, &t, 7200000U, 0x61U) == 2U);

	/* New names; only 5G came: 2.4G again, both: done */
	(void)snprintf(st->intent.ssid, sizeof(st->intent.ssid), "Office");
	renew_profile_loaded(st);
	send_m1_rf(st, 0x61U, 0x61U, ZMESH_RENEW_5G, true);
	g_rf = ZMESH_RENEW_2G;
	assert(run(st, &t, 10500U, 0x61U) == 1U);
	send_m1_rf(st, 0x61U, 0x61U, ZMESH_RENEW_2G, true);
	assert(run(st, &t, 7200000U, 0x61U) == 0U);

	/* Without zte_acd its M2s carry no Guest: a new one is no reason to ask */
	g_rf = ZMESH_RENEW_BANDS;
	(void)snprintf(st->fh_cfg.guest.ssid, sizeof(st->fh_cfg.guest.ssid), "Guest");
	renew_profile_loaded(st);
	assert(run(st, &t, 7200000U, 0x61U) == 0U);
	/* With it they do, and so is every change of Guest after that */
	st->fh_cfg.zte_acd = true;
	renew_profile_loaded(st);
	assert(run(st, &t, 10500U, 0x61U) == 1U);
	send_m1_rf(st, 0x61U, 0x61U, ZMESH_RENEW_2G, true);
	send_m1_rf(st, 0x61U, 0x61U, ZMESH_RENEW_5G, true);
	assert(run(st, &t, 7200000U, 0x61U) == 0U);
	(void)snprintf(st->fh_cfg.guest.ssid, sizeof(st->fh_cfg.guest.ssid), "Visitors");
	renew_profile_loaded(st);
	assert(run(st, &t, 10500U, 0x61U) == 1U);
	state_done(st);

	/* An agent of another make answers a Renew for all its radios */
	st = new_state();
	enroll(st, 0x62U);
	hear(st, 0x62U, false);
	send_m1_rf(st, 0x62U, 0x62U, ZMESH_RENEW_2G, false);
	assert(run(st, &t, 7200000U, 0x62U) == 0U);
	state_done(st);
	printf("[PASS] Renew again: stock ZTE per band, Guest\n");
}

static void test_other_agents(void)
{
	struct zmeshd_state *st = new_state();
	uint64_t t = zmesh_mono_ms(), before;
	uint8_t to[3] = { 0U, 0U, 0U };
	size_t i;

	/* An agent of another make that never sends an M1: three */
	enroll(st, 0x21U);
	hear(st, 0x21U, false);
	assert(strcmp(st->nodes[0].proto_id, "easymesh") == 0);
	assert(run(st, &t, 7200000U, 0x21U) == 3U);

	/* One whose M1 names another MAC than its AL MAC is done with the M1 */
	(void)snprintf(st->intent.ssid, sizeof(st->intent.ssid), "Office");
	renew_profile_loaded(st);
	assert(run(st, &t, 11000U, 0x21U) == 1U);
	send_m1(st, 0x21U, 0x22U);
	assert(st->node_count == 2U);
	assert(run(st, &t, 7200000U, 0x21U) == 0U);
	state_done(st);

	/* Three at once: one per tick */
	st = new_state();
	t = zmesh_mono_ms();
	for (i = 0U; i < 3U; ++i) {
		enroll(st, (uint8_t)(0x31U + i));
		hear(st, (uint8_t)(0x31U + i), true);
	}
	renew_tick(st, t);
	for (i = 0U; i < 3U; ++i) {
		before = st->net.tx_frames + st->net.tx_errors;
		renew_tick(st, t + 10000U + 500U * i);
		assert(st->net.tx_frames + st->net.tx_errors == before + 2U);
		to[st->net.tx_buf[5] - 0x31U]++;
	}
	assert(to[0] == 1U && to[1] == 1U && to[2] == 1U);
	assert(!tick(st, t + 11500U, 0U));
	state_done(st);
	printf("[PASS] Renew again: agents that never answer, foreign M1 MAC, one per tick\n");
}

static void test_not_asked(void)
{
	struct zmeshd_state *st = new_state();
	uint64_t t = zmesh_mono_ms();
	uint8_t mac[6];
	char resp[512];

	/* Not enrolled: the gate would refuse its M1, also seen during pairing */
	hear(st, 0x41U, true);
	assert(run(st, &t, 3600000U, 0x41U) == 0U);
	st->pair_until_ms = zmesh_mono_ms() + 60000U;
	assert(host_peer_admitted(st, st->nodes[0].al_mac));
	assert(run(st, &t, 3600000U, 0x41U) == 0U);
	st->pair_until_ms = 0ULL;
	/* A refused M1 does not count */
	send_m1(st, 0x41U, 0x41U);
	assert(st->wsc_handshakes == 0U && st->node_renew[0].bands == 0U);
	/* Enrolled later (or gate off): asked, within one more wait */
	enroll(st, 0x41U);
	assert(run(st, &t, 10500U, 0x41U) == 1U);

	/* Role, no socket, a profile nobody has set */
	st->role = ZMESH_ROLE_AUTO;
	assert(run(st, &t, 600000U, 0x41U) == 0U);
	st->role = ZMESH_ROLE_CONTROLLER;
	st->net.l2_active = false;
	assert(run(st, &t, 600000U, 0x41U) == 0U);
	st->net.l2_active = true;
	(void)snprintf(st->intent.ssid, sizeof(st->intent.ssid), "ZMesh");
	st->intent.passphrase[0] = '\0';
	assert(run(st, &t, 600000U, 0x41U) == 0U);
	(void)snprintf(st->intent.ssid, sizeof(st->intent.ssid), "Home");

	/* Another controller, and nodes that do no WSC with us */
	st->nodes[0].role = ZMESH_ROLE_CONTROLLER;
	assert(run(st, &t, 600000U, 0x41U) == 0U);
	st->nodes[0].role = ZMESH_ROLE_AGENT;
	(void)snprintf(st->nodes[0].proto_id, sizeof(st->nodes[0].proto_id), "tplink_tpds");
	assert(run(st, &t, 600000U, 0x41U) == 0U);
	(void)snprintf(st->nodes[0].proto_id, sizeof(st->nodes[0].proto_id), "zmesh_ext");
	assert(run(st, &t, 10500U, 0x41U) == 1U);

	/* Unbind moves the state of the nodes behind it along */
	enroll(st, 0x42U);
	hear(st, 0x42U, true);
	send_m1(st, 0x42U, 0x42U);
	mk_mac(mac, 0x41U);
	rpc_handle_node_action(st, "{\"al_mac\":\"02:00:00:00:00:41\",\"action\":\"unbind\"}",
			       resp, sizeof(resp));
	assert(strstr(resp, "\"ok\":true"));
	assert(st->node_count == 1U && st->node_renew[0].bands == ZMESH_RENEW_BANDS);
	assert(host_is_node_unbound(st, mac));
	assert(run(st, &t, 600000U, 0x42U) == 0U);
	/* A new node in the freed slot starts afresh */
	enroll(st, 0x43U);
	hear(st, 0x43U, true);
	assert(st->node_count == 2U && st->node_renew[1].bands == 0U);
	assert(run(st, &t, 10500U, 0x43U) == 1U);

	state_done(st);
	printf("[PASS] Renew again: gate, pairing, role, other protocols, unbind\n");
}

/* The untouched profile is an open "ZMesh": no agent may get it */
static void test_profile_unset(void)
{
	struct zmeshd_state *st = new_state();
	uint64_t t = zmesh_mono_ms(), before;
	char resp[512];

	(void)snprintf(st->intent.ssid, sizeof(st->intent.ssid), "ZMesh");
	st->intent.passphrase[0] = '\0';
	renew_profile_loaded(st);
	enroll(st, 0x71U);
	hear(st, 0x71U, true);

	/* The node is known, but its M1 gets no answer */
	send_m1(st, 0x71U, 0x71U);
	assert(st->node_count == 1U && st->wsc_handshakes == 0U);
	assert(st->node_renew[0].bands == 0U);
	send_m1_rf(st, 0x71U, 0x71U, ZMESH_RENEW_2G, true);
	assert(st->wsc_handshakes == 0U);
	/* A sync sends the two multicast Renews and the FT state, no intent */
	before = st->net.tx_frames + st->net.tx_errors;
	rpc_handle_sync(st, "{}", resp, sizeof(resp));
	assert(st->net.tx_frames + st->net.tx_errors == before + 3U);
	assert(run(st, &t, 600000U, 0x71U) == 0U);

	/* A profile is set: asked, and answered from now on */
	write_conf("{\"ssid\": \"Home\", \"passphrase\": \"pass-2g-1234\"}");
	rpc_handle_reload(st, resp, sizeof(resp));
	assert(run(st, &t, 10500U, 0x71U) == 1U);
	send_m1(st, 0x71U, 0x71U);
	assert(st->wsc_handshakes == 1U && st->node_renew[0].bands == ZMESH_RENEW_BANDS);
	before = st->net.tx_frames + st->net.tx_errors;
	rpc_handle_sync(st, "{}", resp, sizeof(resp));
	assert(st->net.tx_frames + st->net.tx_errors == before + 4U);
	state_done(st);
	printf("[PASS] Untouched profile: no M2, no intent; asked again once it is set\n");
}

/* role=auto answers no M1, so it must not ask for one */
static void test_role_auto(void)
{
	struct zmeshd_state *st = new_state();
	uint16_t mid = st->mid_seq;

	st->role = ZMESH_ROLE_AUTO;
	assert(!broadcast_autocfg_renew(st));
	assert(st->mid_seq == mid);
	st->role = ZMESH_ROLE_CONTROLLER;
	(void)broadcast_autocfg_renew(st);
	assert(st->mid_seq == (uint16_t)(mid + 2U));
	state_done(st);
	printf("[PASS] role=auto: no Renew\n");
}

int main(void)
{
	(void)snprintf(g_dir, sizeof(g_dir), "/tmp/zmesh-renew.%d", (int)getpid());
	(void)snprintf(g_conf, sizeof(g_conf), "%s/zmeshd.json", g_dir);
	assert(mkdir(g_dir, 0700) == 0);
	assert(setenv("ZMESH_STATE_DIR", g_dir, 1) == 0);
	test_schedule();
	test_flapping();
	test_zte_bands();
	test_other_agents();
	test_not_asked();
	test_profile_unset();
	test_role_auto();
	(void)unlink(g_conf);
	(void)rmdir(g_dir);
	printf("test_renew: all passed\n");
	return 0;
}
