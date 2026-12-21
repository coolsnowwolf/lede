#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Regression test for the SR7420 A/B fallback and slot-switch commands on
# file-backed fake flash (see fakemtd.c):
#
#   - a slot written by zte-fwslot carries the trial marker;
#   - boot-guard demotes the trial slot before the next reset, boot-ok promotes
#     it again and clears the marker;
#   - switch-a / switch-b point the bootloader at a verified slot by rewriting
#     only that slot's version header;
#   - damaged fallback slots are never used and never get selected.
#
#   run-sr7420-fallback.sh <zte-fwslot> <fakemtd.so> <vendor.bin> <workdir>
set -u
TOOL=$1 SHIM=$2 VENDOR=$3 WORK=$4
R=$WORK/fake-sr7420-fallback
A=0x800000 B=0x5800000 HDR=0x43E0000 SLOT=0x5000000
MTD_A=mtd5 MTD_B=mtd6
TRIAL_OFF=$((0x120))
pass=0 fail=0

ok()  { pass=$((pass + 1)); printf '  ok    %s\n' "$1"; }
bad() { fail=$((fail + 1)); printf '  FAIL  %s\n' "$1"; }
t()   { if eval "$2"; then ok "$1"; else bad "$1"; fi; }
fw()  { LD_PRELOAD=$SHIM FAKE_ROOT=$R "$TOOL" "$@"; }

# T_BOOT_PARA fallback slot detection: report slot 1 (B) unless the test sets
# /sys/firmware/zx279133/slot_offset explicitly.
versioninfo() {
	python3 - "$R/proc/device-tree/chosen/versioninfo" $((B + HDR)) $((B)) <<'EOF'
import struct, sys
path, hofs, slot = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
buf = bytearray(1400)
struct.pack_into("<IIII", buf, 0, 0xcccccccc, 0x55555555, 0xaaaaaaaa, 0x11111111)
struct.pack_into("<I", buf, 0x38, 2)
struct.pack_into("<I", buf, 0x3c, 1)
struct.pack_into("<I", buf, 0x134, 1)
rec = 0x13c + 0x21c
hdr = rec + 0x1c
struct.pack_into("<I", buf, rec + 0x08, hofs)
struct.pack_into("<I", buf, rec + 0x10, slot)
struct.pack_into("<I", buf, rec + 0x14, slot + 0x180000)
struct.pack_into("<I", buf, rec + 0x18, slot + 0x180000)
struct.pack_into("<IIII", buf, hdr + 0xf4, 0x33333333, 0x66666666, 0x99999999, 0xcccccccc)
open(path, "wb").write(buf)
EOF
}

fresh() {
	rm -rf "$R"
	mkdir -p "$R/dev" "$R/sys/class/mtd/$MTD_A" "$R/sys/class/mtd/$MTD_B" \
		"$R/sys/firmware/zx279133" "$R/proc/device-tree/chosen" "$R/tmp/sysinfo"
	truncate -s $((SLOT)) "$R/dev/$MTD_A"
	truncate -s $((SLOT)) "$R/dev/$MTD_B"
	echo $((A)) > "$R/sys/class/mtd/$MTD_A/offset"
	echo $((B)) > "$R/sys/class/mtd/$MTD_B/offset"
	unset FAKE_BAD FAKE_WRITE_FAIL FAKE_ERASE_FAIL
	rm -f "$R/badlist" "$R/sys/firmware/zx279133/slot_offset"
	versioninfo
}

# Pretend a given slot is the running one (the kernel's slot_offset attr).
run_slot() { printf '%s' "$1" > "$R/sys/firmware/zx279133/slot_offset"; }

hjson() {
	python3 - "$R/dev/$1" "$2" <<'EOF'
import json, struct, sys, zlib
data = open(sys.argv[1], "rb").read()
o = int(sys.argv[2], 0)
h = data[o:o + 0x200]
u = lambda x: struct.unpack_from("<I", h, x)[0]
print(json.dumps({
    "serial": u(0x1f4),
    "slot": hex(u(0x1f0)),
    "trial": u(0x120) == 0x4c495254,
    "crc1": u(0xa4) == zlib.crc32(h[:0xa4]) & 0xffffffff,
    "crc2": u(0x1fc) == zlib.crc32(h[:0x1fc]) & 0xffffffff,
}))
EOF
}
jget() { hjson "$1" "$2" | python3 -c 'import json,sys; print(json.load(sys.stdin)[sys.argv[1]])' "$3"; }
serial_of() { jget "$1" "$2" serial; }
trial_of() { jget "$1" "$2" trial; }
next_of() { fw info -j 2>/dev/null | python3 -c 'import json,sys; print(json.load(sys.stdin)["next"])'; }

