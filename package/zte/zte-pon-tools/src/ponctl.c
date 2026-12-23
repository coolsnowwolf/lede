/* SPDX-License-Identifier: GPL-2.0-only */
#include "zte_pond.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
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
#include <syslog.h>
#include <unistd.h>

#ifdef __linux__
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <net/if.h>
#include <net/if_arp.h>
#endif

struct pon_sysfs_extra {
	uint64_t irq_cnt;
	uint32_t sn_burst_tx_cnt;
	uint32_t key_ctrl_rx;
	uint32_t key_report_tx;
	char xgmac_sn_reg[24];
	char last_ploam_id[16];
	char serdes_sequence[32];
	char init_stage[24];
	bool regid_set;
};

struct pon_optical_telemetry {
	char i2c_bus[16];
	char chip[16];
	char calib_chip[16];
	char calib_status[24];
	char calib_part[16];
	char calib_source[128];
	char calib_req_mode[16];
	bool calib_mode_fallback;
	int calib_bus;
	uint32_t calib_bytes;
	bool calib_busy;
	char a2_status[16];
	char a2_page[16];
	char apd_lut_head[32];
	bool calibrated;
	bool valid_ddm;
	double temp_c;
	double vcc_v;
	double tx_bias_ma;
	double tx_power_dbm;
	double rx_power_dbm;
	double tx_power_raw_dbm;
	double rx_power_raw_dbm;
	double ddm_tx_offset_db;
	double ddm_rx_offset_db;
};

struct pon_netdev_stat {
	char name[24];
	char mac[24];
	bool present;
	char operstate[16];
	int carrier;
	uint64_t rx_packets;
	uint64_t rx_bytes;
	uint64_t tx_packets;
	uint64_t tx_bytes;
};

static bool read_first_line(const char *path, char *out, size_t out_sz)
{
	FILE *fp;
	size_t n;

	if (out && out_sz)
		out[0] = '\0';
	fp = fopen(path, "r");
	if (!fp)
		return false;
	if (!fgets(out, (int)out_sz, fp)) {
		fclose(fp);
		return false;
	}
	fclose(fp);
	n = strlen(out);
	while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' '))
		out[--n] = '\0';
	return true;
}

static uint64_t read_u64_file(const char *path)
{
	char buf[48];

	if (!read_first_line(path, buf, sizeof(buf)))
		return 0;
	return (uint64_t)strtoull(buf, NULL, 10);
}

static void read_netdev_stat(const char *ifname, struct pon_netdev_stat *st)
{
	char path[160], tmp[32];
	struct stat sb;

	memset(st, 0, sizeof(*st));
	snprintf(st->name, sizeof(st->name), "%s", ifname);
	snprintf(path, sizeof(path), "/sys/class/net/%s", ifname);
	if (stat(path, &sb) != 0)
		return;

	st->present = true;
	snprintf(path, sizeof(path), "/sys/class/net/%s/address", ifname);
	(void)read_first_line(path, st->mac, sizeof(st->mac));

	snprintf(path, sizeof(path), "/sys/class/net/%s/operstate", ifname);
	if (!read_first_line(path, st->operstate, sizeof(st->operstate)))
		snprintf(st->operstate, sizeof(st->operstate), "unknown");

	snprintf(path, sizeof(path), "/sys/class/net/%s/carrier", ifname);
	if (read_first_line(path, tmp, sizeof(tmp)))
		st->carrier = atoi(tmp);

	snprintf(path, sizeof(path), "/sys/class/net/%s/statistics/rx_packets", ifname);
	st->rx_packets = read_u64_file(path);
	snprintf(path, sizeof(path), "/sys/class/net/%s/statistics/rx_bytes", ifname);
	st->rx_bytes = read_u64_file(path);
	snprintf(path, sizeof(path), "/sys/class/net/%s/statistics/tx_packets", ifname);
	st->tx_packets = read_u64_file(path);
	snprintf(path, sizeof(path), "/sys/class/net/%s/statistics/tx_bytes", ifname);
	st->tx_bytes = read_u64_file(path);
}

static size_t collect_pon_vlan_stats(const char *base_dev,
				     struct pon_netdev_stat *out, size_t cap)
{
	DIR *dir;
	struct dirent *de;
	char prefix[24];
	size_t plen, n = 0;

	snprintf(prefix, sizeof(prefix), "%s.", base_dev);
	plen = strlen(prefix);
	dir = opendir("/sys/class/net");
	if (!dir)
		return 0;

	while ((de = readdir(dir)) != NULL && n < cap) {
		if (strncmp(de->d_name, prefix, plen) == 0 &&
		    isdigit((unsigned char)de->d_name[plen])) {
			read_netdev_stat(de->d_name, &out[n++]);
		}
	}
	closedir(dir);
	return n;
}

static void load_sysfs_extra(const char *netdev, struct pon_sysfs_extra *ex)
{
	char path[160], line[256];
	FILE *fp;

	memset(ex, 0, sizeof(*ex));
	snprintf(ex->serdes_sequence, sizeof(ex->serdes_sequence), "native");

	snprintf(path, sizeof(path), "/sys/class/net/%s/device/pon_status", netdev);
	fp = fopen(path, "r");
	if (!fp)
		fp = fopen("/sys/kernel/debug/zx279133_pon/status", "r");
	if (!fp)
		return;

	while (fgets(line, sizeof(line), fp)) {
		char *eq = strchr(line, '=');
		size_t vlen;

		if (!eq)
			continue;
		*eq++ = '\0';
		vlen = strlen(eq);
		while (vlen > 0 && (eq[vlen - 1] == '\n' || eq[vlen - 1] == '\r'))
			eq[--vlen] = '\0';

		if (!strcmp(line, "irq_cnt"))
			ex->irq_cnt = (uint64_t)strtoull(eq, NULL, 0);
		else if (!strcmp(line, "sn_burst_tx_cnt"))
			ex->sn_burst_tx_cnt = (uint32_t)strtoul(eq, NULL, 0);
		else if (!strcmp(line, "key_ctrl_rx"))
			ex->key_ctrl_rx = (uint32_t)strtoul(eq, NULL, 0);
		else if (!strcmp(line, "key_report_tx"))
			ex->key_report_tx = (uint32_t)strtoul(eq, NULL, 0);
		else if (!strcmp(line, "xgmac_sn_reg"))
			snprintf(ex->xgmac_sn_reg, sizeof(ex->xgmac_sn_reg), "%s", eq);
		else if (!strcmp(line, "last_ploam_id"))
			snprintf(ex->last_ploam_id, sizeof(ex->last_ploam_id), "%s", eq);
		else if (!strcmp(line, "serdes_sequence"))
			snprintf(ex->serdes_sequence, sizeof(ex->serdes_sequence), "%s", eq);
		else if (!strcmp(line, "init_stage"))
			snprintf(ex->init_stage, sizeof(ex->init_stage), "%s", eq);
		else if (!strcmp(line, "regid_set"))
			ex->regid_set = strcmp(eq, "1") == 0;
	}
	fclose(fp);
}

static const char *resolve_init_stage(bool have_drv,
				      const struct zte_pon_info *info,
				      const struct pon_sysfs_extra *ex)
{
	if (ex && ex->init_stage[0])
		return ex->init_stage;
	if (!have_drv)
		return "unloaded";
	return (info && info->initialized) ? "ready" : "disabled";
}

static bool pon_driver_is_active(bool have_drv,
				 const struct zte_pon_info *info,
				 const char *init_stage)
{
	return have_drv && info && info->initialized &&
	       (!init_stage || strcmp(init_stage, "disabled") != 0);
}

static void append_diag_json(struct zte_strbuf *sb,
			     const struct zte_uci_cfg *ucfg,
			     const struct zte_pon_info *info, bool have_drv)
{
	/* PON optical master switch, same rule as zte-pond.init */
	sb_appendf(sb, ",\"master_switch\":{\"enabled\":%s,\"set\":%s,\"raw\":",
		   ucfg->enabled ? "true" : "false",
		   ucfg->enabled_set ? "true" : "false");
	sb_put_json_str(sb, ucfg->enabled_raw);
	sb_puts(sb, "}");

	/* Which SN goes where; raw values on purpose (no masking) */
	sb_puts(sb, ",\"sn_info\":{\"source\":");
	sb_put_json_str(sb, ucfg->sn_source);
	sb_puts(sb, ",\"configured\":");
	sb_put_json_str(sb, ucfg->sn);
	sb_appendf(sb, ",\"invalid\":%s,\"rejected\":",
		   ucfg->sn_rejected[0] ? "true" : "false");
	sb_put_json_str(sb, ucfg->sn_rejected);
	sb_puts(sb, ",\"rejected_from\":");
	sb_put_json_str(sb, ucfg->sn_rejected_from);
	sb_puts(sb, ",\"omci\":");
	sb_put_json_str(sb, ucfg->sn_omci);
	sb_puts(sb, ",\"driver\":");
	sb_put_json_str(sb, have_drv ? info->sn : "");
	sb_puts(sb, "}");
}

#ifdef __linux__
static int i2c_reg_read(int fd, uint8_t addr, uint8_t reg, uint8_t *out, uint16_t len)
{
	struct i2c_msg msgs[2];
	struct i2c_rdwr_ioctl_data rdwr;

	msgs[0].addr = addr;
	msgs[0].flags = 0;
	msgs[0].len = 1;
	msgs[0].buf = &reg;

	msgs[1].addr = addr;
	msgs[1].flags = I2C_M_RD;
	msgs[1].len = len;
	msgs[1].buf = out;

	rdwr.msgs = msgs;
	rdwr.nmsgs = 2;
	return ioctl(fd, I2C_RDWR, &rdwr) < 0 ? -errno : 0;
}

static int i2c_reg_read_bytewise(int fd, uint8_t addr, uint8_t reg,
				 uint8_t *out, uint16_t len)
{
	uint16_t i;
	int rc;

	for (i = 0; i < len; i++) {
		rc = i2c_reg_read(fd, addr, (uint8_t)(reg + i), &out[i], 1U);
		if (rc != 0)
			return rc;
	}
	return 0;
}

static double mw_to_dbm(double mw)
{
	if (mw <= 0.0001)
		return -40.0;
	return 10.0 * log10(mw);
}
#endif

static void read_optical_telemetry(int bus_override, int mode_hint,
				   bool pon_active, bool allow_raw,
				   double tx_offset_db,
				   double rx_offset_db,
				   struct pon_optical_telemetry *opt)
{
	char mtd_dev[64], mtd_idx[32], line[256];
	FILE *fp;
	int bus;

	memset(opt, 0, sizeof(*opt));
	opt->calib_bus = -1;
	opt->ddm_tx_offset_db = tx_offset_db;
	opt->ddm_rx_offset_db = rx_offset_db;
	snprintf(opt->chip, sizeof(opt->chip), "unknown");
	snprintf(opt->calib_chip, sizeof(opt->calib_chip), "unknown");
	snprintf(opt->i2c_bus, sizeof(opt->i2c_bus), "unavailable");
	snprintf(opt->a2_status, sizeof(opt->a2_status), "unavailable");
	snprintf(opt->a2_page, sizeof(opt->a2_page), "unavailable");
	snprintf(opt->apd_lut_head, sizeof(opt->apd_lut_head), "readonly");
	snprintf(opt->calib_source, sizeof(opt->calib_source), "none");
	opt->calib_bytes = 0U;

	if (zte_find_mtd_dev("GN25L95_datas", mtd_dev, sizeof(mtd_dev),
			     mtd_idx, sizeof(mtd_idx)) == 0 ||
	    zte_find_mtd_dev("GN25L95-datas", mtd_dev, sizeof(mtd_dev),
			     mtd_idx, sizeof(mtd_idx)) == 0 ||
	    zte_find_mtd_dev("parameter tags", mtd_dev, sizeof(mtd_dev),
			     mtd_idx, sizeof(mtd_idx)) == 0 ||
	    zte_find_mtd_dev("wlan", mtd_dev, sizeof(mtd_dev),
			     mtd_idx, sizeof(mtd_idx)) == 0 ||
	    zte_find_mtd_dev("wlan_ext", mtd_dev, sizeof(mtd_dev),
			     mtd_idx, sizeof(mtd_idx)) == 0 ||
	    zte_find_mtd_dev("usercfg", mtd_dev, sizeof(mtd_dev),
			     mtd_idx, sizeof(mtd_idx)) == 0) {
		snprintf(opt->calib_part, sizeof(opt->calib_part), "%.15s", mtd_idx);
		snprintf(opt->calib_status, sizeof(opt->calib_status), "partition_present");
	} else {
		snprintf(opt->calib_part, sizeof(opt->calib_part), "missing");
		snprintf(opt->calib_status, sizeof(opt->calib_status), "missing");
	}

	fp = fopen(ZTE_PON_CALIB_STATE, "r");
	if (fp) {
		while (fgets(line, sizeof(line), fp)) {
			char *eq = strchr(line, '=');
			size_t vlen;

			if (!eq)
				continue;
			*eq++ = '\0';
			vlen = strlen(eq);
			while (vlen > 0 && (eq[vlen - 1] == '\n' || eq[vlen - 1] == '\r'))
				eq[--vlen] = '\0';
			if (!strcmp(line, "calib_status") && *eq)
				snprintf(opt->calib_status, sizeof(opt->calib_status), "%s", eq);
			else if (!strcmp(line, "calib_part") && *eq)
				snprintf(opt->calib_part, sizeof(opt->calib_part), "%.15s", eq);
			else if (!strcmp(line, "calib_bytes") && *eq)
				opt->calib_bytes = (uint32_t)strtoul(eq, NULL, 10);
			else if (!strcmp(line, "calib_bus") && *eq) {
				char *end;
				long value = strtol(eq, &end, 10);

				if (end != eq && !*end && value >= 0 && value < INT_MAX)
					opt->calib_bus = (int)value;
			} else if ((!strcmp(line, "apd_lut_head") || !strcmp(line, "bosa_apd_lut_c0")) && *eq)
				snprintf(opt->apd_lut_head, sizeof(opt->apd_lut_head), "%s", eq);
			else if ((!strcmp(line, "calib_chip") || !strcmp(line, "chip")) && *eq)
				snprintf(opt->calib_chip, sizeof(opt->calib_chip), "%s", eq);
			else if (!strcmp(line, "calib_source") && *eq)
				snprintf(opt->calib_source, sizeof(opt->calib_source), "%s", eq);
			else if (!strcmp(line, "calib_requested_mode") && *eq)
				snprintf(opt->calib_req_mode, sizeof(opt->calib_req_mode), "%s", eq);
			else if (!strcmp(line, "calib_mode_fallback") && *eq)
				opt->calib_mode_fallback = (strcmp(eq, "1") == 0);
		}
		fclose(fp);
	}

	opt->calib_busy = zte_is_calib_lock_active();
	bus = bus_override >= 0 ? bus_override :
	      zte_find_active_pon_i2c_bus(mode_hint);
	if (bus < 0)
		return;
	/* On ZX279511 boards (e.g. CMDC DCMG150) where GPON calibration and
	 * live A2 DDM sit on the primary I2C bus rather than the aux bus,
	 * prefer the calibrated bus unless the caller explicitly passed -b. */
	if (bus_override < 0 && opt->calib_bus >= 0 && opt->calib_bus != bus &&
	    strstr(opt->calib_chip, "ZX279511"))
		bus = opt->calib_bus;
	snprintf(opt->i2c_bus, sizeof(opt->i2c_bus), "%d", bus);
	opt->calibrated = zte_bosa_calib_status_ok(opt->calib_status) &&
			  (opt->calib_bus < 0 || opt->calib_bus == bus);
	if (bus == opt->calib_bus)
		snprintf(opt->chip, sizeof(opt->chip), "%s", opt->calib_chip);
	if (opt->calib_busy) {
		snprintf(opt->a2_status, sizeof(opt->a2_status), "busy");
		return;
	}

#ifdef __linux__
	{
		char dev[32];
		uint8_t page = 0, a2[10] = { 0 };
		int fd = -1;
		bool all_zero = true;
		int i;

		snprintf(dev, sizeof(dev), "/dev/i2c-%d", bus);
		fd = open(dev, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			return;

		if (i2c_reg_read(fd, 0x51U, 0x7fU, &page, 1U) == 0)
			snprintf(opt->a2_page, sizeof(opt->a2_page), "0x%02x", page);

		if (!allow_raw && (!pon_active || !opt->calibrated)) {
			snprintf(opt->a2_status, sizeof(opt->a2_status), "%s",
				 !pon_active ? "disabled" : "uncalibrated");
			close(fd);
			return;
		}

		/* Aux GPON BOSAs and ZX279511 A2 DDM do not auto-increment reliably. */
		if (((bus == zte_find_gpon_i2c_bus() ||
		      strstr(opt->chip, "ZX279511")) ?
		     i2c_reg_read_bytewise(fd, 0x51U, 0x60U, a2, 10U) :
		     i2c_reg_read(fd, 0x51U, 0x60U, a2, 10U)) == 0) {
			for (i = 0; i < 10; i++) {
				if (a2[i] != 0U) {
					all_zero = false;
					break;
				}
			}
			if (all_zero) {
				snprintf(opt->a2_status, sizeof(opt->a2_status), "all-zero");
			} else {
				int16_t temp_raw = (int16_t)(((uint16_t)a2[0] << 8) | a2[1]);
				uint16_t vcc_raw = (uint16_t)(((uint16_t)a2[2] << 8) | a2[3]);
				uint16_t bias_raw = (uint16_t)(((uint16_t)a2[4] << 8) | a2[5]);
				uint16_t tx_raw = (uint16_t)(((uint16_t)a2[6] << 8) | a2[7]);
				uint16_t rx_raw = (uint16_t)(((uint16_t)a2[8] << 8) | a2[9]);

				double tx_mw = (double)tx_raw * 0.0001;
				double rx_mw = (double)rx_raw * 0.0001;

				snprintf(opt->a2_status, sizeof(opt->a2_status), "%s",
					 (allow_raw && !opt->calibrated) ? "raw-uncal" : "raw");
				opt->valid_ddm = true;
				opt->temp_c = (double)temp_raw / 256.0;
				opt->vcc_v = (double)vcc_raw * 0.0001;
				opt->tx_bias_ma = (double)bias_raw * 0.002;
				opt->tx_power_raw_dbm = mw_to_dbm(tx_mw);
				opt->rx_power_raw_dbm = mw_to_dbm(rx_mw);
				opt->tx_power_dbm = (tx_mw > 0.0001)
					? (opt->tx_power_raw_dbm + opt->ddm_tx_offset_db)
					: opt->tx_power_raw_dbm;
				opt->rx_power_dbm = (rx_mw > 0.0001)
					? (opt->rx_power_raw_dbm + opt->ddm_rx_offset_db)
					: opt->rx_power_raw_dbm;
			}
		}
		close(fd);
	}
#else
	(void)pon_active;
	(void)allow_raw;
#endif
}

static bool json_container_is_complete(const char *s, size_t len)
{
	char stack[64];
	size_t i = 0;
	int depth = 0;
	bool in_str = false;
	bool esc = false;

	if (!s || len < 2U)
		return false;

	while (i < len && isspace((unsigned char)s[i]))
		i++;
	if (i >= len || (s[i] != '{' && s[i] != '['))
		return false;

	for (; i < len; i++) {
		char c = s[i];

		if (in_str) {
			if (esc) {
				esc = false;
			} else if (c == '\\') {
				esc = true;
			} else if (c == '"') {
				in_str = false;
			}
			continue;
		}

		if (c == '"') {
			in_str = true;
		} else if (c == '{' || c == '[') {
			if (depth >= (int)sizeof(stack))
				return false;
			stack[depth++] = (c == '{') ? '}' : ']';
		} else if (c == '}' || c == ']') {
			if (depth <= 0 || stack[depth - 1] != c)
				return false;
			depth--;
			if (depth == 0) {
				for (i++; i < len; i++) {
					if (!isspace((unsigned char)s[i]))
						return false;
				}
				return true;
			}
		}
	}

	return false;
}

static bool query_pond_ipc(const char *sock_path, const char *cmd,
			   struct zte_strbuf *out)
{
	struct sockaddr_un sun;
	struct timeval tv;
	char buf[2048];
	size_t cmd_len, off = 0;
	int fd;
	ssize_t n;
	bool read_err = false;

