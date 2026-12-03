#!/usr/bin/env python3
"""Refresh store/catalog.json metadata from the freshly built .s5p packages.

Keeps the catalog honest: size / sha256 / crc32 / payload / bss / relocs always match the
binary that is actually shipped, so the PC client and the camera-side store can verify it.

Usage:
  python tools/lstore_refresh.py                # refresh + add unknown plugins
  python tools/lstore_refresh.py --catalog store/catalog.json --mods out/mods
"""
from __future__ import annotations

import argparse
import hashlib
import json
import struct
import sys
from pathlib import Path

DEVKIT_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(DEVKIT_ROOT / "tools"))


def parse_s5p(blob: bytes) -> dict:
    magic, abi, entry, psize, bss, rcnt, crc, flags = struct.unpack_from("<8I", blob, 0)
    if magic != 0x31503553:
        raise ValueError("not an S5P1 container")
    return {
        "abi_major": abi,
        "size": len(blob),
        "payload": psize,
        "bss": bss,
        "relocs": rcnt,
        "crc32": f"0x{crc:08X}",
        "sha256": hashlib.sha256(blob).hexdigest(),
    }


# Known plugin metadata that is not derivable from the binary
EXTRA = {
    "lstore": {
        "name": "插件商店", "category": "tools", "version": "1.0.0", "author": "LumiMod",
        "desc": "本机插件商店:分类浏览、插件详情、冲突检测、一键安装/卸载(离线包由 PC 端 lstore.py 下载)",
        "tags": ["商店", "工具", "插件管理"], "conflicts": [], "after": [],
    },
    "mp4l": {
        "name": "MP4 Lite 码率", "category": "video", "version": "1.0.0", "author": "LumiMod",
        "desc": "读取机身码率描述符并下调目标码率,不改机身 NVRAM",
        "tags": ["视频", "码率"], "conflicts": [], "after": [],
    },
}


def main() -> int:
    ap = argparse.ArgumentParser(description="Refresh the store catalog from built .s5p files")
    ap.add_argument("--catalog", type=Path, default=DEVKIT_ROOT / "store" / "catalog.json")
    ap.add_argument("--mods", type=Path, default=DEVKIT_ROOT / "out" / "mods")
    args = ap.parse_args()

    cat = json.loads(args.catalog.read_text(encoding="utf-8"))
    by_id = {p["id"]: p for p in cat["plugins"]}

    for s5p in sorted(args.mods.glob("*.s5p")):
        stem = s5p.stem
        info = parse_s5p(s5p.read_bytes())
        entry = by_id.get(stem)
        if entry is None:
            extra = EXTRA.get(stem, {})
            entry = {
                "id": stem,
                "name": extra.get("name", stem),
                "category": extra.get("category", "tools"),
                "version": extra.get("version", "1.0.0"),
                "author": extra.get("author", "LumiMod"),
                "file": f"{stem}.s5p",
                "desc": extra.get("desc", ""),
                "tags": extra.get("tags", []),
                "conflicts": extra.get("conflicts", []),
                "after": extra.get("after", []),
            }
            cat["plugins"].append(entry)
            by_id[stem] = entry
            print(f"[+] added catalog entry: {stem}")
        entry.update({
            "file": f"{stem}.s5p",
            "size": info["size"],
            "sha256": info["sha256"],
            "crc32": info["crc32"],
            "abi_major": info["abi_major"],
            "payload": info["payload"],
            "bss": info["bss"],
            "relocs": info["relocs"],
        })
        entry.setdefault("path", f"pkg/{stem}.s5p")
        print(f"[ok] {stem}: size={info['size']} crc32={info['crc32']} sha256={info['sha256'][:16]}...")

    args.catalog.write_text(json.dumps(cat, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    print(f"[PASS] catalog refreshed: {args.catalog}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
