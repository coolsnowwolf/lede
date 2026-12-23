// SPDX-License-Identifier: GPL-2.0-only
/*
 * Zero-fork, direction-aware C11 NPU hardware Autorate + Time-Window MAC Guard
 * daemon for ZTE ZX279133 / ZX279132 (SR1010, SR1010 Max, SG350H, F7005MV3, G7615).
 */

#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/icmp6.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#ifdef __linux__
#include <sys/timex.h>
#endif
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define NPU_CTL_DEV_PATH		"/dev/zx279133-ctl"
#define AUTORATE_ARGS_PATH		"/var/run/sqm-npu-autorate.args"
#define STATE_OUT_PATH			"/var/run/sqm-npu-autorate.state"
#define STATE_TMP_PATH			"/var/run/sqm-npu-autorate.state.tmp"
#define GUARD_FLAG_PATH			"/var/run/sqm-npu-mac-guard.enable"
#define HIST_FLAG_PATH			"/var/run/sqm-npu-hist.flag"
/* NTP hotplug trust marker (keep in sync with sqm_ctl_internal.h) */
#define SQM_HIST_NTP_MARKER		"/var/run/sqm-npu-time-synced"

#define MAX_PORTS			8
#define MAX_REFLECTORS			8

#ifndef ZTE_NPU_CTL_IOC_MAGIC
#define ZTE_NPU_CTL_VERSION		2U
#define ZTE_NPU_CTL_IOC_MAGIC		'N'
#define ZTE_NPU_QOS_OP_SET_SHAPER	1U
#define ZTE_NPU_QOS_OP_WAN_DL_PIPE_SET	6U
#define ZTE_NPU_QOS_QUEUE_WAN_DL_PIPE	9U
#define ZTE_NPU_QOS_PIPE_F_ECN_MARK	(1U << 0)

struct zte_npu_qos_op_req {
	uint32_t version;
	uint32_t op;
	char     ifname[16];
	uint8_t  queue;
	uint8_t  strict_queue;
	uint8_t  strict_mask;
	uint8_t  pipe_flags;
	uint32_t rate_kbps;
	uint32_t cap_raw;
	uint32_t flags_mask;
	uint32_t flags_val;
	uint32_t cir_kbps;
	uint32_t weights[8];
};

_Static_assert(sizeof(struct zte_npu_qos_op_req) == 80,
	       "zte_npu_qos_op_req ABI size mismatch");

#define ZTE_NPU_CTL_IOC_QOS_OP		_IOW(ZTE_NPU_CTL_IOC_MAGIC, 0x05, struct zte_npu_qos_op_req)

struct zte_npu_sqm_cmd_req {
	uint32_t version;
	uint32_t flags;
	uint32_t len;
	uint32_t reserved;
	uint64_t buf_ptr;
};

#define ZTE_NPU_CTL_IOC_SQM_CMD		_IOW(ZTE_NPU_CTL_IOC_MAGIC, 0x08, struct zte_npu_sqm_cmd_req)
#endif

#ifdef ZTE_CORE_MULTICALL
extern int sqm_npu_ctl_main(int argc, char **argv);
extern int sqm_hist_lock_acquire(void);
extern void sqm_hist_lock_release(int tok);
extern const char *zc_rel_path(const char *abs_path, char *buf, size_t buf_sz);
#endif

#ifndef ZTE_NPU_CTL_IOC_GET_QOS_TELEMETRY
#define ZTE_NPU_QOS_TELEM_F_HW_READY	(1U << 0)
#define ZTE_NPU_QOS_TELEM_F_RED_VALID	(1U << 1)

struct zte_npu_qos_telemetry {
	uint32_t version;
	uint32_t flags;
	uint64_t mono_ns;
	uint64_t ul_tx_bytes;
	uint64_t dl_tx_bytes;
	uint32_t usch_red_qlen_max;
	uint32_t ssch_red_qlen_max;
	uint32_t usch_red_qlen_sum;
	uint32_t ssch_red_qlen_sum;
	uint32_t plcr_active_buckets;
	uint32_t plcr_max_buckets;
	uint64_t rx_sqm_port_hints;
	uint16_t usch_q_blocks[8];
	uint16_t ssch_q_blocks[8];
};

#define ZTE_NPU_CTL_IOC_GET_QOS_TELEMETRY \
	_IOR(ZTE_NPU_CTL_IOC_MAGIC, 0x0d, struct zte_npu_qos_telemetry)
#endif

_Static_assert(sizeof(struct zte_npu_qos_telemetry) == 96,
	       "zte_npu_qos_telemetry ABI size mismatch");

struct icmp_echo_pkt {
	uint8_t type;
	uint8_t code;
	uint16_t csum;
	uint16_t id;
	uint16_t seq;
	uint64_t sent_ns;
};

struct port_set {
	char names[MAX_PORTS][32];
	int tx_fds[MAX_PORTS];
	int count;
};

static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
	(void)sig;
	g_stop = 1;
}

static uint64_t monotonic_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return 0;
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void sleep_ms_interruptible(uint32_t ms)
{
	struct timespec req;

	if (g_stop)
		return;
	req.tv_sec = ms / 1000U;
	req.tv_nsec = (long)(ms % 1000U) * 1000000L;
	nanosleep(&req, NULL);
}

static int current_minute_stamp(void)
{
	time_t now = time(NULL);
	struct tm lt;

	if (localtime_r(&now, &lt) == NULL)
		return -1;
	return lt.tm_wday * 1440 + lt.tm_hour * 60 + lt.tm_min;
}

static void maybe_sync_mac_policies(int *last_min_stamp)
{
	if (access(GUARD_FLAG_PATH, F_OK) != 0)
		return;

	int cur_stamp = current_minute_stamp();
	if (cur_stamp < 0 || cur_stamp == *last_min_stamp)
		return;
	*last_min_stamp = cur_stamp;

#ifdef ZTE_CORE_MULTICALL
	char *av[] = { "sqm-npu-ctl", "sync-mac-policy", NULL };
	(void)sqm_npu_ctl_main(2, av);
#else
	pid_t pid = fork();
	if (pid == 0) {
		char *av[] = { "/usr/sbin/sqm-npu-ctl", "sync-mac-policy", NULL };
		execv(av[0], av);
		_exit(127);
	} else if (pid > 0) {
		int st = 0;
		(void)waitpid(pid, &st, 0);
	}
#endif
}

struct hist_flush_state {
	uint64_t last_flush_ns;
	uint64_t last_check_ns;
	int      last_ymd;
	bool     pre_midnight_done;
};

static void invoke_hist_flush(bool force, bool if_active)
{
	char *av[6];
	int ac = 0;

#ifdef ZTE_CORE_MULTICALL
	av[ac++] = "sqm-npu-ctl";
#else
	av[ac++] = "/usr/sbin/sqm-npu-ctl";
#endif
	av[ac++] = "hist-flush";
	if (force)
		av[ac++] = "--force";
	if (if_active)
		av[ac++] = "--if-active";
	av[ac++] = "--quiet";
	av[ac] = NULL;

#ifdef ZTE_CORE_MULTICALL
	(void)sqm_npu_ctl_main(ac, av);
#else
	pid_t pid = fork();
	if (pid == 0) {
		execv(av[0], av);
		_exit(127);
	} else if (pid > 0) {
		int st = 0;
		(void)waitpid(pid, &st, 0);
	}
#endif
}

