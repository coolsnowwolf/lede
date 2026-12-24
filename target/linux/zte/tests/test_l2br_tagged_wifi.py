#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host test: a frame that lost its VLAN tag in the L2 bridge is not punted.

    python3 target/linux/zte/tests/test_l2br_tagged_wifi.py <patched kernel tree>

A bridge of a VLAN subinterface and a Wi-Fi port (lan1.20 + phy0-ap0) with lan1
itself in another bridge: the egress code strips the tag for a Wi-Fi station.
If it then hands the frame to the CPU, the frame comes in untagged on lan1 and
ends up in the wrong bridge.

Builds the bridge program with the driver's own code ($CC, default cc) for a
number of bridge setups and follows its branches and register moves from the
VLAN check to the first PC outside of the bridge program. Table lookups are
not modelled: the ports of the source and destination rows are inputs.
"""
import os
import re
import subprocess
import sys
import tempfile

D = os.path.join(sys.argv[1], "drivers/net/ethernet/zte")


def read(name):
    with open(os.path.join(D, name), encoding="utf-8") as f:
        return f.read()


np, api, hdr = read("zx279133-np.c"), read("zx279133-offload-api.c"), read("zx279133.h")


def pick(pattern, text, what, required=True):
    m = re.search(pattern, text, re.M | re.S)
    if not m and required:
        sys.exit("%s not found" % what)
    return m.group(0) if m else ""


def func(name, text=np, required=True):
    return pick(r"^static (?:u64|void|bool) %s\([^;{}]*\)\n\{.*?^\}\n" % name,
                text, name + "()", required)


def table(name):
    return pick(r"^static const u64 %s\[.*?^\};\n" % name, np, name)


defines = "".join(m.group(0) for t in (hdr, np) for m in
                  re.finditer(r"^#define (?:ZX279133|ZFP)_\w+(?:\([^)]*\))?[ \t](?:[^\n]*\\\n)*[^\n]*\n",
                              t, re.M))
plan = pick(r"^struct zx279133_l2br_ut_plan \{.*?^\};\n", np, "ut_plan", False)
gate = func("zx279133_l2br_d21_tagged_gate", api, False)
code = "".join((
    pick(r"^struct zx279133_l2br_slot \{.*?^\};\n", hdr, "zx279133_l2br_slot"),
    "@ETH@", plan,
    table("zx279133_l2br_d13_tmpl"), table("zx279133_l2br_d13_ext_tmpl"),
    func("zx279133_ppu_jmp_raw"), func("zx279133_ppu_cbr_raw"), func("zx279133_ppu_movi_u16"),
    func("zx279133_ppu_l2br_build_d13u"), func("zx279133_ppu_l2br_build_prog"), gate,
))

PRE = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
#define BIT(n) (1U << (n))
#define BIT_ULL(n) (1ULL << (n))
#define READ_ONCE(x) (x)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define WARN_ON_ONCE(x) (x)
static bool d21_tagged = true;
#define zx279133_wifi_d21_tagged_enabled() d21_tagged
#define zx279133_pon_hw_port(eth) 6
"""
ETH = r"""
struct zx279133_eth {
	struct zx279133_l2br_slot l2br_slots[ZX279133_MAX_L2_PON_BRIDGES];
	bool has_pon_port, companion_fttr, fttr_hp_loaded, fttr_l2hp_hook, zx201_tagging;
	bool is_zx279132, wifi_woe_hw_active, l2br_ut_ovf_busy;
	u8 active_global_wan_port, primary_hw_port, l2br_pon_active_count;
};
"""
POST = r"""
#define PUNT	1591U	/* to the CPU, on the ingress port */
#define WIFI	4842U	/* Wi-Fi egress */
#define D13	ZX279133_PPU_L2BR_D13_PC
#define EXT	ZX279133_PPU_L2BR_D13_EXT_PC
#define D21	ZX279133_PPU_L2BR_D21_PC
#define STRIP	(ZX279133_D13_EG_UNTAG_PC + 11U) /* L2 offset += 4 */
#define TG_HIT(k) (ZX279133_D13_EXT_TG_HIT0_PC + 6U * (k))

static struct zx279133_eth e;
static u64 iram[12288];
static u32 r[64];
static u32 len = 128;
static bool stripped;
static int bad;

static void build(void)
{
	static u64 prog[ZX279133_PPU_L2BR_D13_WORDS + ZX279133_PPU_L2BR_D13_EXT_WORDS];
	u64 d21[ZX279133_PPU_L2BR_D21_WORDS], d13u[ZX279133_PPU_L2BR_D13U_WORDS];
#ifdef HAVE_PLAN
	struct zx279133_l2br_ut_plan ut;

	zx279133_ppu_l2br_build_prog(&e, prog, d21, d13u, &ut);
#else
	zx279133_ppu_l2br_build_prog(&e, prog, d21, d13u);
#endif
	memcpy(&iram[D13], prog, sizeof(prog));
	memcpy(&iram[D21], d21, sizeof(d21));
}

static u32 bits(u32 v, u32 lsb, u32 width)
{ return (u32)((u64)(v >> lsb) & ((1ULL << width) - 1)); }

/* Run to the first PC outside of the program, or to stop. */
static u32 run(u32 pc, u32 stop)
{
	int n = 0;

	stripped = false;
	while (n++ < 200) {
		u64 w = iram[pc];
		u32 op = w >> 48, wd = (w & 31) + 1;

		if (pc == stop || !((pc >= D13 && pc < EXT + ZX279133_PPU_L2BR_D13_EXT_WORDS) ||
				    (pc >= D21 && pc < D21 + ZX279133_PPU_L2BR_D21_WORDS)))
			return pc;
		if (pc == STRIP)
			stripped = true;
		if ((op & 0xfff8) == 0x0108 && (w & 0x7fff) == 0x520) {
			pc = (w >> 15) & 0xffff;
			continue;
		}
		if ((op & 0xfff0) == 0x0290 || (op & 0xfff0) == 0x0690) {
			u32 a = bits(r[(w >> 35) & 63], (w >> 30) & 31, wd);
			u32 imm = ((w >> 19) & 0x7ff) << 5 | ((w >> 5) & 31);
			u32 b = op >> 8 == 6 ? bits(r[imm >> 10], (imm >> 5) & 31, wd) : imm;

			if (((w >> 10) & 7) > 1)
				return 0;	/* only == and != are known here */
			if ((a == b) == !((w >> 10) & 1)) {
				pc = ((w >> 41) & 0x7f) << 6 | ((w >> 13) & 0x3f);
				continue;
			}
		} else if ((op >> 8 == 1 || op >> 8 == 5) && (w & 0x7e0) == 0x520) {
			u32 d = (w >> 46) & 31, at = (w >> 41) & 31, m = bits(~0U, 0, wd);
			u32 v = op >> 8 == 1 ? (w >> 25) & 0xffff :
				bits(r[(w >> 35) & 63], (w >> 30) & 31, wd);

			if (op >> 8 == 5 && (w & 0x8000))
				r[d] = 0;
			r[d] = (r[d] & ~(m << at)) | (v & m) << at;
		} else if (w == 0x0700c00008180521ULL) {	/* TPID */
			r[3] = (r[3] & ~0xffffU) | 0x8100;
		}
		pc++;
	}
	return 0;
}

/* Destination row known: the frame of bridge k leaves for port "to". */
static u32 egress(unsigned int k, u32 from, u32 to, bool tagged)
{
	static const u8 da[ZX279133_MAX_L2_PON_BRIDGES] = { 69U, 76U, 83U, 62U };

	memset(r, 0, sizeof(r));
	r[14] = from; r[36] = to << 22; r[2] = tagged ? BIT(4) : 0; r[18] = 18U << 8;
	r[20] = len;
	return run(D13 + da[k], 0);
}
/* First bridge whose VLAN check takes a tagged frame. */
static int ingress(u32 from, u32 vid)
{
	unsigned int k; u32 pc;

	for (k = 0; k < ZX279133_MAX_L2_PON_BRIDGES; k++) {
		memset(r, 0, sizeof(r));
		r[14] = from; r[19] = vid << 16;
		pc = run(EXT + 29U + 7U * k, TG_HIT(k));
		if (pc == TG_HIT(k))
			return k;
	}
	return -1;
}

static void ck(const char *what, long got, long want)
{
	printf("%s %-66s %ld", got == want ? "ok  " : "FAIL", what, got);
	if (got != want) {
		printf(", want %ld", want);
		bad++;
	}
	printf("\n");
}

static struct zx279133_l2br_slot *slot(unsigned int k, u32 untag, u32 tag, u16 vid, bool wifi)
{
	struct zx279133_l2br_slot *s = &e.l2br_slots[k];

	memset(s, 0, sizeof(*s));
	s->active = true; s->br_ifindex = 10 + k;
	s->lan_untag_mask = untag; s->lan_tag_mask = tag; s->lan_port_mask = untag | tag;
	s->lan_vid = s->lan_tci = vid;
	s->has_wifi = wifi; s->wifi_port_count = wifi;
	return s;
}
static void init(void)
{
	memset(&e, 0, sizeof(e)); memset(iram, 0, sizeof(iram));
	e.wifi_woe_hw_active = true; e.primary_hw_port = 5; d21_tagged = true;
}
/* Every Wi-Fi port of a bridge: none may reach the CPU after the strip. */
static long punts(unsigned int k, u32 from)
{
	long n = 0; u32 vp;

	for (vp = 16; vp < 48; vp++)
		n += egress(k, from, vp, true) != WIFI || !stripped || r[15] != vp;
	return n;
}

int main(void)
{
	unsigned int k, x201;

	for (x201 = 0; x201 < 2; x201++) {
		printf("-- br-lan (lan1..4) + br-proxy (lan1.20, AP)%s\n",
		       x201 ? ", with a ZX279201" : "");
		init(); e.zx201_tagging = x201;
		slot(0, 0x1e, 0, 0, false); slot(1, 0, BIT(4), 20, true); build();
		ck("VLAN 20 on lan1 goes to br-proxy", ingress(4, 20), 1);
		ck("  VLAN 30 to no bridge", ingress(4, 30), -1);
		ck("  VLAN 20 on lan2 neither", ingress(3, 20), -1);
		ck("VLAN 20 -> station: leaves through", egress(1, 4, 17, true), WIFI);
		ck("  without its tag", stripped, 1);
		ck("  for the station's port", r[15], 17);
		ck("  L3 offset of an untagged frame", bits(r[18], 8, 8), 14);
		ck("  Wi-Fi ports it does not work for", punts(1, 4), 0);
		egress(1, 17, 4, false);
		ck("station -> VLAN 20: TCI of the new tag", bits(r[3], 0, 16), 20);
		ck("  port", r[15], 4);
		ck("  no strip", stripped, 0);
		ck("back to lan1: to the CPU", egress(1, 4, 4, true), PUNT);
		ck("  with its tag", stripped, 0);
		len = 63;
		ck("too short once the tag is gone: to the CPU", egress(1, 4, 17, true), PUNT);
		ck("  with its tag", stripped, 0);
		len = 128;
		ck("br-lan: lan1 -> lan2 stays wired", egress(0, 4, 3, false) != PUNT, 1);
	}

	printf("-- every slot, VLAN trunk with an untagged LAN port\n");
	for (k = 0; k < ZX279133_MAX_L2_PON_BRIDGES; k++) {
		init(); slot(k, BIT(3), BIT(4) | BIT(2), 100 + k, true); build();
		ck("VLAN goes to its slot", ingress(2, 100 + k), k);
		ck("  Wi-Fi ports it does not work for", punts(k, 2), 0);
		egress(k, 2, 3, true);
		ck("  to the untagged LAN port: strip", stripped, 1);
		ck("  port", r[15], 3);
	}

	printf("-- tagged PON + AP\n");
	init(); e.has_pon_port = true; e.active_global_wan_port = 6; e.l2br_pon_active_count = 1;
	k = 0;
	slot(k, BIT(1), 0, 0, true)->has_pon = true;
	e.l2br_slots[k].wire_vid = e.l2br_slots[k].pon_tci = 41; build();
	ck("Wi-Fi ports it does not work for", punts(k, 0), 0);

#ifdef HAVE_GATE
	printf("-- npu.wifi_d21_tagged=N\n");
	init(); d21_tagged = false;
	zx279133_l2br_d21_tagged_gate(slot(0, BIT(3), BIT(4), 20, true), false);
	ck("no Wi-Fi in a bridge with a tagged port", e.l2br_slots[0].has_wifi, 0);
	ck("  nor its ports", e.l2br_slots[0].wifi_port_count, 0);
	zx279133_l2br_d21_tagged_gate(slot(1, BIT(2), 0, 0, true), false);
	ck("an untagged bridge keeps it", e.l2br_slots[1].has_wifi, 1);
	zx279133_l2br_d21_tagged_gate(slot(2, BIT(1), 0, 0, true), true);
	ck("tagged PON: no Wi-Fi", e.l2br_slots[2].has_wifi, 0);
	build();
	ck("untagged LAN -> station still in hardware", egress(1, 2, 17, false), WIFI);
#endif
	printf("%s\n", bad ? "FAILED" : "PASSED");
	return !!bad;
}
"""
flags = ["-DHAVE_PLAN"] * bool(plan) + ["-DHAVE_GATE"] * bool(gate)

with tempfile.TemporaryDirectory() as tmp:
    c, exe = os.path.join(tmp, "t.c"), os.path.join(tmp, "t")
    with open(c, "w", encoding="utf-8") as f:
        f.write(PRE + defines + code.replace("@ETH@", ETH) + POST)
    subprocess.run([os.environ.get("CC", "cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-parameter", "-Wno-unused-function", "-Wno-unused-variable",
                    "-Wno-sign-compare", "-fsanitize=address,undefined",
                    "-fno-sanitize-recover=all", *flags, "-o", exe, c], check=True)
    sys.exit(subprocess.run([exe]).returncode)
