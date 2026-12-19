# SPDX-License-Identifier: GPL-2.0-only

define Device/zte_g7611v2
  $(Device/zte-xgpon-onu-nand-ubi)
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN G7611V2
  DEVICE_DTS := zx279133-zte-g7611v2
  KERNEL_SIZE := 16384k
  DEVICE_PACKAGES += \
	kmod-zte-zx279201 \
	kmod-mt7915e \
	kmod-mt7916-firmware \
	wpad-openssl \
	zte-wlan-caldata \
	zte-fttrd \
	zte-meshd \
	luci-app-zte-fttr \
	luci-app-zte-mesh
  SUPPORTED_DEVICES := zte,g7611v2 zte,zxhn-g7611v2
  IMAGES :=
endef
TARGET_DEVICES += zte_g7611v2
