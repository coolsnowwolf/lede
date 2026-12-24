/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * backend_zwrt.c — Native ZWRT OpenWrt 25.12 (mac80211 / mt76 / UCI / ubus) backend.
 *
 * Strictly POSIX C11, -Wall -Wextra -Werror, -Wframe-larger-than=1536,
 * zero external libraries, zero floating-point math, zero shell injection.
 */
#define _GNU_SOURCE
#include "zmesh_backend_zwrt.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/ioctl.h>
#endif

#define ZWRT_MAX_IFACES 16U

struct zwrt_radio_cfg {
	char    uci_name[24];
	uint8_t band;        /* 0=2.4G, 1=5G, 2=6G */
	uint8_t channel;
	uint16_t bw_mhz;
	bool    disabled;
	bool    has_sub;     /* "option radio": one of several radios of one wiphy */
	uint8_t sub;
};

struct zwrt_iface_cfg {
	char uci_name[32];
	char device[24];
	char network[24];
	char mode[16];
	char ssid[36];
	char encryption[24];
	char key[68];
	char mobility_domain[8];
	char ft_psk_gen[4];
	char r0kh[64];
	bool ieee80211r;
	bool disabled;
};

static char     g_work_dir[96]    = "/tmp/zmesh-agent";
static char     g_root_prefix[96] = "";
static char     g_bridge[16]      = "br-lan";
static bool     g_dry_run         = false;
static uint16_t g_deadman_override = 0U;

/* Off-stack scratch buffers to stay far below -Wframe-larger-than=1536 */
static struct zwrt_radio_cfg g_radios[ZMESH_MAX_RADIOS];
static struct zwrt_iface_cfg g_ifaces[ZWRT_MAX_IFACES];
static char g_file_buf[16384];
static char g_out_buf[16384];
static char g_sta_dump_buf[65536]; /* iw prints up to 2 KB per station */
static struct zmesh_radio_ir g_sta_radios[ZMESH_MAX_RADIOS];

void zmesh_zwrt_set_work_dir(const char *work_dir)
{
	if (work_dir && work_dir[0])
		(void)snprintf(g_work_dir, sizeof(g_work_dir), "%.95s", work_dir);
}

void zmesh_zwrt_set_options(bool dry_run, uint16_t deadman_sec_override, const char *bridge)
{
	g_dry_run = dry_run;
	g_deadman_override = deadman_sec_override;
	if (bridge && bridge[0])
		(void)snprintf(g_bridge, sizeof(g_bridge), "%.15s", bridge);
}

void zmesh_zwrt_set_root_prefix(const char *root_prefix)
{
	if (root_prefix)
		(void)snprintf(g_root_prefix, sizeof(g_root_prefix), "%.95s", root_prefix);
	else
		g_root_prefix[0] = '\0';
}

static void build_path(char *dst, size_t cap, const char *rel)
{
	if (g_root_prefix[0])
		(void)snprintf(dst, cap, "%.95s%.127s", g_root_prefix, rel);
	else
		(void)snprintf(dst, cap, "%.220s", rel);
}

static bool read_small_file(const char *path, char *buf, size_t cap)
{
	FILE *fp;
	size_t n;

	if (!path || !buf || cap < 2U)
		return false;
	fp = fopen(path, "r");
	if (!fp)
		return false;
	n = fread(buf, 1U, cap - 1U, fp);
	fclose(fp);
	buf[n] = '\0';
	while (n > 0U && (buf[n - 1U] == '\n' || buf[n - 1U] == '\r' || buf[n - 1U] == ' '))
		buf[--n] = '\0';
	return n > 0U;
}

static bool copy_file_raw(const char *src, const char *dst)
{
	FILE *in, *out;
	size_t n;

	in = fopen(src, "rb");
	if (!in)
		return false;
	out = fopen(dst, "wb");
	if (!out) {
		fclose(in);
		return false;
	}
	while ((n = fread(g_file_buf, 1U, sizeof(g_file_buf), in)) > 0U) {
		if (fwrite(g_file_buf, 1U, n, out) != n) {
			fclose(in);
			fclose(out);
			return false;
		}
	}
	fclose(in);
	if (fclose(out) != 0)
		return false;
	return true;
}

static void strip_quotes(char *s)
{
	size_t len;

	if (!s)
		return;
	while (*s == ' ' || *s == '\t')
		memmove(s, s + 1, strlen(s));
	len = strlen(s);
	while (len > 0U && (s[len - 1U] == ' ' || s[len - 1U] == '\t' ||
			    s[len - 1U] == '\r' || s[len - 1U] == '\n'))
		s[--len] = '\0';
	if (len >= 2U && ((s[0] == '\'' && s[len - 1U] == '\'') ||
			  (s[0] == '"' && s[len - 1U] == '"'))) {
		s[len - 1U] = '\0';
		memmove(s, s + 1, len - 1U);
	}
}

static uint16_t htmode_to_bw(const char *ht)
{
	if (!ht || !ht[0])
		return 20U;
	if (strstr(ht, "320"))
		return 320U;
	if (strstr(ht, "160"))
		return 160U;
	if (strstr(ht, "80"))
		return 80U;
	if (strstr(ht, "40"))
		return 40U;
	return 20U;
}

static void parse_wireless_uci(size_t *n_radios, size_t *n_ifaces)
{
	char path[256];
	FILE *fp;
	char line[256];
	int cur_kind = 0; /* 1=wifi-device, 2=wifi-iface */
	size_t rc = 0U, ic = 0U;

	*n_radios = 0U;
	*n_ifaces = 0U;
	memset(g_radios, 0, sizeof(g_radios));
	memset(g_ifaces, 0, sizeof(g_ifaces));

	build_path(path, sizeof(path), "/etc/config/wireless");
	fp = fopen(path, "r");
	if (!fp)
		return;

	while (fgets(line, sizeof(line), fp)) {
		char *p = line;
		char tok1[32], tok2[32], rest[160];

		while (*p == ' ' || *p == '\t')
			p++;
		if (*p == '#' || *p == '\0' || *p == '\n')
			continue;

		tok1[0] = tok2[0] = rest[0] = '\0';
		if (sscanf(p, "%31s %31s %159[^\n]", tok1, tok2, rest) < 2)
			continue;
		strip_quotes(tok2);
		strip_quotes(rest);

		if (strcmp(tok1, "config") == 0) {
			if (strcmp(tok2, "wifi-device") == 0 && rc < ZMESH_MAX_RADIOS) {
				cur_kind = 1;
				rc++;
				(void)snprintf(g_radios[rc - 1U].uci_name,
					       sizeof(g_radios[rc - 1U].uci_name),
					       "%.23s", rest[0] ? rest : "radio0");
				g_radios[rc - 1U].bw_mhz = 20U;
			} else if (strcmp(tok2, "wifi-iface") == 0 && ic < ZWRT_MAX_IFACES) {
				cur_kind = 2;
				ic++;
				(void)snprintf(g_ifaces[ic - 1U].uci_name,
					       sizeof(g_ifaces[ic - 1U].uci_name),
					       "%.31s", rest);
			} else {
				cur_kind = 0;
			}
			continue;
		}
		if (strcmp(tok1, "list") == 0) {
			if (cur_kind == 2 && ic > 0U && strcmp(tok2, "r0kh") == 0) {
				(void)snprintf(g_ifaces[ic - 1U].r0kh,
					       sizeof(g_ifaces[ic - 1U].r0kh), "%.63s", rest);
			}
			continue;
		}
		if (strcmp(tok1, "option") != 0)
			continue;

		if (cur_kind == 1 && rc > 0U) {
			struct zwrt_radio_cfg *r = &g_radios[rc - 1U];
			if (strcmp(tok2, "band") == 0) {
				if (strcmp(rest, "5g") == 0)
					r->band = 1U;
				else if (strcmp(rest, "6g") == 0)
					r->band = 2U;
				else
					r->band = 0U;
			} else if (strcmp(tok2, "channel") == 0) {
				if (isdigit((unsigned char)rest[0]))
					r->channel = (uint8_t)atoi(rest);
			} else if (strcmp(tok2, "htmode") == 0) {
				r->bw_mhz = htmode_to_bw(rest);
			} else if (strcmp(tok2, "disabled") == 0) {
				r->disabled = (strcmp(rest, "1") == 0);
			} else if (strcmp(tok2, "radio") == 0) {
				/* "-1" is the whole wiphy, as without the option */
				r->has_sub = (rest[0] >= '0' && rest[0] <= '9' && rest[1] == '\0');
				r->sub = r->has_sub ? (uint8_t)(rest[0] - '0') : 0U;
			}
		} else if (cur_kind == 2 && ic > 0U) {
			struct zwrt_iface_cfg *vi = &g_ifaces[ic - 1U];
			if (strcmp(tok2, "device") == 0)
				(void)snprintf(vi->device, sizeof(vi->device), "%.23s", rest);
			else if (strcmp(tok2, "network") == 0)
				(void)snprintf(vi->network, sizeof(vi->network), "%.23s", rest);
			else if (strcmp(tok2, "mode") == 0)
				(void)snprintf(vi->mode, sizeof(vi->mode), "%.15s", rest);
			else if (strcmp(tok2, "ssid") == 0)
				(void)snprintf(vi->ssid, sizeof(vi->ssid), "%.35s", rest);
			else if (strcmp(tok2, "encryption") == 0)
				(void)snprintf(vi->encryption, sizeof(vi->encryption), "%.23s", rest);
			else if (strcmp(tok2, "key") == 0)
				(void)snprintf(vi->key, sizeof(vi->key), "%.67s", rest);
			else if (strcmp(tok2, "ieee80211r") == 0)
				vi->ieee80211r = (strcmp(rest, "1") == 0);
			else if (strcmp(tok2, "mobility_domain") == 0)
				(void)snprintf(vi->mobility_domain, sizeof(vi->mobility_domain), "%.7s", rest);
			else if (strcmp(tok2, "ft_psk_generate_local") == 0)
				(void)snprintf(vi->ft_psk_gen, sizeof(vi->ft_psk_gen), "%.3s", rest);
			else if (strcmp(tok2, "disabled") == 0)
				vi->disabled = (strcmp(rest, "1") == 0);
		}
	}
	fclose(fp);
	*n_radios = rc;
	*n_ifaces = ic;
}

