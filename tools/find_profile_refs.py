#!/usr/bin/env python3
"""Locate pointer tables that reference the MP4 profile-name catalog, and dump
the rec_mode table header from 03_program (Luminol forensics, read-only)."""
import struct
from pathlib import Path

UNPACKED = Path(r"D:\lumix\S5mod\Luminol\build\safe_updater_unpacked")
PB3 = UNPACKED / "07_postboot3.bin"
PB3_BASE = 0x07600000
PB3_ALIAS = 0x87600000
PG = UNPACKED / "03_program.bin"
PG_BASE = 0x06280000

# profile catalog lives at 0x07686D00..0x07687C00 (44B/entry name array)
CAT_LO, CAT_HI = 0x07686D00, 0x07687C00


def scan_pointer_tables(path: Path, bases):
    data = path.read_bytes()
    n = len(data)
    hits = {}
    for base in bases:
        lo = CAT_LO + base - PB3_BASE
        hi = CAT_HI + base - PB3_BASE
        for off in range(0, n - 4, 4):
            v = struct.unpack_from("<I", data, off)[0]
            if lo <= v < hi:
                hits.setdefault(base, []).append((off, v))
    for base, lst in hits.items():
        print(f"  domain base 0x{base:08X}: {len(lst)} candidate 4B pointers into catalog")
        for off, v in lst[:20]:
            # report the partition VA of the pointer slot itself
            va = (PG_BASE if path is PG else PB3_BASE) + off
            print(f"    slot_off=0x{off:08X} slot_va=0x{va:08X} -> 0x{v:08X} ({v - (CAT_LO + base - PB3_BASE) :+d} into catalog)")
    if not hits:
        print("  no catalog pointers found")


def dump_recmodes():
    data = PG.read_bytes()
    table_va = 0x06E3B090
    n_entries = 12
    entry = 60
    print(f"\n=== rec_mode table @ 0x{table_va:08X} ({entry} B/entry, first {n_entries}) ===")
    for i in range(n_entries):
        va = table_va + i * entry
        off = va - PG_BASE
        raw = data[off:off + entry]
        fields = struct.unpack_from("<5I", data, off)
        words = " ".join(f"{w:08X}" for w in struct.unpack_from("<15I", data, off))
        print(f"  [{i:2}] 0x{va:08X}  head={fields[0]:08X} {fields[1]:08X} {fields[2]:08X} {fields[3]:08X} {fields[4]:08X}")
        print(f"       {words}")


def main():
    print("=== catalog pointer scan: 07_postboot3 ===")
    scan_pointer_tables(PB3, [PB3_BASE, PB3_ALIAS])
    print("\n=== catalog pointer scan: 03_program ===")
    scan_pointer_tables(PG, [PB3_BASE, PB3_ALIAS])
    dump_recmodes()


if __name__ == "__main__":
    main()
