// SPDX-License-Identifier: GPL-2.0-only
#include "zte_pond.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#ifdef __linux__
#include <linux/i2c-dev.h>
#include <linux/i2c.h>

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
#endif

static uint32_t ieee_crc32_le(const uint8_t *buf, size_t len)
{
	uint32_t crc = 0xffffffffU;
	size_t i;
	int b;

	for (i = 0; i < len; i++) {
		crc ^= (uint32_t)buf[i];
		for (b = 0; b < 8; b++)
			crc = (crc & 1U) ? ((crc >> 1) ^ 0xedb88320U) : (crc >> 1);
	}
	return ~crc;
}

/*
 * Exact GN28L96.ko (f7005mv3/rootfs/kmodule/GN28L96.ko .rodata+0x010..0x390)
 * per-page write predicates (true = write byte, false = skip read-only/live):
 *  - A2_lower_mask   (Page 0x00, 0x00..0x7f): 104 B
 *  - A2_upper_mask   (Page 0x00, 0x80..0xff): 124 B
 *  - A2_table80_mask (Page 0x80, 0x80..0xff): 128 B (+ 0xa1 = 0x00)
 *  - A2_table81_mask (Page 0x81, 0x80..0xff): 113 B
 *  - A2_table82_mask (Page 0x82, 0x80..0xff): 128 B
 *  - A2_table83_mask (Page 0x83, 0x80..0xff):  96 B (odd 0x81..0xbf + 0xc0..0xff)
 *  - A2_table84_mask (Page 0x84, 0x80..0xff):  64 B (even 0x80..0xfe, >> 2)
 *  - A2_table85_mask (Page 0x85, 0x80..0xff):  64 B (even 0x80..0xbe, even 0xc0..0xfe >> 1)
 *  - A2_table86_mask (Page 0x86, 0x80..0xff):  32 B (even 0x80..0xbe, >> 5)
 */
static bool gn28l96_lower_writable(uint8_t reg)
{
	if (reg >= 0x80U)
		return false;
	if ((reg >= 0x5cU && reg <= 0x5eU) ||
	    (reg >= 0x60U && reg <= 0x6dU) ||
	    reg == 0x72U || reg == 0x77U || reg >= 0x7bU)
		return false;
	return true;
}

static bool gn28l96_upper_writable(uint8_t reg)
{
	return reg >= 0x80U &&
	       reg != 0xfaU && reg != 0xfbU &&
	       reg != 0xfeU && reg != 0xffU;
}

static bool gn28l96_page81_writable(uint8_t reg)
{
	if (reg < 0x84U)
		return false;
	if (reg == 0x88U ||
	    (reg >= 0x95U && reg <= 0x97U) ||
	    reg == 0xb8U ||
	    reg == 0xf6U || reg == 0xf7U ||
	    reg == 0xfaU || reg == 0xfbU ||
	    reg == 0xfeU || reg == 0xffU)
		return false;
	return true;
}

static unsigned int gn28l96_count_a2_writes(void)
{
	unsigned int n = 128U + 96U + 64U + 64U + 32U + 128U + 1U;
	int r;

	for (r = 0x00; r <= 0x7f; r++)
		if (gn28l96_lower_writable((uint8_t)r))
			n++;
	for (r = 0x80; r <= 0xff; r++) {
		if (gn28l96_page81_writable((uint8_t)r))
			n++;
		if (gn28l96_upper_writable((uint8_t)r))
			n++;
	}
	return n;
}

/*
 * Exact GN28L95.ko (g7615-ct/kmodule/GN28L95.ko .rodata+0x1c8 & +0x2d8)
 * non-zero write masks for init_GN25L95() @ 0x24f8:
 *  - Tables 4, 5, 6 (128 B each), 7 (64 odd B), 8 (64 odd B), 9 (6 B),
 *    10 (32 odd B at 0xc1..0xff)
 *  - A2 Lower (Page 0x02, 0x00..0x7f, 104 B; saves/clears/restores 0xc4,
 *    masks reg 0x6e with 0x40)
 *  - A2 Table 2 (Page 0x02, 0x80..0xff, 102 B)
 *  - Commit: 0x51:0x94 = 0x45, 200 ms 0x6e BIT(6) pulse, Page 0x02 0x88 = 0x6a.
 * Total A2 writes (excluding optional A0 EEPROM): 756 B.
 */
static const uint8_t gn28l95_a2_lower_mask[128] = {
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0xff,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40, 0x6b,
	0xff, 0xc0, 0xf0, 0xff, 0xff, 0xc0, 0x00, 0x00,
	0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00,
};

static const uint8_t gn28l95_table2_mask[128] = {
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0xff, 0x1f, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0x00, 0xff, 0xff, 0xc0,
	0xff, 0xc0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0xff,
	0xff, 0xff, 0x0f, 0xff, 0xff, 0xff, 0xff, 0x7f,
	0xff, 0xff, 0xff, 0xff, 0x80, 0xff, 0x0f, 0x0f,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0xff, 0x00, 0x8d, 0xff, 0xff, 0xff, 0xff, 0xe7,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0x00, 0x00, 0xff, 0xff, 0x00, 0x00, 0xff, 0xff,
};

static bool str_contains_ci(const char *hay, const char *needle)
{
	size_t nlen;

	if (!hay || !needle || !*needle)
		return false;
	nlen = strlen(needle);
	for (; *hay; hay++) {
		size_t i;

		for (i = 0; i < nlen; i++) {
			unsigned char a = (unsigned char)hay[i];
			unsigned char b = (unsigned char)needle[i];

			if (!a || tolower(a) != tolower(b))
				break;
		}
		if (i == nlen)
			return true;
	}
	return false;
}

/*
 * Semtech GN25L95 2.5G GPON BoB register write masks extracted verbatim from
 * G7615AV5 OEM GN25L95.ko .rodata+0x20..0x19f (113 + 124 + 69 + 384 = 690 B).
 */
static const uint8_t gn25l95_a2_lower_mask[128] = {
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0x40, 0x6b,
	0xff, 0xc0, 0xf0, 0xff, 0xff, 0xc0, 0xff, 0xff,
	0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00,
};

static const uint8_t gn25l95_a2_upper_mask[128] = {
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xc0, 0x00, 0x00, 0xff, 0xc0, 0x00, 0x00,
};

static const uint8_t gn25l95_table2_mask[128] = {
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0xff, 0xff, 0xfe, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xfe, 0xff, 0xff, 0xff, 0xff, 0xff, 0x07, 0x1b,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x0f,
	0xfc, 0xef, 0xff, 0xff, 0xff, 0xf7, 0x00, 0x03,
	0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

static bool is_gn25l95_blob(const char *blob_path, const uint8_t blob[1024])
{
	const char *base = strrchr(blob_path, '/');

	if (memcmp(&blob[0x28], "GN25L95", 7U) == 0)
		return true;
	if (memcmp(&blob[0x28], "GN28L95", 7U) == 0)
		return false;
	base = base ? (base + 1) : blob_path;
	return str_contains_ci(base, "gn25l95");
}

static bool is_gn28l95_blob(const char *blob_path, const uint8_t blob[1024])
{
	const char *base = strrchr(blob_path, '/');

	if (memcmp(&blob[0x28], "GN28L95", 7U) == 0)
		return true;
	if (memcmp(&blob[0x28], "GN25L95", 7U) == 0)
		return false;
	base = base ? (base + 1) : blob_path;
	return str_contains_ci(base, "gn28l95");
}

static unsigned int gn25l95_count_a2_writes(void)
{
	unsigned int n = 128U + 128U + 128U;
	int i;

	for (i = 0; i < 128; i++) {
		if (gn25l95_a2_lower_mask[i])
			n++;
		if (gn25l95_table2_mask[i])
			n++;
		if (gn25l95_a2_upper_mask[i])
			n++;
	}
	return n;
}

static unsigned int gn28l95_count_a2_writes(void)
{
	unsigned int n = 128U + 128U + 128U + 64U + 64U + 6U + 32U;
	int i;

	for (i = 0; i < 128; i++) {
		if (gn28l95_a2_lower_mask[i])
			n++;
		if (gn28l95_table2_mask[i])
			n++;
	}
	return n;
}

#ifdef __linux__
static int i2c_write_delay(int fd, uint16_t addr, uint8_t *buf, uint16_t len,
			   useconds_t delay_us)
{
	struct i2c_msg msg = {
		.addr = addr,
		.flags = 0,
		.len = len,
		.buf = buf,
	};
	struct i2c_rdwr_ioctl_data rdwr = {
		.msgs = &msg,
		.nmsgs = 1,
	};
	int attempt;

	for (attempt = 0; attempt < 3; attempt++) {
		if (ioctl(fd, I2C_RDWR, &rdwr) >= 0) {
			if (delay_us > 0)
				usleep(delay_us);
			return 0;
		}
		usleep(1000);
	}
	return -errno;
}

static int i2c_write_reg_delay(int fd, uint16_t addr, uint8_t reg,
			       uint8_t val, useconds_t delay_us)
{
	uint8_t buf[] = { reg, val };

	return i2c_write_delay(fd, addr, buf, sizeof(buf), delay_us);
}

static int gn28l96_select_page(int fd, uint8_t page, useconds_t settle_us)
{
	return i2c_write_reg_delay(fd, 0x51U, 0x7fU, page, settle_us);
}

static int gn28l95_soft_reset(int fd)
{
	/*
	 * Semtech GN28L95 hardware soft-reset sequence (OEM GN28L95.ko
	 * func_write_regs @ 0x2ad4 .rodata+0x2d0): atomic 5-byte write
	 * 0x7b..0x7f = {0x5d, 0x2c, 0x6a, 0xc9, 0x0b} + 200 ms settle.
	 * Restores clean POR state (0x6e=0x40, 0x88=0x00, 0xc2=0x00,
	 * 0xb3=0x00) even when I2c_mod (0xc2=1) is active or APD is
	 * clamped at 0xb3=0xc0, avoiding any need for a 12V cold POR.
	 */
	uint8_t cmd[] = { 0x7bU, 0x5dU, 0x2cU, 0x6aU, 0xc9U, 0x0bU };
	int ret, r;

	ret = i2c_write_delay(fd, 0x51U, cmd, (uint16_t)sizeof(cmd), 200000U);
	if (ret)
		return ret;
	for (r = 0x7b; r <= 0x7e && !ret; r++)
		ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)r, 0xffU, 3000U);
	return ret;
}

