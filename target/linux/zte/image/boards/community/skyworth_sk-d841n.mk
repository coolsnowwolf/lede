# SPDX-License-Identifier: GPL-2.0-only
#
# Skyworth SK-D841N (China Mobile GPON/XG-PON ONU with POTS, HW V2.0, vid=5/TDY0A):
#  - ZX279133 (dual Cortex-A53), 512 MiB DDR, 256 MiB SPI-NAND
#    (GigaDevice/ESMT ID c892c892, 128 KiB eraseblocks).
#  - Hardware is the SK-D840N TDY0A design (same board_info_id 5, same
#    RTL8226/RTL8221B 2.5G PHY on MDIO1 PHY 5, same 3x 1G internal GPHYs, same
#    dual USB 3.1) *plus* a Silicon Labs Si3218x SLIC on SPI0 for the POTS port,
#    which this firmware does not support.
#  - Flash layout differs from the D840N: stock `zxboot` (U-Boot 2.0.0
#    20240603233129) boots the *active* slot from /tagparam/flag_type
#    ("current : 0" -> kernel0 @ 0x00200000) and keeps an A/B pair of 32 MiB
#    kernel slots plus phoneapp0/1, osgi0/1, plugin_data and awifi partitions.
#    This profile therefore writes the 0x99999999 pure-FIT image to the
#    partition labelled `kernel1` (physically OEM kernel0 @ 0x00200000) and
#    reclaims the inactive OEM kernel1 slot (32 MiB @ 0x02200000) together
#    with the whole application tail (164 MiB @ 0x05c00000) as a concatenated
#    196 MiB shared dynamic UBI, identical in size to the D840N layout.
#  - Factory partitions `boot`, `parameter tags`, `middleware`, `usercfg`,
#    `others` and `wlan` are preserved read-only at their stock offsets for
#    multi-BOSA calibration (GN28L95/96/97, UX336x) loaded automatically from
#    the preserved JFFS2 data.
#  - Adaptive XG-PON/GPON/XGS-PON/1G-EPON/10G-EPON optical interface on
#    &pon_i2c (gpio0.7/0.8), txp-gpios gpio2.2, opsd-gpios gpio2.1.
#  - No Wi-Fi. POTS / VoIP (Si3218x SLIC, phoneapp0/1 slots) is NOT supported:
#    the phone LED is described but the port stays dead.

define Device/skyworth_sk-d841n
  $(Device/zte-xgpon-onu-zxboot-ubi)
  DEVICE_VENDOR := Skyworth
  DEVICE_MODEL := SK-D841N
  DEVICE_DTS := zx279133-skyworth-sk-d841n
  DEVICE_DTS_CONFIG := conf@133
  SUPPORTED_DEVICES := skyworth,sk-d841n
endef
TARGET_DEVICES += skyworth_sk-d841n
