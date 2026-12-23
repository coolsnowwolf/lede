/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_qwrt_qcom.c — 1:1 QWRT R26.12.5 (QSDK 12.5, jdcloud_ax6600 Tri-Band
 *                    IPQ6018 + QCN9024) Digital-Twin & Counter-Proof Suite
 *
 * Verifies all 16 forensic counter-proof findings (FG-QWRT-001 .. FG-QWRT-016)
 * under ASAN + UBSAN + -Wframe-larger-than=1536 -Werror:
 *  - Tri-band sysfs & hostapd-athX.conf discovery (5GH 4x4 160M, 2G 2x2 40M, 5GL 2x2 80M)
 *  - Pure-integer QSDK 12.5 decimal K/M/G rate & dual RSSI/SNR STA telemetry parser
 *  - Surgical ssidsteering preemption while protecting hostapd & NSS/ECM bridge accel
 *  - Per-radio -p /var/run/hostapd-wifiX control socket & atomic .conf rewrite
 *  - Dual XML dispatch (/usr/sbin/cfg80211tool vs argv[0]=/usr/sbin/cfg80211tool_mesh)
 *  - Subband-isolated 5GL vs 5GH doth_chanswitch & Clamped-Memo idempotency
 *  - Asymmetric QWRT UCI encryption (psk2+ccmp / ccmp + sae=1 + sae_password)
 *  - hostapd_cli "FAIL" -> wpa_cli -g .../hostapd/global raw REMOVE/ADD self-heal
 *  - Real detached setsid() 2PC dead-man rollback vs CONFIRMED survivorship
 *  - 802.11v BTM + wifitool fallback, 0x8016 timed ACL, NSS/ECM debugfs defunct_all
 *  - 4-address bSTA sequence (extap 0 -> wds 1 -> iw set 4addr on -> wpa_supplicantglobal)
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "zmesh_agent.h"
#include "zmesh_backend_qwrt.h"

#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char g_root[160];
static char g_wdir[160];
static char g_file_buf[8192];
static char g_json_buf[4096];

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
	char full[256], dir[256];
	char *slash;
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

static const char *read_rel_static(const char *rel)
{
	char full[256];
	int fd;
	ssize_t n;

	(void)snprintf(full, sizeof(full), "%s%s", g_root, rel);
	fd = open(full, O_RDONLY);
	if (fd < 0) {
		g_file_buf[0] = '\0';
		return g_file_buf;
	}
	n = read(fd, g_file_buf, sizeof(g_file_buf) - 1U);
	(void)close(fd);
	g_file_buf[(n > 0) ? (size_t)n : 0U] = '\0';
	return g_file_buf;
}

static void clear_cmd_log(void)
{
	write_rel("/tmp/cmd.log", "", 0644);
}

