// SPDX-License-Identifier: GPL-2.0-only
#include "sqm_ctl_internal.h"

#ifndef ZTE_NPU_FLOW_F_STAT_SHARED
#define ZTE_NPU_FLOW_F_STAT_SHARED	(1U << 5)
#endif

/* --- Live Hardware Connections Join (ZCAM/DDR + Conntrack + Prev Deltas) --- */
static uint32_t ipv6_nppt_crc32(uint32_t crc, const uint8_t *data, size_t len)
{
	while (len--) {
		crc ^= (uint32_t)(*data++) << 24;
		for (int bit = 0; bit < 8; bit++)
			crc = (crc & 0x80000000U) ? ((crc << 1) ^ 0x04c11db7U) : (crc << 1);
	}
	return crc;
}

static void build_npu_tuple_key(bool is_v6, uint8_t proto,
				const uint8_t src[16], const uint8_t dst[16],
				uint16_t sport, uint16_t dport,
				uint8_t key_out[16])
{
	memset(key_out, 0, 16);
	key_out[3] = (uint8_t)(dport & 0xffU);
	key_out[4] = (uint8_t)((dport >> 8) & 0xffU);
	key_out[5] = (uint8_t)(sport & 0xffU);
	key_out[6] = (uint8_t)((sport >> 8) & 0xffU);
	if (!is_v6) {
		uint32_t dip = ((uint32_t)dst[0] << 24) | ((uint32_t)dst[1] << 16) |
			       ((uint32_t)dst[2] << 8)  | (uint32_t)dst[3];
		uint32_t sip = ((uint32_t)src[0] << 24) | ((uint32_t)src[1] << 16) |
			       ((uint32_t)src[2] << 8)  | (uint32_t)src[3];
		key_out[7]  = (uint8_t)(dip & 0xffU);
		key_out[8]  = (uint8_t)((dip >> 8) & 0xffU);
		key_out[9]  = (uint8_t)((dip >> 16) & 0xffU);
		key_out[10] = (uint8_t)((dip >> 24) & 0xffU);
		key_out[11] = (uint8_t)(sip & 0xffU);
		key_out[12] = (uint8_t)((sip >> 8) & 0xffU);
		key_out[13] = (uint8_t)((sip >> 16) & 0xffU);
		key_out[14] = (uint8_t)((sip >> 24) & 0xffU);
	} else {
		uint32_t dc = ipv6_nppt_crc32(0, dst, 16);
		dc = ipv6_nppt_crc32(dc, src, 16);
		uint32_t sc = ipv6_nppt_crc32(0, src, 16);
		sc = ipv6_nppt_crc32(sc, dst, 16);
		key_out[7]  = (uint8_t)(dc & 0xffU);
		key_out[8]  = (uint8_t)((dc >> 8) & 0xffU);
		key_out[9]  = (uint8_t)((dc >> 16) & 0xffU);
		key_out[10] = (uint8_t)((dc >> 24) & 0xffU);
		key_out[11] = (uint8_t)(sc & 0xffU);
		key_out[12] = (uint8_t)((sc >> 8) & 0xffU);
		key_out[13] = (uint8_t)((sc >> 16) & 0xffU);
		key_out[14] = (uint8_t)((sc >> 24) & 0xffU);
	}
	key_out[15] = proto;
}

static bool is_private_lan_addr(bool is_v6, const uint8_t a[16])
{
	if (!is_v6) {
		if (a[0] == 10U)
			return true;
		if (a[0] == 172U && (a[1] & 0xf0U) == 16U)
			return true;
		if (a[0] == 192U && a[1] == 168U)
			return true;
		return false;
	}
	return (a[0] & 0xfeU) == 0xfcU || (a[0] == 0xfeU && (a[1] & 0xc0U) == 0x80U);
}

struct lan_v6_prefix {
	uint8_t addr[16];
	uint8_t plen;
};

static bool ipv6_prefix_match(const uint8_t a[16], const uint8_t pfx[16],
			      uint8_t plen)
{
	if (plen > 128U)
		return false;
	uint8_t full = plen / 8U;
	uint8_t rem = plen % 8U;
	if (full > 0U && memcmp(a, pfx, full) != 0)
		return false;
	if (rem > 0U) {
		uint8_t mask = (uint8_t)(0xffU << (8U - rem));
		if ((a[full] & mask) != (pfx[full] & mask))
			return false;
	}
	return true;
}

static uint8_t netmask_v6_plen(const uint8_t m[16])
{
	uint8_t plen = 0U;
	for (int i = 0; i < 16; i++) {
		uint8_t b = m[i];
		if (b == 0xffU) {
			plen += 8U;
		} else {
			while (b & 0x80U) {
				plen++;
				b <<= 1;
			}
			break;
		}
	}
	return plen;
}

