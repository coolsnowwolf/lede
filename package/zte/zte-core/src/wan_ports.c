// SPDX-License-Identifier: GPL-2.0-only
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "zte_core.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <syslog.h>
#include <unistd.h>

struct str_set {
	char items[32][32];
	size_t count;
};

static bool set_contains(const struct str_set *s, const char *val)
{
	if (!val || !*val)
		return false;
	for (size_t i = 0; i < s->count; i++) {
		if (strcmp(s->items[i], val) == 0)
			return true;
	}
	return false;
}

static void set_add(struct str_set *s, const char *val)
{
	if (!val || !*val || strlen(val) >= sizeof(s->items[0]))
		return;
	for (size_t i = 0; i < s->count; i++) {
		if (strcmp(s->items[i], val) == 0)
			return;
	}
	if (s->count < sizeof(s->items) / sizeof(s->items[0])) {
		snprintf(s->items[s->count], sizeof(s->items[0]), "%s", val);
		s->count++;
	}
}

static void set_add_words(struct str_set *s, const char *words)
{
	if (!words || !*words)
		return;
	char buf[256];
	char *save = NULL;

	snprintf(buf, sizeof(buf), "%s", words);
	for (char *tok = strtok_r(buf, " \t,\r\n", &save);
	     tok != NULL;
	     tok = strtok_r(NULL, " \t,\r\n", &save)) {
		set_add(s, tok);
	}
}

static bool path_exists_rel(const char *abs_path)
{
	char rel[384];
	struct stat sb;

	return stat(zc_rel_path(abs_path, rel, sizeof(rel)), &sb) == 0;
}

static bool read_driver_basename(const char *ifname, char *out, size_t out_sz)
{
	char pbuf[256], rel[384], lbuf[256];
	ssize_t n;

	out[0] = '\0';
	snprintf(pbuf, sizeof(pbuf), "/sys/class/net/%s/device/driver", ifname);
	n = readlink(zc_rel_path(pbuf, rel, sizeof(rel)), lbuf, sizeof(lbuf) - 1);
	if (n <= 0)
		return false;
	lbuf[n] = '\0';
	const char *base = strrchr(lbuf, '/');
	snprintf(out, out_sz, "%.*s", (int)(out_sz ? out_sz - 1U : 0U),
		 base ? (base + 1) : lbuf);
	return true;
}

static bool detect_dsa_topology(void)
{
	char rel[384];
	DIR *dir = opendir(zc_rel_path("/sys/class/net", rel, sizeof(rel)));
	struct dirent *de;
	bool is_dsa = false;

	if (!dir)
		return false;
	while ((de = readdir(dir)) != NULL) {
		char p1[320], p2[320];

		if (de->d_name[0] == '.')
			continue;
		snprintf(p1, sizeof(p1), "/sys/class/net/%s/dsa", de->d_name);
		snprintf(p2, sizeof(p2), "/sys/class/net/%s/phys_switch_id", de->d_name);
		if (path_exists_rel(p1) || path_exists_rel(p2)) {
			/* Exclude bare eth master itself which has dsa_ptr */
			char drv[64];
			if (!read_driver_basename(de->d_name, drv, sizeof(drv)) ||
			    strcmp(drv, "zx279133-eth") != 0) {
				is_dsa = true;
				break;
			}
		}
	}
	closedir(dir);
	return is_dsa;
}

static void strip_vlan_or_link(const char *in, char *out, size_t out_sz)
{
	snprintf(out, out_sz, "%s", in);
	char *at = strchr(out, '@');
	if (at)
		*at = '\0';
	char *dot = strchr(out, '.');
	if (dot)
		*dot = '\0';
}

static bool read_u32_be_rel(const char *abs_path, uint32_t *out)
{
	char rel[384];
	uint8_t b[4];
	FILE *fp = fopen(zc_rel_path(abs_path, rel, sizeof(rel)), "rb");

	if (!fp)
		return false;
	if (fread(b, 1, 4, fp) != 4) {
		fclose(fp);
		return false;
	}
	fclose(fp);
	*out = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
	       ((uint32_t)b[2] << 8) | (uint32_t)b[3];
	return true;
}

static bool dt_node_available_rel(const char *dir_abs)
{
	char st_p[320], rel[384], buf[32];
	FILE *fp;
	size_t n;

	if (!path_exists_rel(dir_abs))
		return false;
	snprintf(st_p, sizeof(st_p), "%s/status", dir_abs);
	if (!path_exists_rel(st_p))
		return true;
	fp = fopen(zc_rel_path(st_p, rel, sizeof(rel)), "rb");
	if (!fp)
		return true;
	n = fread(buf, 1, sizeof(buf) - 1U, fp);
	fclose(fp);
	buf[n] = '\0';
	while (n > 0 && (buf[n - 1U] == '\0' || buf[n - 1U] == '\n' ||
			 buf[n - 1U] == '\r'))
		buf[--n] = '\0';
	return strcmp(buf, "okay") == 0 || strcmp(buf, "ok") == 0;
}

