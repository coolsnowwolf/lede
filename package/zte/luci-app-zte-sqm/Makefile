include $(TOPDIR)/rules.mk

LUCI_TITLE:=ZTE ZX279133/ZX279132 NPU Hardware SQM v5
LUCI_DESCRIPTION:=Zero-builtin NPU SQM v5: uniform 8-queue pass-through until external OAF rules load, 2028-bucket PLCR-4K, MAC behavior charts, and scheduled MAC guard
LUCI_DEPENDS:=@TARGET_zte_zx279133 +luci-base +sqm-npu-policy
PKG_VERSION:=2.2.0
PKG_RELEASE:=12

define Package/luci-app-zte-sqm/postinst
#!/bin/sh
mkdir -p "$${IPKG_INSTROOT}/www/luci-static/resources"
rm -rf "$${IPKG_INSTROOT}/www/luci-static/resources/zte-sqm-icons"
ln -sfn /tmp/run/sqm-npu-icons "$${IPKG_INSTROOT}/www/luci-static/resources/zte-sqm-icons"
[ -n "$${IPKG_INSTROOT}" ] || {
	rm -f /tmp/luci-indexcache.*
	rm -rf /tmp/luci-modulecache/
	/etc/init.d/ucitrack reload 2>/dev/null
	/etc/init.d/rpcd reload 2>/dev/null
	exit 0
}
endef

define Package/luci-app-zte-sqm/postrm
#!/bin/sh
[ -n "$${IPKG_INSTROOT}" ] || {
	[ -L /www/luci-static/resources/zte-sqm-icons ] && rm -f /www/luci-static/resources/zte-sqm-icons
	exit 0
}
endef

include $(TOPDIR)/feeds/luci/luci.mk

# call BuildPackage - OpenWrt buildroot signature
