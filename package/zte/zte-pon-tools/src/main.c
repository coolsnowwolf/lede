/* SPDX-License-Identifier: GPL-2.0-only */
#include "zte_pond.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define ZTE_PEERS_SYNC_MS	60000ULL
#ifndef ZTE_MGMT_HELPER
#define ZTE_MGMT_HELPER		"/usr/libexec/zte-pon-mgmt"
#endif
/* A MIB reset or a short loss of signal is followed by the same provisioning */
#define ZTE_MGMT_DOWN_HOLD_MS	60000ULL
#define ZTE_MGMT_RETRY_MS	300000ULL
/* "up" again unchanged, to put back what others changed in its sections */
#define ZTE_MGMT_REASSERT_MS	600000ULL
#define ZTE_MGMT_ADDR_POLL_MS	5000ULL

static volatile sig_atomic_t g_stop_flag = 0;
static volatile sig_atomic_t g_reload_flag = 0;

static void on_signal(int sig)
{
	if (sig == SIGHUP)
		g_reload_flag = 1;
	else
		g_stop_flag = 1;
}

static uint64_t epoch_now_ms(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_REALTIME, &ts) != 0)
		return zte_mono_ms();
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static const char *normalize_event_kind(const char *type)
{
	if (!type)
		return "lifecycle";
	if (!strcmp(type, "me332") || !strcmp(type, "security"))
		return "security";
	if (!strcmp(type, "auth") || !strcmp(type, "authentication"))
		return "authentication";
	if (!strcmp(type, "init") || !strcmp(type, "state") ||
	    !strcmp(type, "datapath") || !strcmp(type, "reload"))
		return "lifecycle";
	return type;
}

static void zte_pond_log_event_v(struct zte_pond_ctx *ctx, int prio,
				 const char *type, const char *fmt, va_list ap)
{
	struct zte_pond_event *ev;

	if (!ctx || !type || !fmt)
		return;
	ctx->event_seq++;
	if (ctx->event_seq == 0U)
		ctx->event_seq = 1U;
	ev = &ctx->events[(ctx->event_seq - 1U) % ZTE_MAX_EVENTS];
	ev->seq = ctx->event_seq;
	ev->ts_ms = epoch_now_ms();
	snprintf(ev->type, sizeof(ev->type), "%s", normalize_event_kind(type));

	vsnprintf(ev->detail, sizeof(ev->detail), fmt, ap);

	syslog(prio, "[%s] %s", ev->type, ev->detail);
}

void zte_pond_log_event_prio(struct zte_pond_ctx *ctx, int prio,
			     const char *type, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	zte_pond_log_event_v(ctx, prio, type, fmt, ap);
	va_end(ap);
}

void zte_pond_log_event(struct zte_pond_ctx *ctx, const char *type,
			const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	zte_pond_log_event_v(ctx, LOG_INFO, type, fmt, ap);
	va_end(ap);
}

#ifdef __linux__
#include <net/if.h>
#include <net/if_arp.h>
#endif

#ifndef ZTE_SYSFS_NET
#define ZTE_SYSFS_NET		"/sys/class/net"
#endif

static bool read_live_netdev_mac(const char *ifname, uint8_t mac_out[6])
{
	char path[128], line[64];
	FILE *fp;

	if (!ifname || !*ifname || !mac_out)
		return false;
	snprintf(path, sizeof(path), ZTE_SYSFS_NET "/%s/address", ifname);
	fp = fopen(path, "r");
	if (!fp)
		return false;
	if (fgets(line, sizeof(line), fp) &&
	    zte_parse_mac_str(line, mac_out)) {
		fclose(fp);
		return true;
	}
	fclose(fp);
	return false;
}

static void load_local_mac(struct zte_pond_ctx *ctx)
{
	/*
	 * Always prefer the live kernel netdev MAC (updated by netifd, ip link,
	 * or zte-ponctl) so OMCI ME 134/46/47 and EPON OAM c7/0001 reflect the
	 * actual on-wire MAC address.
	 */
	ctx->local_mac_live = read_live_netdev_mac(ctx->cfg.netdev, ctx->local_mac);
	if (ctx->local_mac_live)
		return;
	if (ctx->cfg.pon_mac_set) {
		memcpy(ctx->local_mac, ctx->cfg.pon_mac_bytes, 6U);
		return;
	}
	if (ctx->fac.mac[0] && zte_parse_mac_str(ctx->fac.mac, ctx->local_mac))
		return;
	ctx->local_mac[0] = 0x02U;
	ctx->local_mac[1] = 0x27U;
	ctx->local_mac[2] = 0x91U;
	ctx->local_mac[3] = 0x33U;
	ctx->local_mac[4] = 0x00U;
	ctx->local_mac[5] = 0x01U;
}

static void fill_cfg_file_stat(const char *path, struct zte_cfg_file_stat *out)
{
	struct stat st;

	memset(out, 0, sizeof(*out));
	if (!path || !*path || stat(path, &st) != 0)
		return;
	out->valid = true;
	out->dev = st.st_dev;
	out->ino = st.st_ino;
	out->mtime_sec = st.st_mtime;
#if defined(__APPLE__)
	out->mtime_nsec = st.st_mtimespec.tv_nsec;
#else
	out->mtime_nsec = st.st_mtim.tv_nsec;
#endif
}

static bool cfg_stat_equal(const struct zte_cfg_file_stat *a,
			   const struct zte_cfg_file_stat *b)
{
	if (a->valid != b->valid)
		return false;
	if (!a->valid)
		return true;
	return a->dev == b->dev && a->ino == b->ino &&
	       a->mtime_sec == b->mtime_sec && a->mtime_nsec == b->mtime_nsec;
}

static void snapshot_uci_mac_state(struct zte_pond_ctx *ctx,
				   const char *pon_cfg_path)
{
	fill_cfg_file_stat(pon_cfg_path ? pon_cfg_path : "/etc/config/pon",
			   &ctx->pon_cfg_stat);
	fill_cfg_file_stat(zte_get_net_cfg_path(), &ctx->net_cfg_stat);
	ctx->prev_uci_mac_set = ctx->cfg.pon_mac_set;
	if (ctx->cfg.pon_mac_set)
		memcpy(ctx->prev_uci_mac, ctx->cfg.pon_mac_bytes, 6U);
	else
		memset(ctx->prev_uci_mac, 0, sizeof(ctx->prev_uci_mac));
}

static void apply_live_iface_mac(const char *ifname, const uint8_t mac[6])
{
#ifdef __linux__
	struct ifreq ifr;
	int sock;

	if (!ifname || !*ifname || !mac)
		return;
	sock = socket(AF_INET, SOCK_DGRAM, 0);
	if (sock < 0)
		return;
	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
	if (ioctl(sock, SIOCGIFHWADDR, &ifr) != 0 ||
	    memcmp(ifr.ifr_hwaddr.sa_data, mac, 6U) != 0) {
		memset(&ifr, 0, sizeof(ifr));
		snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
		ifr.ifr_hwaddr.sa_family = ARPHRD_ETHER;
		memcpy(ifr.ifr_hwaddr.sa_data, mac, 6U);
		(void)ioctl(sock, SIOCSIFHWADDR, &ifr);
	}
	close(sock);
#else
	(void)ifname;
	(void)mac;
#endif
}

static void log_cfg_warnings(struct zte_pond_ctx *ctx)
{
	if (ctx->cfg.enh_psk_invalid)
		zte_pond_log_event_prio(
			ctx, LOG_WARNING, "security",
			"WARNING: invalid enh_sec_psk ignored (use 'sn_sn', 'zero', or 32-char hex); using sn_sn");
	if (ctx->cfg.pon_mac_invalid)
		zte_pond_log_event_prio(
			ctx, LOG_WARNING, "config",
			"WARNING: invalid macaddr ignored (must be unicast XX:XX:XX:XX:XX:XX); using factory MAC");
	if (ctx->cfg.sn_rejected[0])
		zte_pond_log_event_prio(
			ctx, LOG_WARNING, "config",
			"WARNING: %s SN '%s' is not a valid PON SN (4 letters/digits + 8 hex, or 16 hex); OMCI serial falls back to %s SN %s and the driver keeps its previous SN",
			ctx->cfg.sn_rejected_from, ctx->cfg.sn_rejected,
			ctx->cfg.sn_source, ctx->cfg.sn_omci);
	else if (!strcmp(ctx->cfg.sn_source, "mac-derived") ||
		 !strcmp(ctx->cfg.sn_source, "vendor-only"))
		zte_pond_log_event_prio(
			ctx, LOG_NOTICE, "config",
			"No PON SN configured and no factory SN; using %s SN %s",
			ctx->cfg.sn_source, ctx->cfg.sn_omci);
}

static void ensure_parent_dir(const char *path)
{
	char tmp[256];
	char *p;
	size_t n;

	if (!path || !path[0])
		return;
	n = strlen(path);
	if (n >= sizeof(tmp))
		return;
	memcpy(tmp, path, n + 1U);
	p = strrchr(tmp, '/');
	if (!p || p == tmp)
		return;
	*p = '\0';
	for (p = tmp + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			(void)mkdir(tmp, 0755);
			*p = '/';
		}
	}
	(void)mkdir(tmp, 0755);
}

static int open_ipc_server(const char *sock_path, dev_t *out_dev, ino_t *out_ino)
{
	struct sockaddr_un sun;
	struct stat st;
	int fd, fl;

	if (out_dev)
		*out_dev = 0;
	if (out_ino)
		*out_ino = 0;

	ensure_parent_dir(sock_path);
	unlink(sock_path);
	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return -errno;

	fl = fcntl(fd, F_GETFL, 0);
	if (fl >= 0)
		fcntl(fd, F_SETFL, fl | O_NONBLOCK);
	fcntl(fd, F_SETFD, FD_CLOEXEC);

	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	snprintf(sun.sun_path, sizeof(sun.sun_path), "%s", sock_path);

	if (bind(fd, (struct sockaddr *)&sun, sizeof(sun)) < 0) {
		int err = -errno;

		close(fd);
		return err;
	}
	chmod(sock_path, 0600);
	if (listen(fd, 8) < 0) {
		int err = -errno;

		close(fd);
		unlink(sock_path);
		return err;
	}
	if (stat(sock_path, &st) == 0) {
		if (out_dev)
			*out_dev = st.st_dev;
		if (out_ino)
			*out_ino = st.st_ino;
	}
	return fd;
}

static void ensure_ipc_server_alive(struct zte_pond_ctx *ctx,
				    const char *sock_path, uint64_t now_ms)
{
	struct stat st;
	bool need_rebind = false;

	if (now_ms < ctx->next_sock_check_ms)
		return;
	ctx->next_sock_check_ms = now_ms + 2000ULL;

	if (ctx->sock_fd < 0) {
		need_rebind = true;
	} else if (stat(sock_path, &st) != 0 ||
		   (ctx->sock_ino != 0 &&
		    (st.st_dev != ctx->sock_dev || st.st_ino != ctx->sock_ino))) {
		need_rebind = true;
	}
	if (!need_rebind)
		return;

	if (ctx->sock_fd >= 0) {
		close(ctx->sock_fd);
		ctx->sock_fd = -1;
	}
	ctx->sock_fd = open_ipc_server(sock_path, &ctx->sock_dev, &ctx->sock_ino);
	if (ctx->sock_fd >= 0)
		zte_pond_log_event(ctx, "init", "IPC socket %s ready", sock_path);
}