static void build_jdcloud_ax6600_twin(void)
{
	char link_src[256];

	(void)snprintf(g_root, sizeof(g_root), "/tmp/zmesh-qwrt-twin-%d", (int)getpid());
	(void)snprintf(g_wdir, sizeof(g_wdir), "%s/tmp/zmesh-agent", g_root);
	mkdir_p(g_root);
	mkdir_p(g_wdir);

	/* 1. Exact QWRT R26.12.5 release & sysinfo metadata */
	write_rel("/etc/openwrt_release",
		  "DISTRIB_ID='QWRT'\n"
		  "DISTRIB_RELEASE='25.12.2'\n"
		  "DISTRIB_REVISION='R26.12.5 (QSDK 12.5)'\n"
		  "DISTRIB_TARGET='ipq60xx/generic'\n"
		  "DISTRIB_ARCH='aarch64_cortex-a53'\n",
		  0644);
	write_rel("/tmp/sysinfo/board_name", "jdcloud,ax6600\n", 0644);
	write_rel("/lib/wifi/qcawificfg80211.sh", "# QSDK 12.5 qcawificfg80211\n", 0644);

	/* 2. Loaded QSDK 12.5 NSS / ECM modules & debugfs defunct_all */
	write_rel("/sys/module/ecm/initstate", "live\n", 0644);
	write_rel("/sys/module/qca_nss_bridge_mgr/initstate", "live\n", 0644);
	write_rel("/sys/kernel/debug/ecm/ecm_db/defunct_all", "0\n", 0644);

	/* 3. Tri-Band Radios:
	 *    wifi0 = QCN9024 5G-High 4x4 HE160 (ch 149, ath0)
	 *    wifi1 = IPQ6018 2.4GHz  2x2 HE40  (ch 6,   ath1)
	 *    wifi2 = IPQ6018 5G-Low  2x2 HE80  (ch 36,  ath2)
	 */
	write_rel("/sys/class/net/wifi0/address", "00:03:7f:12:34:50\n", 0644);
	write_rel("/sys/class/net/wifi0/txchains", "4\n", 0644);
	write_rel("/sys/class/net/wifi0/rxchains", "4\n", 0644);
	write_rel("/sys/class/net/wifi0/hwcaps", "802.11an/ac/ax\n", 0644);
	write_rel("/sys/class/net/wifi0/5g_maxchwidth", "160\n", 0644);
	write_rel("/sys/class/net/wifi0/phy80211/name", "phy0\n", 0644);

	write_rel("/sys/class/net/wifi1/address", "00:03:7f:12:34:51\n", 0644);
	write_rel("/sys/class/net/wifi1/txchains", "2\n", 0644);
	write_rel("/sys/class/net/wifi1/rxchains", "2\n", 0644);
	write_rel("/sys/class/net/wifi1/hwcaps", "802.11bgn/ax\n", 0644);
	write_rel("/sys/class/net/wifi1/phy80211/name", "phy1\n", 0644);

	write_rel("/sys/class/net/wifi2/address", "00:03:7f:12:34:52\n", 0644);
	write_rel("/sys/class/net/wifi2/txchains", "2\n", 0644);
	write_rel("/sys/class/net/wifi2/rxchains", "2\n", 0644);
	write_rel("/sys/class/net/wifi2/hwcaps", "802.11an/ac/ax\n", 0644);
	write_rel("/sys/class/net/wifi2/5g_maxchwidth", "80\n", 0644);
	write_rel("/sys/class/net/wifi2/phy80211/name", "phy2\n", 0644);

	/* VAP sysfs parent links + decoy bSTA VAP to verify FG-QWRT-012 filtering */
	write_rel("/sys/class/net/ath0/parent", "wifi0\n", 0644);
	write_rel("/sys/class/net/ath0/address", "06:03:7f:12:34:50\n", 0644);
	write_rel("/sys/class/net/ath_bsta_old/parent", "wifi0\n", 0644);
	write_rel("/sys/class/net/ath1/parent", "wifi1\n", 0644);
	write_rel("/sys/class/net/ath1/address", "06:03:7f:12:34:51\n", 0644);
	write_rel("/sys/class/net/ath2/parent", "wifi2\n", 0644);
	write_rel("/sys/class/net/ath2/address", "06:03:7f:12:34:52\n", 0644);

	/* Per-radio control sockets & hostapd-athX.conf files */
	write_rel("/var/run/hostapd/global", "", 0600);
	write_rel("/var/run/wpa_supplicantglobal", "", 0600);
	write_rel("/var/run/hostapd-wifi0/ath0", "", 0600);
	write_rel("/var/run/hostapd-wifi1/ath1", "", 0600);
	write_rel("/var/run/hostapd-wifi2/ath2", "", 0600);

	write_rel("/var/run/hostapd-ath0.conf",
		  "driver=nl80211\n"
		  "interface=ath0\n"
		  "bridge=br-lan\n"
		  "ctrl_interface=/var/run/hostapd-wifi0\n"
		  "hw_mode=a\n"
		  "channel=149\n"
		  "ieee80211ax=1\n"
		  "he_oper_chwidth=2\n"
		  "he_su_beamformer=1\n"
		  "ssid=QWRT-Default-5GH\n"
		  "wpa=0\n",
		  0600);
	write_rel("/var/run/hostapd-ath1.conf",
		  "driver=nl80211\n"
		  "interface=ath1\n"
		  "bridge=br-lan\n"
		  "ctrl_interface=/var/run/hostapd-wifi1\n"
		  "hw_mode=g\n"
		  "channel=6\n"
		  "ht_capab=[HT40+]\n"
		  "ieee80211ax=1\n"
		  "ssid=QWRT-Default-2G\n"
		  "wpa=0\n",
		  0600);
	write_rel("/var/run/hostapd-ath2.conf",
		  "driver=nl80211\n"
		  "interface=ath2\n"
		  "bridge=br-lan\n"
		  "ctrl_interface=/var/run/hostapd-wifi2\n"
		  "hw_mode=a\n"
		  "channel=36\n"
		  "ieee80211ax=1\n"
		  "he_oper_chwidth=1\n"
		  "he_mu_beamformer=1\n"
		  "ssid=QWRT-Default-5GL\n"
		  "wpa=0\n",
		  0600);

	/* 4. Mock /proc processes for surgical preemption test */
	write_rel("/proc/1111/comm", "hostapd\n", 0644);
	write_rel("/proc/1112/comm", "dropbear\n", 0644);
	write_rel("/proc/4321/comm", "ssidsteering\n", 0644);

	/* 5. Mock QSDK 12.5 binaries enforcing real firmware invariants */
	/* FG-QWRT-001 & FG-QWRT-014: hostapd_cli strictly enforces -p .../hostapd-wifiX */
	write_rel("/usr/sbin/hostapd_cli",
		  "#!/bin/sh\n"
		  "echo \"hostapd_cli $*\" >> \"$ZMESH_QWRT_ROOT/tmp/cmd.log\"\n"
		  "P_ARG=\"\"\n"
		  "I_ARG=\"\"\n"
		  "while [ $# -gt 0 ]; do\n"
		  "  case \"$1\" in\n"
		  "    -p) P_ARG=\"$2\"; shift 2 ;;\n"
		  "    -i) I_ARG=\"$2\"; shift 2 ;;\n"
		  "    *) break ;;\n"
		  "  esac\n"
		  "done\n"
		  "if [ -z \"$P_ARG\" ] || [ -z \"$I_ARG\" ]; then\n"
		  "  echo \"FAIL\"\n"
		  "  exit 1\n"
		  "fi\n"
		  "PARENT=$(cat \"$ZMESH_QWRT_ROOT/sys/class/net/$I_ARG/parent\" 2>/dev/null)\n"
		  "EXPECT=\"$ZMESH_QWRT_ROOT/var/run/hostapd-$PARENT\"\n"
		  "if [ \"$P_ARG\" != \"$EXPECT\" ]; then\n"
		  "  echo \"FAIL\"\n"
		  "  exit 1\n"
		  "fi\n"
		  "if [ -f \"$ZMESH_QWRT_ROOT/tmp/force_hostapd_fail\" ] && [ \"$I_ARG\" = \"ath0\" ]; then\n"
		  "  echo \"FAIL\"\n"
		  "  exit 0\n"
		  "fi\n"
		  "echo \"OK\"\n"
		  "exit 0\n",
		  0755);

	/* FG-QWRT-005: cfg80211tool vs cfg80211tool_mesh $0 XML dispatch */
	write_rel("/usr/sbin/cfg80211tool",
		  "#!/bin/sh\n"
		  "BASE=$(basename \"$0\")\n"
		  "echo \"$BASE $*\" >> \"$ZMESH_QWRT_ROOT/tmp/cmd.log\"\n"
		  "CMD=\"$2\"\n"
		  "if [ \"$CMD\" = \"map\" ] || [ \"$CMD\" = \"MapBSSType\" ]; then\n"
		  "  if [ \"$BASE\" != \"cfg80211tool_mesh\" ]; then\n"
		  "    echo \"Invalid command: $CMD\" >&2\n"
		  "    exit 22\n"
		  "  fi\n"
		  "fi\n"
		  "exit 0\n",
		  0755);
	(void)snprintf(link_src, sizeof(link_src), "%s/usr/sbin/cfg80211tool_mesh", g_root);
	(void)unlink(link_src);
	assert(symlink("cfg80211tool", link_src) == 0);

	/* Mock iw returning QCN9024 5GH vs IPQ6018 5GL frequencies */
	write_rel("/usr/sbin/iw",
		  "#!/bin/sh\n"
		  "echo \"iw $*\" >> \"$ZMESH_QWRT_ROOT/tmp/cmd.log\"\n"
		  "if [ \"$1\" = \"phy\" ] && [ \"$3\" = \"info\" ]; then\n"
		  "  if [ \"$2\" = \"phy0\" ]; then\n"
		  "    echo \"\t\t* 5180 MHz [36] (disabled)\"\n"
		  "    echo \"\t\t* 5745 MHz [149] (30.0 dBm)\"\n"
		  "    echo \"\t\t* 5785 MHz [157] (30.0 dBm)\"\n"
		  "  elif [ \"$2\" = \"phy2\" ]; then\n"
		  "    echo \"\t\t* 5180 MHz [36] (23.0 dBm)\"\n"
		  "    echo \"\t\t* 5220 MHz [44] (23.0 dBm)\"\n"
		  "    echo \"\t\t* 5745 MHz [149] (disabled)\"\n"
		  "  fi\n"
		  "fi\n"
		  "exit 0\n",
		  0755);

	/* Mock wlanconfig returning QSDK 12.5 decimal K/M/G rates & dual RSSI/SNR */
	write_rel("/usr/sbin/wlanconfig",
		  "#!/bin/sh\n"
		  "echo \"wlanconfig $*\" >> \"$ZMESH_QWRT_ROOT/tmp/cmd.log\"\n"
		  "if [ \"$2\" = \"list\" ] && [ \"$3\" = \"sta\" ]; then\n"
		  "  echo \"ADDR               AID CHAN TXRATE RXRATE RSSI IDLE  TXSEQ  RXSEQ  CAPS\"\n"
		  "  if [ \"$1\" = \"ath0\" ]; then\n"
		  "    echo \"aa:bb:cc:11:22:01    1  149   2.4G  1201M  -52    0      1      2   EPs\"\n"
		  "  elif [ \"$1\" = \"ath1\" ]; then\n"
		  "    echo \"aa:bb:cc:11:22:02    2    6 286.8M   144M   38    2     10     20   EPs\"\n"
		  "  elif [ \"$1\" = \"ath2\" ]; then\n"
		  "    echo \"aa:bb:cc:11:22:03    1   36 866.7M 54000K  -68    1      5      9   EPs\"\n"
		  "  fi\n"
		  "fi\n"
		  "exit 0\n",
		  0755);

	write_rel("/usr/sbin/wpa_cli",
		  "#!/bin/sh\n"
		  "echo \"wpa_cli $*\" >> \"$ZMESH_QWRT_ROOT/tmp/cmd.log\"\n"
		  "echo \"OK\"\n",
		  0755);
	write_rel("/usr/sbin/ip",
		  "#!/bin/sh\n"
		  "echo \"ip $*\" >> \"$ZMESH_QWRT_ROOT/tmp/cmd.log\"\n",
		  0755);
	write_rel("/usr/sbin/bridge",
		  "#!/bin/sh\n"
		  "echo \"bridge $*\" >> \"$ZMESH_QWRT_ROOT/tmp/cmd.log\"\n",
		  0755);
	write_rel("/usr/sbin/uci",
		  "#!/bin/sh\n"
		  "echo \"uci $*\" >> \"$ZMESH_QWRT_ROOT/tmp/cmd.log\"\n",
		  0755);
	write_rel("/usr/sbin/wifitool",
		  "#!/bin/sh\n"
		  "echo \"wifitool $*\" >> \"$ZMESH_QWRT_ROOT/tmp/cmd.log\"\n",
		  0755);
	clear_cmd_log();
}

