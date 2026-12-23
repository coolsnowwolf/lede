/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * backend_qwrt.c — Unified QWRT Multi-SoC Wi-Fi & Bridge Compatibility Layer
 *
 * Directly merges QWRT Qualcomm (QSDK 12.x qcawificfg80211 / wifiX / athX / NSS-ECM),
 * QWRT MediaTek (mtwifi / mt_dbdc / l1profile.dat / raX / raxX / apcliX / PPE-HNAT),
 * and Airoha AN7581 (an7581-bsp-eth + PCIe MT7916/7992) into a single POSIX C11
 * compatibility backend ("qwrt", with seamless "qwrt-qcom" / "qwrt-mtk" aliases).
 *
 * Verified silicon & firmware laws (FG-QWRT-001..016 + QMesh FG-QMESH-01..12):
 *  - FG-QWRT-001/012: Per-radio hostapd-wifiX ctrl_interface & /sys/class/net/<athX>/parent
 *  - FG-QWRT-002/014: Streaming atomic hostapd-athX.conf rewrite + global REMOVE/ADD self-heal
 *  - FG-QWRT-003: Dialect-accurate QWRT UCI opt-in persistence (QCA sae=1 vs MTK sae-mixed)
 *  - FG-QWRT-004 & FG-QMESH-08: Dual-stack QCOM+MTK snapshot + detached setsid() 2PC rollback
 *  - FG-QWRT-005/006: Dual XML cfg80211tool_mesh $0 dispatch & tri-band 5GL/5GH CSA isolation
 *  - FG-QWRT-007/008: Preserve ECM bridge-nf-call-iptables; flush NSS-ECM defunct_all & MTK HNAT
 *  - FG-QMESH-01: Preempt QMesh (`aimesh-*` 15-char TASK_COMM_LEN prefix + `asusdiscovery`)
 *  - FG-QMESH-02: Global `cfg80211tool wifiX samessid_disable 1` preventing WDS peer hijack
 *  - FG-QMESH-03: 3-path global wpa_supplicant socket auto-probe (wpad / dir / flat)
 *  - FG-QMESH-04/05: Zero-fork 16B `brforward` FDB + 4-SoC Ethernet (`nss-dp`, `mtk_soc_eth`,
 *                    `mt7530-mdio`, `an7581-bsp-eth`) backhaul truth & PPE-safe loop guard
 *  - FG-QMESH-06/07: Dual-case `l1profile.dat` DBDC `ra0;rax0` parser & `SSID=` commit-last
 *                    zero-downtime MTK lowering (`WPA2PSKWPA3PSK` anti-OPEN token law)
 *  - FG-QMESH-09/10: Multi-chain `stainfo` unconnected-antenna filter, 3-path MTK BTM & ACL
 *  - FG-QMESH-11: Zero-fork `AF_UNIX` `SOCK_DGRAM` hostapd control socket fast-path
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "zmesh_backend_qwrt.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__GNUC__) || defined(__clang__)
#define ZMESH_NOINLINE __attribute__((noinline))
#else
#define ZMESH_NOINLINE
#endif

#define QWRT_JOURNAL_CAP 4096U
#define QWRT_SCRIPT_CAP  2560U
#define QWRT_STDOUT_CAP  2048U
#define QWRT_MAX_FROZEN  24U

struct qwrt_mtk_slot {
	bool used;
	bool is_dbdc_band1;
	char chip_id[24];
	char main_if[16];
	char apcli_if[16];
	char prof_path[96];
	char orig_auth[24];
	char orig_encr[12];
	char orig_psk[65];
};

struct qwrt_l1_raw_idx {
	bool used;
	char chip[24];
	char prof[160];
	char main_if[36];
	char apcli_if[36];
};

struct zmesh_qwrt_state {
	char                         sysroot[160];
	char                         work_dir[96];
	char                         lan_bridge[16];
	bool                         dry_run;
	bool                         persist_uci;
	uint16_t                     deadman_override;
	uint32_t                     active_tx_id;
	uint32_t                     unix_seq;
	struct zmesh_intent_ir       last_band[3];  /* applied config of 2.4G, 5G, 6G */
	uint8_t                      last_bands;    /* which of them are set */
	int                          frozen_pids[QWRT_MAX_FROZEN];
	size_t                       frozen_count;
	/* Zero-initialized .bss scratch buffers keep .data < 1 KB & stack frames <= 1,280 B */
	char                         journal[QWRT_JOURNAL_CAP];
	size_t                       journal_len;
	char                         script_scratch[QWRT_SCRIPT_CAP];
	char                         stdout_scratch[QWRT_STDOUT_CAP];
	char                         tx_cli_abs[256];
	char                         tx_ctl_abs[256];
	char                         tx_mtk_abs[256];
	uint8_t                      fdb_scratch[256];
	struct qwrt_l1_raw_idx       l1_raw[4];
	struct qwrt_mtk_slot         mtk_slots[ZMESH_MAX_RADIOS];
	size_t                       mtk_slot_count;
	struct zmesh_qwrt_board_info apply_bi;
	struct zmesh_radio_ir        apply_radios[ZMESH_MAX_RADIOS];
	struct zmesh_qwrt_board_info query_bi;
	struct zmesh_radio_ir        query_radios[ZMESH_MAX_RADIOS];
};

/* Strictly zero-initialized so all 14.3 KB reside in .bss rather than .data */
static struct zmesh_qwrt_state g_qwrt;

static const char *qwrt_work_dir(void)
{
	return g_qwrt.work_dir[0] ? g_qwrt.work_dir : "/tmp/zmesh-agent";
}

static const char *qwrt_bridge(void)
{
	return g_qwrt.lan_bridge[0] ? g_qwrt.lan_bridge : "br-lan";
}

static const char *const k_protected_comms[] = {
	"hostapd", "wpa_supplicant", "netifd", "ubusd", "procd",
	"init", "systemd", "dropbear", "sshd", "zmesh-agent", "wapp", NULL
};

static const char *const k_competing_comms[] = {
	"ssidsteering", "hyd", "wsplcd", "repacd", "ezmesh",
	"qca-mesh", "acsd", "acsd2", "mapd", "1905_managerd",
	"topomon", "asusdiscovery", NULL
};

static const char *const k_wired_eth_drivers[] = {
	"nss-dp", "mtk_soc_eth", "mt7530-mdio", "an7581-bsp-eth",
	"dsa", "ag71xx", "edma", NULL
};

static bool is_mtk_dialect(zmesh_dialect_t d)
{
	return (d == ZMESH_DIALECT_MTWIFI_JEDI || d == ZMESH_DIALECT_MTWIFI_LOGAN);
}

const char *zmesh_qwrt_family_str(zmesh_qwrt_family_t fam)
{
	switch (fam) {
	case ZMESH_QWRT_FAM_QCOM:  return "qcom";
	case ZMESH_QWRT_FAM_MTK:   return "mtk";
	case ZMESH_QWRT_FAM_MIXED: return "mixed";
	default:                   return "none";
	}
}

void zmesh_qwrt_set_sysroot(const char *sysroot)
{
	(void)snprintf(g_qwrt.sysroot, sizeof(g_qwrt.sysroot), "%s",
		       sysroot ? sysroot : "");
	g_qwrt.last_bands = 0U;
	g_qwrt.mtk_slot_count = 0U;
}

void zmesh_qwrt_set_work_dir(const char *work_dir)
{
	(void)snprintf(g_qwrt.work_dir, sizeof(g_qwrt.work_dir), "%s",
		       (work_dir && work_dir[0]) ? work_dir : "/tmp/zmesh-agent");
}

void zmesh_qwrt_set_options(bool dry_run, bool persist_uci,
			    uint16_t deadman_sec_override,
			    const char *lan_bridge)
{
	g_qwrt.dry_run = dry_run;
	g_qwrt.persist_uci = persist_uci;
	g_qwrt.deadman_override = deadman_sec_override;
	if (lan_bridge && lan_bridge[0]) {
		(void)snprintf(g_qwrt.lan_bridge, sizeof(g_qwrt.lan_bridge),
			       "%s", lan_bridge);
	}
}

const char *zmesh_qwrt_last_journal(void)
{
	return g_qwrt.journal;
}

static void journal_reset(void)
{
	g_qwrt.journal[0] = '\0';
	g_qwrt.journal_len = 0U;
}

static void journal_append_str(const char *s)
{
	size_t n;

	if (!s || !s[0] || g_qwrt.journal_len + 2U >= sizeof(g_qwrt.journal))
		return;
	n = strlen(s);
	if (g_qwrt.journal_len + n >= sizeof(g_qwrt.journal))
		n = sizeof(g_qwrt.journal) - 1U - g_qwrt.journal_len;
	memcpy(g_qwrt.journal + g_qwrt.journal_len, s, n);
	g_qwrt.journal_len += n;
	g_qwrt.journal[g_qwrt.journal_len] = '\0';
}

static void journal_record_argv(const char *const argv[])
{
	size_t i;

	if (!argv || !argv[0])
		return;
	for (i = 0U; argv[i] != NULL; ++i) {
		if (i > 0U)
			journal_append_str(" ");
		journal_append_str(argv[i]);
	}
	journal_append_str("\n");
}

static void copy_trunc(char *dst, size_t cap, const char *src, size_t n)
{
	if (!dst || cap == 0U)
		return;
	if (n >= cap)
		n = cap - 1U;
	if (n > 0U && src)
		memcpy(dst, src, n);
	dst[n] = '\0';
}

static void split_semi_pair(const char *val,
			    char *first, size_t fcap,
			    char *second, size_t scap)
{
	const char *semi;

	if (!val) {
		if (fcap > 0U)
			first[0] = '\0';
		if (scap > 0U)
			second[0] = '\0';
		return;
	}
	semi = strchr(val, ';');
	if (!semi) {
		copy_trunc(first, fcap, val, strlen(val));
		if (scap > 0U)
			second[0] = '\0';
	} else {
		copy_trunc(first, fcap, val, (size_t)(semi - val));
		copy_trunc(second, scap, semi + 1, strlen(semi + 1));
	}
}

static ZMESH_NOINLINE bool qwrt_path(char *out, size_t out_sz, const char *rel)
{
	int n;

	if (!out || out_sz == 0U || !rel)
		return false;
	if (!g_qwrt.sysroot[0])
		n = snprintf(out, out_sz, "%s", rel);
	else
		n = snprintf(out, out_sz, "%s%s", g_qwrt.sysroot, rel);
	return (n > 0 && (size_t)n < out_sz);
}

static ZMESH_NOINLINE bool qwrt_path_exists(const char *rel)
{
	char full[256];
	struct stat sb;

	if (!qwrt_path(full, sizeof(full), rel))
		return false;
	return (stat(full, &sb) == 0);
}

static ZMESH_NOINLINE bool qwrt_exec_exists(const char *rel)
{
	char full[256];

	if (!qwrt_path(full, sizeof(full), rel))
		return false;
	return (access(full, X_OK) == 0);
}

static ZMESH_NOINLINE bool read_line_rel(const char *rel, char *out, size_t out_sz)
{
	char full[256];
	int fd;
	ssize_t n;
	size_t i;

	if (!out || out_sz == 0U)
		return false;
	out[0] = '\0';
	if (!qwrt_path(full, sizeof(full), rel))
		return false;
	fd = open(full, O_RDONLY);
	if (fd < 0)
		return false;
	n = read(fd, out, out_sz - 1U);
	(void)close(fd);
	if (n <= 0) {
		out[0] = '\0';
		return false;
	}
	out[n] = '\0';
	for (i = 0U; out[i] != '\0'; ++i) {
		if (out[i] == '\r' || out[i] == '\n') {
			out[i] = '\0';
			break;
		}
	}
	return true;
}

static ZMESH_NOINLINE int write_file_full(const char *abs_path, const char *data, mode_t mode)
{
	int fd;
	size_t len, off = 0U;

	if (!abs_path || !data)
		return -1;
	fd = open(abs_path, O_WRONLY | O_CREAT | O_TRUNC, mode);
	if (fd < 0)
		return -1;
	len = strlen(data);
	while (off < len) {
		ssize_t w = write(fd, data + off, len - off);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			(void)close(fd);
			return -1;
		}
		off += (size_t)w;
	}
	(void)fsync(fd);
	(void)close(fd);
	return 0;
}

static ZMESH_NOINLINE bool write_rel_simple(const char *rel, const char *data)
{
	char full[256];
	int fd;
	ssize_t nw;
	size_t len;

	if (g_qwrt.dry_run || !rel || !data || !qwrt_path(full, sizeof(full), rel))
		return false;
	fd = open(full, O_WRONLY);
	if (fd < 0)
		return false;
	len = strlen(data);
	nw = write(fd, data, len);
	(void)close(fd);
	return (nw == (ssize_t)len);
}

static ZMESH_NOINLINE int copy_file_abs(const char *src_abs, const char *dst_abs, mode_t mode)
{
	int sfd, dfd;
	char chunk[384];
	ssize_t nr;

	sfd = open(src_abs, O_RDONLY);
	if (sfd < 0)
		return -1;
	dfd = open(dst_abs, O_WRONLY | O_CREAT | O_TRUNC, mode);
	if (dfd < 0) {
		(void)close(sfd);
		return -1;
	}
	while ((nr = read(sfd, chunk, sizeof(chunk))) > 0) {
		size_t off = 0U;
		while (off < (size_t)nr) {
			ssize_t nw = write(dfd, chunk + off, (size_t)nr - off);
			if (nw < 0) {
				if (errno == EINTR)
					continue;
				(void)close(sfd);
				(void)close(dfd);
				return -1;
			}
			off += (size_t)nw;
		}
	}
	(void)fsync(dfd);
	(void)close(dfd);
	(void)close(sfd);
	return (nr < 0) ? -1 : 0;
}

static ZMESH_NOINLINE void mkdir_p_simple(const char *dir)
{
	char tmp[224];
	size_t i, len;

	if (!dir || !dir[0])
		return;
	len = strlen(dir);
	if (len >= sizeof(tmp))
		return;
	memcpy(tmp, dir, len + 1U);
	for (i = 1U; i < len; ++i) {
		if (tmp[i] == '/') {
			tmp[i] = '\0';
			(void)mkdir(tmp, 0700);
			tmp[i] = '/';
		}
	}
	(void)mkdir(tmp, 0700);
}

/* ---------------- Zero-Shell Subprocess & AF_UNIX Socket Fast-Path ---------------- */

static ZMESH_NOINLINE bool resolve_bin_path(const char *cmd, char out_bin[256])
{
	static const char *const k_dirs[4] = {
		"/usr/sbin/", "/sbin/", "/usr/bin/", "/bin/"
	};
	unsigned i;
	int n;

	if (!cmd || !cmd[0])
		return false;
	if (strchr(cmd, '/') != NULL) {
		if (g_qwrt.sysroot[0] &&
		    strncmp(cmd, g_qwrt.sysroot, strlen(g_qwrt.sysroot)) != 0 &&
		    access(cmd, X_OK) != 0) {
			n = snprintf(out_bin, 256U, "%s%s", g_qwrt.sysroot, cmd);
			if (n > 0 && (size_t)n < 256U && access(out_bin, X_OK) == 0)
				return true;
		}
		n = snprintf(out_bin, 256U, "%s", cmd);
		return (n > 0 && (size_t)n < 256U);
	}

	if (g_qwrt.sysroot[0]) {
		for (i = 0U; i < 4U; ++i) {
			n = snprintf(out_bin, 256U, "%s%s%s", g_qwrt.sysroot, k_dirs[i], cmd);
			if (n > 0 && (size_t)n < 256U && access(out_bin, X_OK) == 0)
				return true;
		}
	}
	for (i = 0U; i < 4U; ++i) {
		n = snprintf(out_bin, 256U, "%s%s", k_dirs[i], cmd);
		if (n > 0 && (size_t)n < 256U && access(out_bin, X_OK) == 0)
			return true;
	}
	return false;
}

static ZMESH_NOINLINE zmesh_err_t qwrt_exec_argv(const char *const argv[],
						 uint32_t timeout_ms,
						 char *out_stdout,
						 size_t out_cap,
						 int *out_exit_code)
{
	char bin_path[256];
	char root_env[192];
	char path_env[256];
	char chunk[192];
	int pfd[2];
	pid_t pid;
	size_t out_pos = 0U;
	uint64_t start_ms, limit_ms;
	int status = 0;
	bool reaped = false;

	if (!argv || !argv[0] || !argv[0][0])
		return ZMESH_ERR_INVAL;
	if (out_stdout && out_cap > 0U)
		out_stdout[0] = '\0';
	if (out_exit_code)
		*out_exit_code = 0;

	journal_record_argv(argv);
	if (g_qwrt.dry_run) {
		if (out_stdout && out_cap > 3U)
			memcpy(out_stdout, "OK\n", 4U);
		return ZMESH_OK;
	}

	if (!resolve_bin_path(argv[0], bin_path))
		return ZMESH_ERR_NOENT;
	if (pipe(pfd) != 0)
		return ZMESH_ERR_IO;

	(void)snprintf(root_env, sizeof(root_env), "ZMESH_QWRT_ROOT=%s", g_qwrt.sysroot);
	if (g_qwrt.sysroot[0]) {
		(void)snprintf(path_env, sizeof(path_env),
			       "PATH=%.90s/usr/sbin:%.90s/sbin:/usr/sbin:/usr/bin:/sbin:/bin",
			       g_qwrt.sysroot, g_qwrt.sysroot);
	} else {
		(void)snprintf(path_env, sizeof(path_env),
			       "PATH=/usr/sbin:/usr/bin:/sbin:/bin");
	}

	pid = fork();
	if (pid < 0) {
		(void)close(pfd[0]);
		(void)close(pfd[1]);
		return ZMESH_ERR_IO;
	}
	if (pid == 0) {
		char *envp[4];
		int null_fd = open("/dev/null", O_RDWR);

		(void)close(pfd[0]);
		if (null_fd >= 0) {
			(void)dup2(null_fd, STDIN_FILENO);
			(void)dup2(null_fd, STDERR_FILENO);
			if (null_fd > 2)
				(void)close(null_fd);
		}
		(void)dup2(pfd[1], STDOUT_FILENO);
		if (pfd[1] > 2)
			(void)close(pfd[1]);

		envp[0] = path_env;
		envp[1] = "LC_ALL=C";
		envp[2] = root_env;
		envp[3] = NULL;
		execve(bin_path, (char *const *)(uintptr_t)argv, envp);
		_exit(127);
	}

	(void)close(pfd[1]);
	(void)fcntl(pfd[0], F_SETFL, O_NONBLOCK);

	limit_ms = (timeout_ms == 0U) ? 2000ULL : (uint64_t)timeout_ms;
	start_ms = zmesh_mono_ms();

	for (;;) {
		struct pollfd pfd_in;
		uint64_t elapsed;
		int wait_ms;
		pid_t wr;

		for (;;) {
			ssize_t nr = read(pfd[0], chunk, sizeof(chunk));
			if (nr <= 0)
				break;
			if (out_stdout && out_cap > 1U && out_pos + 1U < out_cap) {
				size_t cn = (size_t)nr;
				if (out_pos + cn >= out_cap)
					cn = out_cap - 1U - out_pos;
				memcpy(out_stdout + out_pos, chunk, cn);
				out_pos += cn;
				out_stdout[out_pos] = '\0';
			}
		}

		do {
			wr = waitpid(pid, &status, WNOHANG);
		} while (wr < 0 && errno == EINTR);
		if (wr == pid) {
			reaped = true;
			break;
		}
		if (wr < 0 && errno == ECHILD)
			break;
		elapsed = zmesh_mono_ms() - start_ms;
		if (elapsed >= limit_ms)
			break;
		wait_ms = (int)(limit_ms - elapsed);
		if (wait_ms > 40)
			wait_ms = 40;
		pfd_in.fd = pfd[0];
		pfd_in.events = POLLIN | POLLHUP;
		pfd_in.revents = 0;
		(void)poll(&pfd_in, 1U, wait_ms);
	}

	if (reaped && out_stdout && out_cap > 1U && out_pos + 1U < out_cap) {
		ssize_t nr = read(pfd[0], chunk, sizeof(chunk));
		if (nr > 0) {
			size_t cn = (size_t)nr;
			if (out_pos + cn >= out_cap)
				cn = out_cap - 1U - out_pos;
			memcpy(out_stdout + out_pos, chunk, cn);
			out_pos += cn;
			out_stdout[out_pos] = '\0';
		}
	}
	(void)close(pfd[0]);

	if (!reaped) {
		(void)kill(pid, SIGKILL);
		while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
			;
		return ZMESH_ERR_IO;
	}
	if (out_exit_code)
		*out_exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128;
	return ZMESH_OK;
}

static ZMESH_NOINLINE zmesh_err_t exec_mtk_set(const char *ctl, const char *ifn, const char *kv)
{
	const char *const argv[] = { ctl, ifn, "set", kv, NULL };

	return qwrt_exec_argv(argv, 1400U, NULL, 0U, NULL);
}

static ZMESH_NOINLINE zmesh_err_t exec_qca_set(const char *ctl, const char *ifn,
					       const char *key, const char *val)
{
	const char *const argv[] = { ctl, ifn, key, val, NULL };

	return qwrt_exec_argv(argv, 1200U, NULL, 0U, NULL);
}

static ZMESH_NOINLINE void exec_uci_op(const char *op, const char *kv)
{
	if (strcmp(op, "delete") == 0) {
		const char *const argv[] = { "uci", "-q", "delete", kv, NULL };
		(void)qwrt_exec_argv(argv, 1000U, NULL, 0U, NULL);
	} else {
		const char *const argv[] = { "uci", op, kv, NULL };
		(void)qwrt_exec_argv(argv, 1000U, NULL, 0U, NULL);
	}
}

