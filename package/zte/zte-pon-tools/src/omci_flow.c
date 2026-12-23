/* SPDX-License-Identifier: GPL-2.0-only */
#include "zte_pond.h"

#include <dirent.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>

static inline uint16_t flow_be16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static inline uint32_t flow_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void add_vid_unique(uint16_t *arr, uint8_t *cnt, uint8_t cap, uint16_t vid)
{
	uint8_t i;

	if (vid < 1U || vid > 4094U)
		return;
	for (i = 0; i < *cnt; i++) {
		if (arr[i] == vid)
			return;
	}
	if (*cnt < cap)
		arr[(*cnt)++] = vid;
}

bool zte_pon_vlan_subif_exists(const char *netdev, uint16_t vid)
{
	const char *root = getenv("ZTE_PON_SYS_NET_DIR");
	char path[256];
	struct stat st;

	if (!netdev || !*netdev || vid < 1U || vid > 4094U)
		return false;
	if (!root || !*root)
		root = "/sys/class/net";
	snprintf(path, sizeof(path), "%s/%s.%u", root, netdev, (unsigned int)vid);
	return stat(path, &st) == 0;
}

/* An address that makes the port an L3 interface.  fe80::/10 is link-local:
 * every port has one as soon as it is up, so it does not count. */
static bool pon_addr_is_l3(const struct sockaddr *sa)
{
	if (sa->sa_family == AF_INET)
		return true;
	if (sa->sa_family == AF_INET6) {
		const uint8_t *a6 = ((const struct sockaddr_in6 *)sa)->
			sin6_addr.s6_addr;

		return a6[0] != 0xfeU || (a6[1] & 0xc0U) != 0x80U;
	}
	return false;
}

/*
 * True when the bare PON port has a consumer of its own: it is a bridge
 * member or carries an L3 address.
 */
static bool pon_bare_port_in_use(const char *netdev)
{
	const char *root = getenv("ZTE_PON_SYS_NET_DIR");
	char path[256];
	struct stat st;
	struct ifaddrs *ifa, *cur;
	bool in_use = false;

	if (!netdev || !*netdev)
		return false;
	if (!root || !*root)
		root = "/sys/class/net";
	snprintf(path, sizeof(path), "%s/%s/brport", root, netdev);
	if (stat(path, &st) == 0)
		return true;

	if (getifaddrs(&ifa) != 0)
		return false;
	for (cur = ifa; cur && !in_use; cur = cur->ifa_next) {
		if (cur->ifa_addr && cur->ifa_name &&
		    !strcmp(cur->ifa_name, netdev))
			in_use = pon_addr_is_l3(cur->ifa_addr);
	}
	freeifaddrs(ifa);
	return in_use;
}

static uint32_t subif_hash(const char *netdev)
{
	const char *root = getenv("ZTE_PON_SYS_NET_DIR");
	char prefix[32];
	size_t plen;
	DIR *dir;
	struct dirent *de;
	uint32_t h = 2166136261U;

	if (!netdev || !*netdev)
		return h;
	if (!root || !*root)
		root = "/sys/class/net";
	snprintf(prefix, sizeof(prefix), "%s.", netdev);
	plen = strlen(prefix);

	dir = opendir(root);
	if (!dir)
		return h;
	while ((de = readdir(dir)) != NULL) {
		if (strncmp(de->d_name, prefix, plen) == 0) {
			unsigned long v = strtoul(de->d_name + plen, NULL, 10);

			if (v >= 1UL && v <= 4094UL) {
				h ^= (uint32_t)v;
				h *= 16777619U;
			}
		}
	}
	closedir(dir);
	return h;
}

uint32_t zte_pon_scan_subif_hash(const char *netdev)
{
	uint32_t h = subif_hash(netdev);

	/*
	 * The bare port gates multicast flows the same way sub-interfaces do
	 * (zte_pon_mc_flow_in_use()), so it has to retrigger the datapath
	 * push too.  The salt stays outside the 1..4094 VID range.
	 */
	if (pon_bare_port_in_use(netdev)) {
		h ^= 0x5a5aU;
		h *= 16777619U;
	}
	return h;
}

/*
 * True when @netdev has a VLAN sub-interface whose VID is missing from @vids.
 */
static bool subif_vid_unlisted(const char *netdev, const uint16_t *vids,
			       uint8_t nvids)
{
	const char *root = getenv("ZTE_PON_SYS_NET_DIR");
	char prefix[32];
	size_t plen;
	DIR *dir;
	struct dirent *de;
	bool found = false;

	if (!netdev || !*netdev)
		return false;
	if (!root || !*root)
		root = "/sys/class/net";
	snprintf(prefix, sizeof(prefix), "%s.", netdev);
	plen = strlen(prefix);

	dir = opendir(root);
	if (!dir)
		return false;
	while (!found && (de = readdir(dir)) != NULL) {
		char *tail;
		unsigned long v;
		uint8_t i;

		if (strncmp(de->d_name, prefix, plen) != 0)
			continue;
		v = strtoul(de->d_name + plen, &tail, 10);
		if (tail == de->d_name + plen || *tail != '\0' ||
		    v < 1UL || v > 4094UL)
			continue;
		for (i = 0; i < nvids; i++) {
			if (vids[i] == (uint16_t)v)
				break;
		}
		found = i >= nvids;
	}
	closedir(dir);
	return found;
}

/*
 * True when any non-loopback interface holds an active IPv4 multicast group
 * outside 224.0.0.0/24 (link-local control / mDNS) and excluding SSDP
 * (239.255.255.250). Covers IPTV setups whose multicast GEM has no explicit
 * MVLAN and shares a VLAN with a unicast flow (e.g. IPTV PPPoE/IPoE on the
 * same VID).
 */
static bool host_has_active_mcast_group(void)
{
	const char *path = getenv("ZTE_PON_PROC_IGMP");
	FILE *fp;
	char line[256];
	bool in_lo = false;

	if (!path || !*path)
		path = "/proc/net/igmp";
	fp = fopen(path, "r");
	if (!fp)
		return false;

	while (fgets(line, sizeof(line), fp) != NULL) {
		unsigned int idx;
		char ifname[64];

		if (line[0] != '\t' && line[0] != ' ') {
			if (sscanf(line, "%u %63s", &idx, ifname) == 2)
				in_lo = (strcmp(ifname, "lo") == 0);
			continue;
		}
		if (in_lo)
			continue;

		{
			char hex[16];
			unsigned long raw;
			uint32_t ip;

			if (sscanf(line, " %15[0-9A-Fa-f]", hex) != 1 ||
			    strlen(hex) != 8)
				continue;
			raw = strtoul(hex, NULL, 16);
			ip = ntohl((uint32_t)raw);
			if ((ip & 0xF0000000U) != 0xE0000000U)
				continue;
			/* Skip 224.0.0.0/24 link-local & 239.255.255.250 SSDP. */
			if ((ip & 0xFFFFFF00U) == 0xE0000000U ||
			    ip == 0xEFFFFFFAU)
				continue;
			fclose(fp);
			return true;
		}
	}
	fclose(fp);
	return false;
}

/*
 * Whether the host has an interface that receives downstream multicast of @f.
 */
bool zte_pon_mc_flow_in_use(const struct zte_pond_ctx *ctx,
			    const struct zte_pon_flow *f)
{
	const char *netdev = ctx->cfg.netdev;

	/* EPON takes no XGMAC GEM CAM from this flow list. */
	if (!f->multicast || zte_mode_is_epon(ctx->cfg.pon_mode))
		return true;

	/* pon.main.mcast_gem = on / off overrides the consumer rule below. */
	if (ctx->cfg.mcast_gem == ZTE_MCAST_GEM_ON)
		return true;
	if (ctx->cfg.mcast_gem == ZTE_MCAST_GEM_OFF)
		return false;

	/*
	 * The kernel programs the XGMAC GEM CAM per GEM port: one applied flow
	 * of a GEM admits every frame of that GEM, and frames no VLAN
	 * sub-interface claims are punted to the CPU one interrupt at a time.
	 * An OLT that broadcasts IPTV on a multicast GEM port to every ONU of a
	 * model profile therefore loads the CPU of ONTs without IPTV.  A
	 * multicast flow is applied only when the host has an interface to
	 * receive it.
	 *
	 * The kernel hands a frame to pon.<uni_vid> after its VLAN action, or
	 * untouched to pon.<ani_vid> when that sub-interface exists.
	 */
	if (zte_pon_vlan_subif_exists(netdev, f->uni_vid) ||
	    zte_pon_vlan_subif_exists(netdev, f->ani_vid))
		return true;

	/*
	 * Tagged frames of an idle VLAN still reach the bare port's stack (the
	 * kernel strips the tag), so a bare port in use consumes anything.  So
	 * does ZTE_PON_VLAN_UNTAGGED, which lands on the bare port only.
	 */
	if (pon_bare_port_in_use(netdev))
		return true;

	/*
	 * Admit untagged/unspec multicast/broadcast GEMs (0x0ffd / 0x0ffe)
	 * strictly when attached to a ZWRT-FTTR mini-OLT so carrier ISP OLTs
	 * retain full IPTV storm filtering.
	 */
	if ((f->uni_vid == ZTE_PON_VLAN_UNTAGGED ||
	     f->uni_vid == ZTE_PON_VLAN_UNSPEC) &&
	    strncmp(ctx->olt_equipment_id, "ZWRT-FTTR", 9) == 0)
		return true;

	/*
	 * An unspecified MVLAN keeps the wire VID: any VLAN sub-interface that
	 * no unicast flow feeds belongs to this GEM.  If IPTV shares a VID
	 * with a unicast flow (e.g. IPTV PPPoE + multicast on VLAN 42), admit
	 * the GEM once the host has an active non-link-local IGMP group (or
	 * when the user sets pon.main.mcast_gem=on).
	 */
	if (f->uni_vid == ZTE_PON_VLAN_UNSPEC) {
		if (subif_vid_unlisted(netdev, ctx->unicast_vids,
				       ctx->unicast_vid_cnt))
			return true;
		return host_has_active_mcast_group();
	}
	return false;
}

static const char *mcast_gem_to_str(uint8_t val)
{
	switch (val) {
	case ZTE_MCAST_GEM_ON:
		return "on";
	case ZTE_MCAST_GEM_OFF:
		return "off";
	default:
		return "auto";
	}
}

struct ext_vlan_map {
	uint16_t uni_vid;
	uint16_t ani_vid;
	uint8_t vlan_act;
	uint8_t flt_pbit_mask;
	uint8_t ani_pbit_mask;
	uint8_t flt_ethertype;
	bool wildcard_tagged;
	bool from_untagged_uni;
};

/*
 * ITU-T G.988 Table 9.3.11-1 (ME 84 VLAN Tagging Filter Data Forward operation):
 * Determine whether untagged frames are bridged (Action a) vs discarded (Action c).
 *   0x00          : bridge untagged
 *   0x01 .. 0x14  : odd = bridge (a), even = discard (c) (e.g. 0x04/0x10 discard)
 *   0x15          : discard untagged (tagged bridge without investigation)
 *   0x16 .. 0x21  : even = bridge (a), odd = discard (c)
 */
static bool me84_allows_untagged(uint8_t fwd_op)
{
	if (fwd_op == 0x00U)
		return true;
	if (fwd_op <= 0x14U)
		return (fwd_op & 1U) != 0U;
	if (fwd_op == 0x15U)
		return false;
	if (fwd_op <= 0x21U)
		return (fwd_op & 1U) == 0U;
	return false;
}

/*
 * ITU-T G.988 Table 9.3.11-1 (ME 84 Forward operation) for tagged frames:
 *   0x01                      : Action (c) — discard ALL tagged frames
 *   0x00, 0x02, 0x15          : Action (a) — bridge ALL tagged frames (no VID check)
 *   0x07..0x0a,0x11,0x12,
 *   0x18,0x19,0x1e,0x1f       : P-bit investigation only (no VID filter)
 *   0x05, 0x06, 0x0d, 0x0e    : Action (g) — negative VID/TCI filter (discard match)
 *   0x03, 0x04, 0x0b, 0x0c,
 *   0x0f, 0x10, 0x13, 0x14,
 *   0x16, 0x17, 0x1a, 0x1b,
 *   0x1c, 0x1d, 0x20, 0x21    : Action (b/h/j/k) — positive VID/TCI whitelist
 */
