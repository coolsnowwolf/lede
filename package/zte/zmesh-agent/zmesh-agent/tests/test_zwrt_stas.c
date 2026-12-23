/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_zwrt_stas.c - the Wi-Fi clients of a ZWRT agent: "iw station dump" as
 * the daemon runs it, its output, and the AP netdev names.
 */
#include "../src/backends/backend_zwrt.c"

#include <assert.h>

/* A fake iw in PATH: clients on one netdev only, in the format of iw 6.x */
static const char g_iw[] =
	"#!/bin/sh\n"
	"[ \"$1 $3 $4\" = \"dev station dump\" ] || exit 1\n"
	"[ \"$2\" = \"$ZT_IF\" ] || exit 237\n"
	"printf 'Station 02:00:00:00:00:a1 (on %s)\\n' \"$2\"\n"
	"printf '\\tinactive time:\\t10 ms\\n\\tsignal:  \\t-48 [-50, -52] dBm\\n'\n"
	"printf '\\tsignal avg:\\t-47 [-49, -51] dBm\\n\\ttx bitrate:\\t1201.0 MBit/s 80MHz HE-MCS 11\\n'\n"
	"printf '\\trx bitrate:\\t864.8 MBit/s\\n\\tauthorized:\\tyes\\n\\tassociated:\\tyes\\n'\n"
	"printf '\\tconnected time:\\t77 seconds\\n'\n"
	"printf 'Station 02:00:00:00:00:a2 (on %s)\\n\\tsignal:  \\t-60 dBm\\n' \"$2\"\n"
	"printf '\\tauthorized:\\tno\\n\\tassociated:\\tyes\\n'\n"
	"printf 'Station 02:00:00:00:00:a3 (on %s)\\n\\tsignal:  \\t-61 dBm\\n' \"$2\"\n"
	"printf '\\tauthorized:\\tyes\\n\\tassociated:\\tyes\\n'\n";

static void put(const char *path, const char *txt, mode_t mode)
{
	FILE *fp = fopen(path, "w");

	assert(fp);
	fputs(txt, fp);
	assert(fclose(fp) == 0);
	assert(chmod(path, mode) == 0);
}

static size_t dump(const char *ifname, struct zmesh_sta_metric_ir *stas, size_t max)
{
	static const uint8_t bssid[6] = { 0x02, 0U, 0U, 0U, 0U, 0xB1 };
	char ifn[16];
	char *av[6] = { "iw", "dev", ifn, "station", "dump", NULL };

	(void)snprintf(ifn, sizeof(ifn), "%s", ifname);
	if (run_exec_capture(av, g_sta_dump_buf, sizeof(g_sta_dump_buf)) != 0)
		return 0U;
	return zwrt_parse_iw_station_dump(g_sta_dump_buf, ifn, bssid, 1U, stas, max);
}

static void check_dump(void)
{
	struct zmesh_sta_metric_ir s[4];

	memset(s, 0, sizeof(s));
	assert(dump("phy1-ap0", s, 4U) == 2U);	/* a2 is not authorized */
	assert(s[0].mac[5] == 0xA1U && s[1].mac[5] == 0xA3U);
	assert(s[0].bssid[5] == 0xB1U && s[0].band == 1U);
	assert(strcmp(s[0].ifname, "phy1-ap0") == 0);
	assert(s[0].rssi_dbm == -47 && s[1].rssi_dbm == -61);
	assert(s[0].tx_mbps == 1201U && s[0].rx_mbps == 864U && s[0].online_sec == 77U);
	assert(dump("phy1-ap0", s, 1U) == 1U);
	assert(dump("phy9-ap0", s, 4U) == 0U);
}

static void probe(const char *root, const char *radio0, const char *radio1,
		  const char *if0, const char *if1)
{
	struct zmesh_radio_ir r[ZMESH_MAX_RADIOS];
	char path[192], txt[512];
	size_t n = 0U;

	(void)snprintf(path, sizeof(path), "%s/etc/config/wireless", root);
	(void)snprintf(txt, sizeof(txt),
		       "config wifi-device 'radio0'\n\toption band '2g'\n%s"
		       "config wifi-device 'radio1'\n\toption band '5g'\n%s", radio0, radio1);
	put(path, txt, 0600);
	zmesh_zwrt_set_root_prefix(root);
	assert(zwrt_probe_radios(r, ZMESH_MAX_RADIOS, &n, NULL, 0U, NULL, 0U) == ZMESH_OK);
	assert(n == 2U);
	assert(strcmp(r[0].ifname, if0) == 0 && strcmp(r[1].ifname, if1) == 0);
	(void)unlink(path);
	zmesh_zwrt_set_root_prefix("");
}

