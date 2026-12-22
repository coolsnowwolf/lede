"""Run with python3 -B -m unittest discover -s .github/actions/prepare-build."""

import os
from pathlib import Path
import tempfile
import unittest

import restore


class CacheKeyTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.addCleanup(os.chdir, os.getcwd())
        os.chdir(tmp.name)
        self.git("init", "-q")
        self.config("13.3.0")
        self.write("rules.mk", "CONFIG_GCC_VERSION")
        self.write("include/kernel-7.3", "7.3.10")
        self.write("include/version.mk", "VERSION_NUMBER:=$(if $(VERSION_NUMBER),$(VERSION_NUMBER),25.12.6)")
        self.write("toolchain/gcc/patches-13.x/001.patch", "active")
        self.write("toolchain/gcc/common.mk", "ifeq ($(PKG_VERSION),17.0.0)\nPKG_HASH:=abc\nendif")
        self.write("target/linux/zte/patches-7.3/001.patch", self.patch())
        self.initial = self.key()

    def git(self, *args):
        return restore.output("git", *args)

    def write(self, name, text):
        path = Path(name)
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text + "\n")

    def config(self, version):
        self.write(".config", f'CONFIG_LINUX_7_3=y\nCONFIG_GCC_VERSION="{version}"')

    def key(self):
        self.git("add", "include", "rules.mk", "target", "toolchain")
        return restore.cache_names("zte\nzx279133", self.git("write-tree"))

    def patch(self, driver="a", header="b"):
        return ("--- a/drivers/net/zte.c\n+++ b/drivers/net/zte.c\n@@ -1 +1 @@\n-x\n+" + driver +
                "\n--- a/include/uapi/linux/zte.h\n+++ b/include/uapi/linux/zte.h\n@@ -1 +1 @@\n-y\n+" + header)

    def test_inactive_inputs(self):
        self.write("include/version.mk", "VERSION_NUMBER:=$(if $(VERSION_NUMBER),$(VERSION_NUMBER),25.12.7)")
        self.write("toolchain/gcc/patches-17.x/001.patch", "unused")
        self.write("toolchain/gcc/common.mk", "ifeq ($(PKG_VERSION),17.0.0)\nPKG_HASH:=def\nendif")
        self.write("target/linux/zte/patches-7.3/001.patch", self.patch(driver="changed"))
        self.write("target/linux/zte/files/drivers/net/test.c", "driver")
        self.write("target/linux/zte/patches-6.18/001.patch", self.patch(header="inactive"))
        key, legacy = self.key()
        self.assertEqual(key, self.initial[0])
        self.assertNotEqual(legacy, self.initial[1])

    def test_active_inputs(self):
        for path, data in [
            ("toolchain/gcc/patches-13.x/001.patch", "changed"),
            ("toolchain/gcc/common.mk", "GCC_CONFIGURE += --new-option"),
            ("target/linux/zte/patches-7.3/001.patch", self.patch(header="changed")),
            ("target/linux/zte/files/include/uapi/linux/zte.h", "new"),
            ("target/linux/generic/files/scripts/headers_install.sh", "changed"),
            ("target/linux/zte/zx279133/files/arch/arm64/include/uapi/asm/test.h", "new"),
            ("include/kernel-7.3", "7.3.11"),
        ]:
            with self.subTest(path=path):
                old = Path(path).read_bytes() if Path(path).exists() else None
                self.write(path, data)
                self.assertNotEqual(self.key()[0], self.initial[0])
                if old is None:
                    Path(path).unlink()
                else:
                    Path(path).write_bytes(old)

    def test_snapshot(self):
        self.config("17.0.0+20261220")
        key, _ = self.key()
        self.assertNotEqual(key, self.initial[0])
        self.config("17.0.0+20261221")
        self.assertNotEqual(self.key()[0], key)
        self.config("17.0.0+20261220")
        self.write("toolchain/gcc/common.mk", "ifeq ($(PKG_VERSION),17.0.0)\nPKG_HASH:=def\nendif")
        self.assertNotEqual(self.key()[0], key)
