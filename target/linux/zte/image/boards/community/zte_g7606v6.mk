# SPDX-License-Identifier: GPL-2.0-only
#
# ZTE ZXHN G7606V6 (China Unicom pure 10G-PON FTTR Wi-Fi 6 master gateway,
# HW V6.0, vid=187 / 0xbb, flag_type=308):
#  - ZX279133 (133s Secure Boot, dual Cortex-A53), 512 MiB DDR (dedicated
#    32 MiB Wi-Fi WOE offload @ 0x93000000 + 576 KiB EL3 secmon @ 0x9ff70000),
#    256 MiB SPI-NAND (16 MiB raw FIT kernel @ 0x01700000 + 216 MiB shared
#    dynamic UBI @ 0x02700000, preserving u-boot/others/parameter tags/wlan/
#    usercfg/preplugin and the trailing 1 MiB SPI-NAND BBT region read-only).
#  - 1x 2.5G RTL8226B/RTL8221B (C45 @ MDIO0 PHY1, reset gpio1.0) attached via
#    ZX279201A companion switch (SSP0 spi-cpha + 10GBASE-R UNI57 PPU zfp-x2g5
#    offload) + 3x 1G + dual USB xHCI + Candidate 16-bit shift-register LEDs.
#  - Upstream pure XG-PON / 10G-EPON single-BoB (Semtech GN28L97 "ZTE_XGPON1ASY"
#    on SoC I2C0, 1028B bob_GN28L96_gpon.bin in "parameter tags" / "usercfg";
#    no GPON hardware or auxiliary GPON BoB/I2C/MUX).
#  - Downstream FTTR GPON mini-OLT on ZX279201A + UX3326S BoB (fttr_i2c
#    gpio0.9/0.10, 5744B bob_ux3326s.bin in "parameter tags" / "usercfg").
#  - MediaTek MT7916 DBDC Wi-Fi 6 (dual PCIe0/1 + 16B WOE, 192 KiB JFFS2 0x7916
#    /caldata in "wlan" extracted read-only to 4 KiB mt76 EEPROM by
#    zte-wlan-caldata) via OpenWrt native mac80211/mt76 (kmod-mt7915e).
#
# U-Boot flashing note (133s Secure Boot U-Boot V3.0.5P1N7, bootcmd=zxboot):
#   Stock zxboot expects a 133s RSA/AES-wrapped container in kernel1/kernel2.
#   Boot initramfs.itb over TFTP first (set initrd_high=0x8f800000), run
#   sysupgrade -n with squashfs-sysupgrade.bin, then switch U-Boot bootcmd to:
#     mtd read kernel 0x88000000; bootm 0x88000000#config-1

define Device/zte_g7606v6
  $(Device/zte-xgpon-onu-nand-ubi)
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN G7606V6
  DEVICE_DTS := zx279133-zte-g7606v6
  KERNEL_SIZE := 16384k
  DEVICE_PACKAGES += \
	kmod-zte-zx279201 \
	kmod-leds-zx279133-sr \
	kmod-mt7915e \
	kmod-mt7916-firmware \
	wpad-openssl \
	zte-wlan-caldata \
	zte-fttrd \
	luci-app-zte-fttr \
	$(ZTE_WIFI_MESH_PACKAGES)
  SUPPORTED_DEVICES := zte,g7606v6 zte,zxhn-g7606v6
endef
TARGET_DEVICES += zte_g7606v6
