/* SPDX-License-Identifier: GPL-2.0-only */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <mtd/mtd-user.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#include "zte_fttrd.h"

static void msleep(unsigned int ms)
{
	struct timespec ts = {
		.tv_sec = ms / 1000,
		.tv_nsec = (long)(ms % 1000) * 1000000L,
	};
	nanosleep(&ts, NULL);
}

/*
 * Zero-libm SFF-8472 optical power conversion (0.1 uW/LSB -> dBm):
 *   dBm = 10 * log10(raw * 1e-4) = 10 * (k * log10(2) + ln(m) / ln(10)) - 40
 * where raw = 2^k * m, m in [1, 2), t = (m - 1) / (m + 1) in [0, 1/3].
 * Max error across [1..65535] is < 0.00005 dB without linking -lm.
 */
double ux3326_raw01uw_to_dbm(uint16_t raw)
{
	if (raw == 0U)
		return -40.0;

	int k = 31 - __builtin_clz((unsigned int)raw);
	double m = (double)raw / (double)(1U << k);
	double t = (m - 1.0) / (m + 1.0);
	double t2 = t * t;
	double ln_m = 2.0 * t * (1.0 + t2 * ((1.0 / 3.0) +
		      t2 * ((1.0 / 5.0) + t2 * (1.0 / 7.0))));

	return 10.0 * ((double)k * 0.3010299956639812 +
		       ln_m * 0.4342944819032518) - 40.0;
}

/* Reflected IEEE 802.3 CRC32_LE matching UX3326.ko BobConfigFileCRC32 @ 0x1dc */
static uint32_t ux3326_crc32_le(const uint8_t *buf, size_t len)
{
	uint32_t crc = 0xffffffffU;

	for (size_t i = 0; i < len; i++) {
		crc ^= buf[i];
		for (int b = 0; b < 8; b++)
			crc = (crc >> 1) ^ ((crc & 1U) ? 0xedb88320U : 0U);
	}
	return ~crc;
}

/* JFFS2 node header CRC32 (non-inverted init=0 per Linux fs/jffs2, Issue #103) */
static uint32_t jffs2_hdr_crc32(const uint8_t *buf, size_t len)
{
	uint32_t crc = 0;

	for (size_t i = 0; i < len; i++) {
		crc ^= (uint32_t)buf[i];
		for (int b = 0; b < 8; b++)
			crc = (crc & 1U) ? ((crc >> 1) ^ 0xedb88320U) : (crc >> 1);
	}
	return crc;
}

static bool jffs2_hdr_valid(const uint8_t hdr[12], uint32_t max_totlen)
{
	uint16_t magic = (uint16_t)hdr[0] | ((uint16_t)hdr[1] << 8);
	uint16_t nodetype = (uint16_t)hdr[2] | ((uint16_t)hdr[3] << 8);
	uint32_t totlen = (uint32_t)hdr[4] | ((uint32_t)hdr[5] << 8) |
			  ((uint32_t)hdr[6] << 16) | ((uint32_t)hdr[7] << 24);
	uint32_t hcrc = (uint32_t)hdr[8] | ((uint32_t)hdr[9] << 8) |
			((uint32_t)hdr[10] << 16) | ((uint32_t)hdr[11] << 24);

	if (magic != 0x1985U || (nodetype & 0x0fffU) == 0U || nodetype == 0xffffU)
		return false;
	if (totlen < 12U || totlen > max_totlen)
		return false;
	return jffs2_hdr_crc32(hdr, 8U) == hcrc;
}

static bool mtd_has_valid_jffs2(const char *mtd_dev)
{
	struct mtd_info_user mi;
	int fd = open(mtd_dev, O_RDONLY | O_CLOEXEC);

	if (fd < 0)
		return false;
	memset(&mi, 0, sizeof(mi));
	if (ioctl(fd, MEMGETINFO, &mi) != 0 || mi.size < 12U || mi.erasesize < 4096U) {
		close(fd);
		return false;
	}

	uint32_t limit = mi.size > (16U * 1024U * 1024U) ? (16U * 1024U * 1024U) : mi.size;
	uint32_t wsize = (mi.writesize >= 16U && mi.writesize <= mi.erasesize) ?
			 mi.writesize : 2048U;

	for (uint32_t eb = 0; eb + 12U <= limit; eb += mi.erasesize) {
		__kernel_loff_t bad = (__kernel_loff_t)eb;
		uint8_t hdr[12];

		if (ioctl(fd, MEMGETBADBLOCK, &bad) > 0)
			continue;
		if (pread(fd, hdr, sizeof(hdr), (off_t)eb) == (ssize_t)sizeof(hdr)) {
			if (jffs2_hdr_valid(hdr, mi.erasesize)) {
				close(fd);
				return true;
			}
			if (wsize + 12U <= mi.erasesize &&
			    pread(fd, hdr, sizeof(hdr), (off_t)(eb + wsize)) ==
			    (ssize_t)sizeof(hdr) &&
			    jffs2_hdr_valid(hdr, mi.erasesize)) {
				close(fd);
				return true;
			}
		}
	}
	close(fd);
	return false;
}

