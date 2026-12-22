# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/image.mk
include $(TOPDIR)/target/linux/zte/sr1010.mk

# Linux 7.3's dtc no longer implements this legacy graph check.
DTC_FLAGS := $(filter-out -Wno-graph_child_address,$(DTC_FLAGS))

KERNEL_LOADADDR := 0x80200000
KERNEL_ENTRY := 0x80200000

ZTE_WIFI_MESH_PACKAGES := \
	prplmesh \
	prplmesh-helper

DEVICE_VARS += ZTE_ONU_HEADER_LAYOUT

define Build/sr1010-firmware
	$(STAGING_DIR_HOST)/bin/python3 \
		$(TOPDIR)/target/linux/zte/mkfw/sr1010-mkfw.py \
		"$(IMAGE_KERNEL)" "$(IMAGE_ROOTFS)" "$@" \
		--openssl "$(SR1010_OPENSSL)" \
		--header "$(SR1010_FIRMWARE_DIR)/sr1010-header.bin" \
		--uboot "$(SR1010_FIRMWARE_DIR)/sr1010-uboot.bin" \
		-v "$(VERSION_DIST) $(VERSION_NUMBER)" -p "ZXSLC SR1010"
endef

define Build/sr1010-kernel-slot
	$(STAGING_DIR_HOST)/bin/python3 \
		$(TOPDIR)/target/linux/zte/mkfw/sr1010-mkfw.py \
		--kernel-only --slot-size $(1) \
		"$@" "$@.new" \
		--openssl "$(SR1010_OPENSSL)" \
		--header "$(SR1010_FIRMWARE_DIR)/sr1010-header.bin" \
		--uboot "$(SR1010_FIRMWARE_DIR)/sr1010-uboot.bin" \
		-v "$(VERSION_DIST) $(VERSION_NUMBER)" -p "ZXSLC SR1010" && \
	mv "$@.new" "$@"
endef

define Build/zte-onu-firmware
	$(STAGING_DIR_HOST)/bin/python3 \
		$(TOPDIR)/target/linux/zte/mkfw/zte-onu-mkfw.py \
		"$@" "$@.new" \
		--rootfs "$(IMAGE_ROOTFS)" \
		$(if $(1),--slot-size $(1)) \
		$(if $(filter dcmg150,$(ZTE_ONU_HEADER_LAYOUT)),--header-layout dcmg150) \
		-v "$(VERSION_DIST) $(VERSION_NUMBER)" -p "$(DEVICE_MODEL)" && \
	mv "$@.new" "$@"
endef

define Build/zte-onu-kernel-slot
	$(STAGING_DIR_HOST)/bin/python3 \
		$(TOPDIR)/target/linux/zte/mkfw/zte-onu-mkfw.py \
		"$@" "$@.new" \
		$(if $(word 1,$(1)),--slot-size $(word 1,$(1))) \
		$(if $(word 2,$(1)),--slot-bounds $(word 2,$(1))) \
		$(if $(word 3,$(1)),--extra-header-crc) \
		$(if $(filter dcmg150,$(ZTE_ONU_HEADER_LAYOUT)),--header-layout dcmg150) \
		-v "$(VERSION_DIST) $(VERSION_NUMBER)" -p "$(DEVICE_MODEL)" && \
	mv "$@.new" "$@"
endef

# ZTE ZX279132 U-Boot (2016.01-rc3) unconditionally reads 64-bit (2-cell)
# load/entry properties via fdt64_to_cpu() regardless of #address-cells;
# modern U-Boot (Syzygy 2025.01) honors #address-cells = <2> natively.
define Build/fit-64bit
	$(call Build/fit-its,$(1))
	$(SED) 's/#address-cells = <1>;/#address-cells = <2>;/' \
	       -e 's/load = <\([^>]*\)>;/load = <0x0 \1>;/' \
	       -e 's/entry = <\([^>]*\)>;/entry = <0x0 \1>;/' $@.its
	$(call Build/fit-image,$(1))
