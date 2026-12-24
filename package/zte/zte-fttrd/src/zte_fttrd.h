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
#define FTTR_MGMT_VID_DEF	4000U	/* zte_fttr.mgmt.vid when unset or invalid */
/* ZWRT FTTR slave marker: vendor-specific ME, instance 0, read-only. Only a
 * ZWRT slave answers it, and only to a ZWRT master; it is not in its MIB.
 * Attributes: 1 "ZWRT", 2 u16 capability bits, 3 MAC of its PON netdev.
 */
#define FTTR_ZWRT_ME		65450U
#define FTTR_ZWRT_CAP_MGMT	0x0001U	/* wants the management VLAN host */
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
/* Type 3 preamble in bytes (Extended_Burst_Length): before and after ranging.
 * With the 2x receiver as stock GPON; the older pair goes with urx_profile
 * 'legacy'.
 */
#define FTTR_T3_PRERANGED	0x77U
#define FTTR_T3_RANGED		0x11U
#define FTTR_T3_PRERANGED_LEGACY	0x28U
#define FTTR_T3_RANGED_LEGACY	0x20U
/* The native 1.244G receiver (G7615V2) locks with a longer one, both before and
 * after ranging. With guard time and delimiter it still fits FTTR_BURST_GAP.
 */
#define FTTR_T3_NATIVE		0x77U
/*
 * Hardware SR-DBA (zte_fttr.global.dba_mode 'hw'): the DBA engine of the ZX201
 * builds every bandwidth map from the T-CONT table and the DBRu reports, as the
 * stock G7615AV5 mini-OLT does (xpondrvARM32.bin V3.0.6P3N3,
 * Sub_DbaManagerEnable @0x21ed00). 'static' is the CPU-written even split.
 * Stock BwManagerConfigInit_Gpon @0x21ca6c: burst gap 0x80 bytes, maps of
 * 4 frames, min_access_len_g 0x2c, FEC length 0x55. Guard time (4) and
 * delimiter (3) leave 121 bytes of the gap for the type 3 preamble.
 */
#define FTTR_DBA_BURST_GAP	0x80U
#define FTTR_DBA_MAX_ACCESS	0x180U
#define FTTR_DBA_MIN_ACCESS	0x2cU
#define FTTR_DBA_FEC_LEN	0x55U
#define FTTR_DBA_RND		7U	/* be_rnd / na_rnd */
#define FTTR_DBA_FRAMES_PER_MAP	4U
/* Stock Dba_UsBwInit_Gpon @0x215ee4 (link not in TDM mode):
 * sleft0 = (frame - gap - fec) * fpm, the bytes of a map for the T-CONTs;
 * sleft1 = frame * (fpm - 2) - (fpm - 3) * (gap + fec), the same for a map
 * that carries a serial number / ranging window (two of its frames).
 */
#define FTTR_DBA_SLEFT0		((19440U - FTTR_DBA_BURST_GAP - FTTR_DBA_FEC_LEN) * FTTR_DBA_FRAMES_PER_MAP)	/* 76908 */
#define FTTR_DBA_SLEFT1		(19440U * (FTTR_DBA_FRAMES_PER_MAP - 2U) - \
				 (FTTR_DBA_FRAMES_PER_MAP - 3U) * (FTTR_DBA_BURST_GAP + FTTR_DBA_FEC_LEN))	/* 38667 */
/* Per T-CONT values. A table unit is (rm + 1) * 8000 / 4 bytes/s (stock
 * TcontCfgMake @0x21a850), rm = 1 for a 2.488G slave. Non-zero values are at
 * least min_access_len_g. OMCC: Dba_GPON_GetOmciTcontBw @0x40f14c, fixed
 * 44 units both ways. Data: auto_add_tcont @0x38c8ec, fix 100000 B/s, assured
 * 200000 B/s, max 1230 Mb/s (2460 Mb/s for a 2.488G slave), class 6.
 */
#define FTTR_DBA_UNIT_BPS	(8000U / FTTR_DBA_FRAMES_PER_MAP)	/* 2000 at rm 0 */
#define FTTR_DBA_OMCC_UNITS	FTTR_DBA_MIN_ACCESS
#define FTTR_DBA_FIX_BPS	100000U
#define FTTR_DBA_ASS_BPS	200000U
#define FTTR_DBA_MAX_MBPS	1230U
#define FTTR_DBA_MAX_MBPS_SYM	2460U
#define FTTR_DBA_CLASS		6U
#define FTTR_DBA_WEIGHT_MAX	1023U
#define FTTR_DBA_GAP		2U
#define FTTR_DBA_NONE		0x1fffU	/* end of a chain */
/* Assured bandwidth of all slaves together, at most this share of sleft0 */
#define FTTR_DBA_ASS_BUDGET	(FTTR_DBA_SLEFT0 / 10U * 9U)
/* Watchdog: a slave is silent after this long without a counted burst,
 * PLOAMu or OMCI; several established slaves count as going silent together
 * when their last signs of life lie at most FTTR_DBA_WD_SPREAD_SEC apart.
 * FTTR_DBA_WD_SEC only for a slave whose bursts were counted in this O5, or a
 * newly ranged one; the rest are judged by PLOAMu and OMCI over
 * FTTR_DBA_WD_NOBURST_SEC.
 */
#define FTTR_DBA_WD_SEC		4LL
#define FTTR_DBA_WD_NOBURST_SEC	10LL	/* without URX burst counts: OMCI only */
#define FTTR_DBA_WD_SPREAD_SEC	3LL
/* With no other slave heard, a newly ranged slave never heard after its
 * T-CONT was written is a strike, not yet a fallback: a receive problem of
 * that slave (phase, EqD) looks the same, and an established slave that is
 * silent too may just have been unplugged. This many such registrations
 * (one per slave, several slaves at once add up), with no slave heard in
 * between, fall back.
 */
