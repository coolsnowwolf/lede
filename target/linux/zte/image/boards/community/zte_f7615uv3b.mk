# SPDX-License-Identifier: GPL-2.0-only
#
# ZTE ZXHN F7615UV3b (China Unicom FTTR Wi-Fi 6 master gateway, HW V3.0, vid=63):
#  - ZX279133 (133s, dual Cortex-A53), 512 MiB DDR (uniform 32 MiB PON NPU
#    SE-DDR @ 0x91000000 + dedicated 32 MiB Wi-Fi WOE offload @ 0x93000000),
#    256 MiB SPI-NAND (16 MiB raw FIT kernel @ 0x01700000 + 216 MiB shared
#    dynamic UBI @ 0x02700000, preserving u-boot/others/parameter tags/wlan/
#    usercfg/preplugin and the top 1 MiB SPI-NAND BBT region read-only).
#  - 1x 2.5G RTL8221B/RTL8226B or ZTE ZX279051 (auto-detected @ MDIO0 PHY1)
#    + 3x 1G + dual USB + front-panel LAN1..LAN4 GPIO LEDs (gpio4.2..gpio4.5).
#  - Upstream adaptive XG-PON/GPON/XGS-PON/1G-EPON/10G-EPON interface on SoC
#    I2C1 pads (gpio0.9/0.10), with multi-BOSA calibration (1028B
#    bob_GN28L96_gpon.bin for GN28L97, plus UX336x/GN28L95/EEPROM auto-probe)
#    loaded automatically from "parameter tags" / "wlan" / "usercfg" by
#    zte-pon-calibrate.
#  - MediaTek MT7916 DBDC Wi-Fi 6 (dual PCIe HIF 0x7906 + 0x790a, 4 KiB JFFS2
#    0x7916 caldata in "wlan") via OpenWrt native mac80211/mt76 (kmod-mt7915e);
#    FTTR downstream mini-OLT is unadapted.

define Device/zte_f7615uv3b
  $(Device/zte-xgpon-onu-nand-ubi)
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN F7615UV3b
  DEVICE_DTS := zx279133-zte-f7615uv3b
  KERNEL_SIZE := 16384k
  DEVICE_PACKAGES += \
	kmod-mt7915e \
	kmod-mt7916-firmware \
	wpad-openssl \
	zte-wlan-caldata
  SUPPORTED_DEVICES := zte,f7615uv3b zte,zxhn-f7615uv3b zte,f7615uv3
endef
TARGET_DEVICES += zte_f7615uv3b
