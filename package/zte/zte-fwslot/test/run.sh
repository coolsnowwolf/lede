#!/bin/bash
# End-to-end test of zte-fwslot on file-backed fake flash (see fakemtd.c).
#   run.sh <zte-fwslot> <fakemtd.so> <vendor.bin> <openwrt.bin> <workdir> [kernel_only.bin]
set -u
TOOL=$1 SHIM=$2 VENDOR=$3 OWRT=$4 WORK=$5
KONLY=${6:-}
R=$WORK/fake
S0=0x600000 S1=0x2f00000
pass=0 fail=0

ok()   { pass=$((pass + 1)); printf '  ok    %s\n' "$1"; }
bad()  { fail=$((fail + 1)); printf '  FAIL  %s\n' "$1"; }
t()    { if eval "$2"; then ok "$1"; else bad "$1"; fi; }

fw()   { LD_PRELOAD=$SHIM FAKE_ROOT=$R "$TOOL" "$@"; }
run_in() { echo "$1" > "$R/sys/firmware/zx279133/slot_offset"; }   # which slot "booted"
json() { fw info -j | python3 -c "import json,sys; d=json.load(sys.stdin); print(eval(sys.argv[1]))" "$1"; }

fresh() {
	rm -rf "$R"; mkdir -p "$R/dev" "$R/sys/class/mtd/mtd1" "$R/sys/class/mtd/mtd2" "$R/sys/firmware/zx279133"
	for n in 1 2; do
		python3 - "$R/dev/mtd$n" <<'EOF'
import sys
with open(sys.argv[1], "wb") as f:
    f.write(b"\xff" * 0x2900000)
EOF
	done
	echo 6291456  > "$R/sys/class/mtd/mtd1/offset"
	echo 49283072 > "$R/sys/class/mtd/mtd2/offset"
	unset FAKE_BAD FAKE_WRITE_FAIL
}

echo "== fresh flash, nothing installed"
fresh; run_in $S0
t "info on empty flash reports two invalid slots"  '[ "$(json "[s[\"valid\"] for s in d[\"slots\"]]")" = "[False, False]" ]'
t "switch with nothing to switch to is refused"     '! fw switch 2>/dev/null'

echo "== install the vendor firmware into slot 0 (booted from slot 1), then OpenWrt into slot 1"
run_in $S1
fw flash "$VENDOR" 2>/dev/null; t "flash vendor package" '[ $? -eq 0 ]'
run_in $S0
fw flash "$OWRT" 2>/dev/null;   t "flash OpenWrt package" '[ $? -eq 0 ]'
v0=$(json 'd["slots"][0]["version"]'); echo "        slot 0 version: $v0"
t "slot 0 holds the vendor firmware"  '[ -n "$v0" ] && [[ "$v0" != *LEDE* ]] && [[ "$v0" != *OpenWrt* ]] && [[ "$v0" != *ZWRT* ]] && [[ "$v0" != *ImmortalWrt* ]]'
t "slot 1 holds the OpenWrt image"     'json "d[\"slots\"][1][\"version\"]" | grep -qE "LEDE|OpenWrt|ZWRT|ImmortalWrt"'
t "newest header wins: next boot is slot 1" '[ "$(json "d[\"next\"]")" = 1 ]'
t "running slot is reported"          '[ "$(json "d[\"running\"]")" = 0 ]'
fw info | sed 's/^/        /'

echo "== switch back to the vendor system"
run_in $S1
fw switch 2>&1 | sed 's/^/        /'
t "switch succeeded"                   '[ ${PIPESTATUS[0]} -eq 0 ]'
t "next boot is now slot 0"            '[ "$(json "d[\"next\"]")" = 0 ]'
t "serial of slot 0 is the highest"    '[ "$(json "d[\"slots\"][0][\"serial\"] > d[\"slots\"][1][\"serial\"]")" = True ]'