static bool find_mtd_by_name(const char *want, char *dev_out, size_t dev_sz, int *idx_out)
{
	FILE *fp = fopen("/proc/mtd", "r");
	char line[256];

	if (!fp)
		return false;
	while (fgets(line, sizeof(line), fp)) {
		char *colon = strchr(line, ':');
		char *q1 = colon ? strchr(colon, '"') : NULL;
		char *q2 = q1 ? strchr(q1 + 1, '"') : NULL;

		if (!colon || strncmp(line, "mtd", 3) != 0 || !q2)
			continue;
		*q2 = '\0';
		if (strcasecmp(q1 + 1, want) == 0) {
			char *endp = NULL;
			long idx;

			*colon = '\0';
			idx = strtol(line + 3, &endp, 10);
			if (!endp || *endp != '\0' || idx < 0 || idx > 255)
				continue;
			if (idx_out)
				*idx_out = (int)idx;
			snprintf(dev_out, dev_sz, "/dev/mtd%d", (int)idx);
			fclose(fp);
			return true;
		}
	}
	fclose(fp);
	return false;
}

static uint32_t read_be32_file(const char *path, bool *ok)
{
	uint8_t b[4];
	int fd = open(path, O_RDONLY | O_CLOEXEC);

	*ok = false;
	if (fd < 0)
		return 0;
	if (read(fd, b, 4) == 4) {
		*ok = true;
		close(fd);
		return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
		       ((uint32_t)b[2] << 8) | b[3];
	}
	close(fd);
	return 0;
}

/*
 * Resolve zte,fttr-i2c phandle dynamically across ZX279133 (ssp0 = spi@14f05000)
 * and ZX279132 (spi@10e06000) by scanning bound SPI slaves first, then explicit
 * /sys/firmware/devicetree/base and /proc/device-tree paths.
 */
static int ux3326_find_i2c_bus(void)
{
	const char *dt_paths[] = {
		"/sys/firmware/devicetree/base/soc/spi@14f05000/ethernet-switch@0/zte,fttr-i2c",
		"/proc/device-tree/soc/spi@14f05000/ethernet-switch@0/zte,fttr-i2c",
		"/sys/firmware/devicetree/base/soc/ssp@14f05000/ethernet-switch@0/zte,fttr-i2c",
		"/proc/device-tree/soc/ssp@14f05000/ethernet-switch@0/zte,fttr-i2c",
		"/sys/firmware/devicetree/base/soc/spi@10e06000/ethernet-switch@0/zte,fttr-i2c",
		"/proc/device-tree/soc/spi@10e06000/ethernet-switch@0/zte,fttr-i2c",
		"/proc/device-tree/soc/ssp@10e06000/ethernet-switch@0/zte,fttr-i2c",
		NULL
	};
	uint32_t target_ph = 0;
	bool ok = false;
	DIR *sd = opendir("/sys/bus/spi/devices");

	if (sd) {
		struct dirent *sde;
		while ((sde = readdir(sd)) != NULL) {
			char prop_path[384];
			if (sde->d_name[0] == '.')
				continue;
			snprintf(prop_path, sizeof(prop_path),
				 "/sys/bus/spi/devices/%s/of_node/zte,fttr-i2c",
				 sde->d_name);
			target_ph = read_be32_file(prop_path, &ok);
			if (ok && target_ph)
				break;
		}
		closedir(sd);
	}

	if (!ok || !target_ph) {
		for (int i = 0; dt_paths[i]; i++) {
			target_ph = read_be32_file(dt_paths[i], &ok);
			if (ok && target_ph)
				break;
		}
	}
	if (!ok || !target_ph)
		return -ENOENT;

	DIR *d = opendir("/sys/bus/i2c/devices");
	if (!d)
		return -ENOENT;

	struct dirent *de;
	int found_bus = -ENOENT;
	while ((de = readdir(d)) != NULL) {
		unsigned int bus_num = 0;
		char ph_path[384];

		if (sscanf(de->d_name, "i2c-%u", &bus_num) != 1)
			continue;
		snprintf(ph_path, sizeof(ph_path),
			 "/sys/bus/i2c/devices/%s/of_node/phandle", de->d_name);
		if (read_be32_file(ph_path, &ok) == target_ph && ok) {
			found_bus = (int)bus_num;
			break;
		}
	}
	closedir(d);
	return found_bus;
}

/*
 * Pulse ZX279201 GPIO 6 low 11ms -> high 2ms via kernel-masked /dev/peripheral
 * regmap_update_bits (fixes R16-BUG-03 on Linux 7.3.8 without CONFIG_GPIO_SYSFS).
 */
static bool ux3326_read_dt_str(const char *path, char *buf, size_t len)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t n;

	if (fd < 0)
		return false;
	n = read(fd, buf, len - 1U);
	close(fd);
	if (n <= 0)
		return false;
	buf[n] = '\0';
	return true;
}

/*
 * The BOSA behind the ZX279201 is named by the string property zte,fttr-bob
 * on the same node as zte,fttr-i2c. Boards without it carry a UX3326; an
 * unknown name keeps the laser off rather than guess.
 */
enum fttr_bob_chip ux3326_detect_chip(void)
{
	static const char * const nodes[] = {
		"/sys/firmware/devicetree/base/soc/spi@14f05000/ethernet-switch@0",
		"/sys/firmware/devicetree/base/soc/ssp@14f05000/ethernet-switch@0",
		"/sys/firmware/devicetree/base/soc/spi@10e06000/ethernet-switch@0",
		NULL
	};
	char path[384], val[32];
	bool found = false;
	DIR *sd = opendir("/sys/bus/spi/devices");

