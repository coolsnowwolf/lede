/* SPDX-License-Identifier: GPL-2.0-only */
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <uci.h>
#include <libubox/blobmsg_json.h>
#include <libubox/uloop.h>
#include <libubus.h>

#include "zte_fttrd.h"

static struct fttr_ctx g_ctx;
static struct ubus_context *g_ubus;
static struct uloop_fd g_omci_ufd;
static struct uloop_timeout g_poll_timer;

static void write_sysfs_str(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);

	if (fd < 0)
		return;
	(void)write(fd, val, strlen(val));
	close(fd);
}

void fttr_sync_datapath_sysfs(struct fttr_ctx *ctx, bool force)
{
	uint32_t mask = 0;
	char buf[24];

	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		if (ctx->onus[i].present && ctx->onus[i].online && !ctx->onus[i].blocked)
			mask |= (1U << (ctx->onus[i].onu_id & 0x1fU));
	}

	if (!force && ctx->sysfs_synced &&
	    mask == ctx->last_onu_mask &&
	    ctx->cfg.hairpin == ctx->last_hairpin)
		return;

	write_sysfs_str("/sys/class/net/fttr0/device/fttr_hairpin",
			ctx->cfg.hairpin ? "1\n" : "0\n");
	write_sysfs_str("/sys/class/net/fttr0/brport/hairpin_mode",
			ctx->cfg.hairpin ? "1\n" : "0\n");

	snprintf(buf, sizeof(buf), "0x%08x\n", mask);
	write_sysfs_str("/sys/class/net/fttr0/device/fttr_onu_mask", buf);

	ctx->last_onu_mask = mask;
	ctx->last_hairpin = ctx->cfg.hairpin;
	ctx->sysfs_synced = true;
}

void fttr_flush_onu_datapath(uint8_t onu_id)
{
	char buf[16];

	snprintf(buf, sizeof(buf), "%u\n", (unsigned int)onu_id);
	write_sysfs_str("/sys/class/net/fttr0/device/fttr_flush_onu", buf);
}

static int fttr_stop_hw_only(void)
{
	struct fttr_ctx tmp;
	int s;

	memset(&tmp, 0, sizeof(tmp));
	tmp.periph_fd = open("/dev/peripheral", O_RDWR | O_CLOEXEC);
	if (tmp.periph_fd >= 0) {
		(void)zx201_olt_set_laser(&tmp, false);
		(void)zx201_reg_write(&tmp, ZX201_REG_GPIO_OUT, 0U);
		close(tmp.periph_fd);
	} else {
		zx201_led_update(&tmp);
	}
	write_sysfs_str("/sys/class/net/fttr0/device/fttr_onu_mask", "0x00000000\n");

	s = socket(AF_INET, SOCK_DGRAM | O_CLOEXEC, 0);
	if (s >= 0) {
		struct ifreq ifr;
		memset(&ifr, 0, sizeof(ifr));
		snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "mini-olt");
		if (ioctl(s, SIOCGIFFLAGS, &ifr) == 0 && (ifr.ifr_flags & IFF_UP)) {
			ifr.ifr_flags &= (short)~IFF_UP;
			(void)ioctl(s, SIOCSIFFLAGS, &ifr);
		}
		close(s);
	}
	return 0;
}

static const char *onu_state_name(enum fttr_onu_state s)
{
	switch (s) {
	case ONU_STATE_O2_O3_SERIAL: return "O3_SERIAL";
	case ONU_STATE_O4_RANGING: return "O4_RANGING";
	case ONU_STATE_O5_OPERATION: return "O5_OPERATION";
	case ONU_STATE_OMCI_SYNCED: return "OMCI_SYNCED";
	case ONU_STATE_ROGUE_ISOLATED: return "ROGUE_ISOLATED";
	default: return "OFFLINE";
	}
}

