/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_qwrt_e2e.c — Stage Q3 End-to-End Controller <-> zmesh-agent (qwrt-qcom)
 *                   Live L2 0x893A Ethernet & UDP "ZM19" Transport Suite
 *
 * Verifies full wire-to-hardware integration over live non-blocking kernel
 * SOCK_DGRAM pairs (both raw 14B Ethernet 0x893A frames and 14B "ZM19" UDP
 * datagrams) against the 3-radio QWRT R26.12.5 (jdcloud_ax6600) digital twin:
 *  1. Live L2 0x893A Ethernet framing (60B min padding, loop-back MAC filter,
 *     non-0x893A drop) + Commercial EasyMesh R2 + WSC M1-M2 onboarding
 *     (QWRT-038 dual-band 0x0008 inflight guard & QWRT-032 0x000A Renew)
 *  2. Multi-radio 0x0002 -> 0x0003 Topology Response (1 eth + 3 Wi-Fi + 3 STAs)
 *  3. Live UDP "ZM19" ZMesh-Ext v1 (OUI 02:5A:4D) auto-upgrade + HMAC-SHA256
 *     co-bundled EXT_2PC_CTRL(PREPARE) + EXT_INTENT_DELTA -> ACK -> COMMIT
 *  4. EasyMesh R2 0x8002 -> 0x8003 subband-accurate AP_CAP_REPORT,
 *     0x8006 -> 0x8007 CHAN_SEL_RESP, 0x800B -> 0x800C 3-radio/3-STA metrics,
 *     0x8014 BTM with BSSID->VAP resolution, and 0x8016 timed deny-ACL expiry
 *  5. Atomic status.json materialization
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "zmesh_agent.h"
#include "zmesh_agent_net.h"
#include "zmesh_backend_qwrt.h"

#include <assert.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static char    g_root[160];
static char    g_wdir[160];
static uint8_t g_ctrl_pkt[1600];
static uint8_t g_ctrl_cmdu[1536];
static uint8_t g_ag_rx[1536];
static uint8_t g_ag_tx[1536];
static char    g_status_buf[4096];
static char    g_fbuf[8192];

static void mkdir_p(const char *dir)
{
	char tmp[240];
	size_t i, len = strlen(dir);

	assert(len < sizeof(tmp));
	memcpy(tmp, dir, len + 1U);
	for (i = 1U; i < len; ++i) {
		if (tmp[i] == '/') {
			tmp[i] = '\0';
			(void)mkdir(tmp, 0755);
			tmp[i] = '/';
		}
	}
	(void)mkdir(tmp, 0755);
}

static void write_rel(const char *rel, const char *content, mode_t mode)
{
	char full[256], dir[256], *slash;
	int fd;
	size_t len = strlen(content);

	(void)snprintf(full, sizeof(full), "%s%s", g_root, rel);
	memcpy(dir, full, strlen(full) + 1U);
	slash = strrchr(dir, '/');
	if (slash) {
		*slash = '\0';
		mkdir_p(dir);
	}
	fd = open(full, O_WRONLY | O_CREAT | O_TRUNC, mode);
	assert(fd >= 0);
	assert(write(fd, content, len) == (ssize_t)len);
	(void)close(fd);
}

static const char *read_rel(const char *rel)
{
	char full[256];
	int fd;
	ssize_t n;

	(void)snprintf(full, sizeof(full), "%s%s", g_root, rel);
	fd = open(full, O_RDONLY);
	if (fd < 0) {
		g_fbuf[0] = '\0';
		return g_fbuf;
	}
	n = read(fd, g_fbuf, sizeof(g_fbuf) - 1U);
	(void)close(fd);
	g_fbuf[(n > 0) ? (size_t)n : 0U] = '\0';
	return g_fbuf;
}