echo "== corruption is caught before the serial is touched"
for what in "uboot:100" "kernel:$((0x180020 + 4096))" "rootfs:$((0x6e0000 + 100000))"; do
	name=${what%%:*} ofs=${what##*:}
	fresh; run_in $S1; fw flash "$VENDOR" 2>/dev/null; run_in $S0; fw flash "$OWRT" 2>/dev/null
	before=$(json 'd["slots"][0]["serial"]')
	printf '\x5a' | dd of="$R/dev/mtd1" bs=1 seek=$ofs conv=notrunc 2>/dev/null
	run_in $S1
	out=$(fw switch 2>&1); rc=$?
	t "damaged $name: switch refused ($out)" '[ $rc -ne 0 ] && echo "$out" | grep -q damaged'
	t "damaged $name: serial untouched"      '[ "$(json "d[\"slots\"][0][\"serial\"]")" = "$before" ]'
done

echo "== bad blocks in the payload are skipped consistently"
fresh; run_in $S1; fw flash "$VENDOR" 2>/dev/null
export FAKE_BAD="2:0x200000,2:0x400000"       # mtd2 is slot 1: blocks 16 and 32
run_in $S0; n=$(fw flash "$OWRT" 2>&1 | grep -c "skip bad block"); echo "        skipped $n bad blocks"
t "both bad blocks were skipped while writing"           '[ "$n" -eq 2 ]'
t "a slot with bad blocks verifies when they are known"  'fw switch 2>/dev/null'
unset FAKE_BAD
t "read without skipping it fails, so they really were skipped" '! fw switch 2>/dev/null'

echo "== a block that refuses a write is marked bad, and the slot still verifies"
fresh; run_in $S1; fw flash "$VENDOR" 2>/dev/null
export FAKE_WRITE_FAIL="2:0x300000"
run_in $S0; fw flash "$OWRT" 2>&1 | grep -E "write failed" | head -2 | sed 's/^/        /'
t "the failed block is in the bad block list"            'grep -q "^2 300000" "$R/badlist"'
unset FAKE_WRITE_FAIL
t "the slot written around the failed block verifies"    'fw switch 2>/dev/null'

echo "== unknown running slot is refused rather than guessed"
fresh; run_in $S1; fw flash "$VENDOR" 2>/dev/null
rm -f "$R/sys/firmware/zx279133/slot_offset"
t "flash refuses"  '! fw flash "$OWRT" 2>/dev/null'
t "switch refuses" '! fw switch 2>/dev/null'

if [ -n "$KONLY" ]; then
	echo "== sr1010-max single 16 MiB kernel slot (H_FS_SIZE=0)"
	rm -rf "$R"; mkdir -p "$R/dev" "$R/sys/class/mtd/mtd4" "$R/sys/firmware/zx279133"
	python3 - "$R/dev/mtd4" <<'EOF'
import sys
with open(sys.argv[1], "wb") as f:
    f.write(b"\xff" * 0x1000000)
EOF
	echo 6291456 > "$R/sys/class/mtd/mtd4/offset"
	t "check-kernel accepts H_FS_SIZE=0 package"     'fw check-kernel "$KONLY" 2>/dev/null'
	t "dual-slot check rejects H_FS_SIZE=0 package"  '! fw check "$KONLY" 2>/dev/null'
	t "check-kernel rejects full dual-slot package"  '! fw check-kernel "$OWRT" 2>/dev/null'
	t "flash-single rejects full dual-slot package"  '! fw flash-single /dev/mtd4 "$OWRT" 2>/dev/null'
	export FAKE_BAD="4:0x100000"
	export FAKE_ERASE_FAIL="4:0x180000"
	export FAKE_WRITE_FAIL="4:0x200000"
	fw flash-single /dev/mtd4 "$KONLY" 2>/dev/null
	t "flash-single writes 16 MiB slot around bad, erase-fail & write-fail blocks" '[ $? -eq 0 ]'
	t "erase-failed block on mtd4 marked bad"        'grep -q "^4 180000" "$R/badlist"'
	t "write-failed block on mtd4 marked bad"        'grep -q "^4 200000" "$R/badlist"'
	s1=$(json 'd["slots"][0]["serial"]')
	unset FAKE_ERASE_FAIL FAKE_WRITE_FAIL
	fw flash-single mtd4 "$KONLY" 2>/dev/null
	s2=$(json 'd["slots"][0]["serial"]')
	t "flash-single increments serial ($s1 -> $s2)"  '[ "$s2" -gt "$s1" ]'

	# Pre-erase bad-block budget rejection: mark almost all blocks bad so
	# good_blocks < needed_blocks and confirm existing flash stays untouched.
	hash_before=$(cksum "$R/dev/mtd4")
	bad_many=$(python3 -c 'print(",".join("4:%#x" % (i * 0x20000) for i in range(16, 128)))')
	export FAKE_BAD="$bad_many"
	out=$(fw flash-single /dev/mtd4 "$KONLY" 2>&1); rc=$?
	t "insufficient good blocks refused before erase" '[ $rc -ne 0 ] && echo "$out" | grep -q "flash untouched"'
	hash_after=$(cksum "$R/dev/mtd4")
	t "mtd4 bytes unchanged after bad-block refusal"  '[ "$hash_before" = "$hash_after" ]'
	export FAKE_BAD="4:0x100000"
	s3=$(json 'd["slots"][0]["serial"]')
	t "existing mtd4 firmware untouched after bad-block refusal ($s3 == $s2)" '[ "$s3" = "$s2" ]'
	unset FAKE_BAD
fi

echo
echo "passed $pass, failed $fail"
[ "$fail" -eq 0 ]
