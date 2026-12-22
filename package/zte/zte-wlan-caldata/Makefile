# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk

PKG_NAME:=zte-wlan-caldata
PKG_VERSION:=1.0.0
PKG_RELEASE:=5

include $(INCLUDE_DIR)/package.mk

define Package/zte-wlan-caldata
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=ZTE MT7916/MT7915 factory WLAN EEPROM calibration extractor
  DEPENDS:=@(TARGET_zte||TARGET_zx279131) +zlib
  PROVIDES:=zte-mtwifi-support
endef

define Package/zte-wlan-caldata/description
  Read-only factory calibration extractor for MediaTek MT7916/MT7915 radios
  on ZTE ZX279133 / ZX279132 / ZX279131 ONUs. Extracts the 4 KiB per-unit EEPROM
  image from raw or JFFS2 "wlan" / "wlan_ext" / "usercfg" MTD partitions with
  JFFS2 CRC32 verification and seeds board-unique 2.4 GHz / 5 GHz MAC addresses
  from "parameter tags" / "parameter-tags" / "wlan" / "wlan_ext" (raw or JFFS2
  /paramtag TAGH0201) in RAM without modifying flash.
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_CPPFLAGS) $(TARGET_LDFLAGS) \
		-Wall -Wextra -O2 \
		-o $(PKG_BUILD_DIR)/zte-wlan-caldata \
		$(PKG_BUILD_DIR)/zte-wlan-caldata.c -lz
endef

define Package/zte-wlan-caldata/install
	$(INSTALL_DIR) $(1)/usr/sbin $(1)/lib/preinit
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/zte-wlan-caldata $(1)/usr/sbin/zte-wlan-caldata
	$(INSTALL_DATA) ./files/86_zte_wlan_caldata $(1)/lib/preinit/86_zte_wlan_caldata
endef

$(eval $(call BuildPackage,zte-wlan-caldata))
