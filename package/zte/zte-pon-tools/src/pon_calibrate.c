// SPDX-License-Identifier: GPL-2.0-only
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "zte_core.h"


#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef __linux__
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <net/if.h>
#include <sys/mount.h>
#endif

#include "zte_pond.h"

/* Optional mock I2C callbacks for host ASan/UBSan unit testing */
typedef int (*zc_i2c_read_fn)(int bus, uint8_t addr, uint8_t reg,
			      uint8_t *out, uint16_t len);
typedef int (*zc_i2c_write_fn)(int bus, uint8_t addr, uint8_t reg, uint8_t val);

static zc_i2c_read_fn g_mock_i2c_read;
static zc_i2c_write_fn g_mock_i2c_write;

void zc_pon_calib_set_i2c_mock(zc_i2c_read_fn rfn, zc_i2c_write_fn wfn)
{
	g_mock_i2c_read = rfn;
	g_mock_i2c_write = wfn;
}

static void calib_usleep(unsigned int us)
{
	if (g_mock_i2c_write || zc_root_prefix()[0])
		return;
	struct timespec ts = {
		.tv_sec = us / 1000000U,
		.tv_nsec = (long)(us % 1000000U) * 1000L,
	};
	nanosleep(&ts, NULL);
}

static int bosa_i2c_open(int bus)
{
	if (g_mock_i2c_write || g_mock_i2c_read)
		return 2000 + bus;
	char dev[32];
	snprintf(dev, sizeof(dev), "/dev/i2c-%d", bus);
	int fd = open(dev, O_RDWR | O_CLOEXEC);
	return fd < 0 ? -errno : fd;
}

static void bosa_i2c_close(int fd)
{
	if (!g_mock_i2c_write && !g_mock_i2c_read && fd >= 0)
		close(fd);
}

static int bosa_read(int fd, int bus, uint8_t addr, uint8_t reg,
		     uint8_t *out, uint16_t len)
{
	if (g_mock_i2c_read)
		return g_mock_i2c_read(bus, addr, reg, out, len);
#ifdef __linux__
	struct i2c_msg msgs[2] = {
		{ .addr = addr, .flags = 0, .len = 1, .buf = &reg },
		{ .addr = addr, .flags = I2C_M_RD, .len = len, .buf = out },
	};
	struct i2c_rdwr_ioctl_data rdwr = { .msgs = msgs, .nmsgs = 2 };
	return ioctl(fd, I2C_RDWR, &rdwr) < 0 ? -errno : 0;
#else
	(void)fd; (void)bus; (void)addr; (void)reg; (void)out; (void)len;
	return -EOPNOTSUPP;
#endif
}

static int bosa_write_delay(int fd, int bus, uint8_t addr, uint8_t reg,
			    uint8_t val, unsigned int delay_us,
			    uint32_t *wrote_cnt)
{
	int rc = -EOPNOTSUPP;

	if (g_mock_i2c_write) {
		rc = g_mock_i2c_write(bus, addr, reg, val);
	} else {
#ifdef __linux__
		uint8_t buf[2] = { reg, val };
		struct i2c_msg msg = {
			.addr = addr, .flags = 0, .len = 2, .buf = buf
		};
		struct i2c_rdwr_ioctl_data rdwr = { .msgs = &msg, .nmsgs = 1 };
		for (int t = 0; t < 3; t++) {
			if (ioctl(fd, I2C_RDWR, &rdwr) >= 0) {
				rc = 0;
				break;
			}
			rc = -errno;
			calib_usleep(1000);
		}
#else
		(void)fd;
#endif
	}
	if (rc == 0) {
		if (wrote_cnt)
			(*wrote_cnt)++;
		if (delay_us > 0)
			calib_usleep(delay_us);
	}
	return rc;
}

static int bosa_select_page(int fd, int bus, uint8_t page, unsigned int delay_us)
{
	return bosa_write_delay(fd, bus, 0x51U, 0x7fU, page, delay_us, NULL);
}

static void ensure_pon_netdev_up(void)
{
#ifdef __linux__
	if (zc_root_prefix()[0])
		return;
	if (zte_find_gpon_i2c_bus() >= 0)
		return;
	if (access("/sys/firmware/devicetree/base/soc/ethernet@19000000/pon/zte,defer-tx-until-configured", F_OK) == 0 ||
	    access("/proc/device-tree/soc/ethernet@19000000/pon/zte,defer-tx-until-configured", F_OK) == 0)
		return;
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	if (s < 0)
		return;
	struct ifreq ifr;
	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "pon");
	if (ioctl(s, SIOCGIFFLAGS, &ifr) == 0 && !(ifr.ifr_flags & IFF_UP)) {
		ifr.ifr_flags |= IFF_UP;
		if (ioctl(s, SIOCSIFFLAGS, &ifr) == 0)
			calib_usleep(100000);
	}
	close(s);
#endif
}

#define MAX_CALIB_MOUNTS	7U

struct calib_mount {
	char dir[256];
	char part_idx[32];
	char part_name[32];
	bool mounted;
	bool staged_tmp;
};

struct calib_cfg_map {
	int chip_sel;   /* -1 = auto, 0=UX3360, 1=GN28L95, 2=UX3361, 3=GN28L97, 4=GN28L96 */
	int gn97_mcu;   /* -1 = unset, 0=EEPROM, 1=host-load */
	int gn96_mcu;
	int ux61_mcu;
	int ux60_mcu;
	int gn95_mcu;
	int cfg_mnt_idx;
	char cfg_path[512];
};

static bool file_exists_nonempty(const char *dir, const char *rel_name,
				 char *out_path, size_t out_sz, size_t *sz_out)
{
	char full[512];
	struct stat sb;

	if (!dir || !*dir || !rel_name || !*rel_name)
		return false;
	if (strcmp(rel_name, ".") == 0)
		snprintf(full, sizeof(full), "%s", dir);
	else
		snprintf(full, sizeof(full), "%s/%s", dir, rel_name);
	if (stat(full, &sb) != 0 || !S_ISREG(sb.st_mode) || sb.st_size <= 0)
		return false;
	if (out_path && out_sz > 0)
		snprintf(out_path, out_sz, "%s", full);
	if (sz_out)
		*sz_out = (size_t)sb.st_size;
	return true;
}

static bool dir_exists(const char *dir, const char *rel_name,
		       char *out_path, size_t out_sz)
{
	char full[512];
	struct stat sb;

	if (!dir || !*dir)
		return false;
	if (!rel_name || !*rel_name || strcmp(rel_name, ".") == 0)
		snprintf(full, sizeof(full), "%s", dir);
	else
		snprintf(full, sizeof(full), "%s/%s", dir, rel_name);
	if (stat(full, &sb) != 0 || !S_ISDIR(sb.st_mode))
		return false;
	if (out_path && out_sz > 0)
		snprintf(out_path, out_sz, "%s", full);
	return true;
}

static bool parse_oem_scalar_int(const char *path, int *val_out)
{
	FILE *fp = fopen(path, "r");
	char line[256];

	if (!fp)
		return false;
	while (fgets(line, sizeof(line), fp)) {
		char *p = line;
		while (*p && isspace((unsigned char)*p))
			p++;
		if (!*p || *p == '#' || *p == ';')
			continue;
		char *sep = strchr(p, ':');
		if (!sep)
			sep = strchr(p, '=');
		char *vp = sep ? (sep + 1) : p;
		while (*vp && isspace((unsigned char)*vp))
			vp++;
		if (!*vp)
			continue;
		char *end = NULL;
		long v = strtol(vp, &end, 0);
		if (end != vp) {
			*val_out = (int)v;
			fclose(fp);
			return true;
		}
	}
	fclose(fp);
	return false;
}

static void parse_bob_config_file(const char *path, struct calib_cfg_map *cfg,
				  int mnt_idx)
{
	FILE *fp = fopen(path, "r");
	char line[256];

	if (!fp)
		return;
	while (fgets(line, sizeof(line), fp)) {
		char *p = line;
		while (*p && isspace((unsigned char)*p))
			p++;
		if (!*p || *p == '#' || *p == ';')
			continue;
		char *sep = strchr(p, '=');
		if (!sep)
			sep = strchr(p, ':');
		if (!sep)
			continue;
		*sep++ = '\0';
		size_t kl = strlen(p);
		while (kl > 0 && isspace((unsigned char)p[kl - 1]))
			p[--kl] = '\0';
		while (*sep && isspace((unsigned char)*sep))
			sep++;
		char *end = NULL;
		long lv = strtol(sep, &end, 0);
		if (end == sep)
			continue;
		int val = (int)lv;

		if (!strcasecmp(p, "BOB_CHIP_SELECT") && cfg->chip_sel < 0)
			cfg->chip_sel = val;
		else if (!strcasecmp(p, "GN28L97_MCU_MODE") && cfg->gn97_mcu < 0) {
			cfg->gn97_mcu = val;
			if (cfg->cfg_mnt_idx < 0) {
				cfg->cfg_mnt_idx = mnt_idx;
				snprintf(cfg->cfg_path, sizeof(cfg->cfg_path), "%s", path);
			}
		} else if (!strcasecmp(p, "UX3361_MCU_MODE") && cfg->ux61_mcu < 0) {
			cfg->ux61_mcu = val;
			if (cfg->cfg_mnt_idx < 0) {
				cfg->cfg_mnt_idx = mnt_idx;
				snprintf(cfg->cfg_path, sizeof(cfg->cfg_path), "%s", path);
			}
		} else if (!strcasecmp(p, "UX3360_MCU_MODE") && cfg->ux60_mcu < 0) {
			cfg->ux60_mcu = val;
			if (cfg->cfg_mnt_idx < 0) {
				cfg->cfg_mnt_idx = mnt_idx;
				snprintf(cfg->cfg_path, sizeof(cfg->cfg_path), "%s", path);
			}
		} else if (!strcasecmp(p, "GN28L96_MCU_MODE") && cfg->gn96_mcu < 0) {
			cfg->gn96_mcu = val;
			if (cfg->cfg_mnt_idx < 0) {
				cfg->cfg_mnt_idx = mnt_idx;
				snprintf(cfg->cfg_path, sizeof(cfg->cfg_path), "%s", path);
			}
		} else if ((!strcasecmp(p, "GN28L95_MCU_MODE") ||
			    !strcasecmp(p, "GN25L95_MCU_MODE")) &&
			   cfg->gn95_mcu < 0) {
			cfg->gn95_mcu = val;
			if (cfg->cfg_mnt_idx < 0) {
				cfg->cfg_mnt_idx = mnt_idx;
				snprintf(cfg->cfg_path, sizeof(cfg->cfg_path), "%s", path);
			}
		}
	}
	fclose(fp);
}

static bool is_param_mount_name(const char *name)
{
	return !strcasecmp(name, "parameter tags") ||
	       !strcasecmp(name, "parameter_tags") ||
	       !strcasecmp(name, "tagparam");
}

static void scan_oem_bob_config_dir(const char *dir, int mnt_idx,
				    struct calib_cfg_map *cfg)
{
	static const char * const chip_sel_paths[] = {
		"GN28L95_datas_backup/BOB_CHIP_SELECT",
		"GN28L97_datas_backup/BOB_CHIP_SELECT",
		"GN28L96_datas_backup/BOB_CHIP_SELECT",
		"GN28L95_datas/BOB_CHIP_SELECT",
		"GN28L97_datas/BOB_CHIP_SELECT",
		"GN28L96_datas/BOB_CHIP_SELECT",
		"BOB_CHIP_SELECT",
	};
	static const struct {
		const char *rel;
		int kind; /* 0=ux60, 1=gn95, 2=ux61, 3=gn97, 4=gn96 */
	} mcu_paths[] = {
		{ "GN28L97_datas_backup/GN28L97_MCU_MODE", 3 },
		{ "GN28L97_datas/GN28L97_MCU_MODE",        3 },
		{ "GN28L97_MCU_MODE",                      3 },
		{ "GN28L96_datas_backup/GN28L96_MCU_MODE", 4 },
		{ "GN28L96_datas/GN28L96_MCU_MODE",        4 },
		{ "GN28L95_datas_backup/GN28L96_MCU_MODE", 4 },
		{ "GN28L96_MCU_MODE",                      4 },
		{ "GN28L95_datas_backup/UX3361_MCU_MODE",  2 },
		{ "GN28L95_datas/UX3361_MCU_MODE",         2 },
		{ "UX3361_MCU_MODE",                       2 },
		{ "GN28L95_datas_backup/UX3360_MCU_MODE",  0 },
		{ "GN28L95_datas/UX3360_MCU_MODE",         0 },
		{ "UX3360_MCU_MODE",                       0 },
		{ "GN28L95_datas_backup/GN28L95_MCU_MODE", 1 },
		{ "GN28L95_datas/GN28L95_MCU_MODE",        1 },
		{ "GN28L95_MCU_MODE",                      1 },
		{ "GN28L95_datas_backup/GN25L95_MCU_MODE", 1 },
		{ "GN25L95_MCU_MODE",                      1 },
	};
	char fp[512];
	int val = 0;