	if (out->buf) {
		out->len = 0;
		out->buf[0] = '\0';
	}

	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return false;

	tv.tv_sec = 2;
	tv.tv_usec = 0;
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	snprintf(sun.sun_path, sizeof(sun.sun_path), "%s",
		 sock_path ? sock_path : ZTE_PON_SOCK_PATH);
	if (connect(fd, (struct sockaddr *)&sun, sizeof(sun)) < 0) {
		close(fd);
		return false;
	}

	cmd_len = strlen(cmd);
	while (off < cmd_len) {
		n = write(fd, cmd + off, cmd_len - off);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			close(fd);
			return false;
		}
		if (n == 0) {
			close(fd);
			return false;
		}
		off += (size_t)n;
	}

	for (;;) {
		n = read(fd, buf, sizeof(buf) - 1U);
		if (n > 0) {
			buf[n] = '\0';
			sb_puts(out, buf);
			continue;
		}
		if (n == 0)
			break;
		if (errno == EINTR)
			continue;
		read_err = true;
		break;
	}
	close(fd);

	if (read_err) {
		if (out->buf) {
			out->len = 0;
			out->buf[0] = '\0';
		}
		return false;
	}

	while (out->len > 0 &&
	       (out->buf[out->len - 1] == '\n' || out->buf[out->len - 1] == '\r')) {
		out->buf[--out->len] = '\0';
	}
	if (!json_container_is_complete(out->buf, out->len)) {
		if (out->buf) {
			out->len = 0;
			out->buf[0] = '\0';
		}
		return false;
	}
	return true;
}

static void append_netdev_json(struct zte_strbuf *sb,
			       const struct pon_netdev_stat *st,
			       bool include_name)
{
	sb_puts(sb, "{");
	if (include_name) {
		sb_puts(sb, "\"name\":");
		sb_put_json_str(sb, st->name);
		sb_puts(sb, ",");
	}
	if (st->mac[0]) {
		sb_puts(sb, "\"mac\":");
		sb_put_json_str(sb, st->mac);
		sb_puts(sb, ",");
	}
	sb_appendf(sb, "\"present\":%s,\"operstate\":",
		   st->present ? "true" : "false");
	sb_put_json_str(sb, st->operstate[0] ? st->operstate : "down");
	sb_appendf(sb,
		   ",\"carrier\":%d,\"rx_packets\":%llu,\"rx_bytes\":%llu,"
		   "\"tx_packets\":%llu,\"tx_bytes\":%llu}",
		   st->carrier,
		   (unsigned long long)st->rx_packets,
		   (unsigned long long)st->rx_bytes,
		   (unsigned long long)st->tx_packets,
		   (unsigned long long)st->tx_bytes);
}

static int open_pon_rdonly(const char *dev_path, struct zte_pon_info *info_out)
{
	int fd = open(dev_path, O_RDONLY | O_CLOEXEC);

	if (fd < 0)
		return -errno;
	if (info_out) {
		memset(info_out, 0, sizeof(*info_out));
		if (ioctl(fd, ZTE_PON_IOC_GET_INFO, info_out) < 0) {
			int err = -errno;

			close(fd);
			return err;
		}
	}
	return fd;
}

static const char *l2br_vlan_act_str(uint8_t act)
{
	switch (act) {
	case ZTE_PON_VLAN_TRANSLATE:
		return "translate";
	case ZTE_PON_VLAN_PUSH_ANI:
		return "push_ani";
	default:
		return "pass";
	}
}

static void format_lan_ports_mask(uint8_t port_mask, uint8_t tag_mask,
				  uint16_t lan_vid, bool vlan_filtered,
				  char *out, size_t out_sz)
{
	size_t off = 0;
	int p;

	if (!out_sz)
		return;
	out[0] = '\0';
	for (p = 1; p <= 6; p++) {
		uint8_t bit = (uint8_t)(1U << p);
		int n;

		if (!(port_mask & bit))
			continue;
		if (tag_mask & bit) {
			n = snprintf(out + off, out_sz - off,
				     vlan_filtered ? "%slan%d:t(%u)" : "%slan%d.%u",
				     off ? "," : "", p, (unsigned int)lan_vid);
		} else {
			n = snprintf(out + off, out_sz - off, "%slan%d",
				     off ? "," : "", p);
		}
		if (n < 0 || (size_t)n >= out_sz - off)
			break;
		off += (size_t)n;
	}
	if (!out[0])
		snprintf(out, out_sz, "-");
}

static bool read_l2br_status(const char *dev_path,
			     struct zte_pon_l2br_status *out)
{
	int fd;
	bool ok;

