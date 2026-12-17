#
# Copyright (C) 2010-2023 OpenWrt.org
#
# This is free software, licensed under the GNU General Public License v2.
# See /LICENSE for more information.
#

include $(TOPDIR)/rules.mk

PKG_NAME:=autocore
PKG_RELEASE:=$(COMMITCOUNT)

include $(INCLUDE_DIR)/package.mk
include $(INCLUDE_DIR)/target.mk

define Package/autocore-arm
  TITLE:=Arm auto core loadbalance script
  DEPENDS:=@(arm||aarch64) \
    +TARGET_bcm27xx:bcm27xx-userland \
	+TARGET_bcm53xx:nvram +ethtool
  VARIANT:=arm
endef

define Package/autocore-loongarch64
  TITLE:=Loongarch64 auto core loadbalance script
  DEPENDS:=@loongarch64 +bc +ethtool +pciutils
  VARIANT:=loongarch64
endef

define Package/autocore-mips
  TITLE:=MIPS CPU information for LuCI
  DEPENDS:=@(mips||mipsel)
  VARIANT:=mips
endef

define Package/autocore-x86
  TITLE:=x86/64 auto core loadbalance script
  DEPENDS:=@TARGET_x86 +bc +ethtool +lm-sensors +pciutils
  VARIANT:=x86
endef

define Build/Compile
endef

define Package/autocore-arm/install
	$(INSTALL_DIR) $(1)/etc
	$(INSTALL_DATA) ./files/arm/index.htm $(1)/etc/index.htm
	$(INSTALL_DIR) $(1)/etc/uci-defaults
	$(INSTALL_BIN) ./files/60-autocore-reload-rpcd $(1)/etc/uci-defaults/
	$(INSTALL_BIN) ./files/arm/090-cover-index_htm $(1)/etc/uci-defaults/
	$(INSTALL_DIR) $(1)/sbin
	$(INSTALL_BIN) ./files/arm/sbin/cpuinfo $(1)/sbin/cpuinfo
	$(INSTALL_BIN) ./files/arm/sbin/ethinfo $(1)/sbin/ethinfo
	$(INSTALL_BIN) ./files/arm/sbin/usage $(1)/sbin/usage
ifneq ($(filter ipq% %filogic qualcommax%, $(TARGETID)),)
	$(INSTALL_BIN) ./files/arm/sbin/tempinfo $(1)/sbin/tempinfo
endif
	$(INSTALL_DIR) $(1)/usr/share/rpcd/acl.d
	$(CP) ./files/luci-mod-status-autocore.json $(1)/usr/share/rpcd/acl.d/
endef

define Package/autocore-loongarch64/install
	$(INSTALL_DIR) $(1)/etc
	$(INSTALL_DIR) $(1)/etc/uci-defaults
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/loongarch64/autocore $(1)/etc/init.d/autocore
	$(INSTALL_BIN) ./files/60-autocore-reload-rpcd $(1)/etc/uci-defaults/
	$(INSTALL_DIR) $(1)/sbin
	$(INSTALL_BIN) ./files/loongarch64/sbin/cpuinfo $(1)/sbin/cpuinfo
	$(INSTALL_BIN) ./files/loongarch64/sbin/tempinfo $(1)/sbin/tempinfo
	$(INSTALL_DIR) $(1)/usr/share/rpcd/acl.d
	$(CP) ./files/luci-mod-status-autocore.json $(1)/usr/share/rpcd/acl.d/
endef

define Package/autocore-mips/install
	$(INSTALL_DIR) $(1)/etc/uci-defaults $(1)/sbin $(1)/usr/share/rpcd/acl.d
	$(INSTALL_BIN) ./files/60-autocore-reload-rpcd $(1)/etc/uci-defaults/
	$(INSTALL_BIN) ./files/mips/sbin/cpuinfo $(1)/sbin/
	$(INSTALL_BIN) ./files/arm/sbin/tempinfo $(1)/sbin/
	$(INSTALL_DATA) ./files/luci-mod-status-autocore.json $(1)/usr/share/rpcd/acl.d/
endef

define Package/autocore-x86/install
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/x86/autocore $(1)/etc/init.d/autocore
	$(INSTALL_DIR) $(1)/etc
	$(INSTALL_DATA) ./files/x86/index.htm $(1)/etc/index.htm
	$(INSTALL_DIR) $(1)/etc/uci-defaults
	$(INSTALL_BIN) ./files/60-autocore-reload-rpcd $(1)/etc/uci-defaults/
	$(INSTALL_DIR) $(1)/sbin
	$(CP) ./files/x86/sbin/* $(1)/sbin
	$(INSTALL_DIR) $(1)/usr/share/rpcd/acl.d
	$(CP) ./files/luci-mod-status-autocore.json $(1)/usr/share/rpcd/acl.d/
endef

$(eval $(call BuildPackage,autocore-arm))
$(eval $(call BuildPackage,autocore-loongarch64))
$(eval $(call BuildPackage,autocore-mips))
$(eval $(call BuildPackage,autocore-x86))