static bool soc_is_zx279132(void)
{
	char rel[384], buf[256];
	FILE *fp = fopen(zc_rel_path("/proc/device-tree/compatible",
				     rel, sizeof(rel)), "rb");
	size_t n, off = 0;

	if (!fp)
		return false;
	n = fread(buf, 1, sizeof(buf) - 1U, fp);
	fclose(fp);
	buf[n] = '\0';
	while (off < n) {
		const char *tok = buf + off;
		size_t tlen = strlen(tok);

		if (strcmp(tok, "zte,zx279132") == 0 ||
		    strncmp(tok, "zte,zx279132-", 13) == 0)
			return true;
		off += tlen + 1U;
	}
	return false;
}

static bool dt_uses_smac0(void)
{
	static const char * const ge_dirs[] = {
		"/proc/device-tree/soc/ethernet@19000000/ge-ports",
		"/proc/device-tree/soc/ethernet@19000000/sg351-ge-ports",
		"/proc/device-tree/ge-ports",
	};
	uint32_t hw = 0;

	if (read_u32_be_rel("/proc/device-tree/soc/ethernet@19000000/zte,primary-hw-port",
			    &hw) && hw == 1U)
		return true;

	for (size_t i = 0; i < sizeof(ge_dirs) / sizeof(ge_dirs[0]); i++) {
		char rel[384];
		DIR *d;
		struct dirent *e;

		if (!dt_node_available_rel(ge_dirs[i]))
			continue;
		d = opendir(zc_rel_path(ge_dirs[i], rel, sizeof(rel)));
		if (!d)
			continue;
		while ((e = readdir(d)) != NULL) {
			char cp[320], rp[352];
			uint32_t reg = UINT32_MAX;

			if (strcmp(e->d_name, "port") != 0 &&
			    strncmp(e->d_name, "port@", 5) != 0)
				continue;
			snprintf(cp, sizeof(cp), "%s/%s", ge_dirs[i], e->d_name);
			if (!dt_node_available_rel(cp))
				continue;
			snprintf(rp, sizeof(rp), "%s/reg", cp);
			if (read_u32_be_rel(rp, &reg)) {
				if (reg == 0U) {
					closedir(d);
					return true;
				}
			} else if (strcmp(e->d_name, "port@0") == 0) {
				closedir(d);
				return true;
			}
		}
		closedir(d);
	}

	{
		char rel[384];
		DIR *nd = opendir(zc_rel_path("/sys/class/net", rel, sizeof(rel)));
		if (nd) {
			struct dirent *ne;
			while ((ne = readdir(nd)) != NULL) {
				char drv[64], ofp[320], ofrel[384], lbuf[256];
				ssize_t n;

				if (ne->d_name[0] == '.')
					continue;
				if (!read_driver_basename(ne->d_name, drv, sizeof(drv)) ||
				    (strcmp(drv, "zx279133-ge") != 0 && strcmp(drv, "zx279133-sg351-ge") != 0))
					continue;
				snprintf(ofp, sizeof(ofp),
					 "/sys/class/net/%s/device/of_node", ne->d_name);
				n = readlink(zc_rel_path(ofp, ofrel, sizeof(ofrel)),
					     lbuf, sizeof(lbuf) - 1U);
				if (n > 0) {
					lbuf[n] = '\0';
					const char *b = strrchr(lbuf, '/');
					if (b && strcmp(b + 1, "port@0") == 0) {
						closedir(nd);
						return true;
					}
				}
			}
			closedir(nd);
		}
	}
	return false;
}

static bool usb_wan_npu_supported(bool is_dsa)
{
	return !is_dsa && !soc_is_zx279132() && !dt_uses_smac0();
}

static bool has_usb_bus_ancestor_rel(const char *ifname)
{
	char pbuf[320], rel[384], lbuf[256];
	ssize_t n;

	snprintf(pbuf, sizeof(pbuf), "/sys/class/net/%s/device/driver", ifname);
	n = readlink(zc_rel_path(pbuf, rel, sizeof(rel)), lbuf, sizeof(lbuf) - 1U);
	if (n > 0) {
		lbuf[n] = '\0';
		if (strstr(lbuf, "/bus/usb/drivers/") ||
		    strstr(lbuf, "/usb/drivers/"))
			return true;
	}

	for (unsigned int up = 0; up <= 6U; up++) {
		char up_seg[64] = "";
		for (unsigned int k = 0; k < up; k++)
			strncat(up_seg, "/..", sizeof(up_seg) - strlen(up_seg) - 1U);
		snprintf(pbuf, sizeof(pbuf), "/sys/class/net/%s/device%s/subsystem",
			 ifname, up_seg);
		n = readlink(zc_rel_path(pbuf, rel, sizeof(rel)),
			     lbuf, sizeof(lbuf) - 1U);
		if (n <= 0)
			continue;
		lbuf[n] = '\0';
		const char *base = strrchr(lbuf, '/');
		if (strcmp(base ? (base + 1) : lbuf, "usb") == 0)
			return true;
	}
	return false;
}