#define FTTR_DBA_FRESH_STRIKES	3U
/* Established slaves falling silent together may as well have lost power
 * (one power strip, an outage with the master on a UPS) or the master's
 * fibre: that fallback is provisional. If no slave is heard under the
 * static map within FTTR_DBA_CONFIRM_SEC, the slaves were gone, not the
 * grants, and hw DBA starts again once no slave is online or registering,
 * at most FTTR_DBA_REARM_MAX times per daemon run. A slave heard under
 * static first confirms the fallback.
 */
#define FTTR_DBA_CONFIRM_SEC	60LL
#define FTTR_DBA_REARM_MAX	3U
/* hw SN / ranging window: how long the second reset lead stays on after the
 * engine took the window (sn_start cleared, polled every 100 us). The window
 * goes out in a map built ahead of its 500 us of frames; the answer comes in
 * frame 2 (+125 us) at 14201 bytes (+91 us), Teqd (2 frames, 250 us) and up
 * to 48 us random delay later: about 1.1 ms at most, with margin, and never
 * shorter than the 1500 us of the static window.
 */
#define FTTR_DBA_SN_LEAD_US	2000U
#define FTTR_DBA_TBL_FAIL_MAX	5U	/* table writes in a row without tbl_ack */
#define FTTR_DBA_SN_FAIL_MAX	3U	/* windows in a row the engine did not take */
#define FTTR_DBA_EOM_STILL_MAX	2U	/* polls in a row the map counter stood still */
#define FTTR_DBA_GUARD_MAX	2U	/* unfinished hw starts before static is kept */
/* Bits added to the calculated EqD when the receiver oversamples twice: it moves
 * bursts that would sit on the edge between two samples.
 */
#define FTTR_EQD_ADJ_2X		1U
/* Upstream rate of a slave. Only 1.244G slaves are registered so far. */
#define FTTR_RATE_GPON		0U	/* 1.244G upstream, G.984 */
#define FTTR_RATE_SYM		1U	/* 2.488G upstream */
#define FTTR_FRAME_BYTES	19440U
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
/*
 * Relock backoff is waived for this long after a fresh link-up (first O5 with
 * no slave online that is not the return of a relocked one): 1-2 relocks in
 * the first seconds are normal on the bench and must not wait 30-120 s.
 * Every relock inside the window carries it on from that relock. A slave
 * back within FTTR_RELOCK_REJOIN_SEC of a relock is that relock's return.
 * FTTR_MAX_RELOCKS still caps them; a link-up renews that budget only once
 * the backoff (relock_wait) of the last relock has run out.
 */
#define FTTR_RELOCK_BRINGUP_SEC	60LL
#define FTTR_RELOCK_REJOIN_SEC	60LL
#define FTTR_LOST_BURST_WEIGHT	8U	/* BIP errors a lost burst counts for */
#define FTTR_MAX_RELOCKS	3U
#define FTTR_MAX_RELOCKS_BRINGUP	5U
#define FTTR_RELOCK_MS		300U
/*
 * A slave in O5 that hardly gets through: its OMCI runs time out, and requests
 * it does answer needed a repeat. With another slave in service the laser
 * stays on (zx201_relock()), so this one alone is deactivated and ranges
 * again, which measures its EqD anew: after so many runs that timed out, then
 * at least 60, 120, ... s apart, FTTR_REREG_MAX times until it is provisioned.
 * The receiver's error count says nothing here: it covers all slaves, and it
 * has been 0 with a slave that did not get through.
 */
#define FTTR_REREG_TIMEOUTS	2U
#define FTTR_REREG_LOSS		2U
#define FTTR_REREG_LOSS_CAP	8U
#define FTTR_REREG_MIN_SEC	60LL
#define FTTR_REREG_MAX		5U
#define FTTR_REREG_HOLD_SEC	30LL	/* meanwhile no relock of the one in service */
/*
 * Discovery windows (about 6 s apart while answers come in garbled) in which
 * every SN answer failed its CRC and none decoded, before the laser restarts.
 * One such window also happens on a clean start, two never did on the bench.
 */
#define FTTR_GARBLED_ROUNDS	2U
#define FTTR_GARBLED_GAP_SEC	15LL	/* least time between two restarts */
#define FTTR_GARBLED_FAST	4U	/* restarts that far apart, then FTTR_GARBLED_GAP_MAX */
#define FTTR_GARBLED_GAP_MAX	60LL
#define FTTR_GARBLED_MAX	12U	/* stop cycling laser on sustained weak-signal/noise */
/*
 * Drift control, as the stock Sub_Drift_Control_Timeout_Process (xpondrv
 * @0x443da8) does it for GPON links: every interval the average drift per
 * drifted burst is compared with L = limit / 2 and the EqD moves one step of
 * L bits, only while the receiver flags DOWi. Stock defaults; its Verify
 * allows interval >= 100 ms and limit <= 16.
 */
#define FTTR_DRIFT_INTERVAL_MS	100U
#define FTTR_DRIFT_LIMIT	8U
#define FTTR_DRIFT_MAX_NET	64	/* ours: never further from the ranged EqD */
#define FTTR_DRIFT_STALE_MS	1000LL	/* ours: a longer window mixed settings */
#define FTTR_DRIFT_SETTLE_SEC	4LL	/* BIP errors this soon after a step are the drift */
#define FTTR_DRIFT_HOLD_TICKS	3U	/* watch ticks a step may hold back retune/relock */
#define FTTR_TUNE_MIN_SEC	30LL
#define FTTR_TUNE_MAX_SEC	600LL

/* Kernel laser lease (433-mfd-zx279201): while the laser is on, renew
 * periodically so a stuck or stopped daemon triggers kernel shutoff.
 */
