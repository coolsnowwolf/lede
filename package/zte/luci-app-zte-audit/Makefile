# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

LUCI_TITLE:=LuCI Support for ZWRT ZX279133/ZX279132 NPU Behavior Audit
LUCI_DEPENDS:=@TARGET_zte_zx279133 +luci-base +zte-audit
LUCI_PKGARCH:=all

PKG_NAME:=luci-app-zte-audit
PKG_VERSION:=1.0.0
PKG_RELEASE:=11
PKG_LICENSE:=GPL-2.0-only

include $(TOPDIR)/feeds/luci/luci.mk

# call BuildPackage - OpenWrt buildroot signature
