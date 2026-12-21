# SPDX-License-Identifier: GPL-2.0-only
#
# ZTE ZXHN G7615A (CMCC/CU, ZX279132 quad-core A53, vid=139, HW V1.5):
#  - 512 MiB DDR (32 MiB Wi-Fi WOE offload @ 0x93000000, EL3 patch=9ef80000)
#  - 256 MiB SPI-NAND (Winbond W25N02KVZEIR)
#  - 1x 2.5G RTL8221B (MDIO0 PHY1 -> XMAC1/XPCS1/UNI-SerDes1) + 3x 1G (SMAC1..3)
#  - Dual-BoB upstream PON (GN28L95 on i2c0 + GN25L95 on GPIO-I2C SCL=14/SDA=13)
#  - MediaTek MT7916 DBDC Wi-Fi 6 (PCIe0/1 + WOE, 192 KiB JFFS2 caldata in "wlan")
#  - 16-bit LSB-first 74HC595 front-panel LEDs (kmod-leds-zx279133-sr) + dual USB
#  - Syzygy prod-single-104 dual-UBI layout (13 MiB RO factory guard + 12 MiB
#    FIT kernel + 1 MiB RO bootmeta + 104 MiB rootfs UBI + 125 MiB rootfs_data).

define Device/zte_g7615a
  $(Device/zte-zx279132-onu-syzygy)
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN G7615A
  DEVICE_DTS := zx279132-zte-g7615a
  DEVICE_PACKAGES += \
	kmod-leds-zx279133-sr \
	kmod-mt7915e \
	kmod-mt7916-firmware \
	wpad-openssl \
	zte-wlan-caldata \
	$(ZTE_WIFI_MESH_PACKAGES)
  SUPPORTED_DEVICES := zte,g7615a zte,zxhn-g7615a
endef
TARGET_DEVICES += zte_g7615a
