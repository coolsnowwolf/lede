# SPDX-License-Identifier: GPL-2.0-only
# ZX279133 clocks, PHYs, XPCS, I2C, BTTL SEC and DSA core are provided by the ZTE target.
#
# Packaging rule:
#   After `make target/linux/compile` and `make package/kernel/linux/{clean,compile}`,
#   ALWAYS run `make package/install` BEFORE `make target/linux/install` (never in parallel).

PKG_CONFIG_DEPENDS += CONFIG_ZTE_NPU_VLAN_OFFLOAD

define KernelPackage/zte-npu
  SUBMENU:=Network Devices
  TITLE:=ZTE ZX279133 NPPT NPU and Ethernet driver
  DEPENDS:=@TARGET_zte +kmod-phylink +kmod-ptp
  KCONFIG:=CONFIG_ZTE_ZX279133_ETH=m
  FILES:=$(LINUX_DIR)/drivers/net/ethernet/zte/npu.ko
  AUTOLOAD:=$(call AutoLoad,30,npu,1)
  MODPARAMS.npu:=vlan_offload=$(if $(CONFIG_ZTE_NPU_VLAN_OFFLOAD),1,0)
endef

define KernelPackage/zte-npu/config
  config ZTE_NPU_VLAN_OFFLOAD
	bool "Enable ZTE ZX279133 NPPT hardware 802.1Q VLAN fastpath offload"
	depends on PACKAGE_kmod-zte-npu
	default y
	help
	  Enable hardware C-tag 802.1Q VLAN ingress/egress fastpath acceleration
	  in the ZX279133 NPPT NPU driver and flowtable offload module.
endef

define KernelPackage/zte-npu/description
 Core ZTE ZX279133 NPPT NPU, XMAC/SMAC, IDM DMA, PPU microcode loader,
 SE ZCAM/ERAM/SMMU0 tables, SSCH scheduler and PLCR hardware rate-limiter driver.
endef

$(eval $(call KernelPackage,zte-npu))

define KernelPackage/zte-zx279201
  SUBMENU:=Network Devices
  TITLE:=ZTE ZX279201 companion switch management interface
  DEPENDS:=@TARGET_zte @GPIO_SUPPORT
  KCONFIG:=CONFIG_SPI_ZX279133_SSP=m CONFIG_MFD_ZX279201=m
  FILES:= \
	$(LINUX_DIR)/drivers/spi/spi-zx279133-ssp.ko \
	$(LINUX_DIR)/drivers/mfd/zx279201.ko
  AUTOLOAD:=$(call AutoLoad,29,spi-zx279133-ssp zx279201,1)
endef

define KernelPackage/zte-zx279201/description
 ZTE ZX279133 SSP PIO controller and SPI management driver for the
 ZX279201 2.5G Ethernet companion switch.
endef

$(eval $(call KernelPackage,zte-zx279201))

define KernelPackage/leds-zx279133-sr
  SUBMENU:=$(LEDS_MENU)
  TITLE:=ZTE ZX279133 front-panel shift-register LEDs
  DEPENDS:=@TARGET_zte @GPIO_SUPPORT
  KCONFIG:=CONFIG_LEDS_ZX279133_SR=m
  FILES:=$(LINUX_DIR)/drivers/leds/leds-zx279133-sr.ko
  AUTOLOAD:=$(call AutoLoad,45,leds-zx279133-sr,1)
endef

define KernelPackage/leds-zx279133-sr/description
 GPIO-driven serial shift-register LED driver for ZTE ZX279133 boards
 with multi-LED front panels driven over DATA/CLK/LATCH lines.
endef

$(eval $(call KernelPackage,leds-zx279133-sr))

define KernelPackage/leds-zx279133-ledboard
  SUBMENU:=$(LEDS_MENU)
  TITLE:=ZTE ZX279133 SR7420 front-panel RGB LED MCU
  DEPENDS:=@TARGET_zte +kmod-i2c-core
  KCONFIG:=CONFIG_LEDS_ZX279133_LEDBOARD=m
  FILES:=$(LINUX_DIR)/drivers/leds/leds-zx279133-ledboard.ko
  AUTOLOAD:=$(call AutoLoad,45,leds-zx279133-ledboard,1)
endef

define KernelPackage/leds-zx279133-ledboard/description
 I2C front-panel RGB LED MCU driver for the ZTE ZXSLC SR7420.
endef

$(eval $(call KernelPackage,leds-zx279133-ledboard))

