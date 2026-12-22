/* SPDX-License-Identifier: GPL-2.0-only */
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "zte_fttrd.h"

struct zx201_kreq {
	uint8_t bus;
	uint8_t mode;
	uint8_t address[4];
	uint8_t data[4];
	uint8_t reserved[2];
	uint32_t result_le;
};

#define ZX201_IOC_LASER_LEASE	_IOWR('z', 0x37, struct zx201_kreq)

static void put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static int hex_nibble(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

void zx201_parse_gpon_sn(const char *sn_str, uint8_t raw[8])
{
	size_t len = sn_str ? strlen(sn_str) : 0;

	memset(raw, 0, 8);
	if (len == 12) {
		for (int i = 0; i < 4; i++)
			raw[i] = (uint8_t)sn_str[i];
		for (int i = 0; i < 4; i++) {
			int hi = hex_nibble(sn_str[4 + i * 2]);
			int lo = hex_nibble(sn_str[5 + i * 2]);

			raw[4 + i] = (hi >= 0 && lo >= 0) ?
				     (uint8_t)((hi << 4) | lo) : 0U;
		}
	} else if (len == 16) {
		for (int i = 0; i < 8; i++) {
			int hi = hex_nibble(sn_str[i * 2]);
			int lo = hex_nibble(sn_str[i * 2 + 1]);

			raw[i] = (hi >= 0 && lo >= 0) ?
				 (uint8_t)((hi << 4) | lo) : 0U;
		}
	}
}

int zx201_reg_read(struct fttr_ctx *ctx, uint32_t reg, uint32_t *val)
{
	struct zx201_kreq req;

	if (ctx->periph_fd < 0)
		return -EBADF;
	memset(&req, 0, sizeof(req));
	put_be32(req.address, (reg & 0x1ffffffU) << 7);
	if (ioctl(ctx->periph_fd, ZX201_IOC_READ, &req) < 0)
		return -errno;
	*val = le32toh(req.result_le);
	return 0;
}

int zx201_reg_write(struct fttr_ctx *ctx, uint32_t reg, uint32_t val)
{
	struct zx201_kreq req;

	if (reg == 0x3504U) /* OEM miniolt_reg_write no-op guard */
		return 0;
	if (ctx->periph_fd < 0)
		return -EBADF;
	memset(&req, 0, sizeof(req));
	put_be32(req.address, ((reg & 0x1ffffffU) << 7) | 0x40U);
	put_be32(req.data, val);
	return ioctl(ctx->periph_fd, ZX201_IOC_WRITE, &req) < 0 ? -errno : 0;
}

static bool zx201_verify_read_path(struct fttr_ctx *ctx, uint32_t first_id);

/*
 * Non-A G7615V2 boards return a stable degraded chip ID (0 / 0xffffffff) even
 * when the SPI path is healthy. A plain "id_now == expected_id" compare cannot
 * detect a real bus wedge there (a wedge also reads all-ones), so for degraded
 * IDs fall back to the live read-path probe instead.
 */
static bool zx201_chip_id_ok(struct fttr_ctx *ctx, uint32_t expected_id,
			     uint32_t id_now)
{
	if (expected_id == 0U || expected_id == 0xffffffffU)
		return zx201_verify_read_path(ctx, expected_id);
	return id_now == expected_id;
}

static int zx201_write_checked(struct fttr_ctx *ctx, uint32_t reg, uint32_t val,
			       uint32_t expected_id, const char *name)
{
	uint32_t before = 0, id_now = 0;
	int rc;

	(void)zx201_reg_read(ctx, reg, &before);
	rc = zx201_reg_write(ctx, reg, val);
	if (rc < 0) {
		fprintf(stderr, "zte-fttrd: write FAILED reg=0x%06x (%s) val=0x%08x rc=%d\n",
			reg, name, val, rc);
		return rc;
	}
	if (zx201_reg_read(ctx, ZX201_REG_CHIP_ID, &id_now) < 0 ||
	    !zx201_chip_id_ok(ctx, expected_id, id_now)) {
		fprintf(stderr,
			"zte-fttrd: SPI WEDGE CAUSED BY reg=0x%06x (%s) before=0x%08x wrote=0x%08x chip_id=0x%08x->0x%08x\n",
			reg, name, before, val, expected_id, id_now);
		return -EIO;
	}
	return 0;
}

static int zx201_set_tcont_entry(struct fttr_ctx *ctx, uint16_t alloc_id,
				 uint8_t onu_id, bool enable);

static int zx201_dba_init_maps(struct fttr_ctx *ctx, uint32_t id);

static int zx201_send_ploamd_checked(struct fttr_ctx *ctx, uint8_t onu_id,
				     uint8_t msg_id, const uint8_t payload[10],
				     uint32_t expected_id)
{
	uint32_t d0 = ((uint32_t)onu_id << 24) | ((uint32_t)msg_id << 16) |
		      ((uint32_t)payload[0] << 8) | payload[1];
	uint32_t d1 = ((uint32_t)payload[2] << 24) | ((uint32_t)payload[3] << 16) |
		      ((uint32_t)payload[4] << 8) | payload[5];
	uint32_t d2 = ((uint32_t)payload[6] << 24) | ((uint32_t)payload[7] << 16) |
		      ((uint32_t)payload[8] << 8) | payload[9];

	if (zx201_write_checked(ctx, ZX201_REG_PLOAMD_DATA0, d0, expected_id, "dplm_data0") < 0 ||
	    zx201_write_checked(ctx, ZX201_REG_PLOAMD_DATA1, d1, expected_id, "dplm_data1") < 0 ||
	    zx201_write_checked(ctx, ZX201_REG_PLOAMD_DATA2, d2, expected_id, "dplm_data2") < 0)
		return -EIO;
	/* dplm_ctl @ 0x0304a0: [2:1]=dplm_times (3=send 3x), BIT0=dplm_sta (1=trigger) */
	return zx201_write_checked(ctx, ZX201_REG_PLOAMD_CTRL, 0x00000007U, expected_id, "dplm_ctl");
}

static int zx201_send_ploamd(struct fttr_ctx *ctx, uint8_t onu_id,
			     uint8_t msg_id, const uint8_t payload[10])
{
	uint32_t ctl = 0;
	uint32_t d0 = ((uint32_t)onu_id << 24) | ((uint32_t)msg_id << 16) |
		      ((uint32_t)payload[0] << 8) | payload[1];
	uint32_t d1 = ((uint32_t)payload[2] << 24) | ((uint32_t)payload[3] << 16) |
		      ((uint32_t)payload[4] << 8) | payload[5];
	uint32_t d2 = ((uint32_t)payload[6] << 24) | ((uint32_t)payload[7] << 16) |
		      ((uint32_t)payload[8] << 8) | payload[9];

	for (int i = 0; i < 50; i++) {
		if (zx201_reg_read(ctx, ZX201_REG_PLOAMD_CTRL, &ctl) == 0 && !(ctl & 1U))
			break;
		usleep(200);
	}
	if (zx201_reg_write(ctx, ZX201_REG_PLOAMD_DATA0, d0) < 0 ||
	    zx201_reg_write(ctx, ZX201_REG_PLOAMD_DATA1, d1) < 0 ||
	    zx201_reg_write(ctx, ZX201_REG_PLOAMD_DATA2, d2) < 0)
		return -EIO;
	/* dplm_ctl @ 0x0304a0: [2:1]=dplm_times (3=send 3x per G.984.3), BIT0=dplm_sta */
	return zx201_reg_write(ctx, ZX201_REG_PLOAMD_CTRL, 0x00000007U);
}

int zx201_olt_diag(void)
{
	static const struct {
		uint32_t reg;
		const char *name;
	} probes[] = {
		{ ZX201_REG_CHIP_ID, "chip_id" },
		{ ZX201_REG_OPTICAL_STA, "optical_sta" },
		{ ZX201_REG_GPIO_OUT, "gpio_out" },
		{ ZX201_REG_TX_DIS, "tx_dis" },
		{ ZX201_REG_OPT_CTRL_CFG, "opt_ctrl_cfg" },
		{ ZX201_REG_DTX_TX_CFG, "dtx_tx_cfg" },
		{ ZX201_REG_DTX_SUPERCNT, "dtx_supercnt" },
		{ ZX201_REG_DTX_TX_STA, "dtx_tx_sta" },
		{ ZX201_REG_DTX_PSYNC_CFG, "psync_cfg" },
		{ ZX201_REG_DTX_PONDIS_HWSEL, "dtx_pondis_hwsel" },
		{ 0x030486U, "dgtc_bwm_cnt" },
		{ ZX201_REG_PLOAMD_CTRL, "dplm_ctl" },
		{ ZX201_REG_PLOAMD_STA, "cpu_sendplm_cnt" },
		{ ZX201_REG_INNER_LINK, "inner_link" },
		{ ZX201_REG_PON_SERDES_PLL, "pon_serdes_pll" },
		{ ZX201_REG_PON_SERDES_RX, "pon_serdes_rx" },
		{ ZX201_REG_URX_INIT_DONE, "urx_init_done" },
		{ ZX201_REG_GPON_INIT_DONE, "gpon_initial_done" },
		{ ZX201_REG_GIANT_FRAME_EN, "giant_frame_en" },
		{ ZX201_REG_URX_TRDIS, "trdis" },
		{ ZX201_REG_URX_RXCFG, "rxcfg" },
		{ ZX201_REG_URX_DEL_CFG0, "delcfg" },
		{ ZX201_REG_URX_WIN_CFG, "wincfg" },
		{ ZX201_REG_URX_PONRST, "ponrst" },
		{ 0x030240U, "rxsts" },
		{ ZX201_REG_PLOAMU_ERR, "plm_crc_err_cnt" },
		{ ZX201_REG_PLOAMU_OK, "plm_crc_ok_cnt" },
		{ 0x030235U, "no_message_cnt" },
		{ 0x0302a1U, "ugtc_alloc_cnt" },
		{ ZX201_REG_UGTC_PLOAM_CNT, "ugtc_ploam_cnt" },
		{ ZX201_REG_UPPPFDTS, "upppfdts" },
		{ ZX201_REG_DBA_CYCMAPA_G, "dba_cycmapa_g" },
		{ ZX201_REG_DBA_CYCMAPB_G, "dba_cycmapb_g" },
		{ ZX201_REG_DBA_CBAC, "dba_cbac" },
		{ ZX201_REG_DBA_TMCTRL, "dba_tmctrl" },
		{ ZX201_REG_DBA_CBAS, "dba_cbas" },
		{ 0x030a82U, "switch_req_ack_g" },
		{ ZX201_REG_DBA_CPU_CTRL, "dba_cpu_ctrl" },
		{ ZX201_REG_DBA_CHS, "dba_chs" },
		{ ZX201_REG_RSMCON_0, "rsmcon_0" },
		{ ZX201_REG_OMCI_CFG_DAH, "omci_cfg_dah" },
		{ ZX201_REG_OMCI_CFG_DAL_SAH, "omci_cfg_dal_sah" },
		{ ZX201_REG_OMCI_CFG_SAL, "omci_cfg_sal" },
		{ ZX201_REG_OMCI_CFG_TPID, "omci_cfg_tpid" },
		{ ZX201_REG_ETH_CFG_TPID, "eth_cfg_tpid" },
	};
	struct fttr_ctx tmp;

	memset(&tmp, 0, sizeof(tmp));
	tmp.periph_fd = open("/dev/peripheral", O_RDWR | O_CLOEXEC);
	if (tmp.periph_fd < 0) {
		fprintf(stderr, "zx201_diag: open /dev/peripheral failed: %s\n",
			strerror(errno));
		return -errno;
	}
	printf("=== ZX279201 Read-Only Register Dump ===\n");
	for (size_t i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
		uint32_t v = 0;
		int rc = zx201_reg_read(&tmp, probes[i].reg, &v);

		if (rc == 0)
			printf("  0x%06x %-18s = 0x%08x\n",
			       probes[i].reg, probes[i].name, v);
		else
			printf("  0x%06x %-18s = ERR (%d)\n",
			       probes[i].reg, probes[i].name, rc);
	}
	close(tmp.periph_fd);
	return 0;
}

/*
 * Some ZX279201 companion revisions (non-A G7615V2 batch) return a stable
 * 0xffffffff from the chip-ID register even though the SPI/read path is fine.
 * The kernel 433-mfd-zx279201 patch accepts these after zx201_verify_read_path()
 * proves the bus is alive with repeated read-only probes ("read-path verified").
 *
 * Mirror that logic in user space so we do not reject valid hardware. Use only
 * registers in the kernel /dev/peripheral read whitelist that are safe to read
 * before the OLT is initialised (no GPON-SerDes-gated blocks):
 *   0x00000000 top status, 0x000038 gpio_out, 0x0600d0 pon_serdes_pll.
 * A register is considered a valid probe only when two reads agree and the
 * value is neither 0 nor all-ones.
 */
static bool zx201_verify_read_path(struct fttr_ctx *ctx, uint32_t first_id)
{
	static const uint32_t probe_regs[] = {
		0x00000000U, 0x000038U, 0x0600d0U,
	};
	uint32_t id1 = 0, id2 = 0;

	if (zx201_reg_read(ctx, ZX201_REG_CHIP_ID, &id1) < 0 ||
	    zx201_reg_read(ctx, ZX201_REG_CHIP_ID, &id2) < 0)
		return false;
	if (first_id == id1 && id1 == id2 &&
	    ((first_id >> 16) == 0x201dU || (first_id & 0xffffU) == 0x201dU))
		return true;

	for (size_t i = 0; i < sizeof(probe_regs) / sizeof(probe_regs[0]); i++) {
		uint32_t v1 = 0, v2 = 0;

		if (zx201_reg_read(ctx, probe_regs[i], &v1) < 0 ||
		    zx201_reg_read(ctx, probe_regs[i], &v2) < 0)
			continue;
		if (v1 != 0U && v1 != 0xffffffffU && v1 == v2)
			return true;
	}

	return false;
}

/*
 * With 2x oversampling, whether a burst is read without errors depends on the
 * phase the ONU clock happened to lock with, and on where the clock recovery
 * reset falls: LEAD bytes ahead of StartTime, either in the dark gap or inside
 * the preamble. No single value suits every phase. Discovery tries a second one;
 * for ONUs in O5 the value is fixed and zx201_tune_onu() moves the preamble and
 * the burst instead, which works per ONU.
 */
#define ZX201_PONRST_2X(lead)	(0xa6009939U | ((uint32_t)(lead) << 16))
#define ZX201_LEAD_STEADY	0x40U
#define ZX201_LEAD_ALT		0x18U

static void zx201_urx_set_lead(struct fttr_ctx *ctx, uint32_t lead)
{
	if (ctx->urx_2x)
		(void)zx201_reg_write(ctx, ZX201_REG_URX_PONRST,
				      ZX201_PONRST_2X(lead));
}

/*
 * A slave ONU transmits at 1.244G, but the ZX279201A PON SerDes profile
 * (mode_gpon_syn_cfg_201) samples the upstream at 2.488G. The GPON MAC then has
 * to decimate by two, otherwise every burst arrives with doubled bits, no
 * PLOAMu passes its CRC and the slave stays in O3.
 *
 * These are the values the factory driver programs in that SerDes mode
 * (fpp_dev_init + Drv_G_LinkCfgSet + Drv_Tdmdba_SetDefaultCfg). bit_order_en
 * (0x03004a BIT8) is left alone: this daemon reverses bits in rxcfg instead.
 *
 * Boards whose SerDes runs the 1.244G profile keep the previous window/reset
 * settings, so the choice follows the SerDes and not the board name.
 */
static int zx201_urx_apply_rate(struct fttr_ctx *ctx, uint32_t id)
{
	static const struct {
		uint32_t reg, val;
		const char *name;
	} oversampled[] = {
		{ ZX201_REG_URX_WIN_CFG, 0x301d211dU, "wincfg" },
		{ ZX201_REG_URX_PONRST, ZX201_PONRST_2X(ZX201_LEAD_STEADY), "ponrst" },
		{ ZX201_REG_URX_OPT_RSTCFG, 0x000d0039U, "opt_rstcfg" },
		{ ZX201_REG_URX_BCDR_RSTCFG, 0x0000142eU, "bcdr_rstcfg" },
		{ ZX201_REG_URX_BCDR_SETCFG, 0x00001430U, "bcdr_setcfg" },
		{ ZX201_REG_URX_PON_201, 0x07fd07ffU, "pon_201" },
		{ ZX201_REG_DBA_PLO_BYTE_G2, 0x56014700U, "plo_byte_g2" },
		{ ZX201_REG_DBA_PLO_BYTE_G, 0x31013100U, "plo_byte_g" },
	};
	uint32_t rate = 0, sel = 0;

	if (zx201_reg_read(ctx, ZX201_REG_PON_SERDES_RATE, &rate) < 0)
		return -EIO;

	ctx->urx_2x = !(rate & (1U << 25));
	if (!ctx->urx_2x) {
		fprintf(stderr, "zte-fttrd: upstream RX 1.244G native (serdes=0x%08x)\n",
			rate);
		if (zx201_write_checked(ctx, ZX201_REG_URX_WIN_CFG, 0x2f29ffffU, id, "wincfg") < 0 ||
		    zx201_write_checked(ctx, ZX201_REG_URX_PONRST, 0x90228300U, id, "ponrst") < 0)
			return -EIO;
		return 0;
	}

	if (zx201_reg_read(ctx, ZX201_REG_GREG_XGPON_SEL, &sel) < 0)
		return -EIO;
	sel |= (1U << 11) | (1U << 10);
	if (zx201_write_checked(ctx, ZX201_REG_GREG_XGPON_SEL, sel, id, "xgpon_sel") < 0)
		return -EIO;
	for (size_t i = 0; i < sizeof(oversampled) / sizeof(oversampled[0]); i++) {
		if (zx201_write_checked(ctx, oversampled[i].reg, oversampled[i].val,
					id, oversampled[i].name) < 0)
			return -EIO;
	}
	fprintf(stderr, "zte-fttrd: upstream RX 1.244G, 2x oversampled (serdes=0x%08x xgpon_sel=0x%08x)\n",
		rate, sel);
	return 0;
}

int zx201_olt_hw_init(struct fttr_ctx *ctx)
{
	uint32_t id = 0, link = 0, urx_init = 0, pon_pll = 0;
	uint32_t id_after = 0, link_after = 0;

	ctx->hw_ready = false;
	if (ctx->periph_fd >= 0) {
		close(ctx->periph_fd);
		ctx->periph_fd = -1;
	}
	ctx->periph_fd = open("/dev/peripheral", O_RDWR | O_CLOEXEC);
	if (ctx->periph_fd < 0) {
		fprintf(stderr, "zte-fttrd: open /dev/peripheral failed: %s\n",
			strerror(errno));
		return -errno;
	}

	if (zx201_reg_read(ctx, ZX201_REG_CHIP_ID, &id) < 0) {
		fprintf(stderr, "zte-fttrd: chip_id read failed\n");
		close(ctx->periph_fd);
		ctx->periph_fd = -1;
		return -EIO;
	}
	/* Non-A ZX279201 returns a stable 0xffffffff ID. Mirror the kernel's
	 * read-path verification instead of rejecting valid hardware outright. */
	if (id == 0U || id == 0xffffffffU) {
		if (!zx201_verify_read_path(ctx, id)) {
			fprintf(stderr, "zte-fttrd: invalid chip_id=0x%08x (read path not verified)\n", id);
			close(ctx->periph_fd);
			ctx->periph_fd = -1;
			return -EIO;
		}
		fprintf(stderr, "zte-fttrd: chip_id=0x%08x non-standard but read-path verified, proceeding (G7615V2 non-A batch)\n", id);
	}
	if (zx201_reg_read(ctx, ZX201_REG_INNER_LINK, &link) < 0 || !(link & 1U)) {
		fprintf(stderr, "zte-fttrd: inner_link=0x%08x not ready (chip_id=0x%08x)\n",
			link, id);
		close(ctx->periph_fd);
		ctx->periph_fd = -1;
		return -ENOLINK;
	}
	(void)zx201_reg_read(ctx, ZX201_REG_PON_SERDES_PLL, &pon_pll);
	(void)zx201_reg_read(ctx, ZX201_REG_URX_INIT_DONE, &urx_init);
	fprintf(stderr, "zte-fttrd: zx201 chip_id=0x%08x inner_link=0x%x pon_pll=0x%x urx_init=0x%x\n",
		id, link, pon_pll, urx_init);

	/* Always start with downstream 1490nm laser safely disabled (RMW BIT0 only) */
	if (zx201_olt_set_laser(ctx, false) < 0)
		goto fail_wedge;
	if (zx201_reg_read(ctx, ZX201_REG_CHIP_ID, &id_after) < 0 ||
	    !zx201_chip_id_ok(ctx, id, id_after)) {
		fprintf(stderr, "zte-fttrd: SPI WEDGE CAUSED BY set_laser(0x004400) chip_id=0x%08x->0x%08x\n",
			id, id_after);
		goto fail_wedge;
	}

	if (zx201_write_checked(ctx, ZX201_REG_GIANT_FRAME_EN, 1U, id, "giant_frame_en") < 0 ||
	    zx201_write_checked(ctx, ZX201_REG_OPT_CTRL_CFG, 0x0000000bU, id, "opt_ctrl_cfg") < 0 ||
	    zx201_write_checked(ctx, ZX201_REG_DTX_PSYNC_CFG, 0xb6ab31e0U, id, "psync_cfg") < 0)
		goto fail_wedge;

	/* Configure verified mod=1 (0x050002..0x050006) 4-TPID Bridge:
	 *  - 0x0701 -> OMCI over mini-olt (frame layout in omci_olt.c)
	 *  - 0x0702 -> FTTR subscriber Ethernet frames over UNI 56 (fttr0)
	 */
	uint32_t dah = ((uint32_t)ctx->host_mac[0] << 8) | ctx->host_mac[1];
	uint32_t dal_sah = ((uint32_t)ctx->host_mac[2] << 24) |
			   ((uint32_t)ctx->host_mac[3] << 16) |
			   ((uint32_t)ctx->host_mac[4] << 8) |
			   ctx->host_mac[5];
	if (zx201_write_checked(ctx, ZX201_REG_OMCI_CFG_DAH, dah, id, "omci_cfg_dah") < 0 ||
	    zx201_write_checked(ctx, ZX201_REG_OMCI_CFG_DAL_SAH, dal_sah, id, "omci_cfg_dal_sah") < 0 ||
	    zx201_write_checked(ctx, ZX201_REG_OMCI_CFG_SAL, 0x5a544501U, id, "omci_cfg_sal") < 0 ||
	    zx201_write_checked(ctx, ZX201_REG_OMCI_CFG_TPID, 0x070188b5U, id, "omci_cfg_tpid") < 0 ||
	    zx201_write_checked(ctx, ZX201_REG_ETH_CFG_TPID, 0x07020000U, id, "eth_cfg_tpid") < 0)
		goto fail_wedge;

	/* GPON upstream delimiter (0x030223 delcfg: [31:29]=1 bit error allowed, as
	 * stock G7615V2 does; some receive phases always get one bit wrong),
	 * GURX bit order (rxcfg BIT7=1), rate-dependent window/BCDR reset, and
	 * greg_rogue_cfg0=0 so sd_test_en (BIT31) does not hijack OPT_SD during
	 * GPON registration.
	 */
	if (zx201_write_checked(ctx, ZX201_REG_URX_TRDIS, FTTR_TEQD_FRAMES, id, "trdis") < 0 ||
	    zx201_write_checked(ctx, ZX201_REG_URX_RXCFG, 0x000010eeU, id, "rxcfg") < 0 ||
	    zx201_write_checked(ctx, ZX201_REG_URX_DEL_CFG0, 0x2fab5983U, id, "delcfg") < 0 ||
	    zx201_urx_apply_rate(ctx, id) < 0 ||
	    zx201_write_checked(ctx, ZX201_REG_ROGUE_CFG0, 0x00000000U, id, "rogue_cfg0") < 0)
		goto fail_wedge;

	/* Enable broadcast discovery Alloc-ID 0x00fe in GURX T-CONT table */
	(void)zx201_set_tcont_entry(ctx, 0x00feU, 0xfeU, true);

	/* Enable PUB/URSM reassembly & OMCI CRC (rsmcon_0 @ 0x040009: BIT4=omci_crc_en0, BIT0=rsm_en0) */
	if (zx201_write_checked(ctx, ZX201_REG_RSMCON_0, 0x00000011U, id, "rsmcon_0") < 0)
		goto fail_wedge;

	/* Factory Drv_EnableMopc(): off by default. Until it is set the chip counts
	 * every upstream OMCI and Ethernet packet but sends none to the SoC.
	 */
	if (zx201_write_checked(ctx, ZX201_REG_MOPC_EN, 1U, id, "mopc_en") < 0)
		goto fail_wedge;

	/* This daemon writes the bandwidth map itself, so stop the hardware DBA
	 * clock (factory SetDbaMode(3): DbaClockDisable). While it runs, the chip
	 * keeps replacing the steady map with its own empty one.
	 */
	if (zx201_dba_init_maps(ctx, id) < 0 ||
	    zx201_write_checked(ctx, ZX201_REG_DBA_PLOAM_CTRL, 0x00000011U, id, "dba_ploam_ctrl") < 0 ||
	    zx201_write_checked(ctx, ZX201_REG_DBA_TMCTRL, 0x00020000U, id, "dba_tmctrl_off") < 0)
		goto fail_wedge;

	/* Broadcast ITU-T G.984.3 Upstream_Overhead (0x01) + Extended_Burst_Length (0x14):
	 * [0]=guard(0x20), [1]=type1(0), [2]=type2(0), [3]=type3_pat(0xaa),
	 * [4..6]=delimiter(0xab,0x59,0x83), [7]=flags(0), [8..9]=pre_eqd(0).
	 * Extended_Burst_Length MUST follow Upstream_Overhead: the type 3 preamble
	 * gives the UX3326 TIA and the ZX279201 BCDR time to settle.
	 */
	static const uint8_t overhead[10] = {
		0x20, 0x00, 0x00, 0xaa, 0xab, 0x59, 0x83, 0x00, 0x00, 0x00
	};
	const uint8_t ext_burst[10] = { FTTR_T3_PRERANGED, FTTR_T3_RANGED };

	if (zx201_send_ploamd_checked(ctx, 0xffU, 0x01U, overhead, id) < 0 ||
	    zx201_send_ploamd_checked(ctx, 0xffU, 0x14U, ext_burst, id) < 0)
		goto fail_wedge;

	/* Post-init SPI readback health guard */
	if (zx201_reg_read(ctx, ZX201_REG_CHIP_ID, &id_after) < 0 ||
	    zx201_reg_read(ctx, ZX201_REG_INNER_LINK, &link_after) < 0 ||
	    !zx201_chip_id_ok(ctx, id, id_after) || !(link_after & 1U)) {
		fprintf(stderr, "zte-fttrd: SPI health check FAILED after init (id=0x%08x->0x%08x link=0x%x->0x%x)\n",
			id, id_after, link, link_after);
		goto fail_wedge;
	}

	ctx->hw_ready = true;
	fprintf(stderr, "zte-fttrd: zx201 OLT init OK (chip_id=0x%08x link=0x%x)\n",
		id_after, link_after);
	return 0;

fail_wedge:
	close(ctx->periph_fd);
	ctx->periph_fd = -1;
	return -EIO;
}

static int zx201_lease_ioctl(struct fttr_ctx *ctx, uint32_t ms)
{
	struct zx201_kreq req;

	if (ctx->periph_fd < 0)
		return -EBADF;
	memset(&req, 0, sizeof(req));
	put_be32(req.data, ms);
	return ioctl(ctx->periph_fd, ZX201_IOC_LASER_LEASE, &req) < 0 ? -errno : 0;
}

static bool zx201_lease_unsupported(struct fttr_ctx *ctx, int rc)
{
	if (rc != -ENOTTY)
		return false;
	ctx->lease_state = FTTR_LEASE_UNSUPPORTED;
	fprintf(stderr, "zte-fttrd: kernel has no laser lease (zx279201 driver without failsafe); "
		"the laser is only switched off when this process exits\n");
	return true;
}

static void zx201_lease_result(struct fttr_ctx *ctx, int rc)
{
	ctx->lease_fed_ms = fttr_mono_ms();
	if (rc == 0) {
		if (ctx->lease_state == FTTR_LEASE_ERROR)
			fprintf(stderr, "zte-fttrd: laser lease armed again\n");
		ctx->lease_state = FTTR_LEASE_ARMED;
		ctx->lease_err = 0;
		return;
	}
	if (zx201_lease_unsupported(ctx, rc))
		return;
	if (rc == -ETIMEDOUT) {
		if (!ctx->lease_lost) {
			ctx->lease_lost = true;
			ctx->lease_forced++;
			fprintf(stderr, "zte-fttrd: the kernel switched the 1490nm laser off (lease not renewed in time)\n");
		}
		return;
	}
	if (ctx->lease_state != FTTR_LEASE_ERROR || ctx->lease_err != rc)
		fprintf(stderr, "zte-fttrd: laser lease refused: %s\n", strerror(-rc));
	ctx->lease_state = FTTR_LEASE_ERROR;
	ctx->lease_err = rc;
}

static void zx201_lease_arm(struct fttr_ctx *ctx)
{
	if (ctx->lease_state == FTTR_LEASE_UNSUPPORTED || ctx->periph_fd < 0)
		return;
	zx201_lease_result(ctx, zx201_lease_ioctl(ctx, FTTR_LASER_LEASE_MS));
}

static void zx201_lease_disarm(struct fttr_ctx *ctx)
{
	int rc;

	if (ctx->lease_state == FTTR_LEASE_UNSUPPORTED || ctx->periph_fd < 0)
		return;
	rc = zx201_lease_ioctl(ctx, 0U);
	if (zx201_lease_unsupported(ctx, rc))
		return;
	ctx->lease_state = FTTR_LEASE_IDLE;
	ctx->lease_err = 0;
	ctx->lease_lost = false;
}

void zx201_laser_lease_feed(struct fttr_ctx *ctx)
{
	int64_t now;

	if (!ctx->laser_on || ctx->lease_lost || ctx->periph_fd < 0 ||
	    ctx->lease_state == FTTR_LEASE_UNSUPPORTED)
		return;
	now = fttr_mono_ms();
	if (ctx->lease_fed_ms && now - ctx->lease_fed_ms < FTTR_LASER_LEASE_GAP_MS)
		return;
	zx201_lease_result(ctx, zx201_lease_ioctl(ctx, FTTR_LASER_LEASE_MS));
}

const char *zx201_laser_lease_name(const struct fttr_ctx *ctx)
{
	if (ctx->lease_lost)
		return "forced_off";
	switch (ctx->lease_state) {
	case FTTR_LEASE_ARMED: return "armed";
	case FTTR_LEASE_ERROR: return "error";
	case FTTR_LEASE_UNSUPPORTED: return "unsupported";
	default: return "idle";
	}
}

int zx201_olt_set_laser(struct fttr_ctx *ctx, bool on)
{
	uint32_t cur = 0, next, dtx = 0, dtx_next;
	int rc;

	if (on) {
		/* Ensure UX3326 GPIO6 (RST_N / enable) is released HIGH */
		(void)zx201_reg_write(ctx, ZX201_REG_GPIO_OUT, ZX201_UX3326_RST_N_BIT);
	}

	/* Read-modify-write BIT(0) only, preserving bits 31..1 of 0x004400 */
	rc = zx201_reg_read(ctx, ZX201_REG_TX_DIS, &cur);
	if (rc < 0) {
		if (on)
			return rc;
		/* Switching off must not depend on a read: kernel TX_DIS write
		 * masks to BIT(0) only, so writing 1 is safe.
		 */
		cur = 0;
	}
	next = on ? (cur & ~1U) : (cur | 1U);
	if (next != cur) {
		int wrc = zx201_reg_write(ctx, ZX201_REG_TX_DIS, next);

		if (wrc < 0) {
			if (on)
				return wrc;
			rc = wrc;
		}
	}

	/* OEM Fpp_Fpga_Register_Add / Drv_G_LinkCfgSet (0x030400):
	 * BIT5=tx_bit_order_cfg(1), BIT4=aesen(1), BIT3=fecen(0),
	 * BIT2=scren(1), BIT1=txen(1), BIT0=pondis_soft(0=enable, 1=disable) -> 0x36
	 */
	if (zx201_reg_read(ctx, ZX201_REG_DTX_TX_CFG, &dtx) == 0) {
		dtx_next = on ? ((dtx | 0x36U) & ~0x09U) : ((dtx & ~0x02U) | 0x01U);
		if (dtx_next != dtx)
			(void)zx201_reg_write(ctx, ZX201_REG_DTX_TX_CFG, dtx_next);
	} else if (!on) {
		(void)zx201_reg_write(ctx, ZX201_REG_DTX_TX_CFG, 0x01U);
	}

	ctx->laser_on = on;
	if (on) {
		zx201_lease_arm(ctx);
	} else if (rc < 0) {
		fprintf(stderr, "zte-fttrd: laser off: register access failed (%d); "
			"leaving kernel lease to expire\n", rc);
		zx201_led_update(ctx);
		return rc;
	} else {
		zx201_lease_disarm(ctx);
	}
	zx201_led_update(ctx);
	return 0;
}

static void format_gpon_sn(const uint8_t raw[8], char out[17])
{
	bool ascii_vendor = true;

	for (int i = 0; i < 4; i++) {
		if (raw[i] < 'A' || raw[i] > 'Z')
			ascii_vendor = false;
	}
	if (ascii_vendor)
		snprintf(out, 17, "%c%c%c%c%02X%02X%02X%02X",
			 raw[0], raw[1], raw[2], raw[3],
			 raw[4], raw[5], raw[6], raw[7]);
	else
		snprintf(out, 17, "%02X%02X%02X%02X%02X%02X%02X%02X",
			 raw[0], raw[1], raw[2], raw[3],
			 raw[4], raw[5], raw[6], raw[7]);
}

static struct fttr_onu *alloc_or_find_onu(struct fttr_ctx *ctx, const char *sn,
					  const uint8_t raw_sn[8])
{
	int free_slot = -1;

	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		if (ctx->onus[i].present && strcmp(ctx->onus[i].sn, sn) == 0) {
			memcpy(ctx->onus[i].raw_sn, raw_sn, 8);
			return &ctx->onus[i];
		}
		if (!ctx->onus[i].present && free_slot < 0)
			free_slot = i;
	}
	/* All ONU-IDs used: recycle an unconfigured ONU that has gone offline */
	for (int i = 0; i < FTTR_MAX_ONUS && free_slot < 0; i++) {
		if (!ctx->onus[i].whitelisted && !ctx->onus[i].blocked &&
		    !ctx->onus[i].online && ctx->onus[i].state == ONU_STATE_OFFLINE)
			free_slot = i;
	}
	if (free_slot < 0)
		return NULL;

	struct fttr_onu *o = &ctx->onus[free_slot];
	memset(o, 0, sizeof(*o));
	o->present = true;
	o->onu_id = (uint8_t)free_slot;
	o->omci_gem = (uint16_t)free_slot;
	o->data_gem = (uint16_t)(0x0100U + free_slot);
	o->alloc_id = (uint16_t)(0x0100U + free_slot);
	memcpy(o->raw_sn, raw_sn, 8);
	snprintf(o->sn, sizeof(o->sn), "%s", sn);
	snprintf(o->alias, sizeof(o->alias), "FTTR-ONU-%d", free_slot + 1);
	snprintf(o->model, sizeof(o->model), "ZTE-FTTR-ONU");
	return o;
}