static void push_auth_state_to_kernel(struct zte_pond_ctx *ctx)
{
	uint32_t st;

	if (!ctx->auth_status_dirty || ctx->pon_fd < 0)
		return;
	ctx->auth_status_dirty = false;
	st = (ctx->auth_status >= 0) ? (uint32_t)ctx->auth_status : 0xffU;
	(void)ioctl(ctx->pon_fd, ZTE_PON_IOC_SET_AUTH_STATE, &st);
}

static bool mgmt_state_equal(const struct zte_mgmt_state *a,
			     const struct zte_mgmt_state *b)
{
	if (a->mode != b->mode)
		return false;
	if (a->mode == ZTE_MGMT_NONE)
		return true;
	return a->vid == b->vid && a->iphost_eid == b->iphost_eid &&
	       a->trusted == b->trusted &&
	       memcmp(a->ip, b->ip, 4) == 0 &&
	       memcmp(a->mask, b->mask, 4) == 0 &&
	       memcmp(a->gw, b->gw, 4) == 0;
}

static void fmt_ipv4(const uint8_t a[4], char *buf, size_t sz)
{
	snprintf(buf, sz, "%u.%u.%u.%u", (unsigned int)a[0], (unsigned int)a[1],
		 (unsigned int)a[2], (unsigned int)a[3]);
}

/*
 * Run the helper for @st without waiting for it. One run at a time:
 * the next one starts after this one was reaped, so runs keep their order.
 */
static bool mgmt_spawn_helper(struct zte_pond_ctx *ctx,
			      const struct zte_mgmt_state *st)
{
	static const uint8_t zero4[4];
	char vid[8], ip[16], mask[16], gw[16];
	pid_t pid;

	snprintf(vid, sizeof(vid), "%u", (unsigned int)st->vid);
	fmt_ipv4(st->ip, ip, sizeof(ip));
	fmt_ipv4(st->mask, mask, sizeof(mask));
	fmt_ipv4(st->gw, gw, sizeof(gw));

	pid = fork();
	if (pid < 0)
		return false;
	if (pid == 0) {
		int fd;

		for (fd = 3; fd < 1024; fd++)
			close(fd);
		signal(SIGPIPE, SIG_DFL);
		setenv("PON_IFNAME", ctx->cfg.netdev[0] ? ctx->cfg.netdev : "pon", 1);
		setenv("MGMT_TRUST", st->trusted ? "trusted" : "untrusted", 1);
		if (st->mode == ZTE_MGMT_DHCP)
			execl(ZTE_MGMT_HELPER, "zte-pon-mgmt", "up", vid, "dhcp",
			      (char *)NULL);
		else if (st->mode == ZTE_MGMT_STATIC &&
			 memcmp(st->gw, zero4, 4) != 0)
			execl(ZTE_MGMT_HELPER, "zte-pon-mgmt", "up", vid, "static",
			      ip, mask, gw, (char *)NULL);
		else if (st->mode == ZTE_MGMT_STATIC)
			execl(ZTE_MGMT_HELPER, "zte-pon-mgmt", "up", vid, "static",
			      ip, mask, (char *)NULL);
		else
			execl(ZTE_MGMT_HELPER, "zte-pon-mgmt", "down", (char *)NULL);
		_exit(127);
	}
	ctx->mgmt_pid = pid;
	return true;
}

/* ME 134 attrs 9..11 from the live IPv4 address of <pon>.<vid> */
static void mgmt_report_address(struct zte_pond_ctx *ctx)
{
	static const uint8_t zero4[4];
	const struct zte_mgmt_state *st = &ctx->mgmt_applied;
	uint8_t ip[4] = { 0 }, mask[4] = { 0 }, gw[4] = { 0 };
	char ifname[24];
	struct ifaddrs *ifa, *cur;

	if (!ctx->mgmt_applied_valid || st->mode == ZTE_MGMT_NONE) {
		if (ctx->mgmt_report_eid) {
			zte_omci_set_iphost_current(ctx, ctx->mgmt_report_eid,
						    zero4, zero4, zero4);
			ctx->mgmt_report_eid = 0;
		}
		return;
	}
	snprintf(ifname, sizeof(ifname), "%s.%u",
		 ctx->cfg.netdev[0] ? ctx->cfg.netdev : "pon",
		 (unsigned int)st->vid);
	if (getifaddrs(&ifa) == 0) {
		for (cur = ifa; cur; cur = cur->ifa_next) {
			if (!cur->ifa_addr || !cur->ifa_name ||
			    cur->ifa_addr->sa_family != AF_INET ||
			    strcmp(cur->ifa_name, ifname) != 0)
				continue;
			memcpy(ip, &((const struct sockaddr_in *)cur->ifa_addr)->sin_addr, 4);
			if (cur->ifa_netmask)
				memcpy(mask, &((const struct sockaddr_in *)cur->ifa_netmask)->sin_addr, 4);
			break;
		}
		freeifaddrs(ifa);
	}
	/* The DHCP gateway is not installed (defaultroute 0), so only static has one */
	if (st->mode == ZTE_MGMT_STATIC && memcmp(ip, zero4, 4) != 0)
		memcpy(gw, st->gw, 4);
	if (ctx->mgmt_report_eid && ctx->mgmt_report_eid != st->iphost_eid)
		zte_omci_set_iphost_current(ctx, ctx->mgmt_report_eid,
					    zero4, zero4, zero4);
	zte_omci_set_iphost_current(ctx, st->iphost_eid, ip, mask, gw);
	ctx->mgmt_report_eid = st->iphost_eid;
}

/*
 * Bring the management host in line with what the OLT provisioned. Changes
 * and the first run start the helper at once; going down waits
 * ZTE_MGMT_DOWN_HOLD_MS (not with mgmt_vlan off), so a re-registration does
 * not tear it down. On start the applied state is unknown, so a "down" runs
 * once after the hold (the helper does nothing when none of its sections
 * exist). An unchanged "up" is repeated every ZTE_MGMT_REASSERT_MS: zte-meshd
 * onboarding sets auto 0 on pon.* interfaces, and the helper puts it back
 * (no commit or reload when nothing changed).
 */
static void sync_mgmt_host(struct zte_pond_ctx *ctx, uint64_t now_ms)
{
	struct zte_mgmt_state want;
	bool reassert = false;

	if (ctx->mgmt_pid > 0) {
		int status = 0;
		pid_t r = waitpid(ctx->mgmt_pid, &status, WNOHANG);

		if (r == 0)
			return;
		ctx->mgmt_pid = 0;
		if (r < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
			ctx->mgmt_applied_valid = false;
			ctx->mgmt_retry_ms = now_ms + ZTE_MGMT_RETRY_MS;
			zte_pond_log_event_prio(ctx, LOG_WARNING, "mgmt",
						"%s failed (status %d), retry in %u s",
						ZTE_MGMT_HELPER,
						r < 0 ? -1 : (WIFEXITED(status) ?
							      WEXITSTATUS(status) : 128),
						(unsigned int)(ZTE_MGMT_RETRY_MS / 1000ULL));
		}
	}

	zte_omci_resolve_mgmt(ctx, &want);
	ctx->mgmt_want = want;
	if (want.mode != ZTE_MGMT_NONE)
		ctx->mgmt_none_since_ms = 0;
	else if (!ctx->mgmt_none_since_ms)
		ctx->mgmt_none_since_ms = now_ms;

	if (now_ms >= ctx->next_mgmt_addr_ms) {
		ctx->next_mgmt_addr_ms = now_ms + ZTE_MGMT_ADDR_POLL_MS;
		mgmt_report_address(ctx);
	}

	if (mgmt_state_equal(&want, &ctx->mgmt_applied) &&
	    (ctx->mgmt_applied_valid || now_ms < ctx->mgmt_retry_ms)) {
		if (!ctx->mgmt_applied_valid || want.mode == ZTE_MGMT_NONE ||
		    now_ms < ctx->mgmt_reassert_ms)
			return;
		reassert = true;
	}
	if (want.mode == ZTE_MGMT_NONE && ctx->cfg.mgmt_vlan != ZTE_MGMT_VLAN_OFF &&
	    now_ms - ctx->mgmt_none_since_ms < ZTE_MGMT_DOWN_HOLD_MS)
		return;
	ctx->mgmt_reassert_ms = now_ms + ZTE_MGMT_REASSERT_MS;
	if (access(ZTE_MGMT_HELPER, X_OK) != 0) {
		if (want.mode != ZTE_MGMT_NONE && !reassert)
			zte_pond_log_event_prio(ctx, LOG_WARNING, "mgmt",
						"%s missing: management VLAN %u not set up",
						ZTE_MGMT_HELPER, (unsigned int)want.vid);
		ctx->mgmt_applied = want;
		ctx->mgmt_applied_valid = true;
		return;
	}
	/* The last state handed to the helper; a failed run retries it later */
	ctx->mgmt_applied = want;
	if (!mgmt_spawn_helper(ctx, &want)) {
		ctx->mgmt_applied_valid = false;
		ctx->mgmt_retry_ms = now_ms + ZTE_MGMT_RETRY_MS;
		zte_pond_log_event_prio(ctx, LOG_WARNING, "mgmt",
					"Cannot start %s: %s", ZTE_MGMT_HELPER,
					strerror(errno));
		return;
	}
	ctx->mgmt_applied_valid = true;
	if (reassert)
		return;
	if (want.mode == ZTE_MGMT_NONE)
		zte_pond_log_event_prio(ctx, LOG_NOTICE, "mgmt",
					"Management VLAN host: down");
	else
		zte_pond_log_event_prio(ctx, LOG_NOTICE, "mgmt",
					"Management VLAN host: up on VLAN %u (%s, %s, ME 134 inst %u)",
					(unsigned int)want.vid,
					zte_mgmt_mode_to_str(want.mode),
					want.trusted ? "trusted" : "untrusted",
					(unsigned int)want.iphost_eid);
}