static void setup_e2e_twin(void)
{
	char link_dst[256];

	(void)snprintf(g_root, sizeof(g_root), "/tmp/zmesh-qwrt-e2e-%d", (int)getpid());
	(void)snprintf(g_wdir, sizeof(g_wdir), "%s/tmp/zmesh-agent", g_root);
	mkdir_p(g_root);
	mkdir_p(g_wdir);

	write_rel("/etc/openwrt_release",
		  "DISTRIB_ID='QWRT'\nDISTRIB_REVISION='R26.12.5 (QSDK 12.5)'\n", 0644);
	write_rel("/tmp/sysinfo/board_name", "jdcloud,ax6600\n", 0644);
	write_rel("/lib/wifi/qcawificfg80211.sh", "# qsdk12\n", 0644);
	write_rel("/sys/module/ecm/initstate", "live\n", 0644);
	write_rel("/sys/kernel/debug/ecm/ecm_db/defunct_all", "0\n", 0644);

	write_rel("/sys/class/net/wifi0/address", "00:03:7f:aa:bb:00\n", 0644);
	write_rel("/sys/class/net/wifi0/txchains", "4\n", 0644);
	write_rel("/sys/class/net/wifi0/rxchains", "4\n", 0644);
	write_rel("/sys/class/net/wifi0/hwcaps", "802.11an/ac/ax\n", 0644);
	write_rel("/sys/class/net/wifi0/5g_maxchwidth", "160\n", 0644);
	write_rel("/sys/class/net/wifi0/5g_subband", "high\n", 0644);

	write_rel("/sys/class/net/wifi1/address", "00:03:7f:aa:bb:01\n", 0644);
	write_rel("/sys/class/net/wifi1/txchains", "2\n", 0644);
	write_rel("/sys/class/net/wifi1/rxchains", "2\n", 0644);
	write_rel("/sys/class/net/wifi1/hwcaps", "802.11bgn/ax\n", 0644);

	write_rel("/sys/class/net/wifi2/address", "00:03:7f:aa:bb:02\n", 0644);
	write_rel("/sys/class/net/wifi2/txchains", "2\n", 0644);
	write_rel("/sys/class/net/wifi2/rxchains", "2\n", 0644);
	write_rel("/sys/class/net/wifi2/hwcaps", "802.11an/ac/ax\n", 0644);
	write_rel("/sys/class/net/wifi2/5g_maxchwidth", "80\n", 0644);
	write_rel("/sys/class/net/wifi2/5g_subband", "low\n", 0644);

	write_rel("/sys/class/net/ath0/parent", "wifi0\n", 0644);
	write_rel("/sys/class/net/ath0/address", "06:03:7f:aa:bb:00\n", 0644);
	write_rel("/sys/class/net/ath1/parent", "wifi1\n", 0644);
	write_rel("/sys/class/net/ath1/address", "06:03:7f:aa:bb:01\n", 0644);
	write_rel("/sys/class/net/ath2/parent", "wifi2\n", 0644);
	write_rel("/sys/class/net/ath2/address", "06:03:7f:aa:bb:02\n", 0644);

	write_rel("/var/run/hostapd-wifi0/ath0", "", 0600);
	write_rel("/var/run/hostapd-wifi1/ath1", "", 0600);
	write_rel("/var/run/hostapd-wifi2/ath2", "", 0600);

	write_rel("/var/run/hostapd-ath0.conf",
		  "interface=ath0\nctrl_interface=/var/run/hostapd-wifi0\nchannel=149\nhe_oper_chwidth=2\nssid=Init0\nwpa=0\n", 0600);
	write_rel("/var/run/hostapd-ath1.conf",
		  "interface=ath1\nctrl_interface=/var/run/hostapd-wifi1\nchannel=6\nht_capab=[HT40+]\nssid=Init1\nwpa=0\n", 0600);
	write_rel("/var/run/hostapd-ath2.conf",
		  "interface=ath2\nctrl_interface=/var/run/hostapd-wifi2\nchannel=36\nhe_oper_chwidth=1\nssid=Init2\nwpa=0\n", 0600);

	write_rel("/usr/sbin/hostapd_cli",
		  "#!/bin/sh\necho \"hostapd_cli $*\" >> \"$ZMESH_QWRT_ROOT/tmp/cmd.log\"\necho OK\n", 0755);
	write_rel("/usr/sbin/cfg80211tool",
		  "#!/bin/sh\necho \"$(basename \"$0\") $*\" >> \"$ZMESH_QWRT_ROOT/tmp/cmd.log\"\n", 0755);
	(void)snprintf(link_dst, sizeof(link_dst), "%s/usr/sbin/cfg80211tool_mesh", g_root);
	(void)unlink(link_dst);
	assert(symlink("cfg80211tool", link_dst) == 0);
	write_rel("/usr/sbin/wlanconfig",
		  "#!/bin/sh\n"
		  "echo \"ADDR AID CHAN TXRATE RXRATE RSSI\"\n"
		  "if [ \"$1\" = \"ath0\" ]; then echo \"aa:bb:cc:dd:ee:01 1 149 2.4G 1201M -50\"; fi\n"
		  "if [ \"$1\" = \"ath1\" ]; then echo \"aa:bb:cc:dd:ee:02 1 6 286.8M 144M 40\"; fi\n"
		  "if [ \"$1\" = \"ath2\" ]; then echo \"aa:bb:cc:dd:ee:03 1 36 866.7M 433.3M -65\"; fi\n",
		  0755);
	write_rel("/usr/sbin/bridge",
		  "#!/bin/sh\necho \"bridge $*\" >> \"$ZMESH_QWRT_ROOT/tmp/cmd.log\"\n", 0755);
	write_rel("/tmp/cmd.log", "", 0644);
}

/* Pump one pending L2 0x893A frame on agent and reply over L2 */
static bool agent_pump_l2_once(struct zmesh_agent_ctx *ag,
			       struct zmesh_agent_net *net)
{
	struct pollfd pfd = { .fd = net->l2_fd, .events = POLLIN, .revents = 0 };
	uint8_t src_mac[6];
	size_t rep_len = 0U;
	ssize_t clen;

	if (poll(&pfd, 1U, 150) <= 0)
		return false;
	clen = zmesh_agent_net_recv_l2(net, src_mac, g_ag_rx, sizeof(g_ag_rx));
	if (clen <= 0)
		return false;
	assert(zmesh_agent_handle_cmdu(ag, src_mac, g_ag_rx, (size_t)clen,
				       g_ag_tx, sizeof(g_ag_tx), &rep_len) == ZMESH_OK);
	if (rep_len >= ZMESH_1905_HDR_LEN) {
		assert(zmesh_agent_net_send_cmdu(net, ag->al_mac, src_mac,
						 g_ag_tx, rep_len, false) == ZMESH_OK);
	}
	return true;
}

/* Pump one pending UDP "ZM19" datagram on agent and reply over UDP */
static bool agent_pump_udp_once(struct zmesh_agent_ctx *ag,
				struct zmesh_agent_net *net)
{
	struct pollfd pfd = { .fd = net->udp_fd, .events = POLLIN, .revents = 0 };
	uint8_t src_mac[6];
	struct sockaddr_in peer;
	size_t rep_len = 0U;
	ssize_t clen;

