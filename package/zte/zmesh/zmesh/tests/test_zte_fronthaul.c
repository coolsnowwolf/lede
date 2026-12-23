/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_zte_fronthaul.c — zmeshd fronthaul table (zmeshd.json -> per-band BSS
 * lists, ACL) and the per-band multi-BSS WSC M2 built from it.
 */
#define ZMESHD_NO_MAIN 1
#include "../src/daemon/zmeshd_main.c"

#include <assert.h>

static void write_file_str(const char *path, const char *s)
{
	FILE *fp = fopen(path, "w");

	assert(fp != NULL);
	fputs(s, fp);
	fclose(fp);
}

/* WSC attribute @type of an M2 blob (plain attributes, not encrypted) */
static const uint8_t *m2_attr(const uint8_t *v, size_t len, uint16_t type, uint16_t *alen)
{
	size_t p = 0U;

	while (p + 4U <= len) {
		uint16_t t = (uint16_t)((v[p] << 8) | v[p + 1U]);
		uint16_t l = (uint16_t)((v[p + 2U] << 8) | v[p + 3U]);

		if (p + 4U + l > len)
			return NULL;
		if (t == type) {
			*alen = l;
			return v + p + 4U;
		}
		p += 4U + l;
	}
	return NULL;
}

static void test_config(const char *conf_path)
{
	struct zmeshd_state *st = zmeshd_state_alloc();
	struct zmesh_mod_host_api host;
	char *big;
	size_t off = 0U, cap = 64U * 1024U;
	unsigned int i;

	assert(st != NULL);
	write_file_str(conf_path,
		       "{\n"
		       "  \"ssid\": \"Home\",\n"
		       "  \"passphrase\": \"home-pass-24\",\n"
		       "  \"encryption\": \"psk2\",\n"
		       "  \"smart_connect\": false,\n"
		       "  \"ssid_5g\": \"Home-5G\",\n"
		       "  \"passphrase_5g\": \"home-pass-5g\",\n"
		       "  \"encryption_5g\": \"sae\",\n"
		       "  \"hidden\": 1,\n"
		       "  \"wifi5_compat\": 1,\n"
		       "  \"beacon_interval\": 300,\n"
		       "  \"guest_ssid\": \"Guest\",\n"
		       "  \"guest_key\": \"guestpass\",\n"
		       "  \"iot_ssid\": \"IoT\",\n"
		       "  \"iot_key\": \"short\",\n"
		       "  \"zte_acd\": 1,\n"
		       "  \"acl_mode\": \"deny\",\n"
		       "  \"acl_macs\": [\"02:00:00:00:00:01\", \"bogus\", \"02:00:00:00:00:02\"]\n"
		       "}\n");
	assert(load_json_config(st, conf_path));
	build_host_api(st, &host);
	assert(host.fronthaul == &st->fh);
	assert(host.is_controller);
	assert(st->fh.band[0].bss_count == 3U);
	assert(strcmp(st->fh.band[0].bss[0].ssid, "Home") == 0);
	assert(strcmp(st->fh.band[0].bss[0].passphrase, "home-pass-24") == 0);
	assert(st->fh.band[0].bss[0].akm_mask == ZMESH_AKM_PSK2);
	assert(st->fh.band[0].bss[0].hidden);
	assert(st->fh.band[0].bss[0].acl_policy == ZMESH_HOST_ACL_DENY);
	assert(strcmp(st->fh.band[0].bss[1].ssid, "Guest") == 0);
	assert(st->fh.band[0].bss[1].kind == ZMESH_HOST_BSS_GUEST);
	assert(st->fh.band[0].bss[1].akm_mask == ZMESH_AKM_PSK2);
	assert(!st->fh.band[0].bss[1].hidden);
	assert(st->fh.band[0].bss[1].acl_policy == ZMESH_HOST_ACL_OFF);
	assert(strcmp(st->fh.band[0].bss[2].ssid, "IoT") == 0);
	/* key under 8: the IoT AP is open, and the table holds no key for it */
	assert(st->fh.band[0].bss[2].akm_mask == ZMESH_AKM_OPEN);
	assert(st->fh.band[0].bss[2].passphrase[0] == '\0');
	assert(strcmp(st->fh.band[0].bss[1].passphrase, "guestpass") == 0);
	assert(st->fh.band[1].bss_count == 2U);
	assert(strcmp(st->fh.band[1].bss[0].ssid, "Home-5G") == 0);
	assert(strcmp(st->fh.band[1].bss[0].passphrase, "home-pass-5g") == 0);
	assert(st->fh.band[1].bss[0].akm_mask == ZMESH_AKM_SAE);
	assert(strcmp(st->fh.band[1].bss[1].ssid, "Guest") == 0);
	assert(st->fh.band[2].bss_count == 1U);
	assert(strcmp(st->fh.band[2].bss[0].ssid, "Home-5G") == 0);
	assert(st->fh.wifi5_compat && st->fh.beacon_int_ms == 300U);
	assert(st->fh.acl_cnt == 2U && st->fh.acl_cfg_cnt == 2U);

	/*
	 * Split band with the 5G/6G keys empty: sync-local-wifi.uc defaults
	 * (ssid + essid_suffix, ssid + "-6G", the 2.4G key and encryption)
	 */
	write_file_str(conf_path,
		       "{\n"
		       "  \"ssid\": \"Home\",\n"
		       "  \"passphrase\": \"home-pass-24\",\n"
		       "  \"encryption\": \"psk2\",\n"
		       "  \"smart_connect\": false,\n"
		       "  \"ssid_5g\": \"\",\n"
		       "  \"passphrase_5g\": \"\",\n"
		       "  \"encryption_5g\": \"\",\n"
		       "  \"essid_suffix\": \"_5\"\n"
		       "}\n");
	assert(load_json_config(st, conf_path));
	build_host_api(st, &host);
	assert(strcmp(st->fh.band[1].bss[0].ssid, "Home_5") == 0);
	assert(strcmp(st->fh.band[1].bss[0].passphrase, "home-pass-24") == 0);
	assert(st->fh.band[1].bss[0].akm_mask == ZMESH_AKM_PSK2);
	assert(strcmp(st->fh.band[2].bss[0].ssid, "Home-6G") == 0);

	/* Open split-band 5G and a too short guest key: open, and no key in the table */
	write_file_str(conf_path,
		       "{\n"
		       "  \"ssid\": \"Home\",\n"
		       "  \"passphrase\": \"home-pass-24\",\n"
		       "  \"encryption\": \"psk2\",\n"
		       "  \"smart_connect\": false,\n"
		       "  \"ssid_5g\": \"Home-5G\",\n"
		       "  \"passphrase_5g\": \"\",\n"
		       "  \"encryption_5g\": \"none\",\n"
		       "  \"guest_ssid\": \"Guest\",\n"
		       "  \"guest_key\": \"short\"\n"
		       "}\n");
	assert(load_json_config(st, conf_path));
	build_host_api(st, &host);
	assert(strcmp(st->fh.band[0].bss[0].passphrase, "home-pass-24") == 0);
	assert(st->fh.band[1].bss[0].akm_mask == ZMESH_AKM_OPEN);
	assert(st->fh.band[1].bss[0].passphrase[0] == '\0');
	assert(st->fh.band[1].bss[1].akm_mask == ZMESH_AKM_OPEN);
	assert(st->fh.band[1].bss[1].passphrase[0] == '\0');

	/* Reload with the keys gone (smart connect, no guest/iot/acl): cleared */
	write_file_str(conf_path,
		       "{\n"
		       "  \"ssid\": \"Home\",\n"
		       "  \"passphrase\": \"home-pass-24\",\n"
		       "  \"smart_connect\": true,\n"
		       "  \"ssid_5g\": \"Home-5G\",\n"
		       "  \"guest_ssid\": \"\",\n"
		       "  \"iot_ssid\": \"\",\n"
		       "  \"acl_mode\": \"allow\",\n"
		       "  \"acl_macs\": []\n"
		       "}\n");
	assert(load_json_config(st, conf_path));
	build_host_api(st, &host);
	assert(host.fronthaul == NULL);	/* no zte_acd key: modules get no table */
	assert(st->fh.band[0].bss_count == 1U && st->fh.band[1].bss_count == 1U);
	assert(strcmp(st->fh.band[1].bss[0].ssid, "Home") == 0);
	assert(!st->fh.band[0].bss[0].hidden);
	/* allow with an empty list would lock everyone out: policy stays off */
	assert(st->fh.band[0].bss[0].acl_policy == ZMESH_HOST_ACL_OFF);
	assert(st->fh.acl_cnt == 0U && st->fh.beacon_int_ms == 100U);

	/* 400 MACs (> 8 KiB file): 256 held, 400 counted; keys after the list still read */
	big = malloc(cap);
	assert(big);
	off += (size_t)snprintf(big + off, cap - off, "{\n  \"acl_mode\": \"allow\",\n  \"acl_macs\": [");
	for (i = 0U; i < 400U; ++i)
		off += (size_t)snprintf(big + off, cap - off, "%s\"02:00:00:00:%02x:%02x\"",
					i ? ", " : "", (i >> 8) & 0xFFU, i & 0xFFU);
	off += (size_t)snprintf(big + off, cap - off,
				"],\n  \"ssid\": \"AfterList\",\n  \"hidden\": 1\n}\n");
	assert(off > 8192U);
	write_file_str(conf_path, big);
	free(big);
	assert(load_json_config(st, conf_path));
	build_host_api(st, &host);
	assert(st->fh.acl_cnt == ZMESH_HOST_ACL_MAX && st->fh.acl_cfg_cnt == 400U);
	assert(strcmp(st->intent.ssid, "AfterList") == 0);
	assert(st->fh.band[0].bss[0].hidden);
	assert(st->fh.band[0].bss[0].acl_policy == ZMESH_HOST_ACL_ALLOW);

	/* peer_admitted: gate rules without side effects */
	{
		const uint8_t m[6] = { 0x02, 0x00, 0x00, 0x00, 0x77, 0x01 };

		assert(host.peer_admitted == host_peer_admitted);
		st->wps_gate = true;
		st->pair_until_ms = 0ULL;
		st->trusted_port_count = 0U;
		assert(!host.peer_admitted(st, m));
		assert(!enrolled_has(st, m));
		st->pair_until_ms = zmesh_mono_ms() + 60000ULL;
		assert(host.peer_admitted(st, m));
		assert(!enrolled_has(st, m));	/* no enrolment as a side effect */
		st->pair_until_ms = 0ULL;
		enrolled_add(st, m);
		assert(host.peer_admitted(st, m));
		enrolled_remove(st, m);
		st->wps_gate = false;
		assert(host.peer_admitted(st, m));
	}

	/* stock ZTE peer detection for the per-band M2 */
	{
		const uint8_t m[6] = { 0x02, 0x00, 0x00, 0x00, 0x77, 0x02 };
		uint8_t buf[64];
		struct zmesh_tlv_index ti;
		struct zmesh_cmdu_hdr hd;
		struct zmesh_cmdu_writer w;
		const uint8_t zoui[3] = { 0x00, 0x19, 0xC6 };
		size_t bl = 0U;

		(void)snprintf(st->wsc_sess.peer_vendor, sizeof(st->wsc_sess.peer_vendor), "ZTE");
		assert(wsc_peer_is_zte(st, m, NULL));
		(void)snprintf(st->wsc_sess.peer_vendor, sizeof(st->wsc_sess.peer_vendor), "Other");
		assert(!wsc_peer_is_zte(st, m, NULL));
		zmesh_cmdu_init(&w, buf, sizeof(buf), ZMESH_CMDU_AP_AUTOCFG_WSC, 1U, 0x80U);
		assert(zmesh_cmdu_put_vendor_tlv(&w, zoui, (const uint8_t *)"ZML2xx", 6U) == ZMESH_OK);
		assert(zmesh_cmdu_finish(&w, &bl) == ZMESH_OK);
		assert(zmesh_cmdu_parse(buf, bl, &hd, &ti) == ZMESH_OK);
		assert(!wsc_peer_is_zte(st, m, &ti));	/* ZWRT ZML2 is not stock ZTE */
		zmesh_cmdu_init(&w, buf, sizeof(buf), ZMESH_CMDU_AP_AUTOCFG_WSC, 1U, 0x80U);
		assert(zmesh_cmdu_put_vendor_tlv(&w, zoui, (const uint8_t *)"\x02\x00\x09\x40", 4U) == ZMESH_OK);
		assert(zmesh_cmdu_finish(&w, &bl) == ZMESH_OK);
		assert(zmesh_cmdu_parse(buf, bl, &hd, &ti) == ZMESH_OK);
		assert(wsc_peer_is_zte(st, m, &ti));
		memset(&st->nodes[0], 0, sizeof(st->nodes[0]));
		memcpy(st->nodes[0].al_mac, m, 6U);
		(void)snprintf(st->nodes[0].vendor, sizeof(st->nodes[0].vendor), "ZTE");
		st->node_count = 1U;
		assert(wsc_peer_is_zte(st, m, NULL));
		st->node_count = 0U;
	}

	/*
	 * Per-band M2 intents on a split-band 5G M1: Guest keeps its own SSID
	 * (split_band cleared, so the M2 builder does not swap in ssid_5g)
	 */
	{
		struct zmesh_wsc_session *enr = calloc(1U, sizeof(*enr));
		struct zmesh_intent_ir out;
		uint8_t m1[1536], *tl = malloc(2560U);
		uint8_t al[6] = { 0x02, 0x00, 0x00, 0x00, 0x16, 0x25 };
		uint8_t ruid[6] = { 0x02, 0x00, 0x00, 0x00, 0x16, 0x26 };
		size_t m1_len = 0U, tl_len = 0U, p;
		struct zmesh_cmdu_hdr hdr;
		struct zmesh_tlv_index tlvs;
		const struct zmesh_tlv_span *wsc;
		const char *want[2] = { "Split-5G", "Guest5" };
		unsigned int n, k = 0U;

		assert(enr && tl);
		st->intent.split_band = true;
		(void)snprintf(st->intent.ssid, sizeof(st->intent.ssid), "Split");
		(void)snprintf(st->intent.ssid_5g, sizeof(st->intent.ssid_5g), "Split-5G");
		(void)snprintf(st->intent.passphrase_5g, sizeof(st->intent.passphrase_5g), "split-5g-pass");
		fh_bss_set(&st->fh_cfg.guest, "Guest5", "guest-pass-5", ZMESH_AKM_PSK2,
			   ZMESH_HOST_BSS_GUEST);
		st->fh_cfg.iot.ssid[0] = '\0';
		n = wsc_band_intents(st, 1U, st->m2_intents);
		assert(n == 2U);
		assert(!st->m2_intents[0].split_band && !st->m2_intents[1].split_band);
		assert(zmesh_wsc_build_m1_cmdu(enr, al, ruid, 11U, NULL, m1, sizeof(m1), &m1_len) == ZMESH_OK);
		assert(zmesh_cmdu_parse(m1, m1_len, &hdr, &tlvs) == ZMESH_OK);
		wsc = zmesh_tlv_find(&tlvs, ZMESH_TLV_WSC);
		assert(wsc && zmesh_wsc_parse_m1_tlv(wsc->val, wsc->len, &st->wsc_sess) == ZMESH_OK);
		st->wsc_sess.peer_rf_bands = 0x02U;	/* stock single-band 5G M1 */
		/* stock M1 Manufacturer: "ZTE" padded with NULs on the wire */
		(void)snprintf(st->wsc_sess.peer_vendor, sizeof(st->wsc_sess.peer_vendor), "ZTE");
		/* zte_acd off: no multi-BSS M2, the caller sends the single-TLV one */
		{
			uint64_t tx = st->net.tx_frames;

			st->fh_cfg.zte_acd = false;
			assert(!wsc_m2_per_band(st, al, ruid, 11U, &tlvs));
			assert(st->net.tx_frames == tx);
			st->fh_cfg.zte_acd = true;
			assert(wsc_m2_per_band(st, al, ruid, 11U, &tlvs));
			assert(st->net.tx_frames > tx);
			/* it wiped the intents */
			assert(wsc_band_intents(st, 1U, st->m2_intents) == n);
		}
		assert(zmesh_wsc_build_m2_tlvs(&st->wsc_sess, ruid, st->m2_intents, n, 0x02U,
					       NULL, tl, 2560U, &tl_len) == ZMESH_OK);
		p = 9U;
		while (p + 3U <= tl_len && tl[p] == ZMESH_TLV_WSC) {
			uint16_t l = (uint16_t)((tl[p + 1] << 8) | tl[p + 2]), ml = 0U;
			const uint8_t *mf = m2_attr(tl + p + 3U, l, 0x1021U, &ml);

			/* no Manufacturer given: "ZWRT" */
			assert(mf && ml == 4U && memcmp(mf, "ZWRT", 4U) == 0);
			memset(&out, 0, sizeof(out));
			assert(zmesh_wsc_parse_m2_tlv(enr, tl + p + 3U, l, &out) == ZMESH_OK);
			assert(k < 2U && strcmp(out.ssid, want[k]) == 0);
			k++;
			p += 3U + l;
		}
		assert(k == 2U);

		/* zte_acd on: every per-band M2 echoes the agent's Manufacturer */
		assert(wsc_m2_manufacturer(st) != NULL &&
		       strcmp(wsc_m2_manufacturer(st), "ZTE") == 0);
		assert(zmesh_wsc_build_m2_tlvs(&st->wsc_sess, ruid, st->m2_intents, n, 0x02U,
					       wsc_m2_manufacturer(st), tl, 2560U, &tl_len) == ZMESH_OK);
		p = 9U;
		k = 0U;
		while (p + 3U <= tl_len && tl[p] == ZMESH_TLV_WSC) {
			uint16_t l = (uint16_t)((tl[p + 1] << 8) | tl[p + 2]), ml = 0U;
			const uint8_t *mf = m2_attr(tl + p + 3U, l, 0x1021U, &ml);

			assert(mf && ml == 3U && memcmp(mf, "ZTE", 3U) == 0);
			memset(&out, 0, sizeof(out));
			assert(zmesh_wsc_parse_m2_tlv(enr, tl + p + 3U, l, &out) == ZMESH_OK);
			assert(k < 2U && strcmp(out.ssid, want[k]) == 0);
			k++;
			p += 3U + l;
		}
		assert(k == 2U);
		/* an M1 without Manufacturer keeps "ZWRT" */
		st->wsc_sess.peer_vendor[0] = '\0';
		assert(wsc_m2_manufacturer(st) == NULL);
		/* the single-TLV M2 of other agents never changes */
		{
			uint8_t *c = malloc(2048U);
			size_t cl = 0U;
			struct zmesh_cmdu_hdr ch;
			struct zmesh_tlv_index ct;
			const struct zmesh_tlv_span *cw;
			const uint8_t *mf;
			uint16_t ml = 0U;

			assert(c != NULL);
			(void)snprintf(st->wsc_sess.peer_vendor, sizeof(st->wsc_sess.peer_vendor), "ZTE");
			assert(zmesh_wsc_build_m2_cmdu(&st->wsc_sess, ruid, &st->m2_intents[0], 12U, NULL,
						       c, 2048U, &cl) == ZMESH_OK);
			assert(zmesh_cmdu_parse(c, cl, &ch, &ct) == ZMESH_OK);
			cw = zmesh_tlv_find(&ct, ZMESH_TLV_WSC);
			assert(cw != NULL);
			mf = m2_attr(cw->val, cw->len, 0x1021U, &ml);
			assert(mf && ml == 4U && memcmp(mf, "ZWRT", 4U) == 0);
			free(c);
		}
		st->fh_cfg.zte_acd = false;
		zmesh_wsc_session_clear(enr);
		zmesh_wsc_session_clear(&st->wsc_sess);
		free(enr);
		free(tl);
	}

	/* zte_acd key: off unless set, a reload clears it */
	load_fronthaul_config(st, "{ \"zte_acd\": 1 }");
	assert(st->fh_cfg.zte_acd);
	load_fronthaul_config(st, "{ \"zte_acd\": 0 }");
	assert(!st->fh_cfg.zte_acd);
	load_fronthaul_config(st, "{ \"zte_acd\": 1 }");
	load_fronthaul_config(st, "{ }");
	assert(!st->fh_cfg.zte_acd);

	zmeshd_state_free(st);
	printf("[PASS] zmeshd.json fronthaul: per-band, Guest/IoT, ACL count, reload clears\n");
}

