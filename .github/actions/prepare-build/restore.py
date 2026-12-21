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
    return name(inputs), name(trees)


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
            # Older releases hashed the firmware directories too. Require both
            # their exact original key and matching toolchain inputs today.
            compatible, original = cache_names(settings, release["target_commitish"])
            if compatible == name and asset["name"] == original:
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
