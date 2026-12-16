# SPDX-License-Identifier: GPL-2.0-only
#
# ZTE ZXHN F7615MV30 (China Mobile FTTH Wi-Fi 6 gateway, vid=83; board facts
# verified on real hardware 2026-12-14).
#
# - ZX279133 (133s, dual Cortex-A53), 512 MiB DDR, cmdline patch=9ff70000
#   (EL3 secmon carveout) + 32 MiB PON SE-DDR @0x91000000 + 32 MiB Wi-Fi
#   WOE @0x93000000 (all three reserved in the DTS).
# - 256 MiB SPI-NAND on &spifc. Stock layout has 23 MiB factory/calibration
#   partitions (u-boot/others/parameter tags/wlan/usercfg/middle, all RO),
#   then kernel1/kernel2/osgi1/osgi2/plugin_data + JFFS2 rootfs views.
#   ZWRT reclaims 0x01700000..0x10000000 into 16 MiB bare-FIT kernel @0x01700000
#   + 217 MiB shared dynamic UBI @0x02700000; no OEM bbt_reserved on MV30.
# - 1x 2.5G RTL8221B-VB-CG @ MDIO0 PHY1 (PHY ID 0x001CC849; live driver bind
#   "RTL8221B-VB-CG 2.5Gbps PHY"; OEM "rlt8226b" is legacy naming), SoC XMAC0
#   direct (architecture A, like
#   F7615UV3b; ZX279201 companion-switch nodes NOT needed), 3x 1G internal
#   GE PHY -> lan2..lan4.
# - Upstream XG-PON (verified "UP_WAN_XGPON") with GN28L97 BOSA
#   ("ZTE_XGPON1ASY"), SoC I2C1 optical bus; multi-BOSA autodetect via
#   zte-pon-calibrate. pad-cfg inherited from UV3b boots clean (PON init + IF
#   UP on vid=83 silicon); full validation needs a live fiber O5 registration.
# - MediaTek MT7916 DBDC Wi-Fi 6 (dual PCIe, 16B WOE descriptors) via native
#   mac80211/mt76; 4 KiB 0x7916 caldata in "wlan" via zte-wlan-caldata.
# - Dual USB xHCI live-probed (4 buses, USB 3.1); BOTH front sockets confirmed
#   on 2026-12-14: USB2 (3.0) <-> 15008000.usb @5000Mbps, USB1 (2.0) <->
#   15010000.usb3 @480Mbps. UAS falls back to usb-storage (no xHCI streams).
# - FTTH gateway: no downstream mini-OLT node to bind.
#
# [U-BOOT VERIFIED 2026-12-14 via TTL COM52 @115200]: U-Boot 2021.01
#   (May 16 2024), `bootcmd=zxboot`, `versioninfo=U-Boot V2.0.0P1N19
#   20240507152136 0x3f00000 0x01 0x83 0x83 0x540000`, banner prints
#   `vid=83-F7615MV30`. zxboot searches kernel1/kernel2 (0x1700000 / 0x3f00000,
#   40 MiB each) for a 0x99999999 FIT header; boot image id from "others".
#   U-Boot `mtdparts` matches Linux /proc/mtd exactly (same 14 partitions).
#   NOTE: stock zxboot, yet this board is adapted with the `nand-ubi` base
#   (kernel@0x1700000 16M + UBI@0x2700000), same as F7615UV3b / F7005MV3.
#   The `zxboot-ubi` base hardcodes slot 0x2000000/32256k/conf@00080002 and
#   does NOT fit MV30's 0x1700000 kernel1. FIT config name is irrelevant for
#   the nand-ubi base (uses config-1). 2.5G PHY ID confirmed via U-Boot
#   `mii read 1 2/3` = 0x001CC849 (Realtek RTL8221B) @ MDIO0 addr1.
#
# FLASHING NOTE: stock zxboot reads kernel1/kernel2 (0x1700000 / 0x3f00000) and
# accepts only a 0x99999999-wrapped FIT. Once this nand-ubi layout has been
# written, the U-Boot env must be switched to
#   mtd read kernel 0x88000000; bootm 0x88000000#config-1
# otherwise the board reboots into a wiped slot.

define Device/zte_f7615mv30
  $(Device/zte-xgpon-onu-nand-ubi)
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN F7615MV30
  DEVICE_DTS := zx279133-zte-f7615mv30
  KERNEL_SIZE := 16384k
  DEVICE_PACKAGES += \
    kmod-mt7915e \
    kmod-mt7916-firmware \
    wpad-openssl \
    zte-wlan-caldata
  # sysupgrade board_name whitelist: ZWRT's DTS compatible first entry is
  # zte,f7615mv30. Do NOT add zte,133 / zte,zx279133 (SoC-wide strings would
  # let any ZX279133 board flash this image) or zte,f7615v3 (UV3b-only legacy).
  SUPPORTED_DEVICES := zte,f7615mv30 zte,zxhn-f7615mv30
endef
TARGET_DEVICES += zte_f7615mv30
