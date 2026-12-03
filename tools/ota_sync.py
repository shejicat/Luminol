#!/usr/bin/env python3
"""Luminol Phase-1 Online Incremental Updater (GitHub OTA + USB-C DevLink).

Checks a rolling GitHub Release manifest (`ota_manifest.json` built by
`.github/workflows/ota-build.yml`) or local `out/` artifacts against the
DC-S5 running DevLink over USB-C (`PC (Tether)` 04DA:2382) -- or a mounted
SD card (`--sd G:\\`) -- and incrementally transfers ONLY changed binaries:

  - Every binary is verified by BOTH SHA-256 and S5DK/S5P1 header CRC32 before
    touching the camera, and verified by readback after writing.
  - When `S5_DK.BIN` is already up-to-date, changed active plugins are live
    hot-reloaded into RAM AND persisted to SD (`OP_PUSH_PLUGIN --persist`)
    with ZERO SD-card swap and ZERO reboot.
  - When `S5_DK.BIN` itself changed, Core + changed plugins are written safely
    to SD with readback verification and take effect on a single OFF -> ON cycle.

Examples:
  # Check cloud updates against camera over USB-C DevLink
  python tools/ota_sync.py check --repo shejicat/Luminol

  # One-click incremental update from cloud over USB-C (with optional mirror)
  python tools/ota_sync.py update --repo shejicat/Luminol
  python tools/ota_sync.py update --repo shejicat/Luminol --mirror https://gh-proxy.com/

  # Incremental USB-C sync straight from local out/ build (no network needed)
  python tools/ota_sync.py update --local

  # Dry-run or check against mounted SD card
  python tools/ota_sync.py check --local --sd G:\\
  python tools/ota_sync.py update --repo shejicat/Luminol --sd G:\\ --dry-run

  # Pack out/S5_DK.BIN + out/mods/*.s5p into an OTA bundle (used by CI & local)
  python tools/ota_sync.py pack --out-dir out/ota_dist
"""

from __future__ import annotations

import argparse
import datetime
import hashlib
import json
import re
import shutil
import struct
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
import zlib
from pathlib import Path
from typing import Any

DEVKIT_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_REPO = "shejicat/Luminol"
DEFAULT_TAG = "ota-latest"
CACHE_DIR = DEVKIT_ROOT / ".ota_cache"

S5DK_MAGIC = 0x4B443553  # "S5DK"
S5P1_MAGIC = 0x31503553  # "S5P1"
FAT83_RE = re.compile(r"^[A-Za-z0-9_-]{1,8}(\.[A-Za-z0-9_-]{1,3})?$")


# ======================================================================================
# Binary header parsing & cryptographic verification (S5DK / S5P1)
# ======================================================================================
def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def parse_s5dk_header(data: bytes) -> dict[str, Any]:
    if len(data) < 32:
        raise ValueError(f"S5_DK.BIN too short ({len(data)} B)")
    magic, abi, load_va, entry_va, payload_sz, bss_sz, crc32, flags = struct.unpack_from("<8I", data, 0)
    if magic != S5DK_MAGIC:
        raise ValueError(f"Bad S5_DK.BIN magic: 0x{magic:08X}")
    return {
        "abi_major": abi,
        "load_va": f"0x{load_va:08X}",
        "entry_va": f"0x{entry_va:08X}",
        "payload_bytes": payload_sz,
        "bss_bytes": bss_sz,
        "crc32": f"0x{crc32:08X}",
        "crc32_int": crc32,
        "flags": flags,
    }


def verify_s5dk_bytes(data: bytes) -> dict[str, Any]:
    hdr = parse_s5dk_header(data)
    psize = hdr["payload_bytes"]
    if len(data) != 32 + psize:
        raise ValueError(f"S5_DK.BIN length mismatch: file={len(data)} B vs header={32 + psize} B")
    calc = zlib.crc32(data[32 : 32 + psize]) & 0xFFFFFFFF
    if calc != hdr["crc32_int"]:
        raise ValueError(f"S5_DK.BIN CRC32 mismatch: hdr=0x{hdr['crc32_int']:08X} calc=0x{calc:08X}")
    hdr["size"] = len(data)
    hdr["sha256"] = sha256_bytes(data)
    return hdr


def parse_s5p1_header(data: bytes) -> dict[str, Any]:
    if len(data) < 32:
        raise ValueError(f"S5P1 too short ({len(data)} B)")
    magic, abi, entry_off, payload_sz, bss_sz, reloc_cnt, crc32, flags = struct.unpack_from("<8I", data, 0)
    if magic != S5P1_MAGIC:
        raise ValueError(f"Bad S5P1 magic: 0x{magic:08X}")
    return {
        "abi_major": abi,
        "entry_off": f"0x{entry_off:X}",
        "payload_bytes": payload_sz,
        "bss_bytes": bss_sz,
        "reloc_count": reloc_cnt,
        "crc32": f"0x{crc32:08X}",
        "crc32_int": crc32,
        "flags": flags,
    }


