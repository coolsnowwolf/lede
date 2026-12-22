# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

LUCI_TITLE:=LuCI Support for ZTE Dedicated IPTV (Bridge / Pure-fw4 OMCProxy / MSD Hub)
LUCI_DEPENDS:=@TARGET_zte +luci-base +zte-iptv-omcproxy +zte-iptv-msd
LUCI_PKGARCH:=all

PKG_NAME:=luci-app-zte-iptv
PKG_VERSION:=2.0.0
PKG_RELEASE:=15
PKG_LICENSE:=GPL-2.0-only

define Package/luci-app-zte-iptv/prerm
#!/bin/sh
if [ -z "$${IPKG_INSTROOT}" ] && [ "$${PKG_UPGRADE}" != "1" ]; then
	if [ -x /usr/sbin/zte-iptv-ctl ]; then
		/usr/sbin/zte-iptv-ctl disable-all >/dev/null 2>&1 || true
	fi
fi
exit 0
endef

include $(TOPDIR)/feeds/luci/luci.mk

# call BuildPackage - OpenWrt buildroot signature
