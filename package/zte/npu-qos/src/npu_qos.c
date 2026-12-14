// SPDX-License-Identifier: GPL-2.0-only
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "zte_core.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void npu_qos_usage(FILE *out)
{
	fprintf(out,
		"Usage:\n"
		"  npu-qos status\n"
		"  npu-qos flags [nat66=0|1] [4in6_pppoe=0|1]\n"
		"  npu-qos set IFACE RATE_KBPS [CAP_RAW [port|QUEUE]]\n"
		"  npu-qos clear IFACE [port|QUEUE]\n"
		"  npu-qos schedule IFACE STRICT_QUEUE|none W0 W1 W2 W3 W4 W5 W6 W7\n"
		"  npu-qos clear-scheduler IFACE\n");
}

static bool parse_bool_strict(const char *s, bool *out)
{
	if (!s || !*s)
		return false;
	if (!strcmp(s, "1") || !strcmp(s, "true") || !strcmp(s, "on") ||
	    !strcmp(s, "Y") || !strcmp(s, "y")) {
		*out = true;
		return true;
	}
	if (!strcmp(s, "0") || !strcmp(s, "false") || !strcmp(s, "off") ||
	    !strcmp(s, "N") || !strcmp(s, "n")) {
		*out = false;
		return true;
	}
	return false;
}

static bool parse_u32_strict(const char *s, uint32_t *out)
{
	char *end = NULL;
	unsigned long long v;

	if (!s || !*s || !isdigit((unsigned char)s[0]))
		return false;
	errno = 0;
	v = strtoull(s, &end, 10);
	if (errno != 0 || !end || *end != '\0' || v > 0xffffffffULL)
		return false;
	*out = (uint32_t)v;
	return true;
}

static bool parse_queue_or_port(const char *s, uint8_t *q_out)
{
	uint32_t q;

	if (!s || !*s || strcmp(s, "port") == 0) {
		*q_out = 8U;
		return true;
	}
	if (!parse_u32_strict(s, &q) || q > 7U)
		return false;
	*q_out = (uint8_t)q;
	return true;
}

static bool valid_ifname(const char *s)
{
	size_t n;

	if (!s || !*s)
		return false;
	n = strlen(s);
	if (n >= 16U)
		return false;
	for (size_t i = 0; i < n; i++) {
		unsigned char c = (unsigned char)s[i];
		if (!(isalnum(c) || c == '-' || c == '_' || c == '.'))
			return false;
	}
	return true;
}

static int cmd_status(void)
{
	struct zte_npu_qos_status *st = calloc(1, sizeof(*st));
	int rc;

	if (!st)
		return 1;
	st->version = ZTE_NPU_CTL_VERSION;
	rc = zc_npu_ctl_call(ZTE_NPU_CTL_IOC_GET_QOS_STATUS, st, false);
	if (rc < 0) {
		fprintf(stderr, "npu-qos: status query failed: %s\n", strerror(-rc));
		free(st);
		return 1;
	}

	printf("version=%u enabled=%u queue_split=%u seddr_mb=%u plcr_buckets=%u "
	       "rate_unit=kbps cap_unit=raw full_sqm=%u nat66=%u 4in6_pppoe=%u\n",
	       (unsigned int)st->version,
	       (st->flags & ZTE_NPU_QOS_F_SQM_ENABLED) ? 1U : 0U,
	       (st->flags & ZTE_NPU_QOS_F_QUEUE_SPLIT) ? 1U : 0U,
	       (unsigned int)st->seddr_mb,
	       (unsigned int)st->plcr_buckets,
	       st->plcr_buckets > 32U ? 1U : 0U,
	       (st->flags & ZTE_NPU_QOS_F_NAT66_ENABLED) ? 1U : 0U,
	       (st->flags & ZTE_NPU_QOS_F_4IN6_PPPOE_ENABLED) ? 1U : 0U);

	for (uint32_t i = 0; i < st->shaper_count && i < ZTE_NPU_QOS_MAX_SHAPERS; i++) {
		const struct zte_npu_qos_shaper_entry *sh = &st->shapers[i];
		char qbuf[8];

		if (sh->queue >= 8U)
			snprintf(qbuf, sizeof(qbuf), "port");
		else
			snprintf(qbuf, sizeof(qbuf), "%u", (unsigned int)sh->queue);

		printf("shaper iface=%s port=%u queue=%s rate_kbps=%u "
		       "nominal_kbps=%u fill_time=%u fill=%u cap_raw=%u "
		       "bdp_red=%u applied=%u uncertain=%u owner=0x%llx clock_hz=%llu\n",
		       sh->ifname, (unsigned int)sh->port, qbuf,
		       (unsigned int)sh->rate_kbps, (unsigned int)sh->nominal_kbps,
		       (unsigned int)sh->fill_time, (unsigned int)sh->fill,
		       (unsigned int)sh->cap_raw, (unsigned int)sh->bdp_red,
		       (unsigned int)sh->applied, (unsigned int)sh->uncertain,
		       (unsigned long long)sh->owner,
		       (unsigned long long)sh->clock_hz);
	}

	for (uint32_t i = 0; i < st->sched_count && i < ZTE_NPU_QOS_MAX_SCHEDS; i++) {
		const struct zte_npu_qos_sched_entry *sc = &st->scheds[i];
		char sbuf[8];

		if (sc->strict_queue >= 8U)
			snprintf(sbuf, sizeof(sbuf), "none");
		else
			snprintf(sbuf, sizeof(sbuf), "%u", (unsigned int)sc->strict_queue);

		printf("scheduler iface=%s port=%u strict_queue=%s "
		       "w0=%u w1=%u w2=%u w3=%u w4=%u w5=%u w6=%u w7=%u "
		       "applied=%u uncertain=%u owner=0x%llx\n",
		       sc->ifname, (unsigned int)sc->port, sbuf,
		       (unsigned int)sc->weights[0], (unsigned int)sc->weights[1],
		       (unsigned int)sc->weights[2], (unsigned int)sc->weights[3],
		       (unsigned int)sc->weights[4], (unsigned int)sc->weights[5],
		       (unsigned int)sc->weights[6], (unsigned int)sc->weights[7],
		       (unsigned int)sc->applied, (unsigned int)sc->uncertain,
		       (unsigned long long)sc->owner);
	}

	free(st);
	return 0;
}

