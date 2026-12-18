# SPDX-License-Identifier: GPL-2.0-only
#
# ZTE ZXHN F7015MV3 (China Mobile non-Wi-Fi 10G PON ONU, HW V3.0, vid=2):
#  - ZX279133 (133s, dual Cortex-A53), 512 MiB DDR (no Wi-Fi / no WOE carveout),
#    256 MiB SkyHigh SPI-NAND (16 MiB raw FIT kernel @ 0x01700000 + 216 MiB
#    shared dynamic UBI @ 0x02700000, preserving u-boot/others/parameter tags/
#    wlan/usercfg/middle and top 1 MiB SPI-NAND BBT region read-only).
#  - 1x 2.5G RTL8226B (C45 @ MDIO0 PHY1) + 3x 1G + 1x USB 2.0 + 1x USB 3.0.
#  - Upstream adaptive XG-PON/GPON/XGS-PON/1G-EPON/10G-EPON interface on SoC
#    I2C1 (gpio0.9/0.10), GN28L97 / multi-BOSA auto-calibration from
#    "parameter tags" / "usercfg".

define Device/zte_f7015mv3
  $(Device/zte-xgpon-onu-nand-ubi)
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN F7015MV3
  DEVICE_DTS := zx279133-zte-f7015mv3
  KERNEL_SIZE := 16384k
  SUPPORTED_DEVICES := zte,f7015mv3 zte,zxhn-f7015mv3
endef
TARGET_DEVICES += zte_f7015mv3
