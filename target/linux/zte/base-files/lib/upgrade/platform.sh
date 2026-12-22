# SPDX-License-Identifier: GPL-2.0-only
#
# ZTE ZX279133 / ZX279132 unified sysupgrade:
#   - SR1010 (zte,zx279133-sr1010): vendor-format package flashed to the
#     inactive slot via zte-fwslot, shared overlay in Plugin/.lede.
#   - SR1010 Max (zte,zx279133-sr1010-max): 16 MiB SR1010 kernel slot
#     (`kernel` @ 0x600000 via `zte-fwslot flash-single`) + 106 MiB shared
#     dynamic UBI (`ubi` @ 0x1600000 via `nand_do_upgrade` with CI_KERNPART=none).
#   - Standard OpenWrt NAND/UBI boards (e.g. ZTE ZXHN F7005MV3 / G7615AV5 with raw
#     `kernel` MTD + shared `ubi` dynamic `rootfs` & `rootfs_data` volumes):
#     upstream sysupgrade-tar via /lib/upgrade/nand.sh (`nand_do_upgrade`).
#   - Dual-UBI Syzygy boards (e.g. ZX279132 ZTE ZXHN G7615 `prod-single-104`
#     with `kernel` MTD + single-volume `rootfs` UBI + dedicated `rootfs_data`
#     UBI): atomic pre-verified `kernel` FIT + `rootfs` UBI (`UBI#` or `hsqs`)
#     flash + `rootfs_data` overlay reset.
#   - ZTE XGPON/10G-EPON ONUs using stock `zxboot` `kernel1` slot (STAR SG350H
#     and homologous models):
#       * Shared-UBI layout (`sysupgrade-tar`): 0x99999999 pure-FIT `kernel`
#         (`rootfs_size=0`) flashed to `kernel1` + dynamic `ubi0:rootfs` &
#         `ubi0:rootfs_data` volumes on concatenated `ubi` via `nand_do_upgrade`.
#       * Legacy / transit vendor layout: 0x99999999 FIT+SquashFS package
#         (`rootfs_size>0`, e.g. `initramfs-factory.bin` or Slot A rollback)
#         flashed to `kernel1` with automatic `ubi0:rootfs` cleanup.

RAMFS_COPY_BIN='zte-fwslot nandwrite flash_erase ubiattach ubidetach ubiformat ubimkvol ubirmvol ubirsvol ubiupdatevol ubiblock'
case "$(board_name)" in
	zte,g100s-17n3|zte,zxen-g100s-17n3) RAMFS_COPY_BIN="$RAMFS_COPY_BIN nanddump head sha256sum jsonfilter fwtool" ;;
esac

zte_board_name() {
	local name

	[ -r /tmp/sysinfo/board_name ] && name="$(cat /tmp/sysinfo/board_name 2>/dev/null)"
	if [ -z "$name" ] && [ -r /proc/device-tree/compatible ]; then
		name="$(/bin/busybox tr '\0' '\n' < /proc/device-tree/compatible 2>/dev/null | sed -n '1p')"
	fi
	echo "${name:-generic}"
}