# Body hash of a slot without its 512-byte version header block, so a header
# rewrite must not be mistaken for a body change.
bodyhash() {
	python3 - "$R/dev/$1" $2 <<'EOF'
import hashlib, sys
data = open(sys.argv[1], "rb").read()
o = int(sys.argv[2], 0)
print(hashlib.sha256(data[:o] + data[o + 0x20000:]).hexdigest()[:16])
EOF
}

# Damage a slot header in place (for the "no usable fallback" cases).
corrupt_a_header() {
	python3 - "$R/dev/$MTD_A" $((HDR)) <<'EOF'
import sys
p, o = sys.argv[1], int(sys.argv[2], 0)
d = bytearray(open(p, "rb").read())
d[o + 0xf4] ^= 0xff
open(p, "wb").write(d)
EOF
}
erase_a_header() {
	python3 - "$R/dev/$MTD_A" $((HDR)) <<'EOF'
import sys
p, o = sys.argv[1], int(sys.argv[2], 0)
d = bytearray(open(p, "rb").read())
d[o:o + 0x200] = b"\xff" * 0x200
open(p, "wb").write(d)
EOF
}

# A is the vendor slot in these tests, so it is installed without a trial
# marker (the vendor flasher does not know the field).
install_vendor_a() { fw -f -s 0 -T flash-current "$VENDOR" >/dev/null 2>&1; }
install_our_b()     { fw flash-current "$VENDOR" >/dev/null 2>&1; }

echo "== a written slot is armed for a trial boot"
fresh
t "vendor install of A works" install_vendor_a
t "our install of B works" install_our_b
t "B header is valid after flash" '[ "$(jget $MTD_B $((HDR)) crc2)" = True ]'
t "B is marked as a trial boot" '[ "$(trial_of $MTD_B $((HDR)))" = True ]'
t "A is not marked (vendor path)" '[ "$(trial_of $MTD_A $((HDR)))" = False ]'
t "B has the higher serial" '[ "$(serial_of $MTD_B $((HDR)))" -gt "$(serial_of $MTD_A $((HDR)))" ]'
t "next boot is B" '[ "$(next_of)" = 1 ]'

echo "== boot-guard demotes the trial slot, boot-ok promotes it again"
serial_b=$(serial_of $MTD_B $((HDR)))
serial_a=$(serial_of $MTD_A $((HDR)))
run_slot $B
fw boot-guard >/dev/null 2>&1; rc=$?
t "trial boot succeeds" '[ $rc -eq 0 ]'
t "guard demoted B to A's serial" '[ "$(serial_of $MTD_B $((HDR)))" -eq "$serial_a" ]'
t "guard kept the trial marker" '[ "$(trial_of $MTD_B $((HDR)))" = True ]'
t "B header CRCs stay valid" '[ "$(jget $MTD_B $((HDR)) crc2)" = True ]'
t "next boot is now A (fallback armed)" '[ "$(next_of)" = 0 ]'
fw boot-ok >/dev/null 2>&1; rc=$?
t "boot-ok succeeds" '[ $rc -eq 0 ]'
t "boot-ok promoted B again" '[ "$(serial_of $MTD_B $((HDR)))" -gt "$(serial_of $MTD_A $((HDR)))" ]'
t "boot-ok cleared the trial marker" '[ "$(trial_of $MTD_B $((HDR)))" = False ]'
t "next boot is B again" '[ "$(next_of)" = 1 ]'
fw boot-ok >/dev/null 2>&1; rc=$?
t "second boot-ok is a no-op" '[ "$(serial_of $MTD_B $((HDR)))" -eq "$serial_b" ]'

