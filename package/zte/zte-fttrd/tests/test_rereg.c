/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Host test: a slave whose upstream hardly gets through while another one is
 * in service. Runs zx201_olt.c and omci_olt.c against a small model of the
 * mini-OLT and two slaves, with its own clock:
 *   cc -std=gnu11 -Wall -Wextra -I../src test_rereg.c ../src/loid_auth.c ../src/zx201_dba.c
 */
#include <arpa/inet.h>
#include <assert.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static int sim_ioctl(int fd, unsigned long cmd, ...);
static int sim_usleep(unsigned int us);
static int sim_clock(int id, struct timespec *ts);
static ssize_t sim_send(int fd, const void *buf, size_t n, int flags);
static ssize_t sim_recv(int fd, void *buf, size_t n, int flags);

#define ioctl sim_ioctl
#define usleep sim_usleep
#define clock_gettime sim_clock
#define send sim_send
#define recv sim_recv
#include "../src/zx201_olt.c"
#include "../src/omci_olt.c"

static struct slave {
	bool here;
	uint8_t st;		/* 3, 4, 5: O3, O4, O5 */
	uint8_t id;
	uint8_t sn[8];
	unsigned int bad;	/* registrations from now on that come out bad */
	bool quiet;		/* bad, but without BIP errors */
	bool noisy;		/* BIP errors, but every answer gets through */
	uint16_t mute_me;	/* never answers requests for this ME */
	uint8_t sync;		/* MIB data sync it reports */
	unsigned int regs;
	int64_t said_us;	/* last PLOAMu */
} sl[2];

static struct fttr_ctx ctx;
static int64_t now_us;
static uint32_t regs[0x50000];
/* Counter tables: 24 words per slave upstream, 2 downstream; clear on read */
static bool counters;
static unsigned int cnt_reads, cnt_stuck;
static uint32_t cnt_up[FTTR_MAX_ONUS * 24], cnt_down[FTTR_MAX_ONUS * 2];
static uint32_t frames_us, sop, bip, rnd, laser_restarts;
static struct zx201_omci_frame rxq[64];
static unsigned int rxn;

static bool is_bad(const struct slave *s)
{
	return s->st == 5U && s->regs <= s->bad;
}

static int sim_clock(int id, struct timespec *ts)
{
	(void)id;
	ts->tv_sec = now_us / 1000000;
	ts->tv_nsec = now_us % 1000000 * 1000;
	return 0;
}

/* 125 us frames: one burst per slave in O5, a BIP error every third burst */
static int sim_usleep(unsigned int us)
{
	now_us += us;
	frames_us += us;
	for (; frames_us >= 125U; frames_us -= 125U) {
		regs[ZX201_REG_DTX_SUPERCNT]++;
		for (int i = 0; i < 2; i++) {
			if (sl[i].st != 5U)
				continue;
			sop++;
			if (((is_bad(&sl[i]) && !sl[i].quiet) || sl[i].noisy) &&
			    sop % 3U == 0U)
				bip++;
		}
	}
	return 0;
}

static void ploamd(void)
{
	const uint32_t d0 = regs[ZX201_REG_PLOAMD_DATA0], d1 = regs[ZX201_REG_PLOAMD_DATA1];
	const uint32_t d2 = regs[ZX201_REG_PLOAMD_DATA2];
	const uint8_t sn[8] = {
		(uint8_t)d0, (uint8_t)(d1 >> 24), (uint8_t)(d1 >> 16), (uint8_t)(d1 >> 8),
		(uint8_t)d1, (uint8_t)(d2 >> 24), (uint8_t)(d2 >> 16), (uint8_t)(d2 >> 8)
	};

	for (int i = 0; i < 2; i++) {
		struct slave *s = &sl[i];

		if ((d0 >> 16 & 0xffU) == 0x03U && s->st == 3U && !memcmp(sn, s->sn, 8)) {
			s->id = (uint8_t)(d0 >> 8);
			s->st = 4;
		} else if ((d0 >> 16 & 0xffU) == 0x05U && s->st > 3U && d0 >> 24 == s->id) {
			s->st = 3;
			s->said_us = now_us + 3000000;
		}
	}
}

