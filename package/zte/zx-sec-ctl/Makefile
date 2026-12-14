# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk

PKG_NAME:=zx-sec-ctl
PKG_VERSION:=1.1
PKG_RELEASE:=2

PKG_MAINTAINER:=OpenWrt ZTE Port <dev@openwrt.org>
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define Package/zx-sec-ctl
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=ZX279133 BTTL SEC Queue 1 zero-copy, /dev/crypto & kTLS offload utility
  DEPENDS:=@TARGET_zte_zx279133
endef

define Package/zx-sec-ctl/description
  Userspace C11 zero-copy SDK, NIST/RFC/SM4 KAT self-test, Queue 1 WC-arena
  batch benchmark, /dev/crypto cryptodev self-test & benchmark, and native
  Linux kTLS hardware offload verifier for the ZTE ZX279133 BTTL SEC
  cryptographic engine (/dev/zx279133-sec & /dev/crypto).
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_CPPFLAGS) -std=c11 -O2 -Wall -Wextra \
		-D_GNU_SOURCE -I$(PKG_BUILD_DIR) \
		$(TARGET_LDFLAGS) \
		-o $(PKG_BUILD_DIR)/zx-sec-ctl $(PKG_BUILD_DIR)/zx_sec_ctl.c
endef

define Build/InstallDev
	$(INSTALL_DIR) $(1)/usr/include/linux $(1)/usr/include/crypto
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/zx279133_sec.h $(1)/usr/include/linux/zx279133_sec.h
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/cryptodev.h $(1)/usr/include/crypto/cryptodev.h
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/zx_sec_sdk.h $(1)/usr/include/zx_sec_sdk.h
endef

define Package/zx-sec-ctl/install
	$(INSTALL_DIR) $(1)/usr/bin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/zx-sec-ctl $(1)/usr/bin/zx-sec-ctl
endef

$(eval $(call BuildPackage,zx-sec-ctl))