zte_le32() {
	set -- $(dd if="$1" bs=4 skip="$2" count=1 2>/dev/null | hexdump -v -n 4 -e '1/1 "0x%02x "')
	[ $# -eq 4 ] || return 1
	echo $(( $1 + ($2 << 8) + ($3 << 16) + ($4 << 24) ))
}

zte_is_sr1010_vendor_pkg() {
	local magic

	magic="$(dd if="$1" bs=16 count=1 2>/dev/null | hexdump -v -n 16 -e '1/1 "%02x"')"
	[ "$magic" = "999999994444444455555555aaaaaaaa" ]
}

zte_sr1010_max_check_image() {
	local img="$1"
	local board gz board_dir ktmp="/tmp/sr1010-max-kcheck.$$"
	local kmtd kpart_sz kimg_sz rootfs_type rootfs_sz rc=0

	if zte_is_sr1010_vendor_pkg "$img"; then
		v "SR1010 Max uses a one-way merged 122 MiB partition layout; dual-slot/vendor packages are permanently refused (restore backed-up MTD partitions to return to dual-slot layout)"
		return 74
	fi

	kmtd="$(find_mtd_index kernel)"
	if [ -z "$kmtd" ] || [ -z "$(find_mtd_index ubi)" ]; then
		v "SR1010 Max kernel/ubi MTD partitions not found"
		return 1
	fi

	board="$(zte_board_name)"
	nand_do_platform_check "$board" "$img" || return 1

	gz="$(identify_if_gzip "$img")"
	board_dir="$(tar t${gz}f "$img" 2>/dev/null | grep -m 1 '^sysupgrade-.*/$')"
	board_dir="${board_dir%/}"
	if [ -z "$board_dir" ]; then
		v "sysupgrade tar is missing sysupgrade-<board>/ directory"
		return 1
	fi

	rootfs_sz="$( (tar xO${gz}f "$img" "$board_dir/root" | wc -c) 2>/dev/null )"
	rootfs_type="$(identify_tar "$img" "$board_dir/root" "$gz")"
	if [ -z "$rootfs_sz" ] || [ "$((rootfs_sz))" -le 0 ] || \
	   [ "$rootfs_type" != "squashfs" -a "$rootfs_type" != "ubifs" ]; then
		v "sysupgrade tar is missing a valid rootfs image in $board_dir/root (type=${rootfs_type:-none})"
		return 1
	fi

	if ! tar xO${gz}f "$img" "$board_dir/kernel" > "$ktmp" 2>/dev/null || [ ! -s "$ktmp" ]; then
		rm -f "$ktmp"
		v "sysupgrade tar is missing $board_dir/kernel"
		return 1
	fi

	if ! zte-fwslot check-kernel "$ktmp"; then
		rm -f "$ktmp"
		v "invalid SR1010 Max kernel-slot image in $board_dir/kernel"
		return 1
	fi

	if [ -r "/sys/class/mtd/mtd${kmtd}/size" ]; then
		kpart_sz="$(cat "/sys/class/mtd/mtd${kmtd}/size" 2>/dev/null)"
		kimg_sz="$(wc -c < "$ktmp" 2>/dev/null)"
		if [ -n "$kpart_sz" ] && [ -n "$kimg_sz" ] && [ "$((kimg_sz))" -gt "$((kpart_sz))" ]; then
			v "kernel-slot image ($kimg_sz bytes) exceeds kernel partition ($kpart_sz bytes)"
			rc=1
		fi
	fi

	rm -f "$ktmp"
	return "$rc"
}

zte_sr1010_max_do_upgrade() {
	local img="$1"
	local kmtd kdev gz board_dir ktmp="/tmp/sr1010-max-kernel.bin"
	local kpart_sz kimg_sz rootfs_type rootfs_sz

	if zte_is_sr1010_vendor_pkg "$img"; then
		v "refusing dual-slot/vendor image on SR1010 Max (one-way layout; restore backed-up MTD partitions to revert)"
		return 1
	fi

	kmtd="$(find_mtd_index kernel)"
	[ -n "$kmtd" ] || {
		v "kernel MTD partition not found"
		return 1
	}
	kdev="/dev/mtd${kmtd}"
	[ -c "$kdev" ] || {
		v "MTD character device $kdev not found"
		return 1
	}

	[ -n "$(find_mtd_index ubi)" ] || {
		v "ubi MTD partition not found"
		return 1
	}

	gz="$(identify_if_gzip "$img")"
	nand_verify_tar_file "$img" "$gz" || {
		v "sysupgrade tar integrity check failed; flash untouched"
		return 1
	}

	board_dir="$(tar t${gz}f "$img" 2>/dev/null | grep -m 1 '^sysupgrade-.*/$')"
	board_dir="${board_dir%/}"
	[ -n "$board_dir" ] || {
		v "sysupgrade tar is missing board directory; flash untouched"
		return 1
	}

	rootfs_sz="$( (tar xO${gz}f "$img" "$board_dir/root" | wc -c) 2>/dev/null )"
	rootfs_type="$(identify_tar "$img" "$board_dir/root" "$gz")"
	if [ -z "$rootfs_sz" ] || [ "$((rootfs_sz))" -le 0 ] || \
	   [ "$rootfs_type" != "squashfs" -a "$rootfs_type" != "ubifs" ]; then
		v "sysupgrade tar has missing or invalid $board_dir/root (type=${rootfs_type:-none}); flash untouched"
		return 1
	fi

	rm -f "$ktmp"
	if ! tar xO${gz}f "$img" "$board_dir/kernel" > "$ktmp" || [ ! -s "$ktmp" ]; then
		rm -f "$ktmp"
		v "failed to extract $board_dir/kernel from sysupgrade tar; flash untouched"
		return 1
	fi

	if ! zte-fwslot check-kernel "$ktmp"; then
		rm -f "$ktmp"
		v "kernel-slot verification failed; flash untouched"
		return 1
	fi

	if [ -r "/sys/class/mtd/mtd${kmtd}/size" ]; then
		kpart_sz="$(cat "/sys/class/mtd/mtd${kmtd}/size" 2>/dev/null)"
		kimg_sz="$(wc -c < "$ktmp" 2>/dev/null)"
		if [ -n "$kpart_sz" ] && [ -n "$kimg_sz" ] && [ "$((kimg_sz))" -gt "$((kpart_sz))" ]; then
			rm -f "$ktmp"
			v "kernel-slot image ($kimg_sz bytes) exceeds kernel partition ($kpart_sz bytes); flash untouched"
			return 1
		fi
	fi

	v "Flashing SR1010 Max kernel slot ($kdev)..."
	if ! zte-fwslot flash-single "$kdev" "$ktmp"; then
		rm -f "$ktmp"
		v "failed to flash SR1010 Max kernel slot ($kdev)"
		return 1
	fi
	rm -f "$ktmp"
	sync

	CI_KERNPART="none"
	CI_UBIPART="ubi"
	nand_do_upgrade "$img"
}

zte_onu_check_kernel_slot() {
	local img="$1"
	local img_size magic flag0 flag1 flag_dcmg150 fit_total_sz fit_sz aligned_fit
	local fit_ofs fit_magic rootfs_ofs total_sz rootfs_sz
	local mtd_idx erasesz part_sz max_sz board

	[ -f "$img" ] || {
		v "ZTE ONU kernel-slot file not found: $img"
		return 1
	}

	img_size="$(wc -c < "$img" 2>/dev/null)"
	[ -n "$img_size" ] || return 1
	img_size=$((img_size))
	[ "$img_size" -ge 512 ] || {
		v "ZTE ONU kernel-slot image too small ($img_size bytes)"
		return 1
	}

	magic="$(dd if="$img" bs=16 count=1 2>/dev/null | hexdump -v -n 16 -e '1/1 "%02x"')"
	[ "$magic" = "999999994444444455555555aaaaaaaa" ] || {
		v "invalid ZTE ONU kernel-slot magic"
		return 1
	}

	flag0="$(zte_le32 "$img" 20)" || return 1
	fit_total_sz="$(zte_le32 "$img" 21)" || return 1
	fit_sz="$(zte_le32 "$img" 22)" || return 1
	fit_ofs="$(zte_le32 "$img" 23)" || return 1
	rootfs_ofs="$(zte_le32 "$img" 25)" || return 1
	total_sz="$(zte_le32 "$img" 26)" || return 1
	rootfs_sz="$(zte_le32 "$img" 27)" || return 1
	flag1="$(zte_le32 "$img" 67)" || return 1

	[ "$flag0" -eq 1 ] || {
		v "invalid ZTE ONU kernel-slot primary header flag ($flag0)"
		return 1
	}

	board="$(zte_board_name)"
	if [ "$board" = "cmdc,dcmg150" ]; then
		flag_dcmg150="$(zte_le32 "$img" 83)" || return 1
		if [ "$flag_dcmg150" -ne 1 ] || [ "$flag1" -ne 0 ]; then
			v "invalid DCMG150 kernel-slot header flags (0x10c=$flag1 0x14c=$flag_dcmg150)"
			return 1
		fi
	elif [ "$flag1" -ne 1 ]; then
		v "invalid ZTE ONU kernel-slot header flags ($flag0/$flag1)"
		return 1
	fi

	[ "$fit_ofs" -eq 480 ] || {
		v "invalid ZTE ONU FIT header offset ($fit_ofs)"
		return 1
	}

	fit_magic="$(dd if="$img" bs=16 skip=30 count=1 2>/dev/null | hexdump -v -n 4 -e '1/1 "%02x"')"
	[ "$fit_magic" = "d00dfeed" ] || {
		v "invalid ZTE ONU FIT payload magic ($fit_magic)"
		return 1
	}

	[ "$fit_sz" -gt 0 ] || {
		v "invalid ZTE ONU FIT size ($fit_sz)"
		return 1
	}

	aligned_fit=$(( (fit_sz + 15) & ~15 ))
	[ "$fit_total_sz" -eq $((480 + aligned_fit)) ] || {
		v "ZTE ONU FIT total size mismatch (hdr=$fit_total_sz expected=$((480 + aligned_fit)))"
		return 1
	}

	[ "$rootfs_ofs" -eq 0 ] && [ "$rootfs_sz" -eq 0 ] || {
		v "ZTE ONU kernel-slot image unexpectedly embeds rootfs (ofs=$rootfs_ofs sz=$rootfs_sz)"
		return 1
	}

	[ "$total_sz" -eq "$fit_total_sz" ] && [ "$img_size" -eq "$total_sz" ] || {
		v "ZTE ONU kernel-slot size mismatch (file=$img_size total=$total_sz fit_total=$fit_total_sz)"
		return 1
	}

	mtd_idx="$(find_mtd_index kernel1)"
	[ -n "$mtd_idx" ] || {
		v "kernel1 MTD partition not found"
		return 1
	}

	if [ -r "/sys/class/mtd/mtd${mtd_idx}/size" ]; then
		part_sz="$(cat "/sys/class/mtd/mtd${mtd_idx}/size" 2>/dev/null)"
		erasesz="$(cat "/sys/class/mtd/mtd${mtd_idx}/erasesize" 2>/dev/null)"
		[ -n "$erasesz" ] && [ "$((erasesz))" -gt 0 ] || erasesz=131072
		if [ -n "$part_sz" ] && [ "$((part_sz))" -gt 0 ]; then
			max_sz=$((part_sz))
			[ "$max_sz" -gt $((4 * erasesz)) ] && max_sz=$((max_sz - 4 * erasesz))
			if [ "$img_size" -gt "$max_sz" ]; then
				v "ZTE ONU kernel-slot image ($img_size bytes) exceeds usable kernel1 slot ($max_sz bytes)"
				return 1
			fi
		fi
	fi

	return 0
}

zte_zxboot_ubi_check_image() {
	local img="$1"
	local board gz board_dir ktmp="/tmp/zxboot-kcheck.$$"
	local rootfs_sz rootfs_type rc=0

	if [ -z "$(find_mtd_index kernel1)" ] || [ -z "$(find_mtd_index ubi)" ]; then
		v "kernel1/ubi MTD partitions not found"
		return 1
	fi

	board="$(zte_board_name)"
	nand_do_platform_check "$board" "$img" || return 1

	gz="$(identify_if_gzip "$img")"
	board_dir="$(tar t${gz}f "$img" 2>/dev/null | grep -m 1 '^sysupgrade-.*/$')"
	board_dir="${board_dir%/}"
	if [ -z "$board_dir" ]; then
		v "sysupgrade tar is missing sysupgrade-<board>/ directory"
		return 1
	fi

	rootfs_sz="$( (tar xO${gz}f "$img" "$board_dir/root" | wc -c) 2>/dev/null )"
	rootfs_type="$(identify_tar "$img" "$board_dir/root" "$gz")"
	if [ -z "$rootfs_sz" ] || [ "$((rootfs_sz))" -le 0 ] || \
	   [ "$rootfs_type" != "squashfs" -a "$rootfs_type" != "ubifs" ]; then
		v "sysupgrade tar is missing a valid rootfs image in $board_dir/root (type=${rootfs_type:-none})"
		return 1
	fi

	if ! tar xO${gz}f "$img" "$board_dir/kernel" > "$ktmp" 2>/dev/null || [ ! -s "$ktmp" ]; then
		rm -f "$ktmp"
		v "sysupgrade tar is missing $board_dir/kernel"
		return 1
	fi

	zte_onu_check_kernel_slot "$ktmp" || rc=1
	rm -f "$ktmp"
	return "$rc"
}

zte_zxboot_ubi_do_upgrade() {
	local img="$1"
	local kmtd kdev gz board_dir ktmp="/tmp/zxboot-kernel1.bin"
	local rootfs_sz rootfs_type

	kmtd="$(find_mtd_index kernel1)"
	[ -n "$kmtd" ] || {
		v "kernel1 MTD partition not found"
		return 1
	}
	kdev="/dev/mtd${kmtd}"
	[ -c "$kdev" ] || {
		v "MTD character device $kdev not found"
		return 1
	}

	[ -n "$(find_mtd_index ubi)" ] || {
		v "ubi MTD partition not found"
		return 1
	}

	gz="$(identify_if_gzip "$img")"
	nand_verify_tar_file "$img" "$gz" || {
		v "sysupgrade tar integrity check failed; flash untouched"
		return 1
	}

	board_dir="$(tar t${gz}f "$img" 2>/dev/null | grep -m 1 '^sysupgrade-.*/$')"
	board_dir="${board_dir%/}"
	[ -n "$board_dir" ] || {
		v "sysupgrade tar is missing board directory; flash untouched"
		return 1
	}

	rootfs_sz="$( (tar xO${gz}f "$img" "$board_dir/root" | wc -c) 2>/dev/null )"
	rootfs_type="$(identify_tar "$img" "$board_dir/root" "$gz")"
	if [ -z "$rootfs_sz" ] || [ "$((rootfs_sz))" -le 0 ] || \
	   [ "$rootfs_type" != "squashfs" -a "$rootfs_type" != "ubifs" ]; then
		v "sysupgrade tar has missing or invalid $board_dir/root (type=${rootfs_type:-none}); flash untouched"
		return 1
	fi

	rm -f "$ktmp"
	if ! tar xO${gz}f "$img" "$board_dir/kernel" > "$ktmp" || [ ! -s "$ktmp" ]; then
		rm -f "$ktmp"
		v "failed to extract $board_dir/kernel from sysupgrade tar; flash untouched"
		return 1
	fi

	if ! zte_onu_check_kernel_slot "$ktmp"; then
		rm -f "$ktmp"
		v "kernel1 pure-FIT verification failed; flash untouched"
		return 1
	fi

	v "Erasing kernel1 ($kdev)..."
	if ! flash_erase "$kdev" 0 0; then
		rm -f "$ktmp"
		v "failed to erase $kdev (kernel1); flash untouched"
		return 1
	fi

	v "Writing pure-FIT image to kernel1 ($kdev)..."
	if ! nandwrite -p "$kdev" "$ktmp"; then
		rm -f "$ktmp"
		v "failed to write pure-FIT image to $kdev (kernel1)"
		return 1
	fi
	rm -f "$ktmp"
	sync

	CI_KERNPART="none"
	CI_UBIPART="ubi"
	nand_do_upgrade "$img"
}

zte_onu_check_image() {
	local img="$1"
	local img_size magic fit_total_sz fit_ofs fit_magic
	local rootfs_ofs total_sz rootfs_sz mtd_idx erasesz part_sz

	[ -f "$img" ] || {
		v "image file not found: $img"
		return 1
	}

	img_size="$(wc -c < "$img" 2>/dev/null)"
	[ -n "$img_size" ] || return 1
	img_size=$((img_size))
	[ "$img_size" -ge 512 ] || {
		v "ZTE ONU image too small"
		return 1
	}

	magic="$(dd if="$img" bs=16 count=1 2>/dev/null | hexdump -v -n 16 -e '1/1 "%02x"')"
	[ "$magic" = "999999994444444455555555aaaaaaaa" ] || {
		v "invalid ZTE ONU firmware magic"
		return 1
	}

	fit_total_sz="$(zte_le32 "$img" 21)" || return 1
	fit_ofs="$(zte_le32 "$img" 23)" || return 1
	rootfs_ofs="$(zte_le32 "$img" 25)" || return 1
	total_sz="$(zte_le32 "$img" 26)" || return 1
	rootfs_sz="$(zte_le32 "$img" 27)" || return 1

	[ "$fit_ofs" -eq 480 ] || {
		v "invalid ZTE ONU FIT header offset ($fit_ofs)"
		return 1
	}

	fit_magic="$(dd if="$img" bs=16 skip=30 count=1 2>/dev/null | hexdump -v -n 4 -e '1/1 "%02x"')"
	[ "$fit_magic" = "d00dfeed" ] || {
		v "invalid ZTE ONU FIT payload magic ($fit_magic)"
		return 1
	}

	[ "$rootfs_ofs" -gt 0 ] && [ "$rootfs_sz" -gt 0 ] || {
		v "ZTE ONU image has no rootfs (initramfs images cannot be flashed to kernel1)"
		return 1
	}

	[ "$rootfs_ofs" -ge "$fit_total_sz" ] || {
		v "invalid ZTE ONU rootfs offset ($rootfs_ofs < $fit_total_sz)"
		return 1
	}

	[ "$total_sz" -eq $((rootfs_ofs + rootfs_sz)) ] || {
		v "ZTE ONU header total size mismatch ($total_sz)"
		return 1
	}

	[ "$img_size" -eq "$total_sz" ] || {
		v "ZTE ONU image size mismatch (file=$img_size header=$total_sz)"
		return 1
	}

	mtd_idx="$(find_mtd_index kernel1)"
	[ -n "$mtd_idx" ] || {
		v "kernel1 MTD partition not found"
		return 1
	}

	if [ -r "/sys/class/mtd/mtd${mtd_idx}/erasesize" ]; then
		erasesz="$(cat "/sys/class/mtd/mtd${mtd_idx}/erasesize" 2>/dev/null)"
		if [ -n "$erasesz" ] && [ "$erasesz" -gt 0 ] && [ $((rootfs_ofs % erasesz)) -ne 0 ]; then
			v "ZTE ONU rootfs offset ($rootfs_ofs) is not aligned to erasesize ($erasesz)"
			return 1
		fi
	fi

	if [ -r "/sys/class/mtd/mtd${mtd_idx}/size" ]; then
		part_sz="$(cat "/sys/class/mtd/mtd${mtd_idx}/size" 2>/dev/null)"
		if [ -n "$part_sz" ] && [ "$img_size" -gt "$part_sz" ]; then
			v "ZTE ONU image ($img_size bytes) exceeds kernel1 partition ($part_sz bytes)"
			return 1
		fi
	fi

	return 0
}

zte_ubi_mknod() {
	local sysdir="$1"
	local dev="/dev/${sysdir##*/}"
	local maj min

	[ -e "$dev" ] && return 0
	[ -r "$sysdir/dev" ] || return 1
	IFS=: read -r maj min < "$sysdir/dev"
	[ -n "$maj" ] && [ -n "$min" ] && mknod "$dev" c "$maj" "$min"
}

zte_find_ubi() {
	local mtd_idx="$1"
	local d

	for d in /sys/class/ubi/ubi*; do
		[ -r "$d/mtd_num" ] || continue
		case "${d##*/}" in
			*_*) continue ;;
		esac
		if [ "$(cat "$d/mtd_num" 2>/dev/null)" = "$mtd_idx" ]; then
			zte_ubi_mknod "$d" 2>/dev/null || true
			echo "${d##*/}"
			return 0
		fi
	done
	return 1
}

