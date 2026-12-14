#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Generate a 16x16 app-icon sprite pack to embed into a ZOAF v3 oaf.db.

Input  : a compiled ZOAF v2/v3 ``oaf.db`` (app catalog + embedded domain/host
         records), optionally supplemented with text rules (``--cfg``) and an
         external user JSON override table (``--overrides``, mapping app_id or
         app name fragment -> official domain).
Output : ``sprite.webp``     (tile grid, default 24 columns x 16px)
         ``apps.json``       (``app_id -> [col, row]``, plus tile/cols/rows)
         ``apps-names.json`` (``app_id -> label``)

Icon resolution per app (first hit wins):
  1. https://<domain>/favicon.ico          2. https://<domain>/apple-touch-icon.png
  3. http://<domain>/favicon.ico           4. <link rel="icon"> of the homepage
  5. https://api.iowen.cn/favicon/<domain>.png
  6. https://www.google.com/s2/favicons?sz=64&domain=<domain>
Apps without a domain, or whose icon cannot be fetched, get a coloured letter
tile (first label char) baked into the same sprite. Known default-globe images
returned by fallback services are discarded so they never mask a real icon.

Examples
--------
  # 1) Generate icon pack directly from any ZOAF v2/v3 oaf.db
  python3 gen-app-icons.py --db oaf.db --out ./icons

  # 2) Optional text rules, user brand overrides JSON, and proxy/SOCKS
  python3 gen-app-icons.py --db oaf.db --cfg rules.src \
          --overrides ./my-brands.json --out ./icons \
          --proxy http://127.0.0.1:7897 --socks socks5h://127.0.0.1:7897

  # 3) Embed the icon pack into a ZOAF v3 oaf.db
  python3 package/zte/sqm-npu-policy/scripts/compile-oaf-db.py \
          -i rules.src -o oaf.db --icons-dir ./icons