static void test_board_and_triband_probe(void)
{
	const struct zmesh_agent_backend_ops *ops = zmesh_agent_backend_qwrt_qcom_ops();
	struct zmesh_qwrt_board_info bi;
	struct zmesh_radio_ir radios[ZMESH_MAX_RADIOS];
	size_t rcnt = 0U;
	char vendor[32], model[48];

	zmesh_qwrt_set_sysroot(g_root);
	zmesh_qwrt_set_work_dir(g_wdir);
	zmesh_qwrt_set_options(false, false, ZMESH_QWRT_DEADMAN_DISABLE, "br-lan");

	assert(zmesh_qwrt_inspect_board(&bi) == ZMESH_OK);
	assert(bi.is_qwrt);
	assert(strcmp(bi.distro_id, "QWRT") == 0);
	assert(strstr(bi.distro_rev, "QSDK 12.5") != NULL);
	assert(strcmp(bi.board_name, "jdcloud,ax6600") == 0);
	assert(strcmp(bi.wpad_varrun, "/var/run") == 0);
	assert(bi.has_ecm && bi.has_nss_bridge_mgr);
	assert(bi.has_cfg80211tool && bi.has_cfg80211tool_mesh);
	assert(bi.radio_count == 3U);

	assert(ops->probe_radios(radios, ZMESH_MAX_RADIOS, &rcnt,
				 vendor, sizeof(vendor), model, sizeof(model)) == ZMESH_OK);
	assert(rcnt == 3U);
	assert(strcmp(vendor, "QWRT-Qualcomm") == 0);
	assert(strcmp(model, "jdcloud,ax6600") == 0);

	/* wifi0 -> ath0 (must NOT pick ath_bsta_old!), 5GH, ch 149, 160 MHz, 4x4 */
	assert(strcmp(radios[0].phy_name, "wifi0") == 0);
	assert(strcmp(radios[0].ifname, "ath0") == 0);
	assert(radios[0].band == 1U);
	assert(radios[0].subband_mask == ZMESH_SUBBAND_5GH);
	assert(radios[0].channel == 149U);
	assert(radios[0].bw_mhz == 160U);
	assert(radios[0].max_nss == 4U);
	assert(strcmp(radios[0].ctrl_dir, "/var/run/hostapd-wifi0") == 0);

	/* wifi1 -> ath1, 2.4G, ch 6, 40 MHz, 2x2 */
	assert(strcmp(radios[1].phy_name, "wifi1") == 0);
	assert(strcmp(radios[1].ifname, "ath1") == 0);
	assert(radios[1].band == 0U);
	assert(radios[1].subband_mask == ZMESH_SUBBAND_2G);
	assert(radios[1].channel == 6U);
	assert(radios[1].bw_mhz == 40U);
	assert(radios[1].max_nss == 2U);

	/* wifi2 -> ath2, 5GL, ch 36, 80 MHz, 2x2 */
	assert(strcmp(radios[2].phy_name, "wifi2") == 0);
	assert(strcmp(radios[2].ifname, "ath2") == 0);
	assert(radios[2].band == 1U);
	assert(radios[2].subband_mask == ZMESH_SUBBAND_5GL);
	assert(radios[2].channel == 36U);
	assert(radios[2].bw_mhz == 80U);
	assert(radios[2].max_nss == 2U);

	/* Verify rich JSON probe output */
	assert(zmesh_qwrt_probe_json(g_json_buf, sizeof(g_json_buf)) > 120U);
	assert(strstr(g_json_buf, "\"subband\":\"5g_high\"") != NULL);
	assert(strstr(g_json_buf, "\"subband\":\"5g_low\"") != NULL);
	assert(strstr(g_json_buf, "\"has_ecm\":true") != NULL);

	/* Verify sdxpinn /var/run/wpad path branch */
	write_rel("/tmp/sysinfo/qca_board_name", "ap-sdxpinn-qcn9274\n", 0644);
	mkdir_p(g_root);
	write_rel("/var/run/wpad/.keep", "", 0600);
	assert(zmesh_qwrt_inspect_board(&bi) == ZMESH_OK);
	assert(strcmp(bi.wpad_varrun, "/var/run/wpad") == 0);
	write_rel("/tmp/sysinfo/qca_board_name", "\n", 0644);

	printf("[PASS] T1: QWRT jdcloud_ax6600 tri-band 5GH/2G/5GL probe & sdxpinn varrun verified\n");
}