static bool is_usb_wan_netdev(const char *ifname, const char *drv)
{
	static const char * const usb_drivers[] = {
		"cdc_ncm", "cdc_mbim", "cdc_ether", "rndis_host",
		"huawei_cdc_ncm", "cdc_eem", "cdc_subset",
		"r8152", "ax88179_178a", "asix", "aqc111", "ipheth",
	};
	char pbuf[256], rel[384], tbuf[32];
	bool drv_ok = false;
	FILE *fp;

	if (!strncmp(ifname, "pon", 3) || !strncmp(ifname, "br-", 3) ||
	    !strncmp(ifname, "wlan", 4) || !strncmp(ifname, "phy", 3) ||
	    !strncmp(ifname, "apcli", 5) || !strncmp(ifname, "ra", 2) ||
	    !strncmp(ifname, "wds", 3))
		return false;

	for (size_t i = 0; i < sizeof(usb_drivers) / sizeof(usb_drivers[0]); i++) {
		if (strcmp(drv, usb_drivers[i]) == 0) {
			drv_ok = true;
			break;
		}
	}
	if (!drv_ok)
		return false;

	snprintf(pbuf, sizeof(pbuf), "/sys/class/net/%s/phy80211", ifname);
	if (path_exists_rel(pbuf))
		return false;
	snprintf(pbuf, sizeof(pbuf), "/sys/class/net/%s/wireless", ifname);
	if (path_exists_rel(pbuf))
		return false;

	snprintf(pbuf, sizeof(pbuf), "/sys/class/net/%s/type", ifname);
	fp = fopen(zc_rel_path(pbuf, rel, sizeof(rel)), "r");
	if (fp) {
		long arp_type = 0;
		if (fgets(tbuf, sizeof(tbuf), fp))
			arp_type = strtol(tbuf, NULL, 0);
		fclose(fp);
		if (arp_type != 1L) /* ARPHRD_ETHER */
			return false;
	}

	snprintf(pbuf, sizeof(pbuf), "/sys/class/net/%s/flags", ifname);
	fp = fopen(zc_rel_path(pbuf, rel, sizeof(rel)), "r");
	if (fp) {
		unsigned long fl = 0;
		if (fgets(tbuf, sizeof(tbuf), fp))
			fl = strtoul(tbuf, NULL, 0);
		fclose(fp);
		if ((fl & 0x18UL) != 0UL) /* IFF_LOOPBACK | IFF_POINTOPOINT */
			return false;
	}

	return has_usb_bus_ancestor_rel(ifname);
}

bool zc_is_usb_wan_ifname(const char *ifname)
{
	char drv[64];

	if (!ifname || !*ifname)
		return false;
	if (!read_driver_basename(ifname, drv, sizeof(drv)))
		return false;
	return is_usb_wan_netdev(ifname, drv);
}

static bool is_companion_internal_netdev(const char *ifname)
{
	char rel[384], label[32] = "eth0";
	FILE *fp;

	if (!ifname || !*ifname)
		return false;
	if (strcmp(ifname, "mini-olt") == 0 || strcmp(ifname, "fttr0") == 0)
		return true;
	if (!path_exists_rel("/proc/device-tree/soc/ethernet@19000000/zte,companion-lan"))
		return false;
	fp = fopen(zc_rel_path("/proc/device-tree/soc/ethernet@19000000/label",
			       rel, sizeof(rel)), "rb");
	if (fp) {
		size_t n = fread(label, 1, sizeof(label) - 1U, fp);

		fclose(fp);
		if (n > 0)
			label[n] = '\0';
		else
			snprintf(label, sizeof(label), "eth0");
	}
	return strcmp(ifname, label) == 0;
}

static bool is_eligible_wan_port(const char *ifname, bool is_dsa)
{
	char net_p[256], br_p[256], brport_p[256], dsa_p[256], drv[64];

	if (!ifname || !*ifname || strcmp(ifname, "lo") == 0 ||
	    is_companion_internal_netdev(ifname))
		return false;
	snprintf(net_p, sizeof(net_p), "/sys/class/net/%s", ifname);
	if (!path_exists_rel(net_p))
		return false;
	snprintf(br_p, sizeof(br_p), "/sys/class/net/%s/bridge", ifname);
	if (path_exists_rel(br_p))
		return false;
	snprintf(brport_p, sizeof(brport_p), "/sys/class/net/%s/brport", ifname);
	if (path_exists_rel(brport_p))
		return false;

	/* DSA CPU conduit exposes /sys/class/net/<dev>/dsa and/or zx279133-lan-conduit */
	snprintf(dsa_p, sizeof(dsa_p), "/sys/class/net/%s/dsa", ifname);
	(void)read_driver_basename(ifname, drv, sizeof(drv));
	if (strcmp(drv, "zx279133-lan-conduit") == 0 || path_exists_rel(dsa_p))
		return false;

	if (strcmp(drv, "zx279133-pon") == 0 ||
	    strcmp(drv, "zx279133-eth") == 0 ||
	    strcmp(drv, "zx279133-ge") == 0 ||
	    strcmp(drv, "zx279133-sg351-ge") == 0)
		return true;

	if (is_usb_wan_netdev(ifname, drv) && usb_wan_npu_supported(is_dsa))
		return true;

	if (is_dsa && strchr(ifname, '.') == NULL) {
		char sw_p[256];
		snprintf(sw_p, sizeof(sw_p), "/sys/class/net/%s/phys_switch_id", ifname);
		if (path_exists_rel(sw_p))
			return true;
		/* Fallback: DSA user port whose lower_* points to DSA conduit */
		char rel[384];
		DIR *d = opendir(zc_rel_path(net_p, rel, sizeof(rel)));
		if (!d)
			return false;
		struct dirent *e;
		bool has_conduit_lower = false;
		while ((e = readdir(d)) != NULL) {
			if (strncmp(e->d_name, "lower_", 6) == 0) {
				char mdrv[64];
				if (read_driver_basename(e->d_name + 6, mdrv, sizeof(mdrv)) &&
				    strcmp(mdrv, "zx279133-lan-conduit") == 0) {
					has_conduit_lower = true;
					break;
				}
			}
		}
		closedir(d);
		return has_conduit_lower;
	}

	return false;
}

