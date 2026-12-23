#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host test: no GEM port of an earlier activation stays in the receive table.

    python3 target/linux/zte/tests/test_pon_stale_gem.py <patched kernel tree>

Takes the activation reset, the flow apply, the GEM table writers and the PLOAM
cases that touch the table out of the patched driver, builds them on a register
model with the host compiler ($CC, default cc) and runs ONU-ID changes on it.
The model can lose table writes while there is no downstream. A read of the GPON
table returns the entry that the read before it asked for, as measured on the
device; a write does not change what the next read returns.
"""
import os
import re
import subprocess
import sys
import tempfile

T = sys.argv[1]
D = os.path.join(T, "drivers/net/ethernet/zte")


def read(*p):
    with open(os.path.join(*p), encoding="utf-8") as f:
        return f.read()


src, hdr = read(D, "zx279133-pon.c"), read(D, "zx279133-pon.h")
uapi = next(t for d, _, fs in os.walk(os.path.join(T, "include/uapi")) for n in fs
            if n.endswith(".h") for t in [read(d, n)] if "struct zte_pon_datapath {" in t)


def func(name, required=True):
    m = re.search(r"^(?:static )?(?:inline )?(?:int|u16|u32|bool|void|unsigned int)\s%s"
                  r"\([^;{}]*\)\n\{.*?^\}\n" % name, hdr + src, re.M | re.S)
    if not m and required:
        sys.exit("%s() not found" % name)
    return m.group(0) if m else ""


def block(text, start):
    """The brace block that begins at or after start."""
    i = text.index("{", start)
    n = 0
    for k in range(i, len(text)):
        n += (text[k] == "{") - (text[k] == "}")
        if not n:
            return text[i:k + 1]
    sys.exit("unbalanced block")



gpon = func("zx279133_pon_poll_gpon_epon")
xg = src[src.index("case 0x03: /* Assign_ONU-ID */"):]
assign_x = xg[xg.index("\n"):xg.index("\n\t\tcase 0x04:")]
m = re.search(r"case 0x03: /\* Assign_ONU-ID \(OEM: O3 only\) \*/", gpon)
assign_g = gpon[m.end():gpon.index("\n\t\t\tcase 0x04:", m.end())]
m = re.search(r"case 0x08: (?=\{ /\* Encrypted_Port-ID)", gpon)
encrypt_g = block(gpon, m.end())
m = re.search(r"case 0x0e: (?=\{ /\* Configure_Port-ID)", gpon)
omcc_g = block(gpon, m.end())
m = re.search(r'seq_puts\(m, "gem_rx_table="\);\s*(for \([^{]*)', src)
dump_g = m.group(1) + block(src, m.end()) if m else ""

structs = "".join(re.search(r"^struct %s \{.*?^\};\n" % n, t, re.M | re.S).group(0)
                  for n, t in (("zte_pon_flow", uapi), ("zx279133_pon_flow_entry", hdr)))
enums = "".join(re.findall(r"^enum \w+ \{[^}]*ZTE_PON_(?:MODE|VLAN)_[^}]*\};\n", uapi, re.M))
enums += "".join(re.findall(r"^#define ZTE_PON_MAX_FLOWS.*\n", uapi, re.M))
code = "".join(func(n, r) for n, r in (
    ("zx279133_pon_mode_is_epon", True),
    ("zx279133_pon_mode_is_lp", True),
    ("zx279133_pon_max_data_tconts", True),
    ("zx279133_pon_get_omcc_gem_id", True),
    ("zx279133_pon_mmio_ready", True),
    ("zx279133_pon_rx_table_live", False),
    ("zx279133_pon_gem_entry", False),
    ("zx279133_pon_cam_write", True),
    ("zx279133_pon_ugem_write", True),
    ("zx279133_pon_write_tcont", True),
    ("zx279133_pon_gem_in_flows", True),
    ("zx279133_pon_clear_gems", False),
    ("zx279133_pon_reset_activation", True),
    ("zx279133_pon_apply_flows_locked", True),
))

PRE = r"""
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef unsigned int uint;
typedef u8 __u8; typedef u16 __u16; typedef u32 __u32;
#define __iomem
#define BIT(n) (1U << (n))
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define LB 64
#define DECLARE_BITMAP(n, b) unsigned long long n[(b) / LB]
#define __set_bit(n, p) ((p)[(n) / LB] |= 1ULL << ((n) % LB))
#define __clear_bit(n, p) ((p)[(n) / LB] &= ~(1ULL << ((n) % LB)))
#define test_bit(n, p) (!!((p)[(n) / LB] >> ((n) % LB) & 1))
#define bitmap_zero(p, b) memset(p, 0, (b) / 8)
#define for_each_set_bit(i, p, n) for ((i) = 0; (i) < (n); (i)++) if (test_bit(i, p))
#define spin_lock_bh(l) ((void)(l))
#define spin_unlock_bh(l) ((void)(l))
#define get_random_u32_below(n) ((n) / 2)
#define get_unaligned_be16(p) ((u16)((p)[0] << 8 | (p)[1]))
#define dev_info(...) ((void)0)
#define lockdep_assert_held(l) ((void)0)
#define jiffies 0UL
#define msecs_to_jiffies(x) (x)
#define ZX279133_PON_TX_IDLE 0U
"""
MID = r"""
struct zx279133_eth { bool hardware_prepared; };
struct zx279133_pon {
	u8 *pon_base, *topcrm_base, *pon_serdes_base;
	struct zx279133_eth *eth;
	void *dev;
	int path_lock, omci_fifo_lock;
	u8 pon_mode, pon_sn[16], pon_sn_bytes[8];
	u16 pon_onu_id, gpon_omcc_port, last_omcc_onu_id, omci_configured_onu_id;
	u16 ploam_alloc_ids[15], last_assigned_alloc_id, epon_assigned_llid;
	u32 pon_onu_state, last_ugem_c4, last_ugem_c8, pon_eqd, last_tx_ctrl;
	u32 epon_eop_err_cnt, epon_last_reg_ack, epon_stall_last_rx;
	u32 epon_stall_last_reg_req, epon_stall_last_disgate, last_loid_auth_status;
	unsigned long ranging_deadline, epon_silence_until, epon_stall_since_jiffies;
	bool pon_initialized, tx_enabled, disabled, emergency_stop, reinit_in_progress;
	bool defer_tx_until_configured, service_ready, has_vlan_rewrite, keys_derived;
	bool omci_mic_verified, has_custom_msk, has_prev_omci_ik, o5_5949c_primed;
	bool epon_churning_active, epon_irq_offline, epon_last_reg_ack_valid;
	bool epon_recov_paused;
	int omci_ik_defer_pkts, omci_active_tx_path;
	bool uc_key_valid[4];
	DECLARE_BITMAP(gpon_aes_ports, 4096);
	DECLARE_BITMAP(gpon_gem_hw, 4096);
	DECLARE_BITMAP(xgem_hw, 65536);
	bool flows_stale;
	unsigned int flow_count;
	struct zx279133_pon_flow_entry flows[ZTE_PON_MAX_FLOWS];
};

