/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmesh_fttr_adopt.c — FTTR Sub-ONT 3-Layer Zero-False-Positive Auto-Adoption (Scheme A)
 *                      & Mandatory-Resident Controller-Yield Guard.
 *
 * Strictly POSIX C11, -Wall -Wextra -Werror, -Wframe-larger-than=1536,
 * zero external libraries, zero floating-point math.
 */
#define _GNU_SOURCE
#include "zmesh_fttr_adopt.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __linux__
#include <linux/filter.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#endif

/* Off-stack I/O buffers for -Wframe-larger-than=1536 safety */
static char g_pond_resp[4096];
static char g_copy_buf[4096];
static uint8_t g_cmdu_buf[512];

const char *zmesh_fttr_state_name(zmesh_fttr_state_t st)
{
	switch (st) {
	case ZMESH_FTTR_ST_IDLE:         return "idle";
	case ZMESH_FTTR_ST_YIELDED:      return "yielded_controller";
	case ZMESH_FTTR_ST_BLOCKED_L2:   return "blocked_l2";
	case ZMESH_FTTR_ST_PROBING_L3:   return "probing_l3";
	case ZMESH_FTTR_ST_ADOPTING_2PC: return "adopting_2pc";
	case ZMESH_FTTR_ST_ADOPTED:      return "adopted";
	default:                         return "unknown";
	}
}

void zmesh_fttr_adopt_init(struct zmesh_fttr_adopt_ctx *fc,
			   const char *bridge,
			   bool enabled,
			   bool dry_run,
			   bool verbose)
{
	if (!fc)
		return;
	memset(fc, 0, sizeof(*fc));
	fc->enabled     = enabled;
	fc->dry_run     = dry_run;
	fc->verbose     = verbose;
	fc->state       = ZMESH_FTTR_ST_IDLE;
	fc->probe_fd    = -1;
	fc->deadman_sec = 45U;
	(void)snprintf(fc->bridge, sizeof(fc->bridge), "%.15s",
		       (bridge && bridge[0]) ? bridge : "br-lan");
	(void)snprintf(fc->pon_ifname, sizeof(fc->pon_ifname), "pon");
	(void)snprintf(fc->pond_sock_path, sizeof(fc->pond_sock_path), "/var/run/zte-pond.sock");
}

void zmesh_fttr_adopt_close(struct zmesh_fttr_adopt_ctx *fc)
{
	if (!fc)
		return;
	if (fc->probe_fd >= 0) {
		(void)close(fc->probe_fd);
		fc->probe_fd = -1;
	}
	fc->pon_ifindex = 0;
}

void zmesh_fttr_adopt_set_paths(struct zmesh_fttr_adopt_ctx *fc,
				const char *root_prefix,
				const char *pond_sock_path)
{
	if (!fc)
		return;
	if (root_prefix)
		(void)snprintf(fc->root_prefix, sizeof(fc->root_prefix), "%.95s", root_prefix);
	if (pond_sock_path && pond_sock_path[0])
		(void)snprintf(fc->pond_sock_path, sizeof(fc->pond_sock_path),
			       "%.95s", pond_sock_path);
}

void zmesh_fttr_adopt_attach_probe_fd(struct zmesh_fttr_adopt_ctx *fc,
				      int dgram_fd,
				      const uint8_t pon_mac[6])
{
	int flags;

	if (!fc)
		return;
	zmesh_fttr_adopt_close(fc);
	fc->probe_fd = dgram_fd;
	if (dgram_fd >= 0) {
		flags = fcntl(dgram_fd, F_GETFL, 0);
		if (flags >= 0)
			(void)fcntl(dgram_fd, F_SETFL, flags | O_NONBLOCK);
	}
	if (pon_mac)
		memcpy(fc->pon_mac, pon_mac, 6U);
}

static void mk_path(const struct zmesh_fttr_adopt_ctx *fc,
		    char *dst, size_t cap, const char *rel)
{
	if (fc && fc->root_prefix[0])
		(void)snprintf(dst, cap, "%.95s%.127s", fc->root_prefix, rel);
	else
		(void)snprintf(dst, cap, "%.220s", rel);
}

static bool read_line_file(const char *path, char *buf, size_t cap)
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

/* Lightweight parser for UCI `option <key> '<val>'` in a single config file */
static bool read_uci_option(const struct zmesh_fttr_adopt_ctx *fc,
			    const char *cfg_rel,
			    const char *opt_name,
			    char *val_out, size_t val_sz)
{
	char path[256], line[256];
	FILE *fp;

	if (!opt_name || !val_out || val_sz < 2U)
		return false;
	val_out[0] = '\0';
	mk_path(fc, path, sizeof(path), cfg_rel);
	fp = fopen(path, "r");
	if (!fp)
		return false;
	while (fgets(line, sizeof(line), fp)) {
		char *p = line;
		char t1[24], t2[48], rest[128];
		size_t len;

		while (*p == ' ' || *p == '\t')
			p++;
		if (*p == '#' || *p == '\0')
			continue;
		t1[0] = t2[0] = rest[0] = '\0';
		if (sscanf(p, "%23s %47s %127[^\n]", t1, t2, rest) < 3)
			continue;
		if (strcmp(t1, "option") != 0 || strcmp(t2, opt_name) != 0)
			continue;
		len = strlen(rest);
		while (len > 0U && (rest[len - 1U] == '\r' || rest[len - 1U] == '\n' ||
				    rest[len - 1U] == ' ' || rest[len - 1U] == '\t'))
			rest[--len] = '\0';
		if (len >= 2U && ((rest[0] == '\'' && rest[len - 1U] == '\'') ||
				  (rest[0] == '"' && rest[len - 1U] == '"'))) {
			rest[len - 1U] = '\0';
			memmove(rest, rest + 1, len - 1U);
		}
		if (val_sz > 0U)
			(void)snprintf(val_out, val_sz, "%.*s", (int)(val_sz - 1U), rest);
		fclose(fp);
		return true;
	}
	fclose(fp);
	return false;
}

static bool read_mesh_option(const struct zmesh_fttr_adopt_ctx *fc,
			     const char *opt_name,
			     char *val_out, size_t val_sz)
{
	if (read_uci_option(fc, "/etc/config/zmesh", opt_name, val_out, val_sz))
		return true;
	return read_uci_option(fc, "/etc/config/zte_mesh", opt_name, val_out, val_sz);
}

static bool is_safe_ifname(const char *s)
{
	size_t i;

	if (!s || !s[0])
		return false;
	for (i = 0U; s[i]; ++i) {
		unsigned char c = (unsigned char)s[i];
		if (i >= 15U)
			return false;
		if (!(isalnum(c) || c == '_' || c == '-' || c == '.'))
			return false;
	}
	return true;
}

void zmesh_fttr_sanitize_token(char *s)
{
	size_t r = 0U, w = 0U;

	if (!s)
		return;
	while (s[r]) {
		unsigned char c = (unsigned char)s[r++];
		if (c >= 0x20U && c < 0x7fU && c != '"' && c != '\\' && c != '\'' && c != '`')
			s[w++] = (char)c;
	}
	while (w > 0U && s[w - 1U] == ' ')
		w--;
	s[w] = '\0';
}

bool zmesh_fttr_cascade_enabled(const struct zmesh_fttr_adopt_ctx *fc)
{
	char val[16];

	if (!fc)
		return false;
	return read_mesh_option(fc, "fttr_cascade", val, sizeof(val)) &&
	       strcmp(val, "1") == 0;
}

static bool extract_json_auth_ok(const char *json)
{
	const char *p;

	if (!json)
		return true;
	p = strstr(json, "\"authentication_status\"");
	if (!p)
		return true;
	p += 23;
	while (*p == ' ' || *p == '\t' || *p == ':')
		p++;
	if (strncmp(p, "null", 4U) == 0)
		return true;
	if (*p == '1' && !isdigit((unsigned char)p[1]))
		return true;
	return false;
}

