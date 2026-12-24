# SPDX-License-Identifier: GPL-2.0-only
#
# ZTE ZXHN G1615 CMCC (vid=57 / 0x39). Board facts verified on real hardware
# 2026-12-22 (vendor U-Boot TTL, OEM 5.4 shell and ZWRT initramfs boots).
#
# - ZX279133 (133s, dual Cortex-A53), 512 MiB DDR @ 0x80000000, 32 MiB
#   Wi-Fi WOE @ 0x93000000 + EL3 secmon @ 0x9ff70000 (both reserved in DTS).
# - 256 MiB SPI-NAND on &spifc. ZWRT reclaims 0x01700000..0x10000000 into
#   16 MiB FIT kernel @ 0x01700000 + 217 MiB UBI @ 0x02700000; no OEM
#   bbt_reserved tail.
# - 2x RJ45: 1x 2.5G RTL8226B (C45 @ MDIO0 PHY1, PHY_RST gpio0.8 active-low,
#   NOT gpio1.0 as on F7615MV30) -> XMAC0/uni4 (eth0); 1x 1G internal GE PHY11
#   -> SMAC1/uni1 (eth1). Only two ports fitted; MDIO1 unused (mdio_sel=0).
# - Upstream GN25L95 GPON BOSA on bit-bang pon_i2c (p0-8/p0-9), TX power-down
#   gpio2.2; pwm_pins trimmed and OEM pad-cfg applied so calibration passes
#   (PON UP, seq=oem-gpon verified on ZWRT).
# - MediaTek MT7916 on PCIe0 (link up) with WOE offload; no USB hardware.
# - 3 front-panel LEDs (power gpio0.2, WAN green gpio0.6 / red gpio0.5),
#   no Wi-Fi LED. Reset gpio0.0, WPS gpio1.14, both active-low.
# - Package set based on F7615MV30, using zmesh-agent (FTTR sub-ONT Mesh
#   agent) instead of prplmesh; no downstream mini-OLT/FTTR.
#
# [VERIFIED 2026-12-22] ZWRT initramfs boot: eth0 2.5G / eth1 1G up, MT7916
#   on PCIe0, WOE initialized, PON mode 7->6 gpon UP (seq=oem-gpon), temp
#   sane. Non-fatal: "eeprom load fail, use default bin" (no caldata node,
#   same as F7615MV30).
#
# FLASHING NOTE: stock zxboot reads kernel1/kernel2 (0x1700000 / 0x3f00000).
#   Once the nand-ubi layout is written, switch U-Boot env to boot the FIT at
#   0x01700000 (see the other ZTE boards for the exact env).
#
define Device/zte_g1615-cmcc
  $(Device/zte-xgpon-onu-nand-ubi)
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN G1615 CMCC
  DEVICE_DTS := zx279133-zte-g1615-cmcc
  KERNEL_SIZE := 16384k
  DEVICE_PACKAGES += \
    kmod-mt7915e \
    kmod-mt7916-firmware \
    wpad-openssl \
    zte-wlan-caldata \
    zmesh-agent \
    zmesh-backhaul
  # sysupgrade board_name whitelist: DTS compatible first entries.
  # Do NOT add zte,133 / zte,zx279133 (SoC-wide strings would let any
  # ZX279133 board flash).
  SUPPORTED_DEVICES := zte,g1615-cmcc zte,zxhn-g1615-cmcc
endef
TARGET_DEVICES += zte_g1615-cmcc