static void load_uci_config(struct fttr_ctx *ctx)
{
	struct uci_context *u = uci_alloc_context();
	struct uci_package *pkg = NULL;

	ctx->cfg.enabled = false;
	ctx->cfg.auto_auth = true;
	ctx->cfg.hairpin = true;
	ctx->cfg.rogue_detect = true;
	ctx->cfg.guaranteed_mbps = 100;
	ctx->cfg.max_mbps = 2400;
	ctx->cfg.iptv_vlan = 0;
	/* Not in a config kept from an older release: on */
	ctx->cfg.onu_optical_fix = true;

	if (!u)
		return;
	if (uci_load(u, "zte_fttr", &pkg) == UCI_OK && pkg) {
		struct uci_element *e;
		uci_foreach_element(&pkg->sections, e) {
			struct uci_section *s = uci_to_section(e);
			if (strcmp(s->type, "fttr") == 0) {
				const char *v;
				if ((v = uci_lookup_option_string(u, s, "enabled")))
					ctx->cfg.enabled = atoi(v) != 0;
				if ((v = uci_lookup_option_string(u, s, "auth_mode")))
					ctx->cfg.auto_auth = strcmp(v, "whitelist") != 0;
				if ((v = uci_lookup_option_string(u, s, "hairpin")))
					ctx->cfg.hairpin = atoi(v) != 0;
				if ((v = uci_lookup_option_string(u, s, "rogue_detect")))
					ctx->cfg.rogue_detect = atoi(v) != 0;
				if ((v = uci_lookup_option_string(u, s, "guaranteed_mbps")))
					ctx->cfg.guaranteed_mbps = (uint32_t)atoi(v);
				if ((v = uci_lookup_option_string(u, s, "max_mbps")))
					ctx->cfg.max_mbps = (uint32_t)atoi(v);
				if ((v = uci_lookup_option_string(u, s, "iptv_vlan")))
					ctx->cfg.iptv_vlan = (uint16_t)atoi(v);
				if ((v = uci_lookup_option_string(u, s, "onu_optical_fix")))
					ctx->cfg.onu_optical_fix = atoi(v) != 0;
			} else if (strcmp(s->type, "onu") == 0) {
				const char *sn = uci_lookup_option_string(u, s, "sn");
				if (!sn || strlen(sn) < 8)
					continue;
				for (int i = 0; i < FTTR_MAX_ONUS; i++) {
					if ((ctx->onus[i].present && strcmp(ctx->onus[i].sn, sn) == 0) ||
					    !ctx->onus[i].present) {
						struct fttr_onu *o = &ctx->onus[i];
						if (!o->present) {
							o->present = true;
							o->onu_id = (uint8_t)i;
							o->omci_gem = (uint16_t)i;
							o->data_gem = (uint16_t)(0x0100U + i);
							o->alloc_id = (uint16_t)(0x0100U + i);
							snprintf(o->sn, sizeof(o->sn), "%s", sn);
							zx201_parse_gpon_sn(o->sn, o->raw_sn);
							snprintf(o->model, sizeof(o->model), "ZTE-FTTR-ONU");
						}
						const char *al = uci_lookup_option_string(u, s, "alias");
						if (al && al[0])
							snprintf(o->alias, sizeof(o->alias), "%s", al);
						const char *wl = uci_lookup_option_string(u, s, "whitelisted");
						o->whitelisted = !wl || atoi(wl) != 0;
						break;
					}
				}
			}
		}
	}
	uci_free_context(u);
}

static int ubus_fttr_status(struct ubus_context *ctx, struct ubus_object *obj,
			    struct ubus_request_data *req, const char *method,
			    struct blob_attr *msg)
{
	static struct blob_buf b;
	uint32_t online_cnt = 0;
	int64_t mono_now = fttr_mono_sec();

	(void)obj;
	(void)method;
	(void)msg;
	blob_buf_init(&b, 0);