static bool gn28l96_detect_chip_name(int fd, char *out, size_t out_sz,
				    uint8_t *saved_page)
{
	uint8_t raw[8] = { 0 };
	size_t i, pos = 0;
	int ret, restore_ret;

	snprintf(out, out_sz, "GN28L96");
	if (i2c_reg_read(fd, 0x51U, 0x7fU, saved_page, 1U) != 0)
		return false;
	ret = gn28l96_select_page(fd, 0xffU, 5000U);
	if (!ret)
		ret = i2c_reg_read(fd, 0x51U, 0x80U, raw, 7U);
	restore_ret = gn28l96_select_page(fd, *saved_page, 5000U);
	if (ret || restore_ret)
		return false;

	for (i = 0; i < 7U && pos + 1U < out_sz; i++) {
		if (raw[i] >= 0x21U && raw[i] <= 0x7eU)
			out[pos++] = (char)raw[i];
	}
	if (pos != 7U) {
		snprintf(out, out_sz, "GN28L96");
		return false;
	}
	out[pos] = '\0';
	return true;
}

static bool gn28l97_luts_match(int fd, const uint8_t blob[1024])
{
	uint8_t bias[8], apd[4];

	return gn28l96_select_page(fd, 0x82U, 5000U) == 0 &&
	       i2c_reg_read(fd, 0x51U, 0x80U, bias, sizeof(bias)) == 0 &&
	       memcmp(bias, blob + 0x300, sizeof(bias)) == 0 &&
	       gn28l96_select_page(fd, 0x83U, 5000U) == 0 &&
	       i2c_reg_read(fd, 0x51U, 0xc0U, apd, sizeof(apd)) == 0 &&
	       memcmp(apd, blob + 0x3c0, sizeof(apd)) == 0;
}

static bool gn28l96_blob_matches(int fd, const uint8_t blob[1024],
				 bool is_gn28l97)
{
	uint8_t p80[48], p81[9], a2_60[10];

	if (!gn28l97_luts_match(fd, blob))
		return false;
	/*
	 * On GN28L97, Page 0x80 0x8e..0x99 hold live closed-loop DAC values
	 * (e.g. 0x92..0x93), 0xa1 is forced to 0x00 by OEM init_GN25L95,
	 * 0xa6 reports live RX_LOS status (0x00 lit vs 0x01 dark), and
	 * 0xa7 is not reliably writable (always reads back 0). Compare only
	 * the static configuration slices so calibrated chips do not falsely
	 * mismatch and re-flash on every check, while keeping full 0xa7..0xaf
	 * verification on GN28L96.
	 */
	if (gn28l96_select_page(fd, 0x80U, 5000U) != 0 ||
	    i2c_reg_read(fd, 0x51U, 0x80U, p80, sizeof(p80)) != 0 ||
	    memcmp(p80 + 0x00, blob + 0x200, 14U) != 0 ||
	    memcmp(p80 + 0x1a, blob + 0x21a, 7U) != 0 ||
	    memcmp(p80 + 0x22, blob + 0x222, 4U) != 0 ||
	    (is_gn28l97 ? memcmp(p80 + 0x28, blob + 0x228, 8U) != 0 :
			  memcmp(p80 + 0x27, blob + 0x227, 9U) != 0))
		return false;
	if (gn28l96_select_page(fd, 0x81U, 5000U) != 0 ||
	    i2c_reg_read(fd, 0x51U, 0x8cU, p81, sizeof(p81)) != 0 ||
	    memcmp(p81, blob + 0x28c, sizeof(p81)) != 0)
		return false;
	if (gn28l96_select_page(fd, 0x00U, 5000U) != 0 ||
	    i2c_reg_read(fd, 0x51U, 0x60U, a2_60, sizeof(a2_60)) != 0)
		return false;
	/* Reject dark-TX (-40 dBm / 0x0000) or dead Temp/Vcc even if marker==0x6a */
	if ((a2_60[0] | a2_60[1] | a2_60[2] | a2_60[3]) == 0U ||
	    (a2_60[6] | a2_60[7]) == 0U)
		return false;
	return true;
}
#endif

/*
 * Program F7005MV3 / homologous Semtech GN28L96 / GN28L97 / GN25L95 binary
 * BOSA calibration image per OEM GN28L96.ko (init_GN25L95 @ 0x149c):
 *  - Accepts 1,028 B (1,024 B payload + IEEE 802.3 CRC32_LE) or 1,024 B
 *    default fallback (bobdefault_*.bin / BOB_GN28L96_*.bin).
 *  - Tolerates 0x50 NACK on EEPROM-less GN28L96/GN28L97 BOSAs.
 *  - Unpacks Pages 0x82..0x86 LUTs, A2 Lower, Page 0x81, Page 0x80 (+0xa1=0),
 *    and Page 0x00 Upper in exact OEM sequence with 200 ms 0x6e BIT(6) pulse,
 *    0x81:0x88=0x6a calibration marker, and 0x81:0x8d=0x01 MCU enable.
 */
static void fill_bin_calib_res(struct zte_pon_bin_calib_res *res,
			       const char *chip, bool already, uint32_t wrote,
			       const uint8_t apd_head[4],
			       const uint8_t a2_60[10])
{
	if (!res)
		return;
	memset(res, 0, sizeof(*res));
	snprintf(res->chip, sizeof(res->chip), "%s",
		 chip && *chip ? chip : "GN28L96");
	res->already_calibrated = already;
	res->wrote = wrote;
	if (apd_head)
		memcpy(res->apd_head, apd_head, 4U);
	if (a2_60)
		memcpy(res->a2_60, a2_60, 10U);
}

static int cmd_calibrate_bin_ex(const char *blob_path, int bus, bool force,
				struct zte_pon_bin_calib_res *res_out)
{
	uint8_t blob[1029];
	uint32_t expected_crc = 0, actual_crc;
	bool gn28l97_blob;
	FILE *fp;
	size_t nread;

	if (res_out)
		memset(res_out, 0, sizeof(*res_out));

	if (!blob_path || !*blob_path) {
		fprintf(stderr, "zte-ponctl: calibrate-bin requires <blob_path> [bus]\n");
		return 1;
	}
	fp = fopen(blob_path, "rb");
	if (!fp) {
		fprintf(stderr, "zte-ponctl: cannot open %s: %s\n",
			blob_path, strerror(errno));
		return 1;
	}
	nread = fread(blob, 1, sizeof(blob), fp);
	fclose(fp);
	if (nread != 1028U && nread != 1024U) {
		fprintf(stderr,
			"zte-ponctl: invalid BOSA blob size %zu (expected 1028 or 1024)\n",
			nread);
		return 1;
	}

