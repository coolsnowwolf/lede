# SPDX-License-Identifier: GPL-2.0-only
#
# Copyright (C) 2006-2016 OpenWrt.org

OTHER_MENU:=Other modules

define KernelPackage/mt753x-switch
  SUBMENU:=Network Devices
  TITLE:=MediaTek MT7530/MT7531 switch support
  DEPENDS:=@TARGET_ramips_mt7621
  KCONFIG:=CONFIG_MT753X_GSW
  FILES:=$(LINUX_DIR)/drivers/net/ethernet/mt7621-vendor/mt753x/mt753x.ko
  AUTOLOAD:=$(call AutoLoad,40,mt753x,1)
endef

$(eval $(call KernelPackage,mt753x-switch))

define KernelPackage/mmc-mtk
  SUBMENU:=Other modules
  TITLE:=MediaTek SD/MMC Card Interface support
  DEPENDS:=@(TARGET_ramips_mt7620||TARGET_ramips_mt76x8||TARGET_ramips_mt7621) +kmod-mmc
  KCONFIG:= \
	CONFIG_MMC \
	CONFIG_MMC_CQHCI \
	CONFIG_MMC_HSQ \
	CONFIG_MMC_MTK
  FILES:= \
	$(LINUX_DIR)/drivers/mmc/host/cqhci.ko \
	$(LINUX_DIR)/drivers/mmc/host/mmc_hsq.ko \
	$(LINUX_DIR)/drivers/mmc/host/mtk-sd.ko
  AUTOLOAD:=$(call AutoProbe,cqhci mmc_hsq mtk-sd,1)
endef

define KernelPackage/mmc-mtk/description
  MediaTek(R) Secure digital and Multimedia card Interface.
  This is needed if support for any SD/SDIO/MMC devices is required.
endef

$(eval $(call KernelPackage,mmc-mtk))

define KernelPackage/pwm-mediatek
  SUBMENU:=Other modules
  TITLE:=MediaTek PWM support
  DEPENDS:=@TARGET_ramips_mt76x8
  KCONFIG:= \
	CONFIG_PWM=y \
	CONFIG_PWM_MEDIATEK
  FILES:=$(LINUX_DIR)/drivers/pwm/pwm-mediatek.ko
  AUTOLOAD:=$(call AutoProbe,pwm-mediatek)
endef

define KernelPackage/pwm-mediatek/description
  Generic PWM framework driver for Mediatek SoC.
endef

$(eval $(call KernelPackage,pwm-mediatek))

define KernelPackage/sdhci-mt7620
  SUBMENU:=Other modules
  TITLE:=MT7620 SDCI
  CONFLICTS:=kmod-mmc-mtk
  DEPENDS:=@(TARGET_ramips_mt7620||TARGET_ramips_mt76x8||TARGET_ramips_mt7621) +kmod-mmc
  KCONFIG:= \
	CONFIG_MTK_MMC \
	CONFIG_MTK_AEE_KDUMP=n \
	CONFIG_MTK_MMC_CD_POLL=n
  FILES:= \
	$(LINUX_DIR)/drivers/mmc/host/mtk-mmc/mtk_sd.ko
  AUTOLOAD:=$(call AutoProbe,mtk_sd,1)
endef

$(eval $(call KernelPackage,sdhci-mt7620))

I2C_RALINK_MODULES:= \
  CONFIG_I2C_RALINK:drivers/i2c/busses/i2c-ralink

define KernelPackage/i2c-ralink
  $(call i2c_defaults,$(I2C_RALINK_MODULES),59)
  TITLE:=Ralink I2C Controller
  DEPENDS:=+kmod-i2c-core @TARGET_ramips \
	@!(TARGET_ramips_mt7621||TARGET_ramips_mt76x8)
endef

define KernelPackage/i2c-ralink/description
 Kernel modules for enable ralink i2c controller.
endef

$(eval $(call KernelPackage,i2c-ralink))


I2C_MT7621_MODULES:= \
  CONFIG_I2C_MT7621:drivers/i2c/busses/i2c-mt7621

define KernelPackage/i2c-mt7628
  $(call i2c_defaults,$(I2C_MT7621_MODULES),59)
  TITLE:=MT7621/MT7628/MT7688 I2C Controller
  DEPENDS:=+kmod-i2c-core \
	@(TARGET_ramips_mt7621||TARGET_ramips_mt76x8)
endef

define KernelPackage/i2c-mt7628/description
  Driver support for I2C controller in the MediaTek
  MT7621/MT7628/MT7688 SoCs.
endef

$(eval $(call KernelPackage,i2c-mt7628))

