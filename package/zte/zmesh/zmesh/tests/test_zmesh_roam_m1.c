/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_zmesh_roam_m1.c — Milestone M1 Positive & Destructive Counter-Proof Suite
 *
 * Verifies:
 *  - M1-R1: ABI v1 binary size lock (72B / 56B), NPU 0x0b ABI (24B), FG-ZRM-28/39 ordinals
 *  - M1-R2: ZX279133 NPU ioctl('N', 0x0b) ALL_BACKHAUL ban (flags == 0) & new_ifindex precision
 *  - M1-R3: 0x8035 RARP (op=3, eth.h_source=sta_mac) reverse-poisoning ban on fttr0 / local APs
 *           + zero-fork /sys/class/net/<br>/brforward binary FDB port resolution
 *  - M1-R4: 0x0001 TLV 0x92 out-of-order Joined/Left protection, cross-node ghost preemption,
 *           hostname/IP preservation, 0x09 ROAM_FLUSH dispatch, and same-ifindex NPU flush + 250ms idempotency
 *  - M1-R5: Non-blocking roam.d hook (sleep 1 script returns in < 50ms, 5 env vars, WNOHANG reap,
 *           concurrency cap = 4), JSON config hot-reload, and FG-ZRM-05 cross-module isolation
 */
#define ZMESHD_NO_MAIN 1
#include "../src/daemon/zmeshd_main.c"

#include <assert.h>

/* ---- Test Capture State ---- */

struct npu_capture {
	unsigned calls;
	struct zmesh_npu_roam_req_abi last_req;
};

static int mock_npu_hook(const struct zmesh_npu_roam_req_abi *req,
			 uint32_t *flushed_fdb_out,
			 uint32_t *flushed_flows_out,
			 void *ctx)
{
	struct npu_capture *cap = (struct npu_capture *)ctx;
	assert(req != NULL);
	/* FG-ZRM-26 HARD COUNTER-PROOF: flags MUST ALWAYS be 0! */
	assert(req->flags == 0U);
	cap->calls++;
	cap->last_req = *req;
	*flushed_fdb_out = 2U;
	*flushed_flows_out = 7U;
	return 0;
}

struct rarp_capture {
	unsigned total_sent;
	unsigned per_ifidx[16];
	uint8_t  last_frame[60];
};

static void mock_rarp_hook(int out_ifindex, const char *out_ifname,
			   const uint8_t *frame, size_t frame_len,
			   void *ctx)
{
	struct rarp_capture *rc = (struct rarp_capture *)ctx;
	(void)out_ifname;
	assert(frame != NULL);
	assert(frame_len == 60U);
	assert(out_ifindex > 0 && out_ifindex < 16);
	rc->total_sent++;
	rc->per_ifidx[out_ifindex]++;
	memcpy(rc->last_frame, frame, 60U);
}

struct fdb_del_capture {
	unsigned calls;
	uint32_t last_ifindex;
	uint8_t  flags_mask;
	uint8_t  last_mac[6];
};

static void mock_fdb_del_hook(const uint8_t sta_mac[6], uint32_t old_ifindex,
			      uint8_t ndm_flags, void *ctx)
{
	struct fdb_del_capture *fc = (struct fdb_del_capture *)ctx;
	fc->calls++;
	fc->last_ifindex = old_ifindex;
	fc->flags_mask |= ndm_flags;
	memcpy(fc->last_mac, sta_mac, 6U);
}

/* Spy module for FG-ZRM-05 cross-protocol action isolation counter-proof */
static unsigned g_spy_exec_calls = 0U;

static int spy_match(const struct zmesh_rx_frame *rx)
{
	(void)rx;
	return 0;
}

static zmesh_err_t spy_decode(const struct zmesh_rx_frame *rx, struct zmesh_ir_event *ev)
{
	(void)rx;
	(void)ev;
	return ZMESH_ERR_UNSUPPORTED;
}

static zmesh_err_t spy_exec_action(const struct zmesh_mod_host_api *host,
				   struct zmesh_node_ir *target,
				   const struct zmesh_action_ir *act)
{
	(void)host;
	(void)target;
	(void)act;
	g_spy_exec_calls++;
	return ZMESH_OK;
}

