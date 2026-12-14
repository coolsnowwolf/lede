/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef ZTE_FTTRD_H
#define ZTE_FTTRD_H

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#define FTTR_MAX_ONUS		16
#define FTTR_MAX_UNIS		4
#define UX3326_I2C_ADDR		0x60
#define UX3326_CAL_SIZE		1344
#define FTTR_ONU_STALE_SEC	30LL

/* ZX279201 /dev/peripheral ioctl ABI (matches drivers/mfd/zx279201.c) */
#define ZX201_IOC_READ		0x35
#define ZX201_IOC_WRITE		0x36

/* ZX279201 FPP SPI Word Addresses (verified against g_fpp_reg_info & zx279201.c) */
#define ZX201_REG_INIT_STA		0x000005U
#define ZX201_REG_SERDES_RST_STA	0x000009U
#define ZX201_REG_OPTICAL_STA		0x00000aU
#define ZX201_REG_GPIO_OUT		0x000038U
#define ZX201_REG_CHIP_ID		0x00004cU
#define ZX201_REG_TX_DIS		0x004400U
#define ZX201_UX3326_RST_N_BIT		(1U << 6)
#define ZX201_REG_GPON_RST_HW		0x030030U /* gpon_glrst_hw */
#define ZX201_REG_GPON_RST_SOFT		0x030031U /* gpon_glrst_soft */
#define ZX201_REG_GPON_INT_STA		0x030032U
#define ZX201_REG_GPON_INT_EN		0x030033U
#define ZX201_REG_GPON_INIT_DONE	0x030035U /* gpon_initial_done */
#define ZX201_REG_ROGUE_CFG0		0x030055U /* greg_rogue_cfg0 */
#define ZX201_REG_ROGUE_RESULT		0x030058U /* greg_rogue_result */
#define ZX201_REG_GIANT_FRAME_EN	0x030064U /* giant_frame_en */
#define ZX201_REG_URX_DEL_CFG0		0x030223U /* delcfg (mod=5 raw=0x1088c) */
#define ZX201_REG_URX_WIN_CFG		0x030224U /* wincfg (mod=5 raw=0x10890) */
#define ZX201_REG_RSSI_TRIG		0x03022dU /* pon_power (mod=5 raw=0x108b4) */
#define ZX201_REG_PLOAMU_ERR		0x030233U /* plm_crc_err_cnt */
#define ZX201_REG_PLOAMU_OK		0x030234U /* plm_crc_ok_cnt */
#define ZX201_REG_URX_INIT_DONE		0x030236U /* urx_init_done: BIT0=urxr, BIT1=udbr */
#define ZX201_REG_URX_CFG		0x030287U /* gpon urx_cfg (RO dbg) */
#define ZX201_REG_UGTC_PLOAM_CNT	0x0302a2U /* ugtc_ploam_cnt */
#define ZX201_REG_PLOAMD_CTRL		0x0304a0U /* dplm_ctl (mod=5 raw=0x11280) */
#define ZX201_REG_PLOAMD_DATA0		0x0304a1U /* dplm_data0 (mod=5 raw=0x11284) */
#define ZX201_REG_PLOAMD_DATA1		0x0304a2U /* dplm_data1 (mod=5 raw=0x11288) */
#define ZX201_REG_PLOAMD_DATA2		0x0304a3U /* dplm_data2 (mod=5 raw=0x1128c) */
#define ZX201_REG_PLOAMD_STA		0x0304a4U /* cpu_sendplm_cntdplm_sta */
#define ZX201_REG_OMCI_CFG_DAH		0x050002U /* mod=1 raw=0x408 */
#define ZX201_REG_OMCI_CFG_DAL_SAH	0x050003U /* mod=1 raw=0x40c */
#define ZX201_REG_OMCI_CFG_SAL		0x050004U /* mod=1 raw=0x410 */
#define ZX201_REG_OMCI_CFG_TPID		0x050005U /* mod=1 raw=0x414 */
#define ZX201_REG_ETH_CFG_TPID		0x050006U /* mod=1 raw=0x418 */
#define ZX201_REG_PON_SERDES_PLL	0x0600d0U
#define ZX201_REG_PON_SERDES_RX		0x0600e4U
#define ZX201_REG_INNER_LINK		0x0b0021U

/* Monotonic seconds since boot (immune to RTC-less NTP wall-clock jumps) */
static inline int64_t fttr_mono_sec(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
		return (int64_t)ts.tv_sec;
	return 0;
}