static bool me84_allows_tagged_vid(bool has_vf, uint8_t fwd_op,
				   const uint16_t *vf_vids, uint8_t vf_cnt,
				   uint16_t vid)
{
	uint8_t vi;
	bool in_list = false;

	if (fwd_op == 0x01U)
		return false;
	if (!has_vf)
		return true;
	if (fwd_op == 0x00U || fwd_op == 0x02U || fwd_op == 0x15U)
		return true;

	switch (fwd_op) {
	case 0x07U:
	case 0x08U:
	case 0x09U:
	case 0x0aU:
	case 0x11U:
	case 0x12U:
	case 0x18U:
	case 0x19U:
	case 0x1eU:
	case 0x1fU:
		return true;
	case 0x05U:
	case 0x06U:
	case 0x0dU:
	case 0x0eU:
		for (vi = 0; vi < vf_cnt; vi++) {
			if (vf_vids[vi] == vid)
				return false;
		}
		return true;
	case 0x03U:
	case 0x04U:
	case 0x0bU:
	case 0x0cU:
	case 0x0fU:
	case 0x10U:
	case 0x13U:
	case 0x14U:
	case 0x16U:
	case 0x17U:
	case 0x1aU:
	case 0x1bU:
	case 0x1cU:
	case 0x1dU:
	case 0x20U:
	case 0x21U:
		for (vi = 0; vi < vf_cnt; vi++) {
			if (vf_vids[vi] == vid) {
				in_list = true;
				break;
			}
		}
		return in_list;
	default:
		return false;
	}
}

static size_t parse_me171_rules(const struct zte_pond_ctx *ctx,
				const struct zte_omci_table *tbl,
				struct ext_vlan_map *out, size_t cap)
{
	size_t i, n = 0;

	if (!tbl)
		return 0;

	for (i = 0; i < tbl->row_count; i++) {
		const uint8_t *row = tbl->rows[i].data;
		uint32_t w0, w1, w2, w3;
		uint8_t flt_out_prio, flt_in_prio, flt_et, rm_tags;
		uint8_t trt_out_prio, trt_in_prio;
		uint16_t flt_in_vid, trt_out_vid, trt_in_vid;
		struct ext_vlan_map m;
		size_t k;
		bool dup = false;

		if (tbl->rows[i].data_len != 16U)
			continue;

		w0 = flow_be32(&row[0]);
		w1 = flow_be32(&row[4]);
		w2 = flow_be32(&row[8]);
		w3 = flow_be32(&row[12]);

		flt_out_prio = (uint8_t)((w0 >> 28) & 0xfU);
		flt_in_prio  = (uint8_t)((w1 >> 28) & 0xfU);
		flt_in_vid   = (uint16_t)((w1 >> 15) & 0x1fffU);
		flt_et       = (uint8_t)(w1 & 0xfU);
		rm_tags      = (uint8_t)((w2 >> 30) & 0x3U);
		trt_out_prio = (uint8_t)((w2 >> 16) & 0xfU);
		trt_out_vid  = (uint16_t)((w2 >> 3) & 0x1fffU);
		trt_in_prio  = (uint8_t)((w3 >> 16) & 0xfU);
		trt_in_vid   = (uint16_t)((w3 >> 3) & 0x1fffU);

		/* Skip explicit discard rules (rm_tags == 3) and double-tag default catch-alls */
		if (rm_tags == 3U)
			continue;
		if (flt_out_prio != 15U)
			continue;

		memset(&m, 0, sizeof(m));
		m.flt_pbit_mask = (flt_in_prio <= 7U) ?
				  (uint8_t)(1U << flt_in_prio) : 0xffU;
		m.ani_pbit_mask = m.flt_pbit_mask;
		m.flt_ethertype = flt_et;

		if (flt_in_prio == 15U) {
			/* Untagged UNI rule */
			uint16_t target_v = (trt_in_prio != 15U) ? trt_in_vid :
					    ((trt_out_prio != 15U) ? trt_out_vid : 0U);

			m.from_untagged_uni = true;
			if (rm_tags == 0U && trt_in_prio == 15U && trt_out_prio == 15U) {
				/* Transparent untagged -> untagged pass-through */
				m.uni_vid = ZTE_PON_VLAN_UNTAGGED;
				m.ani_vid = ZTE_PON_VLAN_UNTAGGED;
				m.vlan_act = ZTE_PON_VLAN_PASS;
				m.flt_pbit_mask = 0xffU;
				m.ani_pbit_mask = 0xffU;
			} else if (rm_tags == 0U && target_v >= 1U && target_v <= 4094U) {
				if (trt_in_prio <= 7U)
					m.ani_pbit_mask = (uint8_t)(1U << trt_in_prio);
				else if (trt_out_prio <= 7U)
					m.ani_pbit_mask = (uint8_t)(1U << trt_out_prio);
				else
					m.ani_pbit_mask = 0xffU;

				if (zte_pon_vlan_subif_exists(ctx->cfg.netdev, target_v)) {
					m.uni_vid = target_v;
					m.ani_vid = target_v;
					m.vlan_act = ZTE_PON_VLAN_PASS;
				} else {
					m.uni_vid = ZTE_PON_VLAN_UNTAGGED;
					m.ani_vid = target_v;
					m.vlan_act = ZTE_PON_VLAN_PUSH_ANI;
				}
			} else {
				continue;
			}
		} else if (flt_in_prio == 14U || flt_in_vid == 4096U) {
			/*
			 * Wildcard single-tagged rule (flt_in_vid == 4096 "do not filter"
			 * or G.988 non-discard default single-tag rule flt_in_prio == 14).
			 * Transparent pass-through expands against ANI ME 84 VLAN lists.
			 */
			bool is_transparent =
				(rm_tags == 0U && trt_in_prio == 15U && trt_out_prio == 15U) ||
				(rm_tags == 1U && trt_in_prio != 15U && trt_out_prio == 15U &&
				 (trt_in_vid == 4096U || trt_in_vid == 4097U)) ||
				(rm_tags == 1U && trt_out_prio != 15U && trt_in_prio == 15U &&
				 (trt_out_vid == 4096U || trt_out_vid == 4097U));

			if (is_transparent) {
				if (trt_in_prio <= 7U)
					m.ani_pbit_mask = (uint8_t)(1U << trt_in_prio);
				else if (trt_out_prio <= 7U)
					m.ani_pbit_mask = (uint8_t)(1U << trt_out_prio);
				m.uni_vid = ZTE_PON_VLAN_UNSPEC;
				m.ani_vid = ZTE_PON_VLAN_UNSPEC;
				m.vlan_act = ZTE_PON_VLAN_PASS;
				m.wildcard_tagged = true;
			} else {
				continue;
			}
		} else if (flt_in_vid >= 1U && flt_in_vid <= 4094U) {
			/* Single-tagged UNI rule (VID = flt_in_vid) */
			uint16_t u = flt_in_vid;
			uint16_t a = u;

			if (rm_tags == 1U && trt_in_prio != 15U) {
				if (trt_in_vid >= 1U && trt_in_vid <= 4094U)
					a = trt_in_vid;
				else if (trt_in_vid == 4096U || trt_in_vid == 4097U)
					a = u;
				else
					continue;
				if (trt_in_prio <= 7U)
					m.ani_pbit_mask = (uint8_t)(1U << trt_in_prio);
			} else if (rm_tags == 1U && trt_out_prio != 15U) {
				if (trt_out_vid >= 1U && trt_out_vid <= 4094U)
					a = trt_out_vid;
				else if (trt_out_vid == 4096U || trt_out_vid == 4097U)
					a = u;
				else
					continue;
				if (trt_out_prio <= 7U)
					m.ani_pbit_mask = (uint8_t)(1U << trt_out_prio);
			} else if (rm_tags == 1U && trt_in_prio == 15U && trt_out_prio == 15U) {
				/* Strip single tag -> untagged ANI */
				m.uni_vid = u;
				m.ani_vid = ZTE_PON_VLAN_UNTAGGED;
				m.vlan_act = ZTE_PON_VLAN_PASS;
				goto dedup_rule;
			} else if (rm_tags == 0U && trt_in_prio == 15U && trt_out_prio == 15U) {
				a = u;
			} else {
				continue;
			}

			m.uni_vid = u;
			m.ani_vid = a;
			m.vlan_act = (u == a) ? ZTE_PON_VLAN_PASS : ZTE_PON_VLAN_TRANSLATE;
		} else {
			continue;
		}

dedup_rule:
		for (k = 0; k < n; k++) {
			if (out[k].uni_vid == m.uni_vid &&
			    out[k].ani_vid == m.ani_vid &&
			    out[k].vlan_act == m.vlan_act &&
			    out[k].wildcard_tagged == m.wildcard_tagged &&
			    out[k].from_untagged_uni == m.from_untagged_uni) {
				out[k].flt_pbit_mask |= m.flt_pbit_mask;
				out[k].ani_pbit_mask |= m.ani_pbit_mask;
				dup = true;
				break;
			}
		}
		if (!dup && n < cap)
			out[n++] = m;
	}

	return n;
}

static void add_resolved_flow(struct zte_pon_flow *flows, uint32_t *cnt,
			      struct zte_pon_flow f)
{
	uint32_t i;

	for (i = 0; i < *cnt; i++) {
		if (flows[i].multicast == f.multicast &&
		    flows[i].alloc_id == f.alloc_id &&
		    flows[i].gem_id == f.gem_id &&
		    flows[i].uni_vid == f.uni_vid &&
		    flows[i].ani_vid == f.ani_vid &&
		    flows[i].vlan_act == f.vlan_act) {
			flows[i].pbit_mask |= f.pbit_mask;
			flows[i].aes_enable |= f.aes_enable;
			return;
		}
	}
	if (*cnt < ZTE_PON_MAX_FLOWS)
		flows[(*cnt)++] = f;
}

struct mc_iwtp_entry {
	uint16_t eid;
	uint16_t gem;
	bool bound_171;
};

struct mc_acl_rule {
	uint16_t gem;
	uint16_t mvlan;
};

struct mc_prof_info {
	uint16_t eid;
	uint16_t up_vid;
	uint8_t up_tag_ctrl;
	uint8_t dn_tag_ctrl;
	uint16_t dn_vid;
	struct mc_acl_rule acls[32];
	size_t nacl;
};

struct mc_sub_info {
	uint16_t eid;
	uint8_t me_type;
	uint16_t prof_eids[16];
	size_t nprof;
};

struct bridge_171_map {
	uint16_t bridge_id;
	uint16_t uni_vid;
	uint16_t ani_vid;
	uint8_t vlan_act;
	uint8_t flt_pbit_mask;
};

static void add_mc_iwtp_unique(struct mc_iwtp_entry *list, size_t *cnt,
			       size_t cap, uint16_t eid, uint16_t gem)
{
	size_t idx;

	if (gem == 0U || gem == 0xffffU)
		return;
	for (idx = 0; idx < *cnt; idx++) {
		if (list[idx].gem == gem &&
		    (list[idx].eid == eid || eid == 0U))
			return;
		if (list[idx].gem == gem && list[idx].eid == 0U && eid != 0U) {
			list[idx].eid = eid;
			return;
		}
	}
	if (*cnt < cap) {
		list[*cnt].eid = eid;
		list[*cnt].gem = gem;
		list[*cnt].bound_171 = false;
		(*cnt)++;
	}
}

static void parse_me309_acl_table(const struct zte_omci_table *tbl,
				  struct mc_prof_info *prof,
				  struct mc_iwtp_entry *mc_iwtps, size_t *nmc,
				  uint16_t *mcast_vids, uint8_t *mcast_vid_cnt)
{
	size_t r, a;

	if (!tbl)
		return;
	for (r = 0; r < tbl->row_count; r++) {
		const uint8_t *d = tbl->rows[r].data;
		uint8_t row_part;
		uint16_t gem, mvlan;
		bool dup = false;

		if (tbl->rows[r].data_len < 6U)
			continue;
		/*
		 * ITU-T G.988 §9.3.27 ME 309 Dynamic/Static ACL table (24B):
		 *   byte 0 [5:3] = row part ID (0=part 0 carrying GEM+VID; 1/2=IPv6 parts)
		 *   bytes 2..3   = GEM port-ID
		 *   bytes 4..5   = VLAN ID (12-bit MVLAN)
		 */
		row_part = (uint8_t)((d[0] >> 3) & 0x07U);
		if (row_part != 0U)
			continue;
		gem = flow_be16(&d[2]);
		if (gem == 0xffffU)
			gem = 0U;
		mvlan = flow_be16(&d[4]) & 0x0fffU;
		if (mvlan < 1U || mvlan > 4094U)
			mvlan = ZTE_PON_VLAN_UNSPEC;
		else
			add_vid_unique(mcast_vids, mcast_vid_cnt, 16U, mvlan);

		if (gem > 0U)
			add_mc_iwtp_unique(mc_iwtps, nmc, 32U, 0U, gem);

		if (gem == 0U && mvlan == ZTE_PON_VLAN_UNSPEC)
			continue;
		for (a = 0; a < prof->nacl; a++) {
			if (prof->acls[a].gem == gem && prof->acls[a].mvlan == mvlan) {
				dup = true;
				break;
			}
		}
		if (!dup && prof->nacl < 32U) {
			prof->acls[prof->nacl].gem = gem;
			prof->acls[prof->nacl].mvlan = mvlan;
			prof->nacl++;
		}
	}
}

