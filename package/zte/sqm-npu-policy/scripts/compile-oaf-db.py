#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Compile SQM/OAF text signatures into binary oaf.db (ZOAF v2/v3).

ZOAF v3 adds an optional icon pack (sprite.webp + apps.json) as extra payload
records, so the zero-builtin firmware can carry user-supplied icons inside the
user's own oaf.db: no third-party assets in the repo or firmware image.
"""

from __future__ import annotations

import argparse
import json
import re
import struct
import sys
import zlib
from pathlib import Path

OAF_MAGIC = b"ZOAF"
OAF_VERSION = 2
OAF_VERSION_WITH_ICONS = 3
OAF_FLAG_NONE = 0

MAX_DICT_BYTES = 95
MAX_SIG_PREDS = 4
MAX_DOMAINS = 1536
MAX_SIGS = 512
MAX_RECORDS = 16384
# ZOAF v3: payload cap raised (256 KiB -> 512 KiB) to hold an optional icon pack.
MAX_PAYLOAD_BYTES = 524288

# --- ZOAF v3 optional icon-pack records -----------------------------------
# The icon pack rides inside the user-supplied oaf.db, so neither the repo nor
# the firmware image carries third-party icon assets. Runtime (zte-core)
# extracts it to tmpfs and LuCI serves it through a luci-static symlink.
ICON_META_KIND = 5      # [5][meta_ver=1][u16 reserved][u32 sprite_len][u32 apps_len][u32 sprite_crc][u32 apps_crc]
ICON_CHUNK_KIND = 4     # [4][u8 file_id][u16 seq][u16 chunk_len][data...]
ICON_FILE_SPRITE = 0    # sprite.webp
ICON_FILE_APPS = 1      # apps.json
ICON_META_SIZE = 20
MAX_ICON_FILE_BYTES = 262144
ICON_CHUNK_BYTES = 60000

TARGET_MAP = {
    "q0": 0,
    "q1": 1,
    "q2": 2,
    "q3": 3,
    "q4": 4,
    "q5": 5,
    "q6": 6,
    "q7": 7,
    "game": 8,
    "bulk": 9,
    "bt": 10,
}

# Unified 12 Categories shared across Kernel, zte-core, and LuCI
CAT_DEFS: dict[int, tuple[str, str, tuple[str, ...]]] = {
    1: ("游戏对战", "game", ("game", "gaming", "esports", "游戏", "手游", "端游", "游戏对战")),
    2: ("实时通话", "q0", ("voip", "call", "rtc", "voice", "通话", "语音", "音视频", "实时通话")),
    3: ("直播互动", "q3", ("live", "livestream", "直播", "直播互动")),
    4: ("影音流媒", "q4", ("video", "stream", "streaming", "media", "music", "视频", "影音", "流媒体", "音乐", "影音流媒")),
    5: ("社交通讯", "q2", ("im", "chat", "social", "社交", "聊天", "通讯", "社交通讯")),
    6: ("网页资讯", "q3", ("web", "news", "shop", "shopping", "网页", "购物", "资讯", "论坛", "网页资讯")),
    7: ("办公协作", "q1", ("meeting", "office", "work", "dev", "remote", "办公", "会议", "协作", "远程", "研发", "办公协作")),
    8: ("云盘同步", "bulk", ("cloud", "nas", "sync", "backup", "netdisk", "云盘", "网盘", "同步", "备份", "云盘同步")),
    9: ("高速下载", "bulk", ("download", "cdn", "update", "bulk", "store", "下载", "更新", "商店", "镜像", "高速下载")),
    10: ("代理隧道", "q3", ("proxy", "vpn", "tunnel", "代理", "隧道", "加速", "代理隧道")),
    11: ("P2P雷区", "bt", ("p2p", "bt", "pcdn", "torrent", "swarm", "p2p雷区", "雷区")),
    12: ("系统控制", "q0", ("sys", "system", "control", "dns", "ntp", "系统", "控制", "系统控制")),
}

ALIAS_TO_CAT: dict[str, tuple[int, str]] = {}
for cid, (_cname, def_tgt, aliases) in CAT_DEFS.items():
    for al in aliases:
        ALIAS_TO_CAT[al.lower()] = (cid, def_tgt)

TARGET_TO_DEFAULT_CAT = {
    0: 2,   # q0 -> 实时通话
    1: 1,   # q1 -> 游戏对战
    2: 5,   # q2 -> 社交通讯
    3: 6,   # q3 -> 网页资讯
    4: 4,   # q4 -> 影音流媒
    5: 4,   # q5 -> 影音流媒
    6: 9,   # q6 -> 高速下载
    7: 11,  # q7 -> P2P雷区
    8: 1,   # game -> 游戏对战
    9: 9,   # bulk -> 高速下载
    10: 11, # bt -> P2P雷区
}

PROTO_MAP = {
    "any": 0,
    "0": 0,
    "*": 0,
    "tcp": 6,
    "udp": 17,
}

SUBSPEC_HEAD_RE = re.compile(r"^\s*(?:tcp(?:[_/]udp)?|udp|any|0|\*)?\s*;")


def clean_target(raw: str) -> int:
    t = raw.strip().lstrip("@").lower()
    if t not in TARGET_MAP:
        raise ValueError(f"unsupported target '{raw}'")
    return TARGET_MAP[t]


def _parse_int_port(tok: str) -> int:
    t = tok.strip()
    return int(t, 16) if t.lower().startswith("0x") else int(t, 10)


def parse_port_spec(spec: str) -> list[tuple[int, int]]:
    s = spec.strip()
    if not s or s in ("0", "-", "any", "*"):
        return [(0, 0)]
    ranges: list[tuple[int, int]] = []
    for part in s.split(","):
        part = part.strip()
        if not part:
            continue
        if "-" in part:
            lo_s, hi_s = part.split("-", 1)
            lo, hi = _parse_int_port(lo_s), _parse_int_port(hi_s)
        else:
            lo = hi = _parse_int_port(part)
        if lo < 1 or hi > 65535 or hi < lo:
            raise ValueError(f"invalid port range '{spec}'")
        ranges.append((lo, hi))
    return ranges or [(0, 0)]


def split_oaf_subspecs(spec: str) -> list[str]:
    """Expand OAF 3.0 comma-joined sub-rules inside `[...]` without splitting port/host lists."""
    out: list[str] = []
    start = 0
    semi_cnt = 0
    for idx, ch in enumerate(spec):
        if ch == ";":
            semi_cnt += 1
        elif ch == "," and semi_cnt >= 5:
            rest = spec[idx + 1 :]
            if SUBSPEC_HEAD_RE.match(rest) and rest.count(";") >= 5:
                sub = spec[start:idx].strip()
                if sub:
                    out.append(sub)
                start = idx + 1
                semi_cnt = 0
    tail = spec[start:].strip()
    if tail:
        out.append(tail)
    return out


def subspec_is_ignored(extra_fields: list[str]) -> bool:
    for idx, raw in enumerate(extra_fields):
        tok = raw.strip().lower()
        if not tok:
            continue
        if tok in ("ignore", "ignore=1"):
            return True
        if idx == 1 and tok in ("1", "true"):
            return True
        for kv in tok.split(","):
            kv = kv.strip()
            if kv in ("ignore", "ignore=1"):
                return True
    return False


def _strip_hex_prefix(s: str) -> str:
    s = s.strip()
    if s.lower().startswith("0x"):
        return s[2:]
    return s


def normalize_dict_spec(
    dict_raw: str,
    lineno: int = 0,
    max_bytes: int = MAX_DICT_BYTES,
    max_preds: int = MAX_SIG_PREDS,
) -> tuple[str, int, int]:
    """Normalize OAF dict predicates (`0x` hex, multi-byte hex), report negative offsets,
    and truncate strictly at complete `|` token boundaries (`<= max_bytes`, `<= max_preds`).
    Returns `(normalized_dict, neg_offset_count, truncated_token_count)`.
    """
    s = dict_raw.strip()
    if not s or s == "-":
        return "", 0, 0

    kept: list[str] = []
    cur_len = 0
    neg_cnt = 0
    trunc_cnt = 0

    for raw_tok in s.split("|"):
        tok = raw_tok.strip()
        if not tok:
            continue
        if ":" not in tok:
            raise ValueError(f"line {lineno}: invalid dict predicate '{tok}'")
        off_s, rhs = tok.split(":", 1)
        off_s = off_s.strip()
        if off_s.startswith("-"):
            neg_cnt += 1
            print(
                f"[WARN] line {lineno}: skipping unsupported negative dict offset '{tok}'",
                file=sys.stderr,
            )
            continue
        try:
            off_val = int(_strip_hex_prefix(off_s), 16)
        except ValueError as exc:
            raise ValueError(f"line {lineno}: invalid dict offset '{tok}'") from exc
        if off_val < 0 or off_val >= 512:
            raise ValueError(f"line {lineno}: dict offset out of range (0..511) in '{tok}'")

        if "/" in rhs:
            val_s, mask_s = rhs.split("/", 1)
            val_hex = _strip_hex_prefix(val_s)
            mask_hex = _strip_hex_prefix(mask_s)
        else:
            val_hex = _strip_hex_prefix(rhs)
            mask_hex = ""

        if not val_hex or not re.fullmatch(r"[0-9a-fA-F]+", val_hex):
            raise ValueError(f"line {lineno}: invalid dict hex value in '{tok}'")
        if len(val_hex) % 2 == 1:
            if len(val_hex) == 1:
                val_hex = "0" + val_hex
            else:
                raise ValueError(f"line {lineno}: odd-length multi-byte hex value in '{tok}'")

        nbytes = len(val_hex) // 2
        if mask_hex:
            if not re.fullmatch(r"[0-9a-fA-F]+", mask_hex):
                raise ValueError(f"line {lineno}: invalid dict mask in '{tok}'")
            if len(mask_hex) == 1 and nbytes == 1:
                mask_hex = "0" + mask_hex
            elif len(mask_hex) == 2 and nbytes > 1:
                mask_hex = mask_hex * nbytes
            elif len(mask_hex) != len(val_hex):
                raise ValueError(f"line {lineno}: dict mask length mismatch in '{tok}'")

        for b_idx in range(nbytes):
            cur_off = off_val + b_idx
            if cur_off >= 512:
                trunc_cnt += 1
                break
            vb = int(val_hex[2 * b_idx : 2 * b_idx + 2], 16)
            mb = int(mask_hex[2 * b_idx : 2 * b_idx + 2], 16) if mask_hex else 0xFF
            pred = f"{cur_off:02x}:{vb:02x}" if mb == 0xFF else f"{cur_off:02x}:{vb:02x}/{mb:02x}"
            add_len = len(pred) if not kept else (1 + len(pred))
            if len(kept) >= max_preds or (cur_len + add_len) > max_bytes:
                trunc_cnt += 1
                continue
            kept.append(pred)
            cur_len += add_len

    return "|".join(kept), neg_cnt, trunc_cnt


def valid_domain_bytes(pat: str, max_len: int = 63) -> bool:
    try:
        raw = pat.encode("ascii")
    except UnicodeEncodeError:
        return False
    if len(raw) < 2 or len(raw) > max_len:
        return False
    body = pat[2:] if pat.startswith("*.") else pat
    if not body or body.startswith(".") or body.endswith(".") or ".." in body:
        return False
    non_wild_non_dot = 0
    for ch in pat:
        if ch == "*":
            continue
        if ch == ".":
            continue
        if ("a" <= ch <= "z") or ("0" <= ch <= "9") or ch in ("-", "_"):
            non_wild_non_dot += 1
        else:
            return False
    return non_wild_non_dot >= 2


def valid_req_token(req: str, max_len: int = 31) -> bool:
    try:
        raw = req.encode("ascii")
    except UnicodeEncodeError:
        return False
    if len(raw) < 1 or len(raw) > max_len:
        return False
    if req.startswith("@") or req == "-":
        return False
    for b in raw:
        if b <= 0x20 or b > 0x7E or b == ord(";"):
            return False
    return True


def normalize_domain_pattern(raw_host: str) -> str:
    h = raw_host.strip().lower()
    if not h:
        return ""
    if any(ch.isspace() for ch in h):
        return ""
    if "." not in h and "*" not in h:
        return f"*{h}*"
    return h


def normalize_sig_host(raw_host: str, max_bytes: int = 31) -> str:
    h = raw_host.strip().lower()
    if not h or h == "-":
        return ""
    if any(ch.isspace() for ch in h):
        raise ValueError(f"invalid sig host with whitespace '{raw_host}'")
    if h.startswith("*."):
        h = h[2:]
    elif h.startswith("."):
        h = h[1:]
    if not h:
        raise ValueError(f"degenerate sig host '{raw_host}'")
    if "." not in h and "*" not in h:
        cand = f"*{h}*"
        h = cand if len(cand) <= max_bytes else h[:max_bytes]
    else:
        h = h[:max_bytes]
    if not valid_domain_bytes(h, max_bytes):
        raise ValueError(f"invalid sig host '{raw_host}'")
    return h


def resolve_cat_and_label(raw_name: str, fallback_cat: int, tid: int) -> tuple[int, str]:
    name = raw_name.strip()
    for sep in ("/", "·", "|"):
        if sep in name:
            prefix, rest = name.split(sep, 1)
            prefix = prefix.strip().lower()
            rest = rest.strip()
            if prefix in ALIAS_TO_CAT and rest:
                return ALIAS_TO_CAT[prefix][0], rest
    cat_id = fallback_cat if 1 <= fallback_cat <= 12 else TARGET_TO_DEFAULT_CAT.get(tid, 6)
    return cat_id, (name or "未知应用")


def truncate_utf8(s: str, max_bytes: int = 47) -> bytes:
    raw = s.encode("utf-8")
    if len(raw) <= max_bytes:
        return raw
    cut = raw[:max_bytes]
    while cut:
        try:
            cut.decode("utf-8")
            return cut
        except UnicodeDecodeError:
            cut = cut[:-1]
    return b""


def compile_rules_ex(text: str) -> tuple[list[bytes], int, int, int, dict[str, int]]:
    cur_target = "q4"
    cur_cat = 4
    next_auto_app_id = 1000
    app_meta: dict[int, tuple[int, str]] = {}
    name_to_appid: dict[tuple[int, str], int] = {}

    rule_records: list[bytes] = []
    seen_domains: dict[str, int] = {}
    seen_sigs: set[str] = set()
    domain_cnt = 0
    sig_cnt = 0
    diag = {
        "ignored_subrules": 0,
        "neg_offsets": 0,
        "truncated_preds": 0,
    }

    def register_app(explicit_id: int | None, cat_id: int, app_label: str) -> int:
        nonlocal next_auto_app_id
        key = (cat_id, app_label)
        if explicit_id is not None and 1 <= explicit_id <= 49999:
            aid = explicit_id
        elif key in name_to_appid:
            aid = name_to_appid[key]
        else:
            while next_auto_app_id in app_meta:
                next_auto_app_id += 1
            aid = next_auto_app_id
            next_auto_app_id += 1
        app_meta[aid] = (cat_id, app_label)
        name_to_appid[key] = aid
        return aid

    app_sig_seq: dict[int, int] = {}

    for lineno, raw_line in enumerate(text.splitlines(), 1):
        line = raw_line.strip()
        if not line:
            continue
        if line.startswith("#"):
            m = re.match(r"^#(?:class|category)\s+(\S+)(?:\s+(\S+))?", line, re.IGNORECASE)
            if m:
                cat_key = m.group(1).strip().lower()
                explicit = m.group(2)
                if explicit and explicit.startswith("#"):
                    explicit = None
                if cat_key in ALIAS_TO_CAT:
                    cur_cat, def_t = ALIAS_TO_CAT[cat_key]
                    cur_target = explicit.lstrip("@").lower() if explicit else def_t
                elif explicit:
                    cur_target = explicit.lstrip("@").lower()
                    cur_cat = TARGET_TO_DEFAULT_CAT.get(clean_target(cur_target), 4)
            continue

        inline_label = ""
        if " #" in line:
            line, comment_part = line.split(" #", 1)
            line = line.strip()
            inline_label = comment_part.strip()

        if not line:
            continue

        # Standard OpenAppFilter 2.x / 3.0 feature.cfg syntax:
        # [app_id] <中文或英文名>:[proto;sport;dport;host;req;dict[;pos;ignore],...][...] [@target]
        m_oaf = re.match(r"^(?:(\d+)\s+)?([^:\[\]]+?):\s*(\[.+\])(?:\s+(@?\S+))?$", line)
        if m_oaf:
            exp_id = int(m_oaf.group(1), 10) if m_oaf.group(1) else None
            raw_app_name = m_oaf.group(2).strip()
            specs_blob = m_oaf.group(3)
            tgt = clean_target(m_oaf.group(4) if m_oaf.group(4) else cur_target)
            cat_id, cn_label = resolve_cat_and_label(raw_app_name, cur_cat, tgt)
            aid = register_app(exp_id, cat_id, cn_label)

            for raw_spec in re.findall(r"\[([^\]]*)\]", specs_blob):
                for spec in split_oaf_subspecs(raw_spec):
                    raw_fields = spec.split(";")
                    if len(raw_fields) > 6 and subspec_is_ignored(raw_fields[6:]):
                        diag["ignored_subrules"] += 1
                        continue
                    fields = (raw_fields + ["", "", "", "", "", ""])[:6]
                    p_raw, sp_raw, dp_raw, host_raw, req_raw, dict_raw = [f.strip() for f in fields]
                    if req_raw == "-":
                        req_raw = ""
                    if req_raw and not valid_req_token(req_raw, 31):
                        raise ValueError(f"line {lineno}: invalid req token '{req_raw}'")
                    proto_list = (
                        [6, 17]
                        if p_raw.lower() in ("tcp_udp", "tcp/udp")
                        else [PROTO_MAP.get(p_raw.lower() or "any", 0)]
                    )
                    if host_raw == "-":
                        host_raw = ""
                    hosts = [h.strip().lower() for h in host_raw.split(",") if h.strip()]
                    if hosts and not sp_raw and not dp_raw and not req_raw and not dict_raw:
                        for h in hosts:
                            pat = normalize_domain_pattern(h)
                            if not valid_domain_bytes(pat, 63):
                                raise ValueError(f"line {lineno}: invalid domain pattern '{h}'")
                            hb = pat.encode("ascii")
                            rec = struct.pack("<BBBHB", 1, tgt, cat_id, aid, len(hb)) + hb
                            if pat in seen_domains:
                                rule_records[seen_domains[pat]] = rec
                            else:
                                seen_domains[pat] = len(rule_records)
                                rule_records.append(rec)
                                domain_cnt += 1
                        continue

                    dict_norm, neg_c, tr_c = normalize_dict_spec(dict_raw, lineno)
                    diag["neg_offsets"] += neg_c
                    diag["truncated_preds"] += tr_c
                    if dict_raw and not dict_norm and not sp_raw and not dp_raw and not req_raw and not hosts:
                        continue

                    sp_list = parse_port_spec(sp_raw)
                    dp_list = parse_port_spec(dp_raw)
                    host_iter = hosts or [""]
                    for pid in proto_list:
                        for sp_lo, sp_hi in sp_list:
                            for dp_lo, dp_hi in dp_list:
                                for h in host_iter:
                                    h_norm = normalize_sig_host(h, 31)
                                    if sp_hi == 0 and dp_hi == 0 and not dict_norm and not req_raw and not h_norm:
                                        continue
                                    sub_idx = app_sig_seq.get(aid, 0)
                                    app_sig_seq[aid] = sub_idx + 1
                                    sname = f"b{aid}_{sub_idx}"
                                    if sname in seen_sigs:
                                        continue
                                    seen_sigs.add(sname)
                                    nb = sname.encode("ascii")[:23]
                                    db = dict_norm.encode("ascii")
                                    rb = req_raw.encode("ascii")[:31]
                                    hb = h_norm.encode("ascii")[:31]
                                    rec = (
                                        struct.pack(
                                            "<BBBBHHHHHBBBB",
                                            2,
                                            tgt,
                                            pid,
                                            cat_id,
                                            aid,
                                            sp_lo,
                                            sp_hi,
                                            dp_lo,
                                            dp_hi,
                                            len(nb),
                                            len(db),
                                            len(rb),
                                            len(hb),
                                        )
                                        + nb
                                        + db
                                        + rb
                                        + hb
                                    )
                                    rule_records.append(rec)
                                    sig_cnt += 1
            continue

        parts = line.split()
        if parts[0] == "domain":
            if len(parts) < 3:
                raise ValueError(f"line {lineno}: invalid domain rule '{raw_line}'")
            pat = normalize_domain_pattern(parts[1])
            if not valid_domain_bytes(pat, 63):
                raise ValueError(f"line {lineno}: invalid domain pattern '{parts[1]}'")
            tgt = clean_target(parts[2])
            raw_lbl = " ".join(parts[3:]).strip() if len(parts) > 3 else (inline_label or pat.strip("*."))
            cat_id, cn_label = resolve_cat_and_label(raw_lbl, cur_cat, tgt)
            aid = register_app(None, cat_id, cn_label)
            pat_b = pat.encode("ascii")
            rec = struct.pack("<BBBHB", 1, tgt, cat_id, aid, len(pat_b)) + pat_b
            if pat in seen_domains:
                rule_records[seen_domains[pat]] = rec
            else:
                seen_domains[pat] = len(rule_records)
                rule_records.append(rec)
                domain_cnt += 1
            continue

        if parts[0] == "sig":
            if len(parts) < 7:
                raise ValueError(f"line {lineno}: invalid sig rule '{raw_line}'")
            raw_name = parts[1]
            proto_id = PROTO_MAP.get(parts[2].lower())
            if proto_id is None:
                raise ValueError(f"line {lineno}: unknown proto '{parts[2]}'")
            sp_list = parse_port_spec(parts[3])
            dp_list = parse_port_spec(parts[4])
            dict_raw = "" if parts[5] == "-" else parts[5]
            dict_s, neg_c, tr_c = normalize_dict_spec(dict_raw, lineno)
            diag["neg_offsets"] += neg_c
            diag["truncated_preds"] += tr_c
            tgt = clean_target(parts[6])
            req_s = "" if len(parts) < 8 or parts[7] == "-" else parts[7]
            if req_s and not valid_req_token(req_s, 31):
                raise ValueError(f"line {lineno}: invalid req token '{req_s}'")
            host_s = "" if len(parts) < 9 or parts[8] == "-" else normalize_sig_host(parts[8], 31)
            if dict_raw and not dict_s and sp_list == [(0, 0)] and dp_list == [(0, 0)] and not req_s and not host_s:
                continue
            raw_lbl = inline_label or raw_name
            cat_id, cn_label = resolve_cat_and_label(raw_lbl, cur_cat, tgt)
            aid = register_app(None, cat_id, cn_label)

            for sp_lo, sp_hi in sp_list:
                for dp_lo, dp_hi in dp_list:
                    if sp_hi == 0 and dp_hi == 0 and not dict_s and not req_s and not host_s:
                        continue
                    idx = app_sig_seq.get(aid, 0)
                    app_sig_seq[aid] = idx + 1
                    sname = f"b{aid}_{idx}"
                    if sname in seen_sigs:
                        continue
                    seen_sigs.add(sname)
                    nb = sname.encode("ascii")[:23]
                    db = dict_s.encode("ascii")
                    rb = req_s.encode("ascii")[:31]
                    hb = host_s.encode("ascii")[:31]
                    rec = (
                        struct.pack(
                            "<BBBBHHHHHBBBB",
                            2,
                            tgt,
                            proto_id,
                            cat_id,
                            aid,
                            sp_lo,
                            sp_hi,
                            dp_lo,
                            dp_hi,
                            len(nb),
                            len(db),
                            len(rb),
                            len(hb),
                        )
                        + nb
                        + db
                        + rb
                        + hb
                    )
                    rule_records.append(rec)
                    sig_cnt += 1
            continue

        raise ValueError(f"line {lineno}: unrecognized rule syntax '{raw_line}'")

    if domain_cnt > MAX_DOMAINS:
        raise ValueError(f"domain count {domain_cnt} exceeds MAX_DOMAINS ({MAX_DOMAINS})")
    if sig_cnt > MAX_SIGS:
        raise ValueError(f"signature count {sig_cnt} exceeds MAX_SIGS ({MAX_SIGS})")

    # Prepend kind=3 App Metadata records so single-pass streaming readers have full labels upfront
    meta_records: list[bytes] = []
    for aid in sorted(app_meta):
        cat_id, cn_label = app_meta[aid]
        lb = truncate_utf8(cn_label, 47)
        meta_records.append(struct.pack("<BBHB", 3, cat_id, aid, len(lb)) + lb)

    all_records = meta_records + rule_records
    if len(all_records) > MAX_RECORDS:
        raise ValueError(f"record count {len(all_records)} exceeds MAX_RECORDS ({MAX_RECORDS})")
    return all_records, domain_cnt, sig_cnt, len(meta_records), diag


def compile_rules(text: str) -> tuple[list[bytes], int, int, int]:
    recs, dom_cnt, sig_cnt, app_cnt, _diag = compile_rules_ex(text)
    return recs, dom_cnt, sig_cnt, app_cnt


def validate_icon_pack(sprite: bytes, apps_json: bytes) -> None:
    """Validate WebP sprite header and apps.json schema before embedding."""
    if len(sprite) < 12 or not sprite.startswith(b"RIFF") or sprite[8:12] != b"WEBP":
        raise ValueError("sprite.webp is not a valid WebP image")
    if not apps_json or b"\x00" in apps_json:
        raise ValueError("apps.json is empty or contains NUL bytes")
    try:
        meta = json.loads(apps_json.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise ValueError(f"apps.json is not valid UTF-8 JSON: {exc}") from None
    if not isinstance(meta, dict):
        raise ValueError("apps.json root must be a JSON object")
    apps = meta.get("apps")
    if not isinstance(apps, dict):
        raise ValueError("apps.json must contain an 'apps' object")
    cols = meta.get("cols", 24)
    if not isinstance(cols, int) or isinstance(cols, bool) or cols < 1 or cols > 256:
        raise ValueError("apps.json 'cols' must be an integer in 1..256")
    for k, pos in apps.items():
        if not isinstance(k, str) or not k.isdigit():
            raise ValueError(f"apps.json invalid app_id key: {k!r}")
        if (
            not isinstance(pos, list)
            or len(pos) < 2
            or any(isinstance(v, bool) or not isinstance(v, int) or v < 0 for v in pos[:2])
        ):
            raise ValueError(f"apps.json invalid grid position for app_id {k}: {pos!r}")


def build_icon_records(sprite: bytes, apps_json: bytes) -> list[bytes]:
    """Build the optional ZOAF v3 icon-pack records (meta + chunked files)."""
    validate_icon_pack(sprite, apps_json)
    if len(sprite) > MAX_ICON_FILE_BYTES:
        raise ValueError(f"icon sprite {len(sprite)} bytes exceeds MAX_ICON_FILE_BYTES ({MAX_ICON_FILE_BYTES})")
    if len(apps_json) > MAX_ICON_FILE_BYTES:
        raise ValueError(f"apps.json {len(apps_json)} bytes exceeds MAX_ICON_FILE_BYTES ({MAX_ICON_FILE_BYTES})")
    recs: list[bytes] = [
        struct.pack(
            "<BBHIIII",
            ICON_META_KIND,
            1,  # meta version
            0,  # reserved
            len(sprite),
            len(apps_json),
            zlib.crc32(sprite) & 0xFFFFFFFF,
            zlib.crc32(apps_json) & 0xFFFFFFFF,
        )
    ]
    for fid, blob in ((ICON_FILE_SPRITE, sprite), (ICON_FILE_APPS, apps_json)):
        seq = 0
        for off in range(0, len(blob), ICON_CHUNK_BYTES):
            chunk = blob[off:off + ICON_CHUNK_BYTES]
            recs.append(struct.pack("<BBHH", ICON_CHUNK_KIND, fid, seq, len(chunk)) + chunk)
            seq += 1
    return recs


def build_db(records: list[bytes], version: int = OAF_VERSION) -> bytes:
    if len(records) > MAX_RECORDS:
        raise ValueError(f"record count {len(records)} exceeds MAX_RECORDS ({MAX_RECORDS})")
    payload = b"".join(records)
    if len(payload) > MAX_PAYLOAD_BYTES:
        raise ValueError(f"payload size {len(payload)} exceeds MAX_PAYLOAD_BYTES ({MAX_PAYLOAD_BYTES})")
    crc = zlib.crc32(payload) & 0xFFFFFFFF
    header = struct.pack(
        "<4sHHQIII",
        OAF_MAGIC,
        version,
        OAF_FLAG_NONE,
        0,
        len(records),
        len(payload),
        crc,
    )
    return header + payload


def main() -> int:
    ap = argparse.ArgumentParser(description="Compile OAF signature source into ZOAF v2/v3 oaf.db")
    ap.add_argument("-i", "--input", required=True, type=Path, help="Input signatures.src path")
    ap.add_argument("-o", "--output", required=True, type=Path, help="Output oaf.db path")
    ap.add_argument(
        "--icons-dir",
        type=Path,
        default=None,
        help="Optional icon pack dir (sprite.webp + apps.json, e.g. output of gen-app-icons.py); "
             "embeds them as ZOAF v3 icon records",
    )
    args = ap.parse_args()

    text = args.input.read_text(encoding="utf-8")
    records, dom_cnt, sig_cnt, app_cnt, diag = compile_rules_ex(text)
    version = OAF_VERSION
    icon_extra = ""
    if args.icons_dir is not None:
        sprite_path = args.icons_dir / "sprite.webp"
        apps_path = args.icons_dir / "apps.json"
        for required in (sprite_path, apps_path):
            if not required.is_file():
                raise SystemExit(f"[compile-oaf-db] missing icon pack file: {required}")
        sprite = sprite_path.read_bytes()
        apps_json = apps_path.read_bytes()
        try:
            icon_records = build_icon_records(sprite, apps_json)
        except ValueError as exc:
            raise SystemExit(f"[compile-oaf-db] {exc}") from None
        records = records + icon_records
        version = OAF_VERSION_WITH_ICONS
        icon_extra = f", icon_pack={len(sprite)}+{len(apps_json)}B"
    try:
        blob = build_db(records, version)
    except ValueError as exc:
        raise SystemExit(f"[compile-oaf-db] {exc}") from None
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(blob)
    extra = ""
    if any(diag.values()):
        extra = (
            f" (ignored={diag['ignored_subrules']}, "
            f"neg_offset_skipped={diag['neg_offsets']}, "
            f"truncated_preds={diag['truncated_preds']})"
        )
    print(
        f"[compile-oaf-db] wrote {len(blob)} bytes -> {args.output} "
        f"(v{version}: apps={app_cnt}, domains={dom_cnt}, sigs={sig_cnt}{icon_extra}){extra}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
