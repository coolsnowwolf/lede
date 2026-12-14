#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Pack an OpenWrt FIT image (and optional SquashFS rootfs) into the ZTE ZX279133 ONU vendor upgrade format.

The ZTE ZX279133 ONU vendor firmware structure (STAR SG350H/SG350 and homologous ONUs)
consists of a 480-byte (0x1e0) vendor header followed by an unencrypted
Flattened Image Tree (FIT) image (.itb), and an optional SquashFS rootfs aligned
to a 128KiB (0x20000) NAND eraseblock boundary.

Header layout (480 bytes = 0x1e0):
  0x000  Outer magic (16 bytes: 99 99 99 99 44 44 44 44 55 55 55 55 aa aa aa aa)
  0x010  Reserved / zero (20 bytes)
  0x024  Version string (e.g. "V1.3.1\0")
  0x030  Reserved / zero (32 bytes)
  0x050  Flag (uint32_le: 1)
  0x054  Total size of header + 16-byte aligned FIT read by U-Boot (uint32_le)
  0x058  FIT image size (uint32_le)
  0x05c  FIT image offset (uint32_le: 0x1e0 = 480)
  0x060  FIT image CRC32 (uint32_le)
  0x064  Rootfs offset from slot start (uint32_le: 0x20000-aligned, or 0)
  0x068  Total image size including rootfs (uint32_le)
  0x06c  Rootfs size in bytes (uint32_le: len(rootfs), or 0)
  0x070  Partition slot definitions (32 bytes)
  0x090  Product string (e.g. "STAR SG350H/SG350 Ver1.1\0")
  0x0aa  Reserved / zero (98 bytes)
  0x10c  Flag (uint32_le: 1)
  0x110  Header CRC32 (uint32_le: crc32(hdr[0x14:0x110]))
  0x114  Timestamp string (e.g. "20261118000000\0")
  0x128  Padding & tags (0x128-0x177)
  0x178  0xff fill to 0x1e0 (104 bytes)
