/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * UX3326S downstream BOSA of the ZTE G100P/G100S-17N3 FTTR port.
 *
 * Calibration layout, bit packing, unlock and latch sequence ported from
 * Heroicus ZWRT-G100S-17N3 package/zte/zte-pon-tools/src/ux3326s_fttr.c
 * (v1.4.4, GPL-2.0-only), and checked against the stock UX3326S.ko
 * (bob_init, init_UX3326S, load_A2_Table_to_UX3326S, filedata_to_reg10bit,
 * filedata_to_reg6bit) and the stock ux3326s_proc tool.
 *
 * Unlike the UX3326, the UX3326S keeps nothing over a reset: every table is
 * loaded through a password and a page register, and the laser stays off
 * (ZX279201 TX_DIS) for as long as that takes.
 */
#include <errno.h>
#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "zte_fttrd.h"

/* bob_ux3326s.bin: 256 B blocks, LUTs as big-endian 16-bit words */
#define UX3326S_OFF_LOWER	0x0100U	/* 108 B -> lower page 0x00..0x6b */
#define UX3326S_LEN_LOWER	108U
#define UX3326S_OFF_P80		0x0200U	/* 44 B -> page 0x80 0x80..0xab */
#define UX3326S_LEN_P80		44U
/* Modulation LUT (page 0x82). ux3326s_proc extrapolates its tail when the
 * last entry is 0; files that need that are refused here.
 */
#define UX3326S_OFF_MOD_LUT	0x0b00U
#define UX3326S_MOD_LUT_LEN	84U

/* Registers (A2 at 0x60) */
#define UX3326S_REG_COEFF	0x2cU	/* 0x2c..0x53 calibration coefficients */
#define UX3326S_COEFF_LEN	40U
#define UX3326S_REG_DDM		0x6dU	/* temp, vcc, bias, tx, rx: BE16 each */
#define UX3326S_DDM_LEN		10U
#define UX3326S_REG_PASSWD	0x7bU	/* 4 bytes */
#define UX3326S_REG_PAGE	0x7fU
#define UX3326S_PAGE_MAIN	0x80U
#define UX3326S_REG_LATCH	0x90U	/* page 0x80, BIT3 pulse commits the tables */
#define UX3326S_LATCH_BIT	0x08U
#define UX3326S_REG_ID		0xc4U	/* page 0x80, "UX3326S" */
#define UX3326S_ID		"UX3326S"
#define UX3326S_ID_LEN		7U

#define UX3326S_READ_CHUNK	16U
#define UX3326S_BYTE_MS		1U	/* stock bob_i2c1_writes_UX3326S */
#define UX3326S_PAGE_MS		5U
/* stock bob_init: reset held 200 ms, then 50 ms before the first access */
#define UX3326S_RESET_LOW_MS	200U
#define UX3326S_RESET_HIGH_MS	50U
#define UX3326S_MAX_RELOADS	3U
/*
 * Polls in a row whose coefficient read fails before the BOSA counts as
 * faulty. The POR check needs 2 polls; a hung bus may hide one more, not
 * more. Polls run every 2 s with slaves online (150 ms while one ranges,
 * 5-10 s when idle or dark), so that is ~6 s, 30 s at worst. One NAK alone
 * does not cut the link.
 */
#define UX3326S_I2C_FAULT_POLLS	3U

static const uint8_t ux3326s_passwd[4] = { 0x66U, 0x99U, 0x55U, 0xaaU };

/* LUT pages in the order the stock driver writes them */
static const struct {
	uint8_t page;
	uint16_t off;
	uint8_t count;
	uint8_t bits;
} ux3326s_luts[] = {
	{ 0x81U, 0x0a00U, 84U, 10U },
	{ 0x82U, 0x0b00U, 84U, 10U },
	{ 0x83U, 0x0d00U, 42U, 10U },
	{ 0x84U, 0x0c00U, 42U, 10U },
	{ 0x85U, 0x0f00U, 42U, 6U },
};

