# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

PKG_NAME:=sqm-npu-policy
PKG_RELEASE:=37
PKG_FILE_DEPENDS:=$(CURDIR)/files $(CURDIR)/src
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define Package/sqm-npu-policy
  SECTION:=net
  CATEGORY:=Network
  TITLE:=ZX279133/ZX279132 unified NPU SQM v6.1, L4S ECN, H-QoS & C11 autorate
  DEPENDS:=@TARGET_zte_zx279133 +zte-core +npu-qos +nftables
endef

define Package/sqm-npu-policy/description
 Unified ZX279133/ZX279132 NPU hardware SQM v6.1 backend with zero-loss L4S
 PLCR Yellow -> ECN CE, two-stage Color-Aware H-QoS, inline QUIC SNI, C11
 control plane (/usr/sbin/sqm-npu-ctl) and autorate daemon (/usr/sbin/sqm-npu-autorate).
endef

define Package/sqm-npu-policy/conffiles
/etc/config/sqm-npu
/etc/sqm-npu/oaf.db
/etc/sqm-npu/custom_oaf.cfg
/etc/sqm-npu/history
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

define Package/sqm-npu-policy/install
	$(INSTALL_DIR) $(1)/etc/config $(1)/etc/init.d $(1)/etc/sqm-npu \
		$(1)/etc/hotplug.d/iface $(1)/etc/hotplug.d/net \
		$(1)/etc/hotplug.d/ntp $(1)/usr/sbin
	$(INSTALL_CONF) ./files/sqm-npu.config $(1)/etc/config/sqm-npu
	$(INSTALL_CONF) ./files/custom_oaf.cfg $(1)/etc/sqm-npu/custom_oaf.cfg
	$(INSTALL_BIN) ./files/sqm-npu.init $(1)/etc/init.d/sqm-npu
	$(INSTALL_DATA) ./files/95-sqm-npu.iface $(1)/etc/hotplug.d/iface/95-sqm-npu
	$(INSTALL_DATA) ./files/95-sqm-npu.net $(1)/etc/hotplug.d/net/95-sqm-npu
	$(INSTALL_DATA) ./files/etc/hotplug.d/ntp/30-sqm-npu-time-synced \
		$(1)/etc/hotplug.d/ntp/30-sqm-npu-time-synced
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/sqm-npu-ctl $(1)/usr/sbin/sqm-npu-ctl
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/sqm-npu-autorate $(1)/usr/sbin/sqm-npu-autorate
endef

$(eval $(call BuildPackage,sqm-npu-policy))