static bool extract_json_str(const char *json, const char *key, char *out, size_t cap)
{
	char pat[48];
	const char *p, *q;
	size_t n = 0U;

	if (!json || !key || !out || cap < 2U)
		return false;
	out[0] = '\0';
	(void)snprintf(pat, sizeof(pat), "\"%.40s\"", key);
	p = strstr(json, pat);
	if (!p)
		return false;
	p += strlen(pat);
	while (*p == ' ' || *p == '\t' || *p == ':')
		p++;
	if (*p != '"')
		return false;
	p++;
	q = p;
	while (*q && *q != '"' && n + 1U < cap) {
		if (*q == '\\' && q[1])
			q++;
		out[n++] = *q++;
	}
	out[n] = '\0';
	return true;
}

static bool extract_json_bool(const char *json, const char *key, bool *out)
{
	char pat[48];
	const char *p;

	if (!json || !key || !out)
		return false;
	(void)snprintf(pat, sizeof(pat), "\"%.40s\"", key);
	p = strstr(json, pat);
	if (!p)
		return false;
	p += strlen(pat);
	while (*p == ' ' || *p == '\t' || *p == ':')
		p++;
	if (strncmp(p, "true", 4U) == 0 || *p == '1') {
		*out = true;
		return true;
	}
	if (strncmp(p, "false", 5U) == 0 || *p == '0') {
		*out = false;
		return true;
	}
	return false;
}

static bool extract_json_uint(const char *json, const char *key, unsigned long *out)
{
	char pat[48];
	const char *p;

	if (!json || !key || !out)
		return false;
	(void)snprintf(pat, sizeof(pat), "\"%.40s\"", key);
	p = strstr(json, pat);
	if (!p)
		return false;
	p += strlen(pat);
	while (*p == ' ' || *p == '\t' || *p == ':')
		p++;
	if (!isdigit((unsigned char)*p))
		return false;
	*out = strtoul(p, NULL, 10);
	return true;
}

static bool query_pond_sock(const char *sock_path, const char *req,
			    char *resp, size_t resp_cap)
{
	struct sockaddr_un sun;
	struct timeval tv;
	int fd;
	ssize_t n;
	size_t off = 0U, rlen;

	if (!sock_path || !req || !resp || resp_cap < 16U)
		return false;
	resp[0] = '\0';

	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return false;

	tv.tv_sec  = 0;
	tv.tv_usec = 500000; /* 500ms strict non-blocking safety */
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	(void)snprintf(sun.sun_path, sizeof(sun.sun_path), "%.100s", sock_path);
	if (connect(fd, (struct sockaddr *)&sun, sizeof(sun)) < 0) {
		close(fd);
		return false;
	}

	rlen = strlen(req);
	if (send(fd, req, rlen, 0) != (ssize_t)rlen) {
		close(fd);
		return false;
	}

	while (off + 1U < resp_cap) {
		n = recv(fd, resp + off, resp_cap - 1U - off, 0);
		if (n <= 0)
			break;
		off += (size_t)n;
		if (resp[off - 1U] == '\n' || resp[off - 1U] == '}')
			break;
	}
	close(fd);
	resp[off] = '\0';
	return off > 2U;
}

static bool check_fttrd_master_active(const struct zmesh_fttr_adopt_ctx *fc)
{
	char path[256], buf[64];
	FILE *fp;
	bool laser_on = false;
	unsigned long online = 0UL;

	/* Sandbox/test file override: <root>/tmp/zte-fttr-status.json */
	if (fc->root_prefix[0]) {
		mk_path(fc, path, sizeof(path), "/tmp/zte-fttr-status.json");
		if (read_line_file(path, g_pond_resp, sizeof(g_pond_resp))) {
			(void)extract_json_bool(g_pond_resp, "laser_on", &laser_on);
			(void)extract_json_uint(g_pond_resp, "online_count", &online);
			return laser_on || online > 0UL;
		}
		return false;
	}

	/* Live board: fast check if fttr0 has no carrier (down/absent) -> cannot be active Master */
	if (!read_line_file("/sys/class/net/fttr0/carrier", buf, sizeof(buf)) || buf[0] != '1')
		return false;

	fp = popen("ubus -t 1 call zte.fttr status 2>/dev/null", "r");
	if (!fp)
		return false;
	{
		size_t n = fread(g_pond_resp, 1U, sizeof(g_pond_resp) - 1U, fp);
		g_pond_resp[n] = '\0';
		(void)pclose(fp);
		if (n > 2U) {
			(void)extract_json_bool(g_pond_resp, "laser_on", &laser_on);
			(void)extract_json_uint(g_pond_resp, "online_count", &online);
			return laser_on || online > 0UL;
		}
	}
	return false;
}

bool zmesh_fttr_is_pon_bridged(const struct zmesh_fttr_adopt_ctx *fc)
{
	char path[256];

	if (!fc)
		return false;
	(void)snprintf(path, sizeof(path), "%.95s/sys/class/net/%.15s/brif/%.15s",
		       fc->root_prefix, fc->bridge, fc->pon_ifname);
	return access(path, F_OK) == 0;
}

bool zmesh_fttr_should_yield(const struct zmesh_fttr_adopt_ctx *fc,
			     char *reason_out, size_t reason_sz)
{
	char en[16], role[24], slave[16];
	bool is_slave;

	if (!fc)
		return false;

	is_slave = read_mesh_option(fc, "fttr_slave", slave, sizeof(slave)) &&
		   strcmp(slave, "1") == 0;

	/* 1. Explicit user-disabled zmesh ALWAYS yields (even if previously adopted) */
	if (read_mesh_option(fc, "user_disabled", en, sizeof(en)) &&
	    strcmp(en, "1") == 0) {
		if (reason_out && reason_sz > 0U)
			(void)snprintf(reason_out, reason_sz, "local zmesh user_disabled=1");
		return true;
	}
	/*
	 * A controller switched off (enabled=0) yields. enabled=0 is also the
	 * normal state of an agent, where it only keeps zmeshd stopped: a unit
	 * waiting for its controller (role=agent) and an adopted FTTR slave
	 * (fttr_slave=1, set by execute_atomic_fttr_adoption()) keep running.
	 */
	if (!is_slave &&
	    read_uci_option(fc, "/etc/config/zmesh", "enabled", en, sizeof(en)) &&
	    strcmp(en, "0") == 0 &&
	    !(read_uci_option(fc, "/etc/config/zmesh", "role", role, sizeof(role)) &&
	      strcmp(role, "agent") == 0)) {
		if (reason_out && reason_sz > 0U)
			(void)snprintf(reason_out, reason_sz, "local zmesh enabled=0");
		return true;
	}
	if (read_uci_option(fc, "/etc/config/zte_mesh", "enabled", en, sizeof(en)) &&
	    strcmp(en, "1") == 0 &&
	    read_uci_option(fc, "/etc/config/zte_mesh", "role", role, sizeof(role)) &&
	    strcmp(role, "controller") == 0) {
		if (reason_out && reason_sz > 0U)
			(void)snprintf(reason_out, reason_sz, "local zte_mesh role=controller");
		return true;
	}
	if (read_uci_option(fc, "/etc/config/zmesh", "enabled", en, sizeof(en)) &&
	    strcmp(en, "1") == 0 &&
	    read_uci_option(fc, "/etc/config/zmesh", "role", role, sizeof(role)) &&
	    strcmp(role, "controller") == 0) {
		char psk[64];
		bool has_psk = read_uci_option(fc, "/etc/config/zmesh", "passphrase",
					       psk, sizeof(psk)) && psk[0] != '\0';
		if (!is_slave && has_psk) {
			if (reason_out && reason_sz > 0U)
				(void)snprintf(reason_out, reason_sz, "local zmesh role=controller");
			return true;
		}
	}
	if (read_uci_option(fc, "/etc/config/prplmesh", "enabled", en, sizeof(en)) &&
	    strcmp(en, "1") == 0) {
		if (reason_out && reason_sz > 0U)
			(void)snprintf(reason_out, reason_sz, "local prplmesh enabled");
		return true;
	}

	/* 2. Active FTTR Master OLT (unless fttr_cascade='1' explicitly allows daisy-chain) */
	if (!zmesh_fttr_cascade_enabled(fc) && check_fttrd_master_active(fc)) {
		if (reason_out && reason_sz > 0U)
			(void)snprintf(reason_out, reason_sz, "local zte-fttrd active Master");
		return true;
	}

	return false;
}