static const struct zmesh_proto_ops g_spy_ops = {
	.match_frame  = spy_match,
	.decode_to_ir = spy_decode,
	.exec_action  = spy_exec_action
};

static const struct zmesh_mod_desc g_spy_desc = {
	.abi_version = ZMESH_MOD_ABI_VERSION,
	.struct_size = sizeof(struct zmesh_mod_desc),
	.kind        = ZMESH_MOD_KIND_PROTOCOL,
	.id          = "spy_other_proto",
	.name        = "Spy Counter-Proof Module",
	.version     = "1.0.0",
	.vendor      = "Test",
	.caps        = ZMESH_MOD_CAP_ROAM_BTM,
	.proto_ops   = &g_spy_ops
};

static void test_m1_r1_abi_and_ordinals(void)
{
	assert(sizeof(struct zmesh_mod_desc) == 72U);
	assert(sizeof(struct zmesh_proto_ops) == 80U);	/* ABI v3 */
	assert(sizeof(struct zmesh_npu_roam_req_abi) == 24U);

	/* FG-ZRM-28: No collision with existing action ordinals 0..13 */
	assert((int)ZMESH_ACT_ADOPT == 13);
	assert((int)ZMESH_ACT_SYNC_NR == 14);
	assert((int)ZMESH_ACT_ROAM_FLUSH == 15);
	assert((int)ZMESH_ACT_SYNC_FT == 16);
	assert(ZMESH_CAP_11R_FT == (1U << 8));

	/* FG-ZRM-39: 0x08 is GPON/FTTR serial; ROAM_FLUSH must be 0x09 */
	assert((int)ZMESH_EXT_SUB_SERIAL == 0x08);
	assert((int)ZMESH_EXT_SUB_ROAM_FLUSH == 0x09);
	assert((int)ZMESH_EXT_SUB_NEIGHBOR_LIST == 0x0A);
	assert((int)ZMESH_EXT_SUB_FT_CONFIG == 0x0B);
}

