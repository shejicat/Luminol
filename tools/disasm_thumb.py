#!/usr/bin/env python3
"""Disassemble a Thumb-2 VA range from the unpacked 03_program partition."""
import sys
from pathlib import Path
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB

PG = Path(r"D:\lumix\S5mod\Luminol\build\safe_updater_unpacked\03_program.bin")
BASE = 0x06280000


def main() -> int:
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    va = int(sys.argv[1], 16)
    n = int(sys.argv[2])
    data = PG.read_bytes()
    off = va - BASE
    code = data[off:off + n]
    md = Cs(CS_ARCH_ARM, CS_MODE_THUMB)
    md.detail = False
    for ins in md.disasm(code, va):
        print(f"0x{ins.address:08X}  {ins.mnemonic:<8} {ins.op_str}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