/* Verified FPP indirect table helpers (live-verified on ZX279201):
 * 1. Write data words FIRST (data1 then data0)
 * 2. Write cmd = ((mem_id & 0x0f) << 20) | (addr & 0xfffff) with read_write=0 (WRITE)
 * 3. Poll sta BIT0 (indirect_access_done)
 * Note: g_fpp_reg_info raw encodes (word_count << 24) | (mem_id << 20);
 * hardware mem_id is the low nibble [23:20]: mapA=0x0, mapB=0x1, sn_mem=0x3, urx_tcont=0x3, rsm_des=0x1.
 */
static int zx201_ind_write1(struct fttr_ctx *ctx, uint32_t cmd_reg,
			    uint32_t sta_reg, uint32_t data0_reg,
			    uint32_t mem_id, uint32_t addr, uint32_t val)
{
	uint32_t cmd = ((mem_id & 0x0fU) << 20) | (addr & 0xfffffU);
	uint32_t sta = 0;

	if (zx201_reg_write(ctx, cmd_reg, cmd) < 0 ||
	    zx201_reg_write(ctx, data0_reg, val) < 0)
		return -EIO;
	for (int i = 0; i < 200; i++) {
		if (zx201_reg_read(ctx, sta_reg, &sta) == 0 && (sta & 1U))
			return 0;
		usleep(20);
	}
	return -ETIMEDOUT;
}