static void msleep(unsigned int ms)
{
	struct timespec ts = {
		.tv_sec = ms / 1000,
		.tv_nsec = (long)(ms % 1000) * 1000000L,
	};

	while (nanosleep(&ts, &ts) == -1 && errno == EINTR)
		;
}

static int s_read(int fd, uint8_t reg, uint8_t *buf, size_t len)
{
	for (size_t off = 0; off < len; off += UX3326S_READ_CHUNK) {
		uint8_t cur = (uint8_t)(reg + off);
		size_t chunk = len - off;

		if (chunk > UX3326S_READ_CHUNK)
			chunk = UX3326S_READ_CHUNK;

		struct i2c_msg msgs[2] = {
			{ .addr = UX3326_I2C_ADDR, .flags = 0, .len = 1, .buf = &cur },
			{ .addr = UX3326_I2C_ADDR, .flags = I2C_M_RD,
			  .len = (uint16_t)chunk, .buf = buf + off },
		};
		struct i2c_rdwr_ioctl_data data = { .msgs = msgs, .nmsgs = 2 };

		if (ioctl(fd, I2C_RDWR, &data) < 0)
			return -errno;
	}
	return 0;
}

static int s_write(int fd, uint8_t reg, uint8_t val, unsigned int post_ms)
{
	uint8_t buf[2] = { reg, val };
	struct i2c_msg msg = {
		.addr = UX3326_I2C_ADDR, .flags = 0, .len = 2, .buf = buf
	};
	struct i2c_rdwr_ioctl_data data = { .msgs = &msg, .nmsgs = 1 };

	if (ioctl(fd, I2C_RDWR, &data) < 0)
		return -errno;
	if (post_ms)
		msleep(post_ms);
	return 0;
}

static int s_write_seq(int fd, uint8_t reg, const uint8_t *data, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		int rc = s_write(fd, (uint8_t)(reg + i), data[i], UX3326S_BYTE_MS);

		if (rc < 0)
			return rc;
	}
	return 0;
}

static int s_page(int fd, uint8_t page)
{
	return s_write(fd, UX3326S_REG_PAGE, page, UX3326S_PAGE_MS);
}

/*
 * Stock filedata_to_reg10bit/6bit: take the low 10 (or 6, from the low byte)
 * bits of each big-endian word and pack them MSB first with no gaps.
 */
static size_t s_pack(const uint8_t *src, uint8_t *dst, size_t count, unsigned int bits)
{
	uint32_t acc = 0;
	unsigned int have = 0;
	size_t n = 0;

	for (size_t i = 0; i < count; i++) {
		uint32_t v = ((uint32_t)src[2 * i] << 8) | src[2 * i + 1];

		acc = (acc << bits) | (v & ((1U << bits) - 1U));
		have += bits;
		while (have >= 8U) {
			have -= 8U;
			dst[n++] = (uint8_t)(acc >> have);
			acc &= (1U << have) - 1U;
		}
	}
	if (have)
		dst[n++] = (uint8_t)(acc << (8U - have));
	return n;
}

static bool s_all(const uint8_t *p, size_t len, uint8_t v)
{
	for (size_t i = 0; i < len; i++) {
		if (p[i] != v)
			return false;
	}
	return true;
}

const char *ux3326s_cal_problem(const struct ux3326_ctx *b)
{
	const uint8_t *last = &b->cal_buf[UX3326S_OFF_MOD_LUT + 2U * (UX3326S_MOD_LUT_LEN - 1U)];

	if (!b->cal_loaded)
		return "not loaded";
	if (s_all(&b->cal_buf[UX3326S_OFF_LOWER + UX3326S_REG_COEFF], UX3326S_COEFF_LEN, 0))
		return "no calibration coefficients";
	if (last[0] == 0 && last[1] == 0)
		return "modulation LUT incomplete (stock ux3326s_proc would extrapolate it)";
	return NULL;
}

