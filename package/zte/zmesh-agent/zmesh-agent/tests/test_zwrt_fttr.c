/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_zwrt_fttr.c — Counter-proof unit test suite for ZWRT backend,
 *                    IEEE 1905.1 standard TLV/WSC interop, and FTTR Scheme A
 *                    3-layer auto-adoption + Controller Yield + 2PC rollback.
 */
#define _GNU_SOURCE
#include "zmesh_agent.h"
#include "zmesh_backend_zwrt.h"
#include "zmesh_fttr_adopt.h"

#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static void mkdir_p(const char *path)
{
	char tmp[256];
	char *p;

	(void)snprintf(tmp, sizeof(tmp), "%s", path);
	for (p = tmp + 1; *p; ++p) {
		if (*p == '/') {
			*p = '\0';
			(void)mkdir(tmp, 0755);
			*p = '/';
		}
	}
	(void)mkdir(tmp, 0755);
}

static void write_text(const char *path, const char *txt)
{
	FILE *fp = fopen(path, "wb");
	assert(fp != NULL);
	(void)fwrite(txt, 1U, strlen(txt), fp);
	assert(fclose(fp) == 0);
}

static bool file_contains(const char *path, const char *needle)
{
	static char buf[8192];
	FILE *fp = fopen(path, "rb");
	size_t n;

	if (!fp)
		return false;
	n = fread(buf, 1U, sizeof(buf) - 1U, fp);
	fclose(fp);
	buf[n] = '\0';
	return strstr(buf, needle) != NULL;
}

/* Mock /var/run/zte-pond.sock server running in a child process */
static pid_t start_mock_pond(const char *sock_path,
			     const char *status_json,
			     const char *datapath_json)
{
	int srv;
	struct sockaddr_un sun;
	pid_t pid;

	(void)unlink(sock_path);
	srv = socket(AF_UNIX, SOCK_STREAM, 0);
	assert(srv >= 0);
	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	(void)snprintf(sun.sun_path, sizeof(sun.sun_path), "%s", sock_path);
	assert(bind(srv, (struct sockaddr *)&sun, sizeof(sun)) == 0);
	assert(listen(srv, 8) == 0);

	pid = fork();
	assert(pid >= 0);
	if (pid == 0) {
		int handled = 0;
		while (handled < 32) {
			int cfd = accept(srv, NULL, NULL);
			char req[64];
			ssize_t n;
			if (cfd < 0)
				break;
			n = recv(cfd, req, sizeof(req) - 1U, 0);
			if (n > 0) {
				req[n] = '\0';
				if (strncmp(req, "STATUS", 6U) == 0)
					(void)send(cfd, status_json, strlen(status_json), 0);
				else if (strncmp(req, "DATAPATH", 8U) == 0)
					(void)send(cfd, datapath_json, strlen(datapath_json), 0);
			}
			close(cfd);
			handled++;
		}
		close(srv);
		_exit(0);
	}
	close(srv);
	return pid;
}

static void stop_mock_pond(pid_t pid, const char *sock_path)
{
	if (pid > 0) {
		(void)kill(pid, SIGTERM);
		(void)waitpid(pid, NULL, 0);
	}
	(void)unlink(sock_path);
}

static void test_t1_ieee1905_standard_tlvs_and_wsc(void)
{
	static struct zmesh_wsc_session enr, reg;
	static uint8_t m1_cmdu[1536], m2_cmdu[1536];
	size_t m1_len = 0U, m2_len = 0U;
	uint8_t al[6] = { 0x3A, 0xF6, 0xCF, 0x8D, 0x19, 0x13 };
	uint8_t ruid[6] = { 0x3A, 0xF6, 0xCF, 0x8D, 0x19, 0x14 };
	struct zmesh_cmdu_hdr hdr;
	struct zmesh_tlv_index tlvs;
	const struct zmesh_tlv_span *wsc_tlv, *bc_tlv;
	struct zmesh_intent_ir tx_intent, rx_intent;

	/* Counter-proof Bug #1: IEEE 1905.1 Table 6-4 standard TLV IDs */
	assert(ZMESH_TLV_SEARCHED_ROLE       == 0x0DU);
	assert(ZMESH_TLV_AUTOCFG_FREQ_BAND   == 0x0EU);
	assert(ZMESH_TLV_SUPPORTED_ROLE      == 0x0FU);
	assert(ZMESH_TLV_SUPPORTED_FREQ_BAND == 0x10U);
	assert(ZMESH_TLV_WSC                 == 0x11U);
	assert(ZMESH_1905_BAND_6G            == 0x04U);

	/* Counter-proof Bug #2: WSC M1 contains 0x85 Basic Caps + 0x11 WSC TLV + M2 decrypts */
	assert(zmesh_wsc_build_m1_cmdu(&enr, al, ruid, 7U, NULL,
				       m1_cmdu, sizeof(m1_cmdu), &m1_len) == ZMESH_OK);
	assert(zmesh_cmdu_parse(m1_cmdu, m1_len, &hdr, &tlvs) == ZMESH_OK);
	assert(hdr.msg_type == ZMESH_CMDU_AP_AUTOCFG_WSC);
	bc_tlv  = zmesh_tlv_find(&tlvs, ZMESH_TLV_AP_RADIO_BASIC_CAPS);
	wsc_tlv = zmesh_tlv_find(&tlvs, ZMESH_TLV_WSC);
	assert(bc_tlv != NULL && bc_tlv->len >= 9U);
	assert(wsc_tlv != NULL && wsc_tlv->len > 200U);

	/* Registrar parses M1 and produces M2 */
	assert(zmesh_wsc_parse_m1_tlv(wsc_tlv->val, wsc_tlv->len, &reg) == ZMESH_OK);
	memset(&tx_intent, 0, sizeof(tx_intent));
	(void)snprintf(tx_intent.ssid, sizeof(tx_intent.ssid), "ZWRT-FTTR-Mesh");
	(void)snprintf(tx_intent.passphrase, sizeof(tx_intent.passphrase), "SuperSecret2026!");
	tx_intent.akm_mask = ZMESH_AKM_PSK2_SAE;
	assert(zmesh_wsc_build_m2_cmdu(&reg, ruid, &tx_intent, 7U, NULL,
				       m2_cmdu, sizeof(m2_cmdu), &m2_len) == ZMESH_OK);
	assert(zmesh_cmdu_parse(m2_cmdu, m2_len, &hdr, &tlvs) == ZMESH_OK);
	wsc_tlv = zmesh_tlv_find(&tlvs, ZMESH_TLV_WSC);
	assert(wsc_tlv != NULL);
	assert(zmesh_wsc_parse_m2_tlv(&enr, wsc_tlv->val, wsc_tlv->len, &rx_intent) == ZMESH_OK);
	assert(strcmp(rx_intent.ssid, "ZWRT-FTTR-Mesh") == 0);
	assert(strcmp(rx_intent.passphrase, "SuperSecret2026!") == 0);
	assert(rx_intent.akm_mask == ZMESH_AKM_PSK2_SAE);
	printf("[PASS] T1: IEEE 1905.1 standard TLV IDs (0x0D..0x11) + WSC M1(0x85+0x103C)->M2 verified\n");
}