static bool has_mc_flow_for_ani(const struct zte_pon_flow *flows, uint32_t cnt,
				uint16_t gem, uint16_t ani_vid)
{
	uint32_t idx;

	for (idx = 0; idx < cnt; idx++) {
		if (flows[idx].multicast &&
		    flows[idx].gem_id == gem &&
		    flows[idx].ani_vid == ani_vid)
			return true;
	}
	return false;
}

static void emit_mc_mvlan_flow(const struct zte_pond_ctx *ctx,
			       struct zte_pon_flow *out_flows, uint32_t *nflows,
			       uint16_t gem, uint16_t mvlan,
			       const struct mc_prof_info *prof,
			       const struct bridge_171_map *b171, size_t nb171,
			       bool has_bridge, uint16_t bridge_id)
{
	struct zte_pon_flow f;

	if (mvlan < 1U || mvlan > 4094U)
		return;

	memset(&f, 0, sizeof(f));
	f.alloc_id = 0;
	f.gem_id = gem;
	f.ani_vid = mvlan;
	f.uni_vid = mvlan;
	f.pbit_mask = 0xffU;
	f.vlan_act = ZTE_PON_VLAN_PASS;
	f.multicast = 1U;
	f.aes_enable = 0;

	/*
	 * ITU-T G.988 §9.3.27 ME 309 Attr 16 Downstream IGMP & multicast TCI:
	 *   0 = pass unchanged
	 *   1 = strip outer VLAN tag
	 *   2 = add tag (not applicable to single-tag MVLAN->UNI)
	 *   3/4/5 = replace outer TCI/VID with dn_vid
	 */
	if (prof && prof->dn_tag_ctrl == 1U) {
		if (!zte_pon_vlan_subif_exists(ctx->cfg.netdev, mvlan)) {
			f.uni_vid = ZTE_PON_VLAN_UNTAGGED;
			f.vlan_act = ZTE_PON_VLAN_PUSH_ANI;
		}
	} else if (prof &&
		   (prof->dn_tag_ctrl == 3U || prof->dn_tag_ctrl == 4U ||
		    prof->dn_tag_ctrl == 5U) &&
		   prof->dn_vid >= 1U && prof->dn_vid <= 4094U) {
		f.uni_vid = prof->dn_vid;
		f.vlan_act = (f.uni_vid == mvlan) ?
			     ZTE_PON_VLAN_PASS : ZTE_PON_VLAN_TRANSLATE;
	} else {
		/* Cross-reference ME 171 if OLT left ME 309 attr 16 in pass mode */
		size_t r;
		bool matched = false;

		for (r = 0; r < nb171; r++) {
			if (has_bridge && b171[r].bridge_id != bridge_id)
				continue;
			if (b171[r].ani_vid == mvlan &&
			    b171[r].vlan_act != ZTE_PON_VLAN_PASS) {
				f.uni_vid = b171[r].uni_vid;
				f.vlan_act = b171[r].vlan_act;
				matched = true;
				break;
			}
		}
		if (!matched && has_bridge) {
			for (r = 0; r < nb171; r++) {
				if (b171[r].ani_vid == mvlan &&
				    b171[r].vlan_act != ZTE_PON_VLAN_PASS) {
					f.uni_vid = b171[r].uni_vid;
					f.vlan_act = b171[r].vlan_act;
					break;
				}
			}
		}
	}

	if (f.vlan_act == ZTE_PON_VLAN_PASS &&
	    has_mc_flow_for_ani(out_flows, *nflows, gem, mvlan))
		return;
	add_resolved_flow(out_flows, nflows, f);
}

struct bp_info {
	uint16_t bp_eid;
	uint16_t bridge_id;
	uint8_t tp_type;
	uint16_t tp_ptr;
	uint16_t vf_vids[12];
	uint8_t vf_cnt;
	bool has_vf;
	uint8_t vf_fwd_op;
	bool bound_171;
};

static bool bp_is_ani(const struct bp_info *bp)
{
	return bp->tp_type == 3U || bp->tp_type == 5U || bp->tp_type == 6U;
}

static const struct bp_info *find_ani_bp(const struct bp_info *bps, size_t nbp,
					 uint8_t tp_type, uint16_t tp_ptr)
{
	size_t k;

	for (k = 0; k < nbp; k++) {
		if (bps[k].tp_type == tp_type && bps[k].tp_ptr == tp_ptr)
			return &bps[k];
	}
	return NULL;
}

static bool bridge_uni_untagged_only(const struct bp_info *bps, size_t nbp,
				     uint16_t bridge_id)
{
	size_t u;
	bool saw_uni = false;

	for (u = 0; u < nbp; u++) {
		if (bps[u].bridge_id != bridge_id || bp_is_ani(&bps[u]))
			continue;
		saw_uni = true;
		if (!bps[u].has_vf || bps[u].vf_fwd_op != 0x01U ||
		    !me84_allows_untagged(bps[u].vf_fwd_op))
			return false;
	}
	return saw_uni;
}

/*
 * Validate and expand an ME 171 rule against both UNI and ANI MAC Bridge Port
 * ME 84 filters (ITU-T G.988 §9.3.11 / Figure 9.3.13-1).
 *
 * On Huawei MA5800 XG-PON OLTs (Issue #181 / #98 / #124), untagged PPPoE lines
 * frequently attach ME 84 {fwd_op=0x01, vids=[]} ("bridge untagged, discard ALL
 * tagged") to the PPTP Ethernet UNI Bridge Port while leaving the Internet
 * Mapper's ANI Bridge Port without ME 84 (has_vf=false), alongside an ME 171
 * default untagged->VID 1 rule on PPTP UNI. Checking only the ANI Bridge Port
 * missed the UNI Bridge Port's fwd_op=0x01 and wrongly emitted PUSH_ANI 1.
 * When an untagged-origin ME 171 tag rule is rejected by UNI/ANI ME 84 on an
 * untagged-admitting unicast port without a positive VID whitelist, downgrade
 * it to transparent untagged PASS (with full 0xff pbit eligibility).
 */
static uint8_t expand_me171_map(const struct ext_vlan_map *map,
				const struct bp_info *uni_bp,
				const struct bp_info *ani_bp,
				uint16_t exp_uni[12], uint16_t exp_ani[12],
				uint8_t exp_act[12], uint8_t exp_pbit[12])
{
	uint8_t nexp = 0, ei;
	bool uni_has_vf = uni_bp && uni_bp->has_vf;
	bool ani_has_vf = ani_bp && ani_bp->has_vf;

	if (map->wildcard_tagged) {
		if (uni_has_vf && uni_bp->vf_fwd_op == 0x01U)
			return 0;
		if (ani_has_vf && ani_bp->vf_fwd_op == 0x01U)
			return 0;

		if (ani_has_vf && ani_bp->vf_cnt > 0U) {
			for (ei = 0; ei < ani_bp->vf_cnt && nexp < 12U; ei++) {
				uint16_t vid = ani_bp->vf_vids[ei];

				if (!me84_allows_tagged_vid(ani_bp->has_vf,
							    ani_bp->vf_fwd_op,
							    ani_bp->vf_vids,
							    ani_bp->vf_cnt, vid))
					continue;
				if (uni_has_vf &&
				    !me84_allows_tagged_vid(uni_bp->has_vf,
							    uni_bp->vf_fwd_op,
							    uni_bp->vf_vids,
							    uni_bp->vf_cnt, vid))
					continue;
				exp_uni[nexp] = vid;
				exp_ani[nexp] = vid;
				exp_act[nexp] = ZTE_PON_VLAN_PASS;
				exp_pbit[nexp] = map->ani_pbit_mask;
				nexp++;
			}
		} else if (uni_has_vf && uni_bp->vf_cnt > 0U) {
			for (ei = 0; ei < uni_bp->vf_cnt && nexp < 12U; ei++) {
				uint16_t vid = uni_bp->vf_vids[ei];

				if (!me84_allows_tagged_vid(uni_bp->has_vf,
							    uni_bp->vf_fwd_op,
							    uni_bp->vf_vids,
							    uni_bp->vf_cnt, vid))
					continue;
				if (ani_has_vf &&
				    !me84_allows_tagged_vid(ani_bp->has_vf,
							    ani_bp->vf_fwd_op,
							    ani_bp->vf_vids,
							    ani_bp->vf_cnt, vid))
					continue;
				exp_uni[nexp] = vid;
				exp_ani[nexp] = vid;
				exp_act[nexp] = ZTE_PON_VLAN_PASS;
				exp_pbit[nexp] = map->ani_pbit_mask;
				nexp++;
			}
		} else if ((!ani_has_vf ||
			    me84_allows_tagged_vid(ani_bp->has_vf,
						   ani_bp->vf_fwd_op,
						   ani_bp->vf_vids,
						   ani_bp->vf_cnt, 1U)) &&
			   (!uni_has_vf ||
			    me84_allows_tagged_vid(uni_bp->has_vf,
						   uni_bp->vf_fwd_op,
						   uni_bp->vf_vids,
						   uni_bp->vf_cnt, 1U))) {
			exp_uni[0] = ZTE_PON_VLAN_UNSPEC;
			exp_ani[0] = ZTE_PON_VLAN_UNSPEC;
			exp_act[0] = ZTE_PON_VLAN_PASS;
			exp_pbit[0] = map->ani_pbit_mask;
			nexp = 1;
		}
		return nexp;
	}

	if (map->ani_vid == ZTE_PON_VLAN_UNTAGGED) {
		if (uni_has_vf && map->uni_vid == ZTE_PON_VLAN_UNTAGGED &&
		    !me84_allows_untagged(uni_bp->vf_fwd_op))
			return 0;
		if (ani_has_vf && !me84_allows_untagged(ani_bp->vf_fwd_op))
			return 0;
	} else if (map->ani_vid >= 1U && map->ani_vid <= 4094U) {
		bool ani_ok = !ani_has_vf ||
			      me84_allows_tagged_vid(ani_bp->has_vf,
						     ani_bp->vf_fwd_op,
						     ani_bp->vf_vids,
						     ani_bp->vf_cnt,
						     map->ani_vid);
		bool uni_ok = !uni_has_vf ||
			      me84_allows_tagged_vid(uni_bp->has_vf,
						     uni_bp->vf_fwd_op,
						     uni_bp->vf_vids,
						     uni_bp->vf_cnt,
						     map->ani_vid) ||
			      (!map->from_untagged_uni &&
			       map->uni_vid >= 1U && map->uni_vid <= 4094U &&
			       me84_allows_tagged_vid(uni_bp->has_vf,
						      uni_bp->vf_fwd_op,
						      uni_bp->vf_vids,
						      uni_bp->vf_cnt,
						      map->uni_vid));

		if (!ani_ok || !uni_ok) {
			bool is_mc_bp = ani_bp && ani_bp->tp_type == 6U;
			bool ani_has_vid_list = ani_has_vf && ani_bp->vf_cnt > 0U;
			bool uni_untag_ok = !uni_has_vf ||
					    me84_allows_untagged(uni_bp->vf_fwd_op);
			bool ani_untag_ok = !ani_has_vf ||
					    me84_allows_untagged(ani_bp->vf_fwd_op);

			if (map->from_untagged_uni && !is_mc_bp &&
			    !ani_has_vid_list && uni_untag_ok && ani_untag_ok) {
				exp_uni[0] = ZTE_PON_VLAN_UNTAGGED;
				exp_ani[0] = ZTE_PON_VLAN_UNTAGGED;
				exp_act[0] = ZTE_PON_VLAN_PASS;
				exp_pbit[0] = 0xffU;
				return 1;
			}
			return 0;
		}
	}

	exp_uni[0] = map->uni_vid;
	exp_ani[0] = map->ani_vid;
	exp_act[0] = map->vlan_act;
	exp_pbit[0] = map->ani_pbit_mask;
	return 1;
}