	if (sd) {
		struct dirent *sde;

		while (!found && (sde = readdir(sd)) != NULL) {
			if (sde->d_name[0] == '.')
				continue;
			snprintf(path, sizeof(path),
				 "/sys/bus/spi/devices/%s/of_node/zte,fttr-bob",
				 sde->d_name);
			found = ux3326_read_dt_str(path, val, sizeof(val));
		}
		closedir(sd);
	}
	for (int i = 0; !found && nodes[i]; i++) {
		snprintf(path, sizeof(path), "%s/zte,fttr-bob", nodes[i]);
		found = ux3326_read_dt_str(path, val, sizeof(val));
	}
	if (!found || strcmp(val, "ux3326") == 0)
		return FTTR_BOB_UX3326;
	if (strcmp(val, "ux3326s") == 0)
		return FTTR_BOB_UX3326S;
	return FTTR_BOB_UNKNOWN;
}

const char *ux3326_chip_name(uint8_t chip)
{
	switch (chip) {
	case FTTR_BOB_UX3326: return "UX3326";
	case FTTR_BOB_UX3326S: return "UX3326S";
	default: return "unknown";
	}
}

static void ux3326_hw_reset(struct fttr_ctx *ctx)
{
	if (ctx->periph_fd >= 0 &&
	    zx201_reg_write(ctx, ZX201_REG_GPIO_OUT, 0U) == 0) {
		msleep(11);
		(void)zx201_reg_write(ctx, ZX201_REG_GPIO_OUT,
				      ZX201_UX3326_RST_N_BIT);
		msleep(2);
		return;
	}
}

static int ux3326_i2c_read_reg(int fd, uint8_t reg, uint8_t *val)
{
	struct i2c_msg msgs[2] = {
		{ .addr = UX3326_I2C_ADDR, .flags = 0, .len = 1, .buf = &reg },
		{ .addr = UX3326_I2C_ADDR, .flags = I2C_M_RD, .len = 1, .buf = val },
	};
	struct i2c_rdwr_ioctl_data data = { .msgs = msgs, .nmsgs = 2 };

	return ioctl(fd, I2C_RDWR, &data) < 0 ? -errno : 0;
}

static int ux3326_i2c_write_reg(int fd, uint8_t reg, uint8_t val)
{
	uint8_t buf[2] = { reg, val };
	struct i2c_msg msg = {
		.addr = UX3326_I2C_ADDR, .flags = 0, .len = 2, .buf = buf
	};
	struct i2c_rdwr_ioctl_data data = { .msgs = &msg, .nmsgs = 1 };

	return ioctl(fd, I2C_RDWR, &data) < 0 ? -errno : 0;
}

/*
 * Copies of the calibration found in the OEM partitions are cached here, so a
 * restart does not mount them again. Private to root: a cache in /tmp could be
 * planted by any local user before zte-fttrd starts, and only CRC is checked.
 */
#ifndef UX3326_CAL_DIR
#define UX3326_CAL_DIR		"/var/run/zte-fttrd"
#endif

/* Factory calibration file of each BOSA: size includes the trailing CRC32 LE */
struct ux3326_cal_desc {
	const char *tag;
	size_t size;
	const char *cache;
	const char *cache_tmp;
	const char * const *local_cands;	/* the first one is the cache */
	const char * const *rel_names;		/* inside the OEM JFFS2 partitions */
};

static const char * const ux3326_local_cands[] = {
	UX3326_CAL_DIR "/bob_ux3326.bin",
	"/etc/zte/bob_ux3326.bin",
	"/lib/firmware/zte/bob_ux3326.bin",
	"/tagparam/bob_ux3326.bin",
	"/tagparam/BOB_UX3326.bin",
	"/tagparam/bob/bob_ux3326.bin",
	NULL
};

static const char * const ux3326_rel_names[] = {
	"bob_ux3326.bin",
	"BOB_UX3326.bin",
	"bob/bob_ux3326.bin",
	"bob/BOB_UX3326.bin",
	"BOB_UX3326_GPON_ZX279133_104.bin",
	NULL
};

/*
 * UX3326S: the stock driver reads /tagparam/bob_ux3326s.bin, then the copy in
 * /userconfig. Its last fallbacks (bobdefault_ux3326s.bin, /etc/BOB_UX3326S.bin)
 * are generic tables without a valid CRC and are never used here.
 */
static const char * const ux3326s_local_cands[] = {
	UX3326_CAL_DIR "/bob_ux3326s.bin",
	"/etc/zte/bob_ux3326s.bin",
	"/lib/firmware/zte/bob_ux3326s.bin",
	"/tagparam/bob_ux3326s.bin",
	"/userconfig/bob_ux3326s.bin",
	NULL
};

static const char * const ux3326s_rel_names[] = {
	"bob_ux3326s.bin",
	"BOB_UX3326S.bin",
	"bob/bob_ux3326s.bin",
	NULL
};

static const struct ux3326_cal_desc ux3326_cal = {
	.tag = "ux3326",
	.size = UX3326_CAL_SIZE,
	.cache = UX3326_CAL_DIR "/bob_ux3326.bin",
	.cache_tmp = UX3326_CAL_DIR "/bob_ux3326.bin.tmp",
	.local_cands = ux3326_local_cands,
	.rel_names = ux3326_rel_names,
};