static ZMESH_NOINLINE void exec_bridge_attach_up(const char *ifn)
{
	const char *const a_br[] = {
		"ip", "link", "set", "dev", ifn, "master", qwrt_bridge(), NULL
	};
	const char *const a_up[] = {
		"ip", "link", "set", "dev", ifn, "up", NULL
	};

	(void)qwrt_exec_argv(a_br, 1000U, NULL, 0U, NULL);
	(void)qwrt_exec_argv(a_up, 1000U, NULL, 0U, NULL);
}

/*
 * FG-QMESH-11: Zero-fork AF_UNIX SOCK_DGRAM direct hostapd control socket fast-path
 * (absorbed from QMesh `aimesh-probe-events`). Activates automatically when the
 * target path is a real S_ISSOCK UNIX socket; falls back cleanly to hostapd_cli
 * when running against host digital-twin regular files.
 */
ZMESH_NOINLINE bool
zmesh_qwrt_hapd_exchange_fd(int fd, const char *cmd,
			    char *reply_out, size_t reply_cap)
{
	struct pollfd pfd;
	ssize_t nr;

	if (fd < 0 || !cmd || !cmd[0] || !reply_out || reply_cap < 8U)
		return false;
	reply_out[0] = '\0';
	if (send(fd, cmd, strlen(cmd), 0) < 0)
		return false;
	pfd.fd = fd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	if (poll(&pfd, 1U, 800) > 0 && (pfd.revents & POLLIN) != 0) {
		nr = recv(fd, reply_out, reply_cap - 1U, 0);
		if (nr > 0)
			reply_out[nr] = '\0';
	}
	return (reply_out[0] != '\0');
}

static ZMESH_NOINLINE bool
hapd_unix_request(const char *ctrl_abs, const char *ifname,
		  const char *cmd, char *reply_out, size_t reply_cap)
{
	struct sockaddr_un local_su, peer_su;
	struct stat st;
	int fd, n;
	bool ok;

	if (g_qwrt.dry_run || !ctrl_abs || !ifname || !cmd || !reply_out || reply_cap < 8U)
		return false;

	memset(&peer_su, 0, sizeof(peer_su));
	peer_su.sun_family = AF_UNIX;
	n = snprintf(peer_su.sun_path, sizeof(peer_su.sun_path), "%s/%s", ctrl_abs, ifname);
	if (n <= 0 || (size_t)n >= sizeof(peer_su.sun_path))
		return false;
	if (stat(peer_su.sun_path, &st) != 0 || !S_ISSOCK(st.st_mode))
		return false;

	memset(&local_su, 0, sizeof(local_su));
	local_su.sun_family = AF_UNIX;
	n = snprintf(local_su.sun_path, sizeof(local_su.sun_path),
		     "/tmp/zmh.%d.%u", (int)getpid(), (unsigned)(++g_qwrt.unix_seq));
	if (n <= 0 || (size_t)n >= sizeof(local_su.sun_path))
		return false;

	fd = socket(AF_UNIX, SOCK_DGRAM, 0);
	if (fd < 0)
		return false;
	(void)unlink(local_su.sun_path);
	if (bind(fd, (const struct sockaddr *)&local_su, (socklen_t)sizeof(local_su)) != 0 ||
	    connect(fd, (const struct sockaddr *)&peer_su, (socklen_t)sizeof(peer_su)) != 0) {
		(void)close(fd);
		(void)unlink(local_su.sun_path);
		return false;
	}

	ok = zmesh_qwrt_hapd_exchange_fd(fd, cmd, reply_out, reply_cap);
	(void)close(fd);
	(void)unlink(local_su.sun_path);
	if (!ok)
		return false;
	journal_append_str("# unix:");
	journal_append_str(peer_su.sun_path);
	journal_append_str(" ");
	journal_append_str(cmd);
	journal_append_str("\n");
	return true;
}

/* ---------------- Board & Unified QCOM + MTK + AN7581 Probe ---------------- */

static ZMESH_NOINLINE void parse_openwrt_release(struct zmesh_qwrt_board_info *bi)
{
	char full[256];
	FILE *fp;
	char line[192];

	if (!qwrt_path(full, sizeof(full), "/etc/openwrt_release"))
		return;
	fp = fopen(full, "r");
	if (!fp)
		return;
	while (fgets(line, (int)sizeof(line), fp) != NULL) {
		char *eq = strchr(line, '=');
		char *v, *end;

		if (!eq)
			continue;
		*eq = '\0';
		v = eq + 1;
		while (*v == '\'' || *v == '"' || *v == ' ')
			v++;
		end = v + strlen(v);
		while (end > v && (end[-1] == '\n' || end[-1] == '\r' ||
				   end[-1] == '\'' || end[-1] == '"'))
			*--end = '\0';

		if (strcmp(line, "DISTRIB_ID") == 0)
			(void)snprintf(bi->distro_id, sizeof(bi->distro_id), "%s", v);
		else if (strcmp(line, "DISTRIB_REVISION") == 0)
			(void)snprintf(bi->distro_rev, sizeof(bi->distro_rev), "%s", v);
	}
	(void)fclose(fp);
}

/* FG-QMESH-06: Parse /etc/wireless/l1profile.dat or /etc/Wireless/l1profile.dat into .bss */
static ZMESH_NOINLINE size_t load_mtk_l1_slots(const char *l1_rel)
{
	char full[256], line[224];
	FILE *fp;
	size_t count = 0U;
	unsigned i;

	memset(g_qwrt.l1_raw, 0, sizeof(g_qwrt.l1_raw));
	g_qwrt.mtk_slot_count = 0U;

	if (l1_rel && l1_rel[0] && qwrt_path(full, sizeof(full), l1_rel) &&
	    (fp = fopen(full, "r")) != NULL) {
		while (fgets(line, (int)sizeof(line), fp) != NULL) {
			size_t l = strlen(line);
			const char *eq;
			unsigned slot;

			while (l > 0U && (line[l - 1U] == '\n' || line[l - 1U] == '\r'))
				line[--l] = '\0';
			if (strncmp(line, "INDEX", 5U) != 0 || line[5] < '0' || line[5] > '3')
				continue;
			slot = (unsigned)(line[5] - '0');
			eq = strchr(line, '=');
			if (!eq)
				continue;
			g_qwrt.l1_raw[slot].used = true;
			if (eq == line + 6) {
				copy_trunc(g_qwrt.l1_raw[slot].chip,
					   sizeof(g_qwrt.l1_raw[slot].chip), eq + 1, strlen(eq + 1));
			} else if (strncmp(line + 6, "_profile_path=", 14U) == 0) {
				copy_trunc(g_qwrt.l1_raw[slot].prof,
					   sizeof(g_qwrt.l1_raw[slot].prof), eq + 1, strlen(eq + 1));
			} else if (strncmp(line + 6, "_main_ifname=", 13U) == 0) {
				copy_trunc(g_qwrt.l1_raw[slot].main_if,
					   sizeof(g_qwrt.l1_raw[slot].main_if), eq + 1, strlen(eq + 1));
			} else if (strncmp(line + 6, "_apcli_ifname=", 14U) == 0) {
				copy_trunc(g_qwrt.l1_raw[slot].apcli_if,
					   sizeof(g_qwrt.l1_raw[slot].apcli_if), eq + 1, strlen(eq + 1));
			}
		}
		(void)fclose(fp);
	}

	for (i = 0U; i < 4U && count < ZMESH_MAX_RADIOS; ++i) {
		char p0[96], p1[96], m0[16], m1[16], a0[16], a1[16];

		if (!g_qwrt.l1_raw[i].used ||
		    (!g_qwrt.l1_raw[i].main_if[0] && !g_qwrt.l1_raw[i].prof[0]))
			continue;
		split_semi_pair(g_qwrt.l1_raw[i].prof, p0, sizeof(p0), p1, sizeof(p1));
		split_semi_pair(g_qwrt.l1_raw[i].main_if, m0, sizeof(m0), m1, sizeof(m1));
		split_semi_pair(g_qwrt.l1_raw[i].apcli_if, a0, sizeof(a0), a1, sizeof(a1));

		memset(&g_qwrt.mtk_slots[count], 0, sizeof(g_qwrt.mtk_slots[count]));
		g_qwrt.mtk_slots[count].used = true;
		g_qwrt.mtk_slots[count].is_dbdc_band1 = false;
		copy_trunc(g_qwrt.mtk_slots[count].chip_id, 24U,
			   g_qwrt.l1_raw[i].chip[0] ? g_qwrt.l1_raw[i].chip : "MTK", 23U);
		copy_trunc(g_qwrt.mtk_slots[count].prof_path, 96U, p0, 95U);
		copy_trunc(g_qwrt.mtk_slots[count].main_if, 16U, m0[0] ? m0 : "ra0", 15U);
		copy_trunc(g_qwrt.mtk_slots[count].apcli_if, 16U, a0[0] ? a0 : "apcli0", 15U);
		count++;

		/* Single-INDEX DBDC card (e.g. MT7981/MT7916 main_ifname=ra0;rax0) */
		if (m1[0] != '\0' && count < ZMESH_MAX_RADIOS) {
			memset(&g_qwrt.mtk_slots[count], 0, sizeof(g_qwrt.mtk_slots[count]));
			g_qwrt.mtk_slots[count].used = true;
			g_qwrt.mtk_slots[count].is_dbdc_band1 = true;
			copy_trunc(g_qwrt.mtk_slots[count].chip_id, 24U,
				   g_qwrt.l1_raw[i].chip[0] ? g_qwrt.l1_raw[i].chip : "MTK", 23U);
			copy_trunc(g_qwrt.mtk_slots[count].prof_path, 96U, p1[0] ? p1 : p0, 95U);
			copy_trunc(g_qwrt.mtk_slots[count].main_if, 16U, m1, 15U);
			copy_trunc(g_qwrt.mtk_slots[count].apcli_if, 16U,
				   a1[0] ? a1 : "apclix0", 15U);
			count++;
		}
	}

	/* Sysfs fallback if l1profile.dat is absent on stripped mtwifi rootfs */
	if (count == 0U && (qwrt_path_exists("/sys/module/mt_wifi_osal") ||
			    qwrt_path_exists("/sys/module/mt_wifi") ||
			    qwrt_path_exists("/sys/module/mt7916_ap"))) {
		static const char *const k_ifs[3]   = { "ra0", "rax0", "rai0" };
		static const char *const k_apcli[3] = { "apcli0", "apclix0", "apclii0" };
		for (i = 0U; i < 3U && count < ZMESH_MAX_RADIOS; ++i) {
			char rel[64];
			(void)snprintf(rel, sizeof(rel), "/sys/class/net/%s", k_ifs[i]);
			if (!qwrt_path_exists(rel))
				continue;
			memset(&g_qwrt.mtk_slots[count], 0, sizeof(g_qwrt.mtk_slots[count]));
			g_qwrt.mtk_slots[count].used = true;
			g_qwrt.mtk_slots[count].is_dbdc_band1 = (i > 0U);
			copy_trunc(g_qwrt.mtk_slots[count].chip_id, 24U, "MTK", 3U);
			copy_trunc(g_qwrt.mtk_slots[count].main_if, 16U, k_ifs[i], 15U);
			copy_trunc(g_qwrt.mtk_slots[count].apcli_if, 16U, k_apcli[i], 15U);
			count++;
		}
	}

	g_qwrt.mtk_slot_count = count;
	return count;
}

ZMESH_NOINLINE zmesh_err_t zmesh_qwrt_inspect_board(struct zmesh_qwrt_board_info *out)
{
	unsigned idx;
	char cand[96];

	if (!out)
		return ZMESH_ERR_INVAL;
	memset(out, 0, sizeof(*out));
	(void)snprintf(out->lan_bridge, sizeof(out->lan_bridge), "%s", qwrt_bridge());

	parse_openwrt_release(out);
	(void)read_line_rel("/tmp/sysinfo/board_name", out->board_name, sizeof(out->board_name));
	if (!out->board_name[0])
		(void)read_line_rel("/tmp/sysinfo/model", out->board_name, sizeof(out->board_name));
	(void)read_line_rel("/tmp/sysinfo/qca_board_name", out->qca_board, sizeof(out->qca_board));

	if (strstr(out->qca_board, "sdxpinn") != NULL &&
	    qwrt_path_exists("/var/run/wpad")) {
		(void)snprintf(out->wpad_varrun, sizeof(out->wpad_varrun), "/var/run/wpad");
	} else {
		(void)snprintf(out->wpad_varrun, sizeof(out->wpad_varrun), "/var/run");
	}

	/* FG-QMESH-03: 3-path global wpa_supplicant socket auto-probe */
	(void)snprintf(cand, sizeof(cand), "%s/wpa_supplicantglobal", out->wpad_varrun);
	if (qwrt_path_exists(cand)) {
		copy_trunc(out->wpa_global_ctrl, sizeof(out->wpa_global_ctrl),
			   cand, strlen(cand));
	} else if (qwrt_path_exists("/var/run/wpa_supplicant/global")) {
		(void)snprintf(out->wpa_global_ctrl, sizeof(out->wpa_global_ctrl),
			       "/var/run/wpa_supplicant/global");
	} else {
		copy_trunc(out->wpa_global_ctrl, sizeof(out->wpa_global_ctrl),
			   cand, strlen(cand));
	}

	if (qwrt_path_exists("/etc/wireless/l1profile.dat"))
		(void)snprintf(out->l1profile_path, sizeof(out->l1profile_path),
			       "/etc/wireless/l1profile.dat");
	else if (qwrt_path_exists("/etc/Wireless/l1profile.dat"))
		(void)snprintf(out->l1profile_path, sizeof(out->l1profile_path),
			       "/etc/Wireless/l1profile.dat");

	out->has_cfg80211tool      = qwrt_exec_exists("/usr/sbin/cfg80211tool");
	out->has_cfg80211tool_mesh = qwrt_exec_exists("/usr/sbin/cfg80211tool_mesh");
	out->has_hostapd_cli       = qwrt_exec_exists("/usr/sbin/hostapd_cli");
	out->has_wpa_cli           = qwrt_exec_exists("/usr/sbin/wpa_cli");
	out->has_wifitool          = qwrt_exec_exists("/usr/sbin/wifitool");
	out->has_wlanconfig        = qwrt_exec_exists("/usr/sbin/wlanconfig");
	out->has_iwpriv            = qwrt_exec_exists("/usr/sbin/iwpriv") ||
				     qwrt_exec_exists("/sbin/iwpriv");
	out->has_mwctl             = qwrt_exec_exists("/usr/sbin/mwctl") ||
				     qwrt_exec_exists("/sbin/mwctl");
	out->has_ecm               = qwrt_path_exists("/sys/module/ecm");
	out->has_nss_bridge_mgr    = qwrt_path_exists("/sys/module/qca_nss_bridge_mgr");
	out->has_hyfi_bridge       = qwrt_path_exists("/sys/module/hyfi_bridging");
	out->has_mt7916_ap         = qwrt_path_exists("/sys/module/mt7916_ap");
	out->has_mt_wifi           = (out->l1profile_path[0] != '\0' ||
				      out->has_mt7916_ap ||
				      qwrt_path_exists("/sys/module/mt_wifi_osal") ||
				      qwrt_path_exists("/sys/module/mt_wifi"));
	out->has_mtk_hnat          = (qwrt_path_exists("/sys/module/mtkhnat") ||
				      qwrt_path_exists("/sys/kernel/debug/hnat"));
	out->has_an7581_eth        = qwrt_path_exists("/sys/bus/platform/drivers/an7581-bsp-eth");
	out->has_qmesh             = (qwrt_exec_exists("/usr/sbin/aimesh-controller") ||
				      qwrt_exec_exists("/usr/sbin/aimesh-node") ||
				      qwrt_path_exists("/etc/config/aimesh"));

	for (idx = 0U; idx < 8U; ++idx) {
		char rel[64];
		(void)snprintf(rel, sizeof(rel), "/sys/class/net/wifi%u", idx);
		if (qwrt_path_exists(rel))
			out->qcom_radio_count++;
	}
	out->mtk_radio_count = (uint8_t)load_mtk_l1_slots(out->l1profile_path);
	out->radio_count     = (uint8_t)(out->qcom_radio_count + out->mtk_radio_count);

	if (out->qcom_radio_count > 0U && out->mtk_radio_count > 0U)
		out->family = ZMESH_QWRT_FAM_MIXED;
	else if (out->qcom_radio_count > 0U)
		out->family = ZMESH_QWRT_FAM_QCOM;
	else if (out->mtk_radio_count > 0U)
		out->family = ZMESH_QWRT_FAM_MTK;
	else
		out->family = ZMESH_QWRT_FAM_NONE;

	out->is_qwrt = (strcasecmp(out->distro_id, "QWRT") == 0 ||
			strstr(out->distro_rev, "QSDK") != NULL ||
			qwrt_path_exists("/lib/wifi/qcawificfg80211.sh") ||
			out->has_qmesh ||
			out->radio_count > 0U);
	return (out->radio_count > 0U) ? ZMESH_OK : ZMESH_ERR_NOENT;
}

/* FG-QWRT-012: Discover primary AP VAP belonging to `wifi_name` via `/sys/class/net/<if>/parent` */
static ZMESH_NOINLINE void find_primary_vap_for_wifi(const char *wifi_name,
						     const char *wpad_varrun,
						     unsigned radio_idx,
						     char out_ifname[16])
{
	char net_dir[256];
	char preferred[16];
	char rel_tmp[96];
	char parent_val[24];
	DIR *dir;
	struct dirent *de;

	out_ifname[0] = '\0';
	(void)snprintf(preferred, sizeof(preferred), "ath%u", radio_idx);

	if (!qwrt_path(net_dir, sizeof(net_dir), "/sys/class/net"))
		return;
	dir = opendir(net_dir);
	if (!dir)
		return;

	while ((de = readdir(dir)) != NULL) {
		int n;

		if (de->d_name[0] == '.' || strlen(de->d_name) >= 16U)
			continue;
		n = snprintf(rel_tmp, sizeof(rel_tmp),
			     "/sys/class/net/%s/parent", de->d_name);
		if (n <= 0 || (size_t)n >= sizeof(rel_tmp))
			continue;
		if (!read_line_rel(rel_tmp, parent_val, sizeof(parent_val)))
			continue;
		if (strcmp(parent_val, wifi_name) != 0)
			continue;

		(void)snprintf(rel_tmp, sizeof(rel_tmp),
			       "%.47s/wpa_supplicant-%.15s.lock", wpad_varrun, de->d_name);
		if (qwrt_path_exists(rel_tmp) ||
		    strstr(de->d_name, "bsta") != NULL ||
		    strstr(de->d_name, "sta") != NULL)
			continue;

		if (strcmp(de->d_name, preferred) == 0) {
			(void)snprintf(out_ifname, 16U, "%.15s", de->d_name);
			break;
		}
		if (!out_ifname[0] || strcmp(de->d_name, out_ifname) < 0)
			(void)snprintf(out_ifname, 16U, "%.15s", de->d_name);
	}
	(void)closedir(dir);

	if (!out_ifname[0])
		(void)snprintf(out_ifname, 16U, "%s", preferred);
}

/* FG-QWRT-015: Streaming line-by-line parser for /var/run/hostapd-<if>.conf */
static ZMESH_NOINLINE void parse_hostapd_conf_meta(const char *wpad_varrun,
						   struct zmesh_radio_ir *r)
{
	char rel[112], full[256], line[320];
	FILE *fp;
	int chwidth_code = -1;
	bool has_ht40 = false;

	if (!r || !r->ifname[0])
		return;
	(void)snprintf(rel, sizeof(rel), "/var/run/hostapd-%s.conf", r->ifname);
	if (!qwrt_path_exists(rel))
		(void)snprintf(rel, sizeof(rel), "%s/hostapd-%s.conf", wpad_varrun, r->ifname);
	if (!qwrt_path(full, sizeof(full), rel))
		return;

	fp = fopen(full, "r");
	if (!fp)
		return;
	while (fgets(line, (int)sizeof(line), fp) != NULL) {
		size_t l = strlen(line);
		while (l > 0U && (line[l - 1U] == '\n' || line[l - 1U] == '\r'))
			line[--l] = '\0';
		if (strncmp(line, "ssid=", 5U) == 0) {
			(void)snprintf(r->ssid, sizeof(r->ssid), "%.32s", line + 5);
		} else if (strncmp(line, "channel=", 8U) == 0) {
			int ch = atoi(line + 8);
			if (ch > 0 && ch <= 233)
				r->channel = (uint8_t)ch;
		} else if (strncmp(line, "ctrl_interface=", 15U) == 0) {
			(void)snprintf(r->ctrl_dir, sizeof(r->ctrl_dir), "%.63s", line + 15);
		} else if (strncmp(line, "eht_oper_chwidth=", 17U) == 0 ||
			   strncmp(line, "he_oper_chwidth=", 16U) == 0 ||
			   strncmp(line, "vht_oper_chwidth=", 17U) == 0) {
			const char *eq = strchr(line, '=');
			int c = eq ? atoi(eq + 1) : -1;
			if (c > chwidth_code)
				chwidth_code = c;
		} else if (strncmp(line, "ht_capab=", 9U) == 0) {
			if (strstr(line + 9, "HT40") != NULL)
				has_ht40 = true;
		} else if (strncmp(line, "op_class=", 9U) == 0) {
			int oc = atoi(line + 9);
			if (oc >= 131 && oc <= 137)
				r->band = 2U;
		}
	}
	(void)fclose(fp);

	if (chwidth_code >= 9)
		r->bw_mhz = 320U;
	else if (chwidth_code == 2 || chwidth_code == 3)
		r->bw_mhz = 160U;
	else if (chwidth_code == 1)
		r->bw_mhz = 80U;
	else if (has_ht40)
		r->bw_mhz = 40U;
}

static void pick_dbdc_token(const char *raw, bool band1, char *out, size_t out_sz)
{
	char f0[96], f1[96];

	split_semi_pair(raw, f0, sizeof(f0), f1, sizeof(f1));
	if (band1 && f1[0] != '\0')
		copy_trunc(out, out_sz, f1, strlen(f1));
	else
		copy_trunc(out, out_sz, f0, strlen(f0));
}