static void push_datapath_to_kernel(struct zte_pond_ctx *ctx)
{
	struct zte_pon_datapath dp;

	if (ctx->pon_fd < 0)
		return;

	if (!zte_mode_is_epon(ctx->cfg.pon_mode))
		zte_omci_resolve_flows(ctx);

	memset(&dp, 0, sizeof(dp));
	if (ctx->channel_available) {
		uint32_t i;

		dp.service_ready = ctx->service_ready ? 1U : 0U;
		for (i = 0; i < ctx->flow_count; i++) {
			const struct zte_pon_flow *f = &ctx->flows[i];

			if (!zte_pon_mc_flow_in_use(ctx, f)) {
				zte_pond_log_event(ctx, "datapath",
						   "Held multicast flow gem=%u uni_vid=%u ani_vid=%u: %s",
						   (unsigned int)f->gem_id,
						   (unsigned int)f->uni_vid,
						   (unsigned int)f->ani_vid,
						   ctx->cfg.mcast_gem == ZTE_MCAST_GEM_OFF ?
						   "mcast_gem=off" : "no host consumer");
				continue;
			}
			dp.flows[dp.count++] = *f;
		}
	}

	if (ioctl(ctx->pon_fd, ZTE_PON_IOC_SET_DATAPATH, &dp) == 0) {
		if (dp.service_ready)
			snprintf(ctx->backend_state, sizeof(ctx->backend_state), "ready");
		else if (ctx->channel_available)
			snprintf(ctx->backend_state, sizeof(ctx->backend_state),
				 zte_mode_is_epon(ctx->cfg.pon_mode) ? "oam_auth" : "provisioning");
		zte_pond_log_event(ctx, "datapath",
				   "Applied %u flow(s), service_ready=%u",
				   (unsigned int)dp.count,
				   (unsigned int)dp.service_ready);
	} else {
		zte_pond_log_event_prio(ctx, LOG_ERR, "datapath",
					"Failed to apply %u flow(s): %s",
					(unsigned int)dp.count,
					strerror(errno));
	}
	ctx->datapath_dirty = false;
	ctx->mgmt_dirty = true;
}

/*
 * FTTR link event (state file + "zte-pon" hotplug) for consumers such as
 * zmesh-agent; only runs the scripts when the reported state changes.
 */
static void sync_fttr_event(struct zte_pond_ctx *ctx)
{
	enum zte_fttr_event ev;

	/* OLT-G (ME 131) is GPON only; EPON never reports fttr_ready */
	ev = zte_fttr_event_sync(&ctx->fttr_evt,
				 ctx->channel_available && ctx->service_ready &&
				 !zte_mode_is_epon(ctx->cfg.pon_mode),
				 ctx->olt_equipment_id, ctx->auth_status,
				 ctx->cfg.netdev, ctx->cfg.mode_str);
	if (ev == ZTE_FTTR_EV_READY)
		zte_pond_log_event(ctx, "fttr", "fttr_ready: OLT %s, auth %s",
				   ctx->fttr_evt.olt_id,
				   ctx->fttr_evt.auth_ok ? "ok" : "failed");
	else if (ev == ZTE_FTTR_EV_DOWN)
		zte_pond_log_event(ctx, "fttr", "fttr_down");
}

static void pon_leds_update_net(struct zte_pond_ctx *ctx);

static bool write_sysfs_str(const char *dir, const char *attr, const char *val)
{
	char path[224];
	int fd;
	size_t len;
	ssize_t n;

	if (!dir || !*dir || !attr || !val)
		return false;
	if ((size_t)snprintf(path, sizeof(path), "%s/%s", dir, attr) >= sizeof(path))
		return false;
	fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	len = strlen(val);
	n = write(fd, val, len);
	close(fd);
	return n == (ssize_t)len;
}

static const char *led_classdev_name(const char *dir)
{
	const char *slash;

	if (!dir || !*dir)
		return "";
	slash = strrchr(dir, '/');
	return slash ? slash + 1 : dir;
}

static bool led_uevent_matches_of_node(const char *led_name, const char *role)
{
	char path[224];
	char buf[512];
	char suffix[48];
	int fd;
	ssize_t n;
	size_t suf_len;
	char *p;

	if ((size_t)snprintf(path, sizeof(path), "/sys/class/leds/%s/uevent",
			     led_name) >= sizeof(path))
		return false;
	if ((size_t)snprintf(suffix, sizeof(suffix), "/led-%s", role) >= sizeof(suffix))
		return false;
	suf_len = strlen(suffix);

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	n = read(fd, buf, sizeof(buf) - 1U);
	close(fd);
	if (n <= 0)
		return false;
	buf[n] = '\0';

	p = buf;
	while (*p) {
		char *nl = strchr(p, '\n');
		size_t len;

		if (nl)
			*nl = '\0';
		len = strlen(p);
		while (len > 0U && (p[len - 1U] == '\r' || p[len - 1U] == ' '))
			p[--len] = '\0';
		if (strncmp(p, "OF_FULLNAME=", 12U) == 0 &&
		    len >= 12U + suf_len &&
		    strcmp(p + (len - suf_len), suffix) == 0)
			return true;
		if (!nl)
			break;
		p = nl + 1;
	}
	return false;
}

static void find_led_dir_role(const char *role, char *out, size_t out_sz)
{
	DIR *dir;
	struct dirent *ent;
	char suffix[48];
	size_t suf_len;
	char fallback[160];

	if (!out || out_sz == 0U)
		return;
	out[0] = '\0';
	if (!role || !*role)
		return;
	if ((size_t)snprintf(suffix, sizeof(suffix), ":%s", role) >= sizeof(suffix))
		return;
	suf_len = strlen(suffix);
	fallback[0] = '\0';

	dir = opendir("/sys/class/leds");
	if (!dir)
		return;
	while ((ent = readdir(dir)) != NULL) {
		size_t nlen = strlen(ent->d_name);

		if (ent->d_name[0] == '.')
			continue;
		if (led_uevent_matches_of_node(ent->d_name, role)) {
			if ((size_t)snprintf(out, out_sz, "/sys/class/leds/%s",
					     ent->d_name) < out_sz)
				break;
			out[0] = '\0';
		}
		if (!fallback[0] && nlen > suf_len &&
		    strcmp(ent->d_name + (nlen - suf_len), suffix) == 0) {
			if ((size_t)snprintf(fallback, sizeof(fallback),
					     "/sys/class/leds/%s",
					     ent->d_name) >= sizeof(fallback))
				fallback[0] = '\0';
		}
	}
	closedir(dir);

	if (!out[0] && fallback[0])
		(void)snprintf(out, out_sz, "%s", fallback);
}

static void pon_leds_init(struct zte_pond_ctx *ctx)
{
	find_led_dir_role("pon", ctx->led_pon_dir, sizeof(ctx->led_pon_dir));
	find_led_dir_role("los", ctx->led_los_dir, sizeof(ctx->led_los_dir));
	find_led_dir_role("net", ctx->led_net_dir, sizeof(ctx->led_net_dir));
	ctx->led_pon_mode = -1;
	ctx->led_los_mode = -1;
	ctx->led_net_mode = -1;
	ctx->led_pon_uci_owned = false;
	ctx->led_los_uci_owned = false;
	ctx->led_net_uci_owned = false;
	ctx->next_led_own_check_ms = 0;
}

/*
 * Yield any LED explicitly configured in /etc/config/system (via LuCI LED
 * configuration or manual UCI `config led` + `option sysfs`), and re-claim it
 * automatically if the user deletes that UCI section later.
 */
static void pon_leds_refresh_ownership(struct zte_pond_ctx *ctx,
				       uint64_t now_ms, bool force)
{
	const char *pon_name = led_classdev_name(ctx->led_pon_dir);
	const char *los_name = led_classdev_name(ctx->led_los_dir);
	const char *net_name = led_classdev_name(ctx->led_net_dir);
	FILE *fp;
	char line[256];
	bool in_led = false;

	if (!pon_name[0] && !los_name[0] && !net_name[0])
		return;
	if (!force && now_ms < ctx->next_led_own_check_ms)
		return;
	ctx->next_led_own_check_ms = now_ms + 30000ULL;

	ctx->led_pon_uci_owned = false;
	ctx->led_los_uci_owned = false;
	ctx->led_net_uci_owned = false;

	fp = fopen("/etc/config/system", "re");
	if (!fp)
		return;

	while (fgets(line, sizeof(line), fp)) {
		char *p = line;

		while (*p == ' ' || *p == '\t')
			p++;
		if (*p == '\0' || *p == '#' || *p == '\n' || *p == '\r')
			continue;

		if (strncmp(p, "config", 6U) == 0 &&
		    (p[6] == ' ' || p[6] == '\t')) {
			p += 6;
			while (*p == ' ' || *p == '\t')
				p++;
			in_led = (strncmp(p, "led", 3U) == 0 &&
				  (p[3] == '\0' || p[3] == ' ' || p[3] == '\t' ||
				   p[3] == '\n' || p[3] == '\r'));
			continue;
		}

		if (!in_led)
			continue;

		if (strncmp(p, "option", 6U) == 0 &&
		    (p[6] == ' ' || p[6] == '\t')) {
			char *val;
			char quote = '\0';
			size_t vlen;

			p += 6;
			while (*p == ' ' || *p == '\t')
				p++;
			if (strncmp(p, "sysfs", 5U) != 0 ||
			    (p[5] != ' ' && p[5] != '\t'))
				continue;
			p += 5;
			while (*p == ' ' || *p == '\t')
				p++;
			if (*p == '\'' || *p == '"') {
				quote = *p++;
				val = p;
				while (*p && *p != quote)
					p++;
				*p = '\0';
			} else {
				val = p;
				while (*p && *p != ' ' && *p != '\t' &&
				       *p != '\n' && *p != '\r' && *p != '#')
					p++;
				*p = '\0';
			}
			vlen = strlen(val);
			if (vlen == 0U)
				continue;
			if (pon_name[0] && strcmp(val, pon_name) == 0)
				ctx->led_pon_uci_owned = true;
			if (los_name[0] && strcmp(val, los_name) == 0)
				ctx->led_los_uci_owned = true;
			if (net_name[0] && strcmp(val, net_name) == 0)
				ctx->led_net_uci_owned = true;
		}
	}
	fclose(fp);
}

static void pon_led_apply_one(struct zte_pond_ctx *ctx, const char *dir,
			      int8_t want_mode, int8_t *cur_mode,
			      bool uci_owned, bool allow_mute)
{
	if (!dir || !*dir)
		return;
	if (uci_owned) {
		if (*cur_mode != -2) {
			zte_pond_log_event(ctx, "led",
					   "%s is UCI-configured, yielded",
					   led_classdev_name(dir));
			*cur_mode = -2;
		}
		return;
	}
	if (allow_mute && access("/var/run/zte-leds-muted", F_OK) == 0) {
		if (*cur_mode != -3) {
			(void)write_sysfs_str(dir, "trigger", "none");
			(void)write_sysfs_str(dir, "brightness", "0");
			*cur_mode = -3;
		}
		return;
	}
	if (want_mode == *cur_mode)
		return;

	if (want_mode == 1) {
		if (write_sysfs_str(dir, "trigger", "timer")) {
			(void)write_sysfs_str(dir, "delay_on", "250");
			(void)write_sysfs_str(dir, "delay_off", "250");
		} else {
			(void)write_sysfs_str(dir, "trigger", "none");
			(void)write_sysfs_str(dir, "brightness", "1");
		}
	} else {
		(void)write_sysfs_str(dir, "trigger", "none");
		(void)write_sysfs_str(dir, "brightness",
				      want_mode == 2 ? "1" : "0");
	}
	*cur_mode = want_mode;
}

