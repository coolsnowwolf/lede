include $(TOPDIR)/rules.mk

PKG_NAME:=zte-miniolt
PKG_VERSION:=1.0.0
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define Package/zte-miniolt
  SECTION:=net
  CATEGORY:=Network
  TITLE:=ZTE ZX279201 companion mini-OLT service and CLI
  DEPENDS:=@TARGET_zte +kmod-zte-zx279201
endef

define Package/zte-miniolt/description
  Optional service wrapper and status CLI for ZTE ZX279201 companion mini-OLT
  hardware. Discovers hardware dynamically via /sys/bus/spi/drivers/zx279201
  and remains inactive on devices without a companion mini-OLT.
endef

define Package/zte-miniolt/conffiles
/etc/config/zte-miniolt
endef

define Build/Compile
endef

define Package/zte-miniolt/install
	$(INSTALL_DIR) $(1)/etc/config $(1)/etc/init.d $(1)/usr/sbin
	$(INSTALL_CONF) ./files/zte-miniolt.config $(1)/etc/config/zte-miniolt
	$(INSTALL_BIN) ./files/zte-miniolt.init $(1)/etc/init.d/zte-miniolt
	$(INSTALL_BIN) ./files/zte-miniolt-ctl $(1)/usr/sbin/zte-miniolt-ctl
endef

$(eval $(call BuildPackage,zte-miniolt))
