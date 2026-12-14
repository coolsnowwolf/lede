// SPDX-License-Identifier: GPL-2.0-only
/*
 * ZTE ZX279133/ZX279132 stateless NPU MAC client-limits control applet.
 *
 * Drives /dev/zx279133-ctl directly via ZTE_NPU_CTL_IOC_GET_CLIENTS and
 * ZTE_NPU_CTL_IOC_SET_CLIENT with zero UCI, ARP, or /etc/config/sqm-npu
 * side effects.
 */
#include "zte_core.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void client_limits_usage(FILE *out)
{
	fprintf(out,
		"Usage:\n"
		"  zte-core client-limits [list]\n"
		"  zte-core client-limits set <MAC> <upload_bps> <download_bps> [burst_bytes]\n"
		"  zte-core client-limits clear <MAC>\n");
}

static int hex_nibble(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return 10 + (c - 'a');
	if (c >= 'A' && c <= 'F')
		return 10 + (c - 'A');
	return -1;
}

static bool parse_unicast_mac(const char *s, uint8_t mac[6])
{
	uint8_t acc = 0;

	if (!s || strlen(s) != 17U)
		return false;

	for (size_t i = 0; i < 6U; i++) {
		int hi = hex_nibble(s[i * 3U]);
		int lo = hex_nibble(s[i * 3U + 1U]);

		if (hi < 0 || lo < 0)
			return false;
		if (i < 5U && s[i * 3U + 2U] != ':')
			return false;
		mac[i] = (uint8_t)((hi << 4) | lo);
		acc |= mac[i];
	}

	/* Reject multicast/broadcast and all-zero MACs (matches kernel is_valid_ether_addr). */
	if (acc == 0U || (mac[0] & 0x01U) != 0U)
		return false;

	return true;
}

static bool parse_u64_strict(const char *s, uint64_t *out)
{
	if (!s || !*s)
		return false;

	for (const char *p = s; *p; p++) {
		if (*p < '0' || *p > '9')
			return false;
	}

	errno = 0;
	char *end = NULL;
	unsigned long long v = strtoull(s, &end, 10);
	if (errno == ERANGE || !end || *end != '\0')
		return false;

	*out = (uint64_t)v;
	return true;
}

static bool parse_u32_strict(const char *s, uint32_t *out)
{
	uint64_t v = 0;

	if (!parse_u64_strict(s, &v) || v > (uint64_t)UINT32_MAX)
		return false;

	*out = (uint32_t)v;
	return true;
}

static int cmd_list(void)
{
	struct zte_npu_clients_resp *resp = calloc(1, sizeof(*resp));
	if (!resp) {
		fprintf(stderr, "client-limits: out of memory\n");
		return 1;
	}

	resp->version = ZTE_NPU_CTL_VERSION;
	int rc = zc_npu_ctl_call(ZTE_NPU_CTL_IOC_GET_CLIENTS, resp, false);
	if (rc < 0) {
		fprintf(stderr, "client-limits: get failed: %s\n", strerror(-rc));
		free(resp);
		return 1;
	}

	uint32_t count = resp->count;
	if (count > ZTE_NPU_CTL_MAX_CLIENTS)
		count = ZTE_NPU_CTL_MAX_CLIENTS;

	struct zc_buf b;
	zc_buf_init(&b, 1024U);
	zc_buf_printf(&b,
		      "{\"ready\":true,\"version\":%u,\"experimental\":%s,"
		      "\"capacity\":%u,\"count\":%u,\"clients\":[",
		      (unsigned int)resp->version,
		      resp->experimental_enabled ? "true" : "false",
		      (unsigned int)resp->capacity,
		      (unsigned int)count);

	for (uint32_t i = 0; i < count; i++) {
		const struct zte_npu_client_entry *e = &resp->entries[i];

		if (i > 0U)
			zc_buf_puts(&b, ",");
		zc_buf_printf(&b,
			      "{\"mac\":\"%02X:%02X:%02X:%02X:%02X:%02X\","
			      "\"slot\":%u,\"programmed\":%s,\"error\":%d,"
			      "\"upload_bps\":%llu,\"download_bps\":%llu,"
			      "\"burst_bytes\":%u}",
			      e->mac[0], e->mac[1], e->mac[2],
			      e->mac[3], e->mac[4], e->mac[5],
			      (unsigned int)e->slot,
			      e->programmed ? "true" : "false",
			      (int)e->error,
			      (unsigned long long)e->upload_bps,
			      (unsigned long long)e->download_bps,
			      (unsigned int)e->burst_bytes);
	}

	zc_buf_puts(&b, "]}\n");

	if (b.oom || !b.data) {
		fprintf(stderr, "client-limits: out of memory\n");
		zc_buf_free(&b);
		free(resp);
		return 1;
	}

	fputs(b.data, stdout);
	zc_buf_free(&b);
	free(resp);
	return 0;
}

