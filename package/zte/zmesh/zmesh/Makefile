# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

PKG_NAME:=zmesh
PKG_VERSION:=1.1.0
PKG_RELEASE:=20
PKG_LICENSE:=GPL-2.0-only
PKG_FILE_DEPENDS:=$(CURDIR)/include $(CURDIR)/src $(CURDIR)/files

PKG_CONFIG_DEPENDS:= \
	CONFIG_ZMESH_BUILD_FULL \
	CONFIG_ZMESH_ENABLE_DLOPEN \
	CONFIG_ZMESH_BUILTIN_EASYMESH \
	CONFIG_ZMESH_BUILTIN_TPLINK_TPDS \
	CONFIG_ZMESH_BUILTIN_ZTE_OEM \
	CONFIG_ZMESH_BUILTIN_ZML2 \
	CONFIG_ZMESH_BUILTIN_ZMESH_EXT \
	CONFIG_ZMESH_BUILTIN_OWRT_UBUS \
	CONFIG_ZMESH_BUILTIN_AIMESH \
	CONFIG_ZMESH_ZTE_ROOMPON

include $(INCLUDE_DIR)/package.mk

define Package/zmesh/Default
  SECTION:=net
  CATEGORY:=Network
  SUBMENU:=Wireless
  URL:=https://github.com/fxfall/zmesh
endef

# zmeshd hands struct zmesh_mod_host_api to the modules in libzmeshd_ir.so and
# in zmesh-mod-*, and those builtin in the library are not version checked at
# run time. The struct grows between releases, so only packages of the same
# release may be installed together: zmeshd and the modules require this very
# zmeshd-ir, and zmeshd-ir refuses the older zmeshd that did not say so yet
# (apk only, opkg has no versioned conflict here).
ZMESH_REL:=$(PKG_VERSION)-r$(PKG_RELEASE)

define Package/zmeshd-ir
  $(call Package/zmesh/Default)
  TITLE:=ZMesh Modular IR Protocol Translator (libzmeshd_ir + profiles)
  EXTRA_DEPENDS:=$(if $(CONFIG_USE_APK),!zmeshd (<$(ZMESH_REL)))
  DEPENDS:=+ZMESH_ZTE_ROOMPON:libjson-c +ZMESH_ZTE_ROOMPON:zlib
endef

define Package/zmeshd-ir/description
  Stateless bidirectional protocol & device-profile IR translator (libzmeshd_ir.so)
  supporting WFA EasyMesh R1-R3+ (IEEE 1905.1a), TP-Link TPDS (00:0A:EB),
  ZTE OEM (00:19:C6), ZML2, ZMesh-Ext v1 (02:5A:4D), agentless OpenWrt ubus-HTTP,
  and ASUS AiMesh (F8:32:E4). Supports compile-time pruning or dynamic .so modules.
endef

define Package/zmeshd-ir/config
	if PACKAGE_zmeshd-ir
	config ZMESH_BUILD_FULL
		bool "Build full protocol suite into zmeshd-ir (all builtin modules)"
		default y
		help
		  Compile all zmeshd-ir protocol translator modules into libzmeshd_ir.so.
		  Disable this option to prune per vendor protocol and save flash/RAM,
		  or install only required zmesh-mod-*.so packages.

	config ZMESH_ENABLE_DLOPEN
		bool "Enable runtime dlopen() loading of /usr/lib/zmesh/modules/*.so"
		default y

	config ZMESH_ZTE_ROOMPON
		bool "ZTE OEM: RoomPON master for stock ZTE FTTR slaves"
		default y if TARGET_zte
		default n
		help
		  Stock ZTE FTTR slaves (G1615 family) register and are managed
		  over RoomPON (TCP 23003/23002) by the zte_oem module inside
		  zmeshd, also with Mesh off (zmeshd --mgmt-only). Links json-c
		  and zlib into the module. This only builds it in: it stays off
		  until zmesh.roompon.enabled is set.

	if !ZMESH_BUILD_FULL
	config ZMESH_BUILTIN_EASYMESH
		bool "Builtin: Standard WFA EasyMesh R1-R3+ (IEEE 1905.1a)"
		default y

	config ZMESH_BUILTIN_TPLINK_TPDS
		bool "Builtin: TP-Link EasyMesh / TPDS (OUI 00:0A:EB)"
		default n

	config ZMESH_BUILTIN_ZTE_OEM
		bool "Builtin: ZTE OEM 1905 Extensions (OUI 00:19:C6)"
		default n

	config ZMESH_BUILTIN_ZML2
		bool "Builtin: ZMesh Native L2 (ZML2)"
		default n

	config ZMESH_BUILTIN_ZMESH_EXT
		bool "Builtin: Optional ZMesh-Ext v1 Bridge (OUI 02:5A:4D)"
		default n

	config ZMESH_BUILTIN_OWRT_UBUS
		bool "Builtin: Zero-Inject QWRT / OpenWrt ubus-HTTP (0x88CC + /ubus)"
		default n

	config ZMESH_BUILTIN_AIMESH
		bool "Builtin: Zero-Inject QMesh / ASUS AiMesh (OUI F8:32:E4, TCP/UDP 7788)"
		default n
	endif
	endif