bool zmesh_fttr_check_l1(const struct zmesh_fttr_adopt_ctx *fc,
			 struct zmesh_fttr_l1_info *out)
{
	char path[256], cbuf[16];
	struct zmesh_fttr_l1_info info;

	memset(&info, 0, sizeof(info));
	if (!fc)
		return false;

	/* Query 1: STATUS\n -> olt_vendor_id, olt_equipment_id, auth_status & local ONU sn */
	if (query_pond_sock(fc->pond_sock_path, "STATUS\n", g_pond_resp, sizeof(g_pond_resp))) {
		info.pond_reachable = true;
		(void)extract_json_str(g_pond_resp, "olt_vendor_id",
				       info.olt_vendor, sizeof(info.olt_vendor));
		(void)extract_json_str(g_pond_resp, "olt_equipment_id",
				       info.olt_equipment_id, sizeof(info.olt_equipment_id));
		(void)extract_json_str(g_pond_resp, "sn",
				       info.onu_sn, sizeof(info.onu_sn));
		zmesh_fttr_sanitize_token(info.olt_vendor);
		zmesh_fttr_sanitize_token(info.olt_equipment_id);
		zmesh_fttr_sanitize_token(info.onu_sn);
		info.is_zwrt_fttr = (strncmp(info.olt_equipment_id, "ZWRT-FTTR", 9U) == 0);
		info.auth_ok = extract_json_auth_ok(g_pond_resp);
	}

	/* Query 2: DATAPATH\n -> service_ready == true (implies O5 in omci_flow.c:1985) */
	if (info.pond_reachable &&
	    query_pond_sock(fc->pond_sock_path, "DATAPATH\n", g_pond_resp, sizeof(g_pond_resp))) {
		bool sr = false;
		if (extract_json_bool(g_pond_resp, "service_ready", &sr))
			info.service_ready = sr;
	}

	/* Check physical/netdev carrier on `pon` (informational; admin-down pon is brought UP in L3) */
	(void)snprintf(path, sizeof(path), "%.95s/sys/class/net/%.15s/carrier",
		       fc->root_prefix, fc->pon_ifname);
	if (read_line_file(path, cbuf, sizeof(cbuf)) && cbuf[0] == '1')
		info.pon_carrier = true;

	if (out)
		*out = info;
	return info.pond_reachable && info.is_zwrt_fttr && info.service_ready && info.auth_ok;
}

/*
 * L3 PON WAN interfaces in /etc/config/network, by the rule zte-core
 * (wan_ports.c has_active_l3_pon_wan) uses: proto pppoe/dhcp/static on
 * pon.<vid>, auto / defaultroute not false and disabled not true (uci
 * booleans, any case), not a bridge port, name not starting with loopback,
 * lan, zte_iptv, iptv, tr069 or voip (any case). On top of zte-core: a name
 * containing mgmt (any case), the FTTR management VLAN a ZWRT master
 * provisions (zte-pon-mgmt: pon_mgmt on pon.<vid>, option zte_pon_mgmt '1',
 * defaultroute 0), any device a section tagged zte_pon_mgmt / zte_fttr_mgmt
 * names, and an interface whose carrier is down are no WAN here.
 *
 * Read in two streaming passes (management devices, then interfaces) with
 * no limit on the interface count. Past FTTR_NET_MAX_MGMT tagged devices
 * the rest are not known, so an interface on them counts as a WAN: the
 * guard then errs towards not adopting.
 */
#define FTTR_NET_MAX_MGMT 4U
#define FTTR_NET_MAX_PON_VLAN 8U

struct fttr_net_if {
	char name[32];
	char dev[32];
	char proto[12];
	bool off;
	bool mgmt;
};

static struct fttr_net_if g_net_cur;
static char g_net_mgmt_dev[FTTR_NET_MAX_MGMT][32];
static char g_net_pon_vlan_dev[FTTR_NET_MAX_PON_VLAN][32];
static char g_net_line[256];

static bool uci_false(const char *v)
{
	return strcmp(v, "0") == 0 || strcasecmp(v, "no") == 0 || strcasecmp(v, "off") == 0 ||
	       strcasecmp(v, "false") == 0 || strcasecmp(v, "disabled") == 0;
}

static bool uci_true(const char *v)
{
	return strcmp(v, "1") == 0 || strcasecmp(v, "yes") == 0 || strcasecmp(v, "on") == 0 ||
	       strcasecmp(v, "true") == 0 || strcasecmp(v, "enabled") == 0;
}

static void uci_unquote(char *s)
{
	size_t len = strlen(s);

	while (len > 0U && (s[len - 1U] == '\r' || s[len - 1U] == '\n' ||
			    s[len - 1U] == ' ' || s[len - 1U] == '\t'))
		s[--len] = '\0';
	if (len >= 2U && ((s[0] == '\'' && s[len - 1U] == '\'') ||
			  (s[0] == '"' && s[len - 1U] == '"'))) {
		s[len - 1U] = '\0';
		memmove(s, s + 1, len - 1U);
	}
}

/*
 * pon.<digits>[.<digits>] as in zte-core is_pon_l3_dev_name(). Bare pon is
 * left out as before: it is what an adoption bridges, and a wan on it comes
 * back up (auto restored) after an unbind.
 */
static bool is_pon_l3_dev(const char *dev)
{
	const char *p;

	if (strncmp(dev, "pon.", 4U) != 0 || !isdigit((unsigned char)dev[4]))
		return false;
	for (p = dev + 4; *p; p++) {
		if (!isdigit((unsigned char)*p) && *p != '.')
			return false;
		if (*p == '.' && (p[1] == '.' || p[1] == '\0'))
			return false;
	}
	return true;
}

static bool name_has_mgmt(const char *name)
{
	for (; *name; name++) {
		if (strncasecmp(name, "mgmt", 4U) == 0)
			return true;
	}
	return false;
}

static bool net_if_reserved(const char *name)
{
	return strcasecmp(name, "loopback") == 0 || strncasecmp(name, "lan", 3U) == 0 ||
	       strncasecmp(name, "zte_iptv", 8U) == 0 || strncasecmp(name, "iptv", 4U) == 0 ||
	       strncasecmp(name, "tr069", 5U) == 0 || strncasecmp(name, "voip", 4U) == 0 ||
	       name_has_mgmt(name);
}

static bool is_pon_vlan_dev(const char *dev)
{
	size_t j;

	if (!dev[0])
		return false;
	for (j = 0U; j < FTTR_NET_MAX_PON_VLAN; ++j) {
		if (strcmp(g_net_pon_vlan_dev[j], dev) == 0)
			return true;
	}
	return false;
}

/* One finished interface section: a routed ISP WAN that is up? */
static bool net_if_active_wan(const struct fttr_net_if *it, const char *dir_path)
{
	char cpath[280], cbuf[16];
	size_t j;

	if (it->off || it->mgmt || net_if_reserved(it->name) ||
	    (!is_pon_l3_dev(it->dev) && !is_pon_vlan_dev(it->dev)))
		return false;
	if (strcmp(it->proto, "dhcp") != 0 && strcmp(it->proto, "dhcpv6") != 0 &&
	    strcmp(it->proto, "static") != 0 && strcmp(it->proto, "pppoe") != 0)
		return false;
	for (j = 0U; j < FTTR_NET_MAX_MGMT; ++j) {
		if (strcmp(g_net_mgmt_dev[j], it->dev) == 0)
			return false;
	}
	/* A bridge port (L2 / IPTV bridge) is no routed WAN */
	(void)snprintf(cpath, sizeof(cpath), "%.220s/%.31s/brport", dir_path, it->dev);
	if (access(cpath, F_OK) == 0)
		return false;
	if (strcmp(it->proto, "pppoe") == 0)
		(void)snprintf(cpath, sizeof(cpath), "%.220s/pppoe-%.25s/carrier",
			       dir_path, it->name);
	else
		(void)snprintf(cpath, sizeof(cpath), "%.220s/%.31s/carrier",
			       dir_path, it->dev);
	return read_line_file(cpath, cbuf, sizeof(cbuf)) && cbuf[0] == '1';
}

