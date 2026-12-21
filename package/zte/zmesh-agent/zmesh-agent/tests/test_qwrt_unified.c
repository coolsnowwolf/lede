/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_qwrt_unified.c — Unified `qwrt` (QCOM + MTK DBDC + AN7581) & QMesh
 *                       Absorption Counter-Proof Digital-Twin Suite
 *
 * Verifies all 12 QMesh reverse-engineering & unification counter-proofs
 * (FG-QMESH-01 .. FG-QMESH-12) under ASAN + UBSAN + -Wframe-larger-than=1536:
 *  - T1: Unified `qwrt` registration + seamless `qwrt-qcom` / `qwrt-mtk` aliasing
 *  - T2: QMesh 15-char `TASK_COMM_LEN` `/proc/<pid>/comm` surgical preemption,
 *        global QCA `samessid_disable=1`, `/var/run/wpa_supplicant/global`
 *        auto-discovery, `path_cost=1000`, `priority=49152` & `wlanconfig vendorie`
 *  - T3: Real zero-fork `AF_UNIX` `SOCK_DGRAM` `hostapd` socket fast-path
 *  - T4: QWRT MediaTek DBDC (`/etc/Wireless/l1profile.dat`, `ra0;rax0`,
 *        `apcli0;apclix0`, `an7581-bsp-eth`, `mt7916_ap`) probe & multi-chain
 *        `iwpriv stainfo` unconnected-antenna (`0/-115`) & BW-column filter
 *  - T5: QWRT MediaTek zero-downtime hot lowering (`WPA2PSKWPA3PSK` anti-OPEN,
 *        `SSID=` commit-last law, MTK UCI `sae-mixed`) + real detached `setsid()`
 *        2PC dead-man rollback restoring MTK `ra0`/`rax0`
 *  - T6: QWRT MediaTek 3-path BTM (`iwpriv wnm_btm_req` & `mwctl btm_req`),
 *        non-disruptive `0x8016` ACL, `hnat_clear=1` PPE flush, and PPE-safe
 *        `apclix0` MWDS bringup (preserving bridge STP/priority on `mt7916_ap`/`an7581`)
 *  - T7: 16-byte Linux `brforward` (`struct __fdb_entry` with `is_local`, `port_hi`,
 *        STP `BR_STATE_BLOCKING` filter, VLAN `lower_eth0` & 4-SoC Ethernet drivers)
 *        + live `EXT_TELEMETRY.link_tier` wire reporting + automatic `ApCliEnable=0`
 *        wired/wireless loop reconciliation
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "zmesh_agent.h"
#include "zmesh_backend_qwrt.h"

#include <assert.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static char g_root[160];
static char g_wdir[160];
static char g_fbuf[8192];
static char g_jbuf[4096];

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

static void write_rel_bytes(const char *rel, const void *data, size_t len, mode_t mode)
{
	char full[256], dir[256], *slash;
	int fd;

	(void)snprintf(full, sizeof(full), "%s%s", g_root, rel);
	memcpy(dir, full, strlen(full) + 1U);
	slash = strrchr(dir, '/');
	if (slash) {
		*slash = '\0';
		mkdir_p(dir);
	}
	fd = open(full, O_WRONLY | O_CREAT | O_TRUNC, mode);
	assert(fd >= 0);
	if (len > 0U)
		assert(write(fd, data, len) == (ssize_t)len);
	(void)close(fd);
}