#define FTTR_LASER_LEASE_MS	5000U
#define FTTR_LASER_LEASE_FEED_MS	1000
#define FTTR_LASER_LEASE_GAP_MS	500LL
/* LOID authentication of the slaves (CTC ME 65530 / ITU ONU-G) */
#define FTTR_LOID_LEN		24U
#define FTTR_LOID_PW_LEN	12U
#define FTTR_LOID_RETRY_DEF	30U	/* seconds before a refused slave is asked again */
#define FTTR_LOID_RETRY_MIN	5U
#define FTTR_LOID_RETRY_MAX	600U	/* the wait doubles up to this */
#define FTTR_CT_FTTR_LOID	"subGateway"	/* loid_profile ct_fttr */
#define FTTR_CT_FTTR_LOID_PW	"0000000000"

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
#define ZX201_REG_OPT_CTRL_CFG		0x030065U /* opt_ctrl_cfg: BIT3=tdm_opt_sel, BIT2=opt_txdis_pol, BIT1=opt_larst_pol, BIT0=opt_rssi_pol */
#define ZX201_REG_URX_IND_CMD		0x030205U /* urx_ind_cmd: [28]=rw(0=WR,1=RD),[27:20]=mem_id,[19:0]=addr */
#define ZX201_REG_URX_IND_STA		0x030206U /* urx_ind_sta: BIT0=indirect_access_done */
#define ZX201_REG_URX_IND_DATA0		0x030207U /* urx_ind_data0 */
#define ZX201_URX_IND_RD		(1U << 28) /* urx_ind_cmd read_write: read */
#define ZX201_URX_MEM_ONU_INFO		0x0U	/* urx_onu_info, 0x18 words per ONU */
#define ZX201_URX_MEM_TCONT		0x3U	/* urx_tcont_entry, indexed by Alloc-ID */
#define ZX201_URX_MEM_ONU_ALARM		0x4U	/* urx_onu_alarm, one word per ONU */
#define ZX201_URX_ONU_INFO_WORDS	0x18U
#define ZX201_URX_INFO_DRIFT_POS	0x09U	/* [31:16]=drift_cnt [15:0]=pos_cnt */
#define ZX201_URX_INFO_DRIFT_NEG	0x0aU	/* [31:16]=drift_cnt [15:0]=neg_cnt */
#define ZX201_URX_INFO_DRIFT_DOW	0x0bU	/* [31]=dir [30:16]=bit [15:0]=drift0_cnt */
#define ZX201_URX_INFO_BURST		0x0cU	/* [31:16]=burst_detect [15:0]=burst_lost */
#define ZX201_URX_INFO_BIP		0x0dU
#define ZX201_URX_INFO_DBRU_VLD		0x03U	/* vld_dbrucnt (same block as 0x0c/0x0d) */
#define ZX201_URX_INFO_DBRU_ERR		0x04U	/* err_dbrucnt */
#define ZX201_URX_INFO_PLOAM_VLD	0x00U
#define ZX201_URX_INFO_PLOAM_ERR	0x01U
#define ZX201_URX_INFO_PLOAM_FULL	0x02U
#define ZX201_URX_INFO_FEC_ERR_BLK	0x05U
#define ZX201_URX_INFO_FEC_ERR_BIT	0x06U
#define ZX201_URX_INFO_FEC_COR_BLK	0x07U
#define ZX201_URX_INFO_FEC_BLK		0x08U
#define ZX201_URX_INFO_GEM_HDR		0x0fU	/* [31:16]=ogsl [15:0]=ocg */
#define ZX201_URX_INFO_GEM_BYTES	0x10U	/* 5-byte GEM headers included */
#define ZX201_URX_MEM_TCONT_STAT	0x1U	/* urx_tcont_stat_pl/idle: Alloc-ID * 2 (+1) */
#define ZX201_URX_MEM_DBRU		0x2U	/* urx_dbru_info, indexed by Alloc-ID */
#define ZX201_URX_ALARM_DOWI		(1U << 2)
#define ZX201_REG_DTX_IND_CMD		0x030405U /* dtx_ind_cmd, same layout as urx_ind_cmd */
#define ZX201_REG_DTX_IND_STA		0x030406U
#define ZX201_REG_DTX_IND_DATA0		0x030407U
#define ZX201_DTX_MEM_ONU		0x3U	/* per ONU: GEM frames, payload bytes */
#define ZX201_REG_URX_TRDIS		0x030220U /* logic distance: [31:16]=bytes, [3:0]=frames */
#define ZX201_REG_URX_RXCFG		0x030221U /* rxcfg: BIT7=rx_bit_order_cfg */
#define ZX201_REG_URX_ALARMCFG		0x030222U /* alarmcfg: [10:8]=sd_th, [7:4]=sf_th, [3:0]=lof_th */
#define ZX201_REG_URX_DEL_CFG0		0x030223U /* delcfg (mod=5 raw=0x1088c) */
#define ZX201_REG_URX_DEL_CFG1		0x03020cU /* delcfg1: delerr1 */
#define ZX201_REG_URX_NBCDR		0x03028bU /* nbcdr: bcdr_wait */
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
#define ZX201_REG_URX_PLM_CRC_FIL_EN	0x03022fU /* plm_crc_fil_en: BIT0 drops CRC-error PLOAMu from FIFO */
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
#define ZX201_REG_URX_AES_SM4		0x0302bcU /* aes_sm4_sel: 0=AES */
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
#define ZX201_REG_DBA_BWMDAT(n)		(0x030a07U + (n)) /* dba_bwmdat0..6 */
#define ZX201_DBA_MEM_TCONT_CFG		0x2U	/* tcont_cfg_ram (reg id 0x9f7), 7 words, by Alloc-ID */
#define ZX201_DBA_MEM_SN		0x3U	/* sn_mem_gpon (0x9f8), 2 words, BWmap entry layout */
#define ZX201_DBA_MEM_TCONT_DYN		0x4U	/* tcont_dynamic_table (0x9fa): BIT3=alloc_en, [1:0]=burstprofile */
#define ZX201_DBA_TCONT_TABLE_SIZE	0xf00U
#define ZX201_DBA_ALLOC_EN		(1U << 3)
#define ZX201_REG_DBA_SYM_GPON_CFG	0x030a8cU /* sym_gpon_cfg */
#define ZX201_REG_DBA_SWITCH_REQ_ACK	0x030a82U /* switch_req_ack_g: [15:0]=switch_req_cnt */
#define ZX201_REG_DBA_EOM_EOF_CNT	0x030a85U /* eom_eof_cnt_g: [31:16]=eom, [15:0]=eof */
#define ZX201_REG_DBA_ACCESS1		0x030ac0U /* [21:11]=burst_gap, [10:1]=max_access, BIT0=fec_en */
#define ZX201_REG_DBA_ACCESS2		0x030ac1U /* [31:24]=feclen_g [23:16]=feclen_xg [15:8]=len_xg [7:0]=len_g */
#define ZX201_REG_DBA_OCFG		0x030ac2U /* [12:0]=su_gap_num */
#define ZX201_REG_DBA_ASC_CFG		0x030ac3U /* [23:6]=up_frame_size, [5:0]=frame_per_map */
#define ZX201_REG_DBA_SU_CFG1		0x030ac7U /* [30:28]=alloc_cycle [20:8]=gap_head [7:4]=be_rnd [3:0]=na_rnd */
#define ZX201_REG_DBA_SU_CFG2		0x030ac8U /* BIT21=bmax_breaken BIT20=sleft_allocen [19:0]=tcont_sleft0 */
#define ZX201_REG_DBA_SU_CFG3		0x030ac9U /* BIT20=sn_insert, [19:0]=tcont_sleft1 */
#define ZX201_REG_DBA_BR_CFG0		0x030acbU /* [3:0]=fact */
#define ZX201_REG_DBA_BR_CFG1		0x030accU /* [31:25]=cfg_br_th1 [8:6]=cfg_br1_coef1 ... */
#define ZX201_REG_DBA_NEW_HEADER	0x030acfU /* [28:16]=guba_new_head, [12:0]=suba_new_head */
#define ZX201_REG_DBA_TCONT_EN		0x030ad3U /* BIT2=tdm_add_en BIT1=last_gapmode1_cut BIT0=tcont_func_en */
#define ZX201_REG_DBA_CTRL_STA1		0x030b01U /* BIT8=overtime_warning */
#define ZX201_REG_DBA_CTRL_STA2		0x030b02U /* [31:16]=sn_cnt [15:0]=tdm_opera_cnt */
#define ZX201_REG_DBA_SU_ALARM		0x030b0dU
#define ZX201_REG_DBA_SU_DBG2		0x030b10U /* [19:0]=reg2ba_sleft */
#define ZX201_REG_DBA_ASC_STA3		0x030b14U /* BIT4=max_tcont_num_over BIT3=empty_gap_head */
#define ZX201_REG_DBA_BR_STA1		0x030b15U /* [19:0]=ba2br_reqcnt */
#define ZX201_DBA_CPU_SN_START		(1U << 4)
#define ZX201_DBA_CPU_TBL_REQ		(1U << 2)
#define ZX201_DBA_CHS_TBL_ACK		(1U << 1)
#define ZX201_REG_DBA_CYCMAPA_G		0x030a40U /* dba_cycmapa_g: [27:16]=cycctr, [11:0]=cyccon */
#define ZX201_REG_DBA_CYCMAPB_G		0x030a42U /* dba_cycmapb_g: [27:16]=cycctr, [11:0]=cyccon */
#define ZX201_REG_DBA_CBAC		0x030a44U /* dba_cbac: BIT16=cbardy_g,BIT8=swovr,BIT0=cbae */
#define ZX201_REG_DBA_TMCTRL		0x030a45U /* dba_tmctrl: [31:17]=timer_cnt,BIT1=tmrsel,BIT0=tmren */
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