/* The ZX279201 must hold TX_DIS before anything is written to the BOSA */
static bool s_laser_dark(struct fttr_ctx *ctx)
{
	uint32_t v = 0;

	if (ctx->periph_fd < 0)
		return false;
	if (zx201_reg_read(ctx, ZX201_REG_TX_DIS, &v) == 0 && (v & 1U))
		return true;
	(void)zx201_olt_set_laser(ctx, false);
	return zx201_reg_read(ctx, ZX201_REG_TX_DIS, &v) == 0 && (v & 1U);
}

static void s_hw_reset(struct fttr_ctx *ctx)
{
	(void)zx201_reg_write(ctx, ZX201_REG_GPIO_OUT, 0U);
	msleep(UX3326S_RESET_LOW_MS);
	(void)zx201_reg_write(ctx, ZX201_REG_GPIO_OUT, ZX201_UX3326_RST_N_BIT);
	msleep(UX3326S_RESET_HIGH_MS);
}

/* Unlock, select page 0x80 and check the ID, as stock bob_init does */
static int s_unlock(struct ux3326_ctx *b)
{
	uint8_t id[UX3326S_ID_LEN];
	int rc;

	b->id_ok = false;
	for (size_t i = 0; i < sizeof(ux3326s_passwd); i++) {
		rc = s_write(b->i2c_fd, (uint8_t)(UX3326S_REG_PASSWD + i),
			     ux3326s_passwd[i], UX3326S_BYTE_MS);
		if (rc < 0)
			return rc;
	}
	rc = s_page(b->i2c_fd, UX3326S_PAGE_MAIN);
	if (rc == 0)
		rc = s_read(b->i2c_fd, UX3326S_REG_ID, id, sizeof(id));
	if (rc < 0)
		return rc;
	if (memcmp(id, UX3326S_ID, UX3326S_ID_LEN) != 0) {
		char shown[UX3326S_ID_LEN + 1];

		for (size_t i = 0; i < UX3326S_ID_LEN; i++)
			shown[i] = (id[i] >= 0x20U && id[i] < 0x7fU) ? (char)id[i] : '.';
		shown[UX3326S_ID_LEN] = '\0';
		fprintf(stderr, "zte-fttrd: ux3326s: page 0x80 0xc4 reads \"%s\", not \"%s\"\n",
			shown, UX3326S_ID);
		return -ENODEV;
	}
	b->id_ok = true;
	return 0;
}

/* Bytes that did not read back as written; the last byte only counts used bits */
static int s_verify(struct ux3326_ctx *b, uint8_t page, uint8_t reg,
		    const uint8_t *want, size_t len, uint8_t last_mask)
{
	uint8_t got[128];
	unsigned int bad = 0;
	int rc;

	if (len > sizeof(got))
		return -EINVAL;
	rc = s_read(b->i2c_fd, reg, got, len);
	if (rc < 0)
		return rc;
	for (size_t i = 0; i < len; i++) {
		uint8_t m = (i + 1U == len) ? last_mask : 0xffU;

		if ((got[i] & m) == (want[i] & m))
			continue;
		if (bad < 4U)
			fprintf(stderr, "zte-fttrd: ux3326s: page 0x%02x reg 0x%02x reads 0x%02x, wrote 0x%02x\n",
				page, (unsigned int)(reg + i), got[i], want[i]);
		bad++;
	}
	b->verify_errors += bad;
	return (int)bad;
}

/*
 * Load every table in the stock order, read each back and commit them with
 * the latch. The LUT pages hold nothing but data and must read back exactly;
 * page 0x80 and the lower page also hold control bits, so a difference there
 * is reported and counted but does not stop the load.
 */