zte_find_ubi_vol() {
	local ubidev="$1"
	local name="$2"
	local d

	for d in /sys/class/ubi/${ubidev}_*; do
		[ -r "$d/name" ] || continue
		if [ "$(cat "$d/name" 2>/dev/null)" = "$name" ]; then
			zte_ubi_mknod "$d" 2>/dev/null || true
			echo "${d##*/}"
			return 0
		fi
	done
	return 1
}

zte_ubi_reset_overlay() {
	local ubi_mtd rdata_mtd is_dedicated_rdata=0
	local mtd_idx ubidev rootvol rootblk ubivol avail mnt=/tmp/zte_overlay

	ubi_mtd="$(find_mtd_index ubi)"
	rdata_mtd="$(find_mtd_index rootfs_data)"
	if [ -n "$ubi_mtd" ]; then
		mtd_idx="$ubi_mtd"
	else
		mtd_idx="$rdata_mtd"
		[ -n "$mtd_idx" ] && is_dedicated_rdata=1
	fi
	[ -n "$mtd_idx" ] || {
		v "ubi partition not found; the overlay is left in place"
		return 0
	}

	ubidev="$(zte_find_ubi "$mtd_idx")"
	if [ -z "$ubidev" ]; then
		ubiattach -m "$mtd_idx" >/dev/null 2>&1 || true
		ubidev="$(zte_find_ubi "$mtd_idx")"
	fi

	if [ -z "$ubidev" ]; then
		v "Formatting ubi mtd${mtd_idx} with ubiformat..."
		if ! ubiformat "/dev/mtd${mtd_idx}" -y >/dev/null 2>&1; then
			flash_erase "/dev/mtd${mtd_idx}" 0 0 >/dev/null 2>&1 || true
			ubiformat "/dev/mtd${mtd_idx}" -y >/dev/null 2>&1 || true
		fi
		ubiattach -m "$mtd_idx" >/dev/null 2>&1 || true
		ubidev="$(zte_find_ubi "$mtd_idx")"
	fi

	[ -n "$ubidev" ] || {
		v "cannot attach ubi mtd${mtd_idx}; the overlay is left in place"
		return 0
	}

	# When flashing a single-file kernel1 image (e.g. rolling back to Slot A),
	# reclaim any shared-UBI rootfs volume so rootfs_data spans the full UBI.
	rootvol="$(zte_find_ubi_vol "$ubidev" rootfs)"
	if [ -n "$rootvol" ]; then
		rootblk="ubiblock${rootvol#ubi}"
		[ -e "/dev/$rootblk" ] && {
			umount "/dev/$rootblk" >/dev/null 2>&1 || true
			ubiblock -r "/dev/$rootvol" >/dev/null 2>&1 || true
		}
		umount "/dev/$rootvol" >/dev/null 2>&1 || true
		ubirmvol "/dev/$ubidev" -N rootfs >/dev/null 2>&1 || true
	fi

	ubivol="$(zte_find_ubi_vol "$ubidev" rootfs_data)"
	if [ -z "$ubivol" ]; then
		ubimkvol "/dev/$ubidev" -N rootfs_data -m >/dev/null 2>&1 || true
		ubivol="$(zte_find_ubi_vol "$ubidev" rootfs_data)"
	fi

	# On dedicated rootfs_data MTD (Syzygy dual-UBI where rootfs lives on its
	# own MTD), reformat if a foreign volume occupies all LEBs so sysupgrade.tgz
	# is preserved cleanly across first-time migration.
	if [ -z "$ubivol" ] && [ "$is_dedicated_rdata" -eq 1 ]; then
		v "Reformatting dedicated rootfs_data mtd${mtd_idx} to reclaim foreign UBI volume..."
		ubidetach -m "$mtd_idx" >/dev/null 2>&1 || true
		if ! ubiformat "/dev/mtd${mtd_idx}" -y >/dev/null 2>&1; then
			flash_erase "/dev/mtd${mtd_idx}" 0 0 >/dev/null 2>&1 || true
			ubiformat "/dev/mtd${mtd_idx}" -y >/dev/null 2>&1 || true
		fi
		ubiattach -m "$mtd_idx" >/dev/null 2>&1 || true
		ubidev="$(zte_find_ubi "$mtd_idx")"
		if [ -n "$ubidev" ]; then
			ubimkvol "/dev/$ubidev" -N rootfs_data -m >/dev/null 2>&1 || true
			ubivol="$(zte_find_ubi_vol "$ubidev" rootfs_data)"
		fi
	fi

	[ -n "$ubivol" ] || {
		v "rootfs_data UBI volume not found on $ubidev; the overlay is left in place"
		return 0
	}

	grep -qs "^/dev/${ubivol} " /proc/mounts &&
		umount -l "/dev/${ubivol}" 2>/dev/null || true

	avail="$(cat "/sys/class/ubi/${ubidev}/avail_eraseblocks" 2>/dev/null)"
	case "$avail" in
		''|*[!0-9]*) avail=0 ;;
	esac
	if [ "$avail" -gt 0 ]; then
		v "Expanding rootfs_data on $ubidev (+${avail} free LEBs)..."
		ubirmvol "/dev/$ubidev" -N rootfs_data >/dev/null 2>&1 || true
		if ubimkvol "/dev/$ubidev" -N rootfs_data -m >/dev/null 2>&1; then
			ubivol="$(zte_find_ubi_vol "$ubidev" rootfs_data)"
		fi
		[ -n "$ubivol" ] || {
			v "failed to recreate rootfs_data on $ubidev; the overlay is left in place"
			return 0
		}
	fi

	mkdir -p "$mnt"
	if ! mount -t ubifs "/dev/$ubivol" "$mnt" 2>/dev/null; then
		ubirmvol "/dev/$ubidev" -N rootfs_data >/dev/null 2>&1 || true
		if ubimkvol "/dev/$ubidev" -N rootfs_data -m >/dev/null 2>&1; then
			ubivol="$(zte_find_ubi_vol "$ubidev" rootfs_data)"
		fi
		if [ -z "$ubivol" ] || ! mount -t ubifs "/dev/$ubivol" "$mnt" 2>/dev/null; then
			v "cannot mount $ubivol; the overlay is left in place"
			rmdir "$mnt" 2>/dev/null || true
			return 0
		fi
	fi

	rm -rf "$mnt"/* "$mnt"/.[!.]* "$mnt"/..?* 2>/dev/null || true
	[ -n "$UPGRADE_BACKUP" ] && [ -f "$UPGRADE_BACKUP" ] &&
		cp "$UPGRADE_BACKUP" "$mnt/${BACKUP_FILE:-sysupgrade.tgz}"

	sync
	umount "$mnt"
	rmdir "$mnt" 2>/dev/null || true
}

zte_dual_ubi_norm_board() {
	case "$1" in
		zte,g7615-cu|zte,g7615-ct|zte,g7615-cmcc|zte,hx5-fm1pro) echo "zte,g7615" ;;
		*) echo "$1" ;;
	esac
}

zte_dual_ubi_check_bootloader() {
	local ub_mtd ub_dev ub_ascii

	ub_mtd="$(find_mtd_index u-boot)"
	[ -n "$ub_mtd" ] || ub_mtd="$(find_mtd_index uboot)"
	[ -n "$ub_mtd" ] || return 0

	ub_dev="${ZTE_UBOOT_MTD_OVERRIDE:-/dev/mtd${ub_mtd}}"
	[ -r "$ub_dev" ] || return 0

	# Inspect the active U-Boot region of mtd0 up to 0x280000 (stopping
	# before u-boot-env @ 0x280000): OEM Stage-2 lives at ~0x0..0x1c0000
	# while Syzygy U-Boot 2025.01 (M6.16-OPEN / M6.17-OPEN) may either
	# replace Stage-2 or chainload from 0x1c0000..0x240000.
	ub_ascii="$(dd if="$ub_dev" bs=65536 count=40 2>/dev/null | LC_ALL=C tr '\0' '\n' | LC_ALL=C tr -cd '\40-\176\12')"
	case "$ub_ascii" in
		*"U-Boot 2016.01"*)
			case "$ub_ascii" in
				*"U-Boot 202"[4-9].*|*"M6."[0-9]*"-OPEN"*)
					return 0
					;;
			esac
			v "refusing Syzygy UBI sysupgrade while stock ZTE U-Boot 2016.01 is active in mtd0 (install Syzygy U-Boot first)"
			return 1
			;;
	esac

	return 0
}

zte_tar_root_is_ubi() {
	local img="$1"
	local cmd board_dir rmagic

	[ -f "$img" ] || return 1
	zte_is_sr1010_vendor_pkg "$img" && return 1
	cmd="$(identify_if_gzip "$img")cat"
	board_dir="$($cmd < "$img" 2>/dev/null | tar tf - 2>/dev/null | grep -m 1 '^sysupgrade-.*/$')"
	board_dir="${board_dir%/}"
	[ -n "$board_dir" ] || return 1
	rmagic="$($cmd < "$img" 2>/dev/null | tar xOf - "$board_dir/root" 2>/dev/null | dd bs=4 count=1 2>/dev/null | hexdump -v -n 4 -e '1/1 "%02x"')"
	[ "$rmagic" = "55424923" ]
}