static bool pon_line_matches_dev(const char *val, const char *pon_dev)
{
	size_t len = strlen(pon_dev);
	const char *p = val;

	while (*p) {
		while (*p == ' ' || *p == '\t' || *p == '\'' || *p == '"')
			p++;
		if (!*p || *p == '\n' || *p == '\r' || *p == '#')
			break;
		if (strncmp(p, pon_dev, len) == 0 &&
		    (p[len] == '\0' || p[len] == '.' || p[len] == ' ' ||
		     p[len] == '\t' || p[len] == '\'' || p[len] == '"' ||
		     p[len] == '\n' || p[len] == '\r'))
			return true;
		while (*p && *p != ' ' && *p != '\t' && *p != '\'' &&
		       *p != '"' && *p != '\n' && *p != '\r')
			p++;
	}
	return false;
}

/*
 * Opt-in ("option led 'auto'"): only light PON/LOS LEDs while the ONU is
 * referenced in /etc/config/network (interface or bridge device) or has
 * reached O5 at least once since boot.
 */
static bool pon_netdev_in_use(const char *pon_dev)
{
	FILE *fp;
	char line[256];
	bool in_sec = false;
	bool disabled = false;
	bool matched = false;

	if (!pon_dev || !pon_dev[0])
		return false;
	fp = fopen("/etc/config/network", "re");
	if (!fp)
		return false;

	while (fgets(line, sizeof(line), fp)) {
		char *p = line;

		while (*p == ' ' || *p == '\t')
			p++;
		if (*p == '#' || *p == '\n' || *p == '\r')
			continue;
		if (strncmp(p, "config", 6U) == 0 &&
		    (p[6] == ' ' || p[6] == '\t')) {
			char *t = p + 6;

			while (*t == ' ' || *t == '\t')
				t++;
			if (in_sec && matched && !disabled) {
				fclose(fp);
				return true;
			}
			in_sec = ((strncmp(t, "interface", 9U) == 0 &&
				   (t[9] == '\0' || t[9] == ' ' || t[9] == '\t' ||
				    t[9] == '\n' || t[9] == '\r')) ||
				  (strncmp(t, "device", 6U) == 0 &&
				   (t[6] == '\0' || t[6] == ' ' || t[6] == '\t' ||
				    t[6] == '\n' || t[6] == '\r')));
			matched = false;
			disabled = false;
			continue;
		}
		if (!in_sec)
			continue;
		if (strncmp(p, "option disabled", 15U) == 0) {
			if (strstr(p, "'1'") || strstr(p, "\"1\""))
				disabled = true;
			continue;
		}
		if (strncmp(p, "option device", 13U) == 0 &&
		    pon_line_matches_dev(p + 13, pon_dev))
			matched = true;
		else if (strncmp(p, "option ifname", 13U) == 0 &&
			 pon_line_matches_dev(p + 13, pon_dev))
			matched = true;
		else if (strncmp(p, "list ifname", 11U) == 0 &&
			 pon_line_matches_dev(p + 11, pon_dev))
			matched = true;
		else if (strncmp(p, "list device", 11U) == 0 &&
			 pon_line_matches_dev(p + 11, pon_dev))
			matched = true;
		else if (strncmp(p, "list ports", 10U) == 0 &&
			 pon_line_matches_dev(p + 10, pon_dev))
			matched = true;
		else if (strncmp(p, "option name", 11U) == 0 &&
			 pon_line_matches_dev(p + 11, pon_dev))
			matched = true;
	}
	if (in_sec && matched && !disabled) {
		fclose(fp);
		return true;
	}
	fclose(fp);
	return false;
}

/*
 * led_los: 0 = always/on (default), 1 = auto (only while ONU is in use), 2 = off.
 */
static bool pon_los_led_enabled(struct zte_pond_ctx *ctx)
{
	uint64_t now_ms;

	if (ctx->cfg.led_los == 2U)
		return false;
	if (ctx->cfg.led_los == 0U)
		return true;
	if (!ctx->cfg.enabled)
		return false;
	if (ctx->pon_ever_up)
		return true;
	now_ms = zte_mono_ms();
	if (now_ms < ctx->next_led_in_use_ms)
		return ctx->led_in_use_cached;
	ctx->next_led_in_use_ms = now_ms + 15000ULL;
	ctx->led_in_use_cached = pon_netdev_in_use(ctx->cfg.netdev);
	return ctx->led_in_use_cached;
}

static void pon_leds_apply(struct zte_pond_ctx *ctx, int8_t pon_mode,
			   int8_t los_mode, int8_t net_mode)
{
	bool want_change;

	if (!ctx->led_pon_dir[0] && !ctx->led_los_dir[0] && !ctx->led_net_dir[0])
		return;

	if (!pon_los_led_enabled(ctx)) {
		pon_mode = 0;
		los_mode = 0;
	}

	want_change = (ctx->led_pon_dir[0] && pon_mode != ctx->led_pon_mode) ||
		      (ctx->led_los_dir[0] && los_mode != ctx->led_los_mode) ||
		      (ctx->led_net_dir[0] && net_mode != ctx->led_net_mode);
	pon_leds_refresh_ownership(ctx, zte_mono_ms(), want_change);

	pon_led_apply_one(ctx, ctx->led_pon_dir, pon_mode, &ctx->led_pon_mode,
			  ctx->led_pon_uci_owned, true);
	pon_led_apply_one(ctx, ctx->led_los_dir, los_mode, &ctx->led_los_mode,
			  ctx->led_los_uci_owned, false);
	pon_led_apply_one(ctx, ctx->led_net_dir, net_mode, &ctx->led_net_mode,
			  ctx->led_net_uci_owned, true);
}

static void pon_leds_update_net(struct zte_pond_ctx *ctx)
{
	int8_t net_mode;

	if (!ctx->led_net_dir[0])
		return;
	net_mode = (ctx->channel_available && ctx->service_ready) ? 2 : 0;
	pon_leds_refresh_ownership(ctx, zte_mono_ms(),
				   net_mode != ctx->led_net_mode);
	pon_led_apply_one(ctx, ctx->led_net_dir, net_mode, &ctx->led_net_mode,
			  ctx->led_net_uci_owned, true);
}

static void try_open_oam_socket(struct zte_pond_ctx *ctx, uint64_t now_ms)
{
	if (!ctx->cfg.enabled || !zte_mode_is_epon(ctx->cfg.pon_mode) ||
	    ctx->oam_fd >= 0 || now_ms < ctx->next_oam_open_ms)
		return;
	if (zte_oam_open_socket(ctx) == 0)
		ctx->next_oam_open_ms = 0;
	else
		ctx->next_oam_open_ms = now_ms + 1000ULL;
}

static void maybe_reregister_epon_mac(struct zte_pond_ctx *ctx, uint64_t now_ms)
{
	struct zte_pon_info info;
	struct zte_pon_config rcfg;

	if (!ctx->cfg.enabled || ctx->pon_fd < 0 ||
	    !zte_mode_is_epon(ctx->cfg.pon_mode) ||
	    now_ms < ctx->next_epon_rereg_ms)
		return;
	memset(&info, 0, sizeof(info));
	if (ioctl(ctx->pon_fd, ZTE_PON_IOC_GET_INFO, &info) < 0)
		return;
	if (!zte_mode_is_epon(info.pon_mode) || !info.initialized ||
	    info.rx_los)
		return;
	/*
	 * If state_seq changed since last sync, zte-ponctl already triggered
	 * ZTE_PON_CFG_F_REREGISTER after programming the new netdev MAC.
	 */
	if (info.onu_state >= 5U && info.state_seq != ctx->last_state_seq) {
		memcpy(ctx->epon_reg_mac, ctx->local_mac, 6U);
		ctx->epon_reg_mac_valid = true;
		return;
	}
	if (info.onu_state >= 5U && ctx->epon_reg_mac_valid &&
	    memcmp(ctx->epon_reg_mac, ctx->local_mac, 6U) == 0)
		return;

	memset(&rcfg, 0, sizeof(rcfg));
	rcfg.flags = ZTE_PON_CFG_F_REREGISTER;
	if (ioctl(ctx->pon_fd, ZTE_PON_IOC_SET_CONFIG, &rcfg) == 0) {
		memcpy(ctx->epon_reg_mac, ctx->local_mac, 6U);
		ctx->epon_reg_mac_valid = true;
		ctx->next_epon_rereg_ms = now_ms + 3000ULL;
		zte_pond_log_event_prio(
			ctx, LOG_NOTICE, "state",
			"EPON MAC changed to %02x:%02x:%02x:%02x:%02x:%02x (state=%u), triggered EMAC soft-reset re-registration",
			ctx->local_mac[0], ctx->local_mac[1], ctx->local_mac[2],
			ctx->local_mac[3], ctx->local_mac[4], ctx->local_mac[5],
			(unsigned int)info.onu_state);
	}
}

static void reset_on_pon_mode_change(struct zte_pond_ctx *ctx, uint32_t new_mode)
{
	bool now_epon = zte_mode_is_epon(new_mode);
	bool had_dp = ctx->service_ready || ctx->flow_count > 0U;

	if (!ctx->cfg.omcc_ver_explicit)
		ctx->cfg.omcc_ver = (new_mode == ZTE_PON_MODE_GPON) ?
				    0xa0U : 0xb4U;
	ctx->channel_available = false;
	ctx->olt_reboot_due_ms = 0;
	ctx->service_ready = false;
	ctx->flow_count = 0;
	ctx->active_alloc_id = 0;
	ctx->active_gem_id = 0;
	ctx->datapath_dirty = false;
	ctx->last_onu_state = 0;
	ctx->last_onu_id = 0xffffU;
	ctx->auth_status = -1;
	ctx->auth_status_dirty = false;
	ctx->olt_is_zwrt_fttr = false;
	if (had_dp && ctx->pon_fd >= 0) {
		struct zte_pon_datapath dp;

		memset(&dp, 0, sizeof(dp));
		(void)ioctl(ctx->pon_fd, ZTE_PON_IOC_SET_DATAPATH, &dp);
	}
	if (now_epon) {
		ctx->mib_count = 0;
		zte_oam_reset_state(ctx);
		ctx->next_oam_open_ms = 0;
	} else {
		zte_oam_close_socket(ctx);
		zte_omci_mib_reset(ctx);
	}
	snprintf(ctx->backend_state, sizeof(ctx->backend_state), "starting");
}