	for (size_t i = 0; i < sizeof(chip_sel_paths) / sizeof(chip_sel_paths[0]) &&
	     cfg->chip_sel < 0; i++) {
		if (file_exists_nonempty(dir, chip_sel_paths[i], fp, sizeof(fp), NULL) &&
		    parse_oem_scalar_int(fp, &val)) {
			cfg->chip_sel = val;
		}
	}

	for (size_t i = 0; i < sizeof(mcu_paths) / sizeof(mcu_paths[0]); i++) {
		int *dst = (mcu_paths[i].kind == 4) ? &cfg->gn96_mcu :
			   (mcu_paths[i].kind == 3) ? &cfg->gn97_mcu :
			   (mcu_paths[i].kind == 2) ? &cfg->ux61_mcu :
			   (mcu_paths[i].kind == 0) ? &cfg->ux60_mcu :
						      &cfg->gn95_mcu;
		if (*dst >= 0)
			continue;
		if (file_exists_nonempty(dir, mcu_paths[i].rel, fp, sizeof(fp), NULL) &&
		    parse_oem_scalar_int(fp, &val)) {
			*dst = val;
			if (cfg->cfg_mnt_idx < 0) {
				cfg->cfg_mnt_idx = mnt_idx;
				snprintf(cfg->cfg_path, sizeof(cfg->cfg_path), "%s", fp);
			}
		}
	}

	static const char * const cfg_files[] = {
		"bob.cfg", "config.txt", "bob/bob.cfg",
	};
	for (size_t i = 0; i < sizeof(cfg_files) / sizeof(cfg_files[0]); i++) {
		if (file_exists_nonempty(dir, cfg_files[i], fp, sizeof(fp), NULL))
			parse_bob_config_file(fp, cfg, mnt_idx);
	}
}

static void scan_oem_bob_config(const struct calib_mount *mounts, size_t nmnts,
				struct calib_cfg_map *cfg)
{
	/* Prefer parameter tags partition first (OEM /tagparam), then remaining mounts */
	for (size_t i = 0; i < nmnts; i++) {
		if (is_param_mount_name(mounts[i].part_name))
			scan_oem_bob_config_dir(mounts[i].dir, (int)i, cfg);
	}
	for (size_t i = 0; i < nmnts; i++) {
		if (!is_param_mount_name(mounts[i].part_name))
			scan_oem_bob_config_dir(mounts[i].dir, (int)i, cfg);
	}
}

static bool str_contains_ci(const char *hay, const char *needle)
{
	size_t nlen = strlen(needle);
	if (!hay || !nlen)
		return false;
	for (const char *p = hay; *p; p++) {
		if (strncasecmp(p, needle, nlen) == 0)
			return true;
	}
	return false;
}

enum bin_chip_filter {
	BIN_CHIP_ANY = 0,
	BIN_CHIP_ONLY_GN25L95 = 1,
	BIN_CHIP_EXCLUDE_GN25L95 = 2,
};

static bool bin_file_matches_chip_filter(const char *path,
					 enum bin_chip_filter filt)
{
	uint8_t pn[7] = { 0 };
	const char *base;
	bool is_25 = false, have_pn = false;
	int fd;

	if (filt == BIN_CHIP_ANY)
		return true;
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd >= 0) {
		if (pread(fd, pn, sizeof(pn), 0x28) == (ssize_t)sizeof(pn)) {
			if (memcmp(pn, "GN25L95", 7U) == 0) {
				is_25 = true;
				have_pn = true;
			} else if (memcmp(pn, "GN28L9", 6U) == 0) {
				is_25 = false;
				have_pn = true;
			}
		}
		close(fd);
	}
	if (!have_pn) {
		base = strrchr(path, '/');
		base = base ? (base + 1) : path;
		is_25 = str_contains_ci(base, "gn25l95");
	}
	return filt == BIN_CHIP_ONLY_GN25L95 ? is_25 : !is_25;
}

static bool find_bin_calib_file(const char *dir, bool want_epon, bool exact_only,
				enum bin_chip_filter filt,
				char *out_path, size_t out_sz)
{
	static const char * const epon_cands[] = {
		"bob_GN28L96_epon.bin", "bob_GN28L95_epon.bin",
		"bob_GN25L95_epon.bin", "BOB_GN28L96_EPON.bin",
		"bobdefault_epon.bin",
		"bob/bob_GN28L96_epon.bin", "bob/bob_GN28L95_epon.bin",
	};
	static const char * const gpon_cands[] = {
		"bob_GN28L96_gpon.bin", "bob_GN28L95_gpon.bin",
		"bob_GN25L95_gpon.bin", "BOB_GN28L96_GPON.bin",
		"bobdefault_gpon.bin",
		"bob/bob_GN28L96_gpon.bin", "bob/bob_GN28L95_gpon.bin",
		"bob/bob_GN25L95_gpon.bin",
	};
	static const char * const generic_cands[] = {
		"bob.bin", "GN28L96.bin", "gn28l96.bin",
		"GN28L95.bin", "gn28l95.bin", "GN25L95.bin", "gn25l95.bin",
		"bobdefault.bin", "bob/bob.bin", "bob/GN28L96.bin",
		"bob/GN28L95.bin", "bob/GN25L95.bin", "bob/bobdefault.bin",
	};
	const char * const *first = want_epon ? epon_cands : gpon_cands;
	size_t nfirst = want_epon ? (sizeof(epon_cands) / sizeof(epon_cands[0])) :
				    (sizeof(gpon_cands) / sizeof(gpon_cands[0]));
	const char * const *second = want_epon ? gpon_cands : epon_cands;
	size_t nsecond = want_epon ? (sizeof(gpon_cands) / sizeof(gpon_cands[0])) :
				     (sizeof(epon_cands) / sizeof(epon_cands[0]));

	for (size_t i = 0; i < nfirst; i++) {
		size_t fsz = 0;
		if (file_exists_nonempty(dir, first[i], out_path, out_sz, &fsz) &&
		    (fsz == 1028U || fsz == 1024U) &&
		    bin_file_matches_chip_filter(out_path, filt))
			return true;
	}
	if (!exact_only) {
		for (size_t i = 0; i < nsecond; i++) {
			size_t fsz = 0;
			if (file_exists_nonempty(dir, second[i], out_path, out_sz, &fsz) &&
			    (fsz == 1028U || fsz == 1024U) &&
			    bin_file_matches_chip_filter(out_path, filt))
				return true;
		}
		for (size_t i = 0; i < sizeof(generic_cands) / sizeof(generic_cands[0]); i++) {
			size_t fsz = 0;
			if (file_exists_nonempty(dir, generic_cands[i], out_path, out_sz, &fsz) &&
			    (fsz == 1028U || fsz == 1024U) &&
			    bin_file_matches_chip_filter(out_path, filt))
				return true;
		}
	}

	/* Scan top-level and `bob/` subdir for any 1028B/1024B *.bin (prefer mode tag) */
	const char *subdirs[2] = { "", "/bob" };
	const char *pref_tag = want_epon ? "epon" : "gpon";
	char fallback_path[512] = "";

	for (int s = 0; s < 2; s++) {
		char sdir[300];
		int sn = snprintf(sdir, sizeof(sdir), "%s%s", dir, subdirs[s]);
		if (sn < 0 || (size_t)sn >= sizeof(sdir))
			continue;
		DIR *d = opendir(sdir);
		if (!d)
			continue;
		struct dirent *de;
		while ((de = readdir(d)) != NULL) {
			size_t nl = strlen(de->d_name);
			if (nl < 5 || strcasecmp(de->d_name + nl - 4, ".bin") != 0)
				continue;
			char fp[600];
			struct stat sb;
			int fn = snprintf(fp, sizeof(fp), "%s/%s", sdir, de->d_name);
			if (fn < 0 || (size_t)fn >= sizeof(fp) || (size_t)fn >= out_sz)
				continue;
			if (stat(fp, &sb) == 0 && S_ISREG(sb.st_mode) &&
			    (sb.st_size == 1028 || sb.st_size == 1024) &&
			    bin_file_matches_chip_filter(fp, filt)) {
				if (str_contains_ci(de->d_name, pref_tag)) {
					memcpy(out_path, fp, (size_t)fn + 1U);
					closedir(d);
					return true;
				}
				if (!exact_only && !fallback_path[0] &&
				    (size_t)fn < sizeof(fallback_path))
					memcpy(fallback_path, fp, (size_t)fn + 1U);
			}
		}
		closedir(d);
	}
	if (!exact_only && fallback_path[0]) {
		snprintf(out_path, out_sz, "%s", fallback_path);
		return true;
	}
	return false;
}

static bool parse_hex_token_byte(const char *tok, uint8_t *out)
{
	if (!tok || !*tok)
		return false;
	while (*tok && isspace((unsigned char)*tok))
		tok++;
	if (*tok == '"' || *tok == '\'')
		tok++;
	if (tok[0] == '0' && (tok[1] == 'x' || tok[1] == 'X'))
		tok += 2;
	if (!isxdigit((unsigned char)tok[0]))
		return false;
	char *end = NULL;
	unsigned long v = strtoul(tok, &end, 16);
	if (!end || v > 0xffUL)
		return false;
	while (*end && isspace((unsigned char)*end))
		end++;
	if (*end == '"' || *end == '\'')
		end++;
	while (*end && isspace((unsigned char)*end))
		end++;
	if (*end != '\0' && *end != ',' && *end != ';' && *end != '#')
		return false;
	*out = (uint8_t)v;
	return true;
}

static bool bytes_all_zero(const uint8_t *buf, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		if (buf[i] != 0U)
			return false;
	}
	return true;
}

static int bosa_unlock_ff(int fd, int bus)
{
	int rc = 0;

	for (int r = 0x7b; r <= 0x7e && !rc; r++)
		rc = bosa_write_delay(fd, bus, 0x51U, (uint8_t)r, 0xffU, 3000U, NULL);
	return rc;
}

