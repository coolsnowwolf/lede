# SPDX-License-Identifier: GPL-2.0-only
#
# Skyworth SK-D840L (China Telecom non-Wi-Fi 10G PON ONU, HW 133s, vid=5/TDY0A):
# ZX279133, 512 MiB DDR, 256 MiB SPI-NAND (Winbond W25N02KV, JEDEC ef aa 22),
# 1x 2.5G RTL8221B-VB-CG (C45 @ MDIO1 PHY5) + 3x 1G + dual USB. Same 22 MiB raw
# FIT `kernel` slot (kernel0+kernel1+usercfg merged) and 224 MiB dynamic UBI
# (rootfs0/1+awifi+framework0/1+apps merged) plan as the SK-D849N CU; `others`,
# `wlan` and `parameter tags` stay read-only at their stock offsets for region
# code, MAC, sismac and UX3361 BOSA calibration (zte-pon-calibrate reads them
# read-only). No Wi-Fi radio (`wifi=nowifi`): PCIe0/1 and WOE stay disabled.

define Device/skyworth_sk-d840l
  $(Device/zte-xgpon-onu-nand-ubi)
  DEVICE_VENDOR := Skyworth
  DEVICE_MODEL := SK-D840L
  DEVICE_DTS := zx279133-skyworth-sk-d840l
  KERNEL_SIZE := 22528k
  SUPPORTED_DEVICES += skyworth,sk-d840l
endef
TARGET_DEVICES += skyworth_sk-d840l