static bool sync_kernel_state(struct zte_pond_ctx *ctx)
{
	struct zte_pon_info info;
	bool is_epon;
	int8_t los_mode, pon_mode, net_mode;

	if (ctx->pon_fd < 0)
		return false;
	if (ioctl(ctx->pon_fd, ZTE_PON_IOC_GET_INFO, &info) < 0)
		return false;

	ctx->last_state_seq = info.state_seq;
	if (info.initialized && ctx->cfg.pon_mode != info.pon_mode) {
		ctx->cfg.pon_mode = info.pon_mode;
		snprintf(ctx->cfg.mode_str, sizeof(ctx->cfg.mode_str), "%s",
			 zte_mode_to_str(info.pon_mode));
		reset_on_pon_mode_change(ctx, info.pon_mode);
		zte_pond_log_event_prio(
			ctx, LOG_NOTICE, "state",
			"Synced live kernel PON mode -> %s",
			ctx->cfg.mode_str);
	}
	is_epon = zte_mode_is_epon(info.pon_mode);

	if (is_epon) {
		bool mpcp_up = info.initialized && !info.rx_los &&
			       info.onu_state >= 5U;
		bool no_signal = info.rx_los || !info.ds_synced;

		if (mpcp_up) {
			pon_mode = 2;
			los_mode = 0;
			ctx->pon_ever_up = true;
		} else if (no_signal) {
			pon_mode = 0;
			los_mode = 1;
		} else {
			pon_mode = info.initialized ? 1 : 0;
			los_mode = 0;
		}

		if (mpcp_up) {
			struct zte_pon_epon_info ei;
			bool fast_rereg = false;
			uint32_t prev_ack = ctx->last_epon_reg_ack;
			uint32_t prev_dereg = ctx->last_epon_dereg_cnt;

			memset(&ei, 0, sizeof(ei));
			if (ioctl(ctx->pon_fd, ZTE_PON_IOC_GET_EPON_INFO, &ei) == 0) {
				if (ctx->last_onu_state >= 5U &&
				    ctx->last_epon_cnt_valid &&
				    (ei.mpcp_tx_reg_ack != ctx->last_epon_reg_ack ||
				     ei.mpcp_dereg_cnt != ctx->last_epon_dereg_cnt))
					fast_rereg = true;
				ctx->last_epon_reg_ack = ei.mpcp_tx_reg_ack;
				ctx->last_epon_dereg_cnt = ei.mpcp_dereg_cnt;
				ctx->last_epon_cnt_valid = true;
			}
			if (ctx->last_onu_state < 5U) {
				load_local_mac(ctx);
				memcpy(ctx->epon_reg_mac, ctx->local_mac, 6U);
				ctx->epon_reg_mac_valid = true;
				ctx->next_oam_open_ms = 0;
			}
			try_open_oam_socket(ctx, zte_mono_ms());
			if (ctx->last_onu_state < 5U) {
				ctx->service_ready = false;
				ctx->flow_count = 0;
				zte_oam_reset_state(ctx);
				ctx->epon_o5_since_ms = zte_mono_ms();
				ctx->auth_status = -1;
				ctx->auth_status_dirty = false;
				snprintf(ctx->backend_state,
					 sizeof(ctx->backend_state),
					 "oam_discovery");
				zte_pond_log_event_prio(
					ctx, LOG_NOTICE, "state",
					"EPON MPCP link up (llid_idx=%u), awaiting OAM discovery",
					(unsigned int)info.onu_id);
			} else if (fast_rereg) {
				ctx->channel_available = false;
				ctx->service_ready = false;
				ctx->flow_count = 0;
				ctx->auth_status = -1;
				ctx->auth_status_dirty = false;
				zte_oam_reset_state(ctx);
				ctx->epon_o5_since_ms = zte_mono_ms();
				push_datapath_to_kernel(ctx);
				snprintf(ctx->backend_state,
					 sizeof(ctx->backend_state),
					 "oam_discovery");
				zte_pond_log_event_prio(
					ctx, LOG_NOTICE, "state",
					"EPON fast MPCP re-registration (reg_ack=%u->%u, dereg=%u->%u), resetting OAM",
					(unsigned int)prev_ack,
					(unsigned int)ctx->last_epon_reg_ack,
					(unsigned int)prev_dereg,
					(unsigned int)ctx->last_epon_dereg_cnt);
			} else if (!ctx->backend_state[0] ||
				   strcmp(ctx->backend_state, "starting") == 0 ||
				   strcmp(ctx->backend_state, "waiting_link") == 0) {
				snprintf(ctx->backend_state,
					 sizeof(ctx->backend_state),
					 "oam_discovery");
			}
		} else {
			ctx->epon_reg_mac_valid = false;
			ctx->last_epon_cnt_valid = false;
			ctx->epon_o5_since_ms = 0;
			if (ctx->channel_available || ctx->last_onu_state >= 5U ||
			    ctx->oam_remote_seen) {
				ctx->channel_available = false;
				ctx->service_ready = false;
				ctx->flow_count = 0;
				ctx->auth_status = -1;
				ctx->auth_status_dirty = false;
				zte_oam_reset_state(ctx);
				push_datapath_to_kernel(ctx);
				zte_pond_log_event_prio(ctx, LOG_WARNING, "state",
							"EPON MPCP link down");
			}
			snprintf(ctx->backend_state, sizeof(ctx->backend_state),
				 "waiting_link");
		}
		ctx->last_onu_state = info.onu_state;
		ctx->last_onu_id = info.onu_id;
		net_mode = (mpcp_up &&
			    (ctx->service_ready || info.service_ready)) ? 2 : 0;
		pon_leds_apply(ctx, pon_mode, los_mode, net_mode);
		return true;
	}

	/*
	 * Judge optical loss from both SerDes rx_los and downstream frame sync:
	 * with the fiber unplugged, ZX279133 SerDes CDR can lock onto noise so
	 * rx_los stays 0 while ds_synced drops to 0.
	 */
	if (info.onu_state == 5U) {
		pon_mode = 2;
		los_mode = 0;
		ctx->pon_ever_up = true;
	} else if (info.onu_state == 7U) {
		pon_mode = 0;
		los_mode = (info.rx_los || !info.ds_synced) ? 1 : 2;
	} else if (info.rx_los || !info.ds_synced) {
		pon_mode = 0;
		los_mode = 1;
	} else {
		pon_mode = 1;
		los_mode = 0;
	}

	if (info.onu_state == 5U) {
		if (!ctx->channel_available || ctx->last_onu_id != info.onu_id) {
			ctx->channel_available = true;
			ctx->last_onu_state = 5U;
			ctx->last_onu_id = info.onu_id;
			ctx->auth_status = -1;
			ctx->auth_status_dirty = false;
			/* A new session: carrier LOID until OLT-G says otherwise */
			ctx->olt_is_zwrt_fttr = false;
			zte_omci_mib_reset(ctx);
			snprintf(ctx->backend_state, sizeof(ctx->backend_state), "provisioning");
			zte_pond_log_event_prio(ctx, LOG_NOTICE, "state",
						"Entered O5 Operation (ONU-ID=%u, EqD=%u)",
						(unsigned int)info.onu_id,
						(unsigned int)info.eqd);
		}
	} else {
		if (ctx->channel_available || ctx->last_onu_state == 5U) {
			ctx->channel_available = false;
			ctx->olt_reboot_due_ms = 0;
			ctx->service_ready = false;
			ctx->flow_count = 0;
			ctx->active_alloc_id = 0;
			ctx->active_gem_id = 0;
			ctx->auth_status = -1;
			ctx->auth_status_dirty = false;
			ctx->olt_is_zwrt_fttr = false;
			zte_omci_mib_reset(ctx);
			snprintf(ctx->backend_state, sizeof(ctx->backend_state), "waiting_o5");
			push_datapath_to_kernel(ctx);
			zte_pond_log_event_prio(ctx, LOG_WARNING, "state",
						"Left O5 -> state O%u",
						(unsigned int)info.onu_state);
		} else if (!ctx->backend_state[0]) {
			snprintf(ctx->backend_state, sizeof(ctx->backend_state), "waiting_o5");
		}
		ctx->last_onu_state = info.onu_state;
		ctx->last_onu_id = info.onu_id;
	}

	net_mode = (ctx->channel_available &&
		    (ctx->service_ready || info.service_ready)) ? 2 : 0;
	pon_leds_apply(ctx, pon_mode, los_mode, net_mode);
	return true;
}

/*
 * The OLT asked for a reboot: OMCI Reboot of the ONU-G, or CTC ResetONU on
 * EPON. All it needs is the ONU gone and back with a fresh OMCI or OAM
 * session, so only the PON link is registered again (on EPON the kernel drops
 * the LLID and soft-resets the MAC): the LAN side and the rest of the system
 * keep running.
 */
static void run_olt_reboot(struct zte_pond_ctx *ctx, uint64_t now_ms)
{
	struct zte_pon_config rcfg;
	const char *type;
	bool pending, epon;

	/*
	 * REREGISTER would undo a "laser off" given in the meantime. The sync
	 * also drops the request when its session is already over; without the
	 * live state (no device, GET_INFO failed) the link is left alone.
	 */
	pending = sync_kernel_state(ctx) && ctx->olt_reboot_due_ms != 0U;
	ctx->olt_reboot_due_ms = 0;
	if (!pending)
		return;
	/*
	 * An EPON OLT may restart OAM discovery right after ResetONU, which
	 * clears channel_available: there the MPCP registration counts.
	 */
	epon = zte_mode_is_epon(ctx->cfg.pon_mode);
	if (epon ? ctx->last_onu_state < 5U : !ctx->channel_available)
		return;
	type = epon ? "oam" : "omci";
	if (!zte_olt_reboot_allowed(&ctx->olt_reboot_guard, now_ms)) {
		zte_pond_log_event_prio(ctx, LOG_WARNING, type,
					"Reboot from the OLT not carried out: %u already within %u min",
					ZTE_OLT_REBOOT_MAX,
					(unsigned int)(ZTE_OLT_REBOOT_WINDOW_MS / 60000ULL));
		return;
	}
	memset(&rcfg, 0, sizeof(rcfg));
	rcfg.flags = ZTE_PON_CFG_F_REREGISTER;
	if (ioctl(ctx->pon_fd, ZTE_PON_IOC_SET_CONFIG, &rcfg) < 0) {
		zte_pond_log_event_prio(ctx, LOG_ERR, type,
					"Reboot from the OLT: re-registration failed: %s",
					strerror(errno));
		return;
	}
	zte_pond_log_event_prio(ctx, LOG_NOTICE, type,
				"Reboot from the OLT: registering the PON link again");
	/* Leave the old session even if ranging is quicker than our next poll */
	sync_kernel_state(ctx);
}