static const struct ux3326_cal_desc ux3326s_cal = {
	.tag = "ux3326s",
	.size = UX3326S_CAL_SIZE,
	.cache = UX3326_CAL_DIR "/bob_ux3326s.bin",
	.cache_tmp = UX3326_CAL_DIR "/bob_ux3326s.bin.tmp",
	.local_cands = ux3326s_local_cands,
	.rel_names = ux3326s_rel_names,
};

static const struct ux3326_cal_desc *ux3326_cal_desc_of(const struct ux3326_ctx *b)
{
	return b->chip == FTTR_BOB_UX3326S ? &ux3326s_cal : &ux3326_cal;
}

const char *ux3326_cal_file_name(const struct ux3326_ctx *b)
{
	const char *name = b->cal_loaded && b->cal_name ? b->cal_name :
			   ux3326_cal_desc_of(b)->rel_names[0];
	const char *slash = strrchr(name, '/');

	if (b->chip == FTTR_BOB_UNKNOWN)
		return "";
	return slash ? slash + 1 : name;
}

/* The cache directory exists, is a real directory of ours and closed to others */
static bool ux3326_cal_dir_ok(void)
{
	struct stat st;

	if (mkdir(UX3326_CAL_DIR, 0700) != 0 && errno != EEXIST)
		return false;
	if (lstat(UX3326_CAL_DIR, &st) != 0 || !S_ISDIR(st.st_mode) ||
	    st.st_uid != geteuid())
		return false;
	if ((st.st_mode & 077) != 0 && chmod(UX3326_CAL_DIR, 0700) != 0)
		return false;
	return true;
}

static void ux3326_cache_cal_tmp(const struct ux3326_ctx *b,
				 const struct ux3326_cal_desc *d)
{
	int cfd;

	if (!ux3326_cal_dir_ok())
		return;
	(void)unlink(d->cache_tmp);
	cfd = open(d->cache_tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
		   0600);
	if (cfd < 0)
		return;
	if (write(cfd, b->cal_buf, d->size) == (ssize_t)d->size) {
		close(cfd);
		(void)rename(d->cache_tmp, d->cache);
		return;
	}
	close(cfd);
	(void)unlink(d->cache_tmp);
}

/*
 * A regular file only (O_NONBLOCK: a FIFO must not hang the daemon). The own
 * cache must also be no link, owned by us and writable by nobody else.
 */
static int ux3326_open_cal(const char *path, bool own_cache)
{
	struct stat st;
	int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC |
			    (own_cache ? O_NOFOLLOW : 0));

	if (fd < 0)
		return -1;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
	    (own_cache && (st.st_uid != geteuid() || (st.st_mode & 022) != 0))) {
		close(fd);
		return -1;
	}
	return fd;
}

static bool ux3326_try_read_blob(const char *path, struct ux3326_ctx *b, bool cache_tmp,
				 const struct ux3326_cal_desc *d)
{
	int fd = ux3326_open_cal(path, strcmp(path, d->cache) == 0);

	if (fd < 0)
		return false;
	ssize_t n = read(fd, b->cal_buf, d->size);
	close(fd);
	if (n != (ssize_t)d->size)
		return false;

	const uint8_t *c = &b->cal_buf[d->size - 4U];
	uint32_t calc = ux3326_crc32_le(b->cal_buf, d->size - 4U);
	uint32_t stored = (uint32_t)c[0] | ((uint32_t)c[1] << 8) |
			  ((uint32_t)c[2] << 16) | ((uint32_t)c[3] << 24);
	if (calc != stored)
		return false;

	b->cal_crc32 = stored;
	b->cal_loaded = true;
	if (cache_tmp)
		ux3326_cache_cal_tmp(b, d);
	return true;
}

static void ux3326_put_le_double(uint8_t *p, double v)
{
	memcpy(p, &v, sizeof(v));
}

/*
 * Some ZTE boards (CMCC FXM6000, CMDC DCMG150) do not ship a 1344-byte
 * bob_ux3326.bin blob at all: their factory UX3326 configuration lives in
 * the parameter-tags JFFS2 as GN28L95_datas_backup/UX3326.ini, which the
 * OEM S04UX3326 script hands to bobtest.  It holds the 40-byte static
 * register block as "UX3326[C]__REG__N=HEXVAL" text lines.
 *
 * Rebuild the in-memory blob from such a file so the remaining code
 * (static init programming, CRC reporting, DDM decoding) works as on
 * boards that do carry the binary blob.  DDM conversion coefficients use
 * the same generic fallbacks as ux3326_sample_ddm().
 */
