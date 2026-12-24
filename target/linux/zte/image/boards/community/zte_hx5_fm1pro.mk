# SPDX-License-Identifier: GPL-2.0-only
#
# ZTE ZXHN HX5-FM1Pro (China Mobile FTTR master, G7615 V1 hardware family,
# stock partvid 155):
#  - ZX279132 (quad Cortex-A53), 512 MiB DDR, 256 MiB SPI-NAND on the stock
#    G7615 OEM layout (OEM U-Boot 2016.01, /proc/mtd verified):
#      u-boot 3M | others 2M | parameter tags 2M | wlan 2M | usercfg 8M |
#      middle 6M | kernel1 40M @ 0x1700000 (64-bit FIT, conf@132SG) |
#      kernel2 40M |.osgi1/osgi2/plugin_data reclaimed into a single
#      193 MiB "ubi" @ 0x3f00000 (linux,ubi); no bbt_reserved on this model.
#    The stock FIT slots carry ZTE-wrapped (signed) kernels, so the stock
#    bootloader cannot start a plain ZWRT FIT: this device boots ZWRT via
#    the BootWeb recovery RAM loader. sysupgrade keeps the same raw
#    kernel + shared "ubi" plan for when a bootable loader is installed.
#  - Wi-Fi: MT7976DN (PCIe0) + MT7916AN (PCIe1) DBDC, MSI0/MSI1 + WOE
#    offload; both chips are rail-switched on this China Mobile variant
#    (wifi-3v3/1v8/1v0 gpio hogs + PERST# in the board dts, A/B tested:
#    without the rails both endpoints vanish). caldata in the "wlan"
#    MTD partition (ZTE-variant JFFS2 "caldata" file, 0x7916 eeprom).
#  - 2.5G RTL8221B lan1 (XMAC1/UNI SerDes direct, MDIO0 PHY1), 3x 1G
#    lan2..lan4 (internal GE PHY 0xb..0xd), dual xHCI USB, adaptive
#    multi-BOSA PON on hardware i2c0 (p0-7/p0-8).

define Device/zte_hx5_fm1pro
  $(Device/zte-xgpon-onu-nand-ubi)
  BOARD_NAME := zte_hx5-fm1pro
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN HX5-FM1Pro
  DEVICE_DTS := zx279132-zte-hx5-fm1pro
  # Keep the OEM FIT config name conf@132SG (matches the ZX279132 product
  # FIT layout). ZX279132 bootloaders read 2-cell (64-bit) mainline
  # load/entry addresses, so the raw kernel must use fit-64bit.
  DEVICE_DTS_CONFIG := conf@132SG
  KERNEL_SIZE := 40960k
  KERNEL_INITRAMFS = kernel-bin | gzip | fit-64bit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb with-initrd
  KERNEL = kernel-bin | gzip | fit-64bit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb
  DEVICE_PACKAGES += \
	kmod-mt7915e \
	kmod-mt7916-firmware \
	wpad-openssl \
	zte-wlan-caldata \
	$(ZTE_WIFI_MESH_PACKAGES)
  # The board reports "zte,hx5-fm1pro" (own compatible first, like
  # cmdc,hx5-9salite). BOARD_NAME is overridden to "zte_hx5-fm1pro" so
  # sysupgrade-tar's sysupgrade-<board>/CONTROL matches nand_do_platform_check,
  # while deliberately NOT claiming zte,g7615 here to stay disjoint from the
  # official Syzygy Device/zte_g7615 metadata.
  SUPPORTED_DEVICES := zte,hx5-fm1pro
endef
TARGET_DEVICES += zte_hx5_fm1pro