echo "== a trial boot that never confirms falls back to A"
fw trial on >/dev/null 2>&1
t "trial marker can be armed by hand" '[ "$(trial_of $MTD_B $((HDR)))" = True ]'
run_slot $B
fw boot-guard >/dev/null 2>&1
t "guard armed the fallback" '[ "$(next_of)" = 0 ]'
run_slot $A
fw boot-ok >/dev/null 2>&1
t "boot-ok on A does not touch the vendor header" '[ "$(trial_of $MTD_A $((HDR)))" = False ]'
t "next boot is still A after the failed trial" '[ "$(next_of)" = 0 ]'
t "A is still writable/bootable" '[ "$(serial_of $MTD_A $((HDR)))" -gt 0 ]'

echo "== switch-a selects A without touching its payload"
fresh
install_vendor_a
install_our_b
run_slot $B
hash_a=$(bodyhash $MTD_A $((HDR)))
serial_a=$(serial_of $MTD_A $((HDR)))
fw switch-a >/dev/null 2>&1; rc=$?
t "switch-a succeeds" '[ $rc -eq 0 ]'
t "switch-a bumped A above B" '[ "$(serial_of $MTD_A $((HDR)))" -gt "$(serial_of $MTD_B $((HDR)))" ]'
t "switch-a left the A payload untouched" '[ "$(bodyhash $MTD_A $((HDR)))" = "$hash_a" ]'
t "switch-a rewrote only the A header" '[ "$(serial_of $MTD_A $((HDR)))" -eq "$((serial_a + 2))" ]'
t "switch-a header CRCs are valid" '[ "$(jget $MTD_A $((HDR)) crc2)" = True ]'
t "next boot is A" '[ "$(next_of)" = 0 ]'
t "switch-a marks A as a trial boot" '[ "$(trial_of $MTD_A $((HDR)))" = True ]'
run_slot $A
t "boot-ok confirms A" 'fw boot-ok >/dev/null 2>&1'
t "A no longer trial after confirmation" '[ "$(trial_of $MTD_A $((HDR)))" = False ]'

echo "== switch refuses the running slot and damaged targets"
fresh
install_vendor_a
install_our_b
run_slot $B
t "switch-b refuses the running slot" '! fw switch-b >/dev/null 2>&1'
corrupt_a_header
t "switch-a with a corrupted A header is refused" '! fw switch-a >/dev/null 2>&1'
t "B is still the next boot after the refusal" '[ "$(next_of)" = 1 ]'

echo "== no fallback is armed when the other slot cannot boot"
fresh
install_vendor_a
install_our_b
run_slot $B
fw trial on >/dev/null 2>&1
serial_b=$(serial_of $MTD_B $((HDR)))
erase_a_header
fw boot-guard >/dev/null 2>&1
t "guard leaves B selected when A is invalid" '[ "$(serial_of $MTD_B $((HDR)))" -eq "$serial_b" ]'
t "guard kept the trial marker" '[ "$(trial_of $MTD_B $((HDR)))" = True ]'
t "next boot is still B" '[ "$(next_of)" = 1 ]'
t "boot-ok refuses without a bootable fallback" '! fw boot-ok >/dev/null 2>&1'
t "boot-ok left the B header untouched" '[ "$(serial_of $MTD_B $((HDR)))" -eq "$serial_b" ]'

echo "== -T/--no-trial writes a slot without the trial marker"
fresh
install_vendor_a
t "no-trial install works" 'fw -T flash-current "$VENDOR" >/dev/null 2>&1'
t "no trial marker with -T" '[ "$(trial_of $MTD_B $((HDR)))" = False ]'

echo "== trial on/off keeps the serial intact"
fresh
install_vendor_a
install_our_b
run_slot $B
serial_b=$(serial_of $MTD_B $((HDR)))
fw trial on >/dev/null 2>&1
t "trial on sets the marker" '[ "$(trial_of $MTD_B $((HDR)))" = True ]'
fw trial off >/dev/null 2>&1
t "trial off clears the marker" '[ "$(trial_of $MTD_B $((HDR)))" = False ]'
t "trial on/off does not change the serial" '[ "$(serial_of $MTD_B $((HDR)))" -eq "$serial_b" ]'

echo "passed $pass, failed $fail"
[ "$fail" -eq 0 ]
