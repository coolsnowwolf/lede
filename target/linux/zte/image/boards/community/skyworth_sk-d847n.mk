# SPDX-License-Identifier: GPL-2.0-only
#
# Skyworth SK-D847N (China Mobile 10G PON + MT7916AN Wi-Fi 6, vid=2/TDY09):
# Stock zxboot (U-Boot 2021.01-svn294285) boots kernel1 (32 MiB @ 0x02200000)
# via #conf@133 paired with 196 MiB concatenated UBI (ubiconcat0 + ubiconcat1).

define Device/skyworth_sk-d847n
  $(Device/zte-xgpon-onu-zxboot-ubi)
  DEVICE_VENDOR := Skyworth
  DEVICE_MODEL := SK-D847N
  DEVICE_DTS := zx279133-skyworth-sk-d847n
  DEVICE_DTS_CONFIG := conf@133
  DEVICE_PACKAGES += \
	kmod-mt7915e \
	kmod-mt7916-firmware \
	wpad-openssl \
	zte-wlan-caldata \
	$(ZTE_WIFI_MESH_PACKAGES)
  SUPPORTED_DEVICES := skyworth,sk-d847n
endef
TARGET_DEVICES += skyworth_sk-d847n
