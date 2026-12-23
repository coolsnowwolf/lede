/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmeshd_local_hapd.c — Zero-libubus Native AF_UNIX hostapd Control Adapter
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "zmeshd_local_hapd.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#if defined(__GNUC__) || defined(__clang__)
#define ZMESH_NOINLINE __attribute__((noinline))
#else
#define ZMESH_NOINLINE
#endif

#ifndef MSG_DONTWAIT
#define MSG_DONTWAIT 0
#endif

void zmesh_ssid_to_hex(const char *ssid, char *hex_out, size_t hex_cap)
{
	static const char lut[] = "0123456789abcdef";
	size_t i, n;

	if (!hex_out || hex_cap == 0U)
		return;
	hex_out[0] = '\0';
	if (!ssid)
		return;
	n = strnlen(ssid, 32U);
	if (n * 2U + 1U > hex_cap)
		n = (hex_cap - 1U) / 2U;
	for (i = 0U; i < n; ++i) {
		uint8_t b = (uint8_t)ssid[i];
		hex_out[i * 2U]      = lut[(b >> 4) & 0x0FU];
		hex_out[i * 2U + 1U] = lut[b & 0x0FU];
	}
	hex_out[n * 2U] = '\0';
}

static void close_vap_slot(struct zmeshd_hapd_vap *v)
{
	if (!v)
		return;
	if (v->ev_fd >= 0) {
		if (v->attached)
			(void)send(v->ev_fd, "DETACH", 6U, 0);
		(void)close(v->ev_fd);
		v->ev_fd = -1;
	}
	if (v->cmd_fd >= 0) {
		(void)close(v->cmd_fd);
		v->cmd_fd = -1;
	}
	if (v->cmd_sock_path[0]) {
		(void)unlink(v->cmd_sock_path);
		v->cmd_sock_path[0] = '\0';
	}
	if (v->ev_sock_path[0]) {
		(void)unlink(v->ev_sock_path);
		v->ev_sock_path[0] = '\0';
	}
	v->active = false;
	v->attached = false;
	v->is_twin = false;
	v->pushed_count = 0U;
	v->last_nr_hash = 0U;
}

void zmeshd_local_hapd_init(struct zmeshd_local_hapd *lh,
			    const char *ctrl_dir,
			    const char *client_dir)
{
	size_t i;

	if (!lh)
		return;
	memset(lh, 0, sizeof(*lh));
	(void)snprintf(lh->ctrl_dir, sizeof(lh->ctrl_dir), "%s",
		       (ctrl_dir && ctrl_dir[0]) ? ctrl_dir : "/var/run/hostapd");
	(void)snprintf(lh->client_dir, sizeof(lh->client_dir), "%s",
		       (client_dir && client_dir[0]) ? client_dir : "/var/run/zmesh");
	for (i = 0U; i < ZMESHD_LOCAL_MAX_VAPS; ++i) {
		lh->vaps[i].cmd_fd = -1;
		lh->vaps[i].ev_fd  = -1;
	}
}

void zmeshd_local_hapd_close(struct zmeshd_local_hapd *lh)
{
	size_t i;

	if (!lh)
		return;
	for (i = 0U; i < ZMESHD_LOCAL_MAX_VAPS; ++i)
		close_vap_slot(&lh->vaps[i]);
	lh->radio_count = 0U;
	lh->client_count = 0U;
}

