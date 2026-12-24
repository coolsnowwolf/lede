# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

LUCI_TITLE:=LuCI support for ZMesh (OpenWrt 25.12)
LUCI_DEPENDS:=+luci-base +rpcd-mod-ucode +zmeshd +zmesh-ctl
LUCI_PKGARCH:=all

PKG_NAME:=luci-app-zmesh
PKG_VERSION:=1.1.0
PKG_RELEASE:=10
PKG_LICENSE:=GPL-2.0-only
PKG_MAINTAINER:=fxfall <https://github.com/fxfall/zmesh>
PKG_URL:=https://github.com/fxfall/zmesh

define Package/luci-app-zmesh/postinst
#!/bin/sh
[ -n "$${IPKG_INSTROOT}" ] || {
	rm -f /tmp/luci-indexcache.*
	rm -rf /tmp/luci-modulecache/
	/etc/init.d/rpcd reload 2>/dev/null
	exit 0
}
endef

include $(TOPDIR)/feeds/luci/luci.mk

# call BuildPackage - OpenWrt buildroot signature
