# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

LUCI_TITLE:=LuCI Support for ZTE ZX279133 Native PON v3.0
LUCI_DEPENDS:=@TARGET_zte +luci-base +zte-pon-tools
LUCI_PKGARCH:=all

PKG_NAME:=luci-app-zte-pon
PKG_VERSION:=3.0.0
PKG_RELEASE:=39
PKG_LICENSE:=GPL-2.0-only

include $(TOPDIR)/feeds/luci/luci.mk

# call BuildPackage - OpenWrt buildroot signature