static void set_nonblock_cloexec(int fd)
{
	int fl;

	if (fd < 0)
		return;
	fl = fcntl(fd, F_GETFL, 0);
	if (fl >= 0)
		(void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
	fl = fcntl(fd, F_GETFD, 0);
	if (fl >= 0)
		(void)fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
}

int zmeshd_local_hapd_inject_twin_vap(struct zmeshd_local_hapd *lh,
				      const char *ifname,
				      int cmd_fd, int ev_fd,
				      const char *opt_cmd_sock_path,
				      const char *opt_ev_sock_path)
{
	size_t i, slot = ZMESHD_LOCAL_MAX_VAPS;
	struct zmeshd_hapd_vap *v;

	if (!lh || !ifname || !ifname[0] || cmd_fd < 0)
		return -1;
	for (i = 0U; i < ZMESHD_LOCAL_MAX_VAPS; ++i) {
		if (lh->vaps[i].active && strcmp(lh->vaps[i].ifname, ifname) == 0) {
			close_vap_slot(&lh->vaps[i]);
			slot = i;
			break;
		}
		if (!lh->vaps[i].active && slot == ZMESHD_LOCAL_MAX_VAPS)
			slot = i;
	}
	if (slot >= ZMESHD_LOCAL_MAX_VAPS)
		return -1;

	v = &lh->vaps[slot];
	memset(v, 0, sizeof(*v));
	v->active = true;
	v->is_twin = true;
	(void)snprintf(v->ifname, sizeof(v->ifname), "%.15s", ifname);
	v->cmd_fd = cmd_fd;
	v->ev_fd  = ev_fd;
	set_nonblock_cloexec(cmd_fd);
	if (ev_fd >= 0)
		set_nonblock_cloexec(ev_fd);
	if (opt_cmd_sock_path && opt_cmd_sock_path[0])
		(void)snprintf(v->cmd_sock_path, sizeof(v->cmd_sock_path), "%.107s",
			       opt_cmd_sock_path);
	if (opt_ev_sock_path && opt_ev_sock_path[0])
		(void)snprintf(v->ev_sock_path, sizeof(v->ev_sock_path), "%.107s",
			       opt_ev_sock_path);
	if (slot + 1U > lh->radio_count)
		lh->radio_count = (uint8_t)(slot + 1U);
	return (int)slot;
}

static bool is_valid_hapd_ap_name(const char *name)
{
	if (!name || !name[0] || name[0] == '.')
		return false;
	if (strcmp(name, "global") == 0)
		return false;
	if (strncmp(name, "apcli", 5U) == 0 ||
	    strncmp(name, "wds", 3U) == 0 ||
	    strstr(name, ".sta") != NULL ||
	    strstr(name, "-sta") != NULL)
		return false;
	return true;
}

static int open_bound_unix_dgram(const char *client_dir, const char *tag,
				 unsigned slot, const char *dst_path,
				 char *bound_out, size_t bound_cap)
{
	struct sockaddr_un local_su, peer_su;
	int fd;

	if (!client_dir || !dst_path || !bound_out)
		return -1;
	(void)mkdir(client_dir, 0755);
	(void)chmod(client_dir, 0755);
	fd = socket(AF_UNIX, SOCK_DGRAM, 0);
	if (fd < 0)
		return -1;
	set_nonblock_cloexec(fd);

	memset(&local_su, 0, sizeof(local_su));
	local_su.sun_family = AF_UNIX;
	(void)snprintf(local_su.sun_path, sizeof(local_su.sun_path),
		       "%.64s/hapd_%s_%d_%u.sock",
		       client_dir, tag, (int)getpid(), slot);
	(void)unlink(local_su.sun_path);
	if (bind(fd, (struct sockaddr *)&local_su, (socklen_t)sizeof(local_su)) < 0) {
		(void)close(fd);
		return -1;
	}
	/* OpenWrt 25.12 runs hostapd under user/group 'network'; allow replies */
	{
		struct group *gr = getgrnam("network");
		if (gr && chown(local_su.sun_path, (uid_t)-1, gr->gr_gid) == 0)
			(void)chmod(local_su.sun_path, 0660);
		else
			(void)chmod(local_su.sun_path, 0666);
	}

	memset(&peer_su, 0, sizeof(peer_su));
	peer_su.sun_family = AF_UNIX;
	(void)snprintf(peer_su.sun_path, sizeof(peer_su.sun_path), "%.*s",
		       (int)(sizeof(peer_su.sun_path) - 1U), dst_path);
	if (connect(fd, (struct sockaddr *)&peer_su, (socklen_t)sizeof(peer_su)) < 0) {
		(void)unlink(local_su.sun_path);
		(void)close(fd);
		return -1;
	}
	(void)snprintf(bound_out, bound_cap, "%s", local_su.sun_path);
	return fd;
}

/* A child that ends (SIGCHLD) interrupts poll(): that is no missing answer */
static int poll_answer(struct pollfd *pfd, int tmo_ms)
{
	int rc;

	do {
		rc = poll(pfd, 1U, tmo_ms);
	} while (rc < 0 && errno == EINTR);
	return rc;
}

static ssize_t hapd_cmd_request(struct zmeshd_local_hapd *lh,
				struct zmeshd_hapd_vap *v,
				const char *cmd,
				char *out_buf, size_t out_cap)
{
	struct pollfd pfd;
	ssize_t n;
	size_t clen;

	if (!lh || !v || !v->active || v->cmd_fd < 0 || !cmd || !out_buf || out_cap < 2U)
		return -1;

	/* Drain any stale unread datagrams on cmd_fd first */
	while (recv(v->cmd_fd, out_buf, out_cap - 1U, MSG_DONTWAIT) > 0) {
	}

	clen = strlen(cmd);
	if (send(v->cmd_fd, cmd, clen, 0) < 0) {
		if (errno != EAGAIN && errno != EWOULDBLOCK) {
			close_vap_slot(v);
			lh->reconnects++;
		}
		return -1;
	}

	pfd.fd = v->cmd_fd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	if (poll_answer(&pfd, 30) <= 0)
		return -1;
	if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0 &&
	    (pfd.revents & POLLIN) == 0) {
		close_vap_slot(v);
		lh->reconnects++;
		return -1;
	}
	n = recv(v->cmd_fd, out_buf, out_cap - 1U, MSG_DONTWAIT);
	if (n < 0) {
		if (errno != EAGAIN && errno != EWOULDBLOCK) {
			close_vap_slot(v);
			lh->reconnects++;
		}
		return -1;
	}
	/* SOCK_DGRAM n == 0 is a valid empty reply (e.g., STA-FIRST/STA-NEXT end-of-list) */
	out_buf[n] = '\0';
	return n;
}