static bool lookup_phy_mac(size_t idx, uint8_t mac_out[6])
{
	char path[256], mac_s[32];

	(void)snprintf(path, sizeof(path), "%.95s/sys/class/ieee80211/phy%zu/macaddress",
		       g_root_prefix, idx);
	if (read_small_file(path, mac_s, sizeof(mac_s)) &&
	    zmesh_parse_mac(mac_s, mac_out))
		return true;

	(void)snprintf(path, sizeof(path), "%.95s/sys/class/net/phy%zu-ap0/address",
		       g_root_prefix, idx);
	if (read_small_file(path, mac_s, sizeof(mac_s)) &&
	    zmesh_parse_mac(mac_s, mac_out))
		return true;

	(void)snprintf(path, sizeof(path), "%.95s/sys/class/net/%.15s/address",
		       g_root_prefix, g_bridge);
	if (read_small_file(path, mac_s, sizeof(mac_s)) &&
	    zmesh_parse_mac(mac_s, mac_out)) {
		mac_out[5] = (uint8_t)(mac_out[5] + (uint8_t)(idx + 1U));
		return true;
	}
	return false;
}

static zmesh_err_t zwrt_probe_radios(struct zmesh_radio_ir *radios, size_t max_radios,
				     size_t *count_out, char *vendor_out, size_t vendor_sz,
				     char *model_out, size_t model_sz)
{
	size_t n_rad = 0U, n_if = 0U, i, j, out_n = 0U;
	char path[256], model_buf[64];
	uint8_t ap_mac[6];

	if (!radios || !count_out || max_radios == 0U)
		return ZMESH_ERR_INVAL;

	parse_wireless_uci(&n_rad, &n_if);
	for (i = 0U; i < n_rad && out_n < max_radios; ++i) {
		struct zmesh_radio_ir *dst = &radios[out_n];
		memset(dst, 0, sizeof(*dst));
		dst->band = g_radios[i].band;
		dst->subband_mask = (dst->band == 0U) ? ZMESH_SUBBAND_2G :
				    (dst->band == 1U) ? (ZMESH_SUBBAND_5GL | ZMESH_SUBBAND_5GH) :
				    ZMESH_SUBBAND_6G;
		dst->channel = g_radios[i].channel ? g_radios[i].channel :
			       ((dst->band == 0U) ? 6U : 36U);
		dst->bw_mhz = g_radios[i].bw_mhz ? g_radios[i].bw_mhz : 20U;
		dst->max_nss = 2U;
		dst->txpower_dbm = 20;
		dst->dialect = ZMESH_DIALECT_NL80211;
		(void)snprintf(dst->phy_name, sizeof(dst->phy_name), "phy%zu", i);
		/* As mac80211.sh names them; MT7993: phy0.0-ap0, phy0.1-ap0 */
		if (g_radios[i].has_sub)
			(void)snprintf(dst->ifname, sizeof(dst->ifname), "phy0.%u-ap0",
				       (unsigned)g_radios[i].sub);
		else
			(void)snprintf(dst->ifname, sizeof(dst->ifname), "phy%zu-ap0", i);
		(void)snprintf(dst->ctrl_dir, sizeof(dst->ctrl_dir), "/var/run/hostapd");
		if (lookup_phy_mac(i, dst->ruid))
			memcpy(dst->bssid, dst->ruid, 6U);
		/*
		 * The AP's own address, the one its client reports carry: zmeshd drops
		 * a BSSID that no radio of the node has.
		 */
		(void)snprintf(path, sizeof(path), "%.95s/sys/class/net/%.15s/address",
			       g_root_prefix, dst->ifname);
		if (read_small_file(path, model_buf, sizeof(model_buf)) &&
		    zmesh_parse_mac(model_buf, ap_mac) && !zmesh_mac_is_zero(ap_mac))
			memcpy(dst->bssid, ap_mac, 6U);

		for (j = 0U; j < n_if; ++j) {
			if (strcmp(g_ifaces[j].device, g_radios[i].uci_name) == 0 &&
			    strcmp(g_ifaces[j].mode, "ap") == 0) {
				(void)snprintf(dst->ssid, sizeof(dst->ssid),
					       "%.32s", g_ifaces[j].ssid);
				break;
			}
		}
		out_n++;
	}
	*count_out = out_n;

	if (vendor_out && vendor_sz > 0U)
		(void)snprintf(vendor_out, vendor_sz, "ZWRT");
	if (model_out && model_sz > 0U) {
		build_path(path, sizeof(path), "/tmp/sysinfo/model");
		if (read_small_file(path, model_buf, sizeof(model_buf)))
			(void)snprintf(model_out, model_sz, "%.47s", model_buf);
		else
			(void)snprintf(model_out, model_sz, "ZWRT-Router");
	}
	return (out_n > 0U) ? ZMESH_OK : ZMESH_ERR_NOENT;
}

static zmesh_err_t zwrt_probe_radio(struct zmesh_radio_ir *out)
{
	size_t n = 0U;

	if (!out)
		return ZMESH_ERR_INVAL;
	return zwrt_probe_radios(out, 1U, &n, NULL, 0U, NULL, 0U);
}

static const char *akm_to_uci_enc(const struct zmesh_intent_ir *intent)
{
	if (!intent || !intent->passphrase[0] || intent->akm_mask == ZMESH_AKM_OPEN)
		return "none";
	if (intent->akm_mask == ZMESH_AKM_SAE)
		return "sae";
	if (intent->akm_mask == ZMESH_AKM_PSK2)
		return "psk2+ccmp";
	return "sae-mixed";
}

static bool radio_matches_band_mask(const char *dev_name, size_t n_rad, uint8_t band_mask)
{
	size_t i;

	if (band_mask == 0U)
		return true;
	for (i = 0U; i < n_rad; ++i) {
		if (strcmp(g_radios[i].uci_name, dev_name) == 0) {
			uint8_t bit = (uint8_t)(1U << g_radios[i].band);
			return (band_mask & bit) != 0U;
		}
	}
	return true;
}

static void spawn_exec_detached(char *const argv[])
{
	pid_t pid;

	if (g_dry_run || g_root_prefix[0] != '\0')
		return;
	pid = fork();
	if (pid < 0)
		return;
	if (pid == 0) {
		pid_t grand;
		int fd;

		(void)setsid();
		grand = fork();
		if (grand < 0)
			_exit(127);
		if (grand > 0)
			_exit(0);

		fd = open("/dev/null", O_RDWR);
		if (fd >= 0) {
			(void)dup2(fd, STDIN_FILENO);
			(void)dup2(fd, STDOUT_FILENO);
			(void)dup2(fd, STDERR_FILENO);
			if (fd > 2)
				close(fd);
		}
		execvp(argv[0], argv);
		_exit(127);
	}
	{
		int st = 0;
		while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
			;
	}
}