static void write_rel(const char *rel, const char *content, mode_t mode)
{
	write_rel_bytes(rel, content, strlen(content), mode);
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

static void reset_root(const char *tag)
{
	char cmd[224];

	if (g_root[0]) {
		(void)snprintf(cmd, sizeof(cmd), "rm -rf \"%s\"", g_root);
		(void)system(cmd);
	}
	(void)snprintf(g_root, sizeof(g_root), "/tmp/zm-%s-%d", tag, (int)getpid());
	(void)snprintf(g_wdir, sizeof(g_wdir), "%s/tmp/zmesh-agent", g_root);
	mkdir_p(g_root);
	mkdir_p(g_wdir);
	zmesh_qwrt_set_sysroot(g_root);
	zmesh_qwrt_set_work_dir(g_wdir);
	zmesh_qwrt_set_options(false, false, ZMESH_QWRT_DEADMAN_DISABLE, "br-lan");
}

static void test_t1_alias_routing(void)
{
	struct zmesh_agent_ctx *ag = calloc(1U, sizeof(*ag));

	assert(ag != NULL);
	zmesh_agent_init(ag, "br-lan", "/tmp/zmesh-agent");
	zmesh_agent_register_builtins(ag);

	assert(strcmp(ag->active_backend, "qwrt") == 0);
	assert(zmesh_agent_find_backend(ag, "qwrt") == zmesh_agent_backend_qwrt_ops());
	assert(zmesh_agent_find_backend(ag, "qwrt-qcom") == zmesh_agent_backend_qwrt_ops());
	assert(zmesh_agent_find_backend(ag, "qwrt-mtk") == zmesh_agent_backend_qwrt_ops());
	assert(zmesh_agent_backend_qwrt_qcom_ops() == zmesh_agent_backend_qwrt_ops());

	assert(zmesh_agent_select_backend(ag, "qwrt-qcom") == ZMESH_OK);
	assert(strcmp(ag->active_backend, "qwrt") == 0);
	assert(zmesh_agent_select_backend(ag, "qwrt-mtk") == ZMESH_OK);
	assert(strcmp(ag->active_backend, "qwrt") == 0);
	assert(zmesh_agent_select_backend(ag, "nonexistent") == ZMESH_ERR_NOENT);

	free(ag);
	printf("[PASS] UT1: FG-QMESH-12 unified `qwrt` registration & `qwrt-qcom`/`qwrt-mtk` aliases verified\n");
}

static void test_t2_qmesh_preempt_samessid_and_vendorie(void)
{
	const struct zmesh_agent_backend_ops *ops = zmesh_agent_backend_qwrt_ops();
	struct zmesh_qwrt_board_info bi;
	char log_buf[160];
	const char *j, *cmds;

	reset_root("qca20");
	write_rel("/etc/openwrt_release",
		  "DISTRIB_ID='QWRT'\nDISTRIB_REVISION='r48253+1-234f485293'\n", 0644);
	write_rel("/tmp/sysinfo/board_name", "jdcloud,ax1800-pro\n", 0644);
	write_rel("/etc/config/aimesh", "config aimesh 'main'\n\toption enabled '1'\n", 0644);
	write_rel("/sys/class/net/wifi0/address", "00:03:7f:20:00:01\n", 0644);
	write_rel("/sys/class/net/wifi0/phy80211/name", "phy0\n", 0644);
	write_rel("/sys/class/net/wifi1/address", "00:03:7f:20:00:02\n", 0644);
	write_rel("/sys/class/net/wifi1/phy80211/name", "phy1\n", 0644);
	write_rel("/sys/class/net/ath0/parent", "wifi0\n", 0644);
	write_rel("/sys/class/net/ath1/parent", "wifi1\n", 0644);

	/* FG-QMESH-03: Only directory-form `/var/run/wpa_supplicant/global` exists (as in aimesh-enrollee!) */
	write_rel("/var/run/wpa_supplicant/global", "", 0600);
	write_rel("/sys/class/net/br-lan/bridge/priority", "32768\n", 0644);
	write_rel("/sys/class/net/br-lan/brif/meshsta5/path_cost", "100\n", 0644);

	/* FG-QMESH-01: 15-char truncated Linux TASK_COMM_LEN process names in /proc/<pid>/comm */
	write_rel("/proc/1001/comm", "hostapd\n", 0644);
	write_rel("/proc/1002/comm", "wpa_supplicant\n", 0644);
	write_rel("/proc/1003/comm", "wapp\n", 0644);
	write_rel("/proc/1004/comm", "aimesh-recover\n", 0644); /* Boot-only, must NOT freeze */
	write_rel("/proc/2001/comm", "aimesh-controll\n", 0644); /* Truncated aimesh-controller! */
	write_rel("/proc/2002/comm", "aimesh-backhaul\n", 0644); /* Truncated aimesh-backhaul-watch! */
	write_rel("/proc/2003/comm", "aimesh-probe-ev\n", 0644); /* Truncated aimesh-probe-events! */
	write_rel("/proc/2004/comm", "asusdiscovery\n", 0644);
	write_rel("/proc/2005/comm", "ssidsteering\n", 0644);

	write_rel("/usr/sbin/cfg80211tool",
		  "#!/bin/sh\necho \"cfg80211tool $*\" >> \"$ZMESH_QWRT_ROOT/tmp/cmd.log\"\n", 0755);
	write_rel("/usr/sbin/wlanconfig",
		  "#!/bin/sh\necho \"wlanconfig $*\" >> \"$ZMESH_QWRT_ROOT/tmp/cmd.log\"\n", 0755);
	write_rel("/usr/sbin/iw",
		  "#!/bin/sh\necho \"iw $*\" >> \"$ZMESH_QWRT_ROOT/tmp/cmd.log\"\n", 0755);
	write_rel("/usr/sbin/wpa_cli",
		  "#!/bin/sh\necho \"wpa_cli $*\" >> \"$ZMESH_QWRT_ROOT/tmp/cmd.log\"\necho OK\n", 0755);
	write_rel("/usr/sbin/ip",
		  "#!/bin/sh\necho \"ip $*\" >> \"$ZMESH_QWRT_ROOT/tmp/cmd.log\"\n", 0755);
	write_rel("/tmp/cmd.log", "", 0644);

	assert(zmesh_qwrt_inspect_board(&bi) == ZMESH_OK);
	assert(bi.has_qmesh);
	assert(bi.family == ZMESH_QWRT_FAM_QCOM);
	assert(strcmp(bi.wpa_global_ctrl, "/var/run/wpa_supplicant/global") == 0);

	assert(ops->preempt(false, log_buf, sizeof(log_buf)) == ZMESH_OK);
	assert(strstr(log_buf, "frozen=5") != NULL);
	assert(strstr(log_buf, "qmesh=true") != NULL);
	j = zmesh_qwrt_last_journal();
	assert(strstr(j, "kill -STOP 2001") != NULL);
	assert(strstr(j, "kill -STOP 2002") != NULL);
	assert(strstr(j, "kill -STOP 2003") != NULL);
	assert(strstr(j, "kill -STOP 2004") != NULL);
	assert(strstr(j, "kill -STOP 2005") != NULL);
	assert(strstr(j, "1001") == NULL && strstr(j, "1002") == NULL &&
	       strstr(j, "1003") == NULL && strstr(j, "1004") == NULL);
	assert(ops->preempt(true, log_buf, sizeof(log_buf)) == ZMESH_OK);

	/* Test FG-QMESH-02 (`samessid_disable 1`), FG-QMESH-03 (`wpa_supplicant/global`) & FG-QMESH-04 (`path_cost=1000`, `priority=49152`) */
	assert(zmesh_qwrt_setup_bsta("wifi0", "meshsta5", "ZMesh-BH", "BhSecret88",
				     ZMESH_AKM_PSK2_SAE, log_buf, sizeof(log_buf)) == ZMESH_OK);
	cmds = read_rel("/tmp/cmd.log");
	assert(strstr(cmds, "cfg80211tool wifi0 samessid_disable 1") != NULL);
	assert(strstr(cmds, "cfg80211tool wifi1 samessid_disable 1") != NULL);
	assert(strstr(cmds, "/var/run/wpa_supplicant/global interface_add meshsta5") != NULL);
	assert(strcmp(read_rel("/sys/class/net/br-lan/brif/meshsta5/path_cost"), "1000\n") == 0);
	assert(strcmp(read_rel("/sys/class/net/br-lan/bridge/priority"), "49152\n") == 0);

	/* Test QMesh-absorbed `wlanconfig ath0 vendorie add/remove` */
	assert(zmesh_qwrt_set_vendor_ie("ath0", true, "025a4d", "0102aabb",
					log_buf, sizeof(log_buf)) == ZMESH_OK);
	cmds = read_rel("/tmp/cmd.log");
	assert(strstr(cmds, "wlanconfig ath0 vendorie add len 7 oui 025a4d pcap_data 0102aabb ftype_map 5") != NULL);

	printf("[PASS] UT2: FG-QMESH-01..04 QMesh 15-char preemption, samessid_disable, 3-path wpa_supplicant & vendorie verified\n");
}

#include <errno.h>

static void test_t3_af_unix_hostapd_fastpath(void)
{
	const struct zmesh_agent_backend_ops *ops = zmesh_agent_backend_qwrt_ops();
	struct zmesh_intent_ir intent;
	struct zmesh_roam_req_ir roam;
	struct sockaddr_un srv_su, cli_su;
	char sock_dir[224], sock_path[240], rx_log_path[240], log_buf[160], rep[64];
	int sfd, sv[2];
	pid_t pid;

	/* 1. Always verify zero-fork AF_UNIX SOCK_DGRAM exchange over kernel socketpair */
	assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0);
	pid = fork();
	assert(pid >= 0);
	if (pid == 0) {
		char cbuf[128];
		ssize_t nr;
		(void)close(sv[0]);
		nr = recv(sv[1], cbuf, sizeof(cbuf) - 1U, 0);
		if (nr > 0) {
			cbuf[nr] = '\0';
			if (strcmp(cbuf, "PING") == 0)
				(void)send(sv[1], "PONG\n", 5U, 0);
		}
		nr = recv(sv[1], cbuf, sizeof(cbuf) - 1U, 0);
		if (nr > 0) {
			cbuf[nr] = '\0';
			if (strncmp(cbuf, "BSS_TM_REQ ", 11U) == 0)
				(void)send(sv[1], "OK\n", 3U, 0);
		}
		(void)close(sv[1]);
		_exit(0);
	}
	(void)close(sv[1]);
	assert(zmesh_qwrt_hapd_exchange_fd(sv[0], "PING", rep, sizeof(rep)));
	assert(strncmp(rep, "PONG", 4U) == 0);
	assert(zmesh_qwrt_hapd_exchange_fd(sv[0],
					   "BSS_TM_REQ aa:bb:cc:00:11:22 neighbor=06:03:7f:33:44:99,0x1f,115,36,9",
					   rep, sizeof(rep)));
	assert(strncmp(rep, "OK", 2U) == 0);
	(void)close(sv[0]);
	(void)waitpid(pid, NULL, 0);

	/* 2. If host sandbox allows filesystem AF_UNIX bind(), also verify path-bound S_ISSOCK */
	reset_root("ux");
	write_rel("/etc/openwrt_release", "DISTRIB_ID='QWRT'\n", 0644);
	write_rel("/sys/class/net/wifi0/address", "00:03:7f:33:44:55\n", 0644);
	write_rel("/sys/class/net/wifi0/hwcaps", "802.11an/ac/ax\n", 0644);
	write_rel("/sys/class/net/ath0/parent", "wifi0\n", 0644);
	write_rel("/sys/class/net/ath0/address", "06:03:7f:33:44:55\n", 0644);
	write_rel("/var/run/hostapd-ath0.conf",
		  "interface=ath0\nctrl_interface=/var/run/hostapd-wifi0\nchannel=36\nssid=Old\nwpa=0\n", 0600);
	write_rel("/usr/sbin/cfg80211tool", "#!/bin/sh\nexit 0\n", 0755);

	(void)snprintf(sock_dir, sizeof(sock_dir), "%s/var/run/hostapd-wifi0", g_root);
	mkdir_p(sock_dir);
	(void)snprintf(sock_path, sizeof(sock_path), "%s/ath0", sock_dir);
	(void)snprintf(rx_log_path, sizeof(rx_log_path), "%s/tmp/unix_rx.log", g_root);

	sfd = socket(AF_UNIX, SOCK_DGRAM, 0);
	assert(sfd >= 0);
	memset(&srv_su, 0, sizeof(srv_su));
	srv_su.sun_family = AF_UNIX;
	assert((size_t)snprintf(srv_su.sun_path, sizeof(srv_su.sun_path), "%s", sock_path) <
	       sizeof(srv_su.sun_path));
	(void)unlink(sock_path);
	if (bind(sfd, (const struct sockaddr *)&srv_su, (socklen_t)sizeof(srv_su)) != 0) {
		assert(errno == EPERM); /* macOS no-network sandbox blocks filesystem bind */
		(void)close(sfd);
		printf("[PASS] UT3: FG-QMESH-11 zero-fork AF_UNIX SOCK_DGRAM hostapd exchange verified\n");
		return;
	}

	pid = fork();
	assert(pid >= 0);
	if (pid == 0) {
		int lfd = open(rx_log_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		unsigned served = 0U;
		while (served < 2U) {
			struct pollfd pfd = { .fd = sfd, .events = POLLIN, .revents = 0 };
			char buf[256];
			socklen_t clen = (socklen_t)sizeof(cli_su);
			ssize_t nr;
			if (poll(&pfd, 1U, 2000) <= 0)
				break;
			nr = recvfrom(sfd, buf, sizeof(buf) - 1U, 0,
				      (struct sockaddr *)&cli_su, &clen);
			if (nr <= 0)
				continue;
			buf[nr] = '\0';
			if (lfd >= 0) {
				(void)write(lfd, buf, (size_t)nr);
				(void)write(lfd, "\n", 1U);
			}
			(void)sendto(sfd, "OK\n", 3U, 0, (const struct sockaddr *)&cli_su, clen);
			served++;
		}
		if (lfd >= 0)
			(void)close(lfd);
		(void)close(sfd);
		_exit(0);
	}
	(void)close(sfd);

	memset(&intent, 0, sizeof(intent));
	intent.tx_id = 301U;
	intent.akm_mask = ZMESH_AKM_PSK2_SAE;
	(void)snprintf(intent.ssid, sizeof(intent.ssid), "ZMesh-UnixFast");
	(void)snprintf(intent.passphrase, sizeof(intent.passphrase), "FastSocket99");
	assert(ops->apply_intent(&intent, log_buf, sizeof(log_buf)) == ZMESH_OK);

	memset(&roam, 0, sizeof(roam));
	(void)zmesh_parse_mac("aa:bb:cc:00:11:22", roam.sta_mac);
	(void)zmesh_parse_mac("06:03:7f:33:44:99", roam.dst_bssid);
	roam.dst_channel = 36U;
	roam.disassoc_timer = 80U;
	(void)snprintf(roam.ifname, sizeof(roam.ifname), "ath0");
	assert(ops->send_btm(&roam, log_buf, sizeof(log_buf)) == ZMESH_OK);
	assert(strstr(log_buf, "AF_UNIX hostapd") != NULL);

	(void)waitpid(pid, NULL, 0);
	assert(strstr(read_rel("/tmp/unix_rx.log"), "RELOAD") != NULL);
	assert(strstr(read_rel("/tmp/unix_rx.log"), "BSS_TM_REQ aa:bb:cc:00:11:22") != NULL);

	printf("[PASS] UT3: FG-QMESH-11 zero-fork AF_UNIX SOCK_DGRAM hostapd RELOAD & BSS_TM_REQ verified\n");
}

static void build_qwrt_mtk_dbdc_twin(void)
{
	reset_root("mtk");
	write_rel("/etc/openwrt_release",
		  "DISTRIB_ID='QWRT'\nDISTRIB_REVISION='R26.12.20-mtk-an7581'\n", 0644);
	write_rel("/tmp/sysinfo/model", "ZWRT-AN7581-MT7916-DBDC\n", 0644);
	write_rel("/sys/module/mt_wifi_osal/initstate", "live\n", 0644);
	write_rel("/sys/module/mt7916_ap/initstate", "live\n", 0644);
	write_rel("/sys/module/mtkhnat/initstate", "live\n", 0644);
	write_rel("/sys/bus/platform/drivers/an7581-bsp-eth/bind", "", 0644);

	/* FG-QMESH-06: Uppercase `/etc/Wireless/l1profile.dat` + Single-INDEX DBDC `ra0;rax0` */
	write_rel("/etc/Wireless/l1profile.dat",
		  "Default\n"
		  "INDEX0=MT7916\n"
		  "INDEX0_profile_path=/etc/wireless/mt7916/mt7916.dbdc.dat\n"
		  "INDEX0_main_ifname=ra0;rax0\n"
		  "INDEX0_ext_ifname=ra;rax\n"
		  "INDEX0_apcli_ifname=apcli0;apclix0\n",
		  0644);
	write_rel("/etc/wireless/mt7916/mt7916.dbdc.dat",
		  "Default\n"
		  "Channel=6;44\n"
		  "TxStream=2;3\n"
		  "HT_BW=1;1\n"
		  "VHT_BW=0;2\n"
		  "EHT_ApBw=1;3\n"
		  "AuthMode=WPA2PSK\n"
		  "EncrypType=AES\n"
		  "WPAPSK1=OrigMtkPass88\n"
		  "SSID1=QWRT-MTK-Init\n",
		  0644);

	write_rel("/sys/class/net/ra0/address", "00:0c:43:79:16:00\n", 0644);
	write_rel("/sys/class/net/rax0/address", "00:0c:43:79:16:10\n", 0644);
	write_rel("/sys/class/net/br-lan/bridge/priority", "32768\n", 0644);
	write_rel("/sys/class/net/br-lan/brif/apclix0/path_cost", "100\n", 0644);

	write_rel("/usr/sbin/iwpriv",
		  "#!/bin/sh\n"
		  "echo \"iwpriv $*\" >> \"$ZMESH_QWRT_ROOT/tmp/cmd.log\"\n"
		  "if [ \"$2\" = \"stainfo\" ]; then\n"
		  "  echo \"MAC                MODE BSS PSM WMM MIMOPS RSSI0/1/2/3      PhMd BW   MCS SGI STBC Idle Rate\"\n"
		  "  if [ \"$1\" = \"ra0\" ]; then\n"
		  "    echo \"aa:bb:cc:79:16:01  AP   0   0   1   0      -58/-62/0/-115   HE   40M  9   0   0    1    286.8M\"\n"
		  "  elif [ \"$1\" = \"rax0\" ]; then\n"
		  "    echo \"aa:bb:cc:79:16:02  AP   0   0   1   0      -47/-50/-53/0    HE   160M 11  0   0    0    2.4G 1201M\"\n"
		  "  fi\n"
		  "fi\n"
		  "exit 0\n",
		  0755);
	write_rel("/usr/sbin/ip",
		  "#!/bin/sh\necho \"ip $*\" >> \"$ZMESH_QWRT_ROOT/tmp/cmd.log\"\n", 0755);
	write_rel("/usr/sbin/bridge",
		  "#!/bin/sh\necho \"bridge $*\" >> \"$ZMESH_QWRT_ROOT/tmp/cmd.log\"\n", 0755);
	write_rel("/usr/sbin/uci",
		  "#!/bin/sh\necho \"uci $*\" >> \"$ZMESH_QWRT_ROOT/tmp/cmd.log\"\n", 0755);
	write_rel("/tmp/cmd.log", "", 0644);
}

static void test_t4_mtk_dbdc_probe_and_stainfo(void)
{
	const struct zmesh_agent_backend_ops *ops = zmesh_agent_backend_qwrt_ops();
	struct zmesh_qwrt_board_info bi;
	struct zmesh_radio_ir radios[ZMESH_MAX_RADIOS];
	struct zmesh_sta_metric_ir stas[16];
	size_t rcnt = 0U, scnt = 0U;
	char vendor[32], model[48];

	build_qwrt_mtk_dbdc_twin();

	assert(zmesh_qwrt_inspect_board(&bi) == ZMESH_OK);
	assert(bi.family == ZMESH_QWRT_FAM_MTK);
	assert(bi.has_mt_wifi && bi.has_mt7916_ap && bi.has_mtk_hnat && bi.has_an7581_eth);
	assert(bi.qcom_radio_count == 0U && bi.mtk_radio_count == 2U);

	assert(ops->probe_radios(radios, ZMESH_MAX_RADIOS, &rcnt,
				 vendor, sizeof(vendor), model, sizeof(model)) == ZMESH_OK);
	assert(rcnt == 2U);
	assert(strcmp(vendor, "QWRT-Airoha-MTK") == 0);
	assert(strcmp(model, "ZWRT-AN7581-MT7916-DBDC") == 0);

	assert(strcmp(radios[0].ifname, "ra0") == 0);
	assert(radios[0].dialect == ZMESH_DIALECT_MTWIFI_JEDI);
	assert(radios[0].band == 0U && radios[0].channel == 6U);
	assert(radios[0].bw_mhz == 40U && radios[0].max_nss == 2U);
	assert(strcmp(radios[0].ssid, "QWRT-MTK-Init") == 0);

	assert(strcmp(radios[1].ifname, "rax0") == 0);
	assert(radios[1].band == 1U && radios[1].channel == 44U);
	assert(radios[1].bw_mhz == 160U && radios[1].max_nss == 3U);

	/* Verify FG-QMESH-09 stainfo parser: ignores 0 / -115 chains AND skips 40M/160M BW columns! */
	assert(ops->collect_stas(stas, 16U, &scnt) == ZMESH_OK);
	assert(scnt == 2U);
	assert(strcmp(stas[0].ifname, "ra0") == 0);
	assert(stas[0].rssi_dbm == -58 && stas[0].rcpi == 104U);
	assert(stas[0].tx_mbps == 287U && stas[0].rx_mbps == 287U);

	assert(strcmp(stas[1].ifname, "rax0") == 0);
	assert(stas[1].rssi_dbm == -47 && stas[1].rcpi == 126U);
	assert(stas[1].tx_mbps == 2400U && stas[1].rx_mbps == 1201U);

	assert(zmesh_qwrt_probe_json(g_jbuf, sizeof(g_jbuf)) > 120U);
	assert(strstr(g_jbuf, "\"family\":\"mtk\"") != NULL);
	assert(strstr(g_jbuf, "\"has_an7581_eth\":true") != NULL);

	printf("[PASS] UT4: FG-QMESH-06/09 QWRT MTK DBDC (`ra0;rax0`) probe & multi-chain `stainfo` parser verified\n");
}

static void test_t5_mtk_hot_lowering_uci_and_2pc_rollback(void)
{
	const struct zmesh_agent_backend_ops *ops = zmesh_agent_backend_qwrt_ops();
	struct zmesh_intent_ir intent;
	char log_buf[160], marker[224];
	const char *cmds;

	write_rel("/tmp/cmd.log", "", 0644);
	zmesh_qwrt_set_options(false, true, 2U, "br-lan"); /* 2s dead-man + persist-uci */

	memset(&intent, 0, sizeof(intent));
	intent.tx_id = 401U;
	intent.akm_mask = ZMESH_AKM_PSK2_SAE;
	intent.channel_2g = 11U;
	intent.channel_5g = 149U;
	intent.roam_11k = true;
	intent.roam_11v = true;
	(void)snprintf(intent.ssid, sizeof(intent.ssid), "ZMesh-MTK-Hot");
	(void)snprintf(intent.passphrase, sizeof(intent.passphrase), "MtkUnified#26");

	assert(ops->apply_intent(&intent, log_buf, sizeof(log_buf)) == ZMESH_OK);
	assert(strstr(log_buf, "qwrt(mtk) applied") != NULL);

	cmds = read_rel("/tmp/cmd.log");
	/* FG-QMESH-07: AuthMode=WPA2PSKWPA3PSK before WPAPSK/Channel, and SSID= committed LAST! */
	{
		const char *p_auth = strstr(cmds, "iwpriv rax0 set AuthMode=WPA2PSKWPA3PSK");
		const char *p_psk  = strstr(cmds, "iwpriv rax0 set WPAPSK=MtkUnified#26");
		const char *p_ch   = strstr(cmds, "iwpriv rax0 set Channel=149");
		const char *p_ssid = strstr(cmds, "iwpriv rax0 set SSID=ZMesh-MTK-Hot");
		assert(p_auth && p_psk && p_ch && p_ssid);
		assert(p_auth < p_psk && p_psk < p_ch && p_ch < p_ssid);
	}
	assert(strstr(cmds, "uci set wireless.rax0.encryption=sae-mixed") != NULL);
	assert(strstr(cmds, "/sbin/wifi") == NULL); /* ZERO wifi reload blackout! */

	/* Do NOT confirm tx_401 -> wait 2.6s for detached setsid() 2PC dead-man timer to roll back MTK! */
	write_rel("/tmp/cmd.log", "", 0644);
	(void)usleep(2600000U);

	(void)snprintf(marker, sizeof(marker), "%s/tx_401/ROLLED_BACK", g_wdir);
	assert(access(marker, F_OK) == 0);
	cmds = read_rel("/tmp/cmd.log");
	assert(strstr(cmds, "iwpriv ra0 set AuthMode=WPA2PSK") != NULL);
	assert(strstr(cmds, "iwpriv ra0 set Channel=6") != NULL);
	assert(strstr(cmds, "iwpriv rax0 set Channel=44") != NULL);
	assert(strstr(cmds, "iwpriv rax0 set SSID=QWRT-MTK-Init") != NULL);

	zmesh_qwrt_set_options(false, false, ZMESH_QWRT_DEADMAN_DISABLE, "br-lan");
	printf("[PASS] UT5: FG-QMESH-07/08 MTK zero-downtime `SSID=` commit-last & detached 2PC rollback verified\n");
}

static void test_t6_mtk_btm_acl_hnat_and_ppe_safe_apcli(void)
{
	const struct zmesh_agent_backend_ops *ops = zmesh_agent_backend_qwrt_ops();
	struct zmesh_roam_req_ir roam;
	uint8_t sta_mac[6] = { 0xAA, 0xBB, 0xCC, 0x79, 0x16, 0x02 };
	char log_buf[160];
	const char *cmds;

	write_rel("/tmp/cmd.log", "", 0644);
	memset(&roam, 0, sizeof(roam));
	memcpy(roam.sta_mac, sta_mac, 6U);
	(void)zmesh_parse_mac("00:0c:43:79:16:00", roam.dst_bssid);
	roam.dst_channel = 6U;
	roam.disassoc_timer = 90U;
	(void)snprintf(roam.ifname, sizeof(roam.ifname), "rax0");

	assert(ops->send_btm(&roam, log_buf, sizeof(log_buf)) == ZMESH_OK);
	assert(ops->assoc_ctrl(sta_mac, "rax0", true, log_buf, sizeof(log_buf)) == ZMESH_OK);
	assert(ops->assoc_ctrl(sta_mac, "rax0", false, log_buf, sizeof(log_buf)) == ZMESH_OK);
	assert(ops->flush_sta(sta_mac, "rax0", log_buf, sizeof(log_buf)) == ZMESH_OK);

	cmds = read_rel("/tmp/cmd.log");
	assert(strstr(cmds, "iwpriv rax0 set wnm_btm_req=aa:bb:cc:79:16:02-00:0c:43:79:16:00-81-6-90") != NULL);
	assert(strstr(cmds, "iwpriv rax0 set AccessPolicy=2") != NULL);
	assert(strstr(cmds, "iwpriv rax0 set ACLAddEntry=aa:bb:cc:79:16:02") != NULL);
	assert(strstr(cmds, "iwpriv rax0 set ACLDelEntry=aa:bb:cc:79:16:02") != NULL);
	assert(strstr(cmds, "DisConnectSta") == NULL);
	assert(strstr(cmds, "bridge fdb del aa:bb:cc:79:16:02 dev rax0 master") != NULL);
	assert(strstr(cmds, "iwpriv rax0 set hnat_clear=1") != NULL);

	/* Test MTK ApCli MWDS bringup + PPE-safe STP avoidance (`bridge/priority` MUST stay 32768!) */
	write_rel("/tmp/cmd.log", "", 0644);
	assert(zmesh_qwrt_setup_bsta("rax0", "apclix0", "ZMesh-MTK-BH", "MtkBhPass77",
				     ZMESH_AKM_PSK2_SAE, log_buf, sizeof(log_buf)) == ZMESH_OK);
	cmds = read_rel("/tmp/cmd.log");
	{
		const char *p_off = strstr(cmds, "iwpriv apclix0 set ApCliEnable=0");
		const char *p_mat = strstr(cmds, "iwpriv apclix0 set MACRepeaterEn=0");
		const char *p_mwd = strstr(cmds, "iwpriv apclix0 set mwds=1");
		const char *p_akm = strstr(cmds, "iwpriv apclix0 set ApCliAuthMode=WPA2PSKWPA3PSK");
		const char *p_on  = strstr(cmds, "iwpriv apclix0 set ApCliEnable=1");
		assert(p_off && p_mat && p_mwd && p_akm && p_on);
		assert(p_off < p_mat && p_mat < p_mwd && p_mwd < p_akm && p_akm < p_on);
	}
	assert(strcmp(read_rel("/sys/class/net/br-lan/brif/apclix0/path_cost"), "1000\n") == 0);
	/* FG-QMESH-04: Because `mt7916_ap` & `an7581-bsp-eth` are present, priority MUST remain untouched! */
	assert(strcmp(read_rel("/sys/class/net/br-lan/bridge/priority"), "32768\n") == 0);

	printf("[PASS] UT6: FG-QMESH-04/10 MTK BTM, non-disruptive ACL, PPE HNAT flush & PPE-safe ApCli MWDS verified\n");
}

static void pack_fdb_entry(uint8_t out[16], const uint8_t mac[6],
			   uint16_t port_no, uint8_t is_local)
{
	memset(out, 0, 16U);
	memcpy(out, mac, 6U);
	out[6]  = (uint8_t)(port_no & 0xFFU);
	out[7]  = is_local;
	out[12] = (uint8_t)((port_no >> 8) & 0xFFU);
}

static void test_t7_brforward_4soc_backhaul_and_loop_reconcile(void)
{
	const uint8_t ctrl_mac[6] = { 0x02, 0x5A, 0x4D, 0x00, 0x00, 0x01 };
	uint8_t fdb_blob[48];
	char up_if[16] = "", log_buf[160];
	struct zmesh_agent_ctx *ag;
	uint8_t qbuf[128], rbuf[1024];
	size_t qlen = 0U, rlen = 0U;
	struct zmesh_cmdu_writer w;
	struct zmesh_cmdu_hdr hdr;
	struct zmesh_tlv_index tlvs;
	const uint8_t *ptel;
	size_t ptel_len = 0U;
	struct zmesh_ext_telemetry_msg tel;

	/* Port 1 = eth0.1 (VLAN over lower_eth0 -> an7581-bsp-eth), initially STP BLOCKING (state=4)
	 * Port 0x0102 (258, testing `port_hi` byte 12!) = apclix0 (carrier=1, state=3 FORWARDING)
	 */
	write_rel("/sys/class/net/eth0/device/driver", "../../../bus/platform/drivers/an7581-bsp-eth\n", 0644);
	write_rel("/sys/class/net/eth0.1/lower_eth0", "", 0644);
	write_rel("/sys/class/net/eth0.1/carrier", "1\n", 0644);
	write_rel("/sys/class/net/br-lan/brif/eth0.1/port_no", "0x1\n", 0644);
	write_rel("/sys/class/net/br-lan/brif/eth0.1/state", "4\n", 0644); /* BLOCKING -> must skip! */

	write_rel("/sys/class/net/apclix0/carrier", "1\n", 0644);
	write_rel("/sys/class/net/br-lan/brif/apclix0/port_no", "0x102\n", 0644);
	write_rel("/sys/class/net/br-lan/brif/apclix0/state", "3\n", 0644); /* FORWARDING */

	/* Entry 0: decoy is_local=1 on port 1; Entry 1: blocked port 1; Entry 2: active port 0x102 */
	pack_fdb_entry(fdb_blob + 0,  ctrl_mac, 1U,     1U);
	pack_fdb_entry(fdb_blob + 16, ctrl_mac, 1U,     0U);
	pack_fdb_entry(fdb_blob + 32, ctrl_mac, 0x0102U, 0U);
	write_rel_bytes("/sys/class/net/br-lan/brforward", fdb_blob, sizeof(fdb_blob), 0644);

	assert(zmesh_qwrt_detect_backhaul(ctrl_mac, up_if, sizeof(up_if)) ==
	       ZMESH_LINK_WIFI_MTK_IE);
	assert(strcmp(up_if, "apclix0") == 0);

	/* Verify zmesh-agent live 0x0003 Topology Response embeds real `link_tier = ZMESH_LINK_WIFI_MTK_IE`! */
	ag = calloc(1U, sizeof(*ag));
	assert(ag != NULL);
	zmesh_agent_init(ag, "br-lan", g_wdir);
	zmesh_agent_register_builtins(ag);
	memcpy(ag->controller_mac, ctrl_mac, 6U);
	ag->controller_pinned = true;
	ag->proto_mode = ZMESH_PROTO_MODE_ZMESH_EXT;

	zmesh_cmdu_init(&w, qbuf, sizeof(qbuf), ZMESH_CMDU_TOPO_QUERY, 77U,
			ZMESH_1905_FLAG_LAST_FRAG);
	assert(zmesh_cmdu_finish(&w, &qlen) == ZMESH_OK);
	assert(zmesh_agent_handle_cmdu(ag, ctrl_mac, qbuf, qlen,
				       rbuf, sizeof(rbuf), &rlen) == ZMESH_OK);
	assert(zmesh_cmdu_parse(rbuf, rlen, &hdr, &tlvs) == ZMESH_OK);
	ptel = zmesh_ext_find_sub(&tlvs, ZMESH_EXT_SUB_TELEMETRY, NULL, &ptel_len);
	assert(ptel && zmesh_ext_parse_telemetry(ptel, ptel_len, &tel) == ZMESH_OK);
	assert(tel.link_tier == (uint8_t)ZMESH_LINK_WIFI_MTK_IE);
	free(ag);

	/* Now plug in wired Ethernet (eth0.1 transitions to FORWARDING state=3) -> loop reconciler MUST mute apclix0! */
	write_rel("/sys/class/net/br-lan/brif/eth0.1/state", "3\n", 0644);
	write_rel("/tmp/cmd.log", "", 0644);
	assert(zmesh_qwrt_detect_backhaul(ctrl_mac, up_if, sizeof(up_if)) == ZMESH_LINK_WIRED);
	assert(strcmp(up_if, "eth0.1") == 0);

	assert(zmesh_qwrt_reconcile_backhaul_loop(ctrl_mac, log_buf, sizeof(log_buf)) == ZMESH_OK);
	assert(strstr(log_buf, "uplink=eth0.1 muted_apcli=1") != NULL);
	assert(strstr(read_rel("/tmp/cmd.log"), "iwpriv apclix0 set ApCliEnable=0") != NULL);

	printf("[PASS] UT7: FG-QMESH-05 16B `brforward` (`is_local`/`port_hi`/VLAN/4-SoC), live `EXT_TELEMETRY` & loop auto-mute verified\n");
}

int main(void)
{
	char cmd[224];

	test_t1_alias_routing();
	test_t2_qmesh_preempt_samessid_and_vendorie();
	test_t3_af_unix_hostapd_fastpath();
	test_t4_mtk_dbdc_probe_and_stainfo();
	test_t5_mtk_hot_lowering_uci_and_2pc_rollback();
	test_t6_mtk_btm_acl_hnat_and_ppe_safe_apcli();
	test_t7_brforward_4soc_backhaul_and_loop_reconcile();

	if (g_root[0]) {
		(void)snprintf(cmd, sizeof(cmd), "rm -rf \"%s\"", g_root);
		(void)system(cmd);
	}
	printf("[PASS] All Stage U3 unified `qwrt` (QCOM + MTK + AN7581 + QMesh absorption) tests passed!\n");
	return 0;
}
