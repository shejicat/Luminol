#!/usr/bin/env python3
"""Luminol Plugin Store -- PC-side client for the DC-S5 (.s5p) plugin marketplace.

ARCHITECTURE (why the download runs here and not on the camera)
----------------------------------------------------------------
The verified firmware registry (registry/s5_v29.json) exposes 73 symbols and NOT ONE of
them is a network/HTTP/TLS primitive, so the DC-S5 body cannot open a socket.  The USB
service mode (04DA:2370) only carries EEPROM/RAM/NAND service frames, never file payloads.
=> "online" means: this PC downloads from a catalog URL; the body receives the verified
   .s5p package through the SD card, exactly like the existing hot-sync workflow.

COMMANDS
--------
  search   [--category C] [--text T] [--json]     browse the online catalog
  show     <id> [--json]                          one plugin's full details
  install  <id> --target G:\\ [--force] [--stage-only]
  uninstall <id> --target G:\\ [--purge]
  list     --target G:\\ [--json]                 what is installed / enabled on the card
  conflicts --target G:\\ [--json]                full conflict report for the card
  export   --target G:\\                          write CATALOG.TXT + STORE.JSN to A:\\PKGS
  serve    [--port 8080] [--root DIR]             local static catalog server (offline dev)

CATALOG FORMAT (JSON, "luminol-store/1")
---------------------------------------
{
  "schema": "luminol-store/1",
  "core": {"abi_major": 2, "core_version": "3.0", "arena_limit": 1298432, "max_plugins": 16},
  "categories": [{"id": "image", "name": "影像处理"}],
  "plugins": [{
      "id": "lut17", "name": "LUT 直出", "category": "image", "version": "1.0.0",
      "file": "lut17.s5p", "size": 28100, "sha256": "...", "crc32": "0xA8F08727",
      "abi_major": 2, "payload": 26528, "bss": 178812,
      "desc": "...", "tags": ["LUT"], "conflicts": [], "after": ["v_patch"]
  }]
}

CONFLICT DETECTION
------------------
hard (abort):  filename not strict FAT32 8.3 | ABI major mismatch | 3-segment arena overflow
              | enabled plugin count > 16 | declared conflict with an enabled plugin
warn (proceed): "after" anchor missing | same id already installed with another version
              | .s5p present on the card but not enabled in LIST.TXT

Zero third-party dependencies: standard library only (urllib / hashlib / zlib / json).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import struct
import sys
import tempfile
import time
import urllib.error
import urllib.request
import zlib
from pathlib import Path
from typing import Any

DEVKIT_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_CATALOG = DEVKIT_ROOT / "store" / "catalog.json"
DEFAULT_MODS_DIR = DEVKIT_ROOT / "out" / "mods"

# --- Camera-side constants (must match sdk/include/s5_plugin_abi.h) -----------------
S5_PLG_HDR_MAGIC = 0x31503553  # "S5P1"
S5_PLUGIN_ABI_MAJOR = 2
PLUGIN_ARENA_SEGMENTS = (0x00062000, 0x000C0000, 0x0001B000)
PLUGIN_ARENA_LIMIT = sum(PLUGIN_ARENA_SEGMENTS)   # 1,298,432 B (1,268 KiB)
PLUGIN_MAX_COUNT = 16

FAT32_83_STEM_RE = re.compile(r"^[A-Za-z0-9_-]{1,8}$")
FAT32_83_EXT_RE = re.compile(r"^[A-Za-z0-9_-]{0,3}$")

USER_AGENT = "LuminolStore/1.0 (+DC-S5 DevKit plugin store client)"


# ======================================================================================
# Small helpers
# ======================================================================================
def is_valid_fat32_83(name: str) -> bool:
    """Strict Panasonic FAT32 8.3 validator (camera parser 0x06678908 rejects LFN)."""
    if not name or "/" in name or "\\" in name or name in (".", ".."):
        return False
    parts = name.split(".")
    if len(parts) > 2:
        return False
    stem = parts[0]
    ext = parts[1] if len(parts) == 2 else ""
    return bool(FAT32_83_STEM_RE.match(stem)) and bool(FAT32_83_EXT_RE.match(ext))


def sha256_hex(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def parse_s5p(blob: bytes) -> dict[str, Any]:
    """Parse + CRC-verify an S5P1 container exactly like sdk/src/s5_plugin_mgr.c."""
    if len(blob) < 32:
        raise ValueError("package truncated (< 32 B header)")
    magic, abi, entry, psize, bss, rcnt, crc, flags = struct.unpack_from("<8I", blob, 0)
    if magic != S5_PLG_HDR_MAGIC:
        raise ValueError(f"bad magic 0x{magic:08X} (expected 'S5P1')")
    if abi != S5_PLUGIN_ABI_MAJOR:
        raise ValueError(f"plugin ABI {abi} != core ABI {S5_PLUGIN_ABI_MAJOR}")
    if psize == 0 or (psize & 3) or entry >= psize or not (entry & 1):
        raise ValueError("malformed S5P1 header")
    reloc_bytes = blob[32 + psize:32 + psize + rcnt * 4]
    if len(reloc_bytes) != rcnt * 4:
        raise ValueError("truncated relocation table")
    calc = zlib.crc32(blob[32:32 + psize] + reloc_bytes) & 0xFFFFFFFF
    if calc != crc:
        raise ValueError(f"CRC32 mismatch (header 0x{crc:08X} vs calc 0x{calc:08X})")
    return {
        "magic": magic, "abi_major": abi, "entry_off": entry, "payload": psize,
        "bss": bss, "relocs": rcnt, "crc32": crc,
        "size": len(blob), "image_bytes": psize + bss,
    }


def simulate_best_fit_arenas(enabled: list[str], sizes: dict[str, dict[str, int]]) -> tuple[bool, int, str | None]:
    """Mirror the Core's 3-segment Best-Fit arena allocator (sdk/src/s5_plugin_mgr.c).

    Two distinct numbers, exactly like the Core:
      peak   = payload + reloc_bytes  (the relocation table is read INTO the arena right after
                                        the payload and is only cleared together with .bss later)
      commit = payload + bss          (what the segment finally gives up)
    A plugin is placed in the segment with the SMALLEST remaining size that still fits its peak.
    """
    rem = list(PLUGIN_ARENA_SEGMENTS)
    used = 0
    for name in enabled:
        info = sizes.get(name)
        if info is None:
            continue
        peak = int(info.get("peak", 0))
        commit = int(info.get("commit", 0))
        best_i = -1
        best_rem = 1 << 30
        for i, r in enumerate(rem):
            if r >= peak and r < best_rem:
                best_rem = r
                best_i = i
        if best_i < 0:
            return False, used, (f"plugin '{name}' (peak {peak:,} B) does not fit in "
                                 f"remaining 3-segment arenas {rem}")
        rem[best_i] -= commit
        used += commit
    return True, used, None


def parse_list_txt(text: str) -> list[str]:
    out: list[str] = []
    for raw in text.lstrip("\ufeff").splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if line not in out:
            out.append(line)
    return out


# ======================================================================================
# Catalog access
# ======================================================================================
class Catalog:
    def __init__(self, data: dict[str, Any], base_url: str | None = None, source: str = "") -> None:
        self.data = data
        self.base_url = base_url
        self.source = source
        self.plugins: list[dict[str, Any]] = list(data.get("plugins", []))
        self.categories: list[dict[str, Any]] = list(data.get("categories", []))
        core = data.get("core", {})
        self.abi_major = int(core.get("abi_major", S5_PLUGIN_ABI_MAJOR))
        self.arena_limit = int(core.get("arena_limit", PLUGIN_ARENA_LIMIT))
        self.max_plugins = int(core.get("max_plugins", PLUGIN_MAX_COUNT))

    def find(self, pid: str) -> dict[str, Any] | None:
        for p in self.plugins:
            if p.get("id", "").lower() == pid.lower():
                return p
        return None

    def category_name(self, cid: str) -> str:
        for c in self.categories:
            if c.get("id") == cid:
                return str(c.get("name", cid))
        return cid

    def package_url(self, plugin: dict[str, Any]) -> str:
        """URL of the package on the store server.

        "file" is the strict FAT32 8.3 name used ON THE CARD; "path" is the relative URL path
        on the store server (e.g. "pkg/lut17.s5p").  Keeping them separate lets the store keep a
        tidy URL layout while the camera still only ever sees 8.3 names.
        """
        url = plugin.get("url")
        if url:
            return str(url)
        if not self.base_url:
            raise RuntimeError("no catalog base URL (use --catalog-url or publish a catalog)")
        rel = str(plugin.get("path") or plugin.get("file"))
        return self.base_url.rstrip("/") + "/" + rel.lstrip("/")


def http_get(url: str, timeout: int = 30, retries: int = 3) -> bytes:
    last: Exception | None = None
    for attempt in range(retries):
        try:
            req = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
            with urllib.request.urlopen(req, timeout=timeout) as resp:
                return resp.read()
        except (urllib.error.URLError, urllib.error.HTTPError, OSError) as exc:
            last = exc
            if attempt + 1 < retries:
                time.sleep(1.5 * (attempt + 1))
    raise RuntimeError(f"download failed: {url} ({last})")


def load_catalog(args: argparse.Namespace) -> Catalog:
    url = args.catalog_url or os.environ.get("LUMINOL_STORE_URL") or None
    if url:
        blob = http_get(url, timeout=args.timeout)
        data = json.loads(blob.decode("utf-8"))
        base = url.rsplit("/", 1)[0] if "/" in url else url
        return Catalog(data, base_url=base, source=url)
    path = Path(args.catalog_file) if args.catalog_file else DEFAULT_CATALOG
    if not path.is_file():
        raise RuntimeError(f"catalog not found: {path}")
    data = json.loads(path.read_text(encoding="utf-8"))
    return Catalog(data, base_url=None, source=str(path))


# ======================================================================================
# Card state
# ======================================================================================
class CardState:
    def __init__(self, target: Path) -> None:
        self.target = target
        self.mods = target / "MODS"
        self.list_path = self.mods / "LIST.TXT"
        self.enabled: list[str] = []
        self.sizes: dict[str, int] = {}
        self.present: dict[str, int] = {}
        self.list_text = ""
        self._load()

    def _load(self) -> None:
        if self.list_path.is_file():
            self.list_text = self.list_path.read_text(encoding="utf-8", errors="replace")
            self.enabled = parse_list_txt(self.list_text)
        if self.mods.is_dir():
            for p in self.mods.glob("*.s5p"):
                self.present[p.name] = p.stat().st_size


def card_image_sizes(target: Path) -> dict[str, dict[str, int]]:
    """Read every .s5p on the card and compute its real arena footprint (peak + commit)."""
    out: dict[str, dict[str, int]] = {}
    mods = target / "MODS"
    if not mods.is_dir():
        return out
    for p in mods.glob("*.s5p"):
        try:
            info = parse_s5p(p.read_bytes())
            out[p.name] = {
                "peak": info["payload"] + info["relocs"] * 4,
                "commit": info["image_bytes"],
            }
        except Exception:
            out[p.name] = {"peak": p.stat().st_size, "commit": p.stat().st_size}
    return out


# ======================================================================================
# Conflict engine
# ======================================================================================
def detect_conflicts(catalog: Catalog, plugin: dict[str, Any], card: CardState,
                     sizes: dict[str, int]) -> tuple[list[str], list[str]]:
    """Return (hard_errors, warnings) for installing `plugin` on `card`."""
    hard: list[str] = []
    warn: list[str] = []

    fname = str(plugin.get("file", ""))
    if not is_valid_fat32_83(fname):
        hard.append(f"文件名 '{fname}' 不符合 FAT32 8.3(松下解析器 0x06678908 会拒收)")

    abi = int(plugin.get("abi_major", catalog.abi_major))
    if abi != catalog.abi_major:
        hard.append(f"ABI 不匹配: 插件 abi={abi}, Core abi={catalog.abi_major}")

    pid = str(plugin.get("id", ""))
    enabled = list(card.enabled)
    if fname in enabled:
        hard.append(f"'{fname}' 已在 LIST.TXT 中启用(请先 uninstall 再升级)")

    # declared conflicts
    for other in plugin.get("conflicts", []) or []:
        o = str(other)
        if o in enabled or (o + ".s5p") in enabled:
            hard.append(f"与已启用插件 '{o}' 互斥(商店元数据声明)")

    # plugin count
    new_enabled = enabled + ([fname] if fname not in enabled else [])
    if len(new_enabled) > catalog.max_plugins:
        hard.append(f"启用插件数 {len(new_enabled)} 超过上限 {catalog.max_plugins}")

    # arena budget
    all_sizes = dict(sizes)
    commit = int(plugin.get("payload", 0)) + int(plugin.get("bss", 0))
    peak = int(plugin.get("payload", 0)) + int(plugin.get("relocs", 0)) * 4
    if peak < commit:
        peak = commit
    all_sizes[fname] = {"peak": peak, "commit": commit}
    fits, used, err = simulate_best_fit_arenas(new_enabled, all_sizes)
    if not fits:
        hard.append(f"3 段竞技场放不下: {err}")
    elif used > catalog.arena_limit:
        hard.append(f"竞技场超限 {used:,} > {catalog.arena_limit:,} B")

    # warnings
    for anchor in plugin.get("after", []) or []:
        a = str(anchor)
        if a not in enabled and (a + ".s5p") not in enabled:
            warn.append(f"建议排在 '{a}' 之后(该插件当前未启用,将追加到 LIST.TXT 末尾)")

    if pid and any(p.get("id", "").lower() == pid.lower() for p in catalog.plugins):
        same = [p for p in catalog.plugins if p.get("id", "").lower() == pid.lower()][0]
        if fname in card.present and same.get("sha256"):
            warn.append(f"卡上已存在 '{fname}'({card.present[fname]:,} B),将被覆盖")

    for name in card.present:
        if name not in enabled:
            warn.append(f"'{name}' 在 MODS\\ 里但未列入 LIST.TXT(不会被加载)")

    return hard, warn


# ======================================================================================
# LIST.TXT editing (comments preserved, atomic replace)
# ======================================================================================
def update_list_txt(path: Path, add: str | None, remove: str | None, after: str | None) -> str:
    text = path.read_text(encoding="utf-8", errors="replace") if path.is_file() else ""
    lines = text.splitlines()
    if remove:
        lines = [ln for ln in lines if ln.strip() != remove]
    if add:
        if any(ln.strip() == add for ln in lines):
            lines = [ln for ln in lines if ln.strip() != add]
        insert_at = len(lines)
        if after:
            for i, ln in enumerate(lines):
                if ln.strip() == after or ln.strip() == after + ".s5p":
                    insert_at = i + 1
                    break
        lines.insert(insert_at, add)
    out = "\n".join(lines).rstrip("\n") + "\n"
    # atomic-ish replace inside the same directory
    tmp = path.with_suffix(".TMP")
    tmp.write_text(out, encoding="utf-8", newline="\n")
    os.replace(tmp, path)
    return out


# ======================================================================================
# Camera-side flat catalog (parsed by plugins/lstore.c on the body)
# ======================================================================================
def _flat(text: str) -> str:
    """Make a string safe for the flat '|' separated camera format."""
    return str(text).replace("|", "/").replace("\r", " ").replace("\n", " ").strip()


def render_camera_catalog(catalog: Catalog) -> str:
    out: list[str] = []
    out.append("LUMINOL-STORE 1")
    out.append(f"CORE abi={catalog.abi_major} arena={catalog.arena_limit} max={catalog.max_plugins}")
    for c in catalog.categories:
        out.append(f"CAT|{_flat(c.get('id',''))}|{_flat(c.get('name',''))}")
    for p in catalog.plugins:
        out.append("|".join([
            "PKG",
            _flat(p.get("id", "")),
            _flat(p.get("file", "")),
            _flat(p.get("category", "")),
            _flat(p.get("name", "")),
            _flat(p.get("version", "")),
            str(int(p.get("size", 0))),
            _flat(p.get("sha256", "")),
            _flat(p.get("crc32", "")),
            str(int(p.get("abi_major", catalog.abi_major))),
            str(int(p.get("payload", 0))),
            str(int(p.get("bss", 0))),
            str(int(p.get("relocs", 0))),
        ]))
        if p.get("desc"):
            out.append(f"DESC|{_flat(p.get('id',''))}|{_flat(p['desc'])}")
        if p.get("tags"):
            out.append(f"TAGS|{_flat(p.get('id',''))}|{_flat(','.join(str(t) for t in p['tags']))}")
        for other in p.get("conflicts", []) or []:
            out.append(f"CONF|{_flat(p.get('id',''))}|{_flat(other)}")
        for anchor in p.get("after", []) or []:
            out.append(f"AFTER|{_flat(p.get('id',''))}|{_flat(anchor)}")
    return "\n".join(out) + "\n"


# ======================================================================================
# Commands
# ======================================================================================
def cmd_search(args: argparse.Namespace) -> int:
    cat = load_catalog(args)
    items = cat.plugins
    if args.category:
        items = [p for p in items if str(p.get("category", "")) == args.category]
    if args.text:
        t = args.text.lower()
        items = [p for p in items
                 if t in str(p.get("id", "")).lower()
                 or t in str(p.get("name", "")).lower()
                 or t in str(p.get("desc", "")).lower()
                 or any(t in str(x).lower() for x in (p.get("tags") or []))]
    if args.json:
        print(json.dumps({"source": cat.source, "plugins": items}, indent=2, ensure_ascii=False))
        return 0
    if not items:
        print("(没有匹配的插件)")
        return 0
    print(f"目录来源: {cat.source}")
    cats = {c.get("id"): c.get("name") for c in cat.categories}
    for p in items:
        print(f"  {p.get('id',''):10s} {str(p.get('name',''))[:16]:18s} "
              f"[{cats.get(p.get('category'), p.get('category'))}] "
              f"v{p.get('version','?')} {int(p.get('size',0)):>7,} B "
              f"{'⚠互斥:' + ','.join(p.get('conflicts') or []) if p.get('conflicts') else ''}")
    print(f"\n共 {len(items)} 个插件;输入 `show <id>` 看详情,`install <id> --target G:\\` 安装")
    return 0


def cmd_show(args: argparse.Namespace) -> int:
    cat = load_catalog(args)
    p = cat.find(args.id)
    if not p:
        print(f"[FAIL] 目录中没有 '{args.id}'")
        return 2
    if args.json:
        print(json.dumps(p, indent=2, ensure_ascii=False))
        return 0
    print(f"  id       : {p.get('id')}")
    print(f"  名称     : {p.get('name')}")
    print(f"  分类     : {cat.category_name(str(p.get('category','')))}")
    print(f"  版本     : {p.get('version')}")
    print(f"  文件     : {p.get('file')}  ({int(p.get('size',0)):,} B)")
    print(f"  竞技场   : payload {int(p.get('payload',0)):,} B + bss {int(p.get('bss',0)):,} B "
          f"= {int(p.get('payload',0))+int(p.get('bss',0)):,} B")
    print(f"  校验     : sha256 {p.get('sha256','')}")
    print(f"             crc32  {p.get('crc32','')}  abi {p.get('abi_major')}")
    print(f"  描述     : {p.get('desc','')}")
    if p.get("tags"):
        print(f"  标签     : {', '.join(str(t) for t in p['tags'])}")
    if p.get("conflicts"):
        print(f"  互斥     : {', '.join(str(c) for c in p['conflicts'])}")
    if p.get("after"):
        print(f"  建议顺序 : 排在 {', '.join(str(a) for a in p['after'])} 之后")
    return 0


def cmd_install(args: argparse.Namespace) -> int:
    cat = load_catalog(args)
    plugin = cat.find(args.id)
    if not plugin:
        print(f"[FAIL] 目录中没有 '{args.id}'")
        return 2
    target = Path(args.target).resolve()
    if not target.is_dir():
        print(f"[FAIL] SD 卡目录不存在: {target}")
        return 2

    fname = str(plugin.get("file", ""))
    card = CardState(target)
    sizes = card_image_sizes(target)

    print(f"=== 安装 {plugin.get('id')} ({plugin.get('name')}) -> {target} ===")
    hard, warn = detect_conflicts(cat, plugin, card, sizes)
    for w in warn:
        print(f"[WARN] {w}")
    if hard and not args.force:
        for h in hard:
            print(f"[FAIL] {h}")
        print("\n冲突检测未通过,已中止下载(可用 --force 强行覆盖,但请先确认)。")
        return 1
    for h in hard:
        print(f"[FORCE] {h}")

    # download
    url = cat.package_url(plugin)
    print(f"下载: {url}")
    blob = http_get(url, timeout=args.timeout)
    if len(blob) != int(plugin.get("size", len(blob))):
        print(f"[FAIL] 包大小不符: 期望 {plugin.get('size')} B, 实得 {len(blob):,} B")
        return 1
    got = sha256_hex(blob)
    if plugin.get("sha256") and got != plugin["sha256"]:
        print(f"[FAIL] SHA-256 不符: 期望 {plugin['sha256']}, 实得 {got}")
        return 1
    try:
        info = parse_s5p(blob)
    except ValueError as exc:
        print(f"[FAIL] S5P1 容器校验失败: {exc}")
        return 1
    print(f"[PASS] 包校验通过: {len(blob):,} B  sha256={got[:16]}…  crc32=0x{info['crc32']:08X}  "
          f"arena={info['image_bytes']:,} B")

    # Re-run the arena check with the REAL header numbers (catalog metadata may be stale)
    new_sizes = dict(sizes)
    new_sizes[fname] = {"peak": info["payload"] + info["relocs"] * 4, "commit": info["image_bytes"]}
    proj_enabled = list(card.enabled) + [fname]
    fits2, _, err2 = simulate_best_fit_arenas(proj_enabled, new_sizes)
    if not fits2 and not args.force:
        print(f"[FAIL] 按真实包头复核: {err2}")
        return 1

    mods = target / "MODS"
    pkgs = target / "PKGS"
    mods.mkdir(exist_ok=True)
    pkgs.mkdir(exist_ok=True)

    # stage + install
    (pkgs / fname).write_bytes(blob)
    print(f"[PASS] 已暂存: {pkgs / fname}")
    if args.stage_only:
        print("[SKIP] --stage-only:未写入 MODS\\ / LIST.TXT")
        return 0
    (mods / fname).write_bytes(blob)
    print(f"[PASS] 已安装: {mods / fname}")

    after = None
    if plugin.get("after"):
        after = str(plugin["after"][0]) + ".s5p"
    update_list_txt(card.list_path, add=fname, remove=None, after=after)
    enabled = parse_list_txt(card.list_path.read_text(encoding="utf-8", errors="replace"))
    all_sizes = dict(sizes)
    all_sizes[fname] = {"peak": info["payload"] + info["relocs"] * 4, "commit": info["image_bytes"]}
    fits, used, err = simulate_best_fit_arenas(enabled, all_sizes)
    print(f"[{'PASS' if fits else 'FAIL'}] LIST.TXT 已更新: {', '.join(enabled)}")
    print(f"       竞技场占用 {used:,}/{cat.arena_limit:,} B (剩余 {cat.arena_limit - used:,} B)")
    if not fits:
        print(f"[FAIL] {err}")
        return 1
    print("提示: 拨电源 OFF -> ON 后生效(插件只在开机时按 LIST.TXT 顺序装载)")
    return 0


def cmd_uninstall(args: argparse.Namespace) -> int:
    target = Path(args.target).resolve()
    card = CardState(target)
    fname = args.file
    if not fname.endswith(".s5p"):
        fname += ".s5p"
    if fname not in card.enabled:
        print(f"[WARN] '{fname}' 不在 LIST.TXT 中(未启用)")
    update_list_txt(card.list_path, add=None, remove=fname, after=None)
    print(f"[PASS] 已从 LIST.TXT 移除: {fname}")
    pkg = target / "MODS" / fname
    if args.purge:
        if pkg.is_file():
            pkg.unlink()
            print(f"[PASS] 已删除包件 {pkg} (释放 {pkg.stat().st_size if pkg.is_file() else 0} B)")
        else:
            print(f"[WARN] 包件不存在: {pkg}")
    elif pkg.is_file():
        print(f"[INFO] 包件仍在卡上 ({pkg.stat().st_size:,} B)，需要彻底删除请加 --purge")
    print("       机身: 拨电源 OFF -> ON 后生效")
    return 0


def cmd_prune(args: argparse.Namespace) -> int:
    """Delete .s5p files in MODS\\ that are not enabled in LIST.TXT (frees card space)."""
    target = Path(args.target).resolve()
    card = CardState(target)
    removed = 0
    freed = 0
    for p in sorted((target / "MODS").glob("*.s5p")):
        if p.name in card.enabled:
            continue
        size = p.stat().st_size
        p.unlink()
        removed += 1
        freed += size
        print(f"[PASS] 已删除未启用包件 {p.name} ({size:,} B)")
    if not removed:
        print("[INFO] 没有未启用的残留包件")
    else:
        print(f"[PASS] 共清理 {removed} 个包件, 释放 {freed:,} B")
    return 0


def cmd_list(args: argparse.Namespace) -> int:
    target = Path(args.target).resolve()
    card = CardState(target)
    sizes = card_image_sizes(target)
    rows = []
    for name in sorted(set(card.enabled) | set(card.present)):
        rows.append({
            "file": name,
            "enabled": name in card.enabled,
            "size": card.present.get(name, 0),
            "arena": sizes.get(name, {}).get("commit", 0),
        })
    if args.json:
        print(json.dumps(rows, indent=2, ensure_ascii=False))
        return 0
    print(f"=== {target}\\MODS ===")
    for r in rows:
        flag = "启用" if r["enabled"] else "未启用"
        print(f"  {r['file']:14s} {flag:6s} file={r['size']:>7,} B  arena={r['arena']:>8,} B")
    fits, used, err = simulate_best_fit_arenas(card.enabled, sizes)
    print(f"  竞技场 {used:,}/{PLUGIN_ARENA_LIMIT:,} B (剩余 {PLUGIN_ARENA_LIMIT - used:,} B)"
          + ("" if fits else f"  !! {err}"))
    return 0


def cmd_conflicts(args: argparse.Namespace) -> int:
    target = Path(args.target).resolve()
    cat = load_catalog(args)
    card = CardState(target)
    sizes = card_image_sizes(target)
    report = []
    for plugin in cat.plugins:
        fname = str(plugin.get("file", ""))
        if fname in card.enabled:
            continue
        hard, warn = detect_conflicts(cat, plugin, card, sizes)
        report.append({"id": plugin.get("id"), "file": fname, "hard": hard, "warn": warn})
    if args.json:
        print(json.dumps(report, indent=2, ensure_ascii=False))
        return 0
    print(f"=== 冲突报告 ({target}) ===")
    for r in report:
        state = "冲突" if r["hard"] else ("注意" if r["warn"] else "可安装")
        print(f"  {r['id']:10s} [{state}]")
        for h in r["hard"]:
            print(f"      [FAIL] {h}")
        for w in r["warn"]:
            print(f"      [WARN] {w}")
    return 0


def cmd_export(args: argparse.Namespace) -> int:
    cat = load_catalog(args)
    target = Path(args.target).resolve()
    pkgs = target / "PKGS"
    pkgs.mkdir(parents=True, exist_ok=True)
    (pkgs / "CATALOG.TXT").write_text(render_camera_catalog(cat), encoding="utf-8", newline="\n")
    (pkgs / "STORE.JSN").write_text(json.dumps(cat.data, indent=2, ensure_ascii=False), encoding="utf-8", newline="\n")
    print(f"[PASS] 已写出 {pkgs / 'CATALOG.TXT'} (机身端解析格式)")
    print(f"[PASS] 已写出 {pkgs / 'STORE.JSN'} (PC 端缓存)")
    if args.server:
        (pkgs / "SERVER.TXT").write_text(args.server.strip() + "\n", encoding="utf-8", newline="\n")
        print(f"[PASS] 已写出 {pkgs / 'SERVER.TXT'} -> {args.server.strip()}")
    return 0


def cmd_server_set(args: argparse.Namespace) -> int:
    """Write the in-camera store server address (A:\\PKGS\\SERVER.TXT).

    One line, one base URL.  The camera reads it at boot, so switching between a LAN
    address, a public IP and a local test server is just a matter of rewriting this file.
    """
    target = Path(args.target).resolve()
    pkgs = target / "PKGS"
    pkgs.mkdir(parents=True, exist_ok=True)
    url = args.url.strip()
    if url and not (url.startswith("http://") or url.startswith("https://")):
        url = "http://" + url
    if url:
        url = url.rstrip("/")
    (pkgs / "SERVER.TXT").write_text(url + "\n", encoding="utf-8", newline="\n")
    print(f"[PASS] 服务器地址已写入 {pkgs / 'SERVER.TXT'}: {url or '(清空)'}")
    print("       机身: 设置 → 其他 → Luminol → 插件商店 → 服务器 (重启后生效)")
    return 0


def cmd_server_show(args: argparse.Namespace) -> int:
    target = Path(args.target).resolve()
    f = target / "PKGS" / "SERVER.TXT"
    if not f.is_file():
        print(f"[WARN] 未找到 {f}")
        return 1
    print(f"[PASS] {f}: {f.read_text(encoding='utf-8', errors='replace').strip()}")
    return 0


def cmd_serve(args: argparse.Namespace) -> int:
    import http.server
    import socketserver

    root = Path(args.root).resolve()

    class Handler(http.server.SimpleHTTPRequestHandler):
        def __init__(self, *a: Any, **kw: Any) -> None:
            super().__init__(*a, directory=str(root), **kw)

        def log_message(self, *a: Any, **kw: Any) -> None:
            pass

    socketserver.TCPServer.allow_reuse_address = True
    with socketserver.TCPServer(("127.0.0.1", args.port), Handler) as httpd:
        print(f"本地目录服务: http://127.0.0.1:{args.port}/  (root={root})")
        print(f"  客户端示例: lstore.py search --catalog-url http://127.0.0.1:{args.port}/catalog.json")
        try:
            httpd.serve_forever()
        except KeyboardInterrupt:
            print("\n已停止")
    return 0


# ======================================================================================
def main() -> int:
    ap = argparse.ArgumentParser(description="Luminol 插件商店 PC 端客户端")
    ap.add_argument("--catalog-url", default=None, help="在线目录 JSON 地址(也可用环境变量 LUMINOL_STORE_URL)")
    ap.add_argument("--catalog-file", default=None, help="本地目录 JSON(默认 store/catalog.json)")
    ap.add_argument("--timeout", type=int, default=30)
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("search", help="浏览目录")
    p.add_argument("--category", default=None)
    p.add_argument("--text", default=None)
    p.add_argument("--json", action="store_true")
    p.set_defaults(func=cmd_search)

    p = sub.add_parser("show", help="插件详情")
    p.add_argument("id")
    p.add_argument("--json", action="store_true")
    p.set_defaults(func=cmd_show)

    p = sub.add_parser("install", help="下载 + 校验 + 冲突检测 + 安装")
    p.add_argument("id")
    p.add_argument("--target", required=True, help="SD 卡根目录(例如 G:\\)")
    p.add_argument("--force", action="store_true", help="忽略硬冲突强行安装")
    p.add_argument("--stage-only", action="store_true", help="只下载到 PKGS\\,不写 MODS\\ 与 LIST.TXT")
    p.set_defaults(func=cmd_install)

    p = sub.add_parser("uninstall", help="从 LIST.TXT 移除")
    p.add_argument("file")
    p.add_argument("--target", required=True)
    p.add_argument("--purge", action="store_true", help="同时删除 MODS\\ 下的 .s5p(释放空间)")
    p.set_defaults(func=cmd_uninstall)

    p = sub.add_parser("prune", help="删除 MODS\\ 下未启用的残留 .s5p")
    p.add_argument("--target", required=True)
    p.set_defaults(func=cmd_prune)

    p = sub.add_parser("list", help="列出卡上插件")
    p.add_argument("--target", required=True)
    p.add_argument("--json", action="store_true")
    p.set_defaults(func=cmd_list)

    p = sub.add_parser("conflicts", help="全量冲突报告")
    p.add_argument("--target", required=True)
    p.add_argument("--json", action="store_true")
    p.set_defaults(func=cmd_conflicts)

    p = sub.add_parser("export", help="生成机身端 CATALOG.TXT")
    p.add_argument("--target", required=True)
    p.add_argument("--server", default=None, help="同时写入机身端服务器地址 (A:\\PKGS\\SERVER.TXT)")
    p.set_defaults(func=cmd_export)

    p = sub.add_parser("server", help="机身端商店服务器地址 (A:\\PKGS\\SERVER.TXT)")
    p.add_argument("action", choices=["set", "show"])
    p.add_argument("--target", required=True)
    p.add_argument("--url", default="", help="base URL, 例如 http://192.168.1.10:8080 或 http://1.2.3.4")
    p.set_defaults(func=lambda a: cmd_server_set(a) if a.action == "set" else cmd_server_show(a))

    p = sub.add_parser("serve", help="本地静态目录服务(离线开发用)")
    p.add_argument("--port", type=int, default=8080)
    p.add_argument("--root", default=str(DEVKIT_ROOT / "store"))
    p.set_defaults(func=cmd_serve)

    args = ap.parse_args()
    return int(args.func(args))


if __name__ == "__main__":
    raise SystemExit(main())