endef

define Package/zmeshd
  $(call Package/zmesh/Default)
  TITLE:=ZMesh Controller Daemon (zmeshd)
  DEPENDS:=+ip-bridge +zmeshd-ir
  EXTRA_DEPENDS:=zmeshd-ir (=$(ZMESH_REL))
endef

define Package/zmeshd/description
  Hardware-agnostic POSIX C11 Wi-Fi Mesh controller daemon (zmeshd) powered by
  zmeshd-ir, Linux AF_PACKET + BPF filtering, Unix Socket JSON-RPC, and generic
  roam.d hooks. Zero NPU coupling and zero hard dependency on zmesh-agent.
endef

define Package/zmeshd/conffiles
/etc/config/zmesh
endef

define Package/zmesh-ctl
  $(call Package/zmesh/Default)
  TITLE:=ZMesh Cross-Platform JSON-RPC CLI
endef

define ZMeshModPackage
define Package/zmesh-mod-$(1)
  $$(call Package/zmesh/Default)
  TITLE:=zmeshd-ir Dynamic Module: $(2)
  DEPENDS:=+zmeshd-ir $(4)
  EXTRA_DEPENDS:=zmeshd-ir (=$$(ZMESH_REL))
endef

define Package/zmesh-mod-$(1)/install
	$$(INSTALL_DIR) $$(1)/usr/lib/zmesh/modules
	$$(INSTALL_BIN) $$(PKG_BUILD_DIR)/mod_$(3).so \
		$$(1)/usr/lib/zmesh/modules/mod_$(3).so
endef
endef

$(eval $(call ZMeshModPackage,easymesh,WFA EasyMesh R1-R3+,easymesh))
$(eval $(call ZMeshModPackage,tplink-tpds,TP-Link TPDS (00:0A:EB),tplink_tpds))
$(eval $(call ZMeshModPackage,zte-oem,ZTE OEM 1905 (00:19:C6),zte_oem,+ZMESH_ZTE_ROOMPON:libjson-c +ZMESH_ZTE_ROOMPON:zlib))
$(eval $(call ZMeshModPackage,zml2,ZMesh Native L2 (ZML2),zml2))
$(eval $(call ZMeshModPackage,zmesh-ext,Optional ZMesh-Ext v1 Bridge (WIP),zmesh_ext))
$(eval $(call ZMeshModPackage,owrt-ubus,Zero-Inject QWRT / OpenWrt ubus-HTTP,owrt_ubus))
$(eval $(call ZMeshModPackage,aimesh,Zero-Inject QMesh / ASUS AiMesh (F8:32:E4),aimesh))

TARGET_CPPFLAGS += -I$(PKG_BUILD_DIR)/include
TARGET_CFLAGS += -std=gnu11 -Wall -Wextra -Werror -Os

BUILTIN_CFLAGS := -DZMESH_MOD_BUILTIN
BUILTIN_SRCS :=

ifneq ($(CONFIG_ZMESH_ENABLE_DLOPEN),y)
  BUILTIN_CFLAGS += -DZMESH_STATIC_ONLY -ffunction-sections -fdata-sections
  DAEMON_DL_FLAGS := -Wl,--gc-sections
else
  # Preserve exported core 1905.1/common symbols for dynamically loaded mod_*.so
  DAEMON_DL_FLAGS := -ldl -rdynamic
endif

ifneq ($(or $(CONFIG_ZMESH_BUILD_FULL),$(CONFIG_ZMESH_BUILTIN_EASYMESH)),)
  BUILTIN_CFLAGS += -DZMESH_BUILTIN_MOD_EASYMESH
  BUILTIN_SRCS += $(PKG_BUILD_DIR)/src/modules/proto_easymesh.c
endif
ifneq ($(or $(CONFIG_ZMESH_BUILD_FULL),$(CONFIG_ZMESH_BUILTIN_TPLINK_TPDS)),)
  BUILTIN_CFLAGS += -DZMESH_BUILTIN_MOD_TPLINK_TPDS
  BUILTIN_SRCS += $(PKG_BUILD_DIR)/src/modules/proto_tplink_tpds.c