zte_shared_ubi_prepare_overlay() {
	local ubidev="$1"
	local ubivol mnt=/tmp/zte_overlay

	[ -n "$ubidev" ] || return 0
	ubivol="$(zte_find_ubi_vol "$ubidev" rootfs_data)"
	if [ -z "$ubivol" ]; then
		ubimkvol "/dev/$ubidev" -N rootfs_data -m >/dev/null 2>&1 || true
		ubivol="$(zte_find_ubi_vol "$ubidev" rootfs_data)"
	fi
	[ -n "$ubivol" ] || {
		v "failed to create rootfs_data on $ubidev; overlay will be initialized on boot"
		return 0
	}

	mkdir -p "$mnt"
	if ! mount -t ubifs "/dev/$ubivol" "$mnt" 2>/dev/null; then
		v "cannot mount $ubivol for backup restore; overlay will be initialized on boot"
		rmdir "$mnt" 2>/dev/null || true
		return 0
	fi

	rm -rf "$mnt"/* "$mnt"/.[!.]* "$mnt"/..?* 2>/dev/null || true
	[ -n "$UPGRADE_BACKUP" ] && [ -f "$UPGRADE_BACKUP" ] &&
		cp "$UPGRADE_BACKUP" "$mnt/${BACKUP_FILE:-sysupgrade.tgz}"

	sync
	umount "$mnt"
	rmdir "$mnt" 2>/dev/null || true
}

zte_dual_ubi_check_image() {
	local img="$1"
	local board kmtd rmtd rdata gz board_dir kmagic rmagic ksz rsz kpart_sz rpart_sz

	if zte_is_sr1010_vendor_pkg "$img"; then
		v "refusing legacy 0x99999999 vendor image on Syzygy UBI layout"
		return 1
	fi

	kmtd="$(find_mtd_index kernel)"
	rmtd="$(find_mtd_index rootfs)"
	rdata="$(find_mtd_index rootfs_data)"
	if [ -z "$rmtd" ] || [ -z "$rdata" ]; then
		rmtd="$(find_mtd_index ubi)"
		if [ -z "$kmtd" ] || [ -z "$rmtd" ]; then
			v "Syzygy kernel/rootfs/rootfs_data or kernel/ubi MTD partitions not found"
			return 1
		fi
	elif [ -z "$kmtd" ]; then
		v "dual-UBI kernel MTD partition not found"
		return 1
	fi

	zte_dual_ubi_check_bootloader || return 1

	board="$(zte_dual_ubi_norm_board "$(zte_board_name)")"
	nand_do_platform_check "$board" "$img" || return 1

	gz="$(identify_if_gzip "$img")"
	nand_verify_tar_file "$img" "$gz" || {
		v "invalid sysupgrade tar archive"
		return 1
	}

	board_dir="$(tar t${gz}f "$img" 2>/dev/null | grep -m 1 '^sysupgrade-.*/$')"
	board_dir="${board_dir%/}"
	if [ -z "$board_dir" ]; then
		v "sysupgrade tar is missing sysupgrade-<board>/ directory"
		return 1
	fi

	kmagic="$(tar xO${gz}f "$img" "$board_dir/kernel" 2>/dev/null | dd bs=4 count=1 2>/dev/null | hexdump -v -n 4 -e '1/1 "%02x"')"
	if [ "$kmagic" != "d00dfeed" ]; then
		v "invalid FIT magic in $board_dir/kernel (${kmagic:-missing})"
		return 1
	fi

	ksz="$( (tar xO${gz}f "$img" "$board_dir/kernel" | wc -c) 2>/dev/null )"
	[ -n "$ksz" ] && [ "$((ksz))" -ge 4096 ] || {
		v "missing or truncated $board_dir/kernel"
		return 1
	}
	if [ -r "/sys/class/mtd/mtd${kmtd}/size" ]; then
		kpart_sz="$(cat "/sys/class/mtd/mtd${kmtd}/size" 2>/dev/null)"
		if [ -n "$kpart_sz" ] && [ "$((ksz))" -gt "$((kpart_sz))" ]; then
			v "kernel FIT ($ksz bytes) exceeds kernel partition ($kpart_sz bytes)"
			return 1
		fi
	fi

	rmagic="$(tar xO${gz}f "$img" "$board_dir/root" 2>/dev/null | dd bs=4 count=1 2>/dev/null | hexdump -v -n 4 -e '1/1 "%02x"')"
	if [ "$rmagic" != "55424923" ] && [ "$rmagic" != "68737173" ]; then
		v "unsupported rootfs magic in $board_dir/root (${rmagic:-missing}; expected UBI# or hsqs)"
		return 1
	fi

	rsz="$( (tar xO${gz}f "$img" "$board_dir/root" | wc -c) 2>/dev/null )"
	[ -n "$rsz" ] && [ "$((rsz))" -ge 4096 ] || {
		v "missing or truncated $board_dir/root"
		return 1
	}
	if [ -r "/sys/class/mtd/mtd${rmtd}/size" ]; then
		rpart_sz="$(cat "/sys/class/mtd/mtd${rmtd}/size" 2>/dev/null)"
		if [ -n "$rpart_sz" ] && [ "$((rsz))" -gt "$((rpart_sz))" ]; then
			v "rootfs image ($rsz bytes) exceeds rootfs partition ($rpart_sz bytes)"
			return 1
		fi
	fi

	return 0
}