/*
 * A valid ACD query of a known stock agent through the whole receive path:
 * zte_acd off sends nothing at all, on sends the one reply.
 */
static void test_acd_gate(const char *conf_path)
{
	struct zmeshd_state *st = zmeshd_state_alloc();
	const uint8_t al[6] = { 0x02, 0x00, 0x00, 0x00, 0x16, 0x45 };
	/* 1905 vendor CMDU: band config, SSID 0 and ACL query for 2.4G and 5G */
	uint8_t q[] = { 0x00, 0x00, 0x00, 0x04, 0x00, 0x01, 0x00, 0x80,
			0x0B, 0x00, 0x06, 0x00, 0x19, 0xC6, 0x01, 0x00, 0x00,
			0x00, 0x00, 0x00 };
	unsigned int on, i;

	assert(st != NULL);
	zmeshd_ir_register_builtins(&st->ir);
	memcpy(st->nodes[0].al_mac, al, 6U);
	(void)snprintf(st->nodes[0].vendor, sizeof(st->nodes[0].vendor), "ZTE");
	st->node_count = 1U;
	for (on = 0U; on < 2U; ++on) {
		write_file_str(conf_path, on ?
			       "{ \"ssid\": \"Home\", \"wps_gate_1905\": 0, \"zte_acd\": 1 }" :
			       "{ \"ssid\": \"Home\", \"wps_gate_1905\": 0, \"zte_acd\": 0 }");
		assert(load_json_config(st, conf_path));
		assert(!st->wps_gate);
		for (i = 0U; i < 6U; ++i) {
			struct zmesh_ir_event ev;
			uint64_t tx = st->net.tx_frames;

			memset(&ev, 0, sizeof(ev));
			q[5] = (uint8_t)(1U + i + 6U * on);	/* MID */
			q[15] = (uint8_t)(i & 1U);		/* band */
			q[16] = (uint8_t)(i >> 1);		/* msgtype */
			(void)process_rx_cmdu(st, al, st->net.local_mac, ZMESH_ETH_P_1905,
					      q, sizeof(q), &ev);
			assert(st->net.tx_frames == tx + on);
		}
	}
	zmeshd_state_free(st);
	printf("[PASS] ACD queries: ignored with zte_acd off, one reply each with it on\n");
}

