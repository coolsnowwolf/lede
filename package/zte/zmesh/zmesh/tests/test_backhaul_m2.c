/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_backhaul_m2.c - who gets the wireless backhaul settings: admitted nodes
 * that say they can use them, inside the encrypted part of their M2.
 */
#define ZMESHD_NO_MAIN 1
#define zmeshd_net_send_l2 test_send_l2
#include "../src/daemon/zmeshd_main.c"

#include <assert.h>

#define ID30  "123456789012345678901234567890"
#define ID32  ID30 "12"
#define KEY63 "abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijk"

static uint8_t g_m2[1600];
static size_t g_m2_len;
static char g_dir[64], g_conf[96];

zmesh_err_t test_send_l2(struct zmeshd_net *net, const uint8_t dst[6], uint16_t type,
			 const uint8_t *p, size_t len)
{
	(void)net;
	(void)dst;
	(void)type;
	if (len > 4U && p[3] == ZMESH_CMDU_AP_AUTOCFG_WSC) {
		assert(len <= 1500U);
		memcpy(g_m2, p, len);
		g_m2_len = len;
	}
	return ZMESH_OK;
}

static bool contains(const void *buf, size_t len, const char *s)
{
	size_t n = strlen(s);

	for (size_t i = 0U; i + n <= len; ++i)
		if (memcmp((const uint8_t *)buf + i, s, n) == 0)
			return true;
	return false;
}

static void load(struct zmeshd_state *st, const char *wifi, const char *policy, int ch,
		 const char *id, const char *key)
{
	FILE *fp = fopen(g_conf, "w");

	assert(fp);
	fprintf(fp, "{ %s,\n\"backhaul_policy\": \"%s\", \"backhaul_channel\": %d,\n"
		"\"mesh_id\": \"%s\", \"mesh_key\": \"%s\" }\n", wifi, policy, ch, id, key);
	fclose(fp);
	assert(load_json_config(st, g_conf));
	renew_profile_loaded(st);
}

/* Sends an M1 of node n; number of M2s in the answer, *bh: how many of them have the key */
static int ask(struct zmeshd_state *st, uint8_t n, uint32_t cap, const char *key, int *bh)
{
	const uint8_t mac[6] = { 0x02, 0, 0, 0, 0, n };
	struct zmesh_wsc_session *enr = calloc(1U, sizeof(*enr));
	struct zmesh_ext_caps_msg caps = { .role = (uint8_t)ZMESH_ROLE_AGENT, .caps_bitmap = cap };
	struct zmesh_tlv_index tlvs;
	struct zmesh_cmdu_hdr hdr;
	struct zmesh_intent_ir got;
	uint8_t buf[1500];
	size_t len = 0U, i;
	int cnt = 0;

	assert(enr);
	assert(zmesh_wsc_build_m1_cmdu(enr, mac, mac, 1U, &caps, buf, sizeof(buf), &len) == ZMESH_OK);
	g_m2_len = 0U;
	*bh = 0;
	(void)process_rx_cmdu(st, mac, st->net.local_mac, ZMESH_ETH_P_1905, buf, len, NULL);
	if (g_m2_len) {
		assert(zmesh_cmdu_parse(g_m2, g_m2_len, &hdr, &tlvs) == ZMESH_OK);
		assert(!contains(g_m2, g_m2_len, key));
		for (i = 0U; i < tlvs.count; ++i) {
			if (tlvs.items[i].type != ZMESH_TLV_WSC)
				continue;
			assert(zmesh_wsc_parse_m2_tlv(enr, tlvs.items[i].val, tlvs.items[i].len,
						      &got) == ZMESH_OK);
			assert(got.ssid[0]);
			cnt++;
			*bh += contains(enr->scratch, sizeof(enr->scratch), key);
		}
	}
	/* Nothing of it stays in the daemon's session */
	assert(!contains(&st->wsc_sess, sizeof(st->wsc_sess), key));
	free(enr);
	return cnt;
}