define KernelPackage/dma-ralink
  SUBMENU:=Other modules
  TITLE:=Ralink GDMA Engine
  DEPENDS:=@TARGET_ramips @!TARGET_ramips_rt288x
  KCONFIG:= \
	CONFIG_DMADEVICES=y \
	CONFIG_RALINK_GDMA
  FILES:= \
	$(LINUX_DIR)/drivers/dma/virt-dma.ko \
	$(LINUX_DIR)/drivers/dma/ralink-gdma.ko
  AUTOLOAD:=$(call AutoLoad,52,ralink-gdma)
endef

define KernelPackage/dma-ralink/description
 Kernel modules for enable ralink gdma engine.
endef

$(eval $(call KernelPackage,dma-ralink))

define KernelPackage/dsa-mt7620
  SUBMENU:=$(NETWORK_DEVICES_MENU)
  TITLE:=MediaTek MT7620 integrated switch DSA support
  DEPENDS:=@TARGET_ramips_mt7620 +kmod-dsa
  CONFLICTS:=swconfig
  KCONFIG:= \
	CONFIG_NET_DSA_MT7620 \
	CONFIG_NET_DSA_TAG_RALINK
  FILES:= \
	$(LINUX_DIR)/drivers/net/ethernet/ralink/gsw_mt7620_dsa.ko \
	$(LINUX_DIR)/net/dsa/tag_ralink.ko
  AUTOLOAD:=$(call AutoProbe,tag_ralink gsw_mt7620_dsa)
endef

define KernelPackage/dsa-mt7620/description
 DSA support for the switch integrated in the MediaTek MT7620 SoC.
endef

$(eval $(call KernelPackage,dsa-mt7620))

define KernelPackage/hsdma-mtk
  SUBMENU:=Other modules
  TITLE:=MediaTek HSDMA Engine
  DEPENDS:=@TARGET_ramips @TARGET_ramips_mt7621
  KCONFIG:= \
	CONFIG_DMADEVICES=y \
	CONFIG_MTK_HSDMA
  FILES:= \
	$(LINUX_DIR)/drivers/dma/virt-dma.ko \
	$(LINUX_DIR)/drivers/dma/mediatek/hsdma-mt7621.ko
  AUTOLOAD:=$(call AutoLoad,53,hsdma-mt7621)
endef

define KernelPackage/hsdma-mtk/description
 Kernel modules for enable MediaTek hsdma engine.
endef

$(eval $(call KernelPackage,hsdma-mtk))

define KernelPackage/sound-mt7620
  TITLE:=MT7620 PCM/I2S Alsa Driver
  DEPENDS:=@TARGET_ramips @!TARGET_ramips_rt288x +kmod-sound-core +kmod-dma-ralink \
	+kmod-sound-soc-core +kmod-sound-soc-wm8960
  KCONFIG:= \
	CONFIG_SND_RALINK_SOC_I2S \
	CONFIG_SND_SIMPLE_CARD \
	CONFIG_SND_SIMPLE_CARD_UTILS
  FILES:= \
	$(LINUX_DIR)/sound/soc/ralink/snd-soc-ralink-i2s.ko \
	$(LINUX_DIR)/sound/soc/generic/snd-soc-simple-card.ko \
	$(LINUX_DIR)/sound/soc/generic/snd-soc-simple-card-utils.ko
  AUTOLOAD:=$(call AutoLoad,90,snd-soc-ralink-i2s snd-soc-simple-card)
  $(call AddDepends/sound)
endef

define KernelPackage/sound-mt7620/description
 Alsa modules for ralink i2s controller.
endef

$(eval $(call KernelPackage,sound-mt7620))


define KernelPackage/keyboard-sx951x
  SUBMENU:=Other modules
  TITLE:=Semtech SX9512/SX9513
  DEPENDS:=@TARGET_ramips_mt7621 +kmod-input-core
  KCONFIG:= \
	CONFIG_KEYBOARD_SX951X \
	CONFIG_INPUT_KEYBOARD=y
  FILES:=$(LINUX_DIR)/drivers/input/keyboard/sx951x.ko
  AUTOLOAD:=$(call AutoProbe,sx951x)
endef

define KernelPackage/keyboard-sx951x/description
 Enable support for SX9512/SX9513 capacitive touch controllers
endef

$(eval $(call KernelPackage,keyboard-sx951x))


define KernelPackage/mediatek-hnat
  SUBMENU:=Network Devices
  TITLE:=MT7621 vendor hardware NAT
  DEPENDS:=@TARGET_ramips_mt7621 +kmod-nf-conntrack +kmod-nf-nat
  KCONFIG:=CONFIG_NET_MEDIATEK_HNAT
  FILES:=$(LINUX_DIR)/drivers/net/ethernet/mt7621-vendor/mtk_hnat/mtkhnat.ko
  AUTOLOAD:=$(call AutoProbe,mtkhnat,1)
endef

$(eval $(call KernelPackage,mediatek-hnat))