void zte_omci_resolve_flows(struct zte_pond_ctx *ctx)
{
	struct { uint16_t eid; uint16_t alloc; } tconts[32];
	size_t ntcont = 0;
	struct {
		uint16_t eid;
		uint16_t gem;
		uint16_t alloc;
		bool bidir;
		bool ds_ok;
		bool aes_us;
	} ctps[64];
	size_t nctp = 0;
	struct {
		uint16_t eid;
		uint16_t gem;
		uint16_t alloc;
		bool aes_us;
	} iwtps[64];
	size_t niwtp = 0;
	struct mc_iwtp_entry mc_iwtps[32];
	size_t nmc = 0;
	struct mc_prof_info mc_profs[16];
	size_t nmc_prof = 0;
	struct mc_sub_info mc_subs[16];
	size_t nmc_sub = 0;
	struct bridge_171_map b171_maps[32];
	size_t nb171 = 0;
	struct {
		uint16_t mapper_eid;
		uint16_t tp_ptr;
		uint8_t tp_type;
		uint16_t gem;
		uint16_t alloc;
		uint8_t pbit_mask;
		bool aes_us;
	} mappers[64];
	size_t nmapper = 0;
	struct bp_info bps[64];
	size_t nbp = 0;

	struct zte_pon_flow out_flows[ZTE_PON_MAX_FLOWS];
	uint32_t nflows = 0;
	size_t i, j, k;

	ctx->tcont_count = 0;
	ctx->gem_port_count = 0;
	ctx->gem_iwtp_count = 0;
	ctx->vlan_rule_count = 0;
	ctx->unicast_vid_cnt = 0;
	ctx->mcast_vid_cnt = 0;
	ctx->igmp_vid_cnt = 0;

	/* 1. Active T-CONTs (ME 262) */
	for (i = 0; i < ctx->mib_count; i++) {
		const struct zte_omci_me *e = &ctx->mibs[i];
		uint16_t alloc;

		if (!e->used || e->class_id != 262)
			continue;
		alloc = flow_be16(e->attrs[1].val);
		if (alloc != 0U && alloc != 0x00ffU && alloc != 0xffffU && ntcont < 32U) {
			tconts[ntcont].eid = e->entity_id;
			tconts[ntcont].alloc = alloc;
			ntcont++;
		}
	}
	ctx->tcont_count = (uint16_t)ntcont;

	/* 2. GEM Port Network CTP (ME 268) */
	for (i = 0; i < ctx->mib_count; i++) {
		const struct zte_omci_me *e = &ctx->mibs[i];
		uint16_t gem, tc_ptr, alloc = 0;
		uint8_t dir, ring;
		bool has_tc = false;

		if (!e->used || e->class_id != 268)
			continue;
		ctx->gem_port_count++;
		gem = flow_be16(e->attrs[1].val);
		tc_ptr = flow_be16(e->attrs[2].val);
		dir = e->attrs[3].val[0];
		ring = e->attrs[10].val[0];

		for (j = 0; j < ntcont; j++) {
			if (tconts[j].eid == tc_ptr) {
				alloc = tconts[j].alloc;
				has_tc = true;
				break;
			}
		}
		if (nctp < 64U) {
			ctps[nctp].eid = e->entity_id;
			ctps[nctp].gem = gem;
			ctps[nctp].alloc = alloc;
			/* ITU-T G.988 §9.2.3: 1=UNI-to-ANI (US), 2=ANI-to-UNI (DS), 3=Bidir */
			ctps[nctp].bidir = has_tc && (dir == 1U || dir == 3U);
			ctps[nctp].ds_ok = (dir == 2U || dir == 3U);
			ctps[nctp].aes_us = (ring == 1U);
			nctp++;
		}
	}

	/* 3. GEM IWTP (ME 266) & Multicast GEM IWTP (ME 281) */
	for (i = 0; i < ctx->mib_count; i++) {
		const struct zte_omci_me *e = &ctx->mibs[i];
		uint16_t ctp_ptr;

		if (!e->used)
			continue;
		if (e->class_id == 266) {
			ctx->gem_iwtp_count++;
			ctp_ptr = flow_be16(e->attrs[1].val);
			for (j = 0; j < nctp; j++) {
				if (ctps[j].eid == ctp_ptr && ctps[j].bidir && niwtp < 64U) {
					iwtps[niwtp].eid = e->entity_id;
					iwtps[niwtp].gem = ctps[j].gem;
					iwtps[niwtp].alloc = ctps[j].alloc;
					iwtps[niwtp].aes_us = ctps[j].aes_us;
					niwtp++;
				}
			}
		} else if (e->class_id == 281) {
			const struct zte_omci_table *mt4 = zte_omci_get_table(ctx, e, 9);
			const struct zte_omci_table *mt6 = zte_omci_get_table(ctx, e, 10);

			ctp_ptr = flow_be16(e->attrs[1].val);
			for (j = 0; j < nctp; j++) {
				if (ctps[j].eid == ctp_ptr && ctps[j].ds_ok)
					add_mc_iwtp_unique(mc_iwtps, &nmc, 32U,
							   e->entity_id, ctps[j].gem);
			}
			if (mt4) {
				for (j = 0; j < mt4->row_count; j++) {
					if (mt4->rows[j].data_len >= 2U)
						add_mc_iwtp_unique(mc_iwtps, &nmc, 32U,
								   e->entity_id,
								   flow_be16(mt4->rows[j].data));
				}
			}
			if (mt6) {
				for (j = 0; j < mt6->row_count; j++) {
					if (mt6->rows[j].data_len >= 2U)
						add_mc_iwtp_unique(mc_iwtps, &nmc, 32U,
								   e->entity_id,
								   flow_be16(mt6->rows[j].data));
				}
			}
		}
	}

	/* 4. IEEE 802.1p Mapper Service Profile (ME 130) */
	for (i = 0; i < ctx->mib_count; i++) {
		const struct zte_omci_me *e = &ctx->mibs[i];
		uint8_t pbit;

		if (!e->used || e->class_id != 130)
			continue;
		for (pbit = 0; pbit < 8U; pbit++) {
			uint16_t iw_ptr = flow_be16(e->attrs[2U + pbit].val);

			if (iw_ptr == 0U || iw_ptr == 0xffffU)
				continue;
			for (j = 0; j < niwtp; j++) {
				if (iwtps[j].eid != iw_ptr)
					continue;
				for (k = 0; k < nmapper; k++) {
					if (mappers[k].mapper_eid == e->entity_id &&
					    mappers[k].gem == iwtps[j].gem &&
					    mappers[k].alloc == iwtps[j].alloc) {
						mappers[k].pbit_mask |= (uint8_t)(1U << pbit);
						break;
					}
				}
				if (k == nmapper && nmapper < 64U) {
					mappers[nmapper].mapper_eid = e->entity_id;
					mappers[nmapper].tp_ptr = flow_be16(e->attrs[1].val);
					mappers[nmapper].tp_type = e->attrs[13].val[0];
					mappers[nmapper].gem = iwtps[j].gem;
					mappers[nmapper].alloc = iwtps[j].alloc;
					mappers[nmapper].pbit_mask = (uint8_t)(1U << pbit);
					mappers[nmapper].aes_us = iwtps[j].aes_us;
					nmapper++;
				}
			}
		}
	}

	/* 5. MAC Bridge Port Config Data (ME 47) + VLAN Tagging Filter Data (ME 84) */
	for (i = 0; i < ctx->mib_count && nbp < 64U; i++) {
		const struct zte_omci_me *e = &ctx->mibs[i];
		const struct zte_omci_me *vf;

		if (!e->used || e->class_id != 47)
			continue;
		memset(&bps[nbp], 0, sizeof(bps[nbp]));
		bps[nbp].bp_eid = e->entity_id;
		bps[nbp].bridge_id = flow_be16(e->attrs[1].val);
		bps[nbp].tp_type = e->attrs[3].val[0];
		bps[nbp].tp_ptr = flow_be16(e->attrs[4].val);

		vf = zte_omci_find_me_const(ctx, 84, e->entity_id);
		if (vf) {
			uint8_t nent = vf->attrs[3].val[0];

			bps[nbp].has_vf = true;
			bps[nbp].vf_fwd_op = vf->attrs[2].val[0];
			if (nent > 12U)
				nent = 12U;
			for (j = 0; j < nent; j++) {
				uint16_t vid = flow_be16(&vf->attrs[1].val[j * 2U]) & 0x0fffU;

				if (vid >= 1U && vid <= 4094U) {
					bps[nbp].vf_vids[bps[nbp].vf_cnt++] = vid;
					if (me84_allows_tagged_vid(true, bps[nbp].vf_fwd_op,
								   &vid, 1U, vid)) {
						if (bps[nbp].tp_type == 6U)
							add_vid_unique(ctx->mcast_vids, &ctx->mcast_vid_cnt, 16U, vid);
						/* A ZWRT master's management VLAN (IP host port) is not
						 * a service VLAN: keep it out of the status and IPTV hints
						 */
						else if (!(bps[nbp].tp_type == 4U && ctx->olt_is_zwrt_fttr))
							add_vid_unique(ctx->unicast_vids, &ctx->unicast_vid_cnt, 16U, vid);
					}
				}
			}
		}
		nbp++;
	}

	/* 6. Multicast Operations Profile (ME 309) & Subscriber Config Info (ME 310) */
	for (i = 0; i < ctx->mib_count; i++) {
		const struct zte_omci_me *e = &ctx->mibs[i];

		if (!e->used)
			continue;
		if (e->class_id == 309 && nmc_prof < 16U) {
			struct mc_prof_info *prof = &mc_profs[nmc_prof];
			uint16_t up_vid, dn_vid;
			const struct zte_omci_table *t7, *t8;

			memset(prof, 0, sizeof(*prof));
			prof->eid = e->entity_id;
			prof->up_tag_ctrl = e->attrs[5].val[0];
			up_vid = flow_be16(e->attrs[4].val) & 0x0fffU;
			if (up_vid >= 1U && up_vid <= 4094U) {
				prof->up_vid = up_vid;
				add_vid_unique(ctx->igmp_vids, &ctx->igmp_vid_cnt, 16U, up_vid);
			}
			prof->dn_tag_ctrl = e->attrs[16].val[0];
			dn_vid = flow_be16(&e->attrs[16].val[1]) & 0x0fffU;
			if (dn_vid >= 1U && dn_vid <= 4094U)
				prof->dn_vid = dn_vid;

			t7 = zte_omci_get_table(ctx, e, 7);
			t8 = zte_omci_get_table(ctx, e, 8);
			parse_me309_acl_table(t7, prof, mc_iwtps, &nmc,
					      ctx->mcast_vids, &ctx->mcast_vid_cnt);
			parse_me309_acl_table(t8, prof, mc_iwtps, &nmc,
					      ctx->mcast_vids, &ctx->mcast_vid_cnt);
			if (prof->nacl == 0U && prof->dn_tag_ctrl != 0U &&
			    prof->dn_vid >= 1U && prof->dn_vid <= 4094U)
				add_vid_unique(ctx->mcast_vids, &ctx->mcast_vid_cnt,
					       16U, prof->dn_vid);
			nmc_prof++;
		} else if (e->class_id == 310 && nmc_sub < 16U) {
			struct mc_sub_info *sub = &mc_subs[nmc_sub];
			const struct zte_omci_table *t6 = zte_omci_get_table(ctx, e, 6);
			uint16_t p_eid = flow_be16(e->attrs[2].val);

			memset(sub, 0, sizeof(*sub));
			sub->eid = e->entity_id;
			sub->me_type = e->attrs[1].val[0];
			if (p_eid != 0U && p_eid != 0xffffU)
				sub->prof_eids[sub->nprof++] = p_eid;
			if (t6) {
				for (j = 0; j < t6->row_count && sub->nprof < 16U; j++) {
					if (t6->rows[j].data_len >= 12U) {
						uint16_t pkg_peid = flow_be16(&t6->rows[j].data[10]);
						bool dup = false;

						if (pkg_peid == 0U || pkg_peid == 0xffffU)
							continue;
						for (k = 0; k < sub->nprof; k++) {
							if (sub->prof_eids[k] == pkg_peid) {
								dup = true;
								break;
							}
						}
						if (!dup)
							sub->prof_eids[sub->nprof++] = pkg_peid;
					}
				}
			}
			nmc_sub++;
		}
	}

	/*
	 * 7. ME 171 (Extended VLAN Tagging Operation) multi-mode VLAN solver.
	 * Pass 0 resolves VEIP / BridgePort / Mapper / IWTP / IP-Host / MC-IWTP
	 * associations first; Pass 1 resolves PPTP Eth UNI (assoc_type=2) so
	 * VEIP rules take priority over PPTP default native-vlan rules.
	 */
	for (uint8_t pass = 0; pass < 2U; pass++) {
		for (i = 0; i < ctx->mib_count; i++) {
			const struct zte_omci_me *e = &ctx->mibs[i];
			const struct zte_omci_table *tbl;
			struct ext_vlan_map maps[32];
			size_t nmap, m;
			uint8_t assoc_type;
			uint16_t assoc_ptr;

			if (!e->used || e->class_id != 171)
				continue;
			assoc_type = e->attrs[1].val[0];
			if ((pass == 0U && assoc_type == 2U) ||
			    (pass == 1U && assoc_type != 2U))
				continue;

			tbl = zte_omci_get_table(ctx, e, 6);
			if (!tbl || tbl->row_count == 0U)
				continue;
			ctx->vlan_rule_count = (uint16_t)(ctx->vlan_rule_count + tbl->row_count);
			nmap = parse_me171_rules(ctx, tbl, maps, 32U);
			if (nmap == 0U)
				continue;

			assoc_ptr = flow_be16(e->attrs[7].val);

			/*
			 * ITU-T G.988 §9.3.13 ME 171 Association type:
			 *   0 = MAC bridge port config data (ME 47)
			 *   1 = IEEE 802.1p mapper service profile (ME 130)
			 *   2 = PPTP Ethernet UNI (ME 11 -> ME 47 tp_type 1 or direct ME 130)
			 *   3 = IP host config data (ME 134 -> ME 47 tp_type 4)
			 *   5 = GEM interworking TP (ME 266)
			 *   6 = Multicast GEM interworking TP (ME 281)
			 *  10 = VEIP (ME 329 -> ME 47 tp_type 11 or direct ME 130)
			 */
			if (assoc_type == 1U) {
				const struct bp_info *ani_bp = find_ani_bp(bps, nbp, 3U, assoc_ptr);
				bool emitted_1 = false;

				for (j = 0; j < nmapper; j++) {
					if (mappers[j].mapper_eid != assoc_ptr)
						continue;
					for (m = 0; m < nmap; m++) {
						uint16_t exp_uni[12], exp_ani[12];
						uint8_t exp_act[12], exp_pbit[12];
						uint8_t nexp, ei;

						nexp = expand_me171_map(&maps[m], NULL, ani_bp,
									exp_uni, exp_ani,
									exp_act, exp_pbit);
						for (ei = 0; ei < nexp; ei++) {
							uint8_t pmask = mappers[j].pbit_mask & exp_pbit[ei];
							struct zte_pon_flow f = {
								.alloc_id = mappers[j].alloc,
								.gem_id = mappers[j].gem,
								.uni_vid = exp_uni[ei],
								.ani_vid = exp_ani[ei],
								.pbit_mask = pmask ? pmask : mappers[j].pbit_mask,
								.vlan_act = exp_act[ei],
								.multicast = 0,
								.aes_enable = mappers[j].aes_us ? 1U : 0U,
							};
							add_resolved_flow(out_flows, &nflows, f);
							emitted_1 = true;
						}
					}
				}
				if (emitted_1) {
					for (k = 0; k < nbp; k++) {
						if (bps[k].tp_type == 3U && bps[k].tp_ptr == assoc_ptr)
							bps[k].bound_171 = true;
					}
				}
			} else if (assoc_type == 5U) {
				const struct bp_info *ani_bp = find_ani_bp(bps, nbp, 5U, assoc_ptr);
				bool emitted_5 = false;

				for (j = 0; j < niwtp; j++) {
					if (iwtps[j].eid != assoc_ptr)
						continue;
					for (m = 0; m < nmap; m++) {
						uint16_t exp_uni[12], exp_ani[12];
						uint8_t exp_act[12], exp_pbit[12];
						uint8_t nexp, ei;

						nexp = expand_me171_map(&maps[m], NULL, ani_bp,
									exp_uni, exp_ani,
									exp_act, exp_pbit);
						for (ei = 0; ei < nexp; ei++) {
							struct zte_pon_flow f = {
								.alloc_id = iwtps[j].alloc,
								.gem_id = iwtps[j].gem,
								.uni_vid = exp_uni[ei],
								.ani_vid = exp_ani[ei],
								.pbit_mask = exp_pbit[ei],
								.vlan_act = exp_act[ei],
								.multicast = 0,
								.aes_enable = iwtps[j].aes_us ? 1U : 0U,
							};
							add_resolved_flow(out_flows, &nflows, f);
							emitted_5 = true;
						}
					}
				}
				if (emitted_5) {
					for (k = 0; k < nbp; k++) {
						if (bps[k].tp_type == 5U && bps[k].tp_ptr == assoc_ptr)
							bps[k].bound_171 = true;
					}
				}
			} else if (assoc_type == 6U) {
				for (j = 0; j < nmc; j++) {
					if (mc_iwtps[j].eid != assoc_ptr)
						continue;
					for (m = 0; m < nmap; m++) {
						if (maps[m].wildcard_tagged)
							continue;
						struct zte_pon_flow f = {
							.alloc_id = 0,
							.gem_id = mc_iwtps[j].gem,
							.uni_vid = maps[m].uni_vid,
							.ani_vid = maps[m].ani_vid,
							.pbit_mask = maps[m].ani_pbit_mask,
							.vlan_act = maps[m].vlan_act,
							.multicast = 1U,
							.aes_enable = 0,
						};
						add_resolved_flow(out_flows, &nflows, f);
						mc_iwtps[j].bound_171 = true;
						if (maps[m].ani_vid >= 1U && maps[m].ani_vid <= 4094U)
							add_vid_unique(ctx->mcast_vids,
								       &ctx->mcast_vid_cnt,
								       16U, maps[m].ani_vid);
					}
				}
			} else {
				bool is_veip = (assoc_type == 10U || assoc_type == 11U);
				bool is_pptp = (assoc_type == 2U);
				bool is_iphost = (assoc_type == 3U);
				bool matched_via_bp = false;

				/* Bound to Bridge Port (0), VEIP (10/11), PPTP UNI (2), or IP Host (3) */
				for (j = 0; j < nbp; j++) {
					bool bp_match = false;

					if (assoc_type == 0U && bps[j].bp_eid == assoc_ptr) {
						bp_match = true;
					} else if ((is_veip && bps[j].tp_type == 11U) ||
						   (is_pptp && bps[j].tp_type == 1U) ||
						   (is_iphost && bps[j].tp_type == 4U)) {
						if (bps[j].tp_ptr == assoc_ptr ||
						    (is_veip &&
						     (assoc_ptr == 0x0101U || assoc_ptr == 0x0001U || assoc_ptr == 0x0a01U) &&
						     (bps[j].tp_ptr == 0x0101U || bps[j].tp_ptr == 0x0001U || bps[j].tp_ptr == 0x0a01U)))
							bp_match = true;
					}
					if (!bp_match)
						continue;

					/* Record concrete ME 171 maps allowed on this bridge for Step 9 MC cross-reference */
					for (m = 0; m < nmap && nb171 < 32U; m++) {
						size_t r;
						bool dup171 = false;

						if (maps[m].wildcard_tagged)
							continue;
						if (!bp_is_ani(&bps[j]) && bps[j].has_vf &&
						    maps[m].ani_vid >= 1U && maps[m].ani_vid <= 4094U &&
						    !me84_allows_tagged_vid(bps[j].has_vf,
									    bps[j].vf_fwd_op,
									    bps[j].vf_vids,
									    bps[j].vf_cnt,
									    maps[m].ani_vid) &&
						    (maps[m].from_untagged_uni ||
						     maps[m].uni_vid < 1U || maps[m].uni_vid > 4094U ||
						     !me84_allows_tagged_vid(bps[j].has_vf,
									     bps[j].vf_fwd_op,
									     bps[j].vf_vids,
									     bps[j].vf_cnt,
									     maps[m].uni_vid)))
							continue;
						for (r = 0; r < nb171; r++) {
							if (b171_maps[r].bridge_id == bps[j].bridge_id &&
							    b171_maps[r].uni_vid == maps[m].uni_vid &&
							    b171_maps[r].ani_vid == maps[m].ani_vid &&
							    b171_maps[r].vlan_act == maps[m].vlan_act) {
								dup171 = true;
								break;
							}
						}
						if (!dup171) {
							b171_maps[nb171].bridge_id = bps[j].bridge_id;
							b171_maps[nb171].uni_vid = maps[m].uni_vid;
							b171_maps[nb171].ani_vid = maps[m].ani_vid;
							b171_maps[nb171].vlan_act = maps[m].vlan_act;
							b171_maps[nb171].flt_pbit_mask = maps[m].ani_pbit_mask;
							nb171++;
						}
					}

					/* Find ANI-side Bridge Ports (3=Mapper, 5=GEM IWTP, 6=MC GEM IWTP) */
					for (k = 0; k < nbp; k++) {
						const struct bp_info *uni_bp = bp_is_ani(&bps[j]) ? NULL : &bps[j];
						size_t x;

						if (bp_is_ani(&bps[j]) && k != j)
							continue;
						if (bps[k].bridge_id != bps[j].bridge_id)
							continue;
						if (!bp_is_ani(&bps[k]))
							continue;
						/* Pass 1 (PPTP Eth UNI) must not stack onto ANI BPs resolved in Pass 0 */
						if (pass == 1U && bps[k].bound_171)
							continue;
						/*
						 * Do not blindly bind UNI ME 171 rules (e.g. PPTP native-VLAN 1)
						 * onto an unfiltered Multicast GEM IWTP; let explicit assoc_type=6
						 * and Step 9 (ME 309 ACL + b171_maps cross-reference) resolve it.
						 */
						if (bps[k].tp_type == 6U &&
						    (!bps[k].has_vf || bps[k].vf_cnt == 0U))
							continue;

						for (m = 0; m < nmap; m++) {
							uint16_t exp_uni[12], exp_ani[12];
							uint8_t exp_act[12], exp_pbit[12];
							uint8_t nexp, ei;

							nexp = expand_me171_map(&maps[m], uni_bp, &bps[k],
										exp_uni, exp_ani,
										exp_act, exp_pbit);

							for (ei = 0; ei < nexp; ei++) {
								if (bps[k].tp_type == 3U) {
									bool any_pbit_hit = false;

									if (exp_pbit[ei] != 0xffU) {
										for (x = 0; x < nmapper; x++) {
											if (mappers[x].mapper_eid == bps[k].tp_ptr &&
											    (mappers[x].pbit_mask & exp_pbit[ei])) {
												any_pbit_hit = true;
												break;
											}
										}
									}
									for (x = 0; x < nmapper; x++) {
										uint8_t pmask;

										if (mappers[x].mapper_eid != bps[k].tp_ptr)
											continue;
										pmask = mappers[x].pbit_mask & exp_pbit[ei];
										if (any_pbit_hit && !pmask)
											continue;
										struct zte_pon_flow f = {
											.alloc_id = mappers[x].alloc,
											.gem_id = mappers[x].gem,
											.uni_vid = exp_uni[ei],
											.ani_vid = exp_ani[ei],
											.pbit_mask = pmask ? pmask : mappers[x].pbit_mask,
											.vlan_act = exp_act[ei],
											.multicast = 0,
											.aes_enable = mappers[x].aes_us ? 1U : 0U,
										};
										add_resolved_flow(out_flows, &nflows, f);
										bps[k].bound_171 = true;
										matched_via_bp = true;
									}
								} else if (bps[k].tp_type == 5U) {
									for (x = 0; x < niwtp; x++) {
										if (iwtps[x].eid != bps[k].tp_ptr)
											continue;
										struct zte_pon_flow f = {
											.alloc_id = iwtps[x].alloc,
											.gem_id = iwtps[x].gem,
											.uni_vid = exp_uni[ei],
											.ani_vid = exp_ani[ei],
											.pbit_mask = exp_pbit[ei],
											.vlan_act = exp_act[ei],
											.multicast = 0,
											.aes_enable = iwtps[x].aes_us ? 1U : 0U,
										};
										add_resolved_flow(out_flows, &nflows, f);
										bps[k].bound_171 = true;
										matched_via_bp = true;
									}
								} else if (bps[k].tp_type == 6U) {
									for (x = 0; x < nmc; x++) {
										if (mc_iwtps[x].eid != bps[k].tp_ptr)
											continue;
										struct zte_pon_flow f = {
											.alloc_id = 0,
											.gem_id = mc_iwtps[x].gem,
											.uni_vid = exp_uni[ei],
											.ani_vid = exp_ani[ei],
											.pbit_mask = exp_pbit[ei],
											.vlan_act = exp_act[ei],
											.multicast = 1U,
											.aes_enable = 0,
										};
										add_resolved_flow(out_flows, &nflows, f);
										mc_iwtps[x].bound_171 = true;
										bps[k].bound_171 = true;
										if (exp_ani[ei] >= 1U && exp_ani[ei] <= 4094U)
											add_vid_unique(ctx->mcast_vids,
												       &ctx->mcast_vid_cnt,
												       16U, exp_ani[ei]);
										matched_via_bp = true;
									}
								}
							}
						}
					}
				}

				/* Direct bridge-less VEIP/PPTP -> ME 130 (802.1p Mapper TP pointer) topology */
				if (!matched_via_bp && (is_veip || is_pptp)) {
					for (j = 0; j < nmapper; j++) {
						uint16_t tp = mappers[j].tp_ptr;
						bool tp_match = (tp == assoc_ptr);

						if (is_veip && mappers[j].tp_type == 1U)
							continue;
						if (is_pptp && mappers[j].tp_type == 7U)
							continue;
						if (!tp_match && is_veip &&
						    (assoc_ptr == 0x0101U || assoc_ptr == 0x0001U || assoc_ptr == 0x0a01U) &&
						    (tp == 0x0101U || tp == 0x0001U || tp == 0x0a01U))
							tp_match = true;
						if (!tp_match)
							continue;
						for (m = 0; m < nmap; m++) {
							uint8_t pmask = mappers[j].pbit_mask & maps[m].ani_pbit_mask;
							struct zte_pon_flow f = {
								.alloc_id = mappers[j].alloc,
								.gem_id = mappers[j].gem,
								.uni_vid = maps[m].uni_vid,
								.ani_vid = maps[m].ani_vid,
								.pbit_mask = pmask ? pmask : mappers[j].pbit_mask,
								.vlan_act = maps[m].vlan_act,
								.multicast = 0,
								.aes_enable = mappers[j].aes_us ? 1U : 0U,
							};
							add_resolved_flow(out_flows, &nflows, f);
						}
						for (k = 0; k < nbp; k++) {
							if (bps[k].tp_type == 3U &&
							    bps[k].tp_ptr == mappers[j].mapper_eid)
								bps[k].bound_171 = true;
						}
					}
				}
			}
		}
	}

	/*
	 * 8. Per-Bridge-Port fallback for ANI BPs not resolved by ME 171
	 * (e.g. additional Bridges/BPs carrying ME 84 VLAN lists or untagged
	 * admission alongside another port's ME 171 rule).
	 */
	for (k = 0; k < nbp; k++) {
		size_t x;
		uint8_t vi;

		if (bps[k].bound_171)
			continue;
		if (bps[k].tp_type == 3U) {
			for (x = 0; x < nmapper; x++) {
				if (mappers[x].mapper_eid != bps[k].tp_ptr)
					continue;
				if (bps[k].vf_cnt > 0U) {
					for (vi = 0; vi < bps[k].vf_cnt; vi++) {
						if (!me84_allows_tagged_vid(bps[k].has_vf,
									    bps[k].vf_fwd_op,
									    bps[k].vf_vids,
									    bps[k].vf_cnt,
									    bps[k].vf_vids[vi]))
							continue;
						struct zte_pon_flow f = {
							.alloc_id = mappers[x].alloc,
							.gem_id = mappers[x].gem,
							.uni_vid = bps[k].vf_vids[vi],
							.ani_vid = bps[k].vf_vids[vi],
							.pbit_mask = mappers[x].pbit_mask,
							.vlan_act = ZTE_PON_VLAN_PASS,
							.multicast = 0,
							.aes_enable = mappers[x].aes_us ? 1U : 0U,
						};
						add_resolved_flow(out_flows, &nflows, f);
					}
					if (bps[k].has_vf && me84_allows_untagged(bps[k].vf_fwd_op)) {
						struct zte_pon_flow f = {
							.alloc_id = mappers[x].alloc,
							.gem_id = mappers[x].gem,
							.uni_vid = ZTE_PON_VLAN_UNTAGGED,
							.ani_vid = ZTE_PON_VLAN_UNTAGGED,
							.pbit_mask = mappers[x].pbit_mask,
							.vlan_act = ZTE_PON_VLAN_PASS,
							.multicast = 0,
							.aes_enable = mappers[x].aes_us ? 1U : 0U,
						};
						add_resolved_flow(out_flows, &nflows, f);
					}
				} else if (bps[k].has_vf &&
					   (bps[k].vf_fwd_op == 0x00U ||
					    bps[k].vf_fwd_op == 0x02U ||
					    bps[k].vf_fwd_op == 0x15U)) {
					struct zte_pon_flow f = {
						.alloc_id = mappers[x].alloc,
						.gem_id = mappers[x].gem,
						.uni_vid = ZTE_PON_VLAN_UNSPEC,
						.ani_vid = ZTE_PON_VLAN_UNSPEC,
						.pbit_mask = mappers[x].pbit_mask,
						.vlan_act = ZTE_PON_VLAN_PASS,
						.multicast = 0,
						.aes_enable = mappers[x].aes_us ? 1U : 0U,
					};
					add_resolved_flow(out_flows, &nflows, f);
				} else if (bps[k].has_vf && me84_allows_untagged(bps[k].vf_fwd_op)) {
					struct zte_pon_flow f = {
						.alloc_id = mappers[x].alloc,
						.gem_id = mappers[x].gem,
						.uni_vid = ZTE_PON_VLAN_UNTAGGED,
						.ani_vid = ZTE_PON_VLAN_UNTAGGED,
						.pbit_mask = mappers[x].pbit_mask,
						.vlan_act = ZTE_PON_VLAN_PASS,
						.multicast = 0,
						.aes_enable = mappers[x].aes_us ? 1U : 0U,
					};
					add_resolved_flow(out_flows, &nflows, f);
				} else if (!bps[k].has_vf) {
					uint16_t fb_vid = bridge_uni_untagged_only(bps, nbp, bps[k].bridge_id) ?
							  ZTE_PON_VLAN_UNTAGGED : ZTE_PON_VLAN_UNSPEC;
					struct zte_pon_flow f = {
						.alloc_id = mappers[x].alloc,
						.gem_id = mappers[x].gem,
						.uni_vid = fb_vid,
						.ani_vid = fb_vid,
						.pbit_mask = mappers[x].pbit_mask,
						.vlan_act = ZTE_PON_VLAN_PASS,
						.multicast = 0,
						.aes_enable = mappers[x].aes_us ? 1U : 0U,
					};
					add_resolved_flow(out_flows, &nflows, f);
				}
			}
		} else if (bps[k].tp_type == 5U) {
			for (x = 0; x < niwtp; x++) {
				if (iwtps[x].eid != bps[k].tp_ptr)
					continue;
				if (bps[k].vf_cnt > 0U) {
					for (vi = 0; vi < bps[k].vf_cnt; vi++) {
						if (!me84_allows_tagged_vid(bps[k].has_vf,
									    bps[k].vf_fwd_op,
									    bps[k].vf_vids,
									    bps[k].vf_cnt,
									    bps[k].vf_vids[vi]))
							continue;
						struct zte_pon_flow f = {
							.alloc_id = iwtps[x].alloc,
							.gem_id = iwtps[x].gem,
							.uni_vid = bps[k].vf_vids[vi],
							.ani_vid = bps[k].vf_vids[vi],
							.pbit_mask = 0xffU,
							.vlan_act = ZTE_PON_VLAN_PASS,
							.multicast = 0,
							.aes_enable = iwtps[x].aes_us ? 1U : 0U,
						};
						add_resolved_flow(out_flows, &nflows, f);
					}
					if (bps[k].has_vf && me84_allows_untagged(bps[k].vf_fwd_op)) {
						struct zte_pon_flow f = {
							.alloc_id = iwtps[x].alloc,
							.gem_id = iwtps[x].gem,
							.uni_vid = ZTE_PON_VLAN_UNTAGGED,
							.ani_vid = ZTE_PON_VLAN_UNTAGGED,
							.pbit_mask = 0xffU,
							.vlan_act = ZTE_PON_VLAN_PASS,
							.multicast = 0,
							.aes_enable = iwtps[x].aes_us ? 1U : 0U,
						};
						add_resolved_flow(out_flows, &nflows, f);
					}
				} else if (bps[k].has_vf &&
					   (bps[k].vf_fwd_op == 0x00U ||
					    bps[k].vf_fwd_op == 0x02U ||
					    bps[k].vf_fwd_op == 0x15U)) {
					struct zte_pon_flow f = {
						.alloc_id = iwtps[x].alloc,
						.gem_id = iwtps[x].gem,
						.uni_vid = ZTE_PON_VLAN_UNSPEC,
						.ani_vid = ZTE_PON_VLAN_UNSPEC,
						.pbit_mask = 0xffU,
						.vlan_act = ZTE_PON_VLAN_PASS,
						.multicast = 0,
						.aes_enable = iwtps[x].aes_us ? 1U : 0U,
					};
					add_resolved_flow(out_flows, &nflows, f);
				} else if (bps[k].has_vf && me84_allows_untagged(bps[k].vf_fwd_op)) {
					struct zte_pon_flow f = {
						.alloc_id = iwtps[x].alloc,
						.gem_id = iwtps[x].gem,
						.uni_vid = ZTE_PON_VLAN_UNTAGGED,
						.ani_vid = ZTE_PON_VLAN_UNTAGGED,
						.pbit_mask = 0xffU,
						.vlan_act = ZTE_PON_VLAN_PASS,
						.multicast = 0,
						.aes_enable = iwtps[x].aes_us ? 1U : 0U,
					};
					add_resolved_flow(out_flows, &nflows, f);
				} else if (!bps[k].has_vf) {
					uint16_t fb_vid = bridge_uni_untagged_only(bps, nbp, bps[k].bridge_id) ?
							  ZTE_PON_VLAN_UNTAGGED : ZTE_PON_VLAN_UNSPEC;
					struct zte_pon_flow f = {
						.alloc_id = iwtps[x].alloc,
						.gem_id = iwtps[x].gem,
						.uni_vid = fb_vid,
						.ani_vid = fb_vid,
						.pbit_mask = 0xffU,
						.vlan_act = ZTE_PON_VLAN_PASS,
						.multicast = 0,
						.aes_enable = iwtps[x].aes_us ? 1U : 0U,
					};
					add_resolved_flow(out_flows, &nflows, f);
				}
			}
		}
	}

	/* Pure L3 / VEIP direct GEM IWTP without MAC Bridge */
	if (nflows == 0U) {
		size_t x;

		for (x = 0; x < niwtp; x++) {
			struct zte_pon_flow f = {
				.alloc_id = iwtps[x].alloc,
				.gem_id = iwtps[x].gem,
				.uni_vid = ZTE_PON_VLAN_UNSPEC,
				.ani_vid = ZTE_PON_VLAN_UNSPEC,
				.pbit_mask = 0xffU,
				.vlan_act = ZTE_PON_VLAN_PASS,
				.multicast = 0,
				.aes_enable = iwtps[x].aes_us ? 1U : 0U,
			};
			add_resolved_flow(out_flows, &nflows, f);
		}
	}

	/* 9. Append Multicast GEM flows (ME 309 ACL/Attr16 + ME 310 + ME 84 + ME 171) */
	for (i = 0; i < nmc; i++) {
		bool emitted = mc_iwtps[i].bound_171;
		bool has_bridge = false;
		uint16_t mc_bridge_id = 0;
		const struct mc_prof_info *linked_prof = NULL;

		/* Locate bridge carrying this Multicast GEM IWTP (ME 47 tp_type=6) */
		for (k = 0; k < nbp; k++) {
			if (bps[k].tp_type == 6U && mc_iwtps[i].eid != 0U &&
			    bps[k].tp_ptr == mc_iwtps[i].eid) {
				has_bridge = true;
				mc_bridge_id = bps[k].bridge_id;
				break;
			}
		}

		/* Resolve linked ME 309 profile via ME 310 on same bridge (or sole ME 309) */
		if (has_bridge && nmc_sub > 0U && nmc_prof > 0U) {
			for (k = 0; k < nbp && !linked_prof; k++) {
				size_t s, sp, p;

				if (bps[k].bridge_id != mc_bridge_id || bps[k].tp_type == 6U)
					continue;
				for (s = 0; s < nmc_sub && !linked_prof; s++) {
					if (mc_subs[s].me_type == 0U &&
					    mc_subs[s].eid != bps[k].bp_eid)
						continue;
					for (sp = 0; sp < mc_subs[s].nprof && !linked_prof; sp++) {
						for (p = 0; p < nmc_prof; p++) {
							if (mc_profs[p].eid == mc_subs[s].prof_eids[sp]) {
								linked_prof = &mc_profs[p];
								break;
							}
						}
					}
				}
			}
		}
		if (!linked_prof && nmc_prof == 1U)
			linked_prof = &mc_profs[0];

		/* Priority 1: ME 309 Dynamic/Static ACL rows matching this GEM (or wildcard GEM=0) */
		for (j = 0; j < nmc_prof; j++) {
			size_t a;

			for (a = 0; a < mc_profs[j].nacl; a++) {
				const struct mc_acl_rule *ar = &mc_profs[j].acls[a];

				if (ar->mvlan == ZTE_PON_VLAN_UNSPEC)
					continue;
				if (ar->gem != 0U && ar->gem != mc_iwtps[i].gem)
					continue;
				emit_mc_mvlan_flow(ctx, out_flows, &nflows,
						   mc_iwtps[i].gem, ar->mvlan,
						   &mc_profs[j], b171_maps, nb171,
						   has_bridge, mc_bridge_id);
				emitted = true;
			}
		}

		/* Priority 2: ME 47 (tp_type=6) + ME 84 filter VLANs on this MC IWTP */
		for (k = 0; k < nbp; k++) {
			uint8_t vi;

			if (bps[k].tp_type != 6U || mc_iwtps[i].eid == 0U ||
			    bps[k].tp_ptr != mc_iwtps[i].eid)
				continue;
			for (vi = 0; vi < bps[k].vf_cnt; vi++) {
				emit_mc_mvlan_flow(ctx, out_flows, &nflows,
						   mc_iwtps[i].gem, bps[k].vf_vids[vi],
						   linked_prof, b171_maps, nb171,
						   true, bps[k].bridge_id);
				emitted = true;
			}
		}

		/* Priority 3: Generic discovered multicast VLANs */
		if (!emitted && ctx->mcast_vid_cnt > 0U) {
			uint8_t vi;

			for (vi = 0; vi < ctx->mcast_vid_cnt; vi++) {
				emit_mc_mvlan_flow(ctx, out_flows, &nflows,
						   mc_iwtps[i].gem, ctx->mcast_vids[vi],
						   linked_prof, b171_maps, nb171,
						   has_bridge, mc_bridge_id);
				emitted = true;
			}
		}

		/* Priority 4: Unspecified MVLAN fallback (still enables XGMAC MC GEM CAM) */
		if (!emitted) {
			struct zte_pon_flow f = {
				.alloc_id = 0,
				.gem_id = mc_iwtps[i].gem,
				.uni_vid = ZTE_PON_VLAN_UNSPEC,
				.ani_vid = ZTE_PON_VLAN_UNSPEC,
				.pbit_mask = 0xffU,
				.vlan_act = ZTE_PON_VLAN_PASS,
				.multicast = 1U,
				.aes_enable = 0,
			};
			add_resolved_flow(out_flows, &nflows, f);
		}
	}

	memcpy(ctx->flows, out_flows, nflows * sizeof(out_flows[0]));
	ctx->flow_count = nflows;
	ctx->active_alloc_id = 0;
	ctx->active_gem_id = 0;
	ctx->service_ready = false;

	for (i = 0; i < nflows; i++) {
		if (!out_flows[i].multicast) {
			if (!ctx->active_gem_id) {
				ctx->active_alloc_id = out_flows[i].alloc_id;
				ctx->active_gem_id = out_flows[i].gem_id;
				ctx->service_ready = (ctx->last_onu_state == 5U);
			}
			if (out_flows[i].uni_vid >= 1U && out_flows[i].uni_vid <= 4094U)
				add_vid_unique(ctx->unicast_vids, &ctx->unicast_vid_cnt,
					       16U, out_flows[i].uni_vid);
			if (out_flows[i].ani_vid >= 1U && out_flows[i].ani_vid <= 4094U)
				add_vid_unique(ctx->unicast_vids, &ctx->unicast_vid_cnt,
					       16U, out_flows[i].ani_vid);
		}
	}

	zte_pond_log_event(ctx, "datapath",
			   "Solved %u flow(s) (tcont=%zu ctp=%zu iwtp=%zu mc=%zu map=%zu bp=%zu ready=%u)",
			   (unsigned int)nflows, ntcont, nctp, niwtp, nmc, nmapper, nbp,
			   ctx->service_ready ? 1U : 0U);
}