static bool is_pon_port_name(const char *ifname)
{
	char drv[64];

	if (!ifname || !*ifname)
		return false;
	if (read_driver_basename(ifname, drv, sizeof(drv)) &&
	    strcmp(drv, "zx279133-pon") == 0)
		return true;
	return strcmp(ifname, "pon") == 0 &&
	       (path_exists_rel("/proc/device-tree/soc/pon@17000000") ||
		path_exists_rel("/proc/device-tree/soc/ethernet@19000000/pon") ||
		path_exists_rel("/proc/device-tree/soc/pon"));
}

static void wait_transient_brport_clear(const char *dev,
					const struct str_set *uci_br_ports)
{
	char brport_p[256];

	if (!dev || !*dev || zc_root_prefix()[0] || is_pon_port_name(dev))
		return;
	if (!uci_br_ports || set_contains(uci_br_ports, dev))
		return;
	snprintf(brport_p, sizeof(brport_p), "/sys/class/net/%s/brport", dev);
	for (int attempt = 0; attempt < 25 && path_exists_rel(brport_p); attempt++)
		usleep(20000);
}

static bool is_dev_bridge_member(const char *dev,
				 const struct str_set *uci_br_ports)
{
	char brport_p[256];

	if (!dev || !*dev)
		return false;
	if (uci_br_ports && set_contains(uci_br_ports, dev))
		return true;
	snprintf(brport_p, sizeof(brport_p), "/sys/class/net/%s/brport", dev);
	if (path_exists_rel(brport_p)) {
		wait_transient_brport_clear(dev, uci_br_ports);
		if (path_exists_rel(brport_p))
			return true;
	}
	return false;
}

static void add_bridge_port_words(const char *val, struct str_set *br_ports)
{
	char pbuf[256], *save = NULL;

	if (!val || !*val)
		return;
	snprintf(pbuf, sizeof(pbuf), "%s", val);
	for (char *tok = strtok_r(pbuf, " \t,\r\n", &save);
	     tok != NULL;
	     tok = strtok_r(NULL, " \t,\r\n", &save)) {
		char tbase[32], *col;

		snprintf(tbase, sizeof(tbase), "%s", tok);
		col = strchr(tbase, ':');
		if (col)
			*col = '\0';
		strip_vlan_or_link(tbase, tbase, sizeof(tbase));
		if (tbase[0] && !is_pon_port_name(tbase))
			set_add(br_ports, tbase);
	}
}

static void collect_uci_bridge_ports(const struct zc_uci_doc *net_doc,
				     struct str_set *br_ports)
{
	if (!net_doc)
		return;
	for (const struct zc_uci_sec *s = net_doc->secs; s; s = s->next) {
		if (!s->type)
			continue;
		if (strcmp(s->type, "device") == 0) {
			const char *nm = zc_uci_get(s, "name", s->name);
			const char *dtype = zc_uci_get(s, "type", "");
			bool is_br = strcmp(dtype, "bridge") == 0 ||
				     (nm && strncmp(nm, "br-", 3) == 0);

			if (!is_br)
				continue;
			for (const struct zc_uci_opt *o = s->opts; o; o = o->next) {
				if (!strcmp(o->key, "ports") ||
				    !strcmp(o->key, "ifname"))
					add_bridge_port_words(o->val, br_ports);
			}
		} else if (strcmp(s->type, "interface") == 0 &&
			   strcmp(zc_uci_get(s, "type", ""), "bridge") == 0) {
			for (const struct zc_uci_opt *o = s->opts; o; o = o->next) {
				if (!strcmp(o->key, "ifname") ||
				    !strcmp(o->key, "device"))
					add_bridge_port_words(o->val, br_ports);
			}
		}
	}
}

static void resolve_phys_ports_recursive(const char *dev, bool is_dsa,
					 bool via_bridge, int depth,
					 const struct str_set *uci_br_ports,
					 struct str_set *out)
{
	char base[32], net_p[256], br_p[256], rel[384];
	bool is_br, is_brport;

	if (!dev || !*dev || depth > 6)
		return;

	snprintf(br_p, sizeof(br_p), "/sys/class/net/%s/bridge", dev);
	is_br = path_exists_rel(br_p);
	is_brport = is_dev_bridge_member(dev, uci_br_ports);

	if (via_bridge || is_brport) {
		/*
		 * Never promote Ethernet bridge slaves (or bridged Ethernet
		 * VLANs such as lan1.10 in br-lan) to WAN. Only bridged
		 * `pon` / `pon.<vid>` (including `vlan_filtering=1` single
		 * bridge `br-lan.<vid>` and Mode 3B L3-on-bridge) resolves
		 * to the optical `pon` port.
		 */
		strip_vlan_or_link(dev, base, sizeof(base));
		if (is_pon_port_name(base)) {
			set_add(out, base);
			return;
		}
		if (!is_br)
			return;
	}

