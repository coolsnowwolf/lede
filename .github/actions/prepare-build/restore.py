"""Restore the host tools and cross compiler used by a previous LEDE build."""

import hashlib
import json
import os
from pathlib import Path
import platform
import re
import subprocess
import sys
import tempfile


STAGING = Path("staging_dir")
BOT = "github-actions[bot]"


def output(*args):
    return subprocess.check_output(args, text=True).strip()


def header_input(path):
    # headers_install exports UAPI and generated syscall headers. Keep Kbuild
    # inputs too, including the extra assembler headers copied on MIPS.
    return (path.startswith(("include/uapi/", "scripts/", "usr/include/",
                             "arch/mips/include/asm/"))
            or re.match(r"arch/[^/]+/(include/uapi/|kernel/syscalls/|tools/)", path)
            or path.endswith((".tbl", ".lds.S"))
            or re.fullmatch(r"(?:arch/[^/]+/|include/)?(?:Makefile.*|Kbuild|Kconfig.*)", path))


def header_patch(data):
    # A driver patch can also contain UAPI changes. Hash just those file
    # sections, in application order. Keep unfamiliar patch formats intact.
    parts = re.split(rb"(?m)(?=^--- \S+[^\n]*\n\+\+\+ \S+)", data)
    if len(parts) == 1 or b"GIT binary patch" in data or b"rename from " in data:
        return data
    selected = []
    for part in parts[1:]:
        paths = [line.split()[1].decode("utf-8", "replace") for line in part.split(b"\n", 2)[:2]]
        if any(header_input(p.partition("/")[2]) or "/" not in p for p in paths):
            selected.append(part.split(b"\ndiff --git ", 1)[0])
    return b"\n".join(selected)


def kernel_inputs(revision, roots):
    if not roots:
        return []
    entries = output("git", "ls-tree", "-r", revision, "--", *roots).splitlines()
    inputs, patches = [], []
    for entry in entries:
        meta, path = entry.split("\t", 1)
        overlay = re.search(r"/files(?:-\d+\.\d+)?/(.*)", path)
        if overlay:
            if header_input(overlay[1]):
                inputs.append(entry)
        elif path.endswith(".patch"):
            patches.append((path, meta.split()[2]))
        else:
            inputs.append(entry)
    # One git process for the whole patch stack, including historical tags.
    with subprocess.Popen(["git", "cat-file", "--batch"], stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE) as git:
        for path, oid in patches:
            git.stdin.write((oid + "\n").encode())
            git.stdin.flush()
            _, kind, size = git.stdout.readline().split()
            if kind != b"blob":
                raise ValueError(f"Unexpected patch object: {path}")
            data = git.stdout.read(int(size))
            if git.stdout.read(1) != b"\n":
                raise ValueError(f"Incomplete patch object: {path}")
            relevant = header_patch(data)
            if relevant:
                inputs.append((path, hashlib.sha256(relevant).hexdigest()))
        git.stdin.close()
        if git.wait():
            raise ValueError("Cannot read kernel patches")
    return inputs


def gcc_recipe(text, gcc):
    # Only fold simple version branches. Leave nested or unfamiliar make
    # expressions in the key rather than guessing how make will evaluate them.
    version = gcc.split("+")[0]
    major = version.split(".")[0]

    def select(match):
        value = version if match[1] == "PKG_VERSION" else major
        yes, _, no = match[3].partition("else\n")
        return yes if value == match[2] else no

    text = re.sub(r"^ifeq \(\$\((PKG_VERSION|GCC_MAJOR_VERSION)\),([\d.]+)\)\n"
                  r"((?:(?!if|endif|else ).*\n)*?)^endif$", select, text, flags=re.M)
    text = re.sub(r"\$\(filter ([0-9 ]+),\$\(GCC_MAJOR_VERSION\)\)",
                  lambda m: major if major in m[1].split() else "", text)
    # GCC_DIR is an alias for the release archive basename. GCC snapshots
    # introduced this spelling and moved the URL assignment above GCC_DIR.
    text = text.replace("PKG_SOURCE:=$(GCC_DIR).tar.xz",
                        "PKG_SOURCE:=$(PKG_NAME)-$(PKG_VERSION).tar.xz")
    text = text.replace(" \\\n\n", "\n\n")
    return [line.rstrip() for line in text.splitlines()
            if line.strip() and not line.lstrip().startswith(("#", "PKG_SOURCE_URL:="))]