static int zx201_ind_write2(struct fttr_ctx *ctx, uint32_t cmd_reg,
			    uint32_t sta_reg, uint32_t data0_reg,
			    uint32_t data1_reg, uint32_t mem_id,
			    uint32_t addr, uint32_t hi, uint32_t lo)
{
	uint32_t cmd = ((mem_id & 0x0fU) << 20) | (addr & 0xfffffU);
	uint32_t sta = 0;

	if (zx201_reg_write(ctx, cmd_reg, cmd) < 0 ||
	    zx201_reg_write(ctx, data1_reg, hi) < 0 ||
	    zx201_reg_write(ctx, data0_reg, lo) < 0)
		return -EIO;
	for (int i = 0; i < 200; i++) {
		if (zx201_reg_read(ctx, sta_reg, &sta) == 0 && (sta & 1U))
			return 0;
		usleep(20);
	}
	return -ETIMEDOUT;
}

/* GURX urx_tcont_entry (mem_id=0x03 via 0x030205): BIT8=tconten, [7:0]=onuid */
static int zx201_set_tcont_entry(struct fttr_ctx *ctx, uint16_t alloc_id,
				 uint8_t onu_id, bool enable)
{
	uint32_t val = (enable ? (1U << 8) : 0U) | (uint32_t)onu_id;

	return zx201_ind_write1(ctx, ZX201_REG_URX_IND_CMD,
				ZX201_REG_URX_IND_STA, ZX201_REG_URX_IND_DATA0,
				0x03U, alloc_id, val);
}

