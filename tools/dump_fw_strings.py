#!/usr/bin/env python3
"""Dump printable strings from a firmware partition VA range (Luminol forensics).

Usage: dump_fw_strings.py <partition.bin> <base_hex> <start_va_hex> <end_va_hex> [minlen]
"""
import sys
from pathlib import Path

def main() -> int:
    if len(sys.argv) < 5:
        print(__doc__)
        return 2
    path = Path(sys.argv[1])
    base = int(sys.argv[2], 16)
    start = int(sys.argv[3], 16)
    end = int(sys.argv[4], 16)
    minlen = int(sys.argv[5]) if len(sys.argv) > 5 else 4
    data = path.read_bytes()
    lo = max(0, start - base)
    hi = min(len(data), end - base)
    blob = data[lo:hi]
    i = 0
    n = len(blob)
    while i < n:
        j = i
        while j < n and 32 <= blob[j] < 127:
            j += 1
        if j - i >= minlen:
            print(f"0x{base + lo + i:08X}  {blob[i:j].decode('ascii')}")
        i = max(j + 1, i + 1)
    return 0

if __name__ == "__main__":
    raise SystemExit(main())