/* Register model */
#define PON_SZ 0x300000U
static u32 regs[PON_SZ / 4], xcam[65536], xaes[65536], cam_data, cam_addr;
static bool light = true, lossy = true, pll = true, delayed = true;
static u32 fetched;	/* table entry of the last read */
static u8 xg_mode;
static unsigned long n_mmio;
static u16 guard[8]; static int n_guard, gaps;

static bool gem_valid(unsigned int g)
{ return xg_mode ? (xcam[g] & 2) : (regs[(0x8c000 + 4 * g) / 4] & 1); }
static void gap_check(void)
{
	int i;

	for (i = 0; i < n_guard; i++)
		gaps += !gem_valid(guard[i]);
}
static uintptr_t base_pon, base_crm, base_sds;
static u32 readl(const void *p)
{
	uintptr_t a = (uintptr_t)p;
	u32 off;

	n_mmio++;
	if (a >= base_sds)
		return a - base_sds == 0xe4 ? (light ? 2 : 1) : 0;
	if (a >= base_crm)
		return a - base_crm == 0x48 ? (pll ? 4 : 0) : 0;
	off = a - base_pon;
	switch (off) {
	case 0x58818: case 0x5a018: return 1;
	case 0x5881c: return cam_data;
	case 0x280098: return 0xaaa;
	case 0x84014: return light ? 0 : BIT(4);
	case 0x58414: return light ? 0 : BIT(4);
	}
	if (delayed && off >= 0x8c000 && off < 0x90000) {
		u32 v = fetched;

		fetched = regs[off / 4];
		return v;
	}
	return regs[off / 4];
}
static void writel(u32 v, void *p)
{
	uintptr_t a = (uintptr_t)p;
	u32 off = a - base_pon;
	bool lost = lossy && !light;

	n_mmio++;
	if (a >= base_crm)
		return;
	if (off == 0x58814) {
		cam_addr = v & 0xffff;
		if (v & BIT(27))
			cam_data = xcam[cam_addr];
	} else if (off == 0x5881c) {
		if (!lost)
			xcam[cam_addr] = v;
	} else if (off == 0x5a01c) {
		if (!lost)
			xaes[regs[0x5a014 / 4] & 0xffff] = v;
	} else if (off >= 0x8c000 && off < 0x90000) {
		if (!lost)
			regs[off / 4] = v;
	} else {
		regs[off / 4] = v;
	}
	gap_check();
}
#define udelay(x) ((void)0)