	if (poll(&pfd, 1U, 150) <= 0)
		return false;
	clen = zmesh_agent_net_recv_udp(net, src_mac, &peer, g_ag_rx, sizeof(g_ag_rx));
	if (clen <= 0)
		return false;
	assert(zmesh_agent_handle_cmdu(ag, src_mac, g_ag_rx, (size_t)clen,
				       g_ag_tx, sizeof(g_ag_tx), &rep_len) == ZMESH_OK);
	if (rep_len >= ZMESH_1905_HDR_LEN) {
		assert(zmesh_agent_net_send_udp_to(net, ag->al_mac, &peer,
						   g_ag_tx, rep_len) == ZMESH_OK);
	}
	return true;
}

static void ctrl_send_l2(int l2_ctrl_fd, const uint8_t dst_mac[6],
			 const uint8_t src_mac[6], uint16_t ethertype,
			 const uint8_t *cmdu, size_t cmdu_len)
{
	size_t flen = 14U + cmdu_len;

	memcpy(g_ctrl_pkt, dst_mac, 6U);
	memcpy(g_ctrl_pkt + 6U, src_mac, 6U);
	g_ctrl_pkt[12] = (uint8_t)((ethertype >> 8) & 0xFFU);
	g_ctrl_pkt[13] = (uint8_t)(ethertype & 0xFFU);
	memcpy(g_ctrl_pkt + 14U, cmdu, cmdu_len);
	if (flen < 60U) {
		memset(g_ctrl_pkt + flen, 0, 60U - flen);
		flen = 60U;
	}
	assert(send(l2_ctrl_fd, g_ctrl_pkt, flen, 0) == (ssize_t)flen);
}

static size_t ctrl_recv_l2(int l2_ctrl_fd, uint8_t src_mac_out[6],
			   uint8_t *cmdu_out, size_t cmdu_cap)
{
	struct pollfd pfd = { .fd = l2_ctrl_fd, .events = POLLIN, .revents = 0 };
	ssize_t n;
	size_t clen;

	if (poll(&pfd, 1U, 150) <= 0)
		return 0U;
	n = recv(l2_ctrl_fd, g_ctrl_pkt, sizeof(g_ctrl_pkt), 0);
	if (n < 60) /* Verify IEEE 802.3 >= 60-byte minimum frame padding! */
		return 0U;
	assert(g_ctrl_pkt[12] == 0x89U && g_ctrl_pkt[13] == 0x3AU);
	memcpy(src_mac_out, g_ctrl_pkt + 6U, 6U);
	clen = (size_t)n - 14U;
	assert(clen <= cmdu_cap);
	memcpy(cmdu_out, g_ctrl_pkt + 14U, clen);
	return clen;
}

static void ctrl_send_udp(int udp_ctrl_fd, const uint8_t ctrl_mac[6],
			  const uint8_t *cmdu, size_t cmdu_len)
{
	size_t plen = 0U;

	assert(zmesh_udp_encap(ctrl_mac, 0U, cmdu, cmdu_len,
			       g_ctrl_pkt, sizeof(g_ctrl_pkt), &plen) == ZMESH_OK);
	assert(send(udp_ctrl_fd, g_ctrl_pkt, plen, 0) == (ssize_t)plen);
}

static size_t ctrl_recv_udp(int udp_ctrl_fd, uint8_t src_mac_out[6],
			    uint8_t *cmdu_out, size_t cmdu_cap)
{
	struct pollfd pfd = { .fd = udp_ctrl_fd, .events = POLLIN, .revents = 0 };
	const uint8_t *cptr = NULL;
	size_t clen = 0U;
	ssize_t n;

	if (poll(&pfd, 1U, 150) <= 0)
		return 0U;
	n = recv(udp_ctrl_fd, g_ctrl_pkt, sizeof(g_ctrl_pkt), 0);
	if (n <= 0)
		return 0U;
	assert(zmesh_udp_decap(g_ctrl_pkt, (size_t)n, src_mac_out, NULL,
			       &cptr, &clen) == ZMESH_OK);
	assert(clen <= cmdu_cap);
	memcpy(cmdu_out, cptr, clen);
	return clen;
}