/* zte_fttr.global.loid_auth */
enum fttr_loid_mode {
	FTTR_LOID_LEGACY = 0,	/* no LOID check: SN admission only, as before */
	FTTR_LOID_ONLY,		/* LOID must match */
	FTTR_LOID_PW,		/* LOID and password must match */
	FTTR_LOID_ANY,		/* read the LOID, do not compare it */
};

/* Management VLAN outcome of the last provisioning run, for ubus */
enum fttr_mgmt_state {
	FTTR_MGMT_OFF = 0,	/* run without the management VLAN */
	FTTR_MGMT_PROBING,	/* marker probe or management steps pending */
	FTTR_MGMT_STOCK,	/* no ZWRT marker (refused or unanswered) */
	FTTR_MGMT_DECLINED,	/* ZWRT slave without FTTR_ZWRT_CAP_MGMT */
	FTTR_MGMT_NO_IPHOST,	/* ZWRT slave without ME 134 */
	FTTR_MGMT_PROVISIONED,	/* IP host switched on */
	FTTR_MGMT_FAILED,	/* port or filter refused, or IP host not switched on */
};

/* Where the LOID is read; also the ME an ONU answered on (0 = none) */
enum fttr_loid_me {
	FTTR_LOID_ME_AUTO = 0,
	FTTR_LOID_ME_CTC,	/* CTC ME 65530 attributes 2/3/4 */
	FTTR_LOID_ME_ITU,	/* ITU ONU-G (ME 256) attributes 10/11/12 */
};

enum fttr_loid_profile {
	FTTR_LOID_PROFILE_CT_FTTR = 0,	/* subGateway / 0000000000 */
	FTTR_LOID_PROFILE_CUSTOM,
};