ZMESH_NOINLINE
static void scan_ctrl_dir(struct zmeshd_local_hapd *lh)
{
	DIR *d;
	struct dirent *de;

	d = opendir(lh->ctrl_dir);
	if (!d)
		return;

	while ((de = readdir(d)) != NULL) {
		char dst_path[160];
		struct stat st_buf;
		size_t i, free_slot = ZMESHD_LOCAL_MAX_VAPS;
		bool already = false;
		struct zmeshd_hapd_vap *v;

		if (!is_valid_hapd_ap_name(de->d_name))
			continue;
		(void)snprintf(dst_path, sizeof(dst_path), "%.95s/%.32s",
			       lh->ctrl_dir, de->d_name);
		if (stat(dst_path, &st_buf) != 0 || !S_ISSOCK(st_buf.st_mode))
			continue;

		for (i = 0U; i < ZMESHD_LOCAL_MAX_VAPS; ++i) {
			if (lh->vaps[i].active &&
			    strcmp(lh->vaps[i].ifname, de->d_name) == 0) {
				already = true;
				break;
			}
			if (!lh->vaps[i].active && free_slot == ZMESHD_LOCAL_MAX_VAPS)
				free_slot = i;
		}
		if (already || free_slot >= ZMESHD_LOCAL_MAX_VAPS)
			continue;

		v = &lh->vaps[free_slot];
		memset(v, 0, sizeof(*v));
		v->cmd_fd = open_bound_unix_dgram(lh->client_dir, "cmd",
						  (unsigned)free_slot, dst_path,
						  v->cmd_sock_path,
						  sizeof(v->cmd_sock_path));
		if (v->cmd_fd < 0)
			continue;
		v->ev_fd = open_bound_unix_dgram(lh->client_dir, "ev",
						 (unsigned)free_slot, dst_path,
						 v->ev_sock_path,
						 sizeof(v->ev_sock_path));
		v->active = true;
		(void)snprintf(v->ifname, sizeof(v->ifname), "%.15s", de->d_name);
		if (free_slot + 1U > lh->radio_count)
			lh->radio_count = (uint8_t)(free_slot + 1U);
	}
	(void)closedir(d);
}

static void unescape_hapd_ssid(const char *src, char *dst, size_t dst_cap)
{
	size_t si = 0U, di = 0U;

	if (!dst || dst_cap == 0U)
		return;
	dst[0] = '\0';
	if (!src)
		return;
	while (src[si] && src[si] != '\r' && src[si] != '\n' && di + 1U < dst_cap) {
		if (src[si] == '\\' && src[si + 1U] == 'x' &&
		    isxdigit((unsigned char)src[si + 2U]) &&
		    isxdigit((unsigned char)src[si + 3U])) {
			char hx[3] = { src[si + 2U], src[si + 3U], '\0' };
			dst[di++] = (char)strtoul(hx, NULL, 16);
			si += 4U;
		} else if (src[si] == '\\' && src[si + 1U]) {
			si++;
			dst[di++] = src[si++];
		} else {
			dst[di++] = src[si++];
		}
	}
	dst[di] = '\0';
}

