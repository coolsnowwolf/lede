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
#define UX3326S_CAL_SIZE	5744	/* bob_ux3326s.bin, last 4 bytes IEEE CRC32 LE */
#define UX3326_CAL_MAX		UX3326S_CAL_SIZE
#define FTTR_ONU_STALE_SEC	30LL
#define FTTR_ONU_RANGING_SEC	10LL	/* G.984.3 TO1: ONU falls back to O3 after 10 s in O4 */
#define FTTR_OMCI_RETRY_SEC	6LL	/* doubled after every attempt */
#define FTTR_OMCI_MAX_TRIES	5U
#define FTTR_OMCI_MAX_UNIS	8U
#define FTTR_OLT_EQUIPMENT_ID	"ZWRT-FTTR"	/* OLT-G, tells a ZWRT slave who its master is */
#define FTTR_FRAME_BITS		(19440U * 8U)	/* 125 us at 1.24416G upstream */
/* Pre-assigned delay (Teqd): the receiver expects every burst this many frames
 * after its grant. ZX201_REG_URX_TRDIS and the EqD sent to ONUs must agree.
 */
#define FTTR_TEQD_FRAMES	2U
#define FTTR_EQD_AT_ZERO_M	265300U		/* measured: 265249 bits over a few metres of fibre */
/* Gap between bursts of two ONUs, in bytes (factory GPON value). It has to hold
 * the guard time, preamble and delimiter sent ahead of StartTime (~42 bytes).
 */
#define FTTR_BURST_GAP		0x90U
#define FTTR_QWIN_CYCLES	4U	/* quiet windows played per discovery, 250 us each */
/* Type 3 preamble in bytes (Extended_Burst_Length): before and after ranging */
#define FTTR_T3_PRERANGED	0x28U
#define FTTR_T3_RANGED		0x20U
/* Bits added to the calculated EqD when the receiver oversamples twice: it moves
 * bursts that would sit on the edge between two samples.
 */
#define FTTR_EQD_ADJ_2X		1U
/* Receiver tuning: samples in ms, errors tolerated in a sample, pause between runs */
#define FTTR_TUNE_SAMPLE_MS	120U
#define FTTR_TUNE_VERIFY_MS	450U
#define FTTR_TUNE_WATCH_MS	60U
#define FTTR_TUNE_MAX_ERRORS	2U
#define FTTR_TUNE_BAD_TICKS	3U
#define FTTR_BIP_BURST_THRESH	4U
#define FTTR_RELOCK_CLEAN_SEC	60LL
#define FTTR_RELOCK_MIN_SEC	30LL
#define FTTR_RELOCK_MAX_SEC	600LL
#define FTTR_LOST_BURST_WEIGHT	8U	/* BIP errors a lost burst counts for */
#define FTTR_MAX_RELOCKS	3U
#define FTTR_RELOCK_MS		300U
#define FTTR_TUNE_MIN_SEC	30LL
#define FTTR_TUNE_MAX_SEC	600LL

/* Kernel laser lease (433-mfd-zx279201): while the laser is on, renew
 * periodically so a stuck or stopped daemon triggers kernel shutoff.
 */
#define FTTR_LASER_LEASE_MS	5000U
#define FTTR_LASER_LEASE_FEED_MS	1000
#define FTTR_LASER_LEASE_GAP_MS	500LL