static int load_ascii_reg_table(const char *path, uint8_t start_reg,
				uint8_t end_reg, bool is_gn97_tbl81,
				uint8_t vals[256], bool present[256])
{
	FILE *fp = fopen(path, "r");
	char line[256];
	unsigned int seq_idx = 0;
	unsigned int max_len = (unsigned int)end_reg - (unsigned int)start_reg + 1U;

	memset(vals, 0, 256);
	memset(present, 0, 256 * sizeof(bool));
	if (!fp)
		return -errno;

	while (fgets(line, sizeof(line), fp)) {
		char *p = line;
		while (*p && isspace((unsigned char)*p))
			p++;
		if (!*p || *p == '#' || *p == ';' || *p == '/' || *p == '[')
			continue;

		char *save = NULL;
		char *t1 = strtok_r(p, " \t:=\r\n", &save);
		char *t2 = strtok_r(NULL, " \t:=\r\n", &save);
		if (!t1)
			continue;

		unsigned int reg_u = 0;
		uint8_t val = 0;
		if (t2) {
			if (!parse_hex_token_byte(t2, &val))
				continue;
			if (is_gn97_tbl81) {
				if (strcasecmp(t1, "SAFE_MODE_STARTUP") == 0) {
					reg_u = (unsigned int)start_reg + 8U;
				} else if (strcasecmp(t1, "EEPROM_CTRL_1") == 0) {
					reg_u = (unsigned int)start_reg + 13U;
				} else {
					unsigned int mapped =
						(seq_idx < 8U) ? seq_idx :
						(seq_idx < 12U) ? (seq_idx + 1U) :
								  (seq_idx + 2U);
					reg_u = (unsigned int)start_reg + mapped;
					seq_idx++;
				}
			} else {
				if (seq_idx >= max_len)
					continue;
				reg_u = (unsigned int)start_reg + seq_idx;
				seq_idx++;
			}
		} else if (parse_hex_token_byte(t1, &val)) {
			if (seq_idx >= max_len)
				continue;
			reg_u = (unsigned int)start_reg + seq_idx;
			seq_idx++;
		} else {
			continue;
		}
		if (reg_u < start_reg || reg_u > end_reg)
			continue;
		vals[reg_u] = val;
		present[reg_u] = true;
	}
	fclose(fp);
	return 0;
}

/*
 * Program Semtech GN28L96 / GN28L97 from 7 OEM ASCII LUT files per bobtest
 * `write_all_datas_to_GN28L96 / GN28L97 @ 0x15ff0..0x163d0`.
 */
static int program_gn28l97_ascii(int fd, int bus, const char *base_dir,
				 const char *chip_name, bool force,
				 const char *step_str, uint32_t *wrote_out,
				 uint8_t apd_head[4], uint8_t a2_60[10])
{
	int step = (!step_str || !strcasecmp(step_str, "all")) ? 0 : atoi(step_str);
	int rc = 0;
	uint8_t marker = 0;

	if (!force && step == 0 &&
	    bosa_select_page(fd, bus, 0x81U, 5000U) == 0 &&
	    bosa_read(fd, bus, 0x51U, 0x88U, &marker, 1U) == 0 &&
	    marker == 0x6aU) {
		uint8_t chk_apd[4] = { 0 }, chk_a2[10] = { 0 };

		if (bosa_select_page(fd, bus, 0x83U, 5000U) == 0)
			(void)bosa_read(fd, bus, 0x51U, 0xc0U, chk_apd, 4U);
		(void)bosa_select_page(fd, bus, 0x00U, 5000U);
		(void)bosa_read(fd, bus, 0x51U, 0x60U, chk_a2, 10U);
		/*
		 * Require non-zero TX power (A2h 0x66..0x67) in addition to
		 * Temp/Vcc (0x60..0x63) and APD LUT head: on units whose
		 * volatile GN28L97 RAM boots with marker 0x6a intact yet dark
		 * TX (-40.00 dBm / 0x0000, e.g. blank mtd6 + mtd4 backup),
		 * skipping calibration leaves the laser dark permanently.
		 */
		if (!bytes_all_zero(chk_apd, 4U) && !bytes_all_zero(chk_a2, 4U) &&
		    !bytes_all_zero(&chk_a2[6], 2U)) {
			memcpy(apd_head, chk_apd, 4U);
			memcpy(a2_60, chk_a2, 10U);
			return 1; /* already_calibrated */
		}
	}

	/* Step 1: Unlock 0x7b..0x7e = 0xff (NEVER GN28L96 5-byte seq) */
	if (step == 0 || step == 1) {
		rc = bosa_unlock_ff(fd, bus);
		if (!rc)
			calib_usleep(5000U);
	}

	static const struct {
		int step_id;
		uint8_t page;
		uint8_t start_reg;
		uint8_t end_reg;
		bool is_81;
		const char *c1;
		const char *c2;
	} tables[] = {
		{ 2, 0x00U, 0x00U, 0x7aU, false, "A2_Lower.txt",                   NULL },
		{ 3, 0x82U, 0x80U, 0xbfU, false, "Bias_LUT.txt",                   NULL },
		{ 4, 0x82U, 0xc0U, 0xffU, false, "Modulation_M01_32_Location.txt", "Modulation_LUT.txt" },
		{ 5, 0x83U, 0xc0U, 0xffU, false, "apd_LUT.txt",                    "APD_LUT.txt" },
		{ 6, 0x84U, 0xc0U, 0xdfU, false, "eye_shaping_LUT.txt",            NULL },
		{ 7, 0x80U, 0x80U, 0xffU, false, "A2_Table_80.txt",                "Table_80.txt" },
		{ 8, 0x81U, 0x80U, 0xffU, true,  "A2_Table_81.txt",                "Table_81.txt" },
	};

	for (size_t ti = 0; ti < sizeof(tables) / sizeof(tables[0]) && !rc; ti++) {
		if (step != 0 && step != tables[ti].step_id)
			continue;
		char fp[512];
		if (!file_exists_nonempty(base_dir, tables[ti].c1, fp, sizeof(fp), NULL) &&
		    (!tables[ti].c2 ||
		     !file_exists_nonempty(base_dir, tables[ti].c2, fp, sizeof(fp), NULL)))
			continue;

		uint8_t vals[256];
		bool pres[256];
		if (load_ascii_reg_table(fp, tables[ti].start_reg, tables[ti].end_reg,
					 tables[ti].is_81, vals, pres) < 0)
			continue;

		rc = bosa_select_page(fd, bus, tables[ti].page, 5000U);
		for (int r = tables[ti].start_reg; r <= tables[ti].end_reg && !rc; r++) {
			if (!pres[r])
				continue;
			/*
			 * Match OEM bobtest (0x15d08) & v1.0 file order: defer
			 * SAFE_MODE_STARTUP (0x88) and EEPROM_CTRL_1 (0x8d) until
			 * after 0x8e..0xff are programmed so the laser TX path is
			 * not latched prematurely in safe mode.
			 */
			if (tables[ti].is_81 && (r == 0x88 || r == 0x8d))
				continue;
			if (tables[ti].is_81 && r == 0x8a && (vals[r] & 0xfeU) != 0xa2U)
				continue;
			rc = bosa_write_delay(fd, bus, 0x51U, (uint8_t)r, vals[r],
					      3000U, wrote_out);
		}
		if (!rc && tables[ti].is_81) {
			if (pres[0x88])
				rc = bosa_write_delay(fd, bus, 0x51U, 0x88U, vals[0x88],
						      3000U, wrote_out);
			if (!rc && pres[0x8d])
				rc = bosa_write_delay(fd, bus, 0x51U, 0x8dU, vals[0x8d],
						      3000U, wrote_out);
		}
		if (!rc && tables[ti].page == 0x83U)
			(void)bosa_read(fd, bus, 0x51U, 0xc0U, apd_head, 4U);
	}

	if (!rc && step == 0 && *wrote_out == 0U) {
		fprintf(stderr, "zte-pon-calibrate: %s parsed 0 bytes from %s\n",
			chip_name ? chip_name : "GN28L97", base_dir);
		return -ENODATA;
	}

	if (!rc) {
		calib_usleep(200000U);
		(void)bosa_select_page(fd, bus, 0x00U, 50000U);
		(void)bosa_read(fd, bus, 0x51U, 0x60U, a2_60, 10U);
	}
	return rc;
}

/*
 * Parse OEM UX3361.ini / UX3360.ini section into `[start_reg, end_reg]`.
 * OEM line format: `<SEC>_<dec_reg>="<hex_val>"` (e.g. `A2_0="64"`,
 * `Table81h_128="3a"`, `A2_Table80h_228="00"`).
 */
static int load_ini_section_bytes(const char *path, const char *sec_name,
				  uint8_t start_reg, uint8_t end_reg,
				  uint8_t vals[256], bool present[256])
{
	FILE *fp = fopen(path, "r");
	char line[256], want_hdr[64];
	bool in_sec = false;
	unsigned int seq_idx = 0;
	unsigned int max_len = (unsigned int)end_reg - (unsigned int)start_reg + 1U;

	memset(vals, 0, 256);
	memset(present, 0, 256 * sizeof(bool));
	if (!fp)
		return -errno;
	snprintf(want_hdr, sizeof(want_hdr), "[%s]", sec_name);

	while (fgets(line, sizeof(line), fp)) {
		char *p = line;
		while (*p && isspace((unsigned char)*p))
			p++;
		size_t n = strlen(p);
		while (n > 0 && isspace((unsigned char)p[n - 1]))
			p[--n] = '\0';
		if (!*p || *p == ';' || *p == '#')
			continue;
		if (*p == '[') {
			in_sec = (strcasecmp(p, want_hdr) == 0);
			continue;
		}
		if (!in_sec)
			continue;

		char *eq = strchr(p, '=');
		unsigned int reg_u = 256U;
		uint8_t val = 0;
		if (eq) {
			*eq++ = '\0';
			while (*eq && isspace((unsigned char)*eq))
				eq++;
			size_t kl = strlen(p);
			while (kl > 0 && isspace((unsigned char)p[kl - 1]))
				p[--kl] = '\0';
			if (!parse_hex_token_byte(eq, &val))
				continue;

			const char *us = strrchr(p, '_');
			bool dec_ok = false;
			if (us && us[1] && isdigit((unsigned char)us[1])) {
				char *end = NULL;
				unsigned long dec = strtoul(us + 1, &end, 10);
				if (end && *end == '\0' && dec <= 255UL) {
					dec_ok = true;
					if (dec >= start_reg && dec <= end_reg)
						reg_u = (unsigned int)dec;
					else if (start_reg > 0U && dec < max_len)
						reg_u = (unsigned int)start_reg + (unsigned int)dec;
				}
			}
			if (!dec_ok) {
				uint8_t hex_reg = 0;
				if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X') &&
				    parse_hex_token_byte(p, &hex_reg)) {
					if (hex_reg >= start_reg && hex_reg <= end_reg)
						reg_u = hex_reg;
					else if (start_reg > 0U && hex_reg < max_len)
						reg_u = (unsigned int)start_reg + hex_reg;
				} else if (seq_idx < max_len) {
					reg_u = (unsigned int)start_reg + seq_idx++;
				}
			}
		} else if (parse_hex_token_byte(p, &val)) {
			if (seq_idx < max_len)
				reg_u = (unsigned int)start_reg + seq_idx++;
		} else {
			continue;
		}
		if (reg_u < start_reg || reg_u > end_reg)
			continue;
		vals[reg_u] = val;
		present[reg_u] = true;
	}
	fclose(fp);
	return 0;
}

static int ux_soft_tx_toggle(int fd, int bus)
{
	uint8_t cur6e = 0;
	int rc;

	(void)bosa_read(fd, bus, 0x51U, 0x6eU, &cur6e, 1U);
	rc = bosa_write_delay(fd, bus, 0x51U, 0x6eU, (uint8_t)(cur6e | 0x40U),
			      5000U, NULL);
	if (!rc) {
		calib_usleep(5000U);
		rc = bosa_write_delay(fd, bus, 0x51U, 0x6eU,
				      (uint8_t)(cur6e & ~0x40U), 5000U, NULL);
	}
	return rc;
}

/*
 * Program UX3361 (`870 B`, skip Page 0x80 reg 0xe4) or UX3360 (`692 B`,
 * Page 0x85 4-segment layout, skip Page 0x80 reg 0xe3) per bobtest
 * `write_all_datas_to_UX3361 @ 0x11c40` / `write_all_datas_to_UX3360 @ 0x1183c`.
 */