static void test_t2_zwrt_backend_probe_apply_rollback(const char *root)
{
	static struct zmesh_agent_ctx ag;
	char p[256], log_buf[160];
	struct zmesh_intent_ir intent;

	(void)snprintf(p, sizeof(p), "%s/etc/config", root); mkdir_p(p);
	(void)snprintf(p, sizeof(p), "%s/tmp/sysinfo", root); mkdir_p(p);
	(void)snprintf(p, sizeof(p), "%s/sys/class/ieee80211/phy0", root); mkdir_p(p);
	(void)snprintf(p, sizeof(p), "%s/sys/class/ieee80211/phy1", root); mkdir_p(p);
	(void)snprintf(p, sizeof(p), "%s/work", root); mkdir_p(p);

	(void)snprintf(p, sizeof(p), "%s/tmp/sysinfo/model", root);
	write_text(p, "ZTE G7615AV5\n");
	(void)snprintf(p, sizeof(p), "%s/sys/class/ieee80211/phy0/macaddress", root);
	write_text(p, "3a:f6:cf:8d:19:14\n");
	(void)snprintf(p, sizeof(p), "%s/sys/class/ieee80211/phy1/macaddress", root);
	write_text(p, "3a:f6:cf:8d:19:15\n");
	(void)snprintf(p, sizeof(p), "%s/etc/config/wireless", root);
	write_text(p,
		"config wifi-device 'radio0'\n"
		"\toption band '2g'\n"
		"\toption channel '1'\n"
		"\toption htmode 'HE40'\n"
		"\n"
		"config wifi-iface 'default_radio0'\n"
		"\toption device 'radio0'\n"
		"\toption network 'lan'\n"
		"\toption mode 'ap'\n"
		"\toption ssid 'ZWRT-2G'\n"
		"\toption encryption 'none'\n"
		"\n"
		"config wifi-device 'radio1'\n"
		"\toption band '5g'\n"
		"\toption channel '36'\n"
		"\toption htmode 'HE160'\n"
		"\n"
		"config wifi-iface 'default_radio1'\n"
		"\toption device 'radio1'\n"
		"\toption network 'lan'\n"
		"\toption mode 'ap'\n"
		"\toption ssid 'ZWRT-5G'\n"
		"\toption encryption 'none'\n");

	(void)snprintf(p, sizeof(p), "%s/work", root);
	zmesh_zwrt_set_root_prefix(root);
	zmesh_zwrt_set_work_dir(p);
	zmesh_zwrt_set_options(false, 60U, "br-lan");

	zmesh_agent_init(&ag, "br-lan", p);
	zmesh_agent_register_builtins(&ag);
	assert(zmesh_agent_select_backend(&ag, "zwrt") == ZMESH_OK);
	assert(zmesh_agent_refresh_telemetry(&ag) == ZMESH_OK);
	assert(ag.radio_count == 2U);
	assert(ag.radios[0].band == 0U && ag.radios[0].bw_mhz == 40U);
	assert(ag.radios[1].band == 1U && ag.radios[1].bw_mhz == 160U);
	assert(strcmp(ag.model, "ZTE G7615AV5") == 0);

	memset(&intent, 0, sizeof(intent));
	intent.tx_id = 42U;
	(void)snprintf(intent.ssid, sizeof(intent.ssid), "MyHome-FTTR");
	(void)snprintf(intent.passphrase, sizeof(intent.passphrase), "Pass12345678");
	intent.akm_mask = ZMESH_AKM_PSK2_SAE;
	intent.roam_11k = true;
	intent.roam_11v = true;
	intent.roam_11r = true;

	assert(zmesh_agent_apply_intent(&ag, &intent, log_buf, sizeof(log_buf)) == ZMESH_OK);
	(void)snprintf(p, sizeof(p), "%s/etc/config/wireless", root);
	assert(file_contains(p, "option ssid 'MyHome-FTTR'"));
	assert(file_contains(p, "option encryption 'sae-mixed'"));
	assert(file_contains(p, "option key 'Pass12345678'"));

	/* Idempotency check */
	assert(zmesh_agent_apply_intent(&ag, &intent, log_buf, sizeof(log_buf)) == ZMESH_OK);
	assert(strstr(log_buf, "idempotent skip") != NULL);

	/* Explicit rollback restores ZWRT-2G / ZWRT-5G */
	assert(zmesh_agent_rollback(&ag, 42U, log_buf, sizeof(log_buf)) == ZMESH_OK);
	assert(file_contains(p, "option ssid 'ZWRT-2G'"));
	assert(file_contains(p, "option ssid 'ZWRT-5G'"));

	/* Re-apply + confirm_2pc + M5-R2 FT-SAE comma-separated r0kh/r1kh & 11r->0 cleanup */
	intent.tx_id = 43U;
	intent.mdid  = 0x5A4DU;
	assert(zmesh_agent_apply_intent(&ag, &intent, log_buf, sizeof(log_buf)) == ZMESH_OK);
	assert(zmesh_agent_confirm_2pc(&ag, 43U, log_buf, sizeof(log_buf)) == ZMESH_OK);
	assert(file_contains(p, "option ssid 'MyHome-FTTR'"));
	assert(file_contains(p, "option ieee80211r '1'"));
	assert(file_contains(p, "option ft_over_ds '0'"));
	assert(file_contains(p, "option ft_psk_generate_local '0'"));
	{
		char kh[33], r0_line[80];
		assert(zmesh_derive_ft_kh_key("Pass12345678", 0x5A4DU, "MyHome-FTTR", kh));
		(void)snprintf(r0_line, sizeof(r0_line), "list r0kh 'ff:ff:ff:ff:ff:ff,*,%s'", kh);
		assert(file_contains(p, r0_line));
	}
	/* Toggle roam_11r -> false: verify ieee80211r='0' and r0kh/r1kh deleted (FG-ZRM-32)! */
	intent.tx_id = 44U;
	intent.roam_11r = false;
	assert(zmesh_agent_apply_intent(&ag, &intent, log_buf, sizeof(log_buf)) == ZMESH_OK);
	assert(zmesh_agent_confirm_2pc(&ag, 44U, log_buf, sizeof(log_buf)) == ZMESH_OK);
	assert(file_contains(p, "option ieee80211r '0'"));
	assert(!file_contains(p, "list r0kh"));
	assert(!file_contains(p, "list r1kh"));

	/* Counter-proof Bug #12 (ASAN UAF guard): detect_backhaul via brforward -> brif/pon/port_no */
	{
		uint8_t ctrl[6] = { 0xF6, 0x1A, 0xF7, 0xD3, 0x93, 0xB7 };
		struct {
			uint8_t  mac_addr[6];
			uint8_t  port_no;
			uint8_t  is_local;
			uint32_t ageing_timer_value;
			uint8_t  port_hi;
			uint8_t  pad0;
			uint16_t unused;
		} fdb_ent;
		char up_if[16] = "";
		FILE *ff;
		const struct zmesh_agent_backend_ops *ops = zmesh_agent_backend_zwrt_ops();

		(void)snprintf(p, sizeof(p), "%s/sys/class/net/br-lan/brif/pon", root);
		mkdir_p(p);
		(void)snprintf(p, sizeof(p), "%s/sys/class/net/br-lan/brif/pon/port_no", root);
		write_text(p, "0x8\n");
		memset(&fdb_ent, 0, sizeof(fdb_ent));
		memcpy(fdb_ent.mac_addr, ctrl, 6U);
		fdb_ent.port_no = 8U;
		(void)snprintf(p, sizeof(p), "%s/sys/class/net/br-lan/brforward", root);
		ff = fopen(p, "wb");
		assert(ff != NULL);
		assert(fwrite(&fdb_ent, sizeof(fdb_ent), 1U, ff) == 1U);
		assert(fclose(ff) == 0);
		assert(ops->detect_backhaul(ctrl, up_if, sizeof(up_if)) == ZMESH_LINK_WIRED);
		assert(strcmp(up_if, "pon") == 0);
		(void)unlink(p);
		(void)snprintf(p, sizeof(p), "%s/sys/class/net/br-lan/brif/pon/port_no", root);
		(void)unlink(p);
		(void)snprintf(p, sizeof(p), "%s/sys/class/net/br-lan/brif/pon", root);
		(void)rmdir(p);
	}
	printf("[PASS] T2: ZWRT OpenWrt 25.12 backend probe/apply/idempotent/rollback/2PC/brforward verified\n");
}