enum fttr_lease_state {
	FTTR_LEASE_IDLE = 0,
	FTTR_LEASE_ARMED,
	FTTR_LEASE_UNSUPPORTED,
	FTTR_LEASE_ERROR,
};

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
#define ZX201_REG_GREG_XGPON_SEL	0x03004aU /* BIT11=oversampling_sel, BIT10=gpon_sym_sel */
#define ZX201_REG_ROGUE_CFG0		0x030055U /* greg_rogue_cfg0 */
#define ZX201_REG_ROGUE_RESULT		0x030058U /* greg_rogue_result */
#define ZX201_REG_GIANT_FRAME_EN	0x030064U /* giant_frame_en */
#define ZX201_REG_OPT_CTRL_CFG		0x030065U /* opt_ctrl_cfg: BIT3=tdm_opt_sel, BIT2=opt_txdis_pol */
#define ZX201_REG_URX_IND_CMD		0x030205U /* urx_ind_cmd: [28]=rw(0=WR,1=RD),[27:20]=mem_id,[19:0]=addr */
#define ZX201_REG_URX_IND_STA		0x030206U /* urx_ind_sta: BIT0=indirect_access_done */
#define ZX201_REG_URX_IND_DATA0		0x030207U /* urx_ind_data0 */
#define ZX201_REG_URX_TRDIS		0x030220U /* logic distance: [31:16]=bytes, [3:0]=frames */
#define ZX201_REG_URX_RXCFG		0x030221U /* rxcfg: BIT7=rx_bit_order_cfg */
#define ZX201_REG_URX_DEL_CFG0		0x030223U /* delcfg (mod=5 raw=0x1088c) */
#define ZX201_REG_URX_WIN_CFG		0x030224U /* wincfg (mod=5 raw=0x10890) */
#define ZX201_REG_URX_PONRST		0x030225U /* ponrst: BCDR reset timing/polarity, [23:16]=lead in bytes */
#define ZX201_REG_UPPPFDT0		0x030226U /* GPON GURX PLOAMu data0: onu_id|msg_id|d0|d1 */
#define ZX201_REG_UPPPFDT1		0x030227U /* GPON GURX PLOAMu data1: d2..d5 */
#define ZX201_REG_UPPPFDT2		0x030228U /* GPON GURX PLOAMu data2: d6..d9 */
#define ZX201_REG_UPPPFDT3		0x030229U /* GPON GURX PLOAMu info0: crc|onu|bshift|sn|crcerr|rg|afrm|efrm */
#define ZX201_REG_UPPPFDT4		0x03022aU /* GPON GURX PLOAMu info1: [31:16]=exp_start,[15:0]=act_sstart */
#define ZX201_REG_UPPPFDT5		0x03022bU /* GPON GURX PLOAMu info2: [4:0]=ind */
#define ZX201_REG_UPPPFDTS		0x03022cU /* GPON GURX PLOAMu FIFO status/ack: BIT0=updts */
#define ZX201_REG_RSSI_TRIG		0x03022dU /* pon_power (mod=5 raw=0x108b4) */
#define ZX201_REG_PLOAMU_ERR		0x030233U /* plm_crc_err_cnt */
#define ZX201_REG_PLOAMU_OK		0x030234U /* plm_crc_ok_cnt */
#define ZX201_REG_URX_INIT_DONE		0x030236U /* urx_init_done: BIT0=urxr, BIT1=udbr */
#define ZX201_REG_URX_CFG		0x030287U /* gpon urx_cfg (RO dbg) */
#define ZX201_REG_URX_BIP_ERR		0x030270U /* bip_err_cnt, 24 bits */
#define ZX201_REG_UGTC_BURST_CNT	0x0302a0U /* [31:16]=burst_sop_cnt, [15:0]=burst_eop_cnt */
#define ZX201_REG_UGTC_PLOAM_CNT	0x0302a2U /* ugtc_ploam_cnt */
#define ZX201_REG_URX_PON_201		0x030251U /* BIT18=urx2urc_sym_mode_sel, [13:0]=sn_dual_allocid */
#define ZX201_REG_URX_OPT_RSTCFG	0x030290U /* [31:16]=snrg_len, [9:0]=urx_opt_pretm */
#define ZX201_REG_URX_BCDR_RSTCFG	0x030291U /* BCDR hard reset pol/wid/pretm */
#define ZX201_REG_URX_BCDR_SETCFG	0x030292U /* BCDR hard set pol/wid/pretm */
#define ZX201_REG_DTX_TX_CFG		0x030400U /* dtx_tx_cfg: BIT5=bit_order, BIT4=aesen, BIT2=scren, BIT1=txen, BIT0=pondis_soft */
#define ZX201_REG_DTX_SUPERCNT		0x030401U /* dtx_supercnt: 125us GTC downstream frame counter */
#define ZX201_REG_DTX_TX_STA		0x030403U /* dtx_tx_sta: GPON DTX status */
#define ZX201_REG_DTX_PSYNC_CFG		0x030410U /* psync_cfg: GPON downstream PSYNC (0xb6ab31e0) */
#define ZX201_REG_DTX_PONDIS_HWSEL	0x030416U /* dtx_pon_txdis_hwsel: BIT1=pondis_hw, BIT0=hw_sel */
#define ZX201_REG_PLOAMD_CTRL		0x0304a0U /* dplm_ctl (mod=5 raw=0x11280) */
#define ZX201_REG_PLOAMD_DATA0		0x0304a1U /* dplm_data0 (mod=5 raw=0x11284) */
#define ZX201_REG_PLOAMD_DATA1		0x0304a2U /* dplm_data1 (mod=5 raw=0x11288) */
#define ZX201_REG_PLOAMD_DATA2		0x0304a3U /* dplm_data2 (mod=5 raw=0x1128c) */
#define ZX201_REG_PLOAMD_STA		0x0304a4U /* cpu_sendplm_cntdplm_sta */
/* FPP GPON TDMDBA registers (verified from Drv_G_* / g_fpp_reg_info) */
#define ZX201_REG_DBA_BWMCMD		0x030a05U /* dba_bwmcmd: [28]=rw(0=WR),[27:20]=mem_id,[19:0]=addr */
#define ZX201_REG_DBA_BWMST		0x030a06U /* dba_bwmst: BIT0=indirect_access_done */
#define ZX201_REG_DBA_BWMDAT0		0x030a07U /* dba_bwmdat0: [31:16]=start_time,[15:0]=stop_time */
#define ZX201_REG_DBA_BWMDAT1		0x030a08U /* dba_bwmdat1: flags + alloc_id */
#define ZX201_REG_DBA_CYCMAPA_G		0x030a40U /* dba_cycmapa_g: [27:16]=cycctr, [11:0]=cyccon */
#define ZX201_REG_DBA_CYCMAPB_G		0x030a42U /* dba_cycmapb_g: [27:16]=cycctr, [11:0]=cyccon */
#define ZX201_REG_DBA_CBAC		0x030a44U /* dba_cbac: BIT16=cbardy_g,BIT8=swovr,BIT0=cbae */
#define ZX201_REG_DBA_TMCTRL		0x030a45U /* dba_tmctrl: BIT1=tmrsel,BIT0=tmren */
#define ZX201_REG_DBA_CBAS		0x030a80U /* dba_cbas: BIT16=actmap (0=mapA,1=mapB) */
#define ZX201_REG_DBA_CPU_CTRL		0x030acaU /* dba_cpu_ctrl: BIT4=sn_start,BIT1=req_bwm,BIT0=force_bwm */
#define ZX201_REG_DBA_PLOAM_CTRL	0x030ad2U /* dba_ploam_ctrl: BIT5=qsta,BIT4=ploam_en,[3:0]=time */
#define ZX201_REG_DBA_PLO_BYTE_G	0x030ad4U /* dba_plo_byte1_g: upstream PLO length, set 1 */
#define ZX201_REG_DBA_PLO_BYTE_G2	0x030adcU /* dba_plo_byte1_g2: upstream PLO length, set 2 */
#define ZX201_REG_DBA_CHS		0x030b00U /* dba_chs: BIT2=sn_end,BIT1=tbl_ack,BIT0=ch_sel */
/* PUB / URSM registers (mod=4 -> SPI 0x040000) */
#define ZX201_REG_URSM_IND_CMD		0x040005U /* ursm_ind_cmd: [29]=rw(0=WR),[28:20]=mem_id,[19:0]=addr */
#define ZX201_REG_URSM_IND_STA		0x040006U /* ursm_ind_sta: BIT0=done */
#define ZX201_REG_URSM_IND_DATA0	0x040007U /* ursm_ind_data0 */
#define ZX201_REG_RSMCON_0		0x040009U /* rsmcon_0: BIT4=omci_crc_en0,BIT0=rsm_en0 */
#define ZX201_REG_MOPC_EN		0x040313U /* mopc_en: BIT0=1 lets reassembled upstream packets out */
#define ZX201_REG_OMCI_CFG_DAH		0x050002U /* mod=1 raw=0x408 */
#define ZX201_REG_OMCI_CFG_DAL_SAH	0x050003U /* mod=1 raw=0x40c */
#define ZX201_REG_OMCI_CFG_SAL		0x050004U /* mod=1 raw=0x410 */
#define ZX201_REG_OMCI_CFG_TPID		0x050005U /* mod=1 raw=0x414 */
#define ZX201_REG_ETH_CFG_TPID		0x050006U /* mod=1 raw=0x418 */
#define ZX201_REG_PON_SERDES_RATE	0x06004cU /* BIT25: 0=2.488G sampled RX, 1=1.244G RX */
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

