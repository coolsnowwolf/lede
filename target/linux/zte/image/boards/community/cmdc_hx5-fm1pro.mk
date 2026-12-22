# SPDX-License-Identifier: GPL-2.0-only
#
# CMDC HX5-FM1Pro (vid=155, Syzygy M6.17-OPEN prod-single-104 layout):
#  - ZX279132 (4x Cortex-A53), 512 MiB DDR3, 256 MiB SkyHigh SPI-NAND
#  - Syzygy M6.17-OPEN layout (conf@132SG inherited from
#    Device/zte-zx279132-onu-syzygy):
#      12 MiB kernel @ 0xd00000 + 1 MiB bootmeta + 104 MiB rootfs UBI +
#      125 MiB rootfs_data UBIFS
#  - NOT interchangeable with OEM BootWeb zte_hx5_fm1pro (40 MiB kernel @
#    0x1700000 + 192 MiB ubi @ 0x3f00000) or zte_g7615. Do NOT cross-flash.
#  - Keeps zte,hx5-fm1pro and zte,g7615 OUT of SUPPORTED_DEVICES to prevent
#    accidental cross-layout sysupgrade.

define Device/cmdc_hx5-fm1pro
  $(Device/zte-zx279132-onu-syzygy)
  DEVICE_VENDOR := CMDC
  DEVICE_MODEL := HX5-FM1Pro
  DEVICE_DTS := zx279132-cmdc-hx5-fm1pro
  DEVICE_PACKAGES += \
	kmod-mt7915e \
	kmod-mt7916-firmware \
	wpad-openssl \
	zte-wlan-caldata \
	$(ZTE_WIFI_MESH_PACKAGES)
  SUPPORTED_DEVICES := cmdc,hx5-fm1pro
endef
TARGET_DEVICES += cmdc_hx5-fm1pro
