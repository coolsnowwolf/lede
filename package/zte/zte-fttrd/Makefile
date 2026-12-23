# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

PKG_NAME:=zte-fttrd
PKG_VERSION:=1.0.0
PKG_RELEASE:=27
PKG_FILE_DEPENDS:=$(CURDIR)/src $(CURDIR)/files
PKG_LICENSE:=GPL-2.0-only

PKG_BUILD_PARALLEL:=1

include $(INCLUDE_DIR)/package.mk

define Package/zte-fttrd
  SECTION:=net
  CATEGORY:=Network
  SUBMENU:=PON & Optical
  TITLE:=ZTE ZX279201 + UX3326/UX3326S Native 64-bit FTTR Downlink OLT Daemon
  DEPENDS:=@TARGET_zte +kmod-zte-zx279201 +kmod-i2c-gpio +libubox +libubus +libuci +libblobmsg-json
endef

define Package/zte-fttrd/conffiles
/etc/config/zte_fttr
endef

TARGET_CFLAGS += -std=gnu11 -Wall -Wextra -Os -ffunction-sections -fdata-sections
TARGET_LDFLAGS += -Wl,--gc-sections

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) \
		$(PKG_BUILD_DIR)/zte_fttrd.c \
		$(PKG_BUILD_DIR)/ux3326.c \
		$(PKG_BUILD_DIR)/ux3326s.c \
		$(PKG_BUILD_DIR)/zx201_olt.c \
		$(PKG_BUILD_DIR)/zx201_dba.c \
		$(PKG_BUILD_DIR)/omci_olt.c \
		$(PKG_BUILD_DIR)/loid_auth.c \
		$(TARGET_LDFLAGS) -lubox -lubus -luci -lblobmsg_json \
		-o $(PKG_BUILD_DIR)/zte-fttrd
endef

define Package/zte-fttrd/install
	$(INSTALL_DIR) $(1)/usr/sbin $(1)/usr/libexec $(1)/etc/config $(1)/etc/init.d $(1)/etc/uci-defaults \
		$(1)/etc/hotplug.d/iface $(1)/etc/zte
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/zte-fttrd $(1)/usr/sbin/zte-fttrd
	$(INSTALL_BIN) ./files/zte-fttr-mgmt $(1)/usr/libexec/zte-fttr-mgmt
	$(INSTALL_DATA) ./files/60-zte-fttr-mgmt $(1)/etc/hotplug.d/iface/60-zte-fttr-mgmt
	$(INSTALL_DATA) ./files/UX3326.ini $(1)/etc/zte/UX3326.ini
	$(INSTALL_CONF) ./files/zte_fttr.config $(1)/etc/config/zte_fttr
	$(INSTALL_BIN) ./files/zte-fttrd.init $(1)/etc/init.d/zte-fttrd
	$(INSTALL_BIN) ./files/96_zte-fttr-bridge $(1)/etc/uci-defaults/96_zte-fttr-bridge
	$(INSTALL_BIN) ./files/97_zte-fttr-dba $(1)/etc/uci-defaults/97_zte-fttr-dba
endef

$(eval $(call BuildPackage,zte-fttrd))
