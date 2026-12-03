#!/usr/bin/env python3
"""Build exactly ONE plugin through build_devkit's official Gate-3 path.

Why this exists: `build_devkit.py --mod-only` compiles every file in plugins/.
When a *different* plugin is mid-edit (someone else's work in progress), the whole
sweep dies on a file you do not own. This driver imports build_devkit as a module
(it is guarded by `if __name__ == "__main__"`) and calls its official
build_s5p_plugin(), so the Gate-3 audit, 8.3 naming check, 256 KiB limit,
Zero-FPU / Zero-ARM-BLX / max_stack audit are all identical to the full sweep.

Usage:
    python tools/build_one_plugin.py mp4l
    python tools/build_one_plugin.py mp4l --arm-bin D:/lumix/S5mod/toolchains/arm/bin
"""
import argparse
import sys
from pathlib import Path

DEVKIT_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(DEVKIT_ROOT / "tools"))

import build_devkit as bd  # noqa: E402

# This machine keeps the verified toolchain outside the repo; prefer it when present.
_LOCAL_ARM_BIN = Path(r"D:\lumix\S5mod\toolchains\arm\bin")


def _default_arm_bin() -> Path | None:
    return _LOCAL_ARM_BIN if (_LOCAL_ARM_BIN / "arm-none-eabi-gcc.exe").is_file() else bd.DEFAULT_ARM_BIN


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("stem", help="plugin stem, e.g. mp4l (source: plugins/<stem>.c)")
    ap.add_argument("--arm-bin", type=Path, default=_default_arm_bin())
    args = ap.parse_args()

    src = DEVKIT_ROOT / "plugins" / f"{args.stem}.c"
    if not src.is_file():
        print(f"[FAIL] missing source: {src}")
        return 2

    ld = DEVKIT_ROOT / "sdk" / "include" / "generated" / "s5_plugin.ld"
    res = bd.build_s5p_plugin(
        args.arm_bin,
        src,
        ld,
        DEVKIT_ROOT / "build",
        DEVKIT_ROOT / "out" / "mods",
    )
    for k, v in res.items():
        print(f"  {k:18} {v}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