static int run_exec_sync(char *const argv[])
{
	pid_t pid;
	int st = 0;

	if (g_dry_run || g_root_prefix[0] != '\0')
		return 0;
	pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		int fd = open("/dev/null", O_RDWR);
		if (fd >= 0) {
			(void)dup2(fd, STDIN_FILENO);
			(void)dup2(fd, STDOUT_FILENO);
			(void)dup2(fd, STDERR_FILENO);
			if (fd > 2)
				close(fd);
		}
		execvp(argv[0], argv);
		_exit(127);
	}
	{
		pid_t wr;
		do {
			wr = waitpid(pid, &st, 0);
		} while (wr < 0 && errno == EINTR);
		if (wr < 0)
			return -1;
	}
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int run_exec_capture(char *const argv[], char *out, size_t out_cap)
{
	int pfd[2];
	pid_t pid;
	size_t used = 0U;
	int st = 0;

	if (!out || out_cap == 0U)
		return -1;
	out[0] = '\0';
	if (g_dry_run || g_root_prefix[0] != '\0')
		return 0;
	if (pipe(pfd) < 0)
		return -1;
	pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		return -1;
	}
	if (pid == 0) {
		int fd = open("/dev/null", O_RDWR);
		close(pfd[0]);
		(void)dup2(pfd[1], STDOUT_FILENO);
		if (fd >= 0) {
			(void)dup2(fd, STDIN_FILENO);
			(void)dup2(fd, STDERR_FILENO);
			if (fd > 2)
				close(fd);
		}
		if (pfd[1] > 2)
			close(pfd[1]);
		execvp(argv[0], argv);
		_exit(127);
	}
	close(pfd[1]);
	while (used + 1U < out_cap) {
		ssize_t nr = read(pfd[0], out + used, out_cap - 1U - used);
		if (nr > 0) {
			used += (size_t)nr;
		} else if (nr < 0 && errno == EINTR) {
			continue;
		} else {
			break;
		}
	}
	out[used] = '\0';
	close(pfd[0]);
	{
		pid_t wr;
		do {
			wr = waitpid(pid, &st, 0);
		} while (wr < 0 && errno == EINTR);
		if (wr < 0)
			return -1;
	}
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static uint8_t zwrt_dbm_to_rcpi(int8_t dbm)
{
	int v = ((int)dbm + 110) * 2;
	if (v < 0)
		return 0U;
	if (v > 220)
		return 220U;
	return (uint8_t)v;
}

static size_t zwrt_parse_iw_station_dump(char *buf,
					 const char *ifname,
					 const uint8_t bssid[6],
					 uint8_t band,
					 struct zmesh_sta_metric_ir *out,
					 size_t max_out)
{
	char *line, *savep = NULL;
	struct zmesh_sta_metric_ir cur;
	bool have_cur = false, auth_ok = true, assoc_ok = true, have_avg = false;
	size_t count = 0U;

	memset(&cur, 0, sizeof(cur));
	for (line = strtok_r(buf, "\n", &savep); line; line = strtok_r(NULL, "\n", &savep)) {
		char *p = line;
		while (*p == ' ' || *p == '\t')
			p++;
		if (strncmp(p, "Station ", 8U) == 0) {
			char mac_s[18];

			if (have_cur && auth_ok && assoc_ok && count < max_out)
				out[count++] = cur;
			have_cur = false;
			auth_ok = true;
			assoc_ok = true;
			have_avg = false;
			memset(&cur, 0, sizeof(cur));
			/* "Station aa:bb:cc:dd:ee:ff (on phy0-ap0)" */
			(void)snprintf(mac_s, sizeof(mac_s), "%.17s", p + 8U);
			if (zmesh_parse_mac(mac_s, cur.mac)) {
				memcpy(cur.bssid, bssid, 6U);
				(void)snprintf(cur.ifname, sizeof(cur.ifname), "%.15s", ifname);
				cur.band = band;
				have_cur = true;
			}
			continue;
		}
		if (!have_cur)
			continue;
		if (strncmp(p, "authorized:", 11U) == 0) {
			auth_ok = (strstr(p + 11U, "yes") != NULL);
		} else if (strncmp(p, "associated:", 11U) == 0) {
			assoc_ok = (strstr(p + 11U, "yes") != NULL);
		} else if (strncmp(p, "signal avg:", 11U) == 0) {
			int sig = atoi(p + 11U);
			if (sig < 0 && sig >= -120) {
				cur.rssi_dbm = (int8_t)sig;
				cur.rcpi = zwrt_dbm_to_rcpi(cur.rssi_dbm);
				have_avg = true;
			}
		} else if (strncmp(p, "signal:", 7U) == 0 && !have_avg) {
			int sig = atoi(p + 7U);
			if (sig < 0 && sig >= -120) {
				cur.rssi_dbm = (int8_t)sig;
				cur.rcpi = zwrt_dbm_to_rcpi(cur.rssi_dbm);
			}
		} else if (strncmp(p, "tx bitrate:", 11U) == 0) {
			long v = strtol(p + 11U, NULL, 10);
			if (v > 0L && v <= 65535L)
				cur.tx_mbps = (uint16_t)v;
		} else if (strncmp(p, "rx bitrate:", 11U) == 0) {
			long v = strtol(p + 11U, NULL, 10);
			if (v > 0L && v <= 65535L)
				cur.rx_mbps = (uint16_t)v;
		} else if (strncmp(p, "connected time:", 15U) == 0) {
			long v = strtol(p + 15U, NULL, 10);
			if (v > 0L)
				cur.online_sec = (uint32_t)v;
		}
	}
	if (have_cur && auth_ok && assoc_ok && count < max_out)
		out[count++] = cur;
	return count;
}

static __attribute__((noinline)) zmesh_err_t
zwrt_collect_stas(struct zmesh_sta_metric_ir *stas,
		  size_t max_stas,
		  size_t *count_out)
{
	size_t rcnt = 0U, total = 0U, i;

	if (count_out)
		*count_out = 0U;
	if (!stas || max_stas == 0U)
		return ZMESH_ERR_INVAL;
	if (zwrt_probe_radios(g_sta_radios, ZMESH_MAX_RADIOS, &rcnt,
			      NULL, 0U, NULL, 0U) != ZMESH_OK)
		return ZMESH_OK;

	for (i = 0U; i < rcnt && total < max_stas; ++i) {
		const struct zmesh_radio_ir *r = &g_sta_radios[i];
		uint8_t bssid[6];
		char path[160], mac_s[32], if_copy[16];
		char *av[6];

		if (!r->ifname[0])
			continue;
		(void)snprintf(if_copy, sizeof(if_copy), "%.15s", r->ifname);
		memcpy(bssid, r->bssid, 6U);
		(void)snprintf(path, sizeof(path), "%.95s/sys/class/net/%.15s/address",
			       g_root_prefix, if_copy);
		if (read_small_file(path, mac_s, sizeof(mac_s)))
			(void)zmesh_parse_mac(mac_s, bssid);

		av[0] = "iw";
		av[1] = "dev";
		av[2] = if_copy;
		av[3] = "station";
		av[4] = "dump";
		av[5] = NULL;
		if (run_exec_capture(av, g_sta_dump_buf, sizeof(g_sta_dump_buf)) == 0 &&
		    g_sta_dump_buf[0] != '\0') {
			total += zwrt_parse_iw_station_dump(g_sta_dump_buf, if_copy,
							    bssid, r->band,
							    stas + total,
							    max_stas - total);
		}
	}
	if (count_out)
		*count_out = total;
	return ZMESH_OK;
}

static bool is_safe_uci_val(const char *s)
{
	if (!s)
		return false;
	for (; *s; ++s) {
		unsigned char c = (unsigned char)*s;
		if (c < 0x20U || c == 0x7FU || c == '\'')
			return false;
	}
	return true;
}

static void uci_set_kv(const char *key, const char *val)
{
	char expr[160];
	char *argv[4];

	if (!is_safe_uci_val(val))
		return;
	(void)snprintf(expr, sizeof(expr), "%.63s=%.90s", key, val);
	argv[0] = "uci";
	argv[1] = "set";
	argv[2] = expr;
	argv[3] = NULL;
	(void)run_exec_sync(argv);
}

static void uci_del_k(const char *key)
{
	char *av[5] = { "uci", "-q", "delete", (char *)key, NULL };
	(void)run_exec_sync(av);
}

static void uci_add_list_kv(const char *key, const char *val)
{
	char expr[160];
	char *argv[4];

	if (!is_safe_uci_val(val))
		return;
	(void)snprintf(expr, sizeof(expr), "%.63s=%.90s", key, val);
	argv[0] = "uci";
	argv[1] = "add_list";
	argv[2] = expr;
	argv[3] = NULL;
	(void)run_exec_sync(argv);
}