def selected_inputs(trees, revision, gcc):
    major = gcc.split(".")[0]
    inputs = [("gcc", gcc)]
    roots = []
    for entry in trees:
        path = entry.split("\t", 1)[1]
        if path == "toolchain":
            continue
        if path == "include/version.mk":
            # The firmware release number is independent of the compiler.
            text = output("git", "show", f"{revision}:{path}")
            inputs.append((path, re.sub(r"(?m)^(VERSION_NUMBER:=.*?,)\d+\.\d+\.\d+\)$", r"\1)", text)))
        elif path.startswith("target/linux/"):
            if re.search(r"/(?:backport|pending|hack|patches|files)(?:-\d+\.\d+)?$", path):
                roots.append(path)
            elif path.endswith("/Makefile") or path.endswith("/target.mk"):
                # Target recipes can override the source, patch or overlay directories.
                inputs.append(entry)
        else:
            inputs.append(entry)

    gcc_paths = ["toolchain/", "toolchain/gcc/", "toolchain/gcc/initial/"]
    for entry in output("git", "ls-tree", revision, "--", *gcc_paths).splitlines():
        path = entry.split("\t", 1)[1]
        if path in ("toolchain/gcc", "toolchain/gcc/Config.in", "toolchain/gcc/Config.version"):
            continue
        if path.startswith("toolchain/gcc/patches-") and path != f"toolchain/gcc/patches-{major}.x":
            continue
        if path in ("toolchain/gcc/common.mk", "toolchain/gcc/initial/Makefile"):
            inputs.append((path, gcc_recipe(output("git", "show", f"{revision}:{path}"), gcc)))
        elif path == "toolchain/gcc/exclude-testsuite":
            patterns = output("git", "show", f"{revision}:{path}").splitlines()
            inputs.extend((path, line) for line in patterns if not line.startswith("gcc-*/gcc/testsuite/"))
        else:
            inputs.append(entry)
    return inputs + kernel_inputs(revision, roots)


def cache_names(settings, revision="HEAD"):
    # Use source tree IDs instead of the commit ID. Package updates should
    # reuse the toolchain, but kernel headers also depend on target patches.
    board, subtarget = settings.splitlines()[:2]
    config = Path(".config").read_text()
    series = re.findall(r"^CONFIG_LINUX_(\d+_\d+)=y$", config, re.M)
    paths = ["Makefile", "rules.mk", "config", "include/", "scripts", "tools", "toolchain",
             "target/linux/generic/", f"target/linux/{board}/", f"target/linux/{board}/{subtarget}/"]
    trees = output("git", "ls-tree", revision, "--", *paths).splitlines()
    if len(series) == 1:
        # A patch for another kernel series cannot affect these headers.
        suffix = "-" + series[0].replace("_", ".")
        trees = [t for t in trees if not re.search(r"-\d+\.\d+$", t) or t.endswith(suffix)]
    # Include options referenced by the actual build recipes, including
    # package selections which enable extra tools (e.g. kmod-b43).
    symbols = set(output("git", "grep", "-hoE", "CONFIG_[a-zA-Z0-9_-]+", revision,
                         "--", "rules.mk", "include/kernel*.mk", "include/hardening.mk",
                         "tools/*Makefile", "tools/*.mk",
                         "toolchain/*Makefile", "toolchain/*.mk").splitlines())
    options = [line for line in config.splitlines()
               if line.partition("=")[0] in symbols or line.startswith("CONFIG_LINUX_")]
    # Some installed tools contain absolute paths to the build workspace.
    host = ["v1", os.getcwd(), platform.machine(), Path("/etc/os-release").read_text(),
            output("gcc", "-dumpfullversion"), output("getconf", "GNU_LIBC_VERSION")]

    def name(inputs):
        key = [*host, inputs, settings, sorted(options)]
        digest = hashlib.sha256(json.dumps(key).encode()).hexdigest()
        return f"lede-toolchain-{board}-{subtarget}-{digest}.tar.zst"

    # Base files, device trees and image recipes are applied after toolchain installation.
    inputs = [t for t in trees if not t.endswith(("/base-files", "/dts", "/image"))]
    legacy = (name(inputs), name(trees))
    gcc = re.search(r'^CONFIG_GCC_VERSION="([0-9][^"]*)"$', config, re.M)
    if not gcc or len(series) != 1:
        return legacy[0], legacy
    return name(selected_inputs(trees, revision, gcc[1])), legacy


def release_asset(target, name, settings, env):
    # checkout fetches all tags. Only consider releases on this commit's history.
    tags = output("git", "tag", "--merged", "HEAD", "--sort=-version:refname",
                  "--list", f"{target}-*").splitlines()
    repo = env["GITHUB_REPOSITORY"]
    for tag in tags[:10]:
        if not re.fullmatch(rf"{re.escape(target)}-\d{{4}}\.\d{{2}}\.\d{{2}}-\d+\.\d+", tag):
            continue
        response = subprocess.run(["gh", "api", f"repos/{repo}/releases/tags/{tag}"],
                                  stdout=subprocess.PIPE, env=env, timeout=30)
        if response.returncode:
            continue  # A release can be deleted without removing its tag.
        release = json.loads(response.stdout)
        if (release["draft"] or release["author"]["login"] != BOT or
                release["target_commitish"] != output("git", "rev-parse", f"refs/tags/{tag}^{{commit}}")):
            continue
        for asset in release["assets"]:
            if (not asset["name"].startswith(f"lede-toolchain-{target}-") or
                    asset["state"] != "uploaded" or asset["uploader"]["login"] != BOT or
                    not asset.get("digest")):
                continue
            if asset["name"] == name:
                return tag, asset
            # Require the exact historical key and matching selected inputs.
            compatible, legacy = cache_names(settings, release["target_commitish"])
            if compatible == name and asset["name"] in legacy:
                return tag, asset
    return None