/*
 * One pass over /etc/config/network. find_wan false: fill g_net_mgmt_dev
 * and return false. find_wan true: return true at the first active ISP WAN.
 */
static bool scan_net_config(const struct zmesh_fttr_adopt_ctx *fc, const char *dir_path,
			    bool find_wan)
{
	char path[256], dname[32], dtype[16], difname[32];
	FILE *fp;
	size_t n_mg = 0U, n_pv = 0U;
	struct fttr_net_if *cur = NULL;
	bool in_dev = false, dev_mgmt = false, found = false;

	if (!find_wan) {
		memset(g_net_mgmt_dev, 0, sizeof(g_net_mgmt_dev));
		memset(g_net_pon_vlan_dev, 0, sizeof(g_net_pon_vlan_dev));
	}
	dname[0] = dtype[0] = difname[0] = '\0';
	mk_path(fc, path, sizeof(path), "/etc/config/network");
	fp = fopen(path, "r");
	if (!fp)
		return false;
	for (;;) {
		bool eof = (fgets(g_net_line, sizeof(g_net_line), fp) == NULL);
		char t1[16], t2[32], rest[128], *p = g_net_line;

		t1[0] = t2[0] = rest[0] = '\0';
		if (!eof) {
			while (*p == ' ' || *p == '\t')
				p++;
			if (*p == '#' || sscanf(p, "%15s %31s %127[^\n]", t1, t2, rest) < 2)
				continue;
			uci_unquote(t2);
			uci_unquote(rest);
		}
		if (eof || strcmp(t1, "config") == 0) {
			if (find_wan) {
				if (cur && net_if_active_wan(cur, dir_path)) {
					found = true;
					break;
				}
			} else {
				/* End of a section: remember management / PON-backed 802.1q devices */
				if (in_dev && dev_mgmt && dname[0] && n_mg < FTTR_NET_MAX_MGMT)
					(void)snprintf(g_net_mgmt_dev[n_mg++], sizeof(g_net_mgmt_dev[0]),
						       "%.31s", dname);
				if (in_dev && !dev_mgmt && dname[0] &&
				    (strcmp(dtype, "8021q") == 0 || strcmp(dtype, "8021ad") == 0) &&
				    (strcmp(difname, "pon") == 0 || is_pon_l3_dev(difname)) &&
				    n_pv < FTTR_NET_MAX_PON_VLAN)
					(void)snprintf(g_net_pon_vlan_dev[n_pv++],
						       sizeof(g_net_pon_vlan_dev[0]), "%.31s", dname);
				if (cur && cur->mgmt && cur->dev[0] && n_mg < FTTR_NET_MAX_MGMT)
					(void)snprintf(g_net_mgmt_dev[n_mg++], sizeof(g_net_mgmt_dev[0]),
						       "%.31s", cur->dev);
			}
			cur = NULL;
			in_dev = dev_mgmt = false;
			dname[0] = dtype[0] = difname[0] = '\0';
			if (eof)
				break;
			if (strcmp(t2, "interface") == 0) {
				cur = &g_net_cur;
				memset(cur, 0, sizeof(*cur));
				(void)snprintf(cur->name, sizeof(cur->name), "%.31s", rest);
			} else if (strcmp(t2, "device") == 0) {
				in_dev = true;
			}
			continue;
		}
		if (strcmp(t1, "option") != 0)
			continue;
		if (in_dev) {
			if (strcmp(t2, "name") == 0)
				(void)snprintf(dname, sizeof(dname), "%.31s", rest);
			else if (strcmp(t2, "type") == 0)
				(void)snprintf(dtype, sizeof(dtype), "%.15s", rest);
			else if (strcmp(t2, "ifname") == 0)
				(void)snprintf(difname, sizeof(difname), "%.31s", rest);
			else if ((strcmp(t2, "zte_pon_mgmt") == 0 ||
				  strcmp(t2, "zte_fttr_mgmt") == 0) && uci_true(rest))
				dev_mgmt = true;
			continue;
		}
		if (!cur)
			continue;
		if (strcmp(t2, "device") == 0 ||
		    (strcmp(t2, "ifname") == 0 && !cur->dev[0]))
			(void)snprintf(cur->dev, sizeof(cur->dev), "%.31s", rest);
		else if (strcmp(t2, "proto") == 0)
			(void)snprintf(cur->proto, sizeof(cur->proto), "%.11s", rest);
		else if ((strcmp(t2, "auto") == 0 || strcmp(t2, "defaultroute") == 0) &&
			 uci_false(rest))
			cur->off = true;
		else if (strcmp(t2, "disabled") == 0 && uci_true(rest))
			cur->off = true;
		else if ((strcmp(t2, "zte_pon_mgmt") == 0 ||
			  strcmp(t2, "zte_fttr_mgmt") == 0) && uci_true(rest))
			cur->mgmt = true;
	}
	fclose(fp);
	return found;
}

static bool has_active_isp_pon_wan(const struct zmesh_fttr_adopt_ctx *fc)
{
	char dir_path[256], cpath[280], cbuf[16];
	DIR *dir;
	struct dirent *de;

	mk_path(fc, dir_path, sizeof(dir_path), "/sys/class/net");
	dir = opendir(dir_path);
	if (dir) {
		while ((de = readdir(dir)) != NULL) {
			if (strncmp(de->d_name, "pppoe-", 6U) != 0)
				continue;
			(void)snprintf(cpath, sizeof(cpath), "%.220s/%.32s/carrier",
				       dir_path, de->d_name);
			if (read_line_file(cpath, cbuf, sizeof(cbuf)) && cbuf[0] == '1') {
				closedir(dir);
				return true;
			}
		}
		closedir(dir);
	}

	(void)scan_net_config(fc, dir_path, false);
	return scan_net_config(fc, dir_path, true);
}

bool zmesh_fttr_check_l2(const struct zmesh_fttr_adopt_ctx *fc,
			 char *reason_out, size_t reason_sz)
{
	char val[32];

	if (!fc)
		return false;
	if (zmesh_fttr_should_yield(fc, reason_out, reason_sz))
		return false;

	if (read_mesh_option(fc, "auto_adopt_fttr", val, sizeof(val)) &&
	    strcmp(val, "0") == 0) {
		if (reason_out && reason_sz > 0U)
			(void)snprintf(reason_out, reason_sz, "auto_adopt_fttr=0");
		return false;
	}
	if (read_mesh_option(fc, "user_disabled", val, sizeof(val)) &&
	    strcmp(val, "1") == 0) {
		if (reason_out && reason_sz > 0U)
			(void)snprintf(reason_out, reason_sz, "user_disabled=1");
		return false;
	}
	if (read_mesh_option(fc, "auto_adopt_state", val, sizeof(val)) &&
	    strcmp(val, "disabled") == 0) {
		if (reason_out && reason_sz > 0U)
			(void)snprintf(reason_out, reason_sz, "auto_adopt_state=disabled");
		return false;
	}
	if (has_active_isp_pon_wan(fc)) {
		if (reason_out && reason_sz > 0U)
			(void)snprintf(reason_out, reason_sz, "active ISP pppoe/pon.vlan WAN");
		return false;
	}
	return true;
}