static void drain_omci_channel(struct zte_pond_ctx *ctx)
{
	uint8_t rx_buf[ZTE_PON_OMCI_MAX_PDU + 16];
	uint8_t tx_buf[ZTE_PON_OMCI_MAX_PDU + 16];

	if (ctx->pon_fd < 0)
		return;

	for (;;) {
		ssize_t n = read(ctx->pon_fd, rx_buf, sizeof(rx_buf));
		size_t tx_len = 0;
		uint8_t rx_dev_id;

		if (n < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (n == 0)
			break;

		if (zte_mode_is_epon(ctx->cfg.pon_mode)) {
			zte_oam_process_frame(ctx, rx_buf, (size_t)n);
			push_auth_state_to_kernel(ctx);
			continue;
		}

		if (!ctx->channel_available) {
			ctx->channel_available = true;
			ctx->last_onu_state = 5U;
			snprintf(ctx->backend_state, sizeof(ctx->backend_state), "provisioning");
		}

		rx_dev_id = (n >= 4 && rx_buf[3] == 0x0bU) ? 0x0bU : 0x0aU;
		if (zte_omci_handle_pdu(ctx, rx_buf, (size_t)n,
					tx_buf, sizeof(tx_buf), &tx_len) == 0 &&
		    tx_len > 0U) {
			/*
			 * Push ME 332 MSK BEFORE sending Set Response so kernel
			 * omci_ik_defer_pkts (0=immediate, 1=after SetResp, 2=after SetResp+AVC1)
			 * counts from the Set Response packet with exact cycle precision.
			 */
			if (ctx->esc_pending_msk_push) {
				struct zte_pon_msk msk_req;

				memset(&msk_req, 0, sizeof(msk_req));
				memcpy(msk_req.msk, ctx->esc_pending_msk, 16U);
				msk_req.ik_mode = ctx->cfg.omci_ik_mode;
				(void)ioctl(ctx->pon_fd, ZTE_PON_IOC_SET_MSK, &msk_req);
				zte_secure_zero(&msk_req, sizeof(msk_req));
				zte_secure_zero(ctx->esc_pending_msk,
						sizeof(ctx->esc_pending_msk));
				ctx->esc_pending_msk_push = false;
			}

			if (write(ctx->pon_fd, tx_buf, tx_len) > 0)
				ctx->tx_messages++;

			while (ctx->test_res_count > 0U) {
				size_t tr_len = zte_omci_pop_test_result_pdu(ctx,
									     tx_buf,
									     sizeof(tx_buf));
				if (tr_len == 0U)
					break;
				if (write(ctx->pon_fd, tx_buf, tr_len) > 0)
					ctx->tx_messages++;
			}

			while (ctx->avc_count > 0U) {
				size_t avc_len = zte_omci_pop_avc_pdu(ctx, rx_dev_id,
								      tx_buf,
								      sizeof(tx_buf));
				if (avc_len == 0U)
					break;
				if (write(ctx->pon_fd, tx_buf, avc_len) > 0)
					ctx->tx_messages++;
			}
		}

		push_auth_state_to_kernel(ctx);
	}
}

static void reload_runtime_cfg(struct zte_pond_ctx *ctx, const char *pon_cfg_path)
{
	struct zte_uci_cfg new_cfg;
	uint32_t old_pon_mode = ctx->cfg.pon_mode;
	char old_netdev[sizeof(ctx->cfg.netdev)];
	char old_loid[sizeof(ctx->cfg.loid)];
	char old_loid_passwd[sizeof(ctx->cfg.loid_passwd)];
	char old_oam_profile[sizeof(ctx->cfg.oam_profile)];
	char old_epon_auth_mode[sizeof(ctx->cfg.epon_auth_mode)];
	uint8_t old_mac[6];
	bool auth_cfg_changed, mode_changed;

	snprintf(old_netdev, sizeof(old_netdev), "%s", ctx->cfg.netdev);
	snprintf(old_loid, sizeof(old_loid), "%s", ctx->cfg.loid);
	snprintf(old_loid_passwd, sizeof(old_loid_passwd), "%s", ctx->cfg.loid_passwd);
	snprintf(old_oam_profile, sizeof(old_oam_profile), "%s", ctx->cfg.oam_profile);
	snprintf(old_epon_auth_mode, sizeof(old_epon_auth_mode), "%s", ctx->cfg.epon_auth_mode);
	memcpy(old_mac, ctx->local_mac, 6U);
	(void)zte_load_factory_info(&ctx->fac, false);
	(void)zte_load_uci_cfg(pon_cfg_path, "/etc/config/zte-pon",
			       &ctx->fac, &new_cfg);
	ctx->cfg = new_cfg;
	load_local_mac(ctx);
	snapshot_uci_mac_state(ctx, pon_cfg_path);
	mode_changed = (old_pon_mode != ctx->cfg.pon_mode);
	if (mode_changed)
		reset_on_pon_mode_change(ctx, ctx->cfg.pon_mode);

	auth_cfg_changed = strcmp(old_loid, ctx->cfg.loid) != 0 ||
			   strcmp(old_loid_passwd, ctx->cfg.loid_passwd) != 0 ||
			   strcmp(old_oam_profile, ctx->cfg.oam_profile) != 0 ||
			   strcmp(old_epon_auth_mode, ctx->cfg.epon_auth_mode) != 0;
	zte_secure_zero(old_loid_passwd, sizeof(old_loid_passwd));

	if (!ctx->cfg.enabled || !zte_mode_is_epon(ctx->cfg.pon_mode) ||
	    strcmp(old_netdev, ctx->cfg.netdev) != 0) {
		zte_oam_close_socket(ctx);
		ctx->next_oam_open_ms = 0;
	}
	if (ctx->cfg.enabled && zte_mode_is_epon(ctx->cfg.pon_mode)) {
		bool mac_changed = memcmp(old_mac, ctx->local_mac, 6U) != 0;

		if (mac_changed) {
			maybe_reregister_epon_mac(ctx, zte_mono_ms());
		} else if (auth_cfg_changed || ctx->auth_status >= 2) {
			struct zte_pon_config rcfg;

			ctx->auth_status = -1;
			ctx->auth_status_dirty = false;
			memset(&rcfg, 0, sizeof(rcfg));
			rcfg.flags = ZTE_PON_CFG_F_REREGISTER;
			if (ctx->pon_fd >= 0 &&
			    ioctl(ctx->pon_fd, ZTE_PON_IOC_SET_CONFIG, &rcfg) == 0) {
				ctx->next_epon_rereg_ms = zte_mono_ms() + 3000ULL;
				zte_pond_log_event_prio(
					ctx, LOG_NOTICE, "reload",
					"EPON auth config updated (auth_mode=%s, loid=%s), cancelled silence and triggered re-registration",
					ctx->cfg.epon_auth_mode,
					ctx->cfg.loid[0] ? "set" : "empty");
			}
		}
		if (ctx->oam_fd < 0) {
			ctx->next_oam_open_ms = 0;
			try_open_oam_socket(ctx, zte_mono_ms());
		}
	}

	if (!zte_mode_is_epon(ctx->cfg.pon_mode)) {
		if (!mode_changed) {
			if (!ctx->channel_available) {
				zte_omci_mib_reset(ctx);
			} else {
				zte_omci_refresh_identity(ctx);
				ctx->datapath_dirty = true;
			}
		}
	} else {
		ctx->mib_count = 0;
	}

	ctx->mgmt_dirty = true;
	zte_pond_log_event(ctx, "reload",
			   "Reloaded config (mode=%s, sn=%s, mac=%02x:%02x:%02x:%02x:%02x:%02x, auth_mode=%s, loid=%s)",
			   ctx->cfg.mode_str,
			   ctx->cfg.sn[0] ? ctx->cfg.sn : "-",
			   ctx->local_mac[0], ctx->local_mac[1], ctx->local_mac[2],
			   ctx->local_mac[3], ctx->local_mac[4], ctx->local_mac[5],
			   ctx->cfg.epon_auth_mode,
			   ctx->cfg.loid[0] ? "set" : "empty");
	log_cfg_warnings(ctx);
}

static void poll_uci_and_live_mac(struct zte_pond_ctx *ctx,
				  const char *pon_cfg_path, uint64_t now_ms)
{
	struct zte_cfg_file_stat cur_pon_st, cur_net_st;
	uint8_t live_mac[6];
	bool live_ok;

	if (now_ms < ctx->next_mac_poll_ms)
		return;
	ctx->next_mac_poll_ms = now_ms + 1000ULL;

	fill_cfg_file_stat(pon_cfg_path ? pon_cfg_path : "/etc/config/pon",
			   &cur_pon_st);
	fill_cfg_file_stat(zte_get_net_cfg_path(), &cur_net_st);
	if (!cfg_stat_equal(&cur_pon_st, &ctx->pon_cfg_stat) ||
	    !cfg_stat_equal(&cur_net_st, &ctx->net_cfg_stat)) {
		struct zte_uci_cfg new_cfg;
		bool uci_mac_chg;

		ctx->pon_cfg_stat = cur_pon_st;
		ctx->net_cfg_stat = cur_net_st;
		(void)zte_load_uci_cfg(pon_cfg_path, "/etc/config/zte-pon",
				       &ctx->fac, &new_cfg);
		uci_mac_chg = (new_cfg.pon_mac_set != ctx->prev_uci_mac_set) ||
			      (new_cfg.pon_mac_set &&
			       memcmp(new_cfg.pon_mac_bytes, ctx->prev_uci_mac, 6U) != 0);
		ctx->prev_uci_mac_set = new_cfg.pon_mac_set;
		if (new_cfg.pon_mac_set)
			memcpy(ctx->prev_uci_mac, new_cfg.pon_mac_bytes, 6U);
		else
			memset(ctx->prev_uci_mac, 0, sizeof(ctx->prev_uci_mac));

		ctx->cfg.pon_mac_set = new_cfg.pon_mac_set;
		ctx->cfg.pon_mac_invalid = new_cfg.pon_mac_invalid;
		memcpy(ctx->cfg.pon_mac_bytes, new_cfg.pon_mac_bytes, 6U);
		snprintf(ctx->cfg.pon_mac, sizeof(ctx->cfg.pon_mac), "%s",
			 new_cfg.pon_mac);

		/*
		 * Ensure unclaimed PON netdev (before WAN interface creation)
		 * still receives UCI MAC edits or clear-to-factory immediately
		 * when edited in LuCI Network -> Devices.
		 */
		if (uci_mac_chg && ctx->cfg.enabled) {
			uint8_t want_mac[6];
			bool have_want = false;

			if (new_cfg.pon_mac_set) {
				memcpy(want_mac, new_cfg.pon_mac_bytes, 6U);
				have_want = true;
			} else if (ctx->fac.valid &&
				   zte_parse_mac_str(ctx->fac.mac, want_mac)) {
				have_want = true;
			}
			if (have_want)
				apply_live_iface_mac(ctx->cfg.netdev, want_mac);
		}
		zte_secure_zero(&new_cfg, sizeof(new_cfg));
	}

	live_ok = read_live_netdev_mac(ctx->cfg.netdev, live_mac);
	/* A fallback MAC that equals the netdev's is the netdev's */
	if (live_ok && memcmp(live_mac, ctx->local_mac, 6U) == 0)
		ctx->local_mac_live = true;
	if (live_ok && memcmp(live_mac, ctx->local_mac, 6U) != 0) {
		memcpy(ctx->local_mac, live_mac, 6U);
		ctx->local_mac_live = true;
		zte_pond_log_event(ctx, "config",
				   "Synced live PON MAC %02x:%02x:%02x:%02x:%02x:%02x",
				   live_mac[0], live_mac[1], live_mac[2],
				   live_mac[3], live_mac[4], live_mac[5]);
		if (zte_mode_is_epon(ctx->cfg.pon_mode)) {
			maybe_reregister_epon_mac(ctx, now_ms);
			sync_kernel_state(ctx);
		} else if (ctx->channel_available) {
			zte_omci_refresh_identity(ctx);
		} else {
			zte_omci_mib_reset(ctx);
		}
	}
}

#define ZTE_IPC_MAX_CLIENTS      8
#define ZTE_IPC_READ_TIMEOUT_MS  2000ULL
#define ZTE_IPC_WRITE_TIMEOUT_MS 5000ULL

struct ipc_client {
	int fd;
	bool writing;
	char req[128];
	size_t req_len;
	struct zte_strbuf resp;
	size_t resp_off;
	uint64_t deadline_ms;
};

static void ipc_client_close(struct ipc_client *c)
{
	if (c->fd >= 0) {
		close(c->fd);
		c->fd = -1;
	}
	sb_free(&c->resp);
	c->writing = false;
	c->req_len = 0;
	c->resp_off = 0;
	c->deadline_ms = 0;
}

static void ipc_client_try_write(struct ipc_client *c)
{
	if (c->fd < 0 || !c->writing)
		return;
	if (c->resp.oom || !c->resp.buf) {
		ipc_client_close(c);
		return;
	}
	while (c->resp_off < c->resp.len) {
		ssize_t w = send(c->fd, c->resp.buf + c->resp_off,
				 c->resp.len - c->resp_off, MSG_NOSIGNAL);

		if (w > 0) {
			c->resp_off += (size_t)w;
			continue;
		}
		if (w < 0 && errno == EINTR)
			continue;
		if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			return;
		ipc_client_close(c);
		return;
	}
	ipc_client_close(c);
}

static void ipc_client_dispatch(struct zte_pond_ctx *ctx,
				const char *pon_cfg_path,
				struct ipc_client *c)
{
	size_t n = c->req_len;

	c->req[n] = '\0';
	while (n > 0 && (c->req[n - 1] == '\n' || c->req[n - 1] == '\r' ||
			 c->req[n - 1] == ' '))
		c->req[--n] = '\0';

	sb_init(&c->resp, 1024);
	if (!strcasecmp(c->req, "STATUS")) {
		zte_pond_format_status_json(ctx, &c->resp);
	} else if (!strcasecmp(c->req, "DATAPATH")) {
		zte_pond_format_datapath_json(ctx, &c->resp);
	} else if (!strcasecmp(c->req, "MIB")) {
		zte_pond_format_mib_json(ctx, &c->resp);
	} else if (!strncasecmp(c->req, "EVENTS", 6)) {
		uint32_t after = 0;

		if (c->req[6] == ' ')
			after = (uint32_t)strtoul(c->req + 7, NULL, 10);
		zte_pond_format_events_json(ctx, after, &c->resp);
	} else if (!strcasecmp(c->req, "RELOAD")) {
		reload_runtime_cfg(ctx, pon_cfg_path);
		sb_puts(&c->resp, "{\"ok\":true}");
	} else {
		sb_puts(&c->resp, "{\"error\":\"unknown_command\"}");
	}

	sb_puts(&c->resp, "\n");
	c->writing = true;
	c->resp_off = 0;
	c->deadline_ms = zte_mono_ms() + ZTE_IPC_WRITE_TIMEOUT_MS;
	ipc_client_try_write(c);
}

static void ipc_client_try_read(struct zte_pond_ctx *ctx,
				const char *pon_cfg_path,
				struct ipc_client *c)
{
	while (c->fd >= 0 && !c->writing) {
		size_t avail = sizeof(c->req) - 1U - c->req_len;
		ssize_t n;

		if (avail == 0) {
			ipc_client_dispatch(ctx, pon_cfg_path, c);
			return;
		}
		n = read(c->fd, c->req + c->req_len, avail);
		if (n > 0) {
			c->req_len += (size_t)n;
			if (memchr(c->req, '\n', c->req_len) != NULL ||
			    c->req_len >= sizeof(c->req) - 1U) {
				ipc_client_dispatch(ctx, pon_cfg_path, c);
				return;
			}
			continue;
		}
		if (n == 0) {
			if (c->req_len > 0)
				ipc_client_dispatch(ctx, pon_cfg_path, c);
			else
				ipc_client_close(c);
			return;
		}
		if (errno == EINTR)
			continue;
		if (errno == EAGAIN || errno == EWOULDBLOCK)
			return;
		ipc_client_close(c);
		return;
	}
}

static void handle_ipc_accept(struct zte_pond_ctx *ctx,
			      const char *pon_cfg_path,
			      struct ipc_client *clients, size_t max_clients)
{
	if (ctx->sock_fd < 0)
		return;

	for (;;) {
		int cfd = accept(ctx->sock_fd, NULL, NULL);
		int flags;
		size_t slot = max_clients;
		size_t i;

		if (cfd < 0) {
			if (errno == EINTR)
				continue;
			return;
		}
		flags = fcntl(cfd, F_GETFL, 0);
		if (flags < 0 ||
		    fcntl(cfd, F_SETFL, flags | O_NONBLOCK) < 0 ||
		    fcntl(cfd, F_SETFD, FD_CLOEXEC) < 0) {
			close(cfd);
			continue;
		}
		for (i = 0; i < max_clients; i++) {
			if (clients[i].fd < 0) {
				slot = i;
				break;
			}
		}
		if (slot == max_clients) {
			close(cfd);
			continue;
		}
		memset(&clients[slot], 0, sizeof(clients[slot]));
		clients[slot].fd = cfd;
		clients[slot].deadline_ms = zte_mono_ms() + ZTE_IPC_READ_TIMEOUT_MS;
		ipc_client_try_read(ctx, pon_cfg_path, &clients[slot]);
	}
}

/* --- Built-in zte-pondctl UNIX socket client --- */
static int run_pondctl_client(int argc, char **argv)
{
	const char *sock_path = ZTE_PON_SOCK_PATH;
	const char *cmd = "status";
	uint32_t after_seq = 0;
	struct sockaddr_un sun;
	char req[64], buf[4096];
	int fd, i;
	ssize_t n;

	for (i = 1; i < argc; i++) {
		if ((!strcmp(argv[i], "--sock") || !strcmp(argv[i], "-s")) && i + 1 < argc) {
			sock_path = argv[++i];
		} else if ((!strcmp(argv[i], "--line") || !strcmp(argv[i], "-l")) && i + 1 < argc) {
			i++; /* Tolerate retired --line argument silently */
		} else if (!strcmp(argv[i], "--after") && i + 1 < argc) {
			after_seq = (uint32_t)strtoul(argv[++i], NULL, 10);
		} else if (!strcmp(argv[i], "--ctl")) {
			continue;
		} else if (argv[i][0] != '-') {
			cmd = argv[i];
		}
	}

	if (!strcasecmp(cmd, "status"))
		snprintf(req, sizeof(req), "STATUS\n");
	else if (!strcasecmp(cmd, "datapath"))
		snprintf(req, sizeof(req), "DATAPATH\n");
	else if (!strcasecmp(cmd, "mib") || !strcasecmp(cmd, "mib-dump"))
		snprintf(req, sizeof(req), "MIB\n");
	else if (!strcasecmp(cmd, "events"))
		snprintf(req, sizeof(req), "EVENTS %u\n", (unsigned int)after_seq);
	else if (!strcasecmp(cmd, "reload"))
		snprintf(req, sizeof(req), "RELOAD\n");
	else {
		fprintf(stderr, "Usage: zte-pondctl <status|datapath|mib|events|reload> [--after N]\n");
		return 1;
	}

	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return 1;

	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	snprintf(sun.sun_path, sizeof(sun.sun_path), "%s", sock_path);
	if (connect(fd, (struct sockaddr *)&sun, sizeof(sun)) < 0) {
		close(fd);
		return 1;
	}

	if (write(fd, req, strlen(req)) < 0) {
		close(fd);
		return 1;
	}
	while ((n = read(fd, buf, sizeof(buf))) > 0) {
		if (fwrite(buf, 1, (size_t)n, stdout) != (size_t)n)
			break;
	}
	fflush(stdout);
	close(fd);
	return 0;
}

#ifdef ZTE_CORE_MULTICALL
int zte_pond_main(int argc, char **argv)
#else
int main(int argc, char **argv)
#endif
{
	const char *prog = strrchr(argv[0], '/');
	const char *pon_cfg_path = "/etc/config/pon";
	const char *dev_path = ZTE_PON_DEV_PATH;
	const char *sock_path = ZTE_PON_SOCK_PATH;
	struct zte_pond_ctx *ctx;
	struct sigaction sa;
	int i;

	g_stop_flag = 0;
	g_reload_flag = 0;
	prog = prog ? prog + 1 : argv[0];
	if (strstr(prog, "pondctl") != NULL ||
	    (argc > 1 && strcmp(argv[1], "--ctl") == 0))
		return run_pondctl_client(argc, argv);

	for (i = 1; i < argc; i++) {
		if ((!strcmp(argv[i], "-c") || !strcmp(argv[i], "--config")) && i + 1 < argc)
			pon_cfg_path = argv[++i];
		else if ((!strcmp(argv[i], "-d") || !strcmp(argv[i], "--dev")) && i + 1 < argc)
			dev_path = argv[++i];
		else if ((!strcmp(argv[i], "-s") || !strcmp(argv[i], "--sock")) && i + 1 < argc)
			sock_path = argv[++i];
		else if (!strcmp(argv[i], "-v") || !strcmp(argv[i], "--version")) {
			printf("zte-pond %s\n", ZTE_POND_VERSION);
			return 0;
		} else {
			bool help = !strcmp(argv[i], "-h") || !strcmp(argv[i], "--help");

			/* Never start a second daemon on the live modem */
			fprintf(help ? stdout : stderr,
				"Usage: zte-pond [-c <config>] [-d <dev>] [-s <sock>] [-v] | --ctl <command>\n");
			return help ? 0 : 2;
		}
	}

	ctx = calloc(1, sizeof(*ctx));
	if (!ctx)
		return 1;
	ctx->pon_fd = -1;
	ctx->sock_fd = -1;
	ctx->oam_fd = -1;
	ctx->auth_status = -1;

	openlog("zte-pond", LOG_PID | (isatty(STDERR_FILENO) ? LOG_PERROR : 0),
		LOG_DAEMON);

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);

	(void)zte_load_factory_info(&ctx->fac, false);
	(void)zte_load_uci_cfg(pon_cfg_path, "/etc/config/zte-pon",
			       &ctx->fac, &ctx->cfg);
	load_local_mac(ctx);
	snapshot_uci_mac_state(ctx, pon_cfg_path);
	pon_leds_init(ctx);
	if (!zte_mode_is_epon(ctx->cfg.pon_mode))
		zte_omci_mib_reset(ctx);
	else
		ctx->mib_count = 0;
	zte_oam_reset_state(ctx);
	ctx->subif_vlan_hash = zte_pon_scan_subif_hash(ctx->cfg.netdev);
	snprintf(ctx->backend_state, sizeof(ctx->backend_state),
		 ctx->cfg.enabled ? "starting" : "disabled");

	ctx->sock_fd = open_ipc_server(sock_path, &ctx->sock_dev, &ctx->sock_ino);
	if (ctx->sock_fd < 0)
		zte_pond_log_event_prio(ctx, LOG_ERR, "init",
					"IPC socket %s failed: %s",
					sock_path, strerror(-ctx->sock_fd));
	ctx->next_sock_check_ms = zte_mono_ms() + 2000ULL;
	ctx->next_peers_sync_ms = zte_mono_ms() + ZTE_PEERS_SYNC_MS;
	/* A state file of an earlier instance cannot still be true */
	if (zte_fttr_event_start(&ctx->fttr_evt, ctx->cfg.netdev,
				 ctx->cfg.mode_str) == ZTE_FTTR_EV_DOWN)
		zte_pond_log_event(ctx, "fttr", "fttr_down (left by a previous instance)");

	zte_pond_log_event_prio(ctx, LOG_NOTICE, "init",
				"zte-pond v%s started (mode=%s, dev=%s)",
				ZTE_POND_VERSION, ctx->cfg.mode_str, dev_path);
	log_cfg_warnings(ctx);

	struct ipc_client ipc_clients[ZTE_IPC_MAX_CLIENTS];

	memset(ipc_clients, 0, sizeof(ipc_clients));
	for (i = 0; i < ZTE_IPC_MAX_CLIENTS; i++)
		ipc_clients[i].fd = -1;

	while (!g_stop_flag) {
		struct pollfd pfds[3 + ZTE_IPC_MAX_CLIENTS];
		nfds_t nfds = 0;
		int pon_slot = -1, sock_slot = -1, oam_slot = -1;
		int ipc_slots[ZTE_IPC_MAX_CLIENTS];
		int timeout_ms = 1000;
		uint64_t now_ms;

		for (i = 0; i < ZTE_IPC_MAX_CLIENTS; i++)
			ipc_slots[i] = -1;

		if (g_reload_flag) {
			g_reload_flag = 0;
			reload_runtime_cfg(ctx, pon_cfg_path);
		}

		if (ctx->cfg.enabled && ctx->pon_fd < 0) {
			ctx->pon_fd = open(dev_path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
			if (ctx->pon_fd >= 0) {
				sync_kernel_state(ctx);
				drain_omci_channel(ctx);
			}
		} else if (!ctx->cfg.enabled &&
			   (ctx->pon_fd >= 0 || ctx->oam_fd >= 0)) {
			if (ctx->pon_fd >= 0) {
				close(ctx->pon_fd);
				ctx->pon_fd = -1;
			}
			zte_oam_close_socket(ctx);
			ctx->next_oam_open_ms = 0;
			ctx->channel_available = false;
			ctx->olt_reboot_due_ms = 0;
			ctx->service_ready = false;
			pon_leds_apply(ctx, 0, 0, 0);
			snprintf(ctx->backend_state, sizeof(ctx->backend_state), "disabled");
		}

		now_ms = zte_mono_ms();
		poll_uci_and_live_mac(ctx, pon_cfg_path, now_ms);
		if (ctx->cfg.enabled && zte_mode_is_epon(ctx->cfg.pon_mode))
			try_open_oam_socket(ctx, now_ms);
		else if (ctx->oam_fd >= 0)
			zte_oam_close_socket(ctx);
		ensure_ipc_server_alive(ctx, sock_path, now_ms);
		if (ctx->pon_fd >= 0 && now_ms >= ctx->next_led_poll_ms) {
			ctx->next_led_poll_ms = now_ms + 1000ULL;
			sync_kernel_state(ctx);
		}
		if (ctx->pon_fd >= 0 && now_ms >= ctx->next_peers_sync_ms) {
			ctx->next_peers_sync_ms = now_ms + ZTE_PEERS_SYNC_MS;
			if (!zte_mode_is_epon(ctx->cfg.pon_mode))
				(void)zte_peers_sync(ctx->pon_fd, false);
		}
		if (ctx->olt_reboot_due_ms) {
			if (now_ms >= ctx->olt_reboot_due_ms) {
				run_olt_reboot(ctx, now_ms);
			} else {
				int rem = (int)(ctx->olt_reboot_due_ms - now_ms);

				if (rem < timeout_ms)
					timeout_ms = rem;
			}
		}
		if (ctx->datapath_dirty) {
			if (now_ms >= ctx->datapath_due_ms) {
				push_datapath_to_kernel(ctx);
				pon_leds_update_net(ctx);
			} else {
				int rem = (int)(ctx->datapath_due_ms - now_ms);

				if (rem < timeout_ms)
					timeout_ms = rem;
			}
		}

		if (ctx->mgmt_dirty || now_ms >= ctx->next_mgmt_sync_ms) {
			ctx->mgmt_dirty = false;
			ctx->next_mgmt_sync_ms = now_ms + 1000ULL;
			sync_mgmt_host(ctx, now_ms);
		}

		/* Poll for dynamic pon.<V> netifd VLAN subinterface creation (PUSH_ANI <-> PASS) */
		if (ctx->channel_available && !zte_mode_is_epon(ctx->cfg.pon_mode) &&
		    now_ms >= ctx->next_subif_poll_ms) {
			uint32_t nh = zte_pon_scan_subif_hash(ctx->cfg.netdev);

			ctx->next_subif_poll_ms = now_ms + 1000ULL;
			if (nh != ctx->subif_vlan_hash) {
				ctx->subif_vlan_hash = nh;
				ctx->datapath_dirty = true;
				ctx->datapath_due_ms = now_ms + 50ULL;
			}
		}

		if (ctx->pon_fd >= 0) {
			pon_slot = (int)nfds;
			pfds[nfds].fd = ctx->pon_fd;
			pfds[nfds].events = POLLIN | POLLPRI;
			pfds[nfds].revents = 0;
			nfds++;
		}
		if (ctx->sock_fd >= 0) {
			sock_slot = (int)nfds;
			pfds[nfds].fd = ctx->sock_fd;
			pfds[nfds].events = POLLIN;
			pfds[nfds].revents = 0;
			nfds++;
		}
		if (ctx->oam_fd >= 0) {
			oam_slot = (int)nfds;
			pfds[nfds].fd = ctx->oam_fd;
			pfds[nfds].events = POLLIN;
			pfds[nfds].revents = 0;
			nfds++;
		}
		for (i = 0; i < ZTE_IPC_MAX_CLIENTS; i++) {
			if (ipc_clients[i].fd < 0)
				continue;
			if (now_ms >= ipc_clients[i].deadline_ms) {
				ipc_client_close(&ipc_clients[i]);
				continue;
			}
			ipc_slots[i] = (int)nfds;
			pfds[nfds].fd = ipc_clients[i].fd;
			pfds[nfds].events = ipc_clients[i].writing ? POLLOUT : POLLIN;
			pfds[nfds].revents = 0;
			nfds++;
			{
				uint64_t rem64 = ipc_clients[i].deadline_ms - now_ms;
				int rem = rem64 > (uint64_t)timeout_ms ? timeout_ms : (int)rem64;

				if (rem < 1)
					rem = 1;
				if (rem < timeout_ms)
					timeout_ms = rem;
			}
		}

		if (poll(pfds, nfds, timeout_ms) < 0) {
			if (errno == EINTR)
				continue;
			usleep(100000);
			continue;
		}

		if (pon_slot >= 0) {
			short rev = pfds[pon_slot].revents;

			if (rev & (POLLHUP | POLLERR | POLLNVAL)) {
				close(ctx->pon_fd);
				ctx->pon_fd = -1;
				ctx->channel_available = false;
				ctx->service_ready = false;
				pon_leds_apply(ctx, 0, 0, 0);
			} else {
				if (rev & POLLPRI)
					sync_kernel_state(ctx);
				if (rev & POLLIN)
					drain_omci_channel(ctx);
			}
		}

		if (oam_slot >= 0) {
			short rev = pfds[oam_slot].revents;
			int rx_rc = 0;

			if (rev & POLLIN) {
				rx_rc = zte_oam_handle_rx(ctx);
				push_auth_state_to_kernel(ctx);
			}
			if ((rev & (POLLERR | POLLHUP | POLLNVAL)) || rx_rc < 0) {
				zte_oam_close_socket(ctx);
				ctx->next_oam_open_ms = zte_mono_ms() + 1000ULL;
			}
		}

		if (sock_slot >= 0) {
			short rev = pfds[sock_slot].revents;

			if (rev & POLLIN)
				handle_ipc_accept(ctx, pon_cfg_path, ipc_clients,
						  ZTE_IPC_MAX_CLIENTS);
			if (rev & (POLLERR | POLLHUP | POLLNVAL)) {
				if (ctx->sock_fd >= 0) {
					close(ctx->sock_fd);
					ctx->sock_fd = -1;
				}
				ctx->next_sock_check_ms = 0;
			}
		}

		for (i = 0; i < ZTE_IPC_MAX_CLIENTS; i++) {
			short rev;

			if (ipc_slots[i] < 0 || ipc_clients[i].fd < 0)
				continue;
			rev = pfds[ipc_slots[i]].revents;
			if (!rev)
				continue;
			if (rev & (POLLERR | POLLNVAL)) {
				ipc_client_close(&ipc_clients[i]);
				continue;
			}
			if (ipc_clients[i].writing) {
				if (rev & POLLHUP) {
					ipc_client_close(&ipc_clients[i]);
					continue;
				}
				if (rev & POLLOUT)
					ipc_client_try_write(&ipc_clients[i]);
			} else {
				if (rev & (POLLIN | POLLHUP))
					ipc_client_try_read(ctx, pon_cfg_path,
							    &ipc_clients[i]);
			}
		}

		if (zte_mode_is_epon(ctx->cfg.pon_mode))
			zte_oam_periodic(ctx, zte_mono_ms());

		sync_fttr_event(ctx);
	}

	if (zte_fttr_event_stop(&ctx->fttr_evt, ctx->cfg.netdev,
				ctx->cfg.mode_str) == ZTE_FTTR_EV_DOWN)
		zte_pond_log_event(ctx, "fttr", "fttr_down (daemon stop)");

	for (i = 0; i < ZTE_IPC_MAX_CLIENTS; i++)
		ipc_client_close(&ipc_clients[i]);

	pon_leds_apply(ctx, 0, 0, 0);
	zte_oam_close_socket(ctx);
	if (ctx->sock_fd >= 0) {
		struct stat st;

		close(ctx->sock_fd);
		/* Only remove sock_path if it still belongs to this process instance. */
		if (stat(sock_path, &st) == 0 &&
		    (ctx->sock_ino == 0 ||
		     (st.st_dev == ctx->sock_dev && st.st_ino == ctx->sock_ino)))
			unlink(sock_path);
	}
	if (ctx->pon_fd >= 0) {
		if (!zte_mode_is_epon(ctx->cfg.pon_mode))
			(void)zte_peers_sync(ctx->pon_fd, true);
		close(ctx->pon_fd);
	}

	zte_secure_zero(&ctx->cfg, sizeof(ctx->cfg));
	zte_secure_zero(&ctx->fac, sizeof(ctx->fac));
	zte_secure_zero(ctx->esc_pending_msk, sizeof(ctx->esc_pending_msk));
	free(ctx);
	closelog();
	return 0;
}
