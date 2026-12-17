#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Pack an OpenWrt kernel (+ optional rootfs) into the ZXSLC SR1010 format.

The output byte-for-byte matches the vendor upgrade package layout, so the
same file installs from the vendor web UI or from OpenWrt sysupgrade, letting
the two systems swap in place on dual-slot SR1010 or boot the 16 MiB kernel
slot (`--kernel-only`, `H_FS_SIZE = 0`) on merged UBI `sr1010-max`.

  0x000  outer magic (16 bytes)
  0x010  header_offset, 0 = unsigned package (vendor VerifySign is skipped)
  0x014  512-byte version header
  0x214  body: vendor U-Boot (0x180000)
                | kernel magic (32) + AES-128-ECB(FIT)
                | pad to erase block
                | [optional squashfs rootfs (plain) or dummy stub]

The vendor U-Boot decrypts the kernel before bootm and CRC-checks the U-Boot,
kernel and (when H_FS_SIZE > 0) rootfs regions. When H_FS_SIZE == 0, stage-2
U-Boot (`0x3262c: cbz w0, 0x32768`) skips the rootfs CRC check and boots the
FIT kernel directly while Linux mounts `ubi0:rootfs`. CRC-32 here is the
standard polynomial, which matches the vendor csp_crc32.
"""

import argparse
from pathlib import Path
import struct
import subprocess
import sys
import zlib

OUTER_MAGIC = bytes.fromhex("999999994444444455555555aaaaaaaa")
INNER_MAGIC = bytes.fromhex("333333336666666699999999cccccccc")
KERNEL_MAGIC = bytes.fromhex("33333333cccccccc88888888dddddddd") + b"\xff" * 16
KERNEL_KEY = "38c09ffb98".join(("SR1010", ""))  # SR101038c09ffb98

VER_HDR_SIZE = 0x200
UBOOT_SIZE = 0x180000
BLOCK = 0x20000

# Each stock firmware slot is 41 MiB (`sr1010-max` overrides to 16 MiB via
# `--slot-size 0x1000000`). The version header takes one more block after the
# body, and a few blocks may be bad, so keep room for both.
SLOT_SIZE = 0x2900000
SLOT_SPARE_BLOCKS = 8

BODY_OFS = 0x214          # body start in an unsigned package

H_VERSION = 0x10          # 32-byte version string
H_FW_SIZE = 0x30          # total body size
H_KERNEL_SIZE = 0x34
H_KERNEL_FILEOFS = 0x38   # absolute file offset of the kernel ciphertext
H_KERNEL_CRC = 0x3C
H_FS_SIZE = 0x40
H_FS_FILEOFS = 0x44       # absolute file offset of the rootfs
H_FS_CRC = 0x48
H_PRODUCT = 0x6C          # 52-byte product string
H_BOOT_INCLUDED = 0x8C    # non-zero asks the flasher to update U-Boot too
H_UBOOT_CRC = 0x98
H_CRC = 0xA4              # CRC over header[0:0xA4]
H_BUILD = 0xA8            # 16-byte build time
H_INNER_MAGIC = 0xF4
H_CRC2 = 0x1FC            # CRC over header[0:0x1FC], computed after H_CRC


def crc32(data):
    return zlib.crc32(data) & 0xFFFFFFFF


def put_u32(buf, ofs, value):
    struct.pack_into("<I", buf, ofs, value)


def put_str(buf, ofs, size, text):
    raw = text.encode("ascii")
    if len(raw) >= size:
        sys.exit("value too long for %#x-byte field: %r" % (size, text))
    buf[ofs:ofs + size] = raw + b"\0" * (size - len(raw))


def aes_ecb(plaintext, openssl):
    """AES-128-ECB with 0xff tail padding to a 16-byte multiple."""
    pad = (-len(plaintext)) % 16
    padded = plaintext + b"\xff" * pad
    out = subprocess.run(
        [openssl, "enc", "-aes-128-ecb", "-nopad", "-nosalt",
         "-K", KERNEL_KEY.encode().hex()],
        input=padded, stdout=subprocess.PIPE, check=True).stdout
    if len(out) != len(padded):
        sys.exit("openssl produced an unexpected ciphertext length")
    return out


# Patches for the vendor U-Boot of SR1010 FV1002B7.8000 (build Aug 17 2026).
# Every entry names the bytes it expects, so a different U-Boot is refused.
#
# 1. pdt_start_kernel copies the whole kernel region into a malloc'ed buffer
#    before decrypting it. U-Boot's heap is only 8 MiB, so a kernel FIT larger
#    than about 8.4 MiB fails with "malloc tmp_kernel failed". The buffer is
#    only scratch space and the vendor code never frees it, so use a fixed
#    address in unused RAM instead: movz x0, #0x9000, lsl #16 in place of
#    "bl malloc". RAM spans 0x80000000-0xa0000000 and U-Boot sits at the top.
# 2. Before decrypting, zteboot_do_settings() reads 512 KiB (0x80000) of mtd1
#    (tags) into hardcoded (CONFIG_SYS_LOAD_ADDR + SZ_16M) = 0x89000000..0x89080000.
#    Because the FIT image is loaded at 0x88020020, any FIT larger than
#    15.87 MiB (0xfdffe0, e.g. sr1010-max initramfs) gets 512 KiB overwritten
#    in RAM before decryption and fails bootm with "Bad Data Hash". Relocate
#    that 512 KiB scratch buffer to 0x8f800000..0x8f880000 (7.5 MiB below
#    tmp_kernel @ 0x90000000), giving FIT 119.8 MiB of contiguous headroom.
# 3. pdt_start_kernel sets fdt_high=86000000 to keep FDT below the high-RAM NPU
#    reserved-memory (0x9d500000..0xa0000000), but never sets initrd_high. As a
#    result, boot_ramdisk_high() relocates a 14+ MiB initrd to ~0x9df8f000,
#    clobbering idm_reserved (0x9d700000) and se_hash_reserved (0x9e100000) so
#    Linux cannot mark them no-map and npu.ko fails devm_ioremap_wc (-ENOMEM).
#    Redirect the unset-initrd_high branch at 0x11af0 to the built-in
#    no-relocate path (0x11b20), keeping initrd in-place inside the decrypted
#    FIT (~0x88500000..0x89400000, well above FDT and below reserved-memory).
UBOOT_PATCHES = (
    (0x11AF0, "e00000b4", "800100b4", "boot_ramdisk_high default no-relocate (keep initrd below 0x9d500000)"),
    (0x32B58, "9476ff97", "0000b2d2", "tmp_kernel scratch buffer at 0x90000000"),
    (0x33778, "1321b1d2", "13f1b1d2", "tags buffer end 0x89080000 -> 0x8f880000"),
    (0x33788, "0120b152", "01f0b152", "tags buffer log addr 0x89000000 -> 0x8f800000"),
    (0x33794, "0320b1d2", "03f0b1d2", "tags nand_read dst 0x89000000 -> 0x8f800000"),
    (0x337B8, "0020b1d2", "00f0b1d2", "tags scan start 0x89000000 -> 0x8f800000"),
    (0x338A0, "0021b1d2", "00f1b1d2", "tags miss sentinel 0x89080000 -> 0x8f880000"),
)


def patch_uboot(uboot):
    uboot = bytearray(uboot)
    for ofs, old, new, why in UBOOT_PATCHES:
        old, new = bytes.fromhex(old), bytes.fromhex(new)
        if uboot[ofs:ofs + len(old)] != old:
            sys.exit("U-Boot differs from the expected build at %#x (found %s, "
                     "expected %s): refusing to patch"
                     % (ofs, uboot[ofs:ofs + len(old)].hex(), old.hex()))
        uboot[ofs:ofs + len(new)] = new
        print("patched U-Boot %#x: %s -> %s (%s)" % (ofs, old.hex(), new.hex(), why),
              file=sys.stderr)
    return bytes(uboot)


def load_components(header_path, uboot_path):
    hdr = bytearray(Path(header_path).read_bytes())
    uboot = Path(uboot_path).read_bytes()
    if len(hdr) != VER_HDR_SIZE or hdr[H_INNER_MAGIC:H_INNER_MAGIC + 16] != INNER_MAGIC:
        sys.exit("invalid SR1010 header component")
    if (crc32(hdr[:H_CRC]) != struct.unpack_from("<I", hdr, H_CRC)[0] or
            crc32(hdr[:H_CRC2]) != struct.unpack_from("<I", hdr, H_CRC2)[0]):
        sys.exit("SR1010 header component CRC mismatch")
    if len(uboot) != UBOOT_SIZE or crc32(uboot) != struct.unpack_from("<I", hdr, H_UBOOT_CRC)[0]:
        sys.exit("SR1010 U-Boot component size/CRC mismatch")
    return hdr, uboot


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    components = Path(__file__).resolve().parents[4] / "package/zte/firmware"
    ap.add_argument("--header", default=str(components / "sr1010-header.bin"))
    ap.add_argument("--uboot", default=str(components / "sr1010-uboot.bin"))
    ap.add_argument("--kernel-only", action="store_true",
                    help="pack U-Boot + kernel only (H_FS_SIZE=0 for UBI rootfs)")
    ap.add_argument("--dummy-rootfs", action="store_true",
                    help="attach a 4 KiB stub rootfs (for initramfs factory transit images)")
    ap.add_argument("--slot-size", type=lambda x: int(x, 0), default=SLOT_SIZE,
                    help="target partition size in bytes (default: %#x)" % SLOT_SIZE)
    ap.add_argument("kernel", help="OpenWrt FIT image (.itb)")
    ap.add_argument("rootfs_or_output", help="squashfs root filesystem (or output path with --kernel-only/--dummy-rootfs)")
    ap.add_argument("output", nargs="?", help="output package path")
    ap.add_argument("-v", "--version", help="version string (default: template)")
    ap.add_argument("-p", "--product", help="product string (default: template)")
    ap.add_argument("-b", "--build", help="build time string (default: template)")
    ap.add_argument("--openssl", default="openssl", help="openssl binary")
    args = ap.parse_args()

    if args.kernel_only and args.dummy_rootfs:
        sys.exit("--kernel-only and --dummy-rootfs are mutually exclusive")

    if args.kernel_only or args.dummy_rootfs:
        output_path = args.output if args.output is not None else args.rootfs_or_output
        # Stage-2 zteboot_verify_fs (@ 0x2f75c) recognizes SquashFS magic "hsqs"
        # as fs_type=4 while keeping the dummy transit rootfs compact (4 KiB).
        rootfs = b"hsqs" + b"\x00" * 4092 if args.dummy_rootfs else b""
    else:
        if args.output is None:
            sys.exit("missing output argument (provide <kernel> <rootfs> <output>)")
        output_path = args.output
        rootfs = Path(args.rootfs_or_output).read_bytes()

    hdr, uboot = load_components(args.header, args.uboot)
    uboot = patch_uboot(uboot)
    fit = Path(args.kernel).read_bytes()

    enc_kernel = aes_ecb(fit, args.openssl)
    kernel_region = KERNEL_MAGIC + enc_kernel

    # Body: U-Boot | kernel region | pad to block | [optional rootfs]
    body = bytearray(uboot)
    body += kernel_region
    pad = (-len(body)) % BLOCK
    body += b"\xff" * pad
    fs_body_ofs = len(body)
    body += rootfs

    kernel_file_ofs = BODY_OFS + UBOOT_SIZE + len(KERNEL_MAGIC)
    fs_file_ofs = BODY_OFS + fs_body_ofs

    if args.version:
        put_str(hdr, H_VERSION, 32, args.version)
    if args.product:
        put_str(hdr, H_PRODUCT, 52, args.product)
    if args.build:
        put_str(hdr, H_BUILD, 16, args.build)

    max_body = args.slot_size - (1 + SLOT_SPARE_BLOCKS) * BLOCK
    if max_body <= 0 or len(body) > max_body:
        sys.exit("the image does not fit the target slot (%#x): body %#x bytes, "
                 "at most %#x (rootfs is %#x bytes)"
                 % (args.slot_size, len(body), max_body, len(rootfs)))

    fs_crc = crc32(rootfs) if len(rootfs) > 0 else 0

    put_u32(hdr, H_FW_SIZE, len(body))
    put_u32(hdr, H_KERNEL_SIZE, len(enc_kernel))
    put_u32(hdr, H_KERNEL_FILEOFS, kernel_file_ofs)
    put_u32(hdr, H_KERNEL_CRC, crc32(enc_kernel))
    put_u32(hdr, H_FS_SIZE, len(rootfs))
    put_u32(hdr, H_FS_FILEOFS, fs_file_ofs)
    put_u32(hdr, H_FS_CRC, fs_crc)
    put_u32(hdr, H_UBOOT_CRC, crc32(uboot))
    put_u32(hdr, H_BOOT_INCLUDED, 0)      # never update the dedicated bootloader partition

    put_u32(hdr, H_CRC, crc32(bytes(hdr[:H_CRC])))
    put_u32(hdr, H_CRC2, crc32(bytes(hdr[:H_CRC2])))

    out = bytearray(OUTER_MAGIC)
    out += struct.pack("<I", 0)           # header_offset = 0, unsigned
    out += hdr
    out += body

    Path(output_path).write_bytes(out)

    # Self-check: re-verify every CRC the bootloader validates.
    assert crc32(bytes(hdr[:H_CRC])) == struct.unpack_from("<I", hdr, H_CRC)[0]
    assert crc32(bytes(hdr[:H_CRC2])) == struct.unpack_from("<I", hdr, H_CRC2)[0]
    if len(rootfs) > 0:
        assert crc32(out[fs_file_ofs:fs_file_ofs + len(rootfs)]) == fs_crc
    else:
        assert struct.unpack_from("<I", hdr, H_FS_SIZE)[0] == 0
        assert struct.unpack_from("<I", hdr, H_FS_CRC)[0] == 0
    assert crc32(out[kernel_file_ofs:kernel_file_ofs + len(enc_kernel)]) == crc32(enc_kernel)

    print("wrote %s: %d bytes (body %#x, kernel %#x, rootfs %#x @ %#x)"
          % (output_path, len(out), len(body), len(enc_kernel),
             len(rootfs), fs_file_ofs), file=sys.stderr)


if __name__ == "__main__":
    main()