zte_dual_ubi_detach_mtd() {
	local mtd_idx="$1"
	local ubidev d vol blk

	ubidev="$(zte_find_ubi "$mtd_idx")"
	[ -n "$ubidev" ] || return 0

	for d in /sys/class/ubi/${ubidev}_*; do
		[ -r "$d/name" ] || continue
		zte_ubi_mknod "$d" 2>/dev/null || true
		vol="${d##*/}"
		blk="ubiblock${vol#ubi}"
		if [ -e "/dev/$blk" ]; then
			umount -l "/dev/$blk" >/dev/null 2>&1 || true
			ubiblock -r "/dev/$vol" >/dev/null 2>&1 || true
		fi
		umount -l "/dev/$vol" >/dev/null 2>&1 || true
	done

	ubidetach -m "$mtd_idx" >/dev/null 2>&1 || {
		sleep 1
		ubidetach -m "$mtd_idx"
	}
}

zte_dual_ubi_do_upgrade() {
	local img="$1"
	local board kmtd rmtd rdata shared_ubi=0 kdev rdev gz board_dir kmagic rmagic ksz rsz kpart_sz rpart_sz
	local ubidev rvol
	local ktmp="/tmp/dual-ubi-kernel.bin"

	kmtd="$(find_mtd_index kernel)"
	rmtd="$(find_mtd_index rootfs)"
	rdata="$(find_mtd_index rootfs_data)"
	if [ -z "$rmtd" ] || [ -z "$rdata" ]; then
		rmtd="$(find_mtd_index ubi)"
		shared_ubi=1
		if [ -z "$kmtd" ] || [ -z "$rmtd" ]; then
			v "Syzygy kernel/rootfs/rootfs_data or kernel/ubi MTD partitions not found"
			return 1
		fi
	elif [ -z "$kmtd" ]; then
		v "dual-UBI kernel MTD partition not found"
		return 1
	fi

	zte_dual_ubi_check_bootloader || {
		v "flash untouched"
		return 1
	}

	kdev="/dev/mtd${kmtd}"
	rdev="/dev/mtd${rmtd}"
	[ -c "$kdev" ] && [ -c "$rdev" ] || {
		v "MTD character device $kdev or $rdev missing"
		return 1
	}

	board="$(zte_dual_ubi_norm_board "$(zte_board_name)")"
	nand_do_platform_check "$board" "$img" || {
		v "board check failed for $board; flash untouched"
		return 1
	}

	gz="$(identify_if_gzip "$img")"
	nand_verify_tar_file "$img" "$gz" || {
		v "sysupgrade tar integrity check failed; flash untouched"
		return 1
	}

	board_dir="$(tar t${gz}f "$img" 2>/dev/null | grep -m 1 '^sysupgrade-.*/$')"
	board_dir="${board_dir%/}"
	[ -n "$board_dir" ] || {
		v "sysupgrade tar is missing board directory; flash untouched"
		return 1
	}

	# Pre-verify rootfs stream magic & length WITHOUT staging a 60..104 MiB
	# file into /tmp alongside the uploaded sysupgrade.bin (~184 MiB tmpfs
	# limit on 512 MiB ZX279132 boards).
	rmagic="$(tar xO${gz}f "$img" "$board_dir/root" 2>/dev/null | dd bs=4 count=1 2>/dev/null | hexdump -v -n 4 -e '1/1 "%02x"')"
	rsz="$( (tar xO${gz}f "$img" "$board_dir/root" | wc -c) 2>/dev/null )"
	if [ "$rmagic" != "55424923" ] && [ "$rmagic" != "68737173" ]; then
		v "invalid rootfs payload magic (${rmagic:-missing}); flash untouched"
		return 1
	fi
	if [ -z "$rsz" ] || [ "$((rsz))" -lt 4096 ]; then
		v "missing or truncated $board_dir/root; flash untouched"
		return 1
	fi
	if [ -r "/sys/class/mtd/mtd${rmtd}/size" ]; then
		rpart_sz="$(cat "/sys/class/mtd/mtd${rmtd}/size" 2>/dev/null)"
		if [ -n "$rpart_sz" ] && [ "$((rsz))" -gt "$((rpart_sz))" ]; then
			v "rootfs ($rsz bytes) exceeds rootfs partition ($rpart_sz bytes); flash untouched"
			return 1
		fi
	fi

	rm -f "$ktmp"
	if ! tar xO${gz}f "$img" "$board_dir/kernel" > "$ktmp" || [ ! -s "$ktmp" ]; then
		rm -f "$ktmp"
		v "failed to extract $board_dir/kernel; flash untouched"
		return 1
	fi

	kmagic="$(dd if="$ktmp" bs=4 count=1 2>/dev/null | hexdump -v -n 4 -e '1/1 "%02x"')"
	ksz="$(wc -c < "$ktmp" 2>/dev/null)"
	if [ "$kmagic" != "d00dfeed" ] || [ "$((ksz))" -lt 4096 ]; then
		rm -f "$ktmp"
		v "invalid FIT kernel payload; flash untouched"
		return 1
	fi
	if [ -r "/sys/class/mtd/mtd${kmtd}/size" ]; then
		kpart_sz="$(cat "/sys/class/mtd/mtd${kmtd}/size" 2>/dev/null)"
		if [ -n "$kpart_sz" ] && [ "$((ksz))" -gt "$((kpart_sz))" ]; then
			rm -f "$ktmp"
			v "kernel FIT ($ksz bytes) exceeds kernel partition ($kpart_sz bytes); flash untouched"
			return 1
		fi
	fi

	v "Erasing kernel ($kdev)..."
	if ! flash_erase "$kdev" 0 0; then
		rm -f "$ktmp"
		v "failed to erase $kdev (kernel); flash untouched"
		return 1
	fi

	v "Writing FIT kernel to $kdev..."
	if ! nandwrite -p "$kdev" "$ktmp"; then
		rm -f "$ktmp"
		v "failed to write FIT kernel to $kdev"
		return 1
	fi
	rm -f "$ktmp"

	v "Detaching rootfs UBI on mtd${rmtd}..."
	if ! zte_dual_ubi_detach_mtd "$rmtd"; then
		v "failed to detach rootfs UBI on mtd${rmtd}"
		return 1
	fi

	if [ "$rmagic" = "55424923" ]; then
		v "Streaming single-volume UBI# rootfs ($rsz bytes) to $rdev..."
		if ! ( tar xO${gz}f "$img" "$board_dir/root" | ubiformat "$rdev" -S "$((rsz))" -y -f - ); then
			flash_erase "$rdev" 0 0 >/dev/null 2>&1 || true
			if ! ( tar xO${gz}f "$img" "$board_dir/root" | ubiformat "$rdev" -S "$((rsz))" -y -f - ); then
				v "failed to stream ubiformat $rdev with UBI# rootfs"
				return 1
			fi
		fi
		ubiattach -m "$rmtd" >/dev/null 2>&1 || true
		ubidev="$(zte_find_ubi "$rmtd")"
		rvol=""
		[ -n "$ubidev" ] && rvol="$(zte_find_ubi_vol "$ubidev" rootfs)"
		if [ -z "$rvol" ]; then
			v "post-flash verification failed: rootfs UBI volume missing on mtd${rmtd}"
			return 1
		fi
	else
		v "Formatting $rdev and streaming SquashFS volume ($rsz bytes)..."
		if ! ubiformat "$rdev" -y; then
			flash_erase "$rdev" 0 0 >/dev/null 2>&1 || true
			if ! ubiformat "$rdev" -y; then
				v "failed to ubiformat $rdev"
				return 1
			fi
		fi
		ubiattach -m "$rmtd" >/dev/null 2>&1 || true
		ubidev="$(zte_find_ubi "$rmtd")"
		if [ -z "$ubidev" ] || ! ubimkvol "/dev/$ubidev" -N rootfs -s "$((rsz))"; then
			v "failed to create rootfs UBI volume on $rdev"
			return 1
		fi
		rvol="$(zte_find_ubi_vol "$ubidev" rootfs)"
		if [ -z "$rvol" ] || ! ( tar xO${gz}f "$img" "$board_dir/root" | ubiupdatevol "/dev/$rvol" -s "$((rsz))" - ); then
			v "failed to stream SquashFS into rootfs UBI volume on $rdev"
			return 1
		fi
	fi

	sync
	if [ "$shared_ubi" -eq 1 ]; then
		zte_shared_ubi_prepare_overlay "$ubidev"
	else
		zte_ubi_reset_overlay
	fi
}