static size_t emit_sandbox_roam_opts(char *buf, size_t cap, size_t off,
				     const struct zmesh_intent_ir *intent,
				     const char *enc)
{
	uint16_t mdid = intent->mdid ? intent->mdid : 0x5A4DU;
	bool can_ft = intent->roam_11r && strcmp(enc, "none") != 0 &&
		      strlen(intent->passphrase) >= 8U;
	bool is_sae = (strcmp(enc, "sae") == 0 || strcmp(enc, "sae-mixed") == 0);

	off += (size_t)snprintf(buf + off, cap - off,
				"\toption ieee80211k '%u'\n\toption bss_transition '%u'\n",
				intent->roam_11k ? 1U : 0U,
				intent->roam_11v ? 1U : 0U);
	if (can_ft) {
		off += (size_t)snprintf(buf + off, cap - off,
					"\toption ieee80211r '1'\n"
					"\toption mobility_domain '%04x'\n"
					"\toption ft_over_ds '0'\n",
					(unsigned)mdid);
		if (is_sae) {
			char kh[33];
			if (zmesh_derive_ft_kh_key(intent->passphrase, mdid,
						   intent->ssid, kh)) {
				off += (size_t)snprintf(buf + off, cap - off,
							"\toption ft_psk_generate_local '0'\n"
							"\tlist r0kh 'ff:ff:ff:ff:ff:ff,*,%s'\n"
							"\tlist r1kh '00:00:00:00:00:00,00:00:00:00:00:00,%s'\n",
							kh, kh);
			}
		} else {
			off += (size_t)snprintf(buf + off, cap - off,
						"\toption ft_psk_generate_local '1'\n");
		}
	} else {
		off += (size_t)snprintf(buf + off, cap - off,
					"\toption ieee80211r '0'\n");
	}
	return off;
}

static __attribute__((noinline)) bool rewrite_sandbox_wireless(
	const struct zmesh_intent_ir *intent,
	size_t n_rad, const char *enc)
{
	char path[256];
	FILE *fp;
	char line[256];
	size_t out_off = 0U;
	bool in_target_iface = false;
	bool wrote_ssid = false, wrote_enc = false, wrote_key = false;
	char cur_sec[32] = "";
	size_t i;

	build_path(path, sizeof(path), "/etc/config/wireless");
	fp = fopen(path, "r");
	if (!fp)
		return false;

	g_out_buf[0] = '\0';
	while (fgets(line, sizeof(line), fp)) {
		char *p = line;
		char tok1[32], tok2[32], rest[160];

		while (*p == ' ' || *p == '\t')
			p++;
		tok1[0] = tok2[0] = rest[0] = '\0';
		if (sscanf(p, "%31s %31s %159[^\n]", tok1, tok2, rest) >= 2 &&
		    strcmp(tok1, "config") == 0) {
			if (in_target_iface) {
				if (!wrote_ssid)
					out_off += (size_t)snprintf(g_out_buf + out_off,
								    sizeof(g_out_buf) - out_off,
								    "\toption ssid '%s'\n",
								    intent->ssid);
				if (!wrote_enc)
					out_off += (size_t)snprintf(g_out_buf + out_off,
								    sizeof(g_out_buf) - out_off,
								    "\toption encryption '%s'\n",
								    enc);
				if (!wrote_key && strcmp(enc, "none") != 0 && intent->passphrase[0])
					out_off += (size_t)snprintf(g_out_buf + out_off,
								    sizeof(g_out_buf) - out_off,
								    "\toption key '%s'\n",
								    intent->passphrase);
				out_off = emit_sandbox_roam_opts(g_out_buf, sizeof(g_out_buf),
								 out_off, intent, enc);
			}
			in_target_iface = false;
			wrote_ssid = wrote_enc = wrote_key = false;
			cur_sec[0] = '\0';
			strip_quotes(tok2);
			strip_quotes(rest);
			if (strcmp(tok2, "wifi-iface") == 0) {
				(void)snprintf(cur_sec, sizeof(cur_sec), "%.31s", rest);
				for (i = 0U; i < ZWRT_MAX_IFACES; ++i) {
					if (!g_ifaces[i].uci_name[0])
						continue;
					if (strcmp(g_ifaces[i].uci_name, cur_sec) == 0 &&
					    strcmp(g_ifaces[i].mode, "ap") == 0 &&
					    (g_ifaces[i].network[0] == '\0' ||
					     strcmp(g_ifaces[i].network, "lan") == 0) &&
					    radio_matches_band_mask(g_ifaces[i].device, n_rad,
								    intent->band_mask)) {
						in_target_iface = true;
						break;
					}
				}
			}
			out_off += (size_t)snprintf(g_out_buf + out_off,
						    sizeof(g_out_buf) - out_off, "%s", line);
			continue;
		}
		if (in_target_iface && (strcmp(tok1, "option") == 0 || strcmp(tok1, "list") == 0)) {
			strip_quotes(tok2);
			if (strcmp(tok2, "ieee80211k") == 0 ||
			    strcmp(tok2, "bss_transition") == 0 ||
			    strcmp(tok2, "ieee80211r") == 0 ||
			    strcmp(tok2, "mobility_domain") == 0 ||
			    strcmp(tok2, "ft_over_ds") == 0 ||
			    strcmp(tok2, "ft_psk_generate_local") == 0 ||
			    strcmp(tok2, "r0kh") == 0 ||
			    strcmp(tok2, "r1kh") == 0) {
				continue;
			}
		}
		if (in_target_iface && strcmp(tok1, "option") == 0) {
			strip_quotes(tok2);
			if (strcmp(tok2, "ssid") == 0) {
				out_off += (size_t)snprintf(g_out_buf + out_off,
							    sizeof(g_out_buf) - out_off,
							    "\toption ssid '%s'\n", intent->ssid);
				wrote_ssid = true;
				continue;
			}
			if (strcmp(tok2, "encryption") == 0) {
				out_off += (size_t)snprintf(g_out_buf + out_off,
							    sizeof(g_out_buf) - out_off,
							    "\toption encryption '%s'\n", enc);
				wrote_enc = true;
				continue;
			}
			if (strcmp(tok2, "key") == 0) {
				if (strcmp(enc, "none") != 0 && intent->passphrase[0])
					out_off += (size_t)snprintf(g_out_buf + out_off,
								    sizeof(g_out_buf) - out_off,
								    "\toption key '%s'\n",
								    intent->passphrase);
				wrote_key = true;
				continue;
			}
			if (strcmp(tok2, "disabled") == 0) {
				out_off += (size_t)snprintf(g_out_buf + out_off,
							    sizeof(g_out_buf) - out_off,
							    "\toption disabled '0'\n");
				continue;
			}
		}
		if (out_off + strlen(line) + 1U < sizeof(g_out_buf))
			out_off += (size_t)snprintf(g_out_buf + out_off,
						    sizeof(g_out_buf) - out_off, "%s", line);
	}
	if (in_target_iface) {
		if (!wrote_ssid)
			out_off += (size_t)snprintf(g_out_buf + out_off,
						    sizeof(g_out_buf) - out_off,
						    "\toption ssid '%s'\n", intent->ssid);
		if (!wrote_enc)
			out_off += (size_t)snprintf(g_out_buf + out_off,
						    sizeof(g_out_buf) - out_off,
						    "\toption encryption '%s'\n", enc);
		if (!wrote_key && strcmp(enc, "none") != 0 && intent->passphrase[0])
			out_off += (size_t)snprintf(g_out_buf + out_off,
						    sizeof(g_out_buf) - out_off,
						    "\toption key '%s'\n", intent->passphrase);
		out_off = emit_sandbox_roam_opts(g_out_buf, sizeof(g_out_buf),
						 out_off, intent, enc);
	}
	fclose(fp);

	fp = fopen(path, "wb");
	if (!fp)
		return false;
	(void)fwrite(g_out_buf, 1U, out_off, fp);
	return fclose(fp) == 0;
}