/* PUB/URSM rsm_des_0 (mem_id=0x01 via 0x040005): 2=OMCI(0x0701), 1=ETH(0x0702), 0=drop */
static int zx201_set_gem_dest(struct fttr_ctx *ctx, uint16_t gem_port, uint8_t dest)
{
	return zx201_ind_write1(ctx, ZX201_REG_URSM_IND_CMD,
				ZX201_REG_URSM_IND_STA, ZX201_REG_URSM_IND_DATA0,
				0x01U, gem_port & 0x07ffU, dest & 0x7U);
}

/* 64-bit TDMDBA GPON BWmap entry (g_ponmac_gpon_tdmdba_indir_mapa_gpon_reg) */
#define ZX201_BWM_FIRST_OF_BURST	(1U << 31)
#define ZX201_BWM_LAST_OF_BURST		(1U << 30)
#define ZX201_BWM_EMPTY_ACCESS		(1U << 29)
#define ZX201_BWM_SN_ACCESS		(1U << 28)
#define ZX201_BWM_RANG_ACCESS		(1U << 27)
#define ZX201_BWM_RANG_WIN		(1U << 26)
#define ZX201_BWM_END_OF_MAP		(1U << 25)
#define ZX201_BWM_END_OF_FRM		(1U << 24)
#define ZX201_BWM_PLOAM_EN		(1U << 10)

struct zx201_bwm_entry {
	uint32_t hi;
	uint32_t lo;
};

static struct zx201_bwm_entry zx201_make_bwm(uint16_t alloc_id, uint16_t start,
					     uint16_t stop, uint32_t flags)
{
	struct zx201_bwm_entry e;

	e.hi = flags | (((uint32_t)alloc_id & 0xfffU) << 12);
	e.lo = ((uint32_t)start << 16) | (uint32_t)stop;
	return e;
}

/* Poll until (reg & mask) == want; false on timeout */
static bool zx201_dba_wait(struct fttr_ctx *ctx, uint32_t reg, uint32_t mask,
			   uint32_t want)
{
	uint32_t v = 0;

	for (int i = 0; i < 200; i++) {
		if (zx201_reg_read(ctx, reg, &v) == 0 && (v & mask) == want)
			return true;
		usleep(100);
	}
	return false;
}

/*
 * Two banks hold the bandwidth map. A bank with cyccon = 0 is played until the
 * CPU switches away from it; cyccon = N plays it N times and then falls back to
 * the other bank. The steady map must therefore use 0: with a non-zero count in
 * both banks the chip alternates between them for ever, so an old quiet window
 * keeps being replayed next to the steady map.
 */
