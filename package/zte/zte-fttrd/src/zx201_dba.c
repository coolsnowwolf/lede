/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Hardware SR-DBA T-CONT table for the ZX201 mini-OLT, as the stock
 * G7615AV5 xpondrv (V3.0.6P3N3) builds it. No I/O: zx201_olt.c writes the
 * result.
 *
 * tcont_cfg_ram (reg id 0x9f7, 7 words, one entry per Alloc-ID):
 *   fix[19:0] ass[39:20] bmax[59:40] pls[60] dbru[62:61] ploam_en[63]
 *   dba_mode[65:64] gap[67:66] rate_mode[68] pon_mode[69] gap_next[83:71]
 *   access_num[86:84] xab[88:87] eob[89] sob[90] act[115:96] req[147:128]
 *   new_gap_next[172:160] new_weight[182:173] new_class[185:183]
 * act/req and the gap counters are the engine's own state and written 0.
 *
 * Per slave k (stock TcontCfgMake @0x21a850, auto_add_tcont @0x38c8ec):
 *   OMCC  Alloc-ID k:        fix = bmax = 44, ass 0, dbru 0, ploam_en 1, xab 2
 *   data  Alloc-ID 0x100+k:  fix/ass/bmax from B/s, dbru 1, xab 1, class 6
 * Gap chain: k1 -> 0x100+k1 -> k2 -> ... -> 0x100+kN -> 0x1fff, both T-CONTs
 * of a slave in one burst (stock getGTcontBurstMode 1 on FPP chips: OMCC
 * sob, data eob; an OMCC alone is sob and eob). New chain: the data T-CONTs
 * only (Sub_TcontCfgLinkNewChain @0x213678 skips xab 2 and alloc == onu),
 * by class, here all class 6, in gap chain order.
 */
#include <string.h>

#include "zte_fttrd.h"

/* Bit positions in the 224-bit entry */
#define F_FIX		19, 0
#define F_ASS		39, 20
#define F_BMAX		59, 40
#define F_DBRU		62, 61
#define F_PLOAM_EN	63, 63
#define F_DBA_MODE	65, 64
#define F_GAP		67, 66
#define F_RATE_MODE	68, 68
#define F_GAP_NEXT	83, 71
#define F_XAB		88, 87
#define F_EOB		89, 89
#define F_SOB		90, 90
#define F_NEW_NEXT	172, 160
#define F_NEW_WEIGHT	182, 173
#define F_NEW_CLASS	185, 183

static void dba_field_set(uint32_t w[FTTR_DBA_WORDS], unsigned int hi, unsigned int lo, uint32_t v)
{
	for (unsigned int b = lo; b <= hi && b < FTTR_DBA_WORDS * 32U; b++) {
		const uint32_t m = 1U << (b & 31U);

		if ((v >> (b - lo)) & 1U)
			w[b >> 5] |= m;
		else
			w[b >> 5] &= ~m;
	}
}

/* B/s to table units; a value that is not 0 is at least min_access_len_g */
static uint32_t dba_units(uint64_t bytes_per_sec, uint8_t rate)
{
	const uint64_t unit = (uint64_t)FTTR_DBA_UNIT_BPS * (rate == FTTR_RATE_SYM ? 2U : 1U);
	uint64_t u;

	if (!bytes_per_sec)
		return 0;
	u = bytes_per_sec / unit;
	if (u < FTTR_DBA_MIN_ACCESS)
		u = FTTR_DBA_MIN_ACCESS;
	if (u > 0xfffffU)
		u = 0xfffffU;
	return (uint32_t)u;
}

static void dba_common(struct fttr_dba_entry *e, uint8_t rate)
{
	dba_field_set(e->w, F_DBA_MODE, 1U);	/* OltDbaSetMode(2) stored as 1 */
	dba_field_set(e->w, F_GAP, FTTR_DBA_GAP);
	dba_field_set(e->w, F_RATE_MODE, rate == FTTR_RATE_SYM ? 1U : 0U);
}

void fttr_dba_build(const struct fttr_dba_in *in, unsigned int n_in,
		    uint32_t guaranteed_mbps, uint32_t max_mbps,
		    struct fttr_dba_table *t)
{
	uint64_t fixed = 0, assured = 0, raw_max = 0;
	uint64_t raw[FTTR_DBA_SLOTS];
	unsigned int n = 0;

	memset(t, 0, sizeof(*t));
	t->gap_head = FTTR_DBA_NONE;
	t->new_head = FTTR_DBA_NONE;
	if (n_in > FTTR_MAX_ONUS)
		n_in = FTTR_MAX_ONUS;