static __attribute__((noinline)) void spawn_2pc_deadman(uint32_t tx_id, uint16_t timeout_sec)
{
	char pend_path[160], bak_path[160], dst_path[256];
	pid_t pid;

	if (g_dry_run || timeout_sec == 0U)
		return;
	(void)snprintf(pend_path, sizeof(pend_path), "%.95s/zwrt-tx-pending.%u",
		       g_work_dir, (unsigned)tx_id);
	(void)snprintf(bak_path, sizeof(bak_path), "%.95s/zwrt-wireless.bak.%u",
		       g_work_dir, (unsigned)tx_id);
	build_path(dst_path, sizeof(dst_path), "/etc/config/wireless");

	pid = fork();
	if (pid < 0)
		return;
	if (pid == 0) {
		int devnull;
		pid_t grand;

		(void)setsid();
		grand = fork();
		if (grand < 0)
			_exit(127);
		if (grand > 0)
			_exit(0);

		/* FG-ZRM-47: Close inherited stdio pipes so 45s timer never hangs parent pipes */
		devnull = open("/dev/null", O_RDWR);
		if (devnull >= 0) {
			(void)dup2(devnull, STDIN_FILENO);
			(void)dup2(devnull, STDOUT_FILENO);
			(void)dup2(devnull, STDERR_FILENO);
			if (devnull > 2)
				(void)close(devnull);
		}
		(void)sleep(timeout_sec);
		if (access(pend_path, F_OK) == 0) {
			(void)copy_file_raw(bak_path, dst_path);
			(void)unlink(pend_path);
			(void)unlink(bak_path);
			if (g_root_prefix[0] == '\0') {
				char *av[3] = { "/sbin/wifi", "reload", NULL };
				execv(av[0], av);
			}
		}
		_exit(0);
	}
	{
		int status = 0;
		while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
			;
	}
}

static zmesh_err_t zwrt_apply_intent(const struct zmesh_intent_ir *intent,
				     char *log_buf, size_t log_sz)
{
	size_t n_rad = 0U, n_if = 0U, i, matched = 0U, changed = 0U;
	const char *enc;
	char src_path[256], bak_path[160], pend_path[160];
	uint16_t dm_sec;

	if (!intent || !intent->ssid[0])
		return ZMESH_ERR_INVAL;
	if (!is_safe_uci_val(intent->ssid) || !is_safe_uci_val(intent->passphrase))
		return ZMESH_ERR_INVAL;

	parse_wireless_uci(&n_rad, &n_if);
	enc = akm_to_uci_enc(intent);

	{
		uint16_t want_mdid = intent->mdid ? intent->mdid : 0x5A4DU;
		char want_md_s[8], want_r0[64] = "";
		bool want_ft = intent->roam_11r && strcmp(enc, "none") != 0 &&
			       strlen(intent->passphrase) >= 8U;
		bool want_sae = (strcmp(enc, "sae") == 0 || strcmp(enc, "sae-mixed") == 0);
		(void)snprintf(want_md_s, sizeof(want_md_s), "%04x", (unsigned)want_mdid);
		if (want_ft && want_sae) {
			char kh[33];
			if (zmesh_derive_ft_kh_key(intent->passphrase, want_mdid, intent->ssid, kh))
				(void)snprintf(want_r0, sizeof(want_r0), "ff:ff:ff:ff:ff:ff,*,%s", kh);
		}
		for (i = 0U; i < n_if; ++i) {
			const struct zwrt_iface_cfg *vi = &g_ifaces[i];
			if (!vi->uci_name[0] || strcmp(vi->mode, "ap") != 0)
				continue;
			if (vi->network[0] && strcmp(vi->network, "lan") != 0)
				continue;
			if (!radio_matches_band_mask(vi->device, n_rad, intent->band_mask))
				continue;
			matched++;
			if (strcmp(vi->ssid, intent->ssid) != 0 ||
			    strcmp(vi->encryption, enc) != 0 ||
			    (strcmp(enc, "none") != 0 && strcmp(vi->key, intent->passphrase) != 0) ||
			    vi->ieee80211r != want_ft ||
			    (want_ft && strcasecmp(vi->mobility_domain, want_md_s) != 0) ||
			    (want_ft && want_sae && (strcmp(vi->ft_psk_gen, "0") != 0 || strcmp(vi->r0kh, want_r0) != 0)) ||
			    (!want_ft && (vi->r0kh[0] != '\0' || vi->mobility_domain[0] != '\0')) ||
			    vi->disabled) {
				changed++;
			}
		}
	}

	if (matched == 0U) {
		if (log_buf && log_sz > 0U)
			(void)snprintf(log_buf, log_sz, "zwrt: no matching ap wifi-iface");
		return ZMESH_ERR_NOENT;
	}
	if (changed == 0U) {
		if (log_buf && log_sz > 0U)
			(void)snprintf(log_buf, log_sz,
				       "zwrt: idempotent skip (ssid=%s enc=%s matched=%zu)",
				       intent->ssid, enc, matched);
		return ZMESH_OK;
	}

	(void)mkdir(g_work_dir, 0755);
	build_path(src_path, sizeof(src_path), "/etc/config/wireless");
	(void)snprintf(bak_path, sizeof(bak_path), "%.95s/zwrt-wireless.bak.%u",
		       g_work_dir, (unsigned)intent->tx_id);
	(void)snprintf(pend_path, sizeof(pend_path), "%.95s/zwrt-tx-pending.%u",
		       g_work_dir, (unsigned)intent->tx_id);

	if (!g_dry_run) {
		FILE *pf;
		(void)copy_file_raw(src_path, bak_path);
		pf = fopen(pend_path, "wb");
		if (pf) {
			fprintf(pf, "tx=%u\n", (unsigned)intent->tx_id);
			fclose(pf);
		}
	}

	if (g_root_prefix[0] != '\0') {
		if (!rewrite_sandbox_wireless(intent, n_rad, enc))
			return ZMESH_ERR_IO;
	} else if (!g_dry_run) {
		uint16_t mdid = intent->mdid ? intent->mdid : 0x5A4DU;
		bool can_ft = intent->roam_11r && strcmp(enc, "none") != 0 &&
			      strlen(intent->passphrase) >= 8U;
		bool is_sae = (strcmp(enc, "sae") == 0 || strcmp(enc, "sae-mixed") == 0);
		char md_s[8], kh[33] = "";
		(void)snprintf(md_s, sizeof(md_s), "%04x", (unsigned)mdid);
		if (can_ft && is_sae)
			(void)zmesh_derive_ft_kh_key(intent->passphrase, mdid, intent->ssid, kh);

		for (i = 0U; i < n_if; ++i) {
			const struct zwrt_iface_cfg *vi = &g_ifaces[i];
			char key_buf[80];
			if (!vi->uci_name[0] || strcmp(vi->mode, "ap") != 0)
				continue;
			if (vi->network[0] && strcmp(vi->network, "lan") != 0)
				continue;
			if (!radio_matches_band_mask(vi->device, n_rad, intent->band_mask))
				continue;

			(void)snprintf(key_buf, sizeof(key_buf), "wireless.%.31s.ssid", vi->uci_name);
			uci_set_kv(key_buf, intent->ssid);
			(void)snprintf(key_buf, sizeof(key_buf), "wireless.%.31s.encryption", vi->uci_name);
			uci_set_kv(key_buf, enc);
			(void)snprintf(key_buf, sizeof(key_buf), "wireless.%.31s.key", vi->uci_name);
			if (strcmp(enc, "none") != 0 && intent->passphrase[0])
				uci_set_kv(key_buf, intent->passphrase);
			else
				uci_del_k(key_buf);
			(void)snprintf(key_buf, sizeof(key_buf), "wireless.%.31s.disabled", vi->uci_name);
			uci_set_kv(key_buf, "0");
			(void)snprintf(key_buf, sizeof(key_buf), "wireless.%.31s.ieee80211k", vi->uci_name);
			uci_set_kv(key_buf, intent->roam_11k ? "1" : "0");
			(void)snprintf(key_buf, sizeof(key_buf), "wireless.%.31s.bss_transition", vi->uci_name);
			uci_set_kv(key_buf, intent->roam_11v ? "1" : "0");

			(void)snprintf(key_buf, sizeof(key_buf), "wireless.%.31s.r0kh", vi->uci_name);
			uci_del_k(key_buf);
			(void)snprintf(key_buf, sizeof(key_buf), "wireless.%.31s.r1kh", vi->uci_name);
			uci_del_k(key_buf);

			if (can_ft) {
				(void)snprintf(key_buf, sizeof(key_buf), "wireless.%.31s.ieee80211r", vi->uci_name);
				uci_set_kv(key_buf, "1");
				(void)snprintf(key_buf, sizeof(key_buf), "wireless.%.31s.mobility_domain", vi->uci_name);
				uci_set_kv(key_buf, md_s);
				(void)snprintf(key_buf, sizeof(key_buf), "wireless.%.31s.ft_over_ds", vi->uci_name);
				uci_set_kv(key_buf, "0");
				(void)snprintf(key_buf, sizeof(key_buf), "wireless.%.31s.ft_psk_generate_local", vi->uci_name);
				uci_set_kv(key_buf, is_sae ? "0" : "1");
				if (is_sae && kh[0]) {
					char kh_val[80];
					(void)snprintf(key_buf, sizeof(key_buf), "wireless.%.31s.r0kh", vi->uci_name);
					(void)snprintf(kh_val, sizeof(kh_val), "ff:ff:ff:ff:ff:ff,*,%s", kh);
					uci_add_list_kv(key_buf, kh_val);
					(void)snprintf(key_buf, sizeof(key_buf), "wireless.%.31s.r1kh", vi->uci_name);
					(void)snprintf(kh_val, sizeof(kh_val), "00:00:00:00:00:00,00:00:00:00:00:00,%s", kh);
					uci_add_list_kv(key_buf, kh_val);
				}
			} else {
				/* FG-ZRM-32: Explicitly set ieee80211r='0' and purge all 11r keys when disabled */
				(void)snprintf(key_buf, sizeof(key_buf), "wireless.%.31s.ieee80211r", vi->uci_name);
				uci_set_kv(key_buf, "0");
				(void)snprintf(key_buf, sizeof(key_buf), "wireless.%.31s.mobility_domain", vi->uci_name);
				uci_del_k(key_buf);
				(void)snprintf(key_buf, sizeof(key_buf), "wireless.%.31s.ft_over_ds", vi->uci_name);
				uci_del_k(key_buf);
				(void)snprintf(key_buf, sizeof(key_buf), "wireless.%.31s.ft_psk_generate_local", vi->uci_name);
				uci_del_k(key_buf);
			}
		}
		{
			char *av_commit[4] = { "uci", "commit", "wireless", NULL };
			char *av_reload[3] = { "/sbin/wifi", "reload", NULL };
			(void)run_exec_sync(av_commit);
			spawn_exec_detached(av_reload);
		}
	}

	dm_sec = g_deadman_override ? g_deadman_override : 45U;
	spawn_2pc_deadman(intent->tx_id, dm_sec);

	if (log_buf && log_sz > 0U) {
		(void)snprintf(log_buf, log_sz,
			       "zwrt: applied ssid=%s enc=%s band_mask=0x%x changed=%zu/%zu%s",
			       intent->ssid, enc, (unsigned)intent->band_mask,
			       changed, matched, g_dry_run ? " (dry-run)" : "");
	}
	return ZMESH_OK;
}