ZMESH_NOINLINE
static void poll_one_vap_status(struct zmeshd_local_hapd *lh, size_t slot)
{
	struct zmeshd_hapd_vap *v = &lh->vaps[slot];
	struct zmesh_radio_ir *r = &lh->radios[slot];
	char *line, *savep = NULL;
	int freq = 0, ch = 0, chwidth = -1, sec_ch = 0, ieee80211ax = 0, ieee80211ac = 0;
	bool enabled = true;

	if (!v->active) {
		r->present = false;
		return;
	}

	if (v->ev_fd >= 0 && !v->attached) {
		struct pollfd pfd = { .fd = v->ev_fd, .events = POLLIN, .revents = 0 };
		if (send(v->ev_fd, "ATTACH", 6U, 0) == 6 && poll_answer(&pfd, 20) > 0) {
			char ack[32];
			ssize_t an = recv(v->ev_fd, ack, sizeof(ack) - 1U, MSG_DONTWAIT);
			if (an >= 2 && strncmp(ack, "OK", 2U) == 0)
				v->attached = true;
		}
	}

	if (hapd_cmd_request(lh, v, "STATUS", lh->rx_buf, sizeof(lh->rx_buf)) <= 0) {
		r->present = false;
		return;
	}

	r->present = true;
	r->nr_hash = v->last_nr_hash;
	memcpy(r->ifname, v->ifname, sizeof(r->ifname));
	r->ifname[sizeof(r->ifname) - 1U] = '\0';


	for (line = strtok_r(lh->rx_buf, "\n", &savep);
	     line != NULL;
	     line = strtok_r(NULL, "\n", &savep)) {
		if (strncmp(line, "state=", 6U) == 0) {
			if (strncmp(line + 6U, "DISABLED", 8U) == 0 ||
			    strncmp(line + 6U, "UNINITIALIZED", 13U) == 0)
				enabled = false;
		} else if (strncmp(line, "bssid[0]=", 9U) == 0 ||
			   strncmp(line, "bssid=", 6U) == 0) {
			const char *val = strchr(line, '=') + 1;
			uint8_t mac[6];
			if (zmesh_parse_mac(val, mac)) {
				memcpy(r->bssid, mac, 6U);
				memcpy(r->ruid, mac, 6U);
				r->bssid_verified = zmesh_is_verified_unicast_bssid(mac);
			}
		} else if (strncmp(line, "ssid[0]=", 8U) == 0 ||
			   strncmp(line, "ssid=", 5U) == 0) {
			const char *val = strchr(line, '=') + 1;
			unescape_hapd_ssid(val, r->ssid, sizeof(r->ssid));
		} else if (strncmp(line, "freq=", 5U) == 0) {
			freq = atoi(line + 5U);
		} else if (strncmp(line, "channel=", 8U) == 0) {
			ch = atoi(line + 8U);
		} else if (strncmp(line, "he_oper_chwidth=", 16U) == 0 ||
			   strncmp(line, "vht_oper_chwidth=", 17U) == 0) {
			int w = atoi(strchr(line, '=') + 1);
			if (w > chwidth)
				chwidth = w;
		} else if (strncmp(line, "secondary_channel=", 18U) == 0) {
			sec_ch = atoi(line + 18U);
		} else if (strncmp(line, "ieee80211ax=", 12U) == 0) {
			ieee80211ax = atoi(line + 12U);
		} else if (strncmp(line, "ieee80211ac=", 12U) == 0) {
			ieee80211ac = atoi(line + 12U);
		} else if (strncmp(line, "num_sta[0]=", 11U) == 0) {
			int ns = atoi(line + 11U);
			if (ns >= 0)
				r->sta_count = (uint16_t)ns;
		}
	}

	r->disabled = !enabled;
	if (ch > 0 && ch <= 255)
		r->channel = (uint8_t)ch;
	if (freq >= 5925)
		r->band = 2U;
	else if (freq >= 5000 || r->channel > 14U)
		r->band = 1U;
	else
		r->band = 0U;

	if (chwidth == 2 || chwidth == 3)
		r->bw_mhz = 160U;
	else if (chwidth == 1)
		r->bw_mhz = 80U;
	else if (sec_ch != 0)
		r->bw_mhz = 40U;
	else
		r->bw_mhz = 20U;

	(void)snprintf(r->htmode, sizeof(r->htmode), "%s%u",
		       ieee80211ax ? "HE" : (ieee80211ac ? "VHT" : "HT"),
		       (unsigned)r->bw_mhz);
}

static bool parse_ext_capab_btm(const char *hex)
{
	/* IEEE 802.11 Extended Capabilities octet 3 (0-indexed byte 2) bit 3 (0x08) = BSS Transition */
	char b2[3];
	unsigned val;

	if (!hex || strlen(hex) < 6U)
		return false;
	if (!isxdigit((unsigned char)hex[4]) || !isxdigit((unsigned char)hex[5]))
		return false;
	b2[0] = hex[4];
	b2[1] = hex[5];
	b2[2] = '\0';
	val = (unsigned)strtoul(b2, NULL, 16);
	return (val & 0x08U) != 0U;
}