static bool ux3326_try_read_ini(const char *path, struct ux3326_ctx *b,
				bool cache_tmp)
{
	FILE *fp = fopen(path, "r");
	char line[256];
	uint64_t seen = 0;
	uint32_t crc;

	if (!fp)
		return false;

	memset(b->cal_buf, 0, UX3326_CAL_SIZE);
	while (fgets(line, sizeof(line), fp)) {
		char *key = line, *p, *eq, *end;
		unsigned long reg, val;

		while (*key == ' ' || *key == '\t')
			key++;
		if (strncmp(key, "UX3326", 6) != 0)
			continue;
		p = strstr(key, "__");
		eq = p ? strchr(p, '=') : NULL;
		if (!p || !eq || p + 2 >= eq)
			continue;
		errno = 0;
		reg = strtoul(p + 2, &end, 16);
		if (errno != 0 || end == p + 2 || reg >= 0x28UL ||
		    (*end != '_' && *end != '=' && !isspace((unsigned char)*end)))
			continue;
		errno = 0;
		val = strtoul(eq + 1, &end, 16);
		if (errno != 0 || end == eq + 1 || val > 0xffUL ||
		    (*end != '\0' && !isspace((unsigned char)*end) &&
		     *end != '#' && *end != ';'))
			continue;
		b->cal_buf[reg] = (uint8_t)val;
		seen |= 1ULL << reg;
	}
	fclose(fp);

	/* Require the complete static block; reject truncated/other ini files. */
	if (seen != ((1ULL << 0x28) - 1ULL))
		return false;

	ux3326_put_le_double(&b->cal_buf[0x4d8], 1.278);       /* bias_slope */
	ux3326_put_le_double(&b->cal_buf[0x4e0], 0.0);         /* bias_off */
	ux3326_put_le_double(&b->cal_buf[0x4e8], 1.906392536); /* temp_slope */
	ux3326_put_le_double(&b->cal_buf[0x4f0], -28981.266);  /* temp_off */
	ux3326_put_le_double(&b->cal_buf[0x4f8], 0.917);       /* volt_slope */
	ux3326_put_le_double(&b->cal_buf[0x500], 168.0);       /* volt_off */
	ux3326_put_le_double(&b->cal_buf[0x508], 5.591);       /* txp_slope */
	ux3326_put_le_double(&b->cal_buf[0x510], 0.0);         /* txp_off */
	b->cal_buf[0x539] = 0; /* no bias/modulation LUT values in ini */

	crc = ux3326_crc32_le(b->cal_buf, 0x53c);
	b->cal_buf[0x53c] = (uint8_t)(crc & 0xffU);
	b->cal_buf[0x53d] = (uint8_t)((crc >> 8) & 0xffU);
	b->cal_buf[0x53e] = (uint8_t)((crc >> 16) & 0xffU);
	b->cal_buf[0x53f] = (uint8_t)((crc >> 24) & 0xffU);
	b->cal_crc32 = crc;
	b->cal_loaded = true;
	if (cache_tmp)
		ux3326_cache_cal_tmp(b, &ux3326_cal);
	fprintf(stderr,
		"zte-fttrd: ux3326 loaded static init from %s (ini, crc32=0x%08x)\n",
		path, crc);
	return true;
}

static int ux3326_load_cal_file(struct ux3326_ctx *b)
{
	static const char * const local_ini_cands[] = {
		"/tagparam/UX3326.ini",
		"/tagparam/GN28L95_datas_backup/UX3326.ini",
		"/lib/firmware/zte/UX3326.ini",
		"/etc/zte/UX3326.ini",
		NULL
	};
	static const char * const mtd_parts[] = {
		"parameter tags", "parameter_tags", "tagparam", "GN25L95_datas", "usercfg", NULL
	};
	static const char * const ini_rel_names[] = {
		"GN28L95_datas_backup/UX3326.ini",
		"GN28L95_datas/UX3326.ini",
		"bob_datas/GN28L95_datas/UX3326.ini",
		"GN25L95_datas/GN28L95_datas/UX3326.ini",
		"bob/UX3326.ini",
		"UX3326.ini",
		NULL
	};

	const struct ux3326_cal_desc *d = ux3326_cal_desc_of(b);
	const char * const *local_cands = d->local_cands;
	const char * const *rel_names = d->rel_names;
	/* UX3326.ini holds the UX3326 register block only */
	bool try_ini = b->chip == FTTR_BOB_UX3326;

	if (b->cal_loaded)
		return 0;

	for (int i = 0; local_cands[i]; i++) {
		if (ux3326_try_read_blob(local_cands[i], b, i != 0, d)) {
			b->cal_name = local_cands[i];
			snprintf(b->cal_src, sizeof(b->cal_src), "file");
			return 0;
		}
	}

	/* Probe read-only OEM JFFS2 calibration partitions safely (Issue #103 guard) */
	for (int p = 0; mtd_parts[p]; p++) {
		char mtd_dev[64], blk_dev[64], mtd_src[64], mnt_dir[96];
		struct stat sb;
		int idx = -1;
		bool found = false;

		if (!find_mtd_by_name(mtd_parts[p], mtd_dev, sizeof(mtd_dev), &idx) ||
		    idx < 0 || !mtd_has_valid_jffs2(mtd_dev))
			continue;

		snprintf(blk_dev, sizeof(blk_dev), "/dev/mtdblock%d", idx);
		if (stat(blk_dev, &sb) != 0)
			(void)mknod(blk_dev, S_IFBLK | 0600, makedev(31, (unsigned int)idx));
		snprintf(mtd_src, sizeof(mtd_src), "mtd:%s", mtd_parts[p]);
		snprintf(mnt_dir, sizeof(mnt_dir), "%s/cal-mnt-%d",
			 ux3326_cal_dir_ok() ? UX3326_CAL_DIR : "/tmp", (int)getpid());
		if (mkdir(mnt_dir, 0700) != 0)
			continue;

		if (mount(blk_dev, mnt_dir, "jffs2", MS_RDONLY, NULL) == 0 ||
		    mount(mtd_src, mnt_dir, "jffs2", MS_RDONLY, NULL) == 0) {
			for (int r = 0; rel_names[r]; r++) {
				char fp[256];
				snprintf(fp, sizeof(fp), "%s/%s", mnt_dir, rel_names[r]);
				if (ux3326_try_read_blob(fp, b, true, d)) {
					fprintf(stderr, "zte-fttrd: %s loaded cal from %s (%s) crc32=0x%08x\n",
						d->tag, blk_dev, rel_names[r], b->cal_crc32);
					b->cal_name = rel_names[r];
					snprintf(b->cal_src, sizeof(b->cal_src), "mtdblock%d", idx);
					found = true;
					break;
				}
			}
			if (!found && try_ini) {
				for (int r = 0; ini_rel_names[r]; r++) {
					char fp[256];
					snprintf(fp, sizeof(fp), "%s/%s", mnt_dir, ini_rel_names[r]);
					if (ux3326_try_read_ini(fp, b, true)) {
						b->cal_name = ini_rel_names[r];
						snprintf(b->cal_src, sizeof(b->cal_src), "mtdblock%d", idx);
						found = true;
						break;
					}
				}
			}
			(void)umount(mnt_dir);
		}
		(void)rmdir(mnt_dir);
		if (found)
			return 0;
	}

	/* Last resort: default UX3326.ini shipped in rootfs (OEM oumifei values) */
	for (int i = 0; try_ini && local_ini_cands[i]; i++) {
		if (ux3326_try_read_ini(local_ini_cands[i], b, true)) {
			b->cal_name = local_ini_cands[i];
			snprintf(b->cal_src, sizeof(b->cal_src), "ini");
			return 0;
		}
	}
	fprintf(stderr, "zte-fttrd: %s calibration file not found\n", d->tag);
	return -ENOENT;
}

