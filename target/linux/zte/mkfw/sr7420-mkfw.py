#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""sr7420-mkfw.py - build the SR7420 vendor full-image package.

Layout (B slot, vendor header fixed at slot+0x43E0000):

    0x000000  U-Boot (patched8, 0x180000)
    0x180000  KERNEL_MAGIC (0x20)
    0x180020  AES-128-ECB(FIT padded to KERNEL_PAD=0xE7FFE0)
    0x1000000 squashfs rootfs (raw, 128 KiB padded)
    0x1800000..0x43E0000 0xFF fill
    0x43E0000 512 B vendor header

File total = 0x214 + 0x43E0000 = 71,172,628 B (0x43E0214).

The kernel FIT is kernel-only (no initramfs); the squashfs rootfs is a
separate segment so the kernel can mount it read-only and overlay it from
the vendor Plugin (jffs2) partition.

Inputs that are NOT part of this source tree (the project is not
out-of-the-box; see docs/sr7420.md and docs/ttl-flash-sr7420.md for
download/build instructions and SHA256 values):
    SR7420_UBOOT_BIN   patched U-Boot image (0x180000 bytes)
    SR7420_HEADER_BIN  512-byte vendor version-header template

Usage:
    SR7420_UBOOT_BIN=/path/sr7420-uboot.bin \
    SR7420_HEADER_BIN=/path/sr7420-header.bin \
    sr7420-mkfw.py <kernel.itb> <root.squashfs> <out.bin> [version]