	memset(out, 0, sizeof(*out));
	fd = open(dev_path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	ok = (ioctl(fd, ZTE_PON_IOC_GET_L2BR, out) == 0);
	close(fd);
	return ok;
}

static void append_l2br_json(struct zte_strbuf *sb,
			     const struct zte_pon_l2br_status *l2,
			     bool supported)
{
	unsigned int k, first = 1;
	uint32_t sdet_in = l2->sdet_pon_in_ok & 0xffffU;
	uint32_t sdet_ok = (l2->sdet_pon_in_ok >> 16) & 0xffffU;
	uint32_t sdet_eop = l2->sdet_pon_eop_out & 0xffffU;
	uint32_t sdet_out = (l2->sdet_pon_eop_out >> 16) & 0xffffU;

	sb_appendf(sb,
		   "{\"supported\":%s,\"version\":%u,\"ppu_armed\":%s,"
		   "\"vid_key_active\":%s,\"active_wan_port\":%u,"
		   "\"active_count\":%u,\"fdb_cache_used\":%u,"
		   "\"fdb_hw_programmed\":%u,\"pon_sta_tx_pkts\":%u,"
		   "\"pon_sta_rx_pkts\":%u,\"sdet_rx_in\":%u,\"sdet_rx_ok\":%u,"
		   "\"sdet_rx_eop\":%u,\"sdet_rx_out\":%u,\"slots\":[",
		   supported ? "true" : "false",
		   (unsigned int)l2->version,
		   l2->ppu_armed ? "true" : "false",
		   l2->vid_key_active ? "true" : "false",
		   (unsigned int)l2->active_wan_port,
		   (unsigned int)l2->active_count,
		   (unsigned int)l2->fdb_cache_used,
		   (unsigned int)l2->fdb_hw_programmed,
		   (unsigned int)l2->pon_sta_tx_pkts,
		   (unsigned int)l2->pon_sta_rx_pkts,
		   (unsigned int)sdet_in, (unsigned int)sdet_ok,
		   (unsigned int)sdet_eop, (unsigned int)sdet_out);
	for (k = 0; k < ZTE_PON_MAX_L2BR_SLOTS; k++) {
		const struct zte_pon_l2br_slot_info *s = &l2->slots[k];
		char lan_str[64];

		if (!s->active)
			continue;
		if (l2->version >= 2U && s->lan_ports[0]) {
			snprintf(lan_str, sizeof(lan_str), "%.63s", s->lan_ports);
		} else {
			format_lan_ports_mask(s->lan_port_mask, s->lan_tag_mask,
					      s->lan_vid, s->vlan_filtered != 0U,
					      lan_str, sizeof(lan_str));
		}
		if (!first)
			sb_puts(sb, ",");
		first = 0;
		sb_appendf(sb, "{\"slot\":%u,\"bridge\":", k);
		sb_put_json_str(sb, s->br_name[0] ? s->br_name : "-");
		sb_puts(sb, ",\"pon_ifname\":");
		sb_put_json_str(sb, s->pon_ifname[0] ? s->pon_ifname : "-");
		sb_puts(sb, ",\"mcast_ifname\":");
		sb_put_json_str(sb, s->mcast_ifname);
		sb_puts(sb, ",\"lan_ports\":");
		sb_put_json_str(sb, lan_str);
		sb_appendf(sb,
			   ",\"vlan_filtered\":%s,\"br_vid\":%u,\"uni_vid\":%u,"
			   "\"wire_vid\":%u,\"mcast_vid\":%u,\"lan_vid\":%u,"
			   "\"vlan_act\":",
			   s->vlan_filtered ? "true" : "false",
			   (unsigned int)s->br_vid,
			   (unsigned int)s->uni_vid,
			   (unsigned int)s->wire_vid,
			   (unsigned int)s->mcast_vid,
			   (unsigned int)s->lan_vid);
		sb_put_json_str(sb, l2br_vlan_act_str(s->vlan_act));
		sb_appendf(sb,
			   ",\"pon_pcp\":%u,\"lan_pcp\":%u,\"gem_id\":%u,"
			   "\"tcont_idx\":%u,\"usch_qid\":%u,"
			   "\"lan_port_mask\":%u,\"lan_tag_mask\":%u,"
			   "\"fdb_learned\":%u,\"fdb_hw_active\":%u,"
			   "\"tx_mon_slot\":%d,\"rx_mon_slot\":%d,"
			   "\"ugem_tx_pkts\":%u,\"ugem_tx_bytes\":%u,"
			   "\"drsmt_rx_pkts\":%u,\"drsmt_rx_bytes\":%u}",
			   (unsigned int)s->pon_pcp,
			   (unsigned int)s->lan_pcp,
			   (unsigned int)s->gem_id,
			   (unsigned int)s->tcont_idx,
			   (unsigned int)s->usch_qid,
			   (unsigned int)s->lan_port_mask,
			   (unsigned int)s->lan_tag_mask,
			   (unsigned int)s->fdb_learned,
			   (unsigned int)s->fdb_hw_active,
			   (int)s->tx_mon_slot, (int)s->rx_mon_slot,
			   (unsigned int)s->ugem_cnt[1],
			   (unsigned int)s->ugem_cnt[0],
			   (unsigned int)s->drsmt_cnt[0],
			   (unsigned int)s->drsmt_cnt[1]);
	}
	sb_puts(sb, "]}");
}

static void print_l2br_human(const struct zte_pon_l2br_status *l2,
			     bool header)
{
	unsigned int k;

	if (header)
		printf("=== ZWRT ZX279133 zfp-l2b Optical L2 Bridge Offload ===\n");
	printf("L2 Bridge Offload  : ppu_armed=%u active_bridges=%u fdb_hw=%u/%u wan_port=%u pon_pkts(rx=%u,tx=%u)\n",
	       (unsigned int)l2->ppu_armed,
	       (unsigned int)l2->active_count,
	       (unsigned int)l2->fdb_hw_programmed,
		(unsigned int)l2->fdb_cache_used,
	       (unsigned int)l2->active_wan_port,
	       (unsigned int)l2->pon_sta_rx_pkts,
	       (unsigned int)l2->pon_sta_tx_pkts);
	for (k = 0; k < ZTE_PON_MAX_L2BR_SLOTS; k++) {
		const struct zte_pon_l2br_slot_info *s = &l2->slots[k];
		char lan_str[64];

		if (!s->active)
			continue;
		if (l2->version >= 2U && s->lan_ports[0]) {
			snprintf(lan_str, sizeof(lan_str), "%.63s", s->lan_ports);
		} else {
			format_lan_ports_mask(s->lan_port_mask, s->lan_tag_mask,
					      s->lan_vid, s->vlan_filtered != 0U,
					      lan_str, sizeof(lan_str));
		}
		printf("  L2B Slot[%u]      : %s (%s%s%s <-> %s) uni=%u wire=%u(%s,pcp=%u) gem=%u tcont=%u usch=%u fdb=%u/%u",
		       k, s->br_name[0] ? s->br_name : "-",
		       s->pon_ifname[0] ? s->pon_ifname : "-",
		       s->mcast_ifname[0] ? "+" : "",
		       s->mcast_ifname[0] ? s->mcast_ifname : "",
		       lan_str,
		       (unsigned int)s->uni_vid,
		       (unsigned int)s->wire_vid,
		       l2br_vlan_act_str(s->vlan_act),
		       (unsigned int)s->pon_pcp,
		       (unsigned int)s->gem_id,
		       (unsigned int)s->tcont_idx,
		       (unsigned int)s->usch_qid,
		       (unsigned int)s->fdb_hw_active,
		       (unsigned int)s->fdb_learned);
		if (s->tx_mon_slot >= 0 || s->rx_mon_slot >= 0) {
			printf(" hw_gem(tx=%u/%uB,rx=%u/%uB)",
			       (unsigned int)s->ugem_cnt[1],
			       (unsigned int)s->ugem_cnt[0],
			       (unsigned int)s->drsmt_cnt[0],
			       (unsigned int)s->drsmt_cnt[1]);
		}
		printf("\n");
	}
}

static int cmd_l2br(const char *dev_path, bool as_json)
{
	struct zte_pon_l2br_status l2;
	struct zte_strbuf sb;
	bool ok = read_l2br_status(dev_path, &l2);

	if (as_json) {
		sb_init(&sb, 1024);
		append_l2br_json(&sb, &l2, ok);
		sb_puts(&sb, "\n");
		if (!sb.oom && sb.buf)
			fputs(sb.buf, stdout);
		sb_free(&sb);
		return 0;
	}
	if (!ok) {
		fprintf(stderr, "zte-ponctl: L2 bridge status unavailable on %s\n",
			dev_path);
		return 1;
	}
	print_l2br_human(&l2, true);
	return 0;
}

static bool query_kernel_datapath_json(const char *dev_path, struct zte_strbuf *sb)
{
	struct zte_pon_info info;
	struct zte_pon_diag_snap snap;
	uint32_t i, cnt;
	int fd;

	fd = open_pon_rdonly(dev_path, &info);
	if (fd < 0)
		return false;
	memset(&snap, 0, sizeof(snap));
	if (ioctl(fd, ZTE_PON_IOC_GET_DIAG_SNAP, &snap) < 0) {
		close(fd);
		return false;
	}
	close(fd);

	cnt = snap.flow_count;
	if (cnt > ZTE_PON_MAX_FLOWS)
		cnt = ZTE_PON_MAX_FLOWS;

	sb_appendf(sb, "{\"service_ready\":%s,\"source\":\"kernel\",\"count\":%u,\"candidates\":[",
		   info.service_ready ? "true" : "false",
		   (unsigned int)cnt);
	for (i = 0; i < cnt; i++) {
		const struct zte_pon_diag_flow *f = &snap.flows[i];
		uint16_t compat_vid = (f->uni_vid >= 1U && f->uni_vid <= 4094U) ? f->uni_vid :
				      ((f->ani_vid >= 1U && f->ani_vid <= 4094U) ? f->ani_vid : 4096U);

		if (i > 0)
			sb_puts(sb, ",");
		sb_appendf(sb,
			   "{\"alloc_id\":%u,\"gem_id\":%u,\"tcont\":%u,\"vlan_id\":%u,"
			   "\"uni_vid\":%u,\"ani_vid\":%u,\"vlan_act\":%u,\"vlan_act_str\":",
			   (unsigned int)f->alloc_id,
			   (unsigned int)f->gem_id,
			   (unsigned int)f->tcont_idx,
			   (unsigned int)compat_vid,
			   (unsigned int)f->uni_vid,
			   (unsigned int)f->ani_vid,
			   (unsigned int)f->vlan_act);
		sb_put_json_str(sb, l2br_vlan_act_str(f->vlan_act));
		sb_appendf(sb, ",\"pbit_mask\":255,\"multicast\":%s,\"aes_enable\":%s}",
			   f->multicast ? "true" : "false",
			   f->aes_enable ? "true" : "false");
	}
	sb_puts(sb, "]}");
	return !sb->oom && sb->buf != NULL;
}

static int cmd_status_json(const char *dev_path, const char *pon_cfg_path,
			   const char *sock_path)
{
	struct zte_factory_info fac;
	struct zte_uci_cfg ucfg;
	struct zte_pon_info info;
	struct zte_pon_l2br_status l2st;
	struct zte_pon_epon_info einfo;
	struct pon_sysfs_extra ex;
	struct pon_optical_telemetry opt;
	struct pon_netdev_stat pon_nd, vlans[16];
	struct zte_strbuf sb, pond_sb, dp_sb;
	bool have_drv = false, have_l2br = false, have_epon = false, have_pond, have_dp;
	char onu_id_buf[32], tag_hex[20];
	size_t nvlan, i;
	int fd;

	(void)zte_load_factory_info(&fac, false);
	(void)zte_load_uci_cfg(pon_cfg_path, "/etc/config/zte-pon", &fac, &ucfg);

	memset(&info, 0, sizeof(info));
	memset(&l2st, 0, sizeof(l2st));
	memset(&einfo, 0, sizeof(einfo));
	fd = open_pon_rdonly(dev_path, &info);
	if (fd >= 0) {
		have_drv = true;
		have_l2br = (ioctl(fd, ZTE_PON_IOC_GET_L2BR, &l2st) == 0);
		if (zte_mode_is_epon(info.pon_mode))
			have_epon = (ioctl(fd, ZTE_PON_IOC_GET_EPON_INFO, &einfo) == 0);
		close(fd);
	} else {
		info.pon_mode = ucfg.pon_mode;
		info.loid_auth_status = 0xffU;
	}

	load_sysfs_extra(ucfg.netdev, &ex);
	const char *init_stage = resolve_init_stage(have_drv, &info, &ex);
	bool pon_active = pon_driver_is_active(have_drv, &info, init_stage);
	read_optical_telemetry(ucfg.i2c_bus, (int)info.pon_mode, pon_active, false,
			       ucfg.ddm_tx_offset_db, ucfg.ddm_rx_offset_db, &opt);
	read_netdev_stat(ucfg.netdev, &pon_nd);
	nvlan = collect_pon_vlan_stats(ucfg.netdev, vlans, 16U);

	sb_init(&pond_sb, 1024);
	sb_init(&dp_sb, 1024);
	have_pond = query_pond_ipc(sock_path, "STATUS\n", &pond_sb);
	have_dp = query_pond_ipc(sock_path, "DATAPATH\n", &dp_sb);
	if (!have_dp)
		have_dp = query_kernel_datapath_json(dev_path, &dp_sb);

	if (have_epon && einfo.registered && einfo.assigned_llid != 0xffffU)
		snprintf(onu_id_buf, sizeof(onu_id_buf), "%u (0x%04x)",
			 (unsigned int)einfo.assigned_llid,
			 (unsigned int)einfo.assigned_llid);
	else if (!have_drv || info.onu_id >= 0x3feU)
		snprintf(onu_id_buf, sizeof(onu_id_buf), "-");
	else
		snprintf(onu_id_buf, sizeof(onu_id_buf), "%u (0x%03x)",
			 (unsigned int)info.onu_id, (unsigned int)info.onu_id);
	zte_bytes_to_hex(info.pon_tag, 8U, tag_hex, false);

	sb_init(&sb, 4096);
	sb_puts(&sb, "{\"schema_version\":2,\"driver\":{");
	sb_puts(&sb, "\"present\":");
	sb_puts(&sb, have_drv ? "true" : "false");
	sb_puts(&sb, ",\"mode\":");
	sb_put_json_str(&sb, zte_mode_to_str(info.pon_mode));
	sb_appendf(&sb, ",\"mode_id\":%u", (unsigned int)info.pon_mode);
	sb_puts(&sb, ",\"onu_state\":");
	sb_put_json_str(&sb, have_drv ?
			zte_onu_state_str(info.onu_state, info.pon_mode) : "Driver Unloaded");
	sb_appendf(&sb, ",\"onu_state_num\":%u", (unsigned int)info.onu_state);
	sb_puts(&sb, ",\"initialized\":");
	sb_put_json_str(&sb, pon_active ? "1" : "0");
	sb_puts(&sb, ",\"init_stage\":");
	sb_put_json_str(&sb, init_stage);
	sb_puts(&sb, ",\"tx_enabled\":");
	sb_put_json_str(&sb, info.tx_enabled ? "1" : "0");
	sb_puts(&sb, ",\"rx_los\":");
	sb_put_json_str(&sb, (!have_drv || !pon_active || info.rx_los) ? "1" : "0");
	sb_puts(&sb, ",\"bosa_opsd\":");
	if (!have_drv || info.bosa_opsd == 0xffU)
		sb_put_json_str(&sb, "");
	else
		sb_put_json_str(&sb, info.bosa_opsd ? "1" : "0");
	sb_puts(&sb, ",\"pll_locked\":");
	sb_put_json_str(&sb, (pon_active && info.pll_locked) ? "1" : "0");
	sb_puts(&sb, ",\"cdr_locked\":");
	sb_put_json_str(&sb, (pon_active && info.cdr_locked) ? "1" : "0");
	sb_puts(&sb, ",\"ds_synced\":");
	sb_put_json_str(&sb, (pon_active && info.ds_synced) ? "1" : "0");
	sb_puts(&sb, ",\"keys_derived\":");
	sb_put_json_str(&sb, info.keys_derived ? "1" : "0");
	sb_puts(&sb, ",\"omci_mic_verified\":");
	sb_put_json_str(&sb, info.omci_mic_verified ? "1" : "0");
	sb_puts(&sb, ",\"service_ready\":");
	sb_put_json_str(&sb, info.service_ready ? "1" : "0");
	sb_puts(&sb, ",\"regid_set\":");
	sb_put_json_str(&sb, (ex.regid_set || ucfg.regid[0]) ? "1" : "0");

	if (info.loid_auth_status != 0xffU)
		sb_appendf(&sb, ",\"loid_auth_status\":\"%u\"",
			   (unsigned int)info.loid_auth_status);
	else
		sb_puts(&sb, ",\"loid_auth_status\":\"\"");

	sb_puts(&sb, ",\"onu_id\":");
	sb_put_json_str(&sb, onu_id_buf);
	sb_appendf(&sb, ",\"onu_id_num\":%u,\"flow_count\":%u",
		   (unsigned int)info.onu_id, (unsigned int)info.flow_count);
	sb_appendf(&sb, ",\"eqd\":\"%u\"", (unsigned int)info.eqd);
	sb_appendf(&sb, ",\"ploam_rx_cnt\":\"%u\",\"ploam_tx_cnt\":\"%u\"",
		   (unsigned int)info.ploam_rx_cnt, (unsigned int)info.ploam_tx_cnt);
	sb_puts(&sb, ",\"last_ploam_id\":");
	sb_put_json_str(&sb, ex.last_ploam_id[0] ? ex.last_ploam_id : "-");
	sb_appendf(&sb, ",\"omci_rx_cnt\":\"%u\",\"omci_tx_cnt\":\"%u\"",
		   (unsigned int)info.omci_rx_cnt, (unsigned int)info.omci_tx_cnt);
	sb_appendf(&sb, ",\"fifo_recoveries\":\"%u\",\"omci_fifo_recoveries\":%u",
		   (unsigned int)info.omci_fifo_recoveries,
		   (unsigned int)info.omci_fifo_recoveries);
	sb_appendf(&sb, ",\"deactivate_cnt\":\"%u\",\"disable_sn_cnt\":\"%u\"",
		   (unsigned int)info.deactivate_cnt, (unsigned int)info.disable_sn_cnt);
	sb_appendf(&sb, ",\"o5_stall_recoveries\":%u,\"ugem_omcc_tx_pkts\":%u",
		   (unsigned int)info.o5_stall_recoveries,
		   (unsigned int)info.ugem_omcc_tx_pkts);
	sb_appendf(&sb, ",\"irq_cnt\":%llu,\"sn_burst_tx_cnt\":%u",
		   (unsigned long long)ex.irq_cnt, (unsigned int)ex.sn_burst_tx_cnt);
	sb_appendf(&sb, ",\"key_ctrl_rx\":%u,\"key_report_tx\":%u",
		   (unsigned int)ex.key_ctrl_rx, (unsigned int)ex.key_report_tx);
	sb_appendf(&sb, ",\"active_tx_path\":%u,\"omci_tx_mode\":%u,\"omci_ik_mode\":%u",
		   (unsigned int)info.active_tx_path,
		   (unsigned int)info.omci_tx_mode,
		   (unsigned int)info.omci_ik_mode);
	sb_puts(&sb, ",\"serdes_sequence\":");
	sb_put_json_str(&sb, ex.serdes_sequence);
	sb_puts(&sb, ",\"xgmac_sn_reg\":");
	sb_put_json_str(&sb, ex.xgmac_sn_reg[0] ? ex.xgmac_sn_reg : info.sn);
	sb_puts(&sb, ",\"sn\":");
	sb_put_json_str(&sb, info.sn[0] ? info.sn : ucfg.sn);
	sb_puts(&sb, ",\"loid\":");
	sb_put_json_str(&sb, info.loid[0] ? info.loid : ucfg.loid);
	sb_puts(&sb, ",\"pon_tag\":");
	sb_put_json_str(&sb, tag_hex);
	if (have_epon) {
		char mac_buf[24];

		snprintf(mac_buf, sizeof(mac_buf),
			 "%02x:%02x:%02x:%02x:%02x:%02x",
			 einfo.mac_addr[0], einfo.mac_addr[1],
			 einfo.mac_addr[2], einfo.mac_addr[3],
			 einfo.mac_addr[4], einfo.mac_addr[5]);
		sb_puts(&sb, ",\"epon\":{");
		sb_appendf(&sb, "\"registered\":%s,\"ds_sync\":%s",
			   einfo.registered ? "true" : "false",
			   einfo.ds_sync ? "true" : "false");
		sb_appendf(&sb, ",\"llid_idx\":%u,\"assigned_llid\":%u",
			   (unsigned int)einfo.llid_idx,
			   (unsigned int)einfo.assigned_llid);
		sb_puts(&sb, ",\"mac_addr\":");
		sb_put_json_str(&sb, mac_buf);
		sb_appendf(&sb, ",\"fec_rx_en\":%s,\"fec_tx_en\":%s",
			   einfo.fec_rx_en ? "true" : "false",
			   einfo.fec_tx_en ? "true" : "false");
		sb_appendf(&sb, ",\"churning_active\":%s,\"churning_key_idx\":%u,\"churning_keys_set\":%u",
			   einfo.churning_active ? "true" : "false",
			   (unsigned int)einfo.churning_key_idx,
			   (unsigned int)einfo.churning_keys_set);
		sb_appendf(&sb, ",\"mpcp_rx_disgate\":%u,\"mpcp_rx_norgate\":%u,\"mpcp_rx_register\":%u",
			   (unsigned int)einfo.mpcp_rx_disgate,
			   (unsigned int)einfo.mpcp_rx_norgate,
			   (unsigned int)einfo.mpcp_rx_register);
		sb_appendf(&sb, ",\"mpcp_tx_reg_req\":%u,\"mpcp_tx_reg_ack\":%u,\"mpcp_tx_report\":%u",
			   (unsigned int)einfo.mpcp_tx_reg_req,
			   (unsigned int)einfo.mpcp_tx_reg_ack,
			   (unsigned int)einfo.mpcp_tx_report);
		sb_appendf(&sb, ",\"fec_ok_blocks\":%u,\"fec_corr_cwds\":%u,\"fec_uncorr_blks\":%u,\"rx_crc32_errs\":%u",
			   (unsigned int)einfo.fec_ok_blocks,
			   (unsigned int)einfo.fec_corr_cwds,
			   (unsigned int)einfo.fec_uncorr_blks,
			   (unsigned int)einfo.rx_crc32_errs);
		sb_appendf(&sb, ",\"rx_oam_cnt\":%u,\"tx_oam_cnt\":%u,\"mpcp_nack_cnt\":%u,\"mpcp_dereg_cnt\":%u",
			   (unsigned int)einfo.rx_oam_cnt,
			   (unsigned int)einfo.tx_oam_cnt,
			   (unsigned int)einfo.mpcp_nack_cnt,
			   (unsigned int)einfo.mpcp_dereg_cnt);
		sb_appendf(&sb, ",\"reg_state_reg\":\"0x%08x\",\"dn_sync_reg\":\"0x%08x\",\"los_reg\":\"0x%08x\"",
			   (unsigned int)einfo.reg_state_reg,
			   (unsigned int)einfo.dn_sync_reg,
			   (unsigned int)einfo.los_reg);
		sb_appendf(&sb, ",\"eop_err_cnt\":%u,\"l1_recov_cnt\":%u,\"l2_recov_cnt\":%u",
			   (unsigned int)einfo.eop_err_cnt,
			   (unsigned int)einfo.l1_recov_cnt,
			   (unsigned int)einfo.l2_recov_cnt);
		sb_appendf(&sb, ",\"uopc_pre_gap\":\"0x%08x\",\"uopc_fifo_sel0\":\"0x%08x\",\"red_fec_en\":%u}",
			   (unsigned int)einfo.uopc_pre_gap,
			   (unsigned int)einfo.uopc_fifo_sel0,
			   (unsigned int)einfo.red_fec_en);
	}
	sb_puts(&sb, "}");

	/* Factory section (never expose loid_passwd in status JSON!) */
	sb_puts(&sb, ",\"factory\":{");
	sb_puts(&sb, "\"param_partition\":");
	sb_put_json_str(&sb, fac.param_part[0] ? fac.param_part : "missing");
	sb_puts(&sb, ",\"model\":");
	sb_put_json_str(&sb, fac.model);
	sb_puts(&sb, ",\"hw_ver\":");
	sb_put_json_str(&sb, fac.hw_ver);
	sb_puts(&sb, ",\"sn\":");
	sb_put_json_str(&sb, fac.sn);
	sb_puts(&sb, ",\"vendor_id\":");
	sb_put_json_str(&sb, fac.vendor_id);
	sb_puts(&sb, ",\"vssn\":");
	sb_put_json_str(&sb, fac.vssn);
	sb_puts(&sb, ",\"mac\":");
	sb_put_json_str(&sb, fac.mac);
	sb_puts(&sb, ",\"regid\":");
	sb_put_json_str(&sb, fac.regid);
	sb_puts(&sb, ",\"loid\":");
	sb_put_json_str(&sb, fac.loid);
	sb_appendf(&sb, ",\"has_loid_password\":%s}",
		   fac.loid_passwd[0] ? "true" : "false");

	/* Optical BOSA / GN28L97 section */
	sb_puts(&sb, ",\"optical\":{");
	sb_puts(&sb, "\"i2c_bus\":");
	sb_put_json_str(&sb, opt.i2c_bus);
	sb_puts(&sb, ",\"chip\":");
	sb_put_json_str(&sb, opt.chip);
	sb_puts(&sb, ",\"calib_bus\":");
	if (opt.calib_bus >= 0)
		sb_appendf(&sb, "%d", opt.calib_bus);
	else
		sb_puts(&sb, "null");
	sb_puts(&sb, ",\"calib_chip\":");
	sb_put_json_str(&sb, opt.calib_chip);
	sb_puts(&sb, ",\"calib_partition\":");
	sb_put_json_str(&sb, opt.calib_part);
	sb_puts(&sb, ",\"calib_status\":");
	sb_put_json_str(&sb, opt.calib_status);
	sb_puts(&sb, ",\"calib_source\":");
	sb_put_json_str(&sb, opt.calib_source);
	sb_puts(&sb, ",\"calib_requested_mode\":");
	sb_put_json_str(&sb, opt.calib_req_mode);
	sb_appendf(&sb, ",\"calib_mode_fallback\":%s",
		   opt.calib_mode_fallback ? "true" : "false");
	sb_appendf(&sb, ",\"calib_bytes\":%u,\"calib_busy\":%s",
		   (unsigned int)opt.calib_bytes,
		   opt.calib_busy ? "true" : "false");
	sb_puts(&sb, ",\"a2_status\":");
	sb_put_json_str(&sb, opt.a2_status);
	sb_puts(&sb, ",\"a2_page\":");
	sb_put_json_str(&sb, opt.a2_page);
	sb_puts(&sb, ",\"apd_lut_head\":");
	sb_put_json_str(&sb, opt.apd_lut_head);
	sb_appendf(&sb, ",\"calibrated\":%s,\"ddm_valid\":%s",
		   opt.calibrated ? "true" : "false",
		   opt.valid_ddm ? "true" : "false");
	sb_appendf(&sb, ",\"ddm_tx_offset\":%.2f,\"ddm_rx_offset\":%.2f",
		   opt.ddm_tx_offset_db, opt.ddm_rx_offset_db);
	if (opt.valid_ddm) {
		sb_appendf(&sb,
			   ",\"temp_c\":%.2f,\"vcc_v\":%.3f,\"tx_bias_ma\":%.2f,"
			   "\"tx_power_dbm\":%.2f,\"rx_power_dbm\":%.2f,"
			   "\"tx_power_raw_dbm\":%.2f,\"rx_power_raw_dbm\":%.2f}",
			   opt.temp_c, opt.vcc_v, opt.tx_bias_ma,
			   opt.tx_power_dbm, opt.rx_power_dbm,
			   opt.tx_power_raw_dbm, opt.rx_power_raw_dbm);
	} else {
		sb_puts(&sb,
			",\"temp_c\":null,\"vcc_v\":null,\"tx_bias_ma\":null,"
			"\"tx_power_dbm\":null,\"rx_power_dbm\":null,"
			"\"tx_power_raw_dbm\":null,\"rx_power_raw_dbm\":null}");
	}

	/* Netdevs: native PON netdev + '<pon>.<vid>' VLAN subinterfaces ONLY */
	sb_puts(&sb, ",\"netdevs\":{\"pon\":");
	append_netdev_json(&sb, &pon_nd, true);
	sb_puts(&sb, ",\"vlans\":[");
	for (i = 0; i < nvlan; i++) {
		if (i > 0)
			sb_puts(&sb, ",");
		append_netdev_json(&sb, &vlans[i], true);
	}
	sb_puts(&sb, "]}");

	sb_appendf(&sb, ",\"sysfs\":{\"service_ready\":\"%u\",\"omci_tx_mode\":\"%u\",\"omci_ik_mode\":\"%u\"}",
		   info.service_ready ? 1U : 0U,
		   (unsigned int)info.omci_tx_mode,
		   (unsigned int)info.omci_ik_mode);

	append_diag_json(&sb, &ucfg, &info, have_drv);

	sb_puts(&sb, ",\"pond\":");
	sb_puts(&sb, have_pond ? pond_sb.buf : "null");
	sb_puts(&sb, ",\"datapath\":");
	sb_puts(&sb, have_dp ? dp_sb.buf : "null");
	sb_puts(&sb, ",\"l2br\":");
	append_l2br_json(&sb, &l2st, have_l2br);
	sb_puts(&sb, "}\n");

	if (!sb.oom && sb.buf)
		fputs(sb.buf, stdout);

	sb_free(&sb);
	sb_free(&pond_sb);
	sb_free(&dp_sb);
	zte_secure_zero(&fac, sizeof(fac));
	zte_secure_zero(&ucfg, sizeof(ucfg));
	return 0;
}

static int cmd_status_human(const char *dev_path, const char *pon_cfg_path,
			    const char *sock_path)
{
	struct zte_factory_info fac;
	struct zte_uci_cfg ucfg;
	struct zte_pon_info info;
	struct zte_pon_l2br_status l2st;
	struct zte_pon_epon_info einfo;
	struct pon_sysfs_extra ex;
	struct pon_optical_telemetry opt;
	struct pon_netdev_stat pon_nd, vlans[16];
	struct zte_strbuf pond_sb, dp_sb;
	bool have_l2br, have_epon = false;
	size_t nvlan, i;
	int fd;

	(void)zte_load_factory_info(&fac, false);
	(void)zte_load_uci_cfg(pon_cfg_path, "/etc/config/zte-pon", &fac, &ucfg);

	fd = open_pon_rdonly(dev_path, &info);
	if (fd < 0) {
		fprintf(stderr, "zte-ponctl: %s unavailable (%s)\n",
			dev_path, strerror(-fd));
		zte_secure_zero(&fac, sizeof(fac));
		zte_secure_zero(&ucfg, sizeof(ucfg));
		return 1;
	}
	memset(&l2st, 0, sizeof(l2st));
	memset(&einfo, 0, sizeof(einfo));
	have_l2br = (ioctl(fd, ZTE_PON_IOC_GET_L2BR, &l2st) == 0);
	if (zte_mode_is_epon(info.pon_mode))
		have_epon = (ioctl(fd, ZTE_PON_IOC_GET_EPON_INFO, &einfo) == 0);
	close(fd);

	load_sysfs_extra(ucfg.netdev, &ex);
	const char *init_stage = resolve_init_stage(true, &info, &ex);
	bool pon_active = pon_driver_is_active(true, &info, init_stage);
	read_optical_telemetry(ucfg.i2c_bus, (int)info.pon_mode, pon_active, false,
			       ucfg.ddm_tx_offset_db, ucfg.ddm_rx_offset_db, &opt);
	read_netdev_stat(ucfg.netdev, &pon_nd);
	nvlan = collect_pon_vlan_stats(ucfg.netdev, vlans, 16U);

	printf("=== ZTE ZX279133 Native PON Status (ABI v%u) ===\n",
	       (unsigned int)info.abi_version);
	printf("Model / Factory SN : %s (%s) / %s\n",
	       fac.model[0] ? fac.model : ucfg.equipment_id,
	       fac.hw_ver[0] ? fac.hw_ver : ucfg.hw_ver,
	       fac.sn[0] ? fac.sn : "-");
	printf("PON Mode / State   : %s -> %s (init=%u, stage=%s, tx_laser=%u)\n",
	       zte_mode_to_str(info.pon_mode),
	       zte_onu_state_str(info.onu_state, info.pon_mode),
	       pon_active ? 1U : 0U,
	       init_stage,
	       (unsigned int)info.tx_enabled);
	if (!pon_active) {
		printf("Signal / SerDes    : disabled (init_stage=%s, tx_laser=%u)\n",
		       init_stage, (unsigned int)info.tx_enabled);
	} else {
		const char *opsd_str = info.bosa_opsd == 0xffU ? "N/A" :
				       (info.bosa_opsd ? "1" : "0");

		printf("Signal / SerDes    : LOS=%u OPSD=%s PLL=%u CDR=%u SYNC=%u (%s)\n",
		       (unsigned int)info.rx_los, opsd_str,
		       (unsigned int)info.pll_locked, (unsigned int)info.cdr_locked,
		       (unsigned int)info.ds_synced, ex.serdes_sequence);
	}
	if (have_epon) {
		printf("EPON LLID / Reg    : reg=%u llid_idx=%u assigned_llid=0x%04x mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
		       (unsigned int)einfo.registered,
		       (unsigned int)einfo.llid_idx,
		       (unsigned int)einfo.assigned_llid,
		       einfo.mac_addr[0], einfo.mac_addr[1], einfo.mac_addr[2],
		       einfo.mac_addr[3], einfo.mac_addr[4], einfo.mac_addr[5]);
		printf("EPON MPCP Cnts     : DisGate=%u NorGate=%u Reg=%u | RegReq=%u RegAck=%u Report=%u\n",
		       (unsigned int)einfo.mpcp_rx_disgate,
		       (unsigned int)einfo.mpcp_rx_norgate,
		       (unsigned int)einfo.mpcp_rx_register,
		       (unsigned int)einfo.mpcp_tx_reg_req,
		       (unsigned int)einfo.mpcp_tx_reg_ack,
		       (unsigned int)einfo.mpcp_tx_report);
		printf("EPON Sync / FEC    : dn_sync=0x%x llid_ctr=0x%x los=0x%x | FEC rx=%u tx=%u ok=%u corr=%u uncorr=%u crc32=%u\n",
		       (unsigned int)einfo.dn_sync_reg,
		       (unsigned int)einfo.reg_state_reg,
		       (unsigned int)einfo.los_reg,
		       (unsigned int)einfo.fec_rx_en,
		       (unsigned int)einfo.fec_tx_en,
		       (unsigned int)einfo.fec_ok_blocks,
		       (unsigned int)einfo.fec_corr_cwds,
		       (unsigned int)einfo.fec_uncorr_blks,
		       (unsigned int)einfo.rx_crc32_errs);
		printf("EPON OAM / Crypt   : OAM rx=%u tx=%u | churning=%u (idx=%u, keys=%u) nack=%u dereg=%u\n",
		       (unsigned int)einfo.rx_oam_cnt,
		       (unsigned int)einfo.tx_oam_cnt,
		       (unsigned int)einfo.churning_active,
		       (unsigned int)einfo.churning_key_idx,
		       (unsigned int)einfo.churning_keys_set,
		       (unsigned int)einfo.mpcp_nack_cnt,
		       (unsigned int)einfo.mpcp_dereg_cnt);
		printf("EPON Health / UOPC : eop_err=%u l1_recov=%u l2_recov=%u | pre_gap=0x%08x sel0=0x%08x red_fec=%u\n",
		       (unsigned int)einfo.eop_err_cnt,
		       (unsigned int)einfo.l1_recov_cnt,
		       (unsigned int)einfo.l2_recov_cnt,
		       (unsigned int)einfo.uopc_pre_gap,
		       (unsigned int)einfo.uopc_fifo_sel0,
		       (unsigned int)einfo.red_fec_en);
		if (!einfo.registered && einfo.mpcp_rx_disgate > 20U &&
		    einfo.mpcp_tx_reg_req > 10U && einfo.mpcp_tx_reg_ack == 0U) {
			printf("Diagnostic Hint    : DisGate=%u & RegReq=%u active but 0 RegAck from OLT — check (1) 1270nm XG-PON BOSA vs pure 1310nm narrowband OLT filter wavelength mismatch, (2) cloned PON MAC, and (3) OLT LOID/MAC whitelist.\n",
			       (unsigned int)einfo.mpcp_rx_disgate,
			       (unsigned int)einfo.mpcp_tx_reg_req);
		}
	} else {
		printf("ONU-ID / EqD       : %u (%#x) / %u\n",
		       (unsigned int)info.onu_id, (unsigned int)info.onu_id,
		       (unsigned int)info.eqd);
		printf("Active SN / LOID   : %s / %s (auth=%s)\n",
		       info.sn[0] ? info.sn : "-",
		       info.loid[0] ? info.loid : "-",
		       info.loid_auth_status == 0xffU ? "unreported" :
		       zte_auth_meaning_str((int)info.loid_auth_status));
		printf("PLOAM / OMCI Cnts  : PLOAM rx=%u tx=%u | OMCI rx=%u tx=%u ugem_tx=%u mic_ok=%u\n",
		       (unsigned int)info.ploam_rx_cnt, (unsigned int)info.ploam_tx_cnt,
		       (unsigned int)info.omci_rx_cnt, (unsigned int)info.omci_tx_cnt,
		       (unsigned int)info.ugem_omcc_tx_pkts,
		       (unsigned int)info.omci_mic_verified);
	}
	if (have_epon) {
		printf("Active SN / LOID   : %s / %s (auth=%s)\n",
		       info.sn[0] ? info.sn : "-",
		       info.loid[0] ? info.loid : "-",
		       info.loid_auth_status == 0xffU ? "unreported" :
		       zte_auth_meaning_str((int)info.loid_auth_status));
	}
	printf("Master Switch      : %s (pon.main.enabled=%s)\n",
	       ucfg.enabled ? "on" : "OFF",
	       ucfg.enabled_set ? ucfg.enabled_raw : "<unset>");
	printf("SN Source          : %s (configured=%s, omci=%s, driver=%s)\n",
	       ucfg.sn_source[0] ? ucfg.sn_source : "-",
	       ucfg.sn[0] ? ucfg.sn : "-",
	       ucfg.sn_omci[0] ? ucfg.sn_omci : "-",
	       info.sn[0] ? info.sn : "-");
	if (ucfg.sn_rejected[0])
		printf("SN WARNING         : %s SN '%s' does not parse; OMCI uses %s SN %s, driver keeps '%s'\n",
		       ucfg.sn_rejected_from, ucfg.sn_rejected,
		       ucfg.sn_source, ucfg.sn_omci,
		       info.sn[0] ? info.sn : "");
	printf("IRQ / Recoveries   : irq=%llu fifo_recov=%u o5_recov=%u deact=%u dis_sn=%u\n",
	       (unsigned long long)ex.irq_cnt,
	       (unsigned int)info.omci_fifo_recoveries,
	       (unsigned int)info.o5_stall_recoveries,
	       (unsigned int)info.deactivate_cnt,
	       (unsigned int)info.disable_sn_cnt);
	if (opt.valid_ddm) {
		printf("Optical DDM (bus=%s, chip=%s): RX=%.2f dBm TX=%.2f dBm Bias=%.2f mA Temp=%.2f C Vcc=%.3f V",
		       opt.i2c_bus, opt.chip,
		       opt.rx_power_dbm, opt.tx_power_dbm, opt.tx_bias_ma,
		       opt.temp_c, opt.vcc_v);
		if (fabs(opt.ddm_rx_offset_db) >= 0.005 ||
		    fabs(opt.ddm_tx_offset_db) >= 0.005)
			printf(" (offset RX=%+.2f TX=%+.2f dB, raw RX=%.2f TX=%.2f dBm)",
			       opt.ddm_rx_offset_db, opt.ddm_tx_offset_db,
			       opt.rx_power_raw_dbm, opt.tx_power_raw_dbm);
		putchar('\n');
	} else {
		printf("Optical DDM (bus=%s, chip=%s): %s\n",
		       opt.i2c_bus, opt.chip, opt.a2_status);
	}
	if (opt.calib_bus >= 0) {
		printf("Optical calibration (bus=%d, chip=%s): %s",
		       opt.calib_bus, opt.calib_chip, opt.calib_status);
		if (opt.calib_source[0] && strcmp(opt.calib_source, "none") != 0)
			printf(" (src=%s%s)",
			       opt.calib_source,
			       opt.calib_mode_fallback ?
			       ", cross-mode fallback: single-mode XG-PON BOSA" : "");
		printf("\n");
	}
	printf("Datapath / Netdevs : service_ready=%u flows=%u | %s(%s, mac=%s, carrier=%d, rx=%llu, tx=%llu)\n",
	       (unsigned int)info.service_ready,
	       (unsigned int)info.flow_count,
	       pon_nd.name, pon_nd.operstate,
	       pon_nd.mac[0] ? pon_nd.mac : "-",
	       pon_nd.carrier,
	       (unsigned long long)pon_nd.rx_packets,
	       (unsigned long long)pon_nd.tx_packets);
	for (i = 0; i < nvlan; i++) {
		printf("  VLAN Subif       : %s (%s, carrier=%d, rx=%llu, tx=%llu)\n",
		       vlans[i].name, vlans[i].operstate, vlans[i].carrier,
		       (unsigned long long)vlans[i].rx_packets,
		       (unsigned long long)vlans[i].tx_packets);
	}
	if (have_l2br)
		print_l2br_human(&l2st, false);

	sb_init(&pond_sb, 512);
	sb_init(&dp_sb, 512);
	if (query_pond_ipc(sock_path, "STATUS\n", &pond_sb))
		printf("Daemon Status      : %s\n", pond_sb.buf);
	if (query_pond_ipc(sock_path, "DATAPATH\n", &dp_sb))
		printf("Daemon Datapath    : %s\n", dp_sb.buf);
	else if (query_kernel_datapath_json(dev_path, &dp_sb))
		printf("Kernel Datapath    : %s\n", dp_sb.buf);
	sb_free(&pond_sb);
	sb_free(&dp_sb);

	zte_secure_zero(&fac, sizeof(fac));
	zte_secure_zero(&ucfg, sizeof(ucfg));
	return 0;
}

static int send_kernel_cfg(const char *dev_path, const struct zte_pon_config *kcfg)
{
	int fd = open(dev_path, O_RDONLY | O_CLOEXEC);
	int ret = 0;

	if (fd < 0) {
		int err = errno;

		fprintf(stderr, "zte-ponctl: open %s failed: %s\n",
			dev_path, strerror(err));
		syslog(LOG_ERR, "PON config (mode=%s sn='%.19s') not applied: open %s failed: %s",
		       zte_mode_to_str(kcfg->pon_mode), kcfg->sn, dev_path, strerror(err));
		return 1;
	}
	if (ioctl(fd, ZTE_PON_IOC_SET_CONFIG, kcfg) < 0) {
		int err = errno;

		fprintf(stderr, "zte-ponctl: ZTE_PON_IOC_SET_CONFIG failed: %s\n",
			strerror(err));
		syslog(LOG_ERR,
		       "PON config (mode=%s sn='%.19s') rejected by the driver (%s); the driver keeps its previous settings",
		       zte_mode_to_str(kcfg->pon_mode), kcfg->sn, strerror(err));
		ret = 1;
	}
	close(fd);
	return ret;
}

static void notify_pond_reload(const char *sock_path)
{
	struct zte_strbuf resp;

	sb_init(&resp, 128);
	(void)query_pond_ipc(sock_path, "RELOAD\n", &resp);
	sb_free(&resp);
}

static int apply_pon_netdev_mac(const struct zte_factory_info *fac,
				const struct zte_uci_cfg *ucfg,
				bool quiet_missing, bool *changed_out);

static int cmd_apply(const char *dev_path, const char *pon_cfg_path,
		     const char *sock_path, bool force_reinit,
		     const char *override_mode, bool require_sn)
{
	struct zte_factory_info fac;
	struct zte_uci_cfg ucfg;
	struct zte_pon_config kcfg;
	bool mac_changed = false;
	int rc;

	(void)zte_load_factory_info(&fac, false);
	(void)zte_load_uci_cfg(pon_cfg_path, "/etc/config/zte-pon", &fac, &ucfg);

	memset(&kcfg, 0, sizeof(kcfg));
	if (!ucfg.enabled && !override_mode) {
		kcfg.flags = ZTE_PON_CFG_F_STOP_LASER;
		rc = send_kernel_cfg(dev_path, &kcfg);
		notify_pond_reload(sock_path);
		zte_secure_zero(&fac, sizeof(fac));
		zte_secure_zero(&ucfg, sizeof(ucfg));
		return rc;
	}

	if (ucfg.sn_rejected[0]) {
		fprintf(stderr,
			"zte-ponctl: WARNING: %s SN '%s' is not a valid PON SN (4 letters/digits + 8 hex, or 16 hex)\n",
			ucfg.sn_rejected_from, ucfg.sn_rejected);
		syslog(LOG_WARNING,
		       "%s SN '%s' is not a valid PON SN (4 letters/digits + 8 hex, or 16 hex); OMCI serial falls back to %s SN %s",
		       ucfg.sn_rejected_from, ucfg.sn_rejected,
		       ucfg.sn_source, ucfg.sn_omci);
	}

	if (require_sn && !zte_parse_sn_8b(ucfg.sn, ucfg.sn_bytes)) {
		fprintf(stderr, "zte-ponctl: configure a valid PON serial number or load factory identity\n");
		zte_secure_zero(&fac, sizeof(fac));
		zte_secure_zero(&ucfg, sizeof(ucfg));
		return 1;
	}

	/* Apply custom PON MAC (or restore factory MAC if cleared) before link init */
	(void)apply_pon_netdev_mac(&fac, &ucfg, true, &mac_changed);

	kcfg.pon_mode = override_mode ? zte_mode_from_str(override_mode) : ucfg.pon_mode;
	kcfg.flags = ZTE_PON_CFG_F_SET_MODE | ZTE_PON_CFG_F_SET_TUNING;
	if (force_reinit)
		kcfg.flags |= ZTE_PON_CFG_F_FORCE_REINIT;
	if (mac_changed && !(kcfg.flags & ZTE_PON_CFG_F_FORCE_REINIT) &&
	    zte_mode_is_epon(kcfg.pon_mode)) {
		struct zte_pon_info cur_info;
		int info_fd = open_pon_rdonly(dev_path, &cur_info);

		if (info_fd >= 0) {
			close(info_fd);
			if (zte_mode_is_epon(cur_info.pon_mode) &&
			    cur_info.initialized && !cur_info.rx_los &&
			    cur_info.onu_state >= 5U)
				kcfg.flags |= ZTE_PON_CFG_F_REREGISTER;
		}
	}
	kcfg.omci_tx_mode = ucfg.omci_tx_mode;
	kcfg.omci_ik_mode = ucfg.omci_ik_mode;

	if (ucfg.sn[0]) {
		kcfg.flags |= ZTE_PON_CFG_F_SET_CRED;
		snprintf(kcfg.sn, sizeof(kcfg.sn), "%s", ucfg.sn);
		snprintf(kcfg.loid, sizeof(kcfg.loid), "%s", ucfg.loid);
		snprintf(kcfg.loid_passwd, sizeof(kcfg.loid_passwd), "%s", ucfg.loid_passwd);
		snprintf(kcfg.regid, sizeof(kcfg.regid), "%s", ucfg.regid);
	}

	rc = send_kernel_cfg(dev_path, &kcfg);
	if (rc == 0)
		notify_pond_reload(sock_path);

	zte_secure_zero(&kcfg, sizeof(kcfg));
	zte_secure_zero(&fac, sizeof(fac));
	zte_secure_zero(&ucfg, sizeof(ucfg));
	return rc;
}

static const char *epon_oam_code_name(uint8_t code)
{
	switch (code) {
	case 0x00U: return "Information";
	case 0x01U: return "EventNotification";
	case 0x02U: return "VariableRequest";
	case 0x03U: return "VariableResponse";
	case 0x04U: return "LoopbackControl";
	case 0xfeU: return "OrgSpecific";
	default:    return "Unknown";
	}
}

static const char *ctc_ext_opcode_name(uint8_t op)
{
	switch (op) {
	case 0x01U: return "ExtVarRequest";
	case 0x02U: return "ExtVarResponse";
	case 0x03U: return "ExtSetRequest";
	case 0x04U: return "ExtSetResponse";
	case 0x05U: return "OnuAuth";
	case 0x06U: return "SwUpgrade";
	case 0x09U: return "Churning";
	case 0x0aU: return "DBA";
	case 0xffU: return "Event";
	default:    return "Unknown";
	}
}

static const char *ctc_leaf_name(uint8_t branch, uint16_t leaf)
{
	if (branch == 0x07U) {
		switch (leaf) {
		case 0x0025U: return "aPhyAdminState";
		case 0x004fU: return "aAutoNegAdminState";
		case 0x0139U: return "aFECAbility";
		case 0x013aU: return "aFECmode";
		default:      return "IEEEAttr";
		}
	}
	if (branch == 0x09U) {
		switch (leaf) {
		case 0x0005U: return "acPhyAdminControl";
		case 0x000bU: return "acAutoNegRestart";
		case 0x000cU: return "acAutoNegAdminControl";
		default:      return "IEEEAction";
		}
	}
	if (branch == 0xc7U) {
		switch (leaf) {
		case 0x0001U: return "OnuSN";
		case 0x0002U: return "FirmwareVersion";
		case 0x0003U: return "ChipsetID";
		case 0x0004U: return "OnuCapabilities1";
		case 0x0005U: return "OpticalDiag";
		case 0x0006U: return "ServiceSLA";
		case 0x0007U: return "OnuCapabilities2";
		case 0x0008U: return "HoldoverConfig";
		case 0x000bU: return "ActivePONIF";
		case 0x000cU: return "OnuCapabilities3";
		case 0x000dU: return "PowerSavingCap";
		case 0x000eU: return "PowerSavingCfg";
		case 0x000fU: return "OnuProtectParams";
		case 0x0011U: return "EthPortLinkState";
		case 0x0012U: return "EthPortPause";
		case 0x0013U: return "EthPortPolicing";
		case 0x0016U: return "EthPortDSRateLimit";
		case 0x0017U: return "PortLoopDetect";
		case 0x0021U: return "PortVLAN";
		case 0x0031U: return "ClassAndMarking";
		case 0x0041U: return "MulticastVLAN";
		case 0x0042U: return "MulticastTagOper";
		case 0x0043U: return "MulticastSwitch";
		case 0x0044U: return "MulticastControl";
		case 0x0045U: return "GroupNumMax";
		case 0x0046U: return "FastLeaveAbility";
		case 0x0047U: return "FastLeaveAdminState";
		default:      return "CtcAttr";
		}
	}
	if (branch == 0xc9U) {
		switch (leaf) {
		case 0x0001U: return "ResetONU";
		case 0x0002U: return "SleepControl";
		case 0x0048U: return "FastLeaveAdminControl";
		default:      return "CtcAction";
		}
	}
	if (branch == 0x36U || branch == 0x37U)
		return "ObjectContext";
	return "Unknown";
}

struct decoded_epon_oam {
	uint8_t dst_mac[6];
	uint8_t src_mac[6];
	uint16_t flags;
	uint8_t code;
	bool has_oui;
	uint8_t oui[3];
	bool is_ctc;
	bool has_ext_opcode;
	uint8_t ext_opcode;
	char summary[160];
};

static bool decode_epon_oam_frame(const uint8_t *pdu, size_t len,
				  struct decoded_epon_oam *out)
{
	static const uint8_t slow_mac[6] = { 0x01, 0x80, 0xc2, 0x00, 0x00, 0x02 };
	size_t off = 18U;
	int n;