static int zx201_dba_commit_bwmap(struct fttr_ctx *ctx,
				  const struct zx201_bwm_entry *entries,
				  int count, uint16_t cycles)
{
	uint32_t cbas = 0;
	int rc = -EBUSY;

	if (count <= 0)
		return -EINVAL;

	/* Take CPU ownership of GPON TDMDBA BWmap (tdmdba_bwm_req: 0x030aca BIT1=req_bwm) */
	(void)zx201_reg_write(ctx, ZX201_REG_DBA_CPU_CTRL, 0x00000002U);
	if (!zx201_dba_wait(ctx, ZX201_REG_DBA_CHS, 1U, 1U))
		goto release;

	/* Factory Sub_WriteBwMap: the previous switch must be done (swovr = 0) ... */
	if (!zx201_dba_wait(ctx, ZX201_REG_DBA_CBAC, 1U << 8, 0U))
		goto release;

	/* Read active map (0=mapA active -> write mapB 0x01; 1=mapB active -> write mapA 0x00) */
	if (zx201_reg_read(ctx, ZX201_REG_DBA_CBAS, &cbas) < 0)
		goto release;
	bool act_b = (cbas & (1U << 16)) != 0;
	uint32_t target_mem = act_b ? 0x00U : 0x01U;
	uint32_t act_cyc = act_b ? ZX201_REG_DBA_CYCMAPB_G : ZX201_REG_DBA_CYCMAPA_G;
	uint32_t cyc_reg = act_b ? ZX201_REG_DBA_CYCMAPA_G : ZX201_REG_DBA_CYCMAPB_G;

	/* ... and the active map must not be in the middle of a counted run */
	if (!zx201_dba_wait(ctx, act_cyc, 0x0fff0000U, 0U))
		goto release;

	for (int i = 0; i < count; i++) {
		rc = zx201_ind_write2(ctx, ZX201_REG_DBA_BWMCMD,
				      ZX201_REG_DBA_BWMST,
				      ZX201_REG_DBA_BWMDAT0,
				      ZX201_REG_DBA_BWMDAT1,
				      target_mem, (uint32_t)i,
				      entries[i].hi, entries[i].lo);
		if (rc < 0)
			goto release;
	}

	(void)zx201_reg_write(ctx, cyc_reg, (uint32_t)cycles);
	/* dba_cbac (0x030a44): BIT8=swovr (atomic map switch), BIT0=cbae (enable) */
	(void)zx201_reg_write(ctx, ZX201_REG_DBA_CBAC, 0x00010101U);
	ctx->dba_active = true;
	rc = 0;

release:
	/* Release BWmap bus back to hardware DTX (tdmdba_bwm_opt_done: 0x030aca=0) */
	(void)zx201_reg_write(ctx, ZX201_REG_DBA_CPU_CTRL, 0x00000000U);
	if (rc < 0)
		fprintf(stderr, "zte-fttrd: BWmap commit failed (%d)\n", rc);
	return rc;
}

/* Factory BwMapInitToHW: idle map in both banks, both played without a count */
static int zx201_dba_init_maps(struct fttr_ctx *ctx, uint32_t id)
{
	const struct zx201_bwm_entry idle =
		zx201_make_bwm(0x0fffU, 0, 0,
			       ZX201_BWM_EMPTY_ACCESS | ZX201_BWM_END_OF_FRM |
			       ZX201_BWM_END_OF_MAP);

	if (zx201_write_checked(ctx, ZX201_REG_DBA_CPU_CTRL, 0x00000001U, id, "dba_force_on") < 0 ||
	    zx201_write_checked(ctx, ZX201_REG_DBA_CBAC, 0x00000000U, id, "dba_cbac_off") < 0)
		return -EIO;
	for (uint32_t bank = 0; bank < 2; bank++) {
		if (zx201_ind_write2(ctx, ZX201_REG_DBA_BWMCMD, ZX201_REG_DBA_BWMST,
				     ZX201_REG_DBA_BWMDAT0, ZX201_REG_DBA_BWMDAT1,
				     bank, 0, idle.hi, idle.lo) < 0)
			return -EIO;
	}
	if (zx201_write_checked(ctx, ZX201_REG_DBA_CYCMAPA_G, 0U, id, "dba_cycmapa_g") < 0 ||
	    zx201_write_checked(ctx, ZX201_REG_DBA_CYCMAPB_G, 0U, id, "dba_cycmapb_g") < 0)
		return -EIO;
	if (!zx201_dba_wait(ctx, ZX201_REG_DBA_CBAC, 1U << 16, 1U << 16))
		fprintf(stderr, "zte-fttrd: BWmap engine not ready, enabling anyway\n");
	if (zx201_write_checked(ctx, ZX201_REG_DBA_CBAC, 0x00010001U, id, "dba_cbac_on") < 0 ||
	    zx201_write_checked(ctx, ZX201_REG_DBA_CPU_CTRL, 0U, id, "dba_force_off") < 0)
		return -EIO;
	return 0;
}

static void zx201_dba_rebuild_steady_map(struct fttr_ctx *ctx)
{
	struct zx201_bwm_entry map[FTTR_MAX_ONUS * 2 + 2];
	int online_slots[FTTR_MAX_ONUS];
	int n_on = 0;

	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		if (ctx->onus[i].present && ctx->onus[i].online && !ctx->onus[i].blocked)
			online_slots[n_on++] = i;
	}

	if (n_on == 0) {
		/* Idle empty map so no spurious upstream grants occur */
		map[0] = zx201_make_bwm(0x0fffU, 0, 0,
					ZX201_BWM_EMPTY_ACCESS |
					ZX201_BWM_END_OF_FRM |
					ZX201_BWM_END_OF_MAP);
		(void)zx201_dba_commit_bwmap(ctx, map, 1, 0);
		return;
	}

	/* Split the 19440-byte upstream frame evenly across all online ONUs. Each
	 * ONU sends one burst holding two adjacent allocations: OMCI + PLOAM
	 * (alloc_id = onu_id) and data (alloc_id = 0x100 + onu_id). As separate
	 * bursts the second one would need its own preamble gap.
	 */
	const uint16_t omci_len = 256;
	const uint16_t share = (uint16_t)((19300U - 64U) / (uint32_t)n_on);
	int idx = 0;

	for (int k = 0; k < n_on; k++) {
		struct fttr_onu *o = &ctx->onus[online_slots[k]];
		uint16_t s1 = (uint16_t)(64U + (uint32_t)k * share);
		uint16_t s2 = (uint16_t)(s1 + omci_len);
		uint16_t e2 = (uint16_t)(s1 + share - FTTR_BURST_GAP - 1U);
		uint32_t f2 = ZX201_BWM_LAST_OF_BURST;

		if (k == n_on - 1)
			f2 |= ZX201_BWM_END_OF_FRM | ZX201_BWM_END_OF_MAP;
		map[idx++] = zx201_make_bwm(o->onu_id, s1, (uint16_t)(s2 - 1U),
					    ZX201_BWM_FIRST_OF_BURST |
					    ZX201_BWM_PLOAM_EN);
		map[idx++] = zx201_make_bwm(o->alloc_id, s2, e2, f2);
	}
	(void)zx201_dba_commit_bwmap(ctx, map, idx, 0);
}

/* alt: listen with the second reset lead; ONUs in O5 may lose a few frames */
static void zx201_dba_open_quiet_window(struct fttr_ctx *ctx, uint16_t alloc_id,
					bool is_sn, bool alt)
{
	/* Factory Sub_GponRangingWndBuild (xpondrvARM32.bin @ 0x20cb5c + 0x26f3c8) 4-entry QW:
	 * Entry 0 (Frame 0):   0x850ff000 (FIRST|RANG_WIN|END_OF_FRM, 30..19439)
	 * Entry 1 (Frame 1a):  0x040ff000 (RANG_WIN, 0..14200)
	 * Entry 2 (Frame 1b):  SN_Request / Ranging_Request (14201..14213)
	 * Entry 3 (Frame 1c):  0x470ff000 (LAST|RANG_WIN|END_OF_FRM|END_OF_MAP, 14214..19400)
	 */
	struct zx201_bwm_entry qwin[4];
	uint32_t f_grant = ZX201_BWM_FIRST_OF_BURST | ZX201_BWM_LAST_OF_BURST |
			   ZX201_BWM_PLOAM_EN |
			   (is_sn ? ZX201_BWM_SN_ACCESS : ZX201_BWM_RANG_ACCESS);

	qwin[0] = zx201_make_bwm(0x00ffU, 30, 19439,
				 ZX201_BWM_FIRST_OF_BURST | ZX201_BWM_RANG_WIN |
				 ZX201_BWM_END_OF_FRM);
	qwin[1] = zx201_make_bwm(0x00ffU, 0, 14200, ZX201_BWM_RANG_WIN);
	qwin[2] = zx201_make_bwm(alloc_id, 14201, 14213, f_grant);
	qwin[3] = zx201_make_bwm(0x00ffU, 14214, 19400,
				 ZX201_BWM_LAST_OF_BURST | ZX201_BWM_RANG_WIN |
				 ZX201_BWM_END_OF_FRM | ZX201_BWM_END_OF_MAP);
	/* The chip falls back to the steady map by itself after these cycles */
	if (alt)
		zx201_urx_set_lead(ctx, ZX201_LEAD_ALT);
	(void)zx201_dba_commit_bwmap(ctx, qwin, 4, FTTR_QWIN_CYCLES);
	usleep(FTTR_QWIN_CYCLES * 250U + 500U);
	if (alt)
		zx201_urx_set_lead(ctx, ZX201_LEAD_STEADY);
	/* Allow ONU random delay (0..48us) + round-trip + PLOAMu FIFO latch */
	usleep(3500);
}

static void zx201_send_ploamd_repeat(struct fttr_ctx *ctx, uint8_t onu_id,
				     uint8_t msg_id, const uint8_t payload[10],
				     int repeat)
{
	/* Hardware dplm_ctl=0x7 already transmits 3 copies per write */
	(void)repeat;
	(void)zx201_send_ploamd(ctx, onu_id, msg_id, payload);
	usleep(500);
}

static int zx201_online_count(const struct fttr_ctx *ctx)
{
	int n = 0;

	for (int i = 0; i < FTTR_MAX_ONUS; i++)
		n += ctx->onus[i].present && ctx->onus[i].online &&
		     !ctx->onus[i].blocked;
	return n;
}

static void zx201_send_ranging_time(struct fttr_ctx *ctx, const struct fttr_onu *o)
{
	uint8_t pl[10] = { 0 };	/* path = 0, EqD[31:0] BE */

	put_be32(&pl[1], o->eqd_bits + o->eqd_adj);
	zx201_send_ploamd_repeat(ctx, o->onu_id, 0x04U, pl, 3);
}

static void zx201_send_burst_length(struct fttr_ctx *ctx, uint8_t onu_id, uint8_t t3)
{
	const uint8_t pl[10] = { FTTR_T3_PRERANGED, t3 };

	zx201_send_ploamd_repeat(ctx, onu_id, 0x14U, pl, 3);
}

/*
 * Upstream errors of all ONUs over a sample: BIP errors plus lost bursts. Every
 * ONU fills its share of each frame, idle or not, so this covers the whole burst.
 */