static int s_program(struct fttr_ctx *ctx)
{
	struct ux3326_ctx *b = &ctx->bosa;
	uint8_t packed[sizeof(ux3326s_luts) / sizeof(ux3326s_luts[0])][112];
	size_t plen[sizeof(ux3326s_luts) / sizeof(ux3326s_luts[0])];
	uint8_t latch = 0;
	int rc, bad;

	b->calibrated = false;
	b->verify_errors = 0;
	if (b->i2c_fd < 0 || !b->cal_loaded || b->cal_rejected)
		return -EINVAL;
	if (!s_laser_dark(ctx))
		return -EIO;

	for (size_t t = 0; t < sizeof(ux3326s_luts) / sizeof(ux3326s_luts[0]); t++) {
		size_t want = ((size_t)ux3326s_luts[t].count * ux3326s_luts[t].bits + 7U) / 8U;

		if (want > sizeof(packed[t]))
			return -EINVAL;
		plen[t] = s_pack(&b->cal_buf[ux3326s_luts[t].off], packed[t],
				 ux3326s_luts[t].count, ux3326s_luts[t].bits);
		if (plen[t] != want)
			return -EINVAL;
	}

	rc = s_unlock(b);
	if (rc < 0)
		return rc;

	for (size_t t = 0; t < sizeof(ux3326s_luts) / sizeof(ux3326s_luts[0]); t++) {
		unsigned int used = ((unsigned int)ux3326s_luts[t].count * ux3326s_luts[t].bits) % 8U;
		uint8_t mask = used ? (uint8_t)(0xffU << (8U - used)) : 0xffU;

		rc = s_page(b->i2c_fd, ux3326s_luts[t].page);
		if (rc == 0)
			rc = s_write_seq(b->i2c_fd, 0x80U, packed[t], plen[t]);
		if (rc < 0)
			return rc;
		if (ux3326s_luts[t].page >= 0x84U)
			msleep(UX3326S_PAGE_MS);
		bad = s_verify(b, ux3326s_luts[t].page, 0x80U, packed[t], plen[t], mask);
		if (bad != 0) {
			fprintf(stderr, "zte-fttrd: ux3326s: LUT page 0x%02x did not read back (%d)\n",
				ux3326s_luts[t].page, bad);
			return bad < 0 ? bad : -EIO;
		}
	}

	rc = s_page(b->i2c_fd, UX3326S_PAGE_MAIN);
	if (rc == 0)
		rc = s_write_seq(b->i2c_fd, 0x80U, &b->cal_buf[UX3326S_OFF_P80], UX3326S_LEN_P80);
	if (rc < 0)
		return rc;
	bad = s_verify(b, UX3326S_PAGE_MAIN, 0x80U, &b->cal_buf[UX3326S_OFF_P80],
		       UX3326S_LEN_P80, 0xffU);
	if (bad < 0)
		return bad;

	rc = s_page(b->i2c_fd, UX3326S_PAGE_MAIN);
	if (rc == 0)
		rc = s_write_seq(b->i2c_fd, 0x00U, &b->cal_buf[UX3326S_OFF_LOWER], UX3326S_LEN_LOWER);
	if (rc < 0)
		return rc;
	bad = s_verify(b, 0x00U, 0x00U, &b->cal_buf[UX3326S_OFF_LOWER], UX3326S_LEN_LOWER, 0xffU);
	if (bad < 0)
		return bad;

	/* stock init_UX3326S: page 0x80, pulse 0x90 BIT3 */
	msleep(UX3326S_PAGE_MS);
	rc = s_page(b->i2c_fd, UX3326S_PAGE_MAIN);
	if (rc == 0)
		rc = s_read(b->i2c_fd, UX3326S_REG_LATCH, &latch, 1);
	if (rc == 0) {
		msleep(UX3326S_PAGE_MS);
		rc = s_write(b->i2c_fd, UX3326S_REG_LATCH, (uint8_t)(latch | UX3326S_LATCH_BIT),
			     UX3326S_PAGE_MS);
	}
	if (rc == 0)
		rc = s_write(b->i2c_fd, UX3326S_REG_LATCH, (uint8_t)(latch & ~UX3326S_LATCH_BIT),
			     UX3326S_PAGE_MS);
	if (rc < 0)
		return rc;

	/* The coefficients are what the poll watches: they must be there now */
	{
		uint8_t coeff[UX3326S_COEFF_LEN];

		rc = s_read(b->i2c_fd, UX3326S_REG_COEFF, coeff, sizeof(coeff));
		if (rc < 0)
			return rc;
		if (s_all(coeff, sizeof(coeff), 0)) {
			fprintf(stderr, "zte-fttrd: ux3326s: coefficients at 0x2c read 0 after the load\n");
			return -EIO;
		}
	}

	b->last_lut_idx = -1;
	b->calibrated = true;
	return 0;
}