static u32 zx279133_tx_pon_control, omci_tx_mode;
static u16 zx279133_omcc_gem_id;
static void *zx279133_pon_rx_fixup_hook;
#define zx279133_pon_rx_vlan_fixup ((void *)1)
static void zx279133_pon_set_state(struct zx279133_pon *pon, u32 st, u16 id)
{ pon->pon_onu_state = st; pon->pon_onu_id = id; }
static void zx279133_pon_gpon_set_sn_alloc_en(struct zx279133_pon *p, bool e) { (void)p; (void)e; }
#define NOP(...) ((void)0)
#define zx279133_pon_activation_allowed(p) true
#define zx279133_flow_offload_flush NOP
#define zx279133_pon_set_upstream NOP
#define zx279133_pon_set_tx_power NOP
#define zx279133_pon_set_sn_alloc_en NOP
#define zx279133_pon_read_ugem_tx_cnt NOP
#define zx279133_pon_gpon_set_tx_enable NOP
#define zx279133_pon_gpon_reset_preamble_defaults NOP
#define zx279133_pon_flush_rx_ring NOP
#define zx279133_pon_epon_usch_quiesce NOP
#define zx279133_pon_epon_random_delay NOP
#define zx279133_pon_derive_keys NOP
#define zx279133_pon_bind_stat_monitors NOP
#define zx279133_pon_gpon_send_ack NOP
#define zx279133_pon_init_omci_fifo NOP
#define zx279133_pon_bump_state_seq NOP
#define zx279133_pon_update_reg_mic NOP
#define zx279133_pon_update_ack_mic NOP
#define zx279133_pon_clear_tconts NOP
"""
POST = r"""
static struct zx279133_eth e;
static struct zx279133_pon P, *pon = &P;
static int bad;

static void ploam_g(u8 msg_id, const u8 *content)
{
	u8 dst_id = 0xff;

	(void)dst_id;
	switch (msg_id) {
	case 0x03: @ASSIGN_G@
	case 0x08: @ENCRYPT_G@
	case 0x0e: @OMCC_G@
	}
}
static void ploam_x(const u8 *msg)
{
	u16 msg_onu_id = 0x3ff;

	switch (msg[2]) {
	case 0x03: @ASSIGN_X@
	}
}
static void assign(u16 id)
{
	u8 g[10] = { (u8)id }, x[48] = { 0, 0, 3, 0, id >> 8, id };

	pon->pon_onu_state = 3;	/* O3: downstream sync, serial number sent */
	pon->tx_enabled = true;
	memcpy(g + 1, pon->pon_sn_bytes, 8);
	memcpy(x + 6, pon->pon_sn_bytes, 8);
	if (xg_mode)
		ploam_x(x);
	else
		ploam_g(3, g);
}
static void range(void) { pon->pon_onu_state = 5; }
#define UC(g) { .alloc_id = (g), .gem_id = (g), .uni_vid = 0xffff, .ani_vid = 0xffff }
#define MC(g) { .gem_id = (g), .uni_vid = 0xffff, .ani_vid = 0xffff, .multicast = 1 }
#define APPLY(...) do { static const struct zte_pon_flow f[] = { __VA_ARGS__ }; \
	zx279133_pon_apply_flows_locked(pon, f, sizeof(f) / sizeof(f[0])); } while (0)