endif
ifneq ($(or $(CONFIG_ZMESH_BUILD_FULL),$(CONFIG_ZMESH_BUILTIN_ZTE_OEM)),)
  BUILTIN_CFLAGS += -DZMESH_BUILTIN_MOD_ZTE_OEM
  BUILTIN_SRCS += $(PKG_BUILD_DIR)/src/modules/proto_zte_oem.c
endif
ifneq ($(or $(CONFIG_ZMESH_BUILD_FULL),$(CONFIG_ZMESH_BUILTIN_ZML2)),)
  BUILTIN_CFLAGS += -DZMESH_BUILTIN_MOD_ZML2
  BUILTIN_SRCS += $(PKG_BUILD_DIR)/src/modules/proto_zml2.c
endif
ifneq ($(or $(CONFIG_ZMESH_BUILD_FULL),$(CONFIG_ZMESH_BUILTIN_ZMESH_EXT)),)
  BUILTIN_CFLAGS += -DZMESH_BUILTIN_MOD_ZMESH_EXT
  BUILTIN_SRCS += $(PKG_BUILD_DIR)/src/modules/proto_zmesh_ext.c
endif
ifneq ($(or $(CONFIG_ZMESH_BUILD_FULL),$(CONFIG_ZMESH_BUILTIN_OWRT_UBUS)),)
  BUILTIN_CFLAGS += -DZMESH_BUILTIN_MOD_OWRT_UBUS
  BUILTIN_SRCS += $(PKG_BUILD_DIR)/src/modules/proto_owrt_ubus.c
endif
ifneq ($(or $(CONFIG_ZMESH_BUILD_FULL),$(CONFIG_ZMESH_BUILTIN_AIMESH)),)
  BUILTIN_CFLAGS += -DZMESH_BUILTIN_MOD_AIMESH
  BUILTIN_SRCS += $(PKG_BUILD_DIR)/src/modules/proto_aimesh.c
endif

# RoomPON in the zte_oem module (builtin and mod_zte_oem.so)
RP_SRCS :=
RP_CFLAGS :=
RP_LIBS :=
ifeq ($(CONFIG_ZMESH_ZTE_ROOMPON),y)
  RP_SRCS := \
	$(PKG_BUILD_DIR)/src/modules/zte_roompon/roompon.c \
	$(PKG_BUILD_DIR)/src/modules/zte_roompon/rp_proto.c \
	$(PKG_BUILD_DIR)/src/modules/zte_roompon/rp_ev.c \
	$(PKG_BUILD_DIR)/src/modules/zte_roompon/rp_bb.c
  RP_CFLAGS := -DZMESH_ZTE_ROOMPON -I$(PKG_BUILD_DIR)/src/modules/zte_roompon
  RP_LIBS := -ljson-c -lz
  ifneq ($(or $(CONFIG_ZMESH_BUILD_FULL),$(CONFIG_ZMESH_BUILTIN_ZTE_OEM)),)
    BUILTIN_CFLAGS += $(RP_CFLAGS)
    BUILTIN_SRCS += $(RP_SRCS)
    BUILTIN_LIBS := $(RP_LIBS)
  endif
endif

COMMON_SRCS := \
	$(PKG_BUILD_DIR)/src/common/zmesh_common.c \
	$(PKG_BUILD_DIR)/src/common/zmesh_crypto.c \
	$(PKG_BUILD_DIR)/src/common/zmesh_1905.c
TRANS_SRCS := \
	$(PKG_BUILD_DIR)/src/translator/zmeshd_ir.c \
	$(PKG_BUILD_DIR)/src/translator/zmeshd_ir_builtins.c
DAEMON_SRCS := \
	$(PKG_BUILD_DIR)/src/daemon/zmeshd_net.c \
	$(PKG_BUILD_DIR)/src/daemon/zmeshd_datapath.c \
	$(PKG_BUILD_DIR)/src/daemon/zmeshd_local_hapd.c \
	$(PKG_BUILD_DIR)/src/daemon/zmeshd_roam.c \
	$(PKG_BUILD_DIR)/src/daemon/zmeshd_main.c