/* FG-QMESH-06: Streaming MTK `.dat` profile reader (supports single-file DBDC `Channel=6;36`) */
static ZMESH_NOINLINE void parse_mtk_dat_meta(struct qwrt_mtk_slot *slot,
					      struct zmesh_radio_ir *r)
{
	char full[256], line[256], tok[96];
	FILE *fp;
	int ht_bw = -1, vht_bw = -1, eht_bw = -1, wmode = -1;

	copy_trunc(slot->orig_auth, sizeof(slot->orig_auth), "OPEN", 4U);
	copy_trunc(slot->orig_encr, sizeof(slot->orig_encr), "NONE", 4U);
	slot->orig_psk[0] = '\0';

	if (!slot->prof_path[0] || !qwrt_path(full, sizeof(full), slot->prof_path))
		return;
	fp = fopen(full, "r");
	if (!fp)
		return;

	while (fgets(line, (int)sizeof(line), fp) != NULL) {
		size_t l = strlen(line);
		while (l > 0U && (line[l - 1U] == '\n' || line[l - 1U] == '\r'))
			line[--l] = '\0';

		if (strncmp(line, "SSID1=", 6U) == 0) {
			(void)snprintf(r->ssid, sizeof(r->ssid), "%.32s", line + 6);
		} else if (strncmp(line, "Channel=", 8U) == 0) {
			int ch;
			pick_dbdc_token(line + 8, slot->is_dbdc_band1, tok, sizeof(tok));
			ch = atoi(tok);
			if (ch > 0 && ch <= 233)
				r->channel = (uint8_t)ch;
		} else if (strncmp(line, "WirelessMode=", 13U) == 0) {
			pick_dbdc_token(line + 13, slot->is_dbdc_band1, tok, sizeof(tok));
			wmode = atoi(tok);
		} else if (strncmp(line, "TxStream=", 9U) == 0) {
			int nss;
			pick_dbdc_token(line + 9, slot->is_dbdc_band1, tok, sizeof(tok));
			nss = atoi(tok);
			if (nss >= 1 && nss <= 8)
				r->max_nss = (uint8_t)nss;
		} else if (strncmp(line, "HT_BW=", 6U) == 0) {
			pick_dbdc_token(line + 6, slot->is_dbdc_band1, tok, sizeof(tok));
			ht_bw = atoi(tok);
		} else if (strncmp(line, "VHT_BW=", 7U) == 0) {
			pick_dbdc_token(line + 7, slot->is_dbdc_band1, tok, sizeof(tok));
			vht_bw = atoi(tok);
		} else if (strncmp(line, "EHT_ApBw=", 9U) == 0) {
			pick_dbdc_token(line + 9, slot->is_dbdc_band1, tok, sizeof(tok));
			eht_bw = atoi(tok);
		} else if (strncmp(line, "AuthMode=", 9U) == 0) {
			pick_dbdc_token(line + 9, false, slot->orig_auth, sizeof(slot->orig_auth));
		} else if (strncmp(line, "EncrypType=", 11U) == 0) {
			pick_dbdc_token(line + 11, false, slot->orig_encr, sizeof(slot->orig_encr));
		} else if (strncmp(line, "WPAPSK1=", 8U) == 0) {
			copy_trunc(slot->orig_psk, sizeof(slot->orig_psk),
				   line + 8, strlen(line + 8));
		}
	}
	(void)fclose(fp);

	if (wmode == 18 || wmode == 21 || wmode == 24)
		r->band = 2U;
	else if (r->channel >= 36U || wmode == 2 || wmode == 8 ||
		 wmode == 14 || wmode == 15 || wmode == 17 || wmode == 20)
		r->band = 1U;
	else if (r->channel >= 1U && r->channel <= 14U)
		r->band = 0U;

	if (eht_bw >= 4)
		r->bw_mhz = 320U;
	else if (eht_bw == 3 || vht_bw >= 2)
		r->bw_mhz = 160U;
	else if (eht_bw == 2 || vht_bw == 1)
		r->bw_mhz = 80U;
	else if (ht_bw >= 1)
		r->bw_mhz = 40U;
	else if (ht_bw == 0)
		r->bw_mhz = 20U;
}

static ZMESH_NOINLINE uint8_t probe_5g_subband_from_iw(const char *cfg_phy)
{
	const char *argv[5];
	int ec = 0;
	uint8_t mask = 0U;
	const char *p;

	if (!cfg_phy || !cfg_phy[0] || g_qwrt.dry_run)
		return 0U;
	argv[0] = "iw";
	argv[1] = "phy";
	argv[2] = cfg_phy;
	argv[3] = "info";
	argv[4] = NULL;
	if (qwrt_exec_argv(argv, 1200U, g_qwrt.stdout_scratch,
			   sizeof(g_qwrt.stdout_scratch), &ec) != ZMESH_OK || ec != 0)
		return 0U;

	p = g_qwrt.stdout_scratch;
	while (*p != '\0') {
		const char *eol = strchr(p, '\n');
		size_t llen = eol ? (size_t)(eol - p) : strlen(p);
		char line[160];
		const char *star;

		if (llen >= sizeof(line))
			llen = sizeof(line) - 1U;
		memcpy(line, p, llen);
		line[llen] = '\0';

		star = strchr(line, '*');
		if (star && strstr(star, "MHz") != NULL && strstr(star, "disabled") == NULL) {
			int freq = atoi(star + 1);
			if (freq >= 5170 && freq <= 5330)
				mask |= ZMESH_SUBBAND_5GL;
			else if (freq >= 5490 && freq <= 5895)
				mask |= ZMESH_SUBBAND_5GH;
		}
		if (!eol)
			break;
		p = eol + 1;
	}
	return mask;
}

static ZMESH_NOINLINE void probe_mtk_radios_into(const struct zmesh_qwrt_board_info *bi,
						 struct zmesh_radio_ir *radios,
						 size_t max_radios,
						 size_t *cnt_io,
						 size_t *cnt_5g_io)
{
	size_t s;
	char rel[96], val[96];

	for (s = 0U; s < g_qwrt.mtk_slot_count && *cnt_io < max_radios; ++s) {
		struct qwrt_mtk_slot *slot = &g_qwrt.mtk_slots[s];
		struct zmesh_radio_ir *r = &radios[*cnt_io];

		if (!slot->used || !slot->main_if[0])
			continue;
		memset(r, 0, sizeof(*r));
		(void)snprintf(r->phy_name, sizeof(r->phy_name), "mtk%zu", s);
		(void)snprintf(r->ifname, sizeof(r->ifname), "%s", slot->main_if);
		r->dialect = bi->has_mwctl ?
			     ZMESH_DIALECT_MTWIFI_LOGAN : ZMESH_DIALECT_MTWIFI_JEDI;
		r->max_nss = 2U;
		r->txpower_dbm = 23;
		r->band = (slot->is_dbdc_band1 ||
			   strncmp(slot->main_if, "rax", 3U) == 0 ||
			   strncmp(slot->main_if, "rai", 3U) == 0) ? 1U : 0U;

		parse_mtk_dat_meta(slot, r);
		(void)snprintf(r->ctrl_dir, sizeof(r->ctrl_dir), "%s/hostapd", bi->wpad_varrun);
		parse_hostapd_conf_meta(bi->wpad_varrun, r);

		(void)snprintf(rel, sizeof(rel), "/sys/class/net/%s/address", r->ifname);
		if (read_line_rel(rel, val, sizeof(val)))
			(void)zmesh_parse_mac(val, r->bssid);
		if (zmesh_mac_is_zero(r->bssid)) {
			r->bssid[0] = 0x02U;
			r->bssid[1] = 0x76U;
			r->bssid[2] = 0x15U;
			r->bssid[5] = (uint8_t)(0x10U + s);
		}
		memcpy(r->ruid, r->bssid, 6U);

		if (r->band == 0U) {
			r->subband_mask = ZMESH_SUBBAND_2G;
			if (r->channel == 0U)
				r->channel = 6U;
			if (r->bw_mhz == 0U)
				r->bw_mhz = 40U;
		} else if (r->band == 1U) {
			(*cnt_5g_io)++;
			r->subband_mask = ZMESH_SUBBAND_5GL | ZMESH_SUBBAND_5GH;
			if (r->channel == 0U)
				r->channel = 36U;
			if (r->bw_mhz == 0U)
				r->bw_mhz = (r->max_nss >= 3U ||
					     strstr(slot->chip_id, "7981") != NULL ||
					     strstr(slot->chip_id, "7986") != NULL ||
					     strstr(slot->chip_id, "7916") != NULL) ? 160U : 80U;
		} else {
			r->subband_mask = ZMESH_SUBBAND_6G;
			if (r->channel == 0U)
				r->channel = 37U;
			if (r->bw_mhz == 0U)
				r->bw_mhz = 160U;
		}
		(*cnt_io)++;
	}
}

static ZMESH_NOINLINE zmesh_err_t qwrt_probe_radios(struct zmesh_radio_ir *radios,
						    size_t max_radios,
						    size_t *count_out,
						    char *vendor_out, size_t vendor_sz,
						    char *model_out, size_t model_sz)
{
	struct zmesh_qwrt_board_info bi;
	char rel[96], val[96], cfg_phy[20];
	size_t cnt = 0U, i;
	unsigned idx;
	size_t cnt_2g_multi_nss = 0U, cnt_5g = 0U;

	if (count_out)
		*count_out = 0U;
	if (!radios || max_radios == 0U)
		return ZMESH_ERR_INVAL;
	if (zmesh_qwrt_inspect_board(&bi) != ZMESH_OK)
		return ZMESH_ERR_NOENT;

	if (vendor_out && vendor_sz > 0U) {
		if (bi.family == ZMESH_QWRT_FAM_MTK)
			(void)snprintf(vendor_out, vendor_sz,
				       bi.has_an7581_eth ? "QWRT-Airoha-MTK" : "QWRT-MediaTek");
		else if (bi.family == ZMESH_QWRT_FAM_MIXED)
			(void)snprintf(vendor_out, vendor_sz, "QWRT-Hybrid");
		else
			(void)snprintf(vendor_out, vendor_sz, "QWRT-Qualcomm");
	}
	if (model_out && model_sz > 0U) {
		(void)snprintf(model_out, model_sz, "%s",
			       bi.board_name[0] ? bi.board_name :
			       (bi.distro_rev[0] ? bi.distro_rev : "QWRT-Unified"));
	}

	/* 1. Probe Qualcomm QSDK 12.x wifi0..7 radios */
	for (idx = 0U; idx < 8U && cnt < max_radios; ++idx) {
		struct zmesh_radio_ir *r = &radios[cnt];
		int txc = 2, rxc = 2;

		(void)snprintf(rel, sizeof(rel), "/sys/class/net/wifi%u", idx);
		if (!qwrt_path_exists(rel))
			continue;

		memset(r, 0, sizeof(*r));
		cfg_phy[0] = '\0';
		(void)snprintf(r->phy_name, sizeof(r->phy_name), "wifi%u", idx);
		r->dialect = bi.has_cfg80211tool ?
			     ZMESH_DIALECT_QCAWIFI_CFG80211 : ZMESH_DIALECT_QCAWIFI_WEXT;
		r->txpower_dbm = 23;

		(void)snprintf(rel, sizeof(rel), "/sys/class/net/wifi%u/address", idx);
		if (read_line_rel(rel, val, sizeof(val)))
			(void)zmesh_parse_mac(val, r->ruid);

		(void)snprintf(rel, sizeof(rel), "/sys/class/net/wifi%u/txchains", idx);
		if (read_line_rel(rel, val, sizeof(val)) && atoi(val) > 0)
			txc = atoi(val);
		(void)snprintf(rel, sizeof(rel), "/sys/class/net/wifi%u/rxchains", idx);
		if (read_line_rel(rel, val, sizeof(val)) && atoi(val) > 0)
			rxc = atoi(val);
		r->max_nss = (uint8_t)((txc >= rxc) ? txc : rxc);

		(void)snprintf(rel, sizeof(rel), "/sys/class/net/wifi%u/phy80211/name", idx);
		(void)read_line_rel(rel, cfg_phy, sizeof(cfg_phy));

		(void)snprintf(rel, sizeof(rel), "/sys/class/net/wifi%u/supported_bands", idx);
		if (read_line_rel(rel, val, sizeof(val)) && strncmp(val, "6GHz", 4U) == 0) {
			r->band = 2U;
			r->subband_mask = ZMESH_SUBBAND_6G;
		} else {
			(void)snprintf(rel, sizeof(rel), "/sys/class/net/wifi%u/hwcaps", idx);
			if (read_line_rel(rel, val, sizeof(val))) {
				if (strstr(val, "11a") != NULL || strstr(val, "11/ax") != NULL)
					r->band = 1U;
				else
					r->band = 0U;
			}
		}

		find_primary_vap_for_wifi(r->phy_name, bi.wpad_varrun, idx, r->ifname);

		(void)snprintf(rel, sizeof(rel), "/sys/class/net/%s/address", r->ifname);
		if (read_line_rel(rel, val, sizeof(val)))
			(void)zmesh_parse_mac(val, r->bssid);
		if (zmesh_mac_is_zero(r->ruid) && !zmesh_mac_is_zero(r->bssid))
			memcpy(r->ruid, r->bssid, 6U);
		if (zmesh_mac_is_zero(r->bssid) && !zmesh_mac_is_zero(r->ruid))
			memcpy(r->bssid, r->ruid, 6U);

		(void)snprintf(r->ctrl_dir, sizeof(r->ctrl_dir), "%.40s/hostapd-%.14s",
			       bi.wpad_varrun, r->phy_name);
		parse_hostapd_conf_meta(bi.wpad_varrun, r);

		if (r->bw_mhz == 0U) {
			if (r->band == 2U) {
				(void)snprintf(rel, sizeof(rel),
					       "/sys/class/net/wifi%u/6g_maxchwidth", idx);
				if (read_line_rel(rel, val, sizeof(val)) && atoi(val) >= 20)
					r->bw_mhz = (uint16_t)atoi(val);
				else
					r->bw_mhz = 160U;
			} else if (r->band == 1U) {
				(void)snprintf(rel, sizeof(rel),
					       "/sys/class/net/wifi%u/5g_maxchwidth", idx);
				if (read_line_rel(rel, val, sizeof(val)) && atoi(val) >= 20)
					r->bw_mhz = (uint16_t)atoi(val);
				else {
					(void)snprintf(rel, sizeof(rel),
						       "/sys/class/net/wifi%u/hwmodes", idx);
					if (read_line_rel(rel, val, sizeof(val)) &&
					    strstr(val, "160") != NULL)
						r->bw_mhz = 160U;
					else
						r->bw_mhz = 80U;
				}
			} else {
				r->bw_mhz = (r->max_nss >= 2U) ? 40U : 20U;
			}
		}

		if (r->band == 0U) {
			r->subband_mask = ZMESH_SUBBAND_2G;
			if (r->channel == 0U)
				r->channel = 1U;
			if (r->max_nss >= 2U)
				cnt_2g_multi_nss++;
		} else if (r->band == 1U) {
			cnt_5g++;
			(void)snprintf(rel, sizeof(rel), "/sys/class/net/wifi%u/5g_subband", idx);
			if (read_line_rel(rel, val, sizeof(val))) {
				if (strstr(val, "low") != NULL)
					r->subband_mask |= ZMESH_SUBBAND_5GL;
				if (strstr(val, "high") != NULL)
					r->subband_mask |= ZMESH_SUBBAND_5GH;
			}
			if (r->subband_mask == 0U && cfg_phy[0])
				r->subband_mask = probe_5g_subband_from_iw(cfg_phy);
		} else if (r->channel == 0U) {
			r->channel = 37U;
		}
		cnt++;
	}

	/* 2. Probe MediaTek mtwifi / mt_dbdc / l1profile.dat radios */
	probe_mtk_radios_into(&bi, radios, max_radios, &cnt, &cnt_5g);

	for (i = 0U; i < cnt; ++i) {
		struct zmesh_radio_ir *r = &radios[i];

		if (r->band == 1U && r->subband_mask == 0U) {
			if (cnt_5g >= 2U) {
				if (r->channel >= 36U && r->channel <= 64U)
					r->subband_mask = ZMESH_SUBBAND_5GL;
				else if (r->channel >= 100U)
					r->subband_mask = ZMESH_SUBBAND_5GH;
				else
					r->subband_mask = (i == 0U) ?
						ZMESH_SUBBAND_5GH : ZMESH_SUBBAND_5GL;
			} else {
				r->subband_mask = ZMESH_SUBBAND_5GL | ZMESH_SUBBAND_5GH;
			}
		}
		if (r->band == 1U && r->channel == 0U)
			r->channel = ((r->subband_mask & ZMESH_SUBBAND_5GL) != 0U) ? 36U : 149U;
		if (!is_mtk_dialect(r->dialect) && r->band == 0U &&
		    cnt_2g_multi_nss > 0U && r->max_nss <= 1U && r->bw_mhz <= 20U) {
			r->aux_iot = true;
		}
	}

	if (count_out)
		*count_out = cnt;
	return (cnt > 0U) ? ZMESH_OK : ZMESH_ERR_NOENT;
}

static zmesh_err_t qwrt_probe_single_radio(struct zmesh_radio_ir *out)
{
	size_t cnt = 0U, i;
	zmesh_err_t rc;

	if (!out)
		return ZMESH_ERR_INVAL;
	rc = qwrt_probe_radios(g_qwrt.query_radios, ZMESH_MAX_RADIOS, &cnt,
			       NULL, 0U, NULL, 0U);
	if (rc != ZMESH_OK || cnt == 0U)
		return rc;
	for (i = 0U; i < cnt; ++i) {
		if (!g_qwrt.query_radios[i].aux_iot && g_qwrt.query_radios[i].band == 1U) {
			*out = g_qwrt.query_radios[i];
			return ZMESH_OK;
		}
	}
	*out = g_qwrt.query_radios[0];
	return ZMESH_OK;
}

/* ---------------- Cross-SoC `brforward` Backhaul Truth Detector ---------------- */

static bool str_in_list(const char *s, const char *const list[])
{
	size_t i;

	if (!s || !s[0])
		return false;
	for (i = 0U; list[i] != NULL; ++i) {
		if (strcmp(s, list[i]) == 0)
			return true;
	}
	return false;
}

static ZMESH_NOINLINE bool read_driver_basename_rel(const char *rel, char out_drv[32])
{
	char full[256], target[192];
	ssize_t len;
	const char *base;

	out_drv[0] = '\0';
	if (!qwrt_path(full, sizeof(full), rel))
		return false;
	len = readlink(full, target, sizeof(target) - 1U);
	if (len > 0) {
		target[len] = '\0';
		base = strrchr(target, '/');
		copy_trunc(out_drv, 32U, base ? (base + 1) : target, 31U);
		return (out_drv[0] != '\0');
	}
	if (read_line_rel(rel, target, sizeof(target)) && target[0]) {
		base = strrchr(target, '/');
		copy_trunc(out_drv, 32U, base ? (base + 1) : target, 31U);
		return (out_drv[0] != '\0');
	}
	return false;
}

static ZMESH_NOINLINE bool iface_has_wired_driver(const char *ifname)
{
	char rel[112], net_dir[256], drv[32];
	DIR *dir;
	struct dirent *de;

	(void)snprintf(rel, sizeof(rel), "/sys/class/net/%.15s/device/driver", ifname);
	if (read_driver_basename_rel(rel, drv) && str_in_list(drv, k_wired_eth_drivers))
		return true;

	/* Follow VLAN / DSA lower_<phys> links just like QMesh `aimesh-backhaul-watch` */
	(void)snprintf(rel, sizeof(rel), "/sys/class/net/%.15s", ifname);
	if (!qwrt_path(net_dir, sizeof(net_dir), rel))
		return false;
	dir = opendir(net_dir);
	if (!dir)
		return false;
	while ((de = readdir(dir)) != NULL) {
		if (strncmp(de->d_name, "lower_", 6U) != 0 || !de->d_name[6])
			continue;
		(void)snprintf(rel, sizeof(rel), "/sys/class/net/%.15s/device/driver",
			       de->d_name + 6);
		if (read_driver_basename_rel(rel, drv) && str_in_list(drv, k_wired_eth_drivers)) {
			(void)closedir(dir);
			return true;
		}
	}
	(void)closedir(dir);
	return false;
}

static ZMESH_NOINLINE zmesh_backhaul_tier_t classify_bridge_port(const char *port_if)
{
	char rel[96];

	if (!port_if || !port_if[0])
		return ZMESH_LINK_WIRED;
	if (strncmp(port_if, "apcli", 5U) == 0)
		return ZMESH_LINK_WIFI_MTK_IE;
	if (strncmp(port_if, "meshsta", 7U) == 0 ||
	    strstr(port_if, "bsta") != NULL)
		return ZMESH_LINK_WIFI_4ADDR;

	(void)snprintf(rel, sizeof(rel), "%s/wpa_supplicant-%.15s.lock",
		       g_qwrt.query_bi.wpad_varrun[0] ? g_qwrt.query_bi.wpad_varrun : "/var/run",
		       port_if);
	if (qwrt_path_exists(rel))
		return ZMESH_LINK_WIFI_4ADDR;

	if (iface_has_wired_driver(port_if))
		return ZMESH_LINK_WIRED;

	(void)snprintf(rel, sizeof(rel), "/sys/class/net/%.15s/parent", port_if);
	if (qwrt_path_exists(rel) || strncmp(port_if, "ath", 3U) == 0 ||
	    strncmp(port_if, "wlan", 4U) == 0)
		return ZMESH_LINK_WIFI_4ADDR;
	if (strncmp(port_if, "ra", 2U) == 0)
		return ZMESH_LINK_WIFI_MTK_IE;

	return ZMESH_LINK_WIRED;
}