	blobmsg_add_u8(&b, "hw_ready", g_ctx.hw_ready);
	blobmsg_add_u32(&b, "bip_errors", g_ctx.bip_watch_total);
	blobmsg_add_u32(&b, "bip_last_delta", g_ctx.bip_watch_last_delta);
	blobmsg_add_u32(&b, "relocks", g_ctx.relocks);
	blobmsg_add_u8(&b, "laser_on", g_ctx.laser_on);
	blobmsg_add_string(&b, "laser_guard", zx201_laser_lease_name(&g_ctx));
	blobmsg_add_u32(&b, "laser_lease_ms",
			g_ctx.lease_state == FTTR_LEASE_ARMED ? FTTR_LASER_LEASE_MS : 0U);
	blobmsg_add_u32(&b, "laser_forced_off", g_ctx.lease_forced);
	if (g_ctx.lease_state == FTTR_LEASE_ERROR)
		blobmsg_add_string(&b, "laser_guard_error", strerror(-g_ctx.lease_err));
	blobmsg_add_u8(&b, "calibrated", g_ctx.bosa.calibrated);
	blobmsg_add_u32(&b, "cal_crc32", g_ctx.bosa.cal_crc32);
	blobmsg_add_string(&b, "bob_chip", ux3326_chip_name(g_ctx.bosa.chip));
	blobmsg_add_u8(&b, "bob_id_ok", g_ctx.bosa.chip == FTTR_BOB_UX3326S ?
		       g_ctx.bosa.id_ok : g_ctx.bosa.i2c_fd >= 0);
	blobmsg_add_u8(&b, "cal_loaded", g_ctx.bosa.cal_loaded && !g_ctx.bosa.cal_rejected);
	blobmsg_add_string(&b, "cal_file", ux3326_cal_file_name(&g_ctx.bosa));
	if (g_ctx.bosa.chip == FTTR_BOB_UX3326S) {
		blobmsg_add_u32(&b, "cal_verify_errors", g_ctx.bosa.verify_errors);
		blobmsg_add_double(&b, "olt_bosa_rx_dbm", g_ctx.bosa.rx_power_dbm);
	}
	blobmsg_add_double(&b, "olt_tx_dbm", g_ctx.bosa.tx_power_dbm);
	blobmsg_add_double(&b, "olt_bias_ma", g_ctx.bosa.bias_ma);
	blobmsg_add_double(&b, "olt_temp_c", g_ctx.bosa.temp_c);
	blobmsg_add_double(&b, "olt_vcc_v", g_ctx.bosa.vcc_v);
	blobmsg_add_u8(&b, "rogue_alarm", g_ctx.rogue_alarm);
	blobmsg_add_u32(&b, "rogue_slot", (uint32_t)g_ctx.rogue_slot);
	blobmsg_add_u8(&b, "onu_optical_fix", g_ctx.cfg.onu_optical_fix);

	void *arr = blobmsg_open_array(&b, "onus");
	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		struct fttr_onu *o = &g_ctx.onus[i];
		uint32_t up_s = 0;

		if (!o->present)
			continue;
		if (o->online) {
			online_cnt++;
			if (o->online_since_mono > 0 && mono_now >= o->online_since_mono)
				up_s = (uint32_t)(mono_now - o->online_since_mono);
		}
		void *e = blobmsg_open_table(&b, NULL);
		blobmsg_add_u32(&b, "onu_id", o->onu_id);
		blobmsg_add_string(&b, "sn", o->sn);
		blobmsg_add_string(&b, "alias", o->alias[0] ? o->alias : o->sn);
		blobmsg_add_string(&b, "model", o->model);
		blobmsg_add_u8(&b, "online", o->online);
		blobmsg_add_u8(&b, "blocked", o->blocked);
		blobmsg_add_u8(&b, "whitelisted", o->whitelisted);
		blobmsg_add_string(&b, "state", onu_state_name(o->state));
		blobmsg_add_double(&b, "distance_m", o->distance_m);
		blobmsg_add_double(&b, "olt_rx_dbm", o->olt_rx_dbm);
		blobmsg_add_double(&b, "onu_rx_dbm", o->onu_rx_dbm);
		blobmsg_add_double(&b, "onu_tx_dbm", o->onu_tx_dbm);
		/* Levels corrected from dBuW; the raw ones as the ONU sent them */
		blobmsg_add_u8(&b, "onu_optical_fixed", o->onu_optical_fixed);
		if (o->onu_optical_fixed) {
			blobmsg_add_double(&b, "onu_rx_raw_dbm", o->onu_rx_raw_dbm);
			blobmsg_add_double(&b, "onu_tx_raw_dbm", o->onu_tx_raw_dbm);
		}
		blobmsg_add_u32(&b, "data_gem", o->data_gem);
		blobmsg_add_u32(&b, "uptime_s", up_s);
		void *uarr = blobmsg_open_array(&b, "unis");
		for (int p = 0; p < o->uni_count && p < FTTR_MAX_UNIS; p++) {
			void *ut = blobmsg_open_table(&b, NULL);
			blobmsg_add_u32(&b, "port", (uint32_t)(p + 1));
			blobmsg_add_u8(&b, "link", o->unis[p].link_up);
			blobmsg_add_u32(&b, "speed_mbps", o->unis[p].speed_mbps);
			blobmsg_add_u32(&b, "max_speed_mbps", o->unis[p].max_speed_mbps ? o->unis[p].max_speed_mbps : 1000U);
			blobmsg_add_u32(&b, "vlan_id", o->unis[p].vlan_id);
			blobmsg_close_table(&b, ut);
		}
		blobmsg_close_array(&b, uarr);
		blobmsg_close_table(&b, e);
	}
	blobmsg_close_array(&b, arr);
	blobmsg_add_u32(&b, "online_count", online_cnt);

	return ubus_send_reply(ctx, req, b.head);
}