static inline int64_t fttr_mono_ms(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
		return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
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
	uint32_t max_speed_mbps;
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
	uint8_t eqd_adj;	/* bits added to eqd_bits by the receiver tuning */
	uint8_t t3_ranged;	/* type 3 preamble length chosen by the receiver tuning */
	double distance_m;
	double olt_rx_dbm;	/* OLT burst RX power via 0x03022d + UX3326 */
	double onu_rx_dbm;	/* ONU remote RX power via OMCI ME 263 */
	double onu_tx_dbm;	/* ONU remote TX power via OMCI ME 263 */
	double onu_rx_raw_dbm;	/* ME 263 levels as the ONU sent them */
	double onu_tx_raw_dbm;
	bool onu_optical_fixed;	/* onu_rx/tx_dbm corrected from dBuW (onu_optical_fix) */
	uint16_t omci_gem;
	uint16_t data_gem;
	uint16_t alloc_id;
	uint8_t uni_count;
	struct fttr_uni_port unis[FTTR_MAX_UNIS];
	uint32_t client_count;
	int64_t online_since_mono;
	int64_t last_seen_mono;
	int64_t assign_mono;	/* last Assign_ONU-ID, bounds O4 */
	int64_t provision_mono;	/* last sign of progress in OMCI provisioning */
	int64_t prov_sent_ms;	/* when the request in flight was sent */
	uint16_t prov_tid;	/* its transaction ID */
	uint16_t prov_step;
	uint16_t prov_total;	/* MIB upload length */
	uint8_t prov_phase;	/* enum omci_prov_phase */
	uint8_t prov_resends;
	bool prov_failed;	/* a request the service depends on was rejected */
	bool mib_counts;	/* the ONU maintains its MIB data sync counter */
	uint8_t telemetry_turn;
	bool omci_has_veip;
	bool omci_tcont_seen;
	uint8_t omci_uni_cnt;
	uint16_t omci_uni[FTTR_OMCI_MAX_UNIS];	/* ME 11 instances */
	uint16_t omci_veip;	/* ME 329 */
	uint16_t omci_tcont;	/* ME 262 */
	uint16_t omci_us_queue;	/* ME 277 */
	uint16_t omci_usq_tcont;	/* the T-CONT that queue feeds */
	uint16_t omci_ds_queue;
	uint8_t prov_tries;	/* attempts since the ONU entered O5 */
};