#ifdef __linux__
static bool hist_epoch_plausible(time_t now)
{
	/* 2024-01-01 .. 2100-01-01: same sanity window as sqm_hist.c */
	return now >= (time_t)1704067200LL && now < (time_t)4102444800LL;
}
#endif

static bool hist_clock_is_synced(void)
{
#ifdef __linux__
	struct timex tx;
	time_t now = time(NULL);

	memset(&tx, 0, sizeof(tx));
	if (adjtimex(&tx) == 0 && (tx.status & STA_UNSYNC) == 0)
		return true;
	/*
	 * RTC-less boards booted via sysfixtime keep STA_UNSYNC set after
	 * sysntpd steps the clock, so the periodic history flush would never
	 * run.  Trust the NTP hotplug marker written by
	 * /etc/hotplug.d/ntp/30-sqm-npu-time-synced instead.
	 */
	return hist_epoch_plausible(now) &&
	       access(SQM_HIST_NTP_MARKER, F_OK) == 0;
#else
	return true;
#endif
}

static void maybe_flush_mac_history(struct hist_flush_state *hs, bool force)
{
	uint64_t now_ns = monotonic_ns();

	if (force) {
		/*
		 * Delegate the HIST_FLAG_PATH check + flush atomically to
		 * `sqm-npu-ctl hist-flush --force --if-active` so both multicall
		 * and standalone builds acquire locks in canonical order
		 * (ctl.lock -> hist.lock) without AB-BA deadlock or premature unlock.
		 */
		invoke_hist_flush(true, true);
		hs->last_flush_ns = now_ns;
		return;
	}

#ifdef ZTE_CORE_MULTICALL
	char flag_rel[384];
	const char *flag_path = zc_rel_path(HIST_FLAG_PATH, flag_rel, sizeof(flag_rel));
#else
	const char *flag_path = HIST_FLAG_PATH;
#endif

	if (!hist_clock_is_synced())
		return;

	time_t now = time(NULL);
	struct tm lt;
	int year;
	if (localtime_r(&now, &lt) == NULL)
		return;
	year = lt.tm_year + 1900;
	if (year < 2024 || year > 2099)
		return;

	bool near_midnight = (lt.tm_hour == 23 && lt.tm_min == 59) ||
			     (lt.tm_hour == 0 && lt.tm_min == 0);
	uint64_t check_iv_ns = near_midnight ? 1000000000ULL : 30000000000ULL;
	if (hs->last_check_ns != 0 && (now_ns - hs->last_check_ns) < check_iv_ns)
		return;
	hs->last_check_ns = now_ns;

	FILE *fp = fopen(flag_path, "r");
	if (!fp)
		return;
	unsigned int flush_min = 360U;
	(void)fscanf(fp, "%u", &flush_min);
	fclose(fp);

	int ymd = year * 10000 + (lt.tm_mon + 1) * 100 + lt.tm_mday;
	if (hs->last_flush_ns == 0) {
		hs->last_flush_ns = now_ns;
		hs->last_ymd = ymd;
		return;
	}

	bool do_flush = false;
	bool do_force = false;

	if (lt.tm_hour == 23 && lt.tm_min == 59 && lt.tm_sec >= 50 &&
	    !hs->pre_midnight_done) {
		hs->pre_midnight_done = true;
		do_flush = true;
		do_force = true;
	} else if (hs->last_ymd > 0 && ymd != hs->last_ymd) {
		hs->last_ymd = ymd;
		hs->pre_midnight_done = false;
		do_flush = true;
		do_force = true;
	} else if (flush_min > 0U &&
		   (now_ns - hs->last_flush_ns) >= (uint64_t)flush_min * 60000000000ULL) {
		do_flush = true;
		do_force = false;
	}

	if (do_flush) {
		invoke_hist_flush(do_force, true);
		hs->last_flush_ns = now_ns;
	}
}

static uint16_t icmp_checksum(const void *data, size_t len)
{
	const uint8_t *p = (const uint8_t *)data;
	uint32_t sum = 0;

	while (len > 1) {
		sum += ((uint32_t)p[0] << 8) | p[1];
		p += 2;
		len -= 2;
	}
	if (len == 1)
		sum += (uint32_t)p[0] << 8;
	while (sum >> 16)
		sum = (sum & 0xffffU) + (sum >> 16);
	return htons((uint16_t)~sum);
}

static void init_port_set(struct port_set *ps, const char *csv)
{
	char buf[256];
	char *save = NULL;
	char *tok;

	memset(ps, 0, sizeof(*ps));
	for (int i = 0; i < MAX_PORTS; i++)
		ps->tx_fds[i] = -1;

	if (!csv || !csv[0] || strcmp(csv, "none") == 0)
		return;

	snprintf(buf, sizeof(buf), "%s", csv);
	for (tok = strtok_r(buf, ", ", &save);
	     tok && ps->count < MAX_PORTS;
	     tok = strtok_r(NULL, ", ", &save)) {
		char sys_path[128], rel[384];
		int idx = ps->count;

		snprintf(ps->names[idx], sizeof(ps->names[idx]), "%s", tok);
		snprintf(sys_path, sizeof(sys_path),
			 "/sys/class/net/%s/statistics/tx_bytes", tok);
#ifdef ZTE_CORE_MULTICALL
		ps->tx_fds[idx] = open(zc_rel_path(sys_path, rel, sizeof(rel)),
				       O_RDONLY | O_CLOEXEC);
#else
		(void)rel;
		ps->tx_fds[idx] = open(sys_path, O_RDONLY | O_CLOEXEC);
#endif
		ps->count++;
	}
}

static void close_port_set(struct port_set *ps)
{
	for (int i = 0; i < MAX_PORTS; i++) {
		if (ps->tx_fds[i] >= 0) {
			close(ps->tx_fds[i]);
			ps->tx_fds[i] = -1;
		}
	}
}

static uint64_t read_port_set_tx_bytes(const struct port_set *ps)
{
	uint64_t sum = 0;

	for (int i = 0; i < ps->count; i++) {
		char buf[40];
		ssize_t n;

		if (ps->tx_fds[i] < 0)
			continue;
		n = pread(ps->tx_fds[i], buf, sizeof(buf) - 1, 0);
		if (n <= 0)
			continue;
		buf[n] = '\0';
		sum += strtoull(buf, NULL, 10);
	}
	return sum;
}

#ifdef ZTE_CORE_UNIT_TEST
typedef int (*autorate_mock_ioctl_fn)(int fd, unsigned long req, void *arg);
static autorate_mock_ioctl_fn g_autorate_mock_ioctl;
void zte_autorate_set_mock_ioctl(autorate_mock_ioctl_fn fn)
{
	g_autorate_mock_ioctl = fn;
}
#endif

static int autorate_ctl_ioctl(int ctl_fd, unsigned long req, void *arg)
{
#ifdef ZTE_CORE_UNIT_TEST
	if (g_autorate_mock_ioctl)
		return g_autorate_mock_ioctl(ctl_fd, req, arg);
#endif
	if (ctl_fd < 0)
		return -1;
	return ioctl(ctl_fd, req, arg);
}