enum {
	ACT_ONU_ID,
	ACT_CMD,
	__ACT_MAX,
};

static const struct blobmsg_policy act_policy[__ACT_MAX] = {
	[ACT_ONU_ID] = { .name = "onu_id", .type = BLOBMSG_TYPE_INT32 },
	[ACT_CMD]    = { .name = "cmd",    .type = BLOBMSG_TYPE_STRING },
};

static struct uloop_timeout g_relight_timer;

static void cancel_pending_relight(void)
{
	g_ctx.relight_pending = false;
	uloop_timeout_cancel(&g_relight_timer);
}

static void relight_timer_cb(struct uloop_timeout *t)
{
	(void)t;
	zx201_olt_relight_complete(&g_ctx);
	fttr_sync_datapath_sysfs(&g_ctx, true);
	uloop_timeout_set(&g_poll_timer, 500);
}

void fttr_schedule_relight(struct fttr_ctx *ctx, int delay_ms)
{
	if (ctx != &g_ctx)
		return;
	g_relight_timer.cb = relight_timer_cb;
	uloop_timeout_set(&g_relight_timer, delay_ms > 0 ? delay_ms : (int)FTTR_RELOCK_MS);
}

static void lease_timer_cb(struct uloop_timeout *t)
{
	zx201_laser_lease_feed(&g_ctx);
	if (g_ctx.lease_lost) {
		zx201_olt_laser_lease_lost(&g_ctx);
		fttr_sync_datapath_sysfs(&g_ctx, true);
	}
	uloop_timeout_set(t, FTTR_LASER_LEASE_FEED_MS);
}

static struct uloop_timeout g_lease_timer = { .cb = lease_timer_cb };

static int ubus_fttr_action(struct ubus_context *ctx, struct ubus_object *obj,
			    struct ubus_request_data *req, const char *method,
			    struct blob_attr *msg)
{
	struct blob_attr *tb[__ACT_MAX];
	static struct blob_buf b;
	int rc = 0;

	(void)obj;
	(void)method;
	blobmsg_parse(act_policy, __ACT_MAX, tb, blob_data(msg), blob_len(msg));
	const char *cmd = tb[ACT_CMD] ? blobmsg_get_string(tb[ACT_CMD]) : "";
	int onu_id = tb[ACT_ONU_ID] ? (int)blobmsg_get_u32(tb[ACT_ONU_ID]) : -1;

	g_ctx.idle_ticks = 0;
	if (strcmp(cmd, "laser_on") == 0) {
		cancel_pending_relight();
		/* A UX3326S in an I2C fault cannot be lit now: light it when
		 * it comes back instead of dropping the request.
		 */
		if (g_ctx.bosa.i2c_fault)
			g_ctx.bosa.i2c_fault_lit = true;
		rc = zx201_olt_set_laser(&g_ctx, g_ctx.bosa.calibrated);
		uloop_timeout_set(&g_poll_timer, 500);
	} else if (strcmp(cmd, "laser_off") == 0) {
		cancel_pending_relight();
		/* Nor may a UX3326S coming back from an I2C fault light it */
		g_ctx.bosa.i2c_fault_lit = false;
		rc = zx201_olt_set_laser(&g_ctx, false);
	} else if (strcmp(cmd, "rescan") == 0) {
		(void)zx201_olt_poll_ploam_and_ranging(&g_ctx);
		uloop_timeout_set(&g_poll_timer, 1000);
	} else if (strcmp(cmd, "reboot_onu") == 0 && onu_id >= 0) {
		rc = zx201_olt_reboot_onu(&g_ctx, (uint8_t)onu_id);
	} else if (strcmp(cmd, "isolate_onu") == 0 && onu_id >= 0) {
		rc = zx201_olt_isolate_onu(&g_ctx, (uint8_t)onu_id, true);
	} else if (strcmp(cmd, "unisolate_onu") == 0 && onu_id >= 0) {
		g_ctx.rogue_alarm = false;
		rc = zx201_olt_isolate_onu(&g_ctx, (uint8_t)onu_id, false);
	} else {
		rc = -EINVAL;
	}

	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", rc == 0);
	blobmsg_add_u32(&b, "code", (uint32_t)(rc < 0 ? -rc : 0));
	return ubus_send_reply(ctx, req, b.head);
}