ZMESH_NOINLINE
static bool parse_one_sta_block(const struct zmesh_radio_ir *r,
				char *blk,
				struct zmesh_client_ir *cli_out,
				char *mac_str_out)
{
	char *line, *savep = NULL;
	uint8_t mac[6];

	line = strtok_r(blk, "\n", &savep);
	if (!line || strncmp(line, "FAIL", 4U) == 0 || !zmesh_parse_mac(line, mac))
		return false;

	memset(cli_out, 0, sizeof(*cli_out));
	memcpy(cli_out->mac, mac, 6U);
	memcpy(cli_out->bssid, r->bssid, 6U);
	zmesh_format_mac(mac, mac_str_out);
	(void)snprintf(cli_out->conn_type, sizeof(cli_out->conn_type), "wifi");
	(void)snprintf(cli_out->band, sizeof(cli_out->band), "%s",
		       (r->band == 0U) ? "2.4G" : ((r->band == 2U) ? "6G" : "5G"));
	(void)snprintf(cli_out->vap_role, sizeof(cli_out->vap_role), "main");
	(void)snprintf(cli_out->phy_mode, sizeof(cli_out->phy_mode), "11ax");
	cli_out->source_bit = ZMESH_CLI_SRC_LOCAL_HAPD;

	while ((line = strtok_r(NULL, "\n", &savep)) != NULL) {
		if (strncmp(line, "signal=", 7U) == 0) {
			int sig = atoi(line + 7U);
			if (sig < 0 && sig >= -120)
				cli_out->signal_dbm = (int8_t)sig;
		} else if (strncmp(line, "tx_rate_info=", 13U) == 0) {
			int mbps = atoi(line + 13U) / 10;
			if (mbps > 0 && mbps <= 65535)
				cli_out->tx_mbps = (uint16_t)mbps;
		} else if (strncmp(line, "rx_rate_info=", 13U) == 0) {
			int mbps = atoi(line + 13U) / 10;
			if (mbps > 0 && mbps <= 65535)
				cli_out->rx_mbps = (uint16_t)mbps;
		} else if (strncmp(line, "connected_time=", 15U) == 0) {
			long ct = atol(line + 15U);
			if (ct >= 0L)
				cli_out->online_sec = (uint32_t)ct;
		} else if (strncmp(line, "ext_capab=", 10U) == 0) {
			cli_out->btm_capable = parse_ext_capab_btm(line + 10U);
		} else if (strncmp(line, "rrm_caps=", 9U) == 0) {
			cli_out->rrm_capable = true;
		}
	}
	return true;
}

ZMESH_NOINLINE
static void poll_one_vap_stas(struct zmeshd_local_hapd *lh, size_t slot)
{
	struct zmeshd_hapd_vap *v = &lh->vaps[slot];
	struct zmesh_radio_ir *r = &lh->radios[slot];
	char cur_mac[18] = "";
	unsigned guard = 0U;
	uint16_t vap_stas = 0U;

	if (!v->active || !r->present || r->disabled)
		return;

	for (guard = 0U; guard < ZMESHD_LOCAL_MAX_STAS; ++guard) {
		struct zmesh_client_ir cli;
		if (guard == 0U)
			(void)snprintf(lh->cmd_buf, sizeof(lh->cmd_buf), "STA-FIRST");
		else
			(void)snprintf(lh->cmd_buf, sizeof(lh->cmd_buf), "STA-NEXT %s", cur_mac);

		if (hapd_cmd_request(lh, v, lh->cmd_buf,
				     lh->sta_buf, sizeof(lh->sta_buf)) <= 0)
			break;
		if (!parse_one_sta_block(r, lh->sta_buf, &cli, cur_mac))
			break;
		vap_stas++;
		if (lh->client_count < ZMESHD_LOCAL_MAX_STAS)
			lh->clients[lh->client_count++] = cli;
	}
	r->sta_count = vap_stas;
}

void zmeshd_local_hapd_poll(struct zmeshd_local_hapd *lh, uint64_t now_ms)
{
	size_t i;

	if (!lh)
		return;
	if (lh->last_scan_ms == 0ULL || now_ms < lh->last_scan_ms ||
	    now_ms - lh->last_scan_ms >= 5000ULL) {
		scan_ctrl_dir(lh);
		lh->last_scan_ms = now_ms;
	}

	lh->client_count = 0U;
	for (i = 0U; i < ZMESHD_LOCAL_MAX_VAPS; ++i) {
		if (!lh->vaps[i].active) {
			lh->radios[i].present = false;
			continue;
		}
		poll_one_vap_status(lh, i);
		if (lh->vaps[i].active && lh->radios[i].present)
			poll_one_vap_stas(lh, i);
	}
	lh->last_poll_ms = now_ms;
}