zte_onu_do_upgrade() {
	local img="$1"
	local mtd_idx mtddev

	mtd_idx="$(find_mtd_index kernel1)"
	[ -n "$mtd_idx" ] || {
		v "kernel1 MTD partition not found"
		return 1
	}

	mtddev="/dev/mtd${mtd_idx}"
	[ -c "$mtddev" ] || {
		v "MTD character device $mtddev not found"
		return 1
	}

	v "Erasing kernel1 ($mtddev)..."
	flash_erase "$mtddev" 0 0 || {
		v "failed to erase $mtddev (kernel1); firmware unchanged"
		return 1
	}

	v "Writing firmware to kernel1 ($mtddev)..."
	nandwrite -p "$mtddev" "$img" || {
		v "failed to write firmware to $mtddev (kernel1)"
		return 1
	}

	sync
	zte_ubi_reset_overlay
}

zte_plugin_reset_overlay() {
	local part mnt=/tmp/zte_overlay

	part=$(find_mtd_part Plugin)
	[ -n "$part" ] || {
		v "Plugin partition not found; the overlay is left in place"
		return 0
	}

	mkdir -p "$mnt"
	mount -t jffs2 "$part" "$mnt" || {
		v "cannot mount the Plugin partition; the overlay is left in place"
		rmdir "$mnt"
		return 0
	}

	rm -rf "$mnt/.lede"
	mkdir "$mnt/.lede"
	[ -n "$UPGRADE_BACKUP" ] && [ -f "$UPGRADE_BACKUP" ] &&
		cp "$UPGRADE_BACKUP" "$mnt/.lede/${BACKUP_FILE:-sysupgrade.tgz}"

	sync
	umount "$mnt"
	rmdir "$mnt"
}

zte_mtd_is_writeable() {
	local idx="$1" flags
	[ -n "$idx" ] && [ -r "/sys/class/mtd/mtd${idx}/flags" ] || return 1
	flags="$(cat "/sys/class/mtd/mtd${idx}/flags" 2>/dev/null)"
	[ -n "$flags" ] && [ $(( flags & 0x400 )) -ne 0 ]
}

# ZXEN G100S-17N3 has a 16 MiB kernel partition but a 15 MiB boot window.
# This profile only supports the 464 MiB shared UBI layout (compat 2.0).
zte_g100s_check_image() {
	local img="$1" kmtd umtd gz size compat
	local dir=sysupgrade-zte_g100s-17n3

	kmtd="$(find_mtd_index kernel)"
	umtd="$(find_mtd_index ubi)"
	if ! zte_mtd_is_writeable "$kmtd" || ! zte_mtd_is_writeable "$umtd" ||
	   ! grep -q "^mtd${kmtd}: 01000000 " /proc/mtd ||
	   ! grep -q "^mtd${umtd}: 1d000000 " /proc/mtd ||
	   [ -n "$(find_mtd_index rescue)" ]; then
		v "G100S: expected writable 16 MiB kernel and 464 MiB UBI partitions"
		return 1
	fi

	nand_do_platform_check zte,g100s-17n3 "$img" || return 1
	gz="$(identify_if_gzip "$img")"
	if [ "$(identify_tar "$img" "$dir/kernel" "$gz")" != fit ] ||
	   [ "$(identify_tar "$img" "$dir/root" "$gz")" != squashfs ]; then
		v "G100S: expected a sysupgrade tar with FIT kernel and SquashFS root"
		return 1
	fi
	size="$(tar xO${gz}f "$img" "$dir/kernel" | wc -c)"
	if [ "$size" -le 0 ] || [ "$size" -gt 15728640 ]; then
		v "G100S: kernel exceeds the 15 MiB U-Boot read window"
		return 1
	fi
	compat="$(fwtool -q -i - "$img" | jsonfilter -e '@.compat_version')"
	[ "$compat" = 2.0 ] || {
		v "G100S: expected compat_version 2.0"
		return 1
	}
}

zte_g100s_umount_ubi() {
	local mp dev
	for mp in /ext_overlay /overlay /mnt/overlay /mnt/rom /rom; do
		if grep -qs " ${mp} " /proc/mounts 2>/dev/null; then
			mount -o remount,ro "$mp" 2>/dev/null || true
			umount "$mp" 2>/dev/null || umount -f "$mp" 2>/dev/null || umount -l "$mp" 2>/dev/null || true
		fi
	done
	for dev in /dev/ubiblock0_* /dev/ubi0_*; do
		[ -e "$dev" ] || continue
		if grep -qs "^${dev} " /proc/mounts 2>/dev/null; then
			umount "$dev" 2>/dev/null || umount -f "$dev" 2>/dev/null || umount -l "$dev" 2>/dev/null || true
		fi
	done
}

zte_g100s_rm_vol_retry() {
	local ubidev="$1"
	local volname="$2"
	local vol blk i

	for i in 1 2 3 4 5; do
		vol="$(zte_find_ubi_vol "$ubidev" "$volname")"
		[ -n "$vol" ] || return 0
		blk="ubiblock${vol#ubi}"
		zte_g100s_umount_ubi
		if [ -e "/dev/$blk" ]; then
			umount "/dev/$blk" 2>/dev/null || umount -f "/dev/$blk" 2>/dev/null || true
			ubiblock -r "/dev/$vol" 2>/dev/null || true
		fi
		umount "/dev/$vol" 2>/dev/null || umount -f "/dev/$vol" 2>/dev/null || true
		if ubirmvol "/dev/$ubidev" -N "$volname" 2>/dev/null; then
			return 0
		fi
		sync
		sleep 1
	done

	[ -z "$(zte_find_ubi_vol "$ubidev" "$volname")" ]
}