static int write_npu_qos_rate(int ctl_fd, const struct port_set *ps,
			      uint32_t target_kbps, uint32_t current_kbps,
			      uint32_t base_kbps, uint32_t min_kbps,
			      uint32_t max_kbps, const uint32_t q_caps[8])
{
	uint32_t diff, thresh;
	bool force_edge;
	bool any_ok = false;

	if (ps->count <= 0 || target_kbps == 0 || ctl_fd < 0)
		return -1;

	force_edge = (target_kbps != current_kbps) &&
		     ((base_kbps > 0U && target_kbps == base_kbps) ||
		      (min_kbps > 0U && target_kbps == min_kbps) ||
		      (max_kbps > 0U && target_kbps == max_kbps));
	if (!force_edge) {
		diff = target_kbps > current_kbps ?
		       (target_kbps - current_kbps) : (current_kbps - target_kbps);
		thresh = (current_kbps * 3U) / 100U;
		if (thresh < 200U)
			thresh = 200U;
		if (diff < thresh)
			return 0;
	}

	for (int i = 0; i < ps->count; i++) {
		struct zte_npu_qos_op_req req;

		memset(&req, 0, sizeof(req));
		req.version = ZTE_NPU_CTL_VERSION;
		req.op = ZTE_NPU_QOS_OP_SET_SHAPER;
		snprintf(req.ifname, sizeof(req.ifname), "%.15s", ps->names[i]);
		req.queue = 8U;
		req.rate_kbps = target_kbps;
		req.cap_raw = 0U;
		if (autorate_ctl_ioctl(ctl_fd, ZTE_NPU_CTL_IOC_QOS_OP, &req) == 0) {
			any_ok = true;
			if (q_caps && base_kbps > 0U) {
				for (uint32_t q = 0; q < 8U; q++) {
					uint32_t pct = q_caps[q];
					uint32_t cap_kbps;

					if (pct == 0U)
						continue;
					if (pct > 100U)
						pct = 100U;
					if ((((uint64_t)base_kbps * (uint64_t)pct) / 100ULL) < 64ULL)
						continue;
					cap_kbps = (uint32_t)(((uint64_t)target_kbps * (uint64_t)pct) / 100ULL);
					if (cap_kbps < 64U)
						cap_kbps = 64U;
					req.op = ZTE_NPU_QOS_OP_SET_SHAPER;
					req.queue = (uint8_t)q;
					req.rate_kbps = cap_kbps;
					(void)autorate_ctl_ioctl(ctl_fd, ZTE_NPU_CTL_IOC_QOS_OP, &req);
				}
			}
		}
	}
	return any_ok ? 1 : -1;
}

static int write_npu_dl_pipe_rate(int ctl_fd, uint32_t target_kbps,
				  uint32_t current_kbps, uint32_t base_kbps,
				  uint32_t min_kbps, uint32_t max_kbps,
				  bool ecn_ce_mark, uint32_t ecn_cir_pct)
{
	uint32_t diff, thresh, cir_kbps;
	bool force_edge;
	struct zte_npu_qos_op_req req;

	if (target_kbps == 0U || ctl_fd < 0)
		return -1;

	force_edge = (target_kbps != current_kbps) &&
		     ((base_kbps > 0U && target_kbps == base_kbps) ||
		      (min_kbps > 0U && target_kbps == min_kbps) ||
		      (max_kbps > 0U && target_kbps == max_kbps));
	if (!force_edge) {
		diff = target_kbps > current_kbps ?
		       (target_kbps - current_kbps) : (current_kbps - target_kbps);
		thresh = (current_kbps * 3U) / 100U;
		if (thresh < 200U)
			thresh = 200U;
		if (diff < thresh)
			return 0;
	}

	cir_kbps = ecn_ce_mark ?
		   (uint32_t)(((uint64_t)target_kbps * (uint64_t)ecn_cir_pct) / 100ULL) :
		   target_kbps;
	if (cir_kbps < 64U)
		cir_kbps = target_kbps < 64U ? target_kbps : 64U;

	memset(&req, 0, sizeof(req));
	req.version = ZTE_NPU_CTL_VERSION;
	req.op = ZTE_NPU_QOS_OP_WAN_DL_PIPE_SET;
	req.queue = ZTE_NPU_QOS_QUEUE_WAN_DL_PIPE;
	req.rate_kbps = target_kbps;
	req.cir_kbps = cir_kbps;
	req.pipe_flags = ecn_ce_mark ? ZTE_NPU_QOS_PIPE_F_ECN_MARK : 0U;
	return autorate_ctl_ioctl(ctl_fd, ZTE_NPU_CTL_IOC_QOS_OP, &req) == 0 ? 1 : -1;
}

static bool
read_qos_telemetry(int ctl_fd, struct zte_npu_qos_telemetry *snap)
{
	memset(snap, 0, sizeof(*snap));
	if (autorate_ctl_ioctl(ctl_fd, ZTE_NPU_CTL_IOC_GET_QOS_TELEMETRY, snap) != 0)
		return false;
	return snap->version == ZTE_NPU_CTL_VERSION &&
	       (snap->flags & ZTE_NPU_QOS_TELEM_F_HW_READY) != 0U &&
	       snap->mono_ns != 0ULL;
}

static bool
autorate_sample_counters(int ctl_fd,
			 const struct port_set *wan_ports,
			 const struct port_set *lan_ports,
			 bool *have_telem,
			 uint64_t *prev_telem_ns,
			 uint64_t *prev_ul_b, uint64_t *prev_dl_b,
			 uint64_t *prev_ns, uint64_t now_ns,
			 uint64_t *dt_ns_out,
			 uint64_t *d_ul_out, uint64_t *d_dl_out,
			 uint32_t *ul_qlen_out, uint32_t *dl_qlen_out)
{
	struct zte_npu_qos_telemetry snap;
	uint64_t ul_b, dl_b, dt_ns;

	*ul_qlen_out = 0U;
	*dl_qlen_out = 0U;

	if (read_qos_telemetry(ctl_fd, &snap)) {
		if (!*have_telem) {
			*have_telem = true;
			*prev_telem_ns = snap.mono_ns;
			*prev_ul_b = snap.ul_tx_bytes;
			*prev_dl_b = snap.dl_tx_bytes;
			*prev_ns = now_ns;
			return false;
		}
		/*
		 * Kernel caches QoS telemetry for 100 ms; skip duplicate mono_ns
		 * snapshots so fast retry loops never mistake cached counters for
		 * zero traffic or mismatched dt_ns.
		 */
		if (snap.mono_ns <= *prev_telem_ns)
			return false;
		dt_ns = snap.mono_ns - *prev_telem_ns;
		*prev_telem_ns = snap.mono_ns;
		ul_b = snap.ul_tx_bytes;
		dl_b = snap.dl_tx_bytes;
		if (snap.flags & ZTE_NPU_QOS_TELEM_F_RED_VALID) {
			*ul_qlen_out = snap.usch_red_qlen_max;
			*dl_qlen_out = snap.ssch_red_qlen_max;
		}
	} else if (*have_telem) {
		/* Re-baseline cleanly onto sysfs without cross-source subtraction. */
		*have_telem = false;
		*prev_telem_ns = 0ULL;
		*prev_ul_b = read_port_set_tx_bytes(wan_ports);
		*prev_dl_b = read_port_set_tx_bytes(lan_ports);
		*prev_ns = now_ns;
		return false;
	} else {
		dt_ns = (now_ns > *prev_ns) ? (now_ns - *prev_ns) : 1000000000ULL;
		ul_b = read_port_set_tx_bytes(wan_ports);
		dl_b = read_port_set_tx_bytes(lan_ports);
	}

	*dt_ns_out = dt_ns ? dt_ns : 1000000000ULL;
	*d_ul_out = (ul_b >= *prev_ul_b) ? (ul_b - *prev_ul_b) : 0ULL;
	*d_dl_out = (dl_b >= *prev_dl_b) ? (dl_b - *prev_dl_b) : 0ULL;
	*prev_ul_b = ul_b;
	*prev_dl_b = dl_b;
	*prev_ns = now_ns;
	return true;
}