DYN_MODS := easymesh tplink_tpds zte_oem zml2 zmesh_ext owrt_ubus aimesh

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./include ./src $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CPPFLAGS) $(TARGET_CFLAGS) $(BUILTIN_CFLAGS) -fPIC -shared \
		-Wl,-soname,libzmeshd_ir.so \
		$(COMMON_SRCS) $(TRANS_SRCS) $(BUILTIN_SRCS) \
		$(TARGET_LDFLAGS) $(BUILTIN_LIBS) $(if $(CONFIG_ZMESH_ENABLE_DLOPEN),-ldl) \
		-o $(PKG_BUILD_DIR)/libzmeshd_ir.so
	$(TARGET_CC) $(TARGET_CPPFLAGS) $(TARGET_CFLAGS) $(BUILTIN_CFLAGS) \
		$(DAEMON_SRCS) \
		-L$(PKG_BUILD_DIR) -lzmeshd_ir -Wl,-rpath,/usr/lib \
		$(TARGET_LDFLAGS) $(DAEMON_DL_FLAGS) \
		-o $(PKG_BUILD_DIR)/zmeshd
	$(TARGET_CC) $(TARGET_CPPFLAGS) $(TARGET_CFLAGS) \
		$(PKG_BUILD_DIR)/src/common/zmesh_common.c \
		$(PKG_BUILD_DIR)/src/cli/zmesh_ctl_main.c \
		$(TARGET_LDFLAGS) \
		-o $(PKG_BUILD_DIR)/zmesh-ctl
	$(TARGET_CC) $(TARGET_CPPFLAGS) $(TARGET_CFLAGS) \
		$(PKG_BUILD_DIR)/src/cli/zmesh_upgrade_main.c \
		$(TARGET_LDFLAGS) \
		-o $(PKG_BUILD_DIR)/zmesh-upgrade
	$(foreach m,$(DYN_MODS),$(TARGET_CC) $(TARGET_CPPFLAGS) $(TARGET_CFLAGS) -fPIC -shared \
		$(PKG_BUILD_DIR)/src/modules/proto_$(m).c \
		$(if $(filter zte_oem,$(m)),$(RP_CFLAGS) $(RP_SRCS)) \
		$(TARGET_LDFLAGS) -L$(PKG_BUILD_DIR) -lzmeshd_ir \
		$(if $(filter zte_oem,$(m)),$(RP_LIBS)) \
		-o $(PKG_BUILD_DIR)/mod_$(m).so && ) true
endef

define Package/zmeshd-ir/install
	$(INSTALL_DIR) $(1)/usr/lib \
		$(1)/usr/lib/zmesh/modules \
		$(1)/usr/share/zmesh/profiles
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/libzmeshd_ir.so $(1)/usr/lib/libzmeshd_ir.so
	$(INSTALL_DATA) ./src/profiles/*.json $(1)/usr/share/zmesh/profiles/
endef

define Package/zmeshd/install
	$(INSTALL_DIR) $(1)/usr/sbin \
		$(1)/usr/libexec/zmesh/hooks.d/roam.d \
		$(1)/etc/config \
		$(1)/etc/init.d \
		$(1)/etc/hotplug.d/button \
		$(1)/etc/uci-defaults \
		$(1)/lib/upgrade/keep.d
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/zmeshd $(1)/usr/sbin/zmeshd
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/zmesh-upgrade $(1)/usr/sbin/zmesh-upgrade
	$(INSTALL_CONF) ./files/zmesh.config $(1)/etc/config/zmesh
	$(INSTALL_BIN) ./files/zmeshd.init $(1)/etc/init.d/zmeshd
	$(INSTALL_BIN) ./files/zmesh-backhaul.init $(1)/etc/init.d/zmesh-backhaul
	$(INSTALL_BIN) ./files/50-zmesh-wps $(1)/etc/hotplug.d/button/50-zmesh-wps
	$(INSTALL_BIN) ./files/90-zmesh-migrate $(1)/etc/uci-defaults/90-zmesh-migrate
	$(INSTALL_BIN) ./files/sync-local-wifi.uc $(1)/usr/libexec/zmesh/sync-local-wifi
	$(INSTALL_BIN) ./files/10-bridge-fdb.sh $(1)/usr/libexec/zmesh/hooks.d/roam.d/10-bridge-fdb.sh
	$(INSTALL_DATA) ./files/zmeshd.keep $(1)/lib/upgrade/keep.d/zmeshd
ifeq ($(CONFIG_ZMESH_ZTE_ROOMPON),y)
	$(INSTALL_DIR) $(1)/usr/share/zmesh
	touch $(1)/usr/share/zmesh/roompon
endif
endef

define Package/zmesh-ctl/install
	$(INSTALL_DIR) $(1)/usr/bin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/zmesh-ctl $(1)/usr/bin/zmesh-ctl
endef

$(eval $(call BuildPackage,zmeshd-ir))
$(eval $(call BuildPackage,zmeshd))
$(eval $(call BuildPackage,zmesh-ctl))
$(eval $(call BuildPackage,zmesh-mod-easymesh))
$(eval $(call BuildPackage,zmesh-mod-tplink-tpds))
$(eval $(call BuildPackage,zmesh-mod-zte-oem))
$(eval $(call BuildPackage,zmesh-mod-zml2))
$(eval $(call BuildPackage,zmesh-mod-zmesh-ext))
$(eval $(call BuildPackage,zmesh-mod-owrt-ubus))
$(eval $(call BuildPackage,zmesh-mod-aimesh))