# Two-stage sysupgrade for G100S-17N3 / G100P-17N3 (16 MiB raw SPI-NAND kernel on
# mtd7 + 464 MiB UBI on mtd8). Never erases mtd7 until UBI update succeeds:
#   1) Validate tar, FIT kernel (<= 15 MiB), and squashfs rootfs in RAM first.
#   2) Cleanly release UBI mounts/ubiblock and recreate rootfs + rootfs_data.
#      If removing rootfs_data fails (EBUSY), abort BEFORE touching rootfs or mtd7.
#   3) Flash ubi0:rootfs + restore backup (if any) and sync.
#   4) ONLY AFTER UBI succeeds, flash mtd7 with bad-block-safe flash_erase +
#      nandwrite -p and verify SHA-256 readback via nanddump.
zte_g100s_do_upgrade() {
	local img="$1"
	local kmtd umtd kdev cmd board_dir ktmp="/tmp/g100s-kernel.fit"
	local ksz ksha rsha rootfs_sz rootfs_type ubidev rootvol

	export SAVE_LOG=0

	kmtd="$(find_mtd_index kernel)"
	umtd="$(find_mtd_index ubi)"
	if [ -z "$kmtd" ] || [ -z "$umtd" ]; then
		v "G100S-17N3: missing kernel or ubi MTD partition; flash untouched"
		return 1
	fi
	kdev="/dev/mtd${kmtd}"
	[ -c "$kdev" ] || {
		v "G100S-17N3: MTD character device $kdev not found; flash untouched"
		return 1
	}

	cmd="$(identify_if_gzip "$img")cat"
	zte_g100s_check_image "$img" || {
		v "G100S-17N3: sysupgrade tar integrity check failed; flash untouched"
		return 1
	}

	board_dir="$($cmd < "$img" | tar tf - 2>/dev/null | grep -m 1 "^sysupgrade-zte_g100s-17n3/$")"
	board_dir="${board_dir%/}"
	[ -n "$board_dir" ] || {
		v "G100S-17N3: missing sysupgrade-zte_g100s-17n3/ directory; flash untouched"
		return 1
	}

	rootfs_sz="$( ($cmd < "$img" | tar xOf - "$board_dir/root" | wc -c) 2>/dev/null )"
	rootfs_type="$(identify_tar "$img" "$board_dir/root" "$(identify_if_gzip "$img")")"
	case "$rootfs_sz" in
		""|*[!0-9]*) rootfs_sz=0 ;;
	esac
	if [ "$rootfs_sz" -le 0 ] || [ "$rootfs_type" != "squashfs" ]; then
		v "G100S-17N3: invalid rootfs (size=$rootfs_sz type=${rootfs_type:-none}); flash untouched"
		return 1
	fi

	rm -f "$ktmp"
	if ! $cmd < "$img" | tar xOf - "$board_dir/kernel" > "$ktmp" || [ ! -s "$ktmp" ]; then
		rm -f "$ktmp"
		v "G100S-17N3: failed to extract kernel FIT; flash untouched"
		return 1
	fi

	if [ "$(identify_magic_long "$(get_magic_long "$ktmp")")" != "fit" ]; then
		rm -f "$ktmp"
		v "G100S-17N3: extracted kernel is not a valid FIT image; flash untouched"
		return 1
	fi

	ksz="$(wc -c < "$ktmp" 2>/dev/null)"
	case "$ksz" in
		""|*[!0-9]*) ksz=0 ;;
	esac
	if [ "$ksz" -le 0 ] || [ "$ksz" -gt 15728640 ]; then
		rm -f "$ktmp"
		v "G100S-17N3: kernel FIT size ($ksz B) exceeds 15 MiB U-Boot read window; flash untouched"
		return 1
	fi
	ksha="$(sha256sum "$ktmp" | awk '{print $1}')"
	[ "${#ksha}" -eq 64 ] || return 1

	sync
	zte_g100s_umount_ubi

	ubidev="$(zte_find_ubi "$umtd")"
	if [ -z "$ubidev" ]; then
		ubiattach -m "$umtd" >/dev/null 2>&1 || true
		ubidev="$(zte_find_ubi "$umtd")"
	fi
	[ -n "$ubidev" ] || {
		rm -f "$ktmp"
		v "G100S-17N3: cannot locate UBI device for mtd${umtd}; mtd7 kernel untouched"
		return 1
	}

	v "G100S-17N3: releasing old UBI volumes on /dev/${ubidev} (mtd7 untouched)..."
	if ! zte_g100s_rm_vol_retry "$ubidev" rootfs_data; then
		rm -f "$ktmp"
		v "G100S-17N3: rootfs_data still busy after retries; aborting safely with mtd7 and rootfs UNTOUCHED!"
		return 1
	fi
	if ! zte_g100s_rm_vol_retry "$ubidev" rootfs; then
		rm -f "$ktmp"
		ubimkvol "/dev/$ubidev" -N rootfs_data -m >/dev/null 2>&1 || true
		v "G100S-17N3: rootfs still busy after retries; kernel untouched"
		return 1
	fi

	v "G100S-17N3: creating UBI rootfs (${rootfs_sz} B) and rootfs_data..."
	if ! ubimkvol "/dev/$ubidev" -N rootfs -s "$rootfs_sz"; then
		rm -f "$ktmp"
		v "G100S-17N3: ubimkvol rootfs failed; mtd7 untouched"
		return 1
	fi
	if ! ubimkvol "/dev/$ubidev" -N rootfs_data -m; then
		rm -f "$ktmp"
		v "G100S-17N3: ubimkvol rootfs_data failed; mtd7 untouched"
		return 1
	fi

	rootvol="$(zte_find_ubi_vol "$ubidev" rootfs)"
	[ -n "$rootvol" ] || {
		rm -f "$ktmp"
		v "G100S-17N3: cannot find newly created rootfs volume"
		return 1
	}

	v "G100S-17N3: writing squashfs rootfs to /dev/${rootvol}..."
	if ! $cmd < "$img" | tar xOf - "$board_dir/root" | ubiupdatevol "/dev/$rootvol" -s "$rootfs_sz" -; then
		rm -f "$ktmp"
		v "G100S-17N3: ubiupdatevol /dev/${rootvol} failed; mtd7 untouched"
		return 1
	fi

	CI_UBIPART="ubi"
	CI_ROOTPART="rootfs"
	if [ -f /tmp/sysupgrade.tgz ]; then
		v "G100S-17N3: restoring saved configuration to rootfs_data..."
		nand_restore_config /tmp/sysupgrade.tgz || v "G100S-17N3: warning: config restore failed, continuing clean boot"
	fi
	sync

	v "G100S-17N3: erasing kernel partition ${kdev}..."
	if ! flash_erase "$kdev" 0 0; then
		rm -f "$ktmp"
		v "G100S-17N3: flash_erase ${kdev} failed"
		return 1
	fi

	v "G100S-17N3: writing FIT kernel (${ksz} B) to ${kdev}..."
	if ! nandwrite -p "$kdev" "$ktmp"; then
		rm -f "$ktmp"
		v "G100S-17N3: nandwrite ${kdev} failed"
		return 1
	fi
	sync

	rsha="$(nanddump -q --bb=skipbad "$kdev" | head -c "$ksz" | sha256sum | awk '{print $1}')"
	rm -f "$ktmp"
	if [ "$rsha" != "$ksha" ]; then
		v "G100S-17N3: CRITICAL kernel readback SHA-256 mismatch (got=${rsha} exp=${ksha})!"
		return 1
	fi

	v "G100S-17N3: sysupgrade verified OK (kernel sha256=${ksha})"
	sync
	umount -a 2>/dev/null || true
	reboot -f
	return 0
}

zte_pure_ubi_check_image() {
	local img="$1"
	local ubi gz board_dir kmagic ksz rtype rsz part_sz

	if zte_is_sr1010_vendor_pkg "$img"; then
		v "refusing legacy 0x99999999 vendor image on pure-UBI layout"
		return 1
	fi

	if zte_tar_root_is_ubi "$img"; then
		v "refusing raw UBI# rootfs tar on pure-UBI layout"
		return 1
	fi

	ubi="$(find_mtd_index ubi)"
	if [ -z "$ubi" ] || ! zte_mtd_is_writeable "$ubi"; then
		v "flash upgrade disabled: ubi MTD partition missing or read-only"
		return 1
	fi

	CI_KERNPART="kernel"
	CI_UBIPART="ubi"
	CI_ROOTPART="rootfs"
	nand_do_platform_check "$(zte_board_name)" "$img" || return 1

	gz="$(identify_if_gzip "$img")"
	nand_verify_tar_file "$img" "$gz" || {
		v "pure-UBI layout requires a valid sysupgrade tar archive (raw FIT/initramfs refused)"
		return 1
	}

	board_dir="$(tar t${gz}f "$img" 2>/dev/null | grep -m 1 '^sysupgrade-.*/$')"
	board_dir="${board_dir%/}"
	if [ -z "$board_dir" ]; then
		v "sysupgrade tar is missing sysupgrade-<board>/ directory"
		return 1
	fi

	kmagic="$(get_magic_long_tar "$img" "$board_dir/kernel" "$gz")"
	if [ "$kmagic" != "d00dfeed" ]; then
		v "invalid FIT magic in $board_dir/kernel (${kmagic:-missing})"
		return 1
	fi

	ksz="$( (tar xO${gz}f "$img" "$board_dir/kernel" | wc -c) 2>/dev/null )"
	[ -n "$ksz" ] && [ "$((ksz))" -ge 4096 ] || {
		v "missing or truncated $board_dir/kernel"
		return 1
	}

	rtype="$(identify_tar "$img" "$board_dir/root" "$gz")"
	rsz="$( (tar xO${gz}f "$img" "$board_dir/root" | wc -c) 2>/dev/null )"
	if [ -z "$rsz" ] || [ "$((rsz))" -lt 4096 ] || \
	   [ "$rtype" != "squashfs" -a "$rtype" != "ubifs" ]; then
		v "sysupgrade tar is missing a valid rootfs image in $board_dir/root (type=${rtype:-none})"
		return 1
	fi

	if [ -r "/sys/class/mtd/mtd${ubi}/size" ]; then
		part_sz="$(cat "/sys/class/mtd/mtd${ubi}/size" 2>/dev/null)"
		if [ -n "$part_sz" ] && [ "$((part_sz))" -gt 8388608 ] && \
		   [ "$((ksz + rsz))" -gt "$((part_sz - 8388608))" ]; then
			v "combined kernel+rootfs ($((ksz + rsz)) bytes) exceeds safe pure-UBI budget ($((part_sz - 8388608)) bytes)"
			return 1
		fi
	fi

	return 0
}