/*
 * Management host provisioned by the OLT: an ME 47 bridge port with tp_type 4
 * whose TP pointer is one of our ME 134, and an ME 84 on that bridge port with
 * a VID list. The VID is the one of the first filter entry. This adds no flow:
 * only ANI bridge ports make flows, and the bridge's wildcard PASS flow already
 * carries the tagged VID. (A tp_type 4 port does count as a UNI port in
 * bridge_uni_untagged_only(); the ZWRT master's model has no UNI ME 84.)
 * ME 134 attr 1 bit 0x01 selects DHCP; otherwise attrs 4..6 give a static
 * address, which needs a non-zero address and mask.
 */
void zte_omci_resolve_mgmt(const struct zte_pond_ctx *ctx,
			   struct zte_mgmt_state *out)
{
	static const uint8_t zero4[4];
	size_t i;

	memset(out, 0, sizeof(*out));
	if (!ctx->cfg.enabled || !ctx->channel_available ||
	    zte_mode_is_epon(ctx->cfg.pon_mode))
		return;
	switch (ctx->cfg.mgmt_vlan) {
	case ZTE_MGMT_VLAN_ANY:
		break;
	case ZTE_MGMT_VLAN_AUTO:
		if (ctx->olt_is_zwrt_fttr && ctx->cfg.fttr_slave)
			break;
		return;
	default:
		return;
	}