static void test_t3_l1_isp_pon_rejection_and_l2_guards(const char *root)
{
	static struct zmesh_fttr_adopt_ctx fc;
	struct zmesh_fttr_l1_info l1;
	char p[256], sock[128], reason[96];
	pid_t pid;

	(void)snprintf(p, sizeof(p), "%s/sys/class/net/pon", root); mkdir_p(p);
	(void)snprintf(p, sizeof(p), "%s/sys/class/net/pon/carrier", root);
	write_text(p, "1\n");
	(void)snprintf(p, sizeof(p), "%s/etc/config/zte_mesh", root);
	write_text(p, "config mesh 'global'\n\toption enabled '0'\n\toption role 'auto'\n");
	(void)snprintf(sock, sizeof(sock), "%s/pond.sock", root);

	zmesh_fttr_adopt_init(&fc, "br-lan", true, false, false);
	zmesh_fttr_adopt_set_paths(&fc, root, sock);

	/* Case A: Normal ISP ZTE OLT (NOT ZWRT-FTTR) MUST be rejected! */
	pid = start_mock_pond(sock,
			      "{\"olt_vendor_id\":\"ZTEG\",\"olt_equipment_id\":\"C600-OLT\"}\n",
			      "{\"service_ready\":true,\"count\":2}\n");
	assert(!zmesh_fttr_check_l1(&fc, &l1));
	assert(l1.pond_reachable && !l1.is_zwrt_fttr && l1.service_ready);
	stop_mock_pond(pid, sock);

	/* Case B: ZWRT-FTTR OLT still in O3 (service_ready=false) MUST be rejected! */
	pid = start_mock_pond(sock,
			      "{\"olt_vendor_id\":\"ZTEG\",\"olt_equipment_id\":\"ZWRT-FTTR\"}\n",
			      "{\"service_ready\":false,\"count\":0}\n");
	assert(!zmesh_fttr_check_l1(&fc, &l1));
	assert(l1.is_zwrt_fttr && !l1.service_ready);
	stop_mock_pond(pid, sock);

	/* Case C: ZWRT-FTTR O5 + service_ready=true + pon/carrier=1 -> L1 PASS */
	pid = start_mock_pond(sock,
			      "{\"olt_vendor_id\":\"ZTEG\",\"olt_equipment_id\":\"ZWRT-FTTR\"}\n",
			      "{\"service_ready\":true,\"count\":2}\n");
	assert(zmesh_fttr_check_l1(&fc, &l1));
	assert(l1.is_zwrt_fttr && l1.service_ready && l1.pon_carrier);
	stop_mock_pond(pid, sock);

	/* L0/L2 Guard A: Local Controller yields */
	(void)snprintf(p, sizeof(p), "%s/etc/config/zte_mesh", root);
	write_text(p, "config mesh 'global'\n\toption enabled '1'\n\toption role 'controller'\n");
	assert(zmesh_fttr_should_yield(&fc, reason, sizeof(reason)));
	assert(!zmesh_fttr_check_l2(&fc, reason, sizeof(reason)));

	/* L0/L2 Guard B: Active FTTR Master (zte-fttrd online_count=1) yields */
	write_text(p, "config mesh 'global'\n\toption enabled '0'\n\toption role 'auto'\n");
	(void)snprintf(p, sizeof(p), "%s/tmp/zte-fttr-status.json", root);
	write_text(p, "{\"hw_ready\":true,\"laser_on\":true,\"online_count\":1}\n");
	assert(zmesh_fttr_should_yield(&fc, reason, sizeof(reason)));
	(void)unlink(p);

	/* L2 Guard C: Active ISP PPPoE WAN blocks adoption */
	(void)snprintf(p, sizeof(p), "%s/sys/class/net/pppoe-wan", root); mkdir_p(p);
	(void)snprintf(p, sizeof(p), "%s/sys/class/net/pppoe-wan/carrier", root);
	write_text(p, "1\n");
	assert(!zmesh_fttr_check_l2(&fc, reason, sizeof(reason)));
	write_text(p, "0\n");
	assert(zmesh_fttr_check_l2(&fc, reason, sizeof(reason)));

	printf("[PASS] T3: L1 ISP-PON rejection & L0/L2 Controller/Master/PPPoE guards verified\n");
}