static void test_sta_telemetry_parser(void)
{
	const struct zmesh_agent_backend_ops *ops = zmesh_agent_backend_qwrt_qcom_ops();
	struct zmesh_sta_metric_ir stas[16];
	size_t scnt = 0U;

	/* Unit-check pure-integer decimal K/M/G rate parser (FG-QWRT-010) */
	assert(zmesh_qwrt_parse_rate_kbps("2.4G") == 2400000U);
	assert(zmesh_qwrt_parse_rate_kbps("866.7M") == 866700U);
	assert(zmesh_qwrt_parse_rate_kbps("1201M") == 1201000U);
	assert(zmesh_qwrt_parse_rate_kbps("54000K") == 54000U);
	assert(zmesh_qwrt_parse_rate_kbps("0") == 0U);

	/* Unit-check dual negative-dBm / positive-SNR calibration */
	assert(zmesh_qwrt_calibrate_rssi(-52, true) == -52);
	assert(zmesh_qwrt_rssi_to_rcpi(-52) == 116U);
	assert(zmesh_qwrt_calibrate_rssi(38, false) == -57); /* 38 - 95 = -57 dBm */
	assert(zmesh_qwrt_rssi_to_rcpi(-57) == 106U);

	assert(ops->collect_stas(stas, 16U, &scnt) == ZMESH_OK);
	assert(scnt == 3U);

	assert(strcmp(stas[0].ifname, "ath0") == 0);
	assert(stas[0].tx_mbps == 2400U && stas[0].rx_mbps == 1201U);
	assert(stas[0].rssi_dbm == -52 && stas[0].rcpi == 116U);

	assert(strcmp(stas[1].ifname, "ath1") == 0);
	assert(stas[1].tx_mbps == 287U && stas[1].rx_mbps == 144U);
	assert(stas[1].rssi_dbm == -57 && stas[1].rcpi == 106U);

	assert(strcmp(stas[2].ifname, "ath2") == 0);
	assert(stas[2].tx_mbps == 867U && stas[2].rx_mbps == 54U);
	assert(stas[2].rssi_dbm == -68 && stas[2].rcpi == 84U);

	printf("[PASS] T2: QSDK 12.5 pure-integer decimal K/M/G rate & dual RSSI/SNR STA parser verified\n");
}

