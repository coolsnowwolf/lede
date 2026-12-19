# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=zte-meshd
PKG_VERSION:=3.0.0
PKG_RELEASE:=19
PKG_FILE_DEPENDS:=$(CURDIR)/src $(CURDIR)/files
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define Package/zte-meshd
  SECTION:=net
  CATEGORY:=Network
  SUBMENU:=Wireless
  TITLE:=ZWRT Wi-Fi Mesh & EasyMesh Controller Daemon
  DEPENDS:=@TARGET_zte +kmod-mac80211 +iwinfo +libubox +libubus +libblobmsg-json \
           +ucode +ucode-mod-fs +ucode-mod-ubus +ucode-mod-uci +ucode-mod-uloop
endef

define Package/zte-meshd/conffiles
/etc/config/zte_mesh
endef

TARGET_CPPFLAGS += -I$(PKG_BUILD_DIR)/include
TARGET_CFLAGS += -std=gnu11 -Wall -Wextra -Werror -Os -ffunction-sections -fdata-sections
TARGET_LDFLAGS += -Wl,--gc-sections

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)/include/linux
	$(CP) ./src/* $(PKG_BUILD_DIR)/
	if [ -f "$(LINUX_DIR)/include/uapi/linux/zte_npu_ctl.h" ]; then \
		$(CP) "$(LINUX_DIR)/include/uapi/linux/zte_npu_ctl.h" \
			$(PKG_BUILD_DIR)/include/linux/zte_npu_ctl.h; \
	fi
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CPPFLAGS) $(TARGET_CFLAGS) \
		$(PKG_BUILD_DIR)/zte_mesh_crypto.c \
		$(PKG_BUILD_DIR)/zte_mesh_1905.c \
		$(PKG_BUILD_DIR)/zte_mesh_lldp.c \
		$(PKG_BUILD_DIR)/zte_mesh_transport.c \
		$(TARGET_LDFLAGS) -lubox -lubus -lblobmsg_json \
		-o $(PKG_BUILD_DIR)/zte-mesh-transport
	$(TARGET_CC) $(TARGET_CPPFLAGS) $(TARGET_CFLAGS) -Wall -Wextra \
		$(PKG_BUILD_DIR)/zte_mesh_upgrade.c \
		$(TARGET_LDFLAGS) \
		-o $(PKG_BUILD_DIR)/zte-mesh-upgrade
endef

define Package/zte-meshd/install
	$(INSTALL_DIR) $(1)/usr/sbin $(1)/usr/libexec/zte-mesh \
		$(1)/usr/share/zte-mesh/backends $(1)/usr/share/zte-mesh/protocols \
		$(1)/etc/config $(1)/etc/init.d $(1)/etc/uci-defaults \
		$(1)/etc/hotplug.d/button $(1)/etc/rc.wps
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/zte-mesh-transport $(1)/usr/libexec/zte-mesh/zte-mesh-transport
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/zte-mesh-upgrade $(1)/usr/libexec/zte-mesh/zte-mesh-upgrade
	$(INSTALL_BIN) ./files/zte-meshd.uc $(1)/usr/sbin/zte-meshd
	$(INSTALL_BIN) ./files/zte-mesh-survey.uc $(1)/usr/libexec/zte-mesh/zte-mesh-survey.uc
	$(INSTALL_DATA) ./files/backends/mt76.uc $(1)/usr/share/zte-mesh/backends/mt76.uc
	$(INSTALL_DATA) ./files/backends/ath11k.uc $(1)/usr/share/zte-mesh/backends/ath11k.uc
	$(INSTALL_DATA) ./files/backends/ath12k.uc $(1)/usr/share/zte-mesh/backends/ath12k.uc
	$(INSTALL_DATA) ./files/backends/mtwifi.uc $(1)/usr/share/zte-mesh/backends/mtwifi.uc
	$(INSTALL_DATA) ./files/backends/mac80211-generic.uc $(1)/usr/share/zte-mesh/backends/mac80211-generic.uc
	$(INSTALL_DATA) ./files/backends/fttr-omci.uc $(1)/usr/share/zte-mesh/backends/fttr-omci.uc
	$(INSTALL_DATA) ./files/protocols/registry.uc $(1)/usr/share/zte-mesh/protocols/registry.uc
	$(INSTALL_DATA) ./files/protocols/l2_generic.uc $(1)/usr/share/zte-mesh/protocols/l2_generic.uc
	$(INSTALL_CONF) ./files/zte_mesh.config $(1)/etc/config/zte_mesh
	chmod 0600 $(1)/etc/config/zte_mesh
	$(INSTALL_BIN) ./files/zte-meshd.init $(1)/etc/init.d/zte-meshd
	$(INSTALL_BIN) ./files/99-zte-meshd-sync $(1)/etc/uci-defaults/99-zte-meshd-sync
	$(INSTALL_DATA) ./files/wps.button $(1)/etc/hotplug.d/button/10-zte-mesh-wps
	$(INSTALL_BIN) ./files/10-zte-mesh.wps $(1)/etc/rc.wps/10-zte-mesh
endef

$(eval $(call BuildPackage,zte-meshd))
