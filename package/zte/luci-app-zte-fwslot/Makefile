# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk

LUCI_TITLE:=LuCI page to switch the firmware slot of the ZTE SR1010/SR7420
LUCI_DEPENDS:=+luci-base +zte-fwslot +zte-sr1010-shared-overlay @TARGET_zte_zx279133 @(TARGET_zte_zx279133_DEVICE_zte_zxslc-sr1010||TARGET_DEVICE_zte_zx279133_DEVICE_zte_zxslc-sr1010||TARGET_zte_zx279133_DEVICE_zte_zxslc-sr7420||TARGET_DEVICE_zte_zx279133_DEVICE_zte_zxslc-sr7420)
LUCI_PKGARCH:=all

PKG_RELEASE:=3
PKG_LICENSE:=GPL-2.0-only

include $(TOPDIR)/feeds/luci/luci.mk

# call BuildPackage - OpenWrt buildroot signature