def verify_s5p1_bytes(data: bytes, name: str = "plugin.s5p") -> dict[str, Any]:
    if not FAT83_RE.match(name):
        raise ValueError(f"Plugin filename violates strict FAT32 8.3: {name!r}")
    hdr = parse_s5p1_header(data)
    body_len = hdr["payload_bytes"] + hdr["reloc_count"] * 4
    if len(data) != 32 + body_len:
        raise ValueError(f"{name}: length mismatch: file={len(data)} B vs header={32 + body_len} B")
    calc = zlib.crc32(data[32 : 32 + body_len]) & 0xFFFFFFFF
    if calc != hdr["crc32_int"]:
        raise ValueError(f"{name}: CRC32 mismatch: hdr=0x{hdr['crc32_int']:08X} calc=0x{calc:08X}")
    hdr["size"] = len(data)
    hdr["sha256"] = sha256_bytes(data)
    return hdr


def parse_crc_int(val: Any) -> int:
    if isinstance(val, int):
        return val & 0xFFFFFFFF
    return int(str(val), 0) & 0xFFFFFFFF


# ======================================================================================
# Manifest builder (pack) & loader (cloud / local)
# ======================================================================================
def build_manifest_from_out(
    core_path: Path,
    mods_dir: Path,
    repo: str = DEFAULT_REPO,
    branch: str = "main",
    commit: str = "local",
    tag: str = DEFAULT_TAG,
) -> tuple[dict[str, Any], dict[str, Path]]:
    if not core_path.is_file():
        raise SystemExit(f"Core binary not found: {core_path} (run build_devkit.py --mod-only first)")
    core_bytes = core_path.read_bytes()
    core_meta = verify_s5dk_bytes(core_bytes)
    core_meta.pop("crc32_int", None)
    core_meta["file"] = "S5_DK.BIN"

    files: dict[str, Path] = {"S5_DK.BIN": core_path}
    plugins: dict[str, dict[str, Any]] = {}
    if mods_dir.is_dir():
        for p in sorted(mods_dir.glob("*.s5p")):
            raw = p.read_bytes()
            meta = verify_s5p1_bytes(raw, p.name)
            meta.pop("crc32_int", None)
            meta["file"] = p.name
            plugins[p.name] = meta
            files[p.name] = p

    if not plugins:
        raise SystemExit(f"No .s5p plugins found in {mods_dir}")

    now_utc = datetime.datetime.now(datetime.timezone.utc).replace(microsecond=0).isoformat().replace("+00:00", "Z")
    manifest = {
        "schema": 1,
        "repo": repo,
        "branch": branch,
        "tag": tag,
        "commit": commit,
        "short_commit": commit[:7] if commit else "local",
        "built_at": now_utc,
        "core": core_meta,
        "plugins": plugins,
    }
    return manifest, files


def apply_mirror(url: str, mirror: str | None) -> str:
    if not mirror:
        return url
    m = mirror.rstrip("/") + "/"
    if url.startswith(m):
        return url
    return m + url


def http_get_bytes(url: str, timeout: int = 30) -> bytes:
    req = urllib.request.Request(
        url,
        headers={
            "User-Agent": "Luminol-OTA-Sync/1.0",
            "Accept": "*/*",
        },
    )
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return resp.read()
    except urllib.error.HTTPError as exc:
        raise SystemExit(
            f"[FAIL] HTTP {exc.code} fetching {url}\n"
            f"  Hint: Make sure the '{DEFAULT_TAG}' GitHub Release has been built by GitHub Actions,\n"
            f"  or pass --local to sync from local out/ build, or --mirror <prefix> if GitHub is slow."
        ) from exc
    except urllib.error.URLError as exc:
        raise SystemExit(
            f"[FAIL] Network error fetching {url}: {exc.reason}\n"
            f"  Hint: Try --mirror https://gh-proxy.com/ or --local for offline USB-C sync."
        ) from exc


