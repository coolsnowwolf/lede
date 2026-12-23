# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=zte-core
PKG_VERSION:=3.0
PKG_RELEASE:=11
PKG_FILE_DEPENDS:=$(CURDIR)/src $(CURDIR)/files
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define Package/zte-core
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=ZWRT ZX279133/ZX279132 SDK, PPU Self-Test & Compat Shim
  DEPENDS:=@TARGET_zte_zx279133 +zte-client-limits +zte-wan-ports
endef

define Package/zte-core/description
  Minimal libztecore.a static SDK, /usr/sbin/zwrt-ppu-selftest hardware
  verification suite, and ~8 KiB execv compatibility shim for legacy scripts.
endef

define Package/zte-client-limits
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=ZWRT ZX279133/ZX279132 Per-Client Hardware Rate Limiter CLI
  DEPENDS:=@TARGET_zte_zx279133 +kmod-zte-fnoffload
endef

define Package/zte-client-limits/description
  Standalone zero-libm native C11 hardware per-MAC rate limiter control tool
  (/usr/sbin/zte-client-limits) over /dev/zx279133-ctl.
endef

define Package/zte-wan-ports
  SECTION:=net
  CATEGORY:=Network
  TITLE:=ZWRT ZX279133/ZX279132 WAN/LAN Hardware Port Role Synchronizer
  DEPENDS:=@TARGET_zte_zx279133 +kmod-zte-npu
endef

define Package/zte-wan-ports/description
  Standalone zero-libm native C11 WAN/LAN hardware port topology synchronizer
  (/usr/libexec/zx279133-wan-ports and /usr/sbin/zte-wan-ports).
endef

TARGET_CPPFLAGS += -I$(PKG_BUILD_DIR)/include

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)/include/linux
	$(CP) ./src/* $(PKG_BUILD_DIR)/
	$(CP) $(LINUX_DIR)/include/uapi/linux/zte_npu_ctl.h $(PKG_BUILD_DIR)/include/linux/zte_npu_ctl.h
	$(CP) $(LINUX_DIR)/include/uapi/linux/zte_pon.h $(PKG_BUILD_DIR)/include/linux/zte_pon.h
endef

define Build/Compile
	$(MAKE) -C $(PKG_BUILD_DIR) \
		CC="$(TARGET_CC)" \
		LD_CC="$(TARGET_CC)" \
		AR="$(TARGET_AR)" \
		CFLAGS="$(TARGET_CFLAGS)" \
		CPPFLAGS="$(TARGET_CPPFLAGS)" \
		LDFLAGS="$(TARGET_LDFLAGS)"
endef

define Build/InstallDev
	$(INSTALL_DIR) $(1)/usr/include/linux $(1)/usr/lib
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/zte_core.h $(1)/usr/include/zte_core.h
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/include/linux/zte_npu_ctl.h $(1)/usr/include/linux/zte_npu_ctl.h
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/include/linux/zte_pon.h $(1)/usr/include/linux/zte_pon.h
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/libztecore.a $(1)/usr/lib/libztecore.a
endef

define Package/zte-core/conffiles
/etc/config/zte_mcast
endef

define Package/zte-core/install
	$(INSTALL_DIR) $(1)/usr/sbin $(1)/etc/config $(1)/etc/init.d $(1)/usr/libexec \
		$(1)/etc/hotplug.d/iface $(1)/etc/hotplug.d/net
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/zte-core $(1)/usr/sbin/zte-core
	$(INSTALL_BIN) ./files/usr/sbin/zwrt-ppu-selftest $(1)/usr/sbin/zwrt-ppu-selftest
	$(INSTALL_CONF) ./files/etc/config/zte_mcast $(1)/etc/config/zte_mcast
	$(INSTALL_BIN) ./files/etc/init.d/zte-mcast $(1)/etc/init.d/zte-mcast
	$(INSTALL_BIN) ./files/usr/libexec/zte-mcast-snoop $(1)/usr/libexec/zte-mcast-snoop
	$(INSTALL_DATA) ./files/etc/hotplug.d/iface/40-zx279133-encaplimit $(1)/etc/hotplug.d/iface/40-zx279133-encaplimit
	$(INSTALL_DATA) ./files/etc/hotplug.d/iface/40-zte-mcast $(1)/etc/hotplug.d/iface/40-zte-mcast
	$(INSTALL_DATA) ./files/etc/hotplug.d/iface/40-zte-mcast $(1)/etc/hotplug.d/net/40-zte-mcast
endef

define Package/zte-client-limits/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/zte-client-limits $(1)/usr/sbin/zte-client-limits
endef

define Package/zte-wan-ports/install
	$(INSTALL_DIR) $(1)/usr/libexec $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/zx279133-wan-ports $(1)/usr/libexec/zx279133-wan-ports
	$(LN) ../libexec/zx279133-wan-ports $(1)/usr/sbin/zte-wan-ports
endef

$(eval $(call BuildPackage,zte-core))
$(eval $(call BuildPackage,zte-client-limits))
$(eval $(call BuildPackage,zte-wan-ports))
