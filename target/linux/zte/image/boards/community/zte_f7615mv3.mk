# SPDX-License-Identifier: GPL-2.0-only
#
# ZTE ZXHN F7615MV3 (China Mobile Wi-Fi 6 PON gateway, HW V3.0, vid=29):
#  - ZX279133 (133s Secure Boot, dual Cortex-A53), 512 MiB DDR (uniform
#    32 MiB PON NPU SE-DDR @ 0x91000000 + dedicated 32 MiB Wi-Fi WOE offload
#    @ 0x93000000 + 576 KiB EL3 secmon @ 0x9ff70000), 256 MiB SPI-NAND
#    (preserves all 23 MiB OEM u-boot/others/parameter tags/wlan/usercfg/middle
#    partitions and trailing 1 MiB bbt_reserved read-only; plans 16 MiB raw
#    FIT kernel @ 0x01700000 + 216 MiB shared dynamic UBI @ 0x02700000).
#  - 1x 2.5G RTL8226B/RTL8221B/ZX279051 (C45 @ MDIO0 PHY1) + 3x 1G + dual USB.
#  - Upstream adaptive XG-PON/GPON/XGS-PON/1G-EPON/10G-EPON on SoC I2C1 pads
#    (gpio0.9/0.10, txp=gpio2.2), with Semtech GN28L96/GN28L97 (1028 B
#    bob_GN28L96_gpon.bin in "parameter tags" / "usercfg") and multi-BOSA
#    auto-calibration via zte-pon-calibrate.
#  - MediaTek MT7916 DBDC Wi-Fi 6 (dual PCIe HIF 0x790a + 0x7906, 196608 B
#    /wlan/caldata extracted read-only to 4 KiB mt76 EEPROM by
#    zte-wlan-caldata) via OpenWrt native mac80211/mt76 (kmod-mt7915e).
#
# Stage-1 testing emits RAM-only initramfs.itb (IMAGES := / ARTIFACTS :=) while
# kernel/ubi stay read-only pending on-device HYF2GQ4UTACAE SPI-NAND ID/OOB and
# 133s U-Boot bootm/recovery verification.

define Device/zte_f7615mv3
  $(Device/zte-xgpon-onu-nand-ubi)
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN F7615MV3
  DEVICE_DTS := zx279133-zte-f7615mv3
  KERNEL_SIZE := 16384k
  DEVICE_PACKAGES += \
	kmod-mt7915e \
	kmod-mt7916-firmware \
	wpad-openssl \
	zte-wlan-caldata
  SUPPORTED_DEVICES := zte,f7615mv3 zte,zxhn-f7615mv3
  IMAGES :=
  ARTIFACTS :=
endef
TARGET_DEVICES += zte_f7615mv3