static ZMESH_NOINLINE bool bridge_port_is_forwarding(const char *br,
						     const char *port_if,
						     uint16_t *port_no_out)
{
	char rel[112], val[32];
	unsigned long pno = 0UL;

	(void)snprintf(rel, sizeof(rel), "/sys/class/net/%.15s/brif/%.15s/port_no",
		       br, port_if);
	if (read_line_rel(rel, val, sizeof(val)))
		pno = strtoul(val, NULL, 0);
	if (port_no_out)
		*port_no_out = (uint16_t)pno;

	(void)snprintf(rel, sizeof(rel), "/sys/class/net/%.15s/carrier", port_if);
	if (read_line_rel(rel, val, sizeof(val)) && atoi(val) == 0)
		return false;

	(void)snprintf(rel, sizeof(rel), "/sys/class/net/%.15s/brif/%.15s/state",
		       br, port_if);
	if (read_line_rel(rel, val, sizeof(val))) {
		int st = atoi(val);
		if (st == 0 || st == 4)
			return false;
	}
	return true;
}

static ZMESH_NOINLINE bool resolve_brif_by_port_no(const char *br,
						   uint16_t fdb_port,
						   char out_if[16])
{
	char rel[96], dir_abs[256];
	DIR *dir;
	struct dirent *de;

	out_if[0] = '\0';
	(void)snprintf(rel, sizeof(rel), "/sys/class/net/%.15s/brif", br);
	if (!qwrt_path(dir_abs, sizeof(dir_abs), rel))
		return false;
	dir = opendir(dir_abs);
	if (!dir)
		return false;

	while ((de = readdir(dir)) != NULL) {
		uint16_t pno = 0U;

		if (de->d_name[0] == '.' || strlen(de->d_name) >= 16U)
			continue;
		if (!bridge_port_is_forwarding(br, de->d_name, &pno))
			continue;
		if (pno == fdb_port) {
			copy_trunc(out_if, 16U, de->d_name, strlen(de->d_name));
			(void)closedir(dir);
			return true;
		}
	}
	(void)closedir(dir);
	return false;
}

/* FG-QMESH-05: Parse 16-byte Linux `struct __fdb_entry` from `/sys/class/net/<br>/brforward` */
ZMESH_NOINLINE zmesh_backhaul_tier_t
zmesh_qwrt_detect_backhaul(const uint8_t ctrl_mac[6], char *uplink_if, size_t if_sz)
{
	const char *br = qwrt_bridge();
	char rel[96], full[256], port_if[16] = "";
	int fd;

	if (uplink_if && if_sz > 0U)
		uplink_if[0] = '\0';

	if (ctrl_mac && !zmesh_mac_is_zero(ctrl_mac)) {
		(void)snprintf(rel, sizeof(rel), "/sys/class/net/%.15s/brforward", br);
		if (qwrt_path(full, sizeof(full), rel) && (fd = open(full, O_RDONLY)) >= 0) {
			ssize_t nr;
			while ((nr = read(fd, g_qwrt.fdb_scratch,
					  sizeof(g_qwrt.fdb_scratch))) >= 16) {
				size_t cnt = (size_t)nr / 16U, k;
				for (k = 0U; k < cnt; ++k) {
					const uint8_t *e = g_qwrt.fdb_scratch + (k * 16U);
					uint16_t pno;

					if (e[7] != 0U)
						continue;
					if (memcmp(e, ctrl_mac, 6U) != 0)
						continue;
					pno = (uint16_t)e[6] | ((uint16_t)e[12] << 8);
					if (pno != 0U &&
					    resolve_brif_by_port_no(br, pno, port_if)) {
						(void)close(fd);
						if (uplink_if && if_sz > 0U)
							copy_trunc(uplink_if, if_sz, port_if,
								   strlen(port_if));
						return classify_bridge_port(port_if);
					}
				}
			}
			(void)close(fd);
		}
	}

	(void)snprintf(rel, sizeof(rel), "/sys/class/net/%.15s/brif", br);
	if (qwrt_path(full, sizeof(full), rel)) {
		DIR *dir = opendir(full);
		if (dir) {
			struct dirent *de;
			char best_wifi[16] = "";
			zmesh_backhaul_tier_t wifi_tier = ZMESH_LINK_WIRED;

			while ((de = readdir(dir)) != NULL) {
				zmesh_backhaul_tier_t t;
				if (de->d_name[0] == '.' || strlen(de->d_name) >= 16U)
					continue;
				if (!bridge_port_is_forwarding(br, de->d_name, NULL))
					continue;
				t = classify_bridge_port(de->d_name);
				if (t == ZMESH_LINK_WIRED && iface_has_wired_driver(de->d_name)) {
					if (uplink_if && if_sz > 0U)
						copy_trunc(uplink_if, if_sz, de->d_name,
							   strlen(de->d_name));
					(void)closedir(dir);
					return ZMESH_LINK_WIRED;
				}
				if ((strncmp(de->d_name, "apcli", 5U) == 0 ||
				     strncmp(de->d_name, "meshsta", 7U) == 0 ||
				     strstr(de->d_name, "bsta") != NULL) && !best_wifi[0]) {
					copy_trunc(best_wifi, sizeof(best_wifi), de->d_name,
						   strlen(de->d_name));
					wifi_tier = t;
				}
			}
			(void)closedir(dir);
			if (best_wifi[0]) {
				if (uplink_if && if_sz > 0U)
					copy_trunc(uplink_if, if_sz, best_wifi, strlen(best_wifi));
				return wifi_tier;
			}
		}
	}
	return ZMESH_LINK_WIRED;
}

/* FG-QMESH-04: PPE-safe wired + wireless backhaul loop reconciler */
ZMESH_NOINLINE zmesh_err_t
zmesh_qwrt_reconcile_backhaul_loop(const uint8_t ctrl_mac[6], char *log_buf, size_t log_sz)
{
	char up_if[16] = "";
	zmesh_backhaul_tier_t tier;
	size_t s, muted = 0U;

	(void)zmesh_qwrt_inspect_board(&g_qwrt.query_bi);
	tier = zmesh_qwrt_detect_backhaul(ctrl_mac, up_if, sizeof(up_if));
	if (tier == ZMESH_LINK_WIRED && up_if[0] != '\0') {
		const char *ctl = g_qwrt.query_bi.has_mwctl ? "mwctl" : "iwpriv";
		for (s = 0U; s < g_qwrt.mtk_slot_count; ++s) {
			char rel[96], cval[16];
			const char *apcli = g_qwrt.mtk_slots[s].apcli_if;
			if (!g_qwrt.mtk_slots[s].used || !apcli[0])
				continue;
			(void)snprintf(rel, sizeof(rel), "/sys/class/net/%s/carrier", apcli);
			if (read_line_rel(rel, cval, sizeof(cval)) && atoi(cval) > 0) {
				(void)exec_mtk_set(ctl, apcli, "ApCliEnable=0");
				muted++;
			}
		}
	}
	if (log_buf && log_sz > 0U) {
		(void)snprintf(log_buf, log_sz,
			       "qwrt backhaul=%u uplink=%s muted_apcli=%zu",
			       (unsigned)tier, up_if[0] ? up_if : "none", muted);
	}
	return ZMESH_OK;
}

/* ---------------- Surgical Preemption (FG-QWRT-007 & FG-QMESH-01) ---------------- */

static bool is_competing_daemon(const char *comm)
{
	if (!comm || !comm[0])
		return false;
	if (str_in_list(comm, k_competing_comms))
		return true;
	/* FG-QMESH-01: /proc/<pid>/comm truncates at 15 chars (`aimesh-controll`, etc.) */
	if (strncmp(comm, "aimesh-", 7U) == 0 &&
	    strncmp(comm, "aimesh-recover", 14U) != 0)
		return true;
	return false;
}

static zmesh_err_t qwrt_preempt(bool restore, char *log_buf, size_t log_sz)
{
	char proc_dir[256];
	DIR *dir;
	struct dirent *de;

	if (restore) {
		size_t i, resumed = 0U;
		for (i = 0U; i < g_qwrt.frozen_count; ++i) {
			int pid = g_qwrt.frozen_pids[i];
			if (pid > 1) {
				if (!g_qwrt.dry_run && !g_qwrt.sysroot[0])
					(void)kill((pid_t)pid, SIGCONT);
				resumed++;
			}
		}
		g_qwrt.frozen_count = 0U;
		if (log_buf && log_sz > 0U)
			(void)snprintf(log_buf, log_sz, "qwrt restored %zu frozen daemons",
				       resumed);
		return ZMESH_OK;
	}

	(void)zmesh_qwrt_inspect_board(&g_qwrt.query_bi);
	if (g_qwrt.query_bi.has_hyfi_bridge) {
		const char *const argv_hy[] = { "hyctl", "detach", qwrt_bridge(), NULL };
		(void)qwrt_exec_argv(argv_hy, 1000U, NULL, 0U, NULL);
	}

	if (!qwrt_path(proc_dir, sizeof(proc_dir), "/proc"))
		return ZMESH_OK;
	dir = opendir(proc_dir);
	if (!dir)
		return ZMESH_OK;

	while ((de = readdir(dir)) != NULL && g_qwrt.frozen_count < QWRT_MAX_FROZEN) {
		char rel_comm[96], comm[48];
		int pid;

		if (!isdigit((unsigned char)de->d_name[0]))
			continue;
		pid = atoi(de->d_name);
		if (pid <= 1)
			continue;
		(void)snprintf(rel_comm, sizeof(rel_comm), "/proc/%d/comm", pid);
		if (!read_line_rel(rel_comm, comm, sizeof(comm)))
			continue;
		if (str_in_list(comm, k_protected_comms) || !is_competing_daemon(comm))
			continue;

		if (!g_qwrt.dry_run && !g_qwrt.sysroot[0]) {
			(void)kill((pid_t)pid, SIGSTOP);
		} else {
			char pid_s[16];
			(void)snprintf(pid_s, sizeof(pid_s), "%d", pid);
			{
				const char *const argv_stop[] = { "kill", "-STOP", pid_s, NULL };
				journal_record_argv(argv_stop);
			}
		}
		g_qwrt.frozen_pids[g_qwrt.frozen_count++] = pid;
	}
	(void)closedir(dir);

	if (log_buf && log_sz > 0U) {
		(void)snprintf(log_buf, log_sz,
			       "qwrt preempt ok (frozen=%zu, ecm_preserved=%s, qmesh=%s)",
			       g_qwrt.frozen_count,
			       g_qwrt.query_bi.has_ecm ? "true" : "false",
			       g_qwrt.query_bi.has_qmesh ? "true" : "false");
	}
	return ZMESH_OK;
}

/* ---------------- 2PC Dead-Man's Switch & Dual-Stack QCOM + MTK Lowering ---------------- */

static bool has_ctrl_chars(const char *s, size_t max_len)
{
	size_t i;

	for (i = 0U; i < max_len && s[i] != '\0'; ++i) {
		uint8_t c = (uint8_t)s[i];
		if (c < 0x20U || c == 0x7FU)
			return true;
	}
	return false;
}

static bool is_64_hex(const char *s)
{
	size_t i;

	if (strlen(s) != 64U)
		return false;
	for (i = 0U; i < 64U; ++i) {
		if (!isxdigit((unsigned char)s[i]))
			return false;
	}
	return true;
}

static bool is_5g_dfs_channel(uint8_t ch)
{
	return (ch >= 52U && ch <= 144U);
}

static bool radio_supports_channel(const struct zmesh_radio_ir *r, uint8_t ch)
{
	if (!r || r->aux_iot || ch == 0U)
		return false;
	if (r->band == 0U)
		return (ch >= 1U && ch <= 14U);
	if (r->band == 1U) {
		if (ch >= 36U && ch <= 64U)
			return ((r->subband_mask & ZMESH_SUBBAND_5GL) != 0U);
		if (ch >= 100U && ch <= 177U)
			return ((r->subband_mask & ZMESH_SUBBAND_5GH) != 0U);
		return false;
	}
	return false;
}

static const char *mtwifi_auth_token(uint8_t akm)
{
	if ((akm & ZMESH_AKM_OPEN) != 0U)
		return "OPEN";
	if ((akm & ZMESH_AKM_OWE) != 0U)
		return "OWE";
	if ((akm & ZMESH_AKM_PSK2_SAE) == ZMESH_AKM_PSK2_SAE)
		return "WPA2PSKWPA3PSK";
	if ((akm & ZMESH_AKM_SAE) != 0U)
		return "WPA3PSK";
	return "WPA2PSK";
}

static const char *mtwifi_encr_token(uint8_t akm)
{
	return ((akm & ZMESH_AKM_OPEN) != 0U) ? "NONE" : "AES";
}

static const struct qwrt_mtk_slot *find_mtk_slot_by_if(const char *ifname)
{
	size_t i;

	if (!ifname || !ifname[0])
		return NULL;
	for (i = 0U; i < g_qwrt.mtk_slot_count; ++i) {
		if (g_qwrt.mtk_slots[i].used &&
		    (strcmp(g_qwrt.mtk_slots[i].main_if, ifname) == 0 ||
		     strcmp(g_qwrt.mtk_slots[i].apcli_if, ifname) == 0))
			return &g_qwrt.mtk_slots[i];
	}
	return NULL;
}

static bool is_managed_hostapd_key(const char *line, bool replace_channel)
{
	static const char *const k_keys[] = {
		"ssid=", "wpa=", "wpa_key_mgmt=", "wpa_pairwise=", "rsn_pairwise=",
		"wpa_passphrase=", "wpa_psk=", "sae_password=", "sae_pwe=",
		"sae_require_mfp=", "ieee80211w=", "bss_transition=",
		"rrm_neighbor_report=", "rrm_beacon_report=",
		"mobility_domain=", "ft_over_ds=", "ft_psk_generate_local=",
		"pmk_r1_push=", "r0kh=", "r1kh=", NULL
	};
	size_t i;

	if (replace_channel && strncmp(line, "channel=", 8U) == 0)
		return true;
	for (i = 0U; k_keys[i] != NULL; ++i) {
		if (strncmp(line, k_keys[i], strlen(k_keys[i])) == 0)
			return true;
	}
	return false;
}

static ZMESH_NOINLINE zmesh_err_t rewrite_hostapd_conf(const char *conf_abs,
						       const struct zmesh_radio_ir *r,
						       const struct zmesh_intent_ir *intent,
						       uint8_t target_ch)
{
	char tmp_abs[256];
	char line[384];
	FILE *in_fp, *out_fp;
	uint8_t akm = intent->akm_mask ? intent->akm_mask : ZMESH_AKM_PSK2_SAE;
	bool raw_hex_psk = is_64_hex(intent->passphrase);
	int n;

	n = snprintf(tmp_abs, sizeof(tmp_abs), "%s.zmesh.tmp", conf_abs);
	if (n <= 0 || (size_t)n >= sizeof(tmp_abs))
		return ZMESH_ERR_NOSPC;

	if (g_qwrt.dry_run) {
		journal_append_str("# patch ");
		journal_append_str(conf_abs);
		journal_append_str("\n");
		return ZMESH_OK;
	}

	in_fp = fopen(conf_abs, "r");
	out_fp = fopen(tmp_abs, "w");
	if (!out_fp) {
		if (in_fp)
			(void)fclose(in_fp);
		return ZMESH_ERR_IO;
	}

	if (in_fp) {
		while (fgets(line, (int)sizeof(line), in_fp) != NULL) {
			if (is_managed_hostapd_key(line, target_ch > 0U))
				continue;
			(void)fputs(line, out_fp);
		}
		(void)fclose(in_fp);
	} else {
		(void)fprintf(out_fp, "driver=nl80211\ninterface=%s\nbridge=%s\nctrl_interface=%s\n",
			      r->ifname, qwrt_bridge(), r->ctrl_dir);
	}

	if (r->band == 2U) {
		if ((akm & ZMESH_AKM_OPEN) != 0U)
			akm = ZMESH_AKM_OWE;
		else if ((akm & (ZMESH_AKM_PSK2 | ZMESH_AKM_SAE)) != 0U)
			akm = ZMESH_AKM_SAE;
	}

	if (target_ch > 0U)
		(void)fprintf(out_fp, "channel=%u\n", (unsigned)target_ch);
	(void)fprintf(out_fp, "ssid=%s\n", intent->ssid);

	if ((akm & ZMESH_AKM_OPEN) != 0U) {
		(void)fprintf(out_fp, "wpa=0\n");
	} else if ((akm & ZMESH_AKM_OWE) != 0U) {
		(void)fprintf(out_fp,
			      "wpa=2\nwpa_key_mgmt=OWE\nwpa_pairwise=CCMP\n"
			      "rsn_pairwise=CCMP\nieee80211w=2\n");
	} else {
		uint16_t mdid = intent->mdid ? intent->mdid : 0x5A4DU;
		bool use_ft = intent->roam_11r && strlen(intent->passphrase) >= 8U;
		bool has_sae = ((akm & ZMESH_AKM_SAE) != 0U);

		if ((akm & ZMESH_AKM_PSK2_SAE) == ZMESH_AKM_PSK2_SAE) {
			(void)fprintf(out_fp,
				      "wpa=2\nwpa_key_mgmt=%s\nwpa_pairwise=CCMP\n"
				      "rsn_pairwise=CCMP\n%s=%s\nsae_password=%s\n"
				      "sae_pwe=2\nieee80211w=1\n",
				      use_ft ? "WPA-PSK FT-PSK SAE FT-SAE" : "WPA-PSK SAE",
				      raw_hex_psk ? "wpa_psk" : "wpa_passphrase",
				      intent->passphrase, intent->passphrase);
		} else if (has_sae) {
			(void)fprintf(out_fp,
				      "wpa=2\nwpa_key_mgmt=%s\nwpa_pairwise=CCMP\n"
				      "rsn_pairwise=CCMP\n%s=%s\nsae_password=%s\n"
				      "sae_pwe=%u\nieee80211w=2\nsae_require_mfp=1\n",
				      use_ft ? "SAE FT-SAE" : "SAE",
				      raw_hex_psk ? "wpa_psk" : "wpa_passphrase",
				      intent->passphrase, intent->passphrase,
				      (r->band == 2U) ? 1U : 2U);
		} else {
			(void)fprintf(out_fp,
				      "wpa=2\nwpa_key_mgmt=%s\nwpa_pairwise=CCMP\n"
				      "rsn_pairwise=CCMP\n%s=%s\nieee80211w=0\n",
				      use_ft ? "WPA-PSK FT-PSK" : "WPA-PSK",
				      raw_hex_psk ? "wpa_psk" : "wpa_passphrase",
				      intent->passphrase);
		}
		if (use_ft) {
			(void)fprintf(out_fp, "mobility_domain=%04x\nft_over_ds=0\n",
				      (unsigned)mdid);
			if (has_sae) {
				char kh[33];
				if (zmesh_derive_ft_kh_key(intent->passphrase, mdid,
							   intent->ssid, kh)) {
					(void)fprintf(out_fp,
						      "ft_psk_generate_local=0\npmk_r1_push=0\n"
						      "r0kh=ff:ff:ff:ff:ff:ff * %s\n"
						      "r1kh=00:00:00:00:00:00 00:00:00:00:00:00 %s\n",
						      kh, kh);
				}
			} else {
				(void)fprintf(out_fp, "ft_psk_generate_local=1\n");
			}
		}
	}

	if (intent->roam_11v)
		(void)fprintf(out_fp, "bss_transition=1\n");
	if (intent->roam_11k)
		(void)fprintf(out_fp, "rrm_neighbor_report=1\nrrm_beacon_report=1\n");

	(void)fflush(out_fp);
	(void)fsync(fileno(out_fp));
	(void)fclose(out_fp);

	if (rename(tmp_abs, conf_abs) != 0) {
		(void)unlink(tmp_abs);
		return ZMESH_ERR_IO;
	}
	return ZMESH_OK;
}

static ZMESH_NOINLINE zmesh_err_t spawn_detached_deadman(const char *arm_script_abs)
{
	pid_t pid;
	int status = 0;

	pid = fork();
	if (pid < 0)
		return ZMESH_ERR_IO;
	if (pid == 0) {
		int devnull;
		pid_t grand;
		char *argv_sh[3];
		char *env_sh[2];

		(void)setsid();
		grand = fork();
		if (grand < 0)
			_exit(127);
		if (grand > 0)
			_exit(0);

		devnull = open("/dev/null", O_RDWR);
		if (devnull >= 0) {
			(void)dup2(devnull, STDIN_FILENO);
			(void)dup2(devnull, STDOUT_FILENO);
			(void)dup2(devnull, STDERR_FILENO);
			if (devnull > 2)
				(void)close(devnull);
		}
		argv_sh[0] = "/bin/sh";
		argv_sh[1] = (char *)(uintptr_t)arm_script_abs;
		argv_sh[2] = NULL;
		env_sh[0]  = "PATH=/usr/sbin:/sbin:/usr/bin:/bin";
		env_sh[1]  = NULL;
		execve("/bin/sh", argv_sh, env_sh);
		_exit(127);
	}
	{
		pid_t wr;
		do {
			wr = waitpid(pid, &status, 0);
		} while (wr < 0 && errno == EINTR);
		return (wr == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0)
			? ZMESH_OK : ZMESH_ERR_IO;
	}
}

static size_t append_sh_sq(char *dst, size_t cap, size_t off, const char *s)
{
	if (!dst || off + 2U >= cap)
		return off;
	dst[off++] = '\'';
	if (s) {
		while (*s != '\0') {
			if (*s == '\'') {
				if (off + 5U >= cap)
					break;
				memcpy(dst + off, "'\\''", 4U);
				off += 4U;
			} else {
				if (off + 2U >= cap)
					break;
				dst[off++] = *s;
			}
			s++;
		}
	}
	if (off + 1U < cap)
		dst[off++] = '\'';
	dst[off] = '\0';
	return off;
}