	for (i = 0; i < ctx->mib_count; i++) {
		const struct zte_omci_me *bp = &ctx->mibs[i];
		const struct zte_omci_me *ip, *vf;
		uint16_t vid;

		if (!bp->used || bp->class_id != 47U || bp->attrs[3].val[0] != 4U)
			continue;
		ip = zte_omci_find_me_const(ctx, 134, flow_be16(bp->attrs[4].val));
		vf = zte_omci_find_me_const(ctx, 84, bp->entity_id);
		if (!ip || !vf || vf->attrs[3].val[0] == 0U)
			continue;
		vid = flow_be16(vf->attrs[1].val) & 0x0fffU;
		if (vid < 1U || vid > 4094U)
			continue;

		if (ip->attrs[1].val[0] & 0x01U) {
			out->mode = ZTE_MGMT_DHCP;
		} else if (memcmp(ip->attrs[4].val, zero4, 4) != 0 &&
			   memcmp(ip->attrs[5].val, zero4, 4) != 0) {
			out->mode = ZTE_MGMT_STATIC;
			memcpy(out->ip, ip->attrs[4].val, 4);
			memcpy(out->mask, ip->attrs[5].val, 4);
			memcpy(out->gw, ip->attrs[6].val, 4);
		} else {
			continue;
		}
		out->vid = vid;
		out->iphost_eid = ip->entity_id;
		/* The OLT-G equipment ID alone proves nothing: as for the LOID,
		 * the local fttr_slave switch has to be on too
		 */
		out->trusted = ctx->olt_is_zwrt_fttr && ctx->cfg.fttr_slave;
		return;
	}
}