static size_t collect_lan_v6_prefixes(struct lan_v6_prefix *out, size_t cap)
{
	if (!out || cap == 0U || zc_root_prefix()[0])
		return 0U;
	struct ifaddrs *ifas = NULL;
	if (getifaddrs(&ifas) != 0 || !ifas)
		return 0U;

	size_t n = 0U;
	for (struct ifaddrs *ifa = ifas; ifa && n < cap; ifa = ifa->ifa_next) {
		if (!ifa->ifa_name || !ifa->ifa_addr || !ifa->ifa_netmask)
			continue;
		if (ifa->ifa_addr->sa_family != AF_INET6)
			continue;
		if (strncmp(ifa->ifa_name, "br-lan", 6) != 0 &&
		    strncmp(ifa->ifa_name, "lan", 3) != 0)
			continue;
		const struct sockaddr_in6 *sa =
			(const struct sockaddr_in6 *)ifa->ifa_addr;
		const struct sockaddr_in6 *nm =
			(const struct sockaddr_in6 *)ifa->ifa_netmask;
		if (IN6_IS_ADDR_UNSPECIFIED(&sa->sin6_addr) ||
		    IN6_IS_ADDR_LOOPBACK(&sa->sin6_addr) ||
		    IN6_IS_ADDR_LINKLOCAL(&sa->sin6_addr) ||
		    IN6_IS_ADDR_MULTICAST(&sa->sin6_addr))
			continue;
		uint8_t plen = netmask_v6_plen(nm->sin6_addr.s6_addr);
		if (plen == 0U || plen >= 128U)
			continue;
		memcpy(out[n].addr, sa->sin6_addr.s6_addr, 16);
		out[n].plen = plen;
		n++;
	}
	freeifaddrs(ifas);
	return n;
}

static bool is_lan_v6_addr(const uint8_t a[16],
			   const uint8_t (*neigh6)[16], size_t n_neigh6,
			   const struct lan_v6_prefix *pfxs, size_t n_pfxs)
{
	if (is_private_lan_addr(true, a))
		return true;
	for (size_t i = 0; i < n_neigh6; i++) {
		if (memcmp(a, neigh6[i], 16) == 0)
			return true;
	}
	for (size_t i = 0; i < n_pfxs; i++) {
		if (ipv6_prefix_match(a, pfxs[i].addr, pfxs[i].plen))
			return true;
	}
	return false;
}

static void decode_sqm_ct_mark(uint32_t mark, uint8_t *q_out, const char **orig_out)
{
	if ((mark & 0xfffffff8U) == 0x53514d00U) {
		*q_out = (uint8_t)(mark & 7U);
		*orig_out = "pinned";
		return;
	}
	if ((mark & 0xffff0000U) != 0x53510000U) {
		*q_out = 4U;
		*orig_out = "default";
		return;
	}

	uint8_t q = (uint8_t)(mark & 7U);
	uint8_t fl = (uint8_t)(mark & 0xf8U);
	*q_out = q;

	if (!(fl & 0x80U)) {
		*orig_out = "observing";
		return;
	}
	if (fl & 0x08U) {
		*orig_out = "whitelist";
		return;
	}
	if (fl & 0x10U) {
		*orig_out = "pinned";
		return;
	}

	uint8_t tag = (uint8_t)((mark >> 11) & 7U);
	switch (tag) {
	case 1: *orig_out = "control"; break;
	case 2: *orig_out = "dscp"; break;
	case 3: *orig_out = "sni"; break;
	case 4: *orig_out = "oaf_sig"; break;
	case 5: *orig_out = "game_udp"; break;
	case 6: *orig_out = "bt_dpi"; break;
	case 7: *orig_out = (fl & 0x20U) ? "bt_learned" : ((q == 6U) ? "bulk_auto" : "bt_learned"); break;
	default:
		*orig_out = (q >= 3U && q <= 5U && (fl & 0x40U)) ? "web" : "default";
		break;
	}
}

struct conn_prev_sample {
	uint64_t hash;
	uint64_t bytes;
	uint64_t pkts;
	uint64_t up_bytes;
	uint64_t down_bytes;
	bool has_dir;
};