"""

import argparse
import datetime
from pathlib import Path
import struct
import sys
import zlib

OUTER_MAGIC = bytes.fromhex("999999994444444455555555aaaaaaaa")
HEADER_SIZE = 0x1E0
NAND_ERASESIZE = 0x20000
SLOT_PART_BOUNDS = bytes.fromhex(
    "0000200000000002000020020000000000002002000000020000200400000000"
)
TAG_SECTION = bytes.fromhex(
    "ffffffffffffffff00000010ffff000056312e300000000000000000000000003133334700000000000000000000000000000000000000000330000000e0000243574657313730333238313030310000"
)


def crc32(data: bytes) -> int:
    return zlib.crc32(data) & 0xFFFFFFFF


def build_onu_header(
    fit_data: bytes,
    rootfs_data: bytes = b"",
    version: str = "V1.3.1",
    product: str = "ZXIC 133G_STAR UNI V1.3.1",
    timestamp: str = None,
    erasesize: int = NAND_ERASESIZE,
) -> tuple[bytes, int]:
    hdr = bytearray(HEADER_SIZE)

    hdr[0:16] = OUTER_MAGIC

    ver_b = version.encode("ascii", errors="replace")[:12]
    hdr[0x24 : 0x24 + len(ver_b)] = ver_b

    struct.pack_into("<I", hdr, 0x50, 1)

    fit_size = len(fit_data)
    aligned_fit_size = (fit_size + 15) & ~15
    fit_total_size = HEADER_SIZE + aligned_fit_size
    fit_crc = crc32(fit_data)

    if rootfs_data:
        rootfs_offset = (fit_total_size + erasesize - 1) & ~(erasesize - 1)
        rootfs_size = len(rootfs_data)
        image_total_size = rootfs_offset + rootfs_size
    else:
        rootfs_offset = 0
        rootfs_size = 0
        image_total_size = fit_total_size

    struct.pack_into("<I", hdr, 0x54, fit_total_size)
    struct.pack_into("<I", hdr, 0x58, fit_size)
    struct.pack_into("<I", hdr, 0x5C, HEADER_SIZE)
    struct.pack_into("<I", hdr, 0x60, fit_crc)
    struct.pack_into("<I", hdr, 0x64, rootfs_offset)
    struct.pack_into("<I", hdr, 0x68, image_total_size)
    struct.pack_into("<I", hdr, 0x6C, rootfs_size)

    hdr[0x70:0x90] = SLOT_PART_BOUNDS

    prod_b = product.encode("ascii", errors="replace")[:52]
    hdr[0x90 : 0x90 + len(prod_b)] = prod_b

    struct.pack_into("<I", hdr, 0x10C, 1)

    header_crc = crc32(hdr[0x14:0x110])
    struct.pack_into("<I", hdr, 0x110, header_crc)

    if not timestamp:
        timestamp = datetime.datetime.now().strftime("%Y%m%d%H%M%S")
    ts_b = timestamp.encode("ascii", errors="replace")[:14]
    hdr[0x114 : 0x114 + len(ts_b)] = ts_b

    hdr[0x128 : 0x128 + len(TAG_SECTION)] = TAG_SECTION
    hdr[0x178:HEADER_SIZE] = b"\xff" * (HEADER_SIZE - 0x178)

    return bytes(hdr), rootfs_offset


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", help="Input FIT image (.itb)")
    parser.add_argument("output", help="Output sysupgrade or kernel-slot package (.bin)")
    parser.add_argument("-r", "--rootfs", help="Optional SquashFS rootfs image")
    parser.add_argument(
        "--dummy-rootfs",
        action="store_true",
        help="Attach a 4 KiB stub SquashFS block (for zero-UART initramfs factory transit images)",
    )
    parser.add_argument("-v", "--version", default="V1.3.1", help="Version string")
    parser.add_argument(
        "-p", "--product", default="ZXIC 133G_STAR UNI V1.3.1", help="Product string"
    )
    parser.add_argument(
        "-e",
        "--erasesize",
        type=lambda x: int(x, 0),
        default=NAND_ERASESIZE,
        help="NAND eraseblock size in bytes (default: 0x20000 = 128KiB)",
    )
    parser.add_argument(
        "--slot-size",
        type=lambda x: int(x, 0),
        default=0,
        help="Optional target MTD partition size in bytes (e.g. 0x2000000 for 32MiB kernel1); 0 disables check",
    )
    parser.add_argument(
        "--spare-blocks",
        type=int,
        default=4,
        help="NAND bad-block spare eraseblocks reserved within --slot-size (default: 4 = 512KiB)",
    )
    parser.add_argument("-t", "--timestamp", help="Build timestamp (YYYYMMDDHHMMSS)")
    args = parser.parse_args()

    if args.rootfs and args.dummy_rootfs:
        sys.exit("--rootfs and --dummy-rootfs are mutually exclusive")

    input_path = Path(args.input)
    if not input_path.is_file():
        sys.exit(f"Input file not found: {args.input}")

    fit_data = input_path.read_bytes()
    if len(fit_data) < 8 or fit_data[:4] != bytes.fromhex("d00dfeed"):
        sys.exit("Input file is not a valid Flattened Image Tree (FIT) image")

    rootfs_data = b""
    if args.dummy_rootfs:
        rootfs_data = b"hsqs" + (b"\x00" * 4092)
    elif args.rootfs:
        rootfs_path = Path(args.rootfs)
        if not rootfs_path.is_file():
            sys.exit(f"Rootfs file not found: {args.rootfs}")
        rootfs_data = rootfs_path.read_bytes()

    hdr, rootfs_offset = build_onu_header(
        fit_data,
        rootfs_data=rootfs_data,
        version=args.version,
        product=args.product,
        timestamp=args.timestamp,
        erasesize=args.erasesize,
    )

    if rootfs_data:
        pad_len = rootfs_offset - HEADER_SIZE - len(fit_data)
        payload = hdr + fit_data + (b"\xff" * pad_len) + rootfs_data
    else:
        pad_len = (-len(fit_data)) % 16
        payload = hdr + fit_data + (b"\xff" * pad_len)

    if args.slot_size > 0:
        max_size = args.slot_size - max(args.spare_blocks, 0) * args.erasesize
        if max_size <= 0 or len(payload) > max_size:
            sys.exit(
                "the image does not fit the target slot (%#x): image %#x bytes "
                "(%.2f MiB), at most %#x (%.2f MiB, %d spare blocks; FIT %#x, rootfs %#x)"
                % (
                    args.slot_size,
                    len(payload),
                    len(payload) / 1048576.0,
                    max_size,
                    max_size / 1048576.0,
                    max(args.spare_blocks, 0),
                    len(fit_data),
                    len(rootfs_data),
                )
            )

    output_path = Path(args.output)
    output_path.write_bytes(payload)

    out_bytes = output_path.read_bytes()
    assert out_bytes[:16] == OUTER_MAGIC
    assert struct.unpack_from("<I", out_bytes, 0x5C)[0] == HEADER_SIZE
    assert struct.unpack_from("<I", out_bytes, 0x110)[0] == crc32(out_bytes[0x14:0x110])
    assert crc32(out_bytes[HEADER_SIZE : HEADER_SIZE + len(fit_data)]) == crc32(fit_data)

    print(
        f"Generated ZTE ONU firmware ({args.product}): {args.output} "
        f"({len(out_bytes)} bytes, FIT {len(fit_data)} bytes, "
        f"rootfs {len(rootfs_data)} bytes @ 0x{rootfs_offset:x}, "
        f"CRC32 0x{crc32(fit_data):08x})",
        file=sys.stderr,
    )


if __name__ == "__main__":
    main()
