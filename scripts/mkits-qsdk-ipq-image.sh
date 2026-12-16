#!/usr/bin/env bash
#
# Licensed under the terms of the GNU GPL License version 2 or later.
# Author: Piotr Dymacz <pepe2k@gmail.com>, based on mkits.sh.
#
# Qualcomm SDK (QSDK) sysupgrade compatible images for IPQ40xx, IPQ806x
# and IPQ807x use FIT format together with 'dumpimage' tool from U-Boot
# for verifying and extracting them. Based on 'images' sections names,
# corresponding mtd partitions are flashed.
# This is a simple script for generating FIT images tree source files,
# compatible with the QSDK sysupgrade format. Resulting images can be
# used for initial (factory -> OpenWrt) installation and would work
# both in CLI and GUI. The script is also universal in a way it allows
# to include as many sections as needed.
#

usage() {
	echo "Usage: `basename $0` output [device.bootscript] img0_name img0_file [[img1_name img1_file] ...]"
	exit 1
}

# We need at least 3 arguments
[ "$#" -lt 3 ] && usage

# Target output file
OUTPUT="$1"; shift

# A factory boot script precedes the firmware name/file pairs.
bootscript=
if [[ "$1" == *.bootscript ]]; then
	[ -f "$1" ] || usage
	bootscript="$1"; shift
fi
(( $# >= 2 && $# % 2 == 0 )) || usage

# Create a default, fully populated DTS file
echo "\
/dts-v1/;

/ {
	description = \"OpenWrt factory image\";
	#address-cells = <1>;

	images {" > "${OUTPUT}"

emit_image() {
	local name="$1" file="$2" type="$3"

	[ -f "$file" ] || usage
	echo \
"		${name} {
			description = \"${name}\";
			data = /incbin/(\"${file}\");
			type = \"${type}\";
			arch = \"ARM\";
			compression = \"none\";
			hash@1 {
				algo = \"crc32\";
			};
		};" >> "${OUTPUT}"
}

if [ -n "$bootscript" ]; then
	emit_image script "$bootscript" script
fi

while [ "$#" -gt 0 ]; do
	emit_image "$1" "$2" Firmware
	shift 2
done

echo \
"	};
};" >> "${OUTPUT}"