size_t zmeshd_local_hapd_fill_pfds(const struct zmeshd_local_hapd *lh,
				   int *fds_out, size_t max_slots)
{
	size_t i, n = 0U;

	if (!lh || !fds_out)
		return 0U;
	for (i = 0U; i < ZMESHD_LOCAL_MAX_VAPS && n < max_slots; ++i) {
		if (lh->vaps[i].active && lh->vaps[i].ev_fd >= 0)
			fds_out[n++] = lh->vaps[i].ev_fd;
	}
	return n;
}

static bool parse_mac_prefix(const char *s, uint8_t out[6])
{
	char tmp[18];
	size_t i;

	if (!s || !out)
		return false;
	for (i = 0U; i < 17U; ++i) {
		if (s[i] == '\0')
			return false;
		tmp[i] = s[i];
	}
	if (s[17] != '\0' && s[17] != ' ' && s[17] != '\t' &&
	    s[17] != '\r' && s[17] != '\n')
		return false;
	tmp[17] = '\0';
	return zmesh_parse_mac(tmp, out);
}

ZMESH_NOINLINE
static void dispatch_hapd_event_line(struct zmeshd_local_hapd *lh,
				     size_t slot, const char *ev)
{
	const char *p = ev;
	uint8_t sta_mac[6];

	if (*p == '<') {
		const char *gt = strchr(p, '>');
		if (gt)
			p = gt + 1;
	}

	if (strncmp(p, "AP-STA-CONNECTED ", 17U) == 0) {
		if (parse_mac_prefix(p + 17U, sta_mac) && lh->on_sta_ev)
			lh->on_sta_ev(sta_mac, lh->radios[slot].bssid,
				      lh->vaps[slot].ifname, true, lh->cb_ctx);
	} else if (strncmp(p, "AP-STA-DISCONNECTED ", 20U) == 0) {
		if (parse_mac_prefix(p + 20U, sta_mac) && lh->on_sta_ev)
			lh->on_sta_ev(sta_mac, lh->radios[slot].bssid,
				      lh->vaps[slot].ifname, false, lh->cb_ctx);
	} else if (strncmp(p, "BSS-TM-RESP ", 12U) == 0) {
		if (parse_mac_prefix(p + 12U, sta_mac) && lh->on_btm_resp) {
			const char *sc = strstr(p + 12U, "status_code=");
			const char *tb = strstr(p + 12U, "target_bssid=");
			uint8_t status_code = sc ? (uint8_t)atoi(sc + 12U) : 1U;
			uint8_t target_bss[6] = { 0, 0, 0, 0, 0, 0 };
			if (tb)
				(void)parse_mac_prefix(tb + 13U, target_bss);
			lh->on_btm_resp(sta_mac, lh->radios[slot].bssid,
					status_code, target_bss, lh->cb_ctx);
		}
	}
}

void zmeshd_local_hapd_pump_events(struct zmeshd_local_hapd *lh)
{
	size_t i;

	if (!lh)
		return;
	for (i = 0U; i < ZMESHD_LOCAL_MAX_VAPS; ++i) {
		struct zmeshd_hapd_vap *v = &lh->vaps[i];
		if (!v->active || v->ev_fd < 0)
			continue;
		for (;;) {
			ssize_t n = recv(v->ev_fd, lh->rx_buf, sizeof(lh->rx_buf) - 1U,
					 MSG_DONTWAIT);
			if (n < 0) {
				if (errno == EAGAIN || errno == EWOULDBLOCK)
					break;
				close_vap_slot(v);
				lh->reconnects++;
				break;
			}
			if (n == 0)
				continue;
			lh->rx_buf[n] = '\0';
			dispatch_hapd_event_line(lh, i, lh->rx_buf);
		}
	}
}