static int program_ux_ini(int fd, int bus, const char *ini_path, bool is_ux3361,
			  uint32_t *wrote_out, uint8_t apd_head[4],
			  uint8_t a2_60[10])
{
	struct ux_sec {
		const char *sec;
		uint8_t page;
		uint8_t start_reg;
		uint8_t end_reg;
		int skip_reg;
	};
	static const struct ux_sec ux61_secs[] = {
		{ "A2",          0x80U, 0x00U, 0x7aU, -1   },
		{ "Table81h",    0x81U, 0x80U, 0xeaU, -1   },
		{ "Table82h",    0x82U, 0x80U, 0xeaU, -1   },
		{ "Table83h",    0x83U, 0x80U, 0xeaU, -1   },
		{ "Table84h",    0x84U, 0x80U, 0xffU, -1   },
		{ "Table85h",    0x85U, 0x80U, 0xffU, -1   },
		{ "Table86h",    0x86U, 0x80U, 0xaaU, -1   },
		{ "A2_Table80h", 0x80U, 0x80U, 0xffU, 0xe4 },
	};
	static const struct ux_sec ux60_secs[] = {
		{ "A2",               0x80U, 0x00U, 0x7aU, -1   },
		{ "BiasLUT",          0x81U, 0x80U, 0xe8U, -1   },
		{ "MODLUT",           0x82U, 0x80U, 0xe8U, -1   },
		{ "APDLUT",           0x83U, 0x80U, 0xe8U, -1   },
		{ "APC&RE_LUT",       0x84U, 0x80U, 0xd3U, -1   },
		{ "Dark_Current_LUT", 0x85U, 0x80U, 0x94U, -1   },
		{ "RX_EQ_LUT",        0x85U, 0xa0U, 0xaaU, -1   },
		{ "RX_PE_LUT",        0x85U, 0xb0U, 0xb7U, -1   },
		{ "LOS_LUT",          0x85U, 0xc0U, 0xd4U, -1   },
		{ "A2_Table80h",      0x80U, 0x80U, 0xedU, 0xe3 },
	};

	const struct ux_sec *secs = is_ux3361 ? ux61_secs : ux60_secs;
	size_t nsec = is_ux3361 ?
		      (sizeof(ux61_secs) / sizeof(ux61_secs[0])) :
		      (sizeof(ux60_secs) / sizeof(ux60_secs[0]));

	/* Step 1: Unlock 0x51 0x7b..0x7e = 0xff */
	int rc = bosa_unlock_ff(fd, bus);

	/* Step 2: Enter table write mode: Page 0x80 reg 0xb7 |= 0x01 */
	if (!rc)
		rc = bosa_select_page(fd, bus, 0x80U, 5000U);
	if (!rc) {
		uint8_t b7 = 0;
		(void)bosa_read(fd, bus, 0x51U, 0xb7U, &b7, 1U);
		rc = bosa_write_delay(fd, bus, 0x51U, 0xb7U,
				      (uint8_t)(b7 | 0x01U), 5000U, NULL);
	}

	/* Step 3: Write LUT tables in OEM order (A2_Table80h last restores 0xb7) */
	for (size_t i = 0; i < nsec && !rc; i++) {
		uint8_t vals[256];
		bool pres[256];

		if (load_ini_section_bytes(ini_path, secs[i].sec,
					   secs[i].start_reg, secs[i].end_reg,
					   vals, pres) < 0)
			continue;
		rc = bosa_select_page(fd, bus, secs[i].page, 5000U);
		for (int r = secs[i].start_reg; r <= secs[i].end_reg && !rc; r++) {
			if (!pres[r] || r == secs[i].skip_reg)
				continue;
			rc = bosa_write_delay(fd, bus, 0x51U, (uint8_t)r,
					      vals[r], 3000U, wrote_out);
		}
		if (!rc && secs[i].page == 0x83U)
			(void)bosa_read(fd, bus, 0x51U, 0xc0U, apd_head, 4U);
	}

	if (!rc && *wrote_out == 0U) {
		fprintf(stderr, "zte-pon-calibrate: %s parsed 0 bytes from %s\n",
			is_ux3361 ? "UX3361" : "UX3360", ini_path);
		return -ENODATA;
	}

	/* Step 4: Release Soft TX Disable (0x6e BIT(6) pulse) & park at Page 0x80 */
	if (!rc)
		rc = ux_soft_tx_toggle(fd, bus);
	if (!rc) {
		(void)bosa_select_page(fd, bus, 0x80U, 10000U);
		(void)bosa_read(fd, bus, 0x51U, 0x60U, a2_60, 10U);
	}
	return rc;
}

/*
 * Program Semtech GN28L95 from 5 OEM ASCII files per bobtest
 * `write_all_datas_to_GN28L95 @ 0x11664..0x117f8`:
 *  Page 0x00 A2_Lower.txt (0x00..0x7a, full 123B incl. 0x6e control) ->
 *  Page 0x04 Bias_LUT.txt (0x80..0xff) ->
 *  Page 0x05 Modualtion_LUT.txt (0x80..0xff) ->
 *  Page 0x06 APD_LUT.txt (0xc0..0xff) ->
 *  Page 0x02 A2_Table_2.txt (0x80..0xff) -> 0x7f = 0x02.
 */
static int program_gn28l95_ascii(int fd, int bus, const char *base_dir,
				 uint32_t *wrote_out,
				 uint8_t apd_head[4], uint8_t a2_60[10])
{
	int rc = bosa_unlock_ff(fd, bus);

	static const struct {
		uint8_t page;
		uint8_t start_reg;
		uint8_t end_reg;
		const char *c1;
		const char *c2;
	} tbls[] = {
		{ 0x00U, 0x00U, 0x7aU, "A2_Lower.txt",       NULL },
		{ 0x04U, 0x80U, 0xffU, "Bias_LUT.txt",       NULL },
		{ 0x05U, 0x80U, 0xffU, "Modualtion_LUT.txt", "Modulation_LUT.txt" },
		{ 0x06U, 0xc0U, 0xffU, "APD_LUT.txt",        "apd_LUT.txt" },
		{ 0x02U, 0x80U, 0xffU, "A2_Table_2.txt",     "Table_02.txt" },
	};

	for (size_t i = 0; i < sizeof(tbls) / sizeof(tbls[0]) && !rc; i++) {
		char fp[512];
		if (!file_exists_nonempty(base_dir, tbls[i].c1, fp, sizeof(fp), NULL) &&
		    (!tbls[i].c2 ||
		     !file_exists_nonempty(base_dir, tbls[i].c2, fp, sizeof(fp), NULL)))
			continue;
		uint8_t vals[256];
		bool pres[256];
		if (load_ascii_reg_table(fp, tbls[i].start_reg, tbls[i].end_reg,
					 false, vals, pres) < 0)
			continue;
		rc = bosa_select_page(fd, bus, tbls[i].page, 5000U);
		for (int r = tbls[i].start_reg; r <= tbls[i].end_reg && !rc; r++) {
			if (!pres[r])
				continue;
			rc = bosa_write_delay(fd, bus, 0x51U, (uint8_t)r, vals[r],
					      3000U, wrote_out);
		}
		if (!rc && tbls[i].page == 0x06U)
			(void)bosa_read(fd, bus, 0x51U, 0xc0U, apd_head, 4U);
	}

	if (!rc && *wrote_out == 0U) {
		fprintf(stderr, "zte-pon-calibrate: GN28L95 parsed 0 bytes from %s\n",
			base_dir);
		return -ENODATA;
	}

	if (!rc) {
		(void)bosa_select_page(fd, bus, 0x02U, 20000U);
		(void)bosa_read(fd, bus, 0x51U, 0x60U, a2_60, 10U);
	}
	return rc;
}

/*
 * Program the CMDC DCMG150 auxiliary GPON BOSA (ZTE ZX279511 / Semtech
 * GN25L95 class, 1310 nm TX / 1490 nm RX) from its OEM calibration image
 * `GN25L95_datas/ZX279511.ini`.  This file uses the compact single-index
 * ASCII form (`A2__0="50"`, `BiasLUT__128="8"`, ...) written by the stock
 * ZXIC BSP, not the `A2__00__0` two-index UX3361 form.
 *
 * The stock DCMG150 GPON success path runs `bobtest_1g
 * write_all_datas_to_GN25L95`.  Like program_gn28l95_ascii(), the LUT tables
 * live in the GN25L95 native banks, NOT in UX-style 0x80+ pages:
 *   [A2]  0x00..0x7a and 0x80..0xff -> Page 0x80 (A2 + live DDM 0x60..0x69)
 *   [BiasLUT] 0x80..0xe8 -> Page 0x04
 *   [MODLUT]  0x80..0xe8 -> Page 0x05
 *   [APDLUT]  0x80..0xe8 -> Page 0x06
 *   [A2_LUT3] 0x80..0xdc -> Page 0x02
 * A2 0x7b..0x7f are password/page-select and are never written as data.
 *
 * Verified on both boards 2026-12-17: on the GPON receive path (bus0,
 * calib_bus=0) the 0x81..0x84 pages silently read back 0xff after every
 * write, while 0x02/0x04/0x05/0x06 accept and retain data (write
 * "65 99 66" to page 0x06 -> read back "65 99 66").  The stock firmware
 * keeps APDLUT "65 99 66" at page 0x06 and A2_LUT3 "aa 00 c9" at page 0x02.
 * The former 0x80+ mapping therefore wrote all four LUTs into dead banks:
 * apd_lut_head stayed "ff ff ff ff" in the calib state file and the RX
 * APD/BIAS/MOD tables never took effect -- the reason GPON never saw light.
 *
 * After programming, leave the device parked on Page 0x80 so DDM reads
 * return live analog values.
 */
static int program_zx279511_ini(int fd, int bus, const char *ini_path,
				uint32_t *wrote_out,
				uint8_t apd_head[4], uint8_t a2_60[10])
{
	static const struct {
		const char *sec;
		uint8_t page;
		uint8_t start_reg;
		uint8_t end_reg;
	} secs[] = {
		{ "A2",      0x80U, 0x00U, 0x7aU },
		{ "A2",      0x80U, 0x80U, 0xffU },
		{ "BiasLUT", 0x04U, 0x80U, 0xe8U },
		{ "MODLUT",  0x05U, 0x80U, 0xe8U },
		{ "APDLUT",  0x06U, 0x80U, 0xe8U },
		{ "A2_LUT3", 0x02U, 0x80U, 0xdcU },
	};
	/* Unlock the 0x51 register writes.  On the GN25L95 native LUT banks
	 * (pages 0x02/0x04/0x05/0x06) this alone makes them writable; no
	 * table-write-mode bit is needed (verified by read-back on both boards).
	 * The old 0x80+ mapping needed a 0xb7 BIT(0) poke, which is gone now. */
	int rc = bosa_unlock_ff(fd, bus);

	for (size_t i = 0; i < sizeof(secs) / sizeof(secs[0]) && !rc; i++) {
		uint8_t vals[256];
		bool pres[256];

		if (load_ini_section_bytes(ini_path, secs[i].sec,
					   secs[i].start_reg, secs[i].end_reg,
					   vals, pres) < 0)
			continue;
		rc = bosa_select_page(fd, bus, secs[i].page, 5000U);
		for (int r = secs[i].start_reg; r <= secs[i].end_reg && !rc; r++) {
			/* 0x7b..0x7e are the unlock password and 0x7f selects the
			 * register page; OEM bobtest never writes them as data. */
			if (!pres[r] || (r >= 0x7b && r <= 0x7f))
				continue;
			rc = bosa_write_delay(fd, bus, 0x51U, (uint8_t)r,
					      vals[r], 3000U, wrote_out);
		}
		if (!rc && secs[i].page == 0x06U)
			(void)bosa_read(fd, bus, 0x51U, 0x80U, apd_head, 4U);
	}

	if (!rc && *wrote_out == 0U) {
		fprintf(stderr,
			"zte-pon-calibrate: ZX279511 parsed 0 bytes from %s\n",
			ini_path);
		return -ENODATA;
	}

	/* Release Soft TX Disable (A2h 0x6e BIT(6)) so the 1310 nm laser can
	 * actually emit once the PON driver asserts gpon-txp-gpios.  Select the
	 * A2 bank first so 0x6e is the real TX control register, then leave the
	 * device parked on Page 0x80 (A2) so DDM 0x60..0x69 reads live values. */
	if (!rc)
		rc = bosa_select_page(fd, bus, 0x80U, 5000U);
	if (!rc)
		rc = ux_soft_tx_toggle(fd, bus);
	if (!rc) {
		(void)bosa_select_page(fd, bus, 0x80U, 10000U);
		(void)bosa_read(fd, bus, 0x51U, 0x60U, a2_60, 10U);
	}
	return rc;
}