static bool s_decode_ddm(const uint8_t r[UX3326S_DDM_LEN], struct ux3326_ctx *b)
{
	uint16_t vcc = (uint16_t)((r[2] << 8) | r[3]);
	uint16_t bias = (uint16_t)((r[4] << 8) | r[5]);
	uint16_t tx = (uint16_t)((r[6] << 8) | r[7]);
	uint16_t rx = (uint16_t)((r[8] << 8) | r[9]);

	if (s_all(r, UX3326S_DDM_LEN, 0xffU))
		return false;
	/* SFF-8472 units: 1/256 C, 100 uV, 2 uA, 0.1 uW */
	b->temp_c = (double)(int16_t)((r[0] << 8) | r[1]) / 256.0;
	b->vcc_v = (double)vcc / 10000.0;
	b->bias_ma = (double)bias / 500.0;
	b->tx_power_dbm = ux3326_raw01uw_to_dbm(tx);
	b->rx_power_dbm = ux3326_raw01uw_to_dbm(rx);
	return true;
}

/* The DDM only means something once the coefficients are loaded */
void ux3326s_sample_ddm(struct ux3326_ctx *b)
{
	uint8_t r[UX3326S_DDM_LEN];

	if (b->i2c_fd < 0 || !b->calibrated)
		return;
	if (s_read(b->i2c_fd, UX3326S_REG_DDM, r, sizeof(r)) == 0)
		(void)s_decode_ddm(r, b);
}

int ux3326s_init(struct fttr_ctx *ctx, const char *devpath)
{
	struct ux3326_ctx *b = &ctx->bosa;
	const char *problem = NULL;
	int rc;

	b->calibrated = false;
	b->id_ok = false;
	b->por_hits = 0;
	b->i2c_fails = 0;
	b->i2c_fault = false;
	b->i2c_fault_lit = false;
	b->reloads = 0;
	b->rx_power_dbm = -40.0;
	if (b->cal_loaded) {
		problem = ux3326s_cal_problem(b);
		b->cal_rejected = problem != NULL;
		if (problem)
			fprintf(stderr, "zte-fttrd: ux3326s: %s from %s is not usable: %s\n",
				ux3326_cal_file_name(b), b->cal_src, problem);
	}

	if (!s_laser_dark(ctx)) {
		fprintf(stderr, "zte-fttrd: ux3326s: laser not proven off (TX_DIS); BOSA left alone\n");
		return -EIO;
	}
	s_hw_reset(ctx);

	b->i2c_fd = open(devpath, O_RDWR | O_CLOEXEC);
	if (b->i2c_fd < 0) {
		rc = -errno;
		fprintf(stderr, "zte-fttrd: open %s failed: %s\n", devpath, strerror(errno));
		return rc;
	}
	rc = s_unlock(b);
	if (rc < 0) {
		fprintf(stderr, "zte-fttrd: ux3326s on %s: %s (%d); laser stays off\n", devpath,
			rc == -ENODEV ? "chip ID mismatch" : "no answer", rc);
		ux3326_close(ctx);
		return -ENODEV;
	}
	if (!b->cal_loaded || b->cal_rejected) {
		fprintf(stderr, "zte-fttrd: ux3326s on %s has no usable calibration; laser stays off\n",
			devpath);
		return 0;
	}

	rc = s_program(ctx);
	if (rc < 0) {
		fprintf(stderr, "zte-fttrd: ux3326s calibration load failed on %s (%d); laser stays off\n",
			devpath, rc);
		ux3326_close(ctx);
		return rc;
	}
	ux3326s_sample_ddm(b);
	fprintf(stderr, "zte-fttrd: ux3326s init OK on %s (%s crc32=0x%08x, %u bytes read back different)\n",
		devpath, ux3326_cal_file_name(b), b->cal_crc32, b->verify_errors);
	return 0;
}