	if (!via_bridge && !is_br && !is_brport) {
		if (is_eligible_wan_port(dev, is_dsa)) {
			set_add(out, dev);
			return;
		}
		strip_vlan_or_link(dev, base, sizeof(base));
		if (!is_dsa && is_pon_port_name(base)) {
			set_add(out, base);
			return;
		}
		if (strcmp(base, dev) != 0 &&
		    !is_dev_bridge_member(base, uci_br_ports) &&
		    is_eligible_wan_port(base, is_dsa)) {
			set_add(out, base);
			return;
		}
	}

	/* Walk /sys/class/net/<dev>/lower_* symlinks (PPPoE, VLAN, bridge, etc.) */
	snprintf(net_p, sizeof(net_p), "/sys/class/net/%s", dev);
	DIR *dir = opendir(zc_rel_path(net_p, rel, sizeof(rel)));
	if (dir) {
		struct dirent *de;
		while ((de = readdir(dir)) != NULL) {
			if (strncmp(de->d_name, "lower_", 6) == 0 && de->d_name[6])
				resolve_phys_ports_recursive(
					de->d_name + 6, is_dsa,
					via_bridge || is_br, depth + 1,
					uci_br_ports, out);
		}
		closedir(dir);
	}

	if (!via_bridge && !is_br && !is_brport) {
		strip_vlan_or_link(dev, base, sizeof(base));
		if (strcmp(base, dev) != 0 &&
		    !is_dev_bridge_member(base, uci_br_ports))
			resolve_phys_ports_recursive(base, is_dsa, false,
						     depth + 1, uci_br_ports,
						     out);
	}
}

static void extract_json_string_field(const char *json, const char *key,
				      struct str_set *out)
{
	char pat[64];
	const char *p;

	if (!json || !*json)
		return;
	snprintf(pat, sizeof(pat), "\"%s\"", key);
	p = strstr(json, pat);
	if (!p)
		return;
	p += strlen(pat);
	while (*p && (isspace((unsigned char)*p) || *p == ':'))
		p++;
	if (*p != '"')
		return;
	p++;
	char val[32];
	size_t w = 0;
	while (*p && *p != '"' && w + 1 < sizeof(val))
		val[w++] = *p++;
	val[w] = '\0';
	if (w > 0)
		set_add(out, val);
}

static void collect_uci_network_devs(const struct zc_uci_doc *net_doc,
				     const char *net_name,
				     struct str_set *cand_devs)
{
	const struct zc_uci_sec *ifc = zc_uci_find_named(net_doc, "interface", net_name);
	size_t start_cnt = cand_devs->count;

	if (ifc) {
		const char *proto = zc_uci_get(ifc, "proto", "");

		if (zc_uci_get_bool(ifc, "disabled", false) ||
		    !zc_uci_get_bool(ifc, "auto", true) ||
		    strcmp(proto, "none") == 0)
			return;
		for (const struct zc_uci_opt *o = ifc->opts; o; o = o->next) {
			if (!strcmp(o->key, "device") || !strcmp(o->key, "ifname"))
				set_add_words(cand_devs, o->val);
		}
	}

	/* Follow named `config device` sections matching collected device names */
	size_t end_cnt = cand_devs->count;
	for (size_t i = start_cnt; i < end_cnt; i++) {
		const char *dname = cand_devs->items[i];
		char dbase[32];

		strip_vlan_or_link(dname, dbase, sizeof(dbase));
		for (const struct zc_uci_sec *s = net_doc->secs; s; s = s->next) {
			if (strcmp(s->type, "device") != 0)
				continue;
			const char *nm = zc_uci_get(s, "name", s->name);
			if (!nm || (strcmp(nm, dname) != 0 && strcmp(nm, dbase) != 0))
				continue;
			const char *dtype = zc_uci_get(s, "type", "");
			bool dev_is_br = strcmp(dtype, "bridge") == 0 ||
					 strncmp(nm, "br-", 3) == 0;
			for (const struct zc_uci_opt *o = s->opts; o; o = o->next) {
				if (!strcmp(o->key, "ifname"))
					set_add_words(cand_devs, o->val);
				else if (!strcmp(o->key, "ports") && !dev_is_br)
					set_add_words(cand_devs, o->val);
				else if (!strcmp(o->key, "ports") && dev_is_br && o->val) {
					char pbuf[256], *save = NULL;

					snprintf(pbuf, sizeof(pbuf), "%s", o->val);
					for (char *tok = strtok_r(pbuf, " \t,\r\n", &save);
					     tok != NULL;
					     tok = strtok_r(NULL, " \t,\r\n", &save)) {
						char tbase[32], *col;

						snprintf(tbase, sizeof(tbase), "%s", tok);
						col = strchr(tbase, ':');
						if (col)
							*col = '\0';
						strip_vlan_or_link(tbase, tbase, sizeof(tbase));
						if (is_pon_port_name(tbase))
							set_add(cand_devs, tbase);
					}
				}
			}
		}
	}

	/*
	 * Query live netifd ubus status if not running under mock root. When
	 * netifd removes the interface during the call no reply comes: give up
	 * after 2 s (ubus waits 30 s) and take the interface as gone.
	 */
	if (!zc_root_prefix()[0] && access("/bin/ubus", X_OK) == 0) {
		char obj[64];
		struct zc_buf jb;

		snprintf(obj, sizeof(obj), "network.interface.%s", net_name);
		char *uargv[] = { "/bin/ubus", "-t", "2", "call", obj, "status", NULL };
		zc_buf_init(&jb, 512);
		if (zc_exec_capture(uargv, &jb) == 0 && jb.data) {
			extract_json_string_field(jb.data, "device", cand_devs);
			extract_json_string_field(jb.data, "l3_device", cand_devs);
		}
		zc_buf_free(&jb);
	}
}

