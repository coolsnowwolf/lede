# SPDX-License-Identifier: GPL-2.0-only
#
# STAR-NET SG659HZ (China Unicom XG-PON ONU, ZX279133):
#  - ZX279133 (dual Cortex-A53), 512 MiB DDR3, 256 MiB SPI-NAND.
#  - 1x 2.5GbE Motorcomm YT8821 (MDIO1 PHY5, reset gpio1.1) + 3x 1GbE
#    internal GE PHYs + dual USB + POTS/SLIC.
#  - MediaTek MT7916 Wi-Fi 6 DBDC (dual PCIe HIF 0x790a + 0x7906, 32 MiB
#    WOE @ 0x93000000) with read-only factory calibration in "wlan".
#  - OEM kernel0/A slot is only 6 MiB: the zxboot 0x99999999 pure-FIT kernel
#    must use lzma (usable size 0x580000 = 5.5 MiB after 4 spare blocks).
#    ZXICVID is 0x00080009, so emit a single conf@00080009.
#    The 2021.01 U-Boot also validates crc32(header[0x14:0x118]) at
#    0x118, so pass the extra-header-crc flag to zte-onu-kernel-slot.
#  - Preserves boot/others/parameter tags/wlan/usercfg/GN25L95_datas RO;
#    reclaims kernel1/B + rootfs0/1 + framework0/1 + apps + plugin into a
#    shared 230 MiB dynamic UBI (0x0e600000).

define Device/star_sg659hz
  $(Device/zte-xgpon-onu-zxboot-ubi)
  DEVICE_VENDOR := STAR
  DEVICE_MODEL := SG659HZ
  DEVICE_DTS := zx279133-star-sg659hz
  # zxboot builds #conf@<SOFT VID> from the 8-digit ZXICVID (0x00080009).
  # Keep a single configuration to match the stock FIT layout.
  DEVICE_DTS_CONFIG := conf@00080009
  KERNEL = kernel-bin | lzma | fit lzma $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb | zte-onu-kernel-slot 0x600000 0000200000006000000080000000000000008000000060000000e00000000000 extra-header-crc
  KERNEL_SIZE := 5632k
  DEVICE_PACKAGES := $(ZTE_ONU_COMMON_PACKAGES)
  DEVICE_PACKAGES += \
	kmod-mt7915e \
	kmod-mt7916-firmware \
	wpad-openssl \
	zte-wlan-caldata \
	$(ZTE_WIFI_MESH_PACKAGES)
  # Flash-write/rollback and zwrt-ppu-selftest validation are still pending;
  # submit initramfs-only for now.
  IMAGES :=
  SUPPORTED_DEVICES += star,sg659hz
endef
TARGET_DEVICES += star_sg659hz