static size_t append_mtk_iwpriv_set_line(char *dst, size_t cap, size_t off,
					 const char *bin, const char *ifname,
					 const char *key, const char *val)
{
	int n;

	off = append_sh_sq(dst, cap, off, bin);
	n = snprintf(dst + off, cap - off, " ");
	if (n > 0 && off + (size_t)n < cap)
		off += (size_t)n;
	off = append_sh_sq(dst, cap, off, ifname);
	n = snprintf(dst + off, cap - off, " set ");
	if (n > 0 && off + (size_t)n < cap)
		off += (size_t)n;
	if (off + 2U < cap) {
		dst[off++] = '\'';
		n = snprintf(dst + off, cap - off, "%s=", key);
		if (n > 0 && off + (size_t)n < cap)
			off += (size_t)n;
		if (val) {
			while (*val != '\0') {
				if (*val == '\'') {
					if (off + 5U >= cap)
						break;
					memcpy(dst + off, "'\\''", 4U);
					off += 4U;
				} else {
					if (off + 2U >= cap)
						break;
					dst[off++] = *val;
				}
				val++;
			}
		}
		if (off + 1U < cap)
			dst[off++] = '\'';
		dst[off] = '\0';
	}
	n = snprintf(dst + off, cap - off, " >/dev/null 2>&1 || true\n");
	if (n > 0 && off + (size_t)n < cap)
		off += (size_t)n;
	return off;
}

/* FG-QWRT-004 & FG-QMESH-08: Dual-Stack QCOM+MTK Snapshot & Detached setsid() 2PC Rollback */
static ZMESH_NOINLINE zmesh_err_t
prepare_2pc_transaction(uint32_t tx_id,
			uint16_t deadline_sec,
			const struct zmesh_qwrt_board_info *bi,
			const struct zmesh_radio_ir *radios,
			size_t radio_count)
{
	const char *wdir = qwrt_work_dir();
	char tx_dir[160], tmp_path[224], conf_rel[96], conf_abs[256], ctrl_abs[256];
	size_t off = 0U, i;
	int n;

	if (g_qwrt.dry_run)
		return ZMESH_OK;

	mkdir_p_simple(wdir);
	n = snprintf(tx_dir, sizeof(tx_dir), "%s/tx_%u", wdir, (unsigned)tx_id);
	if (n <= 0 || (size_t)n >= sizeof(tx_dir))
		return ZMESH_ERR_NOSPC;
	mkdir_p_simple(tx_dir);

	if (!resolve_bin_path("hostapd_cli", g_qwrt.tx_cli_abs))
		(void)snprintf(g_qwrt.tx_cli_abs, sizeof(g_qwrt.tx_cli_abs), "/usr/sbin/hostapd_cli");
	if (!resolve_bin_path("cfg80211tool", g_qwrt.tx_ctl_abs))
		(void)snprintf(g_qwrt.tx_ctl_abs, sizeof(g_qwrt.tx_ctl_abs), "/usr/sbin/cfg80211tool");
	if (!resolve_bin_path(bi->has_mwctl ? "mwctl" : "iwpriv", g_qwrt.tx_mtk_abs))
		(void)snprintf(g_qwrt.tx_mtk_abs, sizeof(g_qwrt.tx_mtk_abs), "/usr/sbin/iwpriv");

	n = snprintf(g_qwrt.script_scratch, sizeof(g_qwrt.script_scratch),
		     "#!/bin/sh\nset +e\nexport ZMESH_QWRT_ROOT=\"%s\"\n",
		     g_qwrt.sysroot);
	if (n > 0)
		off = (size_t)n;

	for (i = 0U; i < radio_count; ++i) {
		const struct zmesh_radio_ir *r = &radios[i];

		if (r->aux_iot || !r->ifname[0])
			continue;

		(void)snprintf(conf_rel, sizeof(conf_rel), "/var/run/hostapd-%s.conf", r->ifname);
		if (!qwrt_path_exists(conf_rel))
			(void)snprintf(conf_rel, sizeof(conf_rel), "%s/hostapd-%s.conf",
				       bi->wpad_varrun, r->ifname);
		if (qwrt_path(conf_abs, sizeof(conf_abs), conf_rel) &&
		    qwrt_path(ctrl_abs, sizeof(ctrl_abs), r->ctrl_dir) &&
		    access(conf_abs, R_OK) == 0) {
			(void)snprintf(tmp_path, sizeof(tmp_path), "%s/hostapd-%s.conf.bak",
				       tx_dir, r->ifname);
			(void)copy_file_abs(conf_abs, tmp_path, 0600);
			n = snprintf(g_qwrt.script_scratch + off,
				     sizeof(g_qwrt.script_scratch) - off,
				     "cp -f \"%s\" \"%s\" 2>/dev/null\n"
				     "\"%s\" -p \"%s\" -i \"%s\" reload >/dev/null 2>&1 || true\n",
				     tmp_path, conf_abs, g_qwrt.tx_cli_abs, ctrl_abs, r->ifname);
			if (n > 0 && off + (size_t)n < sizeof(g_qwrt.script_scratch))
				off += (size_t)n;
		}

		if (is_mtk_dialect(r->dialect)) {
			const struct qwrt_mtk_slot *ms = find_mtk_slot_by_if(r->ifname);
			const char *oa = (ms && ms->orig_auth[0]) ? ms->orig_auth : "OPEN";
			const char *oe = (ms && ms->orig_encr[0]) ? ms->orig_encr : "NONE";
			const char *op = (ms && ms->orig_psk[0]) ? ms->orig_psk : "";
			const char *os = r->ssid[0] ? r->ssid : "QWRT-MTK";
			char ch_s[16];

			off = append_mtk_iwpriv_set_line(g_qwrt.script_scratch,
							 sizeof(g_qwrt.script_scratch), off,
							 g_qwrt.tx_mtk_abs, r->ifname, "AuthMode", oa);
			off = append_mtk_iwpriv_set_line(g_qwrt.script_scratch,
							 sizeof(g_qwrt.script_scratch), off,
							 g_qwrt.tx_mtk_abs, r->ifname, "EncrypType", oe);
			off = append_mtk_iwpriv_set_line(g_qwrt.script_scratch,
							 sizeof(g_qwrt.script_scratch), off,
							 g_qwrt.tx_mtk_abs, r->ifname, "AccessPolicy", "0");
			off = append_mtk_iwpriv_set_line(g_qwrt.script_scratch,
							 sizeof(g_qwrt.script_scratch), off,
							 g_qwrt.tx_mtk_abs, r->ifname, "ACLClearAll", "1");
			if (op[0] != '\0') {
				off = append_mtk_iwpriv_set_line(g_qwrt.script_scratch,
								 sizeof(g_qwrt.script_scratch), off,
								 g_qwrt.tx_mtk_abs, r->ifname, "WPAPSK", op);
			}
			if (r->channel > 0U) {
				(void)snprintf(ch_s, sizeof(ch_s), "%u", (unsigned)r->channel);
				off = append_mtk_iwpriv_set_line(g_qwrt.script_scratch,
								 sizeof(g_qwrt.script_scratch), off,
								 g_qwrt.tx_mtk_abs, r->ifname, "Channel", ch_s);
			}
			off = append_mtk_iwpriv_set_line(g_qwrt.script_scratch,
							 sizeof(g_qwrt.script_scratch), off,
							 g_qwrt.tx_mtk_abs, r->ifname, "SSID", os);
		} else if (r->channel > 0U && bi->has_cfg80211tool) {
			n = snprintf(g_qwrt.script_scratch + off,
				     sizeof(g_qwrt.script_scratch) - off,
				     "\"%s\" \"%s\" doth_chanswitch %u 3 >/dev/null 2>&1 || true\n"
				     "\"%s\" \"%s\" maccmd 0 >/dev/null 2>&1 || true\n",
				     g_qwrt.tx_ctl_abs, r->ifname, (unsigned)r->channel,
				     g_qwrt.tx_ctl_abs, r->ifname);
			if (n > 0 && off + (size_t)n < sizeof(g_qwrt.script_scratch))
				off += (size_t)n;
		}
	}

	n = snprintf(g_qwrt.script_scratch + off, sizeof(g_qwrt.script_scratch) - off,
		     "echo ROLLED_BACK > \"%s/ROLLED_BACK\"\nexit 0\n", tx_dir);
	if (n > 0 && off + (size_t)n < sizeof(g_qwrt.script_scratch))
		off += (size_t)n;

	(void)snprintf(tmp_path, sizeof(tmp_path), "%s/restore.sh", tx_dir);
	if (write_file_full(tmp_path, g_qwrt.script_scratch, 0700) != 0)
		return ZMESH_ERR_IO;

	(void)snprintf(tmp_path, sizeof(tmp_path), "%s/LAST_TX", wdir);
	(void)write_file_full(tmp_path, tx_dir, 0600);

	if (deadline_sec == ZMESH_QWRT_DEADMAN_DISABLE)
		return ZMESH_OK;

	(void)snprintf(g_qwrt.script_scratch, sizeof(g_qwrt.script_scratch),
		       "#!/bin/sh\n"
		       "TXDIR=\"%s\"\n"
		       "LIMIT=%u\n"
		       "get_up() { if [ -r /proc/uptime ]; then cut -d. -f1 /proc/uptime; else echo 0; fi; }\n"
		       "START=$(get_up)\n"
		       "TICKS=0\n"
		       "while :; do\n"
		       "  [ -f \"$TXDIR/CONFIRMED\" ] && exit 0\n"
		       "  [ -f \"$TXDIR/ROLLED_BACK\" ] && exit 0\n"
		       "  NOW=$(get_up)\n"
		       "  if [ \"$START\" -gt 0 ] && [ \"$NOW\" -ge $((START + LIMIT)) ]; then\n"
		       "    /bin/sh \"$TXDIR/restore.sh\"\n"
		       "    exit 0\n"
		       "  fi\n"
		       "  if [ \"$TICKS\" -ge \"$LIMIT\" ]; then\n"
		       "    /bin/sh \"$TXDIR/restore.sh\"\n"
		       "    exit 0\n"
		       "  fi\n"
		       "  sleep 1\n"
		       "  TICKS=$((TICKS + 1))\n"
		       "done\n",
		       tx_dir, (unsigned)deadline_sec);

	(void)snprintf(tmp_path, sizeof(tmp_path), "%s/rollback-arm.sh", tx_dir);
	if (write_file_full(tmp_path, g_qwrt.script_scratch, 0700) != 0)
		return ZMESH_ERR_IO;
	return spawn_detached_deadman(tmp_path);
}

/* FG-QWRT-003: Dialect-aware QWRT UCI persistence (ONLY when --persist-uci is set) */
static ZMESH_NOINLINE void persist_qwrt_uci_vif(const struct zmesh_radio_ir *r,
						const struct zmesh_intent_ir *intent)
{
	char kv[160];
	uint8_t akm = intent->akm_mask ? intent->akm_mask : ZMESH_AKM_PSK2_SAE;
	const char *vif = r->ifname;

	if (!g_qwrt.persist_uci || !vif[0])
		return;
	if (r->band == 2U && (akm & ZMESH_AKM_PSK2_SAE) == ZMESH_AKM_PSK2_SAE)
		akm = ZMESH_AKM_SAE;

	(void)snprintf(kv, sizeof(kv), "wireless.%s.ssid=%s", vif, intent->ssid);
	exec_uci_op("set", kv);

	if (is_mtk_dialect(r->dialect)) {
		const char *enc = ((akm & ZMESH_AKM_OPEN) != 0U) ? "none" :
				  (((akm & ZMESH_AKM_PSK2_SAE) == ZMESH_AKM_PSK2_SAE) ? "sae-mixed" :
				   (((akm & ZMESH_AKM_SAE) != 0U) ? "sae" : "psk2+ccmp"));
		unsigned pmf = ((akm & ZMESH_AKM_OPEN) != 0U) ? 0U :
			       (((akm & ZMESH_AKM_SAE) != 0U && (akm & ZMESH_AKM_PSK2) == 0U) ? 2U :
				(((akm & ZMESH_AKM_SAE) != 0U) ? 1U : 0U));
		(void)snprintf(kv, sizeof(kv), "wireless.%s.encryption=%s", vif, enc);
		exec_uci_op("set", kv);
		(void)snprintf(kv, sizeof(kv), "wireless.%s.ieee80211w=%u", vif, pmf);
		exec_uci_op("set", kv);
		if ((akm & (ZMESH_AKM_OPEN | ZMESH_AKM_OWE)) == 0U) {
			(void)snprintf(kv, sizeof(kv), "wireless.%s.key=%s", vif, intent->passphrase);
			exec_uci_op("set", kv);
		}
		return;
	}

	if ((akm & ZMESH_AKM_OPEN) != 0U) {
		(void)snprintf(kv, sizeof(kv), "wireless.%s.encryption=none", vif);
		exec_uci_op("set", kv);
		(void)snprintf(kv, sizeof(kv), "wireless.%s.sae", vif);
		exec_uci_op("delete", kv);
	} else if ((akm & ZMESH_AKM_PSK2_SAE) == ZMESH_AKM_PSK2_SAE) {
		(void)snprintf(kv, sizeof(kv), "wireless.%s.encryption=psk2+ccmp", vif);
		exec_uci_op("set", kv);
		(void)snprintf(kv, sizeof(kv), "wireless.%s.sae=1", vif);
		exec_uci_op("set", kv);
		(void)snprintf(kv, sizeof(kv), "wireless.%s.key=%s", vif, intent->passphrase);
		exec_uci_op("set", kv);
		(void)snprintf(kv, sizeof(kv), "wireless.%s.sae_password", vif);
		exec_uci_op("delete", kv);
		(void)snprintf(kv, sizeof(kv), "wireless.%s.sae_password=%s", vif, intent->passphrase);
		exec_uci_op("add_list", kv);
	} else if ((akm & ZMESH_AKM_SAE) != 0U) {
		(void)snprintf(kv, sizeof(kv), "wireless.%s.encryption=ccmp", vif);
		exec_uci_op("set", kv);
		(void)snprintf(kv, sizeof(kv), "wireless.%s.sae=1", vif);
		exec_uci_op("set", kv);
		(void)snprintf(kv, sizeof(kv), "wireless.%s.ieee80211w=2", vif);
		exec_uci_op("set", kv);
		(void)snprintf(kv, sizeof(kv), "wireless.%s.key=%s", vif, intent->passphrase);
		exec_uci_op("set", kv);
		(void)snprintf(kv, sizeof(kv), "wireless.%s.sae_password", vif);
		exec_uci_op("delete", kv);
		(void)snprintf(kv, sizeof(kv), "wireless.%s.sae_password=%s", vif, intent->passphrase);
		exec_uci_op("add_list", kv);
	} else {
		(void)snprintf(kv, sizeof(kv), "wireless.%s.encryption=psk2+ccmp", vif);
		exec_uci_op("set", kv);
		(void)snprintf(kv, sizeof(kv), "wireless.%s.sae", vif);
		exec_uci_op("delete", kv);
		(void)snprintf(kv, sizeof(kv), "wireless.%s.key=%s", vif, intent->passphrase);
		exec_uci_op("set", kv);
	}

	(void)snprintf(kv, sizeof(kv), "wireless.%s.rrm=%u", vif, intent->roam_11k ? 1U : 0U);
	exec_uci_op("set", kv);
	(void)snprintf(kv, sizeof(kv), "wireless.%s.bss_transition=%u", vif, intent->roam_11v ? 1U : 0U);
	exec_uci_op("set", kv);
	(void)snprintf(kv, sizeof(kv), "wireless.%s.wds=1", vif);
	exec_uci_op("set", kv);

	(void)snprintf(kv, sizeof(kv), "wireless.%s.r0kh", vif);
	exec_uci_op("delete", kv);
	(void)snprintf(kv, sizeof(kv), "wireless.%s.r1kh", vif);
	exec_uci_op("delete", kv);
	if (intent->roam_11r && (akm & (ZMESH_AKM_OPEN | ZMESH_AKM_OWE)) == 0U &&
	    strlen(intent->passphrase) >= 8U) {
		uint16_t mdid = intent->mdid ? intent->mdid : 0x5A4DU;
		bool has_sae = ((akm & ZMESH_AKM_SAE) != 0U);
		(void)snprintf(kv, sizeof(kv), "wireless.%s.ieee80211r=1", vif);
		exec_uci_op("set", kv);
		(void)snprintf(kv, sizeof(kv), "wireless.%s.mobility_domain=%04x", vif, (unsigned)mdid);
		exec_uci_op("set", kv);
		(void)snprintf(kv, sizeof(kv), "wireless.%s.ft_over_ds=0", vif);
		exec_uci_op("set", kv);
		(void)snprintf(kv, sizeof(kv), "wireless.%s.ft_psk_generate_local=%u", vif, has_sae ? 0U : 1U);
		exec_uci_op("set", kv);
		if (has_sae) {
			char kh[33];
			if (zmesh_derive_ft_kh_key(intent->passphrase, mdid, intent->ssid, kh)) {
				(void)snprintf(kv, sizeof(kv), "wireless.%s.r0kh=ff:ff:ff:ff:ff:ff,*,%s", vif, kh);
				exec_uci_op("add_list", kv);
				(void)snprintf(kv, sizeof(kv), "wireless.%s.r1kh=00:00:00:00:00:00,00:00:00:00:00:00,%s", vif, kh);
				exec_uci_op("add_list", kv);
			}
		}
	} else {
		(void)snprintf(kv, sizeof(kv), "wireless.%s.ieee80211r=0", vif);
		exec_uci_op("set", kv);
		(void)snprintf(kv, sizeof(kv), "wireless.%s.ft_psk_generate_local", vif);
		exec_uci_op("delete", kv);
	}
}

/* FG-QWRT-001, FG-QWRT-014 & FG-QMESH-11: AF_UNIX fast-path -> hostapd_cli -> global self-heal */
static ZMESH_NOINLINE void
reload_or_reattach_vap(const struct zmesh_qwrt_board_info *bi,
		       const struct zmesh_radio_ir *r,
		       const char *conf_abs,
		       const char *ctrl_abs)
{
	bool ok = false;

	if (hapd_unix_request(ctrl_abs, r->ifname, "RELOAD",
			      g_qwrt.stdout_scratch, sizeof(g_qwrt.stdout_scratch))) {
		ok = (strstr(g_qwrt.stdout_scratch, "OK") != NULL &&
		      strstr(g_qwrt.stdout_scratch, "FAIL") == NULL);
	} else {
		const char *const a_rel[] = {
			"hostapd_cli", "-p", ctrl_abs, "-i", r->ifname, "reload", NULL
		};
		int ec = 0;
		zmesh_err_t rrc = qwrt_exec_argv(a_rel, 2500U, g_qwrt.stdout_scratch,
						 sizeof(g_qwrt.stdout_scratch), &ec);
		ok = (rrc == ZMESH_OK && ec == 0 &&
		      strstr(g_qwrt.stdout_scratch, "OK") != NULL &&
		      strstr(g_qwrt.stdout_scratch, "FAIL") == NULL);
	}

	if (!ok) {
		char glob_rel[96], glob_abs[256], bss_arg[280];
		int bn;

		(void)snprintf(glob_rel, sizeof(glob_rel), "%s/hostapd/global", bi->wpad_varrun);
		if (!qwrt_path(glob_abs, sizeof(glob_abs), glob_rel))
			return;
		bn = snprintf(bss_arg, sizeof(bss_arg), "bss_config=%s:%s", r->ifname, conf_abs);
		if (bn <= 0 || (size_t)bn >= sizeof(bss_arg))
			return;
		{
			const char *const a_rm[] = {
				"wpa_cli", "-g", glob_abs, "raw", "REMOVE", r->ifname, NULL
			};
			const char *const a_add[] = {
				"wpa_cli", "-g", glob_abs, "raw", "ADD", bss_arg, NULL
			};
			(void)qwrt_exec_argv(a_rm, 2000U, NULL, 0U, NULL);
			(void)qwrt_exec_argv(a_add, 2500U, NULL, 0U, NULL);
		}
		exec_bridge_attach_up(r->ifname);
	}
}

