# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

PKG_NAME:=zte-fwslot
PKG_RELEASE:=9
PKG_FILE_DEPENDS:=$(CURDIR)/files $(CURDIR)/src
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define Package/zte-fwslot
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=ZTE SR1010/SR7420 firmware slot flasher & board helpers
  DEPENDS:=@TARGET_zte
endef

define Package/zte-fwslot/description
  Standalone native C11 tool (/usr/sbin/zte-fwslot) to flash vendor-format
  upgrade packages to SR1010/SR7420 firmware slots, select active boot slot,
  drive the SR1010 body status LED, and run the SR7420 one-shot trial-boot
  fallback (preinit guard + late boot confirmation) that returns to the other
  slot when a freshly written image does not come up.
endef

define Package/zte-fwslot/conffiles
/etc/config/sr1010-netled
endef

define Package/zte-sr1010-shared-overlay
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=ZTE SR1010/SR7420 dual-slot shared Plugin/.lede overlay hooks
  DEPENDS:=@TARGET_zte_zx279133 @(TARGET_zte_zx279133_DEVICE_zte_zxslc-sr1010||TARGET_DEVICE_zte_zx279133_DEVICE_zte_zxslc-sr1010||TARGET_zte_zx279133_DEVICE_zte_zxslc-sr7420||TARGET_DEVICE_zte_zx279133_DEVICE_zte_zxslc-sr7420)
endef

define Package/zte-sr1010-shared-overlay/description
  Enable the SR1010/SR7420 dual-slot shared Plugin/.lede overlay configuration
  (/etc/fstools-shared-overlay) and rescue helper (/usr/libexec/zte-overlay-rescue).
  Not installed on single-slot UBI layouts such as SR1010 Max.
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

define Package/zte-fwslot/install
	$(INSTALL_DIR) $(1)/etc/config $(1)/etc/init.d $(1)/etc/uci-defaults $(1)/usr/sbin
	$(INSTALL_DIR) $(1)/lib/preinit $(1)/etc/rc.d
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/zte-fwslot $(1)/usr/sbin/zte-fwslot
	$(INSTALL_CONF) ./files/sr1010-netled.config $(1)/etc/config/sr1010-netled
	$(INSTALL_BIN) ./files/sr1010-netled.init $(1)/etc/init.d/sr1010-netled
	$(INSTALL_BIN) ./files/99-sr1010-netled $(1)/etc/uci-defaults/99-sr1010-netled
	$(INSTALL_BIN) ./files/sr1010-netled $(1)/usr/sbin/sr1010-netled
	$(INSTALL_BIN) ./files/65_zte_fwslot_trial $(1)/lib/preinit/65_zte_fwslot_trial
	$(INSTALL_BIN) ./files/zte-fwslot-boot.init $(1)/etc/init.d/zte-fwslot-boot
	$(LN) ../init.d/zte-fwslot-boot $(1)/etc/rc.d/S18zte-fwslot-boot
endef

define Package/zte-sr1010-shared-overlay/install
	$(INSTALL_DIR) $(1)/etc $(1)/usr/libexec
	$(INSTALL_DATA) ./files/fstools-shared-overlay $(1)/etc/fstools-shared-overlay
	$(INSTALL_BIN) ./files/zte-overlay-rescue $(1)/usr/libexec/zte-overlay-rescue
endef

$(eval $(call BuildPackage,zte-fwslot))
$(eval $(call BuildPackage,zte-sr1010-shared-overlay))
