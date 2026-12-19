# SPDX-License-Identifier: GPL-2.0-only
#
# STAR (Fujian Star-net) SG651H: ZX279133, 512 MiB DDR, 256 MiB SPI-NAND.
# Based on the extracted OEM DTB (board_info SG651 V1.2, id 0x80008,
# U-Boot V1.0.5 20260831).
#
# Flash layout (provisional, RAM-boot only until hardware-verified):
# 12 MiB FIT kernel slot reclaiming OEM kernel0+kernel1 @ 0x00200000 while
# preserving OEM usercfg (9 MiB RO @ 0x00e00000); 224 MiB shared dynamic UBI
# concatenated around the read-only OEM parameter-tags partition.
# 1x 2.5G Motorcomm YT8821 (MDIO1 PHY5) + 3x 1G internal GE PHYs,
# UX3361 optical BOSA.  No Wi-Fi package is added: the OEM DTB has no
# verified PCIe/caldata identity for this board.

define Device/star_sg651h
  $(Device/zte-xgpon-onu-nand-ubi)
  DEVICE_VENDOR := STAR
  DEVICE_MODEL := SG651H
  DEVICE_DTS := zx279133-star-sg651h
  KERNEL_SIZE := 12288k
  SUPPORTED_DEVICES += star,sg651h
  # Hardware verification pending (U-Boot FIT format, /proc/mtd, YT8821, PON).
  IMAGES :=
  ARTIFACTS :=
endef
TARGET_DEVICES += star_sg651h
