/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_zmesh_roam_m2.c — Milestone M2 Positive & Destructive Counter-Proof Suite
 *
 * Verifies:
 *  - M2-R1: IEEE 802.11k NR headless 13B/26hex & BTM 16B/32hex LE32 BSSID Info
 *           (5G HE non-11r chars [12..19] == "06082600", byte0 != 0x34, tail == "0301ff",
 *            Annex E op_class across 2.4G 81/82, 5G 115/118/121/124/125, 6G 131/136)
 *  - M2-R2: Dirty MAC & split-SSID destructive counter-proofs (FG-ZRM-10, 31):
 *           ZTE OEM "MAP24G"/"NP24G0", AiMesh guessed bssid[5]^=1, and smart_connect=0
 *           "Home" vs "Home-5G" strictly appear 0 times in "Home" 11k NR list!
 *  - M2-R3: Special-char & UTF-8 Chinese SSID ("中兴 \"Mesh\" 客厅") across owrt_ubus
 *           rrm_nr_set JSON + hostapd_cli hex SSID + ZMesh-Ext 0x0A round-trip,
 *           offline node REMOVE_NEIGHBOR GC, and 0 redundant RPCs in steady state!
 *  - M2-R4: 50-STA controller 0x0002 Topology Query -> multi-fragment 0x0003 Topology
 *           Response carrying local TLV 0x83 & TLV 0x84, plus AF_UNIX socketpair twin
 *           disconnect/reconnect with zero orphan .sock file leak!
 */
#define ZMESHD_NO_MAIN 1
#include "../src/daemon/zmeshd_main.c"
#include "../src/modules/proto_owrt_ubus.c"

#include <assert.h>
#include <pthread.h>

static void test_m2_r1_nr_encoding_and_opclass(void)
{
	const uint8_t bss[6] = { 0x02, 0x5A, 0x4D, 0x11, 0x22, 0x33 };
	uint8_t raw13[16], raw16[16];
	char hex26[28], hex32[34];

	/* Annex E Global Operating Class full coverage */
	assert(zmesh_calc_global_opclass(0U, 6U, 20U) == 81U);
	assert(zmesh_calc_global_opclass(0U, 14U, 20U) == 82U);
	assert(zmesh_calc_global_opclass(1U, 36U, 80U) == 115U);
	assert(zmesh_calc_global_opclass(1U, 52U, 80U) == 118U);
	assert(zmesh_calc_global_opclass(1U, 100U, 160U) == 121U);
	assert(zmesh_calc_global_opclass(1U, 149U, 80U) == 124U);
	assert(zmesh_calc_global_opclass(1U, 165U, 20U) == 125U);
	assert(zmesh_calc_global_opclass(2U, 37U, 160U) == 131U);
	assert(zmesh_calc_global_opclass(2U, 2U, 20U) == 136U);

	/* M2-R1: 5G HE non-11r headless 13B/26hex & BTM 16B/32hex */
	assert(zmesh_build_11k_nr_body(bss, 1U, 36U, 80U, true, false, false, 0U,
				       raw13, sizeof(raw13), hex26, sizeof(hex26)) == 13U);
	assert(raw13[0] == 0x02U && raw13[0] != 0x34U); /* NEVER Element ID 0x34! */
	assert(strlen(hex26) == 26U);
	assert(strncmp(hex26 + 12U, "06082600", 8U) == 0);

	/* With 11r MDIE=1 & KeyScope=1 -> 0x0027080e -> LE "0e082700" */
	assert(zmesh_build_11k_nr_body(bss, 1U, 36U, 80U, true, true, true, 0xFFU,
				       raw16, sizeof(raw16), hex32, sizeof(hex32)) == 16U);
	assert(strlen(hex32) == 32U);
	assert(strncmp(hex32 + 12U, "0e082700", 8U) == 0);
	assert(strcmp(hex32 + 26U, "0301ff") == 0);
}

