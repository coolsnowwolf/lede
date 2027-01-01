include $(TOPDIR)/rules.mk

ARCH:=arm
BOARD:=airoha
BOARDNAME:=Airoha ARM
SUBTARGETS:=en7523 an7581 an7583
FEATURES:=dt squashfs nand ramdisk gpio

KERNEL_PATCHVER:=6.18

include $(INCLUDE_DIR)/target.mk
DEFAULT_PACKAGES += \
	kmod-leds-gpio kmod-gpio-button-hotplug

# Keep the board's kernel unchanged when the LuCI package is not selected.
# Include the optional patch directory in the kernel preparation stamp.
ifeq ($(TARGET_BUILD):$(SUBTARGET),1:an7581)
ifneq ($(filter y m,$(CONFIG_PACKAGE_luci-app-an-sqm)),)
  AN_SQM_PATCH_DIR:=$(CURDIR)/$(SUBTARGET)/an-sqm-$(KERNEL_PATCHVER)
  KERNEL_FILE_DEPENDS += $(AN_SQM_PATCH_DIR)
  define Kernel/Patch
	$(Kernel/Patch/Default)
	$(call PatchDir,$(LINUX_DIR),$(AN_SQM_PATCH_DIR),an-sqm/)
  endef
endif
endif

$(eval $(call BuildTarget))
