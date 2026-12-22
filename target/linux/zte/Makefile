# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk

BOARD:=zte
BOARDNAME:=ZTE SoCs
SUBTARGETS:=zx279133
FEATURES:=dt gpio ramdisk separate_ramdisk cpiogz squashfs usb nand pci pcie
KERNEL_PATCHVER:=7.3

DEVICE_TYPE:=basic

# Board recipes live in image/boards/; include/scan.mk only watches
# image/*.mk, so list them here or a new board is missed by a cached scan.
SCAN_DEPS = image/boards/*.mk image/boards/community/*.mk

define Target/Description
	Build images for the ZTE ZX279133 / ZX279132 SoC family (routers and XGPON/10G-EPON ONUs).
endef

include $(INCLUDE_DIR)/target.mk
include $(TOPDIR)/target/linux/zte/sr1010.mk

ifneq ($(DUMP),1)
  ifneq ($(call qstrip,$(CONFIG_EXTERNAL_KERNEL_TREE))$(call qstrip,$(CONFIG_KERNEL_GIT_CLONE_URI)),)
    $(error The ZTE target uses its Linux 7.3 patch series. Clear CONFIG_EXTERNAL_KERNEL_TREE and CONFIG_KERNEL_GIT_CLONE_URI)
  endif
endif

# The flash kernel already accepts uncompressed, gzip and xz ramdisks.
# Reconfiguring it after packing modules changes the split BTF type IDs.
ifeq ($(CONFIG_TARGET_ROOTFS_INITRAMFS_SEPARATE),y)
  ifneq ($(filter y,$(CONFIG_TARGET_INITRAMFS_COMPRESSION_NONE) $(CONFIG_TARGET_INITRAMFS_COMPRESSION_GZIP) $(CONFIG_TARGET_INITRAMFS_COMPRESSION_XZ)),)
    Kernel/Configure/Initramfs :=
  endif
endif

KERNEL_FILE_DEPENDS += $(SR1010_FIRMWARE_DIR)/zx279133-npu.bin

define Kernel/Prepare
	$(call Kernel/Prepare/Default)
	$(INSTALL_DIR) $(LINUX_DIR)/firmware/zte/zx279133
	$(CP) $(SR1010_FIRMWARE_DIR)/zx279133-npu.bin \
		$(LINUX_DIR)/firmware/zte/zx279133/mcode_intel.bin
endef

$(eval $(call BuildTarget))