static void test_m2_multi(void)
{
	struct zmesh_wsc_session *enr = calloc(1U, sizeof(*enr));
	struct zmesh_wsc_session *reg = calloc(1U, sizeof(*reg));
	uint8_t m1[1536], *tl = malloc(2560U);
	size_t m1_len = 0U, tl_len = 0U, p;
	uint8_t al[6] = { 0x02, 0x00, 0x00, 0x00, 0x16, 0x15 };
	uint8_t ruid[6] = { 0x02, 0x00, 0x00, 0x00, 0x16, 0x16 };
	struct zmesh_cmdu_hdr hdr;
	struct zmesh_tlv_index tlvs;
	const struct zmesh_tlv_span *wsc;
	struct zmesh_intent_ir in[3], out;
	const char *names[3] = { "Home", "Guest", "IoT" };
	unsigned int n = 0U, i;

	assert(enr && reg && tl);
	assert(zmesh_wsc_build_m1_cmdu(enr, al, ruid, 10U, NULL, m1, sizeof(m1), &m1_len) == ZMESH_OK);
	assert(zmesh_cmdu_parse(m1, m1_len, &hdr, &tlvs) == ZMESH_OK);
	wsc = zmesh_tlv_find(&tlvs, ZMESH_TLV_WSC);
	assert(wsc && zmesh_wsc_parse_m1_tlv(wsc->val, wsc->len, reg) == ZMESH_OK);
	memset(in, 0, sizeof(in));
	for (i = 0U; i < 3U; ++i) {
		(void)snprintf(in[i].ssid, sizeof(in[i].ssid), "%s", names[i]);
		(void)snprintf(in[i].passphrase, sizeof(in[i].passphrase), "pass-%u-xyz", i);
		in[i].akm_mask = ZMESH_AKM_PSK2;
	}
	assert(zmesh_wsc_build_m2_tlvs(reg, ruid, in, 3U, 0x01U, NULL, tl, 2560U, &tl_len) == ZMESH_OK);
	assert(tl_len > 1470U);  /* three BSS do not fit one frame: sent fragmented */
	/* Walk TLVs: radio id, 3 x WSC in order, EOM last */
	assert(tl[0] == ZMESH_TLV_AP_RADIO_ID && memcmp(tl + 3, ruid, 6U) == 0);
	p = 9U;
	while (p + 3U <= tl_len) {
		uint16_t l = (uint16_t)((tl[p + 1] << 8) | tl[p + 2]);

		assert(p + 3U + l <= tl_len);
		if (tl[p] == ZMESH_TLV_EOM) {
			assert(l == 0U && p + 3U == tl_len);
			break;
		}
		assert(tl[p] == ZMESH_TLV_WSC && l <= 768U);
		memset(&out, 0, sizeof(out));
		assert(zmesh_wsc_parse_m2_tlv(enr, tl + p + 3U, l, &out) == ZMESH_OK);
		assert(n < 3U && strcmp(out.ssid, names[n]) == 0);
		assert(strcmp(out.passphrase, in[n].passphrase) == 0);
		n++;
		p += 3U + l;
	}
	assert(n == 3U);
	/* no room -> error, not a short stream */
	assert(zmesh_wsc_build_m2_tlvs(reg, ruid, in, 3U, 0x01U, NULL, tl, 1200U, &tl_len) == ZMESH_ERR_NOSPC);
	zmesh_wsc_session_clear(enr);
	zmesh_wsc_session_clear(reg);
	free(enr);
	free(reg);
	free(tl);
	printf("[PASS] multi-BSS M2: one WSC TLV per BSS in table order, each verifies\n");
}