	actual_crc = ieee_crc32_le(blob, 1024U);
	gn28l97_blob = memcmp(blob + 0x28, "GN28L97", 7U) == 0;
	if (nread == 1028U) {
		expected_crc = (uint32_t)blob[1024] |
			       ((uint32_t)blob[1025] << 8) |
			       ((uint32_t)blob[1026] << 16) |
			       ((uint32_t)blob[1027] << 24);
		if (actual_crc != expected_crc) {
			fprintf(stderr,
				"zte-ponctl: BOSA blob CRC32 mismatch (got 0x%08x, expected 0x%08x)\n",
				actual_crc, expected_crc);
			return 1;
		}
	}
	if (bus < 0) {
		if (!gn28l97_blob && is_gn25l95_blob(blob_path, blob))
			bus = zte_find_gpon_i2c_bus();
		if (bus < 0)
			bus = zte_find_pon_i2c_bus();
		if (bus < 0)
			bus = 0;
	}
	if (gn28l97_blob && res_out)
		snprintf(res_out->chip, sizeof(res_out->chip), "GN28L97");

	if (!gn28l97_blob && is_gn25l95_blob(blob_path, blob)) {
#ifdef __linux__
		char i2c_dev[32];
		int fd, ret = 0, r;
		unsigned int wrote = 0;
		bool a0_present = false, is_eeprom = false, cml_healed = false;
		uint8_t chip_rev = 0, marker = 0, probe_a0 = 0, saved_c4 = 0, a1 = 0;
		uint8_t reg_c0 = 0, cml_bf = 0;
		uint8_t a2_60[10] = { 0 };
		uint8_t apd_head[4] = { 0 };

		snprintf(i2c_dev, sizeof(i2c_dev), "/dev/i2c-%d", bus);
		fd = open(i2c_dev, O_RDWR | O_CLOEXEC);
		if (fd < 0) {
			fprintf(stderr, "zte-ponctl: open %s failed: %s\n",
				i2c_dev, strerror(errno));
			return 1;
		}

		/* Unlock GN25L95 password registers (0x7b..0x7e = 0xff) */
		for (r = 0x7b; r <= 0x7e && !ret; r++)
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)r,
						  0xffU, 3000U);
		if (!ret)
			ret = gn28l96_select_page(fd, 0x02U, 5000U);
		if (!ret && i2c_reg_read(fd, 0x51U, 0xd1U, &chip_rev, 1U) == 0 &&
		    chip_rev <= 0xa2U) {
			fprintf(stderr,
				"zte-ponctl: GN25L95 signature check failed on %s (0x02:0xd1=0x%02x <= 0xa2)\n",
				i2c_dev, chip_rev);
			close(fd);
			return 1;
		}

		/*
		 * Self-heal TX+RX CML output stage (0x02:0xbf) if left in optpower
		 * deep-sleep (0x0c): clear 0xc7=0x00 first so Page 0x02 unlocks.
		 */
		if (!ret && i2c_reg_read(fd, 0x51U, 0xbfU, &cml_bf, 1U) == 0 &&
		    (cml_bf & 0x0fU) != (blob[0x23f] & 0x0fU)) {
			(void)i2c_write_reg_delay(fd, 0x51U, 0xc7U, 0x00U, 5000U);
			(void)i2c_write_reg_delay(fd, 0x51U, 0xbfU,
						  blob[0x23f], 5000U);
			cml_healed = true;
		}
		if (!ret && i2c_reg_read(fd, 0x51U, 0xc0U, &reg_c0, 1U) == 0)
			is_eeprom = (reg_c0 & 0x01U) != 0U;

		/*
		 * OEM GN25L95.ko (init_module @ 0x2418) skips table programming when
		 * 0x02:0xc0 BIT(0) (is_with_eeprom) is set. In host-loaded RAM mode,
		 * verify 0x02:0xa0 == 0x6a, static CDR/LOS slice 0x02:0xb8..0xbd,
		 * and static Page 0x04 Bias LUT & Page 0x05 Mod LUT heads (avoiding
		 * dynamic temperature-tracked DAC registers 0xa2..0xaf).
		 */
		if (!ret && !force && !cml_healed) {
			bool already_ok = is_eeprom;

			if (!already_ok &&
			    i2c_reg_read(fd, 0x51U, 0xa0U, &marker, 1U) == 0 &&
			    marker == 0x6aU) {
				uint8_t cfg_b8[6] = { 0 }, cfg_d8[8] = { 0 };
				uint8_t lut4[8] = { 0 }, lut5[8] = { 0 };
				bool static_ok = true;

				if (i2c_reg_read_bytewise(fd, 0x51U, 0xb8U,
							  cfg_b8, sizeof(cfg_b8)) == 0) {
					for (r = 0x38; r <= 0x3d; r++) {
						uint8_t m = gn25l95_table2_mask[r];

						if (m && ((cfg_b8[r - 0x38] & m) !=
							  (blob[0x200 + r] & m))) {
							static_ok = false;
							break;
						}
					}
				} else {
					static_ok = false;
				}
				if (static_ok) {
					if (i2c_reg_read_bytewise(fd, 0x51U, 0xd8U,
								  cfg_d8, sizeof(cfg_d8)) == 0) {
						for (r = 0x58; r <= 0x5f; r++) {
							uint8_t m = gn25l95_table2_mask[r];

							if (m && ((cfg_d8[r - 0x58] & m) !=
								  (blob[0x200 + r] & m))) {
								static_ok = false;
								break;
							}
						}
					} else {
						static_ok = false;
					}
				}
				if (static_ok &&
				    (gn28l96_select_page(fd, 0x04U, 5000U) != 0 ||
				     i2c_reg_read_bytewise(fd, 0x51U, 0x80U,
							   lut4, sizeof(lut4)) != 0 ||
				     memcmp(lut4, blob + 0x280, sizeof(lut4)) != 0 ||
				     gn28l96_select_page(fd, 0x05U, 5000U) != 0 ||
				     i2c_reg_read_bytewise(fd, 0x51U, 0x80U,
							   lut5, sizeof(lut5)) != 0 ||
				     memcmp(lut5, blob + 0x300, sizeof(lut5)) != 0))
					static_ok = false;
				already_ok = static_ok;
			}

			if (already_ok) {
				(void)gn28l96_select_page(fd, 0x02U, 5000U);
				(void)i2c_write_reg_delay(fd, 0x51U, 0xc7U, 0x03U, 10000U);
				if (gn28l96_select_page(fd, 0x06U, 5000U) == 0)
					(void)i2c_reg_read_bytewise(fd, 0x51U, 0xc0U,
								    apd_head, sizeof(apd_head));
				if ((apd_head[0] & apd_head[1] &
				     apd_head[2] & apd_head[3]) == 0xffU &&
				    gn28l96_select_page(fd, 0x04U, 5000U) == 0)
					(void)i2c_reg_read_bytewise(fd, 0x51U, 0x80U,
								    apd_head, sizeof(apd_head));
				(void)gn28l96_select_page(fd, 0x00U, 5000U);
				(void)i2c_reg_read_bytewise(fd, 0x51U, 0x60U, a2_60, sizeof(a2_60));
				if (zte_find_gpon_i2c_bus() == bus) {
					struct zte_pon_info pinfo;
					bool keep_tx = false;
					int pfd = open(ZTE_PON_DEV_PATH, O_RDONLY | O_CLOEXEC);
					uint8_t cur6e = 0;

					if (pfd >= 0) {
						memset(&pinfo, 0, sizeof(pinfo));
						if (ioctl(pfd, ZTE_PON_IOC_GET_INFO, &pinfo) == 0)
							keep_tx = pinfo.initialized &&
								  zte_mode_uses_aux_bob((int)pinfo.pon_mode) &&
								  pinfo.tx_enabled;
						close(pfd);
					}
					if (i2c_reg_read(fd, 0x51U, 0x6eU, &cur6e, 1U) == 0) {
						uint8_t want6e = keep_tx ?
							(uint8_t)(cur6e & ~0x40U) :
							(uint8_t)(cur6e | 0x40U);
						if (want6e != cur6e)
							(void)i2c_write_reg_delay(fd, 0x51U, 0x6eU,
										  want6e, 3000U);
					}
				}
				close(fd);
				fill_bin_calib_res(res_out, "GN25L95", true,
						   is_eeprom ? 0U : gn25l95_count_a2_writes(),
						   apd_head, a2_60);
				printf("calib_status=already_calibrated\ncalib_bus=%d\n"
				       "calib_chip=GN25L95\ncalib_crc32=0x%08x\ncalib_bytes=%u\n"
				       "apd_lut_head=0x%02x 0x%02x 0x%02x 0x%02x\n"
				       "calib_a2_60=0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x\n",
				       bus, actual_crc,
				       is_eeprom ? 0U : gn25l95_count_a2_writes(),
				       apd_head[0], apd_head[1], apd_head[2], apd_head[3],
				       a2_60[0], a2_60[1], a2_60[2], a2_60[3], a2_60[4],
				       a2_60[5], a2_60[6], a2_60[7], a2_60[8], a2_60[9]);
				return 0;
			}
		}

		/* Unlock Page 0x02 closed-loop lock (0xc7 = 0x00) before table writes */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x02U, 5000U);
		if (!ret)
			ret = i2c_write_reg_delay(fd, 0x51U, 0xc7U, 0x00U, 10000U);

		/* 1. Optional A0h (0x50:0x00..0xff); skip NACK or identical 256B EEPROM */
		if (!ret && i2c_reg_read(fd, 0x50U, 0x00U, &probe_a0, 1U) == 0) {
			uint8_t cur_a0[256];
			bool need_a0 = true;

			a0_present = true;
			if (!force &&
			    i2c_reg_read_bytewise(fd, 0x50U, 0x00U,
						  cur_a0, sizeof(cur_a0)) == 0 &&
			    memcmp(cur_a0, blob, sizeof(cur_a0)) == 0)
				need_a0 = false;
			if (need_a0) {
				for (r = 0; r < 256 && !ret; r++) {
					ret = i2c_write_reg_delay(fd, 0x50U, (uint8_t)r,
								  blob[r], 10000U);
					if (!ret)
						wrote++;
				}
			}
		}

		/* 2. Table 0x04 (128 B <- blob[0x280..0x2ff]) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x04U, 5000U);
		for (r = 0; r < 128 && !ret; r++) {
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)(0x80 + r),
						  blob[0x280 + r], 3000U);
			if (!ret)
				wrote++;
		}

		/* 3. Table 0x05 (128 B <- blob[0x300..0x37f]) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x05U, 5000U);
		for (r = 0; r < 128 && !ret; r++) {
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)(0x80 + r),
						  blob[0x300 + r], 3000U);
			if (!ret)
				wrote++;
		}

		/* 4. Table 0x06 (128 B <- blob[0x380..0x3ff]) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x06U, 5000U);
		for (r = 0; r < 128 && !ret; r++) {
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)(0x80 + r),
						  blob[0x380 + r], 3000U);
			if (!ret)
				wrote++;
		}
		if (!ret) {
			(void)i2c_reg_read_bytewise(fd, 0x51U, 0xc0U,
						    apd_head, sizeof(apd_head));
			if ((apd_head[0] & apd_head[1] &
			     apd_head[2] & apd_head[3]) == 0xffU &&
			    gn28l96_select_page(fd, 0x04U, 5000U) == 0)
				(void)i2c_reg_read_bytewise(fd, 0x51U, 0x80U,
							    apd_head, sizeof(apd_head));
		}

		/* 5. A2 Lower (Page 0x02, save/clear/restore 0xc4, 113 B) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x02U, 5000U);
		if (!ret) {
			(void)i2c_reg_read(fd, 0x51U, 0xc4U, &saved_c4, 1U);
			usleep(5000U);
			ret = i2c_write_reg_delay(fd, 0x51U, 0xc4U, 0x00U, 3000U);
		}
		for (r = 0x00; r <= 0x7f && !ret; r++) {
			uint8_t v = blob[0x100 + r];

			if (!gn25l95_a2_lower_mask[r])
				continue;
			if (r == 0x6e)
				v &= 0x40U;
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)r, v, 3000U);
			if (!ret)
				wrote++;
		}
		if (!ret)
			ret = i2c_write_reg_delay(fd, 0x51U, 0xc4U, saved_c4, 3000U);

		/* 6. Table 0x02 (Page 0x02, 0x80..0xff <- blob[0x200..0x27f], hold 0xc7=0) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x02U, 5000U);
		for (r = 0; r < 128 && !ret; r++) {
			uint8_t v = blob[0x200 + r];

			if (!gn25l95_table2_mask[r])
				continue;
			/* Hold 0xc7[1:0] at 0 until Step 8 final commit */
			if (r == 0x47)
				v &= (uint8_t)~0x03U;
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)(0x80 + r),
						  v, 3000U);
			if (!ret)
				wrote++;
		}

		/* 7. Table 0x00 (Page 0x00, 0x80..0xff <- blob[0x180..0x1ff], 124 B) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x00U, 5000U);
		for (r = 0; r < 128 && !ret; r++) {
			if (!gn25l95_a2_upper_mask[r])
				continue;
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)(0x80 + r),
						  blob[0x180 + r], 3000U);
			if (!ret)
				wrote++;
		}

		/* 8. OEM GN25L95.ko commit: 200 ms 0x6e BIT(6) pulse, 0x02:0xa0=0x6a, 0xc7=0x03 */
		if (!ret) {
			uint8_t cur6e = 0;

			(void)i2c_reg_read(fd, 0x51U, 0x6eU, &cur6e, 1U);
			ret = i2c_write_reg_delay(fd, 0x51U, 0x6eU,
						  (uint8_t)(cur6e | 0x40U), 3000U);
			if (!ret) {
				usleep(200000U);
				ret = i2c_write_reg_delay(fd, 0x51U, 0x6eU,
							  (uint8_t)(cur6e & ~0x40U),
							  3000U);
			}
		}
		if (!ret)
			ret = gn28l96_select_page(fd, 0x02U, 5000U);
		if (!ret)
			ret = i2c_write_reg_delay(fd, 0x51U, 0xa0U, 0x6aU, 5000U);
		if (!ret && i2c_reg_read(fd, 0x51U, 0xa1U, &a1, 1U) == 0 &&
		    (a1 & 0x20U))
			(void)i2c_write_reg_delay(fd, 0x51U, 0xa1U,
						  (uint8_t)(a1 & ~0x20U), 5000U);
		if (!ret)
			ret = i2c_write_reg_delay(fd, 0x51U, 0xc7U, 0x03U, 10000U);
		if (!ret)
			ret = gn28l96_select_page(fd, 0x00U, 10000U);
		if (!ret) {
			usleep(50000U);
			(void)i2c_reg_read_bytewise(fd, 0x51U, 0x60U, a2_60, sizeof(a2_60));
			if (zte_find_gpon_i2c_bus() == bus) {
				struct zte_pon_info pinfo;
				bool keep_tx = false;
				int pfd = open(ZTE_PON_DEV_PATH, O_RDONLY | O_CLOEXEC);
				uint8_t cur6e = 0;

				if (pfd >= 0) {
					memset(&pinfo, 0, sizeof(pinfo));
					if (ioctl(pfd, ZTE_PON_IOC_GET_INFO, &pinfo) == 0)
						keep_tx = pinfo.initialized &&
							  zte_mode_uses_aux_bob((int)pinfo.pon_mode) &&
							  pinfo.tx_enabled;
					close(pfd);
				}
				if (i2c_reg_read(fd, 0x51U, 0x6eU, &cur6e, 1U) == 0) {
					uint8_t want6e = keep_tx ?
						(uint8_t)(cur6e & ~0x40U) :
						(uint8_t)(cur6e | 0x40U);
					if (want6e != cur6e)
						(void)i2c_write_reg_delay(fd, 0x51U, 0x6eU,
									  want6e, 3000U);
				}
			}
		}

		close(fd);
		if (ret) {
			fprintf(stderr, "zte-ponctl: GN25L95 binary I2C write failed: %s\n",
				strerror(-ret));
			return 1;
		}

		fill_bin_calib_res(res_out, "GN25L95", false, wrote,
				   apd_head, a2_60);
		printf("calib_status=applied\ncalib_bus=%d\ncalib_chip=GN25L95\n"
		       "calib_a0_eeprom=%u\ncalib_crc32=0x%08x\ncalib_bytes=%u\n"
		       "apd_lut_head=0x%02x 0x%02x 0x%02x 0x%02x\n"
		       "calib_a2_60=0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x\n",
		       bus, a0_present ? 1U : 0U, actual_crc, wrote,
		       apd_head[0], apd_head[1], apd_head[2], apd_head[3],
		       a2_60[0], a2_60[1], a2_60[2], a2_60[3], a2_60[4],
		       a2_60[5], a2_60[6], a2_60[7], a2_60[8], a2_60[9]);
		return 0;