enum fttr_onu_state {
	ONU_STATE_OFFLINE = 0,
	ONU_STATE_O2_O3_SERIAL,
	ONU_STATE_O4_RANGING,
	ONU_STATE_O5_OPERATION,
	ONU_STATE_OMCI_SYNCED,
	ONU_STATE_ROGUE_ISOLATED,
};

struct fttr_uni_port {
	bool link_up;
	uint32_t speed_mbps;
	uint16_t vlan_id;
};

struct fttr_onu {
	bool present;
	bool online;
	bool whitelisted;
	bool blocked;
	uint8_t onu_id;
	enum fttr_onu_state state;
	uint8_t raw_sn[8];
	char sn[17];
	char alias[64];
	char model[32];
	char fw_ver[32];
	uint32_t eqd_bits;
	double distance_m;
	double olt_rx_dbm;	/* OLT burst RX power via 0x03022d + UX3326 */
	double onu_rx_dbm;	/* ONU remote RX power via OMCI ME 263 */
	double onu_tx_dbm;	/* ONU remote TX power via OMCI ME 263 */
	uint16_t omci_gem;
	uint16_t data_gem;
	uint16_t alloc_id;
	uint8_t uni_count;
	struct fttr_uni_port unis[FTTR_MAX_UNIS];
	uint32_t client_count;
	int64_t online_since_mono;
	int64_t last_seen_mono;
};

struct ux3326_ctx {
	int i2c_fd;
	int i2c_bus;
	bool cal_loaded;
	bool calibrated;
	int last_lut_idx;
	uint32_t poll_seq;
	uint32_t cal_crc32;
	uint8_t cal_buf[UX3326_CAL_SIZE];
	double tx_power_dbm;
	double bias_ma;
	double temp_c;
	double vcc_v;
};

struct fttr_cfg {
	bool enabled;
	bool auto_auth;
	bool hairpin;
	bool rogue_detect;
	uint32_t guaranteed_mbps;
	uint32_t max_mbps;
	uint16_t iptv_vlan;
};

struct fttr_ctx {
	int periph_fd;
	int omci_sock;
	int omci_ifindex;
	uint8_t host_mac[6];
	bool hw_ready;
	bool laser_on;
	bool rogue_alarm;
	int rogue_slot;
	bool sysfs_synced;
	uint32_t last_onu_mask;
	bool last_hairpin;
	uint32_t idle_ticks;
	struct fttr_cfg cfg;
	struct ux3326_ctx bosa;
	struct fttr_onu onus[FTTR_MAX_ONUS];
	uint16_t omci_tid_seq;
};

/* ux3326.c */
int ux3326_init(struct fttr_ctx *ctx);
int ux3326_diag(void);
void ux3326_poll_ddm_and_lut(struct fttr_ctx *ctx);
double ux3326_sample_burst_rssi_dbm(struct fttr_ctx *ctx);
void ux3326_close(struct fttr_ctx *ctx);

/* zx201_olt.c */
void zx201_parse_gpon_sn(const char *sn_str, uint8_t raw[8]);
int zx201_reg_read(struct fttr_ctx *ctx, uint32_t reg, uint32_t *val);
int zx201_reg_write(struct fttr_ctx *ctx, uint32_t reg, uint32_t val);
int zx201_olt_diag(void);
int zx201_olt_hw_init(struct fttr_ctx *ctx);
int zx201_olt_set_laser(struct fttr_ctx *ctx, bool on);
bool zx201_olt_poll_ploam_and_ranging(struct fttr_ctx *ctx);
int zx201_olt_isolate_onu(struct fttr_ctx *ctx, uint8_t onu_id, bool isolate);
int zx201_olt_reboot_onu(struct fttr_ctx *ctx, uint8_t onu_id);
void zx201_led_update(struct fttr_ctx *ctx);

/* omci_olt.c */
int omci_olt_open(struct fttr_ctx *ctx);
void omci_olt_handle_rx(struct fttr_ctx *ctx);
int omci_olt_provision_onu(struct fttr_ctx *ctx, struct fttr_onu *onu);
int omci_olt_poll_onu_telemetry(struct fttr_ctx *ctx, struct fttr_onu *onu);
void omci_olt_close(struct fttr_ctx *ctx);

/* zte_fttrd.c */
void fttr_sync_datapath_sysfs(struct fttr_ctx *ctx, bool force);
void fttr_flush_onu_datapath(uint8_t onu_id);

#endif /* ZTE_FTTRD_H */