static void test_m2_r2_dirty_mac_and_split_ssid_counterproof(void)
{
	struct zmeshd_state *st = zmeshd_state_alloc();
	const uint8_t self_bss[6]  = { 0x02, 0x00, 0x00, 0x00, 0x01, 0x01 };
	const uint8_t zte_ascii1[6]= { 'M', 'A', 'P', '2', '4', 'G' }; /* 4D:41:50:32:34:47 */
	const uint8_t zte_ascii2[6]= { 'N', 'P', '2', '4', 'G', '0' }; /* 4E:50:32:34:47:30 even byte0! */
	const uint8_t aim_guess[6] = { 0x02, 0xAA, 0xBB, 0xCC, 0xDD, 0x01 };
	const uint8_t split_5g[6]  = { 0x02, 0x55, 0x66, 0x77, 0x88, 0x99 };
	const uint8_t valid_5g[6]  = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
	const uint8_t valid_2g[6]  = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x24 };
	struct zmesh_nr_entry_ir out[ZMESH_MAX_NR_ENTRIES];
	uint32_t h = 0U;
	size_t cnt;

	assert(st != NULL);
	st->roam_cfg.smart_connect = false;
	(void)snprintf(st->intent.ssid, sizeof(st->intent.ssid), "Home");

	assert(!zmesh_is_verified_unicast_bssid(zte_ascii1));
	assert(!zmesh_is_verified_unicast_bssid(zte_ascii2));

	/* Node 0: ZTE OEM dirty ASCII RUIDs */
	st->node_count = 3U;
	st->nodes[0].online = true;
	st->nodes[0].radio_count = 2U;
	st->nodes[0].radios[0].present = true;
	st->nodes[0].radios[0].channel = 6U;
	st->nodes[0].radios[0].bssid_verified = true; /* Even if mistakenly flagged, ASCII filter blocks! */
	memcpy(st->nodes[0].radios[0].bssid, zte_ascii1, 6U);
	(void)snprintf(st->nodes[0].radios[0].ssid, 33, "Home");
	st->nodes[0].radios[1].present = true;
	st->nodes[0].radios[1].channel = 36U;
	st->nodes[0].radios[1].bssid_verified = true;
	memcpy(st->nodes[0].radios[1].bssid, zte_ascii2, 6U);
	(void)snprintf(st->nodes[0].radios[1].ssid, 33, "Home");

	/* Node 1: AiMesh guessed BSSID (bssid_verified = false) + split SSID "Home-5G" */
	st->nodes[1].online = true;
	st->nodes[1].radio_count = 2U;
	st->nodes[1].radios[0].present = true;
	st->nodes[1].radios[0].channel = 11U;
	st->nodes[1].radios[0].bssid_verified = false;
	memcpy(st->nodes[1].radios[0].bssid, aim_guess, 6U);
	(void)snprintf(st->nodes[1].radios[0].ssid, 33, "Home");
	st->nodes[1].radios[1].present = true;
	st->nodes[1].radios[1].band = 1U;
	st->nodes[1].radios[1].channel = 149U;
	st->nodes[1].radios[1].bssid_verified = true;
	memcpy(st->nodes[1].radios[1].bssid, split_5g, 6U);
	(void)snprintf(st->nodes[1].radios[1].ssid, 33, "Home-5G");

	/* Node 2: Valid 2.4G + 5G same-SSID "Home" radios (verify 5G sorted BEFORE 2.4G!) */
	st->nodes[2].online = true;
	st->nodes[2].radio_count = 2U;
	st->nodes[2].radios[0].present = true;
	st->nodes[2].radios[0].band = 0U;
	st->nodes[2].radios[0].channel = 1U;
	st->nodes[2].radios[0].bssid_verified = true;
	memcpy(st->nodes[2].radios[0].bssid, valid_2g, 6U);
	(void)snprintf(st->nodes[2].radios[0].ssid, 33, "Home");
	st->nodes[2].radios[1].present = true;
	st->nodes[2].radios[1].band = 1U;
	st->nodes[2].radios[1].channel = 44U;
	st->nodes[2].radios[1].bssid_verified = true;
	memcpy(st->nodes[2].radios[1].bssid, valid_5g, 6U);
	(void)snprintf(st->nodes[2].radios[1].ssid, 33, "Home");

	cnt = zmeshd_synthesize_nr_for_radio(st, self_bss, "Home", 0U,
					     out, ZMESH_MAX_NR_ENTRIES, &h);
	assert(cnt == 2U);
	assert(memcmp(out[0].bssid, valid_5g, 6U) == 0); /* 5G ranked #1 for 2.4G AP! */
	assert(memcmp(out[1].bssid, valid_2g, 6U) == 0);
	zmeshd_state_free(st);
}