static zmesh_err_t zwrt_confirm_2pc(uint32_t tx_id, char *log_buf, size_t log_sz)
{
	char pend_path[160], bak_path[160];

	(void)snprintf(pend_path, sizeof(pend_path), "%.95s/zwrt-tx-pending.%u",
		       g_work_dir, (unsigned)tx_id);
	(void)snprintf(bak_path, sizeof(bak_path), "%.95s/zwrt-wireless.bak.%u",
		       g_work_dir, (unsigned)tx_id);
	(void)unlink(pend_path);
	(void)unlink(bak_path);
	if (log_buf && log_sz > 0U)
		(void)snprintf(log_buf, log_sz, "zwrt: 2pc confirmed tx=%u", (unsigned)tx_id);
	return ZMESH_OK;
}

static zmesh_err_t zwrt_rollback(uint32_t tx_id, char *log_buf, size_t log_sz)
{
	char pend_path[160], bak_path[160], dst_path[256];

	(void)snprintf(pend_path, sizeof(pend_path), "%.95s/zwrt-tx-pending.%u",
		       g_work_dir, (unsigned)tx_id);
	(void)snprintf(bak_path, sizeof(bak_path), "%.95s/zwrt-wireless.bak.%u",
		       g_work_dir, (unsigned)tx_id);
	build_path(dst_path, sizeof(dst_path), "/etc/config/wireless");

	if (!copy_file_raw(bak_path, dst_path))
		return ZMESH_ERR_NOENT;
	(void)unlink(pend_path);
	(void)unlink(bak_path);
	{
		char *av_reload[3] = { "/sbin/wifi", "reload", NULL };
		spawn_exec_detached(av_reload);
	}
	if (log_buf && log_sz > 0U)
		(void)snprintf(log_buf, log_sz, "zwrt: rolled back tx=%u", (unsigned)tx_id);
	return ZMESH_OK;
}

static zmesh_err_t zwrt_send_btm(const struct zmesh_roam_req_ir *req,
				 char *log_buf, size_t log_sz)
{
	char obj[48], payload[384], nbrs[160], sta_s[18], dst_s[18];
	char *av[6];
	bool is_soft;
	unsigned tmr;
	size_t npos = 0U;
	uint8_t ci, added = 0U;

	if (!req)
		return ZMESH_ERR_INVAL;
	is_soft = ((req->steer_flags & ZMESH_STEER_F_SOFT) != 0U) &&
		  ((req->steer_flags & ZMESH_STEER_F_HARD) == 0U);
	tmr = is_soft ? 0U : (unsigned)(req->disassoc_timer ? req->disassoc_timer : 100U);
	zmesh_format_mac(req->sta_mac, sta_s);
	zmesh_format_mac(req->dst_bssid, dst_s);
	(void)snprintf(obj, sizeof(obj), "hostapd.%.15s",
		       req->ifname[0] ? req->ifname : "phy0-ap0");

	nbrs[0] = '\0';
	for (ci = 0U; ci < req->cand_count && ci < ZMESH_MAX_BTM_CANDS; ++ci) {
		if (strlen(req->cand_nr_hex[ci]) >= 26U) {
			int w = snprintf(nbrs + npos, sizeof(nbrs) - npos,
					 "%s\"%.32s\"", added ? "," : "",
					 req->cand_nr_hex[ci]);
			if (w > 0 && npos + (size_t)w < sizeof(nbrs)) {
				npos += (size_t)w;
				added++;
			}
		}
	}
	if (added == 0U && zmesh_is_verified_unicast_bssid(req->dst_bssid)) {
		char one_hex[34];
		uint8_t ch = req->dst_channel ? req->dst_channel : 36U;
		(void)zmesh_build_11k_nr_body(req->dst_bssid, (ch <= 14U) ? 0U : 1U,
					      ch, 80U, true, false, true, 0xFFU,
					      NULL, 0U, one_hex, sizeof(one_hex));
		if (one_hex[0]) {
			(void)snprintf(nbrs, sizeof(nbrs), "\"%s\"", one_hex);
			added = 1U;
		}
	}

	if (added > 0U) {
		(void)snprintf(payload, sizeof(payload),
			       "{\"addr\":\"%s\",\"neighbors\":[%s],"
			       "\"disassociation_imminent\":%s,"
			       "\"disassociation_timer\":%u,\"abridged\":true}",
			       sta_s, nbrs, is_soft ? "false" : "true", tmr);
	} else {
		(void)snprintf(payload, sizeof(payload),
			       "{\"addr\":\"%s\",\"disassociation_imminent\":%s,"
			       "\"disassociation_timer\":%u,\"abridged\":true}",
			       sta_s, is_soft ? "false" : "true", tmr);
	}
	av[0] = "ubus";
	av[1] = "call";
	av[2] = obj;
	av[3] = "bss_transition_request";
	av[4] = payload;
	av[5] = NULL;
	(void)run_exec_sync(av);
	if (log_buf && log_sz > 0U)
		(void)snprintf(log_buf, log_sz, "zwrt: %s-btm %s -> %s ch=%u cands=%u",
			       is_soft ? "soft" : "hard", sta_s, dst_s,
			       (unsigned)req->dst_channel, (unsigned)added);
	return ZMESH_OK;
}

static void zwrt_flush_one_if(const char *ifn, const char *sta_s)
{
	char obj[48], payload[96], if_copy[16];
	char *av[8];

	if (!ifn || !ifn[0] || !sta_s)
		return;
	(void)snprintf(if_copy, sizeof(if_copy), "%.15s", ifn);
	(void)snprintf(obj, sizeof(obj), "hostapd.%s", if_copy);
	(void)snprintf(payload, sizeof(payload),
		       "{\"addr\":\"%s\",\"reason\":3,\"deauth\":true,\"ban_time\":0}", sta_s);
	av[0] = "ubus";
	av[1] = "call";
	av[2] = obj;
	av[3] = "del_client";
	av[4] = payload;
	av[5] = NULL;
	(void)run_exec_sync(av);

	av[0] = "bridge";
	av[1] = "fdb";
	av[2] = "del";
	av[3] = (char *)sta_s;
	av[4] = "dev";
	av[5] = if_copy;
	av[6] = "master";
	av[7] = NULL;
	(void)run_exec_sync(av);

	av[6] = "self";
	(void)run_exec_sync(av);
}