ZMESH_NOINLINE
zmesh_err_t zmeshd_local_hapd_sync_neighbors(struct zmeshd_local_hapd *lh,
					     uint8_t radio_idx,
					     const struct zmesh_nr_entry_ir *entries,
					     size_t count)
{
	struct zmeshd_hapd_vap *v;
	size_t i, j;
	char bmac[18], hex_ssid[68];

	if (!lh || radio_idx >= ZMESHD_LOCAL_MAX_VAPS)
		return ZMESH_ERR_INVAL;
	v = &lh->vaps[radio_idx];
	if (!v->active || v->cmd_fd < 0)
		return ZMESH_ERR_IO;

	/* 1. Differential REMOVE_NEIGHBOR for stale / offline BSSIDs (M2-R3) */
	for (i = 0U; i < v->pushed_count; ++i) {
		bool still_present = false;
		for (j = 0U; entries && j < count && j < ZMESH_MAX_NR_ENTRIES; ++j) {
			if (memcmp(v->pushed_bssids[i], entries[j].bssid, 6U) == 0) {
				still_present = true;
				break;
			}
		}
		if (!still_present) {
			zmesh_format_mac(v->pushed_bssids[i], bmac);
			(void)snprintf(lh->cmd_buf, sizeof(lh->cmd_buf),
				       "REMOVE_NEIGHBOR %s", bmac);
			(void)hapd_cmd_request(lh, v, lh->cmd_buf,
					       lh->rx_buf, sizeof(lh->rx_buf));
			lh->nr_remove_calls++;
			if (!v->active)
				return ZMESH_ERR_IO;
		}
	}

	/* 2. SET_NEIGHBOR <bssid> ssid=<hex_ssid> nr=<nr_hex26> (immune to quotes/spaces/UTF-8) */
	v->pushed_count = 0U;
	for (j = 0U; entries && j < count && v->pushed_count < ZMESH_MAX_NR_ENTRIES; ++j) {
		const struct zmesh_nr_entry_ir *e = &entries[j];
		if (!e->nr_hex26[0] || !e->ssid[0])
			continue;
		zmesh_format_mac(e->bssid, bmac);
		zmesh_ssid_to_hex(e->ssid, hex_ssid, sizeof(hex_ssid));
		(void)snprintf(lh->cmd_buf, sizeof(lh->cmd_buf),
			       "SET_NEIGHBOR %s ssid=%s nr=%s",
			       bmac, hex_ssid, e->nr_hex26);
		if (hapd_cmd_request(lh, v, lh->cmd_buf,
				     lh->rx_buf, sizeof(lh->rx_buf)) <= 0)
			return ZMESH_ERR_IO;
		lh->nr_set_calls++;
		memcpy(v->pushed_bssids[v->pushed_count++], e->bssid, 6U);
	}
	return ZMESH_OK;
}

ZMESH_NOINLINE
zmesh_err_t zmeshd_local_hapd_send_btm(struct zmeshd_local_hapd *lh,
				       const struct zmesh_roam_req_ir *req)
{
	size_t i, pos;
	int slot = -1;
	char smac[18];
	bool is_soft;
	int n;

	if (!lh || !req || zmesh_mac_is_zero(req->sta_mac))
		return ZMESH_ERR_INVAL;

	for (i = 0U; i < ZMESHD_LOCAL_MAX_VAPS; ++i) {
		if (!lh->vaps[i].active || !lh->radios[i].present)
			continue;
		if (!zmesh_mac_is_zero(req->src_bssid) &&
		    memcmp(lh->radios[i].bssid, req->src_bssid, 6U) == 0) {
			slot = (int)i;
			break;
		}
	}
	if (slot < 0) {
		for (i = 0U; i < lh->client_count; ++i) {
			if (memcmp(lh->clients[i].mac, req->sta_mac, 6U) == 0) {
				size_t k;
				for (k = 0U; k < ZMESHD_LOCAL_MAX_VAPS; ++k) {
					if (lh->vaps[k].active &&
					    memcmp(lh->radios[k].bssid, lh->clients[i].bssid, 6U) == 0) {
						slot = (int)k;
						break;
					}
				}
				break;
			}
		}
	}
	if (slot < 0)
		return ZMESH_ERR_NOENT;

	is_soft = ((req->steer_flags & ZMESH_STEER_F_SOFT) != 0U) &&
		  ((req->steer_flags & ZMESH_STEER_F_HARD) == 0U);
	zmesh_format_mac(req->sta_mac, smac);
	n = snprintf(lh->cmd_buf, sizeof(lh->cmd_buf),
		     "BSS_TM_REQ %s disassoc_imminent=%u disassoc_timer=%u abridged=1 pref=1",
		     smac, is_soft ? 0U : 1U,
		     is_soft ? 0U : (unsigned)(req->disassoc_timer ? req->disassoc_timer : 100U));
	if (n <= 0 || (size_t)n >= sizeof(lh->cmd_buf))
		return ZMESH_ERR_NOSPC;
	pos = (size_t)n;

	if (req->cand_count > 0U) {
		for (i = 0U; i < req->cand_count && i < ZMESH_MAX_BTM_CANDS; ++i) {
			const char *hx = req->cand_nr_hex[i];
			if (strlen(hx) >= 26U) {
				/* Decode 13B/16B NR hex into hostapd neighbor=<bssid>,0x<info>,<op>,<ch>,<phy> */
				char bss_s[18];
				char b0[3] = { hx[12], hx[13], 0 }, b1[3] = { hx[14], hx[15], 0 };
				char b2[3] = { hx[16], hx[17], 0 }, b3[3] = { hx[18], hx[19], 0 };
				char oc_s[3] = { hx[20], hx[21], 0 };
				char ch_s[3] = { hx[22], hx[23], 0 };
				char ph_s[3] = { hx[24], hx[25], 0 };
				uint32_t info_le = (uint32_t)strtoul(b0, NULL, 16) |
						   ((uint32_t)strtoul(b1, NULL, 16) << 8) |
						   ((uint32_t)strtoul(b2, NULL, 16) << 16) |
						   ((uint32_t)strtoul(b3, NULL, 16) << 24);
				(void)snprintf(bss_s, sizeof(bss_s),
					       "%c%c:%c%c:%c%c:%c%c:%c%c:%c%c",
					       hx[0], hx[1], hx[2], hx[3], hx[4], hx[5],
					       hx[6], hx[7], hx[8], hx[9], hx[10], hx[11]);
				n = snprintf(lh->cmd_buf + pos, sizeof(lh->cmd_buf) - pos,
					     " neighbor=%s,0x%08x,%lu,%lu,%lu",
					     bss_s, (unsigned)info_le,
					     strtoul(oc_s, NULL, 16),
					     strtoul(ch_s, NULL, 16),
					     strtoul(ph_s, NULL, 16));
				if (n > 0 && pos + (size_t)n < sizeof(lh->cmd_buf))
					pos += (size_t)n;
			}
		}
	} else if (!zmesh_mac_is_zero(req->dst_bssid)) {
		char dbss[18];
		uint8_t band = (req->dst_channel <= 14U) ? 0U : 1U;
		uint8_t opc = req->dst_op_class ? req->dst_op_class :
			      zmesh_calc_global_opclass(band, req->dst_channel ? req->dst_channel : 36U, 80U);
		zmesh_format_mac(req->dst_bssid, dbss);
		(void)snprintf(lh->cmd_buf + pos, sizeof(lh->cmd_buf) - pos,
			       " neighbor=%s,0x00260806,%u,%u,14",
			       dbss, (unsigned)opc,
			       (unsigned)(req->dst_channel ? req->dst_channel : 36U));
	}

	if (hapd_cmd_request(lh, &lh->vaps[slot], lh->cmd_buf,
			     lh->rx_buf, sizeof(lh->rx_buf)) <= 0)
		return ZMESH_ERR_IO;
	if (strncmp(lh->rx_buf, "OK", 2U) != 0)
		return ZMESH_ERR_IO;
	lh->btm_sent++;
	return ZMESH_OK;
}