/*
 * Laser off, BOSA reset and every table loaded again; the laser comes back
 * only if that succeeded and relight is set. After UX3326S_MAX_RELOADS the
 * laser stays off until the daemon is restarted. Returns true once loaded.
 */
static bool s_reload(struct fttr_ctx *ctx, bool relight, const char *why)
{
	struct ux3326_ctx *b = &ctx->bosa;

	b->por_hits = 0;
	(void)zx201_olt_set_laser(ctx, false);
	if (++b->reloads > UX3326S_MAX_RELOADS) {
		b->calibrated = false;
		b->i2c_fault = false;
		zx201_olt_drop_onus(ctx);
		fttr_sync_datapath_sysfs(ctx, true);
		fprintf(stderr, "zte-fttrd: ux3326s %s again; laser stays off until restart\n", why);
		return false;
	}
	fprintf(stderr, "zte-fttrd: ux3326s %s; reloading with the laser off (%u)\n",
		why, b->reloads);
	s_hw_reset(ctx);
	if (s_program(ctx) != 0) {
		zx201_olt_drop_onus(ctx);
		fttr_sync_datapath_sysfs(ctx, true);
		fprintf(stderr, "zte-fttrd: ux3326s reload failed; laser stays off\n");
		return false;
	}
	if (relight) {
		/* The slaves lost the downstream: a fresh start, not a relock */
		zx201_olt_relock_reset(ctx);
		(void)zx201_olt_set_laser(ctx, true);
	}
	return true;
}

/*
 * The BOSA stopped answering: a hung bus can hide a POR, so the laser goes
 * off now. calibrated = false keeps every other path (relight timer, lease
 * recovery, ubus, reload) from lighting it; the reset may also release a bus
 * the BOSA holds. The tables are loaded when it answers again.
 */
static void s_i2c_fault(struct fttr_ctx *ctx)
{
	struct ux3326_ctx *b = &ctx->bosa;

	b->i2c_fault = true;
	b->i2c_fault_lit = ctx->laser_on;
	b->calibrated = false;
	b->por_hits = 0;
	/* Dark for as long as the fault lasts, and a dark poll ages no ONU
	 * out: drop them now, as zx201_olt_laser_lease_lost() does, so the
	 * datapath and status do not keep them online.
	 */
	zx201_olt_drop_onus(ctx);
	(void)zx201_olt_set_laser(ctx, false);
	fttr_sync_datapath_sysfs(ctx, true);
	fprintf(stderr, "zte-fttrd: ux3326s: no I2C answer in %u polls in a row; BoB fault, "
		"laser off until it answers and is loaded again\n", b->i2c_fails);
	s_hw_reset(ctx);
}

/*
 * A reset or brown-out clears the coefficients (they read 0 again). Seen on
 * two polls in a row, the laser goes off, the tables are loaded again and the
 * laser is restored only if that succeeded.
 *
 * A failed read proves nothing either way, so it keeps the POR evidence.
 * UX3326S_I2C_FAULT_POLLS failed polls in a row are a BoB fault: laser off,
 * logged once, and the BOSA is polled on; the first read that succeeds loads
 * it through the same reload as a POR. Any successful read clears the count.
 */