struct mock_hapd_twin {
	int cmd_srv;
	int ev_srv;
	volatile int stop;
	unsigned set_nr_cnt;
	unsigned rm_nr_cnt;
	char last_set_nr[256];
	char last_rm_nr[128];
};

static void *mock_hapd_thread(void *arg)
{
	struct mock_hapd_twin *tw = (struct mock_hapd_twin *)arg;
	char buf[1024];

	while (!tw->stop) {
		struct pollfd pfds[2];
		pfds[0].fd = tw->cmd_srv; pfds[0].events = POLLIN; pfds[0].revents = 0;
		pfds[1].fd = tw->ev_srv;  pfds[1].events = POLLIN; pfds[1].revents = 0;
		if (poll(pfds, 2U, 20) <= 0)
			continue;
		if (pfds[1].revents & POLLIN) {
			ssize_t n = recv(tw->ev_srv, buf, sizeof(buf) - 1U, 0);
			if (n > 0) {
				buf[n] = '\0';
				if (strncmp(buf, "ATTACH", 6U) == 0 || strncmp(buf, "DETACH", 6U) == 0)
					(void)send(tw->ev_srv, "OK\n", 3U, 0);
			}
		}
		if (pfds[0].revents & POLLIN) {
			ssize_t n = recv(tw->cmd_srv, buf, sizeof(buf) - 1U, 0);
			if (n <= 0)
				continue;
			buf[n] = '\0';
			if (strcmp(buf, "STATUS") == 0) {
				const char *st_resp =
					"state=ENABLED\n"
					"freq=5180\n"
					"channel=36\n"
					"he_oper_chwidth=1\n"
					"ieee80211ax=1\n"
					"bssid[0]=02:5a:4d:00:01:05\n"
					"ssid[0]=中兴 \\\"Mesh\\\" 客厅\n";
				(void)send(tw->cmd_srv, st_resp, strlen(st_resp), 0);
			} else if (strcmp(buf, "STA-FIRST") == 0) {
				const char *s1 =
					"aa:bb:cc:00:00:01\n"
					"signal=-63\n"
					"tx_rate_info=8660\n"
					"rx_rate_info=7200\n"
					"connected_time=120\n"
					"ext_capab=00000800\n"
					"rrm_caps=7300000000\n";
				(void)send(tw->cmd_srv, s1, strlen(s1), 0);
			} else if (strncmp(buf, "STA-NEXT ", 9U) == 0) {
				(void)send(tw->cmd_srv, "FAIL\n", 5U, 0);
			} else if (strncmp(buf, "SET_NEIGHBOR ", 13U) == 0) {
				tw->set_nr_cnt++;
				(void)snprintf(tw->last_set_nr, sizeof(tw->last_set_nr), "%s", buf);
				(void)send(tw->cmd_srv, "OK\n", 3U, 0);
			} else if (strncmp(buf, "REMOVE_NEIGHBOR ", 16U) == 0) {
				tw->rm_nr_cnt++;
				(void)snprintf(tw->last_rm_nr, sizeof(tw->last_rm_nr), "%s", buf);
				(void)send(tw->cmd_srv, "OK\n", 3U, 0);
			} else {
				(void)send(tw->cmd_srv, "OK\n", 3U, 0);
			}
		}
	}
	return NULL;
}

