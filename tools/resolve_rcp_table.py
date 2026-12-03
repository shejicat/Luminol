#!/usr/bin/env python3
"""Resolve Thumb-2 literal-pool loads inside the RCP descriptor selector at
0x065AF25C, locate its static 116 B (0x74 stride) descriptor table, and dump it."""
import struct
from pathlib import Path

PG = Path(r"D:\lumix\S5mod\Luminol\build\safe_updater_unpacked\03_program.bin")
BASE = 0x06280000
STRIDE = 0x74


def rd32(va: int) -> int:
    return struct.unpack_from("<I", PG.read_bytes(), va - BASE)[0]


def resolve_ldr_pc(ins_va: int, imm: int, reg: str) -> int:
    """Thumb LDR (literal): literal address = ((ins_va + 4) & ~3) + imm."""
    return ((ins_va + 4) & ~0x3) + imm


def main() -> int:
    # pc-relative ldr sites observed in the 0x065AFA66 branch island of 0x065AF25C
    sites = [
        (0x065AFA6A, 0x2E0),
        (0x065AFA70, 0x2DC),
        (0x065AFA74, 0x2D8),
        (0x065AFA7A, 0x2D4),
        (0x065AFA80, 0x2D0),
        (0x065AFA84, 0x2CC),
        (0x065AFA8A, 0x2C8),
    ]
    print("=== literal pool values (candidate RCP descriptor bases) ===")
    for va, imm in sites:
        lit = resolve_ldr_pc(va, imm, "r0")
        val = rd32(lit)
        print(f"  ins 0x{va:08X} imm=0x{imm:03X} -> lit 0x{lit:08X} = 0x{val:08X}")

    base = rd32(resolve_ldr_pc(0x065AFA70, 0x2DC, "r0"))
    print(f"\n=== descriptor table dump: base 0x{base:08X}, stride 0x{STRIDE:X} ===")
    for idx in range(10):
        va = base + idx * STRIDE
        words = [rd32(va + 4 * k) for k in range(16)]
        print(f"  [{idx:2}] 0x{va:08X}  " + " ".join(f"{w:08X}" for w in words))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