"""

import os
import struct
import subprocess
import sys
import zlib
from pathlib import Path

PRE = 0x214
OUTER = bytes.fromhex("999999994444444455555555aaaaaaaa")
KMAGIC = bytes.fromhex("33333333cccccccc88888888dddddddd") + b"\xff" * 16
KEY = b"SR741082bcba1b49"
UBOOT_SIZE = 0x180000
BLOCK = 0x20000
KERNEL_PAD = 0xE7FFE0          # 0x20 + KERNEL_PAD == 0xE80000
FS_OFS = 0x1000000
HEADER_OFS = 0x43E0000
TOTAL = PRE + HEADER_OFS

# Known-good U-Boot builds: CRC32 of the 0x180000 blob that the packer writes
# into header+0x98 (cspboot and the flashers verify that field).
#
# U-Boot only changes when a bug fix really needs it -- the kernel changes far
# more often, so do NOT widen this list to "make a build go through".  When a
# new patched U-Boot is produced: add its crc32 here, in the zte-fwslot source
# allowlist (package/zte/zte-fwslot/src/zte-fwslot.c) and record it in the
# U-Boot version/whitelist section of docs/ttl-flash-sr7420.md.  Set
# SR7420_ALLOW_UNKNOWN_UBOOT=1 only for an intentional development build.
ALLOWED_UBOOT = {
    0xd8af8fc0: "patched7",   # boot-fallback hook version before bootfail counter
    0x3c693052: "patched8",   # current: bootfail/bootbser counter + force-A hook
}


def aes_ecb_encrypt(data, key):
    if len(data) % 16:
        raise SystemExit("AES input must be a multiple of 16 bytes")
    return subprocess.run(
        ["openssl", "enc", "-aes-128-ecb", "-nopad", "-nosalt", "-K", key.hex()],
        input=data, stdout=subprocess.PIPE, check=True).stdout


def aes_ecb_decrypt(data, key):
    return subprocess.run(
        ["openssl", "enc", "-d", "-aes-128-ecb", "-nopad", "-nosalt", "-K", key.hex()],
        input=data, stdout=subprocess.PIPE, check=True).stdout


def external_input(env, what):
    value = os.environ.get(env)
    if not value:
        raise SystemExit(
            "%s is not set: place the external %s outside this source tree "
            "and pass its path; see docs/sr7420.md (\"not out-of-the-box\") "
            "for the download link and SHA256" % (env, what))
    path = Path(value)
    if not path.is_file():
        raise SystemExit("%s points to a missing file: %s" % (env, path))
    return path


def build_header(header_path, enc, rootfs, uboot):
    hdr = bytearray(header_path.read_bytes())
    if len(hdr) != 512:
        raise SystemExit("SR7420_HEADER_BIN must be 512 bytes (vendor version header); see docs/sr7420.md")

    struct.pack_into("<I", hdr, 0x94, PRE)
    struct.pack_into("<I", hdr, 0x30, HEADER_OFS)
    struct.pack_into("<I", hdr, 0x34, KERNEL_PAD)
    struct.pack_into("<I", hdr, 0x38, PRE + UBOOT_SIZE + 0x20)
    struct.pack_into("<I", hdr, 0x3C, zlib.crc32(enc))
    struct.pack_into("<I", hdr, 0x40, len(rootfs))
    struct.pack_into("<I", hdr, 0x44, PRE + FS_OFS)
    struct.pack_into("<I", hdr, 0x48, zlib.crc32(rootfs))
    struct.pack_into("<I", hdr, 0x98, zlib.crc32(uboot))
    struct.pack_into("<I", hdr, 0xA4, zlib.crc32(hdr[:0xA4]))
    struct.pack_into("<I", hdr, 0x1FC, zlib.crc32(hdr[:0x1FC]))
    return hdr


def self_check(fit, enc, rootfs, hdr, out):
    assert len(enc) == KERNEL_PAD, len(enc)
    assert (0x20 + len(enc)) % BLOCK == 0
    assert len(rootfs) % BLOCK == 0
    dec = aes_ecb_decrypt(enc, KEY)
    assert dec[: len(fit)] == fit, "kernel round-trip mismatch"
    assert dec[len(fit):] == b"\xff" * (len(dec) - len(fit)), "kernel pad is not 0xff"
    assert rootfs[:4] == b"hsqs", "rootfs is not squashfs"
    assert struct.unpack_from("<I", hdr, 0x40)[0] == len(rootfs)
    assert struct.unpack_from("<I", hdr, 0x44)[0] == PRE + FS_OFS
    assert struct.unpack_from("<I", hdr, 0x48)[0] == zlib.crc32(rootfs)
    assert len(out) == TOTAL, (len(out), TOTAL)


def main():
    if len(sys.argv) < 4:
        raise SystemExit(__doc__)

    fit = Path(sys.argv[1]).read_bytes()
    rootfs = Path(sys.argv[2]).read_bytes()
    out_path = Path(sys.argv[3])
    version = sys.argv[4] if len(sys.argv) > 4 else None

    if len(fit) > KERNEL_PAD:
        raise SystemExit("kernel FIT %d > KERNEL_PAD %d" % (len(fit), KERNEL_PAD))

    uboot_path = external_input("SR7420_UBOOT_BIN", "patched U-Boot image")
    header_path = external_input("SR7420_HEADER_BIN", "vendor version header")
    uboot = uboot_path.read_bytes()
    if len(uboot) != UBOOT_SIZE:
        raise SystemExit("sr7420-uboot.bin must be %#x bytes" % UBOOT_SIZE)

    ucrc = zlib.crc32(uboot) & 0xffffffff
    uver = ALLOWED_UBOOT.get(ucrc)
    if uver is None:
        if os.environ.get("SR7420_ALLOW_UNKNOWN_UBOOT") != "1":
            raise SystemExit(
                "refusing unknown U-Boot crc %#010x (known-good: %s); "
                "update ALLOWED_UBOOT + zte-fwslot allowlist + "
                "docs/ttl-flash-sr7420.md"
                % (ucrc, ", ".join("%#010x=%s" % kv for kv in ALLOWED_UBOOT.items())))
        uver = "unknown"

    plain = fit + b"\xff" * (KERNEL_PAD - len(fit))
    enc = aes_ecb_encrypt(plain, KEY)

    rootfs = rootfs + b"\xff" * ((-len(rootfs)) % BLOCK)
    if len(rootfs) > HEADER_OFS - FS_OFS:
        raise SystemExit("rootfs %d does not fit in %#x" % (len(rootfs), HEADER_OFS - FS_OFS))

    body = uboot + KMAGIC + enc
    body = body.ljust(FS_OFS, b"\xff")
    body += rootfs
    body = body.ljust(HEADER_OFS, b"\xff")

    hdr = build_header(header_path, enc, rootfs, uboot)
    if version is not None:
        ver = version.encode()
        if len(ver) > 0x1C:
            raise SystemExit("version string too long")
        hdr[0x10 : 0x10 + len(ver)] = ver
        struct.pack_into("<I", hdr, 0xA4, zlib.crc32(hdr[:0xA4]))
        struct.pack_into("<I", hdr, 0x1FC, zlib.crc32(hdr[:0x1FC]))

    out = OUTER + b"\x00\x00\x00\x00" + bytes(hdr)
    out = out.ljust(PRE, b"\xff")
    out += body
    self_check(fit, enc, rootfs, hdr, out)

    out_path.write_bytes(out)
    print("wrote %s size=%#x kernel=%d rootfs=%d uboot=%s(%#010x)" %
          (out_path, len(out), len(fit), len(rootfs), uver, ucrc))


if __name__ == "__main__":
    main()