class ArtifactSource:
    """Provides manifest + verified binary bytes from either cloud release or local dir."""

    def __init__(self, manifest: dict[str, Any], base_url: str | None, local_files: dict[str, Path] | None,
                 mirror: str | None = None, timeout: int = 30):
        self.manifest = manifest
        self.base_url = base_url
        self.local_files = local_files or {}
        self.mirror = mirror
        self.timeout = timeout
        commit = manifest.get("short_commit") or "unknown"
        self.cache_dir = CACHE_DIR / re.sub(r"[^A-Za-z0-9._-]", "_", str(commit))

    def fetch_verified(self, filename: str, meta: dict[str, Any], is_core: bool = False) -> bytes:
        exp_sha = str(meta["sha256"]).lower()
        exp_crc = parse_crc_int(meta["crc32"])

        if filename in self.local_files:
            data = self.local_files[filename].read_bytes()
        else:
            self.cache_dir.mkdir(parents=True, exist_ok=True)
            cached = self.cache_dir / filename
            if cached.is_file():
                cand = cached.read_bytes()
                if sha256_bytes(cand).lower() == exp_sha:
                    data = cand
                else:
                    data = self._download(filename)
                    cached.write_bytes(data)
            else:
                data = self._download(filename)
                cached.write_bytes(data)

        got_sha = sha256_bytes(data).lower()
        if got_sha != exp_sha:
            raise SystemExit(f"[FAIL] SHA-256 mismatch for {filename}: expected {exp_sha}, got {got_sha}")
        parsed = verify_s5dk_bytes(data) if is_core else verify_s5p1_bytes(data, filename)
        if parsed["crc32_int"] != exp_crc:
            raise SystemExit(
                f"[FAIL] Header CRC32 mismatch for {filename}: expected 0x{exp_crc:08X}, got 0x{parsed['crc32_int']:08X}"
            )
        return data

    def _download(self, filename: str) -> bytes:
        assert self.base_url is not None
        url = apply_mirror(self.base_url.rstrip("/") + "/" + urllib.parse.quote(filename), self.mirror)
        print(f"  [download] {filename} <- {url}")
        return http_get_bytes(url, timeout=self.timeout)


def resolve_source(args: argparse.Namespace) -> ArtifactSource:
    if args.local:
        out_dir = DEVKIT_ROOT / "out"
        commit = "local"
        try:
            import subprocess
            res = subprocess.run(
                ["git", "-C", str(DEVKIT_ROOT), "rev-parse", "--short", "HEAD"],
                capture_output=True, text=True, check=False,
            )
            if res.returncode == 0 and res.stdout.strip():
                commit = res.stdout.strip()
        except Exception:
            pass
        manifest, files = build_manifest_from_out(
            out_dir / "S5_DK.BIN", out_dir / "mods", repo=args.repo, commit=commit
        )
        return ArtifactSource(manifest, base_url=None, local_files=files)

    if args.local_dir:
        d = Path(args.local_dir)
        mpath = d / "ota_manifest.json"
        if not mpath.is_file():
            raise SystemExit(f"ota_manifest.json not found in {d}")
        manifest = json.loads(mpath.read_text(encoding="utf-8"))
        files = {p.name: p for p in d.iterdir() if p.is_file()}
        return ArtifactSource(manifest, base_url=None, local_files=files)

    if args.manifest_url:
        murl = args.manifest_url
        base_url = murl.rsplit("/", 1)[0]
    else:
        base_url = f"https://github.com/{args.repo}/releases/download/{args.tag}"
        murl = base_url + "/ota_manifest.json"

    fetch_url = apply_mirror(murl, args.mirror)
    print(f"[ota] Fetching manifest: {fetch_url}")
    raw = http_get_bytes(fetch_url, timeout=args.http_timeout)
    try:
        manifest = json.loads(raw.decode("utf-8"))
    except Exception as exc:
        raise SystemExit(f"[FAIL] Invalid JSON in manifest from {fetch_url}: {exc}") from exc
    if manifest.get("schema") != 1 or "core" not in manifest or "plugins" not in manifest:
        raise SystemExit(f"[FAIL] Unsupported OTA manifest schema: {manifest.get('schema')}")
    return ArtifactSource(manifest, base_url=base_url, local_files=None, mirror=args.mirror, timeout=args.http_timeout)


# ======================================================================================
# Target transports: USB-C DevLink (zero-SD-swap) & mounted SD card fallback
# ======================================================================================
class TargetBase:
    label: str = "target"
    supports_hot_reload: bool = False

    def close(self) -> None:
        pass

    def get_core_crc(self) -> int | None:
        raise NotImplementedError

    def get_plugin_states(self, plugin_names: list[str]) -> dict[str, dict[str, Any]]:
        """Return per-plugin dict: {crc32: int|None, loaded: bool, enabled: bool, status: str}."""
        raise NotImplementedError

    def write_core(self, data: bytes) -> None:
        raise NotImplementedError

    def write_plugin_sd(self, name: str, data: bytes) -> None:
        raise NotImplementedError

    def hot_reload_plugin(self, name: str, data: bytes) -> str:
        raise NotImplementedError