def restore(asset, toolchain, cross, enabled, env):
    with tempfile.TemporaryDirectory(dir=STAGING) as directory:
        tmp = Path(directory)
        archive = tmp / "cache.tar.zst"
        url = f"repos/{env['GITHUB_REPOSITORY']}/releases/assets/{asset['id']}"
        with archive.open("wb") as dest:
            subprocess.run(["gh", "api", "-H", "Accept: application/octet-stream", url],
                           stdout=dest, env=env, check=True, timeout=300)
        with archive.open("rb") as src:
            if "sha256:" + hashlib.file_digest(src, "sha256").hexdigest() != asset["digest"]:
                raise ValueError("toolchain archive checksum mismatch")
        install_archive(archive, toolchain, cross, enabled)


def install_archive(archive, toolchain, cross, enabled):
    with tempfile.TemporaryDirectory(dir=STAGING) as directory:
        tmp = Path(directory)
        subprocess.run(["tar", "--zstd", "--no-same-owner", "-xf", archive, "-C", tmp,
                        "host", toolchain], check=True)
        tools_stamp = tmp / "host/stamp" / (".tools_compile_" + enabled.replace(" ", ""))
        stamp = tmp / toolchain / "stamp/.toolchain_compile"
        for path in (tools_stamp, stamp, tmp / toolchain / "stamp/.gcc_final_installed",
                     tmp / "host/bin/flock", tmp / "host/bin/cmake"):
            if not path.is_file():
                raise ValueError(f"missing {path.name}")
        # Exercise both the compiler and libc before replacing the bootstrap tree.
        subprocess.run([tmp / "host/bin/cmake", "--version"], check=True, timeout=10)
        program = b'#include <stdio.h>\nint main(void) {return puts("ok");}\n'
        subprocess.run([tmp / toolchain / "bin" / (cross + "gcc"), "-x", "c", "-",
                        "-o", tmp / "test"], input=program, check=True, timeout=30,
                       env=dict(os.environ, STAGING_DIR=str((tmp / toolchain).resolve())))
        # timestamp.pl compares the aggregate stamps with fresh checkout mtimes.
        tools_stamp.touch()
        stamp.touch()
        for name in ("host", toolchain):
            if (STAGING / name).exists():
                (STAGING / name).rename(tmp / ("old-" + name))
            (tmp / name).rename(STAGING / name)


def main():
    gh_env = os.environ.copy()
    os.environ.pop("GH_TOKEN", None)
    settings = output("make", "-s", "val.BOARD", "val.SUBTARGET", "val.TOOLCHAIN_DIR_NAME",
                      "val.TARGET_CROSS", "val.tools_enabled", "val.TARGET_CFLAGS")
    board, subtarget, toolchain, cross, enabled, _ = settings.splitlines()
    target = f"{board}-{subtarget}"
    name, _ = cache_names(settings)
    print(f"Looking for {name}", flush=True)
    if sys.argv[1:] == ["--actions-cache"]:
        archive = Path("firmware") / name
        try:
            install_archive(archive, toolchain, cross, enabled)
        except (OSError, subprocess.SubprocessError, ValueError) as error:
            archive.unlink(missing_ok=True)
            print(f"::warning::Cannot use cached toolchain: {error}")
            return
        with open(os.environ["GITHUB_OUTPUT"], "a") as out:
            print("hit=true", file=out)
        with open(os.environ["GITHUB_STEP_SUMMARY"], "a") as summary:
            print(f"Reused host tools and toolchain from Actions cache `{name}`.", file=summary)
        return
    hit = False
    message = f"No matching release toolchain for {target}."
    try:
        match = release_asset(target, name, settings, gh_env)
        if match:
            tag, asset = match
            print(f"Restoring {asset['name']} from {tag}", flush=True)
            restore(asset, toolchain, cross, enabled, gh_env)
            hit = True
            message = f"Reused host tools and toolchain from `{tag}`."
    except (OSError, subprocess.SubprocessError, ValueError, KeyError, TypeError) as error:
        print(f"::warning::Cannot restore toolchain: {error}")
    print(message)
    with open(os.environ["GITHUB_STEP_SUMMARY"], "a") as summary:
        print(message, file=summary)
    with open(os.environ["GITHUB_OUTPUT"], "a") as out:
        print(f"hit={str(hit).lower()}\ntoolchain={toolchain}\nasset={name}", file=out)


if __name__ == "__main__":
    main()
