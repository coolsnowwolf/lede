# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

PKG_NAME:=npu-qos
PKG_RELEASE:=4
PKG_FILE_DEPENDS:=$(CURDIR)/src
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define Package/npu-qos
  SECTION:=net
  CATEGORY:=Network
  TITLE:=ZX279133/ZX279132 managed NPU USCH/SSCH shaper control
  DEPENDS:=@TARGET_zte_zx279133 +kmod-zte-npu +zte-core
endef

define Package/npu-qos/description
 Standalone native C11 ioctl control client (/usr/sbin/npu-qos) for the
 ZX279133/ZX279132 managed NPU USCH/SSCH shaper API across SR1010 and PON ONUs.
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(MAKE) -C $(PKG_BUILD_DIR) \
		CC="$(TARGET_CC)" \
		LD_CC="$(TARGET_CC)" \
		CFLAGS="$(TARGET_CFLAGS)" \
		CPPFLAGS="$(TARGET_CPPFLAGS)" \
		LDFLAGS="$(TARGET_LDFLAGS)"
endef

define Package/npu-qos/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/npu-qos $(1)/usr/sbin/npu-qos
endef

$(eval $(call BuildPackage,npu-qos))
