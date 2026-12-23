# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

PKG_NAME:=zte-pon-tools
PKG_VERSION:=3.0
PKG_RELEASE:=31
PKG_FILE_DEPENDS:=$(CURDIR)/files $(CURDIR)/src
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define Package/zte-pon-tools
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=ZTE ZX279133/ZX279132 Native PON v2.2 Daemon & Control Suite
  DEPENDS:=@TARGET_zte +zte-core +kmod-zte-npu-pon +kmod-i2c-gpio +zlib
endef

define Package/zte-pon-tools/description
  Memory-isolated native C11 GPON/XG-PON/XGS-PON/10G-EPON control stack over
  /dev/zte-pon: dedicated realtime OMCI/OAM daemon (/usr/sbin/zte-pond) and
  standalone <2ms CLI + Semtech/UX BOSA programmer (/usr/sbin/zte-ponctl,
  /usr/sbin/zte-pon-calibrate).
endef

define Package/zte-pon-tools/conffiles
/etc/config/pon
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

define Package/zte-pon-tools/install
	$(INSTALL_DIR) $(1)/etc/config $(1)/etc/hotplug.d/iface $(1)/etc/init.d \
		$(1)/etc/uci-defaults $(1)/lib/preinit $(1)/lib/upgrade/keep.d \
		$(1)/usr/bin $(1)/usr/libexec $(1)/usr/sbin
	$(INSTALL_CONF) ./files/pon.config $(1)/etc/config/pon
	$(INSTALL_DATA) ./files/zte-pon-tools.keep $(1)/lib/upgrade/keep.d/zte-pon-tools
	$(INSTALL_DATA) ./files/14-zte-pon-wan-guard $(1)/etc/hotplug.d/iface/14-zte-pon-wan-guard
	$(INSTALL_BIN) ./files/zte-pon-mac.init $(1)/etc/init.d/zte-pon-mac
	$(INSTALL_BIN) ./files/zte-pond.init $(1)/etc/init.d/zte-pond
	$(INSTALL_BIN) ./files/12-zte-pon-mac $(1)/etc/uci-defaults/12_zte-pon-mac
	$(INSTALL_BIN) ./files/13-zte-pon-mode-default $(1)/etc/uci-defaults/13_zte-pon-mode-default
	$(INSTALL_BIN) ./files/99-zte-onu-network $(1)/etc/uci-defaults/99-zte-onu-network
	$(INSTALL_DATA) ./files/85_zte_pon_optical_gate $(1)/lib/preinit/85_zte_pon_optical_gate
	$(INSTALL_DATA) ./files/99_09_zte_onu_diag $(1)/lib/preinit/99_09_zte_onu_diag
	$(INSTALL_BIN) ./files/zte-onu-diag $(1)/usr/bin/zte-onu-diag
	$(INSTALL_BIN) ./files/zte-pon-debug $(1)/usr/sbin/zte-pon-debug
	$(INSTALL_BIN) ./files/zte-onu-bridge-test $(1)/usr/sbin/zte-onu-bridge-test
	$(INSTALL_BIN) ./files/zte-pon-mgmt $(1)/usr/libexec/zte-pon-mgmt
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/zte-pond $(1)/usr/sbin/zte-pond
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/zte-ponctl $(1)/usr/sbin/zte-ponctl
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/zte-pon-calibrate $(1)/usr/sbin/zte-pon-calibrate
	$(LN) ../sbin/zte-pond $(1)/usr/bin/zte-pondctl
	$(LN) ../sbin/zte-pond $(1)/usr/bin/pondctl
endef

$(eval $(call BuildPackage,zte-pon-tools))