ZMESH_NOINLINE
zmesh_err_t zmeshd_local_hapd_del_client(struct zmeshd_local_hapd *lh,
					 const char *opt_ifname,
					 const uint8_t opt_bssid[6],
					 const uint8_t sta_mac[6])
{
	char smac[18];
	size_t i;
	uint8_t c = 0U;
	bool has_if, has_bss, kicked = false;

	if (!lh || !sta_mac || zmesh_mac_is_zero(sta_mac))
		return ZMESH_ERR_INVAL;

	has_if  = (opt_ifname != NULL && opt_ifname[0] != '\0');
	has_bss = (opt_bssid != NULL && !zmesh_mac_is_zero(opt_bssid));
	zmesh_format_mac(sta_mac, smac);

	for (i = 0U; i < ZMESHD_LOCAL_MAX_VAPS; ++i) {
		if (!lh->vaps[i].active)
			continue;
		if (has_if && strcmp(lh->vaps[i].ifname, opt_ifname) != 0)
			continue;
		if (!has_if && has_bss &&
		    memcmp(lh->radios[i].bssid, opt_bssid, 6U) != 0)
			continue;
		(void)snprintf(lh->cmd_buf, sizeof(lh->cmd_buf),
			       "DEAUTHENTICATE %s reason=3", smac);
		if (hapd_cmd_request(lh, &lh->vaps[i], lh->cmd_buf,
				     lh->rx_buf, sizeof(lh->rx_buf)) > 0 &&
		    strncmp(lh->rx_buf, "OK", 2U) == 0) {
			kicked = true;
		}
	}

	while (c < lh->client_count) {
		if (memcmp(lh->clients[c].mac, sta_mac, 6U) == 0 &&
		    (!has_bss || memcmp(lh->clients[c].bssid, opt_bssid, 6U) == 0)) {
			if (c + 1U < lh->client_count) {
				memmove(&lh->clients[c], &lh->clients[c + 1U],
					(size_t)(lh->client_count - c - 1U) *
					sizeof(lh->clients[0]));
			}
			lh->client_count--;
		} else {
			c++;
		}
	}
	return kicked ? ZMESH_OK : ZMESH_ERR_NOENT;
}