static bool open_pon_l3_probe_socket(struct zmesh_fttr_adopt_ctx *fc)
{
	if (!fc)
		return false;
	if (fc->probe_fd >= 0)
		return true;
#ifdef __linux__
	{
		int fd, flags;
		struct ifreq ifr;
		struct sockaddr_ll sll;
		struct packet_mreq mreq;
		struct sock_filter insns[4] = {
			BPF_STMT(BPF_LD | BPF_H | BPF_ABS, 12),
			BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, ZMESH_ETH_P_1905, 1, 0),
			BPF_STMT(BPF_RET | BPF_K, 0),
			BPF_STMT(BPF_RET | BPF_K, 1600)
		};
		struct sock_fprog prog = { .len = 4U, .filter = insns };

		fd = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
		if (fd < 0)
			return false;
		memset(&ifr, 0, sizeof(ifr));
		(void)snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%.15s", fc->pon_ifname);
		if (ioctl(fd, SIOCGIFINDEX, &ifr) < 0) {
			close(fd);
			return false;
		}
		fc->pon_ifindex = ifr.ifr_ifindex;
		/* Ensure unconfigured `pon` netdev is IFF_UP before L3 optical 0x893A probe */
		if (ioctl(fd, SIOCGIFFLAGS, &ifr) == 0 && (ifr.ifr_flags & IFF_UP) == 0) {
			ifr.ifr_flags |= IFF_UP;
			(void)ioctl(fd, SIOCSIFFLAGS, &ifr);
		}
		if (ioctl(fd, SIOCGIFHWADDR, &ifr) == 0)
			memcpy(fc->pon_mac, ifr.ifr_hwaddr.sa_data, 6U);

		(void)setsockopt(fd, SOL_SOCKET, SO_ATTACH_FILTER, &prog, sizeof(prog));

		memset(&sll, 0, sizeof(sll));
		sll.sll_family   = AF_PACKET;
		sll.sll_protocol = htons(ETH_P_ALL);
		sll.sll_ifindex  = fc->pon_ifindex;
		if (bind(fd, (struct sockaddr *)&sll, sizeof(sll)) < 0) {
			close(fd);
			return false;
		}

		memset(&mreq, 0, sizeof(mreq));
		mreq.mr_ifindex = fc->pon_ifindex;
		mreq.mr_type    = PACKET_MR_MULTICAST;
		mreq.mr_alen    = 6U;
		memcpy(mreq.mr_address, ZMESH_1905_MCAST_MAC, 6U);
		(void)setsockopt(fd, SOL_PACKET, PACKET_ADD_MEMBERSHIP, &mreq, sizeof(mreq));

		flags = fcntl(fd, F_GETFL, 0);
		if (flags >= 0)
			(void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
		fc->probe_fd = fd;
		return true;
	}
#else
	return false;
#endif
}

static void send_pon_probe_cmdu(struct zmesh_fttr_adopt_ctx *fc,
				const uint8_t src_mac[6],
				const uint8_t *cmdu, size_t cmdu_len)
{
	size_t flen;

	if (!fc || fc->probe_fd < 0 || !src_mac || !cmdu || cmdu_len + 14U > sizeof(fc->tx_raw))
		return;
	memcpy(fc->tx_raw, ZMESH_1905_MCAST_MAC, 6U);
	memcpy(fc->tx_raw + 6, src_mac, 6U);
	fc->tx_raw[12] = (uint8_t)(ZMESH_ETH_P_1905 >> 8);
	fc->tx_raw[13] = (uint8_t)(ZMESH_ETH_P_1905 & 0xFFU);
	memcpy(fc->tx_raw + 14, cmdu, cmdu_len);
	flen = 14U + cmdu_len;

#ifdef __linux__
	if (fc->pon_ifindex > 0) {
		struct sockaddr_ll sll;
		memset(&sll, 0, sizeof(sll));
		sll.sll_family  = AF_PACKET;
		sll.sll_ifindex = fc->pon_ifindex;
		sll.sll_halen   = 6U;
		memcpy(sll.sll_addr, ZMESH_1905_MCAST_MAC, 6U);
		if (sendto(fc->probe_fd, fc->tx_raw, flen, 0,
			   (struct sockaddr *)&sll, sizeof(sll)) > 0)
			fc->probe_tx_cnt++;
		return;
	}
#endif
	if (send(fc->probe_fd, fc->tx_raw, flen, 0) > 0)
		fc->probe_tx_cnt++;
}

static void emit_pon_l3_probe_burst(struct zmesh_fttr_adopt_ctx *fc,
				    struct zmesh_agent_ctx *ag)
{
	size_t clen = 0U;
	const uint8_t *src = !zmesh_mac_is_zero(ag->al_mac) ? ag->al_mac : fc->pon_mac;

	if (zmesh_agent_build_discovery(ag, g_cmdu_buf, sizeof(g_cmdu_buf), &clen) == ZMESH_OK)
		send_pon_probe_cmdu(fc, src, g_cmdu_buf, clen);
	if (zmesh_agent_build_autocfg_search(ag, ZMESH_1905_BAND_24G,
					     g_cmdu_buf, sizeof(g_cmdu_buf), &clen) == ZMESH_OK)
		send_pon_probe_cmdu(fc, src, g_cmdu_buf, clen);
	if (zmesh_agent_build_autocfg_search(ag, ZMESH_1905_BAND_5G,
					     g_cmdu_buf, sizeof(g_cmdu_buf), &clen) == ZMESH_OK)
		send_pon_probe_cmdu(fc, src, g_cmdu_buf, clen);
}

static bool copy_cfg_file(const char *src, const char *dst)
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
	while ((n = fread(g_copy_buf, 1U, sizeof(g_copy_buf), in)) > 0U) {
		if (fwrite(g_copy_buf, 1U, n, out) != n) {
			fclose(in);
			fclose(out);
			return false;
		}
	}
	fclose(in);
	return fclose(out) == 0;
}