define KernelPackage/zte-fnoffload
  SUBMENU:=Network Devices
  TITLE:=ZTE ZX279133 NPPT flowtable hardware offload
  DEPENDS:=@TARGET_zte +kmod-zte-npu +kmod-nf-flow +kmod-nft-offload \
	+IPV6:kmod-nf-nat6 +kmod-ipip +IPV6:kmod-ip6-tunnel +IPV6:kmod-sit \
	+kmod-gre +IPV6:kmod-gre6 +kmod-vxlan +kmod-wireguard \
	+kmod-ipsec +kmod-ipsec4 +IPV6:kmod-ipsec6 +IPV6:kmod-xfrm-interface \
	+kmod-nft-xfrm
  KCONFIG:=CONFIG_ZTE_ZX279133_FNOFFLOAD=m
  FILES:=$(LINUX_DIR)/drivers/net/ethernet/zte/fnoffload.ko
  AUTOLOAD:=$(call AutoLoad,42,fnoffload)
  MODPARAMS.fnoffload:=vlan_offload=$(if $(CONFIG_ZTE_NPU_VLAN_OFFLOAD),1,0)
endef

define KernelPackage/zte-fnoffload/description
 Netfilter flowtable hardware offload frontend (IPv4/IPv6, VLAN, PPPoE,
 <= /64 NAT66 prefix translation, DSCP wash, and Smart SQM queue/PLCR binding).
endef

$(eval $(call KernelPackage,zte-fnoffload))

define KernelPackage/zte-rtl8372n
  SUBMENU:=Network Devices
  TITLE:=ZTE ZX279133 RTL8372N DSA switch driver
  DEPENDS:=@TARGET_zte +kmod-zte-npu +kmod-dsa
  KCONFIG:= \
	CONFIG_ZTE_ZX279133_LAN_CONDUIT=m \
	CONFIG_ZTE_ZX279133_RTL8372N=m
  FILES:= \
	$(LINUX_DIR)/drivers/net/ethernet/zte/zx279133-lan-conduit.ko \
	$(LINUX_DIR)/drivers/net/ethernet/zte/zx279133-rtl8372n.ko
  AUTOLOAD:=$(call AutoLoad,35,zx279133-lan-conduit zx279133-rtl8372n,1)
endef

define KernelPackage/zte-rtl8372n/description
 DSA switch driver for ZTE ZX279133 routers equipped with a Realtek RTL8372N
 external switch over 10G USXGMII / 10GBase-R (e.g. ZTE SR1010).
endef

$(eval $(call KernelPackage,zte-rtl8372n))

define KernelPackage/zte-direct-ge
  SUBMENU:=Network Devices
  TITLE:=ZTE ZX279133 direct SMAC Gigabit Ethernet port netdevs
  DEPENDS:=@TARGET_zte +kmod-zte-npu
  KCONFIG:=CONFIG_ZTE_ZX279133_DIRECT_GE=m
  FILES:=$(LINUX_DIR)/drivers/net/ethernet/zte/zx279133-ge.ko
  AUTOLOAD:=$(call AutoLoad,31,zx279133-ge,1)
endef

define KernelPackage/zte-direct-ge/description
 Physical Gigabit Ethernet RJ45 netdev driver (lan1..lan4) for ZX279133 boards
 connecting internal SMAC0..3 controllers directly through the shared NPPT
 datapath (e.g. STAR SG350H and homologous ONUs/routers).
endef

$(eval $(call KernelPackage,zte-direct-ge))

define KernelPackage/zte-npu-pon
  SUBMENU:=Network Devices
  TITLE:=ZTE ZX279133 XG-PON/XGS-PON/GPON/EPON native optical interface
  DEPENDS:=@TARGET_zte +kmod-zte-npu
  KCONFIG:=CONFIG_ZTE_ZX279133_PON=m
  FILES:=$(LINUX_DIR)/drivers/net/ethernet/zte/npu-pon.ko
  AUTOLOAD:=$(call AutoLoad,32,npu-pon)
endef

define KernelPackage/zte-npu-pon/description
 Native ZTE ZX279133 optical PON driver providing the pon network interface,
 GIC_SPI 6 interrupt-driven PLOAM/PON_LP engine, and /dev/zte-pon character
 device UAPI for OMCI and atomic T-CONT/GEM/VLAN datapath provisioning.
endef

$(eval $(call KernelPackage,zte-npu-pon))

define KernelPackage/npu-tun
  SUBMENU:=$(NETWORK_SUPPORT_MENU)
  TITLE:=NPU-accelerated TUN/TAP metapackage
  DEPENDS:=@TARGET_zte +kmod-tun +kmod-zte-npu
endef

define KernelPackage/npu-tun/description
 Compatibility metapackage pulling in kmod-tun (carrying the ZTE NPU
 ndo_xdp_xmit batched direct-injection fastpath) together with kmod-zte-npu
 for Mihomo, EasyTier, Tailscale, Sing-box, OpenVPN, and /dev/net/tun apps.
endef

$(eval $(call KernelPackage,npu-tun))