/* FG-QMESH-07: Zero-downtime MTK `iwpriv`/`mwctl` hot lowering (`SSID=` committed LAST!) */
static ZMESH_NOINLINE zmesh_err_t
apply_mtk_radio_intent(const struct zmesh_qwrt_board_info *bi,
		       const struct zmesh_radio_ir *r,
		       const struct zmesh_intent_ir *intent,
		       uint8_t akm,
		       uint8_t want_ch,
		       bool do_csa)
{
	const char *ctl = (r->dialect == ZMESH_DIALECT_MTWIFI_LOGAN) ? "mwctl" : "iwpriv";
	char kv[128], conf_rel[96], conf_abs[256], ctrl_abs[256];
	uint8_t eff_akm = akm;
	unsigned pmf;

	if (r->band == 2U) {
		if ((eff_akm & ZMESH_AKM_OPEN) != 0U)
			eff_akm = ZMESH_AKM_OWE;
		else if ((eff_akm & (ZMESH_AKM_PSK2 | ZMESH_AKM_SAE)) != 0U)
			eff_akm = ZMESH_AKM_SAE;
	}
	pmf = ((eff_akm & ZMESH_AKM_OPEN) != 0U) ? 0U :
	      (((eff_akm & (ZMESH_AKM_SAE | ZMESH_AKM_OWE)) != 0U &&
		(eff_akm & ZMESH_AKM_PSK2) == 0U) ? 2U :
	       (((eff_akm & ZMESH_AKM_SAE) != 0U) ? 1U : 0U));

	(void)exec_mtk_set(ctl, r->ifname, "NoForwarding=0");
	(void)exec_mtk_set(ctl, r->ifname, "HideSSID=0");
	(void)exec_mtk_set(ctl, r->ifname, "MwdsEnable=1");
	(void)exec_mtk_set(ctl, r->ifname, intent->roam_11k ? "RrmEnable=1" : "RrmEnable=0");
	(void)exec_mtk_set(ctl, r->ifname,
			   intent->roam_11v ? "BssTransitionManAble=1" : "BssTransitionManAble=0");

	(void)snprintf(kv, sizeof(kv), "AuthMode=%s", mtwifi_auth_token(eff_akm));
	(void)exec_mtk_set(ctl, r->ifname, kv);

	(void)snprintf(kv, sizeof(kv), "EncrypType=%s", mtwifi_encr_token(eff_akm));
	(void)exec_mtk_set(ctl, r->ifname, kv);

	(void)snprintf(kv, sizeof(kv), "IEEE80211W=%u", pmf);
	(void)exec_mtk_set(ctl, r->ifname, kv);

	if ((eff_akm & (ZMESH_AKM_OPEN | ZMESH_AKM_OWE)) == 0U) {
		(void)snprintf(kv, sizeof(kv), "WPAPSK=%s", intent->passphrase);
		(void)exec_mtk_set(ctl, r->ifname, kv);
	}
	if (do_csa && want_ch > 0U) {
		(void)snprintf(kv, sizeof(kv), "Channel=%u", (unsigned)want_ch);
		(void)exec_mtk_set(ctl, r->ifname, kv);
	}

	/* Commit SSID last so Set_SSID_Proc regenerates RSN IE + Beacon atomically */
	(void)snprintf(kv, sizeof(kv), "SSID=%s", intent->ssid);
	(void)exec_mtk_set(ctl, r->ifname, kv);

	(void)snprintf(conf_rel, sizeof(conf_rel), "/var/run/hostapd-%s.conf", r->ifname);
	if (qwrt_path_exists(conf_rel) &&
	    qwrt_path(conf_abs, sizeof(conf_abs), conf_rel) &&
	    qwrt_path(ctrl_abs, sizeof(ctrl_abs), r->ctrl_dir)) {
		if (rewrite_hostapd_conf(conf_abs, r, intent, want_ch) == ZMESH_OK)
			reload_or_reattach_vap(bi, r, conf_abs, ctrl_abs);
	}
	return ZMESH_OK;
}

static uint8_t intent_bands(const struct zmesh_intent_ir *intent)
{
	uint8_t bands = intent->band_mask & 0x07U;

	return bands ? bands : 0x07U;
}

/*
 * Does every band of the intent have this config already? Compared per band:
 * the same config comes for one band, for 2.4G and 5G (WSC M2) or for all.
 */
static bool intent_is_applied(const struct zmesh_intent_ir *intent, uint8_t akm)
{
	uint8_t bands = intent_bands(intent);
	size_t b;

	if ((g_qwrt.last_bands & bands) != bands)
		return false;
	for (b = 0U; b < 3U; ++b) {
		const struct zmesh_intent_ir *l = &g_qwrt.last_band[b];

		if ((bands & (1U << b)) == 0U)
			continue;
		if (strcmp(l->ssid, intent->ssid) != 0 ||
		    strcmp(l->passphrase, intent->passphrase) != 0 ||
		    l->akm_mask != akm ||
		    l->channel_2g != intent->channel_2g ||
		    l->channel_5g != intent->channel_5g ||
		    l->roam_11k != intent->roam_11k ||
		    l->roam_11v != intent->roam_11v ||
		    l->roam_11r != intent->roam_11r ||
		    l->mdid != intent->mdid)
			return false;
	}
	return true;
}

static zmesh_err_t qwrt_confirm_2pc(uint32_t tx_id, char *log_buf, size_t log_sz);
static zmesh_err_t qwrt_rollback(uint32_t tx_id, char *log_buf, size_t log_sz);

/*
 * A radio failed after @updated others got the new config. Go back now and not
 * when the dead-man timer runs out: by then the agent may have asked again and
 * applied the config, and the timer would undo that.
 */
static zmesh_err_t apply_failed(uint32_t tx_id, size_t updated)
{
	if (updated > 0U)
		(void)qwrt_rollback(tx_id, NULL, 0U);
	else
		(void)qwrt_confirm_2pc(tx_id, NULL, 0U); /* nothing changed: only end the timer */
	return ZMESH_ERR_IO;
}

static zmesh_err_t qwrt_apply_intent(const struct zmesh_intent_ir *intent,
				     char *log_buf, size_t log_sz)
{
	struct zmesh_qwrt_board_info *bi = &g_qwrt.apply_bi;
	struct zmesh_radio_ir *radios    = g_qwrt.apply_radios;
	char conf_rel[96], conf_abs[256], ctrl_abs[256], mesh_bin[256];
	size_t rcnt = 0U, i, updated = 0U;
	uint8_t akm;
	uint16_t deadline_s;
	uint32_t tx_id;
	bool need_key;
	zmesh_err_t rc;

	if (!intent || !intent->ssid[0] || strlen(intent->ssid) > 32U ||
	    has_ctrl_chars(intent->ssid, 33U) ||
	    has_ctrl_chars(intent->passphrase, 65U)) {
		if (log_buf && log_sz > 0U)
			(void)snprintf(log_buf, log_sz, "invalid ssid or control characters");
		return ZMESH_ERR_INVAL;
	}

	akm = intent->akm_mask ? intent->akm_mask :
	      (intent->passphrase[0] ? ZMESH_AKM_PSK2_SAE : ZMESH_AKM_OPEN);
	need_key = ((akm & (ZMESH_AKM_OPEN | ZMESH_AKM_OWE)) == 0U);
	if (need_key) {
		size_t plen = strlen(intent->passphrase);
		if (plen < 8U || plen > 64U || (plen == 64U && !is_64_hex(intent->passphrase))) {
			if (log_buf && log_sz > 0U)
				(void)snprintf(log_buf, log_sz, "invalid passphrase length");
			return ZMESH_ERR_INVAL;
		}
	}

	if (!g_qwrt.dry_run && intent_is_applied(intent, akm)) {
		if (log_buf && log_sz > 0U)
			(void)snprintf(log_buf, log_sz, "qwrt intent unchanged (idempotent skip)");
		return ZMESH_OK;
	}

	journal_reset();
	rc = zmesh_qwrt_inspect_board(bi);
	if (rc != ZMESH_OK)
		return rc;
	rc = qwrt_probe_radios(radios, ZMESH_MAX_RADIOS, &rcnt, NULL, 0U, NULL, 0U);
	if (rc != ZMESH_OK || rcnt == 0U)
		return ZMESH_ERR_NOENT;

	{
		size_t matched_radios = 0U;
		for (i = 0U; i < rcnt; ++i) {
			const struct zmesh_radio_ir *r = &radios[i];
			uint8_t band_bit = (r->band <= 2U) ? (uint8_t)(1U << r->band) : 0U;
			if (r->aux_iot || !r->ifname[0])
				continue;
			if (intent->band_mask != 0U && (intent->band_mask & band_bit) == 0U)
				continue;
			matched_radios++;
		}
		if (matched_radios == 0U) {
			if (log_buf && log_sz > 0U)
				(void)snprintf(log_buf, log_sz,
					       "qwrt: no matching radios for band_mask=0x%x",
					       (unsigned)intent->band_mask);
			return ZMESH_ERR_NOENT;
		}
	}

	tx_id = intent->tx_id ? intent->tx_id : (g_qwrt.active_tx_id + 1U);
	if (g_qwrt.deadman_override != 0U)
		deadline_s = g_qwrt.deadman_override;
	else
		deadline_s = is_5g_dfs_channel(intent->channel_5g) ? 110U : 45U;

	rc = prepare_2pc_transaction(tx_id, deadline_s, bi, radios, rcnt);
	if (rc != ZMESH_OK) {
		if (log_buf && log_sz > 0U)
			(void)snprintf(log_buf, log_sz, "qwrt 2PC snapshot failed");
		return rc;
	}
	g_qwrt.active_tx_id = tx_id;

	for (i = 0U; i < rcnt; ++i) {
		const struct zmesh_radio_ir *r = &radios[i];
		uint8_t want_ch = 0U;
		uint8_t band_bit = (r->band <= 2U) ? (uint8_t)(1U << r->band) : 0U;
		bool do_csa = false;

		if (r->aux_iot || !r->ifname[0])
			continue;
		if (intent->band_mask != 0U && (intent->band_mask & band_bit) == 0U)
			continue;

		if (r->band == 0U && radio_supports_channel(r, intent->channel_2g)) {
			want_ch = intent->channel_2g;
			do_csa = (r->channel != 0U && r->channel != want_ch);
		} else if (r->band == 1U && radio_supports_channel(r, intent->channel_5g)) {
			want_ch = intent->channel_5g;
			do_csa = (r->channel != 0U && r->channel != want_ch);
		}

		if (is_mtk_dialect(r->dialect)) {
			if (apply_mtk_radio_intent(bi, r, intent, akm, want_ch, do_csa) != ZMESH_OK)
				return apply_failed(tx_id, updated);
			persist_qwrt_uci_vif(r, intent);
			updated++;
			continue;
		}

		{
			const char *ctl_tool = (r->dialect == ZMESH_DIALECT_QCAWIFI_WEXT) ?
					       "iwpriv" : "cfg80211tool";

			(void)snprintf(conf_rel, sizeof(conf_rel), "/var/run/hostapd-%s.conf", r->ifname);
			if (!qwrt_path_exists(conf_rel))
				(void)snprintf(conf_rel, sizeof(conf_rel), "%s/hostapd-%s.conf",
					       bi->wpad_varrun, r->ifname);
			if (!qwrt_path(conf_abs, sizeof(conf_abs), conf_rel) ||
			    !qwrt_path(ctrl_abs, sizeof(ctrl_abs), r->ctrl_dir))
				continue;

			if (rewrite_hostapd_conf(conf_abs, r, intent, want_ch) != ZMESH_OK)
				return apply_failed(tx_id, updated);

			(void)exec_qca_set(ctl_tool, r->ifname, "wds", "1");
			(void)exec_qca_set(ctl_tool, r->ifname, "rrm", intent->roam_11k ? "1" : "0");
			(void)exec_qca_set(ctl_tool, r->ifname, "wnm", intent->roam_11v ? "1" : "0");

			if ((bi->has_cfg80211tool_mesh || g_qwrt.dry_run) &&
			    qwrt_path(mesh_bin, sizeof(mesh_bin), "/usr/sbin/cfg80211tool_mesh")) {
				(void)exec_qca_set(mesh_bin, r->ifname, "map", "2");
				(void)exec_qca_set(mesh_bin, r->ifname, "MapBSSType", "96");
			}

			reload_or_reattach_vap(bi, r, conf_abs, ctrl_abs);

			if (do_csa) {
				char ch_s[16];
				(void)snprintf(ch_s, sizeof(ch_s), "%u", (unsigned)want_ch);
				{
					const char *const a_csa[] = {
						ctl_tool, r->ifname, "doth_chanswitch", ch_s, "5", NULL
					};
					(void)qwrt_exec_argv(a_csa, 1500U, NULL, 0U, NULL);
				}
			}

			persist_qwrt_uci_vif(r, intent);
			updated++;
		}
	}

	if (g_qwrt.persist_uci && updated > 0U)
		exec_uci_op("commit", "wireless");

	if (!g_qwrt.dry_run && updated > 0U) {
		for (i = 0U; i < 3U; ++i) {
			if ((intent_bands(intent) & (1U << i)) == 0U)
				continue;
			g_qwrt.last_band[i] = *intent;
			g_qwrt.last_band[i].akm_mask = akm;
		}
		g_qwrt.last_bands |= intent_bands(intent);
	}

	if (log_buf && log_sz > 0U) {
		(void)snprintf(log_buf, log_sz,
			       "qwrt(%s) applied ssid='%s' akm=0x%02x radios=%zu tx=%u",
			       zmesh_qwrt_family_str(bi->family), intent->ssid,
			       (unsigned)akm, updated, (unsigned)tx_id);
	}
	return (updated > 0U) ? ZMESH_OK : ZMESH_ERR_NOENT;
}

static ZMESH_NOINLINE bool resolve_tx_dir(uint32_t tx_id, char out_dir[160])
{
	const char *wdir = qwrt_work_dir();
	int n;

	if (tx_id == 0U && g_qwrt.active_tx_id != 0U)
		tx_id = g_qwrt.active_tx_id;
	if (tx_id != 0U) {
		n = snprintf(out_dir, 160U, "%s/tx_%u", wdir, (unsigned)tx_id);
		if (n > 0 && (size_t)n < 160U && access(out_dir, F_OK) == 0)
			return true;
	}
	{
		char last_file[192];
		int fd;
		ssize_t nr;

		n = snprintf(last_file, sizeof(last_file), "%s/LAST_TX", wdir);
		if (n <= 0 || (size_t)n >= sizeof(last_file))
			return false;
		fd = open(last_file, O_RDONLY);
		if (fd < 0)
			return false;
		nr = read(fd, out_dir, 159U);
		(void)close(fd);
		if (nr <= 0)
			return false;
		out_dir[nr] = '\0';
		while (nr > 0 && (out_dir[nr - 1] == '\n' || out_dir[nr - 1] == '\r'))
			out_dir[--nr] = '\0';
		return (access(out_dir, F_OK) == 0);
	}
}

static zmesh_err_t qwrt_confirm_2pc(uint32_t tx_id, char *log_buf, size_t log_sz)
{
	char tx_dir[160], tmp_p[200], fin_p[200];

	if (!resolve_tx_dir(tx_id, tx_dir)) {
		if (log_buf && log_sz > 0U)
			(void)snprintf(log_buf, log_sz, "qwrt no pending 2PC tx");
		return ZMESH_OK;
	}
	(void)snprintf(tmp_p, sizeof(tmp_p), "%s/CONFIRMED.tmp", tx_dir);
	(void)snprintf(fin_p, sizeof(fin_p), "%s/CONFIRMED", tx_dir);
	if (write_file_full(tmp_p, "CONFIRMED\n", 0600) != 0 ||
	    rename(tmp_p, fin_p) != 0)
		return ZMESH_ERR_IO;
	if (log_buf && log_sz > 0U)
		(void)snprintf(log_buf, log_sz, "qwrt confirmed 2PC (%s)", tx_dir);
	return ZMESH_OK;
}

static zmesh_err_t qwrt_rollback(uint32_t tx_id, char *log_buf, size_t log_sz)
{
	char tx_dir[160], restore_sh[200];
	int ec = 0;

	g_qwrt.last_bands = 0U;
	if (!resolve_tx_dir(tx_id, tx_dir)) {
		if (log_buf && log_sz > 0U)
			(void)snprintf(log_buf, log_sz, "qwrt no snapshot for tx=%u",
				       (unsigned)tx_id);
		return ZMESH_ERR_NOENT;
	}
	(void)snprintf(restore_sh, sizeof(restore_sh), "%s/restore.sh", tx_dir);
	{
		const char *const argv_rb[] = { "/bin/sh", restore_sh, NULL };
		zmesh_err_t rc = qwrt_exec_argv(argv_rb, 5000U, NULL, 0U, &ec);
		if (rc != ZMESH_OK)
			return rc;
	}
	if (log_buf && log_sz > 0U)
		(void)snprintf(log_buf, log_sz, "qwrt rolled back (%s)", tx_dir);
	return ZMESH_OK;
}

/* ---------------- 802.11v BTM, 0x8016 Assoc-Ctrl, NSS-ECM & MTK-PPE Flush ---------------- */

static ZMESH_NOINLINE zmesh_dialect_t
resolve_if_dialect_and_ctrl(const char *ifname, char ctrl_abs[256])
{
	size_t rcnt = 0U, i;
	char rel_tmp[96], parent_wifi[24];

	(void)zmesh_qwrt_inspect_board(&g_qwrt.query_bi);
	if (qwrt_probe_radios(g_qwrt.query_radios, ZMESH_MAX_RADIOS, &rcnt,
			      NULL, 0U, NULL, 0U) == ZMESH_OK) {
		for (i = 0U; i < rcnt; ++i) {
			if (strcmp(g_qwrt.query_radios[i].ifname, ifname) == 0) {
				(void)qwrt_path(ctrl_abs, 256U, g_qwrt.query_radios[i].ctrl_dir);
				return g_qwrt.query_radios[i].dialect;
			}
		}
	}
	if (find_mtk_slot_by_if(ifname) != NULL || strncmp(ifname, "ra", 2U) == 0) {
		(void)snprintf(rel_tmp, sizeof(rel_tmp), "%s/hostapd",
			       g_qwrt.query_bi.wpad_varrun);
		(void)qwrt_path(ctrl_abs, 256U, rel_tmp);
		return g_qwrt.query_bi.has_mwctl ?
		       ZMESH_DIALECT_MTWIFI_LOGAN : ZMESH_DIALECT_MTWIFI_JEDI;
	}

	(void)snprintf(rel_tmp, sizeof(rel_tmp), "/sys/class/net/%s/parent", ifname);
	if (read_line_rel(rel_tmp, parent_wifi, sizeof(parent_wifi)) && parent_wifi[0])
		(void)snprintf(rel_tmp, sizeof(rel_tmp), "%s/hostapd-%s",
			       g_qwrt.query_bi.wpad_varrun, parent_wifi);
	else
		(void)snprintf(rel_tmp, sizeof(rel_tmp), "%s/hostapd-wifi0",
			       g_qwrt.query_bi.wpad_varrun);
	(void)qwrt_path(ctrl_abs, 256U, rel_tmp);
	return g_qwrt.query_bi.has_cfg80211tool ?
	       ZMESH_DIALECT_QCAWIFI_CFG80211 : ZMESH_DIALECT_QCAWIFI_WEXT;
}

static size_t qwrt_decode_nr_token(const char *hx, char *out, size_t out_sz)
{
	char b0[3], b1[3], b2[3], b3[3], oc_s[3], ch_s[3], ph_s[3];
	uint32_t info_le;
	int n;

	if (!hx || strlen(hx) < 26U || !out || out_sz < 48U)
		return 0U;
	b0[0] = hx[12]; b0[1] = hx[13]; b0[2] = '\0';
	b1[0] = hx[14]; b1[1] = hx[15]; b1[2] = '\0';
	b2[0] = hx[16]; b2[1] = hx[17]; b2[2] = '\0';
	b3[0] = hx[18]; b3[1] = hx[19]; b3[2] = '\0';
	oc_s[0] = hx[20]; oc_s[1] = hx[21]; oc_s[2] = '\0';
	ch_s[0] = hx[22]; ch_s[1] = hx[23]; ch_s[2] = '\0';
	ph_s[0] = hx[24]; ph_s[1] = hx[25]; ph_s[2] = '\0';
	info_le = (uint32_t)strtoul(b0, NULL, 16) |
		  ((uint32_t)strtoul(b1, NULL, 16) << 8) |
		  ((uint32_t)strtoul(b2, NULL, 16) << 16) |
		  ((uint32_t)strtoul(b3, NULL, 16) << 24);
	n = snprintf(out, out_sz,
		     "neighbor=%c%c:%c%c:%c%c:%c%c:%c%c:%c%c,0x%08x,%lu,%lu,%lu",
		     hx[0], hx[1], hx[2], hx[3], hx[4], hx[5],
		     hx[6], hx[7], hx[8], hx[9], hx[10], hx[11],
		     (unsigned)info_le,
		     strtoul(oc_s, NULL, 16),
		     strtoul(ch_s, NULL, 16),
		     strtoul(ph_s, NULL, 16));
	return (n > 0 && (size_t)n < out_sz) ? (size_t)n : 0U;
}