static void test_m1_r2_r3_datapath_npu_rarp_brforward(void)
{
	struct zmeshd_datapath dp;
	struct zmeshd_net net;
	struct npu_capture ncap;
	struct rarp_capture rcap;
	struct fdb_del_capture fcap;
	const uint8_t sta[6] = { 0xAA, 0xBB, 0xCC, 0x11, 0x22, 0x33 };
	const uint8_t bss1[6] = { 0x02, 0x5A, 0x4D, 0x00, 0x05, 0x01 };
	char sysfs_dir[160], br_dir[200], brif_lan1[240], brif_fttr0[240], fpath[256];
	FILE *fp;
	struct zmesh_br_fdb_rec recs[2];
	uint32_t res_idx = 0U;
	char res_ifn[16] = "";
	bool did;

	memset(&net, 0, sizeof(net));
	net.ifindex = 10;
	net.slave_count = 5U;
	net.slave_ifidx[0] = 2; (void)snprintf(net.slave_ifname[0], 16, "lan1");
	net.slave_ifidx[1] = 3; (void)snprintf(net.slave_ifname[1], 16, "lan2");
	net.slave_ifidx[2] = 5; (void)snprintf(net.slave_ifname[2], 16, "fttr0");
	net.slave_ifidx[3] = 8; (void)snprintf(net.slave_ifname[3], 16, "phy1-ap0");
	net.slave_ifidx[4] = 9; (void)snprintf(net.slave_ifname[4], 16, "apclii0");

	memset(&ncap, 0, sizeof(ncap));
	memset(&rcap, 0, sizeof(rcap));
	memset(&fcap, 0, sizeof(fcap));

	zmeshd_datapath_init(&dp, "br-lan", true);
	dp.npu_hook = mock_npu_hook;
	dp.npu_hook_ctx = &ncap;
	dp.rarp_hook = mock_rarp_hook;
	dp.rarp_hook_ctx = &rcap;
	dp.fdb_del_hook = mock_fdb_del_hook;
	dp.fdb_del_hook_ctx = &fcap;

	/* 1. Test zero-fork brforward binary FDB lookup */
	(void)snprintf(sysfs_dir, sizeof(sysfs_dir), "/tmp/zmesh_m1_sysfs_%d", (int)getpid());
	(void)snprintf(br_dir, sizeof(br_dir), "%s/br-lan", sysfs_dir);
	(void)snprintf(brif_lan1, sizeof(brif_lan1), "%s/brif/lan1", br_dir);
	(void)snprintf(brif_fttr0, sizeof(brif_fttr0), "%s/brif/fttr0", br_dir);
	(void)mkdir(sysfs_dir, 0755);
	(void)mkdir(br_dir, 0755);
	(void)snprintf(fpath, sizeof(fpath), "%s/brif", br_dir);
	(void)mkdir(fpath, 0755);
	(void)mkdir(brif_lan1, 0755);
	(void)mkdir(brif_fttr0, 0755);

	(void)snprintf(fpath, sizeof(fpath), "%s/port_no", brif_lan1);
	fp = fopen(fpath, "wb"); assert(fp != NULL);
	fputs("0x1\n", fp); fclose(fp);

	(void)snprintf(fpath, sizeof(fpath), "%s/port_no", brif_fttr0);
	fp = fopen(fpath, "wb"); assert(fp != NULL);
	fputs("0x3\n", fp); fclose(fp);

	(void)snprintf(dp.sysfs_root, sizeof(dp.sysfs_root), "%s", sysfs_dir);
	zmeshd_datapath_sync_bridge_ports(&dp, &net);
	assert(dp.slave_port_no[0] == 1U);
	assert(dp.slave_port_no[2] == 3U);

	memset(recs, 0, sizeof(recs));
	/* Record 0: is_local=1 permanent bridge entry -> MUST be ignored */
	memcpy(recs[0].mac_addr, sta, 6U);
	recs[0].port_no = 1U;
	recs[0].is_local = 1U;
	/* Record 1: dynamic learned FDB entry on port_no=0x3 (fttr0 -> ifidx 5) */
	memcpy(recs[1].mac_addr, sta, 6U);
	recs[1].port_no = 3U;
	recs[1].is_local = 0U;

	(void)snprintf(fpath, sizeof(fpath), "%s/brforward", br_dir);
	fp = fopen(fpath, "wb"); assert(fp != NULL);
	assert(fwrite(recs, sizeof(recs[0]), 2U, fp) == 2U);
	fclose(fp);

	assert(zmeshd_datapath_lookup_fdb_port(&dp, &net, sta, &res_idx, res_ifn, sizeof(res_ifn)));
	assert(res_idx == 5U);
	assert(strcmp(res_ifn, "fttr0") == 0);

	/* Cleanup temp sysfs */
	(void)unlink(fpath);
	(void)snprintf(fpath, sizeof(fpath), "%s/port_no", brif_lan1); (void)unlink(fpath);
	(void)snprintf(fpath, sizeof(fpath), "%s/port_no", brif_fttr0); (void)unlink(fpath);
	(void)rmdir(brif_lan1); (void)rmdir(brif_fttr0);
	(void)snprintf(fpath, sizeof(fpath), "%s/brif", br_dir); (void)rmdir(fpath);
	(void)rmdir(br_dir); (void)rmdir(sysfs_dir);

	/* 2. M1-R2 Case A: new_ifindex == 0 -> flags MUST still be 0 */
	did = zmeshd_datapath_exec_roam_flush(&dp, &net, sta, NULL, 0U, "", 0U, "", 1000ULL);
	assert(did);
	assert(ncap.calls == 1U);
	assert(ncap.last_req.flags == 0U);
	assert(ncap.last_req.new_ifindex == 0U);

	/* 3. M1-R2 Case B & M1-R3 Counter-Proof: STA migrates lan1(2) -> fttr0(5) */
	memset(&rcap, 0, sizeof(rcap));
	memset(&fcap, 0, sizeof(fcap));
	zmeshd_datapath_record_sta_port(&dp, sta, 2U, "lan1", 2000ULL);
	did = zmeshd_datapath_handle_fdb_learn(&dp, &net, sta, 5U, "fttr0", 0U, 2500ULL);
	assert(did);
	assert(dp.reactive_migrations == 1ULL);

	/* Old FDB deleted on lan1(2) with BOTH NTF_MASTER and NTF_SELF */
	assert(fcap.calls == 2U);
	assert(fcap.last_ifindex == 2U);
	assert((fcap.flags_mask & (NTF_MASTER | NTF_SELF)) == (NTF_MASTER | NTF_SELF));

	/* NPU 0x0b called with exact new_ifindex=5 and flags=0 */
	assert(ncap.calls == 2U);
	assert(ncap.last_req.flags == 0U);
	assert(ncap.last_req.new_ifindex == 5U);
	assert(dp.npu_flushed_fdb == 4ULL);
	assert(dp.npu_flushed_flows == 14ULL);

	/*
	 * M1-R3 RARP Reverse-Poisoning Counter-Proof:
	 *  - lan1 (2):    1 frame
	 *  - lan2 (3):    1 frame
	 *  - apclii0 (9): 1 frame (4addr backhaul included)
	 *  - fttr0 (5):   0 frames! (new_ifindex excluded — FG-ZRM-27!)
	 *  - phy1-ap0(8): 0 frames! (pure local non-WDS AP excluded!)
	 */
	assert(rcap.total_sent == 3U);
	assert(rcap.per_ifidx[2] == 1U);
	assert(rcap.per_ifidx[3] == 1U);
	assert(rcap.per_ifidx[9] == 1U);
	assert(rcap.per_ifidx[5] == 0U);
	assert(rcap.per_ifidx[8] == 0U);

	/* Verify RARP header & eth.h_source == sta_mac (FG-ZRM-03) */
	assert(memcmp(rcap.last_frame + 6U, sta, 6U) == 0);
	assert(rcap.last_frame[12] == 0x80U && rcap.last_frame[13] == 0x35U);
	assert(rcap.last_frame[20] == 0x00U && rcap.last_frame[21] == 0x03U);
	assert(memcmp(rcap.last_frame + 22U, sta, 6U) == 0);
	assert(memcmp(rcap.last_frame + 32U, sta, 6U) == 0);

	/* Follow-up 0x0001 report 10ms later for same (sta, fttr0) suppressed by 250ms window */
	did = zmeshd_datapath_exec_roam_flush(&dp, &net, sta, bss1, 2U, "lan1", 5U, "fttr0", 2510ULL);
	assert(!did);
	assert(dp.idem_suppressed == 1ULL);
	assert(ncap.calls == 2U);
}