static void zwrt_flush_npu_roam(const uint8_t sta_mac[6])
{
#ifdef __linux__
	struct zwrt_npu_roam_req {
		uint8_t  sta_mac[6];
		uint16_t vid;
		uint32_t new_ifindex;
		uint32_t flags;
		uint32_t flushed_fdb;
		uint32_t flushed_flows;
	} req;
	int fd = open("/dev/zx279133-ctl", O_RDWR | O_CLOEXEC);
	if (fd >= 0) {
		memset(&req, 0, sizeof(req));
		memcpy(req.sta_mac, sta_mac, 6U);
		req.flags = 0U; /* FG-ZRM-26: STRICTLY 0 — never ALL_BACKHAUL */
		(void)ioctl(fd, (unsigned long)_IOWR('N', 0x0b, struct zwrt_npu_roam_req), &req);
		(void)close(fd);
	}
#else
	(void)sta_mac;
#endif
}

static zmesh_err_t zwrt_flush_sta(const uint8_t sta_mac[6], const char *old_ifname,
				  char *log_buf, size_t log_sz)
{
	char sta_s[18];
	unsigned flushed_ifs = 0U;

	if (!sta_mac)
		return ZMESH_ERR_INVAL;
	zmesh_format_mac(sta_mac, sta_s);

	if (old_ifname && old_ifname[0]) {
		zwrt_flush_one_if(old_ifname, sta_s);
		flushed_ifs = 1U;
	} else {
		DIR *d = opendir("/var/run/hostapd");
		if (d) {
			struct dirent *de;
			while ((de = readdir(d)) != NULL) {
				if (de->d_name[0] == '.' || strcmp(de->d_name, "global") == 0)
					continue;
				zwrt_flush_one_if(de->d_name, sta_s);
				flushed_ifs++;
			}
			(void)closedir(d);
		}
		if (flushed_ifs == 0U) {
			zwrt_flush_one_if("phy0-ap0", sta_s);
			zwrt_flush_one_if("phy1-ap0", sta_s);
			flushed_ifs = 2U;
		}
	}

	zwrt_flush_npu_roam(sta_mac);

	if (log_buf && log_sz > 0U)
		(void)snprintf(log_buf, log_sz, "zwrt: flushed sta %s (%u ifs + npu)",
			       sta_s, flushed_ifs);
	return ZMESH_OK;
}

static zmesh_err_t zwrt_assoc_ctrl(const uint8_t sta_mac[6], const char *ifname,
				   bool block_sta, char *log_buf, size_t log_sz)
{
	char obj[48], payload[96], sta_s[18];
	char *av[6];

	if (!sta_mac)
		return ZMESH_ERR_INVAL;
	zmesh_format_mac(sta_mac, sta_s);
	(void)snprintf(obj, sizeof(obj), "hostapd.%.15s",
		       (ifname && ifname[0]) ? ifname : "phy0-ap0");
	if (block_sta) {
		(void)snprintf(payload, sizeof(payload),
			       "{\"addr\":\"%s\",\"reason\":5,\"deauth\":true,\"ban_time\":15000}",
			       sta_s);
		av[0] = "ubus";
		av[1] = "call";
		av[2] = obj;
		av[3] = "del_client";
		av[4] = payload;
		av[5] = NULL;
		(void)run_exec_sync(av);
	}
	if (log_buf && log_sz > 0U)
		(void)snprintf(log_buf, log_sz, "zwrt: assoc_ctrl %s block=%d",
			       sta_s, block_sta ? 1 : 0);
	return ZMESH_OK;
}

static zmesh_backhaul_tier_t zwrt_detect_backhaul(const uint8_t ctrl_mac[6],
						  char *uplink_if, size_t if_sz)
{
	char path[256], pbuf[32];
	FILE *fp;
	uint16_t found_port = 0U;
	struct {
		uint8_t  mac_addr[6];
		uint8_t  port_no;
		uint8_t  is_local;
		uint32_t ageing_timer_value;
		uint8_t  port_hi;
		uint8_t  pad0;
		uint16_t unused;
	} fdb[16];
	size_t n, i;
	DIR *dir;
	struct dirent *de;

	if (uplink_if && if_sz > 0U)
		uplink_if[0] = '\0';
	if (!ctrl_mac)
		return ZMESH_LINK_WIRED;

	(void)snprintf(path, sizeof(path), "%.95s/sys/class/net/%.15s/brforward",
		       g_root_prefix, g_bridge);
	fp = fopen(path, "rb");
	if (fp) {
		while ((n = fread(fdb, sizeof(fdb[0]), 16U, fp)) > 0U) {
			for (i = 0U; i < n; ++i) {
				if (fdb[i].is_local)
					continue;
				if (memcmp(fdb[i].mac_addr, ctrl_mac, 6U) == 0) {
					found_port = (uint16_t)((uint16_t)fdb[i].port_no |
								((uint16_t)fdb[i].port_hi << 8));
					break;
				}
			}
			if (found_port != 0U)
				break;
		}
		fclose(fp);
	}

	if (found_port != 0U) {
		(void)snprintf(path, sizeof(path), "%.95s/sys/class/net/%.15s/brif",
			       g_root_prefix, g_bridge);
		dir = opendir(path);
		if (dir) {
			while ((de = readdir(dir)) != NULL) {
				if (de->d_name[0] == '.')
					continue;
				(void)snprintf(path, sizeof(path),
					       "%.95s/sys/class/net/%.15s/brif/%.32s/port_no",
					       g_root_prefix, g_bridge, de->d_name);
				if (read_small_file(path, pbuf, sizeof(pbuf)) &&
				    (uint16_t)strtoul(pbuf, NULL, 0) == found_port) {
					zmesh_backhaul_tier_t tier =
						strncmp(de->d_name, "mesh", 4U) == 0 ?
						ZMESH_LINK_80211S :
						(strstr(de->d_name, "-sta") != NULL ||
						 strncmp(de->d_name, "sta", 3U) == 0) ?
						ZMESH_LINK_WIFI_4ADDR : ZMESH_LINK_WIRED;
					if (uplink_if && if_sz > 0U)
						(void)snprintf(uplink_if, if_sz, "%.15s",
							       de->d_name);
					closedir(dir);
					return tier;
				}
			}
			closedir(dir);
		}
	}

	/* Fallback: if `pon` is already bridged into br-lan, report optical wired backhaul */
	(void)snprintf(path, sizeof(path), "%.95s/sys/class/net/%.15s/brif/pon",
		       g_root_prefix, g_bridge);
	if (access(path, F_OK) == 0) {
		if (uplink_if && if_sz > 0U)
			(void)snprintf(uplink_if, if_sz, "pon");
		return ZMESH_LINK_WIRED;
	}
	return ZMESH_LINK_WIRED;
}

static bool read_sysfs_line(const char *path, char *out, size_t out_sz)
{
	FILE *fp;
	size_t n;

	if (!path || !out || out_sz == 0U)
		return false;
	out[0] = '\0';
	fp = fopen(path, "r");
	if (!fp)
		return false;
	if (!fgets(out, (int)out_sz, fp)) {
		fclose(fp);
		return false;
	}
	fclose(fp);
	n = strlen(out);
	while (n > 0U && (out[n - 1U] == '\n' || out[n - 1U] == '\r' || out[n - 1U] == ' '))
		out[--n] = '\0';
	return out[0] != '\0';
}

static bool is_physical_lan_port_name(const char *name)
{
	if (!name || !name[0])
		return false;
	if (strncmp(name, "lan", 3U) == 0 && name[3] >= '0' && name[3] <= '9')
		return true;
	if (strcmp(name, "wan") == 0 ||
	    (strncmp(name, "wan", 3U) == 0 && name[3] >= '0' && name[3] <= '9'))
		return true;
	return false;
}

static int cmp_port_name(const void *a, const void *b)
{
	const struct zmesh_port_ir *pa = (const struct zmesh_port_ir *)a;
	const struct zmesh_port_ir *pb = (const struct zmesh_port_ir *)b;
	return strcmp(pa->ifname, pb->ifname);
}

