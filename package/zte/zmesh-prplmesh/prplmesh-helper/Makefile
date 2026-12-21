# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk

PKG_NAME:=prplmesh-helper
PKG_VERSION:=1.1.0
PKG_RELEASE:=1

PKG_LICENSE:=GPL-2.0-only
PKG_MAINTAINER:=Fall <fallfx@outlook.com>
PKG_CONFIG_DEPENDS:=CONFIG_PRPLMESH_HELPER_AUTO_ADOPT_ON_BOOT

include $(INCLUDE_DIR)/package.mk

define Package/prplmesh-helper
  SECTION:=net
  CATEGORY:=Network
  TITLE:=prplMesh EasyMesh auto-adopt and UCI helper
  URL:=https://github.com/fxfall/zmesh-prplmesh
  DEPENDS:=+prplmesh +tcpdump +jsonfilter +ubus
  PKGARCH:=all
endef

define Package/prplmesh-helper/description
  Companion helper scripts for running stock OpenWrt prplMesh on mac80211
  wireless targets. Provides automatic wired EasyMesh Agent adoption on
  reset/boot and prplmesh-ctl for switching between EasyMesh Agent,
  Controller, and standalone router modes.
  For full EasyMesh and WPS support, install a full wpad variant such as
  wpad-openssl, wpad-mbedtls, or wpad-wolfssl (replacing wpad-basic-*).
endef

define Package/prplmesh-helper/config
	if PACKAGE_prplmesh-helper
		config PRPLMESH_HELPER_AUTO_ADOPT_ON_BOOT
			bool "Auto-adopt as wired EasyMesh Agent on reset/boot when upstream 1905.1 is detected"
			default y
			help
			  When enabled, a reset/unconfigured router listens briefly on wired ports for
			  upstream IEEE 1905.1 (ethertype 0x893a) Controller frames and automatically
			  switches into wired-bridged EasyMesh Agent mode. Standalone boots without an
			  upstream EasyMesh Controller remain untouched.
	endif
endef

define Build/Configure
endef

define Build/Compile
endef

define Package/prplmesh-helper/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) ./files/prplmesh-ctl $(1)/usr/sbin/prplmesh-ctl
	$(INSTALL_BIN) ./files/prplmesh-auto-adopt $(1)/usr/sbin/prplmesh-auto-adopt
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/prplmesh-auto-adopt.init $(1)/etc/init.d/prplmesh-auto-adopt
	$(INSTALL_DIR) $(1)/etc/hotplug.d/iface
	$(INSTALL_DATA) ./files/99-prplmesh-auto-adopt.hotplug $(1)/etc/hotplug.d/iface/99-prplmesh-auto-adopt
	$(INSTALL_DIR) $(1)/etc/uci-defaults
	$(INSTALL_DATA) ./files/95-prplmesh-auto-adopt.uci-defaults $(1)/etc/uci-defaults/95-prplmesh-auto-adopt
ifeq ($(CONFIG_PRPLMESH_HELPER_AUTO_ADOPT_ON_BOOT),)
	printf 'if uci -q get prplmesh.config >/dev/null 2>&1; then\n\tuci set prplmesh.config.auto_adopt=0\n\tuci set prplmesh.config.auto_adopt_state=disabled\n\tuci commit prplmesh\nfi\n' \
		>> $(1)/etc/uci-defaults/95-prplmesh-auto-adopt
endif
	printf 'exit 0\n' >> $(1)/etc/uci-defaults/95-prplmesh-auto-adopt
endef

$(eval $(call BuildPackage,prplmesh-helper))