static double ux3326_read_le_double(const uint8_t *p)
{
	double v = 0.0;

	memcpy(&v, p, sizeof(v));
	return v;
}

static int ux3326_read_be16(int fd, uint8_t reg_hi, uint16_t *out)
{
	uint8_t hi = 0, lo = 0;
	int rc = ux3326_i2c_read_reg(fd, reg_hi, &hi);

	if (rc != 0)
		return rc;
	rc = ux3326_i2c_read_reg(fd, (uint8_t)(reg_hi + 1U), &lo);
	if (rc != 0)
		return rc;
	*out = ((uint16_t)hi << 8) | (uint16_t)lo;
	return 0;
}

/*
 * Decode UX3326 live DDM ADC registers (0x2e..0x35, big-endian uint16) using
 * the 12 IEEE-754 LE calibration doubles at bob_ux3326.bin +0x4d8..0x537
 * (verified against OEM bobolt_test & opticaltst):
 *   0x2e..0x2f temp : (raw * temp_slope + temp_off) / 256.0     (C)
 *   0x30..0x31 vcc  : (raw * volt_slope + volt_off) / 10000.0   (V)
 *   0x32..0x33 bias : (raw * bias_slope + bias_off) / 500.0     (mA)
 *   0x34..0x35 txp  : (raw * txp_slope  + txp_off)  [0.1 uW] -> dBm
 */
static void ux3326_sample_ddm(struct ux3326_ctx *b)
{
	double bias_slope = 1.278, bias_off = 0.0;
	double temp_slope = 1.906392536, temp_off = -28981.266;
	double volt_slope = 0.917, volt_off = 168.0;
	double txp_slope = 5.591, txp_off = 0.0;
	uint16_t raw_t = 0, raw_v = 0, raw_b = 0, raw_p = 0;

	if (b->i2c_fd < 0)
		return;

	if (b->cal_loaded) {
		bias_slope = ux3326_read_le_double(&b->cal_buf[0x4d8]);
		bias_off   = ux3326_read_le_double(&b->cal_buf[0x4e0]);
		temp_slope = ux3326_read_le_double(&b->cal_buf[0x4e8]);
		temp_off   = ux3326_read_le_double(&b->cal_buf[0x4f0]);
		volt_slope = ux3326_read_le_double(&b->cal_buf[0x4f8]);
		volt_off   = ux3326_read_le_double(&b->cal_buf[0x500]);
		txp_slope  = ux3326_read_le_double(&b->cal_buf[0x508]);
		txp_off    = ux3326_read_le_double(&b->cal_buf[0x510]);
	}

	if (ux3326_read_be16(b->i2c_fd, 0x2eU, &raw_t) == 0)
		b->temp_c = ((double)raw_t * temp_slope + temp_off) / 256.0;
	if (ux3326_read_be16(b->i2c_fd, 0x30U, &raw_v) == 0) {
		double v = ((double)raw_v * volt_slope + volt_off) / 10000.0;
		b->vcc_v = v > 0.0 ? v : 0.0;
	}
	if (ux3326_read_be16(b->i2c_fd, 0x32U, &raw_b) == 0) {
		double ma = ((double)raw_b * bias_slope + bias_off) / 500.0;
		b->bias_ma = ma > 0.0 ? ma : 0.0;
	}
	if (ux3326_read_be16(b->i2c_fd, 0x34U, &raw_p) == 0) {
		double p01uw = (double)raw_p * txp_slope + txp_off;
		if (p01uw <= 0.5)
			b->tx_power_dbm = -40.0;
		else if (p01uw >= 65535.0)
			b->tx_power_dbm = ux3326_raw01uw_to_dbm(65535U);
		else
			b->tx_power_dbm = ux3326_raw01uw_to_dbm((uint16_t)(p01uw + 0.5));
	}
}