static zmesh_err_t qwrt_send_btm(const struct zmesh_roam_req_ir *req,
				 char *log_buf, size_t log_sz)
{
	char sta_s[18], dst_s[18], ifn[16], ctrl_abs[256];
	char nbr_tok[3][64];
	uint8_t nbr_cnt = 0U, ci;
	zmesh_dialect_t dialect;
	uint8_t ch, op_class;
	uint16_t timer_tu;
	bool is_soft;
	int ec = 0;

	if (!req || zmesh_mac_is_zero(req->sta_mac))
		return ZMESH_ERR_INVAL;

	is_soft = ((req->steer_flags & ZMESH_STEER_F_SOFT) != 0U) &&
		  ((req->steer_flags & ZMESH_STEER_F_HARD) == 0U);
	(void)snprintf(ifn, sizeof(ifn), "%s",
		       req->ifname[0] ? req->ifname :
		       ((g_qwrt.query_bi.family == ZMESH_QWRT_FAM_MTK) ? "ra0" : "ath0"));
	dialect = resolve_if_dialect_and_ctrl(ifn, ctrl_abs);
	zmesh_format_mac(req->sta_mac, sta_s);
	zmesh_format_mac(req->dst_bssid, dst_s);

	ch = req->dst_channel ? req->dst_channel : 36U;
	op_class = req->dst_op_class ? req->dst_op_class :
		   zmesh_channel_to_opclass_20m(ch, (ch <= 14U) ? 0U : 1U);
	timer_tu = is_soft ? 0U : (req->disassoc_timer ? req->disassoc_timer : 100U);

	for (ci = 0U; ci < req->cand_count && ci < ZMESH_MAX_BTM_CANDS; ++ci) {
		if (qwrt_decode_nr_token(req->cand_nr_hex[ci], nbr_tok[nbr_cnt],
					 sizeof(nbr_tok[0])) > 0U)
			nbr_cnt++;
	}
	if (nbr_cnt == 0U && !zmesh_mac_is_zero(req->dst_bssid)) {
		(void)snprintf(nbr_tok[0], sizeof(nbr_tok[0]),
			       "neighbor=%s,0x1f,%u,%u,9",
			       dst_s, (unsigned)op_class, (unsigned)ch);
		nbr_cnt = 1U;
	}

	if (is_mtk_dialect(dialect)) {
		char conf_rel[96], arg_btm[128];

		(void)snprintf(conf_rel, sizeof(conf_rel), "/var/run/hostapd-%s.conf", ifn);
		if (!qwrt_path_exists(conf_rel)) {
			const char *ctl = (dialect == ZMESH_DIALECT_MTWIFI_LOGAN) ? "mwctl" : "iwpriv";
			const char *key = (dialect == ZMESH_DIALECT_MTWIFI_LOGAN) ?
					  "btm_req" : "wnm_btm_req";
			zmesh_err_t rc;

			(void)snprintf(arg_btm, sizeof(arg_btm), "%s=%s-%s-%u-%u-%u",
				       key, sta_s, dst_s, (unsigned)op_class,
				       (unsigned)ch, (unsigned)timer_tu);
			rc = exec_mtk_set(ctl, ifn, arg_btm);
			if (rc == ZMESH_OK) {
				if (log_buf && log_sz > 0U)
					(void)snprintf(log_buf, log_sz,
						       "qwrt(mtk) BTM via %s (%s -> ch%u)",
						       ctl, ifn, (unsigned)ch);
				return ZMESH_OK;
			}
		}
	}

	{
		char sock_cmd[320];
		size_t spos;
		int sn = snprintf(sock_cmd, sizeof(sock_cmd),
				  "BSS_TM_REQ %s disassoc_imminent=%u abridged=1 pref=1 disassoc_timer=%u",
				  sta_s, is_soft ? 0U : 1U, (unsigned)timer_tu);
		spos = (sn > 0 && (size_t)sn < sizeof(sock_cmd)) ? (size_t)sn : 0U;
		for (ci = 0U; ci < nbr_cnt; ++ci) {
			sn = snprintf(sock_cmd + spos, sizeof(sock_cmd) - spos,
				      " %s", nbr_tok[ci]);
			if (sn > 0 && spos + (size_t)sn < sizeof(sock_cmd))
				spos += (size_t)sn;
		}
		if (hapd_unix_request(ctrl_abs, ifn, sock_cmd,
				      g_qwrt.stdout_scratch, sizeof(g_qwrt.stdout_scratch)) &&
		    strstr(g_qwrt.stdout_scratch, "FAIL") == NULL) {
			if (log_buf && log_sz > 0U)
				(void)snprintf(log_buf, log_sz,
					       "qwrt %s BTM via AF_UNIX hostapd (%s -> ch%u cands=%u)",
					       is_soft ? "soft" : "hard", ifn,
					       (unsigned)ch, (unsigned)nbr_cnt);
			return ZMESH_OK;
		}
	}

	if (g_qwrt.query_bi.has_hostapd_cli || g_qwrt.dry_run) {
		char imm_arg[28], tmr_arg[32];
		const char *argv_btm[16];
		size_t ai = 0U;
		zmesh_err_t rc;

		(void)snprintf(imm_arg, sizeof(imm_arg), "disassoc_imminent=%u",
			       is_soft ? 0U : 1U);
		(void)snprintf(tmr_arg, sizeof(tmr_arg), "disassoc_timer=%u", (unsigned)timer_tu);
		argv_btm[ai++] = "hostapd_cli";
		argv_btm[ai++] = "-p";
		argv_btm[ai++] = ctrl_abs;
		argv_btm[ai++] = "-i";
		argv_btm[ai++] = ifn;
		argv_btm[ai++] = "bss_tm_req";
		argv_btm[ai++] = sta_s;
		for (ci = 0U; ci < nbr_cnt; ++ci)
			argv_btm[ai++] = nbr_tok[ci];
		argv_btm[ai++] = imm_arg;
		argv_btm[ai++] = "abridged=1";
		argv_btm[ai++] = "pref=1";
		argv_btm[ai++] = tmr_arg;
		argv_btm[ai]   = NULL;
		rc = qwrt_exec_argv(argv_btm, 1500U, g_qwrt.stdout_scratch,
				    sizeof(g_qwrt.stdout_scratch), &ec);
		if (rc == ZMESH_OK && ec == 0 &&
		    strstr(g_qwrt.stdout_scratch, "FAIL") == NULL) {
			if (log_buf && log_sz > 0U)
				(void)snprintf(log_buf, log_sz,
					       "qwrt %s BTM via hostapd_cli (%s -> ch%u cands=%u)",
					       is_soft ? "soft" : "hard", ifn,
					       (unsigned)ch, (unsigned)nbr_cnt);
			return ZMESH_OK;
		}
	}

	if (g_qwrt.query_bi.has_wifitool) {
		char ch_s[12], op_s[12];
		zmesh_err_t rc;

		(void)snprintf(ch_s, sizeof(ch_s), "%u", (unsigned)ch);
		(void)snprintf(op_s, sizeof(op_s), "%u", (unsigned)op_class);
		{
			const char *const argv_wt[] = {
				"wifitool", ifn, "sendbstmreq_target", sta_s,
				"1", dst_s, ch_s, op_s, "7", "255", NULL
			};
			rc = qwrt_exec_argv(argv_wt, 1500U, NULL, 0U, &ec);
		}
		if (rc == ZMESH_OK && ec == 0) {
			if (log_buf && log_sz > 0U)
				(void)snprintf(log_buf, log_sz,
					       "qwrt BTM via wifitool (%s -> ch%u)",
					       ifn, (unsigned)ch);
			return ZMESH_OK;
		}
	}
	return ZMESH_ERR_UNSUPPORTED;
}

static zmesh_err_t qwrt_assoc_ctrl(const uint8_t sta_mac[6], const char *ifname,
				   bool block_sta, char *log_buf, size_t log_sz)
{
	char ctrl_abs[256], mac_s[18], arg_acl[64];
	const char *ifn;
	zmesh_dialect_t dialect;
	zmesh_err_t rc;

	if (!sta_mac)
		return ZMESH_ERR_INVAL;
	(void)zmesh_qwrt_inspect_board(&g_qwrt.query_bi);
	ifn = (ifname && ifname[0]) ? ifname :
	      ((g_qwrt.query_bi.family == ZMESH_QWRT_FAM_MTK) ? "ra0" : "ath0");
	dialect = resolve_if_dialect_and_ctrl(ifn, ctrl_abs);
	zmesh_format_mac(sta_mac, mac_s);

	if (is_mtk_dialect(dialect)) {
		const char *ctl = (dialect == ZMESH_DIALECT_MTWIFI_LOGAN) ? "mwctl" : "iwpriv";
		if (block_sta) {
			(void)exec_mtk_set(ctl, ifn, "AccessPolicy=2");
			(void)snprintf(arg_acl, sizeof(arg_acl), "ACLAddEntry=%s", mac_s);
		} else {
			(void)snprintf(arg_acl, sizeof(arg_acl), "ACLDelEntry=%s", mac_s);
		}
		rc = exec_mtk_set(ctl, ifn, arg_acl);
	} else {
		const char *ctl = g_qwrt.query_bi.has_cfg80211tool ? "cfg80211tool" : "iwpriv";
		if (block_sta) {
			(void)exec_qca_set(ctl, ifn, "maccmd", "2");
			rc = exec_qca_set(ctl, ifn, "addmac", mac_s);
		} else {
			rc = exec_qca_set(ctl, ifn, "delmac", mac_s);
		}
	}

	if (log_buf && log_sz > 0U)
		(void)snprintf(log_buf, log_sz, "qwrt assoc_ctrl %s %s on %s",
			       block_sta ? "block" : "unblock", mac_s, ifn);
	return rc;
}

static zmesh_err_t qwrt_flush_sta(const uint8_t sta_mac[6], const char *old_ifname,
				  char *log_buf, size_t log_sz)
{
	char mac_s[18], ctrl_abs[256], ecm_defunct_abs[256];
	const char *ifs[2];
	size_t if_cnt = 0U, i;

	if (!sta_mac)
		return ZMESH_ERR_INVAL;
	(void)zmesh_qwrt_inspect_board(&g_qwrt.query_bi);
	zmesh_format_mac(sta_mac, mac_s);

	if (old_ifname && old_ifname[0]) {
		ifs[if_cnt++] = old_ifname;
	} else if (g_qwrt.query_bi.family == ZMESH_QWRT_FAM_MTK) {
		ifs[if_cnt++] = "ra0";
		ifs[if_cnt++] = "rax0";
	} else {
		ifs[if_cnt++] = "ath0";
		ifs[if_cnt++] = "ath1";
	}

	for (i = 0U; i < if_cnt; ++i) {
		const char *ifn = ifs[i];
		zmesh_dialect_t dialect = resolve_if_dialect_and_ctrl(ifn, ctrl_abs);
		const char *const a_fdb[] = {
			"bridge", "fdb", "del", mac_s, "dev", ifn, "master", NULL
		};
		(void)qwrt_exec_argv(a_fdb, 1000U, NULL, 0U, NULL);

		if (is_mtk_dialect(dialect) || g_qwrt.query_bi.has_mtk_hnat) {
			const char *ctl = (dialect == ZMESH_DIALECT_MTWIFI_LOGAN) ?
					  "mwctl" : "iwpriv";
			(void)exec_mtk_set(ctl, ifn, "hnat_clear=1");
		}
	}

	if (!g_qwrt.dry_run &&
	    qwrt_path(ecm_defunct_abs, sizeof(ecm_defunct_abs),
		      "/sys/kernel/debug/ecm/ecm_db/defunct_all")) {
		int fd = open(ecm_defunct_abs, O_WRONLY);
		if (fd >= 0) {
			(void)write(fd, "1\n", 2U);
			(void)close(fd);
		}
	}

	if (log_buf && log_sz > 0U)
		(void)snprintf(log_buf, log_sz,
			       "qwrt flushed FDB & HW-accel for %s (%s)", mac_s, ifs[0]);
	return ZMESH_OK;
}

/* ---------------- Pure-Integer QSDK `wlanconfig` & MTK `stainfo` Parsers ---------------- */

uint32_t zmesh_qwrt_parse_rate_kbps(const char *token)
{
	uint64_t whole = 0ULL, frac = 0ULL, frac_div = 1ULL;
	const char *p = token;
	char unit = 'M';

	if (!p)
		return 0U;
	while (*p == ' ' || *p == '\t')
		p++;
	if (!isdigit((unsigned char)*p))
		return 0U;
	while (isdigit((unsigned char)*p)) {
		whole = whole * 10ULL + (uint64_t)(*p - '0');
		p++;
	}
	if (*p == '.') {
		p++;
		while (isdigit((unsigned char)*p)) {
			if (frac_div < 1000ULL) {
				frac = frac * 10ULL + (uint64_t)(*p - '0');
				frac_div *= 10ULL;
			}
			p++;
		}
	}
	if (*p != '\0')
		unit = (char)toupper((unsigned char)*p);

	if (unit == 'G')
		return (uint32_t)(whole * 1000000ULL + (frac * 1000000ULL) / frac_div);
	if (unit == 'K')
		return (uint32_t)(whole + (frac / frac_div));
	return (uint32_t)(whole * 1000ULL + (frac * 1000ULL) / frac_div);
}

int8_t zmesh_qwrt_calibrate_rssi(int raw_val, bool has_explicit_neg)
{
	int dbm;

	if (has_explicit_neg || raw_val < 0)
		dbm = raw_val;
	else
		dbm = raw_val - 95;

	if (dbm < -105)
		dbm = -105;
	else if (dbm > -10)
		dbm = -10;
	return (int8_t)dbm;
}

uint8_t zmesh_qwrt_rssi_to_rcpi(int8_t rssi_dbm)
{
	int rcpi;

	if (rssi_dbm <= -110)
		return 0U;
	if (rssi_dbm >= 0)
		return 220U;
	rcpi = ((int)rssi_dbm + 110) * 2;
	return (uint8_t)rcpi;
}

ZMESH_NOINLINE size_t
zmesh_qwrt_parse_wlanconfig_sta(const char *text,
				const char *ifname,
				const uint8_t bssid[6],
				uint8_t band,
				struct zmesh_sta_metric_ir *out,
				size_t max_out)
{
	const char *p = text;
	size_t count = 0U;

	if (!text || !out || max_out == 0U)
		return 0U;

	while (*p != '\0' && count < max_out) {
		const char *eol = strchr(p, '\n');
		size_t llen = eol ? (size_t)(eol - p) : strlen(p);
		char line[256];
		char *toks[8];
		size_t ntok = 0U;
		char *cur;
		uint8_t mac[6];

		if (llen >= sizeof(line))
			llen = sizeof(line) - 1U;
		memcpy(line, p, llen);
		line[llen] = '\0';

		cur = line;
		while (*cur != '\0' && ntok < 8U) {
			while (*cur == ' ' || *cur == '\t')
				cur++;
			if (*cur == '\0')
				break;
			toks[ntok++] = cur;
			while (*cur != '\0' && *cur != ' ' && *cur != '\t')
				cur++;
			if (*cur != '\0')
				*cur++ = '\0';
		}

		if (ntok >= 6U && zmesh_parse_mac(toks[0], mac) && !zmesh_mac_is_zero(mac)) {
			struct zmesh_sta_metric_ir *st = &out[count];
			uint32_t tx_k = zmesh_qwrt_parse_rate_kbps(toks[3]);
			uint32_t rx_k = zmesh_qwrt_parse_rate_kbps(toks[4]);
			bool is_neg = (toks[5][0] == '-');
			int raw_sig = atoi(toks[5]);

			memset(st, 0, sizeof(*st));
			memcpy(st->mac, mac, 6U);
			if (bssid)
				memcpy(st->bssid, bssid, 6U);
			if (ifname && ifname[0])
				(void)snprintf(st->ifname, sizeof(st->ifname), "%s", ifname);
			st->band     = band;
			st->tx_mbps  = (uint16_t)((tx_k + 500U) / 1000U);
			st->rx_mbps  = (uint16_t)((rx_k + 500U) / 1000U);
			if (st->tx_mbps == 0U)
				st->tx_mbps = 1U;
			if (st->rx_mbps == 0U)
				st->rx_mbps = 1U;
			st->rssi_dbm = zmesh_qwrt_calibrate_rssi(raw_sig, is_neg);
			st->rcpi     = zmesh_qwrt_rssi_to_rcpi(st->rssi_dbm);
			st->online_sec = 60U;
			count++;
		}

		if (!eol)
			break;
		p = eol + 1;
	}
	return count;
}

static bool is_phmd_token(const char *t)
{
	return (strncmp(t, "EHT", 3U) == 0 || strncmp(t, "HE", 2U) == 0 ||
		strncmp(t, "VHT", 3U) == 0 || strncmp(t, "HT", 2U) == 0 ||
		strcmp(t, "OFDM") == 0 || strcmp(t, "CCK") == 0);
}

static bool is_explicit_rate_token(const char *t)
{
	size_t l = strlen(t);
	char last;

	if (l < 2U || !isdigit((unsigned char)t[0]))
		return false;
	last = (char)toupper((unsigned char)t[l - 1U]);
	return (last == 'G' || last == 'M' || last == 'K');
}

/* FG-QMESH-09: Closed-source MTK `iwpriv/mwctl <raX> stainfo` multi-antenna parser */
ZMESH_NOINLINE size_t
zmesh_qwrt_parse_mtk_stainfo(const char *text,
			     const char *ifname,
			     const uint8_t bssid[6],
			     uint8_t band,
			     struct zmesh_sta_metric_ir *out,
			     size_t max_out)
{
	const char *p = text;
	size_t count = 0U;

	if (!text || !out || max_out == 0U)
		return 0U;

	while (*p != '\0' && count < max_out) {
		const char *eol = strchr(p, '\n');
		size_t llen = eol ? (size_t)(eol - p) : strlen(p);
		char line[256];
		char *toks[18];
		size_t ntok = 0U, k;
		char *cur;
		uint8_t mac[6];

		if (llen >= sizeof(line))
			llen = sizeof(line) - 1U;
		memcpy(line, p, llen);
		line[llen] = '\0';

		cur = line;
		while (*cur != '\0' && ntok < 18U) {
			while (*cur == ' ' || *cur == '\t' || *cur == '\r')
				cur++;
			if (*cur == '\0')
				break;
			toks[ntok++] = cur;
			while (*cur != '\0' && *cur != ' ' && *cur != '\t' && *cur != '\r')
				cur++;
			if (*cur != '\0')
				*cur++ = '\0';
		}

		if (ntok >= 7U && zmesh_parse_mac(toks[0], mac) && !zmesh_mac_is_zero(mac)) {
			struct zmesh_sta_metric_ir *st = &out[count];
			int8_t best_rssi = -90;
			bool got_chain = false, skip_bw_next = false;
			uint32_t tx_k = 0U, rx_k = 0U;

			for (k = 1U; k < ntok; ++k) {
				const char *tk = toks[k];
				if (!got_chain && strchr(tk, '/') != NULL &&
				    (tk[0] == '-' || isdigit((unsigned char)tk[0]))) {
					const char *rp = tk;
					while (*rp != '\0') {
						char *endp = NULL;
						long rv = strtol(rp, &endp, 10);
						if (endp == rp)
							break;
						if (rv < 0 && rv >= -109) {
							if (!got_chain || (int8_t)rv > best_rssi) {
								best_rssi = (int8_t)rv;
								got_chain = true;
							}
						}
						if (*endp != '/')
							break;
						rp = endp + 1;
					}
					continue;
				}
				if (is_phmd_token(tk)) {
					skip_bw_next = true;
					continue;
				}
				if (skip_bw_next) {
					skip_bw_next = false;
					continue;
				}
				if (k >= 7U && is_explicit_rate_token(tk)) {
					uint32_t rk = zmesh_qwrt_parse_rate_kbps(tk);
					if (tx_k == 0U)
						tx_k = rk;
					else if (rx_k == 0U)
						rx_k = rk;
				}
			}

			if (tx_k == 0U)
				tx_k = (band == 0U) ? 286000U : 866000U;
			if (rx_k == 0U)
				rx_k = tx_k;

			memset(st, 0, sizeof(*st));
			memcpy(st->mac, mac, 6U);
			if (bssid)
				memcpy(st->bssid, bssid, 6U);
			if (ifname && ifname[0])
				(void)snprintf(st->ifname, sizeof(st->ifname), "%s", ifname);
			st->band       = band;
			st->rssi_dbm   = best_rssi;
			st->rcpi       = zmesh_qwrt_rssi_to_rcpi(best_rssi);
			st->tx_mbps    = (uint16_t)((tx_k + 500U) / 1000U);
			st->rx_mbps    = (uint16_t)((rx_k + 500U) / 1000U);
			if (st->tx_mbps == 0U)
				st->tx_mbps = 1U;
			if (st->rx_mbps == 0U)
				st->rx_mbps = 1U;
			st->online_sec = 60U;
			count++;
		}

		if (!eol)
			break;
		p = eol + 1;
	}
	return count;
}

static zmesh_err_t qwrt_collect_stas(struct zmesh_sta_metric_ir *stas,
				     size_t max_stas,
				     size_t *count_out)
{
	size_t rcnt = 0U, total = 0U, i;

	if (count_out)
		*count_out = 0U;
	if (!stas || max_stas == 0U)
		return ZMESH_ERR_INVAL;
	if (zmesh_qwrt_inspect_board(&g_qwrt.query_bi) != ZMESH_OK)
		return ZMESH_OK;
	if (qwrt_probe_radios(g_qwrt.query_radios, ZMESH_MAX_RADIOS, &rcnt,
			      NULL, 0U, NULL, 0U) != ZMESH_OK)
		return ZMESH_OK;

	for (i = 0U; i < rcnt && total < max_stas; ++i) {
		const struct zmesh_radio_ir *r = &g_qwrt.query_radios[i];
		int ec = 0;

		if (r->aux_iot || !r->ifname[0])
			continue;
		if (is_mtk_dialect(r->dialect)) {
			const char *ctl = (r->dialect == ZMESH_DIALECT_MTWIFI_LOGAN) ?
					  "mwctl" : "iwpriv";
			const char *const argv_st[] = { ctl, r->ifname, "stainfo", NULL };
			if ((g_qwrt.query_bi.has_mwctl || g_qwrt.query_bi.has_iwpriv) &&
			    qwrt_exec_argv(argv_st, 1500U, g_qwrt.stdout_scratch,
					   sizeof(g_qwrt.stdout_scratch), &ec) == ZMESH_OK) {
				total += zmesh_qwrt_parse_mtk_stainfo(
					g_qwrt.stdout_scratch, r->ifname, r->bssid,
					r->band, stas + total, max_stas - total);
			}
		} else if (g_qwrt.query_bi.has_wlanconfig) {
			const char *const argv_wl[] = {
				"wlanconfig", r->ifname, "list", "sta", NULL
			};
			if (qwrt_exec_argv(argv_wl, 1500U, g_qwrt.stdout_scratch,
					   sizeof(g_qwrt.stdout_scratch), &ec) == ZMESH_OK) {
				total += zmesh_qwrt_parse_wlanconfig_sta(
					g_qwrt.stdout_scratch, r->ifname, r->bssid,
					r->band, stas + total, max_stas - total);
			}
		}
	}
	if (count_out)
		*count_out = total;
	return ZMESH_OK;
}

/* ---------------- Unified Wireless Backhaul (QCA 4addr bSTA + MTK ApCli MWDS) ---------------- */

static ZMESH_NOINLINE void configure_bsta_bridge_guard(const struct zmesh_qwrt_board_info *bi,
						       const char *bsta_if)
{
	const char *br = qwrt_bridge();
	char rel[112];

	(void)snprintf(rel, sizeof(rel), "/sys/class/net/%.15s/brif/%.15s/path_cost",
		       br, bsta_if);
	if (!write_rel_simple(rel, "1000\n") && qwrt_exec_exists("/usr/sbin/brctl")) {
		const char *const a_cost[] = {
			"brctl", "setpathcost", br, bsta_if, "1000", NULL
		};
		(void)qwrt_exec_argv(a_cost, 1000U, NULL, 0U, NULL);
	}

	/* FG-QMESH-04: Never touch bridge STP/priority on mt7916_ap or an7581-bsp-eth PPE */
	if (!bi->has_mt7916_ap && !bi->has_an7581_eth) {
		(void)snprintf(rel, sizeof(rel), "/sys/class/net/%.15s/bridge/priority", br);
		(void)write_rel_simple(rel, "49152\n");
	}
}