/* Only OPEN (legacy mode) and OK carry traffic */
enum fttr_auth_state {
	FTTR_AUTH_OPEN = 0,
	FTTR_AUTH_PENDING,
	FTTR_AUTH_OK,
	FTTR_AUTH_REJECTED,
};

struct fttr_uni_port {
	bool link_up;
	uint32_t speed_mbps;
	uint32_t max_speed_mbps;
	uint16_t vlan_id;
};

/*
 * Counters since the previous read. The hardware clears them when they are
 * read. up_gem_ocg and up_gem_ogsl are 16 bits wide and wrap without notice.
 * So do the burst counts, after about 8 s of one burst per frame, unless the
 * hardware DBA watchdog reads them in between. up_gem_bytes includes the
 * 5-byte header of every GEM frame or fragment, down_payload_bytes does not.
 */
struct zx201_onu_stats {
	uint32_t up_ploam_valid;
	uint32_t up_ploam_errors;
	uint32_t up_ploam_fifo_full;
	uint32_t up_fec_error_blocks;
	uint32_t up_fec_error_bits;
	uint32_t up_fec_corrected_blocks;
	uint32_t up_fec_code_blocks;
	uint64_t up_burst_detected;
	uint64_t up_burst_lost;
	uint64_t up_bip_errors;
	uint32_t up_gem_ocg;
	uint32_t up_gem_ogsl;
	uint32_t up_gem_bytes;
	uint32_t down_gem_frames;
	uint32_t down_payload_bytes;
};

struct fttr_onu {
	bool present;
	bool online;
	bool whitelisted;
	bool blocked;
	uint16_t enable_sn_left;	/* unisolated, not heard since: bounded repeat count */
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
	int32_t drift_net;	/* bits drift control moved eqd_bits since ranging */
	uint32_t drift_steps;
	uint32_t drift_no_dowi;	/* windows over the limit while DOWi was clear */
	uint32_t drift_both;	/* windows over the limit in both directions */
	uint32_t drift_sig;	/* eqd_bits + eqd_adj the running window was sent with */
	int64_t drift_read_ms;	/* 0: the next read only starts a window */
	uint16_t drift_avg_pos;
	uint16_t drift_avg_neg;
	bool drift_dowi;
	bool drift_capped;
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
	/* Management VLAN (zte_fttr.mgmt) */
	bool omci_has_iphost;
	bool omci_iphost_warned;	/* "no ME 134" logged; cleared when one is seen */
	bool omci_mgmt_ok;	/* IP host port and filter created: switch it on */
	uint16_t omci_iphost;	/* ME 134 */
	uint16_t omci_mgmt_vid;	/* VID this provisioning run uses, 0 = none */
	/* ZWRT marker probe of this run; reset when the run starts */
	bool omci_zwrt_done;	/* probe answered, refused or timed out */
	bool omci_is_zwrt;
	uint16_t omci_zwrt_caps;
	uint8_t omci_zwrt_mac[6];
	uint8_t omci_mgmt_state;	/* enum fttr_mgmt_state */
	/* Last probe answer while the ONU is present; a timeout leaves it */
	bool omci_zwrt_known;
	bool omci_zwrt_last;
	bool omci_zwrt_logged;	/* "not a ZWRT slave" logged */
	uint16_t omci_zwrt_last_caps;
	uint8_t omci_zwrt_last_mac[6];
	uint8_t prov_tries;	/* attempts since the ONU entered O5 */
	uint8_t omci_timeouts;	/* OMCI runs in a row that ended in a timeout, this O5 */
	uint8_t omci_loss;	/* recent lost tries of requests it answers, see fttr_omci_answered() */
	uint8_t sync_unanswered;	/* ME 2 polls since its last answer to one */
	bool auth_lost;		/* a request of this LOID check timed out */
	uint8_t reregs;		/* registered again for that since it was provisioned */
	int64_t rereg_mono;	/* the last time */
	/* LOID authentication; until it succeeds only the OMCC is open */
	uint8_t auth_state;	/* enum fttr_auth_state */
	uint8_t auth_status;	/* status sent to the ONU, 0..4 */
	uint8_t auth_me;	/* enum fttr_loid_me the ONU answered on */
	uint8_t auth_try_me;	/* the one being asked */
	uint8_t auth_unsupp;	/* MEs the ONU says it does not have */
	uint8_t auth_set_val;	/* status being sent */
	bool auth_loid_ok;	/* not empty, all printable */
	bool auth_pw_ok;
	uint8_t auth_loid[FTTR_LOID_LEN];
	char loid[FTTR_LOID_LEN + 1];	/* printable part, for display */
	uint16_t auth_backoff;	/* seconds before the next attempt */
	uint32_t auth_attempts;
	uint32_t auth_rejects;
	int64_t auth_retry_mono;
	/* Bursts the receiver counted for this ONU-ID (URX onu_info word 0x0c,
	 * clear on read), for the hardware DBA watchdog
	 */
	bool burst_valid;	/* the last poll read it */
	uint32_t burst_det_pend;	/* read since the last poll */
	uint32_t burst_det_delta;	/* last poll */
	uint32_t burst_det_o5;	/* since O5 */
	/* Read by the poll since the last onu_stats call */
	uint64_t stats_burst_det;
	uint64_t stats_burst_lost;
	uint64_t stats_bip;
	/* Hardware DBA watchdog, this registration: when its OMCC T-CONT was
	 * written (0 = not yet), whether it has shown life since then (a
	 * counted burst, PLOAMu or OMCI) and when it last did
	 */
	int64_t dba_omcc_mono;
	bool dba_alive;
	bool dba_wd_logged;
	bool dba_wd_hold;	/* online across a laser-off: judged once heard again */
	bool dba_wd_struck;	/* counted in dba_fresh_strikes */
	int64_t dba_alive_mono;
	/* Per-T-CONT counters read by the poll in hw mode (raw, see ubus) */
	bool dba_ctr_valid;
	uint32_t dba_vld_dbru;	/* URX onu_info word 3 */
	uint32_t dba_err_dbru;	/* word 4 */
	uint32_t dba_pl[2];	/* urx_tcont_stat payload, [0] OMCC [1] data */
	uint32_t dba_idle[2];
	uint32_t dba_dbru[2];	/* urx_dbru_info, last DBRu */
};

