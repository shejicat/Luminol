#!/usr/bin/env python3
"""Scan Luminol firmware partitions for container / codec tokens.

Read-only forensic helper. Reports ASCII+UTF-16 token hits with file offsets and
the corresponding virtual address using the documented load bases.
"""
import sys
from pathlib import Path

BASES = {
    "03_program.bin": 0x06280000,
    "05_postboot1.bin": 0x07000000,
    "07_postboot3.bin": 0x07600000,
}

TOKENS = [
    b"ftyp", b"moov", b"mdat", b"free", b"wide", b"stco", b"co64", b"stsz",
    b"mp4", b"MP4", b"M4V", b"isom", b"mp42", b"mp41", b"avc1", b"hvc1",
    b"hev1", b"dby1", b"moof", b"mdat", b"qt  ", b"MOV", b"mov",
    b"AVCHD", b"Mpeg4", b"PANA", b"LITE", b"Lite", b"lite",
    b"GOP", b"LongGOP", b"LongGop", b"LPCM", b"AC3", b"EAC3",
]

def scan(path: Path, base: int) -> int:
    data = path.read_bytes()
    n = len(data)
    total = 0
    for tok in TOKENS:
        hits = []
        start = 0
        while True:
            i = data.find(tok, start)
            if i < 0:
                break
            hits.append(i)
            start = i + 1
            if len(hits) >= 40:
                break
        if not hits:
            continue
        total += len(hits)
        print(f"  {tok.decode('latin1')!r:12} hits={len(hits)}")
        for off in hits[:8]:
            s = off - 16
            if s < 0:
                s = 0
            e = min(n, off + 16 + len(tok))
            ctx = data[s:e]
            asc = "".join(chr(c) if 32 <= c < 127 else "." for c in ctx)
            print(f"     off=0x{off:08X} va=0x{base + off:08X}  {asc}")
    print(f"  -> {total} token hits in {path.name}")
    return total

def main() -> int:
    root = Path(r"D:\lumix\S5mod\Luminol\build\safe_updater_unpacked")
    files = sys.argv[1:] or ["03_program.bin", "05_postboot1.bin", "07_postboot3.bin"]
    for name in files:
        p = root / name
        if not p.exists():
            print(f"!! missing {p}")
            continue
        print(f"\n=== {name} ({p.stat().st_size} B) base=0x{BASES.get(name, 0):08X} ===")
        scan(p, BASES.get(name, 0))
    return 0

if __name__ == "__main__":
    raise SystemExit(main())