struct conn_item {
	char proto[8];
	char family[8];
	char src[64];
	char dst[64];
	char lan_ip[64];
	char peer_ip[64];
	uint16_t sport;
	uint16_t dport;
	uint16_t lan_port;
	uint16_t peer_port;
	char hw[8];
	int meter;
	uint8_t queue;
	const char *origin;
	uint64_t bytes;
	uint64_t up_bytes;
	uint64_t down_bytes;
	uint64_t pkts;
	uint64_t kbps;
	uint64_t up_kbps;
	uint64_t down_kbps;
	uint64_t pps;
	uint32_t cap_id;
	const char *cap_scope;
	uint64_t cap_up_kbps;
	uint64_t cap_down_kbps;
	bool stat_shared;
	uint64_t hash;
};

static uint64_t fnv1a_conn_hash(const char *proto, const char *src, uint16_t sp,
				const char *dst, uint16_t dp)
{
	uint64_t h = 0xcbf29ce484222325ULL;
	char buf[192];
	int n = snprintf(buf, sizeof(buf), "%s|%s|%u|%s|%u", proto, src, sp, dst, dp);

	for (int i = 0; i < n; i++) {
		h ^= (uint8_t)buf[i];
		h *= 0x100000001b3ULL;
	}
	return h;
}

static uint32_t flow_key_hash13(const uint8_t key[13])
{
	uint32_t h = 2166136261U;

	for (int i = 0; i < 13; i++) {
		h ^= key[i];
		h *= 16777619U;
	}
	return h;
}

static int cmp_conn_desc(const void *a, const void *b)
{
	const struct conn_item *ca = (const struct conn_item *)a;
	const struct conn_item *cb = (const struct conn_item *)b;

	if (ca->kbps != cb->kbps)
		return (ca->kbps < cb->kbps) ? 1 : -1;
	if (ca->bytes != cb->bytes)
		return (ca->bytes < cb->bytes) ? 1 : -1;
	return 0;
}