static uint32_t zx201_upstream_errors(struct fttr_ctx *ctx, uint32_t ms)
{
	uint32_t frm[2] = { 0 }, sop[2] = { 0 }, bip[2] = { 0 };
	uint32_t n = (uint32_t)zx201_online_count(ctx);
	uint32_t want, got, lost;

	/* The frame counter is read inside the span of the others, so a delay
	 * between two reads cannot look like a lost burst. Renew the kernel
	 * laser lease around the sample sleep so long tuning never starves it.
	 */
	zx201_laser_lease_feed(ctx);
	(void)zx201_reg_read(ctx, ZX201_REG_URX_BIP_ERR, &bip[0]);
	(void)zx201_reg_read(ctx, ZX201_REG_UGTC_BURST_CNT, &sop[0]);
	(void)zx201_reg_read(ctx, ZX201_REG_DTX_SUPERCNT, &frm[0]);
	usleep(ms * 1000U);
	(void)zx201_reg_read(ctx, ZX201_REG_DTX_SUPERCNT, &frm[1]);
	(void)zx201_reg_read(ctx, ZX201_REG_UGTC_BURST_CNT, &sop[1]);
	(void)zx201_reg_read(ctx, ZX201_REG_URX_BIP_ERR, &bip[1]);
	zx201_laser_lease_feed(ctx);

	want = (frm[1] - frm[0]) * n;
	got = ((sop[1] >> 16) - (sop[0] >> 16)) & 0xffffU;
	lost = (want > got + 2U * n) ? want - got : 0U;
	return lost * FTTR_LOST_BURST_WEIGHT + ((bip[1] - bip[0]) & 0xffffffU);
}

/*
 * The defaults do not suit every ONU clock phase. Where they give errors, find a
 * preamble length and burst position that does not.
 */
static bool zx201_tune_onu(struct fttr_ctx *ctx, struct fttr_onu *o)
{
	static const struct {
		uint8_t t3, adj;
	} set[] = {
		{ FTTR_T3_RANGED, FTTR_EQD_ADJ_2X },
		{ 0x40U, 1U }, { 0x38U, 1U }, { 0x40U, 0U }, { 0x60U, 2U },
		{ 0x50U, 1U }, { 0x18U, 1U }, { 0x70U, 2U },
	};
	uint32_t before, best;
	uint8_t t3, adj;

	if (!ctx->urx_2x)
		return true;
	if (ctx->lease_lost)
		return false;
	before = zx201_upstream_errors(ctx, FTTR_TUNE_VERIFY_MS);
	if (ctx->lease_lost)
		return false;
	if (before <= FTTR_TUNE_MAX_ERRORS)
		return true;

	best = before;
	t3 = o->t3_ranged;
	adj = o->eqd_adj;
	for (size_t i = 0; i < sizeof(set) / sizeof(set[0]) && best; i++) {
		uint32_t err;

		if (ctx->lease_lost)
			return false;
		if (o->t3_ranged == set[i].t3 && o->eqd_adj == set[i].adj)
			continue;
		o->t3_ranged = set[i].t3;
		o->eqd_adj = set[i].adj;
		zx201_send_burst_length(ctx, o->onu_id, o->t3_ranged);
		zx201_send_ranging_time(ctx, o);
		usleep(5000);
		err = zx201_upstream_errors(ctx, FTTR_TUNE_SAMPLE_MS);
		if (!err && !ctx->lease_lost)
			err = zx201_upstream_errors(ctx, FTTR_TUNE_VERIFY_MS);
		if (ctx->lease_lost)
			return false;
		if (err < best) {
			best = err;
			t3 = o->t3_ranged;
			adj = o->eqd_adj;
		}
	}
	o->t3_ranged = t3;
	o->eqd_adj = adj;
	zx201_send_burst_length(ctx, o->onu_id, t3);
	zx201_send_ranging_time(ctx, o);
	fprintf(stderr, "zte-fttrd: onu=%u SN=%s receiver tuned, errors %u -> %u (preamble %u, EqD +%u)\n",
		o->onu_id, o->sn, before, best, t3, adj);
	return best <= FTTR_TUNE_MAX_ERRORS;
}

static void zx201_onu_offline(struct fttr_ctx *ctx, struct fttr_onu *o);

/*
 * No setting is clean. Losing the downstream makes the ONU lock again, most
 * likely with a better phase. Only done when no other ONU would be cut off.
 * Uses non-blocking uloop timer (fttr_schedule_relight) instead of usleep().
 */
static bool zx201_relock(struct fttr_ctx *ctx, struct fttr_onu *o,
			 int64_t mono_now, bool check_backoff)
{
	int64_t wait;

	if (zx201_online_count(ctx) != 1 || ctx->relocks >= FTTR_MAX_RELOCKS ||
	    ctx->relight_pending)
		return false;
	if (check_backoff && ctx->relock_mono > 0 &&
	    mono_now - ctx->relock_mono < ctx->relock_wait)
		return false;
	ctx->relocks++;
	ctx->relock_mono = mono_now;
	wait = ctx->relock_wait > 0 ? ctx->relock_wait * 2 : FTTR_RELOCK_MIN_SEC;
	if (wait < FTTR_RELOCK_MIN_SEC)
		wait = FTTR_RELOCK_MIN_SEC;
	if (wait > FTTR_RELOCK_MAX_SEC)
		wait = FTTR_RELOCK_MAX_SEC;
	ctx->relock_wait = wait;
	fprintf(stderr, "zte-fttrd: onu=%u SN=%s no clean receiver setting, restarting laser (%u/%u, next backoff %llds)\n",
		o->onu_id, o->sn, ctx->relocks, FTTR_MAX_RELOCKS, (long long)wait);
	zx201_onu_offline(ctx, o);
	(void)zx201_olt_set_laser(ctx, false);
	ctx->relight_pending = true;
	fttr_schedule_relight(ctx, (int)FTTR_RELOCK_MS);
	return true;
}

void zx201_olt_relight_complete(struct fttr_ctx *ctx)
{
	if (!ctx->relight_pending)
		return;
	ctx->relight_pending = false;
	if (!ctx->hw_ready || !ctx->cfg.enabled || !ctx->bosa.calibrated)
		return;
	(void)zx201_olt_set_laser(ctx, true);
}

/* Every online ONU goes offline: the downstream is gone */
void zx201_olt_drop_onus(struct fttr_ctx *ctx)
{
	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		if (ctx->onus[i].online)
			zx201_onu_offline(ctx, &ctx->onus[i]);
	}
}

void zx201_olt_laser_lease_lost(struct fttr_ctx *ctx)
{
	bool relight = ctx->laser_on;

	zx201_olt_drop_onus(ctx);
	(void)zx201_olt_set_laser(ctx, false);
	if (!relight || !ctx->hw_ready || !ctx->cfg.enabled || !ctx->bosa.calibrated)
		return;
	fprintf(stderr, "zte-fttrd: switching the 1490nm laser on again\n");
	ctx->relight_pending = true;
	fttr_schedule_relight(ctx, (int)FTTR_RELOCK_MS);
}

/*
 * Continuous 100%-duty-cycle BIP counter delta monitor with burst-loss guard
 * and exponential relock backoff.
 */
static void zx201_watch_upstream(struct fttr_ctx *ctx, int64_t mono_now)
{
	uint32_t online = (uint32_t)zx201_online_count(ctx);
	uint32_t bip = 0, sop = 0, frm = 0, delta;
	uint32_t frm_delta, want, got;
	struct fttr_onu *single = NULL;
	int64_t clean_need;
	bool ok = true;

	if (!ctx->urx_2x || !online || ctx->relight_pending) {
		ctx->bip_watch_valid = false;
		ctx->bip_watch_online = 0;
		ctx->us_bad_ticks = 0;
		return;
	}
	if (zx201_reg_read(ctx, ZX201_REG_URX_BIP_ERR, &bip) != 0 ||
	    zx201_reg_read(ctx, ZX201_REG_UGTC_BURST_CNT, &sop) != 0 ||
	    zx201_reg_read(ctx, ZX201_REG_DTX_SUPERCNT, &frm) != 0)
		return;

	if (!ctx->bip_watch_valid || ctx->bip_watch_online != online) {
		ctx->bip_watch_prev = bip;
		ctx->bip_watch_prev_sop = sop;
		ctx->bip_watch_prev_frm = frm;
		ctx->bip_watch_online = online;
		ctx->bip_watch_valid = true;
		ctx->bip_watch_last_delta = 0;
		ctx->bip_clean_since_mono = mono_now;
		ctx->us_bad_ticks = 0;
		return;
	}

	delta = (bip - ctx->bip_watch_prev) & 0xffffffU;
	frm_delta = frm - ctx->bip_watch_prev_frm;
	want = frm_delta * online;
	got = ((sop >> 16) - (ctx->bip_watch_prev_sop >> 16)) & 0xffffU;
	ctx->bip_watch_prev = bip;
	ctx->bip_watch_prev_sop = sop;
	ctx->bip_watch_prev_frm = frm;
	ctx->bip_watch_last_delta = delta;
	ctx->bip_watch_total += delta;

	/* Hardly a burst from the ONU(s): gone/unplugged, not marginal clock phase */
	if (frm_delta < 0x10000U && want > 0U && want < 0xe000U &&
	    got <= want / 8U) {
		ctx->us_bad_ticks = 0;
		return;
	}

	if (delta == 0U) {
		ctx->us_bad_ticks = 0;
		clean_need = ctx->relock_wait > FTTR_RELOCK_CLEAN_SEC ?
			     ctx->relock_wait : FTTR_RELOCK_CLEAN_SEC;
		if (ctx->relocks > 0 && ctx->bip_clean_since_mono > 0 &&
		    (mono_now - ctx->bip_clean_since_mono) >= clean_need) {
			ctx->relocks = 0;
			ctx->relock_wait = FTTR_RELOCK_MIN_SEC;
		}
		return;
	}

	ctx->bip_clean_since_mono = mono_now;
	if (++ctx->us_bad_ticks < FTTR_TUNE_BAD_TICKS &&
	    delta <= FTTR_BIP_BURST_THRESH)
		return;

	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		if (ctx->onus[i].online) {
			single = &ctx->onus[i];
			break;
		}
	}

	/* Recurring errors soon after a runtime retune indicate a bad sub-bit
	 * clock phase: relock (subject to exponential backoff) for a single ONU.
	 */
	if (online == 1U && single && ctx->tune_mono > 0 &&
	    (mono_now - ctx->tune_mono) <= FTTR_RELOCK_CLEAN_SEC) {
		fprintf(stderr, "zte-fttrd: onu=%u SN=%s BIP errors recurred (%u) after retune, relocking\n",
			single->onu_id, single->sn, delta);
		if (zx201_relock(ctx, single, mono_now, true)) {
			ctx->bip_watch_valid = false;
			ctx->us_bad_ticks = 0;
			ctx->tune_mono = mono_now;
			return;
		}
	}

	if (mono_now - ctx->tune_mono < ctx->tune_wait)
		return;

	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		if (ctx->onus[i].online)
			ok = zx201_tune_onu(ctx, &ctx->onus[i]) && ok;
	}
	ctx->bip_watch_valid = false;
	ctx->us_bad_ticks = 0;
	ctx->tune_mono = mono_now;
	if (!ok && online == 1U && single &&
	    zx201_relock(ctx, single, mono_now, true))
		return;
	ctx->tune_wait = ok ? FTTR_TUNE_MIN_SEC : ctx->tune_wait * 2;
	if (ctx->tune_wait < FTTR_TUNE_MIN_SEC)
		ctx->tune_wait = FTTR_TUNE_MIN_SEC;
	if (ctx->tune_wait > FTTR_TUNE_MAX_SEC)
		ctx->tune_wait = FTTR_TUNE_MAX_SEC;
}