const char *zte_mgmt_vlan_to_str(uint8_t val)
{
	switch (val) {
	case ZTE_MGMT_VLAN_OFF:
		return "off";
	case ZTE_MGMT_VLAN_ANY:
		return "any";
	default:
		return "auto";
	}
}

const char *zte_mgmt_mode_to_str(uint8_t mode)
{
	switch (mode) {
	case ZTE_MGMT_DHCP:
		return "dhcp";
	case ZTE_MGMT_STATIC:
		return "static";
	default:
		return "none";
	}
}

static const char *vlan_act_label(uint8_t act)
{
	switch (act) {
	case ZTE_PON_VLAN_TRANSLATE:
		return "translate";
	case ZTE_PON_VLAN_PUSH_ANI:
		return "push_ani";
	case ZTE_PON_VLAN_PASS:
	default:
		return "pass";
	}
}

static void append_vid_array(struct zte_strbuf *sb, const uint16_t *arr, uint8_t cnt)
{
	uint8_t i;

	sb_puts(sb, "[");
	for (i = 0; i < cnt; i++) {
		if (i > 0)
			sb_puts(sb, ",");
		sb_appendf(sb, "%u", (unsigned int)arr[i]);
	}
	sb_puts(sb, "]");
}

void zte_pond_format_status_json(const struct zte_pond_ctx *ctx,
				 struct zte_strbuf *sb)
{
	bool is_epon = zte_mode_is_epon(ctx->cfg.pon_mode);

	sb_puts(sb, "{");
	sb_puts(sb, "\"version\":");
	sb_put_json_str(sb, ZTE_POND_VERSION);
	sb_puts(sb, ",\"protocol\":");
	sb_put_json_str(sb, is_epon ? "oam" : "omci");
	sb_puts(sb, ",\"interface\":");
	sb_put_json_str(sb, is_epon ? ctx->cfg.netdev : ZTE_PON_DEV_PATH);
	sb_puts(sb, ",\"pon_netdev\":");
	sb_put_json_str(sb, ctx->cfg.netdev);
	sb_puts(sb, ",\"backend_state\":");
	sb_put_json_str(sb, ctx->backend_state[0] ? ctx->backend_state : "idle");
	sb_appendf(sb, ",\"channel_available\":%s", ctx->channel_available ? "true" : "false");
	sb_puts(sb, ",\"mcast_gem\":");
	sb_put_json_str(sb, mcast_gem_to_str(ctx->cfg.mcast_gem));
	sb_puts(sb, ",\"mgmt_vlan\":");
	sb_put_json_str(sb, zte_mgmt_vlan_to_str(ctx->cfg.mgmt_vlan));
	sb_puts(sb, ",\"mgmt_mode\":");
	sb_put_json_str(sb, zte_mgmt_mode_to_str(ctx->mgmt_want.mode));
	if (ctx->mgmt_want.mode != ZTE_MGMT_NONE)
		sb_appendf(sb, ",\"mgmt_vid\":%u", (unsigned int)ctx->mgmt_want.vid);
	else
		sb_puts(sb, ",\"mgmt_vid\":null");
	sb_appendf(sb, ",\"omcc_version\":%u", (unsigned int)ctx->cfg.omcc_ver);
	sb_puts(sb, ",\"oam_profile\":");
	sb_put_json_str(sb, ctx->cfg.oam_profile);
	sb_puts(sb, ",\"epon_auth_mode\":");
	sb_put_json_str(sb, ctx->cfg.epon_auth_mode[0] ? ctx->cfg.epon_auth_mode : "auto");
	sb_appendf(sb, ",\"oam_discovery_complete\":%s",
		   ctx->oam_discovery_complete ? "true" : "false");
	sb_appendf(sb, ",\"oam_ctc_supported\":%s",
		   ctx->oam_ctc_supported ? "true" : "false");
	sb_appendf(sb, ",\"oam_ctc_version\":\"0x%02x\"",
		   (unsigned int)ctx->oam_ctc_version);
	sb_appendf(sb, ",\"oam_churning_cnt\":%u",
		   (unsigned int)ctx->oam_churning_cnt);
	sb_appendf(sb, ",\"loid_configured\":%s",
		   ctx->cfg.loid[0] ? "true" : "false");

	if (ctx->auth_status >= 0)
		sb_appendf(sb, ",\"authentication_status\":%d", ctx->auth_status);
	else
		sb_puts(sb, ",\"authentication_status\":null");
	sb_puts(sb, ",\"authentication_meaning\":");
	sb_put_json_str(sb, zte_auth_meaning_str(ctx->auth_status));

	{
		bool enh_sec_active = ctx->cfg.enh_sec_enable &&
				      ctx->cfg.pon_mode != ZTE_PON_MODE_GPON;

		sb_appendf(sb, ",\"enhanced_security\":%s,\"enh_sec_enabled\":%s",
			   enh_sec_active ? "true" : "false",
			   enh_sec_active ? "true" : "false");
	}
	sb_puts(sb, ",\"enhanced_security_mode\":");
	sb_put_json_str(sb, zte_enh_mode_to_str(ctx->esc_active_mode));
	sb_puts(sb, ",\"enh_sec_mode\":");
	sb_put_json_str(sb, zte_enh_mode_to_str(ctx->esc_active_mode));
	sb_appendf(sb, ",\"enhanced_security_state\":%u,\"enh_sec_state\":%u",
		   (unsigned int)ctx->esc_auth_state,
		   (unsigned int)ctx->esc_auth_state);
	sb_appendf(sb, ",\"msk_active\":%s", ctx->esc_msk_active ? "true" : "false");

	sb_puts(sb, ",\"olt_vendor_id\":");
	sb_put_json_str(sb, ctx->olt_vendor_id);
	sb_puts(sb, ",\"olt_equipment_id\":");
	sb_put_json_str(sb, ctx->olt_equipment_id);
	sb_puts(sb, ",\"olt_version\":");
	sb_put_json_str(sb, ctx->olt_version);

	if (ctx->active_alloc_id)
		sb_appendf(sb, ",\"active_alloc_id\":%u", (unsigned int)ctx->active_alloc_id);
	else
		sb_puts(sb, ",\"active_alloc_id\":null");
	if (ctx->active_gem_id)
		sb_appendf(sb, ",\"active_gem_id\":%u", (unsigned int)ctx->active_gem_id);
	else
		sb_puts(sb, ",\"active_gem_id\":null");

	{
		size_t used_mibs = 0, mi;

		if (!zte_mode_is_epon(ctx->cfg.pon_mode)) {
			for (mi = 0; mi < ctx->mib_count; mi++) {
				if (ctx->mibs[mi].used)
					used_mibs++;
			}
		}
		sb_appendf(sb, ",\"mib_count\":%zu", used_mibs);
	}
	sb_appendf(sb, ",\"tcont_count\":%u", (unsigned int)ctx->tcont_count);
	sb_appendf(sb, ",\"gem_port_count\":%u", (unsigned int)ctx->gem_port_count);
	sb_appendf(sb, ",\"gem_iwtp_count\":%u", (unsigned int)ctx->gem_iwtp_count);
	sb_appendf(sb, ",\"vlan_rule_count\":%u", (unsigned int)ctx->vlan_rule_count);

	sb_puts(sb, ",\"vlan_ids\":");
	append_vid_array(sb, ctx->unicast_vids, ctx->unicast_vid_cnt);
	sb_puts(sb, ",\"multicast_vlan_ids\":");
	append_vid_array(sb, ctx->mcast_vids, ctx->mcast_vid_cnt);
	sb_puts(sb, ",\"igmp_upstream_vlan_ids\":");
	append_vid_array(sb, ctx->igmp_vids, ctx->igmp_vid_cnt);

