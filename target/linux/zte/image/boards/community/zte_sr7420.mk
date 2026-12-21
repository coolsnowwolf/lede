# SPDX-License-Identifier: GPL-2.0-only
#
# ZTE ZXSLC SR7420 (问天 BE7200 MAX):
#  - ZX279133 (dual Cortex-A53), 1 GiB DDR, 256 MiB SPI-NAND with the
#    vendor dual-slot layout (firmware-slot1/2) and the read-only
#    bootloader/tags/wifi/usercfg/defcfg partitions.
#  - RTL8372N 4x2.5G DSA switch on XMAC0, 10G SFP+ cage on XMAC1 (PON
#    SerDes + XPCS1), two QCN6224 (QCN9274 hw2.0) Wi-Fi 7 cards on the
#    SoC PCIe controllers.
#  - Vendor U-Boot boots a kernel-only FIT from the active slot; the
#    squashfs rootfs is a separate segment of the vendor image.  The
#    image is packed by sr7420-mkfw.py (Build/sr7420-firmware).

define Build/sr7420-firmware
	$(STAGING_DIR_HOST)/bin/python3 \
		$(TOPDIR)/target/linux/zte/mkfw/sr7420-mkfw.py \
		"$(IMAGE_KERNEL)" "$(IMAGE_ROOTFS)" "$@" \
		"$(VERSION_DIST) $(VERSION_NUMBER)"
endef

define Device/zte_zxslc-sr7420
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXSLC SR7420
  DEVICE_DTS := zx279133-zte-sr7420
  SUPPORTED_DEVICES := zte,zx279133-sr7420
  DEVICE_PACKAGES := $(ZTE_SR1010_COMMON_PACKAGES) \
	zte-sr1010-shared-overlay uboot-envtools \
	kmod-eeprom-at24 kmod-leds-zx279133-ledboard \
	kmod-ath12k ath12k-firmware-qcn9274 wpad-openssl \
	luci-app-zte-fwslot luci-i18n-zte-fwslot-zh-cn \
	$(ZTE_WIFI_MESH_PACKAGES)
  KERNEL = kernel-bin | gzip | fit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb
  IMAGES := $(if $(and $(SR7420_UBOOT_BIN),$(SR7420_HEADER_BIN)),sysupgrade.bin)
  IMAGE/sysupgrade.bin := sr7420-firmware
endef
TARGET_DEVICES += zte_zxslc-sr7420