static void test_surgical_preemption(void)
{
	const struct zmesh_agent_backend_ops *ops = zmesh_agent_backend_qwrt_qcom_ops();
	char log_buf[160];
	const char *j;

	assert(ops->preempt(false, log_buf, sizeof(log_buf)) == ZMESH_OK);
	assert(strstr(log_buf, "frozen=1") != NULL);
	assert(strstr(log_buf, "ecm_preserved=true") != NULL);

	j = zmesh_qwrt_last_journal();
	assert(strstr(j, "kill -STOP 4321") != NULL);
	assert(strstr(j, "1111") == NULL); /* hostapd strictly untouched */
	assert(strstr(j, "1112") == NULL); /* dropbear strictly untouched */
	assert(strstr(j, "bridge-nf-call-iptables") == NULL); /* FG-QWRT-007 preserved */

	assert(ops->preempt(true, log_buf, sizeof(log_buf)) == ZMESH_OK);
	assert(strstr(log_buf, "restored 1") != NULL);

	printf("[PASS] T3: Surgical ssidsteering preemption + hostapd/ECM preservation verified\n");
}

static void test_triband_lowering_subband_csa_and_uci(void)
{
	const struct zmesh_agent_backend_ops *ops = zmesh_agent_backend_qwrt_qcom_ops();
	struct zmesh_intent_ir intent;
	char log_buf[160];
	const char *conf0, *conf2, *cmds;

	/* 1. Reject control-character injection */
	memset(&intent, 0, sizeof(intent));
	(void)snprintf(intent.ssid, sizeof(intent.ssid), "Bad\nSSID");
	(void)snprintf(intent.passphrase, sizeof(intent.passphrase), "ValidPass123");
	assert(ops->apply_intent(&intent, log_buf, sizeof(log_buf)) == ZMESH_ERR_INVAL);

	/* 2. Apply mixed WPA2+WPA3 intent targeting ch11 (2G) and ch44 (5GL!) */
	clear_cmd_log();
	memset(&intent, 0, sizeof(intent));
	intent.tx_id = 101U;
	(void)snprintf(intent.ssid, sizeof(intent.ssid), "ZMesh-QWRT-Unified");
	(void)snprintf(intent.passphrase, sizeof(intent.passphrase), "QwrtMesh#2026");
	intent.akm_mask   = ZMESH_AKM_PSK2_SAE;
	intent.channel_2g = 11U;
	intent.channel_5g = 44U; /* 5G-Low channel! */
	intent.roam_11k   = true;
	intent.roam_11v   = true;

	assert(ops->apply_intent(&intent, log_buf, sizeof(log_buf)) == ZMESH_OK);

	/* Verify FG-QWRT-002: ath0 (5GH) updated SSID + WPA2/SAE, kept channel=149 & he_su_beamformer=1 */
	conf0 = read_rel_static("/var/run/hostapd-ath0.conf");
	assert(strstr(conf0, "ssid=ZMesh-QWRT-Unified\n") != NULL);
	assert(strstr(conf0, "wpa_key_mgmt=WPA-PSK SAE\n") != NULL);
	assert(strstr(conf0, "wpa_passphrase=QwrtMesh#2026\n") != NULL);
	assert(strstr(conf0, "sae_password=QwrtMesh#2026\n") != NULL);
	assert(strstr(conf0, "ieee80211w=1\n") != NULL);
	assert(strstr(conf0, "bss_transition=1\n") != NULL);
	assert(strstr(conf0, "rrm_neighbor_report=1\n") != NULL);
	assert(strstr(conf0, "he_su_beamformer=1\n") != NULL);
	assert(strstr(conf0, "channel=149\n") != NULL); /* Unchanged on 5GH! */

	/* Verify ath2 (5GL) switched channel 36 -> 44 while preserving he_mu_beamformer=1 */
	conf2 = read_rel_static("/var/run/hostapd-ath2.conf");
	assert(strstr(conf2, "channel=44\n") != NULL);
	assert(strstr(conf2, "he_mu_beamformer=1\n") != NULL);

	/* Verify FG-QWRT-005 & FG-QWRT-006 & zero-Flash law in command log */
	cmds = read_rel_static("/tmp/cmd.log");
	assert(strstr(cmds, "cfg80211tool_mesh ath0 map 2") != NULL);
	assert(strstr(cmds, "cfg80211tool_mesh ath0 MapBSSType 96") != NULL);
	assert(strstr(cmds, "cfg80211tool ath1 doth_chanswitch 11 5") != NULL);
	assert(strstr(cmds, "cfg80211tool ath2 doth_chanswitch 44 5") != NULL);
	assert(strstr(cmds, "cfg80211tool ath0 doth_chanswitch") == NULL); /* 5GH untouched by ch44! */
	assert(strstr(cmds, "uci ") == NULL); /* Zero Flash writes by default! */

	/* 3. Re-applying identical intent must hit Clamped-Memo idempotency (0 commands!) */
	clear_cmd_log();
	assert(ops->apply_intent(&intent, log_buf, sizeof(log_buf)) == ZMESH_OK);
	assert(strstr(log_buf, "idempotent skip") != NULL);
	cmds = read_rel_static("/tmp/cmd.log");
	assert(cmds[0] == '\0');

	/* 4. Apply pure WPA3-SAE on 5GH ch157 with --persist-uci opt-in (FG-QWRT-003) */
	zmesh_qwrt_set_options(false, true, ZMESH_QWRT_DEADMAN_DISABLE, "br-lan");
	intent.tx_id      = 102U;
	intent.akm_mask   = ZMESH_AKM_SAE;
	intent.channel_5g = 157U; /* 5G-High channel! */
	assert(ops->apply_intent(&intent, log_buf, sizeof(log_buf)) == ZMESH_OK);

	conf0 = read_rel_static("/var/run/hostapd-ath0.conf");
	assert(strstr(conf0, "channel=157\n") != NULL);
	assert(strstr(conf0, "wpa_key_mgmt=SAE\n") != NULL);
	assert(strstr(conf0, "ieee80211w=2\n") != NULL);

	cmds = read_rel_static("/tmp/cmd.log");
	assert(strstr(cmds, "cfg80211tool ath0 doth_chanswitch 157 5") != NULL);
	assert(strstr(cmds, "cfg80211tool ath2 doth_chanswitch") == NULL); /* 5GL untouched by ch157! */
	assert(strstr(cmds, "uci set wireless.ath0.encryption=ccmp") != NULL);
	assert(strstr(cmds, "uci set wireless.ath0.sae=1") != NULL);
	assert(strstr(cmds, "uci set wireless.ath0.ieee80211w=2") != NULL);
	assert(strstr(cmds, "uci add_list wireless.ath0.sae_password=QwrtMesh#2026") != NULL);
	assert(strstr(cmds, "uci commit wireless") != NULL);

	zmesh_qwrt_set_options(false, false, ZMESH_QWRT_DEADMAN_DISABLE, "br-lan");
	printf("[PASS] T4: Tri-band 5GL/5GH CSA isolation, atomic .conf, idempotency & FG-QWRT-003 UCI verified\n");
}