static bool is_pon_l3_dev_name(const char *dev)
{
	if (!dev || !*dev)
		return false;
	if (strcmp(dev, "pon") == 0)
		return true;
	if (strncmp(dev, "pon.", 4) != 0 || !dev[4] || strlen(dev) >= 32)
		return false;
	if (!isdigit((unsigned char)dev[4]))
		return false;
	for (const char *p = dev + 4; *p; p++) {
		if (!isdigit((unsigned char)*p) && *p != '.')
			return false;
		if (*p == '.' && (*(p + 1) == '.' || *(p + 1) == '\0'))
			return false;
	}
	return true;
}

static bool has_active_l3_pon_wan(const struct zc_uci_doc *net_doc)
{
	if (!net_doc)
		return false;

	for (const struct zc_uci_sec *s = net_doc->secs; s; s = s->next) {
		const char *proto, *dev;
		char brport_p[256];

		if (!s->type || strcmp(s->type, "interface") != 0)
			continue;
		if (s->name && *s->name) {
			if (strcasecmp(s->name, "loopback") == 0 ||
			    strncasecmp(s->name, "lan", 3) == 0 ||
			    strncasecmp(s->name, "zte_iptv", 8) == 0 ||
			    strncasecmp(s->name, "iptv", 4) == 0 ||
			    strncasecmp(s->name, "tr069", 5) == 0 ||
			    strncasecmp(s->name, "voip", 4) == 0)
				continue;
		}

		proto = zc_uci_get(s, "proto", "");
		if (strcmp(proto, "pppoe") != 0 &&
		    strcmp(proto, "dhcp") != 0 &&
		    strcmp(proto, "static") != 0)
			continue;

		if (!zc_uci_get_bool(s, "auto", true) ||
		    zc_uci_get_bool(s, "disabled", false) ||
		    !zc_uci_get_bool(s, "defaultroute", true))
			continue;

		dev = zc_uci_get(s, "device", "");
		if (!*dev)
			dev = zc_uci_get(s, "ifname", "");
		if (!is_pon_l3_dev_name(dev))
			continue;

		snprintf(brport_p, sizeof(brport_p), "/sys/class/net/%s/brport", dev);
		if (path_exists_rel(brport_p))
			continue;

		return true;
	}
	return false;
}

static bool is_reserved_non_wan_net_name(const char *name)
{
	static const char * const prefixes[] = {
		"lan", "iptv", "zte_iptv", "tr069", "voip",
		"guest", "iot", "dmz", "docker", "wg", "ts", "zt",
		"tun", "tap",
	};

	if (!name || !*name || strcasecmp(name, "loopback") == 0)
		return true;
	for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
		if (strncasecmp(name, prefixes[i], strlen(prefixes[i])) == 0)
			return true;
	}
	return false;
}

/*
 * A PPPoE client interface is an uplink whatever its firewall zone, name or
 * defaultroute say. Its Ethernet port must be in the WAN role: the NPU adds
 * the PPPoE header only on WAN egress, and a LAN-to-LAN routed flow with a
 * PPPoE session is refused ("PPPoE LAN route is unsupported") and stays on
 * the CPU. A port that is still a bridge member is left alone by
 * resolve_phys_ports_recursive(), so br-lan never loses a port here.
 */
static void collect_pppoe_nets(const struct zc_uci_doc *net_doc,
			       struct str_set *wan_nets)
{
	if (!net_doc)
		return;
	for (const struct zc_uci_sec *s = net_doc->secs; s; s = s->next) {
		if (!s->type || strcmp(s->type, "interface") != 0 ||
		    !s->name || !*s->name)
			continue;
		if (strcmp(zc_uci_get(s, "proto", ""), "pppoe") != 0 ||
		    zc_uci_get_bool(s, "disabled", false))
			continue;
		set_add(wan_nets, s->name);
	}
}

static void collect_unzoned_l3_wan_nets(const struct zc_uci_doc *net_doc,
					const struct str_set *zoned_non_wan_nets,
					struct str_set *wan_nets)
{
	if (!net_doc)
		return;
	for (const struct zc_uci_sec *s = net_doc->secs; s; s = s->next) {
		const char *proto;

		if (!s->type || strcmp(s->type, "interface") != 0)
			continue;
		if (!s->name || !*s->name ||
		    is_reserved_non_wan_net_name(s->name) ||
		    set_contains(wan_nets, s->name) ||
		    (zoned_non_wan_nets &&
		     set_contains(zoned_non_wan_nets, s->name)))
			continue;
		if (strcmp(zc_uci_get(s, "type", ""), "bridge") == 0)
			continue;
		if (zc_uci_get_bool(s, "disabled", false) ||
		    !zc_uci_get_bool(s, "auto", true) ||
		    !zc_uci_get_bool(s, "defaultroute", true))
			continue;
		proto = zc_uci_get(s, "proto", "");
		if (strcmp(proto, "dhcp") != 0 &&
		    strcmp(proto, "dhcpv6") != 0 &&
		    strcmp(proto, "pppoe") != 0 &&
		    !(strcmp(proto, "static") == 0 &&
		      *zc_uci_get(s, "gateway", "") != '\0'))
			continue;
		set_add(wan_nets, s->name);
	}
}