	if (!pdu || !out || len < 18U)
		return false;
	if (memcmp(pdu, slow_mac, 6U) != 0 ||
	    pdu[12] != 0x88U || pdu[13] != 0x09U || pdu[14] != 0x03U)
		return false;

	memset(out, 0, sizeof(*out));
	memcpy(out->dst_mac, &pdu[0], 6U);
	memcpy(out->src_mac, &pdu[6], 6U);
	out->flags = (uint16_t)(((uint16_t)pdu[15] << 8) | pdu[16]);
	out->code = pdu[17];

	if (out->code == 0xfeU && len >= 21U) {
		out->has_oui = true;
		memcpy(out->oui, &pdu[18], 3U);
		out->is_ctc = (pdu[18] == 0x11U && pdu[19] == 0x11U &&
			       pdu[20] == 0x11U);
		if (out->is_ctc && len >= 22U) {
			out->has_ext_opcode = true;
			out->ext_opcode = pdu[21];
			n = snprintf(out->summary, sizeof(out->summary),
				     "CTC %s(0x%02x)",
				     ctc_ext_opcode_name(out->ext_opcode),
				     (unsigned int)out->ext_opcode);
			if (n < 0)
				n = 0;
			else if ((size_t)n >= sizeof(out->summary))
				n = (int)(sizeof(out->summary) - 1U);
			if ((out->ext_opcode == 0x01U || out->ext_opcode == 0x02U ||
			     out->ext_opcode == 0x03U || out->ext_opcode == 0x04U) &&
			    len >= 25U && (size_t)n < sizeof(out->summary)) {
				size_t p = 22U;
				unsigned int shown = 0;

				while (p + 3U <= len && shown < 3U &&
				       (size_t)n + 24U < sizeof(out->summary)) {
					uint8_t br = pdu[p];
					uint16_t lf;
					size_t rem;
					int w;

					if (br == 0x00U)
						break;
					lf = (uint16_t)(((uint16_t)pdu[p + 1U] << 8) |
							pdu[p + 2U]);
					if (br == 0x36U || br == 0x37U) {
						if (p + 4U <= len && pdu[p + 3U] < 0x80U &&
						    p + 4U + pdu[p + 3U] <= len) {
							p += 4U + pdu[p + 3U];
							continue;
						}
						break;
					}
					rem = sizeof(out->summary) - (size_t)n;
					w = snprintf(out->summary + n, rem,
						     " 0x%02x/0x%04x(%s)",
						     (unsigned int)br,
						     (unsigned int)lf,
						     ctc_leaf_name(br, lf));
					if (w > 0) {
						if ((size_t)w >= rem)
							n = (int)(sizeof(out->summary) - 1U);
						else
							n += w;
					}
					shown++;
					if (out->ext_opcode == 0x01U) {
						p += 3U;
					} else {
						if (p + 4U > len)
							break;
						if (pdu[p + 3U] >= 0x80U)
							p += 4U;
						else if (p + 4U + pdu[p + 3U] <= len)
							p += 4U + pdu[p + 3U];
						else
							break;
					}
				}
			} else if (out->ext_opcode == 0x05U && len >= 23U &&
				   (size_t)n + 16U < sizeof(out->summary)) {
				const char *sub = "Unknown";

				switch (pdu[22]) {
				case 0x01U: sub = "Request"; break;
				case 0x02U: sub = "Response"; break;
				case 0x03U: sub = "Success"; break;
				case 0x04U: sub = "Failure"; break;
				default: break;
				}
				snprintf(out->summary + n,
					 sizeof(out->summary) - (size_t)n,
					 " %s(0x%02x)", sub,
					 (unsigned int)pdu[22]);
			} else if (out->ext_opcode == 0x09U && len >= 24U &&
				   (size_t)n + 24U < sizeof(out->summary)) {
				const char *sub = (pdu[22] == 0x00U) ? "KeyReq" :
						  (pdu[22] == 0x01U) ? "NewKey" : "Other";
				snprintf(out->summary + n,
					 sizeof(out->summary) - (size_t)n,
					 " %s idx=%u", sub,
					 (unsigned int)pdu[23]);
			}
		} else {
			snprintf(out->summary, sizeof(out->summary),
				 "OrgSpecific OUI=%02x:%02x:%02x",
				 out->oui[0], out->oui[1], out->oui[2]);
		}
	} else if (out->code == 0x00U) {
		bool has_loc = false, has_rem = false, has_ctc_tlv = false;
		uint8_t ctc_ver = 0;

		while (off + 2U <= len) {
			uint8_t t = pdu[off];
			uint8_t l = pdu[off + 1U];

			if (t == 0x00U || l < 2U)
				break;
			if (t == 0xfeU && l >= 7U && off + 7U <= len &&
			    pdu[off + 2U] == 0x11U &&
			    pdu[off + 3U] == 0x11U &&
			    pdu[off + 4U] == 0x11U) {
				has_ctc_tlv = true;
				ctc_ver = pdu[off + 6U];
			}
			if (off + l > len)
				break;
			if (t == 0x01U)
				has_loc = true;
			else if (t == 0x02U)
				has_rem = true;
			off += l;
		}
		if (has_ctc_tlv)
			snprintf(out->summary, sizeof(out->summary),
				 "Info%s%s CTC-ExtTLV(ver=0x%02x)",
				 has_loc ? " Local" : "",
				 has_rem ? " Remote" : "",
				 (unsigned int)ctc_ver);
		else
			snprintf(out->summary, sizeof(out->summary),
				 "Info%s%s",
				 has_loc ? " Local" : "",
				 has_rem ? " Remote" : "");
	} else {
		snprintf(out->summary, sizeof(out->summary), "%s(0x%02x)",
			 epon_oam_code_name(out->code),
			 (unsigned int)out->code);
	}
	return true;
}

static void append_epon_oam_json(struct zte_strbuf *sb,
				 const struct decoded_epon_oam *oam)
{
	char dmac[20], smac[20];

	snprintf(dmac, sizeof(dmac), "%02x:%02x:%02x:%02x:%02x:%02x",
		 oam->dst_mac[0], oam->dst_mac[1], oam->dst_mac[2],
		 oam->dst_mac[3], oam->dst_mac[4], oam->dst_mac[5]);
	snprintf(smac, sizeof(smac), "%02x:%02x:%02x:%02x:%02x:%02x",
		 oam->src_mac[0], oam->src_mac[1], oam->src_mac[2],
		 oam->src_mac[3], oam->src_mac[4], oam->src_mac[5]);
	sb_appendf(sb,
		   ",\"protocol\":\"epon_oam\",\"ethertype\":\"0x8809\","
		   "\"dst_mac\":\"%s\",\"src_mac\":\"%s\",\"subtype\":3,"
		   "\"flags\":\"0x%04x\",\"flags_num\":%u,"
		   "\"oam_code\":\"0x%02x\",\"oam_code_num\":%u,"
		   "\"oam_code_name\":",
		   dmac, smac,
		   (unsigned int)oam->flags, (unsigned int)oam->flags,
		   (unsigned int)oam->code, (unsigned int)oam->code);
	sb_put_json_str(sb, epon_oam_code_name(oam->code));
	if (oam->has_oui) {
		sb_appendf(sb, ",\"oui\":\"%02x:%02x:%02x\",\"vendor\":\"%s\"",
			   oam->oui[0], oam->oui[1], oam->oui[2],
			   oam->is_ctc ? "CTC" : "unknown");
	}
	if (oam->has_ext_opcode) {
		sb_appendf(sb, ",\"ext_opcode\":\"0x%02x\",\"ext_opcode_num\":%u,"
			   "\"ext_opcode_name\":",
			   (unsigned int)oam->ext_opcode,
			   (unsigned int)oam->ext_opcode);
		sb_put_json_str(sb, ctc_ext_opcode_name(oam->ext_opcode));
	}
	sb_puts(sb, ",\"summary\":");
	sb_put_json_str(sb, oam->summary);
}

/* Mask bit of the LOID password in the MEs that have one, else 0 */
static uint16_t omci_loid_pw_bit(uint16_t class_id)
{
	switch (class_id) {
	case 256U:	return 0x0020U;	/* ONU-G attribute 11 */
	case 65529U:
	case 65530U:	return 0x2000U;	/* CTC, attribute 3 */
	default:	return 0U;
	}
}

static uint16_t pdu_be16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] << 8 | p[1]);
}