#else
		(void)force;
		{
			const uint8_t *lut_head =
				((blob[0x3c0] & blob[0x3c1] &
				  blob[0x3c2] & blob[0x3c3]) == 0xffU) ?
				&blob[0x280] : &blob[0x3c0];

			fill_bin_calib_res(res_out, "GN25L95", false,
					   gn25l95_count_a2_writes(),
					   lut_head, NULL);
			printf("calib_status=verified-host\ncalib_bus=%d\ncalib_chip=GN25L95\n"
			       "calib_crc32=0x%08x\ncalib_bytes=%u\n"
			       "apd_lut_head=0x%02x 0x%02x 0x%02x 0x%02x\n",
			       bus, actual_crc, gn25l95_count_a2_writes(),
			       lut_head[0], lut_head[1], lut_head[2], lut_head[3]);
		}
		return 0;
#endif
	}

	if (!gn28l97_blob && is_gn28l95_blob(blob_path, blob)) {
#ifdef __linux__
		char i2c_dev[32];
		int fd, ret = 0, r;
		unsigned int wrote = 0;
		bool a0_present = false, is_eeprom = false, cml_healed = false;
		uint8_t marker = 0, probe_a0 = 0, saved_c4 = 0, reg_c7 = 0, cml_b6 = 0;
		uint8_t a2_60[10] = { 0 };
		uint8_t apd_head[4] = { 0 };

		snprintf(i2c_dev, sizeof(i2c_dev), "/dev/i2c-%d", bus);
		fd = open(i2c_dev, O_RDWR | O_CLOEXEC);
		if (fd < 0) {
			fprintf(stderr, "zte-ponctl: open %s failed: %s\n",
				i2c_dev, strerror(errno));
			return 1;
		}

		/* Unlock GN28L95 password registers (0x7b..0x7e = 0xff) */
		for (r = 0x7b; r <= 0x7e && !ret; r++)
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)r,
						  0xffU, 3000U);
		if (!ret)
			ret = gn28l96_select_page(fd, 0x02U, 5000U);

		/*
		 * Detect TX+RX CML output stage (0x02:0xb6) left in optpower
		 * deep-sleep (0x0c); force clean soft-reset + full reprogram
		 * instead of clearing 0xc2=0 on a live chip.
		 */
		if (!ret && i2c_reg_read(fd, 0x51U, 0xb6U, &cml_b6, 1U) == 0 &&
		    (cml_b6 & 0x0fU) != (blob[0x236] & 0x0fU))
			cml_healed = true;
		if (!ret && i2c_reg_read(fd, 0x51U, 0xc7U, &reg_c7, 1U) == 0)
			is_eeprom = (reg_c7 & 0x01U) != 0U;

		/*
		 * OEM GN28L95.ko (init_module @ 0x2ca8) skips table programming when
		 * 0x02:0xc7 BIT(0) (is_with_eeprom) is set. In host-loaded RAM mode,
		 * verify 0x02:0x88 == 0x6a, static burst/CDR slice 0x02:0xa8..0xb3
		 * (distinguishes GPON vs EPON without dynamic temperature DACs 0x90..0x99),
		 * and static Page 0x05 Mod LUT & Page 0x06 APD LUT heads.
		 */
		if (!ret && !force && !cml_healed) {
			bool already_ok = is_eeprom;

			if (!already_ok &&
			    i2c_reg_read(fd, 0x51U, 0x88U, &marker, 1U) == 0 &&
			    marker == 0x6aU) {
				uint8_t mode_sig[12] = { 0 }, cfg_d8[8] = { 0 };
				uint8_t lut5[8] = { 0 }, lut6[8] = { 0 };
				bool static_ok = true;

				if (i2c_reg_read(fd, 0x51U, 0xa8U, mode_sig,
						 sizeof(mode_sig)) == 0) {
					/*
					 * 0xa8..0xb2 are static mode/burst/APD cfg;
					 * 0xb3 (mode_sig[11]) is live temp-tracked
					 * APD DAC — only reject clamped 0xc0 fault.
					 */
					for (r = 0x28; r <= 0x32; r++) {
						uint8_t m = gn28l95_table2_mask[r];

						if (m && ((mode_sig[r - 0x28] & m) !=
							  (blob[0x200 + r] & m))) {
							static_ok = false;
							break;
						}
					}
					if (mode_sig[11] == 0xc0U)
						static_ok = false;
				} else {
					static_ok = false;
				}
				if (static_ok) {
					if (i2c_reg_read(fd, 0x51U, 0xd8U, cfg_d8,
							 sizeof(cfg_d8)) == 0) {
						for (r = 0x58; r <= 0x5f; r++) {
							uint8_t m = gn28l95_table2_mask[r];

							if (m && ((cfg_d8[r - 0x58] & m) !=
								  (blob[0x200 + r] & m))) {
								static_ok = false;
								break;
							}
						}
					} else {
						static_ok = false;
					}
				}
				if (static_ok &&
				    (gn28l96_select_page(fd, 0x05U, 5000U) != 0 ||
				     i2c_reg_read(fd, 0x51U, 0x80U,
						  lut5, sizeof(lut5)) != 0 ||
				     memcmp(lut5, blob + 0x300, sizeof(lut5)) != 0 ||
				     gn28l96_select_page(fd, 0x06U, 5000U) != 0 ||
				     i2c_reg_read(fd, 0x51U, 0xc0U,
						  lut6, sizeof(lut6)) != 0 ||
				     memcmp(lut6, blob + 0x3c0, sizeof(lut6)) != 0))
					static_ok = false;
				already_ok = static_ok;
			}

			if (already_ok) {
				uint8_t cur6e = 0;

				(void)gn28l96_select_page(fd, 0x02U, 5000U);
				(void)i2c_write_reg_delay(fd, 0x51U, 0xc2U, 0x01U, 10000U);
				if (gn28l96_select_page(fd, 0x06U, 5000U) == 0)
					(void)i2c_reg_read(fd, 0x51U, 0xc0U,
							   apd_head, sizeof(apd_head));
				(void)gn28l96_select_page(fd, 0x00U, 5000U);
				if (i2c_reg_read(fd, 0x51U, 0x6eU, &cur6e, 1U) == 0 &&
				    (cur6e & 0x40U))
					(void)i2c_write_reg_delay(fd, 0x51U, 0x6eU,
								  (uint8_t)(cur6e & ~0x40U),
								  3000U);
				(void)i2c_reg_read(fd, 0x51U, 0x60U, a2_60, sizeof(a2_60));
				close(fd);
				fill_bin_calib_res(res_out, "GN28L95", true,
						   is_eeprom ? 0U : gn28l95_count_a2_writes(),
						   apd_head, a2_60);
				printf("calib_status=already_calibrated\ncalib_bus=%d\n"
				       "calib_chip=GN28L95\ncalib_crc32=0x%08x\ncalib_bytes=%u\n"
				       "apd_lut_head=0x%02x 0x%02x 0x%02x 0x%02x\n"
				       "calib_a2_60=0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x\n",
				       bus, actual_crc,
				       is_eeprom ? 0U : gn28l95_count_a2_writes(),
				       apd_head[0], apd_head[1], apd_head[2], apd_head[3],
				       a2_60[0], a2_60[1], a2_60[2], a2_60[3], a2_60[4],
				       a2_60[5], a2_60[6], a2_60[7], a2_60[8], a2_60[9]);
				return 0;
			}
		}

		/*
		 * NEVER clear I2c_mod (0x02:0xc2 = 0x00) on a live/initialized
		 * GN28L95 (rev 0xa1) before reprogramming tables: doing so
		 * while 0x88==0x6a latches the APD DAC at 0xb3=0xc0 (-13 dB
		 * RX loss). Issue Semtech soft-reset whenever re-programming a
		 * warm, clamped, or forced chip so loading always begins from
		 * clean POR defaults (0x88=0x00, 0xc2=0x00, 0xb3=0x00).
		 */
		if (!ret) {
			uint8_t cur_c2 = 0, cur_88 = 0, cur_b3 = 0;

			ret = gn28l96_select_page(fd, 0x02U, 5000U);
			if (!ret) {
				(void)i2c_reg_read(fd, 0x51U, 0x88U, &cur_88, 1U);
				(void)i2c_reg_read(fd, 0x51U, 0xc2U, &cur_c2, 1U);
				(void)i2c_reg_read(fd, 0x51U, 0xb3U, &cur_b3, 1U);
				if (force || cml_healed || cur_88 == 0x6aU ||
				    (cur_c2 & 0x01U) || cur_b3 == 0xc0U)
					ret = gn28l95_soft_reset(fd);
			}
		}

		/* 1. Optional A0h (0x50:0x00..0xff); skip NACK or identical 256B EEPROM */
		if (!ret && i2c_reg_read(fd, 0x50U, 0x00U, &probe_a0, 1U) == 0) {
			uint8_t cur_a0[256];
			bool need_a0 = true;

			a0_present = true;
			if (!force &&
			    i2c_reg_read(fd, 0x50U, 0x00U,
					 cur_a0, sizeof(cur_a0)) == 0 &&
			    memcmp(cur_a0, blob, sizeof(cur_a0)) == 0)
				need_a0 = false;
			if (need_a0) {
				for (r = 0; r < 256 && !ret; r++) {
					ret = i2c_write_reg_delay(fd, 0x50U, (uint8_t)r,
								  blob[r], 10000U);
					if (!ret)
						wrote++;
				}
			}
		}

		/* 2. Table 0x04 (128 B <- blob[0x280..0x2ff], all 0xff) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x04U, 5000U);
		for (r = 0; r < 128 && !ret; r++) {
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)(0x80 + r),
						  blob[0x280 + r], 3000U);
			if (!ret)
				wrote++;
		}

		/* 3. Table 0x05 (128 B <- blob[0x300..0x37f], mask {ff,c0} all non-zero) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x05U, 5000U);
		for (r = 0; r < 128 && !ret; r++) {
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)(0x80 + r),
						  blob[0x300 + r], 3000U);
			if (!ret)
				wrote++;
		}

		/* 4. Table 0x06 (128 B <- blob[0x380..0x3ff], all non-zero) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x06U, 5000U);
		for (r = 0; r < 128 && !ret; r++) {
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)(0x80 + r),
						  blob[0x380 + r], 3000U);
			if (!ret)
				wrote++;
		}
		if (!ret)
			(void)i2c_reg_read(fd, 0x51U, 0xc0U,
					   apd_head, sizeof(apd_head));

		/* 5. Table 0x07 (64 odd B <- blob[0x300 + r], mask {00,3f}) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x07U, 5000U);
		for (r = 1; r < 128 && !ret; r += 2) {
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)(0x80 + r),
						  blob[0x300 + r], 3000U);
			if (!ret)
				wrote++;
		}

		/* 6. Table 0x08 (64 odd B <- blob[0x280 + r], mask {00,3f}) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x08U, 5000U);
		for (r = 1; r < 128 && !ret; r += 2) {
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)(0x80 + r),
						  blob[0x280 + r], 3000U);
			if (!ret)
				wrote++;
		}

		/* 7. Table 0x09 (6 B <- blob[0x238..0x23d]) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x09U, 5000U);
		for (r = 0; r < 6 && !ret; r++) {
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)(0x80 + r),
						  blob[0x238 + r], 3000U);
			if (!ret)
				wrote++;
		}

		/* 8. Table 0x0a (32 odd B at 0xc1..0xff <- blob[0x380 + r]) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x0aU, 5000U);
		for (r = 65; r < 128 && !ret; r += 2) {
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)(0x80 + r),
						  blob[0x380 + r], 3000U);
			if (!ret)
				wrote++;
		}

		/* 9. A2 Lower (Page 0x02, save/clear/restore 0xc4, 104 B) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x02U, 5000U);
		if (!ret) {
			(void)i2c_reg_read(fd, 0x51U, 0xc4U, &saved_c4, 1U);
			usleep(5000U);
			ret = i2c_write_reg_delay(fd, 0x51U, 0xc4U, 0x00U, 3000U);
		}
		for (r = 0x00; r <= 0x7f && !ret; r++) {
			uint8_t v = blob[0x100 + r];

			if (!gn28l95_a2_lower_mask[r])
				continue;
			if (r == 0x6e)
				v &= 0x40U;
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)r, v, 3000U);
			if (!ret)
				wrote++;
		}
		if (!ret)
			ret = i2c_write_reg_delay(fd, 0x51U, 0xc4U, saved_c4, 3000U);

		/*
		 * 10. Table 0x02 (Page 0x02, 0x80..0xff <- blob[0x200..0x27f]).
		 * Match OEM GN28L95.ko (init_GN25L95 @ 0x24f8) verbatim: write
		 * blob[0x242] (0x02:0xc2 = I2c_mod) in-place BEFORE Step 11
		 * commit (0x94=0x45, 0x6e pulse, 0x88=0x6a). Holding 0xc2=0
		 * across 0x88=0x6a latches GN28L95 (0xa1) APD into 0xc000 clamp
		 * (~13 dB RX loss) until full 12V power-cycle!
		 */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x02U, 5000U);
		for (r = 0; r < 128 && !ret; r++) {
			uint8_t v = blob[0x200 + r];

			if (!gn28l95_table2_mask[r])
				continue;
			/*
			 * Ensure I2c_mod (0xc2 BIT(0)) is active BEFORE Step 11
			 * writes 0x88=0x6a (even on fallback blobs with c2=0),
			 * and clear RAM-mode Flash-sync BIT(5) in 0x8f upfront
			 * so we never toggle 0xc2=0 after 0x88=0x6a.
			 */
			if (r == 0x0f && !is_eeprom)
				v &= (uint8_t)~0x20U;
			if (r == 0x42)
				v |= 0x01U;
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)(0x80 + r),
						  v, 3000U);
			if (!ret)
				wrote++;
		}

		/*
		 * 11. OEM GN28L95.ko post-calibration commit (init_GN25L95 @ 0x1994
		 * + init_module @ 0x2d84..0x2ef4): 0x94=0x45, 200 ms 0x6e BIT(6)
		 * pulse, 0x02:0x88=0x6a, clear 0x02:0x8f BIT(5) if set, ensure
		 * I2c_mod 0x02:0xc2=0x01, park Page 0x00, and clear Soft_TX_DIS.
		 */
		if (!ret)
			ret = i2c_write_reg_delay(fd, 0x51U, 0x94U, 0x45U, 3000U);
		if (!ret) {
			uint8_t cur6e = 0;

			(void)i2c_reg_read(fd, 0x51U, 0x6eU, &cur6e, 1U);
			ret = i2c_write_reg_delay(fd, 0x51U, 0x6eU,
						  (uint8_t)(cur6e | 0x40U), 3000U);
			if (!ret) {
				usleep(200000U);
				ret = i2c_write_reg_delay(fd, 0x51U, 0x6eU,
							  (uint8_t)(cur6e & ~0x40U),
							  3000U);
			}
		}
		if (!ret)
			ret = gn28l96_select_page(fd, 0x02U, 5000U);
		if (!ret)
			ret = i2c_write_reg_delay(fd, 0x51U, 0x88U, 0x6aU, 5000U);
		if (!ret) {
			uint8_t reg8f = 0;

			if (i2c_reg_read(fd, 0x51U, 0x8fU, &reg8f, 1U) == 0 &&
			    (reg8f & 0x20U)) {
				(void)i2c_write_reg_delay(fd, 0x51U, 0xc2U, 0x00U, 5000U);
				(void)i2c_write_reg_delay(fd, 0x51U, 0x8fU,
							  (uint8_t)(reg8f & ~0x20U), 5000U);
				(void)i2c_write_reg_delay(fd, 0x51U, 0xc2U, 0x01U, 10000U);
			}
		}
		if (!ret) {
			uint8_t cur_c2 = 0;

			if (i2c_reg_read(fd, 0x51U, 0xc2U, &cur_c2, 1U) != 0 ||
			    !(cur_c2 & 0x01U))
				ret = i2c_write_reg_delay(fd, 0x51U, 0xc2U,
							  0x01U, 10000U);
		}
		if (!ret)
			ret = gn28l96_select_page(fd, 0x00U, 10000U);
		if (!ret) {
			uint8_t cur6e = 0;

			if (i2c_reg_read(fd, 0x51U, 0x6eU, &cur6e, 1U) == 0 &&
			    (cur6e & 0x40U))
				(void)i2c_write_reg_delay(fd, 0x51U, 0x6eU,
							  (uint8_t)(cur6e & ~0x40U),
							  3000U);
			usleep(50000U);
			(void)i2c_reg_read(fd, 0x51U, 0x60U, a2_60, sizeof(a2_60));
		}

		close(fd);
		if (ret) {
			fprintf(stderr, "zte-ponctl: GN28L95 binary I2C write failed: %s\n",
				strerror(-ret));
			return 1;
		}

		fill_bin_calib_res(res_out, "GN28L95", false, wrote,
				   apd_head, a2_60);
		printf("calib_status=applied\ncalib_bus=%d\ncalib_chip=GN28L95\n"
		       "calib_a0_eeprom=%u\ncalib_crc32=0x%08x\ncalib_bytes=%u\n"
		       "apd_lut_head=0x%02x 0x%02x 0x%02x 0x%02x\n"
		       "calib_a2_60=0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x\n",
		       bus, a0_present ? 1U : 0U, actual_crc, wrote,
		       apd_head[0], apd_head[1], apd_head[2], apd_head[3],
		       a2_60[0], a2_60[1], a2_60[2], a2_60[3], a2_60[4],
		       a2_60[5], a2_60[6], a2_60[7], a2_60[8], a2_60[9]);
		return 0;
