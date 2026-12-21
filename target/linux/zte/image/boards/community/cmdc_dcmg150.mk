# SPDX-License-Identifier: GPL-2.0-only
#
# CMDC DCMG150 (ZXIC ZX279133, 512 MiB DDR)
#  - 256 MiB parallel Denali NAND (boot-mode 1), stock zxboot-compatible
#    32 MiB pure-FIT kernel1 slot @ 0x02200000 + 185 MiB concatenated shared
#    dynamic UBI (reclaimed kernel0 + usercfg..plugin_data);
#    boot/others/parameter tags/security_plugin/GN25L95_datas stay read-only.
#  - 2.5G follows ZTE G7615AV5: Motorcomm YT8821 C45 PHY at MDIO1 PHY5 on
#    the ZX279201A companion switch's RJ45 XMAC3/SerDes3 (2500BASE-X), reached
#    over SSP0 with the switch innerport XMAC0 on 10GBASE-R to the SoC. Combo
#    PON, 3x 1G, LEDs and MT7916 Wi-Fi 6 also follow G7615AV5.
#  - Wi-Fi 6 uses the open-source mt76 stack (kmod-mt7915e + mt7916 firmware
#    + wpad-openssl), mutually exclusive with the closed-source mtwifi stack;
#    zte-wlan-caldata recovers the folded stock caldata read-only.
#  - SOFT VID 0x02080002 measured from others+0x400000 ("ZXIC SOFT VID");
#    the FIT carries that node plus its trimmed form and conf@133 fallback.
#    Older CMDC ids are kept for cross-flash compatibility.

define Device/cmdc_dcmg150
  $(Device/zte-xgpon-onu-zxboot-ubi)
  DEVICE_VENDOR := CMDC
  DEVICE_MODEL := DCMG150
  DEVICE_DTS := zx279133-cmdc-dcmg150
  ZTE_ONU_HEADER_LAYOUT := dcmg150
  DEVICE_DTS_CONFIG := conf@02080002 conf@2080002 conf@00080002 conf@00180491 conf@180491 conf@00180191 conf@180191 conf@133
  DEVICE_PACKAGES += \
	kmod-zte-zx279201 \
	kmod-i2c-gpio \
	kmod-leds-zx279133-sr \
	kmod-mt7915e \
	kmod-mt7916-firmware \
	wpad-openssl \
	zte-wlan-caldata \
	zte-fttrd \
	luci-app-zte-fttr \
	$(ZTE_WIFI_MESH_PACKAGES)
  SUPPORTED_DEVICES := cmdc,dcmg150
  # Hold back persistent flash images until on-device sysupgrade + rollback
  # verification is confirmed (initramfs still builds).
  IMAGES :=
endef
TARGET_DEVICES += cmdc_dcmg150
