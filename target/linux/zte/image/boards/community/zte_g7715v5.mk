# Community board drop-in profile for ZTE ZXHN G7715V5
# (ZX279133 + ZX279201 companion 2.5G/mini-OLT + QCN9224 Wi-Fi 7)
#
# Persistent NAND layout: 16 MiB raw FIT at the start of the OEM kernel1
# slot (0x1700000) plus a shared 217 MiB UBI partition at 0x2700000.
# The OEM kernel1 tail, kernel2/rootfs2, osgi1/osgi2 and plugin_data are
# replaced by the UBI partition; there is no vendor fallback system left.

define Device/zte_g7715v5
  $(Device/zte-xgpon-onu-nand-ubi)
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN G7715V5
  DEVICE_DTS := zx279133-zte-g7715v5
  DEVICE_DTS_CONFIG := config-1
  KERNEL_SIZE := 16384k
  DEVICE_PACKAGES += kmod-zte-zx279201 kmod-leds-zx279133-sr \
	kmod-ath12k ath12k-firmware-qcn9274 wpad-openssl \
	zte-fttrd luci-app-zte-fttr \
	$(ZTE_WIFI_MESH_PACKAGES)
  SUPPORTED_DEVICES := zte,g7715v5 zte,zxhn-g7715v5 zte,zx279133-g7715v5
endef
TARGET_DEVICES += zte_g7715v5
