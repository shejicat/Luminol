#!/usr/bin/env python3
"""Enumerate the static 116 B (0x74 stride) RCP descriptor table used by
0x065AF25C and classify entries by resolution / bitrate."""
import struct
from pathlib import Path

PG = Path(r"D:\lumix\S5mod\Luminol\build\safe_updater_unpacked\03_program.bin")
BASE = 0x06280000
TBL = 0x06A028F8
STRIDE = 0x74
WIDTHS = {320, 352, 640, 704, 720, 848, 960, 1024, 1280, 1440, 1920, 2048,
          2880, 3328, 3504, 3840, 3872, 4096, 4992, 5184, 5376, 5888, 5952}


def rd32(va: int) -> int:
    return struct.unpack_from("<I", PG.read_bytes(), va - BASE)[0]


def main() -> int:
    data_mb = PG.stat().st_size / (1024 * 1024)
    print(f"partition={data_mb:.1f} MiB  table=0x{TBL:08X} stride=0x{STRIDE:X}")
    print(f"{'idx':>5} {'desc_va':>10} {'w6 bitrate':>12} {'w8 w':>6} {'w9 h':>6} "
          f"{'w10':>5} {'w11':>4} {'w13':>5} {'w15':>4} {'w0':>10}")
    hits = 0
    for i in range(-64, 700):
        va = TBL + i * STRIDE
        try:
            w0 = rd32(va)
            w6 = rd32(va + 0x18)
            w8 = rd32(va + 0x20)
            w9 = rd32(va + 0x24)
            w10 = rd32(va + 0x28)
            w11 = rd32(va + 0x2C)
            w13 = rd32(va + 0x34)
            w15 = rd32(va + 0x3C)
        except struct.error:
            continue
        if w8 not in WIDTHS or w9 < 176 or w9 > 4096:
            continue
        if w6 == 0 or w6 > 4_000_000_000:
            continue
        hits += 1
        print(f"{i:>5} 0x{va:08X} {w6:>12,} {w8:>6} {w9:>6} {w10:>5} {w11:>4} {w13:>5} {w15:>4} 0x{w0:08X}")
    print(f"\ntotal plausible records: {hits}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
