# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

LUCI_TITLE:=LuCI support for ZWRT Mesh
LUCI_DEPENDS:=@TARGET_zte +luci-base +rpcd-mod-ucode +zte-meshd
LUCI_PKGARCH:=all

PKG_NAME:=luci-app-zte-mesh
PKG_VERSION:=3.0.0
PKG_RELEASE:=12
PKG_LICENSE:=GPL-2.0-only

include $(TOPDIR)/feeds/luci/luci.mk

# call BuildPackage - OpenWrt buildroot signature