/*
 * Factory GetEqdValue(): EqD = Teqd + expected - actual arrival. The frame
 * numbers are modulo 16. Without Teqd the result wraps to almost 16 frames;
 * the ONU then answers nowhere near the slot the receiver listens to.
 */
static uint32_t zx201_calc_eqd(uint32_t info3, uint32_t info4)
{
	uint32_t exp_frm = info3 & 0x0fU;
	uint32_t act_frm = (info3 >> 4) & 0x0fU;
	uint32_t bit_shift = (info3 >> 13) & 0x07U;
	uint32_t exp_start = (info4 >> 16) & 0xffffU;
	uint32_t act_start = info4 & 0xffffU;

	if (act_frm < exp_frm)
		act_frm += 16U;
	exp_frm += FTTR_TEQD_FRAMES;

	int64_t eqd = ((int64_t)exp_frm - act_frm) * FTTR_FRAME_BITS +
		      ((int64_t)exp_start - act_start) * 8 - bit_shift;

	return (eqd > 0) ? (uint32_t)eqd : 0U;
}

/* Returns: 1 = valid CRC-OK PLOAMu, 0 = FIFO empty, -1 = popped CRC-error entry */
static int zx201_pop_ploamu(struct fttr_ctx *ctx, uint8_t *onu_id,
			    uint8_t *msg_id, uint8_t data[10],
			    uint32_t *info3, uint32_t *info4)
{
	uint32_t sta = 0, d0 = 0, d1 = 0, d2 = 0, i3 = 0, i4 = 0;

	if (zx201_reg_read(ctx, ZX201_REG_UPPPFDTS, &sta) < 0 || !(sta & 1U))
		return 0;

	(void)zx201_reg_read(ctx, ZX201_REG_UPPPFDT0, &d0);
	(void)zx201_reg_read(ctx, ZX201_REG_UPPPFDT1, &d1);
	(void)zx201_reg_read(ctx, ZX201_REG_UPPPFDT2, &d2);
	(void)zx201_reg_read(ctx, ZX201_REG_UPPPFDT3, &i3);
	(void)zx201_reg_read(ctx, ZX201_REG_UPPPFDT4, &i4);
	/* Pop FIFO entry (set_gurx_ploamu_state: write 1 to 0x03022c) */
	(void)zx201_reg_write(ctx, ZX201_REG_UPPPFDTS, 1U);

	/* Skip if hardware CRC error bit (upppfdt3 BIT9) is set */
	if (i3 & (1U << 9))
		return -1;

	*onu_id = (uint8_t)((d0 >> 24) & 0xffU);
	*msg_id = (uint8_t)((d0 >> 16) & 0xffU);
	data[0] = (uint8_t)((d0 >> 8) & 0xffU);
	data[1] = (uint8_t)(d0 & 0xffU);
	data[2] = (uint8_t)((d1 >> 24) & 0xffU);
	data[3] = (uint8_t)((d1 >> 16) & 0xffU);
	data[4] = (uint8_t)((d1 >> 8) & 0xffU);
	data[5] = (uint8_t)(d1 & 0xffU);
	data[6] = (uint8_t)((d2 >> 24) & 0xffU);
	data[7] = (uint8_t)((d2 >> 16) & 0xffU);
	data[8] = (uint8_t)((d2 >> 8) & 0xffU);
	data[9] = (uint8_t)(d2 & 0xffU);
	*info3 = i3;
	*info4 = i4;
	return 1;
}

/* *garbled: number of messages that arrived with a CRC error */
static bool zx201_drain_ploamu(struct fttr_ctx *ctx, bool *mask_changed,
			       unsigned int *garbled)
{
	uint8_t onu_id = 0, msg_id = 0, data[10];
	uint32_t info3 = 0, info4 = 0;
	bool got_any = false;
	int64_t mono_now = fttr_mono_sec();

	/* A quiet window is answered many times over; drain the whole backlog */
	for (int n = 0; n < 256; n++) {
		int prc = zx201_pop_ploamu(ctx, &onu_id, &msg_id, data, &info3, &info4);
		if (prc == 0)
			break;
		if (prc < 0) {
			(*garbled)++;
			continue;
		}
		got_any = true;

		bool is_sn = (info3 & (1U << 10)) != 0;
		bool is_rg = (info3 & (1U << 8)) != 0;

		if (msg_id == 0x01U && is_sn) {
			/* O2/O3: Serial_Number_ONU received during SN_Request Quiet Window */
			char sn_str[17];
			format_gpon_sn(data, sn_str);
			struct fttr_onu *o = alloc_or_find_onu(ctx, sn_str, data);
			if (!o || o->blocked || (!ctx->cfg.auto_auth && !o->whitelisted))
				continue;

			o->last_seen_mono = mono_now;
			/* Repeated answers to the same SN_Request need one Assign_ONU-ID */
			if (o->state == ONU_STATE_O4_RANGING && o->assign_mono == mono_now)
				continue;
			/* Restarted before it was missed: its old grants would
			 * collide with the ranging window.
			 */
			if (o->online) {
				zx201_onu_offline(ctx, o);
				*mask_changed = true;
			}
			o->assign_mono = mono_now;
			o->state = ONU_STATE_O4_RANGING;
			/* Send ITU-T G.984.3 Assign_ONU-ID (msg_id=0x03) 3x */
			uint8_t assign_pl[10];
			assign_pl[0] = o->onu_id;
			memcpy(&assign_pl[1], o->raw_sn, 8);
			assign_pl[9] = 0x00;
			zx201_send_ploamd_repeat(ctx, 0xffU, 0x03U, assign_pl, 3);
			/* Enable default Alloc-ID (= onu_id) in GURX T-CONT table */
			(void)zx201_set_tcont_entry(ctx, o->onu_id, o->onu_id, true);
			fprintf(stderr, "zte-fttrd: O3->O4 discovered SN=%s -> Assign_ONU-ID=%u\n",
				o->sn, o->onu_id);
		} else if (msg_id == 0x01U && is_rg && onu_id < FTTR_MAX_ONUS) {
			/* O4->O5: Ranging response received -> compute EqD & activate ONU */
			struct fttr_onu *o = &ctx->onus[onu_id];
			if (!o->present || o->blocked)
				continue;
			/* Later copies would restart OMCI provisioning every time */
			if (o->state != ONU_STATE_O4_RANGING) {
				o->last_seen_mono = mono_now;
				continue;
			}

			uint32_t eqd = zx201_calc_eqd(info3, info4);
			o->eqd_bits = eqd;
			o->distance_m = (eqd < FTTR_EQD_AT_ZERO_M) ?
					((double)(FTTR_EQD_AT_ZERO_M - eqd) * 0.0804) : 0.0;
			o->last_seen_mono = mono_now;
			if (!o->online)
				o->online_since_mono = mono_now;
			o->online = true;
			o->state = ONU_STATE_O5_OPERATION;

			/* 1. Extended_Burst_Length (0x14) and Ranging_Time (0x04) */
			o->eqd_adj = ctx->urx_2x ? FTTR_EQD_ADJ_2X : 0U;
			o->t3_ranged = FTTR_T3_RANGED;
			zx201_send_burst_length(ctx, o->onu_id, o->t3_ranged);
			zx201_send_ranging_time(ctx, o);

			/* 2. Configure_Port-ID (msg_id=0x0e): activate OMCC GEM = onu_id */
			uint8_t cp_pl[10] = { 0 };
			cp_pl[0] = 0x01; /* activate */
			cp_pl[1] = (uint8_t)((o->omci_gem >> 4) & 0xffU);
			cp_pl[2] = (uint8_t)((o->omci_gem & 0x0fU) << 4);
			zx201_send_ploamd_repeat(ctx, o->onu_id, 0x0eU, cp_pl, 3);

			/* 3. Assign_Alloc-ID (msg_id=0x0a): Data T-CONT = 0x100 + onu_id */
			uint8_t aa_pl[10] = { 0 };
			aa_pl[0] = (uint8_t)((o->alloc_id >> 4) & 0xffU);
			aa_pl[1] = (uint8_t)((o->alloc_id & 0x0fU) << 4);
			aa_pl[2] = 0x01; /* GPON GEM payload */
			zx201_send_ploamd_repeat(ctx, o->onu_id, 0x0aU, aa_pl, 3);

			/* 4. Configure ZX279201 GURX Alloc-ID & URSM GEM destinations */
			(void)zx201_set_tcont_entry(ctx, o->onu_id, o->onu_id, true);
			(void)zx201_set_tcont_entry(ctx, o->alloc_id, o->onu_id, true);
			(void)zx201_set_gem_dest(ctx, o->omci_gem, 2U); /* 2 = CPU OMCI 0x0701 */
			(void)zx201_set_gem_dest(ctx, o->data_gem, 1U); /* 1 = ETH DATA 0x0702 */
			(void)zx201_set_gem_dest(ctx, 0x0ffdU, 1U);     /* Multicast GEM */
			(void)zx201_set_gem_dest(ctx, 0x0ffeU, 1U);     /* Broadcast GEM */

			/* 5. Commit steady-state DBA BWmap, tune the receiver and
			 *    trigger OMCI provisioning
			 */
			zx201_dba_rebuild_steady_map(ctx);
			usleep(20000);
			if (!zx201_tune_onu(ctx, o)) {
				if (zx201_relock(ctx, o, mono_now, false)) {
					*mask_changed = true;
					return true;
				}
			}
			ctx->bip_watch_valid = false;
			ctx->bip_clean_since_mono = mono_now;
			o->prov_tries = 0;
			(void)omci_olt_provision_onu(ctx, o);
			*mask_changed = true;
			fprintf(stderr, "zte-fttrd: O4->O5 ONLINE onu=%u SN=%s EqD=%u bits (~%.1fm) omci_gem=%u data_gem=0x%x\n",
				o->onu_id, o->sn, eqd, o->distance_m,
				o->omci_gem, o->data_gem);
		} else if (onu_id < FTTR_MAX_ONUS && ctx->onus[onu_id].present) {
			/* Keepalive PLOAMu from active ONU (e.g. Acknowledge 0x09, REI 0x08) */
			ctx->onus[onu_id].last_seen_mono = mono_now;
		}
	}
	return got_any;
}