endef

# Build a sysupgrade tar whose `root` entry is a single-volume UBI image
# (`UBI#` magic 0x55424923, vol_id=0 dynamic `rootfs` ONLY, zero `rootfs_data`
# volume on ubi0) for dual-UBI layouts (`rootfs` + dedicated `rootfs_data` MTD)
# such as Syzygy prod-single-104 on ZX279132 ONUs. Directly flashable in both
# Syzygy Web Recovery (`/flash-combo`) and OpenWrt `sysupgrade`.
# --part uses '=' as a separator, including in per-device +pkg= filenames.
define Build/ubinize-rootfs-tar
	$(LN) "$(IMAGE_ROOTFS)" "$@.rootfs"
	sh $(TOPDIR)/scripts/ubinize-image.sh \
		--part rootfs="$@.rootfs" \
		"$@.rootfs.ubi" \
		-p $(BLOCKSIZE:%k=%KiB) -m $(PAGESIZE) \
		$(if $(SUBPAGESIZE),-s $(SUBPAGESIZE)) \
		$(if $(VID_HDR_OFFSET),-O $(VID_HDR_OFFSET)) \
		$(UBINIZE_OPTS)
	$(call Build/sysupgrade-tar,rootfs=$@.rootfs.ubi)
	rm -f "$@.rootfs" "$@.rootfs.ubi"
endef

ifeq ($(TARGET_PER_DEVICE_ROOTFS)$(CONFIG_TARGET_ROOTFS_INITRAMFS_SEPARATE),1y)
$(KDIR)/zte-initrd.%.cpio: target-dir-%
	set -e -o pipefail; \
	work="$$(mktemp -d $(KDIR)/zte-initrd.XXXXXX)"; \
	trap 'rm -rf "$$work" "$@.new"' EXIT; \
	cp -al "$(KDIR)/target-dir-$*"/. "$$work"/; \
	rm -f "$$work/init"; \
	$(CP) $(GENERIC_PLATFORM_DIR)/other-files/init "$$work/init"; \
	$(if $(SOURCE_DATE_EPOCH),touch -hcd "@$(SOURCE_DATE_EPOCH)" "$$work/init";) \
	(cd "$$work"; find . | LC_ALL=C sort | $(STAGING_DIR_HOST)/bin/cpio --reproducible -o -H newc -R 0:0) > "$@.new"; \
	mv "$@.new" "$@"
endif

define Device/Default
  PROFILES := Default
  FILESYSTEMS := squashfs
  KERNEL_NAME := Image
  KERNEL = kernel-bin | lzma | fit lzma $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb
  KERNEL_INITRAMFS = kernel-bin | gzip | fit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb with-initrd
  DEVICE_INITRD = $$(if $$(filter 1y,$$(TARGET_PER_DEVICE_ROOTFS)$$(CONFIG_TARGET_ROOTFS_INITRAMFS_SEPARATE)),$$(KDIR)/zte-initrd.$$(ROOTFS_ID/$$(DEVICE_NAME)).cpio)
  KERNEL_SUFFIX := .itb
  KERNEL_INITRAMFS_SUFFIX := .itb
  DEVICE_DTS_DIR := $(DTS_DIR)/zte
  # ZX279132 boards share the zx279133 subtarget kernel/feeds, while emitting
  # firmware filenames prefixed with zx279132 instead of zx279133.
  DEVICE_IMG_PREFIX = $$(if $$(filter zx279132-%,$$(firstword $$(DEVICE_DTS))),$(patsubst %-$(SUBTARGET),%-zx279132,$(IMG_PREFIX)),$(IMG_PREFIX))-$(1)
  ZTE_ONU_HEADER_LAYOUT :=
  IMAGES :=
endef

include routers.mk
include pon-onus.mk
-include $(sort $(wildcard $(TOPDIR)/target/linux/zte/image/boards/*.mk $(TOPDIR)/target/linux/zte/image/boards/community/*.mk))

$(eval $(call BuildImage))