static void test_t4_l3_scheme_a_handshake_adopt_confirm_and_rollback(const char *root)
{
	static struct zmesh_agent_ctx ag;
	static struct zmesh_fttr_adopt_ctx fc;
	char p[256], sock[128];
	int sv[2];
	pid_t pid;
	bool reopen = false;
	uint8_t local_mac[6] = { 0x3A, 0xF6, 0xCF, 0x8D, 0x19, 0x13 };
	uint8_t peer_sub[6]  = { 0xAA, 0xBB, 0xCC, 0x11, 0x22, 0x33 };
	uint8_t master_mac[6] = { 0x3A, 0xF6, 0xCF, 0x8D, 0x20, 0x01 };
	uint8_t frame[256], cmdu[128];
	size_t clen = 0U;

	(void)snprintf(p, sizeof(p), "%s/sys/class/net/br-lan/brif", root); mkdir_p(p);
	(void)snprintf(p, sizeof(p), "%s/etc/config/network", root);
	write_text(p, "config interface 'lan'\n\toption proto 'static'\n\toption ipaddr '192.168.1.1'\n");
	(void)snprintf(p, sizeof(p), "%s/etc/config/dhcp", root);
	write_text(p, "config dhcp 'lan'\n\toption dhcpv4 'server'\n");
	(void)snprintf(p, sizeof(p), "%s/etc/config/firewall", root);
	write_text(p, "config defaults\n");
	(void)snprintf(sock, sizeof(sock), "%s/pond_l3.sock", root);

	pid = start_mock_pond(sock,
			      "{\"olt_vendor_id\":\"ZTEG\",\"olt_equipment_id\":\"ZWRT-FTTR\"}\n",
			      "{\"service_ready\":true,\"count\":2}\n");

	zmesh_agent_init(&ag, "br-lan", root);
	memcpy(ag.al_mac, local_mac, 6U);

	zmesh_fttr_adopt_init(&fc, "br-lan", true, false, false);
	zmesh_fttr_adopt_set_paths(&fc, root, sock);
	fc.deadman_sec = 2U; /* Fast dead-man test for rollback path */

	assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0);
	zmesh_fttr_adopt_attach_probe_fd(&fc, sv[0], local_mac);

	/* First tick enters L3 probing & emits 1905.1 discovery/search over `pon` */
	zmesh_fttr_adopt_tick(&fc, &ag, 10000ULL, &reopen);
	assert(fc.state == ZMESH_FTTR_ST_PROBING_L3);
	assert(!reopen);
	assert(fc.probe_tx_cnt >= 2U);

	/* Inject a peer Sub ONT 0x0000 Discovery -> MUST NOT trigger adoption! */
	assert(zmesh_1905_build_discovery(cmdu, sizeof(cmdu), &clen, 1U,
					  peer_sub, peer_sub, NULL) == ZMESH_OK);
	memcpy(frame, ZMESH_1905_MCAST_MAC, 6U);
	memcpy(frame + 6, peer_sub, 6U);
	frame[12] = 0x89U; frame[13] = 0x3AU;
	memcpy(frame + 14, cmdu, clen);
	assert(send(sv[1], frame, 14U + clen, 0) > 0);
	assert(!zmesh_fttr_handle_probe_rx(&fc, &ag));
	assert(fc.probe_rx_ctrl_cnt == 0U);

	/* Inject Master Controller 0x0008 AP-Autoconfig Response -> confirms L3! */
	assert(zmesh_1905_build_autocfg_resp(cmdu, sizeof(cmdu), &clen, 2U,
					     ZMESH_1905_BAND_5G, NULL) == ZMESH_OK);
	memcpy(frame, local_mac, 6U);
	memcpy(frame + 6, master_mac, 6U);
	frame[12] = 0x89U; frame[13] = 0x3AU;
	memcpy(frame + 14, cmdu, clen);
	assert(send(sv[1], frame, 14U + clen, 0) > 0);
	assert(zmesh_fttr_handle_probe_rx(&fc, &ag));
	assert(fc.probe_rx_ctrl_cnt == 1U);
	assert(memcmp(fc.ctrl_mac, master_mac, 6U) == 0);

	/* Next tick executes atomic adoption, sets need_reopen_l2, arms 2PC */
	zmesh_fttr_adopt_tick(&fc, &ag, 14000ULL, &reopen);
	assert(reopen == true);
	assert(fc.state == ZMESH_FTTR_ST_ADOPTING_2PC);
	assert(zmesh_fttr_is_pon_bridged(&fc));
	(void)snprintf(p, sizeof(p), "%s/etc/zte-mesh-net-pending", root);
	assert(access(p, F_OK) == 0);

	/* A pin left from before an unbind does not confirm, also with DHCPv4 */
	ag.controller_pinned = true;
	zmesh_agent_release_controller(&ag);
	(void)snprintf(p, sizeof(p), "%s/tmp/zmesh-test-dhcp-ok", root);
	write_text(p, "192.168.2.150\n");
	zmesh_fttr_adopt_tick(&fc, &ag, 14500ULL, &reopen);
	assert(fc.state == ZMESH_FTTR_ST_ADOPTING_2PC);

	/* Confirm 2PC once DHCPv4 + Controller pinned -> removes pending sentinel! */
	ag.controller_pin_stale = false;
	zmesh_fttr_adopt_tick(&fc, &ag, 15000ULL, &reopen);
	assert(fc.state == ZMESH_FTTR_ST_ADOPTED);
	(void)snprintf(p, sizeof(p), "%s/etc/zte-mesh-net-pending", root);
	assert(access(p, F_OK) != 0);
	assert(fc.probe_rx_ctrl_cnt == 0U);

	/* pon leaves br-lan later: no adoption on the old Controller reply */
	close(sv[1]);
	(void)snprintf(p, sizeof(p), "%s/sys/class/net/br-lan/brif/pon", root);
	(void)rmdir(p);
	assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0);
	zmesh_fttr_adopt_attach_probe_fd(&fc, sv[0], local_mac);
	zmesh_fttr_adopt_tick(&fc, &ag, 19000ULL, &reopen);
	assert(fc.state == ZMESH_FTTR_ST_PROBING_L3);
	assert(fc.probe_rx_ctrl_cnt == 0U);

	close(sv[1]);
	zmesh_fttr_adopt_close(&fc);
	stop_mock_pond(pid, sock);

	/* Rollback counter-proof: unconfirmed adoption auto-restores network config */
	(void)snprintf(p, sizeof(p), "%s/sys/class/net/br-lan/brif/pon", root);
	(void)rmdir(p);
	(void)snprintf(p, sizeof(p), "%s/tmp/zmesh-test-dhcp-ok", root);
	(void)unlink(p);
	(void)snprintf(p, sizeof(p), "%s/etc/config/network", root);
	write_text(p, "config interface 'lan'\n\toption proto 'static'\n\toption ipaddr '192.168.1.1'\n");

	(void)snprintf(p, sizeof(p), "%s/etc/config/pon", root);
	write_text(p, "config pon 'main'\n\toption fttr_slave '0'\n");

	pid = start_mock_pond(sock,
			      "{\"olt_vendor_id\":\"ZTEG\",\"olt_equipment_id\":\"ZWRT-FTTR\"}\n",
			      "{\"service_ready\":true,\"count\":2}\n");
	zmesh_fttr_adopt_init(&fc, "br-lan", true, false, false);
	zmesh_fttr_adopt_set_paths(&fc, root, sock);
	fc.deadman_sec = 1U;
	assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0);
	zmesh_fttr_adopt_attach_probe_fd(&fc, sv[0], local_mac);
	ag.controller_pinned = false;
	zmesh_fttr_adopt_tick(&fc, &ag, 20000ULL, &reopen);
	assert(send(sv[1], frame, 14U + clen, 0) > 0);
	assert(zmesh_fttr_handle_probe_rx(&fc, &ag));
	zmesh_fttr_adopt_tick(&fc, &ag, 24000ULL, &reopen);
	assert(fc.state == ZMESH_FTTR_ST_ADOPTING_2PC);
	/* Simulate modified network config while unconfirmed */
	(void)snprintf(p, sizeof(p), "%s/etc/config/network", root);
	write_text(p, "config interface 'lan'\n\toption proto 'dhcp'\n\toption fttr_slave '1'\n");
	(void)snprintf(p, sizeof(p), "%s/etc/config/pon", root);
	write_text(p, "config pon 'main'\n\toption fttr_slave '1'\n");
	/* Wait 2s for 1s detached setsid dead-man watchdog to auto-rollback */
	(void)sleep(2U);
	assert(file_contains(p, "option fttr_slave '0'"));
	(void)unlink(p);
	(void)snprintf(p, sizeof(p), "%s/etc/config/network", root);
	assert(file_contains(p, "option ipaddr '192.168.1.1'"));
	(void)snprintf(p, sizeof(p), "%s/etc/zte-mesh-net-pending", root);
	assert(access(p, F_OK) != 0);

	close(sv[1]);
	zmesh_fttr_adopt_close(&fc);
	stop_mock_pond(pid, sock);
	printf("[PASS] T4: L3 Scheme A handshake, peer-ONT reject, atomic adopt, 2PC confirm & dead-man rollback verified\n");
}