/* A slave in O3 or O4 answers the next look at the PLOAMu FIFO */
static uint32_t ploamu(void)
{
	for (int i = 0; i < 2; i++) {
		struct slave *s = &sl[i];
		const uint8_t *n = s->sn;

		if (!s->here || !ctx.laser_on || (s->st != 3U && s->st != 4U) ||
		    now_us < s->said_us + 100000)
			continue;
		s->said_us = now_us;
		regs[ZX201_REG_UPPPFDT0] = (s->st == 4U ? (uint32_t)s->id << 24 : 0xff000000U) |
					   0x010000U | (uint32_t)n[0] << 8 | n[1];
		regs[ZX201_REG_UPPPFDT1] = (uint32_t)n[2] << 24 | (uint32_t)n[3] << 16 |
					   (uint32_t)n[4] << 8 | n[5];
		regs[ZX201_REG_UPPPFDT2] = (uint32_t)n[6] << 24 | (uint32_t)n[7] << 16;
		regs[ZX201_REG_UPPPFDT3] = s->st == 4U ? 0x4110U : 0x4410U;
		regs[ZX201_REG_UPPPFDT4] = 0x377905c3U;
		if (s->st == 4U) {
			s->st = 5;
			s->regs++;
		}
		return 1U;
	}
	return 0U;
}

static void count_read(uint32_t *word, uint32_t data0)
{
	assert((word >= cnt_up && word < &cnt_up[FTTR_MAX_ONUS * 24]) ||
	       (word >= cnt_down && word < &cnt_down[FTTR_MAX_ONUS * 2]));
	if (++cnt_reads == cnt_stuck)
		return;
	regs[data0] = *word;
	*word = 0;
}

static int sim_ioctl(int fd, unsigned long cmd, ...)
{
	struct zx201_kreq *r;
	uint32_t reg, val;
	va_list ap;

	(void)fd;
	va_start(ap, cmd);
	r = va_arg(ap, struct zx201_kreq *);
	va_end(ap);
	if (cmd != ZX201_IOC_READ && cmd != ZX201_IOC_WRITE)
		return 0;
	reg = ((uint32_t)r->address[0] << 24 | (uint32_t)r->address[1] << 16 |
	       (uint32_t)r->address[2] << 8 | r->address[3]) >> 7;
	assert(reg < sizeof(regs) / sizeof(regs[0]));
	if (cmd == ZX201_IOC_WRITE) {
		val = (uint32_t)r->data[0] << 24 | (uint32_t)r->data[1] << 16 |
		      (uint32_t)r->data[2] << 8 | r->data[3];
		if (reg == ZX201_REG_PLOAMD_CTRL)
			ploamd();
		else
			regs[reg] = val;
		if (counters && reg == ZX201_REG_URX_IND_CMD && val >> 20 == 0x100U)
			count_read(&cnt_up[val & 0xfffffU], ZX201_REG_URX_IND_DATA0);
		else if (counters && reg == ZX201_REG_DTX_IND_CMD && val >> 20 == 0x103U)
			count_read(&cnt_down[val & 0xfffffU], ZX201_REG_DTX_IND_DATA0);
		return 0;
	}
	if (counters && cnt_reads == cnt_stuck &&
	    (reg == ZX201_REG_URX_IND_STA || reg == ZX201_REG_DTX_IND_STA)) {
		r->result_le = 0;
		return 0;
	}
	switch (reg) {
	case ZX201_REG_DTX_IND_STA:
	case ZX201_REG_URX_IND_STA:
	case ZX201_REG_URSM_IND_STA:
	case ZX201_REG_DBA_CHS:
	case ZX201_REG_DBA_BWMST:
		val = 1U;
		break;
	case ZX201_REG_DBA_CBAC:	/* the commit is done at once */
		val = regs[reg] & ~(1U << 8);
		break;
	case ZX201_REG_UPPPFDTS:
		val = ploamu();
		break;
	case ZX201_REG_UGTC_BURST_CNT:
		val = sop << 16;
		break;
	case ZX201_REG_URX_BIP_ERR:
		val = bip & 0xffffffU;
		break;
	default:
		val = regs[reg];
	}
	r->result_le = htole32(val);
	return 0;
}