/* zmesh-agent, one M1 for 2.4G and 5G: one WSC TLV per band if it takes them */
static void test_m2_split(void)
{
	struct zmeshd_state *st = zmeshd_state_alloc();
	struct zmesh_wsc_session *enr = calloc(1U, sizeof(*enr));
	const uint8_t al[6] = { 0x02, 0x00, 0x00, 0x00, 0x16, 0x25 };
	const uint8_t ruid[6] = { 0x02, 0x00, 0x00, 0x00, 0x16, 0x26 };
	const char *want[2] = { "Home", "Home-5G" }, *key[2] = { "home-pass-2g", "home-pass-5g" };
	struct zmesh_ext_caps_msg caps;
	struct zmesh_cmdu_hdr hdr;
	struct zmesh_tlv_index tlvs;
	const struct zmesh_tlv_span *wsc;
	struct zmesh_intent_ir out;
	uint8_t m1[1536], rf[2], *m2 = malloc(4096U);
	size_t len = 0U;
	unsigned int per_band, n = 0U;
	uint16_t i;

	assert(st && enr && m2);
	st->intent.split_band = true;
	st->intent.akm_mask = ZMESH_AKM_PSK2;
	(void)snprintf(st->intent.ssid, sizeof(st->intent.ssid), "%s", want[0]);
	(void)snprintf(st->intent.passphrase, sizeof(st->intent.passphrase), "%s", key[0]);
	(void)snprintf(st->intent.ssid_5g, sizeof(st->intent.ssid_5g), "%s", want[1]);
	(void)snprintf(st->intent.passphrase_5g, sizeof(st->intent.passphrase_5g), "%s", key[1]);
	memset(&caps, 0, sizeof(caps));
	for (per_band = 0U; per_band < 2U; ++per_band) {
		caps.caps_bitmap = ZMESH_EXT_CAP_WSC_M1M2 |
				   (per_band ? ZMESH_EXT_CAP_WSC_PER_BAND : 0U);
		assert(zmesh_wsc_build_m1_cmdu(enr, al, ruid, 31U, &caps, m1, sizeof(m1),
					       &len) == ZMESH_OK);
		assert(zmesh_cmdu_parse(m1, len, &hdr, &tlvs) == ZMESH_OK);
		wsc = zmesh_tlv_find(&tlvs, ZMESH_TLV_WSC);
		assert(wsc && zmesh_wsc_parse_m1_tlv(wsc->val, wsc->len, &st->wsc_sess) == ZMESH_OK);
		assert(wsc_m2_split(st, &tlvs, st->m2_intents, rf) == (per_band != 0U));
	}
	/* Same names on both bands: one TLV */
	st->intent.split_band = false;
	assert(!wsc_m2_split(st, &tlvs, st->m2_intents, rf));
	st->intent.split_band = true;
	assert(wsc_m2_split(st, &tlvs, st->m2_intents, rf));
	assert(rf[0] == 0x01U && rf[1] == 0x02U);
	assert(zmesh_wsc_build_m2_multi_cmdu(&st->wsc_sess, ruid, st->m2_intents, rf, 2U, 31U,
					     NULL, m2, 4096U, &len) == ZMESH_OK);
	assert(len <= 1500U && zmesh_cmdu_parse(m2, len, &hdr, &tlvs) == ZMESH_OK);
	for (i = 0U; i < tlvs.count; ++i) {
		const uint8_t *b;
		uint16_t bl = 0U;

		if (tlvs.items[i].type != ZMESH_TLV_WSC)
			continue;
		assert(n < 2U);
		b = m2_attr(tlvs.items[i].val, tlvs.items[i].len, 0x103CU, &bl);
		assert(b && bl == 1U && b[0] == rf[n]);
		memset(&out, 0, sizeof(out));
		assert(zmesh_wsc_parse_m2_tlv(enr, tlvs.items[i].val, tlvs.items[i].len,
					      &out) == ZMESH_OK);
		assert(strcmp(out.ssid, want[n]) == 0 && strcmp(out.passphrase, key[n]) == 0);
		n++;
	}
	assert(n == 2U);
	zmesh_wsc_session_clear(enr);
	free(enr);
	free(m2);
	zmeshd_state_free(st);
	printf("[PASS] M2 for zmesh-agent: one WSC TLV per band with different names\n");
}

int main(void)
{
	char root[128], conf_path[180];

	(void)snprintf(root, sizeof(root), "/tmp/zmesh-fh-%ld", (long)getpid());
	(void)mkdir(root, 0700);
	(void)snprintf(conf_path, sizeof(conf_path), "%s/zmeshd.json", root);
	assert(setenv("ZMESH_STATE_DIR", root, 1) == 0);
	test_config(conf_path);
	test_acd_gate(conf_path);
	test_m2_multi();
	test_m2_split();
	(void)unlink(conf_path);
	(void)snprintf(conf_path, sizeof(conf_path), "%s/enrolled", root);
	(void)unlink(conf_path);
	(void)rmdir(root);
	printf("ALL FRONTHAUL TESTS PASSED\n");
	return 0;
}
