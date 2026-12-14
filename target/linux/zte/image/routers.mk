# SPDX-License-Identifier: GPL-2.0-only
#
# ZTE ZX279133 Ethernet / DSA Router Devices
# (SoC-level NPU offload, unified NPU Smart SQM v4 + 32 MiB se-ddr, BTTL SEC/TRNG,
# and CPUFreq are enabled across SR1010, SR1010 Max, and PON ONUs)

ZTE_SR1010_COMMON_PACKAGES := \
	zte-fwslot \
	npu-qos sqm-npu-policy luci-app-zte-sqm luci-i18n-zte-sqm-zh-cn \
	kmod-gpio-button-hotplug kmod-zte-rtl8372n \
	kmod-usb-core kmod-usb-storage kmod-usb-storage-uas kmod-loop \
	dnsmasq-full firewall4 nftables-json iperf3 \
	luci-base luci-mod-admin-full luci-app-firewall luci-theme-bootstrap luci-theme-design \
	luci-proto-ipv6 luci-proto-ppp ppp ppp-mod-pppoe \
	odhcp6c odhcpd-ipv6only \
	uhttpd uhttpd-mod-ubus uhttpd-mod-ucode openssh-sftp-server \
	e2fsprogs f2fsck mkf2fs losetup automount

define Device/zte_zxslc-sr1010
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXSLC SR1010
  DEVICE_DTS := zx279133-sr1010
  SUPPORTED_DEVICES := zte,zx279133-sr1010
  DEVICE_PACKAGES := $(ZTE_SR1010_COMMON_PACKAGES) \
	zte-sr1010-shared-overlay \
	luci-app-zte-fwslot luci-i18n-zte-fwslot-zh-cn
  IMAGES := sysupgrade.bin
  IMAGE/sysupgrade.bin := sr1010-firmware
endef
TARGET_DEVICES += zte_zxslc-sr1010

# Merged 122 MiB one-way layout: 16 MiB SR1010 boot slot (`kernel` @ 0x600000,
# H_FS_SIZE=0) + 106 MiB shared dynamic UBI (`ubi` @ 0x1600000: ubi0:rootfs +
# ubi0:rootfs_data). Dual-slot switching and Plugin/.lede shared overlay are
# intentionally excluded.
define Device/zte_zxslc-sr1010-max
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXSLC SR1010
  DEVICE_VARIANT := Max
  DEVICE_DTS := zx279133-sr1010-max
  BOARD_NAME := zte_zx279133-sr1010-max
  SUPPORTED_DEVICES := zte,zx279133-sr1010-max
  KERNEL = kernel-bin | lzma | fit lzma $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb | sr1010-kernel-slot 0x1000000
  KERNEL_INITRAMFS = kernel-bin | lzma | fit lzma $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb with-initrd
  KERNEL_SIZE := 16384k
  DEVICE_PACKAGES := $(ZTE_SR1010_COMMON_PACKAGES) \
	mtd ubi-utils nand-utils
  IMAGES := sysupgrade.bin
  IMAGE/sysupgrade.bin := sysupgrade-tar | append-metadata
endef
TARGET_DEVICES += zte_zxslc-sr1010-max