Requires Pillow (``pip install pillow``) and, for favicon fetching, network
access to the target domains.
"""

from __future__ import annotations

import argparse
import io
import json
import os
import re
import socket
import subprocess
import sys
import urllib.parse
import urllib.request
from concurrent.futures import ThreadPoolExecutor, as_completed

from PIL import Image, ImageChops, ImageDraw, ImageFont, ImageStat

HTML_ICON_RE = re.compile(
    r'<link[^>]+rel=["\']?[^"\'>]*icon[^"\'>]*["\']?[^>]*href=["\']([^"\']+)["\']',
    re.I,
)
RULE_RE = re.compile(r"^(?:(\d+)\s+)?([^:\[\]]+?):\s*(\[.+\])(?:\s+(@?\S+))?$")
HOST_RE = re.compile(r"^[a-z0-9.-]+$")

FONTS = [
    "/System/Library/Fonts/PingFang.ttc",
    "/usr/share/fonts/opentype/noto/NotoSansCJK-Bold.ttc",
    "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc",
    r"C:\Windows\Fonts\msyh.ttc",
    r"C:\Windows\Fonts\msyhbd.ttc",
]
COLOURS = [
    (0xEF, 0x44, 0x44), (0xF9, 0x73, 0x16), (0xEA, 0xB3, 0x08),
    (0x10, 0xB9, 0x81), (0x06, 0xB6, 0xD4), (0x3B, 0x82, 0xF6),
    (0x63, 0x66, 0xF1), (0x94, 0xA3, 0xB8), (0xEC, 0x48, 0x99),
    (0x8B, 0x5C, 0xF6),
]


class Fetch:
    def __init__(self, proxy: str, socks: str, timeout: int):
        self.socks = socks
        self.timeout = timeout
        handler = urllib.request.ProxyHandler(
            {"http": proxy, "https": proxy} if proxy else {}
        )
        self.opener = urllib.request.build_opener(handler)

    def get(self, url: str) -> bytes | None:
        if self.socks:
            try:
                out = subprocess.run(
                    ["curl", "-x", self.socks, "-sL", "--max-time",
                     str(self.timeout), url],
                    capture_output=True,
                    timeout=self.timeout + 2,
                ).stdout
                if len(out) >= 64:
                    return out
            except Exception:
                pass
        try:
            req = urllib.request.Request(
                url,
                headers={
                    "User-Agent": "Mozilla/5.0 (compatible; zte-sqm-iconpack/1.0)",
                    "Accept": "image/*,*/*",
                },
            )
            with self.opener.open(req, timeout=self.timeout) as r:
                return r.read(262144)
        except Exception:
            return None

    def image(self, url: str) -> Image.Image | None:
        raw = self.get(url)
        if not raw or len(raw) < 64:
            return None
        try:
            im = Image.open(io.BytesIO(raw))
            im.load()
            return im.convert("RGBA")
        except Exception:
            return None


def clean_host(raw: str) -> str | None:
    h = raw.strip().lower()
    while h.startswith("*.") or h.startswith("."):
        h = h[2:] if h.startswith("*.") else h[1:]
    h = h.strip(".")
    if not h or "*" in h or "." not in h:
        return None
    if not HOST_RE.fullmatch(h) or h.split(".")[-1].isdigit():
        return None
    return h


def parse_db(path: str) -> tuple[dict[int, str], dict[int, list[str]]]:
    with open(path, "rb") as fp:
        data = fp.read()
    if len(data) < 28 or data[:4] != b"ZOAF":
        raise SystemExit("not a ZOAF database: %s" % path)
    ver = int.from_bytes(data[4:6], "little")
    if ver == 1:
        raise SystemExit("ZOAF v1 has no app_id catalog; please compile ZOAF v2/v3: %s" % path)
    if ver not in (2, 3):
        raise SystemExit("unsupported ZOAF version %d: %s" % (ver, path))
    rec_cnt = int.from_bytes(data[16:20], "little")
    plen = int.from_bytes(data[20:24], "little")
    if len(data) != 28 + plen:
        raise SystemExit("corrupt oaf.db length: %s" % path)
    payload = data[28:28 + plen]
    apps: dict[int, str] = {}
    doms: dict[int, list[str]] = {}
    off = 0
    for _ in range(rec_cnt):
        if off >= plen:
            raise SystemExit("corrupt oaf.db: truncated record table")
        kind = payload[off]
        if kind == 3:
            if off + 5 > plen:
                raise SystemExit("corrupt oaf.db: truncated kind=3 at %d" % off)
            aid = int.from_bytes(payload[off + 2:off + 4], "little")
            ll = payload[off + 4]
            if off + 5 + ll > plen:
                raise SystemExit("corrupt oaf.db: truncated label at %d" % off)
            apps[aid] = payload[off + 5:off + 5 + ll].decode("utf-8", "replace")
            off += 5 + ll
        elif kind == 1:
            if off + 6 > plen:
                raise SystemExit("corrupt oaf.db: truncated kind=1 at %d" % off)
            aid = int.from_bytes(payload[off + 3:off + 5], "little")
            slen = payload[off + 5]
            if off + 6 + slen > plen:
                raise SystemExit("corrupt oaf.db: truncated domain at %d" % off)
            host = clean_host(payload[off + 6:off + 6 + slen].decode("ascii", "ignore"))
            if host and host not in doms.setdefault(aid, []):
                doms[aid].append(host)
            off += 6 + slen
        elif kind == 2:
            if off + 18 > plen:
                raise SystemExit("corrupt oaf.db: truncated kind=2 at %d" % off)
            aid = int.from_bytes(payload[off + 4:off + 6], "little")
            nl, dl, rl, hl = payload[off + 14:off + 18]
            step = 18 + nl + dl + rl + hl
            if off + step > plen:
                raise SystemExit("corrupt oaf.db: truncated sig at %d" % off)
            if hl > 0:
                h_off = off + 18 + nl + dl + rl
                host = clean_host(payload[h_off:h_off + hl].decode("ascii", "ignore"))
                if host and host not in doms.setdefault(aid, []):
                    doms[aid].append(host)
            off += step
        elif kind == 4:
            if off + 6 > plen:
                raise SystemExit("corrupt oaf.db: truncated kind=4 at %d" % off)
            clen = int.from_bytes(payload[off + 4:off + 6], "little")
            if off + 6 + clen > plen:
                raise SystemExit("corrupt oaf.db: truncated icon chunk at %d" % off)
            off += 6 + clen
        elif kind == 5:
            if off + 20 > plen:
                raise SystemExit("corrupt oaf.db: truncated kind=5 at %d" % off)
            off += 20
        else:
            raise SystemExit("corrupt oaf.db: unknown kind %d at %d" % (kind, off))
    # Prefer shorter/root-like domains ahead of deep CDN subdomains
    for aid in doms:
        doms[aid].sort(key=lambda h: (h.count("."), len(h), h))
    return apps, doms


def parse_domains_cfg(path: str) -> dict[int, list[str]]:
    doms: dict[int, list[str]] = {}
    with open(path, encoding="utf-8", errors="replace") as fp:
        for line in fp:
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            m = RULE_RE.match(line)
            if not m or not m.group(1):
                continue
            aid = int(m.group(1))
            for sub in re.findall(r"\[([^\]]*)\]", m.group(3)):
                f = sub.split(";")
                if len(f) < 4:
                    continue
                for raw_h in f[3].split(","):
                    h = clean_host(raw_h)
                    if h and h not in doms.setdefault(aid, []):
                        doms[aid].append(h)
    for aid in doms:
        doms[aid].sort(key=lambda h: (h.count("."), len(h), h))
    return doms


def load_overrides(path: str, apps: dict[int, str]) -> dict[int, str]:
    """Load optional user JSON map {app_id_or_name_fragment: official_domain}."""
    with open(path, encoding="utf-8") as fp:
        raw = json.load(fp)
    if not isinstance(raw, dict):
        raise SystemExit("--overrides must be a JSON object mapping app_id/name -> domain")
    resolved: dict[int, str] = {}
    for key, val in raw.items():
        if not isinstance(key, str) or not isinstance(val, str):
            continue
        dom = clean_host(val)
        if not dom:
            continue
        if key.isdigit():
            aid = int(key)
            if aid in apps:
                resolved[aid] = dom
            continue
        best: tuple[int, int] | None = None
        for aid, nm in apps.items():
            short = nm.split("·")[-1].strip()
            if key == short:
                best = (0, aid)
                break
            if key in nm:
                score = 1 if short.startswith(key) else 2
                if best is None or score < best[0]:
                    best = (score, aid)
        if best is not None:
            resolved[best[1]] = dom
    return resolved


def fetch_icon(fx: Fetch, hosts: list[str]) -> Image.Image | None:
    for host in hosts:
        for scheme in ("https", "http"):
            for path in ("/favicon.ico", "/apple-touch-icon.png"):
                im = fx.image("%s://%s%s" % (scheme, host, path))
                if im is not None:
                    return im
        html = fx.get("https://%s/" % host) or fx.get("http://%s/" % host)
        if html:
            m = HTML_ICON_RE.search(html[:200000].decode("utf-8", "replace"))
            if m:
                href = m.group(1).strip()
                if href.startswith("//"):
                    href = "https:" + href
                elif href.startswith("/"):
                    href = "https://%s%s" % (host, href)
                elif not href.startswith("http"):
                    href = "https://%s/%s" % (host, href)
                im = fx.image(href)
                if im is not None:
                    return im
        im = fx.image("https://api.iowen.cn/favicon/%s.png" % host)
        if im is not None:
            return im
        im = fx.image(
            "https://www.google.com/s2/favicons?sz=64&domain="
            + urllib.parse.quote(host)
        )
        if im is not None:
            return im
    return None


def diff(im: Image.Image, ref: Image.Image) -> float:
    a = im.convert("RGBA").resize((16, 16), Image.LANCZOS)
    return sum(ImageStat.Stat(ImageChops.difference(a, ref)).mean) / 4.0


def letter_tile(ch: str, seed: int, tile: int) -> Image.Image:
    bg = COLOURS[seed % len(COLOURS)]
    size = tile * 4
    big = Image.new("RGBA", (size, size), bg + (255,))
    d = ImageDraw.Draw(big)
    font = None
    for fp in FONTS:
        try:
            font = ImageFont.truetype(fp, int(tile * 3.0))
            break
        except Exception:
            continue
    if font is None:
        font = ImageFont.load_default()
    txt = ch or "?"
    box = d.textbbox((0, 0), txt, font=font)
    w, h = box[2] - box[0], box[3] - box[1]
    d.text(
        ((size - w) / 2 - box[0], (size - h) / 2 - box[1]),
        txt,
        font=font,
        fill=(255, 255, 255, 255),
    )
    return big.resize((tile, tile), Image.LANCZOS)


def main() -> int:
    ap = argparse.ArgumentParser(description="Build a zte-sqm app-icon sprite pack from oaf.db")
    ap.add_argument("--db", required=True, help="Compiled oaf.db (ZOAF v2/v3)")
    ap.add_argument("--cfg", help="Optional OAF text rules for extra domains")
    ap.add_argument("--overrides", help="Optional JSON file mapping app_id or app name -> official domain")
    ap.add_argument("--out", required=True, help="Output directory (writes sprite.webp + apps.json)")
    ap.add_argument("--proxy", default=os.environ.get("ICON_PROXY", ""),
                    help="HTTP(S) proxy for favicon fetching")
    ap.add_argument("--socks", default=os.environ.get("ICON_SOCKS", ""),
                    help="SOCKS proxy used via curl (e.g. socks5h://127.0.0.1:7897)")
    ap.add_argument("--tile", type=int, default=16, help="Tile size in px (default 16)")
    ap.add_argument("--cols", type=int, default=24, help="Sprite columns (default 24, max 256)")
    ap.add_argument("--quality", type=int, default=90, help="WebP quality (default 90)")
    ap.add_argument("--workers", type=int, default=24)
    ap.add_argument("--timeout", type=int, default=4)
    ap.add_argument("--offline", action="store_true",
                    help="Reuse cached icons only, do not fetch from network")
    args = ap.parse_args()

    if args.tile < 8 or args.tile > 64:
        raise SystemExit("--tile must be in 8..64")
    if args.cols < 1 or args.cols > 256:
        raise SystemExit("--cols must be in 1..256")

    apps, doms = parse_db(args.db)
    if not apps:
        raise SystemExit("no app catalog entries found in %s" % args.db)

    if args.cfg:
        for aid, hosts in parse_domains_cfg(args.cfg).items():
            cur = doms.setdefault(aid, [])
            for h in hosts:
                if h not in cur:
                    cur.append(h)

    override_aids: set[int] = set()
    if args.overrides:
        for aid, dom in load_overrides(args.overrides, apps).items():
            cur = doms.setdefault(aid, [])
            if dom in cur:
                cur.remove(dom)
            cur.insert(0, dom)
            override_aids.add(aid)

    ids = sorted(apps)
    os.makedirs(args.out, exist_ok=True)
    cache = os.path.join(args.out, "raw")
    os.makedirs(cache, exist_ok=True)
    socket.setdefaulttimeout(args.timeout)
    fx = Fetch(args.proxy, args.socks, args.timeout)

    defaults: list[Image.Image] = []
    if not args.offline:
        for url in (
            "https://www.google.com/s2/favicons?sz=64&domain=nonexistent-icon-probe.invalid",
            "https://api.iowen.cn/favicon/nonexistent-icon-probe.invalid.png",
        ):
            im = fx.image(url)
            if im is not None:
                defaults.append(im.resize((16, 16), Image.LANCZOS))

    icons: dict[int, Image.Image] = {}
    for aid in ids:
        if aid in override_aids and not args.offline:
            continue
        fp = os.path.join(cache, "%d.png" % aid)
        if os.path.exists(fp) and os.path.getsize(fp) > 64:
            try:
                im = Image.open(fp)
                im.load()
                icons[aid] = im.convert("RGBA")
            except Exception:
                pass

    todo = [(a, doms[a][:3]) for a in ids if a in doms and a not in icons]
    if not args.offline and todo:
        with ThreadPoolExecutor(max_workers=args.workers) as ex:
            futs = {ex.submit(fetch_icon, fx, hs): a for a, hs in todo}
            done = 0
            for fut in as_completed(futs):
                aid = futs[fut]
                done += 1
                try:
                    im = fut.result()
                except Exception:
                    im = None
                if im is None or any(diff(im, ref) < 4.0 for ref in defaults):
                    continue
                try:
                    im.save(os.path.join(cache, "%d.png" % aid))
                except Exception:
                    pass
                icons[aid] = im
                if done % 50 == 0:
                    print("fetched %d/%d (ok=%d)" % (done, len(todo), len(icons)), flush=True)

    rows = (len(ids) + args.cols - 1) // args.cols
    sprite = Image.new("RGBA", (args.cols * args.tile, rows * args.tile), (0, 0, 0, 0))
    index = {}
    for i, aid in enumerate(ids):
        x, y = (i % args.cols) * args.tile, (i // args.cols) * args.tile
        im = icons.get(aid)
        if im is None:
            im = letter_tile(apps[aid][:1], aid, args.tile)
        sprite.paste(im.resize((args.tile, args.tile), Image.LANCZOS), (x, y))
        index[aid] = [x // args.tile, y // args.tile]

    sprite_path = os.path.join(args.out, "sprite.webp")
    sprite.save(sprite_path, "WEBP", quality=args.quality, method=6)
    with open(os.path.join(args.out, "apps.json"), "w", encoding="utf-8") as fp:
        json.dump(
            {"tile": args.tile, "cols": args.cols, "rows": rows, "apps": index},
            fp,
            ensure_ascii=False,
            separators=(",", ":"),
        )
    with open(os.path.join(args.out, "apps-names.json"), "w", encoding="utf-8") as fp:
        json.dump(
            {str(a): apps[a] for a in ids},
            fp,
            ensure_ascii=False,
            separators=(",", ":"),
        )
    print(
        "apps=%d icons=%d placeholders=%d sprite=%d bytes grid=%dx%d"
        % (
            len(ids),
            len(icons),
            len(ids) - len(icons),
            os.path.getsize(sprite_path),
            args.cols,
            rows,
        )
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