/* Downstream BOSA on the ZX279201 FTTR port, chosen by DT zte,fttr-bob */
enum fttr_bob_chip {
	FTTR_BOB_UX3326 = 0,	/* property absent: G7615AV5 and the like */
	FTTR_BOB_UX3326S,	/* "ux3326s": G100P/G100S-17N3 */
	FTTR_BOB_UNKNOWN,	/* any other value: never lit */
};

struct ux3326_ctx {
	int i2c_fd;
	int i2c_bus;
	bool cal_loaded;
	bool calibrated;
	int last_lut_idx;
	uint32_t poll_seq;
	uint32_t cal_crc32;
	uint8_t cal_buf[UX3326_CAL_MAX];
	double tx_power_dbm;
	double bias_ma;
	double temp_c;
	double vcc_v;
	uint8_t chip;		/* enum fttr_bob_chip */
	bool id_ok;		/* UX3326S: page 0x80 0xc4 reads "UX3326S" */
	bool cal_rejected;	/* file passed its CRC but cannot be used */
	uint8_t por_hits;	/* UX3326S polls that found the calibration gone */
	uint8_t i2c_fails;	/* UX3326S polls in a row whose coefficient read failed */
	bool i2c_fault;		/* UX3326S: laser forced off by I2C failures, reload pending */
	bool i2c_fault_lit;	/* the laser was on when the I2C fault took it off */
	uint8_t reloads;	/* UX3326S reloads after it lost the calibration */
	uint32_t verify_errors;	/* UX3326S bytes that did not read back as written */
	const char *cal_name;	/* file the calibration came from */
	char cal_src[24];	/* "file", "ini" or the mtdblock it was found on */
	double rx_power_dbm;	/* UX3326S DDM RX power (last triggered burst) */
};

