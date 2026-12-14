# SPDX-License-Identifier: GPL-2.0-only
#
# ZX279133 / ZX279132 XGPON / 10G-EPON ONU & Gateway Devices
# (SoC-level NPU flowtable offload, unified NPU-SQM + 32 MiB se-ddr, BTTL SEC/TRNG,
# and CPUFreq are enabled across all PON ONUs; experimental_sqm defaults to 0 so
# untouched installs stay on verified flat single-queue Q0 wire-speed fastpath)
#
# "Add 2 Files & Run" drop-in workflow for new ZX279133 / ZX279132 PON ONUs:
#   1. Add target/linux/zte/files/arch/arm64/boot/dts/zte/zx279133-<slug>.dts
#      (#include "zx279133-xgpon-onu.dtsi") or zx279132-<slug>.dts
#      (#include "zx279132-xgpon-onu.dtsi") declaring only board-specific 2.5G
#      PHY, optical BOSA GPIOs/pads, LEDs, and flash partition map.
#   2. Add a standalone profile under image/boards/community/<vendor>_<model>.mk
#      (auto-included by image/Makefile with zero edits to Config.in or CI)
#      inheriting:
#        - `$(Device/zte-xgpon-onu-zxboot-ubi)` for stock `zxboot` `kernel1`
#          pure-FIT slot (0x99999999 header, rootfs_size=0) + shared `linux,ubi`
#          (`ubi0:rootfs` + `ubi0:rootfs_data` via sysupgrade-tar) boards like SG350H,
#        - `$(Device/zte-xgpon-onu-zxboot)` for legacy single-slot `kernel1`
#          (0x99999999 FIT+SquashFS + dedicated overlay UBI) boards,
#        - `$(Device/zte-xgpon-onu-nand-ubi)` for standard OpenWrt raw `kernel`
#          + shared `linux,ubi` (sysupgrade-tar) boards like F7005MV3
#          and the ZTE G7615AV5 (ZX279133 FTTR master, Combo PON), or
#        - `$(Device/zte-zx279132-onu-syzygy)` for canonical ZX279132 Syzygy
#          `prod-single-104` dual-UBI (`kernel` + single-volume `rootfs` UBI +
#          dedicated `rootfs_data` UBI) boards like G7615 V1.

ZTE_ONU_COMMON_PACKAGES := \
	kmod-gpio-button-hotplug \
	kmod-zte-direct-ge kmod-zte-npu-pon \
	zte-pon-tools luci-app-zte-pon luci-i18n-zte-pon-zh-cn \
	npu-qos sqm-npu-policy luci-app-zte-sqm luci-i18n-zte-sqm-zh-cn \
	kmod-usb-core kmod-usb-storage kmod-usb-storage-uas kmod-loop \
	dnsmasq-full ip-bridge mdio-tools i2c-tools \
	firewall4 nftables-json \
	kmod-usb-ledtrig-usbport \
	luci-base luci-mod-admin-full luci-app-firewall luci-theme-bootstrap luci-theme-design \
	luci-proto-ipv6 luci-proto-ppp ppp ppp-mod-pppoe \
	odhcp6c odhcpd-ipv6only \
	dropbear uhttpd uhttpd-mod-ubus uhttpd-mod-ucode openssh-sftp-server \
	mtd ubi-utils nand-utils

# Pure shared PON ONU base (SoC NPU/SQM/PON packages + FIT kernel/initramfs).
define Device/zte-xgpon-onu
  DEVICE_VENDOR := ZTE
  DEVICE_DTS_DIR := $(DTS_DIR)/zte
  # Separate FIT initramfs for safe RAM boot; pure kernel FIT for flash.
  KERNEL_INITRAMFS = kernel-bin | gzip | fit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb with-initrd
  KERNEL = kernel-bin | gzip | fit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb
  DEVICE_PACKAGES := $(ZTE_ONU_COMMON_PACKAGES)
  IMAGES := sysupgrade.bin
endef