#else
		(void)force;
		fill_bin_calib_res(res_out, "GN28L95", false,
				   gn28l95_count_a2_writes(),
				   &blob[0x3c0], NULL);
		printf("calib_status=verified-host\ncalib_bus=%d\ncalib_chip=GN28L95\n"
		       "calib_crc32=0x%08x\ncalib_bytes=%u\n"
		       "apd_lut_head=0x%02x 0x%02x 0x%02x 0x%02x\n",
		       bus, actual_crc, gn28l95_count_a2_writes(),
		       blob[0x3c0], blob[0x3c1], blob[0x3c2], blob[0x3c3]);
		return 0;
#endif
	}

#ifdef __linux__
	{
		static const uint8_t unlock_seq[5] = {
			0x5dU, 0x2cU, 0x6aU, 0xc9U, 0x8bU,
		};
		char i2c_dev[32], chip_name[16];
		int fd, ret = 0, r;
		unsigned int wrote = 0;
		bool a0_present = false;
		uint8_t marker = 0, probe_a0 = 0;
		uint8_t saved_page;
		uint8_t a2_60[10] = { 0 };
		uint8_t apd_head[4] = { 0 };

		snprintf(i2c_dev, sizeof(i2c_dev), "/dev/i2c-%d", bus);
		fd = open(i2c_dev, O_RDWR | O_CLOEXEC);
		if (fd < 0) {
			fprintf(stderr, "zte-ponctl: open %s failed: %s\n",
				i2c_dev, strerror(errno));
			return 1;
		}

		bool chip_detected = gn28l96_detect_chip_name(fd, chip_name,
							   sizeof(chip_name),
							   &saved_page);
		bool is_gn28l97 = gn28l97_blob ||
				  (chip_detected && strcmp(chip_name, "GN28L97") == 0);
		if (gn28l97_blob && (!chip_detected || strcmp(chip_name, "GN28L97"))) {
			fprintf(stderr, "zte-ponctl: cannot verify GN28L97 optical chip on %s\n",
				i2c_dev);
			close(fd);
			return 1;
		}
		/*
		 * Mode- & dark-TX-aware idempotency guard for GN28L96 & GN28L97:
		 * Require Page 0x81 reg 0x88 == 0x6a AND matching Bias/APD/Page80/Page81
		 * target GPON/EPON parameters AND non-zero TX power (A2h 0x66..0x67).
		 */
		if (!force &&
		    gn28l96_select_page(fd, 0x81U, 5000U) == 0 &&
		    i2c_reg_read(fd, 0x51U, 0x88U, &marker, 1U) == 0 &&
		    marker == 0x6aU && gn28l96_blob_matches(fd, blob, is_gn28l97) &&
		    gn28l96_select_page(fd, 0x81U, 5000U) == 0 &&
		    i2c_write_reg_delay(fd, 0x51U, 0x8dU, 0x01U, 10000U) == 0) {
			if (gn28l96_select_page(fd, 0x83U, 5000U) == 0)
				(void)i2c_reg_read(fd, 0x51U, 0xc0U,
						   apd_head, sizeof(apd_head));
			(void)gn28l96_select_page(fd, 0x00U, 5000U);
			(void)i2c_reg_read(fd, 0x51U, 0x60U, a2_60, sizeof(a2_60));
			close(fd);
			fill_bin_calib_res(res_out, chip_name, true,
					   gn28l96_count_a2_writes(),
					   apd_head, a2_60);
			printf("calib_status=already_calibrated\ncalib_bus=%d\n"
			       "calib_chip=%s\ncalib_crc32=0x%08x\ncalib_bytes=%u\n"
			       "apd_lut_head=0x%02x 0x%02x 0x%02x 0x%02x\n"
			       "calib_a2_60=0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x\n",
			       bus, chip_name, actual_crc,
			       gn28l96_count_a2_writes(),
			       apd_head[0], apd_head[1], apd_head[2], apd_head[3],
			       a2_60[0], a2_60[1], a2_60[2], a2_60[3], a2_60[4],
			       a2_60[5], a2_60[6], a2_60[7], a2_60[8], a2_60[9]);
			return 0;
		}

		/* 1. Unlock password registers one-by-one (0x7b..0x7e = 0xff).
		 *    A single 5-byte burst write is unreliable on GN28L97 after
		 *    cold power-on/reset and can leave LUT writes ignored.
		 */
		if (is_gn28l97) {
			for (r = 0x7b; r <= 0x7e && !ret; r++)
				ret = i2c_write_reg_delay(fd, 0x51U,
							  (uint8_t)r,
							  0xffU, 3000U);
			if (!ret)
				usleep(200000U);
		} else {
			for (r = 0; r < 5 && !ret; r++)
				ret = i2c_write_reg_delay(fd, 0x51U,
							  (uint8_t)(0x7bU + r),
							  unlock_seq[r], 3000U);
			if (!ret)
				usleep(200000U);
		}
		/*
		 * OEM GN28L96.ko:bob_init clears Page 0x81 reg 0x8d (EEPROM_CTRL_1)
		 * to 0 before modifying calibrated pages and re-enables 0x8d=0x01
		 * only at final commit. Ensure warm --force re-calibration starts
		 * with 0x8d=0x00.
		 */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x81U, 5000U);
		if (!ret)
			ret = i2c_write_reg_delay(fd, 0x51U, 0x8dU, 0x00U, 10000U);
		if (!ret)
			ret = gn28l96_select_page(fd, 0x00U, 5000U);

		/* 2. A0h (0x50:0x00..0xff): probe first; skip NACK on EEPROM-less BOSA */
		if (!ret && i2c_reg_read(fd, 0x50U, 0x00U, &probe_a0, 1U) == 0) {
			a0_present = true;
			for (r = 0; r < 256 && !ret; r++) {
				ret = i2c_write_reg_delay(fd, 0x50U, (uint8_t)r,
							  blob[r], 10000U);
				if (!ret)
					wrote++;
			}
		}

		/* 3. Page 0x82: Bias + Modulation LUTs (128 B <- blob[0x300..0x37f]) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x82U, 5000U);
		for (r = 0x80; r <= 0xff && !ret; r++) {
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)r,
						  blob[0x300 + (r - 0x80)], 3000U);
			if (!ret)
				wrote++;
		}

		/* 4. Page 0x83: odd 0x81..0xbf + all 0xc0..0xff (96 B <- blob[0x380..0x3ff]) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x83U, 5000U);
		for (r = 0x80; r <= 0xff && !ret; r++) {
			if (r < 0xc0 && ((r & 1) == 0))
				continue;
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)r,
						  blob[0x380 + (r - 0x80)], 3000U);
			if (!ret)
				wrote++;
		}
		if (!ret)
			(void)i2c_reg_read(fd, 0x51U, 0xc0U,
					   apd_head, sizeof(apd_head));

		/* 5. Page 0x84: even 0x80..0xfe (64 B <- blob[0x300 + off] >> 2) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x84U, 5000U);
		for (r = 0x80; r <= 0xfe && !ret; r += 2) {
			uint8_t v = (uint8_t)(blob[0x300 + (r - 0x80)] >> 2);

			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)r, v, 3000U);
			if (!ret)
				wrote++;
		}

		/* 6. Page 0x85: even 0x80..0xbe + even 0xc0..0xfe >> 1 (64 B) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x85U, 5000U);
		for (r = 0x80; r <= 0xfe && !ret; r += 2) {
			uint8_t v = blob[0x380 + (r - 0x80)];

			if (r >= 0xc0)
				v >>= 1;
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)r, v, 3000U);
			if (!ret)
				wrote++;
		}

		/* 7. Page 0x86: even 0x80..0xbe (32 B <- blob[0x380 + off] >> 5) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x86U, 5000U);
		for (r = 0x80; r <= 0xbe && !ret; r += 2) {
			uint8_t v = (uint8_t)(blob[0x380 + (r - 0x80)] >> 5);

			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)r, v, 3000U);
			if (!ret)
				wrote++;
		}

		/* 8. A2 Lower (Page 0x00, 0x00..0x7f <- blob[0x100..0x17f], 104 B) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x00U, 5000U);
		for (r = 0x00; r <= 0x7f && !ret; r++) {
			uint8_t v = blob[0x100 + r];

			if (!gn28l96_lower_writable((uint8_t)r))
				continue;
			if (r == 0x6e)
				v &= 0x40U;
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)r, v, 3000U);
			if (!ret)
				wrote++;
		}

		/* 9. Page 0x81 (0x80..0xff <- blob[0x280..0x2ff], 113 B) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x81U, 5000U);
		for (r = 0x80; r <= 0xff && !ret; r++) {
			uint8_t v = blob[0x280 + (r - 0x80)];

			if (!gn28l96_page81_writable((uint8_t)r))
				continue;
			/* Hold EEPROM_CTRL_1 (0x8d) at 0 until Step 12 final commit. */
			if (r == 0x8d)
				v = 0x00U;
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)r, v, 3000U);
			if (!ret)
				wrote++;
		}

		/* 10. Page 0x80 (0x80..0xff <- blob[0x200..0x27f], 128 B) + 0xa1 = 0x00 */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x80U, 5000U);
		for (r = 0x80; r <= 0xff && !ret; r++) {
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)r,
						  blob[0x200 + (r - 0x80)], 3000U);
			if (!ret)
				wrote++;
		}
		if (!ret) {
			ret = i2c_write_reg_delay(fd, 0x51U, 0xa1U, 0x00U, 3000U);
			if (!ret)
				wrote++;
		}

		/* 11. Page 0x00 Upper (0x80..0xff <- blob[0x180..0x1ff], 124 B) */
		if (!ret)
			ret = gn28l96_select_page(fd, 0x00U, 5000U);
		for (r = 0x80; r <= 0xff && !ret; r++) {
			if (!gn28l96_upper_writable((uint8_t)r))
				continue;
			ret = i2c_write_reg_delay(fd, 0x51U, (uint8_t)r,
						  blob[0x180 + (r - 0x80)], 3000U);
			if (!ret)
				wrote++;
		}

		/* 12. 200 ms soft-reset pulse (0x6e BIT(6)) + 0x81:0x88=0x6a + lock + I2c_mod=1 */
		if (!ret) {
			uint8_t cur6e = 0;

			(void)i2c_reg_read(fd, 0x51U, 0x6eU, &cur6e, 1U);
			ret = i2c_write_reg_delay(fd, 0x51U, 0x6eU,
						  (uint8_t)(cur6e | 0x40U), 3000U);
			if (!ret) {
				usleep(200000U);
				ret = i2c_write_reg_delay(fd, 0x51U, 0x6eU,
							  (uint8_t)(cur6e & ~0x40U),
							  3000U);
			}
		}
		if (!ret && is_gn28l97 && !gn28l97_luts_match(fd, blob)) {
			for (int attempt = 0;
			     attempt < 2 && !ret && !gn28l97_luts_match(fd, blob);
			     attempt++) {
				uint8_t cur6e = 0;

				fprintf(stderr, "zte-ponctl: GN28L97 LUT readback mismatch, retrying (%d/2)\n",
					attempt + 1);
				for (r = 0x7b; r <= 0x7e && !ret; r++)
					ret = i2c_write_reg_delay(fd, 0x51U,
								  (uint8_t)r,
								  0xffU, 3000U);
				if (!ret)
					usleep(200000U);
				if (!ret)
					ret = gn28l96_select_page(fd, 0x82U, 5000U);
				for (r = 0x80; r <= 0xff && !ret; r++)
					ret = i2c_write_reg_delay(fd, 0x51U,
								  (uint8_t)r,
								  blob[0x300 + (r - 0x80)], 3000U);
				if (!ret)
					ret = gn28l96_select_page(fd, 0x83U, 5000U);
				for (r = 0x80; r <= 0xff && !ret; r++) {
					if (r < 0xc0 && ((r & 1) == 0))
						continue;
					ret = i2c_write_reg_delay(fd, 0x51U,
								  (uint8_t)r,
								  blob[0x380 + (r - 0x80)], 3000U);
				}
				if (!ret)
					(void)i2c_reg_read(fd, 0x51U, 0xc0U,
							   apd_head, sizeof(apd_head));
				if (!ret)
					ret = gn28l96_select_page(fd, 0x84U, 5000U);
				for (r = 0x80; r <= 0xfe && !ret; r += 2) {
					uint8_t v = (uint8_t)(blob[0x300 + (r - 0x80)] >> 2);

					ret = i2c_write_reg_delay(fd, 0x51U,
								  (uint8_t)r, v, 3000U);
				}
				if (!ret)
					ret = gn28l96_select_page(fd, 0x85U, 5000U);
				for (r = 0x80; r <= 0xfe && !ret; r += 2) {
					uint8_t v = blob[0x380 + (r - 0x80)];

					if (r >= 0xc0)
						v >>= 1;
					ret = i2c_write_reg_delay(fd, 0x51U,
								  (uint8_t)r, v, 3000U);
				}
				if (!ret)
					ret = gn28l96_select_page(fd, 0x86U, 5000U);
				for (r = 0x80; r <= 0xbe && !ret; r += 2) {
					uint8_t v = (uint8_t)(blob[0x380 + (r - 0x80)] >> 5);

					ret = i2c_write_reg_delay(fd, 0x51U,
								  (uint8_t)r, v, 3000U);
				}
				if (!ret)
					ret = gn28l96_select_page(fd, 0x00U, 5000U);
				if (!ret) {
					(void)i2c_reg_read(fd, 0x51U, 0x6eU, &cur6e, 1U);
					ret = i2c_write_reg_delay(fd, 0x51U, 0x6eU,
								  (uint8_t)(cur6e | 0x40U), 3000U);
					if (!ret) {
						usleep(200000U);
						ret = i2c_write_reg_delay(fd, 0x51U, 0x6eU,
									  (uint8_t)(cur6e & ~0x40U),
									  3000U);
					}
				}
			}
			if (!ret && !gn28l97_luts_match(fd, blob)) {
				fprintf(stderr, "zte-ponctl: GN28L97 Bias/APD LUT readback mismatch\n");
				ret = -EIO;
			}
		}
		if (!ret)
			ret = gn28l96_select_page(fd, 0x81U, 5000U);
		if (!ret)
			ret = i2c_write_reg_delay(fd, 0x51U, 0x88U, 0x6aU, 3000U);
		if (!ret)
			ret = gn28l96_select_page(fd, 0x02U, 5000U);
		if (!ret)
			ret = gn28l96_select_page(fd, 0x00U, 5000U);
		if (!ret) {
			for (r = 0x7b; r <= 0x7e && !ret; r++)
				ret = i2c_write_reg_delay(fd, 0x51U,
							  (uint8_t)r,
							  0xffU, 3000U);
		}
		if (!ret)
			ret = gn28l96_select_page(fd, 0x81U, 10000U);
		if (!ret)
			ret = i2c_write_reg_delay(fd, 0x51U, 0x8dU, 0x01U, 10000U);
		if (!ret) {
			uint8_t cur6e = 0;

			(void)gn28l96_select_page(fd, 0x00U, 10000U);
			/* OEM GN28L96.ko:bob_init @ 0x2cc8..0x2ce8 final soft-TX clear */
			if (i2c_reg_read(fd, 0x51U, 0x6eU, &cur6e, 1U) == 0 &&
			    (cur6e & 0x40U))
				(void)i2c_write_reg_delay(fd, 0x51U, 0x6eU,
							  (uint8_t)(cur6e & ~0x40U),
							  3000U);
			usleep(50000U);
			(void)i2c_reg_read(fd, 0x51U, 0x60U, a2_60, sizeof(a2_60));
		}

		if (ret && is_gn28l97 && gn28l96_select_page(fd, saved_page, 5000U))
			fprintf(stderr, "zte-ponctl: cannot restore GN28L97 page 0x%02x\n",
				saved_page);
		close(fd);
		if (ret) {
			fprintf(stderr, "zte-ponctl: BOSA binary I2C write failed: %s\n",
				strerror(-ret));
			return 1;
		}

		fill_bin_calib_res(res_out, chip_name, false, wrote,
				   apd_head, a2_60);
		printf("calib_status=applied\ncalib_bus=%d\ncalib_chip=%s\n"
		       "calib_a0_eeprom=%u\ncalib_crc32=0x%08x\ncalib_bytes=%u\n"
		       "apd_lut_head=0x%02x 0x%02x 0x%02x 0x%02x\n"
		       "calib_a2_60=0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x\n",
		       bus, chip_name, a0_present ? 1U : 0U, actual_crc, wrote,
		       apd_head[0], apd_head[1], apd_head[2], apd_head[3],
		       a2_60[0], a2_60[1], a2_60[2], a2_60[3], a2_60[4],
		       a2_60[5], a2_60[6], a2_60[7], a2_60[8], a2_60[9]);
		return 0;
	}