struct fttr_cfg {
	bool enabled;
	bool auto_auth;
	bool hairpin;
	bool rogue_detect;
	uint32_t guaranteed_mbps;
	uint32_t max_mbps;
	uint16_t iptv_vlan;
	bool onu_optical_fix;	/* correct ANI-G levels of vendors known to send dBuW (default on) */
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
	uint32_t poll_tick;
	bool dba_active;
	bool urx_2x;		/* 1.244G upstream received with 2x oversampling */
	bool bip_watch_valid;
	uint32_t bip_watch_prev;
	uint32_t bip_watch_prev_sop;
	uint32_t bip_watch_prev_frm;
	uint32_t bip_watch_last_delta;
	uint32_t bip_watch_total;
	uint32_t bip_watch_online;
	int64_t bip_clean_since_mono;
	uint8_t us_bad_ticks;	/* consecutive polls with upstream errors */
	uint8_t relocks;	/* laser restarts in a row without a clean signal */
	int64_t relock_mono;	/* last relock timestamp */
	int64_t relock_wait;	/* exponential backoff between relocks */
	bool relight_pending;	/* non-blocking relock/recovery laser-off window */
	int64_t tune_mono;	/* last run of the receiver tuning */
	int64_t tune_wait;	/* seconds before the next one */
	enum fttr_lease_state lease_state;
	int64_t lease_fed_ms;
	int lease_err;
	bool lease_lost;
	uint32_t lease_forced;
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
enum fttr_bob_chip ux3326_detect_chip(void);
const char *ux3326_chip_name(uint8_t chip);
const char *ux3326_cal_file_name(const struct ux3326_ctx *b);
double ux3326_raw01uw_to_dbm(uint16_t raw);

/* ux3326s.c */
int ux3326s_init(struct fttr_ctx *ctx, const char *devpath);
void ux3326s_poll(struct fttr_ctx *ctx);
void ux3326s_sample_ddm(struct ux3326_ctx *b);
const char *ux3326s_cal_problem(const struct ux3326_ctx *b);
void ux3326s_diag_dump(struct ux3326_ctx *b);

/* zx201_olt.c */
void zx201_parse_gpon_sn(const char *sn_str, uint8_t raw[8]);
int zx201_reg_read(struct fttr_ctx *ctx, uint32_t reg, uint32_t *val);
int zx201_reg_write(struct fttr_ctx *ctx, uint32_t reg, uint32_t val);
int zx201_olt_diag(void);
int zx201_olt_hw_init(struct fttr_ctx *ctx);
int zx201_olt_set_laser(struct fttr_ctx *ctx, bool on);
void zx201_laser_lease_feed(struct fttr_ctx *ctx);
void zx201_olt_laser_lease_lost(struct fttr_ctx *ctx);
void zx201_olt_drop_onus(struct fttr_ctx *ctx);
void zx201_olt_relight_complete(struct fttr_ctx *ctx);
const char *zx201_laser_lease_name(const struct fttr_ctx *ctx);
bool zx201_olt_poll_ploam_and_ranging(struct fttr_ctx *ctx);
int zx201_olt_isolate_onu(struct fttr_ctx *ctx, uint8_t onu_id, bool isolate);
int zx201_olt_reboot_onu(struct fttr_ctx *ctx, uint8_t onu_id);
void zx201_led_update(struct fttr_ctx *ctx);

/* omci_olt.c */
int omci_olt_open(struct fttr_ctx *ctx);
void omci_olt_handle_rx(struct fttr_ctx *ctx);
int omci_olt_provision_onu(struct fttr_ctx *ctx, struct fttr_onu *onu);
bool omci_olt_provision_tick(struct fttr_ctx *ctx);
int omci_olt_poll_onu_telemetry(struct fttr_ctx *ctx, struct fttr_onu *onu);
void omci_olt_optical_apply(const struct fttr_ctx *ctx, struct fttr_onu *onu);
void omci_olt_close(struct fttr_ctx *ctx);

/* zte_fttrd.c */
void fttr_sync_datapath_sysfs(struct fttr_ctx *ctx, bool force);
void fttr_flush_onu_datapath(uint8_t onu_id);
void fttr_schedule_relight(struct fttr_ctx *ctx, int delay_ms);

#endif /* ZTE_FTTRD_H */