static int cmd_flags(int argc, char **argv)
{
	struct zte_npu_qos_status *st;
	uint32_t mask = 0U, val = 0U;
	int rc;

	for (int i = 2; i < argc; i++) {
		const char *eq = strchr(argv[i], '=');
		uint32_t bit = 0U;
		size_t klen;
		bool en = false;

		if (!eq || eq == argv[i] || eq[1] == '\0') {
			fprintf(stderr,
				"npu-qos: invalid flag '%s' (expected nat66=0|1 or 4in6_pppoe=0|1)\n",
				argv[i]);
			return 2;
		}
		klen = (size_t)(eq - argv[i]);
		if (klen == 5U && !strncmp(argv[i], "nat66", 5U)) {
			bit = ZTE_NPU_QOS_F_NAT66_ENABLED;
		} else if (klen == 10U &&
			   (!strncmp(argv[i], "4in6_pppoe", 10U) ||
			    !strncmp(argv[i], "4in6-pppoe", 10U))) {
			bit = ZTE_NPU_QOS_F_4IN6_PPPOE_ENABLED;
		} else {
			fprintf(stderr,
				"npu-qos: unsupported flag '%.*s' (allowed: nat66, 4in6_pppoe)\n",
				(int)klen, argv[i]);
			return 2;
		}
		if (!parse_bool_strict(eq + 1, &en)) {
			fprintf(stderr,
				"npu-qos: invalid value '%s' for '%.*s' (expected 0|1)\n",
				eq + 1, (int)klen, argv[i]);
			return 2;
		}
		mask |= bit;
		if (en)
			val |= bit;
		else
			val &= ~bit;
	}

	if (mask != 0U) {
		struct zte_npu_qos_op_req req;

		memset(&req, 0, sizeof(req));
		req.version = ZTE_NPU_CTL_VERSION;
		req.op = ZTE_NPU_QOS_OP_SET_FLAGS;
		req.flags_mask = mask;
		req.flags_val = val;
		rc = zc_npu_ctl_call(ZTE_NPU_CTL_IOC_QOS_OP, &req, true);
		if (rc < 0) {
			fprintf(stderr, "npu-qos: flags update failed: %s\n",
				strerror(-rc));
			return 1;
		}
	}

	st = calloc(1, sizeof(*st));
	if (!st)
		return 1;
	st->version = ZTE_NPU_CTL_VERSION;
	rc = zc_npu_ctl_call(ZTE_NPU_CTL_IOC_GET_QOS_STATUS, st, false);
	if (rc < 0) {
		fprintf(stderr, "npu-qos: flags query failed: %s\n",
			strerror(-rc));
		free(st);
		return 1;
	}

	if (mask != 0U && (st->flags & mask) != (val & mask)) {
		fprintf(stderr,
			"npu-qos: kernel did not apply requested flags (mask=0x%x want=0x%x got=0x%x)\n",
			(unsigned int)mask, (unsigned int)(val & mask),
			(unsigned int)(st->flags & mask));
		free(st);
		return 1;
	}

	printf("sqm=%u queue_split=%u police=%u mac_limits=%u nat66=%u 4in6_pppoe=%u\n",
	       (st->flags & ZTE_NPU_QOS_F_SQM_ENABLED) ? 1U : 0U,
	       (st->flags & ZTE_NPU_QOS_F_QUEUE_SPLIT) ? 1U : 0U,
	       (st->flags & ZTE_NPU_QOS_F_POLICE_ENABLED) ? 1U : 0U,
	       (st->flags & ZTE_NPU_QOS_F_MAC_LIMIT_ENABLED) ? 1U : 0U,
	       (st->flags & ZTE_NPU_QOS_F_NAT66_ENABLED) ? 1U : 0U,
	       (st->flags & ZTE_NPU_QOS_F_4IN6_PPPOE_ENABLED) ? 1U : 0U);
	free(st);
	return 0;
}