/*
 * UX3326C at 0x60 is the ZX279201 FTTR downstream mini-OLT BOSA, NOT a
 * GPON uplink BOSA.  Its register image comes from bob_ux3326.bin and is
 * programmed by zte-fttrd; the PON calibration path deliberately does not
 * touch it (the former program_ux3326_ini() helpers were removed here).
 */

static long read_lock_holder_pid(const char *pid_path)
{
	FILE *fp = fopen(pid_path, "r");
	char buf[32];
	long pid = -1;

	if (!fp)
		return -1;
	if (fgets(buf, sizeof(buf), fp)) {
		char *end = NULL;
		long v = strtol(buf, &end, 10);
		if (end != buf && v > 0)
			pid = v;
	}
	fclose(fp);
	return pid;
}

bool zte_pon_calib_lock_acquire(char *lock_dir, size_t lock_sz,
				bool *owned_out)
{
	char pid_path[416], tmp_path[448];
	long self_pid = (long)getpid();
	const char *p = zc_rel_path(ZTE_PON_CALIB_LOCK, lock_dir, lock_sz);

	if (owned_out)
		*owned_out = false;
	if (!p || !*p)
		return false;
	if (p != lock_dir)
		snprintf(lock_dir, lock_sz, "%s", p);
	{
		char parent[384];
		const char *slash = strrchr(lock_dir, '/');
		if (slash && slash > lock_dir &&
		    (size_t)(slash - lock_dir) < sizeof(parent)) {
			memcpy(parent, lock_dir, (size_t)(slash - lock_dir));
			parent[slash - lock_dir] = '\0';
			(void)mkdir(parent, 0755);
		}
	}
	snprintf(pid_path, sizeof(pid_path), "%s/pid", lock_dir);
	snprintf(tmp_path, sizeof(tmp_path), "%s/pid.tmp.%ld", lock_dir, self_pid);

	for (int attempt = 0; attempt < 30; attempt++) {
		struct stat sb;
		long holder = read_lock_holder_pid(pid_path);

		/* Re-entrant in-process pass-through (e.g. dual-BoB / --bin) */
		if (holder == self_pid)
			return true;

		if (lstat(lock_dir, &sb) == 0 && !S_ISDIR(sb.st_mode))
			(void)unlink(lock_dir);
		if (mkdir(lock_dir, 0755) == 0) {
			FILE *fp = fopen(tmp_path, "w");
			bool ok = false;
			if (fp) {
				if (fprintf(fp, "%ld\n", self_pid) > 0 &&
				    fclose(fp) == 0 &&
				    rename(tmp_path, pid_path) == 0)
					ok = true;
				else
					(void)unlink(tmp_path);
			}
			if (!ok) {
				(void)unlink(pid_path);
				(void)rmdir(lock_dir);
				return false;
			}
			if (owned_out)
				*owned_out = true;
			return true;
		}
		if (errno != EEXIST)
			return false;

		holder = read_lock_holder_pid(pid_path);
		if (holder == self_pid)
			return true;

		bool stale = true;
		if (holder > 1 &&
		    (kill((pid_t)holder, 0) == 0 || errno == EPERM)) {
			stale = false;
		} else if (holder <= 0) {
			struct stat dsb;
			time_t now = time(NULL);
			/* Grace window while peer publishes pid.tmp -> pid */
			if (lstat(lock_dir, &dsb) == 0 &&
			    now != (time_t)-1 && now >= dsb.st_mtime &&
			    (now - dsb.st_mtime) <= 2)
				stale = false;
		}
		if (stale) {
			(void)unlink(pid_path);
			(void)rmdir(lock_dir);
			continue;
		}
		if (g_mock_i2c_write || zc_root_prefix()[0])
			return false;
		calib_usleep(200000U);
	}
	return false;
}

void zte_pon_calib_lock_release(const char *lock_dir, bool owned)
{
	char pid_path[416];
	long holder;

	if (!owned || !lock_dir || !*lock_dir)
		return;
	snprintf(pid_path, sizeof(pid_path), "%s/pid", lock_dir);
	holder = read_lock_holder_pid(pid_path);
	if (holder > 0 && holder != (long)getpid())
		return;
	(void)unlink(pid_path);
	(void)rmdir(lock_dir);
}

static uint8_t detect_requested_pon_mode(void)
{
	struct zc_uci_doc doc;
	uint8_t pon_mode = zte_default_pon_mode();

	if (zc_uci_load("/etc/config/pon", &doc) == 0) {
		const struct zc_uci_sec *sec = zc_uci_find_named(&doc, "pon", "main");
		const char *mode = zc_uci_get(sec, "mode", NULL);
		if (mode && mode[0])
			pon_mode = zte_mode_from_str(mode);
		zc_uci_free(&doc);
		return pon_mode;
	}
#ifdef __linux__
	if (!zc_root_prefix()[0]) {
		struct zte_pon_info info;
		int fd = open(ZTE_PON_DEV_PATH, O_RDONLY | O_CLOEXEC);

		if (fd >= 0) {
			memset(&info, 0, sizeof(info));
			if (ioctl(fd, ZTE_PON_IOC_GET_INFO, &info) == 0 &&
			    info.initialized) {
				close(fd);
				return info.pon_mode;
			}
			close(fd);
		}
	}
#endif
	return pon_mode;
}

/*
 * Dual-BoB inactive transceiver TX squelch per OEM S99modules +
 * bspdriver.ko:_hw_power_optx_set @ 0x56f0:
 * Only assert SFF-8472 A2h 0x51:0x6e BIT(6) (Soft_TX_DIS) and park 0x7f=0x00.
 * NEVER write optpower deep-sleep 0x0c into GN25L95 0x02:0xbf or GN28L95
 * 0x02:0xb6: powering down CML output drivers collapses common-mode bias on
 * the shared AC1T -> ZX279133 PON_SERDES RX differential pair (alos_data=1).
 */
static void squelch_sibling_bob_tx(int bus)
{
	uint8_t cur6e = 0;
	int fd;

	if (bus < 0)
		return;
	fd = bosa_i2c_open(bus);
	if (fd < 0)
		return;
	if (bosa_read(fd, bus, 0x51U, 0x6eU, &cur6e, 1U) == 0 &&
	    !(cur6e & 0x40U))
		(void)bosa_write_delay(fd, bus, 0x51U, 0x6eU,
				       (uint8_t)(cur6e | 0x40U), 3000U, NULL);
	(void)bosa_select_page(fd, bus, 0x00U, 5000U);
	bosa_i2c_close(fd);
}

enum calib_target_kind {
	CALIB_TARGET_NONE = 0,
	CALIB_TARGET_UX3361_INI,
	CALIB_TARGET_UX3360_INI,
	CALIB_TARGET_GN28L97_ASCII,
	CALIB_TARGET_GN28L96_ASCII,
	CALIB_TARGET_GN28L95_ASCII,
	CALIB_TARGET_ZX279511_INI,
	CALIB_TARGET_BIN,
};

struct calib_target {
	enum calib_target_kind kind;
	int mnt_idx;
	bool used_fallback;
	char src_path[512];
};

static const char *chip_name_from_sel(int chip_sel)
{
	switch (chip_sel) {
	case 0: return "UX3360";
	case 1: return "GN28L95";
	case 2: return "UX3361";
	case 3: return "GN28L97";
	case 4: return "GN28L96";
	default: return "unknown";
	}
}

/*
 * Live BOSA I2C 0x51 chip & MCU/EEPROM strap detection per OEM bspdriver.ko
 * (`bsp_optical_XGPON_chip_select @ 0x11730`, `bsp_mcu_eeprom_mode_select @ 0x11c08`).
 */
static bool probe_live_bosa_i2c(int bus, int *chip_sel_out, int *mcu_mode_out)
{
	uint8_t id[7] = { 0 };
	uint8_t v = 0;
	int sel = -1, mcu = -1;

	if (chip_sel_out)
		*chip_sel_out = -1;
	if (mcu_mode_out)
		*mcu_mode_out = -1;
	if (zc_root_prefix()[0] && !g_mock_i2c_read && !g_mock_i2c_write)
		return false;

	int fd = bosa_i2c_open(bus);
	if (fd < 0)
		return false;

	/*
	 * Unlock GN28L95/96/97 password (0x7b..0x7e = 0xff) and use a full
	 * 5000 us page-settle delay before probing Page 0xff, so GN28L97
	 * never rejects the page switch or lands in an indeterminate page.
	 */
	(void)bosa_unlock_ff(fd, bus);
	calib_usleep(5000U);

	if (bosa_select_page(fd, bus, 0xffU, 5000U) == 0 &&
	    bosa_read(fd, bus, 0x51U, 0x80U, id, 7U) == 0) {
		if (id[0] == 0xa0U) {
			sel = 1; /* GN28L95 */
			if (bosa_select_page(fd, bus, 0x02U, 5000U) == 0 &&
			    bosa_read(fd, bus, 0x51U, 0xc7U, &v, 1U) == 0)
				mcu = ((v & 0x01U) == 0U) ? 1 : 0;
		} else if (id[0] == 0xa1U) {
			/*
			 * OEM bspdriver.ko (bsp_optical_XGPON_chip_select):
			 * GN28L95 silicon rev 0xa1 returns 0xff:0x80..0x81 =
			 * 0xa1 0xff and mirrors Page 0x02 (0x80..0x87 = 0xff)
			 * when selecting Page 0x81; true GN28L96 implements
			 * distinct Page 0x81 control registers.
			 */
			uint8_t p81[8] = { 0 };
			bool is_l95_a1 = false;

			if (id[1] == 0xffU &&
			    bosa_select_page(fd, bus, 0x81U, 5000U) == 0 &&
			    bosa_read(fd, bus, 0x51U, 0x80U, p81, sizeof(p81)) == 0) {
				is_l95_a1 = true;
				for (size_t i = 0; i < sizeof(p81); i++) {
					if (p81[i] != 0xffU) {
						is_l95_a1 = false;
						break;
					}
				}
			}
			if (is_l95_a1) {
				sel = 1; /* GN28L95 (rev 0xa1) */
				if (bosa_select_page(fd, bus, 0x02U, 5000U) == 0 &&
				    bosa_read(fd, bus, 0x51U, 0xc7U, &v, 1U) == 0)
					mcu = ((v & 0x01U) == 0U) ? 1 : 0;
			} else {
				sel = 4; /* GN28L96 */
				if (bosa_select_page(fd, bus, 0x81U, 5000U) == 0 &&
				    bosa_read(fd, bus, 0x51U, 0x89U, &v, 1U) == 0)
					mcu = (v & 0x01U) ? 1 : 0;
			}
		} else if (memcmp(id, "GN28L97", 7U) == 0) {
			sel = 3; /* GN28L97 */
			if (bosa_select_page(fd, bus, 0x81U, 5000U) == 0 &&
			    bosa_read(fd, bus, 0x51U, 0x89U, &v, 1U) == 0)
				mcu = (v & 0x01U) ? 1 : 0;
		}
	}

	if (sel < 0) {
		memset(id, 0, sizeof(id));
		if (bosa_select_page(fd, bus, 0x86U, 5000U) == 0 &&
		    bosa_read(fd, bus, 0x51U, 0x80U, id, 6U) == 0 &&
		    memcmp(id, "UX3360", 6U) == 0) {
			sel = 0; /* UX3360 */
			if (bosa_select_page(fd, bus, 0x80U, 5000U) == 0 &&
			    bosa_read(fd, bus, 0x51U, 0xfdU, &v, 1U) == 0)
				mcu = ((v & 0xf0U) == 0xf0U) ? 1 : 0;
		}
	}

	if (sel < 0) {
		memset(id, 0, sizeof(id));
		if (bosa_select_page(fd, bus, 0x87U, 5000U) == 0 &&
		    bosa_read(fd, bus, 0x51U, 0x80U, id, 7U) == 0 &&
		    (memcmp(id, "UX33631", 7U) == 0 ||
		     memcmp(id, "UX3361", 6U) == 0)) {
			sel = 2; /* UX3361 */
			if (bosa_select_page(fd, bus, 0x80U, 5000U) == 0 &&
			    bosa_read(fd, bus, 0x51U, 0xfeU, &v, 1U) == 0)
				mcu = ((v & 0xf0U) == 0xf0U) ? 1 : 0;
		}
	}

	(void)bosa_select_page(fd, bus,
			       (sel == 0 || sel == 2) ? 0x80U :
			       (sel == 1) ? 0x02U : 0x00U, 5000U);
	bosa_i2c_close(fd);
	if (sel >= 0) {
		if (chip_sel_out)
			*chip_sel_out = sel;
		if (mcu_mode_out)
			*mcu_mode_out = mcu;
		return true;
	}
	return false;
}