void ux3326s_poll(struct fttr_ctx *ctx)
{
	struct ux3326_ctx *b = &ctx->bosa;
	uint8_t coeff[UX3326S_COEFF_LEN];

	if (b->i2c_fd < 0)
		return;
	ux3326s_sample_ddm(b);
	if (!b->calibrated && !b->i2c_fault)
		return;
	if (s_read(b->i2c_fd, UX3326S_REG_COEFF, coeff, sizeof(coeff)) != 0) {
		if (b->i2c_fault || ++b->i2c_fails < UX3326S_I2C_FAULT_POLLS)
			return;
		s_i2c_fault(ctx);
		return;
	}
	b->i2c_fails = 0;
	if (b->i2c_fault) {
		b->i2c_fault = false;
		fprintf(stderr, "zte-fttrd: ux3326s answers on I2C again\n");
		/* Lit again only if it was lit and still should be */
		if (!s_reload(ctx, b->i2c_fault_lit && ctx->hw_ready && ctx->cfg.enabled,
			      "came back from an I2C fault") &&
		    b->reloads <= UX3326S_MAX_RELOADS)
			b->i2c_fault = true;	/* try again at the next answer */
		return;
	}
	if (!s_all(coeff, sizeof(coeff), 0)) {
		b->por_hits = 0;
		return;
	}
	if (++b->por_hits < 2U)
		return;
	(void)s_reload(ctx, ctx->laser_on, "lost its calibration");
}

/* Read-only: never writes the password or the page register */
void ux3326s_diag_dump(struct ux3326_ctx *b)
{
	uint8_t lower[0x80], id[UX3326S_ID_LEN];
	unsigned int set = 0;

	if (s_read(b->i2c_fd, 0x00U, lower, sizeof(lower)) != 0) {
		printf("  no answer at 0x%02x (BOSA in reset or not fitted)\n", UX3326_I2C_ADDR);
		return;
	}
	for (unsigned int row = 0; row < sizeof(lower); row += 16U) {
		printf("  reg 0x%02x..0x%02x:", row, row + 15U);
		for (unsigned int c = 0; c < 16U; c++)
			printf(" %02x", lower[row + c]);
		printf("\n");
	}
	for (unsigned int i = 0; i < UX3326S_COEFF_LEN; i++)
		set += lower[UX3326S_REG_COEFF + i] != 0;
	printf("  page_sel    = 0x%02x\n", lower[UX3326S_REG_PAGE]);
	if (lower[UX3326S_REG_PAGE] == UX3326S_PAGE_MAIN &&
	    s_read(b->i2c_fd, UX3326S_REG_ID, id, sizeof(id)) == 0) {
		printf("  chip_id     = \"");
		for (size_t i = 0; i < sizeof(id); i++)
			putchar((id[i] >= 0x20U && id[i] < 0x7fU) ? id[i] : '.');
		printf("\" (%s)\n", memcmp(id, UX3326S_ID, UX3326S_ID_LEN) == 0 ? "ok" : "MISMATCH");
	} else {
		printf("  chip_id     = not read (page 0x80 not selected; zte-fttrd --bob-check reads it)\n");
	}
	printf("  coeff       = %u of %u bytes at 0x%02x set (%s)\n", set, UX3326S_COEFF_LEN,
	       UX3326S_REG_COEFF, set ? "loaded" : "not loaded");
	if (s_decode_ddm(&lower[UX3326S_REG_DDM], b))
		printf("  ddm         = temp=%.2f C vcc=%.3f V bias=%.2f mA tx=%.2f dBm rx=%.2f dBm%s\n",
		       b->temp_c, b->vcc_v, b->bias_ma, b->tx_power_dbm, b->rx_power_dbm,
		       set ? "" : " (meaningless until loaded)");
}