static int ubus_fttr_reload(struct ubus_context *ctx, struct ubus_object *obj,
			    struct ubus_request_data *req, const char *method,
			    struct blob_attr *msg)
{
	static struct blob_buf b;

	(void)obj;
	(void)method;
	(void)msg;
	load_uci_config(&g_ctx);
	cancel_pending_relight();
	g_ctx.idle_ticks = 0;
	if (!g_ctx.cfg.enabled) {
		for (int i = 0; i < FTTR_MAX_ONUS; i++)
			g_ctx.onus[i].online = false;
	}
	/* onu_optical_fix shows at once, not at the next ANI-G reply */
	for (int i = 0; i < FTTR_MAX_ONUS; i++)
		omci_olt_optical_apply(&g_ctx, &g_ctx.onus[i]);
	fttr_sync_datapath_sysfs(&g_ctx, true);
	/* The new config decides what a UX3326S back from an I2C fault does */
	if (g_ctx.bosa.i2c_fault)
		g_ctx.bosa.i2c_fault_lit = g_ctx.cfg.enabled;
	if (g_ctx.hw_ready)
		(void)zx201_olt_set_laser(&g_ctx, g_ctx.cfg.enabled && g_ctx.bosa.calibrated);
	uloop_timeout_set(&g_poll_timer, 500);

	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ok", true);
	return ubus_send_reply(ctx, req, b.head);
}

static const struct ubus_method fttr_methods[] = {
	UBUS_METHOD_NOARG("status", ubus_fttr_status),
	UBUS_METHOD("action", ubus_fttr_action, act_policy),
	UBUS_METHOD_NOARG("reload", ubus_fttr_reload),
};

static struct ubus_object_type fttr_obj_type =
	UBUS_OBJECT_TYPE("zte.fttr", fttr_methods);

static struct ubus_object fttr_obj = {
	.name = "zte.fttr",
	.type = &fttr_obj_type,
	.methods = fttr_methods,
	.n_methods = ARRAY_SIZE(fttr_methods),
};

static void omci_fd_cb(struct uloop_fd *u, unsigned int events)
{
	(void)u;
	if (events & ULOOP_READ)
		omci_olt_handle_rx(&g_ctx);
}

/* Repeats OMCI requests that went unanswered while a slave is provisioned */
static void prov_timer_cb(struct uloop_timeout *t)
{
	if (omci_olt_provision_tick(&g_ctx))
		uloop_timeout_set(t, 250);
}

static struct uloop_timeout g_prov_timer = { .cb = prov_timer_cb };

static void poll_timer_cb(struct uloop_timeout *t)
{
	int next_ms = 2000;

	if (g_ctx.relight_pending) {
		uloop_timeout_set(t, 500);
		return;
	}
	if (!g_ctx.cfg.enabled || !g_ctx.laser_on) {
		ux3326_poll_ddm_and_lut(&g_ctx);
		zx201_led_update(&g_ctx);
		uloop_timeout_set(t, 10000);
		return;
	}

	ux3326_poll_ddm_and_lut(&g_ctx);
	if (zx201_olt_poll_ploam_and_ranging(&g_ctx)) {
		g_ctx.idle_ticks = 0;
		bool ranging_pending = false;
		for (int i = 0; i < FTTR_MAX_ONUS; i++) {
			if (g_ctx.onus[i].present &&
			    g_ctx.onus[i].state == ONU_STATE_O4_RANGING) {
				ranging_pending = true;
				break;
			}
		}
		next_ms = ranging_pending ? 150 : 2000;
	} else {
		/* Issue #136 lesson: smooth Quiet Window backoff with 0 slave ONUs */
		if (g_ctx.idle_ticks < 32U)
			g_ctx.idle_ticks++;
		next_ms = (g_ctx.idle_ticks < 5U) ? 2000 :
			  (g_ctx.idle_ticks < 15U) ? 5000 : 10000;
	}
	zx201_led_update(&g_ctx);
	fttr_sync_datapath_sysfs(&g_ctx, false);
	if (!g_prov_timer.pending)
		uloop_timeout_set(&g_prov_timer, 250);
	uloop_timeout_set(t, next_ms);
}