static void apply_none(void) { zx279133_pon_apply_flows_locked(pon, NULL, 0); }
static void reset(void) { zx279133_pon_reset_activation(pon); }

static void init(u8 mode)
{
	static u8 space[PON_SZ + 0x2000];

	memset(regs, 0, sizeof(regs)); memset(xcam, 0, sizeof(xcam));
	memset(xaes, 0, sizeof(xaes)); memset(&P, 0, sizeof(P));
	base_pon = (uintptr_t)space; base_crm = base_pon + PON_SZ; base_sds = base_crm + 0x1000;
	P.pon_base = space; P.topcrm_base = space + PON_SZ; P.pon_serdes_base = P.topcrm_base + 0x1000;
	P.eth = &e; e.hardware_prepared = true;
	P.pon_initialized = true; P.pon_mode = mode;
	P.pon_onu_id = 0x3ff; P.gpon_omcc_port = 0xffff; P.pon_onu_state = 1;
	memcpy(P.pon_sn, "TEST", 4); memcpy(P.pon_sn_bytes, "TEST\1\2\3\4", 8);
	xg_mode = mode != ZTE_PON_MODE_GPON;
	light = pll = lossy = true; fetched = 0; n_guard = gaps = 0;
}
static void table(const char *what, const char *want)
{
	char got[512] = ""; unsigned int g, n = 0;

	for (g = 0; g < (xg_mode ? 65536U : 4096U) && n < sizeof(got) - 8; g++)
		if (gem_valid(g))
			n += snprintf(got + n, sizeof(got) - n, "%s%x", n ? " " : "", g);
	printf("%s %-62s [%s]", strcmp(got, want) ? "FAIL" : "ok  ", what, got);
	if (strcmp(got, want)) {
		printf(" want [%s]", want);
		bad++;
	}
	printf("\n");
}
static char dumped[512];
static void seq_printf(void *m, const char *fmt, unsigned int gem, unsigned int ent)
{ size_t n = strlen(dumped); (void)m; snprintf(dumped + n, sizeof(dumped) - n, fmt, gem, ent); }
static void dump(const char *what, const char *want)
{
	void *m = NULL; unsigned int gem = 0;

	(void)m; (void)gem;
	dumped[0] = 0;
	@DUMP_G@
	printf("%s %-62s [%s]", strcmp(dumped, want) ? "FAIL" : "ok  ", what, dumped);
	if (strcmp(dumped, want)) {
		printf(" want [%s]", want);
		bad++;
	}
	printf("\n");
}
static u32 entry(unsigned int g) { return regs[(0x8c000 + 4 * g) / 4]; }
static void ck(const char *what, long got, long want)
{
	printf("%s %-62s %ld\n", got == want ? "ok  " : "FAIL", what, got);
	bad += got != want;
}

#define F1 UC(0x101), MC(0xffd), MC(0xffe)
#define F0 UC(0x100), MC(0xffd), MC(0xffe)

static void up1(void) { light = true; assign(1); range(); APPLY(F1); }
static void up0(void) { light = true; assign(0); range(); APPLY(F0); }