static bool find_ux_ini_in_mounts(const struct calib_mount *mounts, size_t nmnts,
				  bool is_ux3361, struct calib_target *out)
{
	static const char * const ux61_cands[] = {
		"GN28L95_datas/UX3361.ini",
		"GN28L95_datas_backup/UX3361.ini",
		"UX3361.ini",
		"UX3361/UX3361.ini",
	};
	static const char * const ux60_cands[] = {
		"GN28L95_datas/UX3360.ini",
		"GN28L95_datas_backup/UX3360.ini",
		"UX3360.ini",
		"UX3360/UX3360.ini",
	};
	const char * const *cands = is_ux3361 ? ux61_cands : ux60_cands;
	size_t ncands = is_ux3361 ?
			(sizeof(ux61_cands) / sizeof(ux61_cands[0])) :
			(sizeof(ux60_cands) / sizeof(ux60_cands[0]));

	for (size_t m = 0; m < nmnts; m++) {
		for (size_t i = 0; i < ncands; i++) {
			if (file_exists_nonempty(mounts[m].dir, cands[i],
						 out->src_path, sizeof(out->src_path), NULL)) {
				out->kind = is_ux3361 ? CALIB_TARGET_UX3361_INI :
							CALIB_TARGET_UX3360_INI;
				out->mnt_idx = (int)m;
				return true;
			}
		}
	}
	return false;
}

/* CMDC DCMG150 auxiliary GPON BOSA (ZX279511 / GN25L95 class) calibration
 * image.  Stock ZXIC firmware keeps it under GN25L95_datas/ as a compact
 * single-index ASCII ini; also accept the parameter-tags backup layout. */
static bool find_zx279511_ini_in_mounts(const struct calib_mount *mounts,
					size_t nmnts, struct calib_target *out)
{
	static const char * const cands[] = {
		"GN25L95_datas/ZX279511.ini",
		"GN25L95_datas_backup/ZX279511.ini",
		"ZX279511.ini",
		"bob_datas/GN25L95_datas/ZX279511.ini",
	};

	for (size_t m = 0; m < nmnts; m++) {
		for (size_t i = 0; i < sizeof(cands) / sizeof(cands[0]); i++) {
			if (file_exists_nonempty(mounts[m].dir, cands[i],
						 out->src_path, sizeof(out->src_path), NULL)) {
				out->kind = CALIB_TARGET_ZX279511_INI;
				out->mnt_idx = (int)m;
				return true;
			}
		}
	}
	return false;
}

/* chip_sel: 1 = GN28L95, 3 = GN28L97, 4 = GN28L96 */
static bool find_gn_ascii_in_mounts(const struct calib_mount *mounts, size_t nmnts,
				    int chip_sel, struct calib_target *out)
{
	static const char * const gn97_dirs[] = {
		"GN28L97_datas", "GN28L97_datas_backup", "GN28L97", ".",
	};
	static const char * const gn96_dirs[] = {
		"GN28L96_datas", "GN28L96_datas_backup", "GN28L96",
	};
	static const char * const gn95_dirs[] = {
		"GN28L95_datas", "GN28L95_datas_backup", "GN28L95", ".",
	};
	const char * const *dirs = (chip_sel == 3) ? gn97_dirs :
				   (chip_sel == 4) ? gn96_dirs : gn95_dirs;
	size_t ndirs = (chip_sel == 3) ? (sizeof(gn97_dirs) / sizeof(gn97_dirs[0])) :
		       (chip_sel == 4) ? (sizeof(gn96_dirs) / sizeof(gn96_dirs[0])) :
					 (sizeof(gn95_dirs) / sizeof(gn95_dirs[0]));
	bool is_80_tbl = (chip_sel == 3 || chip_sel == 4);
	const char *req2_a = is_80_tbl ? "A2_Table_80.txt" : "A2_Table_2.txt";
	const char *req2_b = is_80_tbl ? "Table_80.txt"    : "Table_02.txt";

	for (size_t m = 0; m < nmnts; m++) {
		for (size_t i = 0; i < ndirs; i++) {
			char cand_dir[512];
			if (!dir_exists(mounts[m].dir, dirs[i], cand_dir, sizeof(cand_dir)))
				continue;
			if (!file_exists_nonempty(cand_dir, "A2_Lower.txt", NULL, 0, NULL))
				continue;
			if (!file_exists_nonempty(cand_dir, req2_a, NULL, 0, NULL) &&
			    !file_exists_nonempty(cand_dir, req2_b, NULL, 0, NULL))
				continue;
			out->kind = (chip_sel == 3) ? CALIB_TARGET_GN28L97_ASCII :
				    (chip_sel == 4) ? CALIB_TARGET_GN28L96_ASCII :
						      CALIB_TARGET_GN28L95_ASCII;
			out->mnt_idx = (int)m;
			snprintf(out->src_path, sizeof(out->src_path), "%s", cand_dir);
			return true;
		}
	}
	return false;
}

static bool find_bin_in_mounts(const struct calib_mount *mounts, size_t nmnts,
			       bool want_epon, enum bin_chip_filter filt,
			       struct calib_target *out)
{
	/* Pass 1: exact mode-matched *.bin across all mounts */
	for (size_t m = 0; m < nmnts; m++) {
		if (find_bin_calib_file(mounts[m].dir, want_epon, true, filt,
					out->src_path, sizeof(out->src_path))) {
			out->kind = CALIB_TARGET_BIN;
			out->mnt_idx = (int)m;
			out->used_fallback = false;
			return true;
		}
	}
	/* Pass 2: cross-mode or generic *.bin fallback */
	for (size_t m = 0; m < nmnts; m++) {
		if (find_bin_calib_file(mounts[m].dir, want_epon, false, filt,
					out->src_path, sizeof(out->src_path))) {
			out->kind = CALIB_TARGET_BIN;
			out->mnt_idx = (int)m;
			out->used_fallback = true;
			return true;
		}
	}
	if (filt == BIN_CHIP_ONLY_GN25L95 && nmnts > 0 && !zc_root_prefix()[0]) {
		static const char * const etc_fallbacks[] = {
			"bob_GN25L95_gpon.bin",
			"BOB_GN25L95_GPON_ZX279133_104.bin",
		};
		for (size_t i = 0; i < sizeof(etc_fallbacks) / sizeof(etc_fallbacks[0]); i++) {
			size_t fsz = 0;
			if (file_exists_nonempty("/etc", etc_fallbacks[i],
						 out->src_path, sizeof(out->src_path), &fsz) &&
			    (fsz == 1028U || fsz == 1024U) &&
			    bin_file_matches_chip_filter(out->src_path, filt)) {
				out->kind = CALIB_TARGET_BIN;
				out->mnt_idx = 0;
				out->used_fallback = true;
				return true;
			}
		}
	}
	return false;
}

static const char *format_calib_source_display(const char *src_path,
					       const char *mnt_dir)
{
	if (!src_path || !*src_path)
		return "none";
	if (mnt_dir && strncmp(mnt_dir, "/tmp/.zte-pon-calib-mnt-", 24) == 0) {
		size_t mlen = strlen(mnt_dir);

		if (strncmp(src_path, mnt_dir, mlen) == 0) {
			if (src_path[mlen] == '/' && src_path[mlen + 1] != '\0')
				return src_path + mlen + 1;
			if (src_path[mlen] == '\0')
				return "mtd-root";
		}
	}
	return src_path;
}

static void write_calib_state_file(const char *status, const char *chip,
				   const char *fmt, const char *part_idx,
				   const char *part_name, const char *src_path,
				   const char *req_mode, bool mode_fallback,
				   int bus, uint32_t wrote,
				   const uint8_t apd_head[4],
				   const uint8_t a2_60[10],
				   bool echo_stdout)
{
	char rel[384], tmp[400];
	const char *st_path = zc_rel_path(ZTE_PON_CALIB_STATE, rel, sizeof(rel));
	char body[1024];

	snprintf(body, sizeof(body),
		 "calib_status=%s\ncalib_chip=%s\ncalib_format=%s\n"
		 "calib_part=%s\ncalib_part_name=%s\ncalib_source=%s\n"
		 "calib_requested_mode=%s\ncalib_mode_fallback=%u\n"
		 "calib_bus=%d\ncalib_bytes=%u\n"
		 "apd_lut_head=0x%02x 0x%02x 0x%02x 0x%02x\n"
		 "calib_a2_60=0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x\n",
		 status, chip, fmt,
		 part_idx && *part_idx ? part_idx : "none",
		 part_name && *part_name ? part_name : "none",
		 src_path && *src_path ? src_path : "none",
		 req_mode && *req_mode ? req_mode : "gpon",
		 mode_fallback ? 1U : 0U,
		 bus, (unsigned int)wrote,
		 apd_head[0], apd_head[1], apd_head[2], apd_head[3],
		 a2_60[0], a2_60[1], a2_60[2], a2_60[3], a2_60[4],
		 a2_60[5], a2_60[6], a2_60[7], a2_60[8], a2_60[9]);

	snprintf(tmp, sizeof(tmp), "%s.tmp", st_path);
	FILE *fp = fopen(tmp, "w");
	if (fp) {
		fputs(body, fp);
		fclose(fp);
		(void)rename(tmp, st_path);
	}
	if (echo_stdout)
		fputs(body, stdout);
}

