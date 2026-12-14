# SPDX-License-Identifier: GPL-2.0-only
# ZTE ZXHN F7015TV3: ZX279133, 512 MiB DDR, 256 MiB SPI-NAND,
# RTL8221B 2.5 GbE + 3x 1 GbE, GN28L97 XG-PON BOSA and one POTS port.
# Preserve the full 4 MiB factory parameter tags partition. The 16 MiB
# kernel at 0x00900000 and 230 MiB UBI at 0x01900000 replace stock data;
# the last 1 MiB is excluded. Factory backups are needed for recovery.

define Device/zte_f7015tv3
  $(Device/zte-xgpon-onu-nand-ubi)
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN F7015TV3
  DEVICE_DTS := zx279133-zte-f7015tv3
  KERNEL_SIZE := 16384k
  SUPPORTED_DEVICES := zte,f7015tv3 zte,zxhn-f7015tv3
endef
TARGET_DEVICES += zte_f7015tv3