zmesh_err_t zmesh_qwrt_setup_bsta(const char *parent_wifi,
				  const char *bsta_ifname,
				  const char *ssid,
				  const char *passphrase,
				  uint8_t akm_mask,
				  char *log_buf, size_t log_sz)
{
	struct zmesh_qwrt_board_info *bi = &g_qwrt.apply_bi;
	bool use_mtk;

	if (!ssid || !ssid[0] || has_ctrl_chars(ssid, 33U) ||
	    (passphrase && has_ctrl_chars(passphrase, 65U)))
		return ZMESH_ERR_INVAL;
	if (zmesh_qwrt_inspect_board(bi) != ZMESH_OK)
		return ZMESH_ERR_NOENT;

	use_mtk = ((bsta_ifname && strncmp(bsta_ifname, "apcli", 5U) == 0) ||
		   (parent_wifi && (strncmp(parent_wifi, "ra", 2U) == 0 ||
				    strncmp(parent_wifi, "mtk", 3U) == 0)) ||
		   bi->family == ZMESH_QWRT_FAM_MTK);

	if (use_mtk) {
		const char *ctl = bi->has_mwctl ? "mwctl" : "iwpriv";
		const struct qwrt_mtk_slot *ms = find_mtk_slot_by_if(parent_wifi);
		const char *apcli = (bsta_ifname && bsta_ifname[0]) ? bsta_ifname :
				    ((ms && ms->apcli_if[0]) ? ms->apcli_if : "apclix0");
		uint8_t eff_akm = akm_mask ? akm_mask :
				  ((passphrase && passphrase[0]) ? ZMESH_AKM_PSK2_SAE : ZMESH_AKM_OPEN);
		char kv[128];

		(void)exec_mtk_set(ctl, apcli, "ApCliEnable=0");
		(void)exec_mtk_set(ctl, apcli, "MACRepeaterEn=0");
		(void)exec_mtk_set(ctl, apcli, "mwds=1");

		(void)snprintf(kv, sizeof(kv), "ApCliAuthMode=%s", mtwifi_auth_token(eff_akm));
		(void)exec_mtk_set(ctl, apcli, kv);
		(void)snprintf(kv, sizeof(kv), "ApCliEncrypType=%s", mtwifi_encr_token(eff_akm));
		(void)exec_mtk_set(ctl, apcli, kv);
		if ((eff_akm & (ZMESH_AKM_OPEN | ZMESH_AKM_OWE)) == 0U && passphrase && passphrase[0]) {
			(void)snprintf(kv, sizeof(kv), "ApCliWPAPSK=%s", passphrase);
			(void)exec_mtk_set(ctl, apcli, kv);
		}
		(void)snprintf(kv, sizeof(kv), "ApCliSsid=%s", ssid);
		(void)exec_mtk_set(ctl, apcli, kv);
		(void)exec_mtk_set(ctl, apcli, "ApCliEnable=1");
		exec_bridge_attach_up(apcli);
		configure_bsta_bridge_guard(bi, apcli);
		if (log_buf && log_sz > 0U)
			(void)snprintf(log_buf, log_sz, "qwrt(mtk) MWDS ApCli %s attached", apcli);
		return ZMESH_OK;
	}

	{
		const char *wifi = (parent_wifi && parent_wifi[0]) ? parent_wifi : "wifi1";
		const char *bsta = (bsta_ifname && bsta_ifname[0]) ? bsta_ifname : "ath_bsta0";
		const char *ctl  = bi->has_cfg80211tool ? "cfg80211tool" : "iwpriv";
		char rel_tmp[96], cfg_phy[24] = "";
		char conf_abs[256], ctrl_abs[256], glob_abs[256];
		unsigned idx;
		int n;

		/* FG-QMESH-02: Disable QCA same-SSID repeater globally across all wifi0..N */
		for (idx = 0U; idx < 8U; ++idx) {
			char wname[16];
			(void)snprintf(rel_tmp, sizeof(rel_tmp), "/sys/class/net/wifi%u", idx);
			if (!qwrt_path_exists(rel_tmp))
				continue;
			(void)snprintf(wname, sizeof(wname), "wifi%u", idx);
			(void)exec_qca_set(ctl, wname, "samessid_disable", "1");
		}

		{
			const char *const a_cr[] = {
				"wlanconfig", bsta, "create", "wlandev", wifi,
				"wlanmode", "sta", "nosbeacon", "-cfg80211", NULL
			};
			(void)qwrt_exec_argv(a_cr, 2000U, NULL, 0U, NULL);
		}
		(void)snprintf(rel_tmp, sizeof(rel_tmp), "/sys/class/net/%s/phy80211/name", wifi);
		if (read_line_rel(rel_tmp, cfg_phy, sizeof(cfg_phy)) && cfg_phy[0]) {
			const char *const a_iw[] = {
				"iw", "phy", cfg_phy, "interface", "add", bsta, "type", "managed", NULL
			};
			(void)qwrt_exec_argv(a_iw, 1500U, NULL, 0U, NULL);
		}

		(void)exec_qca_set(ctl, bsta, "extap", "0");
		(void)exec_qca_set(ctl, bsta, "wds", "1");
		{
			const char *const a_4a[] = { "iw", bsta, "set", "4addr", "on", NULL };
			(void)qwrt_exec_argv(a_4a, 1000U, NULL, 0U, NULL);
		}

		(void)snprintf(rel_tmp, sizeof(rel_tmp), "/var/run/wpa_supplicant-%s.conf", bsta);
		if (!qwrt_path(conf_abs, sizeof(conf_abs), rel_tmp))
			return ZMESH_ERR_NOSPC;
		(void)snprintf(rel_tmp, sizeof(rel_tmp), "%s/wpa_supplicant-%s", bi->wpad_varrun, bsta);
		if (!qwrt_path(ctrl_abs, sizeof(ctrl_abs), rel_tmp))
			return ZMESH_ERR_NOSPC;
		if (!qwrt_path(glob_abs, sizeof(glob_abs), bi->wpa_global_ctrl))
			return ZMESH_ERR_NOSPC;

		if ((akm_mask & ZMESH_AKM_OPEN) != 0U || !passphrase || !passphrase[0]) {
			n = snprintf(g_qwrt.script_scratch, sizeof(g_qwrt.script_scratch),
				     "ctrl_interface=%s\nnetwork={\n\tssid=\"%s\"\n\tkey_mgmt=NONE\n}\n",
				     ctrl_abs, ssid);
		} else if ((akm_mask & ZMESH_AKM_SAE) != 0U && (akm_mask & ZMESH_AKM_PSK2) == 0U) {
			n = snprintf(g_qwrt.script_scratch, sizeof(g_qwrt.script_scratch),
				     "ctrl_interface=%s\nnetwork={\n\tssid=\"%s\"\n"
				     "\tkey_mgmt=SAE\n\tproto=RSN\n\tpairwise=CCMP\n"
				     "\tsae_password=\"%s\"\n\tieee80211w=2\n}\n",
				     ctrl_abs, ssid, passphrase);
		} else {
			n = snprintf(g_qwrt.script_scratch, sizeof(g_qwrt.script_scratch),
				     "ctrl_interface=%s\nnetwork={\n\tssid=\"%s\"\n"
				     "\tkey_mgmt=%s\n\tproto=RSN\n\tpairwise=CCMP\n"
				     "\tpsk=\"%s\"\n\tsae_password=\"%s\"\n\tieee80211w=1\n}\n",
				     ctrl_abs, ssid,
				     ((akm_mask & ZMESH_AKM_SAE) != 0U) ? "SAE WPA-PSK" : "WPA-PSK",
				     passphrase, passphrase);
		}
		if (n <= 0 || (size_t)n >= sizeof(g_qwrt.script_scratch))
			return ZMESH_ERR_NOSPC;
		if (!g_qwrt.dry_run && write_file_full(conf_abs, g_qwrt.script_scratch, 0600) != 0)
			return ZMESH_ERR_IO;

		{
			const char *const a_rm[] = {
				"wpa_cli", "-g", glob_abs, "interface_remove", bsta, NULL
			};
			const char *const a_add[] = {
				"wpa_cli", "-g", glob_abs, "interface_add", bsta, conf_abs,
				"nl80211", ctrl_abs, "", qwrt_bridge(), NULL
			};
			(void)qwrt_exec_argv(a_rm, 1500U, NULL, 0U, NULL);
			(void)qwrt_exec_argv(a_add, 2500U, NULL, 0U, NULL);
		}
		exec_bridge_attach_up(bsta);
		configure_bsta_bridge_guard(bi, bsta);
		if (log_buf && log_sz > 0U)
			(void)snprintf(log_buf, log_sz,
				       "qwrt(qcom) 4addr bSTA %s attached on %s", bsta, wifi);
		return ZMESH_OK;
	}
}

/* Absorbed from QMesh `qcawificfg80211.sh:7613`: Beacon/ProbeResp Vendor IE injection */
zmesh_err_t zmesh_qwrt_set_vendor_ie(const char *ifname,
				     bool enable,
				     const char *oui_hex6,
				     const char *payload_hex,
				     char *log_buf, size_t log_sz)
{
	const char *oui = (oui_hex6 && strlen(oui_hex6) == 6U) ? oui_hex6 : "025a4d";
	const char *pay = payload_hex ? payload_hex : "0101";
	size_t pay_len  = strlen(pay);
	char len_s[16];
	int ec = 0;
	zmesh_err_t rc;

	if (!ifname || !ifname[0] || (pay_len % 2U) != 0U || pay_len > 128U)
		return ZMESH_ERR_INVAL;
	(void)snprintf(len_s, sizeof(len_s), "%zu", 3U + (pay_len / 2U));
	{
		const char *const argv_vie[] = {
			"wlanconfig", ifname, "vendorie", enable ? "add" : "remove",
			"len", len_s, "oui", oui, "pcap_data", pay,
			"ftype_map", "5", NULL
		};
		rc = qwrt_exec_argv(argv_vie, 1200U, NULL, 0U, &ec);
	}
	if (log_buf && log_sz > 0U)
		(void)snprintf(log_buf, log_sz, "qwrt vendorie %s oui=%s on %s",
			       enable ? "add" : "remove", oui, ifname);
	return (rc == ZMESH_OK && ec == 0) ? ZMESH_OK : ZMESH_ERR_UNSUPPORTED;
}

/* ---------------- Rich Diagnostic JSON Dumper (`--probe`) ---------------- */

static const char *subband_str(uint8_t mask)
{
	if ((mask & ZMESH_SUBBAND_6G) != 0U)
		return "6g";
	if ((mask & (ZMESH_SUBBAND_5GL | ZMESH_SUBBAND_5GH)) ==
	    (ZMESH_SUBBAND_5GL | ZMESH_SUBBAND_5GH))
		return "5g_full";
	if ((mask & ZMESH_SUBBAND_5GH) != 0U)
		return "5g_high";
	if ((mask & ZMESH_SUBBAND_5GL) != 0U)
		return "5g_low";
	return "2g";
}

static const char *backhaul_str(zmesh_backhaul_tier_t t)
{
	switch (t) {
	case ZMESH_LINK_WIFI_4ADDR:  return "wifi_4addr";
	case ZMESH_LINK_WIFI_MTK_IE: return "wifi_apcli";
	case ZMESH_LINK_L2TUN:       return "l2tun";
	default:                     return "wired";
	}
}

size_t zmesh_qwrt_probe_json(char *out, size_t out_sz)
{
	struct zmesh_qwrt_board_info *bi = &g_qwrt.query_bi;
	struct zmesh_radio_ir *radios    = g_qwrt.query_radios;
	const struct zmesh_radio_ir *primary;
	size_t rcnt = 0U, pos = 0U, i;
	char eboard[96], erev[96], up_if[16] = "";
	zmesh_backhaul_tier_t bh_tier;
	int n;

	if (!out || out_sz < 64U)
		return 0U;
	if (zmesh_qwrt_inspect_board(bi) != ZMESH_OK ||
	    qwrt_probe_radios(radios, ZMESH_MAX_RADIOS, &rcnt, NULL, 0U, NULL, 0U) != ZMESH_OK ||
	    rcnt == 0U) {
		n = snprintf(out, out_sz,
			     "{\"ok\":false,\"backend\":\"qwrt\","
			     "\"error\":\"no QWRT QCOM wifi0..N or MTK l1profile/raX radios detected\"}");
		return (n > 0 && (size_t)n < out_sz) ? (size_t)n : 0U;
	}

	primary = &radios[0];
	for (i = 0U; i < rcnt; ++i) {
		if (!radios[i].aux_iot && radios[i].band == 1U) {
			primary = &radios[i];
			break;
		}
	}
	bh_tier = zmesh_qwrt_detect_backhaul(NULL, up_if, sizeof(up_if));

	zmesh_json_escape(eboard, sizeof(eboard), bi->board_name);
	zmesh_json_escape(erev, sizeof(erev), bi->distro_rev);
	n = snprintf(out, out_sz,
		     "{\"ok\":true,\"backend\":\"qwrt\",\"family\":\"%s\","
		     "\"dialect\":\"%s\",\"channel\":%u,\"ifname\":\"%s\","
		     "\"distro\":\"%s\",\"revision\":\"%s\",\"board\":\"%s\","
		     "\"wpad_varrun\":\"%s\",\"wpa_global_ctrl\":\"%s\","
		     "\"backhaul\":\"%s\",\"uplink_if\":\"%s\","
		     "\"has_ecm\":%s,\"has_nss_bridge_mgr\":%s,"
		     "\"has_mt_wifi\":%s,\"has_mt7916_ap\":%s,\"has_mtk_hnat\":%s,"
		     "\"has_an7581_eth\":%s,\"has_qmesh\":%s,"
		     "\"has_cfg80211tool_mesh\":%s,\"radio_count\":%zu,\"radios\":[",
		     zmesh_qwrt_family_str(bi->family),
		     zmesh_dialect_name(primary->dialect),
		     (unsigned)primary->channel, primary->ifname,
		     bi->distro_id[0] ? bi->distro_id : "QWRT", erev, eboard,
		     bi->wpad_varrun, bi->wpa_global_ctrl,
		     backhaul_str(bh_tier), up_if,
		     bi->has_ecm ? "true" : "false",
		     bi->has_nss_bridge_mgr ? "true" : "false",
		     bi->has_mt_wifi ? "true" : "false",
		     bi->has_mt7916_ap ? "true" : "false",
		     bi->has_mtk_hnat ? "true" : "false",
		     bi->has_an7581_eth ? "true" : "false",
		     bi->has_qmesh ? "true" : "false",
		     bi->has_cfg80211tool_mesh ? "true" : "false",
		     rcnt);
	if (n < 0 || (size_t)n >= out_sz - 8U)
		return 0U;
	pos = (size_t)n;

	for (i = 0U; i < rcnt; ++i) {
		const struct zmesh_radio_ir *r = &radios[i];
		char ruid_s[18], bssid_s[18], essid[72], sock_rel[96];
		bool ctrl_ok;

		zmesh_format_mac(r->ruid, ruid_s);
		zmesh_format_mac(r->bssid, bssid_s);
		zmesh_json_escape(essid, sizeof(essid), r->ssid);
		(void)snprintf(sock_rel, sizeof(sock_rel), "%s/%s", r->ctrl_dir, r->ifname);
		ctrl_ok = is_mtk_dialect(r->dialect) ?
			  (bi->has_iwpriv || bi->has_mwctl) :
			  (qwrt_path_exists(sock_rel) || qwrt_path_exists(r->ctrl_dir));

		n = snprintf(out + pos, out_sz - pos,
			     "%s{\"phy\":\"%s\",\"ifname\":\"%s\",\"dialect\":\"%s\","
			     "\"ruid\":\"%s\",\"bssid\":\"%s\",\"subband\":\"%s\","
			     "\"channel\":%u,\"bw_mhz\":%u,\"max_nss\":%u,\"aux_iot\":%s,"
			     "\"ctrl_dir\":\"%s\",\"ctrl_ready\":%s,\"ssid\":\"%s\"}",
			     (i > 0U) ? "," : "", r->phy_name, r->ifname,
			     zmesh_dialect_name(r->dialect),
			     ruid_s, bssid_s, subband_str(r->subband_mask),
			     (unsigned)r->channel, (unsigned)r->bw_mhz,
			     (unsigned)r->max_nss, r->aux_iot ? "true" : "false",
			     r->ctrl_dir, ctrl_ok ? "true" : "false", essid);
		if (n < 0 || (size_t)n >= out_sz - pos - 8U)
			break;
		pos += (size_t)n;
	}
	if (pos + 3U < out_sz) {
		memcpy(out + pos, "]}", 3U);
		pos += 2U;
	}
	return pos;
}

static uint8_t g_qwrt_prev_nr[ZMESH_MAX_RADIOS][ZMESH_MAX_NR_ENTRIES][6];
static uint8_t g_qwrt_prev_nr_cnt[ZMESH_MAX_RADIOS];

static void qwrt_ssid_to_hex(const char *ssid, char *hex_out, size_t hex_cap)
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

static zmesh_err_t qwrt_sync_neighbors(const struct zmesh_nr_entry_ir *entries,
				       size_t count, char *log_buf, size_t log_sz)
{
	size_t rcnt = 0U, r, i, j, applied_vaps = 0U;
	char ctrl_abs[256], cmd[192], bmac[18], hex_ssid[68];

	if (count > 0U && !entries)
		return ZMESH_ERR_INVAL;
	if (qwrt_probe_radios(g_qwrt.query_radios, ZMESH_MAX_RADIOS, &rcnt,
			      NULL, 0U, NULL, 0U) != ZMESH_OK || rcnt == 0U)
		return ZMESH_ERR_NOENT;

	for (r = 0U; r < rcnt && r < ZMESH_MAX_RADIOS; ++r) {
		const struct zmesh_radio_ir *rad = &g_qwrt.query_radios[r];
		uint8_t new_cnt = 0U;

		if (rad->aux_iot || !rad->ifname[0])
			continue;
		(void)resolve_if_dialect_and_ctrl(rad->ifname, ctrl_abs);

		/* Differential REMOVE_NEIGHBOR for stale BSSIDs */
		for (i = 0U; i < g_qwrt_prev_nr_cnt[r]; ++i) {
			bool keep = false;
			for (j = 0U; j < count && j < ZMESH_MAX_NR_ENTRIES; ++j) {
				if (memcmp(g_qwrt_prev_nr[r][i], entries[j].bssid, 6U) == 0 &&
				    (!rad->ssid[0] || strcmp(rad->ssid, entries[j].ssid) == 0)) {
					keep = true;
					break;
				}
			}
			if (!keep) {
				zmesh_format_mac(g_qwrt_prev_nr[r][i], bmac);
				(void)snprintf(cmd, sizeof(cmd), "REMOVE_NEIGHBOR %s", bmac);
				(void)hapd_unix_request(ctrl_abs, rad->ifname, cmd,
							g_qwrt.stdout_scratch,
							sizeof(g_qwrt.stdout_scratch));
			}
		}

		for (j = 0U; j < count && new_cnt < ZMESH_MAX_NR_ENTRIES; ++j) {
			const struct zmesh_nr_entry_ir *e = &entries[j];
			if (!e->nr_hex26[0] || !e->ssid[0])
				continue;
			if (!zmesh_mac_is_zero(rad->bssid) &&
			    memcmp(rad->bssid, e->bssid, 6U) == 0)
				continue;
			if (rad->ssid[0] && strcmp(rad->ssid, e->ssid) != 0)
				continue;

			zmesh_format_mac(e->bssid, bmac);
			qwrt_ssid_to_hex(e->ssid, hex_ssid, sizeof(hex_ssid));
			(void)snprintf(cmd, sizeof(cmd),
				       "SET_NEIGHBOR %s ssid=%s nr=%s",
				       bmac, hex_ssid, e->nr_hex26);
			(void)hapd_unix_request(ctrl_abs, rad->ifname, cmd,
						g_qwrt.stdout_scratch,
						sizeof(g_qwrt.stdout_scratch));
			memcpy(g_qwrt_prev_nr[r][new_cnt++], e->bssid, 6U);
		}
		g_qwrt_prev_nr_cnt[r] = new_cnt;
		applied_vaps++;
	}

	if (log_buf && log_sz > 0U)
		(void)snprintf(log_buf, log_sz, "qwrt: synced %zu neighbors across %zu VAPs",
			       count, applied_vaps);
	return ZMESH_OK;
}

static const struct zmesh_agent_backend_ops g_qwrt_ops = {
	.id              = "qwrt",
	.name            = "QWRT Unified Multi-SoC Wi-Fi Layer (QCOM QSDK12 + MTK mtwifi/DBDC + AN7581)",
	.probe_radio     = qwrt_probe_single_radio,
	.apply_intent    = qwrt_apply_intent,
	.send_btm        = qwrt_send_btm,
	.rollback        = qwrt_rollback,
	.probe_radios    = qwrt_probe_radios,
	.collect_stas    = qwrt_collect_stas,
	.preempt         = qwrt_preempt,
	.confirm_2pc     = qwrt_confirm_2pc,
	.flush_sta       = qwrt_flush_sta,
	.assoc_ctrl      = qwrt_assoc_ctrl,
	.detect_backhaul = zmesh_qwrt_detect_backhaul,
	.sync_neighbors  = qwrt_sync_neighbors
};

const struct zmesh_agent_backend_ops *zmesh_agent_backend_qwrt_ops(void)
{
	return &g_qwrt_ops;
}

/* FG-QMESH-12: Backward-compatible symbol alias for callers expecting qwrt-qcom */
const struct zmesh_agent_backend_ops *zmesh_agent_backend_qwrt_qcom_ops(void)
{
	return &g_qwrt_ops;
}