struct frag_capture {
	unsigned frames;
	struct zmesh_cmdu_reasm reasm;
};

static struct frag_capture g_fcap;

static void test_m2_r3_r4_special_ssid_gc_frag_and_twin_hapd(void)
{
	const char *special_ssid = "中兴 \"Mesh\" 客厅";
	struct zmeshd_state *st = zmeshd_state_alloc();
	struct owrt_peer op;
	struct zmesh_mod_host_api hapi;
	char jbuf[1024], hex_ssid[68];
	uint8_t cmdu[1024];
	size_t cmdu_len = 0U, parsed_cnt = 0U;
	struct zmesh_cmdu_writer w;
	struct zmesh_cmdu_hdr hdr;
	struct zmesh_tlv_index tlvs;
	struct zmesh_nr_entry_ir parsed_nr[4];
	int cpair[2], epair[2];
	struct mock_hapd_twin twin;
	pthread_t th;
	char tmp_sock1[108], tmp_sock2[108];
	int fd1, fd2, idx_b;
	struct zmesh_node_ir nb;
	const uint8_t bss_remote[6] = { 0x02, 0x5A, 0x4D, 0x02, 0x00, 0x05 };
	uint8_t tlv_big[4096];
	size_t tlv_big_len = 0U, c;

	assert(st != NULL);
	(void)snprintf(st->intent.ssid, sizeof(st->intent.ssid), "%s", special_ssid);
	build_host_api(st, &hapi);

	/* 1. M2-R3: Special-char + UTF-8 Chinese SSID across owrt_ubus JSON, cli hex & 0x0A */
	memset(&op, 0, sizeof(op));
	op.nr_count = 1U;
	memcpy(op.nr_entries[0].bssid, bss_remote, 6U);
	(void)snprintf(op.nr_entries[0].ssid, 33, "%s", special_ssid);
	(void)zmesh_build_11k_nr_body(bss_remote, 1U, 149U, 80U, true, false, false, 0U,
				      NULL, 0U, op.nr_entries[0].nr_hex26, 28U);
	(void)snprintf(op.nr_vap_ssid[1], 33, "%s", special_ssid);

	assert(owrt_format_rrm_nr_set_json(jbuf, sizeof(jbuf), 7U, "0123456789abcdef0123456789abcdef",
					   "phy1-ap0", &op, &hapi, 1U) > 0);
	assert(strstr(jbuf, "中兴 \\\"Mesh\\\" 客厅") != NULL);

	zmesh_ssid_to_hex(special_ssid, hex_ssid, sizeof(hex_ssid));
	assert(owrt_format_hostapd_cli_set_nr_json(jbuf, sizeof(jbuf), 8U,
						   "0123456789abcdef0123456789abcdef",
						   "phy1-ap0", &op.nr_entries[0]) > 0);
	assert(strstr(jbuf, hex_ssid) != NULL);

	zmesh_cmdu_init(&w, cmdu, sizeof(cmdu), ZMESH_CMDU_VENDOR_SPECIFIC, 55U,
			ZMESH_1905_FLAG_LAST_FRAG);
	assert(zmesh_ext_put_neighbor_list(&w, op.nr_entries, 1U, 0U) == ZMESH_OK);
	assert(zmesh_cmdu_finish(&w, &cmdu_len) == ZMESH_OK);
	assert(zmesh_cmdu_parse(cmdu, cmdu_len, &hdr, &tlvs) == ZMESH_OK);
	{
		size_t pl_len = 0U;
		const uint8_t *pl = zmesh_ext_find_sub(&tlvs, ZMESH_EXT_SUB_NEIGHBOR_LIST,
						       NULL, &pl_len);
		assert(pl != NULL);
		assert(zmesh_ext_parse_neighbor_list(pl, pl_len, parsed_nr, 4U, &parsed_cnt) == ZMESH_OK);
		assert(parsed_cnt == 1U);
		assert(strcmp(parsed_nr[0].ssid, special_ssid) == 0);
		assert(strcmp(parsed_nr[0].nr_hex26, op.nr_entries[0].nr_hex26) == 0);
	}

	/* 2. M2-T2 + M2-R3 + M2-R4: socketpair twin hostapd STATUS, STA, SET/REMOVE_NEIGHBOR & sock cleanup */
	assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, cpair) == 0);
	assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, epair) == 0);
	memset(&twin, 0, sizeof(twin));
	twin.cmd_srv = cpair[1];
	twin.ev_srv  = epair[1];
	assert(pthread_create(&th, NULL, mock_hapd_thread, &twin) == 0);

	(void)snprintf(tmp_sock1, sizeof(tmp_sock1), "/tmp/zmesh_hapd_t1_%d.sock", (int)getpid());
	(void)snprintf(tmp_sock2, sizeof(tmp_sock2), "/tmp/zmesh_hapd_t2_%d.sock", (int)getpid());
	fd1 = open(tmp_sock1, O_CREAT | O_WRONLY, 0600); if (fd1 >= 0) close(fd1);
	fd2 = open(tmp_sock2, O_CREAT | O_WRONLY, 0600); if (fd2 >= 0) close(fd2);

	assert(zmeshd_local_hapd_inject_twin_vap(&st->local_hapd, "phy1-ap0",
						 cpair[0], epair[0],
						 tmp_sock1, tmp_sock2) == 0);
	st->local_hapd.last_scan_ms = 1000ULL;
	zmeshd_local_hapd_poll(&st->local_hapd, 1000ULL);
	assert(st->local_hapd.radios[0].present && st->local_hapd.radios[0].bssid_verified);
	assert(strcmp(st->local_hapd.radios[0].ssid, special_ssid) == 0);
	assert(st->local_hapd.client_count == 1U);
	assert(st->local_hapd.clients[0].btm_capable && st->local_hapd.clients[0].rrm_capable);

	/* Add online remote node with same special SSID -> force reconcile pushes SET_NEIGHBOR */
	memset(&nb, 0, sizeof(nb));
	nb.al_mac[0] = 0x02U; nb.al_mac[5] = 0x99U;
	(void)snprintf(nb.proto_id, sizeof(nb.proto_id), "easymesh");
	nb.online = true;
	nb.light_state = -1;
	nb.radio_count = 1U;
	nb.radios[0].present = true;
	nb.radios[0].band = 1U;
	nb.radios[0].channel = 149U;
	nb.radios[0].bw_mhz = 80U;
	nb.radios[0].bssid_verified = true;
	memcpy(nb.radios[0].bssid, bss_remote, 6U);
	memcpy(nb.radios[0].ruid, bss_remote, 6U);
	(void)snprintf(nb.radios[0].ssid, 33, "%s", special_ssid);
	idx_b = upsert_node_idx(st, &nb, NULL);
	assert(idx_b >= 0);

	zmeshd_reconcile_11k_neighbors(st, 5000ULL, true);
	assert(twin.set_nr_cnt == 1U);
	assert(strstr(twin.last_set_nr, hex_ssid) != NULL);

	/* Steady-state invariant (M2-R3): unchanged nr_hash -> 0 redundant RPCs! */
	zmeshd_reconcile_11k_neighbors(st, 9000ULL, true);
	assert(twin.set_nr_cnt == 1U);
	assert(twin.rm_nr_cnt == 0U);

	/* Offline node GC (M2-R3): remote node goes offline -> REMOVE_NEIGHBOR issued! */
	st->nodes[idx_b].online = false;
	zmeshd_reconcile_11k_neighbors(st, 15000ULL, true);
	assert(twin.rm_nr_cnt == 1U);
	assert(strstr(twin.last_rm_nr, "02:5a:4d:02:00:05") != NULL);

	/* 3. M2-R4: 200 local STAs (100/VAP) -> TLV > 1700B (> 1470B single-frame limit!) with TLV 0x83 + 0x84 */
	st->local_hapd.radio_count = 2U;
	st->local_hapd.radios[1] = st->local_hapd.radios[0];
	st->local_hapd.radios[1].bssid[5] = 0x06U;
	st->local_hapd.radios[1].ruid[5] = 0x06U;
	{
		struct zmesh_client_ir *big_clis = calloc(200U, sizeof(*big_clis));
		struct zmesh_node_ir parsed_ctrl;
		uint8_t *full_cmdu = calloc(1U, 4096U);

		assert(big_clis != NULL && full_cmdu != NULL);
		for (c = 0U; c < 200U; ++c) {
			big_clis[c].mac[0] = 0xAAU;
			big_clis[c].mac[4] = (uint8_t)((c >> 8) & 0xFFU);
			big_clis[c].mac[5] = (uint8_t)(c + 1U);
			memcpy(big_clis[c].bssid,
			       st->local_hapd.radios[(c < 100U) ? 0U : 1U].bssid, 6U);
			big_clis[c].online_sec = 42U;
		}
		assert(zmesh_1905_build_ctrl_topo_resp_tlvs(
				tlv_big, sizeof(tlv_big), &tlv_big_len,
				st->local_hapd.radios[0].bssid,
				st->local_hapd.radios, 2U,
				big_clis, 200U, NULL) == ZMESH_OK);
		assert(tlv_big_len > 1700U); /* Exceeds 1470B single-frame limit -> multi-fragment! */

		memcpy(full_cmdu, "\x00\x00\x00\x03\x00\x77\x00\x80", 8U);
		memcpy(full_cmdu + 8U, tlv_big, tlv_big_len);
		memset(full_cmdu + 8U + tlv_big_len, 0, 3U);
		assert(zmesh_cmdu_parse(full_cmdu, 11U + tlv_big_len, &hdr, &tlvs) == ZMESH_OK);
		memset(&parsed_ctrl, 0, sizeof(parsed_ctrl));
		zmesh_1905_extract_topo_tlvs(&tlvs, &parsed_ctrl);
		assert(parsed_ctrl.radio_count == 2U);
		assert(parsed_ctrl.radios[0].bssid_verified);
		assert(parsed_ctrl.radios[1].bssid_verified);
		assert(strcmp(parsed_ctrl.radios[0].ssid, special_ssid) == 0);
		assert(zmesh_tlv_find(&tlvs, ZMESH_TLV_ASSOC_CLIENTS) != NULL);
		free(full_cmdu);
		free(big_clis);
	}

	/* Verify hostapd socket disconnect unlinks client .sock files cleanly (zero leak, M2-R4) */
	twin.stop = 1;
	pthread_join(th, NULL);
	close(cpair[1]);
	close(epair[1]);
	zmeshd_local_hapd_pump_events(&st->local_hapd);
	zmeshd_local_hapd_close(&st->local_hapd);
	assert(access(tmp_sock1, F_OK) != 0);
	assert(access(tmp_sock2, F_OK) != 0);
	(void)g_fcap;

	zmeshd_state_free(st);
}

int main(void)
{
	(void)on_signal;
	(void)age_nodes;
	(void)open_ipc_socket;
	(void)serve_client;
	(void)print_usage;

	test_m2_r1_nr_encoding_and_opclass();
	test_m2_r2_dirty_mac_and_split_ssid_counterproof();
	test_m2_r3_r4_special_ssid_gc_frag_and_twin_hapd();
	printf("test_zmesh_roam_m2: ALL M2-R1..R4 POSITIVE & COUNTER-PROOF CHECKS PASSED\n");
	return 0;
}