/*
 * Where the attribute values start in a captured frame that carries the LOID
 * password, len for any other frame. Everything from there on has to go, the
 * MIC too: with the rest of the frame known, a short password can be found
 * from it.
 */
static size_t pdu_secret_off(const uint8_t *p, size_t len)
{
	size_t mask_at, val_at;
	bool ak, ext;

	/* CTC OAM authentication response: LOID, then the password */
	if (len > 50U && p[0] == 0x01U && p[1] == 0x80U && p[2] == 0xc2U &&
	    p[12] == 0x88U && p[13] == 0x09U && p[17] == 0xfeU &&
	    p[21] == 0x05U && p[22] == 0x02U && p[25] == 0x01U)
		return 50U;
	if (len < 14U)
		return len;

	ak = (p[2] & 0x20U) != 0U;
	ext = p[3] == 0x0bU;
	switch (p[2] & 0x1fU) {
	case 14U:	/* MIB upload next: the ME is in the contents */
		if (!ak)
			return len;
		if (!ext)
			return pdu_be16(&p[12]) & omci_loid_pw_bit(pdu_be16(&p[8])) ?
			       14U : len;
		for (size_t o = 10U; o + 8U < len; o += 8U + pdu_be16(&p[o]))
			if (pdu_be16(&p[o + 6U]) & omci_loid_pw_bit(pdu_be16(&p[o + 2U])))
				return o + 8U;
		return len;
	case 9U:	/* Get response */
		if (!ak)
			return len;
		mask_at = ext ? 11U : 9U;
		val_at = ext ? 17U : 11U;
		break;
	case 8U:	/* Set request */
	case 17U:	/* attribute value change */
		if (ak)
			return len;
		mask_at = ext ? 10U : 8U;
		val_at = mask_at + 2U;
		break;
	default:
		return len;
	}
	return val_at < len && (pdu_be16(&p[mask_at]) & omci_loid_pw_bit(pdu_be16(&p[4]))) ?
	       val_at : len;
}

#define PDU_REDACTED	"***REDACTED***"

/* The first max bytes in hex; out has 2 * max + sizeof(PDU_REDACTED) bytes */
static void pdu_hex(const struct zte_pon_omci_cap_entry *e, size_t max,
		    bool redact, char *out)
{
	size_t len = e->len < sizeof(e->pdu) ? e->len : sizeof(e->pdu);
	size_t n = len < max ? len : max;
	size_t off = redact ? pdu_secret_off(e->pdu, len) : n;

	zte_bytes_to_hex(e->pdu, off < n ? off : n, out, false);
	if (off < n)
		memcpy(&out[2U * off], PDU_REDACTED, sizeof(PDU_REDACTED));
}