static void test_t5_fttr_hardening_and_slave_yield_fix(const char *root)
{
	struct zmesh_fttr_adopt_ctx fc;
	struct zmesh_fttr_l1_info l1;
	char p[256], reason[96], script[3072], tok[64];
	char sock[96];
	pid_t pid;

	/* 1. #398 regression fix: adopted FTTR slave (enabled=0 + fttr_slave=1) MUST NOT yield */
	(void)snprintf(p, sizeof(p), "%s/etc/config", root);
	mkdir_p(p);
	(void)snprintf(p, sizeof(p), "%s/etc/config/zte_mesh", root);
	unlink(p);
	(void)snprintf(p, sizeof(p), "%s/etc/config/prplmesh", root);
	unlink(p);
	(void)snprintf(p, sizeof(p), "%s/etc/config/zte_fttr", root);
	unlink(p);
	(void)snprintf(p, sizeof(p), "%s/etc/config/zmesh", root);
	write_text(p,
		   "config zmesh 'global'\n"
		   "\toption enabled '0'\n"
		   "\toption role 'agent'\n"
		   "\toption fttr_slave '1'\n");
	zmesh_fttr_adopt_init(&fc, "br-lan", true, true, false);
	zmesh_fttr_adopt_set_paths(&fc, root, "/tmp/nonexistent-pond.sock");
	assert(!zmesh_fttr_should_yield(&fc, reason, sizeof(reason)));

	/* 2. Standalone disabled zmesh (enabled=0, no fttr_slave) MUST still yield (#398 guard) */
	write_text(p,
		   "config zmesh 'global'\n"
		   "\toption enabled '0'\n"
		   "\toption role 'controller'\n");
	assert(zmesh_fttr_should_yield(&fc, reason, sizeof(reason)));
	assert(strstr(reason, "enabled=0") != NULL);

	/* 2b. No role set means the controller default: yields as well */
	write_text(p, "config zmesh 'global'\n\toption enabled '0'\n");
	assert(zmesh_fttr_should_yield(&fc, reason, sizeof(reason)));
	assert(strcmp(reason, "local zmesh enabled=0") == 0);

	/* 2c. Agent waiting for a controller (zmeshd off, not adopted yet) MUST NOT yield */
	write_text(p,
		   "config zmesh 'global'\n"
		   "\toption enabled '0'\n"
		   "\toption role 'agent'\n"
		   "\toption onboard_state 'unconfigured'\n");
	assert(!zmesh_fttr_should_yield(&fc, reason, sizeof(reason)));
	assert(zmesh_fttr_check_l2(&fc, reason, sizeof(reason)));

	/* 2d. ... but user_disabled=1 on it (Mesh switched off in LuCI) MUST yield */
	write_text(p,
		   "config zmesh 'global'\n"
		   "\toption enabled '0'\n"
		   "\toption role 'agent'\n"
		   "\toption user_disabled '1'\n");
	assert(zmesh_fttr_should_yield(&fc, reason, sizeof(reason)));
	assert(strstr(reason, "user_disabled=1") != NULL);

	/* 3. user_disabled=1 MUST ALWAYS yield, even when fttr_slave=1 */
	write_text(p,
		   "config zmesh 'global'\n"
		   "\toption enabled '0'\n"
		   "\toption role 'agent'\n"
		   "\toption fttr_slave '1'\n"
		   "\toption user_disabled '1'\n");
	assert(zmesh_fttr_should_yield(&fc, reason, sizeof(reason)));
	assert(strstr(reason, "user_disabled=1") != NULL);

	/* 4. read_mesh_option prefers zmesh over zte_mesh for L2 auto_adopt_fttr */
	write_text(p,
		   "config zmesh 'global'\n"
		   "\toption enabled '1'\n"
		   "\toption role 'agent'\n"
		   "\toption auto_adopt_fttr '0'\n");
	assert(!zmesh_fttr_check_l2(&fc, reason, sizeof(reason)));
	assert(strstr(reason, "auto_adopt_fttr=0") != NULL);

	/* 5. fttr_cascade=1 allows daisy-chain even when local zte-fttrd master is active */
	write_text(p,
		   "config zmesh 'global'\n"
		   "\toption enabled '1'\n"
		   "\toption role 'agent'\n"
		   "\toption fttr_cascade '1'\n");
	(void)snprintf(p, sizeof(p), "%s/tmp", root);
	mkdir_p(p);
	(void)snprintf(p, sizeof(p), "%s/tmp/zte_fttrd.status", root);
	write_text(p, "{\"laser_on\":true,\"online_count\":1}\n");
	assert(zmesh_fttr_cascade_enabled(&fc));
	assert(!zmesh_fttr_should_yield(&fc, reason, sizeof(reason)));
	unlink(p);

	/* 6. L1 authentication_status gate: 0/2/3 reject, 1/null/absent accept */
	(void)snprintf(sock, sizeof(sock), "/tmp/test-pond-auth-%ld.sock", (long)getpid());
	pid = start_mock_pond(
		sock,
		"{\"olt_vendor_id\":\"ZTEG\",\"olt_equipment_id\":\"ZWRT-FTTR-G7615\",\"sn\":\"ZTEG12345678\",\"authentication_status\":0}\n",
		"{\"service_ready\":true}\n");
	zmesh_fttr_adopt_set_paths(&fc, root, sock);
	assert(!zmesh_fttr_check_l1(&fc, &l1));
	assert(l1.pond_reachable && l1.is_zwrt_fttr && l1.service_ready && !l1.auth_ok);
	stop_mock_pond(pid, sock);

	pid = start_mock_pond(
		sock,
		"{\"olt_vendor_id\":\"ZTEG\",\"olt_equipment_id\":\"ZWRT-FTTR-G7615\",\"sn\":\"ZTEG12345678\",\"authentication_status\":1}\n",
		"{\"service_ready\":true}\n");
	assert(zmesh_fttr_check_l1(&fc, &l1));
	assert(l1.auth_ok);
	stop_mock_pond(pid, sock);

	/* 7. Token sanitizer strips quotes/backslashes/control chars */
	(void)snprintf(tok, sizeof(tok), "ZWRT\"FTTR\\X\x01'ok`  ");
	zmesh_fttr_sanitize_token(tok);
	assert(strcmp(tok, "ZWRTFTTRXok") == 0);

	/* 8. Unbind script respects fc->bridge, preserves backup role, defers reload */
	zmesh_fttr_adopt_init(&fc, "br-mesh0", true, true, false);
	zmesh_fttr_adopt_set_paths(&fc, root, sock);
	assert(zmesh_fttr_unbind_script(&fc, script, sizeof(script)));
	assert(strstr(script, "BR='br-mesh0'") != NULL);
	assert(strstr(script, "user_disabled='1'") != NULL);
	assert(strstr(script, "sleep 1; /etc/init.d/dnsmasq restart") != NULL);
	assert(strstr(script, "zmesh.global.role='controller'") == NULL);
	/* pon: fttr_slave as before the adoption, never the whole file */
	assert(strstr(script, "pon.main.fttr_slave=\"${PON_FS:-0}\"") != NULL);
	assert(strstr(script, "zmesh zte_mesh; do") != NULL);
	/* the rescue LAN gets its WAN back, the adoption had switched it off */
	assert(strstr(script, "uci -q delete network.wan.auto") != NULL);
	assert(strstr(script, "uci -q delete network.wan6.auto") != NULL);
	assert(zmesh_fttr_unbind(&fc));
	assert(fc.state == ZMESH_FTTR_ST_YIELDED);
	zmesh_fttr_adopt_close(&fc);

	printf("[PASS] T5: FTTR hardening (#387) & #398 slave-yield regression fix verified\n");
}