platform_check_image() {
	local k1 k ubi rfs rdata
	case "$(zte_board_name)" in
		zte,g100s-17n3|zte,zxen-g100s-17n3)
			zte_g100s_check_image "$1"
			;;
		zte,zx279133-sr1010)
			zte-fwslot check "$1"
			;;
		zte,zx279133-sr7420)
			zte-fwslot check "$1" || return 1
			if ! zte-fwslot slot >/dev/null 2>&1; then
				v "warning: the running firmware slot cannot be determined; sysupgrade will assume slot 1 when flashing"
			fi
			;;
		zte,zx279133-sr1010-max)
			zte_sr1010_max_check_image "$1"
			;;
		*)
			k1="$(find_mtd_index kernel1)"
			ubi="$(find_mtd_index ubi)"
			rfs="$(find_mtd_index rootfs)"
			rdata="$(find_mtd_index rootfs_data)"
			if [ -n "$k1" ]; then
				if ! zte_mtd_is_writeable "$k1"; then
					v "flash upgrade disabled: kernel1 (mtd${k1}) is read-only"
					return 1
				fi
				if zte_is_sr1010_vendor_pkg "$1" || [ -z "$ubi" ]; then
					zte_onu_check_image "$1"
				else
					if ! zte_mtd_is_writeable "$ubi"; then
						v "flash upgrade disabled: ubi (mtd${ubi}) is read-only"
						return 1
					fi
					zte_zxboot_ubi_check_image "$1"
				fi
			elif [ -n "$(find_mtd_index kernel)" ] && [ -n "$ubi" ]; then
				k="$(find_mtd_index kernel)"
				if ! zte_mtd_is_writeable "$k" || ! zte_mtd_is_writeable "$ubi"; then
					v "flash upgrade disabled: target MTD partition is read-only"
					return 1
				fi
				if zte_tar_root_is_ubi "$1"; then
					zte_dual_ubi_check_image "$1"
				else
					CI_KERNPART="kernel"
					CI_UBIPART="ubi"
					nand_do_platform_check "$(zte_board_name)" "$1"
				fi
			elif [ -n "$(find_mtd_index kernel)" ] && [ -n "$rfs" ] && [ -n "$rdata" ]; then
				k="$(find_mtd_index kernel)"
				if ! zte_mtd_is_writeable "$k" || ! zte_mtd_is_writeable "$rfs" || \
				   ! zte_mtd_is_writeable "$rdata"; then
					v "flash upgrade disabled: target MTD partition is read-only"
					return 1
				fi
				zte_dual_ubi_check_image "$1"
			elif [ -n "$ubi" ] && [ -n "$(zte_find_ubi "$ubi")" ] && \
			     [ -n "$(zte_find_ubi_vol "$(zte_find_ubi "$ubi")" kernel)" ]; then
				zte_pure_ubi_check_image "$1"
			elif command -v zte-fwslot >/dev/null 2>&1; then
				zte-fwslot check "$1"
			else
				v "unsupported ZTE board layout (no kernel1, kernel+ubi, kernel+rootfs+rootfs_data, unified ubi, or zte-fwslot)"
				return 1
			fi
			;;
	esac
}

platform_do_upgrade() {
	local k1 k ubi rfs rdata
	case "$(zte_board_name)" in
		zte,g100s-17n3|zte,zxen-g100s-17n3)
			zte_g100s_do_upgrade "$1"
			;;
		zte,zx279133-sr1010)
			zte-fwslot flash "$1" || {
				v "firmware flash failed; the running slot is unchanged"
				return 1
			}
			zte_plugin_reset_overlay
			;;
		zte,zx279133-sr7420)
			# One vendor-format file, consumed by both the vendor
			# fw_flashing (from slot A) and sysupgrade (here).  The
			# running slot is rewritten in place; zte-fwslot erases
			# the version header block first, so a failure or power
			# cut leaves slot B invalid and cspboot boots A.
			zte-fwslot check "$1" || {
				v "SR7420 image verification failed; flash untouched"
				return 1
			}
			v "Flashing the SR7420 running firmware slot..."
			if zte-fwslot slot >/dev/null 2>&1; then
				zte-fwslot flash-current "$1" || {
					v "SR7420 slot write failed; if the write had started, the slot header was invalidated and the other firmware slot boots instead"
					return 1
				}
			else
				v "Running slot unknown; assuming slot 1 (B), the slot our firmware is installed in"
				zte-fwslot -s 1 flash-current "$1" || {
					v "SR7420 slot write failed; if the write had started, the slot header was invalidated and the other firmware slot boots instead"
					return 1
				}
			fi
			v "The new image is on trial: the preinit guard falls back to the other slot on the next reset unless the boot is confirmed after the system is up."
			sync
			;;
		zte,zx279133-sr1010-max)
			zte_sr1010_max_do_upgrade "$1"
			;;
		*)
			k1="$(find_mtd_index kernel1)"
			ubi="$(find_mtd_index ubi)"
			rfs="$(find_mtd_index rootfs)"
			rdata="$(find_mtd_index rootfs_data)"
			if [ -n "$k1" ]; then
				if ! zte_mtd_is_writeable "$k1"; then
					v "flash upgrade disabled: kernel1 (mtd${k1}) is read-only"
					return 1
				fi
				if zte_is_sr1010_vendor_pkg "$1" || [ -z "$ubi" ]; then
					zte_onu_do_upgrade "$1" || {
						v "ZTE ONU kernel1 firmware flash failed"
						return 1
					}
				else
					if ! zte_mtd_is_writeable "$ubi"; then
						v "flash upgrade disabled: ubi (mtd${ubi}) is read-only"
						return 1
					fi
					zte_zxboot_ubi_do_upgrade "$1" || {
						v "ZTE ONU kernel1+UBI firmware flash failed"
						return 1
					}
				fi
			elif [ -n "$(find_mtd_index kernel)" ] && [ -n "$ubi" ]; then
				k="$(find_mtd_index kernel)"
				if ! zte_mtd_is_writeable "$k" || ! zte_mtd_is_writeable "$ubi"; then
					v "flash upgrade disabled: target MTD partition is read-only"
					return 1
				fi
				if zte_tar_root_is_ubi "$1"; then
					zte_dual_ubi_do_upgrade "$1" || {
						v "ZTE Syzygy single-UBI firmware flash failed"
						return 1
					}
				else
					CI_KERNPART="kernel"
					CI_UBIPART="ubi"
					nand_do_upgrade "$1"
				fi
			elif [ -n "$(find_mtd_index kernel)" ] && [ -n "$rfs" ] && [ -n "$rdata" ]; then
				k="$(find_mtd_index kernel)"
				if ! zte_mtd_is_writeable "$k" || ! zte_mtd_is_writeable "$rfs" || \
				   ! zte_mtd_is_writeable "$rdata"; then
					v "flash upgrade disabled: target MTD partition is read-only"
					return 1
				fi
				zte_dual_ubi_do_upgrade "$1" || {
					v "ZTE dual-UBI firmware flash failed"
					return 1
				}
			elif [ -n "$ubi" ] && [ -n "$(zte_find_ubi "$ubi")" ] && \
			     [ -n "$(zte_find_ubi_vol "$(zte_find_ubi "$ubi")" kernel)" ]; then
				if ! zte_mtd_is_writeable "$ubi"; then
					v "flash upgrade disabled: ubi (mtd${ubi}) is read-only"
					return 1
				fi
				CI_KERNPART="kernel"
				CI_UBIPART="ubi"
				CI_ROOTPART="rootfs"
				nand_do_upgrade "$1"
			elif command -v zte-fwslot >/dev/null 2>&1; then
				zte-fwslot flash "$1" || {
					v "firmware flash failed; the running slot is unchanged"
					return 1
				}
				zte_plugin_reset_overlay
			else
				v "unsupported ZTE board layout"
				return 1
			fi
			;;
	esac
}