def parse_list_txt_enabled(text: str) -> set[str]:
    out: set[str] = set()
    for line in text.splitlines():
        s = line.strip()
        if not s or s.startswith("#"):
            continue
        out.add(s.lower())
    return out


class SdCardTarget(TargetBase):
    """Mounted SD card target (great for offline testing or card-reader fallback)."""

    supports_hot_reload = False

    def __init__(self, root: Path):
        self.root = root
        if not self.root.exists():
            raise SystemExit(f"SD card path not found: {self.root}")
        self.label = f"SD Card ({self.root})"

    def get_core_crc(self) -> int | None:
        p = self.root / "S5_DK.BIN"
        if not p.is_file():
            return None
        try:
            return parse_s5dk_header(p.read_bytes()[:32])["crc32_int"]
        except Exception:
            return None

    def get_plugin_states(self, plugin_names: list[str]) -> dict[str, dict[str, Any]]:
        mods_dir = self.root / "MODS"
        list_path = mods_dir / "LIST.TXT"
        enabled: set[str] = set()
        if list_path.is_file():
            enabled = parse_list_txt_enabled(list_path.read_text(encoding="utf-8", errors="replace"))
        states: dict[str, dict[str, Any]] = {}
        for name in plugin_names:
            p = mods_dir / name
            crc: int | None = None
            if p.is_file():
                try:
                    crc = parse_s5p1_header(p.read_bytes()[:32])["crc32_int"]
                except Exception:
                    crc = None
            is_en = name.lower() in enabled
            states[name] = {
                "crc32": crc,
                "loaded": False,
                "enabled": is_en,
                "status": "ENABLED" if is_en else ("ON_SD" if crc is not None else "ABSENT"),
            }
        return states

    def write_core(self, data: bytes) -> None:
        dst = self.root / "S5_DK.BIN"
        dst.write_bytes(data)
        if sha256_bytes(dst.read_bytes()) != sha256_bytes(data):
            raise SystemExit(f"[FAIL] Readback SHA-256 mismatch writing {dst}")

    def write_plugin_sd(self, name: str, data: bytes) -> None:
        mods_dir = self.root / "MODS"
        mods_dir.mkdir(parents=True, exist_ok=True)
        dst = mods_dir / name
        dst.write_bytes(data)
        if sha256_bytes(dst.read_bytes()) != sha256_bytes(data):
            raise SystemExit(f"[FAIL] Readback SHA-256 mismatch writing {dst}")