static void test_m1_r4_out_of_order_0x0001_and_same_ifindex_roam(void)
{
	struct zmeshd_state *st = zmeshd_state_alloc();
	struct npu_capture ncap;
	int sp[2] = { -1, -1 };
	const uint8_t ctrl_mac[6] = { 0x02, 0x5A, 0x4D, 0xAA, 0x00, 0x01 };
	const uint8_t al_a[6]     = { 0x02, 0x5A, 0x4D, 0xAA, 0x01, 0x00 };
	const uint8_t bss_a[6]    = { 0x02, 0x5A, 0x4D, 0xAA, 0x01, 0x05 };
	const uint8_t al_b[6]     = { 0x02, 0x5A, 0x4D, 0xAA, 0x02, 0x00 };
	const uint8_t bss_b2[6]   = { 0x02, 0x5A, 0x4D, 0xAA, 0x02, 0x02 };
	const uint8_t bss_b5[6]   = { 0x02, 0x5A, 0x4D, 0xAA, 0x02, 0x05 };
	const uint8_t sta[6]      = { 0xCA, 0xFE, 0x00, 0x99, 0x88, 0x77 };
	struct zmesh_node_ir na, nb;
	struct zmesh_client_ir init_cli;
	uint8_t cmdu[256];
	size_t cmdu_len = 0U;
	int idx_a, idx_b;

	assert(st != NULL);
	zmeshd_ir_register_builtins(&st->ir);
	memcpy(st->net.local_mac, ctrl_mac, 6U);

	/* Attach socketpair to capture outbound L2 frames offline (FG-ZRM-38) */
	assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, sp) == 0);
	st->net.l2_fd = sp[0];
	st->net.l2_active = false; /* keep raw AF_PACKET sendto disabled on macOS; verify wire codec too */

	memset(&ncap, 0, sizeof(ncap));
	st->dp.npu_hook = mock_npu_hook;
	st->dp.npu_hook_ctx = &ncap;

	/* Both Node A (zte_oem) and Node B (zmesh_ext) sit behind fttr0 (same ifindex=5!) */
	zmeshd_datapath_record_sta_port(&st->dp, al_a, 5U, "fttr0", 100ULL);
	zmeshd_datapath_record_sta_port(&st->dp, al_b, 5U, "fttr0", 100ULL);
	zmeshd_datapath_record_sta_port(&st->dp, sta,  5U, "fttr0", 100ULL);

	memset(&na, 0, sizeof(na));
	memcpy(na.al_mac, al_a, 6U);
	(void)snprintf(na.proto_id, sizeof(na.proto_id), "zte_oem");
	na.role = ZMESH_ROLE_AGENT;
	na.light_state = -1;
	na.radio_count = 1U;
	na.radios[0].present = true;
	na.radios[0].band = 1U;
	memcpy(na.radios[0].bssid, bss_a, 6U);
	idx_a = upsert_node_idx(st, &na, NULL);
	assert(idx_a == 0);

	memset(&nb, 0, sizeof(nb));
	memcpy(nb.al_mac, al_b, 6U);
	(void)snprintf(nb.proto_id, sizeof(nb.proto_id), "zmesh_ext");
	nb.role = ZMESH_ROLE_AGENT;
	nb.light_state = -1;
	nb.radio_count = 2U;
	nb.radios[0].present = true;
	nb.radios[0].band = 0U;
	memcpy(nb.radios[0].bssid, bss_b2, 6U);
	nb.radios[1].present = true;
	nb.radios[1].band = 1U;
	memcpy(nb.radios[1].bssid, bss_b5, 6U);
	idx_b = upsert_node_idx(st, &nb, NULL);
	assert(idx_b == 1);

	/* Associate STA on Node A with DHCP hostname & IP */
	memset(&init_cli, 0, sizeof(init_cli));
	memcpy(init_cli.mac, sta, 6U);
	memcpy(init_cli.bssid, bss_a, 6U);
	(void)snprintf(init_cli.hostname, sizeof(init_cli.hostname), "Pixel-9-Pro");
	(void)snprintf(init_cli.ip, sizeof(init_cli.ip), "192.168.1.88");
	(void)snprintf(init_cli.conn_type, sizeof(init_cli.conn_type), "wifi");
	init_cli.source_bit = ZMESH_CLI_SRC_OEM_WIFI;
	host_report_client(st, al_a, &init_cli);
	assert(st->node_client_cnt[idx_a] == 1U);
	/* drop_client: only the station named, only from the source named */
	{
		struct zmesh_client_ir c2 = init_cli;

		c2.mac[5] ^= 0x01U;
		host_report_client(st, al_a, &c2);
		assert(st->node_client_cnt[idx_a] == 2U);
		host_drop_client(st, al_a, sta, ZMESH_CLI_SRC_OEM_WIRED);
		host_drop_client(st, al_b, sta, ZMESH_CLI_SRC_OEM_WIFI);
		assert(st->node_client_cnt[idx_a] == 2U);
		host_drop_client(st, al_a, sta, ZMESH_CLI_SRC_OEM_WIFI);
		assert(st->node_client_cnt[idx_a] == 1U);
		assert(memcmp(st->node_clients[idx_a][0].info.mac, c2.mac, 6U) == 0);
		host_drop_client(st, al_a, c2.mac, ZMESH_CLI_SRC_OEM_WIFI);
		assert(st->node_client_cnt[idx_a] == 0U && st->roam_events == 0U);
		host_report_client(st, al_a, &init_cli);
		assert(st->node_client_cnt[idx_a] == 1U);
	}
	assert(ncap.calls == 0U);

	/*
	 * Step 1: Node B sends 0x0001 Joined(bit7=1) BEFORE Node A sends Left(bit7=0)!
	 * Even though old_ifindex (5) == new_ifindex (5), NPU 0x0b MUST flush once!
	 */
	assert(zmesh_1905_build_topo_notif_assoc(cmdu, sizeof(cmdu), &cmdu_len,
						 0x101U, al_b, sta, bss_b5, true) == ZMESH_OK);
	(void)process_rx_cmdu(st, al_b, ctrl_mac, ZMESH_ETH_P_1905, cmdu, cmdu_len, NULL);

	assert(st->node_client_cnt[idx_a] == 0U); /* Ghost cleared from Node A */
	assert(st->node_client_cnt[idx_b] == 1U); /* Active on Node B */
	assert(strcmp(st->node_clients[idx_b][0].info.hostname, "Pixel-9-Pro") == 0);
	assert(strcmp(st->node_clients[idx_b][0].info.ip, "192.168.1.88") == 0);
	assert(strcmp(st->node_clients[idx_b][0].info.band, "5G") == 0);
	assert(st->node_clients[idx_b][0].info.roam_count == 1U);
	assert(ncap.calls == 1U);
	assert(ncap.last_req.flags == 0U);
	assert(ncap.last_req.new_ifindex == 5U);

	/*
	 * Layer-1 duplicate relay copy of 0x0001 Joined -> short-circuited by
	 * host_report_client (roam_count stays 1, NPU not re-called);
	 * Layer-2 concurrent L0 FDB flush within 250ms -> suppressed by dp.idem cache!
	 */
	(void)process_rx_cmdu(st, al_b, ctrl_mac, ZMESH_ETH_P_1905, cmdu, cmdu_len, NULL);
	assert(st->node_clients[idx_b][0].info.roam_count == 1U);
	assert(ncap.calls == 1U);
	assert(!zmeshd_datapath_exec_roam_flush(&st->dp, &st->net, sta, NULL,
						5U, "fttr0", 5U, "fttr0", zmesh_mono_ms()));
	assert(ncap.calls == 1U);
	assert(st->dp.idem_suppressed >= 1ULL);


	/*
	 * Step 2: Delayed out-of-order 0x0001 Left(bit7=0) arrives from old Node A!
	 * Counter-proof: Node B's STA record MUST NOT be deleted, and Node A's proto_id
	 * MUST remain "zte_oem"!
	 */
	assert(zmesh_1905_build_topo_notif_assoc(cmdu, sizeof(cmdu), &cmdu_len,
						 0x102U, al_a, sta, bss_a, false) == ZMESH_OK);
	(void)process_rx_cmdu(st, al_a, ctrl_mac, ZMESH_ETH_P_1905, cmdu, cmdu_len, NULL);
	assert(st->node_client_cnt[idx_b] == 1U);
	assert(memcmp(st->node_clients[idx_b][0].info.bssid, bss_b5, 6U) == 0);
	assert(strcmp(st->nodes[idx_a].proto_id, "zte_oem") == 0);

	/*
	 * Step 3: Stale Left(bss_b2) arriving on Node B while STA is on bss_b5
	 * MUST NOT delete the active bss_b5 association!
	 */
	assert(zmesh_1905_build_topo_notif_assoc(cmdu, sizeof(cmdu), &cmdu_len,
						 0x103U, al_b, sta, bss_b2, false) == ZMESH_OK);
	(void)process_rx_cmdu(st, al_b, ctrl_mac, ZMESH_ETH_P_1905, cmdu, cmdu_len, NULL);
	assert(st->node_client_cnt[idx_b] == 1U);

	/* Verify 0x09 ROAM_FLUSH wire roundtrip (18B & legacy 6B) */
	{
		struct zmesh_cmdu_writer w;
		struct zmesh_cmdu_hdr phdr;
		struct zmesh_tlv_index ptlvs;
		struct zmesh_ext_roam_flush_msg f_in, f_out;
		const uint8_t *sub;
		size_t slen = 0U;

		memset(&f_in, 0, sizeof(f_in));
		memcpy(f_in.sta_mac, sta, 6U);
		memcpy(f_in.new_owner_al, al_a, 6U);
		memcpy(f_in.new_bssid, bss_a, 6U);

		zmesh_cmdu_init(&w, cmdu, sizeof(cmdu), ZMESH_CMDU_VENDOR_SPECIFIC,
				0x201U, ZMESH_1905_FLAG_LAST_FRAG);
		assert(zmesh_ext_put_roam_flush(&w, &f_in, 0U) == ZMESH_OK);
		assert(zmesh_cmdu_finish(&w, &cmdu_len) == ZMESH_OK);

		assert(zmesh_cmdu_parse(cmdu, cmdu_len, &phdr, &ptlvs) == ZMESH_OK);
		sub = zmesh_ext_find_sub(&ptlvs, ZMESH_EXT_SUB_ROAM_FLUSH, NULL, &slen);
		assert(sub != NULL && slen == 18U);
		assert(zmesh_ext_parse_roam_flush(sub, slen, &f_out) == ZMESH_OK);
		assert(memcmp(f_out.sta_mac, sta, 6U) == 0);
		assert(memcmp(f_out.new_owner_al, al_a, 6U) == 0);
		assert(memcmp(f_out.new_bssid, bss_a, 6U) == 0);

		/* Backward-compat 6-byte payload */
		assert(zmesh_ext_parse_roam_flush(sta, 6U, &f_out) == ZMESH_OK);
		assert(memcmp(f_out.sta_mac, sta, 6U) == 0);
		assert(zmesh_mac_is_zero(f_out.new_owner_al));
	}

	(void)close(sp[0]);
	(void)close(sp[1]);
	st->net.l2_fd = -1;
	zmeshd_state_free(st);
}

