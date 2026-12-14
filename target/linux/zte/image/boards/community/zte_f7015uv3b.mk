# SPDX-License-Identifier: GPL-2.0-only
#
# ZTE ZXHN F7015UV3b (China Unicom non-Wi-Fi 10G PON ONU, HW V3.0, vid=80):
#  - ZX279133 (133s, dual Cortex-A53), 512 MiB DDR (uniform 32 MiB PON NPU
#    SE-DDR @ 0x91000000; no Wi-Fi hardware so no WOE carveout is needed),
#    256 MiB SPI-NAND (16 MiB raw FIT kernel @ 0x01700000 + 216 MiB shared
#    dynamic UBI @ 0x02700000, preserving u-boot/others/parameter tags/wlan/
#    usercfg/preplugin and the top 1 MiB SPI-NAND BBT region read-only).
#  - 1x 2.5G RTL8221B/RTL8226B (C45 @ MDIO0 PHY1; alternate ZX279051 batch uses
#    ethernet-phy-id0000.84b9) + 3x 1G + dual USB.
#  - Upstream adaptive XG-PON/GPON/XGS-PON/1G-EPON/10G-EPON interface on SoC
#    I2C1 pads (gpio0.9/0.10), with multi-BOSA calibration (1028B
#    bob_GN28L96_gpon.bin for GN28L97, plus UX336x/GN28L95/EEPROM auto-probe)
#    loaded automatically from "parameter tags" / "wlan" / "usercfg" by
#    zte-pon-calibrate.

define Device/zte_f7015uv3b
  $(Device/zte-xgpon-onu-nand-ubi)
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN F7015UV3b
  DEVICE_DTS := zx279133-zte-f7015uv3b
  KERNEL_SIZE := 16384k
  SUPPORTED_DEVICES := zte,f7015uv3b zte,zxhn-f7015uv3b zte,f7015uv3
endef
TARGET_DEVICES += zte_f7015uv3b
