# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=zte-audit
PKG_VERSION:=1.0.0
PKG_RELEASE:=9
PKG_FILE_DEPENDS:=$(CURDIR)/src $(CURDIR)/files
PKG_LICENSE:=GPL-2.0-only

PKG_BUILD_PARALLEL:=1

include $(INCLUDE_DIR)/package.mk

define Package/zte-audit
  SECTION:=net
  CATEGORY:=Network
  TITLE:=ZWRT ZX279133/ZX279132 NPU-Coordinated Zero-Polling L7 Behavior Audit
  DEPENDS:=@TARGET_zte_zx279133 +kmod-zte-fnoffload +zte-core +libubox +libubus
endef

define Package/zte-audit/description
  Zero-polling NPU-coordinated L7 behavior audit daemon (DNS, HTTP, TLS 1.2/1.3
  SNI/ALPN/ECH, ARMv8-CE QUIC v1/v2 Initial SNI, and NPU-SQM block events) over
  /dev/zx279133-ctl with 0% steady-state offloaded CPU overhead.
endef

define Package/zte-audit/conffiles
/etc/config/zte_audit
endef

TARGET_CFLAGS += -std=gnu11 -Wall -Wextra -Werror -Os -ffunction-sections -fdata-sections
TARGET_CPPFLAGS += -I$(PKG_BUILD_DIR)/include
TARGET_LDFLAGS += -Wl,--gc-sections

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)/include/linux
	$(CP) ./src/* $(PKG_BUILD_DIR)/
	$(CP) $(LINUX_DIR)/include/uapi/linux/zte_npu_ctl.h $(PKG_BUILD_DIR)/include/linux/zte_npu_ctl.h
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_CPPFLAGS) \
		$(PKG_BUILD_DIR)/zte_auditd.c \
		$(TARGET_LDFLAGS) -lztecore -lubox -lubus \
		-o $(PKG_BUILD_DIR)/zte-auditd
endef

define Package/zte-audit/install
	$(INSTALL_DIR) $(1)/usr/sbin $(1)/etc/config $(1)/etc/init.d
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/zte-auditd $(1)/usr/sbin/zte-auditd
	$(INSTALL_CONF) ./files/zte_audit.config $(1)/etc/config/zte_audit
	$(INSTALL_BIN) ./files/zte-audit.init $(1)/etc/init.d/zte-audit
endef

$(eval $(call BuildPackage,zte-audit))