static int run_sh_cmd(const char *cmd)
{
	pid_t pid;
	int st = 0;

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
		execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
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

static __attribute__((noinline)) void backup_net_configs(const struct zmesh_fttr_adopt_ctx *fc)
{
	static const char *const files[] = {
		"network", "dhcp", "firewall", "wireless", "zmesh", "zte_mesh", "pon"
	};
	char dir[140], src[160], dst[160];
	size_t i;

	mk_path(fc, dir, sizeof(dir), "/etc/zmesh-adopt-backup");
	/* 0700: the copies hold the Wi-Fi keys and the LOID password */
	(void)mkdir(dir, 0700);
	(void)chmod(dir, 0700);
	for (i = 0U; i < sizeof(files) / sizeof(files[0]); ++i) {
		(void)snprintf(src, sizeof(src), "%.95s/etc/config/%s",
			       fc->root_prefix, files[i]);
		(void)snprintf(dst, sizeof(dst), "%.135s/%s", dir, files[i]);
		(void)copy_cfg_file(src, dst);
	}
}

static __attribute__((noinline)) void spawn_fttr_net_deadman(const struct zmesh_fttr_adopt_ctx *fc)
{
	char pend[140], bakdir[140], cfgdir[140];
	uint16_t dm = fc->deadman_sec ? fc->deadman_sec : 45U;
	pid_t pid;

	if (fc->dry_run)
		return;
	mk_path(fc, pend, sizeof(pend), "/etc/zte-mesh-net-pending");
	mk_path(fc, bakdir, sizeof(bakdir), "/etc/zmesh-adopt-backup");
	mk_path(fc, cfgdir, sizeof(cfgdir), "/etc/config");

	pid = fork();
	if (pid < 0)
		return;
	if (pid == 0) {
		static const char *const files[] = {
			"network", "dhcp", "firewall", "wireless", "zmesh", "zte_mesh", "pon"
		};
		size_t i;
		pid_t grand;

		(void)setsid();
		grand = fork();
		if (grand < 0)
			_exit(127);
		if (grand > 0)
			_exit(0);

		(void)sleep(dm);
		if (access(pend, F_OK) == 0) {
			for (i = 0U; i < sizeof(files) / sizeof(files[0]); ++i) {
				char s[160], d[160];
				(void)snprintf(s, sizeof(s), "%.135s/%s", bakdir, files[i]);
				(void)snprintf(d, sizeof(d), "%.135s/%s", cfgdir, files[i]);
				(void)copy_cfg_file(s, d);
			}
			(void)unlink(pend);
			if (fc->root_prefix[0] == '\0') {
				(void)run_sh_cmd("/etc/init.d/dnsmasq restart; /etc/init.d/network reload; "
						 "/usr/bin/zte-pondctl reload");
			}
		}
		_exit(0);
	}
	{
		int st = 0;
		while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
			;
	}
}

static bool has_valid_bridge_ipv4(const struct zmesh_fttr_adopt_ctx *fc)
{
	char path[256];

	/* Sandbox override for host tests */
	if (fc->root_prefix[0]) {
		mk_path(fc, path, sizeof(path), "/tmp/zmesh-test-dhcp-ok");
		return access(path, F_OK) == 0;
	}
#ifdef __linux__
	{
		int fd = socket(AF_INET, SOCK_DGRAM, 0);
		struct ifreq ifr;
		uint32_t ip;

		if (fd < 0)
			return false;
		memset(&ifr, 0, sizeof(ifr));
		(void)snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%.15s", fc->bridge);
		if (ioctl(fd, SIOCGIFADDR, &ifr) < 0) {
			close(fd);
			return false;
		}
		close(fd);
		ip = ntohl(((struct sockaddr_in *)&ifr.ifr_addr)->sin_addr.s_addr);
		/* Reject 0.0.0.0, 127.x.x.x, 169.254.x.x */
		if (ip == 0U || (ip >> 24) == 127U || (ip >> 16) == 0xA9FEU)
			return false;
		return true;
	}
#else
	return false;
#endif
}

static bool execute_atomic_fttr_adoption(struct zmesh_fttr_adopt_ctx *fc)
{
	char pend[256];
	FILE *fp;
	int sh_len;

	if (fc->dry_run) {
		(void)snprintf(fc->last_reason, sizeof(fc->last_reason),
			       "dry-run: L1+L2+L3 confirmed, skipping UCI mutation");
		return false;
	}

	backup_net_configs(fc);
	mk_path(fc, pend, sizeof(pend), "/etc/zte-mesh-net-pending");
	fp = fopen(pend, "wb");
	if (fp) {
		fprintf(fp, "reason=fttr_scheme_a\n");
		fclose(fp);
	}
	spawn_fttr_net_deadman(fc);

	if (fc->root_prefix[0] != '\0') {
		/* Sandbox simulation: mark pon as bridged */
		char brif[256];
		(void)snprintf(brif, sizeof(brif), "%.95s/sys/class/net/%.15s/brif/%.15s",
			       fc->root_prefix, fc->bridge, fc->pon_ifname);
		(void)mkdir(brif, 0755);
		return true;
	}

	/*
	 * Strict ordering to prevent rogue DHCP offers or IP conflict on Master LAN:
	 * 1. Disable local dhcp.lan server & RA/NDP + disable wan/wan6 auto
	 * 2. Dynamically locate <bridge> @device[N], append <pon>, enable STP if cascade=1
	 * 3. Switch network.lan to proto=dhcp + fttr_slave=1 (remove static ipaddr)
	 *    and pon.main.fttr_slave=1 (zte-pond then reports the FTTR LOID to a
	 *    ZWRT master that checks it; uci commit alone does not tell zte-pond)
	 * 4. Commit UCI, restart dnsmasq FIRST, then reload network, set pon prio=16
	 */
	{
		static char g_adopt_sh[3072];
		const char *br = is_safe_ifname(fc->bridge) ? fc->bridge : "br-lan";
		const char *pon = is_safe_ifname(fc->pon_ifname) ? fc->pon_ifname : "pon";
		int cascade = zmesh_fttr_cascade_enabled(fc) ? 1 : 0;

		sh_len = snprintf(g_adopt_sh, sizeof(g_adopt_sh),
			"BR='%s'; PON='%s'; CASCADE=%d;"
			"uci set dhcp.lan.ignore='1';"
			"uci set dhcp.lan.dhcpv4='disabled';"
			"uci set dhcp.lan.dhcpv6='disabled';"
			"uci set dhcp.lan.ra='disabled';"
			"uci set dhcp.lan.ndp='disabled';"
			"if [ -f /etc/config/zmesh ]; then "
			"uci set zmesh.global.enabled='0';"
			"uci set zmesh.global.role='agent';"
			"uci set zmesh.global.fttr_slave='1';"
			"uci commit zmesh;"
			"/etc/init.d/zmeshd stop >/dev/null 2>&1 || true;"
			"fi;"
			"uci -q get network.wan >/dev/null && uci set network.wan.auto='0';"
			"uci -q get network.wan6 >/dev/null && uci set network.wan6.auto='0';"
			"for i in 0 1 2 3 4 5; do "
			"  n=$(uci -q get network.@device[$i].name); "
			"  if [ \"$n\" = \"$BR\" ]; then "
			"    uci -q get network.@device[$i].ports | grep -qw \"$PON\" || "
			"      uci add_list network.@device[$i].ports=\"$PON\"; "
			"    [ \"$CASCADE\" = \"1\" ] && uci set network.@device[$i].stp='1'; "
			"    break; "
			"  fi; "
			"done;"
			"uci set network.lan.proto='dhcp';"
			"uci -q delete network.lan.ipaddr;"
			"uci -q delete network.lan.netmask;"
			"uci set network.lan.fttr_slave='1';"
			"uci commit dhcp && uci commit network;"
			"if [ -f /etc/config/pon ]; then "
			"uci -q set pon.main.fttr_slave='1' && uci commit pon;"
			"/usr/bin/zte-pondctl reload >/dev/null 2>&1 & "
			"fi;"
			"/etc/init.d/dnsmasq restart;"
			"/etc/init.d/network reload;"
			"sleep 1;"
			"[ \"$CASCADE\" = \"1\" ] && [ -w \"/sys/class/net/$BR/bridge/stp_state\" ] && "
			"  echo 1 > \"/sys/class/net/$BR/bridge/stp_state\" || true;"
			"[ -w \"/sys/class/net/$PON/brport/priority\" ] && "
			"  echo 16 > \"/sys/class/net/$PON/brport/priority\" || true",
			br, pon, cascade);
		if (sh_len <= 0 || (size_t)sh_len >= sizeof(g_adopt_sh))
			return false;
		(void)run_sh_cmd(g_adopt_sh);
	}
	return true;
}

static __attribute__((noinline)) void ensure_cascade_stp(const struct zmesh_fttr_adopt_ctx *fc)
{
	char path[256], buf[16];
	static char g_stp_sh[512];
	const char *br;

	if (!fc || !zmesh_fttr_cascade_enabled(fc))
		return;
	br = is_safe_ifname(fc->bridge) ? fc->bridge : "br-lan";
	(void)snprintf(path, sizeof(path), "%.95s/sys/class/net/%.15s/bridge/stp_state",
		       fc->root_prefix, br);
	if (read_line_file(path, buf, sizeof(buf)) && buf[0] == '1')
		return;
	if (fc->dry_run || fc->root_prefix[0] != '\0')
		return;
	(void)snprintf(g_stp_sh, sizeof(g_stp_sh),
		"BR='%s';"
		"for i in 0 1 2 3 4 5; do "
		"  n=$(uci -q get network.@device[$i].name); "
		"  if [ \"$n\" = \"$BR\" ]; then "
		"    [ \"$(uci -q get network.@device[$i].stp)\" = \"1\" ] || { "
		"      uci set network.@device[$i].stp='1'; uci commit network; }; "
		"    break; "
		"  fi; "
		"done;"
		"[ -w \"/sys/class/net/$BR/bridge/stp_state\" ] && "
		"  echo 1 > \"/sys/class/net/$BR/bridge/stp_state\" || true",
		br);
	(void)run_sh_cmd(g_stp_sh);
}

bool zmesh_fttr_unbind_script(const struct zmesh_fttr_adopt_ctx *fc,
			      char *buf, size_t cap)
{
	const char *br;
	const char *pon;
	int n;

	if (!fc || !buf || cap < 64U)
		return false;
	br = is_safe_ifname(fc->bridge) ? fc->bridge : "br-lan";
	pon = is_safe_ifname(fc->pon_ifname) ? fc->pon_ifname : "pon";

	/*
	 * Clean race-free FTTR slave unbind:
	 * 1. Disarm pending 2PC deadman marker.
	 * 2. Restore pre-adoption UCI backups if present (preserving original role/LAN config).
	 * 3. Strip <pon> from <bridge> ports & clear fttr_slave markers; fallback to
	 *    192.168.1.1 + DHCP server if LAN would otherwise remain DHCP-only slave.
	 *    Of the pon backup only fttr_slave is put back (0 without a backup): the
	 *    SN and LOID may have been changed since the adoption.
	 * 4. Commit dhcp/network first, then zmesh with user_disabled=1 LAST (prevents
	 *    procd zmesh reload trigger from racing mid-unbind while ensuring agent yields).
	 * 5. Detach <pon> from <bridge> and run dnsmasq/network/zmeshd reload in a
	 *    1s-deferred background subshell so LuCI HTTP RPC returns cleanly first.
	 */
	n = snprintf(buf, cap,
		"BR='%s'; PON='%s';"
		"rm -f /etc/zte-mesh-net-pending /etc/zmesh/backhaul;"
		"HAD_BAK=0; PON_FS=;"
		"if [ -d /etc/zmesh-adopt-backup ]; then "
		"  for f in network dhcp firewall wireless zmesh zte_mesh; do "
		"    [ -f \"/etc/zmesh-adopt-backup/$f\" ] && "
		"      cp -f \"/etc/zmesh-adopt-backup/$f\" \"/etc/config/$f\" && HAD_BAK=1; "
		"  done; "
		"  [ -f /etc/zmesh-adopt-backup/pon ] && "
		"    PON_FS=$(uci -q -c /etc/zmesh-adopt-backup get pon.main.fttr_slave); "
		"  rm -rf /etc/zmesh-adopt-backup; "
		"fi;"
		"for i in 0 1 2 3 4 5; do "
		"  n=$(uci -q get network.@device[$i].name); "
		"  if [ \"$n\" = \"$BR\" ]; then "
		"    uci -q del_list network.@device[$i].ports=\"$PON\" 2>/dev/null || true; "
		"    break; "
		"  fi; "
		"done;"
		"WAS_SLAVE=$(uci -q get network.lan.fttr_slave);"
		"uci -q delete network.lan.fttr_slave 2>/dev/null || true;"
		"if [ \"$(uci -q get network.lan.proto)\" = \"dhcp\" ] && "
		"   { [ \"$HAD_BAK\" = \"0\" ] || [ \"$WAS_SLAVE\" = \"1\" ]; }; then "
		"  uci set network.lan.proto='static'; "
		"  uci set network.lan.ipaddr='192.168.1.1'; "
		"  uci set network.lan.netmask='255.255.255.0'; "
		"  uci -q get network.wan >/dev/null && uci -q delete network.wan.auto; "
		"  uci -q get network.wan6 >/dev/null && uci -q delete network.wan6.auto; "
		"  uci set dhcp.lan.ignore='0'; "
		"  uci set dhcp.lan.dhcpv4='server'; "
		"  uci set dhcp.lan.dhcpv6='server'; "
		"  uci set dhcp.lan.ra='server'; "
		"  uci set dhcp.lan.ndp='server'; "
		"fi;"
		"uci commit dhcp 2>/dev/null || true;"
		"uci commit network 2>/dev/null || true;"
		"if [ -f /etc/config/pon ]; then "
		"  uci -q set pon.main.fttr_slave=\"${PON_FS:-0}\" && uci commit pon; "
		"  /usr/bin/zte-pondctl reload >/dev/null 2>&1 & "
		"fi;"
		"if [ -f /etc/config/zmesh ]; then "
		"  uci -q delete zmesh.global.fttr_slave 2>/dev/null || true; "
		"  uci set zmesh.global.user_disabled='1'; "
		"  uci commit zmesh 2>/dev/null || true; "
		"fi;"
		"if [ -f /etc/config/zte_mesh ]; then "
		"  uci -q delete zte_mesh.global.fttr_slave 2>/dev/null || true; "
		"  uci set zte_mesh.global.user_disabled='1'; "
		"  uci commit zte_mesh 2>/dev/null || true; "
		"fi;"
		"ip link set \"$PON\" nomaster 2>/dev/null || brctl delif \"$BR\" \"$PON\" 2>/dev/null || true;"
		"( sleep 1; /etc/init.d/dnsmasq restart; /etc/init.d/network reload; "
		"  /etc/init.d/zmeshd restart ) >/dev/null 2>&1 </dev/null &",
		br, pon);
	return n > 0 && (size_t)n < cap;
}

bool zmesh_fttr_unbind(struct zmesh_fttr_adopt_ctx *fc)
{
	static char g_unbind_sh[3072];

	if (!fc)
		return false;
	zmesh_fttr_adopt_close(fc);
	if (!zmesh_fttr_unbind_script(fc, g_unbind_sh, sizeof(g_unbind_sh)))
		return false;
	if (fc->dry_run || fc->root_prefix[0] != '\0') {
		char pend[160];
		mk_path(fc, pend, sizeof(pend), "/etc/zte-mesh-net-pending");
		(void)unlink(pend);
		fc->state = ZMESH_FTTR_ST_YIELDED;
		(void)snprintf(fc->last_reason, sizeof(fc->last_reason),
			       "unbind (sandbox/dry-run)");
		return true;
	}
	if (run_sh_cmd(g_unbind_sh) != 0)
		return false;
	fc->state = ZMESH_FTTR_ST_YIELDED;
	(void)snprintf(fc->last_reason, sizeof(fc->last_reason), "user unbound FTTR slave");
	return true;
}

bool zmesh_fttr_handle_probe_rx(struct zmesh_fttr_adopt_ctx *fc,
				struct zmesh_agent_ctx *ag)
{
	bool confirmed = false;

	if (!fc || !ag || fc->probe_fd < 0)
		return false;

	for (;;) {
		ssize_t n = recv(fc->probe_fd, fc->rx_raw, sizeof(fc->rx_raw), 0);
		uint16_t eth_type;
		struct zmesh_cmdu_hdr hdr;
		struct zmesh_tlv_index tlvs;

		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
				break;
			break;
		}
		if (n < (ssize_t)(14U + ZMESH_1905_HDR_LEN))
			continue;

		eth_type = (uint16_t)(((uint16_t)fc->rx_raw[12] << 8) | fc->rx_raw[13]);
		if (eth_type != ZMESH_ETH_P_1905)
			continue;

		/* Ignore self-transmitted frames */
		if (memcmp(fc->rx_raw + 6, ag->al_mac, 6U) == 0 ||
		    memcmp(fc->rx_raw + 6, fc->pon_mac, 6U) == 0)
			continue;

		if (zmesh_cmdu_parse(fc->rx_raw + 14, (size_t)n - 14U, &hdr, &tlvs) != ZMESH_OK)
			continue;

		/*
		 * Strict Controller confirmation on `pon` (Scheme A):
		 * Peer Sub ONTs never send 0x0008 (AP-Autoconfig Resp) or 0x000A (Renew).
		 */
		if (hdr.msg_type == ZMESH_CMDU_AP_AUTOCFG_RESP ||
		    hdr.msg_type == ZMESH_CMDU_AP_AUTOCFG_RENEW) {
			memcpy(fc->ctrl_mac, fc->rx_raw + 6, 6U);
			fc->probe_rx_ctrl_cnt++;
			confirmed = true;
			break;
		}
	}
	return confirmed;
}

