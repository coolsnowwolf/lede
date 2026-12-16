# SPDX-License-Identifier: GPL-2.0-only
# U-Boot reads only 15 MiB of the 16 MiB kernel partition.

define Device/zte_g100s-17n3
  $(Device/zte-xgpon-onu-nand-ubi)
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXEN G100S-17N3
  DEVICE_DTS := zx279133-zte-g100s-17n3
  DEVICE_COMPAT_VERSION := 2.0
  DEVICE_COMPAT_MESSAGE := 464 MiB single-system UBI layout (mtd7 16 MiB kernel + mtd8 464 MiB ubi)
  KERNEL_SIZE := 15360k
  DEVICE_PACKAGES += kmod-zte-zx279201 kmod-gpio-pca953x
  DEVICE_PACKAGES += kmod-mt7996e kmod-mt7990-firmware wpad-openssl iw iwinfo uboot-envtools
  SUPPORTED_DEVICES := zte,g100s-17n3 zte,zxen-g100s-17n3
endef
TARGET_DEVICES += zte_g100s-17n3
