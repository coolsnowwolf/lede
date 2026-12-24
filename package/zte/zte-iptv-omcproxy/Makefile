# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk

PKG_NAME:=zte-iptv-omcproxy
PKG_VERSION:=1.0.0
PKG_RELEASE:=7

PKG_MAINTAINER:=OpenWrt ZTE Port <dev@openwrt.org>
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define Package/zte-iptv-omcproxy
  SECTION:=net
  CATEGORY:=Network
  TITLE:=Lightweight pure-fw4 IGMPv2/v3 & MLDv2 multicast proxy for ZTE IPTV
  DEPENDS:=@TARGET_zte
endef

define Package/zte-iptv-omcproxy/description
  Zero-dependency C11 IGMPv1/v2/v3 and IPv6 MLDv1/v2 multicast proxy using
  Linux kernel MRT_INIT/MRT6_INIT multicast forwarding cache and native
  firewall4 (nftables) integration without legacy fw3 dependencies.
endef

define Package/zte-iptv-omcproxy/conffiles
/etc/config/zte_omcproxy
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_CPPFLAGS) -std=c11 -O2 -Wall -Wextra \
		-D_GNU_SOURCE -I$(PKG_BUILD_DIR) \
		$(TARGET_LDFLAGS) \
		-o $(PKG_BUILD_DIR)/zte-iptv-omcproxy $(PKG_BUILD_DIR)/zte_iptv_omcproxy.c
endef

define Package/zte-iptv-omcproxy/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/zte-iptv-omcproxy $(1)/usr/sbin/zte-iptv-omcproxy
	$(INSTALL_DIR) $(1)/etc/config
	$(INSTALL_CONF) ./files/zte-iptv-omcproxy.config $(1)/etc/config/zte_omcproxy
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/zte-iptv-omcproxy.init $(1)/etc/init.d/zte-iptv-omcproxy
endef

$(eval $(call BuildPackage,zte-iptv-omcproxy))