class DevLinkTarget(TargetBase):
    """Zero-SD-swap USB-C PTP DevLink target (04DA:2382)."""

    supports_hot_reload = True

    def __init__(self, pid: int | None = None, timeout: int = 10000):
        # Import s5_dev from the same tools/ directory
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        import s5_dev  # type: ignore

        self.s5_dev = s5_dev
        self.ptp = s5_dev.S5PtpClient(pid=pid, timeout_ms=timeout)
        self.ptp.open()
        _, _, ping_data = self.ptp.transact(s5_dev.OP_PING, expect_data_in=True)
        self.info = s5_dev.parse_devlink_info(ping_data)
        _, _, led_data = self.ptp.transact(s5_dev.OP_LEDGER, expect_data_in=True)
        self.ledger = s5_dev.parse_ledger(led_data)
        self.drive = self.ledger["list_drive"]
        self.label = (
            f"USB-C DevLink v{self.info['version']} "
            f"(drive={self.drive}:, loaded={self.ledger['loaded_count']}/{self.ledger['listed_count']}, "
            f"arena_free={self.info['arena_free_bytes']:,} B)"
        )

    def close(self) -> None:
        try:
            self.ptp.close()
        except Exception:
            pass

    def _read_sd_bytes(self, remote_path: str, max_bytes: int | None = None) -> bytes | None:
        s5 = self.s5_dev
        raw_path = remote_path.encode("ascii")
        rc, _, _ = self.ptp.transact(s5.OP_SET_PATH, (), data_out=raw_path.ljust(64, b"\x00"))
        if rc != s5.PTP_RC_OK:
            return None
        out = bytearray()
        off = 0
        while True:
            want = s5.MAX_TX_CHUNK if max_bytes is None else min(s5.MAX_TX_CHUNK, max_bytes - len(out))
            if want <= 0:
                break
            try:
                rc, params, chunk = self.ptp.transact(s5.OP_FILE_READ, (off, want), expect_data_in=True)
            except s5.PtpError:
                return None if not out else bytes(out)
            if rc != s5.PTP_RC_OK:
                return None if not out else bytes(out)
            out.extend(chunk)
            off += len(chunk)
            eof = params[1] if len(params) >= 2 else (1 if len(chunk) < want else 0)
            if not chunk or eof == 1 or (max_bytes is not None and len(out) >= max_bytes):
                break
        return bytes(out) if out else None

    def _write_sd_bytes(self, remote_path: str, data: bytes) -> None:
        s5 = self.s5_dev
        path_hdr = remote_path.encode("ascii").ljust(64, b"\x00")
        if len(data) <= s5.MAX_TX_CHUNK - 64:
            payload = path_hdr + data
            flags = s5.FWR_OPEN | s5.FWR_CLOSE | s5.FWR_MKDIR
            rc, params, _ = self.ptp.transact(s5.OP_FILE_WRITE, (len(payload), flags), data_out=payload)
            if rc != s5.PTP_RC_OK:
                raise SystemExit(f"[FAIL] DevLink write {remote_path}: rc=0x{rc:04X} params={params}")
            return

        off = 0
        opened = False
        try:
            while off < len(data):
                if not opened:
                    take = min(s5.FILE_WRITE_CHUNK - 64, len(data) - off)
                    is_last = (off + take) >= len(data)
                    flags = s5.FWR_OPEN | s5.FWR_MKDIR | (s5.FWR_CLOSE if is_last else 0)
                    payload = path_hdr + data[off : off + take]
                    opened = True
                else:
                    take = min(s5.FILE_WRITE_CHUNK, len(data) - off)
                    is_last = (off + take) >= len(data)
                    flags = s5.FWR_CONT | (s5.FWR_CLOSE if is_last else 0)
                    payload = data[off : off + take]
                rc, params, _ = self.ptp.transact(s5.OP_FILE_WRITE, (len(payload), flags), data_out=payload)
                if rc != s5.PTP_RC_OK:
                    raise SystemExit(
                        f"[FAIL] DevLink write {remote_path} @ {off}: rc=0x{rc:04X} params={params}"
                    )
                off += take
                if is_last:
                    opened = False
        except BaseException:
            if opened:
                try:
                    self.ptp.transact(s5.OP_FILE_WRITE, (0, s5.FWR_CLOSE), data_out=b"")
                except Exception:
                    pass
            raise

    def get_core_crc(self) -> int | None:
        hdr_bytes = self._read_sd_bytes(f"{self.drive}:\\S5_DK.BIN", max_bytes=32)
        if not hdr_bytes or len(hdr_bytes) < 32:
            return None
        try:
            return parse_s5dk_header(hdr_bytes)["crc32_int"]
        except Exception:
            return None

    def get_plugin_states(self, plugin_names: list[str]) -> dict[str, dict[str, Any]]:
        ledger_by_name = {r["name"].lower(): r for r in self.ledger["records"]}
        list_raw = self._read_sd_bytes(f"{self.drive}:\\MODS\\LIST.TXT", max_bytes=4096)
        enabled = parse_list_txt_enabled(list_raw.decode("utf-8", "replace")) if list_raw else set()

        states: dict[str, dict[str, Any]] = {}
        for name in plugin_names:
            low = name.lower()
            rec = ledger_by_name.get(low)
            if rec is not None and rec["status"] == 0:
                states[name] = {
                    "crc32": rec["crc32"],
                    "loaded": True,
                    "enabled": True,
                    "status": "LOADED",
                }
                continue
            hdr_bytes = self._read_sd_bytes(f"{self.drive}:\\MODS\\{name}", max_bytes=32)
            crc: int | None = None
            if hdr_bytes and len(hdr_bytes) >= 32:
                try:
                    crc = parse_s5p1_header(hdr_bytes)["crc32_int"]
                except Exception:
                    crc = None
            is_en = low in enabled or (rec is not None)
            states[name] = {
                "crc32": crc,
                "loaded": False,
                "enabled": is_en,
                "status": ("FAILED" if rec is not None else ("ENABLED" if is_en else ("ON_SD" if crc is not None else "ABSENT"))),
            }
        return states

    def write_core(self, data: bytes) -> None:
        remote = f"{self.drive}:\\S5_DK.BIN"
        self._write_sd_bytes(remote, data)
        # Full readback SHA-256 verification so S5_DK.BIN can never be left half-written!
        rb = self._read_sd_bytes(remote)
        if rb is None or sha256_bytes(rb) != sha256_bytes(data):
            raise SystemExit(f"[FAIL] Readback SHA-256 mismatch after writing {remote}! Do NOT reboot until retried.")

    def write_plugin_sd(self, name: str, data: bytes) -> None:
        remote = f"{self.drive}:\\MODS\\{name}"
        self._write_sd_bytes(remote, data)
        rb = self._read_sd_bytes(remote, max_bytes=32)
        exp_crc = parse_s5p1_header(data)["crc32_int"]
        if not rb or len(rb) < 32 or parse_s5p1_header(rb)["crc32_int"] != exp_crc:
            raise SystemExit(f"[FAIL] Header CRC32 readback verification failed for {remote}")

    def hot_reload_plugin(self, name: str, data: bytes) -> str:
        s5 = self.s5_dev
        max_s5p = s5.MAX_TX_CHUNK - 32
        if len(data) > max_s5p:
            # Too big for 256 KiB staging -> fall back to SD stream write
            self.write_plugin_sd(name, data)
            return "SD_ONLY(too_large_for_stage)"
        payload = name.encode("ascii").ljust(32, b"\x00") + data
        rc, params, _ = self.ptp.transact(s5.OP_PUSH_PLUGIN, (1, len(payload)), data_out=payload)
        st = params[0] if len(params) > 0 else 0xFF
        load_base = params[1] if len(params) > 1 else 0
        slot = params[2] if len(params) > 2 else 0xFFFFFFFF
        init_rc = struct.unpack("<i", struct.pack("<I", params[3]))[0] if len(params) > 3 else 0
        persisted = params[4] if len(params) > 4 else 0
        if rc != s5.PTP_RC_OK or st != 0 or persisted == 0:
            raise SystemExit(
                f"[FAIL] Hot-reload {name}: rc=0x{rc:04X} st={st} slot={slot} init_rc={init_rc} persisted={persisted}"
            )
        return f"HOT_RELOADED+PERSIST(slot={slot}, base=0x{load_base:08X})"