void zc_collect_wan_phys_ports(struct zte_npu_wan_ports_req *req_out)
{
	struct zc_uci_doc fw_doc, net_doc = { .secs = NULL };
	struct str_set wan_nets = { .count = 0 };
	struct str_set zoned_non_wan_nets = { .count = 0 };
	struct str_set cand_devs = { .count = 0 };
	struct str_set uci_br_ports = { .count = 0 };
	struct str_set phys_ports = { .count = 0 };
	bool is_dsa = detect_dsa_topology();
	bool have_net_doc = false;

	memset(req_out, 0, sizeof(*req_out));
	req_out->version = ZTE_NPU_CTL_VERSION;
	req_out->op = ZTE_NPU_WAN_OP_SYNC;

	if (zc_uci_load("/etc/config/firewall", &fw_doc) == 0) {
		for (const struct zc_uci_sec *s = fw_doc.secs; s; s = s->next) {
			if (strcmp(s->type, "zone") != 0)
				continue;
			const char *zname = zc_uci_get(s, "name", "");
			bool masq = zc_uci_get_bool(s, "masq", false);
			if (strcmp(zname, "wan") != 0 && !masq) {
				for (const struct zc_uci_opt *o = s->opts; o; o = o->next) {
					if (!strcmp(o->key, "network"))
						set_add_words(&zoned_non_wan_nets, o->val);
				}
				continue;
			}
			for (const struct zc_uci_opt *o = s->opts; o; o = o->next) {
				if (!strcmp(o->key, "network"))
					set_add_words(&wan_nets, o->val);
				else if (!strcmp(o->key, "device"))
					set_add_words(&cand_devs, o->val);
			}
		}
		zc_uci_free(&fw_doc);
	}

	if (wan_nets.count == 0) {
		set_add(&wan_nets, "wan");
		set_add(&wan_nets, "wan6");
	}

	if (zc_uci_load("/etc/config/network", &net_doc) == 0) {
		have_net_doc = true;
		collect_uci_bridge_ports(&net_doc, &uci_br_ports);
		collect_unzoned_l3_wan_nets(&net_doc, &zoned_non_wan_nets,
					    &wan_nets);
		collect_pppoe_nets(&net_doc, &wan_nets);
		for (size_t i = 0; i < wan_nets.count; i++)
			collect_uci_network_devs(&net_doc, wan_nets.items[i], &cand_devs);
	}

	for (size_t i = 0; i < cand_devs.count; i++)
		resolve_phys_ports_recursive(cand_devs.items[i], is_dsa, false, 0,
					     &uci_br_ports, &phys_ports);

	/*
	 * Early-boot / unzoned L3 PON ONU fallback: keep `pon` registered during
	 * cold boot (before pppoe-wan or pon.<vid> appears in sysfs, or during
	 * O1..O4 optical registration) whenever UCI declares an active L3 PON
	 * WAN or an unresolved PPPoE upper device without any non-PON lower dev.
	 * Never falsely add `pon` when UCI only configures a non-PON device
	 * (such as an unplugged USB WAN `usb0`).
	 */
	if (!is_dsa && !set_contains(&phys_ports, "pon") &&
	    is_pon_port_name("pon") &&
	    path_exists_rel("/sys/class/net/pon") &&
	    !path_exists_rel("/sys/class/net/pon/brport")) {
		bool want_pon = have_net_doc && has_active_l3_pon_wan(&net_doc);

		if (!want_pon && phys_ports.count == 0 && cand_devs.count > 0 &&
		    !have_net_doc) {
			bool all_pppoe = true;
			for (size_t i = 0; i < cand_devs.count; i++) {
				char cp[256];
				if (is_pon_l3_dev_name(cand_devs.items[i])) {
					want_pon = true;
					break;
				}
				snprintf(cp, sizeof(cp), "/sys/class/net/%s",
					 cand_devs.items[i]);
				if (strncmp(cand_devs.items[i], "pppoe-", 6) != 0 ||
				    path_exists_rel(cp))
					all_pppoe = false;
			}
			if (all_pppoe)
				want_pon = true;
		}
		if (want_pon)
			set_add(&phys_ports, "pon");
	}

	if (have_net_doc)
		zc_uci_free(&net_doc);

	/*
	 * Rank online (carrier=1) WAN ports ahead of offline ports while
	 * retaining `pon` priority among equally ready ports:
	 *   0: online pon, 1: online USB/Ethernet, 2: offline pon, 3: offline USB/Ethernet.
	 */
	bool online_ports[32] = { false };
	for (size_t i = 0; i < phys_ports.count && i < 32U; i++) {
		char cp[256], rel[384];
		FILE *fp;

		snprintf(cp, sizeof(cp), "/sys/class/net/%s/carrier",
			 phys_ports.items[i]);
		fp = fopen(zc_rel_path(cp, rel, sizeof(rel)), "r");
		if (fp) {
			int ch = fgetc(fp);
			fclose(fp);
			online_ports[i] = (ch == '1');
		}
	}
	for (size_t pass = 0; pass < 4U; pass++) {
		for (size_t i = 0; i < phys_ports.count &&
		     req_out->count < ZTE_NPU_WAN_MAX_PORTS; i++) {
			bool is_pon = strcmp(phys_ports.items[i], "pon") == 0;
			size_t prio = (online_ports[i] ? 0U : 2U) +
				      (is_pon ? 0U : 1U);

			if (pass != prio)
				continue;
			snprintf(req_out->ifnames[req_out->count],
				 sizeof(req_out->ifnames[0]),
				 "%.15s", phys_ports.items[i]);
			req_out->count++;
		}
	}
}

