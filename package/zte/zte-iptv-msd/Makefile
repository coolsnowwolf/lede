# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk

PKG_NAME:=zte-iptv-msd
PKG_VERSION:=1.0.0
PKG_RELEASE:=6

PKG_MAINTAINER:=OpenWrt ZTE Port <dev@openwrt.org>
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define Package/zte-iptv-msd
  SECTION:=net
  CATEGORY:=Network
  TITLE:=Lightweight Multicast/FCC/RTSP to HTTP Unicast Hub for ZTE IPTV
  DEPENDS:=@TARGET_zte
endef

define Package/zte-iptv-msd/description
  Ultra-lightweight C11 IPTV stream converter combining msd_lite shared
  ring-buffer & instant precache burst with rtp2httpd Telecom/Unicom FCC
  fast channel change, RTP depacketization, and RTSP unicast replay proxy.
endef

define Package/zte-iptv-msd/conffiles
/etc/config/zte_msd
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_CPPFLAGS) -std=c11 -O2 -Wall -Wextra \
		-ffunction-sections -fdata-sections -D_GNU_SOURCE -I$(PKG_BUILD_DIR) \
		$(TARGET_LDFLAGS) -Wl,--gc-sections \
		-o $(PKG_BUILD_DIR)/zte-iptv-msd $(PKG_BUILD_DIR)/zte_iptv_msd.c
endef

define Package/zte-iptv-msd/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/zte-iptv-msd $(1)/usr/sbin/zte-iptv-msd
	$(INSTALL_DIR) $(1)/etc/config
	$(INSTALL_CONF) ./files/zte-iptv-msd.config $(1)/etc/config/zte_msd
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/zte-iptv-msd.init $(1)/etc/init.d/zte-iptv-msd
endef

$(eval $(call BuildPackage,zte-iptv-msd))