static void both_modes(u8 mode, const char *n)
{
	int l;

	for (l = 1; l >= 0; l--) {
		printf("-- %s, table writes without downstream are %s\n", n, l ? "lost" : "taken");
		init(mode); lossy = l; up1();
		table("ONU-ID 1", "1 101 ffd ffe");
		light = false; reset(); apply_none(); light = true;
		assign(0);
		table("light lost, driver reset first: at Assign_ONU-ID 0", "0");
		range(); APPLY(F0);
		table("  flows of ONU-ID 0", "0 100 ffd ffe");
		light = false; apply_none(); reset(); up1();
		table("back to 1, daemon first", "1 101 ffd ffe");
		light = false; reset(); reset(); light = true; reset(); up0();
		table("to 0, reset more than once", "0 100 ffd ffe");
		reset();
		table("Deactivate / isolate with light", "");
		up1();
		table("  1 again", "1 101 ffd ffe");

		init(mode); lossy = l; up1();
		pll = false; apply_none(); pll = true; light = false; reset(); up0();
		table("MMIO not ready at the empty apply", "0 100 ffd ffe");
		pll = false; APPLY(F1); pll = true; APPLY(F0);
		table("MMIO not ready at an apply in between", "0 100 ffd ffe");
		pll = false; apply_none(); pll = true; APPLY(MC(0xffe), UC(0x222));
		table("MMIO not ready, then another flow table", "0 222 ffe");
		pll = false; apply_none(); reset(); pll = true; up1();
		table("MMIO not ready at the reset", "1 101 ffd ffe");

		init(mode); lossy = l; up1(); light = false; reset(); light = true;
		APPLY(F1); assign(0); range(); APPLY(F0);
		table("old flows pushed once more after the reset", "0 100 ffd ffe");
		apply_none();
		table("daemon stops: OMCC stays", "0");
	}
	printf("-- %s, flow changes on a live link\n", n);
	init(mode); up1(); APPLY(F1, UC(0x102), UC(0x101));
	guard[0] = 1; guard[1] = 0x101; guard[2] = 0xffe; n_guard = 3; gaps = 0;
	APPLY(UC(0x101), MC(0xffe), UC(0x103));
	table("a GEM port used by another flow stays", "1 101 103 ffe");
	ck("  register writes that saw a kept GEM port off", gaps, 0);
}

