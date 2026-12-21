#!/bin/bash
# End-to-end test of the SR7420 fixed-header slot writer on file-backed fake
# flash (see fakemtd.c).  Requires a vendor-format firmware package.
#   run-sr7420.sh <zte-fwslot> <fakemtd.so> <vendor.bin> <workdir>
set -u
TOOL=$1 SHIM=$2 VENDOR=$3 WORK=$4
R=$WORK/fake-sr7420
A=0x800000 B=0x5800000 HDR=0x43E0000 SLOT=0x5000000
MTD_A=mtd5 MTD_B=mtd6 DEV_A=5 DEV_B=6
INNER=333333336666666699999999cccccccc
pass=0 fail=0

ok()  { pass=$((pass + 1)); printf '  ok    %s\n' "$1"; }
bad() { fail=$((fail + 1)); printf '  FAIL  %s\n' "$1"; }
t()   { if eval "$2"; then ok "$1"; else bad "$1"; fi; }
fw()  { LD_PRELOAD=$SHIM FAKE_ROOT=$R "$TOOL" "$@"; }

# Synthesize the T_BOOT_PARA that vendor U-Boot passes as /chosen/versioninfo.
# This is the fallback used when the bootinfo driver does not claim the board;
# it points at slot 1 (B), the slot our firmware lives in.
versioninfo() {
	python3 - "$R/proc/device-tree/chosen/versioninfo" $((B + HDR)) $((B)) <<'EOF'
import struct, sys
path, hofs, slot = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
buf = bytearray(1400)
struct.pack_into("<IIII", buf, 0, 0xcccccccc, 0x55555555, 0xaaaaaaaa, 0x11111111)
struct.pack_into("<I", buf, 0x38, 2)     # two slots
struct.pack_into("<I", buf, 0x3c, 1)     # boot slot 1
struct.pack_into("<I", buf, 0x134, 1)    # rootfs slot
rec = 0x13c + 0x21c                      # record of slot 1
hdr = rec + 0x1c
struct.pack_into("<I", buf, rec + 0x08, hofs)
struct.pack_into("<I", buf, rec + 0x10, slot)
struct.pack_into("<I", buf, rec + 0x14, slot + 0x180000)
struct.pack_into("<I", buf, rec + 0x18, slot + 0x180000)
struct.pack_into("<IIII", buf, hdr + 0xf4, 0x33333333, 0x66666666, 0x99999999, 0xcccccccc)
open(path, "wb").write(buf)
EOF
}

# Fresh two-slot flash.  Slot files are sparse until the tool erases them.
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

# Header fields of the slot stored in MTD file $1 (partition-relative header $2).
hjson() {
	python3 - "$R/dev/$1" "$2" <<'EOF'
import json, struct, sys, zlib
data = open(sys.argv[1], "rb").read()
o = int(sys.argv[2], 0)
h = data[o:o + 0x200]
u = lambda x: struct.unpack_from("<I", h, x)[0]
print(json.dumps({
    "inner": h[0xf4:0x104].hex(),
    "serial": u(0x1f4),
    "slot": hex(u(0x1f0)),
    "fwsize": hex(u(0x30)),
    "version": h[0x10:0x30].split(b"\0")[0].decode(errors="replace"),
    "crc1": u(0xa4) == zlib.crc32(h[:0xa4]) & 0xffffffff,
    "crc2": u(0x1fc) == zlib.crc32(h[:0x1fc]) & 0xffffffff,
    "tail_ff": data[o + 0x200:o + 0x20000] == b"\xff" * 0x1fe00,
}))
EOF
}
jget() { hjson "$1" "$2" | python3 -c 'import json,sys; print(json.load(sys.stdin)[sys.argv[1]])' "$3"; }

# Slot 0 needs --force the first time: without a valid slot 1 there is no
# fallback, which the normal path refuses by design.
install_a() { fw -f -s 0 flash-current "$VENDOR" 2>/dev/null; }
install_b() { fw flash-current "$VENDOR" 2>/dev/null; }

fresh
echo "== board detection and package validation"
t "check accepts the vendor package"        'fw check "$VENDOR" 2>/dev/null'
t "board detected from the MTD offsets"     'fw info 2>/dev/null | grep -q "board: sr7420"'
t "info reports two invalid slots"          '[ "$(fw info -j 2>/dev/null | python3 -c "import json,sys; print([s[\"valid\"] for s in json.load(sys.stdin)[\"slots\"]])")" = "[False, False]" ]'
t "versioninfo fallback finds slot 1"       '[ "$(fw slot 2>/dev/null)" = "1 0x5800000" ]'
t "nothing was written yet"                 '[ "$(jget "$MTD_B" $((HDR)) inner)" != "$INNER" ]'