static void autorate_idle_recover_step(int ctl_fd,
				       const struct port_set *wan_ports,
				       const struct port_set *lan_ports,
				       uint32_t base_up, uint32_t base_down,
				       uint32_t min_up, uint32_t max_up,
				       uint32_t min_down, uint32_t max_down,
				       const uint32_t q_caps[8], bool dl_use_plcr,
				       bool ecn_ce_mark, uint32_t ecn_cir_pct,
				       uint32_t *cur_up, uint32_t *cur_down,
				       uint32_t *applied_up, uint32_t *applied_down)
{
	if (base_up > 0U && (*cur_up != base_up || *applied_up != base_up)) {
		uint32_t next_up = *cur_up;

		if (next_up < base_up) {
			next_up += (base_up - next_up + 3U) / 4U;
			if (next_up > base_up)
				next_up = base_up;
		} else {
			next_up = base_up;
		}
		int wr = write_npu_qos_rate(ctl_fd, wan_ports, next_up,
					    *applied_up, base_up, min_up,
					    max_up, q_caps);
		if (wr >= 0) {
			*cur_up = next_up;
			if (wr > 0)
				*applied_up = next_up;
		}
	}
	if (base_down > 0U && (*cur_down != base_down || *applied_down != base_down)) {
		uint32_t next_down = *cur_down;

		if (next_down < base_down) {
			next_down += (base_down - next_down + 3U) / 4U;
			if (next_down > base_down)
				next_down = base_down;
		} else {
			next_down = base_down;
		}
		int wr = dl_use_plcr ?
			 write_npu_dl_pipe_rate(ctl_fd, next_down, *applied_down,
						base_down, min_down, max_down,
						ecn_ce_mark, ecn_cir_pct) :
			 write_npu_qos_rate(ctl_fd, lan_ports, next_down,
					    *applied_down, base_down, min_down,
					    max_down, NULL);
		if (wr >= 0) {
			*cur_down = next_down;
			if (wr > 0)
				*applied_down = next_down;
		}
	}
}

#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC 0
#endif

struct reflector_addr {
	int family; /* AF_INET or AF_INET6 */
	union {
		struct in_addr v4;
		struct in6_addr v6;
	} u;
};

static int parse_reflector_list(const char *arg, struct reflector_addr *out,
				int max_cnt, bool *has_v4, bool *has_v6)
{
	char rbuf[256], *save = NULL, *tok;
	int cnt = 0;

	if (has_v4)
		*has_v4 = false;
	if (has_v6)
		*has_v6 = false;
	if (!arg || !*arg || !out || max_cnt <= 0)
		return 0;

	snprintf(rbuf, sizeof(rbuf), "%s", arg);
	for (tok = strtok_r(rbuf, " ,\t\r\n;", &save);
	     tok && cnt < max_cnt;
	     tok = strtok_r(NULL, " ,\t\r\n;", &save)) {
		struct reflector_addr ra;

		memset(&ra, 0, sizeof(ra));
		if (inet_pton(AF_INET, tok, &ra.u.v4) == 1) {
			ra.family = AF_INET;
			out[cnt++] = ra;
			if (has_v4)
				*has_v4 = true;
		} else if (inet_pton(AF_INET6, tok, &ra.u.v6) == 1) {
			ra.family = AF_INET6;
			out[cnt++] = ra;
			if (has_v6)
				*has_v6 = true;
		}
	}
	return cnt;
}