int npu_qos_main(int argc, char **argv)
{
	const char *cmd = (argc >= 2) ? argv[1] : "status";
	struct zte_npu_qos_op_req req;
	int rc;

	if (!strcmp(cmd, "-h") || !strcmp(cmd, "--help")) {
		npu_qos_usage(stdout);
		return 0;
	}

	if (!strcmp(cmd, "status")) {
		if (argc > 2) {
			npu_qos_usage(stderr);
			return 2;
		}
		return cmd_status();
	}

	if (!strcmp(cmd, "flags"))
		return cmd_flags(argc, argv);

	memset(&req, 0, sizeof(req));
	req.version = ZTE_NPU_CTL_VERSION;

	if (!strcmp(cmd, "set")) {
		uint32_t rate = 0, cap = 0;
		uint8_t queue = 8U;

		if (argc < 4 || argc > 6 || !valid_ifname(argv[2])) {
			npu_qos_usage(stderr);
			return 2;
		}
		if (!parse_u32_strict(argv[3], &rate) || rate == 0U || rate > 10000000U) {
			fprintf(stderr, "npu-qos: invalid RATE_KBPS '%s' (1..10000000)\n",
				argv[3]);
			return 2;
		}
		if (argc >= 5 && (!parse_u32_strict(argv[4], &cap) || cap > 0x3fffffU)) {
			fprintf(stderr, "npu-qos: invalid CAP_RAW '%s' (0..4194303)\n",
				argv[4]);
			return 2;
		}
		if (argc >= 6 && !parse_queue_or_port(argv[5], &queue)) {
			fprintf(stderr, "npu-qos: invalid target '%s' (port or 0..7)\n",
				argv[5]);
			return 2;
		}

		req.op = ZTE_NPU_QOS_OP_SET_SHAPER;
		snprintf(req.ifname, sizeof(req.ifname), "%s", argv[2]);
		req.queue = queue;
		req.rate_kbps = rate;
		req.cap_raw = cap;
	} else if (!strcmp(cmd, "clear")) {
		uint8_t queue = 8U;

		if (argc < 3 || argc > 4 || !valid_ifname(argv[2])) {
			npu_qos_usage(stderr);
			return 2;
		}
		if (argc == 4 && !parse_queue_or_port(argv[3], &queue)) {
			fprintf(stderr, "npu-qos: invalid target '%s' (port or 0..7)\n",
				argv[3]);
			return 2;
		}

		req.op = ZTE_NPU_QOS_OP_CLEAR_SHAPER;
		snprintf(req.ifname, sizeof(req.ifname), "%s", argv[2]);
		req.queue = queue;
	} else if (!strcmp(cmd, "schedule")) {
		uint8_t sq = 8U;

		if (argc != 12 || !valid_ifname(argv[2])) {
			npu_qos_usage(stderr);
			return 2;
		}
		if (strcmp(argv[3], "none") == 0) {
			sq = 8U;
		} else {
			uint32_t v;
			if (!parse_u32_strict(argv[3], &v) || v > 7U) {
				fprintf(stderr, "npu-qos: invalid STRICT_QUEUE '%s'\n",
					argv[3]);
				return 2;
			}
			sq = (uint8_t)v;
		}
		for (int i = 0; i < 8; i++) {
			uint32_t w = 0;
			if (!parse_u32_strict(argv[4 + i], &w) || w < 1U || w > 262143U) {
				fprintf(stderr, "npu-qos: invalid weight '%s' (1..262143)\n",
					argv[4 + i]);
				return 2;
			}
			req.weights[i] = w;
		}

		req.op = ZTE_NPU_QOS_OP_SET_SCHED;
		snprintf(req.ifname, sizeof(req.ifname), "%s", argv[2]);
		req.strict_queue = sq;
	} else if (!strcmp(cmd, "clear-scheduler")) {
		if (argc != 3 || !valid_ifname(argv[2])) {
			npu_qos_usage(stderr);
			return 2;
		}
		req.op = ZTE_NPU_QOS_OP_CLEAR_SCHED;
		snprintf(req.ifname, sizeof(req.ifname), "%s", argv[2]);
	} else {
		npu_qos_usage(stderr);
		return 2;
	}

	rc = zc_npu_ctl_call(ZTE_NPU_CTL_IOC_QOS_OP, &req, true);
	if (rc < 0) {
		fprintf(stderr, "npu-qos: %s failed: %s\n", cmd, strerror(-rc));
		return 1;
	}
	return 0;
}

#ifndef ZTE_CORE_UNIT_TEST
int main(int argc, char **argv)
{
	return npu_qos_main(argc, argv);
}
#endif