static __attribute__((noinline)) zmesh_err_t zwrt_probe_ports(struct zmesh_port_ir *ports,
							      size_t max_ports,
							      size_t *count_out)
{
	char netdir[160], path[192], buf[32];
	DIR *dir;
	struct dirent *de;
	size_t n = 0U, eth_start = 0U, i;
	bool has_pon_uplink = false;

	if (!ports || !count_out || max_ports == 0U)
		return ZMESH_ERR_INVAL;
	*count_out = 0U;

	/* 1. Check optical FTTR uplink (`pon` bridged into br-lan or carrier=1) */
	(void)snprintf(path, sizeof(path), "%.95s/sys/class/net/%.15s/brif/pon",
		       g_root_prefix, g_bridge);
	if (access(path, F_OK) == 0) {
		has_pon_uplink = true;
	} else {
		(void)snprintf(path, sizeof(path), "%.95s/sys/class/net/pon/carrier",
			       g_root_prefix);
		if (read_sysfs_line(path, buf, sizeof(buf)) && buf[0] == '1')
			has_pon_uplink = true;
	}
	if (has_pon_uplink && n < max_ports) {
		struct zmesh_port_ir *p = &ports[n++];
		bool up = false;

		memset(p, 0, sizeof(*p));
		(void)snprintf(path, sizeof(path), "%.95s/sys/class/net/pon/carrier",
			       g_root_prefix);
		if (read_sysfs_line(path, buf, sizeof(buf)) && buf[0] == '1')
			up = true;
		p->slot = 0U;
		(void)snprintf(p->ifname, sizeof(p->ifname), "fttr0");
		(void)snprintf(p->label, sizeof(p->label), "FTTR0");
		(void)snprintf(p->role, sizeof(p->role), "uplink");
		p->up = up;
		p->is_uplink = true;
		p->speed_mbps = up ? 2500U : 0U;
		p->max_speed_mbps = 2500U;
		(void)snprintf(p->duplex, sizeof(p->duplex), "full");
		eth_start = n;
	}

	/* 2. Enumerate real physical Ethernet LAN/WAN ports from /sys/class/net */
	(void)snprintf(netdir, sizeof(netdir), "%.95s/sys/class/net", g_root_prefix);
	dir = opendir(netdir);
	if (dir) {
		while ((de = readdir(dir)) != NULL && n < max_ports) {
			struct zmesh_port_ir *p;
			int spd = 0;
			size_t j;

			if (!is_physical_lan_port_name(de->d_name))
				continue;
			p = &ports[n++];
			memset(p, 0, sizeof(*p));
			(void)snprintf(p->ifname, sizeof(p->ifname), "%.15s", de->d_name);
			for (j = 0U; p->ifname[j] && j + 1U < sizeof(p->label); ++j) {
				char c = p->ifname[j];
				p->label[j] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
			}
			(void)snprintf(p->role, sizeof(p->role), "%s",
				       strncmp(p->ifname, "wan", 3U) == 0 ? "wan" : "lan");

			(void)snprintf(path, sizeof(path), "%.95s/sys/class/net/%.15s/carrier",
				       g_root_prefix, p->ifname);
			if (read_sysfs_line(path, buf, sizeof(buf)) && buf[0] == '1')
				p->up = true;

			if (p->up) {
				(void)snprintf(path, sizeof(path), "%.95s/sys/class/net/%.15s/speed",
					       g_root_prefix, p->ifname);
				if (read_sysfs_line(path, buf, sizeof(buf))) {
					spd = atoi(buf);
					if (spd > 0)
						p->speed_mbps = (uint32_t)spd;
				}
				(void)snprintf(path, sizeof(path), "%.95s/sys/class/net/%.15s/duplex",
					       g_root_prefix, p->ifname);
				if (read_sysfs_line(path, buf, sizeof(buf))) {
					if (strncmp(buf, "full", 4U) == 0)
						(void)snprintf(p->duplex, sizeof(p->duplex), "full");
					else if (strncmp(buf, "half", 4U) == 0)
						(void)snprintf(p->duplex, sizeof(p->duplex), "half");
				}
			}
			p->max_speed_mbps = (p->speed_mbps > 1000U) ? p->speed_mbps : 1000U;
		}
		closedir(dir);
	}

	if (n > eth_start + 1U)
		qsort(&ports[eth_start], n - eth_start, sizeof(ports[0]), cmp_port_name);
	for (i = eth_start; i < n; ++i)
		ports[i].slot = (uint8_t)(i - eth_start + 1U);

	*count_out = n;
	return ZMESH_OK;
}

static char g_zwrt_nr_json[2048];
static struct zmesh_radio_ir g_zwrt_nr_radios[ZMESH_MAX_RADIOS];

static zmesh_err_t zwrt_sync_neighbors(const struct zmesh_nr_entry_ir *entries,
				       size_t count, char *log_buf, size_t log_sz)
{
	size_t rcnt = 0U, r, i, pushed_vaps = 0U;

	if (count > 0U && !entries)
		return ZMESH_ERR_INVAL;
	if (zwrt_probe_radios(g_zwrt_nr_radios, ZMESH_MAX_RADIOS, &rcnt,
			      NULL, 0U, NULL, 0U) != ZMESH_OK || rcnt == 0U) {
		rcnt = 2U;
		memset(g_zwrt_nr_radios, 0, sizeof(g_zwrt_nr_radios));
		(void)snprintf(g_zwrt_nr_radios[0].ifname, 16, "phy0-ap0");
		(void)snprintf(g_zwrt_nr_radios[1].ifname, 16, "phy1-ap0");
	}

	for (r = 0U; r < rcnt && r < ZMESH_MAX_RADIOS; ++r) {
		const struct zmesh_radio_ir *rad = &g_zwrt_nr_radios[r];
		char obj[48];
		size_t pos = 0U, added = 0U;
		int n;
		char *av[6];

		if (!rad->ifname[0])
			continue;
		n = snprintf(g_zwrt_nr_json, sizeof(g_zwrt_nr_json), "{\"list\":[");
		if (n <= 0)
			continue;
		pos = (size_t)n;

		for (i = 0U; i < count && i < ZMESH_MAX_NR_ENTRIES; ++i) {
			const struct zmesh_nr_entry_ir *e = &entries[i];
			char bmac[18], essid[136];

			if (!e->nr_hex26[0] || !e->ssid[0])
				continue;
			if (!zmesh_mac_is_zero(rad->bssid) &&
			    memcmp(rad->bssid, e->bssid, 6U) == 0)
				continue;
			/* FG-ZRM-31: strict exact SSID match when local VAP SSID is known */
			if (rad->ssid[0] && strcmp(rad->ssid, e->ssid) != 0)
				continue;

			zmesh_format_mac(e->bssid, bmac);
			zmesh_json_escape(essid, sizeof(essid), e->ssid);
			n = snprintf(g_zwrt_nr_json + pos, sizeof(g_zwrt_nr_json) - pos,
				     "%s[\"%s\",\"%s\",\"%s\"]",
				     (added > 0U) ? "," : "", bmac, essid, e->nr_hex26);
			if (n <= 0 || pos + (size_t)n + 4U >= sizeof(g_zwrt_nr_json))
				break;
			pos += (size_t)n;
			added++;
		}
		(void)snprintf(g_zwrt_nr_json + pos, sizeof(g_zwrt_nr_json) - pos, "]}");
		(void)snprintf(obj, sizeof(obj), "hostapd.%.15s", rad->ifname);
		av[0] = "ubus";
		av[1] = "call";
		av[2] = obj;
		av[3] = "rrm_nr_set";
		av[4] = g_zwrt_nr_json;
		av[5] = NULL;
		(void)run_exec_sync(av);
		pushed_vaps++;
	}

	if (log_buf && log_sz > 0U)
		(void)snprintf(log_buf, log_sz, "zwrt: synced %zu neighbors across %zu VAPs",
			       count, pushed_vaps);
	return ZMESH_OK;
}

static const struct zmesh_agent_backend_ops g_zwrt_ops = {
	.id              = "zwrt",
	.name            = "ZWRT OpenWrt 25.12 (mac80211/mt76)",
	.probe_radio     = zwrt_probe_radio,
	.apply_intent    = zwrt_apply_intent,
	.send_btm        = zwrt_send_btm,
	.rollback        = zwrt_rollback,
	.probe_radios    = zwrt_probe_radios,
	.collect_stas    = zwrt_collect_stas,
	.preempt         = NULL,
	.confirm_2pc     = zwrt_confirm_2pc,
	.flush_sta       = zwrt_flush_sta,
	.assoc_ctrl      = zwrt_assoc_ctrl,
	.detect_backhaul = zwrt_detect_backhaul,
	.probe_ports     = zwrt_probe_ports,
	.sync_neighbors  = zwrt_sync_neighbors
};

const struct zmesh_agent_backend_ops *zmesh_agent_backend_zwrt_ops(void)
{
	return &g_zwrt_ops;
}