static void test_hostapd_fail_self_healing(void)
{
	const struct zmesh_agent_backend_ops *ops = zmesh_agent_backend_qwrt_qcom_ops();
	struct zmesh_intent_ir intent;
	char log_buf[160];
	const char *cmds;
	char fail_flag[256];

	clear_cmd_log();
	write_rel("/tmp/force_hostapd_fail", "1\n", 0644);

	memset(&intent, 0, sizeof(intent));
	intent.tx_id = 103U;
	(void)snprintf(intent.ssid, sizeof(intent.ssid), "ZMesh-SelfHeal");
	(void)snprintf(intent.passphrase, sizeof(intent.passphrase), "HealKey#2026");
	intent.akm_mask = ZMESH_AKM_PSK2_SAE;

	assert(ops->apply_intent(&intent, log_buf, sizeof(log_buf)) == ZMESH_OK);
	cmds = read_rel_static("/tmp/cmd.log");
	assert(strstr(cmds, "raw REMOVE ath0") != NULL);
	assert(strstr(cmds, "raw ADD bss_config=ath0:") != NULL);
	assert(strstr(cmds, "ip link set dev ath0 master br-lan") != NULL);
	assert(strstr(cmds, "ip link set dev ath0 up") != NULL);

	(void)snprintf(fail_flag, sizeof(fail_flag), "%s/tmp/force_hostapd_fail", g_root);
	(void)unlink(fail_flag);
	printf("[PASS] T5: FG-QWRT-014 hostapd_cli FAIL -> global wpa_cli REMOVE/ADD self-heal verified\n");
}