/*
 * Verify the complete 40-byte UX3326 init block (0x00..0x27, including
 * reg 0x08 laser/APC control written by UX3326.ko:init_UX3326).
 */
static bool ux3326_init_block_matches(int fd, const uint8_t cal[UX3326_CAL_SIZE])
{
	for (uint8_t r = 0x00U; r < 0x28U; r++) {
		uint8_t cur = 0;

		if (ux3326_i2c_read_reg(fd, r, &cur) != 0 || cur != cal[r])
			return false;
	}
	return true;
}

static int ux3326_program_static_init(struct ux3326_ctx *b)
{
	/* Write initial 40-byte register block (+0x000..0x027) at 1ms/byte */
	for (uint8_t r = 0; r < 0x28U; r++) {
		if (ux3326_i2c_write_reg(b->i2c_fd, r, b->cal_buf[r]) < 0)
			return -EIO;
		msleep(1);
	}
	b->last_lut_idx = -1;
	b->calibrated = true;
	return 0;
}

int ux3326_diag(void)
{
	struct ux3326_ctx b;
	char devpath[32];

	memset(&b, 0, sizeof(b));
	b.i2c_fd = -1;
	b.last_lut_idx = -1;
	b.tx_power_dbm = -40.0;
	b.i2c_bus = ux3326_find_i2c_bus();
	b.chip = (uint8_t)ux3326_detect_chip();
	if (b.chip != FTTR_BOB_UX3326) {
		printf("=== %s Read-Only Diagnostic ===\n", ux3326_chip_name(b.chip));
		printf("  i2c_bus     = %d\n", b.i2c_bus);
		if (b.chip == FTTR_BOB_UNKNOWN) {
			printf("  DT zte,fttr-bob names a BOSA this daemon does not know\n");
			return 0;
		}
		if (ux3326_load_cal_file(&b) == 0) {
			const char *problem = ux3326s_cal_problem(&b);

			printf("  cal_loaded  = true (%s from %s, crc32=0x%08x, %s)\n",
			       ux3326_cal_file_name(&b), b.cal_src, b.cal_crc32,
			       problem ? problem : "usable");
		} else {
			printf("  cal_loaded  = false (%s not found)\n",
			       ux3326_cal_file_name(&b));
		}
		if (b.i2c_bus >= 0) {
			snprintf(devpath, sizeof(devpath), "/dev/i2c-%d", b.i2c_bus);
			b.i2c_fd = open(devpath, O_RDWR | O_CLOEXEC);
			if (b.i2c_fd >= 0) {
				ux3326s_diag_dump(&b);
				close(b.i2c_fd);
			} else {
				printf("  open %s failed: %s\n", devpath, strerror(errno));
			}
		}
		return 0;
	}
	printf("=== UX3326 Read-Only Diagnostic ===\n");
	printf("  i2c_bus     = %d\n", b.i2c_bus);
	if (ux3326_load_cal_file(&b) == 0)
		printf("  cal_loaded  = true (crc32=0x%08x lut_en=%u)\n",
		       b.cal_crc32, b.cal_buf[0x539]);
	else
		printf("  cal_loaded  = false\n");

	if (b.i2c_bus >= 0) {
		snprintf(devpath, sizeof(devpath), "/dev/i2c-%d", b.i2c_bus);
		b.i2c_fd = open(devpath, O_RDWR | O_CLOEXEC);
		if (b.i2c_fd >= 0) {
			/* Valid UX3326 @ 0x60 register space is 0x00..0x37 (UX3326.ko func_read_reg) */
			for (uint8_t row = 0; row < 0x38U; row += 16U) {
				printf("  reg 0x%02x..0x%02x:", row,
				       (row + 15U < 0x38U) ? (row + 15U) : 0x37U);
				for (uint8_t c = 0; c < 16U && (row + c) < 0x38U; c++) {
					uint8_t v = 0xff;
					(void)ux3326_i2c_read_reg(b.i2c_fd, (uint8_t)(row + c), &v);
					printf(" %02x", v);
				}
				printf("\n");
			}
			ux3326_sample_ddm(&b);
			printf("  ddm         = temp=%.2f C vcc=%.3f V bias=%.2f mA tx=%.2f dBm\n",
			       b.temp_c, b.vcc_v, b.bias_ma, b.tx_power_dbm);
			close(b.i2c_fd);
		} else {
			printf("  open %s failed: %s\n", devpath, strerror(errno));
		}
	}
	return 0;
}