int zx279133_wan_ports_main(int argc, char **argv)
{
	struct zte_npu_wan_ports_req req;
	int rc;

	if (argc >= 2 && strcmp(argv[1], "--status") == 0) {
		zc_collect_wan_phys_ports(&req);
		req.version = ZTE_NPU_CTL_VERSION;
		req.op = ZTE_NPU_WAN_OP_GET;
		rc = zc_npu_ctl_call(ZTE_NPU_CTL_IOC_SYNC_WAN_PORTS, &req, false);
		if (rc < 0) {
			fprintf(stderr, "zx279133-wan-ports: status failed: %s\n",
				strerror(-rc));
			return 1;
		}
		printf("configured=");
		for (uint32_t i = 0; i < req.count && i < ZTE_NPU_WAN_MAX_PORTS; i++)
			printf("%s%s", i ? "," : "", req.ifnames[i]);
		printf("\nactive=");
		for (uint32_t i = 0; i < req.active_count && i < ZTE_NPU_WAN_MAX_PORTS; i++)
			printf("%s%s", i ? "," : "", req.active_ifnames[i]);
		printf("\nhas_pon=%u\n", (unsigned int)req.has_pon_port);
		return 0;
	}

	zc_collect_wan_phys_ports(&req);
	{
		int fd = zc_npu_ctl_open(true);
		if (fd < 0) {
			/* Tolerate early boot when kmod-zte-fnoffload is not yet loaded */
			if (fd == -ENOENT || fd == -ENODEV || fd == -ENXIO)
				return 0;
			openlog("zx279133-wan-ports", LOG_PID, LOG_DAEMON);
			syslog(LOG_WARNING, "open ctl failed: %s", strerror(-fd));
			closelog();
			fprintf(stderr, "zx279133-wan-ports: open ctl failed: %s\n",
				strerror(-fd));
			return 1;
		}
		rc = zc_npu_ctl_ioctl(fd, ZTE_NPU_CTL_IOC_SYNC_WAN_PORTS, &req);
		if (rc == -EBUSY && req.count > 0 && !zc_root_prefix()[0]) {
			for (int wait_i = 0; wait_i < 10; wait_i++) {
				bool any_busy = false;

				for (uint32_t i = 0;
				     i < req.count && i < ZTE_NPU_WAN_MAX_PORTS;
				     i++) {
					if (!is_pon_port_name(req.ifnames[i]) &&
					    is_dev_bridge_member(req.ifnames[i], NULL)) {
						any_busy = true;
						break;
					}
				}
				if (!any_busy)
					break;
				usleep(20000);
			}
			rc = zc_npu_ctl_ioctl(fd, ZTE_NPU_CTL_IOC_SYNC_WAN_PORTS, &req);
		}
		if (rc == -EBUSY && req.count > 0) {
			struct zte_npu_wan_ports_req retry_req;
			uint32_t kept = 0;

			memset(&retry_req, 0, sizeof(retry_req));
			retry_req.version = ZTE_NPU_CTL_VERSION;
			retry_req.op = ZTE_NPU_WAN_OP_SYNC;
			for (uint32_t i = 0; i < req.count && i < ZTE_NPU_WAN_MAX_PORTS; i++) {
				if (!is_pon_port_name(req.ifnames[i]) &&
				    is_dev_bridge_member(req.ifnames[i], NULL)) {
					openlog("zx279133-wan-ports", LOG_PID, LOG_DAEMON);
					syslog(LOG_WARNING,
					       "skipping busy bridge member port %s",
					       req.ifnames[i]);
					closelog();
					continue;
				}
				snprintf(retry_req.ifnames[kept],
					 sizeof(retry_req.ifnames[0]),
					 "%.15s", req.ifnames[i]);
				kept++;
			}
			if (kept < req.count) {
				retry_req.count = kept;
				req = retry_req;
				rc = zc_npu_ctl_ioctl(fd, ZTE_NPU_CTL_IOC_SYNC_WAN_PORTS, &req);
			}
		}
		zc_npu_ctl_close(fd);
	}
	if (rc < 0) {
		char want[160];
		size_t pos = 0;

		want[0] = '\0';
		for (uint32_t i = 0; i < req.count && i < ZTE_NPU_WAN_MAX_PORTS; i++) {
			int n = snprintf(want + pos, sizeof(want) - pos, "%s%s",
					 i ? "," : "", req.ifnames[i]);
			if (n < 0 || (size_t)n >= sizeof(want) - pos)
				break;
			pos += (size_t)n;
		}
		openlog("zx279133-wan-ports", LOG_PID, LOG_DAEMON);
		syslog(LOG_WARNING, "sync [%s] failed: %s",
		       want[0] ? want : "none", strerror(-rc));
		closelog();
		fprintf(stderr, "zx279133-wan-ports: sync [%s] failed: %s\n",
			want[0] ? want : "none", strerror(-rc));
		return 1;
	}
	return 0;
}