# ======================================================================================
# Subcommands: pack / check / update
# ======================================================================================
def cmd_pack(args: argparse.Namespace) -> None:
    out_dir = Path(args.out_dir)
    manifest, files = build_manifest_from_out(
        Path(args.core),
        Path(args.mods_dir),
        repo=args.repo,
        branch=args.branch,
        commit=args.commit,
        tag=args.tag,
    )
    out_dir.mkdir(parents=True, exist_ok=True)
    # Clean stale .s5p / manifest in out_dir
    for old in out_dir.glob("*.s5p"):
        old.unlink()

    sums: list[str] = []
    for fname, src in sorted(files.items()):
        dst = out_dir / fname
        if src.resolve() != dst.resolve():
            shutil.copy2(src, dst)
        sha = sha256_bytes(dst.read_bytes())
        sums.append(f"{sha}  {fname}")

    mpath = out_dir / "ota_manifest.json"
    mpath.write_text(json.dumps(manifest, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    sums.append(f"{sha256_bytes(mpath.read_bytes())}  ota_manifest.json")
    (out_dir / "SHA256SUMS.txt").write_text("\n".join(sums) + "\n", encoding="utf-8")

    print(
        f"[PASS] Packed OTA bundle -> {out_dir} "
        f"(commit={manifest['short_commit']}, core={manifest['core']['crc32']}, "
        f"plugins={len(manifest['plugins'])})"
    )


def compute_diff(
    manifest: dict[str, Any],
    target: TargetBase,
    only_filter: set[str] | None = None,
    core_only: bool = False,
    plugins_only: bool = False,
    enabled_only: bool = False,
) -> dict[str, Any]:
    core_meta = manifest["core"]
    want_core_crc = parse_crc_int(core_meta["crc32"])
    cur_core_crc = target.get_core_crc()
    core_changed = (not plugins_only) and (cur_core_crc != want_core_crc)

    plugin_names = sorted(manifest["plugins"].keys())
    cur_plugins = target.get_plugin_states(plugin_names)

    rows: list[dict[str, Any]] = []
    for name in plugin_names:
        if core_only:
            continue
        if only_filter is not None and name.lower() not in only_filter:
            continue
        meta = manifest["plugins"][name]
        want_crc = parse_crc_int(meta["crc32"])
        st = cur_plugins.get(name, {"crc32": None, "loaded": False, "enabled": False, "status": "ABSENT"})
        if enabled_only and not st["enabled"]:
            continue
        cur_crc = st["crc32"]
        if cur_crc is None:
            action = "NEW"
        elif cur_crc != want_crc:
            action = "UPDATE"
        else:
            action = "UP-TO-DATE"
        rows.append({
            "name": name,
            "action": action,
            "cur_crc": cur_crc,
            "want_crc": want_crc,
            "size": meta["size"],
            "loaded": st["loaded"],
            "enabled": st["enabled"],
            "status": st["status"],
            "meta": meta,
        })

    return {
        "core_changed": core_changed,
        "cur_core_crc": cur_core_crc,
        "want_core_crc": want_core_crc,
        "core_meta": core_meta,
        "plugins": rows,
    }


def print_diff_table(manifest: dict[str, Any], target: TargetBase, diff: dict[str, Any]) -> tuple[int, int]:
    print(f"\n=== Luminol OTA Check ({manifest.get('repo')}@{manifest.get('short_commit')}, built {manifest.get('built_at')}) ===")
    print(f"Target : {target.label}")
    cur_c = f"0x{diff['cur_core_crc']:08X}" if diff["cur_core_crc"] is not None else "ABSENT    "
    c_act = "UPDATE" if diff["core_changed"] else "UP-TO-DATE"
    print(
        f"  {'ITEM':<16} {'TARGET_STATE':<10} {'CURRENT_CRC':<12} {'REMOTE_CRC':<12} {'SIZE':>8}  ACTION"
    )
    print(
        f"  {'S5_DK.BIN':<16} {'CORE':<10} {cur_c:<12} {diff['core_meta']['crc32']:<12} "
        f"{diff['core_meta']['size']:>8}  {c_act}"
    )

    n_updates = 1 if diff["core_changed"] else 0
    n_new = 0
    for r in diff["plugins"]:
        cur_s = f"0x{r['cur_crc']:08X}" if r["cur_crc"] is not None else "ABSENT    "
        if r["action"] == "UPDATE":
            n_updates += 1
        elif r["action"] == "NEW":
            n_new += 1
        hint = ""
        if r["action"] == "UPDATE" and target.supports_hot_reload and r["loaded"] and not diff["core_changed"]:
            hint = " (live hot-reload)"
        print(
            f"  {r['name']:<16} {r['status']:<10} {cur_s:<12} {r['meta']['crc32']:<12} "
            f"{r['size']:>8}  {r['action']}{hint}"
        )
    print(f"\nSummary: {n_updates} update(s), {n_new} new plugin(s) available.")
    return n_updates, n_new


def open_target(args: argparse.Namespace) -> TargetBase:
    if args.sd:
        return SdCardTarget(Path(args.sd))
    return DevLinkTarget(pid=args.pid, timeout=args.timeout)


def cmd_check(args: argparse.Namespace) -> None:
    src = resolve_source(args)
    only_filter = {x.strip().lower() for x in args.only.split(",") if x.strip()} if args.only else None
    target = open_target(args)
    try:
        diff = compute_diff(
            src.manifest,
            target,
            only_filter=only_filter,
            core_only=args.core_only,
            plugins_only=args.plugins_only,
            enabled_only=args.enabled_only,
        )
        print_diff_table(src.manifest, target, diff)
    finally:
        target.close()


def cmd_update(args: argparse.Namespace) -> None:
    src = resolve_source(args)
    only_filter = {x.strip().lower() for x in args.only.split(",") if x.strip()} if args.only else None
    target = open_target(args)
    try:
        diff = compute_diff(
            src.manifest,
            target,
            only_filter=only_filter,
            core_only=args.core_only,
            plugins_only=args.plugins_only,
            enabled_only=args.enabled_only,
        )
        n_upd, n_new = print_diff_table(src.manifest, target, diff)
        to_apply = [r for r in diff["plugins"] if r["action"] in ("UPDATE", "NEW")]
        if not diff["core_changed"] and not to_apply:
            print("[OK] Camera is already 100% up-to-date. Nothing to transfer!")
            return
        if args.dry_run:
            print("[DRY-RUN] No files were written to the camera.")
            return

        t0 = time.perf_counter()
        need_reboot = False

        # 1) Pre-fetch & cryptographically verify ALL required payloads before touching camera!
        core_bytes: bytes | None = None
        if diff["core_changed"]:
            core_bytes = src.fetch_verified("S5_DK.BIN", diff["core_meta"], is_core=True)
        plugin_blobs: list[tuple[dict[str, Any], bytes]] = []
        for r in to_apply:
            blob = src.fetch_verified(r["name"], r["meta"], is_core=False)
            plugin_blobs.append((r, blob))

        # 2) Apply Core update first (atomic stream write + full SHA-256 readback verify)
        if core_bytes is not None:
            print(f"[ota] Updating S5_DK.BIN ({len(core_bytes):,} B, CRC={diff['core_meta']['crc32']}) ...")
            target.write_core(core_bytes)
            print("  [OK] S5_DK.BIN verified by readback SHA-256.")
            need_reboot = True

        # 3) Apply incremental plugin updates
        for r, blob in plugin_blobs:
            name = r["name"]
            can_hot = (
                target.supports_hot_reload
                and r["loaded"]
                and not need_reboot
                and not args.no_hot_reload
            )
            if can_hot:
                res = target.hot_reload_plugin(name, blob)
                print(f"  [OK] {name:<16} ({len(blob):,} B) -> {res}")
            else:
                target.write_plugin_sd(name, blob)
                tag = "SD_SYNCED (reboot to activate)" if r["enabled"] else "SD_SYNCED (disabled in LIST.TXT)"
                print(f"  [OK] {name:<16} ({len(blob):,} B) -> {tag}")
                if r["enabled"]:
                    need_reboot = True

        dt = time.perf_counter() - t0
        print(f"\n[PASS] Incremental OTA sync finished in {dt:.2f}s (core={1 if core_bytes else 0}, plugins={len(plugin_blobs)}).")
        if need_reboot:
            print("  >> Please flip camera power switch OFF -> ON once to activate updated Core / plugins.")
        else:
            print("  >> All active plugin updates were hot-reloaded live into RAM (no reboot needed!).")
    finally:
        target.close()


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(
        description="Luminol Phase-1 Online Incremental Updater (GitHub OTA + USB-C DevLink)"
    )
    sub = ap.add_subparsers(dest="cmd", required=True)

    # pack
    sp_pack = sub.add_parser("pack", help="Pack out/S5_DK.BIN + out/mods/*.s5p into an OTA bundle")
    sp_pack.add_argument("--core", default=str(DEVKIT_ROOT / "out" / "S5_DK.BIN"))
    sp_pack.add_argument("--mods-dir", default=str(DEVKIT_ROOT / "out" / "mods"))
    sp_pack.add_argument("--out-dir", default=str(DEVKIT_ROOT / "out" / "ota_dist"))
    sp_pack.add_argument("--repo", default=DEFAULT_REPO)
    sp_pack.add_argument("--branch", default="main")
    sp_pack.add_argument("--commit", default="local")
    sp_pack.add_argument("--tag", default=DEFAULT_TAG)
    sp_pack.set_defaults(func=cmd_pack)

    def add_common_sync_args(p: argparse.ArgumentParser) -> None:
        p.add_argument("--repo", default=DEFAULT_REPO, help=f"GitHub owner/repo (default: {DEFAULT_REPO})")
        p.add_argument("--tag", default=DEFAULT_TAG, help=f"GitHub Release tag (default: {DEFAULT_TAG})")
        p.add_argument("--manifest-url", default=None, help="Explicit URL to ota_manifest.json")
        p.add_argument("--mirror", default=None, help="Optional URL prefix mirror (e.g. https://gh-proxy.com/)")
        p.add_argument("--local", action="store_true", help="Use local out/ build instead of downloading from GitHub")
        p.add_argument("--local-dir", default=None, help="Use a pre-packed local OTA directory")
        p.add_argument("--sd", default=None, help="Target a mounted SD card path (e.g. G:\\) instead of USB-C DevLink")
        p.add_argument("--pid", type=lambda s: int(s, 0), default=None, help="USB PID override (default: 0x2382)")
        p.add_argument("--timeout", type=int, default=10000, help="USB timeout in ms (default: 10000)")
        p.add_argument("--http-timeout", type=int, default=30, help="HTTP timeout in seconds (default: 30)")
        p.add_argument("--only", default=None, help="Comma-separated plugin filenames to include (e.g. v_patch.s5p,flash.s5p)")
        p.add_argument("--core-only", action="store_true", help="Check/update S5_DK.BIN only")
        p.add_argument("--plugins-only", action="store_true", help="Check/update .s5p plugins only")
        p.add_argument("--enabled-only", action="store_true", help="Only sync plugins enabled in LIST.TXT")

    sp_chk = sub.add_parser("check", help="Check what Core/plugins need updating on camera")
    add_common_sync_args(sp_chk)
    sp_chk.set_defaults(func=cmd_check)

    sp_upd = sub.add_parser("update", help="Download and incrementally update changed Core/plugins")
    add_common_sync_args(sp_upd)
    sp_upd.add_argument("--dry-run", action="store_true", help="Show plan without writing anything")
    sp_upd.add_argument("--no-hot-reload", action="store_true", help="Write changed plugins to SD only (skip RAM hot-reload)")
    sp_upd.set_defaults(func=cmd_update)

    return ap


def main() -> None:
    parser = build_parser()
    args = parser.parse_args()
    args.func(args)


if __name__ == "__main__":
    main()
