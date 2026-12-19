# SPDX-License-Identifier: GPL-2.0-only
#
# ZTE ZXHN G7615V2 (China Unicom FTTR Wi-Fi 6 master gateway, HW V2.0, vid=77):
#  - ZX279133 (133s, dual Cortex-A53), 512 MiB DDR (dedicated 32 MiB Wi-Fi
#    WOE offload @ 0x93000000),
#    256 MiB SPI-NAND (16 MiB raw FIT kernel @ 0x01700000 + 216 MiB shared
#    dynamic UBI @ 0x02700000, preserving u-boot/others/parameter tags/wlan/
#    usercfg/preplugin and the top 1 MiB SPI-NAND BBT region read-only).
#  - 1x 2.5G RTL8226B/RTL8221B (C45 @ MDIO0 PHY1, reset gpio1.0) attached via
#    ZX279201 companion switch (SSP0 spi-cpha + 10GBASE-R UNI57 PPU zfp-x2g5
#    offload; alternate ZX279051 BOM uses ethernet-phy-id0000.84b9) + 3x 1G +
#    dual USB.
#  - Upstream adaptive XG-PON/GPON/XGS-PON/1G-EPON/10G-EPON interface on SoC
#    I2C0 pads (gpio0.7/0.8), with multi-BOSA calibration (1028B
#    bob_GN28L96_gpon.bin for GN28L97, plus UX336x/GN28L95/EEPROM auto-probe)
#    loaded automatically from "parameter tags" / "wlan" / "usercfg" by
#    zte-pon-calibrate.
#  - MediaTek MT7916 DBDC Wi-Fi 6 (dual PCIe HIF 0x7906 + 0x790a, 4 KiB JFFS2
#    0x7916 caldata in "wlan") via OpenWrt native mac80211/mt76 (kmod-mt7915e).

define Device/zte_g7615v2
  $(Device/zte-xgpon-onu-nand-ubi)
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN G7615V2
  DEVICE_DTS := zx279133-zte-g7615v2
  KERNEL_SIZE := 16384k
  DEVICE_PACKAGES += \
	kmod-zte-zx279201 \
	kmod-mt7915e \
	kmod-mt7916-firmware \
	wpad-openssl \
	zte-wlan-caldata \
	zte-fttrd \
	zte-meshd \
	luci-app-zte-fttr \
	luci-app-zte-mesh
  SUPPORTED_DEVICES := zte,g7615v2 zte,zxhn-g7615v2
endef
TARGET_DEVICES += zte_g7615v2