/* The slave's answer; one in eight gets through from a bad one */
static ssize_t sim_send(int fd, const void *buf, size_t n, int flags)
{
	struct zx201_omci_frame f;

	(void)fd;
	(void)flags;
	assert(n == sizeof(f));
	memcpy(&f, buf, n);
	for (int i = 0; i < 2; i++) {
		if (sl[i].st != 5U || ntohs(f.gem_be) != sl[i].id)
			continue;
		if (sl[i].mute_me && ntohs(f.me_class_be) == sl[i].mute_me)
			break;
		rnd ^= rnd << 13;
		rnd ^= rnd >> 17;
		rnd ^= rnd << 5;
		if (is_bad(&sl[i]) && rnd % 8U)
			break;
		assert(rxn < 64U);
		memset(f.content, 0, sizeof(f.content));
		if ((f.msg_type & 0x1fU) == 9U && ntohs(f.me_class_be) == 65530U) {
			f.content[1] = 0x40U;
			memcpy(&f.content[3], FTTR_CT_FTTR_LOID, sizeof(FTTR_CT_FTTR_LOID));
		} else {
			f.content[3] = sl[i].sync;
		}
		f.msg_type = 0x20U | (f.msg_type & 0x1fU);
		rxq[rxn++] = f;
		break;
	}
	return (ssize_t)n;
}

static ssize_t sim_recv(int fd, void *buf, size_t n, int flags)
{
	(void)fd;
	(void)flags;
	if (!rxn) {
		errno = EAGAIN;
		return -1;
	}
	memcpy(buf, &rxq[0], n);
	memmove(&rxq[0], &rxq[1], --rxn * sizeof(rxq[0]));
	return (ssize_t)n;
}

/* The other files */
void fttr_sync_datapath_sysfs(struct fttr_ctx *c, bool force) { (void)c; (void)force; }
void fttr_flush_onu_datapath(uint8_t onu_id) { (void)onu_id; }
void fttr_schedule_relight(struct fttr_ctx *c, int ms) { (void)c; (void)ms; laser_restarts++; }
double ux3326_sample_burst_rssi_dbm(struct fttr_ctx *c) { (void)c; return -20.0; }
enum fttr_bob_chip ux3326_detect_chip(void) { return 0; }

/* The timers of zte_fttrd.c; true once slave 1 is provisioned */
static bool run(int sec, bool stop)
{
	const int64_t end = now_us + sec * 1000000LL;
	int64_t poll = now_us, prov = now_us;

	while (now_us < end) {
		sim_usleep(10000);
		omci_olt_handle_rx(&ctx);
		if (now_us >= prov) {
			(void)omci_olt_provision_tick(&ctx);
			prov = now_us + 250000;
		}
		if (now_us >= poll) {
			bool ranging = false;

			if (ctx.relight_pending)
				zx201_olt_relight_complete(&ctx);
			(void)zx201_olt_poll_ploam_and_ranging(&ctx);
			for (int i = 0; i < FTTR_MAX_ONUS; i++)
				ranging |= ctx.onus[i].present &&
					   ctx.onus[i].state == ONU_STATE_O4_RANGING;
			poll = now_us + (ranging ? 150000 : 2000000);
		}
		if (stop && ctx.onus[1].present && ctx.onus[1].online &&
		    ctx.onus[1].state == ONU_STATE_OMCI_SYNCED)
			return true;
	}
	return false;
}

static void start(uint8_t loid_mode, unsigned int bad)
{
	const struct fttr_loid_opts lo = {
		.auth = loid_mode == FTTR_LOID_ONLY ? "loid" : NULL
	};

	memset(&ctx, 0, sizeof(ctx));
	memset(sl, 0, sizeof(sl));
	memset(regs, 0, sizeof(regs));
	rxn = 0;
	laser_restarts = 0;
	now_us = 1000000000;
	rnd = 1;
	for (int i = 0; i < 2; i++) {
		sl[i].st = 3;
		memcpy(sl[i].sn, "TEST\0\0\0", 8);
		sl[i].sn[7] = (uint8_t)(i + 1);
		sl[i].sync = 1U;
	}
	assert(!fttr_loid_parse_cfg(&ctx.cfg, &lo));
	assert(ctx.cfg.loid_mode == loid_mode);
	ctx.cfg.enabled = true;
	ctx.cfg.auto_auth = true;
	ctx.bosa.calibrated = true;
	ctx.hw_ready = true;
	ctx.laser_on = true;
	ctx.urx_2x = true;
	ctx.urx_prof = FTTR_URX_STOCK;
	sl[0].here = true;
	run(100, false);
	assert(ctx.onus[0].state == ONU_STATE_OMCI_SYNCED);
	sl[1].bad = bad;
	sl[1].here = true;
}

static void test_cured(uint8_t mode, bool quiet, int within)
{
	int64_t t0;

	start(mode, 1);
	sl[1].quiet = quiet;
	t0 = now_us;
	assert(run(within, true));
	printf("mode %u%s: in service %lld s after it came up, %u registrations\n", mode,
	       quiet ? ", no BIP errors" : "", (long long)(now_us - t0) / 1000000, sl[1].regs);
	assert(sl[1].regs == 2U && sl[0].regs == 1U && !laser_restarts);
	assert(ctx.onus[0].state == ONU_STATE_OMCI_SYNCED && !ctx.onus[1].reregs);
}