int cmd_connections_json(void)
{
	const uint32_t fcap_cap = 512U;
	struct zte_npu_flows_req freq;
	struct zte_npu_flow_record *frec = calloc(ZTE_NPU_CTL_MAX_FLOWS_BATCH, sizeof(*frec));
	struct zte_npu_sqm_snap_req *snap = calloc(1, sizeof(*snap));
	struct zte_npu_sqm_flow_cap_entry *fcaps = calloc(fcap_cap, sizeof(*fcaps));
	struct zte_npu_clients_resp *cl_resp = calloc(1, sizeof(*cl_resp));

	if (!frec || !snap || !fcaps || !cl_resp) {
		free(frec); free(snap); free(fcaps); free(cl_resp);
		return 1;
	}

	memset(&freq, 0, sizeof(freq));
	int fd = zc_npu_ctl_open(false);
	if (fd >= 0) {
		freq.version = ZTE_NPU_CTL_VERSION;
		freq.max_records = ZTE_NPU_CTL_MAX_FLOWS_BATCH;
		freq.records_ptr = (uint64_t)(uintptr_t)frec;
		(void)zc_npu_ctl_ioctl(fd, ZTE_NPU_CTL_IOC_DUMP_FLOWS, &freq);

		snap->version = ZTE_NPU_CTL_VERSION;
		snap->max_flow_caps = fcap_cap;
		snap->flow_caps_ptr = (uint64_t)(uintptr_t)fcaps;
		(void)zc_npu_ctl_ioctl(fd, ZTE_NPU_CTL_IOC_SQM_SNAP, snap);

		cl_resp->version = ZTE_NPU_CTL_VERSION;
		(void)zc_npu_ctl_ioctl(fd, ZTE_NPU_CTL_IOC_GET_CLIENTS, cl_resp);
		if (fd < 999)
			close(fd);
	}

	/*
	 * Index the hardware flow dump by tuple key so the conntrack join is
	 * O(C + F) instead of O(C * F).  With up to 4096 dumped flows the old
	 * nested scan dominated `connections` latency (~100-150 ms/call).
	 */
	uint32_t flow_hash_sz = 0U;
	uint32_t *flow_head = NULL;
	uint32_t *flow_next = NULL;
	if (freq.count > 0U) {
		flow_hash_sz = 16U;
		while (flow_hash_sz < (uint32_t)freq.count * 2U &&
		       flow_hash_sz < (1U << 16))
			flow_hash_sz <<= 1U;
		flow_head = malloc(flow_hash_sz * sizeof(*flow_head));
		flow_next = malloc((size_t)freq.count * sizeof(*flow_next));
		if (flow_head && flow_next) {
			for (uint32_t i = 0; i < flow_hash_sz; i++)
				flow_head[i] = UINT32_MAX;
			/* Insert in reverse so bucket chains preserve ascending index order. */
			for (uint32_t fi = freq.count; fi-- > 0U;) {
				uint32_t b = flow_key_hash13(frec[fi].key + 3) &
					     (flow_hash_sz - 1U);

				flow_next[fi] = flow_head[b];
				flow_head[b] = fi;
			}
		} else {
			free(flow_head);
			free(flow_next);
			flow_head = NULL;
			flow_next = NULL;
		}
	}

	uint64_t prev_ts_ns = 0;
	struct conn_prev_sample *prev_arr = calloc(1024, sizeof(*prev_arr));
	size_t n_prev = 0;
	char prev_rel[384];
	const char *prev_path = zc_rel_path(CONN_PREV_PATH, prev_rel, sizeof(prev_rel));
	{
		FILE *pf = fopen(prev_path, "r");
		if (pf && prev_arr) {
			char pline[192];
			if (fgets(pline, sizeof(pline), pf)) {
				unsigned long long ts = 0;
				if (sscanf(pline, "%llu", &ts) == 1)
					prev_ts_ns = (uint64_t)ts;
			}
			while (n_prev < 1024U && fgets(pline, sizeof(pline), pf)) {
				unsigned long long h = 0, b = 0, pk = 0, ub = 0, db = 0;
				int nf = sscanf(pline, "%llx %llu %llu %llu %llu",
						&h, &b, &pk, &ub, &db);
				if (nf >= 3) {
					prev_arr[n_prev].hash = (uint64_t)h;
					prev_arr[n_prev].bytes = (uint64_t)b;
					prev_arr[n_prev].pkts = (uint64_t)pk;
					prev_arr[n_prev].up_bytes = (nf == 5) ? (uint64_t)ub : 0ULL;
					prev_arr[n_prev].down_bytes = (nf == 5) ? (uint64_t)db : 0ULL;
					prev_arr[n_prev].has_dir = (nf == 5);
					n_prev++;
				}
			}
			fclose(pf);
		}
	}
	uint64_t now_ns = zc_mono_ns();
	uint64_t dt_ms = (prev_ts_ns > 0 && now_ns > prev_ts_ns) ?
			 ((now_ns - prev_ts_ns) / 1000000ULL) : 0ULL;

	struct conn_item *conns = calloc(512, sizeof(*conns));
	size_t n_conns = 0;
	uint32_t total_ct = 0;

	uint8_t neigh6_bin[256][16];
	size_t n_neigh6 = 0U;
	{
		struct arp_entry *n6_raw = calloc(256, sizeof(*n6_raw));
		if (n6_raw) {
			size_t raw_cnt = load_ipv6_neigh(n6_raw, 256);
			for (size_t i = 0; i < raw_cnt && n_neigh6 < 256U; i++) {
				if (inet_pton(AF_INET6, n6_raw[i].ip, neigh6_bin[n_neigh6]) == 1)
					n_neigh6++;
			}
			free(n6_raw);
		}
	}
	struct lan_v6_prefix lan_v6_pfxs[16];
	size_t n_lan_v6_pfxs = collect_lan_v6_prefixes(lan_v6_pfxs, 16);

	char ct_rel[384];
	FILE *cf = fopen(zc_rel_path("/proc/net/nf_conntrack", ct_rel, sizeof(ct_rel)), "r");
	if (cf && conns) {
		char line[1024];
		while (fgets(line, sizeof(line), cf)) {
			bool is_v6 = (strncmp(line, "ipv6", 4) == 0);
			if (!is_v6 && strncmp(line, "ipv4", 4) != 0)
				continue;

			bool is_tcp = (strstr(line, " tcp ") != NULL);
			bool is_udp = !is_tcp && (strstr(line, " udp ") != NULL);
			if (!is_tcp && !is_udp)
				continue;
			/*
			 * Only the first 512 conntrack entries are materialized for
			 * the JSON view.  Large NAT conntrack tables are common after
			 * a connection storm; counting the remainder without tokenizing
			 * every line keeps the polling RPC cheap on the router CPU.
			 */
			if (n_conns >= 512U) {
				if (strstr(line, "src=") && strstr(line, "dst="))
					total_ct++;
				continue;
			}

			char o_src[64] = "", o_dst[64] = "", r_src[64] = "", r_dst[64] = "";
			unsigned int o_sp = 0, o_dp = 0, r_sp = 0, r_dp = 0;
			unsigned long long pk1 = 0, by1 = 0, pk2 = 0, by2 = 0;
			uint32_t mark = 0;
			int src_seen = 0, dst_seen = 0, sp_seen = 0, dp_seen = 0;
			int pk_seen = 0, by_seen = 0;
			bool ct_hw_offload = (strstr(line, "[HW_OFFLOAD]") != NULL);
			bool ct_sw_offload = (strstr(line, "[OFFLOAD]") != NULL);

			char *save = NULL;
			for (char *tok = strtok_r(line, " \t\r\n", &save); tok;
			     tok = strtok_r(NULL, " \t\r\n", &save)) {
				if (strncmp(tok, "src=", 4) == 0) {
					if (src_seen++ == 0)
						snprintf(o_src, sizeof(o_src), "%s", tok + 4);
					else if (src_seen == 2)
						snprintf(r_src, sizeof(r_src), "%s", tok + 4);
				} else if (strncmp(tok, "dst=", 4) == 0) {
					if (dst_seen++ == 0)
						snprintf(o_dst, sizeof(o_dst), "%s", tok + 4);
					else if (dst_seen == 2)
						snprintf(r_dst, sizeof(r_dst), "%s", tok + 4);
				} else if (strncmp(tok, "sport=", 6) == 0) {
					if (sp_seen++ == 0)
						o_sp = (unsigned int)strtoul(tok + 6, NULL, 10);
					else if (sp_seen == 2)
						r_sp = (unsigned int)strtoul(tok + 6, NULL, 10);
				} else if (strncmp(tok, "dport=", 6) == 0) {
					if (dp_seen++ == 0)
						o_dp = (unsigned int)strtoul(tok + 6, NULL, 10);
					else if (dp_seen == 2)
						r_dp = (unsigned int)strtoul(tok + 6, NULL, 10);
				} else if (strncmp(tok, "packets=", 8) == 0) {
					if (pk_seen++ == 0)
						pk1 = strtoull(tok + 8, NULL, 10);
					else if (pk_seen == 2)
						pk2 = strtoull(tok + 8, NULL, 10);
				} else if (strncmp(tok, "bytes=", 6) == 0) {
					if (by_seen++ == 0)
						by1 = strtoull(tok + 6, NULL, 10);
					else if (by_seen == 2)
						by2 = strtoull(tok + 6, NULL, 10);
				} else if (strncmp(tok, "mark=", 5) == 0) {
					mark = (uint32_t)strtoul(tok + 5, NULL, 0);
				}
			}

			if (!o_src[0] || !o_dst[0])
				continue;
			total_ct++;

			uint8_t oa_s[16] = { 0 }, oa_d[16] = { 0 };
			uint8_t ra_s[16] = { 0 }, ra_d[16] = { 0 };
			int af = is_v6 ? AF_INET6 : AF_INET;
			(void)inet_pton(af, o_src, oa_s);
			(void)inet_pton(af, o_dst, oa_d);
			if (r_src[0])
				(void)inet_pton(af, r_src, ra_s);
			if (r_dst[0])
				(void)inet_pton(af, r_dst, ra_d);

			struct conn_item *ci = &conns[n_conns++];
			snprintf(ci->proto, sizeof(ci->proto), "%s", is_tcp ? "tcp" : "udp");
			snprintf(ci->family, sizeof(ci->family), "%s", is_v6 ? "ipv6" : "ipv4");
			snprintf(ci->src, sizeof(ci->src), "%s", o_src);
			snprintf(ci->dst, sizeof(ci->dst), "%s", o_dst);
			ci->sport = (uint16_t)o_sp;
			ci->dport = (uint16_t)o_dp;

			const uint8_t *dst_a = r_src[0] ? ra_s : oa_d;
			bool src_lan = is_v6 ?
				is_lan_v6_addr(oa_s, (const uint8_t (*)[16])neigh6_bin,
					       n_neigh6, lan_v6_pfxs, n_lan_v6_pfxs) :
				is_private_lan_addr(false, oa_s);
			bool dst_lan = is_v6 ?
				is_lan_v6_addr(dst_a, (const uint8_t (*)[16])neigh6_bin,
					       n_neigh6, lan_v6_pfxs, n_lan_v6_pfxs) :
				is_private_lan_addr(false, dst_a);
			bool orig_lan = src_lan ? true : (dst_lan ? false : (o_sp >= 1024U));
			if (orig_lan) {
				snprintf(ci->lan_ip, sizeof(ci->lan_ip), "%s", o_src);
				ci->lan_port = (uint16_t)o_sp;
				snprintf(ci->peer_ip, sizeof(ci->peer_ip), "%s", o_dst);
				ci->peer_port = (uint16_t)o_dp;
			} else {
				snprintf(ci->lan_ip, sizeof(ci->lan_ip), "%s",
					 r_src[0] ? r_src : o_dst);
				ci->lan_port = (uint16_t)(r_sp ? r_sp : o_dp);
				snprintf(ci->peer_ip, sizeof(ci->peer_ip), "%s", o_src);
				ci->peer_port = (uint16_t)o_sp;
			}

			decode_sqm_ct_mark(mark, &ci->queue, &ci->origin);
			ci->meter = -1;
			snprintf(ci->hw, sizeof(ci->hw), "%s",
				 ct_hw_offload ? "npu" : (ct_sw_offload ? "ft" : "sw"));

			uint8_t k_orig[16], k_repl[16];
			uint8_t l4p = is_tcp ? IPPROTO_TCP : IPPROTO_UDP;
			build_npu_tuple_key(is_v6, l4p, oa_s, oa_d,
					    (uint16_t)o_sp, (uint16_t)o_dp, k_orig);
			build_npu_tuple_key(is_v6, l4p, ra_s, ra_d,
					    (uint16_t)r_sp, (uint16_t)r_dp, k_repl);

			uint64_t hw_orig_pk = 0, hw_orig_by = 0;
			uint64_t hw_repl_pk = 0, hw_repl_by = 0;
			if (freq.count > 0U && flow_head && flow_next) {
				uint32_t b = flow_key_hash13(k_orig + 3) &
					     (flow_hash_sz - 1U);

				for (uint32_t fi = flow_head[b]; fi != UINT32_MAX;
				     fi = flow_next[fi]) {
					const struct zte_npu_flow_record *fr = &frec[fi];

					if (memcmp(fr->key + 3, k_orig + 3, 13) != 0)
						continue;
					snprintf(ci->hw, sizeof(ci->hw), "%s",
						 (fr->flags & ZTE_NPU_FLOW_F_IN_DDR) ? "ddr" : "zcam");
					ci->queue = (uint8_t)(fr->queue & 7U);
					if (fr->flags & ZTE_NPU_FLOW_F_POLICE_SET)
						ci->meter = (int)fr->meter_bucket;
					if (fr->flags & ZTE_NPU_FLOW_F_HAS_STAT) {
						if (fr->flags & ZTE_NPU_FLOW_F_STAT_SHARED) {
							ci->stat_shared = true;
						} else {
							hw_orig_pk += fr->packets;
							hw_orig_by += fr->bytes;
						}
					}
				}
				if (r_src[0] &&
				    memcmp(k_orig + 3, k_repl + 3, 13) != 0) {
					b = flow_key_hash13(k_repl + 3) &
					    (flow_hash_sz - 1U);
					for (uint32_t fi = flow_head[b]; fi != UINT32_MAX;
					     fi = flow_next[fi]) {
						const struct zte_npu_flow_record *fr = &frec[fi];

						if (memcmp(fr->key + 3, k_repl + 3, 13) != 0)
							continue;
						snprintf(ci->hw, sizeof(ci->hw), "%s",
							 (fr->flags & ZTE_NPU_FLOW_F_IN_DDR) ? "ddr" : "zcam");
						ci->queue = (uint8_t)(fr->queue & 7U);
						if (fr->flags & ZTE_NPU_FLOW_F_POLICE_SET)
							ci->meter = (int)fr->meter_bucket;
						if (fr->flags & ZTE_NPU_FLOW_F_HAS_STAT) {
							if (fr->flags & ZTE_NPU_FLOW_F_STAT_SHARED) {
								ci->stat_shared = true;
							} else {
								hw_repl_pk += fr->packets;
								hw_repl_by += fr->bytes;
							}
						}
					}
				}
			} else {
				for (uint32_t fi = 0; fi < freq.count; fi++) {
					const struct zte_npu_flow_record *fr = &frec[fi];
					bool m_orig = (memcmp(fr->key + 3, k_orig + 3, 13) == 0);
					bool m_repl = (!m_orig && r_src[0] &&
						       memcmp(fr->key + 3, k_repl + 3, 13) == 0);
					if (m_orig || m_repl) {
						snprintf(ci->hw, sizeof(ci->hw), "%s",
							 (fr->flags & ZTE_NPU_FLOW_F_IN_DDR) ? "ddr" : "zcam");
						ci->queue = (uint8_t)(fr->queue & 7U);
						if (fr->flags & ZTE_NPU_FLOW_F_POLICE_SET)
							ci->meter = (int)fr->meter_bucket;
						if (fr->flags & ZTE_NPU_FLOW_F_HAS_STAT) {
							if (fr->flags & ZTE_NPU_FLOW_F_STAT_SHARED) {
								ci->stat_shared = true;
							} else if (m_orig) {
								hw_orig_pk += fr->packets;
								hw_orig_by += fr->bytes;
							} else {
								hw_repl_pk += fr->packets;
								hw_repl_by += fr->bytes;
							}
						}
					}
				}
			}

			uint64_t orig_pk = (pk1 >= hw_orig_pk) ? pk1 : hw_orig_pk;
			uint64_t repl_pk = (pk2 >= hw_repl_pk) ? pk2 : hw_repl_pk;
			uint64_t orig_by = (by1 >= hw_orig_by) ? by1 : hw_orig_by;
			uint64_t repl_by = (by2 >= hw_repl_by) ? by2 : hw_repl_by;
			ci->up_bytes = orig_lan ? orig_by : repl_by;
			ci->down_bytes = orig_lan ? repl_by : orig_by;
			ci->pkts = orig_pk + repl_pk;
			ci->bytes = ci->up_bytes + ci->down_bytes;
			ci->hash = fnv1a_conn_hash(ci->proto, ci->src, ci->sport,
						   ci->dst, ci->dport);

			if (dt_ms >= 200ULL) {
				for (size_t pi = 0; pi < n_prev; pi++) {
					if (prev_arr[pi].hash == ci->hash) {
						if (prev_arr[pi].has_dir) {
							uint64_t du = (ci->up_bytes >= prev_arr[pi].up_bytes) ?
								      (ci->up_bytes - prev_arr[pi].up_bytes) : 0ULL;
							uint64_t dd = (ci->down_bytes >= prev_arr[pi].down_bytes) ?
								      (ci->down_bytes - prev_arr[pi].down_bytes) : 0ULL;
							ci->up_kbps = (du * 8ULL) / dt_ms;
							ci->down_kbps = (dd * 8ULL) / dt_ms;
							ci->kbps = ci->up_kbps + ci->down_kbps;
						} else {
							uint64_t db = (ci->bytes >= prev_arr[pi].bytes) ?
								      (ci->bytes - prev_arr[pi].bytes) : 0ULL;
							ci->kbps = (db * 8ULL) / dt_ms;
							if (ci->up_bytes > 0ULL && ci->down_bytes == 0ULL)
								ci->up_kbps = ci->kbps;
							else if (ci->down_bytes > 0ULL && ci->up_bytes == 0ULL)
								ci->down_kbps = ci->kbps;
						}
						uint64_t dp = (ci->pkts >= prev_arr[pi].pkts) ?
							      (ci->pkts - prev_arr[pi].pkts) : 0ULL;
						ci->pps = (dp * 1000ULL) / dt_ms;
						break;
					}
				}
			}

			uint8_t lan_bin[16] = { 0 }, peer_bin[16] = { 0 };
			(void)inet_pton(af, ci->lan_ip, lan_bin);
			(void)inet_pton(af, ci->peer_ip, peer_bin);
			size_t alen = is_v6 ? 16U : 4U;
			uint32_t out_fcaps = snap->out_flow_caps <= fcap_cap ?
					     snap->out_flow_caps : fcap_cap;
			for (uint32_t ci_idx = 0; ci_idx < out_fcaps; ci_idx++) {
				const struct zte_npu_sqm_flow_cap_entry *fc = &fcaps[ci_idx];
				if (fc->has_peer & 2U)
					continue;
				bool fc_v6 = (fc->family == AF_INET6 || fc->family == 10U);
				if (fc_v6 != is_v6)
					continue;
				if (fc->proto != 0U && fc->proto != l4p)
					continue;
				if (memcmp(fc->lan_addr, lan_bin, alen) != 0)
					continue;
				if ((fc->has_peer & 1U) && memcmp(fc->peer_addr, peer_bin, alen) != 0)
					continue;
				if (fc->lport != 0U && fc->lport != ci->lan_port)
					continue;
				if (fc->pport != 0U && fc->pport != ci->peer_port)
					continue;
				ci->cap_id = fc->id;
				ci->cap_scope = (fc->scope == 0U) ? "flow" : "group";
				ci->cap_up_kbps = fc->up_kbps;
				ci->cap_down_kbps = fc->down_kbps;
				if (fc->scope == 0U)
					break;
			}
		}
		fclose(cf);
	}

	if (conns) {
		char tmp_prev[432];
		int tn = snprintf(tmp_prev, sizeof(tmp_prev), "%s.tmp.%d",
				  prev_path, (int)getpid());
		if (tn > 0 && (size_t)tn < sizeof(tmp_prev)) {
			FILE *wf = fopen(tmp_prev, "w");
			if (wf) {
				fprintf(wf, "%llu\n", (unsigned long long)now_ns);
				for (size_t i = 0; i < n_conns; i++) {
					fprintf(wf, "%llx %llu %llu %llu %llu\n",
						(unsigned long long)conns[i].hash,
						(unsigned long long)conns[i].bytes,
						(unsigned long long)conns[i].pkts,
						(unsigned long long)conns[i].up_bytes,
						(unsigned long long)conns[i].down_bytes);
				}
				bool io_ok = !ferror(wf);
				if (fclose(wf) == 0 && io_ok && rename(tmp_prev, prev_path) == 0)
					(void)0;
				else
					(void)unlink(tmp_prev);
			}
		}
		if (n_conns > 1U)
			qsort(conns, n_conns, sizeof(conns[0]), cmp_conn_desc);
	}

	struct zc_buf jb;
	zc_buf_init(&jb, 8192);
	zc_buf_printf(&jb,
		      "{\"total\":%u,\"hw_zcam\":%u,\"hw_ddr\":%u,"
		      "\"cap_buckets\":%u,\"cap_buckets_max\":%u,\"flow_caps\":",
		      (unsigned int)total_ct,
		      (unsigned int)freq.total_zcam,
		      (unsigned int)freq.total_ddr,
		      (unsigned int)snap->cap_buckets,
		      (unsigned int)(snap->cap_buckets_max ? snap->cap_buckets_max : 2028U));
	{
		struct zc_oaf_catalog c_cat;
		uint32_t out_fcaps = snap->out_flow_caps <= fcap_cap ?
				     snap->out_flow_caps : fcap_cap;
		(void)zc_oaf_catalog_load_tmpfs(&c_cat);
		append_flow_caps_json(&jb, &c_cat, fcaps, out_fcaps);
		zc_oaf_catalog_free(&c_cat);
	}
	zc_buf_puts(&jb, ",\"host_limits\":");
	append_host_limits_json(&jb, cl_resp);
	zc_buf_puts(&jb, ",\"connections\":[");

	size_t emit_lim = n_conns < 200U ? n_conns : 200U;
	for (size_t i = 0; i < emit_lim; i++) {
		const struct conn_item *c = &conns[i];
		if (i > 0)
			zc_buf_puts(&jb, ",");
		zc_buf_puts(&jb, "{\"proto\":");
		zc_buf_json_str(&jb, c->proto);
		zc_buf_puts(&jb, ",\"family\":");
		zc_buf_json_str(&jb, c->family);
		zc_buf_puts(&jb, ",\"src\":");
		zc_buf_json_str(&jb, c->src);
		zc_buf_printf(&jb, ",\"sport\":%u,\"dst\":", (unsigned int)c->sport);
		zc_buf_json_str(&jb, c->dst);
		zc_buf_printf(&jb, ",\"dport\":%u,\"lan_ip\":", (unsigned int)c->dport);
		zc_buf_json_str(&jb, c->lan_ip);
		zc_buf_printf(&jb, ",\"lan_port\":%u,\"peer_ip\":", (unsigned int)c->lan_port);
		zc_buf_json_str(&jb, c->peer_ip);
		zc_buf_printf(&jb, ",\"peer_port\":%u,\"hw\":", (unsigned int)c->peer_port);
		zc_buf_json_str(&jb, c->hw);
		zc_buf_printf(&jb, ",\"meter\":%d,\"queue\":%u,\"origin\":",
			      c->meter, (unsigned int)c->queue);
		zc_buf_json_str(&jb, c->origin ? c->origin : "default");
		zc_buf_printf(&jb,
			      ",\"bytes\":%llu,\"pkts\":%llu,\"kbps\":%llu,"
			      "\"up_kbps\":%llu,\"down_kbps\":%llu,\"pps\":%llu,"
			      "\"cap_id\":%u,\"cap_scope\":",
			      (unsigned long long)c->bytes,
			      (unsigned long long)c->pkts,
			      (unsigned long long)c->kbps,
			      (unsigned long long)c->up_kbps,
			      (unsigned long long)c->down_kbps,
			      (unsigned long long)c->pps,
			      (unsigned int)c->cap_id);
		zc_buf_json_str(&jb, c->cap_scope ? c->cap_scope : "");
		zc_buf_printf(&jb,
			      ",\"cap_up_kbps\":%llu,\"cap_down_kbps\":%llu,\"stat_scope\":\"%s\"}",
			      (unsigned long long)c->cap_up_kbps,
			      (unsigned long long)c->cap_down_kbps,
			      c->stat_shared ? "group" : "flow");
	}
	zc_buf_puts(&jb, "]}\n");

	if (!jb.oom && jb.data)
		fputs(jb.data, stdout);

	zc_buf_free(&jb);
	free(flow_head);
	free(flow_next);
	free(conns);
	free(prev_arr);
	free(frec); free(snap); free(fcaps); free(cl_resp);
	return 0;
}