#else
	(void)force;
	const char *chip_name = gn28l97_blob ? "GN28L97" : "GN28L96";
	fill_bin_calib_res(res_out, chip_name, false,
			   gn28l96_count_a2_writes(),
			   &blob[0x3c0], NULL);
	printf("calib_status=verified-host\ncalib_bus=%d\ncalib_chip=%s\n"
	       "calib_crc32=0x%08x\ncalib_bytes=%u\n"
	       "apd_lut_head=0x%02x 0x%02x 0x%02x 0x%02x\n",
	       bus, chip_name, actual_crc, gn28l96_count_a2_writes(),
	       blob[0x3c0], blob[0x3c1], blob[0x3c2], blob[0x3c3]);
	return 0;
#endif
}

int zte_ponctl_calibrate_bin_run(const char *blob_path, int bus, bool force,
				 struct zte_pon_bin_calib_res *res_out)
{
	char lock_dir[384] = "";
	bool lock_owned = false;
	int rc;

	if (!zte_pon_calib_lock_acquire(lock_dir, sizeof(lock_dir), &lock_owned)) {
		fprintf(stderr, "zte-ponctl: calibration lock %s is busy\n",
			lock_dir[0] ? lock_dir : ZTE_PON_CALIB_LOCK);
		return 1;
	}
	rc = cmd_calibrate_bin_ex(blob_path, bus, force, res_out);
	zte_pon_calib_lock_release(lock_dir, lock_owned);
	return rc;
}