echo "== initial provisioning of slot 0 (force) and then slot 1"
install_a
t "slot 0 header landed at 0x800000+0x43e0000" '[ "$(jget "$MTD_A" $((HDR)) serial)" = 1 ]'
t "slot 0 H_SLOT_START is 0x800000"         '[ "$(jget "$MTD_A" $((HDR)) slot)" = "0x800000" ]'
t "slot 0 header CRCs are valid"            '[ "$(jget "$MTD_A" $((HDR)) crc1)" = True ] && [ "$(jget "$MTD_A" $((HDR)) crc2)" = True ]'
t "slot 0 header block tail is 0xff"        '[ "$(jget "$MTD_A" $((HDR)) tail_ff)" = True ]'
install_b
t "slot 1 written at serial 2"              '[ "$(jget "$MTD_B" $((HDR)) serial)" = 2 ]'
t "slot 1 H_SLOT_START is 0x5800000"        '[ "$(jget "$MTD_B" $((HDR)) slot)" = "0x5800000" ]'
t "slot 1 header CRCs are valid"            '[ "$(jget "$MTD_B" $((HDR)) crc1)" = True ] && [ "$(jget "$MTD_B" $((HDR)) crc2)" = True ]'
t "info says next boot is slot 1"           '[ "$(fw info -j 2>/dev/null | python3 -c "import json,sys; print(json.load(sys.stdin)[\"next\"])")" = 1 ]'

echo "== refuse to write the running slot when the fallback is broken"
cp "$R/dev/$MTD_B" "$WORK/b-before-corrupt"
python3 - "$R/dev/$MTD_A" $((A + 0x100)) <<'EOF'
import sys
f = open(sys.argv[1], "r+b"); f.seek(int(sys.argv[2])); f.write(b"\x5a"); f.close()
EOF
out=$(fw flash-current "$VENDOR" 2>&1); rc=$?
t "damaged fallback U-Boot: flash refused"  '[ $rc -ne 0 ] && echo "$out" | grep -q "fallback"'
t "damaged fallback: B bytes untouched"     'cmp -s "$R/dev/$MTD_B" "$WORK/b-before-corrupt"'

echo "== bad blocks that make the slot unusable are refused before erase"
for what in "header:0x43e0000" "uboot-first:0x0" "uboot-last:0x160000"; do
	name=${what%%:*} hofs=${what##*:}
	fresh; install_a; install_b
	export FAKE_BAD="$DEV_B:$hofs"
	before=$(jget "$MTD_B" $((HDR)) serial)
	out=$(fw flash-current "$VENDOR" 2>&1); rc=$?
	t "$name bad block: flash refused"      '[ $rc -ne 0 ]'
	t "$name bad block: B header unchanged" '[ "$(jget "$MTD_B" $((HDR)) serial)" = "$before" ]'
	unset FAKE_BAD
done

echo "== bad blocks in the kernel/filler are skipped, the slot still verifies"
fresh; install_a; install_b
export FAKE_BAD="$DEV_B:0x200000,$DEV_B:0x2000000"   # inside kernel, inside filler
out=$(fw flash-current "$VENDOR" 2>&1); rc=$?
n=$(echo "$out" | grep -c "skip bad block")
t "flash with a bad kernel block succeeds"  '[ $rc -eq 0 ]'
t "the kernel bad block was skipped ($n)"   '[ "$n" -eq 1 ]'
t "slot verifies with the bad block listed" 'fw info -j 2>/dev/null | grep -q "\"serial\":3"'
t "serial advanced after the bad-block write" '[ "$(jget "$MTD_B" $((HDR)) serial)" = 3 ]'
t "filler block was erased and never written" 'python3 -c "import sys; d=open(sys.argv[1],\"rb\"); d.seek(0x2580000); sys.exit(0 if d.read(0x20000)==b\"\\xff\"*0x20000 else 1)" "$R/dev/$MTD_B"'
unset FAKE_BAD

echo "== power-cut semantics: header invalidated before the body is touched"
fresh; install_a; install_b
before=$(jget "$MTD_A" $((HDR)) serial)
export FAKE_ERASE_FAIL="$DEV_B:0x100000"    # U-Boot area, after the header erase
out=$(fw flash-current "$VENDOR" 2>&1); rc=$?
t "erase failure aborts the flash"          '[ $rc -ne 0 ]'
t "B header was invalidated first"          '[ "$(jget "$MTD_B" $((HDR)) inner)" != "$INNER" ]'
t "A fallback header is intact"             '[ "$(jget "$MTD_A" $((HDR)) serial)" = "$before" ]'
unset FAKE_ERASE_FAIL

fresh; install_a; install_b
export FAKE_WRITE_FAIL="$DEV_B:0x43e0000"   # version header block, last write
out=$(fw flash-current "$VENDOR" 2>&1); rc=$?
t "header write failure aborts the flash"   '[ $rc -ne 0 ]'
t "B slot stays invalid after the failure"  '[ "$(jget "$MTD_B" $((HDR)) inner)" != "$INNER" ]'
unset FAKE_WRITE_FAIL

echo "== no running-slot information: refuse, but --slot makes it explicit"
fresh; install_a
rm -f "$R/proc/device-tree/chosen/versioninfo"
t "slot command fails without boot information" '[ -z "$(fw slot 2>/dev/null)" ]'
t "flash-current refuses without slot information" '! fw flash-current "$VENDOR" 2>/dev/null'
t "flash (SR7420 safe default) refuses as well"     '! fw flash "$VENDOR" 2>/dev/null'
t "explicit --slot 1 works with -f"         'fw -f -s 1 flash-current "$VENDOR" 2>/dev/null && [ "$(jget "$MTD_B" $((HDR)) slot)" = "0x5800000" ]'

echo
echo "passed $pass, failed $fail"
[ "$fail" -eq 0 ]