static bool read_pon_factory_sn(const struct zmesh_fttr_adopt_ctx *fc,
				char *out, size_t cap)
{
	char path[256], line[128];
	FILE *fp;

	if (!out || cap < 9U)
		return false;
	out[0] = '\0';

	/* 1. Explicit UCI pon.main.sn override (if user customized GPON SN) */
	if (read_uci_option(fc, "/etc/config/pon", "sn", out, cap) && strlen(out) >= 8U)
		return true;

	/* 2. Factory PON identity cache populated at boot (/tmp/zte-pon-factory) */
	mk_path(fc, path, sizeof(path), "/tmp/zte-pon-factory");
	fp = fopen(path, "r");
	if (fp) {
		while (fgets(line, sizeof(line), fp)) {
			if (strncmp(line, "factory_sn=", 11U) == 0) {
				char *v = line + 11;
				size_t n = strlen(v);
				while (n > 0U && (v[n - 1U] == '\n' || v[n - 1U] == '\r' ||
						  v[n - 1U] == ' ' || v[n - 1U] == '\'' ||
						  v[n - 1U] == '"'))
					v[--n] = '\0';
				if (n >= 8U) {
					(void)snprintf(out, cap, "%.*s", (int)(cap - 1U), v);
					fclose(fp);
					return true;
				}
			}
		}
		fclose(fp);
	}
	return false;
}

