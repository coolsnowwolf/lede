# SPDX-License-Identifier: GPL-2.0-only
#
# CMDC HX5-9saLite (OEM board "F627" HW V6.0):
#  - ZX279133 (dual Cortex-A53), 512 MiB DDR3, 256 MiB dual-flash
#    (boot-mode gated parallel Denali NAND strap=1 and SPI-NAND strap=3)
#  - Same zxboot pure-FIT kernel1 (32 MiB @ 0x02200000) + 211 MiB concatenated
#    shared dynamic UBI layout as the STAR SG350H, but zxboot (V32.AA1.04)
#    resolves the FIT configuration from the per-unit SOFT VID stored as
#    "ZXICVID" at others+0x400000 (0x00180491 and 0x00180191 observed) before
#    falling back to #conf@133.
#  - 1x 2.5G Realtek RTL8226 / RTL8221B (C45 @ MDIO1 PHY5) + 3x 1G + dual USB.

define Device/cmdc_hx5-9salite
  $(Device/zte-xgpon-onu-zxboot-ubi)
  DEVICE_VENDOR := CMDC
  DEVICE_MODEL := HX5-9saLite
  DEVICE_DTS := zx279133-cmdc-hx5-9salite
  # zxboot builds #conf@<SOFT VID> from that 8-digit id; emit every known id,
  # both unpadded forms and the zxboot fallback node so any unit matches.
  DEVICE_DTS_CONFIG := conf@00180491 conf@180491 conf@00180191 conf@180191 conf@133
  SUPPORTED_DEVICES += cmdc,hx5-9salite
endef
TARGET_DEVICES += cmdc_hx5-9salite