int main(int argc, char **argv)
{
	if (argc > 1 && strcmp(argv[1], "--stop-hw") == 0)
		return fttr_stop_hw_only();
	if (argc > 1 && strcmp(argv[1], "--diag") == 0) {
		int r1 = zx201_olt_diag();
		int r2 = ux3326_diag();
		return (r1 == 0 && r2 == 0) ? 0 : 1;
	}
	if (argc >= 3 && strcmp(argv[1], "--reg") == 0) {
		struct fttr_ctx tmp;
		memset(&tmp, 0, sizeof(tmp));
		tmp.periph_fd = open("/dev/peripheral", O_RDWR | O_CLOEXEC);
		if (tmp.periph_fd < 0) {
			fprintf(stderr, "zte-fttrd: open /dev/peripheral failed: %s\n",
				strerror(errno));
			return 1;
		}
		uint32_t addr = (uint32_t)strtoul(argv[2], NULL, 0);
		if (argc >= 4) {
			uint32_t wv = (uint32_t)strtoul(argv[3], NULL, 0);
			int wrc = zx201_reg_write(&tmp, addr, wv);
			printf("W 0x%06x = 0x%08x (rc=%d)\n", addr, wv, wrc);
		}
		uint32_t rv = 0;
		int rrc = zx201_reg_read(&tmp, addr, &rv);
		printf("R 0x%06x = 0x%08x (rc=%d)\n", addr, rv, rrc);
		close(tmp.periph_fd);
		return rrc == 0 ? 0 : 1;
	}

	memset(&g_ctx, 0, sizeof(g_ctx));
	g_ctx.periph_fd = -1;
	g_ctx.omci_sock = -1;
	g_ctx.bosa.i2c_fd = -1;
	g_ctx.bosa.last_lut_idx = -1;
	g_ctx.rogue_slot = -1;

	/* uloop_init() installs async-signal-safe SIGINT/SIGTERM handlers that
	 * exit uloop_run() cleanly so laser shutoff executes in process context.
	 */
	uloop_init();
	load_uci_config(&g_ctx);
	fttr_sync_datapath_sysfs(&g_ctx, true);

	int omci_rc = omci_olt_open(&g_ctx);
	if (omci_rc < 0)
		fprintf(stderr, "zte-fttrd: omci_olt_open(mini-olt) failed (%d); OMCI disabled\n",
			omci_rc);
	int olt_rc = zx201_olt_hw_init(&g_ctx);
	int bosa_rc = ux3326_init(&g_ctx);
	if (olt_rc == 0 && bosa_rc == 0 && g_ctx.cfg.enabled && g_ctx.bosa.calibrated) {
		(void)zx201_olt_set_laser(&g_ctx, true);
		usleep(5000);
		ux3326_poll_ddm_and_lut(&g_ctx);
	}

	if (g_ctx.omci_sock >= 0) {
		g_omci_ufd.fd = g_ctx.omci_sock;
		g_omci_ufd.cb = omci_fd_cb;
		uloop_fd_add(&g_omci_ufd, ULOOP_READ);
	}

	g_ubus = ubus_connect(NULL);
	if (g_ubus) {
		ubus_add_uloop(g_ubus);
		(void)ubus_add_object(g_ubus, &fttr_obj);
	}

	g_poll_timer.cb = poll_timer_cb;
	uloop_timeout_set(&g_poll_timer, 1000);
	uloop_timeout_set(&g_lease_timer, FTTR_LASER_LEASE_FEED_MS);
	uloop_run();

	cancel_pending_relight();
	uloop_timeout_cancel(&g_lease_timer);
	/* Guaranteed laser safety shutdown (paired with kernel .release fallback) */
	(void)zx201_olt_set_laser(&g_ctx, false);
	(void)zx201_reg_write(&g_ctx, ZX201_REG_GPIO_OUT, 0U);
	write_sysfs_str("/sys/class/net/fttr0/device/fttr_onu_mask", "0x00000000\n");
	if (g_ubus)
		ubus_free(g_ubus);
	omci_olt_close(&g_ctx);
	ux3326_close(&g_ctx);
	if (g_ctx.periph_fd >= 0)
		close(g_ctx.periph_fd);
	uloop_done();
	return 0;
}