# Stock zxboot kernel1 (0x99999999 FIT+SquashFS + dedicated overlay UBI).
define Device/zte-xgpon-onu-zxboot
  $(Device/zte-xgpon-onu)
  DEVICE_DTS_CONFIG := conf@00080002
  IMAGE/sysupgrade.bin := append-kernel | zte-onu-firmware 0x2000000
endef

# Stock zxboot kernel1 pure-FIT slot (32 MiB @ 0x2200000, 31.5 MiB usable after
# 4 bad-block spares, rootfs_size=0) + concatenated 211 MiB shared dynamic UBI
# (`ubi0:rootfs` SquashFS + `ubi0:rootfs_data` UBIFS overlay via sysupgrade-tar).
define Device/zte-xgpon-onu-zxboot-ubi
  $(Device/zte-xgpon-onu)
  DEVICE_DTS_CONFIG := conf@00080002
  KERNEL = kernel-bin | gzip | fit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb | zte-onu-kernel-slot 0x2000000
  KERNEL_SIZE := 32256k
  IMAGE/sysupgrade.bin := sysupgrade-tar | append-metadata
endef

# Standard OpenWrt NAND/SPI-NAND (raw kernel + shared linux,ubi sysupgrade-tar).
define Device/zte-xgpon-onu-nand-ubi
  $(Device/zte-xgpon-onu)
  DEVICE_DTS_CONFIG := config-1
  KERNEL_SIZE := 8192k
  IMAGE/sysupgrade.bin := sysupgrade-tar | append-metadata
endef

# Canonical ZX279132 Syzygy (U-Boot 2025.01-m6.16) prod-single-104 template:
# 12 MiB 64-bit FIT `kernel` + 104 MiB single-volume `UBI#` `rootfs` +
# 125 MiB dedicated `rootfs_data` UBIFS overlay.
define Device/zte-zx279132-onu-syzygy
  $(Device/zte-xgpon-onu)
  BLOCKSIZE := 128k
  PAGESIZE := 2048
  KERNEL_SIZE := 12288k
  DEVICE_DTS_CONFIG := conf@132SG
  KERNEL_INITRAMFS = kernel-bin | gzip | fit-64bit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb with-initrd
  KERNEL = kernel-bin | gzip | fit-64bit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb
  IMAGE/sysupgrade.bin := ubinize-rootfs-tar | append-metadata
endef

define Device/star_sg350h
  $(Device/zte-xgpon-onu-zxboot-ubi)
  DEVICE_VENDOR := STAR
  DEVICE_MODEL := SG350H
  DEVICE_DTS := zx279133-star-sg350h
  SUPPORTED_DEVICES += star,sg350h zte,sg351-sg350-v1.1 zte,zxslc-sg351-sg350-v1_1
endef
TARGET_DEVICES += star_sg350h

define Device/zte_f7005mv3
  $(Device/zte-xgpon-onu-nand-ubi)
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN F7005MV3
  DEVICE_PACKAGES += kmod-phy-realtek kmod-usb3
  DEVICE_DTS := zx279133-zte-f7005mv3
  KERNEL_SIZE := 16384k
  SUPPORTED_DEVICES += zte,zxhn-f7005mv3
endef
TARGET_DEVICES += zte_f7005mv3

define Device/zte_g7615
  $(Device/zte-zx279132-onu-syzygy)
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN G7615
  DEVICE_DTS := zx279132-zte-g7615
  DEVICE_PACKAGES += \
	kmod-mt7915e \
	kmod-mt7916-firmware \
	wpad-openssl \
	zte-wlan-caldata \
	zte-meshd \
	luci-app-zte-mesh
  # Keep zte,g7615-cmcc and zte,hx5-fm1pro OUT of SUPPORTED_DEVICES: third-party
  # stock-partition builds (CI_UBIPART=kernel2 under OEM U-Boot 2016.01) use
  # those board_names and would soft-brick if allowed to direct-sysupgrade a
  # Syzygy dual-UBI image without installing Syzygy U-Boot first. Any G7615/HX5
  # already running ZWRT reports board_name "zte,g7615".
  SUPPORTED_DEVICES += zte,g7615 zte,g7615-cu zte,g7615-ct
endef
TARGET_DEVICES += zte_g7615