/*
 * The slave answered a request after so many tries that got nothing. Only such
 * a request shows a loss: one that is never answered may be unknown to it.
 * Each answer to the first try takes one back, so a line that is clean again
 * is soon forgotten.
 */
static inline void fttr_omci_answered(struct fttr_onu *o, unsigned int lost)
{
	if (lost)
		o->omci_loss = o->omci_loss + lost < FTTR_REREG_LOSS_CAP ?
			       (uint8_t)(o->omci_loss + lost) : (uint8_t)FTTR_REREG_LOSS_CAP;
	else if (o->omci_loss)
		o->omci_loss--;
}

/* Whether to register a slave again, see FTTR_REREG_TIMEOUTS */
static inline bool fttr_rereg_due(const struct fttr_onu *o, int64_t mono_now)
{
	return o->state == ONU_STATE_O5_OPERATION && !o->prov_phase &&
	       o->omci_timeouts >= FTTR_REREG_TIMEOUTS &&
	       o->omci_loss >= FTTR_REREG_LOSS &&
	       o->reregs < FTTR_REREG_MAX &&
	       (!o->reregs ||
		mono_now - o->rereg_mono >= FTTR_REREG_MIN_SEC << (o->reregs - 1U));
}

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

/* zte_fttr mcast_unicast: auto = while a G1615 is in service */
enum fttr_mc_uc_mode {
	FTTR_MC_UC_AUTO = 0,
	FTTR_MC_UC_ON,
	FTTR_MC_UC_OFF,
};

struct fttr_cfg {
	bool enabled;
	bool auto_auth;
	bool hairpin;
	bool hw_upstream;
	uint8_t mcast_unicast;	/* enum fttr_mc_uc_mode */
	bool rogue_detect;
	uint8_t drift_mode;	/* enum fttr_drift_mode */
	uint8_t drift_limit;	/* stock drift_control_limit */
	uint16_t drift_interval_ms;	/* stock drift_control_interval */
	uint8_t urx_profile;	/* enum fttr_urx_profile */
	uint8_t dba_mode;	/* enum fttr_dba_mode, read at start only */
	/* hw DBA only. 0 = stock: assured 200000 B/s, max 1230 Mb/s */
	uint32_t guaranteed_mbps;
	uint32_t max_mbps;
	uint16_t iptv_vlan;
	/* Management VLAN to the slaves (section 'mgmt'); the interface,
	 * DHCP and firewall side is /usr/libexec/zte-fttr-mgmt.
	 */
	bool mgmt_enabled;
	uint16_t mgmt_vid;
	/* LOID authentication. An invalid setting in a non-legacy mode keeps
	 * every new slave on the OMCC only, it never falls back to legacy.
	 */
	uint8_t loid_mode;	/* enum fttr_loid_mode */
	uint8_t loid_me;	/* enum fttr_loid_me */
	uint8_t loid_profile;	/* enum fttr_loid_profile */
	bool loid_invalid;
	bool loid_dup_check;
	bool loid_pw_set;
	uint16_t loid_retry_sec;
	uint8_t loid[FTTR_LOID_LEN];	/* in effect, NUL padded */
	uint8_t loid_pw[FTTR_LOID_PW_LEN];
	bool onu_optical_fix;	/* correct ANI-G levels of vendors known to send dBuW (default on) */
};

/* Setup of the 2x receiver, see zx201_urx_apply_rate() */
enum fttr_urx_profile {
	FTTR_URX_AUTO = 0,	/* in cfg: stock; in effect: not a 2x receiver */
	FTTR_URX_LEGACY,
	FTTR_URX_STOCK,
};

/* zte_fttr.global.drift_control */
enum fttr_drift_mode {
	FTTR_DRIFT_OFF = 0,
	FTTR_DRIFT_ON,		/* stock behaviour */
	FTTR_DRIFT_MONITOR,	/* read and log, never move an EqD */
	FTTR_DRIFT_AUTO,	/* on with the 2x receiver, off with a native one */
};

/* zte_fttr.global.dba_mode */
enum fttr_dba_mode {
	FTTR_DBA_HW = 0,	/* stock: ZX201 hardware SR-DBA */
	FTTR_DBA_STATIC,	/* CPU-written even split of every frame */
	FTTR_DBA_AUTO,		/* default: hw with the 2x receiver, static with a native one */
};

/* Why hw DBA is not (or no longer) in effect */
enum fttr_dba_reason {
	FTTR_DBA_R_NONE = 0,
	FTTR_DBA_R_CONFIG,	/* dba_mode 'static' */
	FTTR_DBA_R_NATIVE,	/* dba_mode 'auto' with a native 1.244G receiver */
	FTTR_DBA_R_GUARD,	/* earlier hw starts did not finish */
	FTTR_DBA_R_CBARDY,	/* BWmap engine never ready (stock: Err 3) */
	FTTR_DBA_R_INIT,	/* register access failed during the hw start */
	FTTR_DBA_R_NO_GRANTS,	/* watchdog: no slave gets through */
	FTTR_DBA_R_NO_GRANTS_PROV,	/* established slaves silent together, unconfirmed */
	FTTR_DBA_R_SN_WINDOW,	/* the engine does not take discovery windows */
	FTTR_DBA_R_TABLE,	/* T-CONT table writes not acknowledged */
	FTTR_DBA_R_STALLED,	/* the engine stopped sending maps */
	FTTR_DBA_R_MANUAL,	/* ubus action dba_static */
};

