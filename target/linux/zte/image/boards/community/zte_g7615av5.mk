# SPDX-License-Identifier: GPL-2.0-only
#
# ZTE ZXHN G7615AV5 (FTTR Wi-Fi 6 master gateway, HW V2.0, vid=104):
#  - ZX279133 (133s, dual Cortex-A53), 512 MiB DDR3L (uniform 32 MiB PON NPU
#    SE-DDR @ 0x91000000 + dedicated 32 MiB Wi-Fi WOE offload @ 0x93000000),
#    256 MiB SPI-NAND (16 MiB raw FIT kernel @ 0x01700000 + 217 MiB shared
#    dynamic UBI @ 0x02700000, preserving u-boot/others/parameter tags/wlan/
#    usercfg/middle read-only).
#  - 1x 2.5G RTL8226B (MDIO0 PHY1, reset gpio1.0) attached via ZX279201A
#    companion switch (SSP0 spi-cpha + 10GBASE-R UNI57 PPU D-19/D-20 offload)
#    + 3x 1G + dual USB xHCI + 16-bit front-panel shift-register LEDs.
#  - Upstream Combo PON (XG-PON/GPON/10G-EPON, GN28L95 BOSA on SoC I2C0).
#  - MediaTek MT7916 DBDC Wi-Fi 6 (dual PCIe HIF 0x7906 + 0x790a, 4 KiB JFFS2
#    0x7916 caldata in "wlan") via OpenWrt native mac80211/mt76 (kmod-mt7915e).

define Device/zte_g7615av5
  $(Device/zte-xgpon-onu-nand-ubi)
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN G7615AV5
  DEVICE_DTS := zx279133-zte-g7615av5
  KERNEL_SIZE := 16384k
  DEVICE_PACKAGES += \
	kmod-zte-zx279201 \
	kmod-leds-zx279133-sr \
	kmod-mt7915e \
	kmod-mt7916-firmware \
	wpad-openssl \
	zte-wlan-caldata \
	zte-fttrd \
	zte-meshd \
	luci-app-zte-fttr \
	luci-app-zte-mesh
  SUPPORTED_DEVICES := zte,g7615av5 zte,zxhn-g7615av5
endef
TARGET_DEVICES += zte_g7615av5
