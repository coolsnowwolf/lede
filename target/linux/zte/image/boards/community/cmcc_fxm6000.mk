# SPDX-License-Identifier: GPL-2.0-only
#
# China Mobile FXM6000 (Fanxing FTTR Wi-Fi 6 master gateway, ZX279133):
#  - ZX279133 (dual Cortex-A53), 512 MiB DDR (32 MiB Wi-Fi WOE @ 0x93000000,
#    576 KiB EL3 secmon @ 0x9ff70000), 256 MiB PARALLEL Denali NAND
#    (&nand, 128 KiB eraseblock / 2 KiB page / 64 B OOB).
#  - OEM mtdparts layout preserved; boot/others/parameter tags/usercfg/
#    middleware/wlan/GN25L95_datas stay read-only. kernel0 is reclaimed as
#    ubiconcat0 (32 MiB @0x200000), kernel1 is the pure-FIT slot
#    (32 MiB @0x2200000), and phoneapp0/1+osgi0/1+plugin_data are merged into
#    ubiconcat1 (153.375 MiB @0x5c00000); mtd-concat exposes a 185.375 MiB
#    shared dynamic UBI ("ubi": rootfs + rootfs_data). The trailing 10 MiB
#    after 0x0f600000 is outside the OEM table and stays unallocated.
#  - Verified from the OEM backup DTB/bdinfo and live MDIO probing:
#    1x 2.5G Motorcomm YT8821C (C45 @ MDIO1 address 5, reset gpio1.6 active
#    low) behind the ZX279201 companion switch (SSP0 spi-cpha, XMAC0
#    10GBASE-R conduit + XMAC3 2500BASE-X) + 3x 1G internal GE PHYs
#    (MDIO0 0xb..0xd) + 1x USB 3.0 (dual xHCI) + MT7916 Wi-Fi 6 (dual PCIe HIF,
#    kmod-mt7915e + zte-wlan-caldata) + XG-PON BOSA on I2C0.
#  - FTTR downstream mini-OLT: ZX279201 companion + UX3326 BoB on p0-8/p0-9
#    (i2c-gpio), UX3326 reset via ZX279201 GPIO6; zte-fttrd/zmeshd expose
#    fttr0 and the FTTR mesh control plane.
#
# Persistent zxboot-ubi scheme (same as STAR SG350H / CMDC HX5-9saLite /
# Skyworth SK-D840N): zero U-Boot env changes. Stock zxboot reads ZXICVID at
# others+0x400000 (0x01080481 on this board) and boots the pure-FIT kernel1
# slot once kernel0 is a UBI partition. The FIT carries fallback config nodes
# for the known vendor ids and conf@133.

define Device/cmcc_fxm6000
  $(Device/zte-xgpon-onu-zxboot-ubi)
  DEVICE_VENDOR := CMCC
  DEVICE_MODEL := FXM6000
  DEVICE_DTS := zx279133-cmcc-fxm6000
  DEVICE_DTS_CONFIG := conf@01080481 conf@1080481 conf@01080440 conf@1080440 conf@133
  DEVICE_PACKAGES += \
	kmod-zte-zx279201 \
	kmod-mt7915e \
	kmod-mt7916-firmware \
	wpad-openssl \
	zte-wlan-caldata \
	zte-fttrd \
	luci-app-zte-fttr \
	$(ZTE_WIFI_MESH_PACKAGES)
  SUPPORTED_DEVICES := cmcc,fxm6000
  # Hold back persistent flash images until on-device sysupgrade + rollback
  # and zwrt-ppu-selftest verification are reported (initramfs still builds).
  IMAGES :=
endef
TARGET_DEVICES += cmcc_fxm6000