static void test_real_detached_2pc_deadman(void)
{
	const struct zmesh_agent_backend_ops *ops = zmesh_agent_backend_qwrt_qcom_ops();
	struct zmesh_intent_ir good_intent, bad_intent;
	char log_buf[160], marker[224];
	const char *conf0;

	/* Arm real 2-second detached setsid() dead-man timer */
	zmesh_qwrt_set_options(false, false, 2U, "br-lan");

	/* Case A: Commit before 2s deadline -> must survive! */
	memset(&good_intent, 0, sizeof(good_intent));
	good_intent.tx_id = 201U;
	(void)snprintf(good_intent.ssid, sizeof(good_intent.ssid), "ZMesh-Confirmed-OK");
	(void)snprintf(good_intent.passphrase, sizeof(good_intent.passphrase), "ConfirmPass88");
	good_intent.akm_mask = ZMESH_AKM_PSK2_SAE;

	assert(ops->apply_intent(&good_intent, log_buf, sizeof(log_buf)) == ZMESH_OK);
	assert(ops->confirm_2pc(201U, log_buf, sizeof(log_buf)) == ZMESH_OK);
	(void)usleep(2400000U); /* Wait past 2s deadline */

	(void)snprintf(marker, sizeof(marker), "%s/tx_201/ROLLED_BACK", g_wdir);
	assert(access(marker, F_OK) != 0);
	conf0 = read_rel_static("/var/run/hostapd-ath0.conf");
	assert(strstr(conf0, "ssid=ZMesh-Confirmed-OK\n") != NULL);

	/* Case B: Unconfirmed broken apply -> external setsid() timer MUST auto-rollback! */
	clear_cmd_log();
	memset(&bad_intent, 0, sizeof(bad_intent));
	bad_intent.tx_id = 202U;
	(void)snprintf(bad_intent.ssid, sizeof(bad_intent.ssid), "ZMesh-Blackhole-Bad");
	(void)snprintf(bad_intent.passphrase, sizeof(bad_intent.passphrase), "BrokenPass99");
	bad_intent.akm_mask = ZMESH_AKM_PSK2_SAE;

	assert(ops->apply_intent(&bad_intent, log_buf, sizeof(log_buf)) == ZMESH_OK);
	conf0 = read_rel_static("/var/run/hostapd-ath0.conf");
	assert(strstr(conf0, "ssid=ZMesh-Blackhole-Bad\n") != NULL);

	/* Do NOT confirm! Sleep 2.6s for detached dead-man process to restore snapshot */
	(void)usleep(2600000U);

	(void)snprintf(marker, sizeof(marker), "%s/tx_202/ROLLED_BACK", g_wdir);
	assert(access(marker, F_OK) == 0);
	conf0 = read_rel_static("/var/run/hostapd-ath0.conf");
	assert(strstr(conf0, "ssid=ZMesh-Confirmed-OK\n") != NULL);
	assert(strstr(read_rel_static("/tmp/cmd.log"), "hostapd_cli -p") != NULL);

	zmesh_qwrt_set_options(false, false, ZMESH_QWRT_DEADMAN_DISABLE, "br-lan");
	printf("[PASS] T6: FG-QWRT-004 real detached setsid() 2PC dead-man rollback & commit survivorship verified\n");
}

/* A failed apply ends its own dead-man timer: a retry may have worked before it fires */
static void test_failed_apply_then_retry(void)
{
	const struct zmesh_agent_backend_ops *ops = zmesh_agent_backend_qwrt_qcom_ops();
	struct zmesh_intent_ir in;
	char log_buf[160], block[256];

	zmesh_qwrt_set_options(false, false, 2U, "br-lan");
	memset(&in, 0, sizeof(in));
	(void)snprintf(in.passphrase, sizeof(in.passphrase), "RetryPass88");
	in.akm_mask = ZMESH_AKM_PSK2_SAE;
	in.tx_id = 211U;
	(void)snprintf(in.ssid, sizeof(in.ssid), "ZMesh-Before");
	assert(ops->apply_intent(&in, log_buf, sizeof(log_buf)) == ZMESH_OK);
	assert(ops->confirm_2pc(211U, log_buf, sizeof(log_buf)) == ZMESH_OK);

	/* The config of ath1 (2.4G) cannot be written */
	(void)snprintf(block, sizeof(block), "%s/var/run/hostapd-ath1.conf.zmesh.tmp", g_root);
	assert(mkdir(block, 0755) == 0);
	(void)snprintf(in.ssid, sizeof(in.ssid), "ZMesh-After");

	/* Only 2.4G: nothing was changed, so Wi-Fi is left alone */
	clear_cmd_log();
	in.tx_id = 212U;
	in.band_mask = 0x01U;
	assert(ops->apply_intent(&in, log_buf, sizeof(log_buf)) == ZMESH_ERR_IO);
	assert(strstr(read_rel_static("/tmp/cmd.log"), "reload") == NULL);

	/* All bands: ath0 had the new config already and gets the old one back */
	in.tx_id = 213U;
	in.band_mask = 0U;
	assert(ops->apply_intent(&in, log_buf, sizeof(log_buf)) == ZMESH_ERR_IO);
	assert(strstr(read_rel_static("/var/run/hostapd-ath0.conf"), "ssid=ZMesh-Before\n") != NULL);
	assert(strstr(read_rel_static("/var/run/hostapd-ath1.conf"), "ssid=ZMesh-Before\n") != NULL);

	/* The retry works and stays past the deadline of the two that failed */
	assert(rmdir(block) == 0);
	in.tx_id = 214U;
	assert(ops->apply_intent(&in, log_buf, sizeof(log_buf)) == ZMESH_OK);
	assert(ops->confirm_2pc(214U, log_buf, sizeof(log_buf)) == ZMESH_OK);
	(void)usleep(3500000U);
	assert(strstr(read_rel_static("/var/run/hostapd-ath0.conf"), "ssid=ZMesh-After\n") != NULL);
	assert(strstr(read_rel_static("/var/run/hostapd-ath1.conf"), "ssid=ZMesh-After\n") != NULL);

	zmesh_qwrt_set_options(false, false, ZMESH_QWRT_DEADMAN_DISABLE, "br-lan");
	printf("[PASS] T6b: a failed apply does not undo the retry that worked\n");
}