static void test_e2e_live_l2_and_udp_dual_mode(void)
{
	struct zmesh_agent_ctx *ag = calloc(1U, sizeof(*ag));
	struct zmesh_agent_net *net = calloc(1U, sizeof(*net));
	int l2_sv[2], udp_sv[2];
	const uint8_t std_ctrl_mac[6] = { 0xAC, 0x84, 0xC6, 0x10, 0x20, 0x30 };
	const uint8_t zmeshd_mac[6]   = { 0x02, 0x5A, 0x4D, 0x00, 0x00, 0x01 };
	const uint8_t psk[]           = "qwrt-pair-key-2026";
	const uint8_t nonce[8]        = { 1, 2, 3, 4, 5, 6, 7, 8 };
	uint8_t rx_src[6];
	size_t clen = 0U;
	struct zmesh_cmdu_hdr hdr;
	struct zmesh_tlv_index tlvs;

	assert(ag && net);
	assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, l2_sv) == 0);
	assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, udp_sv) == 0);

	zmesh_qwrt_set_sysroot(g_root);
	zmesh_qwrt_set_work_dir(g_wdir);
	zmesh_qwrt_set_options(false, false, ZMESH_QWRT_DEADMAN_DISABLE, "br-lan");

	zmesh_agent_init(ag, "br-lan", g_wdir);
	zmesh_agent_set_psk(ag, psk, sizeof(psk) - 1U);
	zmesh_agent_register_builtins(ag);
	assert(strcmp(ag->active_backend, "qwrt") == 0);
	assert(zmesh_agent_select_backend(ag, "qwrt-qcom") == ZMESH_OK);
	assert(zmesh_agent_select_backend(ag, "qwrt-mtk") == ZMESH_OK);
	assert(strcmp(ag->active_backend, "qwrt") == 0);
	assert(zmesh_agent_refresh_telemetry(ag) == ZMESH_OK);
	assert(ag->radio_count == 3U && ag->sta_count == 3U);

	zmesh_agent_net_init(net, "br-lan", 19051U, NULL);
	zmesh_agent_net_attach_fds(net, ag->al_mac, l2_sv[0], udp_sv[0]);

	/* 1. Test L2 0x893A frame TX, non-0x893A drop, and own-MAC loopback filter */
	assert(zmesh_agent_build_autocfg_search(ag, ZMESH_1905_BAND_5G,
						g_ag_tx, sizeof(g_ag_tx), &clen) == ZMESH_OK);
	assert(zmesh_agent_net_send_cmdu(net, ag->al_mac, ZMESH_1905_MCAST_MAC,
					 g_ag_tx, clen, false) == ZMESH_OK);
	clen = ctrl_recv_l2(l2_sv[1], rx_src, g_ctrl_cmdu, sizeof(g_ctrl_cmdu));
	assert(clen >= 46U);
	assert(zmesh_cmdu_parse(g_ctrl_cmdu, clen, &hdr, &tlvs) == ZMESH_OK);
	assert(hdr.msg_type == ZMESH_CMDU_AP_AUTOCFG_SEARCH);

	/* Looped-back frame with agent's own AL-MAC and non-0x893A frame MUST be ignored */
	ctrl_send_l2(l2_sv[1], ag->al_mac, ag->al_mac, ZMESH_ETH_P_1905, g_ctrl_cmdu, 20U);
	assert(!agent_pump_l2_once(ag, net));
	ctrl_send_l2(l2_sv[1], ag->al_mac, std_ctrl_mac, 0x0800U, g_ctrl_cmdu, 20U);
	assert(!agent_pump_l2_once(ag, net));

#ifndef ZMESH_NO_WSC
	/* 2. Commercial EasyMesh Controller onboarding over raw L2 0x893A frames */
	assert(zmesh_1905_build_autocfg_resp(g_ctrl_cmdu, sizeof(g_ctrl_cmdu), &clen,
					     10U, ZMESH_1905_BAND_5G, NULL) == ZMESH_OK);
	ctrl_send_l2(l2_sv[1], ag->al_mac, std_ctrl_mac, ZMESH_ETH_P_1905, g_ctrl_cmdu, clen);
	assert(agent_pump_l2_once(ag, net));

	{
		struct zmesh_wsc_session *reg = calloc(1U, sizeof(*reg));
		struct zmesh_intent_ir wsc_intent;
		const struct zmesh_tlv_span *wsc_tlv;
		size_t m2_len = 0U;

		assert(reg != NULL);
		clen = ctrl_recv_l2(l2_sv[1], rx_src, g_ctrl_cmdu, sizeof(g_ctrl_cmdu));
		assert(clen > 200U);
		assert(zmesh_cmdu_parse(g_ctrl_cmdu, clen, &hdr, &tlvs) == ZMESH_OK);
		assert(hdr.msg_type == ZMESH_CMDU_AP_AUTOCFG_WSC);
		wsc_tlv = zmesh_tlv_find(&tlvs, ZMESH_TLV_WSC);
		assert(wsc_tlv && zmesh_wsc_parse_m1_tlv(wsc_tlv->val, wsc_tlv->len, reg) == ZMESH_OK);

		/* QWRT-038: Second immediate 0x0008 (2.4G) suppressed so active M1 DH key survives! */
		assert(zmesh_1905_build_autocfg_resp(g_ctrl_cmdu, sizeof(g_ctrl_cmdu), &clen,
						     11U, ZMESH_1905_BAND_24G, NULL) == ZMESH_OK);
		ctrl_send_l2(l2_sv[1], ag->al_mac, std_ctrl_mac, ZMESH_ETH_P_1905, g_ctrl_cmdu, clen);
		assert(agent_pump_l2_once(ag, net));
		assert(ctrl_recv_l2(l2_sv[1], rx_src, g_ctrl_cmdu, sizeof(g_ctrl_cmdu)) == 0U);

		/* Seal M2 against first M1 -> lowers onto all 3 QWRT VAPs! */
		memset(&wsc_intent, 0, sizeof(wsc_intent));
		wsc_intent.akm_mask = ZMESH_AKM_PSK2_SAE;
		(void)snprintf(wsc_intent.ssid, sizeof(wsc_intent.ssid), "EasyMesh-R2-QWRT");
		(void)snprintf(wsc_intent.passphrase, sizeof(wsc_intent.passphrase), "CommercialWsc99");
		assert(zmesh_wsc_build_m2_cmdu(reg, std_ctrl_mac, &wsc_intent, 12U, NULL,
					       g_ctrl_cmdu, sizeof(g_ctrl_cmdu), &m2_len) == ZMESH_OK);
		ctrl_send_l2(l2_sv[1], ag->al_mac, std_ctrl_mac, ZMESH_ETH_P_1905, g_ctrl_cmdu, m2_len);
		assert(agent_pump_l2_once(ag, net));
		assert(ag->wsc_completed == 1U && ag->configured);
		assert(strstr(read_rel("/var/run/hostapd-ath0.conf"), "ssid=EasyMesh-R2-QWRT\n") != NULL);
		assert(strstr(read_rel("/var/run/hostapd-ath1.conf"), "ssid=EasyMesh-R2-QWRT\n") != NULL);
		assert(strstr(read_rel("/var/run/hostapd-ath2.conf"), "ssid=EasyMesh-R2-QWRT\n") != NULL);

		/* QWRT-032: 0x000A Renew triggers fresh WSC M1 */
		assert(zmesh_1905_build_autocfg_renew(g_ctrl_cmdu, sizeof(g_ctrl_cmdu), &clen,
						      13U, std_ctrl_mac, ZMESH_1905_BAND_5G) == ZMESH_OK);
		ctrl_send_l2(l2_sv[1], ag->al_mac, std_ctrl_mac, ZMESH_ETH_P_1905, g_ctrl_cmdu, clen);
		assert(agent_pump_l2_once(ag, net));
		clen = ctrl_recv_l2(l2_sv[1], rx_src, g_ctrl_cmdu, sizeof(g_ctrl_cmdu));
		assert(clen > 200U);
		assert(zmesh_cmdu_parse(g_ctrl_cmdu, clen, &hdr, &tlvs) == ZMESH_OK);
		assert(hdr.msg_type == ZMESH_CMDU_AP_AUTOCFG_WSC);

		zmesh_wsc_session_clear(reg);
		free(reg);
	}