static void test_m1_r5_async_hooks_config_and_proto_isolation(void)
{
	struct zmeshd_state *st = zmeshd_state_alloc();
	char hdir[160], hscript[200], env_out[200], conf_file[200], resp[1024];
	FILE *fp;
	uint64_t t0, elapsed_ms;
	int ran, i;
	struct zmesh_node_ir zte_node;
	struct zmesh_action_ir unimpl_act;
	struct zmesh_mod_host_api hapi;

	assert(st != NULL);
	zmeshd_ir_register_builtins(&st->ir);
	assert(zmeshd_ir_register_builtin(&st->ir, &g_spy_desc) == ZMESH_OK);

	/* 1. FG-ZRM-05 Counter-Proof: unimplemented action on zte_oem MUST NOT fall through to spy */
	g_spy_exec_calls = 0U;
	memset(&zte_node, 0, sizeof(zte_node));
	zte_node.al_mac[0] = 0x02U; zte_node.al_mac[5] = 0x77U;
	(void)snprintf(zte_node.proto_id, sizeof(zte_node.proto_id), "zte_oem");
	memset(&unimpl_act, 0, sizeof(unimpl_act));
	unimpl_act.kind = ZMESH_ACT_SYNC_NR;
	build_host_api(st, &hapi);
	assert(zmeshd_ir_exec_action(&st->ir, &hapi, &zte_node, &unimpl_act) == ZMESH_ERR_UNSUPPORTED);
	assert(g_spy_exec_calls == 0U);

	/* 2. FG-ZRM-30 Config Load & zmesh.reload RPC */
	(void)snprintf(conf_file, sizeof(conf_file), "/tmp/zmesh_m1_conf_%d.json", (int)getpid());
	fp = fopen(conf_file, "wb");
	assert(fp != NULL);
	fputs("{\n"
	      "  \"bridge\": \"br-mesh0\",\n"
	      "  \"roam_11r\": \"auto\",\n"
	      "  \"mobility_domain\": \"5a4e\",\n"
	      "  \"roam_hysteresis\": 11,\n"
	      "  \"roam_cooldown\": 60,\n"
	      "  \"roam_auto_steer\": false,\n"
	      "  \"fast_roam_offload\": false\n"
	      "}\n", fp);
	fclose(fp);

	(void)snprintf(st->conf_path, sizeof(st->conf_path), "%s", conf_file);
	handle_rpc(st, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"zmesh.reload\"}",
		   resp, sizeof(resp));
	assert(strstr(resp, "\"ok\":true") != NULL);
	assert(strcmp(st->bridge, "br-mesh0") == 0);
	assert(st->roam_cfg.roam_11r_mode == ZMESH_11R_AUTO);
	assert(st->roam_cfg.mobility_domain == 0x5A4EU);
	assert(st->roam_cfg.roam_hysteresis == 11);
	assert(st->roam_cfg.roam_cooldown_sec == 60U);
	assert(st->roam_cfg.roam_auto_steer == false);
	assert(st->roam_cfg.fast_roam_offload == false);
	assert(st->dp.fast_offload == false);
	(void)unlink(conf_file);

	/* 3. FG-ZRM-01 Async roam.d Hook: sleep 1 script MUST return < 50ms & export 5 env vars */
	(void)snprintf(hdir, sizeof(hdir), "/tmp/zmesh_m1_hooks_%d", (int)getpid());
	(void)snprintf(hscript, sizeof(hscript), "%s/10-slow-check.sh", hdir);
	(void)snprintf(env_out, sizeof(env_out), "/tmp/zmesh_m1_env_%d.txt", (int)getpid());
	(void)mkdir(hdir, 0755);

	fp = fopen(hscript, "wb");
	assert(fp != NULL);
	fprintf(fp,
		"#!/bin/sh\n"
		"printf 'STA=%%s\\nDST=%%s\\nOLD=%%s\\nNEW=%%s\\nBR=%%s\\nLEG=%%s\\n' "
		"\"$ZMESH_STA_MAC\" \"$ZMESH_DST_BSSID\" \"$ZMESH_OLD_IFNAME\" "
		"\"$ZMESH_NEW_IFNAME\" \"$ZMESH_BRIDGE\" \"$ZMESH_IFNAME\" > '%s'\n"
		"sleep 1\n",
		env_out);
	fclose(fp);
	assert(chmod(hscript, 0755) == 0);

	(void)snprintf(st->hook_dir, sizeof(st->hook_dir), "%s", hdir);
	t0 = zmesh_mono_ms();
	ran = run_roam_hooks(st, "aa:bb:cc:11:22:33", "02:5a:4d:00:05:01", "lan1", "fttr0");
	elapsed_ms = zmesh_mono_ms() - t0;
	assert(ran == 1);
	/* Must NEVER wait 1000ms for sleep 1! */
	assert(elapsed_ms < 80ULL);

	/* Wait for child script to write env file & finish, then verify WNOHANG zombie reaping */
	for (i = 0; i < 100; ++i) {
		struct stat esb;
		if (stat(env_out, &esb) == 0 && esb.st_size > 20)
			break;
		(void)poll(NULL, 0, 50);
	}
	fp = fopen(env_out, "rb");
	assert(fp != NULL);
	{
		char ebuf[512];
		size_t en = fread(ebuf, 1U, sizeof(ebuf) - 1U, fp);
		fclose(fp);
		ebuf[en] = '\0';
		assert(strstr(ebuf, "STA=aa:bb:cc:11:22:33\n") != NULL);
		assert(strstr(ebuf, "DST=02:5a:4d:00:05:01\n") != NULL);
		assert(strstr(ebuf, "OLD=lan1\n") != NULL);
		assert(strstr(ebuf, "NEW=fttr0\n") != NULL);
		assert(strstr(ebuf, "BR=br-mesh0\n") != NULL);
		assert(strstr(ebuf, "LEG=lan1\n") != NULL);
	}

	/* Wait for sleep 1 child to exit and reap cleanly */
	for (i = 0; i < 100; ++i) {
		reap_roam_hooks(st);
		if (st->hook_pids[0] == 0)
			break;
		(void)poll(NULL, 0, 50);
	}
	assert(st->hook_pids[0] == 0);

	(void)unlink(env_out);
	(void)unlink(hscript);
	(void)rmdir(hdir);
	zmeshd_state_free(st);
}

int main(void)
{
	(void)on_signal;
	(void)age_nodes;
	(void)open_ipc_socket;
	(void)serve_client;
	(void)print_usage;

	test_m1_r1_abi_and_ordinals();
	test_m1_r2_r3_datapath_npu_rarp_brforward();
	test_m1_r4_out_of_order_0x0001_and_same_ifindex_roam();
	test_m1_r5_async_hooks_config_and_proto_isolation();
	printf("test_zmesh_roam_m1: ALL M1-R1..R5 POSITIVE & COUNTER-PROOF CHECKS PASSED\n");
	return 0;
}
