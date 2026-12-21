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
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define ZWRT_MAX_IFACES 16U

struct zwrt_radio_cfg {
	char    uci_name[24];
	uint8_t band;        /* 0=2.4G, 1=5G, 2=6G */
	uint8_t channel;
	uint16_t bw_mhz;
	bool    disabled;
};

struct zwrt_iface_cfg {
	char uci_name[32];
	char device[24];
	char network[24];
	char mode[16];
	char ssid[36];
	char encryption[24];
	char key[68];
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
		(void)snprintf(dst->ifname, sizeof(dst->ifname), "phy%zu-ap0", i);
		(void)snprintf(dst->ctrl_dir, sizeof(dst->ctrl_dir), "/var/run/hostapd");
		if (lookup_phy_mac(i, dst->ruid))
			memcpy(dst->bssid, dst->ruid, 6U);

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
	if (pid == 0) {
		int fd = open("/dev/null", O_RDWR);
		if (fd >= 0) {
			(void)dup2(fd, STDIN_FILENO);
			(void)dup2(fd, STDOUT_FILENO);
			(void)dup2(fd, STDERR_FILENO);
			if (fd > 2)
				close(fd);
		}
		(void)setsid();
		execvp(argv[0], argv);
		_exit(127);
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
	if (waitpid(pid, &st, 0) < 0)
		return -1;
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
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
	char *argv[4];

	argv[0] = "uci";
	argv[1] = "-q";
	argv[2] = "delete";
	/* uci -q delete <key> needs 5 entries */
	{
		char *av[5] = { "uci", "-q", "delete", (char *)key, NULL };
		(void)run_exec_sync(av);
	}
	(void)argv;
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
			/* Flush missing keys for previous target iface */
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
	if (pid == 0) {
		(void)setsid();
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
		    vi->disabled) {
			changed++;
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
			if (strcmp(enc, "none") != 0 && intent->roam_11r) {
				(void)snprintf(key_buf, sizeof(key_buf), "wireless.%.31s.ieee80211r", vi->uci_name);
				uci_set_kv(key_buf, "1");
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
	char obj[48], payload[192], sta_s[18], dst_s[18];
	char *av[6];

	if (!req)
		return ZMESH_ERR_INVAL;
	zmesh_format_mac(req->sta_mac, sta_s);
	zmesh_format_mac(req->dst_bssid, dst_s);
	(void)snprintf(obj, sizeof(obj), "hostapd.%.15s",
		       req->ifname[0] ? req->ifname : "phy0-ap0");
	(void)snprintf(payload, sizeof(payload),
		       "{\"addr\":\"%s\",\"disassociation_imminent\":true,"
		       "\"disassociation_timer\":%u,\"abridged\":true}",
		       sta_s, (unsigned)req->disassoc_timer);
	av[0] = "ubus";
	av[1] = "call";
	av[2] = obj;
	av[3] = "bss_transition_request";
	av[4] = payload;
	av[5] = NULL;
	(void)run_exec_sync(av);
	if (log_buf && log_sz > 0U)
		(void)snprintf(log_buf, log_sz, "zwrt: btm %s -> %s ch=%u",
			       sta_s, dst_s, (unsigned)req->dst_channel);
	return ZMESH_OK;
}

static zmesh_err_t zwrt_flush_sta(const uint8_t sta_mac[6], const char *old_ifname,
				  char *log_buf, size_t log_sz)
{
	char obj[48], payload[96], sta_s[18];
	char *av[6];

	if (!sta_mac)
		return ZMESH_ERR_INVAL;
	zmesh_format_mac(sta_mac, sta_s);
	(void)snprintf(obj, sizeof(obj), "hostapd.%.15s",
		       (old_ifname && old_ifname[0]) ? old_ifname : "phy0-ap0");
	(void)snprintf(payload, sizeof(payload),
		       "{\"addr\":\"%s\",\"reason\":5,\"deauth\":false,\"ban_time\":0}", sta_s);
	av[0] = "ubus";
	av[1] = "call";
	av[2] = obj;
	av[3] = "del_client";
	av[4] = payload;
	av[5] = NULL;
	(void)run_exec_sync(av);
	if (log_buf && log_sz > 0U)
		(void)snprintf(log_buf, log_sz, "zwrt: flushed sta %s on %s", sta_s, obj);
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

static const struct zmesh_agent_backend_ops g_zwrt_ops = {
	.id              = "zwrt",
	.name            = "ZWRT OpenWrt 25.12 (mac80211/mt76)",
	.probe_radio     = zwrt_probe_radio,
	.apply_intent    = zwrt_apply_intent,
	.send_btm        = zwrt_send_btm,
	.rollback        = zwrt_rollback,
	.probe_radios    = zwrt_probe_radios,
	.collect_stas    = NULL,
	.preempt         = NULL,
	.confirm_2pc     = zwrt_confirm_2pc,
	.flush_sta       = zwrt_flush_sta,
	.assoc_ctrl      = zwrt_assoc_ctrl,
	.detect_backhaul = zwrt_detect_backhaul,
	.probe_ports     = zwrt_probe_ports
};

const struct zmesh_agent_backend_ops *zmesh_agent_backend_zwrt_ops(void)
{
	return &g_zwrt_ops;
}