static int open_icmp_socket(int family, bool *is_raw)
{
	struct timeval tv = { .tv_sec = 0, .tv_usec = 800000 };
	int proto = (family == AF_INET6) ? IPPROTO_ICMPV6 : IPPROTO_ICMP;
	int fd;

	fd = socket(family, SOCK_DGRAM | SOCK_CLOEXEC, proto);
	if (fd >= 0) {
		*is_raw = false;
		if (SOCK_CLOEXEC == 0)
			(void)fcntl(fd, F_SETFD, FD_CLOEXEC);
		(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		return fd;
	}
	fd = socket(family, SOCK_RAW | SOCK_CLOEXEC, proto);
	if (fd >= 0) {
		*is_raw = true;
		if (SOCK_CLOEXEC == 0)
			(void)fcntl(fd, F_SETFD, FD_CLOEXEC);
		(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#ifdef ICMP6_FILTER
		if (family == AF_INET6) {
			struct icmp6_filter filt;

			ICMP6_FILTER_SETBLOCKALL(&filt);
			ICMP6_FILTER_SETPASS(ICMP6_ECHO_REPLY, &filt);
			(void)setsockopt(fd, IPPROTO_ICMPV6, ICMP6_FILTER,
					 &filt, sizeof(filt));
		}
#endif
		return fd;
	}
	return -1;
}

static uint32_t
probe_icmp_rtt_us(int fd4, bool raw4, int fd6, bool raw6,
		  const struct reflector_addr *dst,
		  uint16_t ident, uint16_t seq)
{
	bool is_v6;
	int fd;
	bool is_raw;
	struct sockaddr_storage addr;
	socklen_t addr_len;
	struct icmp_echo_pkt req;
	struct pollfd pfd;
	uint64_t t0, deadline;

	if (!dst)
		return 0;
	is_v6 = (dst->family == AF_INET6);
	fd = is_v6 ? fd6 : fd4;
	is_raw = is_v6 ? raw6 : raw4;
	if (fd < 0)
		return 0;

	memset(&addr, 0, sizeof(addr));
	if (is_v6) {
		struct sockaddr_in6 *a6 = (struct sockaddr_in6 *)&addr;

		a6->sin6_family = AF_INET6;
		a6->sin6_addr = dst->u.v6;
		addr_len = sizeof(*a6);
	} else {
		struct sockaddr_in *a4 = (struct sockaddr_in *)&addr;

		a4->sin_family = AF_INET;
		a4->sin_addr = dst->u.v4;
		addr_len = sizeof(*a4);
	}

	memset(&req, 0, sizeof(req));
	req.type = is_v6 ? 128U : 8U;
	req.code = 0;
	req.id = htons(ident);
	req.seq = htons(seq);
	t0 = monotonic_ns();
	req.sent_ns = t0;
	/* Kernel fills ICMPv6 checksum (with IPv6 pseudo-header) automatically */
	req.csum = is_v6 ? 0U : icmp_checksum(&req, sizeof(req));

	if (sendto(fd, &req, sizeof(req), 0,
		   (struct sockaddr *)&addr, addr_len) < 0)
		return 0;

	deadline = t0 + 750000000ULL;
	while (!g_stop) {
		uint8_t rbuf[160];
		struct sockaddr_storage from;
		socklen_t flen = sizeof(from);
		uint64_t now = monotonic_ns();
		int timeout_ms;
		ssize_t n;
		size_t off = 0;

		if (now >= deadline)
			break;
		timeout_ms = (int)((deadline - now) / 1000000ULL);
		if (timeout_ms < 1)
			timeout_ms = 1;

		pfd.fd = fd;
		pfd.events = POLLIN;
		pfd.revents = 0;
		if (poll(&pfd, 1, timeout_ms) <= 0)
			break;

		n = recvfrom(fd, rbuf, sizeof(rbuf), MSG_DONTWAIT,
			     (struct sockaddr *)&from, &flen);
		if (n <= 0)
			break;
		if (is_v6) {
			const struct sockaddr_in6 *f6 = (const struct sockaddr_in6 *)&from;

			if (from.ss_family != AF_INET6 ||
			    memcmp(&f6->sin6_addr, &dst->u.v6, sizeof(dst->u.v6)) != 0)
				continue;
			/* IPPROTO_ICMPV6 raw/dgram recvfrom never includes IPv6 header */
			off = 0;
		} else {
			const struct sockaddr_in *f4 = (const struct sockaddr_in *)&from;

			if (from.ss_family != AF_INET ||
			    f4->sin_addr.s_addr != dst->u.v4.s_addr)
				continue;
			if (is_raw) {
				if (n < 28)
					continue;
				off = (size_t)(rbuf[0] & 0x0fU) * 4U;
			}
		}
		if ((size_t)n < off + 8U)
			continue;
		if (rbuf[off] != (is_v6 ? 129U : 0U))
			continue;
		if (!is_raw) {
			uint16_t rseq;

			memcpy(&rseq, rbuf + off + 6, sizeof(rseq));
			if (ntohs(rseq) != seq)
				continue;
		} else {
			uint16_t rid, rseq;

			memcpy(&rid, rbuf + off + 4, sizeof(rid));
			memcpy(&rseq, rbuf + off + 6, sizeof(rseq));
			if (ntohs(rid) != ident || ntohs(rseq) != seq)
				continue;
		}

		now = monotonic_ns();
		if (now > t0) {
			uint64_t rtt_us = (now - t0) / 1000ULL;

			return rtt_us > 0 ? (uint32_t)rtt_us : 1U;
		}
		return 1U;
	}
	return 0;
}

static void write_state_file(const char *zone, uint32_t load_pct,
			     uint32_t ul_load_pct, uint32_t dl_load_pct,
			     uint32_t ach_kbps, uint32_t ul_kbps, uint32_t dl_kbps,
			     uint32_t rtt_us, uint32_t base_us, uint32_t delta_us,
			     uint32_t ul_qlen, uint32_t dl_qlen, bool seddr_ok)
{
	char line[320];
	int fd, len;

	fd = open(STATE_TMP_PATH, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0)
		return;
	len = snprintf(line, sizeof(line),
		       "running=1 state=%s load_pct=%u ach_kbps=%u ul_kbps=%u dl_kbps=%u "
		       "rtt_ms=%.1f base_ms=%.1f delta_ms=%.1f "
		       "ul_load_pct=%u dl_load_pct=%u ul_qlen=%u dl_qlen=%u seddr=%d pid=%d\n",
		       zone, load_pct, ach_kbps, ul_kbps, dl_kbps,
		       (double)rtt_us / 1000.0,
		       (double)base_us / 1000.0,
		       (double)delta_us / 1000.0,
		       ul_load_pct, dl_load_pct, ul_qlen, dl_qlen,
		       seddr_ok ? 1 : 0, (int)getpid());
	if (len > 0) {
		ssize_t wr = write(fd, line, (size_t)len);
		(void)wr;
	}
	close(fd);
	(void)rename(STATE_TMP_PATH, STATE_OUT_PATH);
}

#ifdef ZTE_CORE_UNIT_TEST
bool zte_autorate_test_sample(int ctl_fd,
			      bool *have_telem,
			      uint64_t *prev_telem_ns,
			      uint64_t *prev_ul_b, uint64_t *prev_dl_b,
			      uint64_t *prev_ns, uint64_t now_ns,
			      uint64_t *dt_ns_out,
			      uint64_t *d_ul_out, uint64_t *d_dl_out,
			      uint32_t *ul_qlen_out, uint32_t *dl_qlen_out)
{
	struct port_set empty_ps;

	init_port_set(&empty_ps, "none");
	return autorate_sample_counters(ctl_fd, &empty_ps, &empty_ps,
					have_telem, prev_telem_ns,
					prev_ul_b, prev_dl_b,
					prev_ns, now_ns, dt_ns_out,
					d_ul_out, d_dl_out,
					ul_qlen_out, dl_qlen_out);
}

void zte_autorate_test_idle_step(int ctl_fd, const char *wan_if, const char *lan_if,
				 uint32_t base_up, uint32_t base_down,
				 uint32_t min_up, uint32_t max_up,
				 uint32_t min_down, uint32_t max_down,
				 uint32_t q0_pct,
				 uint32_t *cur_up, uint32_t *cur_down,
				 uint32_t *applied_up, uint32_t *applied_down)
{
	struct port_set wp, lp;
	uint32_t q_caps[8] = { q0_pct };

	init_port_set(&wp, wan_if);
	init_port_set(&lp, lan_if);
	autorate_idle_recover_step(ctl_fd, &wp, &lp, base_up, base_down,
				   min_up, max_up, min_down, max_down,
				   q_caps, false, false, 85U,
				   cur_up, cur_down,
				   applied_up, applied_down);
	close_port_set(&wp);
	close_port_set(&lp);
}
#endif

static void sync_plcr_caps(int ctl_fd, uint32_t ds_mode,
			   uint32_t ds_bt_pct, uint32_t ds_bulk_pct,
			   uint32_t applied_down,
			   uint32_t *last_plcr_down,
			   uint64_t *last_plcr_ns,
			   uint64_t now_ns)
{
	if (ctl_fd < 0 || applied_down == 0U ||
	    (ds_mode != 1U && ds_mode != 3U))
		return;
	if (*last_plcr_down > 0U) {
		uint32_t diff = (applied_down > *last_plcr_down) ?
				(applied_down - *last_plcr_down) :
				(*last_plcr_down - applied_down);
		if ((uint64_t)diff * 100ULL < (uint64_t)(*last_plcr_down) * 15ULL)
			return;
		if (*last_plcr_ns > 0ULL &&
		    now_ns >= *last_plcr_ns &&
		    (now_ns - *last_plcr_ns) < 15000000000ULL)
			return;
	}

	uint32_t bt_kbps = (uint32_t)(((uint64_t)applied_down * ds_bt_pct) / 100ULL);
	uint32_t bulk_kbps = (uint32_t)(((uint64_t)applied_down * ds_bulk_pct) / 100ULL);
	if (bt_kbps < 64U)
		bt_kbps = 64U;
	if (bulk_kbps < 64U)
		bulk_kbps = 64U;

	char cmd[128];
	int n = snprintf(cmd, sizeof(cmd),
			 "config ds_bt_rate_kbps=%u ds_bulk_rate_kbps=%u\n",
			 bt_kbps, bulk_kbps);
	if (n <= 0 || (size_t)n >= sizeof(cmd))
		return;

	struct zte_npu_sqm_cmd_req req;
	memset(&req, 0, sizeof(req));
	req.version = ZTE_NPU_CTL_VERSION;
	req.len = (uint32_t)n;
	req.buf_ptr = (uint64_t)(uintptr_t)cmd;
	if (ioctl(ctl_fd, ZTE_NPU_CTL_IOC_SQM_CMD, &req) == 0) {
		*last_plcr_down = applied_down;
		*last_plcr_ns = now_ns;
	}
}

#ifdef ZTE_CORE_MULTICALL
int sqm_npu_autorate_main(int argc, char **argv)
#else
int main(int argc, char **argv)
#endif
{
	struct sigaction sa;
	int last_min_stamp = -1;
	struct hist_flush_state hs;

	memset(&hs, 0, sizeof(hs));
	g_stop = 0;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);

	if (argc >= 2 && strcmp(argv[1], "--policy-guard") == 0) {
		while (!g_stop) {
			maybe_sync_mac_policies(&last_min_stamp);
			maybe_flush_mac_history(&hs, false);
			sleep_ms_interruptible(2000);
		}
		maybe_flush_mac_history(&hs, true);
		return 0;
	}

	const char *wan_arg = argc > 1 ? argv[1] : "none";
	const char *lan_arg = argc > 2 ? argv[2] : "none";
	uint32_t base_up = argc > 3 ? (uint32_t)strtoul(argv[3], NULL, 10) : 0;
	uint32_t base_down = argc > 4 ? (uint32_t)strtoul(argv[4], NULL, 10) : 0;
	const char *refl_arg = argc > 5 ? argv[5] : "223.5.5.5 119.29.29.29 114.114.114.114";
	uint32_t inc_ms = argc > 6 ? (uint32_t)strtoul(argv[6], NULL, 10) : 5U;
	uint32_t dec_ms = argc > 7 ? (uint32_t)strtoul(argv[7], NULL, 10) : 12U;
	uint32_t min_pct = argc > 8 ? (uint32_t)strtoul(argv[8], NULL, 10) : 35U;
	uint32_t max_pct = argc > 9 ? (uint32_t)strtoul(argv[9], NULL, 10) : 105U;
	if (inc_ms < 1U)
		inc_ms = 1U;
	if (inc_ms > 500U)
		inc_ms = 500U;
	if (dec_ms < inc_ms)
		dec_ms = inc_ms;
	if (dec_ms > 1000U)
		dec_ms = 1000U;
	if (min_pct < 10U)
		min_pct = 10U;
	if (min_pct > 100U)
		min_pct = 100U;
	if (max_pct < min_pct)
		max_pct = min_pct;
	if (max_pct > 120U)
		max_pct = 120U;
	uint32_t ds_mode = argc > 10 ? (uint32_t)strtoul(argv[10], NULL, 10) : 0U;
	uint32_t ds_bt_pct = argc > 11 ? (uint32_t)strtoul(argv[11], NULL, 10) : 65U;
	uint32_t ds_bulk_pct = argc > 12 ? (uint32_t)strtoul(argv[12], NULL, 10) : 85U;
	if (ds_bt_pct < 10U)
		ds_bt_pct = 10U;
	if (ds_bt_pct > 95U)
		ds_bt_pct = 95U;
	if (ds_bulk_pct < 20U)
		ds_bulk_pct = 20U;
	if (ds_bulk_pct > 98U)
		ds_bulk_pct = 98U;
	uint32_t q0_pct = argc > 13 ? (uint32_t)strtoul(argv[13], NULL, 10) : 0U;
	if (q0_pct > 100U)
		q0_pct = 100U;
	uint32_t q_caps[8] = { 0 };
	q_caps[0] = q0_pct;
	if (argc > 17 && argv[17] && argv[17][0]) {
		char cbuf[128], *csave = NULL;
		int cidx = 0;

		memset(q_caps, 0, sizeof(q_caps));
		snprintf(cbuf, sizeof(cbuf), "%s", argv[17]);
		for (char *ct = strtok_r(cbuf, " \t,;", &csave);
		     ct && cidx < 8;
		     ct = strtok_r(NULL, " \t,;", &csave), cidx++) {
			unsigned long cv = strtoul(ct, NULL, 10);

			q_caps[cidx] = (uint32_t)(cv > 100UL ? 100UL : cv);
		}
	}
	bool dl_use_plcr = argc > 14 ? (strtoul(argv[14], NULL, 10) != 0UL) : false;
	bool ecn_ce_mark = argc > 15 ? (strtoul(argv[15], NULL, 10) != 0UL) : true;
	uint32_t ecn_cir_pct = argc > 16 ? (uint32_t)strtoul(argv[16], NULL, 10) : 85U;
	if (ecn_cir_pct < 50U)
		ecn_cir_pct = 50U;
	if (ecn_cir_pct > 100U)
		ecn_cir_pct = 100U;

	struct reflector_addr reflectors[MAX_REFLECTORS];
	int refl_cnt = 0, refl_idx = 0;
	bool has_v4_refl = false, has_v6_refl = false;
	struct port_set wan_ports, lan_ports;
	int ctl_fd = -1, icmp4_fd = -1, icmp6_fd = -1;
	bool icmp4_raw = false, icmp6_raw = false;

	if (base_up == 0 && base_down == 0)
		return 0;

	refl_cnt = parse_reflector_list(refl_arg, reflectors, MAX_REFLECTORS,
					&has_v4_refl, &has_v6_refl);
	if (refl_cnt == 0) {
		refl_cnt = parse_reflector_list("223.5.5.5 119.29.29.29 114.114.114.114",
						reflectors, MAX_REFLECTORS,
						&has_v4_refl, &has_v6_refl);
	}
	if (refl_cnt == 0)
		return 0;

	init_port_set(&wan_ports, wan_arg);
	init_port_set(&lan_ports, lan_arg);
	ctl_fd = open(NPU_CTL_DEV_PATH, O_RDWR | O_CLOEXEC);

	if (has_v4_refl)
		icmp4_fd = open_icmp_socket(AF_INET, &icmp4_raw);
	if (has_v6_refl)
		icmp6_fd = open_icmp_socket(AF_INET6, &icmp6_raw);
	uint64_t last_sock_retry_ns = monotonic_ns();

	uint32_t min_up = (uint32_t)(((uint64_t)base_up * (uint64_t)min_pct) / 100ULL);
	uint32_t max_up = (uint32_t)(((uint64_t)base_up * (uint64_t)max_pct) / 100ULL);
	uint32_t min_down = (uint32_t)(((uint64_t)base_down * (uint64_t)min_pct) / 100ULL);
	uint32_t max_down = (uint32_t)(((uint64_t)base_down * (uint64_t)max_pct) / 100ULL);
	uint32_t cur_up = base_up, cur_down = base_down;
	uint32_t applied_up = base_up, applied_down = base_down;
	uint32_t last_plcr_down = base_down;
	uint64_t last_plcr_ns = 0ULL;
	uint32_t refl_base_rtt_us[MAX_REFLECTORS] = { 0 };
	uint32_t consec_timeouts = 0;
	uint32_t alarm_score = 0;
	uint64_t last_cut_ns = 0ULL;
	uint64_t last_idle_probe_ns = 0;
	uint16_t icmp_ident = (uint16_t)(getpid() & 0xffff);
	uint16_t icmp_seq = 1;

	struct zte_npu_qos_telemetry snap;
	bool have_telem = read_qos_telemetry(ctl_fd, &snap);
	uint64_t prev_telem_ns = have_telem ? snap.mono_ns : 0ULL;
	uint64_t prev_ns = monotonic_ns();
	uint64_t prev_ul_b = have_telem ? snap.ul_tx_bytes : read_port_set_tx_bytes(&wan_ports);
	uint64_t prev_dl_b = have_telem ? snap.dl_tx_bytes : read_port_set_tx_bytes(&lan_ports);

	sleep_ms_interruptible(1000);

	while (!g_stop) {
		if (access(AUTORATE_ARGS_PATH, F_OK) != 0)
			break;
		maybe_sync_mac_policies(&last_min_stamp);
		maybe_flush_mac_history(&hs, false);

		uint64_t now_ns = monotonic_ns();
		if (((has_v4_refl && icmp4_fd < 0) ||
		     (has_v6_refl && icmp6_fd < 0) ||
		     ctl_fd < 0) &&
		    (now_ns - last_sock_retry_ns) >= 5000000000ULL) {
			last_sock_retry_ns = now_ns;
			if (ctl_fd < 0)
				ctl_fd = open(NPU_CTL_DEV_PATH, O_RDWR | O_CLOEXEC);
			if (has_v4_refl && icmp4_fd < 0)
				icmp4_fd = open_icmp_socket(AF_INET, &icmp4_raw);
			if (has_v6_refl && icmp6_fd < 0)
				icmp6_fd = open_icmp_socket(AF_INET6, &icmp6_raw);
		}

		uint64_t dt_ns = 1000000000ULL;
		uint64_t d_ul = 0ULL, d_dl = 0ULL;
		uint32_t ul_kbps_ach, dl_kbps_ach, ach_kbps;
		uint32_t ul_load_pct = 0, dl_load_pct = 0, load_pct = 0;
		uint32_t ul_qlen = 0, dl_qlen = 0;

		if (!autorate_sample_counters(ctl_fd, &wan_ports, &lan_ports,
					      &have_telem, &prev_telem_ns,
					      &prev_ul_b, &prev_dl_b,
					      &prev_ns, now_ns, &dt_ns,
					      &d_ul, &d_dl,
					      &ul_qlen, &dl_qlen)) {
			sleep_ms_interruptible(150);
			continue;
		}

		ul_kbps_ach = (uint32_t)((d_ul * 8000000ULL) / (dt_ns ? dt_ns : 1ULL));
		dl_kbps_ach = (uint32_t)((d_dl * 8000000ULL) / (dt_ns ? dt_ns : 1ULL));
		ach_kbps = ul_kbps_ach + dl_kbps_ach;

		if (applied_up > 0)
			ul_load_pct = (uint32_t)(((uint64_t)ul_kbps_ach * 100ULL) / applied_up);
		if (applied_down > 0)
			dl_load_pct = (uint32_t)(((uint64_t)dl_kbps_ach * 100ULL) / applied_down);
		load_pct = (ul_load_pct > dl_load_pct) ? ul_load_pct : dl_load_pct;

		if (load_pct < 25U && ul_qlen == 0 && dl_qlen == 0) {
			consec_timeouts = 0;
			alarm_score = 0;
			autorate_idle_recover_step(ctl_fd, &wan_ports, &lan_ports,
						   base_up, base_down,
						   min_up, max_up, min_down, max_down,
						   q_caps, dl_use_plcr,
						   ecn_ce_mark, ecn_cir_pct,
						   &cur_up, &cur_down,
						   &applied_up, &applied_down);
			sync_plcr_caps(ctl_fd, ds_mode, ds_bt_pct, ds_bulk_pct,
				       applied_down, &last_plcr_down,
				       &last_plcr_ns, now_ns);

			/*
			 * Periodically anchor per-reflector unloaded baseline RTT
			 * while idle (every 20s, or immediately for uninitialized
			 * reflectors) so the first loaded burst never pins a high
			 * congested RTT as baseline.
			 */
			uint32_t idle_rtt = 0;
			if ((icmp4_fd >= 0 || icmp6_fd >= 0) &&
			    (refl_base_rtt_us[refl_idx] == 0 ||
			     (now_ns - last_idle_probe_ns) >= 20000000000ULL)) {
				int cur_idx = refl_idx;

				refl_idx = (refl_idx + 1) % refl_cnt;
				idle_rtt = probe_icmp_rtt_us(icmp4_fd, icmp4_raw,
							     icmp6_fd, icmp6_raw,
							     &reflectors[cur_idx],
							     icmp_ident, icmp_seq++);
				last_idle_probe_ns = now_ns;
				if (idle_rtt > 0) {
					uint32_t b = refl_base_rtt_us[cur_idx];

					if (b == 0)
						b = idle_rtt;
					else if (idle_rtt < b)
						b = (b * 70U + idle_rtt * 30U) / 100U;
					else if ((idle_rtt - b) <= dec_ms * 1000U)
						b = (b * 990U + idle_rtt * 10U) / 1000U;
					refl_base_rtt_us[cur_idx] = b;
				}
			}

			uint32_t rep_base = 0;
			for (int ri = 0; ri < refl_cnt; ri++) {
				if (refl_base_rtt_us[ri] > 0 &&
				    (rep_base == 0 || refl_base_rtt_us[ri] < rep_base))
					rep_base = refl_base_rtt_us[ri];
			}
			write_state_file("idle", load_pct, ul_load_pct, dl_load_pct,
					 ach_kbps, applied_up, applied_down,
					 idle_rtt ? idle_rtt : rep_base, rep_base, 0,
					 ul_qlen, dl_qlen, false);
			sleep_ms_interruptible(5000);
			continue;
		}

		int cur_idx = refl_idx;
		uint32_t rtt_us = probe_icmp_rtt_us(icmp4_fd, icmp4_raw,
						    icmp6_fd, icmp6_raw,
						    &reflectors[cur_idx],
						    icmp_ident, icmp_seq++);
		refl_idx = (refl_idx + 1) % refl_cnt;

		const char *zone = "hold";
		uint32_t delta_us = 0;
		uint32_t cur_base = refl_base_rtt_us[cur_idx];
		bool trigger_alarm = false;
		bool alarm_from_loss = false;

		if (rtt_us > 0) {
			consec_timeouts = 0;
			if (cur_base == 0) {
				cur_base = rtt_us;
				refl_base_rtt_us[cur_idx] = cur_base;
				delta_us = 0;
				alarm_score = 0;
			} else {
				delta_us = (rtt_us > cur_base) ? (rtt_us - cur_base) : 0;
				if (rtt_us < cur_base) {
					/*
					 * Gentle downward convergence under load (5% vs 30% idle)
					 * avoids a single fast outlier pinning the baseline low
					 * while still recovering if started during congestion.
					 */
					cur_base = (cur_base * 95U + rtt_us * 5U) / 100U;
					refl_base_rtt_us[cur_idx] = cur_base;
				} else if (delta_us <= dec_ms * 1000U) {
					/* Only drift upward when NOT in congestion alarm. */
					cur_base = (cur_base * 995U + rtt_us * 5U) / 1000U;
					refl_base_rtt_us[cur_idx] = cur_base;
				}
				if (delta_us > dec_ms * 1000U) {
					alarm_score++;
					if (alarm_score >= 2U)
						trigger_alarm = true;
				} else {
					alarm_score = 0;
				}
			}
		} else if (icmp4_fd >= 0 || icmp6_fd >= 0) {
			/*
			 * Severe bufferbloat (>750ms) or 100% congestion drop causes
			 * ICMP probe timeout (rtt_us == 0). Preserve alarm_score on a
			 * single timeout so one dead reflector or 750ms-boundary jitter
			 * cannot reset an active congestion streak; require consecutive
			 * timeouts across distinct reflectors while loaded for loss cut.
			 */
			uint32_t loss_thresh = (refl_cnt > 1) ? 2U : 1U;

			consec_timeouts++;
			if (consec_timeouts >= loss_thresh &&
			    (load_pct >= 55U || ul_qlen >= 4U || dl_qlen >= 4U)) {
				trigger_alarm = true;
				alarm_from_loss = true;
				delta_us = dec_ms * 1000U + 1000U;
			}
		}

		if (trigger_alarm) {
			bool in_cooldown = (last_cut_ns != 0ULL) &&
					   (now_ns > last_cut_ns) &&
					   ((now_ns - last_cut_ns) < 2500000000ULL);
			if (in_cooldown) {
				zone = "hold";
			} else {
				bool ul_busy = (base_up > 0) &&
					       (ul_load_pct >= 55U || ul_qlen >= 4U);
				bool dl_busy = (base_down > 0) &&
					       (dl_load_pct >= 55U || dl_qlen >= 4U);

				if (!ul_busy && !dl_busy) {
					if (base_up > 0 && ul_load_pct >= dl_load_pct)
						ul_busy = true;
					if (base_down > 0 && dl_load_pct >= ul_load_pct)
						dl_busy = true;
				}

				zone = alarm_from_loss ? "alarm_loss" :
				       (ul_busy && !dl_busy) ? "alarm_ul" :
				       (!ul_busy && dl_busy) ? "alarm_dl" : "alarm";

				if (ul_busy) {
					uint32_t next_up = (uint32_t)(((uint64_t)cur_up * 85ULL) / 100ULL);
					if (next_up < min_up)
						next_up = min_up;
					int wr = write_npu_qos_rate(ctl_fd, &wan_ports, next_up,
								    applied_up, base_up,
								    min_up, max_up, q_caps);
					if (wr >= 0) {
						cur_up = next_up;
						if (wr > 0)
							applied_up = next_up;
					}
				}
				if (dl_busy) {
					uint32_t next_down = (uint32_t)(((uint64_t)cur_down * 85ULL) / 100ULL);
					if (next_down < min_down)
						next_down = min_down;
					int wr = dl_use_plcr ?
						 write_npu_dl_pipe_rate(ctl_fd, next_down,
									applied_down, base_down,
									min_down, max_down,
									ecn_ce_mark, ecn_cir_pct) :
						 write_npu_qos_rate(ctl_fd, &lan_ports, next_down,
								    applied_down, base_down,
								    min_down, max_down, NULL);
					if (wr >= 0) {
						cur_down = next_down;
						if (wr > 0)
							applied_down = next_down;
					}
				}
				last_cut_ns = now_ns;
				alarm_score = 0;
			}
		} else if (rtt_us > 0 && delta_us <= dec_ms * 1000U) {
			bool rtt_clean = (delta_us <= inc_ms * 1000U);

			if (base_up > 0) {
				uint32_t cap_up = 0;
				uint32_t step_num = 100U;

				if (rtt_clean && ul_load_pct >= 65U) {
					cap_up = max_up;
					step_num = 105U;
					zone = "safe";
				} else if ((cur_up < base_up || applied_up < base_up) &&
					   (rtt_clean || ul_load_pct < 55U)) {
					cap_up = base_up;
					step_num = 106U;
					zone = "safe";
				}
				if (cap_up > 0 && (cur_up < cap_up || applied_up < cap_up)) {
					uint32_t next_up = (uint32_t)(((uint64_t)cur_up * (uint64_t)step_num) / 100ULL);
					if (next_up <= cur_up)
						next_up = cur_up + 1U;
					if (next_up > cap_up)
						next_up = cap_up;
					int wr = write_npu_qos_rate(ctl_fd, &wan_ports, next_up,
								    applied_up, base_up,
								    min_up, max_up, q_caps);
					if (wr >= 0) {
						cur_up = next_up;
						if (wr > 0)
							applied_up = next_up;
					}
				}
			}
			if (base_down > 0) {
				uint32_t cap_down = 0;
				uint32_t step_num = 100U;

				if (rtt_clean && dl_load_pct >= 65U) {
					cap_down = max_down;
					step_num = 105U;
					zone = "safe";
				} else if ((cur_down < base_down || applied_down < base_down) &&
					   (rtt_clean || dl_load_pct < 55U)) {
					cap_down = base_down;
					step_num = 106U;
					zone = "safe";
				}
				if (cap_down > 0 && (cur_down < cap_down || applied_down < cap_down)) {
					uint32_t next_down = (uint32_t)(((uint64_t)cur_down * (uint64_t)step_num) / 100ULL);
					if (next_down <= cur_down)
						next_down = cur_down + 1U;
					if (next_down > cap_down)
						next_down = cap_down;
					int wr = dl_use_plcr ?
						 write_npu_dl_pipe_rate(ctl_fd, next_down,
									applied_down, base_down,
									min_down, max_down,
									ecn_ce_mark, ecn_cir_pct) :
						 write_npu_qos_rate(ctl_fd, &lan_ports, next_down,
								    applied_down, base_down,
								    min_down, max_down, NULL);
					if (wr >= 0) {
						cur_down = next_down;
						if (wr > 0)
							applied_down = next_down;
					}
				}
			}
		}

		sync_plcr_caps(ctl_fd, ds_mode, ds_bt_pct, ds_bulk_pct,
			       applied_down, &last_plcr_down,
			       &last_plcr_ns, now_ns);
		write_state_file(zone, load_pct, ul_load_pct, dl_load_pct,
				 ach_kbps, applied_up, applied_down,
				 rtt_us, cur_base, delta_us,
				 ul_qlen, dl_qlen, false);
		sleep_ms_interruptible(1000);
	}

	maybe_flush_mac_history(&hs, true);

	if (ctl_fd >= 0)
		close(ctl_fd);
	if (icmp4_fd >= 0)
		close(icmp4_fd);
	if (icmp6_fd >= 0)
		close(icmp6_fd);
	close_port_set(&wan_ports);
	close_port_set(&lan_ports);
	unlink(STATE_OUT_PATH);
	return 0;
}
