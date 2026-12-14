# SPDX-License-Identifier: GPL-2.0-only
#
# Skyworth SK-D849N CU (China Unicom GPON/XG-PON ONU, HW 133s, vid=2/TDY09):
# ZX279133, 512 MiB DDR, 256 MiB SPI-NAND (22 MiB raw FIT kernel + 224 MiB
# dynamic UBI), 1x 2.5G RTL8221B-VB-CG (@ MDIO1 PHY5) + 3x 1G + dual USB.
# Optical BOSA calibration (GN28L95 / UX3361) is loaded automatically from
# the read-only JFFS2 "wlan" / "parameter tags" partitions by zte-pon-calibrate.

define Device/skyworth_sk-d849n-cu
  $(Device/zte-xgpon-onu-nand-ubi)
  DEVICE_VENDOR := Skyworth
  DEVICE_MODEL := SK-D849N CU
  DEVICE_DTS := zx279133-skyworth-d849n-cu
  KERNEL_SIZE := 22528k
  SUPPORTED_DEVICES += skyworth,sk-d849n-cu
endef
TARGET_DEVICES += skyworth_sk-d849n-cu
