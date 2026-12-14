# Community board drop-in profile for ZTE ZXHN G7715V5
# (ZX279133 + ZX279201 companion 2.5G/mini-OLT + QCN9224 Wi-Fi 7)
#
# Initial release builds RAM-only initramfs images (IMAGES := / ARTIFACTS :=)
# while SPI-NAND partitions remain read-only pending on-device SecBoot verification.

define Device/zte_g7715v5
  $(Device/zte-xgpon-onu)
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN G7715V5
  DEVICE_DTS := zx279133-zte-g7715v5
  DEVICE_DTS_CONFIG := config-1
  DEVICE_PACKAGES += kmod-zte-zx279201 kmod-ath12k ath12k-firmware-qcn9274 wpad-openssl
  SUPPORTED_DEVICES := zte,g7715v5 zte,zxhn-g7715v5 zte,zx279133-g7715v5
  IMAGES :=
  ARTIFACTS :=
endef
TARGET_DEVICES += zte_g7715v5