static void mount_all_calib_sources(struct calib_mount mounts[MAX_CALIB_MOUNTS],
				    size_t *nmnts_out)
{
	size_t nmnts = 0;
	const char *mock_dir = getenv("ZTE_CALIB_MOCK_DIR");
	const char *mock_param = getenv("ZTE_CALIB_MOCK_PARAM_DIR");

	memset(mounts, 0, sizeof(struct calib_mount) * MAX_CALIB_MOUNTS);
	if (mock_dir && *mock_dir) {
		snprintf(mounts[nmnts].dir, sizeof(mounts[nmnts].dir), "%s", mock_dir);
		snprintf(mounts[nmnts].part_idx, sizeof(mounts[nmnts].part_idx), "mock0");
		snprintf(mounts[nmnts].part_name, sizeof(mounts[nmnts].part_name), "GN25L95_datas");
		nmnts++;
	}
	if (mock_param && *mock_param && nmnts < MAX_CALIB_MOUNTS) {
		snprintf(mounts[nmnts].dir, sizeof(mounts[nmnts].dir), "%s", mock_param);
		snprintf(mounts[nmnts].part_idx, sizeof(mounts[nmnts].part_idx), "mock1");
		snprintf(mounts[nmnts].part_name, sizeof(mounts[nmnts].part_name), "parameter tags");
		nmnts++;
	}
	if (nmnts > 0) {
		*nmnts_out = nmnts;
		return;
	}

#ifdef __linux__
	static const char * const groups[5][3] = {
		{ "GN25L95_datas",  "GN25L95-datas",  NULL },
		{ "parameter tags", "parameter_tags", "tagparam" },
		{ "wlan",           NULL,             NULL },
		{ "wlan_ext",       NULL,             NULL },
		{ "usercfg",        NULL,             NULL },
	};
	for (size_t g = 0; g < 5 && nmnts < MAX_CALIB_MOUNTS; g++) {
		char mtd_dev[64], pidx[32];
		const char *matched_name = NULL;

		for (size_t a = 0; a < 3 && groups[g][a]; a++) {
			if (zte_find_mtd_dev(groups[g][a], mtd_dev, sizeof(mtd_dev),
					     pidx, sizeof(pidx)) == 0) {
				matched_name = groups[g][a];
				break;
			}
		}
		if (!matched_name)
			continue;
		if (!zte_mtd_has_jffs2(mtd_dev)) {
			fprintf(stderr,
				"zte-pon-calibrate: skipping %s (\"%s\"): no valid JFFS2 filesystem found\n",
				mtd_dev, matched_name);
			continue;
		}
		if (!zte_mtd_jffs2_is_clean(matched_name)) {
			/* Dirty JFFS2 (e.g. OEM usercfg with non-JFFS2 tail): a kernel
			 * mount floods dmesg with "Magic bitmask not found"; stage the
			 * calibration files from userspace instead. */
			char stage_dir[128];

			snprintf(stage_dir, sizeof(stage_dir),
				 "/tmp/.zte-pon-calib-mnt-%zu", nmnts);
			if (zte_stage_jffs2_calib(matched_name, stage_dir) > 0) {
				snprintf(mounts[nmnts].dir, sizeof(mounts[nmnts].dir),
					 "%s", stage_dir);
				snprintf(mounts[nmnts].part_idx, sizeof(mounts[nmnts].part_idx),
					 "%s", pidx);
				snprintf(mounts[nmnts].part_name, sizeof(mounts[nmnts].part_name),
					 "%s", matched_name);
				mounts[nmnts].staged_tmp = true;
				nmnts++;
			} else {
				fprintf(stderr,
					"zte-pon-calibrate: skipping %s (\"%s\"): dirty JFFS2, no staged calibration files\n",
					mtd_dev, matched_name);
			}
			continue;
		}
		char mnt_dir[128], mtd_source[64], blk_dev[64];
		const char *idx_num = strncmp(pidx, "mtd", 3) == 0 ? (pidx + 3) : pidx;
		snprintf(mnt_dir, sizeof(mnt_dir), "/tmp/.zte-pon-calib-mnt-%zu", nmnts);
		snprintf(mtd_source, sizeof(mtd_source), "mtd:%s", matched_name);
		snprintf(blk_dev, sizeof(blk_dev), "/dev/mtdblock%s", idx_num);
		(void)mkdir(mnt_dir, 0700);
		if (mount(mtd_source, mnt_dir, "jffs2", MS_RDONLY, NULL) == 0 ||
		    (errno != EIO &&
		     mount(blk_dev, mnt_dir, "jffs2", MS_RDONLY, NULL) == 0)) {
			snprintf(mounts[nmnts].dir, sizeof(mounts[nmnts].dir), "%s", mnt_dir);
			snprintf(mounts[nmnts].part_idx, sizeof(mounts[nmnts].part_idx), "%s", pidx);
			snprintf(mounts[nmnts].part_name, sizeof(mounts[nmnts].part_name), "%s", matched_name);
			mounts[nmnts].mounted = true;
			nmnts++;
		} else {
			(void)rmdir(mnt_dir);
		}
	}
	if (nmnts < MAX_CALIB_MOUNTS) {
		char concat_dir[128];

		snprintf(concat_dir, sizeof(concat_dir),
			 "/tmp/.zte-pon-calib-mnt-concat-%d", (int)getpid());
		if (zte_stage_concat_jffs2_calib("parameter tags", "wlan",
						 concat_dir) > 0) {
			snprintf(mounts[nmnts].dir, sizeof(mounts[nmnts].dir),
				 "%s", concat_dir);
			snprintf(mounts[nmnts].part_idx, sizeof(mounts[nmnts].part_idx),
				 "concat");
			snprintf(mounts[nmnts].part_name, sizeof(mounts[nmnts].part_name),
				 "parameter tags+wlan");
			mounts[nmnts].staged_tmp = true;
			nmnts++;
		}
	}
	if (nmnts < MAX_CALIB_MOUNTS && !zc_root_prefix()[0]) {
		struct stat st;

		if (stat("/tagparam", &st) == 0 && S_ISDIR(st.st_mode)) {
			snprintf(mounts[nmnts].dir, sizeof(mounts[nmnts].dir), "/tagparam");
			snprintf(mounts[nmnts].part_idx, sizeof(mounts[nmnts].part_idx), "local");
			snprintf(mounts[nmnts].part_name, sizeof(mounts[nmnts].part_name), "tagparam");
			mounts[nmnts].mounted = false;
			nmnts++;
		}
	}
#endif
	*nmnts_out = nmnts;
}

