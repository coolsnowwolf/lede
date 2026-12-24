# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

PKG_NAME:=zmesh-backhaul
PKG_VERSION:=1.0.0
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define Package/zmesh-backhaul
  SECTION:=net
  CATEGORY:=Network
  SUBMENU:=Wireless
  TITLE:=802.11s backhaul interface for zmeshd and zmesh-agent
  URL:=https://github.com/fxfall/zmesh
  DEPENDS:=+hostapd-common +ip-bridge +ucode-mod-fs +ucode-mod-nl80211 +ucode-mod-ubus +ucode-mod-uci
  PKGARCH:=all
endef

define Package/zmesh-backhaul/description
  Makes mesh0 on the running 5 GHz radio, without a restart of its networks:
  hostapd announces the channel change, wpa_supplicant joins the mesh. Nothing
  is written to /etc/config/wireless.
endef

define Build/Compile
endef

define Package/zmesh-backhaul/install
	$(INSTALL_DIR) $(1)/usr/libexec
	$(INSTALL_BIN) ./files/zmesh-backhaul.uc $(1)/usr/libexec/zmesh-backhaul
endef

$(eval $(call BuildPackage,zmesh-backhaul))