int ux3326_init(struct fttr_ctx *ctx)
{
	struct ux3326_ctx *b = &ctx->bosa;
	char devpath[32];
	uint8_t id0 = 0xff;

	ux3326_close(ctx);
	b->last_lut_idx = -1;
	b->tx_power_dbm = -40.0;
	b->chip = (uint8_t)ux3326_detect_chip();
	b->i2c_bus = ux3326_find_i2c_bus();
	if (b->i2c_bus < 0) {
		fprintf(stderr, "zte-fttrd: ux3326_find_i2c_bus failed (%d)\n", b->i2c_bus);
		return b->i2c_bus;
	}
	if (b->chip == FTTR_BOB_UNKNOWN) {
		fprintf(stderr, "zte-fttrd: DT zte,fttr-bob names an unknown BOSA; laser stays off\n");
		return -ENODEV;
	}

	(void)ux3326_load_cal_file(b);
	if (b->chip == FTTR_BOB_UX3326S) {
		snprintf(devpath, sizeof(devpath), "/dev/i2c-%d", b->i2c_bus);
		return ux3326s_init(ctx, devpath);
	}

	/*
	 * Ensure ZX279201 GPIO6 (active-low UX3326 RST_N) is released HIGH
	 * before the first I2C access: the MFD driver clears BIT(6) on cold
	 * boot and miniolt_power=0, and does not re-raise it on power-on.
	 * Avoid pulsing reset if BIT(6) is already HIGH (live restart, #130).
	 */
	if (ctx->periph_fd >= 0) {
		uint32_t gpio_cur = 0;
		if (zx201_reg_read(ctx, ZX201_REG_GPIO_OUT, &gpio_cur) == 0 &&
		    !(gpio_cur & ZX201_UX3326_RST_N_BIT)) {
			(void)zx201_reg_write(ctx, ZX201_REG_GPIO_OUT,
					      ZX201_UX3326_RST_N_BIT);
			msleep(5);
		}
	}

	snprintf(devpath, sizeof(devpath), "/dev/i2c-%d", b->i2c_bus);
	b->i2c_fd = open(devpath, O_RDWR | O_CLOEXEC);
	if (b->i2c_fd >= 0 && b->cal_loaded &&
	    ux3326_i2c_read_reg(b->i2c_fd, 0x00, &id0) == 0 && id0 != 0xff) {
		if (ux3326_init_block_matches(b->i2c_fd, b->cal_buf)) {
			b->calibrated = true;
			ux3326_poll_ddm_and_lut(ctx);
			fprintf(stderr, "zte-fttrd: ux3326 already calibrated on %s (crc32=0x%08x)\n",
				devpath, b->cal_crc32);
			return 0;
		}
		if (ux3326_program_static_init(b) == 0) {
			ux3326_poll_ddm_and_lut(ctx);
			fprintf(stderr, "zte-fttrd: ux3326 programmed 0x00..0x27 on %s (crc32=0x%08x)\n",
				devpath, b->cal_crc32);
			return 0;
		}
	}
	ux3326_close(ctx);

	ux3326_hw_reset(ctx);

	b->i2c_fd = open(devpath, O_RDWR | O_CLOEXEC);
	if (b->i2c_fd < 0) {
		fprintf(stderr, "zte-fttrd: open %s failed: %s\n", devpath, strerror(errno));
		return -errno;
	}

	if (ux3326_i2c_read_reg(b->i2c_fd, 0x00, &id0) < 0 || id0 == 0xff) {
		fprintf(stderr, "zte-fttrd: ux3326 not responding on %s (id0=0x%02x)\n",
			devpath, id0);
		ux3326_close(ctx);
		return -ENODEV;
	}

	if (b->cal_loaded) {
		if (ux3326_program_static_init(b) < 0) {
			fprintf(stderr, "zte-fttrd: ux3326_program_static_init failed on %s\n",
				devpath);
			ux3326_close(ctx);
			return -EIO;
		}
	}
	ux3326_poll_ddm_and_lut(ctx);
	fprintf(stderr, "zte-fttrd: ux3326 init OK on %s (cal=%d crc32=0x%08x)\n",
		devpath, b->calibrated ? 1 : 0, b->cal_crc32);
	return 0;
}

void ux3326_poll_ddm_and_lut(struct fttr_ctx *ctx)
{
	struct ux3326_ctx *b = &ctx->bosa;

	if (b->chip == FTTR_BOB_UX3326S) {
		ux3326s_poll(ctx);
		return;
	}
	if (b->i2c_fd < 0)
		return;

	ux3326_sample_ddm(b);

	/* Periodic lightweight static sentinel check to self-heal brown-out POR */
	if (b->calibrated && b->cal_loaded && ((++b->poll_seq & 0x0fU) == 0U)) {
		uint8_t s2 = 0, s8 = 0;
		if ((ux3326_i2c_read_reg(b->i2c_fd, 0x02, &s2) == 0 &&
		     s2 != b->cal_buf[0x02] && s2 != 0xffU) ||
		    (ux3326_i2c_read_reg(b->i2c_fd, 0x08, &s8) == 0 &&
		     s8 != b->cal_buf[0x08] && s8 != 0xffU))
			(void)ux3326_program_static_init(b);
	}
}

double ux3326_sample_burst_rssi_dbm(struct fttr_ctx *ctx)
{
	(void)ctx;
	return -40.0;
}

void ux3326_close(struct fttr_ctx *ctx)
{
	if (ctx->bosa.i2c_fd >= 0) {
		close(ctx->bosa.i2c_fd);
		ctx->bosa.i2c_fd = -1;
	}
}