static int cmd_omci_dump(const char *dev_path, bool as_json, bool redact)
{
	struct zte_pon_omci_cap cap;
	struct zte_strbuf sb;
	uint32_t i;
	int fd;

	fd = open(dev_path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "zte-ponctl: open %s failed: %s\n",
			dev_path, strerror(errno));
		return 1;
	}
	memset(&cap, 0, sizeof(cap));
	if (ioctl(fd, ZTE_PON_IOC_GET_OMCI_CAP, &cap) < 0) {
		fprintf(stderr, "zte-ponctl: ZTE_PON_IOC_GET_OMCI_CAP failed: %s\n",
			strerror(errno));
		close(fd);
		return 1;
	}
	close(fd);

	if (as_json) {
		sb_init(&sb, 4096);
		sb_appendf(&sb, "{\"total_captured\":%u,\"count\":%u,\"frames\":[",
			   (unsigned int)cap.total_captured,
			   (unsigned int)cap.count);
		for (i = 0; i < cap.count && i < ZTE_PON_OMCI_CAP_RING_SIZE; i++) {
			const struct zte_pon_omci_cap_entry *e = &cap.entries[i];
			size_t hex_len = e->len < 64U ? e->len : 64U;
			char hex[2U * 64U + sizeof(PDU_REDACTED)];
			struct decoded_epon_oam oam;

			pdu_hex(e, 64U, redact, hex);
			if (i > 0)
				sb_puts(&sb, ",");
			sb_appendf(&sb,
				   "{\"mono_ns\":%llu,\"dir\":\"%s\",\"len\":%u",
				   (unsigned long long)e->mono_ns,
				   e->dir == 1U ? "RX" : "TX",
				   (unsigned int)e->len);
			if (decode_epon_oam_frame(e->pdu, hex_len, &oam)) {
				append_epon_oam_json(&sb, &oam);
			} else {
				uint16_t tci = 0, cid = 0, eid = 0;
				uint8_t mt = 0, act = 0, dev_id = 0;

				if (hex_len >= 8U) {
					tci = (uint16_t)(((uint16_t)e->pdu[0] << 8) | e->pdu[1]);
					mt = e->pdu[2];
					act = mt & 0x1fU;
					dev_id = e->pdu[3];
					cid = (uint16_t)(((uint16_t)e->pdu[4] << 8) | e->pdu[5]);
					eid = (uint16_t)(((uint16_t)e->pdu[6] << 8) | e->pdu[7]);
				}
				sb_appendf(&sb,
					   ",\"mic_ok\":%s,\"tci\":%u,"
					   "\"dev_id\":\"0x%02x\",\"class_id\":%u,\"me_name\":",
					   e->mic_ok ? "true" : "false",
					   (unsigned int)tci,
					   (unsigned int)dev_id,
					   (unsigned int)cid);
				sb_put_json_str(&sb, zte_omci_me_name(cid));
				sb_appendf(&sb, ",\"entity_id\":%u,\"action\":%u,\"action_name\":",
					   (unsigned int)eid, (unsigned int)act);
				sb_put_json_str(&sb, zte_omci_action_name(act));
				sb_appendf(&sb, ",\"ak\":%s",
					   (mt & 0x20U) ? "true" : "false");
			}
			sb_puts(&sb, ",\"hex\":");
			sb_put_json_str(&sb, hex);
			sb_puts(&sb, "}");
		}
		sb_puts(&sb, "]}\n");
		if (!sb.oom && sb.buf)
			fputs(sb.buf, stdout);
		sb_free(&sb);
		return 0;
	}

	printf("=== OMCI / EPON OAM Ring Snapshot (captured=%u, showing=%u) ===\n",
	       (unsigned int)cap.total_captured, (unsigned int)cap.count);
	for (i = 0; i < cap.count && i < ZTE_PON_OMCI_CAP_RING_SIZE; i++) {
		const struct zte_pon_omci_cap_entry *e = &cap.entries[i];
		size_t cap_len = e->len < 64U ? e->len : 64U;
		char hex[2U * 24U + sizeof(PDU_REDACTED)];
		struct decoded_epon_oam oam;

		pdu_hex(e, 24U, redact, hex);
		if (decode_epon_oam_frame(e->pdu, cap_len, &oam)) {
			printf("[%02u] %9.3fs %-2s len=%-3u OAM 0x8809 flags=%#06x %s %s\n",
			       (unsigned int)i,
			       (double)e->mono_ns / 1e9,
			       e->dir == 1U ? "RX" : "TX",
			       (unsigned int)e->len,
			       (unsigned int)oam.flags,
			       oam.summary,
			       hex);
		} else {
			uint16_t tci = 0, cid = 0, eid = 0;
			uint8_t mt = 0, act = 0, dev_id = 0;

			if (e->len >= 8U) {
				tci = (uint16_t)(((uint16_t)e->pdu[0] << 8) | e->pdu[1]);
				mt = e->pdu[2];
				act = mt & 0x1fU;
				dev_id = e->pdu[3];
				cid = (uint16_t)(((uint16_t)e->pdu[4] << 8) | e->pdu[5]);
				eid = (uint16_t)(((uint16_t)e->pdu[6] << 8) | e->pdu[7]);
			}
			printf("[%02u] %9.3fs %-2s len=%-3u mic=%u TCI=%#06x dev=%#04x %s%s %s(%u):%#06x %s\n",
			       (unsigned int)i,
			       (double)e->mono_ns / 1e9,
			       e->dir == 1U ? "RX" : "TX",
			       (unsigned int)e->len,
			       (unsigned int)e->mic_ok,
			       (unsigned int)tci,
			       (unsigned int)dev_id,
			       zte_omci_action_name(act),
			       (mt & 0x20U) ? "Resp" : "",
			       zte_omci_me_name(cid),
			       (unsigned int)cid,
			       (unsigned int)eid,
			       hex);
		}
	}
	return 0;
}