/* Hardware DBA T-CONT table built from the slaves in O5 (zx201_dba.c) */
#define FTTR_DBA_WORDS		7U
#define FTTR_DBA_SLOTS		(FTTR_MAX_ONUS * 2U)	/* [onu] OMCC, [16 + onu] data */

struct fttr_dba_in {
	uint8_t onu_id;
	uint8_t rate;		/* FTTR_RATE_* */
	bool data;		/* service open: data T-CONT too */
};

struct fttr_dba_entry {
	uint16_t alloc;
	uint8_t slot;
	uint32_t fix, ass, bmax;	/* table units */
	uint16_t weight;
	uint32_t w[FTTR_DBA_WORDS];	/* dat0..dat6 */
};

struct fttr_dba_table {
	unsigned int n;		/* entries on the gap chain, = su_gap_num */
	struct fttr_dba_entry e[FTTR_DBA_SLOTS];	/* gap chain order */
	uint16_t gap_head;	/* first entry, or FTTR_DBA_NONE */
	uint16_t new_head;	/* first data T-CONT, or FTTR_DBA_NONE */
	bool ass_scaled;	/* assured cut down to FTTR_DBA_ASS_BUDGET */
};

void fttr_dba_build(const struct fttr_dba_in *in, unsigned int n_in,
		    uint32_t guaranteed_mbps, uint32_t max_mbps,
		    struct fttr_dba_table *t);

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
	bool last_hw_upstream;
	int hw_upstream_err;	/* errno of the last fttr_up_hw write, 0: active then */
	int64_t hw_upstream_next;	/* next check while hw_upstream is on */
	bool mcast_uc;		/* fttr0 sends multicast to each listener's MAC */
	uint32_t idle_ticks;
	uint32_t poll_tick;
	bool dba_active;
	uint8_t dba_fail_streak;	/* static DBA: consecutive BWmap commit failures */
	int64_t dba_recover_mono;	/* static DBA: last DBA-only recovery attempt */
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
	int64_t bringup_mono;	/* fresh link-up: backoff waived for FTTR_RELOCK_BRINGUP_SEC */
	int64_t rereg_mono;	/* last time a slave was made to register again */
	bool relight_pending;	/* non-blocking relock/recovery laser-off window */
	int64_t tune_mono;	/* last run of the receiver tuning */
	int64_t tune_wait;	/* seconds before the next one */
	enum fttr_lease_state lease_state;
	int64_t lease_fed_ms;
	int lease_err;
	bool lease_lost;
	uint32_t lease_forced;
	bool drift_disturbed;	/* quiet window, retune or relock since the last tick */
	bool urx_ind_ok;	/* URX indirect read passed its self-test */
	int64_t drift_step_mono;	/* last EqD step (or test nudge), seconds */
	uint8_t drift_hold_ticks;
	uint8_t urx_prof;	/* enum fttr_urx_profile, in effect */
	uint8_t garbled_streak;	/* discovery rounds with only garbled SN answers */
	uint8_t garbled_relights;	/* laser restarts for them since the last O5 */
	uint32_t garbled_relight_total;
	int64_t garbled_relight_mono;
	/* Hardware DBA (zx201_olt.c). Only a hw start sets dba_hw; it goes
	 * back to static at run time (zx201_dba_fallback). The other way only
	 * after a provisional fallback (dba_provisional) that no slave
	 * confirmed: zx201_dba_rearm, a hw start again.
	 */
	uint32_t chip_id;	/* as read by zx201_olt_hw_init, for write checks */
	bool dba_hw;
	uint8_t dba_reason;	/* enum fttr_dba_reason */
	bool dba_test_block;	/* ubus dba_test_block: grants held off */
	bool dba_dark;		/* the laser went off since the watchdog last ran */
	int64_t dba_lit_mono;
	int64_t dba_wd_unj_hi;	/* last silence a slave not judged was heard after */
	uint32_t dba_fallbacks;
	uint32_t dba_tbl_writes;	/* table windows written */
	uint32_t dba_tbl_timeouts;
	uint32_t dba_sn_windows;
	uint32_t dba_sn_timeouts;
	uint8_t dba_tbl_fail_streak;
	uint8_t dba_sn_fail_streak;
	uint8_t dba_fresh_strikes;	/* registrations in a row never heard */
	bool dba_provisional;	/* static after no_grants_provisional, may re-arm */
	bool dba_rearm_wait_logged;
	int64_t dba_prov_mono;	/* start of the confirmation window, seconds */
	uint32_t dba_rearms;	/* hw starts again after such a fallback, this run */
	bool dba_eom_seen;	/* the map counter moved at least once in hw mode */
	bool dba_eom_have;
	uint8_t dba_eom_still;
	uint32_t dba_eom_last;
	bool dba_en[FTTR_DBA_SLOTS];	/* alloc_en written 1 */
	bool dba_written[FTTR_DBA_SLOTS];
	uint32_t dba_shadow[FTTR_DBA_SLOTS][FTTR_DBA_WORDS];
	uint16_t dba_gap_head;
	uint16_t dba_new_head;
	uint16_t dba_gap_num;
	struct fttr_dba_table dba_table;	/* last table written */
	/* Global DBA registers read by the poll in hw mode, for ubus */
	bool dba_regs_valid;
	uint32_t dba_regs[13];
	struct fttr_cfg cfg;
	struct ux3326_ctx bosa;
	struct fttr_onu onus[FTTR_MAX_ONUS];
	uint16_t omci_tid_seq;
};

/*
 * Whether a slave may carry traffic: data T-CONT and GEM, its data grant, the
 * fttr0 ONU mask and the OMCI service model. Every one of those goes through
 * here; a slave that has not passed LOID authentication keeps the OMCC only.
 */