	/* 1. Values per T-CONT, gap chain order */
	for (unsigned int i = 0; i < n_in; i++) {
		const uint8_t rate = in[i].rate;
		struct fttr_dba_entry *e = &t->e[n++];

		e->alloc = in[i].onu_id;
		e->slot = in[i].onu_id;
		e->fix = FTTR_DBA_OMCC_UNITS;
		e->bmax = FTTR_DBA_OMCC_UNITS;
		fixed += e->fix;
		if (!in[i].data)
			continue;

		e = &t->e[n++];
		const uint32_t cap = rate == FTTR_RATE_SYM ? FTTR_DBA_MAX_MBPS_SYM : FTTR_DBA_MAX_MBPS;
		const uint32_t mbps = max_mbps && max_mbps < cap ? max_mbps : cap;

		e->alloc = (uint16_t)(0x100U + in[i].onu_id);
		e->slot = (uint8_t)(FTTR_MAX_ONUS + in[i].onu_id);
		e->fix = dba_units(FTTR_DBA_FIX_BPS, rate);
		e->ass = dba_units(guaranteed_mbps ? (uint64_t)guaranteed_mbps * 125000U :
					FTTR_DBA_ASS_BPS, rate);
		e->bmax = dba_units((uint64_t)mbps * 125000U, rate);
		fixed += e->fix;
		assured += e->ass;
	}

	/* 2. guaranteed_mbps only raises assured: never past the budget. Fixed
	 * bandwidth is sent whether used or not, so it stays at stock.
	 */
	if (fixed + assured > FTTR_DBA_ASS_BUDGET && assured) {
		const uint64_t room = FTTR_DBA_ASS_BUDGET > fixed ? FTTR_DBA_ASS_BUDGET - fixed : 0U;

		for (unsigned int i = 0; i < n; i++) {
			struct fttr_dba_entry *e = &t->e[i];
			uint64_t a;

			if (!e->ass)
				continue;
			a = (uint64_t)e->ass * room / assured;
			e->ass = a < FTTR_DBA_MIN_ACCESS ? FTTR_DBA_MIN_ACCESS : (uint32_t)a;
		}
		t->ass_scaled = true;
	}

	/* 3. Sub_Compensate_BwSlice: bmax below fix + ass becomes fix + ass + 44;
	 * the weight is what bmax leaves above them
	 */
	for (unsigned int i = 0; i < n; i++) {
		struct fttr_dba_entry *e = &t->e[i];

		if (e->bmax < e->fix + e->ass)
			e->bmax = e->fix + e->ass + FTTR_DBA_MIN_ACCESS;
		if (e->bmax > 0xfffffU)
			e->bmax = 0xfffffU;
		raw[i] = 0;
		if (e->alloc >= 0x100U) {
			raw[i] = e->bmax - e->fix - e->ass;
			if (!raw[i])
				raw[i] = 1;
			if (raw[i] > raw_max)
				raw_max = raw[i];
		}
	}

	/* 4. Entries and links. Weights per class to 1..1023 against the largest,
	 * from the values above each time, so a rebuild gives the same result.
	 */
	for (unsigned int i = 0; i < n; i++) {
		struct fttr_dba_entry *e = &t->e[i];
		const bool data = e->alloc >= 0x100U;
		const uint8_t onu = (uint8_t)(e->alloc & 0xffU);
		uint8_t rate = FTTR_RATE_GPON;
		bool alone;

		for (unsigned int k = 0; k < n_in; k++) {
			if (in[k].onu_id == onu)
				rate = in[k].rate;
		}
		memset(e->w, 0, sizeof(e->w));
		dba_field_set(e->w, F_FIX, e->fix);
		dba_field_set(e->w, F_ASS, e->ass);
		dba_field_set(e->w, F_BMAX, e->bmax);
		/* TcontCfgUpdateDbaDbrMode: no DBRu when fix == bmax */
		dba_field_set(e->w, F_DBRU, e->fix == e->bmax ? 0U : 1U);
		dba_common(e, rate);
		dba_field_set(e->w, F_GAP_NEXT, i + 1U < n ? t->e[i + 1U].alloc : FTTR_DBA_NONE);
		if (!data) {
			alone = i + 1U >= n || t->e[i + 1U].alloc != 0x100U + onu;
			dba_field_set(e->w, F_PLOAM_EN, 1U);
			dba_field_set(e->w, F_XAB, 2U);
			dba_field_set(e->w, F_SOB, 1U);
			dba_field_set(e->w, F_EOB, alone ? 1U : 0U);
			continue;
		}
		uint16_t next = FTTR_DBA_NONE;

		for (unsigned int k = i + 1U; k < n; k++) {
			if (t->e[k].alloc >= 0x100U) {
				next = t->e[k].alloc;
				break;
			}
		}
		e->weight = (uint16_t)((raw[i] * FTTR_DBA_WEIGHT_MAX + raw_max / 2U) / raw_max);
		if (e->weight < 1U)
			e->weight = 1U;
		if (e->weight > FTTR_DBA_WEIGHT_MAX)
			e->weight = FTTR_DBA_WEIGHT_MAX;
		dba_field_set(e->w, F_XAB, 1U);
		dba_field_set(e->w, F_EOB, 1U);
		dba_field_set(e->w, F_NEW_NEXT, next);
		dba_field_set(e->w, F_NEW_WEIGHT, e->weight);
		dba_field_set(e->w, F_NEW_CLASS, FTTR_DBA_CLASS);
		if (t->new_head == FTTR_DBA_NONE)
			t->new_head = e->alloc;
	}
	t->n = n;
	if (n)
		t->gap_head = t->e[0].alloc;
}