static void test_btm_acl_ecm_flush_and_4addr_bsta(void)
{
	const struct zmesh_agent_backend_ops *ops = zmesh_agent_backend_qwrt_qcom_ops();
	struct zmesh_roam_req_ir roam;
	uint8_t sta_mac[6] = { 0xAA, 0xBB, 0xCC, 0x11, 0x22, 0x01 };
	char log_buf[160], cli_path[256];
	const char *cmds, *defunct;

	clear_cmd_log();
	memset(&roam, 0, sizeof(roam));
	memcpy(roam.sta_mac, sta_mac, 6U);
	roam.dst_bssid[0] = 0x06; roam.dst_bssid[1] = 0x03; roam.dst_bssid[2] = 0x7F;
	roam.dst_bssid[3] = 0x99; roam.dst_bssid[4] = 0x88; roam.dst_bssid[5] = 0x77;
	roam.dst_channel = 149U;
	roam.disassoc_timer = 100U;
	(void)snprintf(roam.ifname, sizeof(roam.ifname), "ath0");

	/* 1. Primary BTM via hostapd_cli -p .../hostapd-wifi0 -i ath0 bss_tm_req */
	assert(ops->send_btm(&roam, log_buf, sizeof(log_buf)) == ZMESH_OK);
	cmds = read_rel_static("/tmp/cmd.log");
	assert(strstr(cmds, "bss_tm_req aa:bb:cc:11:22:01 neighbor=06:03:7f:99:88:77,0x1f,125,149,9") != NULL);

	/* 2. Fallback BTM via QSDK wifitool sendbstmreq_target when hostapd_cli is absent */
	(void)snprintf(cli_path, sizeof(cli_path), "%s/usr/sbin/hostapd_cli", g_root);
	assert(chmod(cli_path, 0644) == 0);
	assert(ops->send_btm(&roam, log_buf, sizeof(log_buf)) == ZMESH_OK);
	assert(chmod(cli_path, 0755) == 0);
	cmds = read_rel_static("/tmp/cmd.log");
	assert(strstr(cmds, "wifitool ath0 sendbstmreq_target aa:bb:cc:11:22:01") != NULL);

	/* 3. 0x8016 Association Control (maccmd 2 + addmac / delmac, ZERO kickmac!) */
	assert(ops->assoc_ctrl(sta_mac, "ath0", true, log_buf, sizeof(log_buf)) == ZMESH_OK);
	assert(ops->assoc_ctrl(sta_mac, "ath0", false, log_buf, sizeof(log_buf)) == ZMESH_OK);
	cmds = read_rel_static("/tmp/cmd.log");
	assert(strstr(cmds, "cfg80211tool ath0 maccmd 2") != NULL);
	assert(strstr(cmds, "cfg80211tool ath0 addmac aa:bb:cc:11:22:01") != NULL);
	assert(strstr(cmds, "cfg80211tool ath0 delmac aa:bb:cc:11:22:01") != NULL);
	assert(strstr(cmds, "kickmac") == NULL);

	/* 4. FG-QWRT-008: Bridge FDB + QSDK 12.5 debugfs ecm_db/defunct_all flush */
	assert(ops->flush_sta(sta_mac, "ath0", log_buf, sizeof(log_buf)) == ZMESH_OK);
	cmds = read_rel_static("/tmp/cmd.log");
	assert(strstr(cmds, "bridge fdb del aa:bb:cc:11:22:01 dev ath0 master") != NULL);
	defunct = read_rel_static("/sys/kernel/debug/ecm/ecm_db/defunct_all");
	assert(strcmp(defunct, "1\n") == 0);

	/* 5. FG-QWRT-016: 4-address wireless backhaul bSTA bringup ordering */
	clear_cmd_log();
	assert(zmesh_qwrt_setup_bsta("wifi0", "ath_bsta0", "ZMesh-Backhaul",
				     "BackhaulKey77", ZMESH_AKM_PSK2_SAE,
				     log_buf, sizeof(log_buf)) == ZMESH_OK);
	cmds = read_rel_static("/tmp/cmd.log");
	{
		const char *p_cr  = strstr(cmds, "wlanconfig ath_bsta0 create wlandev wifi0 wlanmode sta nosbeacon -cfg80211");
		const char *p_iw  = strstr(cmds, "iw phy phy0 interface add ath_bsta0 type managed");
		const char *p_ext = strstr(cmds, "cfg80211tool ath_bsta0 extap 0");
		const char *p_wds = strstr(cmds, "cfg80211tool ath_bsta0 wds 1");
		const char *p_4a  = strstr(cmds, "iw ath_bsta0 set 4addr on");
		const char *p_wpa = strstr(cmds, "wpa_cli -g");
		assert(p_cr && p_iw && p_ext && p_wds && p_4a && p_wpa);
		assert(p_cr < p_ext && p_ext < p_wds && p_wds < p_4a && p_4a < p_wpa);
	}
	assert(strstr(read_rel_static("/var/run/wpa_supplicant-ath_bsta0.conf"),
		      "key_mgmt=SAE WPA-PSK") != NULL);

	printf("[PASS] T7: 802.11v BTM + wifitool fallback, 0x8016 ACL, NSS/ECM defunct_all & 4addr bSTA verified\n");
}

int main(void)
{
	char cleanup_cmd[224];

	build_jdcloud_ax6600_twin();
	test_board_and_triband_probe();
	test_sta_telemetry_parser();
	test_surgical_preemption();
	test_triband_lowering_subband_csa_and_uci();
	test_hostapd_fail_self_healing();
	test_real_detached_2pc_deadman();
	test_failed_apply_then_retry();
	test_btm_acl_ecm_flush_and_4addr_bsta();

	/* Clean temporary twin root */
	(void)snprintf(cleanup_cmd, sizeof(cleanup_cmd), "rm -rf \"%s\"", g_root);
	(void)system(cleanup_cmd);
	printf("[PASS] All Stage Q2 qwrt-qcom digital-twin & counter-proof tests passed!\n");
	return 0;
}