/* The BSSID of a radio is the address of its AP, not the one of the wiphy */
static void probe_bssid(const char *root)
{
	static const char *const dirs[] = {
		"/sys", "/sys/class", "/sys/class/ieee80211", "/sys/class/ieee80211/phy0",
		"/sys/class/net", "/sys/class/net/br-lan", "/sys/class/net/phy0.1-ap0"
	};
	static const uint8_t wiphy[6] = { 0x02, 0U, 0U, 0U, 0x10, 0U };
	static const uint8_t ap[6] = { 0x02, 0U, 0U, 0U, 0x10, 0x0AU };
	struct zmesh_radio_ir r[ZMESH_MAX_RADIOS];
	char path[192];
	size_t i, n = 0U;

	for (i = 0U; i < sizeof(dirs) / sizeof(dirs[0]); ++i) {
		(void)snprintf(path, sizeof(path), "%s%s", root, dirs[i]);
		assert(mkdir(path, 0700) == 0);
	}
	(void)snprintf(path, sizeof(path), "%s/sys/class/ieee80211/phy0/macaddress", root);
	put(path, "02:00:00:00:10:00\n", 0600);
	(void)snprintf(path, sizeof(path), "%s/sys/class/net/br-lan/address", root);
	put(path, "02:00:00:00:20:00\n", 0600);
	(void)snprintf(path, sizeof(path), "%s/sys/class/net/phy0.1-ap0/address", root);
	put(path, "02:00:00:00:10:0a\n", 0600);
	(void)snprintf(path, sizeof(path), "%s/etc/config/wireless", root);
	put(path, "config wifi-device 'radio0'\n\toption band '2g'\n\toption radio '0'\n"
	    "config wifi-device 'radio1'\n\toption band '5g'\n\toption radio '1'\n", 0600);
	zmesh_zwrt_set_root_prefix(root);
	assert(zwrt_probe_radios(r, ZMESH_MAX_RADIOS, &n, NULL, 0U, NULL, 0U) == ZMESH_OK);
	assert(n == 2U);
	/* radio0 has no netdev (AP off): as before */
	assert(memcmp(r[0].bssid, wiphy, 6U) == 0 && memcmp(r[0].ruid, wiphy, 6U) == 0);
	assert(memcmp(r[1].bssid, ap, 6U) == 0 && memcmp(r[1].ruid, ap, 6U) != 0);
	zmesh_zwrt_set_root_prefix("");

	(void)unlink(path);
	(void)snprintf(path, sizeof(path), "%s/sys/class/ieee80211/phy0/macaddress", root);
	(void)unlink(path);
	(void)snprintf(path, sizeof(path), "%s/sys/class/net/br-lan/address", root);
	(void)unlink(path);
	(void)snprintf(path, sizeof(path), "%s/sys/class/net/phy0.1-ap0/address", root);
	(void)unlink(path);
	for (i = sizeof(dirs) / sizeof(dirs[0]); i > 0U; --i) {
		(void)snprintf(path, sizeof(path), "%s%s", root, dirs[i - 1U]);
		assert(rmdir(path) == 0);
	}
}

int main(void)
{
	char dir[64], p[128], env[4096];

	(void)snprintf(dir, sizeof(dir), "/tmp/zmesh-zwrt-stas.%d", (int)getpid());
	assert(mkdir(dir, 0700) == 0);
	(void)snprintf(p, sizeof(p), "%s/iw", dir);
	put(p, g_iw, 0700);
	(void)snprintf(env, sizeof(env), "%s:%s", dir, getenv("PATH") ? getenv("PATH") : "/bin");
	assert(setenv("PATH", env, 1) == 0 && setenv("ZT_IF", "phy1-ap0", 1) == 0);

	check_dump();
	printf("[PASS] iw station dump: clients, signal, rates\n");
	(void)unlink(p);

	(void)snprintf(p, sizeof(p), "%s/etc", dir);
	assert(mkdir(p, 0700) == 0);
	(void)snprintf(p, sizeof(p), "%s/etc/config", dir);
	assert(mkdir(p, 0700) == 0);
	probe(dir, "", "", "phy0-ap0", "phy1-ap0");
	probe(dir, "\toption radio '-1'\n", "\toption radio '-1'\n", "phy0-ap0", "phy1-ap0");
	probe(dir, "\toption radio '0'\n", "\toption radio '1'\n", "phy0.0-ap0", "phy0.1-ap0");
	printf("[PASS] AP netdev names: one wiphy per radio, one wiphy for all\n");
	probe_bssid(dir);
	printf("[PASS] BSSID of a radio: the address of its AP\n");
	(void)rmdir(p);
	(void)snprintf(p, sizeof(p), "%s/etc", dir);
	(void)rmdir(p);
	(void)rmdir(dir);
	printf("test_zwrt_stas: all passed\n");
	return 0;
}