int zte_pon_calibrate_main(int argc, char **argv)
{
	bool force = false;
	bool bin_mode = false;
	const char *bin_blob = NULL;
	const char *step_arg = "all";
	int bus_arg = -1;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--force") || !strcmp(argv[i], "-f"))
			force = true;
		else if (!strcmp(argv[i], "--bin"))
			bin_mode = true;
		else if (!strcmp(argv[i], "--step") && i + 1 < argc)
			step_arg = argv[++i];
		else if (!strcmp(argv[i], "--bus") && i + 1 < argc)
			bus_arg = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
			printf("Usage: zte-pon-calibrate [--force] [--bin <blob>] [--bus N] [--step all|1..8] [bus]\n");
			return 0;
		} else if (bin_mode && !bin_blob && argv[i][0] != '-') {
			bin_blob = argv[i];
		} else if (isdigit((unsigned char)argv[i][0]) && bus_arg < 0) {
			bus_arg = atoi(argv[i]);
		}
	}

	/* Acquire directory lock compatible with zte_is_calib_lock_active() */
	char lock_dir[384] = "";
	bool lock_owned = false;
	if (!zte_pon_calib_lock_acquire(lock_dir, sizeof(lock_dir), &lock_owned)) {
		fprintf(stderr, "zte-pon-calibrate: calibration lock %s is busy\n",
			lock_dir[0] ? lock_dir : ZTE_PON_CALIB_LOCK);
		return 1;
	}

	if (bin_mode) {
		struct zte_pon_bin_calib_res bres;
		int brc;

		memset(&bres, 0, sizeof(bres));
		brc = zte_ponctl_calibrate_bin_run(bin_blob, bus_arg, force, &bres);
		if (bin_blob && *bin_blob) {
			const char *base = strrchr(bin_blob, '/');
			uint8_t rm_pm = detect_requested_pon_mode();
			const char *rm = zte_mode_is_epon(rm_pm) ? "epon" :
					 (rm_pm == ZTE_PON_MODE_GPON ? "gpon" : "xgpon");
			int state_bus = bus_arg >= 0 ? bus_arg :
					((!zc_root_prefix()[0] && !g_mock_i2c_write) ?
					 zte_find_pon_i2c_bus() : 0);

			if (state_bus < 0)
				state_bus = 0;
			base = base ? base + 1 : bin_blob;
			write_calib_state_file(brc ? "failed" :
					       (bres.already_calibrated ? "already_calibrated" : "applied"),
					       bres.chip[0] ? bres.chip : "unknown", "bin",
					       "manual", "bin", base, rm, false,
					       state_bus,
					       brc ? 0U : bres.wrote,
					       bres.apd_head, bres.a2_60, false);
		}
		zte_pon_calib_lock_release(lock_dir, lock_owned);
		return brc;
	}

	ensure_pon_netdev_up();

	uint8_t pon_mode = detect_requested_pon_mode();
	bool want_epon = zte_mode_is_epon(pon_mode);
	int gpon_bus = (!zc_root_prefix()[0] && !g_mock_i2c_write) ?
		       zte_find_gpon_i2c_bus() : -1;
	int pri_bus = (!zc_root_prefix()[0] && !g_mock_i2c_write) ?
		      zte_find_pon_i2c_bus() : 0;
	bool dual_bob_auto = (bus_arg < 0 && gpon_bus >= 0);
	bool want_aux_gpon = (dual_bob_auto && zte_mode_uses_aux_bob((int)pon_mode));
	enum bin_chip_filter bin_filt = !dual_bob_auto ? BIN_CHIP_ANY :
		(want_aux_gpon ? BIN_CHIP_ONLY_GN25L95 : BIN_CHIP_EXCLUDE_GN25L95);

	if (pri_bus < 0)
		pri_bus = 0;

	int bus = (bus_arg >= 0) ? bus_arg :
		  (want_aux_gpon ? gpon_bus : pri_bus);
	if (bus < 0)
		bus = 0;

	struct calib_mount mounts[MAX_CALIB_MOUNTS];
	size_t nmnts = 0;
	mount_all_calib_sources(mounts, &nmnts);

	int exit_rc = 0;
	uint8_t apd_head[4] = { 0 }, a2_60[10] = { 0 };
	uint32_t wrote = 0;
	const char *req_mode = (gpon_bus >= 0) ?
		(want_epon ? "epon" : (pon_mode == ZTE_PON_MODE_GPON ? "gpon" : "xgpon")) :
		(want_epon ? "epon" : "gpon");

	if (nmnts == 0) {
		int live_chip_sel = -1, live_mcu_mode = -1;

		(void)probe_live_bosa_i2c(bus, &live_chip_sel, &live_mcu_mode);
		if (live_chip_sel >= 0 && live_mcu_mode == 0) {
			int efd = bosa_i2c_open(bus);

			if (efd >= 0) {
				(void)bosa_read(efd, bus, 0x51U, 0x60U, a2_60, 10U);
				bosa_i2c_close(efd);
			}
			write_calib_state_file("already_calibrated",
					       chip_name_from_sel(live_chip_sel),
					       "eeprom", "none", "none",
					       "i2c-eeprom", req_mode, false,
					       bus, 0, apd_head, a2_60, true);
			goto out_cleanup;
		}
		fprintf(stderr, "zte-pon-calibrate: no valid JFFS2 calibration MTD partition available\n");
		write_calib_state_file("missing",
				       chip_name_from_sel(live_chip_sel),
				       "none", "missing", "missing", "none",
				       req_mode, false,
				       bus, 0, apd_head, a2_60, false);
		exit_rc = 1;
		goto out_cleanup;
	}

	/*
	 * OEM S99modules dual-BoB parity (e.g. G7615AV5 AC1T GN28L95 + GN25L95):
	 * OEM init unconditionally loads both GN25L95.ko (bus 1) and GN28L95.ko
	 * (bus 0) into volatile RAM on every boot regardless of ponmode so the
	 * shared AC1T APD_LUT Vapd boost converter and sibling CML RX squelch
	 * are never left in raw power-on state on cold boot.
	 */
	if (dual_bob_auto && !g_mock_i2c_write) {
		struct calib_target sib_tgt;
		struct zte_pon_bin_calib_res sib_bres;

		memset(&sib_tgt, 0, sizeof(sib_tgt));
		sib_tgt.mnt_idx = -1;
		if (want_aux_gpon && pri_bus != gpon_bus) {
			if (find_bin_in_mounts(mounts, nmnts, false,
					       BIN_CHIP_EXCLUDE_GN25L95,
					       &sib_tgt) &&
			    sib_tgt.kind == CALIB_TARGET_BIN)
				(void)zte_ponctl_calibrate_bin_run(
					sib_tgt.src_path, pri_bus, force,
					&sib_bres);
		} else if (!want_aux_gpon && gpon_bus != bus) {
			if (find_bin_in_mounts(mounts, nmnts, false,
					       BIN_CHIP_ONLY_GN25L95,
					       &sib_tgt) &&
			    sib_tgt.kind == CALIB_TARGET_BIN)
				(void)zte_ponctl_calibrate_bin_run(
					sib_tgt.src_path, gpon_bus, force,
					&sib_bres);
			squelch_sibling_bob_tx(gpon_bus);
		}
	}

	/* 1. Scan OEM BOB_CHIP_SELECT and *_MCU_MODE across mounted partitions */
	struct calib_cfg_map cfg = { -1, -1, -1, -1, -1, -1, -1, "" };
	if (!want_aux_gpon)
		scan_oem_bob_config(mounts, nmnts, &cfg);

	/* 2. EEPROM self-load mode (`*_MCU_MODE == 0` -> skip host LUT writes) */
	const char *eeprom_chip = NULL;
	if (!want_aux_gpon) {
		if (cfg.chip_sel == 4 && cfg.gn96_mcu == 0)
			eeprom_chip = "GN28L96";
		else if (cfg.chip_sel == 3 && cfg.gn97_mcu == 0)
			eeprom_chip = "GN28L97";
		else if (cfg.chip_sel == 2 && cfg.ux61_mcu == 0)
			eeprom_chip = "UX3361";
		else if (cfg.chip_sel == 0 && cfg.ux60_mcu == 0)
			eeprom_chip = "UX3360";
		else if (cfg.chip_sel == 1 && cfg.gn95_mcu == 0)
			eeprom_chip = "GN28L95";
	}

	if (eeprom_chip) {
		int efd = bosa_i2c_open(bus);
		if (efd >= 0) {
			(void)bosa_read(efd, bus, 0x51U, 0x60U, a2_60, 10U);
			bosa_i2c_close(efd);
		}
		int cm = cfg.cfg_mnt_idx >= 0 ? cfg.cfg_mnt_idx : 0;
		write_calib_state_file("already_calibrated", eeprom_chip, "eeprom",
				       mounts[cm].part_idx, mounts[cm].part_name,
				       format_calib_source_display(
					       cfg.cfg_path[0] ? cfg.cfg_path : mounts[cm].dir,
					       mounts[cm].dir),
				       req_mode, false,
				       bus, 0, apd_head, a2_60, true);
		goto out_cleanup;
	}

	/*
	 * 3. Two-pass source routing: exact BOB_CHIP_SELECT first, then
	 *    flash-file auto-detect across mounted calibration partitions.
	 *    Never poke I2C 0x51 before checking mounted calibration files so
	 *    boards without BOB_CHIP_SELECT (e.g. SG350H GN28L97 ASCII LUTs)
	 *    reach their chip programmer with untouched BOSA page state.
	 */
	int live_chip_sel = -1, live_mcu_mode = -1;
	bool live_probed = false;
	int eff_chip_sel = cfg.chip_sel;

	struct calib_target tgt;
	memset(&tgt, 0, sizeof(tgt));
	tgt.mnt_idx = -1;

	if (want_aux_gpon) {
		/* DCMG150 GPON uplink calibration.  The GPON uplink BOSA is
		 * ONLY ZX279511 (GN25L95 class) at 0x51 on the primary bus;
		 * UX3326C at 0x60 on the auxiliary bus is the ZX279201 FTTR
		 * downstream mini-OLT laser and is calibrated by zte-fttrd
		 * from bob_ux3326.bin, NOT here.  Load ZX279511.ini (686
		 * compact ASCII entries) or fall back to the generic
		 * GN25L95-H95 bin path -- never the UX3326 ini. */
		if (!g_mock_i2c_write) {
			if (!find_zx279511_ini_in_mounts(mounts, nmnts, &tgt))
				(void)find_bin_in_mounts(mounts, nmnts, want_epon,
							 bin_filt, &tgt);
		}
	} else {
		if (eff_chip_sel == 2)
			(void)find_ux_ini_in_mounts(mounts, nmnts, true, &tgt);
		else if (eff_chip_sel == 0)
			(void)find_ux_ini_in_mounts(mounts, nmnts, false, &tgt);
		else if (eff_chip_sel == 4)
			(void)find_gn_ascii_in_mounts(mounts, nmnts, 4, &tgt);
		else if (eff_chip_sel == 3)
			(void)find_gn_ascii_in_mounts(mounts, nmnts, 3, &tgt);
		else if (eff_chip_sel == 1)
			(void)find_gn_ascii_in_mounts(mounts, nmnts, 1, &tgt);

		if (tgt.kind == CALIB_TARGET_NONE) {
			if (!find_ux_ini_in_mounts(mounts, nmnts, true, &tgt) &&
			    !find_ux_ini_in_mounts(mounts, nmnts, false, &tgt) &&
			    !find_gn_ascii_in_mounts(mounts, nmnts, 4, &tgt) &&
			    !find_gn_ascii_in_mounts(mounts, nmnts, 3, &tgt) &&
			    !find_gn_ascii_in_mounts(mounts, nmnts, 1, &tgt)) {
				if (!g_mock_i2c_write)
					(void)find_bin_in_mounts(mounts, nmnts, want_epon, bin_filt, &tgt);
			}
		}
	}

	if (tgt.kind == CALIB_TARGET_NONE) {
		/*
		 * OEM Skyworth/ZTE boards whose BOSA runs in EEPROM self-load mode
		 * (`MCU_MODE == 0` in live strap register, `/tmp/<CHIP>_MCU_MODE` only
		 * in OEM RAM) legitimately omit LUT files on flash.
		 */
		if (!live_probed) {
			live_probed = true;
			(void)probe_live_bosa_i2c(bus, &live_chip_sel, &live_mcu_mode);
		}
		if (live_chip_sel >= 0 && live_mcu_mode == 0) {
			int efd = bosa_i2c_open(bus);
			if (efd >= 0) {
				(void)bosa_read(efd, bus, 0x51U, 0x60U, a2_60, 10U);
				bosa_i2c_close(efd);
			}
			write_calib_state_file("already_calibrated",
					       chip_name_from_sel(live_chip_sel),
					       "eeprom", mounts[0].part_idx,
					       mounts[0].part_name, "i2c-eeprom",
					       req_mode, false,
					       bus, 0, apd_head, a2_60, true);
			goto out_cleanup;
		}
		fprintf(stderr,
			"zte-pon-calibrate: no matching calibration data found (BOB_CHIP_SELECT=%d, live_chip=%d)\n",
			cfg.chip_sel, live_chip_sel);
		write_calib_state_file("missing",
				       chip_name_from_sel(eff_chip_sel >= 0 ? eff_chip_sel : live_chip_sel),
				       "none", mounts[0].part_idx, mounts[0].part_name,
				       format_calib_source_display(mounts[0].dir, mounts[0].dir),
				       req_mode, false, bus, 0, apd_head, a2_60, false);
		exit_rc = 1;
		goto out_cleanup;
	}

	const struct calib_mount *src_mnt = &mounts[tgt.mnt_idx];
	const char *src_disp = format_calib_source_display(tgt.src_path, src_mnt->dir);

	/* 4. Binary 1028B / 1024B path (F7005MV3 GN28L96 / G7615 GN28L95) */
	if (tgt.kind == CALIB_TARGET_BIN) {
		struct zte_pon_bin_calib_res bres;
		memset(&bres, 0, sizeof(bres));
		exit_rc = zte_ponctl_calibrate_bin_run(tgt.src_path, bus, force, &bres);
		const char *chip = bres.chip[0] ? bres.chip :
				   (strstr(tgt.src_path, "95") ? "GN28L95" : "GN28L96");
		const char *st = (exit_rc != 0) ? "failed" :
				 (bres.already_calibrated ? "already_calibrated" : "applied");
		write_calib_state_file(st, chip, "bin",
				       src_mnt->part_idx, src_mnt->part_name,
				       src_disp, req_mode, tgt.used_fallback, bus,
				       exit_rc == 0 ? bres.wrote : 0U,
				       bres.apd_head, bres.a2_60, false);
		goto out_cleanup;
	}

	/* 5. INI / ASCII BOSA programming.
	 * The GPON uplink BOSA is ZX279511 0x51 on the primary i2c-pon bus;
	 * program it there even though the auxiliary i2c-gpon-bob bus (also
	 * referenced as zte,gpon-i2c, carrying the FTTR UX3326C) triggered
	 * the ZX279511.ini routing.  UX3326C itself is owned by zte-fttrd.
	 */
	int zx_bus = (want_aux_gpon &&
		      tgt.kind == CALIB_TARGET_ZX279511_INI) ? pri_bus : bus;
	int state_bus = zx_bus;
	int fd = bosa_i2c_open(zx_bus);
	if (fd < 0) {
		fprintf(stderr, "zte-pon-calibrate: cannot open /dev/i2c-%d: %s\n",
			zx_bus, strerror(-fd));
		write_calib_state_file("i2c_unavailable", "unknown", "none",
				       src_mnt->part_idx, src_mnt->part_name,
				       src_disp, req_mode, false,
				       zx_bus, 0, apd_head, a2_60, false);
		exit_rc = 1;
		goto out_cleanup;
	}

	const char *chip_used = "unknown";
	const char *fmt_used = "ascii";
	int prc = -ENOENT;

	if (tgt.kind == CALIB_TARGET_UX3361_INI) {
		chip_used = "UX3361";
		fmt_used = "ini";
		prc = program_ux_ini(fd, bus, tgt.src_path, true, &wrote, apd_head, a2_60);
	} else if (tgt.kind == CALIB_TARGET_UX3360_INI) {
		chip_used = "UX3360";
		fmt_used = "ini";
		prc = program_ux_ini(fd, bus, tgt.src_path, false, &wrote, apd_head, a2_60);
	} else if (tgt.kind == CALIB_TARGET_GN28L95_ASCII) {
		chip_used = "GN28L95";
		fmt_used = "ascii";
		prc = program_gn28l95_ascii(fd, bus, tgt.src_path, &wrote, apd_head, a2_60);
	} else if (tgt.kind == CALIB_TARGET_ZX279511_INI) {
		/* The GPON uplink BOSA is ZX279511 only.  UX3326C on the
		 * auxiliary bus is the FTTR downstream mini-OLT laser; its
		 * register image is programmed by zte-fttrd from
		 * bob_ux3326.bin, never by the PON calibration path. */
		chip_used = "ZX279511";
		fmt_used = "ini";
		prc = program_zx279511_ini(fd, zx_bus, tgt.src_path, &wrote,
					   apd_head, a2_60);
	} else if (tgt.kind == CALIB_TARGET_GN28L96_ASCII) {
		chip_used = "GN28L96";
		fmt_used = "ascii";
		prc = program_gn28l97_ascii(fd, bus, tgt.src_path, "GN28L96", force,
					    step_arg, &wrote, apd_head, a2_60);
	} else if (tgt.kind == CALIB_TARGET_GN28L97_ASCII) {
		chip_used = "GN28L97";
		fmt_used = "ascii";
		prc = program_gn28l97_ascii(fd, bus, tgt.src_path, "GN28L97", force,
					    step_arg, &wrote, apd_head, a2_60);
	}

	bosa_i2c_close(fd);
	if (prc == 1) {
		write_calib_state_file("already_calibrated", chip_used, fmt_used,
				       src_mnt->part_idx, src_mnt->part_name,
				       src_disp, req_mode, false,
				       state_bus, wrote, apd_head, a2_60, true);
		exit_rc = 0;
	} else if (prc == 0 && wrote > 0U) {
		write_calib_state_file("applied", chip_used, fmt_used,
				       src_mnt->part_idx, src_mnt->part_name,
				       src_disp, req_mode, false,
				       state_bus, wrote, apd_head, a2_60, true);
		exit_rc = 0;
	} else {
		fprintf(stderr, "zte-pon-calibrate: %s calibration failed (rc=%d, wrote=%u)\n",
			chip_used, prc, (unsigned int)wrote);
		write_calib_state_file("failed", chip_used, fmt_used,
				       src_mnt->part_idx, src_mnt->part_name,
				       src_disp, req_mode, false,
				       state_bus, wrote, apd_head, a2_60, false);
		exit_rc = 1;
	}

out_cleanup:
	for (size_t i = 0; i < nmnts; i++) {
		if (mounts[i].staged_tmp)
			zte_cleanup_staged_dir(mounts[i].dir);
#ifdef __linux__
		if (mounts[i].mounted) {
			(void)umount(mounts[i].dir);
			(void)rmdir(mounts[i].dir);
		}
#else
		(void)mounts[i];
#endif
	}
	zte_pon_calib_lock_release(lock_dir, lock_owned);
	return exit_rc;
}


#ifndef ZTE_CORE_MULTICALL
int main(int argc, char **argv)
{
	return zte_pon_calibrate_main(argc, argv);
}
#endif