int main(void)
{
	static const char one[] = "\"ssid\": \"Home\", \"passphrase\": \"pass-2g-1234\"";
	static const char two[] = "\"ssid\": \"" ID32 "\", \"passphrase\": \"" KEY63 "\","
				  "\"smart_connect\": 0, \"encryption\": \"sae-mixed\","
				  "\"ssid_5g\": \"5G" ID30 "\", \"passphrase_5g\": \"" KEY63 "\"";
	const uint32_t cap = ZMESH_EXT_CAP_BACKHAUL;
	const uint8_t n1[6] = { 0x02, 0, 0, 0, 0, 1 };
	struct zmeshd_state *st;
	int bh, i;

	(void)snprintf(g_dir, sizeof(g_dir), "/tmp/zmesh-bh-m2-%ld", (long)getpid());
	(void)snprintf(g_conf, sizeof(g_conf), "%s.json", g_dir);
	assert(setenv("ZMESH_STATE_DIR", g_dir, 1) == 0);
	st = zmeshd_state_alloc();
	assert(st);
	zmeshd_ir_register_builtins(&st->ir);
	st->net.l2_active = true;
	st->net.local_mac[0] = 0x02U;
	st->net.local_mac[5] = 0xFFU;

	/* Nothing set, or the old option of the same meaning: nobody gets anything */
	load(st, one, "", 36, "m", "secret-key");
	assert(!st->bh.present);
	enrolled_add(st, n1);
	assert(ask(st, 1U, cap, "secret-key", &bh) == 1 && bh == 0);

	load(st, one, "auto", 36, "m", "secret-key");
	assert(st->bh.present && st->bh.mode == ZMESH_BH_MODE_AUTO);
	assert(ask(st, 1U, cap, "secret-key", &bh) == 1 && bh == 1);
	/* An agent that does not know them, a node that is not admitted, gate off */
	assert(ask(st, 1U, 0U, "secret-key", &bh) == 1 && bh == 0);
	assert(ask(st, 2U, cap, "secret-key", &bh) == 0 && bh == 0);
	st->wps_gate = false;
	assert(ask(st, 2U, cap, "secret-key", &bh) == 1 && bh == 0);
	st->wps_gate = true;

	/* The longest values, also in an M2 per band: once, and it fits */
	load(st, two, "wireless", 161, ID32, KEY63 "Z");
	assert(st->bh.present && strlen(st->bh.key) == 63U);
	load(st, two, "wireless", 161, ID32, "0123456789" KEY63);
	assert(ask(st, 1U, cap, "0123456789abc", &bh) == 1 && bh == 1);
	assert(ask(st, 1U, cap | ZMESH_EXT_CAP_WSC_PER_BAND, "0123456789abc", &bh) == 2 && bh == 1);

	/* Radar channels, a short or no key: off */
	for (i = 52; i <= 144; i += 4) {
		load(st, one, "auto", i, "m", "secret-key");
		assert(!st->bh.present);
	}
	load(st, one, "auto", 36, "m", "short");
	assert(!st->bh.present);
	load(st, one, "auto", 36, "m", "");
	assert(!st->bh.present);

	/* A new key: only nodes that use it are asked to fetch it */
	load(st, one, "auto", 36, "m", "secret-key");
	assert(ask(st, 1U, cap, "secret-key", &bh) == 1);
	assert(st->node_renew[0].bands == ZMESH_RENEW_BANDS);
	load(st, one, "auto", 36, "m", "secret-key2");
	assert(st->node_renew[0].bands == 0U);
	assert(ask(st, 1U, 0U, "secret-key2", &bh) == 1);
	st->node_renew[0].bh = false;
	load(st, one, "wired", 36, "m", "secret-key2");
	assert(st->node_renew[0].bands == ZMESH_RENEW_BANDS);

	zmeshd_state_free(st);
	(void)unlink(g_conf);
	printf("[PASS] Wireless backhaul settings: only in the M2 of admitted nodes that use them\n");
	return 0;
}