	sb_appendf(sb, ",\"rx_messages\":%llu,\"tx_messages\":%llu,\"parse_errors\":%llu",
		   (unsigned long long)ctx->rx_messages,
		   (unsigned long long)ctx->tx_messages,
		   (unsigned long long)ctx->parse_errors);

	if (ctx->last_tx.valid) {
		sb_appendf(sb,
			   ",\"last_transaction\":{\"tci\":%u,\"class_id\":%u,\"entity_id\":%u,\"action\":%u,\"result\":%u}",
			   (unsigned int)ctx->last_tx.tci,
			   (unsigned int)ctx->last_tx.class_id,
			   (unsigned int)ctx->last_tx.entity_id,
			   (unsigned int)ctx->last_tx.action,
			   (unsigned int)ctx->last_tx.result);
	} else {
		sb_puts(sb, ",\"last_transaction\":null");
	}
	sb_puts(sb, "}");
}

void zte_pond_format_datapath_json(const struct zte_pond_ctx *ctx,
				   struct zte_strbuf *sb)
{
	uint32_t i;

	sb_appendf(sb, "{\"service_ready\":%s,\"count\":%u,\"candidates\":[",
		   ctx->service_ready ? "true" : "false",
		   (unsigned int)ctx->flow_count);
	for (i = 0; i < ctx->flow_count; i++) {
		const struct zte_pon_flow *f = &ctx->flows[i];
		uint16_t compat_vid = (f->uni_vid >= 1U && f->uni_vid <= 4094U) ? f->uni_vid :
				      ((f->ani_vid >= 1U && f->ani_vid <= 4094U) ? f->ani_vid : 4096U);

		if (i > 0)
			sb_puts(sb, ",");
		sb_appendf(sb,
			   "{\"alloc_id\":%u,\"gem_id\":%u,\"vlan_id\":%u,"
			   "\"uni_vid\":%u,\"ani_vid\":%u,\"vlan_act\":%u,\"vlan_act_str\":",
			   (unsigned int)f->alloc_id,
			   (unsigned int)f->gem_id,
			   (unsigned int)compat_vid,
			   (unsigned int)f->uni_vid,
			   (unsigned int)f->ani_vid,
			   (unsigned int)f->vlan_act);
		sb_put_json_str(sb, vlan_act_label(f->vlan_act));
		/* "held": a multicast flow push_datapath_to_kernel() keeps back */
		sb_appendf(sb, ",\"pbit_mask\":%u,\"multicast\":%s,\"aes_enable\":%s,\"held\":%s}",
			   (unsigned int)f->pbit_mask,
			   f->multicast ? "true" : "false",
			   f->aes_enable ? "true" : "false",
			   zte_pon_mc_flow_in_use(ctx, f) ? "false" : "true");
	}
	sb_puts(sb, "]}");
}

void zte_pond_format_mib_json(const struct zte_pond_ctx *ctx,
			      struct zte_strbuf *sb)
{
	size_t i;
	bool first;

	sb_appendf(sb, "{\"mib_count\":%u,\"tconts\":[", (unsigned int)ctx->mib_count);
	first = true;
	for (i = 0; i < ctx->mib_count; i++) {
		const struct zte_omci_me *e = &ctx->mibs[i];
		if (!e->used || e->class_id != 262)
			continue;
		if (!first) sb_puts(sb, ",");
		first = false;
		sb_appendf(sb, "{\"eid\":%u,\"alloc_id\":%u}",
			   (unsigned int)e->entity_id,
			   (unsigned int)flow_be16(e->attrs[1].val));
	}

	sb_puts(sb, "],\"gem_ctps\":[");
	first = true;
	for (i = 0; i < ctx->mib_count; i++) {
		const struct zte_omci_me *e = &ctx->mibs[i];
		if (!e->used || e->class_id != 268)
			continue;
		if (!first) sb_puts(sb, ",");
		first = false;
		sb_appendf(sb, "{\"eid\":%u,\"gem_id\":%u,\"tcont_ptr\":%u,\"dir\":%u,\"enc_ring\":%u}",
			   (unsigned int)e->entity_id,
			   (unsigned int)flow_be16(e->attrs[1].val),
			   (unsigned int)flow_be16(e->attrs[2].val),
			   (unsigned int)e->attrs[3].val[0],
			   (unsigned int)e->attrs[10].val[0]);
	}

	sb_puts(sb, "],\"gem_iwtps\":[");
	first = true;
	for (i = 0; i < ctx->mib_count; i++) {
		const struct zte_omci_me *e = &ctx->mibs[i];
		if (!e->used || e->class_id != 266)
			continue;
		if (!first) sb_puts(sb, ",");
		first = false;
		sb_appendf(sb, "{\"eid\":%u,\"ctp_ptr\":%u,\"iw_opt\":%u,\"sp_ptr\":%u}",
			   (unsigned int)e->entity_id,
			   (unsigned int)flow_be16(e->attrs[1].val),
			   (unsigned int)e->attrs[2].val[0],
			   (unsigned int)flow_be16(e->attrs[3].val));
	}

	sb_puts(sb, "],\"mc_iwtps\":[");
	first = true;
	for (i = 0; i < ctx->mib_count; i++) {
		const struct zte_omci_me *e = &ctx->mibs[i];
		if (!e->used || e->class_id != 281)
			continue;
		if (!first) sb_puts(sb, ",");
		first = false;
		sb_appendf(sb, "{\"eid\":%u,\"ctp_ptr\":%u}",
			   (unsigned int)e->entity_id,
			   (unsigned int)flow_be16(e->attrs[1].val));
	}

	sb_puts(sb, "],\"mappers\":[");
	first = true;
	for (i = 0; i < ctx->mib_count; i++) {
		const struct zte_omci_me *e = &ctx->mibs[i];
		uint8_t p;
		if (!e->used || e->class_id != 130)
			continue;
		if (!first) sb_puts(sb, ",");
		first = false;
		sb_appendf(sb, "{\"eid\":%u,\"tp_type\":%u,\"tp_ptr\":%u,\"iwtp\":[",
			   (unsigned int)e->entity_id,
			   (unsigned int)e->attrs[13].val[0],
			   (unsigned int)flow_be16(e->attrs[1].val));
		for (p = 0; p < 8U; p++) {
			if (p > 0U) sb_puts(sb, ",");
			sb_appendf(sb, "%u", (unsigned int)flow_be16(e->attrs[2U + p].val));
		}
		sb_puts(sb, "]}");
	}

	sb_puts(sb, "],\"bridge_ports\":[");
	first = true;
	for (i = 0; i < ctx->mib_count; i++) {
		const struct zte_omci_me *e = &ctx->mibs[i];
		const struct zte_omci_me *vf;
		if (!e->used || e->class_id != 47)
			continue;
		if (!first) sb_puts(sb, ",");
		first = false;
		sb_appendf(sb, "{\"eid\":%u,\"bridge_id\":%u,\"port_num\":%u,\"tp_type\":%u,\"tp_ptr\":%u",
			   (unsigned int)e->entity_id,
			   (unsigned int)flow_be16(e->attrs[1].val),
			   (unsigned int)e->attrs[2].val[0],
			   (unsigned int)e->attrs[3].val[0],
			   (unsigned int)flow_be16(e->attrs[4].val));
		vf = zte_omci_find_me_const(ctx, 84, e->entity_id);
		if (vf) {
			uint8_t nent = vf->attrs[3].val[0];
			uint8_t vi;
			if (nent > 12U) nent = 12U;
			sb_appendf(sb, ",\"me84\":{\"fwd_op\":%u,\"vids\":[",
				   (unsigned int)vf->attrs[2].val[0]);
			for (vi = 0; vi < nent; vi++) {
				if (vi > 0U) sb_puts(sb, ",");
				sb_appendf(sb, "%u",
					   (unsigned int)(flow_be16(&vf->attrs[1].val[vi * 2U]) & 0x0fffU));
			}
			sb_puts(sb, "]}");
		}
		sb_puts(sb, "}");
	}

	sb_puts(sb, "],\"evtocd\":[");
	first = true;
	for (i = 0; i < ctx->mib_count; i++) {
		const struct zte_omci_me *e = &ctx->mibs[i];
		const struct zte_omci_table *tbl;
		size_t r;
		if (!e->used || e->class_id != 171)
			continue;
		if (!first) sb_puts(sb, ",");
		first = false;
		sb_appendf(sb, "{\"eid\":%u,\"assoc_type\":%u,\"assoc_ptr\":%u,\"ds_mode\":%u,\"rules\":[",
			   (unsigned int)e->entity_id,
			   (unsigned int)e->attrs[1].val[0],
			   (unsigned int)flow_be16(e->attrs[7].val),
			   (unsigned int)e->attrs[8].val[0]);
		tbl = zte_omci_get_table(ctx, e, 6);
		if (tbl) {
			for (r = 0; r < tbl->row_count; r++) {
				const uint8_t *d = tbl->rows[r].data;
				uint32_t w0, w1, w2, w3;
				if (tbl->rows[r].data_len != 16U)
					continue;
				w0 = flow_be32(&d[0]);
				w1 = flow_be32(&d[4]);
				w2 = flow_be32(&d[8]);
				w3 = flow_be32(&d[12]);
				if (r > 0U) sb_puts(sb, ",");
				sb_appendf(sb,
					   "{\"raw\":\"%08x%08x%08x%08x\","
					   "\"fo_p\":%u,\"fo_v\":%u,"
					   "\"fi_p\":%u,\"fi_v\":%u,\"fi_et\":%u,"
					   "\"rm\":%u,\"to_p\":%u,\"to_v\":%u,"
					   "\"ti_p\":%u,\"ti_v\":%u}",
					   (unsigned int)w0, (unsigned int)w1,
					   (unsigned int)w2, (unsigned int)w3,
					   (unsigned int)((w0 >> 28) & 0xfU),
					   (unsigned int)((w0 >> 15) & 0x1fffU),
					   (unsigned int)((w1 >> 28) & 0xfU),
					   (unsigned int)((w1 >> 15) & 0x1fffU),
					   (unsigned int)(w1 & 0xfU),
					   (unsigned int)((w2 >> 30) & 0x3U),
					   (unsigned int)((w2 >> 16) & 0xfU),
					   (unsigned int)((w2 >> 3) & 0x1fffU),
					   (unsigned int)((w3 >> 16) & 0xfU),
					   (unsigned int)((w3 >> 3) & 0x1fffU));
			}
		}
		sb_puts(sb, "]}");
	}

	sb_puts(sb, "],\"veips\":[");
	first = true;
	for (i = 0; i < ctx->mib_count; i++) {
		const struct zte_omci_me *e = &ctx->mibs[i];
		if (!e->used || e->class_id != 329)
			continue;
		if (!first) sb_puts(sb, ",");
		first = false;
		sb_appendf(sb, "{\"eid\":%u,\"admin\":%u}",
			   (unsigned int)e->entity_id,
			   (unsigned int)e->attrs[1].val[0]);
	}

	sb_puts(sb, "],\"enh_sec\":[");
	first = true;
	for (i = 0; i < ctx->mib_count; i++) {
		const struct zte_omci_me *e = &ctx->mibs[i];
		if (!e->used || e->class_id != 332)
			continue;
		if (!first) sb_puts(sb, ",");
		first = false;
		sb_appendf(sb, "{\"eid\":%u,\"algo\":%u,\"status\":%u}",
			   (unsigned int)e->entity_id,
			   (unsigned int)e->attrs[1].val[0],
			   (unsigned int)e->attrs[12].val[0]);
	}
	sb_puts(sb, "]}");
}

void zte_pond_format_events_json(const struct zte_pond_ctx *ctx,
				 uint32_t after_seq, struct zte_strbuf *sb)
{
	uint32_t oldest, s;
	bool first = true;

	sb_puts(sb, "[");
	if (ctx->event_seq > 0U) {
		oldest = (ctx->event_seq > ZTE_MAX_EVENTS) ?
			 (ctx->event_seq - ZTE_MAX_EVENTS + 1U) : 1U;
		if (after_seq + 1U > oldest)
			oldest = after_seq + 1U;
		for (s = oldest; s <= ctx->event_seq; s++) {
			const struct zte_pond_event *ev =
				&ctx->events[(s - 1U) % ZTE_MAX_EVENTS];

			if (ev->seq != s)
				continue;
			if (!first)
				sb_puts(sb, ",");
			first = false;
			sb_appendf(sb, "{\"sequence\":%u,\"timestamp_ms\":%llu,\"kind\":",
				   (unsigned int)ev->seq,
				   (unsigned long long)ev->ts_ms);
			sb_put_json_str(sb, ev->type);
			sb_puts(sb, ",\"message\":");
			sb_put_json_str(sb, ev->detail);
			sb_puts(sb, "}");
		}
	}
	sb_puts(sb, "]");
}