/*
 * ISP-WAN guard: only a routed WAN on pon.<vid> blocks. The FTTR
 * management VLAN of a ZWRT master (zte-pon-mgmt pon_mgmt on pon.<vid>,
 * defaultroute 0, tagged zte_pon_mgmt) and bridged VLANs never do.
 */
static void test_t6_isp_wan_guard_mgmt_vlan(const char *root)
{
	static struct zmesh_fttr_adopt_ctx fc;
	char p[256], net[256], zm[256], zt[256], reason[96];
	static const char mgmt[] =
		"config interface 'lan'\n\toption device 'br-lan'\n\toption proto 'dhcp'\n\n"
		"config device 'pon_mgmt_dev'\n\toption zte_pon_mgmt '1'\n\toption type '8021q'\n"
		"\toption ifname 'pon'\n\toption vid '4000'\n\toption name 'pon.4000'\n\n"
		"config interface 'pon_mgmt'\n\toption zte_pon_mgmt '1'\n\toption device 'pon.4000'\n"
		"\toption proto 'dhcp'\n\toption defaultroute '0'\n\toption peerdns '0'\n";

	(void)snprintf(net, sizeof(net), "%s/etc/config/network", root);
	(void)snprintf(zm, sizeof(zm), "%s/etc/config/zmesh", root);
	(void)snprintf(zt, sizeof(zt), "%s/etc/config/zte_mesh", root);
	write_text(zm, "config zmesh 'global'\n\toption enabled '0'\n\toption role 'agent'\n");
	write_text(zt, "config mesh 'global'\n\toption enabled '0'\n");
	(void)snprintf(p, sizeof(p), "%s/sys/class/net/pppoe-wan/carrier", root);
	write_text(p, "0\n");
	(void)snprintf(p, sizeof(p), "%s/sys/class/net/pon.4000", root); mkdir_p(p);
	(void)snprintf(p, sizeof(p), "%s/sys/class/net/pon.4000/carrier", root);
	write_text(p, "1\n");
	(void)snprintf(p, sizeof(p), "%s/sys/class/net/pon.46", root); mkdir_p(p);
	(void)snprintf(p, sizeof(p), "%s/sys/class/net/pon.46/carrier", root);
	write_text(p, "1\n");

	zmesh_fttr_adopt_init(&fc, "br-lan", true, false, false);
	zmesh_fttr_adopt_set_paths(&fc, root, NULL);

	/* No network config: a pon.<vid> carrier alone is no ISP WAN */
	(void)unlink(net);
	assert(zmesh_fttr_check_l2(&fc, reason, sizeof(reason)));

	/* Management VLAN up (the bench slave after an unbind) */
	write_text(net, mgmt);
	assert(zmesh_fttr_check_l2(&fc, reason, sizeof(reason)));

	/* Untagged copy with defaultroute 0 is skipped by the zte-core rule */
	write_text(net, "config interface 'hostvlan'\n\toption device 'pon.4000'\n"
		   "\toption proto 'dhcp'\n\toption defaultroute '0'\n");
	assert(zmesh_fttr_check_l2(&fc, reason, sizeof(reason)));

	/* An interface on the device a tagged device section names is skipped */
	write_text(net, "config device\n\toption zte_pon_mgmt '1'\n\toption name 'pon.4000'\n\n"
		   "config interface 'other'\n\toption device 'pon.4000'\n\toption proto 'dhcp'\n");
	assert(zmesh_fttr_check_l2(&fc, reason, sizeof(reason)));

	/* Routed ISP WAN on pon.46 next to the management VLAN blocks */
	{
		static char buf[1024];

		(void)snprintf(buf, sizeof(buf), "%s\nconfig interface 'wan'\n"
			       "\toption device 'pon.46'\n\toption proto 'dhcp'\n", mgmt);
		write_text(net, buf);
		assert(!zmesh_fttr_check_l2(&fc, reason, sizeof(reason)));
		assert(strcmp(reason, "active ISP pppoe/pon.vlan WAN") == 0);

		/* ... but not while its carrier is down, nor when switched off */
		(void)snprintf(p, sizeof(p), "%s/sys/class/net/pon.46/carrier", root);
		write_text(p, "0\n");
		assert(zmesh_fttr_check_l2(&fc, reason, sizeof(reason)));
		write_text(p, "1\n");
		(void)snprintf(buf, sizeof(buf), "%s\nconfig interface 'wan'\n"
			       "\toption device 'pon.46'\n\toption proto 'dhcp'\n"
			       "\toption auto '0'\n", mgmt);
		write_text(net, buf);
		assert(zmesh_fttr_check_l2(&fc, reason, sizeof(reason)));
	}

	/* IPTV-style bridge port, and a reserved name, are no WAN */
	write_text(net, "config interface 'wan'\n\toption device 'pon.46'\n\toption proto 'static'\n");
	assert(!zmesh_fttr_check_l2(&fc, reason, sizeof(reason)));
	(void)snprintf(p, sizeof(p), "%s/sys/class/net/pon.46/brport", root); mkdir_p(p);
	assert(zmesh_fttr_check_l2(&fc, reason, sizeof(reason)));
	(void)rmdir(p);
	write_text(net, "config interface 'iptv'\n\toption device 'pon.46'\n\toption proto 'dhcp'\n");
	assert(zmesh_fttr_check_l2(&fc, reason, sizeof(reason)));

	/* A wan on bare pon (what an adoption bridges) does not block */
	(void)snprintf(p, sizeof(p), "%s/sys/class/net/pon/carrier", root);
	write_text(p, "1\n");
	write_text(net, "config interface 'wan'\n\toption device 'pon'\n\toption proto 'dhcp'\n");
	assert(zmesh_fttr_check_l2(&fc, reason, sizeof(reason)));

	/* PPPoE WAN on a PON VLAN: the pppoe-<iface> netdev carries the state */
	write_text(net, "config interface 'wan'\n\toption device 'pon.35'\n\toption proto 'pppoe'\n");
	assert(zmesh_fttr_check_l2(&fc, reason, sizeof(reason)));
	(void)snprintf(p, sizeof(p), "%s/sys/class/net/pppoe-wan/carrier", root);
	write_text(p, "1\n");
	assert(!zmesh_fttr_check_l2(&fc, reason, sizeof(reason)));
	write_text(p, "0\n");

	/* Names and uci booleans as zte-core reads them: any case */
	write_text(net, "config interface 'IPTV_46'\n\toption device 'pon.46'\n\toption proto 'dhcp'\n");
	assert(zmesh_fttr_check_l2(&fc, reason, sizeof(reason)));
	write_text(net, "config interface 'LAN2'\n\toption device 'pon.46'\n\toption proto 'dhcp'\n");
	assert(zmesh_fttr_check_l2(&fc, reason, sizeof(reason)));
	write_text(net, "config interface 'pon_MGMT'\n\toption device 'pon.46'\n\toption proto 'dhcp'\n");
	assert(zmesh_fttr_check_l2(&fc, reason, sizeof(reason)));
	write_text(net, "config interface 'wan'\n\toption device 'pon.46'\n\toption proto 'dhcp'\n"
		   "\toption auto 'False'\n");
	assert(zmesh_fttr_check_l2(&fc, reason, sizeof(reason)));
	write_text(net, "config interface 'wan'\n\toption device 'pon.46'\n\toption proto 'dhcp'\n"
		   "\toption disabled 'YES'\n");
	assert(zmesh_fttr_check_l2(&fc, reason, sizeof(reason)));
	write_text(net, "config device\n\toption zte_pon_mgmt 'On'\n\toption name 'pon.46'\n\n"
		   "config interface 'other'\n\toption device 'pon.46'\n\toption proto 'dhcp'\n");
	assert(zmesh_fttr_check_l2(&fc, reason, sizeof(reason)));
	/* zte-core matches the reserved names as prefixes only */
	write_text(net, "config interface 'wan_iptv'\n\toption device 'pon.46'\n\toption proto 'dhcp'\n");
	assert(!zmesh_fttr_check_l2(&fc, reason, sizeof(reason)));

	/* A routed WAN after more than 16 interface sections still blocks */
	{
		static char buf[4096];
		size_t off = 0U;
		int k;

		for (k = 0; k < 24; ++k)
			off += (size_t)snprintf(buf + off, sizeof(buf) - off,
						"config interface 'lan%d'\n\toption device 'br-lan%d'\n"
						"\toption proto 'static'\n\n", k, k);
		(void)snprintf(buf + off, sizeof(buf) - off,
			       "config interface 'wan'\n\toption device 'pon.46'\n\toption proto 'dhcp'\n");
		write_text(net, buf);
		assert(!zmesh_fttr_check_l2(&fc, reason, sizeof(reason)));
		assert(strcmp(reason, "active ISP pppoe/pon.vlan WAN") == 0);

		/* A management device declared after the interface on it */
		(void)snprintf(buf, sizeof(buf),
			       "config interface 'other'\n\toption device 'pon.46'\n\toption proto 'dhcp'\n\n"
			       "config device\n\toption zte_fttr_mgmt '1'\n\toption name 'pon.46'\n");
		write_text(net, buf);
		assert(zmesh_fttr_check_l2(&fc, reason, sizeof(reason)));

		/* IPv6-only dhcpv6 WAN on pon.46 still blocks */
		write_text(net, "config interface 'wan6'\n\toption device 'pon.46'\n\toption proto 'dhcpv6'\n");
		assert(!zmesh_fttr_check_l2(&fc, reason, sizeof(reason)));

		/* Custom-named 802.1q VLAN device backed by pon blocks when carrier=1 */
		{
			char vdir[256], vcar[280];
			(void)snprintf(vdir, sizeof(vdir), "%s/sys/class/net/wan_vlan", root);
			mkdir_p(vdir);
			(void)snprintf(vcar, sizeof(vcar), "%s/carrier", vdir);
			write_text(vcar, "1\n");
			write_text(net,
				   "config device\n\toption type '8021q'\n\toption ifname 'pon'\n\toption name 'wan_vlan'\n\n"
				   "config interface 'wan'\n\toption device 'wan_vlan'\n\toption proto 'dhcp'\n");
			assert(!zmesh_fttr_check_l2(&fc, reason, sizeof(reason)));
			(void)unlink(vcar);
		}
	}

	(void)unlink(net);
	(void)unlink(zm);
	write_text(zt, "config mesh 'global'\n\toption enabled '0'\n\toption role 'auto'\n");
	printf("[PASS] T6: ISP-WAN guard ignores the FTTR management VLAN, blocks a routed PON WAN\n");
}

int main(void)
{
	char root[96];

	(void)snprintf(root, sizeof(root), "/tmp/zmesh-zwrt-fttr-test-%ld", (long)getpid());
	mkdir_p(root);

	test_t1_ieee1905_standard_tlvs_and_wsc();
	test_t2_zwrt_backend_probe_apply_rollback(root);
	test_t3_l1_isp_pon_rejection_and_l2_guards(root);
	test_t4_l3_scheme_a_handshake_adopt_confirm_and_rollback(root);
	test_t5_fttr_hardening_and_slave_yield_fix(root);
	test_t6_isp_wan_guard_mgmt_vlan(root);

	printf("[PASS] All ZWRT + FTTR Scheme A counter-proof tests passed!\n");
	return 0;
}