static inline bool fttr_onu_service_open(const struct fttr_ctx *c,
					 const struct fttr_onu *o)
{
	if (!o->present || !o->online || o->blocked)
		return false;
	return o->auth_state == FTTR_AUTH_OK ||
	       (o->auth_state == FTTR_AUTH_OPEN &&
		c->cfg.loid_mode == FTTR_LOID_LEGACY);
}

/* loid_auth.c: no I/O, so it can be tested on its own */
struct fttr_loid_opts {
	const char *auth;	/* zte_fttr.global.loid_auth */
	const char *me;		/* loid_me */
	const char *profile;	/* loid_profile */
	const char *loid;
	const char *password;	/* loid_password */
	const char *dup_check;	/* loid_dup_check */
	const char *retry_sec;	/* loid_retry_sec */
};

const char *fttr_loid_parse_cfg(struct fttr_cfg *cfg, const struct fttr_loid_opts *o);
bool fttr_loid_policy_equal(const struct fttr_cfg *a, const struct fttr_cfg *b);
int fttr_loid_parse_get(const uint8_t c[32], uint16_t mask, uint8_t *out, unsigned int n);
bool fttr_loid_parse_set(const uint8_t c[32]);
unsigned int fttr_loid_field_norm(const uint8_t *raw, unsigned int n, uint8_t *norm);
bool fttr_loid_check(const uint8_t raw[FTTR_LOID_LEN], uint8_t norm[FTTR_LOID_LEN],
		     char out[FTTR_LOID_LEN + 1]);
bool fttr_loid_pw_equal(const uint8_t a[FTTR_LOID_PW_LEN], const uint8_t b[FTTR_LOID_PW_LEN]);
uint8_t fttr_loid_decide(const struct fttr_cfg *cfg, const uint8_t loid[FTTR_LOID_LEN],
			 bool loid_ok, bool pw_ok, bool duplicate);
uint16_t fttr_loid_me_class(uint8_t me);
uint16_t fttr_loid_mask(uint8_t me);
const char *fttr_loid_mode_name(uint8_t mode);
const char *fttr_loid_me_name(uint8_t me);
const char *fttr_auth_state_name(uint8_t st);
const char *fttr_auth_status_name(uint8_t st);
void fttr_secure_zero(void *p, unsigned int len);
void fttr_onu_auth_reset(const struct fttr_ctx *ctx, struct fttr_onu *o);
void fttr_loid_released(struct fttr_ctx *ctx, const struct fttr_onu *gone);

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
void zx201_olt_relock_reset(struct fttr_ctx *ctx);
const char *zx201_laser_lease_name(const struct fttr_ctx *ctx);
bool zx201_olt_poll_ploam_and_ranging(struct fttr_ctx *ctx);
int zx201_olt_onu_stats(struct fttr_ctx *ctx, unsigned int id,
			struct zx201_onu_stats *stats);
int zx201_olt_isolate_onu(struct fttr_ctx *ctx, uint8_t onu_id, bool isolate);
int zx201_olt_reboot_onu(struct fttr_ctx *ctx, uint8_t onu_id);
void zx201_led_update(struct fttr_ctx *ctx);
void zx201_olt_open_service(struct fttr_ctx *ctx, struct fttr_onu *o);
void zx201_olt_auth_policy_changed(struct fttr_ctx *ctx);
int zx201_olt_reauth(struct fttr_ctx *ctx, int onu_id);
void zx201_olt_drift_tick(struct fttr_ctx *ctx);
int zx201_olt_eqd_nudge(struct fttr_ctx *ctx, int onu_id, int bits);
const char *zx201_dba_reason_name(uint8_t reason);
const char *zx201_dba_reg_name(unsigned int i);
uint32_t zx201_dba_reg_addr(unsigned int i);
void zx201_dba_guard_reset(void);
void zx201_dba_cfg_changed(struct fttr_ctx *ctx);
/* ubus dba.confirm_left: seconds of the confirmation window still to run */
int64_t zx201_dba_confirm_left(const struct fttr_ctx *ctx, int64_t now);
int zx201_dba_manual_static(struct fttr_ctx *ctx);
int zx201_dba_test_block(struct fttr_ctx *ctx);

/* Drift control in effect; it was never tried with a native 1.244G receiver */
static inline uint8_t fttr_drift_mode(const struct fttr_ctx *ctx)
{
	if (ctx->cfg.drift_mode != FTTR_DRIFT_AUTO)
		return ctx->cfg.drift_mode;
	return ctx->urx_2x ? FTTR_DRIFT_ON : FTTR_DRIFT_OFF;
}

/* omci_olt.c */
int omci_olt_open(struct fttr_ctx *ctx);
void omci_olt_handle_rx(struct fttr_ctx *ctx);
int omci_olt_provision_onu(struct fttr_ctx *ctx, struct fttr_onu *onu);
void omci_olt_auth_start(struct fttr_ctx *ctx, struct fttr_onu *onu);
bool omci_olt_provision_tick(struct fttr_ctx *ctx);
int omci_olt_poll_onu_telemetry(struct fttr_ctx *ctx, struct fttr_onu *onu);
void omci_olt_mgmt_changed(struct fttr_ctx *ctx);
void omci_olt_onu_forget(struct fttr_onu *onu);
void omci_olt_optical_apply(const struct fttr_ctx *ctx, struct fttr_onu *onu);
const char *omci_olt_mgmt_state_name(const struct fttr_ctx *ctx, const struct fttr_onu *onu);
void omci_olt_close(struct fttr_ctx *ctx);

/* zte_fttrd.c */
void fttr_sync_datapath_sysfs(struct fttr_ctx *ctx, bool force);
void fttr_flush_onu_datapath(uint8_t onu_id);
void fttr_schedule_relight(struct fttr_ctx *ctx, int delay_ms);

#endif /* ZTE_FTTRD_H */