int main(void)
{
	static struct zte_pon_flow many[ZTE_PON_MAX_FLOWS];
	unsigned int i;

	both_modes(ZTE_PON_MODE_GPON, "GPON");
	delayed = false;
	both_modes(ZTE_PON_MODE_GPON, "GPON without delayed table reads");
	delayed = true;
	both_modes(ZTE_PON_MODE_XGSPON, "XGS-PON");
	ck("XGS-PON broadcast ports 3fe, 3ff keep their mark", (xcam[0x3fe] & 1) + (xcam[0x3ff] & 1), 2);
	reset();
	ck("  after a reset too", (xcam[0x3fe] & 1) + (xcam[0x3ff] & 1), 2);

	printf("-- GPON only\n");
	init(ZTE_PON_MODE_GPON); up1();
	ploam_g(0x0e, (const u8[10]){ 1, 0x20, 0x00 });
	table("Configure_Port-ID 200", "101 200 ffd ffe");
	APPLY(F1, UC(1));
	APPLY(F1);
	table("  a flow on the GEM port numbered like the ONU-ID goes", "101 200 ffd ffe");
	APPLY(F1, UC(0x3ff), UC(0x3fe));
	APPLY(F1);
	table("  3fe and 3ff are plain GEM ports", "101 200 ffd ffe");
	light = false; reset(); up0();
	table("  ONU-ID 0: OMCC port back to the ONU-ID", "0 100 ffd ffe");
	ploam_g(0x08, (const u8[10]){ 3, 0x30, 0x00 });
	ck("Encrypted_Port-ID 300: invalid port untouched in HW", entry(0x300), 0);
	light = false; reset(); light = true; assign(1);
	ck("  gone with the next ONU-ID", entry(0x300), 0);
	range(); ploam_g(0x08, (const u8[10]){ 3, 0x30, 0x00 }); APPLY(F1); APPLY(F1, UC(0x300));
	ck("  encrypted port ID before its flow: AES on", entry(0x300), 3);

	init(ZTE_PON_MODE_GPON); up1(); APPLY(MC(0xffe));
	table("removed flows do not come back", "1 ffe");
	APPLY(F1); reset(); up0();
	table("  nor the old ONU-ID", "0 100 ffd ffe");
	for (i = 0, n_mmio = 0; i < 4096; i++)
		n_mmio += test_bit(i, pon->gpon_gem_hw);
	ck("  no cleared port left in the tracked ports", n_mmio, 4);

	printf("-- GPON, delayed table reads\n");
	init(ZTE_PON_MODE_GPON); light = true; assign(0); range(); APPLY(F0, MC(0xfff));
	dump("debugfs", "0:1 0x100:1 0xffd:1 0xffe:1 0xfff:1 ");
	dump("  read again", "0:1 0x100:1 0xffd:1 0xffe:1 0xfff:1 ");
	init(ZTE_PON_MODE_GPON); up1();
	APPLY(F1, { .alloc_id = 0x101, .gem_id = 0x200, .uni_vid = 0xffff, .ani_vid = 0xffff,
		    .aes_enable = 1 });
	ck("new encrypted GEM port: valid and AES", entry(0x200), 3);
	(void)readl(pon->pon_base + 0x8c000 + 4 * 0x200);
	APPLY(F1, UC(0x201));
	ck("new clear GEM port after an encrypted one: no AES", entry(0x201), 1);
	APPLY(F1, UC(0x201), MC(0x202));
	ck("  multicast one too", entry(0x202), 1);
	(void)readl(pon->pon_base + 0x8c000 + 4 * 0x300);
	ploam_g(0x08, (const u8[10]){ 3, 0x20, 0x10 });
	ck("Encrypted_Port-ID keeps a valid port valid", entry(0x201), 3);
	ploam_g(0x08, (const u8[10]){ 3, 0x30, 0x00 });
	ck("  and does not touch an invalid port in HW", entry(0x300), 0);
	ck("  but remembers AES for when it is added", !!test_bit(0x300, pon->gpon_aes_ports), 1);
	(void)readl(pon->pon_base + 0x8c000 + 4 * 0x300);
	ploam_g(0x08, (const u8[10]){ 2, 0x20, 0x10 });
	ck("  AES off again: port stays valid", entry(0x201), 1);
	ploam_g(0x08, (const u8[10]){ 3, 0x00, 0x10 });
	APPLY(F1); APPLY(F1);
	ck("encrypted OMCC keeps its AES bit at a flow apply", entry(1), 3);
	reset(); assign(1);
	ck("  not in the next activation", entry(1), 1);

	printf("-- mode change without light\n");
	init(ZTE_PON_MODE_GPON); up1(); light = false; reset();
	pon->pon_mode = ZTE_PON_MODE_XGPON; xg_mode = 1; reset(); up1(); reset();
	pon->pon_mode = ZTE_PON_MODE_GPON; xg_mode = 0; up0();
	table("GPON 1 -> XG-PON -> GPON 0", "0 100 ffd ffe");

	for (i = 0; i < ZTE_PON_MAX_FLOWS; i++)
		many[i] = (struct zte_pon_flow)UC(0x400 + i);
	for (i = 0; i < 2; i++) {
		unsigned long a;

		init(i ? ZTE_PON_MODE_XGSPON : ZTE_PON_MODE_GPON); up1();
		zx279133_pon_apply_flows_locked(pon, many, ZTE_PON_MAX_FLOWS);
		light = false; reset(); light = true; n_mmio = 0; assign(0); a = n_mmio;
		n_mmio = 0; assign(0);
		printf("     %s: %lu register accesses more at Assign_ONU-ID after %u flows\n",
		       i ? "XGS-PON" : "GPON", a - n_mmio, ZTE_PON_MAX_FLOWS);
		table("  all gone", "0");
	}
	printf("%s\n", bad ? "FAILED" : "PASSED");
	return !!bad;
}
"""
POST = (POST.replace("@ASSIGN_G@", assign_g).replace("@ENCRYPT_G@", encrypt_g + "\n\t\tbreak;")
        .replace("@DUMP_G@", dump_g or 'strcpy(dumped, "no dump");')
        .replace("@OMCC_G@", omcc_g + "\n\t\tbreak;").replace("@ASSIGN_X@", assign_x))
code = code.replace("unsigned long *map", "unsigned long long *map")

with tempfile.TemporaryDirectory() as tmp:
    c, exe = os.path.join(tmp, "t.c"), os.path.join(tmp, "t")
    with open(c, "w", encoding="utf-8") as f:
        f.write(PRE + enums + structs + MID + code + POST)
    subprocess.run([os.environ.get("CC", "cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-parameter", "-Wno-unused-function", "-Wno-unused-variable",
                    "-Wno-sign-compare", "-fsanitize=address,undefined",
                    "-fno-sanitize-recover=all", "-o", exe, c], check=True)
    sys.exit(subprocess.run([exe]).returncode)