static void test_onu_stats(void)
{
	struct zx201_onu_stats s;

	start(FTTR_LOID_LEGACY, 0);
	counters = true;
	cnt_stuck = 0;
	ctx.urx_ind_ok = false;
	assert(zx201_olt_onu_stats(&ctx, 0, &s) == -EOPNOTSUPP);
	ctx.urx_ind_ok = true;
	assert(zx201_olt_onu_stats(&ctx, FTTR_MAX_ONUS, &s) == -EINVAL);
	assert(zx201_olt_onu_stats(&ctx, 5, &s) == -ENOENT);

	for (unsigned int id = 0; id < FTTR_MAX_ONUS; id++) {
		ctx.onus[id].present = ctx.onus[id].online = true;
		ctx.onus[id].onu_id = (uint8_t)id;
		for (uint32_t i = 0; i < 24U; i++)
			cnt_up[id * 24U + i] = (id + 1U) << 16 | i;
		cnt_down[id * 2U] = 1000U + id;
		cnt_down[id * 2U + 1U] = 2000U + id;
		assert(!zx201_olt_onu_stats(&ctx, id, &s));
		assert(s.up_ploam_valid == (id + 1U) << 16 && s.up_ploam_errors % 65536U == 1U);
		assert(s.up_ploam_fifo_full % 65536U == 2U && s.up_fec_error_blocks % 65536U == 5U);
		assert(s.up_fec_error_bits % 65536U == 6U && s.up_fec_corrected_blocks % 65536U == 7U);
		assert(s.up_fec_code_blocks % 65536U == 8U && s.up_gem_bytes % 65536U == 16U);
		assert(s.up_burst_detected == id + 1U && s.up_burst_lost == 12U);
		assert(s.up_bip_errors == ((id + 1U) << 16 | 13U));
		assert(s.up_gem_ogsl == id + 1U && s.up_gem_ocg == 15U);
		assert(s.down_gem_frames == 1000U + id && s.down_payload_bytes == 2000U + id);
		assert(!zx201_olt_onu_stats(&ctx, id, &s) && !s.up_gem_bytes && !s.up_burst_lost);
	}

	/* Shared with the DBA watchdog: neither side loses bursts to the other */
	ctx.dba_hw = true;
	zx201_burst_tick(&ctx);
	cnt_up[12] = 70U << 16 | 3U;
	zx201_burst_tick(&ctx);
	assert(ctx.onus[0].burst_det_delta == 70U);
	cnt_up[12] = 5U << 16 | 1U;
	assert(!zx201_olt_onu_stats(&ctx, 0, &s) && s.up_burst_detected == 75U && s.up_burst_lost == 4U);
	zx201_burst_tick(&ctx);
	assert(ctx.onus[0].burst_det_delta == 5U);

	/* What ranging left behind does not count, with or without the watchdog */
	for (int hw = 0; hw < 2; hw++) {
		ctx.dba_hw = hw;
		cnt_up[12] = 9U << 16 | 2U;
		cnt_up[13] = 3U;
		zx201_onu_burst_reset(&ctx, &ctx.onus[0]);
		assert(!zx201_olt_onu_stats(&ctx, 0, &s));
		assert(!s.up_burst_detected && !s.up_burst_lost && !s.up_bip_errors);
	}

	/* Any read that does not complete fails the call */
	for (unsigned int n = 1; n <= 13U; n++) {
		cnt_reads = 0;
		cnt_stuck = n;
		memset(&s, 0x55, sizeof(s));
		assert(zx201_olt_onu_stats(&ctx, 0, &s) == -EIO && cnt_reads == n);
		assert(s.up_ploam_valid == 0x55555555U);
	}
	counters = false;
	printf("onu_stats: %u slaves\n", FTTR_MAX_ONUS);
}

/* Never gets better: FTTR_REREG_MAX tries, the other one is left alone */
static void test_cap(void)
{
	start(FTTR_LOID_LEGACY, 1000);
	assert(!run(3600, true));
	printf("never cured: %u registrations in an hour, %u asked for\n",
	       sl[1].regs, ctx.onus[1].reregs);
	assert(ctx.onus[1].reregs == FTTR_REREG_MAX);
	assert(sl[0].regs == 1U && !laser_restarts);
	assert(ctx.onus[0].state == ONU_STATE_OMCI_SYNCED);
}

