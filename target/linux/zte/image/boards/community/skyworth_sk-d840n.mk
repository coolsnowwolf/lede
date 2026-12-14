# SPDX-License-Identifier: GPL-2.0-only
#
# Skyworth SK-D840N (China Mobile non-Wi-Fi 10G PON ONU, HW V2.0, vid=5/TDY0A):
#  - ZX279133 (dual Cortex-A53), 512 MiB DDR, 256 MiB SPI-NAND (GD5F2GM7UExxG)
#  - Stock `zxboot` (U-Boot 2021.01-svn308776) boots pure-FIT `kernel1`
#    (32 MiB @ 0x02200000) using `#conf@133` with zero U-Boot env changes,
#    paired with a 196 MiB concatenated dynamic UBI (`ubiconcat0` + `ubiconcat1`).
#  - 1x 2.5G RTL8226/RTL8221B (C45 @ MDIO1 PHY5) + 3x 1G + dual USB 3.1 (no Wi-Fi).
#  - Adaptive XG-PON/GPON/XGS-PON/1G-EPON/10G-EPON optical interface on &pon_i2c
#    (gpio0.7/0.8), with multi-BOSA calibration (UX3361/UX3360/GN28L95/GN28L96/
#    GN28L97 + EEPROM auto-probe) loaded automatically from the preserved
#    read-only "wlan" / "usercfg" / "parameter tags" JFFS2 partitions.

define Device/skyworth_sk-d840n
  $(Device/zte-xgpon-onu-zxboot-ubi)
  DEVICE_VENDOR := Skyworth
  DEVICE_MODEL := SK-D840N
  DEVICE_DTS := zx279133-skyworth-sk-d840n
  DEVICE_DTS_CONFIG := conf@133
  SUPPORTED_DEVICES := skyworth,sk-d840n
endef
TARGET_DEVICES += skyworth_sk-d840n