static void zx201_onu_offline(struct fttr_ctx *ctx, struct fttr_onu *o)
{
	static const uint8_t none[10];

	/* Deactivate_ONU-ID (0x05): an ONU still in O5 ignores SN_Request, so
	 * without this it would never register again.
	 */
	zx201_send_ploamd_repeat(ctx, o->onu_id, 0x05U, none, 3);

	/* Per-ONU ZCAM flush only; NEVER global flow_offload_flush (#136) */
	o->online = false;
	o->state = ONU_STATE_OFFLINE;
	o->online_since_mono = 0;
	(void)zx201_set_tcont_entry(ctx, o->alloc_id, o->onu_id, false);
	(void)zx201_set_gem_dest(ctx, o->omci_gem, 0U);
	(void)zx201_set_gem_dest(ctx, o->data_gem, 0U);
	fttr_flush_onu_datapath(o->onu_id);
	zx201_dba_rebuild_steady_map(ctx);
}

/*
 * Type 3 preamble to announce during discovery. The broadcast reaches ONUs in O5
 * too, and the wrong length costs them frames until the directed message follows,
 * so use the length they have. *mixed: they do not all have the same.
 */
static uint8_t zx201_discovery_t3(const struct fttr_ctx *ctx, bool *mixed)
{
	uint8_t t3 = 0;

	*mixed = false;
	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		const struct fttr_onu *o = &ctx->onus[i];

		if (!o->online)
			continue;
		if (t3 && o->t3_ranged != t3)
			*mixed = true;
		t3 = o->t3_ranged;
	}
	return t3 ? t3 : FTTR_T3_RANGED;
}

bool zx201_olt_poll_ploam_and_ranging(struct fttr_ctx *ctx)
{
	uint32_t rogue = 0, ploam_cnt = 0;
	unsigned int garbled = 0;
	bool mask_changed = false;
	bool active = false;
	int64_t mono_now = fttr_mono_sec();

	if (!ctx->hw_ready || !ctx->laser_on)
		return false;

	ctx->poll_tick++;

	/* 1. Check hardware rogue continuous-laser detector */
	if (ctx->cfg.rogue_detect &&
	    zx201_reg_read(ctx, ZX201_REG_ROGUE_RESULT, &rogue) == 0 &&
	    (rogue & 0x80000000U)) {
		uint8_t bad_id = (uint8_t)(rogue & 0x0fU);
		ctx->rogue_alarm = true;
		ctx->rogue_slot = bad_id;
		active = true;
		if (ctx->onus[bad_id].present && !ctx->onus[bad_id].blocked)
			(void)zx201_olt_isolate_onu(ctx, bad_id, true);
	}

	/* 2. Drain any pending upstream PLOAMu messages first */
	if (zx201_drain_ploamu(ctx, &mask_changed, &garbled))
		active = true;

	/* 3. Process any ONUs waiting in O4 (Ranging) */
	bool has_ranging = false;
	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		struct fttr_onu *o = &ctx->onus[i];
		if (!o->present || o->blocked || o->state != ONU_STATE_O4_RANGING)
			continue;
		/* One ONU lost during ranging must not stop discovery of the others */
		if (mono_now - o->assign_mono > FTTR_ONU_RANGING_SEC) {
			fprintf(stderr, "zte-fttrd: ranging timeout onu=%u SN=%s\n",
				o->onu_id, o->sn);
			zx201_onu_offline(ctx, o);
			mask_changed = true;
			continue;
		}
		has_ranging = true;
		active = true;
		for (int n = 0; n < 2 && o->state == ONU_STATE_O4_RANGING; n++) {
			zx201_dba_open_quiet_window(ctx, o->onu_id, false, n & 1);
			(void)zx201_drain_ploamu(ctx, &mask_changed, &garbled);
			zx201_dba_rebuild_steady_map(ctx);
		}
	}

	/* 4. Periodically broadcast Upstream_Overhead (0x01) + Extended_Burst_Length (0x14)
	 *    + SN_Request Quiet Window (O2->O3)
	 */
	bool mixed_t3;
	uint8_t t3 = zx201_discovery_t3(ctx, &mixed_t3);

	if (!has_ranging &&
	    (ctx->poll_tick % (mixed_t3 ? 15U : 3U) == 1U || !ctx->dba_active)) {
		static const uint8_t overhead[10] = {
			0x20, 0x00, 0x00, 0xaa, 0xab, 0x59, 0x83, 0x00, 0x00, 0x00
		};
		zx201_send_ploamd_repeat(ctx, 0xffU, 0x01U, overhead, 3);
		zx201_send_burst_length(ctx, 0xffU, t3);
		for (int i = 0; i < FTTR_MAX_ONUS; i++) {
			const struct fttr_onu *o = &ctx->onus[i];

			if (o->online && o->t3_ranged != t3)
				zx201_send_burst_length(ctx, o->onu_id, o->t3_ranged);
		}
		/* The second reset lead is for an ONU that does not get through */
		int tries = garbled ? 6 : zx201_online_count(ctx) ? 1 : 2;

		for (int n = 0; n < tries && !has_ranging; n++) {
			garbled = 0;
			zx201_dba_open_quiet_window(ctx, 0x00feU, true, n & 1);
			if (zx201_drain_ploamu(ctx, &mask_changed, &garbled))
				active = true;
			zx201_dba_rebuild_steady_map(ctx);
			if (garbled)
				tries = 6;
			for (int i = 0; i < FTTR_MAX_ONUS; i++)
				has_ranging |= ctx->onus[i].present &&
					       ctx->onus[i].state == ONU_STATE_O4_RANGING;
		}
	}

	/* 5. Monitor verified upstream PLOAM CRC-OK counter (0x030234) */
	if (zx201_reg_read(ctx, ZX201_REG_PLOAMU_OK, &ploam_cnt) == 0 &&
	    (ploam_cnt & 0xffffU) > 0)
		active = true;

	/* 6. Age out silent ONUs using monotonic clock & sample live burst RSSI */
	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		struct fttr_onu *o = &ctx->onus[i];
		if (!o->present || !o->online)
			continue;
		if (o->last_seen_mono > 0 &&
		    (mono_now - o->last_seen_mono) > FTTR_ONU_STALE_SEC) {
			fprintf(stderr, "zte-fttrd: onu=%u SN=%s silent for %llds, offline\n",
				o->onu_id, o->sn, (long long)FTTR_ONU_STALE_SEC);
			zx201_onu_offline(ctx, o);
			mask_changed = true;
			continue;
		}
		active = true;
		(void)zx201_reg_write(ctx, ZX201_REG_RSSI_TRIG,
				      0xc100002bU | ((uint32_t)o->onu_id << 8));
		usleep(1000);
		o->olt_rx_dbm = ux3326_sample_burst_rssi_dbm(ctx);
		/* Each attempt starts with a MIB Reset, so back off and give up */
		if (o->state == ONU_STATE_O5_OPERATION && !o->prov_phase &&
		    o->prov_tries < FTTR_OMCI_MAX_TRIES &&
		    mono_now - o->provision_mono >=
		    (FTTR_OMCI_RETRY_SEC << (o->prov_tries ? o->prov_tries - 1U : 0U))) {
			(void)omci_olt_provision_onu(ctx, o);
			fprintf(stderr, "zte-fttrd: onu=%u SN=%s OMCI provisioning retry, attempt %u\n",
				o->onu_id, o->sn, o->prov_tries);
		}
		(void)omci_olt_poll_onu_telemetry(ctx, o);
	}

	zx201_watch_upstream(ctx, mono_now);

	if (mask_changed)
		fttr_sync_datapath_sysfs(ctx, false);
	zx201_led_update(ctx);
	return active;
}

int zx201_olt_isolate_onu(struct fttr_ctx *ctx, uint8_t onu_id, bool isolate)
{
	if (onu_id >= FTTR_MAX_ONUS || !ctx->onus[onu_id].present)
		return -ENOENT;
	struct fttr_onu *o = &ctx->onus[onu_id];
	/* ITU-T G.984.3 Table 9.2 Disable_Serial_Number (msg_id = 0x06):
	 * byte 3 = 0xFF (disable matching SN) / 0x00 (re-enable matching SN),
	 * bytes 4..11 = 8-byte raw ONU Serial_Number.
	 */
	uint8_t msg[10] = { isolate ? 0xffU : 0x00U };

	if (!o->raw_sn[0] && !o->raw_sn[1] && o->sn[0])
		zx201_parse_gpon_sn(o->sn, o->raw_sn);
	memcpy(msg + 1, o->raw_sn, 8);

	o->blocked = isolate;
	if (isolate) {
		o->online = false;
		o->online_since_mono = 0;
		o->state = ONU_STATE_ROGUE_ISOLATED;
		fttr_flush_onu_datapath(onu_id);
	} else {
		o->state = ONU_STATE_OFFLINE;
	}
	fttr_sync_datapath_sysfs(ctx, false);
	return zx201_send_ploamd(ctx, 0xffU, 0x06U, msg);
}

int zx201_olt_reboot_onu(struct fttr_ctx *ctx, uint8_t onu_id)
{
	if (onu_id >= FTTR_MAX_ONUS || !ctx->onus[onu_id].present)
		return -ENOENT;
	/* Deactivate_ONU-ID PLOAMd (msg_id = 0x05) triggers clean ONU re-ranging */
	uint8_t msg[10] = {0};

	ctx->onus[onu_id].online = false;
	ctx->onus[onu_id].online_since_mono = 0;
	ctx->onus[onu_id].state = ONU_STATE_OFFLINE;
	fttr_flush_onu_datapath(onu_id);
	fttr_sync_datapath_sysfs(ctx, false);
	return zx201_send_ploamd(ctx, onu_id, 0x05U, msg);
}

void zx201_led_update(struct fttr_ctx *ctx)
{
	static int last_val = -1;
	bool muted = (access("/var/run/zte-leds-muted", F_OK) == 0);
	bool any_online = false;

	for (int i = 0; i < FTTR_MAX_ONUS; i++) {
		if (ctx->onus[i].present && ctx->onus[i].online) {
			any_online = true;
			break;
		}
	}
	int want = (!muted && ctx->laser_on && any_online) ? 1 : 0;
	if (want == last_val)
		return;
	int fd = open("/sys/class/leds/green:fttr/brightness", O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	const char *val = want ? "1" : "0";
	if (write(fd, val, 1) == 1)
		last_val = want;
	close(fd);
}