void zmesh_fttr_populate_sn(const struct zmesh_fttr_adopt_ctx *fc,
			    struct zmesh_agent_ctx *ag)
{
	struct zmesh_fttr_l1_info info;

	if (!fc || !ag || ag->gpon_sn[0] != '\0')
		return;
	if (read_pon_factory_sn(fc, ag->gpon_sn, sizeof(ag->gpon_sn)))
		return;
	(void)zmesh_fttr_check_l1(fc, &info);
	if (info.onu_sn[0])
		(void)snprintf(ag->gpon_sn, sizeof(ag->gpon_sn), "%.23s", info.onu_sn);
}

void zmesh_fttr_adopt_tick(struct zmesh_fttr_adopt_ctx *fc,
			   struct zmesh_agent_ctx *ag,
			   uint64_t now_ms,
			   bool *need_reopen_l2)
{
	char reason[96];

	if (need_reopen_l2)
		*need_reopen_l2 = false;
	if (!fc || !ag || !fc->enabled)
		return;

	reason[0] = '\0';

	/* If awaiting 2PC network confirmation after bridging `pon`, check DHCP + Controller */
	if (fc->state == ZMESH_FTTR_ST_ADOPTING_2PC) {
		char pend[160];
		mk_path(fc, pend, sizeof(pend), "/etc/zte-mesh-net-pending");
		if (access(pend, F_OK) != 0) {
			/* Detached dead-man rollback fired; reset to IDLE cleanly */
			fc->state = ZMESH_FTTR_ST_IDLE;
			fc->probe_rx_ctrl_cnt = 0U;
			(void)snprintf(fc->last_reason, sizeof(fc->last_reason),
				       "2pc dead-man rolled back; returning to idle");
			if (fc->verbose)
				fprintf(stderr, "zmesh-agent[fttr]: %s\n", fc->last_reason);
			return;
		}
		/* A stale pin is from before this adoption: not proof of a path */
		if (ag->controller_pinned && !ag->controller_pin_stale &&
		    has_valid_bridge_ipv4(fc)) {
			(void)unlink(pend);
			fc->state = ZMESH_FTTR_ST_ADOPTED;
			/* A later un-bridge must earn a fresh Controller reply */
			fc->probe_rx_ctrl_cnt = 0U;
			(void)snprintf(fc->last_reason, sizeof(fc->last_reason),
				       "2pc confirmed: DHCPv4 + Controller pinned");
			if (fc->verbose)
				fprintf(stderr, "zmesh-agent[fttr]: %s\n", fc->last_reason);
		}
		return;
	}

	/* Evaluate L0/L1/L2 at most every 3 seconds */
	if (fc->last_eval_ms != 0ULL && now_ms < fc->last_eval_ms + 3000ULL)
		return;
	fc->last_eval_ms = now_ms;

	/* L0: Always check Controller/Master yield first */
	if (zmesh_fttr_should_yield(fc, reason, sizeof(reason))) {
		zmesh_fttr_adopt_close(fc);
		fc->state = ZMESH_FTTR_ST_YIELDED;
		(void)snprintf(fc->last_reason, sizeof(fc->last_reason), "%s", reason);
		return;
	}

	/* If `pon` is already bridged into br-lan, mark adopted and keep GPON SN + cascade STP synced */
	if (zmesh_fttr_is_pon_bridged(fc)) {
		zmesh_fttr_adopt_close(fc);
		ensure_cascade_stp(fc);
		if (!ag->gpon_sn[0])
			zmesh_fttr_populate_sn(fc, ag);
		fc->probe_rx_ctrl_cnt = 0U;
		if (fc->state != ZMESH_FTTR_ST_ADOPTED) {
			fc->state = ZMESH_FTTR_ST_ADOPTED;
			(void)snprintf(fc->last_reason, sizeof(fc->last_reason),
				       "pon already in %s", fc->bridge);
		}
		return;
	}

	/* L1: OMCI Hard Gate */
	if (!zmesh_fttr_check_l1(fc, &fc->last_l1)) {
		if (fc->last_l1.onu_sn[0] && !ag->gpon_sn[0])
			(void)snprintf(ag->gpon_sn, sizeof(ag->gpon_sn), "%.23s",
				       fc->last_l1.onu_sn);
		zmesh_fttr_adopt_close(fc);
		fc->state = ZMESH_FTTR_ST_IDLE;
		(void)snprintf(fc->last_reason, sizeof(fc->last_reason),
			       "L1 wait: pond=%d fttr=%d ready=%d auth=%d eq=%s",
			       fc->last_l1.pond_reachable ? 1 : 0,
			       fc->last_l1.is_zwrt_fttr ? 1 : 0,
			       fc->last_l1.service_ready ? 1 : 0,
			       fc->last_l1.auth_ok ? 1 : 0,
			       fc->last_l1.olt_equipment_id);
		return;
	}
	if (fc->last_l1.onu_sn[0])
		(void)snprintf(ag->gpon_sn, sizeof(ag->gpon_sn), "%.23s", fc->last_l1.onu_sn);

	/* L2: Role & ISP-WAN Guard */
	if (!zmesh_fttr_check_l2(fc, reason, sizeof(reason))) {
		zmesh_fttr_adopt_close(fc);
		fc->state = ZMESH_FTTR_ST_BLOCKED_L2;
		(void)snprintf(fc->last_reason, sizeof(fc->last_reason), "L2 blocked: %.82s", reason);
		return;
	}

	/* L3 (Scheme A): Probe `pon` with 0x893A WITHOUT touching br-lan */
	if (fc->probe_fd < 0 && !open_pon_l3_probe_socket(fc)) {
		(void)snprintf(fc->last_reason, sizeof(fc->last_reason),
			       "L3 failed to open AF_PACKET on %s", fc->pon_ifname);
		return;
	}

	fc->state = ZMESH_FTTR_ST_PROBING_L3;
	if (fc->probe_rx_ctrl_cnt > 0U) {
		/* Controller confirmed on `pon`! Execute atomic adoption */
		char mac_s[18];
		zmesh_format_mac(fc->ctrl_mac, mac_s);
		if (fc->verbose) {
			fprintf(stderr,
				"zmesh-agent[fttr]: L3 Controller %s confirmed on %s -> adopting!\n",
				mac_s, fc->pon_ifname);
		}
		zmesh_fttr_adopt_close(fc);
		if (execute_atomic_fttr_adoption(fc)) {
			fc->state = ZMESH_FTTR_ST_ADOPTING_2PC;
			fc->adopt_started_ms = now_ms;
			(void)snprintf(fc->last_reason, sizeof(fc->last_reason),
				       "adopted pon->%s (ctrl=%s), awaiting 2pc confirm",
				       fc->bridge, mac_s);
			if (need_reopen_l2)
				*need_reopen_l2 = true;
		}
		return;
	}

	if (fc->last_probe_tx_ms == 0ULL || now_ms >= fc->last_probe_tx_ms + 3000ULL) {
		emit_pon_l3_probe_burst(fc, ag);
		fc->last_probe_tx_ms = now_ms;
		(void)snprintf(fc->last_reason, sizeof(fc->last_reason),
			       "L3 probing %s (tx=%u rx_ctrl=%u)",
			       fc->pon_ifname, (unsigned)fc->probe_tx_cnt,
			       (unsigned)fc->probe_rx_ctrl_cnt);
	}
}