static int apply_client_limit(const uint8_t mac[6], uint64_t up_bps,
			      uint64_t dn_bps, uint32_t burst_bytes)
{
	struct zte_npu_client_req req;
	bool is_clear = (up_bps == 0ULL && dn_bps == 0ULL);
	int fd;

	memset(&req, 0, sizeof(req));
	memcpy(req.mac, mac, 6U);
	req.burst_bytes = burst_bytes;
	req.upload_bps = up_bps;
	req.download_bps = dn_bps;

	fd = zc_npu_ctl_open(true);
	if (fd < 0) {
		fprintf(stderr, "client-limits: open failed: %s\n", strerror(-fd));
		return 1;
	}

	int rc = zc_npu_ctl_ioctl(fd, ZTE_NPU_CTL_IOC_SET_CLIENT, &req);
	if (rc == -EOPNOTSUPP && !is_clear) {
		/*
		 * Kernels default experimental_mac_limits=false at module load;
		 * enable only ZTE_NPU_QOS_F_MAC_LIMIT_ENABLED via ioctl (zero
		 * side effect on SQM/police) and retry once.
		 */
		struct zte_npu_qos_op_req fl;
		memset(&fl, 0, sizeof(fl));
		fl.version = ZTE_NPU_CTL_VERSION;
		fl.op = ZTE_NPU_QOS_OP_SET_FLAGS;
		fl.flags_mask = ZTE_NPU_QOS_F_MAC_LIMIT_ENABLED;
		fl.flags_val = ZTE_NPU_QOS_F_MAC_LIMIT_ENABLED;

		if (zc_npu_ctl_ioctl(fd, ZTE_NPU_CTL_IOC_QOS_OP, &fl) == 0)
			rc = zc_npu_ctl_ioctl(fd, ZTE_NPU_CTL_IOC_SET_CLIENT, &req);
	}
	zc_npu_ctl_close(fd);

	if (rc < 0 && !(is_clear && rc == -ENOENT)) {
		fprintf(stderr, "client-limits: set failed: %s\n", strerror(-rc));
		return 1;
	}

	printf("{\"ok\":true,\"mac\":\"%02X:%02X:%02X:%02X:%02X:%02X\","
	       "\"upload_bps\":%llu,\"download_bps\":%llu,\"burst_bytes\":%u}\n",
	       mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
	       (unsigned long long)up_bps,
	       (unsigned long long)dn_bps,
	       (unsigned int)burst_bytes);
	return 0;
}

int zte_client_limits_main(int argc, char **argv)
{
	const char *cmd = (argc >= 2) ? argv[1] : "list";

	if (!strcmp(cmd, "-h") || !strcmp(cmd, "--help")) {
		client_limits_usage(stdout);
		return 0;
	}

	if (!strcmp(cmd, "list")) {
		if (argc > 2) {
			client_limits_usage(stderr);
			return 2;
		}
		return cmd_list();
	}

	if (!strcmp(cmd, "clear")) {
		uint8_t mac[6];

		if (argc != 3 || !parse_unicast_mac(argv[2], mac)) {
			client_limits_usage(stderr);
			return 2;
		}
		return apply_client_limit(mac, 0ULL, 0ULL, 0U);
	}

	if (!strcmp(cmd, "set")) {
		uint8_t mac[6];
		uint64_t up_bps = 0, dn_bps = 0;
		uint32_t burst_bytes = 0;

		if ((argc != 5 && argc != 6) ||
		    !parse_unicast_mac(argv[2], mac) ||
		    !parse_u64_strict(argv[3], &up_bps) ||
		    !parse_u64_strict(argv[4], &dn_bps) ||
		    (argc == 6 && !parse_u32_strict(argv[5], &burst_bytes))) {
			client_limits_usage(stderr);
			return 2;
		}
		return apply_client_limit(mac, up_bps, dn_bps, burst_bytes);
	}

	client_limits_usage(stderr);
	return 2;
}