#endif

	/* 3. 0x0002 Topology Query over L2 -> verify 0x0003 carries 3 Wi-Fi radios + 3 STAs */
	{
		struct zmesh_cmdu_writer w;
		const struct zmesh_tlv_span *di, *ob, *ac;

		zmesh_cmdu_init(&w, g_ctrl_cmdu, sizeof(g_ctrl_cmdu),
				ZMESH_CMDU_TOPO_QUERY, 20U, ZMESH_1905_FLAG_LAST_FRAG);
		assert(zmesh_cmdu_finish(&w, &clen) == ZMESH_OK);
		ctrl_send_l2(l2_sv[1], ag->al_mac, std_ctrl_mac, ZMESH_ETH_P_1905, g_ctrl_cmdu, clen);
		assert(agent_pump_l2_once(ag, net));

		clen = ctrl_recv_l2(l2_sv[1], rx_src, g_ctrl_cmdu, sizeof(g_ctrl_cmdu));
		assert(clen > 100U);
		assert(zmesh_cmdu_parse(g_ctrl_cmdu, clen, &hdr, &tlvs) == ZMESH_OK);
		assert(hdr.msg_type == ZMESH_CMDU_TOPO_RESPONSE);
		di = zmesh_tlv_find(&tlvs, ZMESH_TLV_DEVICE_INFO);
		ob = zmesh_tlv_find(&tlvs, ZMESH_TLV_AP_OPER_BSS);
		ac = zmesh_tlv_find(&tlvs, ZMESH_TLV_ASSOC_CLIENTS);
		assert(di && di->len >= 7U && di->val[6] == 4U); /* 1 eth + 3 Wi-Fi radios */
		assert(ob && ob->len >= 1U && ob->val[0] == 3U); /* 3 operational BSS radios */
		assert(ac && ac->len >= 1U && ac->val[0] == 3U); /* 3 BSSes with STAs */
	}

#ifndef ZMESH_NO_WSC
	/* 3b. The first controller falls silent: only then may zmeshd take over its pin */
	{
		assert(zmesh_1905_build_autocfg_resp(g_ctrl_cmdu, sizeof(g_ctrl_cmdu), &clen,
						     29U, ZMESH_1905_BAND_5G, NULL) == ZMESH_OK);
		assert(zmesh_agent_handle_cmdu(ag, zmeshd_mac, g_ctrl_cmdu, clen,
					       NULL, 0U, NULL) == ZMESH_ERR_AUTH);
		assert(memcmp(ag->controller_mac, std_ctrl_mac, 6U) == 0);
		zmesh_agent_tick(ag, zmesh_mono_ms() + ZMESH_AGENT_CTRL_PIN_TIMEOUT_MS + 1000ULL);
	}