/*
 * Its own answers all get through; it only never answers one request the
 * service depends on, and stays in O5 with the service open. Not this case,
 * whatever the receiver counts for the other slave.
 */
static void test_mute_me(int noise)
{
	start(FTTR_LOID_LEGACY, 0);
	sl[1].mute_me = 266;
	run(3, false);
	assert(sl[1].st == 5U);
	sl[0].noisy = true;
	assert(!run(noise, true));
	sl[0].noisy = false;
	assert(!run(3600 - noise, true));
	printf("ME unanswered, %d s of errors from the other slave: %u registration(s), %u run(s) timed out\n",
	       noise, sl[1].regs, ctx.onus[1].omci_timeouts);
	assert(ctx.onus[1].omci_timeouts >= FTTR_REREG_TIMEOUTS);
	assert(sl[1].regs == 1U && sl[0].regs == 1U && !laser_restarts);
}

/* Answers were lost while it was in service, but no longer when its runs fail */
static void test_loss_over(void)
{
	start(FTTR_LOID_LEGACY, 0);
	assert(run(60, true));
	sl[1].bad = 1;
	run(60, false);
	assert(ctx.onus[1].online && ctx.onus[1].omci_loss >= FTTR_REREG_LOSS);
	sl[1].bad = 0;
	run(60, false);
	assert(!ctx.onus[1].omci_loss);
	sl[1].mute_me = 266;
	sl[1].sync = 0;
	run(3600, false);
	assert(ctx.onus[1].state == ONU_STATE_O5_OPERATION);
	assert(ctx.onus[1].omci_timeouts >= FTTR_REREG_TIMEOUTS);
	assert(sl[1].regs == 1U && sl[0].regs == 1U && !laser_restarts);
}

/* What counts as a timed-out run of the LOID check */
static void test_auth_timeouts(void)
{
	struct fttr_onu *o = &ctx.onus[1];

	/* LOID ME given: a refusal is an answer */
	start(FTTR_LOID_ONLY, 0);
	ctx.cfg.loid_me = FTTR_LOID_ME_ITU;
	run(120, false);
	assert(o->online && o->auth_state == FTTR_AUTH_REJECTED && !o->omci_timeouts);
	sl[1].mute_me = fttr_loid_me_class(FTTR_LOID_ME_ITU);
	run(1200, false);
	assert(o->auth_state == FTTR_AUTH_REJECTED && o->omci_timeouts >= FTTR_REREG_TIMEOUTS);
	assert(!o->omci_loss && sl[1].regs == 1U);
}

static void test_due(void)
{
	const struct fttr_onu due = {
		.state = ONU_STATE_O5_OPERATION, .omci_loss = FTTR_REREG_LOSS,
		.omci_timeouts = FTTR_REREG_TIMEOUTS
	};
	struct fttr_onu o = due;

	assert(fttr_rereg_due(&o, 1000));
	o.state = ONU_STATE_OMCI_SYNCED;
	assert(!fttr_rereg_due(&o, 1000));
	o = due;
	o.prov_phase = 1;
	assert(!fttr_rereg_due(&o, 1000));
	/* No answer lost, or too few runs timed out: not this case */
	o = due;
	o.omci_loss--;
	assert(!fttr_rereg_due(&o, 1000));
	o = due;
	o.omci_timeouts--;
	assert(!fttr_rereg_due(&o, 1000));
	/* 60, 120, 240, 480 s apart, then no more */
	o = due;
	o.rereg_mono = 1000;
	for (o.reregs = 1; o.reregs < FTTR_REREG_MAX; o.reregs++) {
		assert(!fttr_rereg_due(&o, 1000 + (60LL << (o.reregs - 1)) - 1));
		assert(fttr_rereg_due(&o, 1000 + (60LL << (o.reregs - 1))));
	}
	assert(!fttr_rereg_due(&o, 1000000));
}

int main(void)
{
	test_due();
	test_onu_stats();
	test_cured(FTTR_LOID_LEGACY, false, 120);
	test_cured(FTTR_LOID_LEGACY, true, 120);
	test_cured(FTTR_LOID_ONLY, false, 180);
	test_cured(FTTR_LOID_ONLY, true, 180);
	test_cap();
	test_mute_me(12);
	test_mute_me(3000);
	test_loss_over();
	test_auth_timeouts();
	printf("test_rereg: all passed\n");
	return 0;
}
