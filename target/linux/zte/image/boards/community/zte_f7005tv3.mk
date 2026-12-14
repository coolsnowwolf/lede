# SPDX-License-Identifier: GPL-2.0-only
#
# ZTE ZXHN F7005TV3 (China Telecom non-Wi-Fi 10G-EPON ONU, HW V3.1, vid=4):
#  - ZX279133 (133s, dual Cortex-A53), 512 MiB DDR3, 256 MiB Winbond SPI-NAND.
#  - Preserves ALL 23 MiB factory partitions (u-boot 3M, others 2M, parameter tags 4M,
#    wlan 4M, usercfg 8M, dbus 2M) + top 1 MiB BBT region read-only.
#  - 16 MiB bare FIT kernel @ 0x01700000 + 216 MiB dynamic UBI @ 0x02700000.
#  - 1x 2.5GbE Realtek RTL8221B-VB-CG (0x001cc849 @ MDIO0 addr 0x1) + 3x 1GbE.
#  - 10G-EPON asymmetric BOSA (Semtech GN28L97) on I2C1 (gpio0.9/0.10, txp=gpio2.2).

define Device/zte_f7005tv3
  $(Device/zte-xgpon-onu-nand-ubi)
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN F7005TV3
  DEVICE_DTS := zx279133-zte-f7005tv3
  KERNEL_SIZE := 16384k
  SUPPORTED_DEVICES := zte,f7005tv3 zte,zxhn-f7005tv3
endef
TARGET_DEVICES += zte_f7005tv3