#endif

	/* 4. Live UDP "ZM19" ZMesh-Ext v1 upgrade + co-bundled EXT_2PC_CTRL(PREPARE) + EXT_INTENT_DELTA */
	{
		struct zmesh_ext_caps_msg zcaps;
		struct zmesh_cmdu_writer w;
		struct zmesh_ext_2pc_msg prep, ack_msg, commit_msg;
		struct zmesh_intent_ir ext_intent;
		const uint8_t *p2pc;
		size_t p2pc_len = 0U;
		char conf_marker[224];

		memset(&zcaps, 0, sizeof(zcaps));
		zcaps.caps_bitmap = ZMESH_EXT_CAP_EASYMESH_R2 | ZMESH_EXT_CAP_CONTROLLER_READY |
				    ZMESH_EXT_CAP_IR_DELTA | ZMESH_EXT_CAP_2PC_ROLLBACK;
		ag->wsc_inflight_until_ms = zmesh_mono_ms() + 10000ULL;
		assert(zmesh_1905_build_autocfg_resp(g_ctrl_cmdu, sizeof(g_ctrl_cmdu), &clen,
						     30U, ZMESH_1905_BAND_5G, &zcaps) == ZMESH_OK);
		ctrl_send_udp(udp_sv[1], zmeshd_mac, g_ctrl_cmdu, clen);
		assert(agent_pump_udp_once(ag, net));
		assert(ag->proto_mode == ZMESH_PROTO_MODE_ZMESH_EXT);
		assert(memcmp(ag->controller_mac, zmeshd_mac, 6U) == 0);

		memset(&prep, 0, sizeof(prep));
		prep.tx_id        = 501U;
		prep.phase        = ZMESH_2PC_PREPARE;
		prep.deadline_sec = 45U;

		memset(&ext_intent, 0, sizeof(ext_intent));
		ext_intent.tx_id      = 501U;
		ext_intent.akm_mask   = ZMESH_AKM_SAE;
		ext_intent.channel_2g = 1U;
		ext_intent.channel_5g = 157U;
		ext_intent.roam_11k   = true;
		ext_intent.roam_11v   = true;
		(void)snprintf(ext_intent.ssid, sizeof(ext_intent.ssid), "ZMesh-Ext-QWRT-SAE");
		(void)snprintf(ext_intent.passphrase, sizeof(ext_intent.passphrase), "SaeEnhanced#2026");

		zmesh_cmdu_init(&w, g_ctrl_cmdu, sizeof(g_ctrl_cmdu),
				ZMESH_CMDU_VENDOR_SPECIFIC, 31U, ZMESH_1905_FLAG_LAST_FRAG);
		assert(zmesh_ext_put_2pc(&w, &prep, 0U) == ZMESH_OK);
		assert(zmesh_ext_put_intent(&w, &ext_intent, ZMESH_EXT_FLAG_ACK_REQ) == ZMESH_OK);
		assert(zmesh_ext_sign_cmdu(&w, psk, sizeof(psk) - 1U, 1U, nonce) == ZMESH_OK);
		assert(zmesh_cmdu_finish(&w, &clen) == ZMESH_OK);

		ctrl_send_udp(udp_sv[1], zmeshd_mac, g_ctrl_cmdu, clen);
		assert(agent_pump_udp_once(ag, net));
		assert(ag->pending_2pc_armed && ag->pending_tx_id == 501U);

		clen = ctrl_recv_udp(udp_sv[1], rx_src, g_ctrl_cmdu, sizeof(g_ctrl_cmdu));
		assert(clen > ZMESH_1905_HDR_LEN);
		assert(zmesh_cmdu_parse(g_ctrl_cmdu, clen, &hdr, &tlvs) == ZMESH_OK);
		p2pc = zmesh_ext_find_sub(&tlvs, ZMESH_EXT_SUB_2PC_CTRL, NULL, &p2pc_len);
		assert(p2pc && zmesh_ext_parse_2pc(p2pc, p2pc_len, &ack_msg) == ZMESH_OK);
		assert(ack_msg.tx_id == 501U && ack_msg.phase == ZMESH_2PC_ACK && ack_msg.err_code == 0U);

		memset(&commit_msg, 0, sizeof(commit_msg));
		commit_msg.tx_id = 501U;
		commit_msg.phase = ZMESH_2PC_COMMIT;
		zmesh_cmdu_init(&w, g_ctrl_cmdu, sizeof(g_ctrl_cmdu),
				ZMESH_CMDU_VENDOR_SPECIFIC, 32U, ZMESH_1905_FLAG_LAST_FRAG);
		assert(zmesh_ext_put_2pc(&w, &commit_msg, 0U) == ZMESH_OK);
		assert(zmesh_ext_sign_cmdu(&w, psk, sizeof(psk) - 1U, 2U, nonce) == ZMESH_OK);
		assert(zmesh_cmdu_finish(&w, &clen) == ZMESH_OK);
		ctrl_send_udp(udp_sv[1], zmeshd_mac, g_ctrl_cmdu, clen);
		assert(agent_pump_udp_once(ag, net));
		assert(!ag->pending_2pc_armed && ag->commits_run >= 1U);
		(void)snprintf(conf_marker, sizeof(conf_marker), "%s/tx_501/CONFIRMED", g_wdir);
		assert(access(conf_marker, F_OK) == 0);
	}

	/* 5. Verify 0x8002, 0x8006, 0x800B, 0x8014, 0x8016 over live UDP "ZM19" */
	{
		struct zmesh_cmdu_writer w;
		struct zmesh_roam_req_ir roam;
		uint8_t assoc_tlv[16];
		uint16_t i_tlv, rcap_cnt = 0U, apm_cnt = 0U, slm_cnt = 0U;

		zmesh_cmdu_init(&w, g_ctrl_cmdu, sizeof(g_ctrl_cmdu),
				ZMESH_CMDU_AP_CAP_QUERY, 40U, ZMESH_1905_FLAG_LAST_FRAG);
		assert(zmesh_cmdu_finish(&w, &clen) == ZMESH_OK);
		ctrl_send_udp(udp_sv[1], zmeshd_mac, g_ctrl_cmdu, clen);
		assert(agent_pump_udp_once(ag, net));
		clen = ctrl_recv_udp(udp_sv[1], rx_src, g_ctrl_cmdu, sizeof(g_ctrl_cmdu));
		assert(zmesh_cmdu_parse(g_ctrl_cmdu, clen, &hdr, &tlvs) == ZMESH_OK);
		assert(hdr.msg_type == ZMESH_CMDU_AP_CAP_REPORT);
		for (i_tlv = 0U; i_tlv < tlvs.count; ++i_tlv) {
			if (tlvs.items[i_tlv].type == ZMESH_TLV_AP_RADIO_BASIC_CAPS)
				rcap_cnt++;
		}
		assert(rcap_cnt == 3U);

		zmesh_cmdu_init(&w, g_ctrl_cmdu, sizeof(g_ctrl_cmdu),
				ZMESH_CMDU_CHAN_SEL_REQ, 41U, ZMESH_1905_FLAG_LAST_FRAG);
		assert(zmesh_cmdu_finish(&w, &clen) == ZMESH_OK);
		ctrl_send_udp(udp_sv[1], zmeshd_mac, g_ctrl_cmdu, clen);
		assert(agent_pump_udp_once(ag, net));
		clen = ctrl_recv_udp(udp_sv[1], rx_src, g_ctrl_cmdu, sizeof(g_ctrl_cmdu));
		assert(zmesh_cmdu_parse(g_ctrl_cmdu, clen, &hdr, &tlvs) == ZMESH_OK);
		assert(hdr.msg_type == ZMESH_CMDU_CHAN_SEL_RESP);

		zmesh_cmdu_init(&w, g_ctrl_cmdu, sizeof(g_ctrl_cmdu),
				ZMESH_CMDU_AP_METRICS_QUERY, 42U, ZMESH_1905_FLAG_LAST_FRAG);
		assert(zmesh_cmdu_finish(&w, &clen) == ZMESH_OK);
		ctrl_send_udp(udp_sv[1], zmeshd_mac, g_ctrl_cmdu, clen);
		assert(agent_pump_udp_once(ag, net));
		clen = ctrl_recv_udp(udp_sv[1], rx_src, g_ctrl_cmdu, sizeof(g_ctrl_cmdu));
		assert(zmesh_cmdu_parse(g_ctrl_cmdu, clen, &hdr, &tlvs) == ZMESH_OK);
		assert(hdr.msg_type == ZMESH_CMDU_AP_METRICS_RESP);
		for (i_tlv = 0U; i_tlv < tlvs.count; ++i_tlv) {
			if (tlvs.items[i_tlv].type == ZMESH_TLV_AP_METRICS)
				apm_cnt++;
			else if (tlvs.items[i_tlv].type == ZMESH_TLV_ASSOC_STA_LINK_METRIC)
				slm_cnt++;
		}
		assert(apm_cnt == 3U && slm_cnt == 3U);

		/* 0x8014 Client Steering Request resolving ath2 from src_bssid */
		write_rel("/tmp/cmd.log", "", 0644);
		memset(&roam, 0, sizeof(roam));
		(void)zmesh_parse_mac("06:03:7f:aa:bb:02", roam.src_bssid);
		(void)zmesh_parse_mac("aa:bb:cc:dd:ee:03", roam.sta_mac);
		(void)zmesh_parse_mac("06:03:7f:aa:bb:00", roam.dst_bssid);
		roam.dst_channel    = 157U;
		roam.disassoc_timer = 120U;
		assert(zmesh_1905_build_client_steer(g_ctrl_cmdu, sizeof(g_ctrl_cmdu),
						     &clen, 43U, &roam) == ZMESH_OK);
		ctrl_send_udp(udp_sv[1], zmeshd_mac, g_ctrl_cmdu, clen);
		assert(agent_pump_udp_once(ag, net));
		clen = ctrl_recv_udp(udp_sv[1], rx_src, g_ctrl_cmdu, sizeof(g_ctrl_cmdu));
		assert(zmesh_cmdu_parse(g_ctrl_cmdu, clen, &hdr, &tlvs) == ZMESH_OK);
		assert(hdr.msg_type == ZMESH_CMDU_1905_ACK);
		assert(strstr(read_rel("/tmp/cmd.log"), "-i ath2 bss_tm_req aa:bb:cc:dd:ee:03") != NULL);

		/* 0x8016 Client Assoc Control TimedBlock (1s) -> zmesh_agent_tick auto-unblock */
		(void)zmesh_parse_mac("06:03:7f:aa:bb:00", assoc_tlv);
		assoc_tlv[6] = 0x02U;
		assoc_tlv[7] = 0x00U;
		assoc_tlv[8] = 0x01U;
		assoc_tlv[9] = 1U;
		(void)zmesh_parse_mac("aa:bb:cc:dd:ee:01", assoc_tlv + 10U);
		zmesh_cmdu_init(&w, g_ctrl_cmdu, sizeof(g_ctrl_cmdu),
				ZMESH_CMDU_CLIENT_ASSOC_CTRL, 44U, ZMESH_1905_FLAG_LAST_FRAG);
		assert(zmesh_cmdu_put_tlv(&w, ZMESH_TLV_CLIENT_ASSOC_CTRL, assoc_tlv, 16U) == ZMESH_OK);
		assert(zmesh_cmdu_finish(&w, &clen) == ZMESH_OK);
		ctrl_send_udp(udp_sv[1], zmeshd_mac, g_ctrl_cmdu, clen);
		assert(agent_pump_udp_once(ag, net));
		(void)ctrl_recv_udp(udp_sv[1], rx_src, g_ctrl_cmdu, sizeof(g_ctrl_cmdu));
		assert(strstr(read_rel("/tmp/cmd.log"), "cfg80211tool ath0 addmac aa:bb:cc:dd:ee:01") != NULL);

		zmesh_agent_tick(ag, zmesh_mono_ms() + 1500ULL);
		assert(strstr(read_rel("/tmp/cmd.log"), "cfg80211tool ath0 delmac aa:bb:cc:dd:ee:01") != NULL);
	}

	/* 5b. Split-band band_mask isolation on QWRT: 5G-only intent must not clobber 2.4G */
	{
		struct zmesh_intent_ir in5g;
		char log_buf[128] = "";

		memset(&in5g, 0, sizeof(in5g));
		in5g.tx_id = 77U;
		in5g.band_mask = 0x02U; /* 5G only */
		(void)snprintf(in5g.ssid, sizeof(in5g.ssid), "QWRT-5G-Split");
		(void)snprintf(in5g.passphrase, sizeof(in5g.passphrase), "SplitPass5G!");
		in5g.akm_mask = ZMESH_AKM_PSK2_SAE;
		in5g.roam_11k = true;
		in5g.roam_11v = true;
		assert(zmesh_agent_apply_intent(ag, &in5g, log_buf, sizeof(log_buf)) == ZMESH_OK);
		assert(zmesh_agent_confirm_2pc(ag, 77U, log_buf, sizeof(log_buf)) == ZMESH_OK);
		/* ath0 (5G) gets QWRT-5G-Split, ath1 (2.4G) retains previous SSID */
		assert(strstr(read_rel("/var/run/hostapd-ath0.conf"), "ssid=QWRT-5G-Split") != NULL);
		assert(strstr(read_rel("/var/run/hostapd-ath1.conf"), "ssid=QWRT-5G-Split") == NULL);

		/* 6G-only intent on 2.4G+5G twin returns ZMESH_ERR_NOENT without arming deadman */
		in5g.tx_id = 78U;
		in5g.band_mask = 0x04U; /* 6G only */
		assert(zmesh_agent_apply_intent(ag, &in5g, log_buf, sizeof(log_buf)) == ZMESH_ERR_NOENT);
	}

	/* 5c. The same config again, for whatever bands it comes, leaves Wi-Fi alone */
	{
		static const struct { uint8_t bands; const char *ssid; bool skip; } step[] = {
			{ 0x01U, "QWRT-2G-Split", false }, { 0x02U, "QWRT-5G-Split", true },
			{ 0x01U, "QWRT-2G-Split", true },  { 0x02U, "QWRT-5G-Split", true },
			{ 0x03U, "QWRT-Both", false },     { 0x01U, "QWRT-Both", true },
			{ 0x02U, "QWRT-Both", true },      { 0x03U, "QWRT-Both", true },
			{ 0x02U, "QWRT-5G-Split", false }, { 0x03U, "QWRT-Both", false },
			{ 0x00U, "QWRT-All", false },      { 0x03U, "QWRT-All", true },
			{ 0x00U, "QWRT-All", true },
		};
		struct zmesh_intent_ir in;
		char log_buf[128];
		size_t i;

		memset(&in, 0, sizeof(in));
		(void)snprintf(in.passphrase, sizeof(in.passphrase), "SplitPass5G!");
		in.akm_mask = ZMESH_AKM_PSK2_SAE;
		in.roam_11k = true;
		in.roam_11v = true;
		for (i = 0U; i < sizeof(step) / sizeof(step[0]); ++i) {
			in.tx_id = 80U + (uint32_t)i;
			in.band_mask = step[i].bands;
			(void)snprintf(in.ssid, sizeof(in.ssid), "%s", step[i].ssid);
			write_rel("/tmp/cmd.log", "", 0644);
			log_buf[0] = '\0';
			assert(zmesh_agent_apply_intent(ag, &in, log_buf, sizeof(log_buf)) == ZMESH_OK);
			assert((strstr(log_buf, "idempotent skip") != NULL) == step[i].skip);
			/* telemetry may read; wds is only set when a config is applied */
			assert((strstr(read_rel("/tmp/cmd.log"), " wds 1") == NULL) == step[i].skip);
			assert(zmesh_agent_confirm_2pc(ag, in.tx_id, log_buf, sizeof(log_buf)) == ZMESH_OK);
		}
	}

	/* 6. Atomic status.json dump verification */
	assert(zmesh_agent_write_status_file(ag, g_status_buf, sizeof(g_status_buf)) == ZMESH_OK);
	assert(strstr(read_rel("/tmp/zmesh-agent/status.json"), "\"backend\":\"qwrt\"") != NULL);
	assert(strstr(read_rel("/tmp/zmesh-agent/status.json"), "\"model\":\"jdcloud,ax6600\"") != NULL);
	assert(strstr(read_rel("/tmp/zmesh-agent/status.json"), "\"proto_mode\":\"zmesh_ext\"") != NULL);

	zmesh_agent_net_close(net);
	(void)close(l2_sv[1]);
	(void)close(udp_sv[1]);
	free(net);
	free(ag);
	printf("[PASS] Stage Q3 E2E Live L2 0x893A & UDP 'ZM19' Dual-Mode + 3-Radio QWRT Twin verified\n");
}

int main(void)
{
	char cleanup_cmd[224];

	setup_e2e_twin();
	test_e2e_live_l2_and_udp_dual_mode();

	(void)snprintf(cleanup_cmd, sizeof(cleanup_cmd), "rm -rf \"%s\"", g_root);
	(void)system(cleanup_cmd);
	printf("[PASS] All Stage Q3 E2E interop tests passed!\n");
	return 0;
}