static int cmd_diag_snap(const char *dev_path, const char *out_path)
{
	struct zte_pon_diag_snap snap;
	FILE *fp;
	int fd;
	size_t wr;

	fd = open(dev_path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return 1;
	memset(&snap, 0, sizeof(snap));
	if (ioctl(fd, ZTE_PON_IOC_GET_DIAG_SNAP, &snap) < 0) {
		close(fd);
		return 1;
	}
	close(fd);

	if (out_path && strcmp(out_path, "-") != 0) {
		fp = fopen(out_path, "wb");
		if (!fp)
			return 1;
		wr = fwrite(&snap, 1, sizeof(snap), fp);
		fclose(fp);
		return wr == sizeof(snap) ? 0 : 1;
	}
	wr = fwrite(&snap, 1, sizeof(snap), stdout);
	fflush(stdout);
	return wr == sizeof(snap) ? 0 : 1;
}

static int cmd_ddm(const char *dev_path, const char *pon_cfg_path, bool raw_flag)
{
	struct zte_uci_cfg ucfg;
	struct zte_pon_info info;
	struct pon_sysfs_extra ex;
	struct pon_optical_telemetry opt;
	bool have_drv = false, pon_active = false;
	const char *init_stage;
	int fd, mode_hint;

	(void)zte_load_uci_cfg(pon_cfg_path, "/etc/config/zte-pon", NULL, &ucfg);
	memset(&info, 0, sizeof(info));
	fd = open_pon_rdonly(dev_path, &info);
	if (fd >= 0) {
		have_drv = true;
		close(fd);
	}
	load_sysfs_extra(ucfg.netdev, &ex);
	init_stage = resolve_init_stage(have_drv, &info, &ex);
	pon_active = pon_driver_is_active(have_drv, &info, init_stage);
	mode_hint = have_drv ? (int)info.pon_mode : zte_detect_active_pon_mode(pon_cfg_path);
	read_optical_telemetry(ucfg.i2c_bus, mode_hint, pon_active, raw_flag,
			       ucfg.ddm_tx_offset_db, ucfg.ddm_rx_offset_db, &opt);
	zte_secure_zero(&ucfg, sizeof(ucfg));
	printf("chip=%s\ni2c_bus=%s\na2_page=%s\na2_status=%s\n",
	       opt.chip, opt.i2c_bus, opt.a2_page, opt.a2_status);
	if (opt.calib_bus >= 0)
		printf("calib_bus=%d\n", opt.calib_bus);
	else
		printf("calib_bus=unknown\n");
	printf("calib_chip=%s\ncalib_partition=%s\ncalib_status=%s\n"
	       "calib_source=%s\ncalib_requested_mode=%s\ncalib_mode_fallback=%u\n"
	       "calib_bytes=%u\ncalib_busy=%u\napd_lut_head=%s\n"
	       "calibrated=%u\nddm_valid=%u\n"
	       "ddm_tx_offset=%.2f\nddm_rx_offset=%.2f\n",
	       opt.calib_chip, opt.calib_part, opt.calib_status,
	       opt.calib_source,
	       opt.calib_req_mode[0] ? opt.calib_req_mode : "unknown",
	       opt.calib_mode_fallback ? 1U : 0U,
	       (unsigned int)opt.calib_bytes, opt.calib_busy ? 1U : 0U,
	       opt.apd_lut_head,
	       opt.calibrated ? 1U : 0U, opt.valid_ddm ? 1U : 0U,
	       opt.ddm_tx_offset_db, opt.ddm_rx_offset_db);
	if (opt.valid_ddm) {
		printf("temp_c=%.2f\nvcc_v=%.3f\ntx_bias_ma=%.2f\n"
		       "tx_power_dbm=%.2f\nrx_power_dbm=%.2f\n"
		       "tx_power_raw_dbm=%.2f\nrx_power_raw_dbm=%.2f\n",
		       opt.temp_c, opt.vcc_v, opt.tx_bias_ma,
		       opt.tx_power_dbm, opt.rx_power_dbm,
		       opt.tx_power_raw_dbm, opt.rx_power_raw_dbm);
	}
	return 0;
}

static int cmd_factory(bool refresh)
{
	struct zte_factory_info fac;
	int ret = zte_load_factory_info(&fac, refresh);

	if (ret < 0) {
		fprintf(stderr, "zte-ponctl: factory parameter partition unavailable (%s)\n",
			strerror(-ret));
		return 1;
	}
	printf("param_partition=%s\nmodel=%s\nhw_ver=%s\nsn=%s\nvendor_id=%s\n"
	       "vssn=%s\nmac=%s\nregid=%s\nloid=%s\nhas_loid_password=%u\n",
	       fac.param_part, fac.model, fac.hw_ver, fac.sn, fac.vendor_id,
	       fac.vssn, fac.mac, fac.regid[0] ? "***SET***" : "",
	       fac.loid, fac.loid_passwd[0] ? 1U : 0U);
	zte_secure_zero(&fac, sizeof(fac));
	return 0;
}

static void mac_add_offset(const uint8_t base[6], uint32_t offset, uint8_t out[6])
{
	uint32_t nic = ((uint32_t)base[3] << 16) |
		       ((uint32_t)base[4] << 8) |
		       (uint32_t)base[5];

	nic = (nic + offset) & 0x00ffffffU;
	out[0] = base[0];
	out[1] = base[1];
	out[2] = base[2];
	out[3] = (uint8_t)((nic >> 16) & 0xffU);
	out[4] = (uint8_t)((nic >> 8) & 0xffU);
	out[5] = (uint8_t)(nic & 0xffU);
}

static bool netdev_driver_is(const char *ifname, const char * const *allowed,
			     size_t n_allowed)
{
	char path[300], link_buf[256];
	const char *base_name;
	ssize_t n;
	size_t idx;

	snprintf(path, sizeof(path), "/sys/class/net/%s/device/driver", ifname);
	n = readlink(path, link_buf, sizeof(link_buf) - 1);
	if (n <= 0)
		return false;
	link_buf[n] = '\0';
	base_name = strrchr(link_buf, '/');
	base_name = base_name ? base_name + 1 : link_buf;
	for (idx = 0; idx < n_allowed; idx++) {
		if (strcmp(base_name, allowed[idx]) == 0)
			return true;
	}
	return false;
}

static bool find_pon_netdev_name(char *out, size_t out_sz)
{
	static const char * const pon_drvs[] = { "zx279133-pon" };
	DIR *drv_dir;
	struct dirent *ent;

	out[0] = '\0';
	drv_dir = opendir("/sys/bus/platform/drivers/zx279133-pon");
	if (drv_dir) {
		while ((ent = readdir(drv_dir)) != NULL) {
			char net_path[320];
			DIR *net_dir;
			struct dirent *nent;

			if (ent->d_name[0] == '.')
				continue;
			snprintf(net_path, sizeof(net_path),
				 "/sys/bus/platform/drivers/zx279133-pon/%s/net",
				 ent->d_name);
			net_dir = opendir(net_path);
			if (!net_dir)
				continue;
			while ((nent = readdir(net_dir)) != NULL) {
				if (nent->d_name[0] == '.' ||
				    strlen(nent->d_name) >= out_sz)
					continue;
				snprintf(out, out_sz, "%.*s",
					 (int)(out_sz - 1), nent->d_name);
				closedir(net_dir);
				closedir(drv_dir);
				return true;
			}
			closedir(net_dir);
		}
		closedir(drv_dir);
	}
	if (netdev_driver_is("pon", pon_drvs, 1)) {
		snprintf(out, out_sz, "pon");
		return true;
	}
	return false;
}

static int parse_lan_index(const char *ifname)
{
	const char *p;
	unsigned int val = 0;

	if (strncmp(ifname, "lan", 3) != 0)
		return -1;
	p = ifname + 3;
	if (!*p || *p == '0')
		return -1;
	while (*p) {
		if (!isdigit((unsigned char)*p))
			return -1;
		val = val * 10U + (unsigned int)(*p - '0');
		if (val > 15U)
			return -1;
		p++;
	}
	return (int)val;
}

static int set_iface_mac(int sock, const char *ifname, const uint8_t mac[6],
			 bool *changed)
{
	if (changed)
		*changed = false;
#ifdef __linux__
	{
		struct ifreq ifr;

		memset(&ifr, 0, sizeof(ifr));
		snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
		if (ioctl(sock, SIOCGIFHWADDR, &ifr) == 0 &&
		    memcmp(ifr.ifr_hwaddr.sa_data, mac, 6) == 0)
			return 0;

		memset(&ifr, 0, sizeof(ifr));
		snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
		ifr.ifr_hwaddr.sa_family = ARPHRD_ETHER;
		memcpy(ifr.ifr_hwaddr.sa_data, mac, 6);
		if (ioctl(sock, SIOCSIFHWADDR, &ifr) < 0)
			return -errno;
		if (changed)
			*changed = true;
		return 0;
	}
#else
	(void)sock;
	(void)ifname;
	(void)mac;
	return -EOPNOTSUPP;
#endif
}

static int apply_pon_netdev_mac(const struct zte_factory_info *fac,
				const struct zte_uci_cfg *ucfg,
				bool quiet_missing, bool *changed_out)
{
	uint8_t mac[6];
	char pon_name[32];
	bool has_mac = false, chg = false;
	int sock, ret;

	if (changed_out)
		*changed_out = false;
	if (ucfg && ucfg->pon_mac_set) {
		memcpy(mac, ucfg->pon_mac_bytes, 6U);
		has_mac = true;
	} else if (fac && fac->valid && zte_parse_mac_str(fac->mac, mac)) {
		has_mac = true;
	}
	if (!has_mac)
		return 0;

	if (!find_pon_netdev_name(pon_name, sizeof(pon_name))) {
		if (ucfg && ucfg->netdev[0]) {
			char sys_path[64];
			struct stat sb;

			snprintf(sys_path, sizeof(sys_path), "/sys/class/net/%s",
				 ucfg->netdev);
			if (stat(sys_path, &sb) == 0) {
				snprintf(pon_name, sizeof(pon_name), "%s",
					 ucfg->netdev);
			} else {
				return quiet_missing ? 0 : -ENODEV;
			}
		} else {
			return quiet_missing ? 0 : -ENODEV;
		}
	}

	sock = socket(AF_INET, SOCK_DGRAM, 0);
	if (sock < 0)
		return -errno;
	ret = set_iface_mac(sock, pon_name, mac, &chg);
	close(sock);
	if (ret < 0 && !quiet_missing) {
		fprintf(stderr, "zte-ponctl: set %s MAC failed: %s\n",
			pon_name, strerror(-ret));
	}
	if (ret == 0 && changed_out)
		*changed_out = chg;
	return ret;
}

static bool mac_in_list(const uint8_t cand[6], const uint8_t list[][6],
			size_t count)
{
	size_t i;

	for (i = 0; i < count; i++) {
		if (memcmp(cand, list[i], 6U) == 0)
			return true;
	}
	return false;
}

static int cmd_apply_mac(const char *pon_cfg_path, bool refresh, bool boot_only)
{
	static const char * const lan_drvs[] = {
		"zx279133-eth", "zx279133-ge", "zx279133-sg351-ge"
	};
	struct zte_factory_info fac;
	struct zte_uci_cfg ucfg;
	uint8_t base[6] = { 0 }, mac[6];
	uint8_t used_macs[32][6];
	uint8_t lan_custom_mac[16][6];
	bool lan_has_custom[16] = { 0 };
	uint8_t extra_custom_mac[8][6];
	bool extra_has_custom[8] = { 0 };
	size_t used_cnt = 0;
	bool has_base;
	bool has_miniolt = false;
	bool has_fttr = false;
	bool has_companion_lan = false;
	char companion_conduit[32] = "eth0";
	char pon_name[32] = { 0 };
	char lan_names[16][32];
	char extra_names[8][32];
	const char *net_cfg = zte_get_net_cfg_path();
	uint32_t spare_off;
	int ret, sock, idx, max_lan_idx = 0, extra_cnt = 0, applied = 0, errors = 0;
	DIR *net_dir;
	struct dirent *ent;

	{
		struct stat sb;

		if (stat("/proc/device-tree/soc/ethernet@19000000/zte,companion-lan",
			 &sb) == 0) {
			FILE *fp = fopen("/proc/device-tree/soc/ethernet@19000000/label",
					 "rb");

			has_companion_lan = true;
			if (fp) {
				size_t n = fread(companion_conduit, 1,
						 sizeof(companion_conduit) - 1U, fp);

				fclose(fp);
				if (n > 0)
					companion_conduit[n] = '\0';
				else
					snprintf(companion_conduit,
						 sizeof(companion_conduit), "eth0");
			}
		}
	}

	ret = zte_load_factory_info(&fac, refresh);
	has_base = (ret == 0 && zte_parse_mac_str(fac.mac, base));
	(void)zte_load_uci_cfg(pon_cfg_path, "/etc/config/zte-pon",
			       has_base ? &fac : NULL, &ucfg);

	if (!has_base && !ucfg.pon_mac_set) {
		fprintf(stderr,
			"zte-ponctl: valid factory MAC unavailable in parameter tags (%s)\n",
			ret < 0 ? strerror(-ret) : "invalid MAC");
		zte_secure_zero(&fac, sizeof(fac));
		zte_secure_zero(&ucfg, sizeof(ucfg));
		return 1;
	}
	zte_secure_zero(&fac, sizeof(fac));

	sock = socket(AF_INET, SOCK_DGRAM, 0);
	if (sock < 0) {
		fprintf(stderr, "zte-ponctl: socket failed: %s\n", strerror(errno));
		zte_secure_zero(&ucfg, sizeof(ucfg));
		return 1;
	}

	if (has_base)
		printf("base=%02x:%02x:%02x:%02x:%02x:%02x",
		       base[0], base[1], base[2], base[3], base[4], base[5]);
	else
		printf("base=none");

	if (find_pon_netdev_name(pon_name, sizeof(pon_name))) {
		bool chg = false;
		bool custom_pon = (!boot_only && ucfg.pon_mac_set) ||
				  (!has_base && ucfg.pon_mac_set);

		if (custom_pon)
			memcpy(mac, ucfg.pon_mac_bytes, 6U);
		else
			mac_add_offset(base, 0, mac);
		if (used_cnt < sizeof(used_macs) / sizeof(used_macs[0]))
			memcpy(used_macs[used_cnt++], mac, 6U);
		if (ucfg.pon_mac_set &&
		    !mac_in_list(ucfg.pon_mac_bytes, used_macs, used_cnt) &&
		    used_cnt < sizeof(used_macs) / sizeof(used_macs[0]))
			memcpy(used_macs[used_cnt++], ucfg.pon_mac_bytes, 6U);
		ret = set_iface_mac(sock, pon_name, mac, &chg);
		if (ret == 0) {
			printf(" %s=%02x:%02x:%02x:%02x:%02x:%02x%s",
			       pon_name, mac[0], mac[1], mac[2],
			       mac[3], mac[4], mac[5],
			       custom_pon ? "(custom)" : "");
			applied++;
		} else {
			fprintf(stderr, "\nzte-ponctl: set %s MAC failed: %s\n",
				pon_name, strerror(-ret));
			errors++;
		}
	} else if (ucfg.pon_mac_set &&
		   used_cnt < sizeof(used_macs) / sizeof(used_macs[0])) {
		memcpy(used_macs[used_cnt++], ucfg.pon_mac_bytes, 6U);
	}

	memset(lan_names, 0, sizeof(lan_names));
	memset(extra_names, 0, sizeof(extra_names));
	if (has_base) {
		net_dir = opendir("/sys/class/net");
		if (net_dir) {
			while ((ent = readdir(net_dir)) != NULL) {
				if (ent->d_name[0] == '.' ||
				    strchr(ent->d_name, '.') != NULL)
					continue;
				if (pon_name[0] &&
				    strcmp(ent->d_name, pon_name) == 0)
					continue;
				if (!netdev_driver_is(ent->d_name, lan_drvs,
						      sizeof(lan_drvs) / sizeof(lan_drvs[0])))
					continue;
				if (strcmp(ent->d_name, "mini-olt") == 0) {
					has_miniolt = true;
					continue;
				}
				if (strcmp(ent->d_name, "fttr0") == 0) {
					has_fttr = true;
					continue;
				}
				if (has_companion_lan &&
				    strcmp(ent->d_name, companion_conduit) == 0)
					continue;
				idx = parse_lan_index(ent->d_name);
				if (idx >= 1 && idx < 16) {
					snprintf(lan_names[idx],
						 sizeof(lan_names[idx]),
						 "lan%d", idx);
					if (idx > max_lan_idx)
						max_lan_idx = idx;
				} else if (extra_cnt < 8) {
					int pos = extra_cnt;

					while (pos > 0 &&
					       strcmp(ent->d_name,
						      extra_names[pos - 1]) < 0) {
						memcpy(extra_names[pos],
						       extra_names[pos - 1],
						       sizeof(extra_names[0]));
						pos--;
					}
					snprintf(extra_names[pos],
						 sizeof(extra_names[pos]),
						 "%.31s", ent->d_name);
					extra_cnt++;
				}
			}
			closedir(net_dir);
		}
	}

	if (!boot_only) {
		for (idx = 1; idx < 16; idx++) {
			if (!lan_names[idx][0])
				continue;
			if (zte_uci_read_netdev_mac(net_cfg, lan_names[idx],
						    lan_custom_mac[idx], NULL)) {
				lan_has_custom[idx] = true;
				if (!mac_in_list(lan_custom_mac[idx], used_macs, used_cnt) &&
				    used_cnt < sizeof(used_macs) / sizeof(used_macs[0]))
					memcpy(used_macs[used_cnt++], lan_custom_mac[idx], 6U);
			}
		}
		for (idx = 0; idx < extra_cnt; idx++) {
			if (zte_uci_read_netdev_mac(net_cfg, extra_names[idx],
						    extra_custom_mac[idx], NULL)) {
				extra_has_custom[idx] = true;
				if (!mac_in_list(extra_custom_mac[idx], used_macs, used_cnt) &&
				    used_cnt < sizeof(used_macs) / sizeof(used_macs[0]))
					memcpy(used_macs[used_cnt++], extra_custom_mac[idx], 6U);
			}
		}
	}

	spare_off = (uint32_t)(max_lan_idx + extra_cnt + 1);
	if (spare_off <= 8U)
		spare_off = 9U;

	for (idx = 1; idx < 16; idx++) {
		bool chg = false;

		if (!lan_names[idx][0])
			continue;
		if (lan_has_custom[idx]) {
			memcpy(mac, lan_custom_mac[idx], 6U);
		} else {
			mac_add_offset(base, (uint32_t)idx, mac);
			while (mac_in_list(mac, used_macs, used_cnt))
				mac_add_offset(base, spare_off++, mac);
			if (used_cnt < sizeof(used_macs) / sizeof(used_macs[0]))
				memcpy(used_macs[used_cnt++], mac, 6U);
		}
		ret = set_iface_mac(sock, lan_names[idx], mac, &chg);
		if (ret == 0) {
			printf(" %s=%02x:%02x:%02x:%02x:%02x:%02x%s",
			       lan_names[idx], mac[0], mac[1], mac[2],
			       mac[3], mac[4], mac[5],
			       lan_has_custom[idx] ? "(custom)" : "");
			applied++;
		} else {
			fprintf(stderr, "\nzte-ponctl: set %s MAC failed: %s\n",
				lan_names[idx], strerror(-ret));
			errors++;
		}
	}

	for (idx = 0; idx < extra_cnt; idx++) {
		bool chg = false;
		uint32_t off = (uint32_t)(max_lan_idx + 1 + idx);

		if (extra_has_custom[idx]) {
			memcpy(mac, extra_custom_mac[idx], 6U);
		} else {
			mac_add_offset(base, off, mac);
			while (mac_in_list(mac, used_macs, used_cnt))
				mac_add_offset(base, spare_off++, mac);
			if (used_cnt < sizeof(used_macs) / sizeof(used_macs[0]))
				memcpy(used_macs[used_cnt++], mac, 6U);
		}
		ret = set_iface_mac(sock, extra_names[idx], mac, &chg);
		if (ret == 0) {
			printf(" %s=%02x:%02x:%02x:%02x:%02x:%02x%s",
			       extra_names[idx], mac[0], mac[1], mac[2],
			       mac[3], mac[4], mac[5],
			       extra_has_custom[idx] ? "(custom)" : "");
			applied++;
		} else {
			fprintf(stderr, "\nzte-ponctl: set %s MAC failed: %s\n",
				extra_names[idx], strerror(-ret));
			errors++;
		}
	}

	if (has_base) {
		uint8_t br_mac[6];
		uint32_t br_off = 8U;

		do {
			mac_add_offset(base, br_off++, br_mac);
			br_mac[0] = (uint8_t)((br_mac[0] | 0x02U) & 0xfeU);
		} while (mac_in_list(br_mac, used_macs, used_cnt));
		printf(" br_lan_la=%02x:%02x:%02x:%02x:%02x:%02x",
		       br_mac[0], br_mac[1], br_mac[2],
		       br_mac[3], br_mac[4], br_mac[5]);
		if (has_miniolt) {
			bool chg = false;

			do {
				mac_add_offset(base, br_off++, mac);
				mac[0] = (uint8_t)((mac[0] | 0x02U) & 0xfeU);
			} while (mac_in_list(mac, used_macs, used_cnt) ||
				 memcmp(mac, br_mac, sizeof(mac)) == 0);
			if (used_cnt < sizeof(used_macs) / sizeof(used_macs[0]))
				memcpy(used_macs[used_cnt++], mac, 6U);
			ret = set_iface_mac(sock, "mini-olt", mac, &chg);
			if (ret == 0) {
				printf(" mini-olt=%02x:%02x:%02x:%02x:%02x:%02x",
				       mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
				applied++;
			} else {
				fprintf(stderr, "\nzte-ponctl: set mini-olt MAC failed: %s\n",
					strerror(-ret));
			}
		}
		if (has_fttr) {
			bool chg = false;

			do {
				mac_add_offset(base, br_off++, mac);
				mac[0] = (uint8_t)((mac[0] | 0x02U) & 0xfeU);
			} while (mac_in_list(mac, used_macs, used_cnt) ||
				 memcmp(mac, br_mac, sizeof(mac)) == 0);
			if (used_cnt < sizeof(used_macs) / sizeof(used_macs[0]))
				memcpy(used_macs[used_cnt++], mac, 6U);
			ret = set_iface_mac(sock, "fttr0", mac, &chg);
			if (ret == 0) {
				printf(" fttr0=%02x:%02x:%02x:%02x:%02x:%02x",
				       mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
				applied++;
			} else {
				fprintf(stderr, "\nzte-ponctl: set fttr0 MAC failed: %s\n",
					strerror(-ret));
			}
		}
	}

	printf("\n");
	close(sock);
	zte_secure_zero(&ucfg, sizeof(ucfg));
	if (applied == 0 && errors == 0) {
		fprintf(stderr, "zte-ponctl: no PON/LAN interfaces found\n");
		return 1;
	}
	return errors ? 1 : 0;
}

static int run_uci_cmd(char *const argv[])
{
	pid_t pid = fork();
	int st = 0;

	if (pid < 0)
		return -1;
	if (pid == 0) {
		int nullfd = open("/dev/null", O_WRONLY);

		if (nullfd >= 0) {
			(void)dup2(nullfd, STDOUT_FILENO);
			(void)dup2(nullfd, STDERR_FILENO);
			close(nullfd);
		}
		execvp("uci", argv);
		_exit(127);
	}
	if (waitpid(pid, &st, 0) < 0)
		return -1;
	return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -1;
}

static int run_uci_capture(char *const argv[], struct zte_strbuf *out)
{
	int pfd[2];
	pid_t pid;
	char buf[1024];
	ssize_t n;
	int st = 0;

	if (pipe(pfd) < 0)
		return -1;
	pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		return -1;
	}
	if (pid == 0) {
		int nullfd = open("/dev/null", O_WRONLY);

		close(pfd[0]);
		(void)dup2(pfd[1], STDOUT_FILENO);
		close(pfd[1]);
		if (nullfd >= 0) {
			(void)dup2(nullfd, STDERR_FILENO);
			close(nullfd);
		}
		execvp("uci", argv);
		_exit(127);
	}
	close(pfd[1]);
	while ((n = read(pfd[0], buf, sizeof(buf) - 1U)) > 0) {
		buf[n] = '\0';
		sb_puts(out, buf);
	}
	close(pfd[0]);
	if (waitpid(pid, &st, 0) < 0)
		return -1;
	return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -1;
}

static void strip_uci_quotes(const char *in, char *out, size_t out_sz)
{
	size_t len;

	if (!out || !out_sz)
		return;
	out[0] = '\0';
	if (!in)
		return;
	len = strlen(in);
	if (len >= 2U && ((in[0] == '\'' && in[len - 1U] == '\'') ||
			  (in[0] == '"' && in[len - 1U] == '"'))) {
		in++;
		len -= 2U;
	}
	if (len >= out_sz)
		len = out_sz - 1U;
	memcpy(out, in, len);
	out[len] = '\0';
}

static void persist_uci_netdev_mac(const char *ifname, const char *norm_mac)
{
	struct zte_strbuf dump;
	char *show_argv[] = { "uci", "-q", "show", "network", NULL };
	char dev_secs[8][64], if_secs[8][64];
	size_t ndev = 0, nif = 0, i;
	char cur_sec[64] = { 0 }, cur_type[32] = { 0 };
	char cur_name[64] = { 0 }, cur_dev[64] = { 0 };
	char expr[160];

	sb_init(&dump, 2048);
	if (run_uci_capture(show_argv, &dump) == 0 && dump.buf) {
		char *p = dump.buf;

		while (*p) {
			char *nl = strchr(p, '\n');
			char *eq;

			if (nl)
				*nl = '\0';
			if (strncmp(p, "network.", 8U) == 0 &&
			    (eq = strchr(p + 8U, '=')) != NULL) {
				char lhs[96], rhs[128];
				size_t lsz = (size_t)(eq - (p + 8U));
				char *dot;

				if (lsz >= sizeof(lhs))
					lsz = sizeof(lhs) - 1U;
				memcpy(lhs, p + 8U, lsz);
				lhs[lsz] = '\0';
				strip_uci_quotes(eq + 1, rhs, sizeof(rhs));
				dot = strchr(lhs, '.');
				if (!dot) {
					if (!strcmp(cur_type, "device") &&
					    !strcmp(cur_name, ifname) && ndev < 8U)
						snprintf(dev_secs[ndev++], sizeof(dev_secs[0]), "%s", cur_sec);
					else if (!strcmp(cur_type, "interface") &&
						 !strcmp(cur_dev, ifname) && nif < 8U)
						snprintf(if_secs[nif++], sizeof(if_secs[0]), "%s", cur_sec);
					snprintf(cur_sec, sizeof(cur_sec), "%.63s", lhs);
					snprintf(cur_type, sizeof(cur_type), "%.31s", rhs);
					cur_name[0] = '\0';
					cur_dev[0] = '\0';
				} else if (cur_sec[0] != '\0') {
					const char *opt = dot + 1;

					*dot = '\0';
					if (!strcmp(lhs, cur_sec)) {
						if (!strcmp(opt, "name"))
							snprintf(cur_name, sizeof(cur_name), "%.63s", rhs);
						else if (!strcmp(opt, "device") ||
							 (!strcmp(opt, "ifname") && !cur_dev[0])) {
							size_t ti = 0;

							while (rhs[ti] && !isspace((unsigned char)rhs[ti]) &&
							       ti + 1U < sizeof(cur_dev)) {
								cur_dev[ti] = rhs[ti];
								ti++;
							}
							cur_dev[ti] = '\0';
						}
					}
				}
			}
			if (!nl)
				break;
			p = nl + 1;
		}
		if (!strcmp(cur_type, "device") && !strcmp(cur_name, ifname) && ndev < 8U)
			snprintf(dev_secs[ndev++], sizeof(dev_secs[0]), "%s", cur_sec);
		else if (!strcmp(cur_type, "interface") && !strcmp(cur_dev, ifname) && nif < 8U)
			snprintf(if_secs[nif++], sizeof(if_secs[0]), "%s", cur_sec);
	}
	sb_free(&dump);

	if (norm_mac && *norm_mac) {
		if (ndev > 0U) {
			for (i = 0; i + 1U < ndev; i++) {
				char *del_argv[] = { "uci", "-q", "delete", expr, NULL };

				snprintf(expr, sizeof(expr), "network.%.63s.macaddr", dev_secs[i]);
				(void)run_uci_cmd(del_argv);
			}
			{
				char *set_argv[] = { "uci", "-q", "set", expr, NULL };

				snprintf(expr, sizeof(expr), "network.%.63s.macaddr=%.31s",
					 dev_secs[ndev - 1U], norm_mac);
				(void)run_uci_cmd(set_argv);
			}
		} else {
			char *add_argv[] = { "uci", "-q", "add", "network", "device", NULL };
			char *set_argv[] = { "uci", "-q", "set", expr, NULL };

			if (run_uci_cmd(add_argv) == 0) {
				snprintf(expr, sizeof(expr), "network.@device[-1].name=%s", ifname);
				(void)run_uci_cmd(set_argv);
				snprintf(expr, sizeof(expr), "network.@device[-1].macaddr=%s", norm_mac);
				(void)run_uci_cmd(set_argv);
			}
		}
	} else {
		for (i = 0; i < ndev; i++) {
			char *del_argv[] = { "uci", "-q", "delete", expr, NULL };

			snprintf(expr, sizeof(expr), "network.%.63s.macaddr", dev_secs[i]);
			(void)run_uci_cmd(del_argv);
		}
	}

	for (i = 0; i < nif; i++) {
		char *del_argv[] = { "uci", "-q", "delete", expr, NULL };

		snprintf(expr, sizeof(expr), "network.%.63s.macaddr", if_secs[i]);
		(void)run_uci_cmd(del_argv);
	}

	{
		char *del_pon1[] = { "uci", "-q", "delete", "pon.main.macaddr", NULL };
		char *del_pon2[] = { "uci", "-q", "delete", "pon.main.pon_mac", NULL };
		char *c_net[] = { "uci", "-q", "commit", "network", NULL };
		char *c_pon[] = { "uci", "-q", "commit", "pon", NULL };

		(void)run_uci_cmd(del_pon1);
		(void)run_uci_cmd(del_pon2);
		(void)run_uci_cmd(c_net);
		(void)run_uci_cmd(c_pon);
	}
}

static void run_ubus_net_reload(void)
{
	char *argv[] = { "ubus", "call", "network", "reload", NULL };
	pid_t pid = fork();
	int st = 0;

	if (pid < 0)
		return;
	if (pid == 0) {
		int nullfd = open("/dev/null", O_WRONLY);

		if (nullfd >= 0) {
			(void)dup2(nullfd, STDOUT_FILENO);
			(void)dup2(nullfd, STDERR_FILENO);
			close(nullfd);
		}
		execvp("ubus", argv);
		_exit(127);
	}
	(void)waitpid(pid, &st, 0);
}

static void persist_uci_pon_opt(const char *uci_key, const char *val)
{
	char expr[160];
	char *ensure_argv[] = { "uci", "-q", "set", "pon.main=pon", NULL };
	char *set_argv[] = { "uci", "-q", "set", expr, NULL };
	char *commit_argv[] = { "uci", "-q", "commit", "pon", NULL };

	snprintf(expr, sizeof(expr), "pon.main.%s=%s", uci_key, val ? val : "");
	(void)run_uci_cmd(ensure_argv);
	(void)run_uci_cmd(set_argv);
	(void)run_uci_cmd(commit_argv);
	zte_secure_zero(expr, sizeof(expr));
}

static int cmd_cred_update(const char *dev_path, const char *pon_cfg_path,
			   const char *sock_path, const char *field,
			   const char *new_val)
{
	struct zte_factory_info fac;
	struct zte_uci_cfg ucfg;
	struct zte_pon_info info;
	struct zte_pon_config kcfg;
	const char *uci_key = NULL;
	bool need_rereg = false;
	int fd, rc;

	if (!strcmp(field, "mac") || !strcmp(field, "pon-mac") ||
	    !strcmp(field, "macaddr")) {
		char pon_name[32], sys_path[64], cur_mac[32] = { 0 };
		uint8_t mac[6];
		char norm_upper[24] = { 0 }, norm_lower[24] = { 0 };
		bool mac_changed = false;

		(void)zte_load_factory_info(&fac, false);
		(void)zte_load_uci_cfg(pon_cfg_path, "/etc/config/zte-pon",
				       &fac, &ucfg);
		if (!find_pon_netdev_name(pon_name, sizeof(pon_name)))
			snprintf(pon_name, sizeof(pon_name), "%s",
				 ucfg.netdev[0] ? ucfg.netdev : "pon");
		if (!new_val) {
			snprintf(sys_path, sizeof(sys_path),
				 "/sys/class/net/%s/address", pon_name);
			(void)read_first_line(sys_path, cur_mac,
					      sizeof(cur_mac));
			printf("%s\n",
			       cur_mac[0] ? cur_mac :
			       (ucfg.pon_mac_set ? ucfg.pon_mac :
				(fac.mac[0] ? fac.mac : "-")));
			zte_secure_zero(&fac, sizeof(fac));
			zte_secure_zero(&ucfg, sizeof(ucfg));
			return 0;
		}
		if (!new_val[0] || !strcasecmp(new_val, "factory") ||
		    !strcasecmp(new_val, "default") || !strcasecmp(new_val, "auto")) {
			persist_uci_netdev_mac(pon_name, "");
			ucfg.pon_mac_set = false;
			ucfg.pon_mac[0] = '\0';
		} else {
			if (!zte_parse_mac_str(new_val, mac)) {
				fprintf(stderr,
					"zte-ponctl: invalid unicast MAC '%s'\n",
					new_val);
				zte_secure_zero(&fac, sizeof(fac));
				zte_secure_zero(&ucfg, sizeof(ucfg));
				return 1;
			}
			snprintf(norm_upper, sizeof(norm_upper),
				 "%02X:%02X:%02X:%02X:%02X:%02X",
				 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
			snprintf(norm_lower, sizeof(norm_lower),
				 "%02x:%02x:%02x:%02x:%02x:%02x",
				 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
			persist_uci_netdev_mac(pon_name, norm_upper);
			memcpy(ucfg.pon_mac_bytes, mac, 6U);
			snprintf(ucfg.pon_mac, sizeof(ucfg.pon_mac), "%s", norm_lower);
			ucfg.pon_mac_set = true;
		}
		rc = apply_pon_netdev_mac(&fac, &ucfg, false, &mac_changed);
		if (rc == 0) {
			run_ubus_net_reload();
			if (mac_changed) {
				fd = open_pon_rdonly(dev_path, &info);
				if (fd >= 0) {
					close(fd);
					if (zte_mode_is_epon(info.pon_mode) &&
					    info.initialized && !info.rx_los &&
					    info.onu_state >= 5U) {
						struct zte_pon_config rcfg = {
							.flags = ZTE_PON_CFG_F_REREGISTER,
						};

						(void)send_kernel_cfg(dev_path, &rcfg);
					}
				}
			}
			notify_pond_reload(sock_path);
		}
		zte_secure_zero(&fac, sizeof(fac));
		zte_secure_zero(&ucfg, sizeof(ucfg));
		return rc == 0 ? 0 : 1;
	}

	if (!new_val) {
		fd = open_pon_rdonly(dev_path, &info);
		if (fd < 0)
			return 1;
		close(fd);
		if (!strcmp(field, "sn"))
			printf("%s\n", info.sn);
		else if (!strcmp(field, "loid"))
			printf("%s\n", info.loid);
		else
			printf("configured\n");
		return 0;
	}

	if (!strcmp(field, "sn")) {
		uint8_t sn8[8];

		if (new_val[0] && !zte_parse_sn_8b(new_val, sn8)) {
			fprintf(stderr,
				"zte-ponctl: invalid SN '%s' (expect 12-char ASCII+Hex or 16-char Hex)\n",
				new_val);
			return 1;
		}
		uci_key = "serial_number";
		need_rereg = true;
	} else if (!strcmp(field, "loid")) {
		uci_key = "loid";
		need_rereg = true;
	} else if (!strcmp(field, "loid-password")) {
		uci_key = "loid_password";
		need_rereg = true;
	} else if (!strcmp(field, "regid")) {
		uci_key = "registration_id";
		need_rereg = true;
	}

	/* Persist to unified /etc/config/pon first so SSH and LuCI stay 100% in sync */
	if (uci_key)
		persist_uci_pon_opt(uci_key, new_val);

	(void)zte_load_factory_info(&fac, false);
	(void)zte_load_uci_cfg(pon_cfg_path, "/etc/config/zte-pon", &fac, &ucfg);
	memset(&kcfg, 0, sizeof(kcfg));
	kcfg.flags = ZTE_PON_CFG_F_SET_CRED;
	if (need_rereg)
		kcfg.flags |= ZTE_PON_CFG_F_REREGISTER;
	snprintf(kcfg.sn, sizeof(kcfg.sn), "%s", ucfg.sn);
	snprintf(kcfg.loid, sizeof(kcfg.loid), "%s", ucfg.loid);
	snprintf(kcfg.loid_passwd, sizeof(kcfg.loid_passwd), "%s", ucfg.loid_passwd);
	snprintf(kcfg.regid, sizeof(kcfg.regid), "%s", ucfg.regid);

	if (!strcmp(field, "sn"))
		snprintf(kcfg.sn, sizeof(kcfg.sn), "%s", new_val);
	else if (!strcmp(field, "loid"))
		snprintf(kcfg.loid, sizeof(kcfg.loid), "%s", new_val);
	else if (!strcmp(field, "loid-password"))
		snprintf(kcfg.loid_passwd, sizeof(kcfg.loid_passwd), "%s", new_val);
	else if (!strcmp(field, "regid"))
		snprintf(kcfg.regid, sizeof(kcfg.regid), "%s", new_val);

	rc = send_kernel_cfg(dev_path, &kcfg);
	if (rc == 0)
		notify_pond_reload(sock_path);
	zte_secure_zero(&kcfg, sizeof(kcfg));
	zte_secure_zero(&fac, sizeof(fac));
	zte_secure_zero(&ucfg, sizeof(ucfg));
	return rc;
}

static int cmd_peers(const char *dev_path, const char *action, bool as_json)
{
	const char *why;
	int fd, err;

	if (action && strcmp(action, "clear") != 0) {
		fprintf(stderr, "zte-ponctl: unknown peers action '%s'\n", action);
		return 1;
	}
	fd = open_pon_rdonly(dev_path, NULL);
	err = fd;
	if (fd >= 0) {
		err = action ? zte_peers_clear(fd) : zte_peers_show(fd, as_json);
		close(fd);
	}
	if (err >= 0)
		return 0;

	if (err == -ENOTTY)
		why = "not supported by the running kernel driver";
	else if (err == -EOPNOTSUPP)
		why = "not available in EPON modes";
	else
		why = strerror(-err);
	if (as_json && !action) {
		printf("{\"supported\":false,\"error\":\"%s\"}\n", why);
		return 0;
	}
	fprintf(stderr, "zte-ponctl: ONU list: %s\n", why);
	return 1;
}

static int cmd_watch(const char *dev_path, int secs)
{
	int s;

	printf("%-4s %-16s %-6s %-13s %-13s %-10s %-5s\n",
	       "SEC", "STATE", "ONU_ID", "PLOAM_RX/TX", "OMCI_RX/TX", "UGEM_PKT", "READY");
	for (s = 0; s < secs; s++) {
		struct zte_pon_info info;
		int fd = open_pon_rdonly(dev_path, &info);

		if (fd < 0)
			return 1;
		close(fd);
		printf("%-4d %-16s %-6u %6u/%-6u %6u/%-6u %-10u %-5u\n",
		       s + 1,
		       zte_onu_state_str(info.onu_state, info.pon_mode),
		       (unsigned int)info.onu_id,
		       (unsigned int)info.ploam_rx_cnt,
		       (unsigned int)info.ploam_tx_cnt,
		       (unsigned int)info.omci_rx_cnt,
		       (unsigned int)info.omci_tx_cnt,
		       (unsigned int)info.ugem_omcc_tx_pkts,
		       (unsigned int)info.service_ready);
		fflush(stdout);
		if (s + 1 < secs)
			sleep(1);
	}
	return 0;
}

static int cmd_calibrate_bin(const char *blob_path, int bus, bool force)
{
	char bus_buf[16];
	char *argv[7];
	int n = 0;
	pid_t pid;
	int st = 0;

	if (!blob_path || !*blob_path) {
		fprintf(stderr, "zte-ponctl: calibrate-bin requires <blob_path> [bus]\n");
		return 1;
	}
	argv[n++] = "zte-pon-calibrate";
	argv[n++] = "--bin";
	if (force)
		argv[n++] = "--force";
	argv[n++] = (char *)blob_path;
	if (bus >= 0) {
		snprintf(bus_buf, sizeof(bus_buf), "%d", bus);
		argv[n++] = bus_buf;
	}
	argv[n] = NULL;

	pid = fork();
	if (pid < 0)
		return 1;
	if (pid == 0) {
		execv("/usr/sbin/zte-pon-calibrate", argv);
		_exit(127);
	}
	if (waitpid(pid, &st, 0) < 0)
		return 1;
	return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}

static int run_calib_script(bool force)
{
#ifdef ZTE_CORE_MULTICALL
	char *argv_force[] = { "zte-pon-calibrate", "--force", NULL };
	char *argv_norm[] = { "zte-pon-calibrate", NULL };

	return force ? zte_pon_calibrate_main(2, argv_force) :
		       zte_pon_calibrate_main(1, argv_norm);
#else
	pid_t pid = fork();
	int st = 0;

	if (pid < 0)
		return 1;
	if (pid == 0) {
		if (force)
			execl("/usr/sbin/zte-pon-calibrate",
			      "zte-pon-calibrate", "--force", (char *)NULL);
		else
			execl("/usr/sbin/zte-pon-calibrate",
			      "zte-pon-calibrate", (char *)NULL);
		_exit(127);
	}
	if (waitpid(pid, &st, 0) < 0)
		return 1;
	return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
#endif
}

static void print_usage(void)
{
	fprintf(stderr,
		"Usage: zte-ponctl <command> [options]\n"
		"Commands:\n"
		"  status [--json|-j]       Show full PON status (human or JSON)\n"
		"  status-json              Emit <2ms structured telemetry JSON\n"
		"  apply [--reinit] [--require-sn]  Apply UCI / factory PON config\n"
		"  reregister               Trigger PLOAM / LOID re-registration\n"
		"  init | reinit [mode]     Initialize or force-reinit PON MAC/SerDes\n"
		"  laser <on|off> | stop    Enable or shut down BOSA TX laser\n"
		"  omci-dump [--json|-j] [--redact]  Dump last 32 OMCI / EPON 0x8809 OAM PDUs from /dev/zte-pon\n"
		"                           (--redact leaves out LOID passwords, for sharing)\n"
		"  diag-snap [out.bin]      Dump opaque binary hardware diagnostic snapshot\n"
		"  ddm [--raw] | i2c        Read BOSA optical DDM telemetry (--raw forces uncalibrated read)\n"
		"  factory [--refresh]      Read parameter tags TAGH0201 factory identity\n"
		"  apply-mac [--boot] [--refresh]  Apply PON MAC (+0), lan1..lanN (+1..+N), extra GE (+N+1), br-lan LA\n"
		"  calibrate | recalibrate  Program GN28L96/GN28L97 BOSA LUTs\n"
		"  calibrate-bin [--force] <blob> [bus]  Program 1028B/1024B binary BOSA image\n"
		"  datapath | gemport       Show active OMCI T-CONT/GEM/VLAN flows\n"
		"  l2br [--json|-j]         Show zfp-l2b pure-L2 optical bridge offload status\n"
		"  peers [--json|-j]        List the ONUs seen on this PON port (deduplicated)\n"
		"  peers clear              Forget the ONUs recorded so far\n"
		"  sn|mac|loid|loid-password|regid [val]  Get or set credential\n"
		"  watch [secs]             Monitor live PON counters (default 15s)\n");
}

#ifdef ZTE_CORE_MULTICALL
int zte_ponctl_main(int argc, char **argv)
#else
int main(int argc, char **argv)
#endif
{
	const char *dev_path = ZTE_PON_DEV_PATH;
	const char *pon_cfg_path = "/etc/config/pon";
	const char *sock_path = ZTE_PON_SOCK_PATH;
	const char *sub = "status";
	const char *arg1 = NULL;
	const char *arg2 = NULL;
	bool json_flag = false;
	bool reinit_flag = false;
	bool refresh_flag = false;
	bool require_sn = false;
	bool boot_flag = false;
	bool raw_flag = false;
	bool redact_flag = false;
	int i, pos = 0;

	/* Tag for the syslog lines of any command (send_kernel_cfg, apply) */
	openlog("zte-ponctl", LOG_PID, LOG_DAEMON);

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-j") || !strcmp(argv[i], "--json")) {
			json_flag = true;
		} else if (!strcmp(argv[i], "--reinit") || !strcmp(argv[i], "--force")) {
			reinit_flag = true;
		} else if (!strcmp(argv[i], "--refresh")) {
			refresh_flag = true;
		} else if (!strcmp(argv[i], "--require-sn")) {
			require_sn = true;
		} else if (!strcmp(argv[i], "--boot")) {
			boot_flag = true;
		} else if (!strcmp(argv[i], "--raw")) {
			raw_flag = true;
		} else if (!strcmp(argv[i], "--redact")) {
			redact_flag = true;
		} else if ((!strcmp(argv[i], "-d") || !strcmp(argv[i], "--dev")) && i + 1 < argc) {
			dev_path = argv[++i];
		} else if ((!strcmp(argv[i], "-c") || !strcmp(argv[i], "--config")) && i + 1 < argc) {
			pon_cfg_path = argv[++i];
		} else if ((!strcmp(argv[i], "-s") || !strcmp(argv[i], "--sock")) && i + 1 < argc) {
			sock_path = argv[++i];
		} else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
			print_usage();
			return 0;
		} else if (pos == 0) {
			sub = argv[i];
			pos++;
		} else if (pos == 1) {
			arg1 = argv[i];
			pos++;
		} else if (pos == 2) {
			arg2 = argv[i];
			pos++;
		}
	}

	if (!strcmp(sub, "status-json"))
		return cmd_status_json(dev_path, pon_cfg_path, sock_path);
	if (!strcmp(sub, "l2br-json"))
		return cmd_l2br(dev_path, true);
	if (!strcmp(sub, "l2br"))
		return cmd_l2br(dev_path, json_flag);
	if (!strcmp(sub, "status"))
		return json_flag ?
		       cmd_status_json(dev_path, pon_cfg_path, sock_path) :
		       cmd_status_human(dev_path, pon_cfg_path, sock_path);
	if (!strcmp(sub, "apply") || !strcmp(sub, "configure"))
		return cmd_apply(dev_path, pon_cfg_path, sock_path, reinit_flag, NULL, require_sn);
	if (!strcmp(sub, "init"))
		return cmd_apply(dev_path, pon_cfg_path, sock_path, false, arg1, require_sn);
	if (!strcmp(sub, "reinit"))
		return cmd_apply(dev_path, pon_cfg_path, sock_path, true, arg1, require_sn);
	if (!strcmp(sub, "reregister") || !strcmp(sub, "register")) {
		struct zte_pon_config kcfg = { .flags = ZTE_PON_CFG_F_REREGISTER };

		return send_kernel_cfg(dev_path, &kcfg);
	}
	if (!strcmp(sub, "stop")) {
		struct zte_pon_config kcfg = { .flags = ZTE_PON_CFG_F_STOP_LASER };

		return send_kernel_cfg(dev_path, &kcfg);
	}
	if (!strcmp(sub, "laser")) {
		if (arg1 && (!strcasecmp(arg1, "off") || !strcmp(arg1, "0"))) {
			struct zte_pon_config kcfg = { .flags = ZTE_PON_CFG_F_STOP_LASER };

			return send_kernel_cfg(dev_path, &kcfg);
		}
		return cmd_apply(dev_path, pon_cfg_path, sock_path, false, NULL, require_sn);
	}
	if (!strcmp(sub, "omci-dump"))
		return cmd_omci_dump(dev_path, json_flag, redact_flag);
	if (!strcmp(sub, "diag-snap"))
		return cmd_diag_snap(dev_path, arg1);
	if (!strcmp(sub, "ddm") || !strcmp(sub, "i2c") || !strcmp(sub, "optical") ||
	    !strcmp(sub, "unlock"))
		return cmd_ddm(dev_path, pon_cfg_path, raw_flag);
	if (!strcmp(sub, "factory"))
		return cmd_factory(refresh_flag);
	if (!strcmp(sub, "apply-mac") || !strcmp(sub, "apply_mac"))
		return cmd_apply_mac(pon_cfg_path, refresh_flag, boot_flag);
	if (!strcmp(sub, "calibrate"))
		return run_calib_script(reinit_flag);
	if (!strcmp(sub, "recalibrate"))
		return run_calib_script(true);
	if (!strcmp(sub, "calibrate-bin"))
		return cmd_calibrate_bin(arg1, arg2 ? atoi(arg2) : -1, reinit_flag);
	if (!strcmp(sub, "datapath") || !strcmp(sub, "gemport")) {
		struct zte_strbuf dp;

		sb_init(&dp, 512);
		if (query_pond_ipc(sock_path, "DATAPATH\n", &dp) ||
		    query_kernel_datapath_json(dev_path, &dp))
			printf("%s\n", dp.buf);
		else
			printf("{\"service_ready\":false,\"count\":0,\"candidates\":[]}\n");
		sb_free(&dp);
		return 0;
	}
	if (!strcmp(sub, "mib") || !strcmp(sub, "mib-dump")) {
		struct zte_strbuf mb;

		sb_init(&mb, 2048);
		if (query_pond_ipc(sock_path, "MIB\n", &mb))
			printf("%s\n", mb.buf);
		else
			printf("{\"mib_count\":0,\"error\":\"zte-pond_unreachable\"}\n");
		sb_free(&mb);
		return 0;
	}
	if (!strcmp(sub, "dump")) {
		(void)cmd_status_human(dev_path, pon_cfg_path, sock_path);
		return cmd_omci_dump(dev_path, false, redact_flag);
	}
	if (!strcmp(sub, "sn") || !strcmp(sub, "mac") ||
	    !strcmp(sub, "pon-mac") || !strcmp(sub, "macaddr") ||
	    !strcmp(sub, "loid") || !strcmp(sub, "loid-password") ||
	    !strcmp(sub, "regid"))
		return cmd_cred_update(dev_path, pon_cfg_path, sock_path, sub, arg1);
	if (!strcmp(sub, "peers"))
		return cmd_peers(dev_path, arg1, json_flag);
	if (!strcmp(sub, "watch"))
		return cmd_watch(dev_path, arg1 ? atoi(arg1) : 15);

	print_usage();
	return 1;
}
