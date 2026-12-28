# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

PKG_NAME:=luci-app-an-sqm
PKG_VERSION:=0.3.1
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only
PKG_FILE_DEPENDS:=$(CURDIR)/root $(CURDIR)/src

include $(INCLUDE_DIR)/package.mk

define Package/luci-app-an-sqm
  SECTION:=luci
  CATEGORY:=LuCI
  SUBMENU:=3. Applications
  TITLE:=AN Smart SQM for Airoha AN7581
  KCONFIG:=CONFIG_NET_AIROHA_AN_SQM=y
  DEPENDS:=@TARGET_airoha_an7581 @KERNEL_DEBUG_FS +luci-base +rpcd +lua +luci-lib-jsonc +luci-lib-nixio +kmod-nft-offload +kmod-nft-queue +kmod-nf-conntrack-netlink +nftables-json +ip-full +tc-full +kmod-sched +kmod-sched-core +flock +firewall4
endef

define Package/luci-app-an-sqm/config
  if PACKAGE_luci-app-an-sqm
    config KERNEL_NET_AIROHA_FLOW_STATS
      bool "Enable per-flow Airoha NPU hardware counters"
      default n
      help
        Enable packet and byte samples for hardware-forwarded flows.
        This reserves 4096 entries in each AN7581 PPE SRAM bank,
        leaving 24576 hardware flow slots instead of 32768.
        With this option disabled AN SQM still selects hardware queues
        and checks bound descriptors, without claiming packet counts.
  endif
endef

define Package/luci-app-an-sqm/conffiles
/etc/an-sqm/settings.json
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CPPFLAGS) $(TARGET_CFLAGS) -std=c11 -D_GNU_SOURCE \
		$(PKG_BUILD_DIR)/*.c -o $(PKG_BUILD_DIR)/an-sqm-l7d $(TARGET_LDFLAGS)
endef

define Package/luci-app-an-sqm/install
	$(CP) ./root/* $(1)/
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/an-sqm-l7d $(1)/usr/sbin/
	chmod 0600 $(1)/etc/an-sqm/settings.json
	chmod 0755 $(1)/usr/sbin/an-sqm $(1)/etc/init.d/an-sqm $(1)/usr/libexec/rpcd/luci.an-sqm \
		$(1)/usr/lib/an-sqm/monitor $(1)/etc/hotplug.d/iface/95-an-sqm
endef

define Package/luci-app-an-sqm/postinst
#!/bin/sh
[ -n "$$IPKG_INSTROOT" ] || {
	rm -f /tmp/luci-indexcache.*
	/etc/init.d/rpcd reload >/dev/null 2>&1 || :
}
exit 0
endef

$(eval $(call BuildPackage,luci-app-an-sqm))
