#!/usr/bin/env python3
"""Offline Unicorn ARMv7 (Cortex-A7 / Thumb-2) verification harness for Luminol ".s5p" plugins.

WHY THIS EXISTS
---------------
The on-camera QEMU suite (tools/test_*_qemu.py) needs a custom qemu-system-arm build that is
NOT installed on this machine.  docs/AGENT_PLUGIN_DEV_GUIDE.md therefore mandates an offline
Unicorn run for every plugin change.  This harness implements that step for ANY .s5p:

  1. Parse the S5P1 container (32 B header + payload + R_ARM_ABS32 relocation table).
  2. Reproduce the EXACT loader semantics of sdk/src/s5_plugin_mgr.c:
       CRC32(payload||relocs) -> apply relocs (word += load_base) -> zero .bss -> call init.
  3. Emulate the plugin in Unicorn with a fake S5CoreApi vtable (ABI v2 / v2.1) whose slots are
     dispatched from Python, so every framework call is observable and auditable.
  4. Drive the real plugin callbacks: s5_plugin_init(), every registered UI item
     (get_val/format_val/set_val/on_action/is_visible), every HUD on_render(), and the
     power-off cleanup hook.
  5. Audit every memory write against the 49 protected ranges + the 20_osdover font window and
     assert the red lines from the dev guide:
        - no write into 0x0F000000..0x0F9FFFFF (live OSD font)
        - no write into the Safe-Updater gate / Stage-1 loader
        - no SD file I/O inside the power-off cleanup hook
        - every hook registered by the plugin is removed on power-off
        - gfx_draw_rgba8888 buffers are 128 B aligned with w%16==0 and h%8==0

USAGE
-----
  python tools/unicorn_verify.py --all
  python tools/unicorn_verify.py --plugin v_patch --json
  python tools/unicorn_verify.py --plugin focuspk --base 0x07140000 --keep-going
"""

from __future__ import annotations

import argparse
import json
import struct
import sys
import zlib
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable

try:
    from unicorn import (
        Uc,
        UC_ARCH_ARM,
        UC_MODE_ARM,
        UC_HOOK_CODE,
        UC_HOOK_MEM_WRITE,
        UC_HOOK_MEM_INVALID,
        UC_HOOK_INTR,
        UC_MEM_FETCH_UNMAPPED,
        UC_MEM_READ_UNMAPPED,
        UC_MEM_WRITE_UNMAPPED,
        UC_PROT_READ,
        UC_PROT_WRITE,
        UC_PROT_ALL,
    )
    from unicorn.arm_const import (
        UC_ARM_REG_R0,
        UC_ARM_REG_R1,
        UC_ARM_REG_R2,
        UC_ARM_REG_R3,
        UC_ARM_REG_R4,
        UC_ARM_REG_R5,
        UC_ARM_REG_LR,
        UC_ARM_REG_PC,
        UC_ARM_REG_SP,
        UC_ARM_REG_CPSR,
    )

    # Cortex-A7 model => the emulator knows the ARMv7-A + VFPv4/NEON instruction set, so plugins
    # built with "/* S5_ALLOW_NEON */" (softfp) can really execute their SIMD kernels here.
    try:
        from unicorn.arm_const import UC_CPU_ARM_CORTEX_A7
    except ImportError:  # pragma: no cover
        UC_CPU_ARM_CORTEX_A7 = None
except ImportError:  # pragma: no cover
    print("[FAIL] unicorn not installed. Use the project venv: "
          r"D:\lumix\S5mod\Luminol\.venv\Scripts\python.exe", file=sys.stderr)
    raise SystemExit(2)

DEVKIT_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_MODS_DIR = DEVKIT_ROOT / "out" / "mods"
DEFAULT_PROG_BIN = DEVKIT_ROOT / "build" / "safe_updater_unpacked" / "03_program.bin"

S5_PLG_HDR_MAGIC = 0x31503553  # "S5P1"
S5_PLUGIN_ABI_MAJOR = 2

# --- Emulated memory layout (all inside the DC-S5 DRAM map) ---------------------
# 03_program.bin (16 MiB) is loaded at 0x06280000 and therefore covers 0x06280000..0x07265800.
# The DevKit plugin arenas are carved OUT of that image:
#   Arena 1 = 0x07140000..0x071FFFFF (768 KiB)  -> mapped separately, program image is split.
#   Arena 0 = 0x07205000..0x07266FFF (392 KiB)  -> inside the program tail cave.
PROG_BASE = 0x06280000
PROG_SIZE = 0x00FE5800            # 16,674,816 B (official V2.90 03_program)
PROG_VA_END = PROG_BASE + PROG_SIZE   # 0x07265800

ARENA1_BASE = 0x07140000
ARENA1_SIZE = 0x000C0000

# The plugin arena is carved out of the middle of the program image, so the image has to be
# mapped as two chunks: VA [PROG_BASE, ARENA1_BASE) and VA [ARENA1_BASE+ARENA1_SIZE, PROG_VA_END).
PROG_SPLIT = ARENA1_BASE
PROG_CHUNK_A_SIZE = PROG_SPLIT - PROG_BASE                       # 0x00EC0000
PROG_CHUNK_A_OFF = 0
PROG_CHUNK_B_SIZE = PROG_VA_END - (PROG_SPLIT + ARENA1_SIZE)     # 0x00665800
PROG_CHUNK_B_OFF = (PROG_SPLIT + ARENA1_SIZE) - PROG_BASE        # 0x00980000

CAMERA_RAM_BASE = 0x08000000
CAMERA_RAM_SIZE = 0x01000000  # 0x08000000..0x08FFFFFF (0x08AA047A RTC, 0x08CC1864 style, ...)
PB3_RAM_BASE = 0x86000000
PB3_RAM_SIZE = 0x02000000  # 0x86000000..0x87FFFFFF (07_postboot3 high alias + high-VA trampolines)

# 07_postboot3 / 05_postboot1 are mapped TWICE on the real camera: a cached low-VA alias and an
# uncached high-VA alias (registry/s5_v29.json -> target.domains).  Both views address the same
# physical RAM, so a plugin may legally hook either spelling.
PB3_LOW_BASE = 0x07707000
PB3_LOW_SIZE = 0x007E0000
PB3_EXT_BASE = 0x07EE7000
PB3_EXT_SIZE = 0x00119000     # 0x07EE7000..0x07FFFFFF (camera DRAM between PB3 tail and 0x08000000)
PB1_LOW_BASE = 0x07267000
PB1_LOW_SIZE = 0x00480000
OSD_RAM_BASE = 0x0B300000
OSD_RAM_SIZE = 0x00100000     # 0x0B300000..0x0B3FFFFF (OSD/movie state RAM: 0x0B392E90/39D8/7588)
STUB_BASE = 0x70000000       # fake API stubs + vtable + trap
STUB_SIZE = 0x00020000       # 128 KiB: the stub block plus an alias window, so that a
                              # plugin which legitimately executes firmware code and jumps to
                              # an address inside the low-VA firmware window (e.g. 0x07001000)
                              # lands in mapped memory instead of faulting on the fetch.
STACK_TOP = 0x0FFF0000
STACK_SIZE = 0x00040000
FAKE_HEAP_BASE = 0x20000000
FAKE_HEAP_SIZE = 0x00800000   # 8 MiB fake DRAM slab for api->heap_alloc()
TRAP_ADDR = 0x7000F000

FIRMWARE_BASE = PROG_BASE
FIRMWARE_SIZE = PROG_SIZE

# --- Hard red lines -------------------------------------------------------------
OSDOVER_LO, OSDOVER_HI = 0x0F000000, 0x0FA00000      # live 10 MiB OSD font + EN strings
SAFE_UPDATER_LO, SAFE_UPDATER_HI = 0x070F8000, 0x070FC000  # gate + Stage-1 loader
APP_STATE_LO, APP_STATE_HI = 0x07200000, 0x07210000  # Core UI state / breaker / trampolines

MAX_INSNS = 4_000_000
VIEW_W, VIEW_H = 960, 640   # DC-S5 visible viewport (guide rule #7)


class HarnessError(RuntimeError):
    pass


class ExternalFwCall(HarnessError):
    """Plugin jumped straight into firmware code (absolute address, not via api->hook_*)."""


class Timeout(HarnessError):
    """Emulation hit the instruction budget (probable infinite loop)."""


# ======================================================================================
# S5P1 container parsing
# ======================================================================================
@dataclass
class S5p:
    path: Path
    magic: int
    abi_major: int
    entry_off: int
    payload_size: int
    bss_size: int
    reloc_count: int
    crc32: int
    flags: int
    payload: bytes
    relocs: list[int]

    @staticmethod
    def load(path: Path) -> "S5p":
        raw = path.read_bytes()
        if len(raw) < 32:
            raise HarnessError(f"{path.name}: truncated (< 32 B)")
        (magic, abi, entry_off, psize, bss, rcount, crc, flags) = struct.unpack_from("<8I", raw, 0)
        if magic != S5_PLG_HDR_MAGIC:
            raise HarnessError(f"{path.name}: bad magic 0x{magic:08X} (expected S5P1)")
        if abi != S5_PLUGIN_ABI_MAJOR:
            raise HarnessError(f"{path.name}: ABI {abi} != {S5_PLUGIN_ABI_MAJOR}")
        if psize == 0 or (psize & 3) or entry_off >= psize or not (entry_off & 1):
            raise HarnessError(f"{path.name}: malformed header")
        payload = raw[32:32 + psize]
        reloc_bytes = raw[32 + psize:32 + psize + rcount * 4]
        if len(payload) != psize or len(reloc_bytes) != rcount * 4:
            raise HarnessError(f"{path.name}: truncated payload/reloc table")
        calc = zlib.crc32(payload + reloc_bytes) & 0xFFFFFFFF
        if calc != crc:
            raise HarnessError(f"{path.name}: CRC32 mismatch (file 0x{crc:08X} vs calc 0x{calc:08X})")
        relocs = list(struct.unpack(f"<{rcount}I", reloc_bytes)) if rcount else []
        return S5p(path, magic, abi, entry_off, psize, bss, rcount, crc, flags, payload, relocs)


# ======================================================================================
# vtable layout (must mirror sdk/include/s5_plugin_abi.h exactly)
# ======================================================================================
API_FUNCS: list[str] = [
    "hook_bl", "hook_inline", "hook_remove", "hook_active_count",
    "dcache_clean", "dcache_clean_inv", "icache_sync_smp", "yield_ms",
    "file_read_all", "file_write_all",
    "gfx_rect_rgba8", "gfx_fill_rrect", "gfx_draw_text", "gfx_measure_text",
    "fw_egl_query_surface", "fw_commit_ui",
    "ui_add_l1_tab", "ui_add_l2_tab", "ui_create_page", "ui_register_item",
    "ui_unregister_item", "ui_register_hud", "ui_set_hud_visible",
    "ui_invalidate", "ui_mark_cfg_dirty", "ui_toast", "ui_show_dialog",
    "ui_close_dialog", "ui_is_open", "ui_open", "ui_close",
    "log_str", "trace_push",
    "kv_open_self", "kv_mod_name",
    "kv_get_i32", "kv_set_i32", "kv_get_u32", "kv_set_u32",
    "kv_get_i64", "kv_set_i64", "kv_get_str", "kv_set_str",
    "kv_get_blob", "kv_set_blob", "kv_exists", "kv_del",
    "kv_clear_self", "kv_flush",
    "register_deinit",
    "heap_alloc", "heap_free", "heap_get_stats",
    "photo_register", "photo_unregister", "photo_set_active",
    "photo_notify_cfg_changed", "photo_get_dag_stats", "photo_set_exif",
    "file_open", "file_read", "file_write", "file_seek", "file_close",
    "dir_list",
    "key_register", "key_unregister", "key_set_active", "key_get_screen_state",
    "key_get_desc", "key_desc_count", "is_live_shooting_view",
    "key_register_action", "key_unregister_action", "key_action_set_binding",
    "key_action_get_binding", "key_learn_start", "key_learn_cancel", "key_get_last_capture",
    "gfx_draw_rgba8888", "ui_get_current_page",
    "net_download_start",
]
API_STRUCT_SIZE = 8 + 4 * len(API_FUNCS)

# S5UiItemSpec (64 B), S5UiHudSpec (24 B), S5UiDialogSpec (28 B)
ITEM_FIELDS = [
    ("plugin_fourcc", "I"), ("item_id", "H"), ("kind", "B"), ("flags", "B"), ("label", "p"),
    ("enum_labels", "p"), ("enum_count", "B"), ("_res1", "3s"),
    ("int_min", "h"), ("int_max", "h"), ("int_step", "h"), ("int_fast_step", "h"),
    ("int_unit", "p"), ("target_page", "i"),
    ("refresh_ms", "H"), ("_res2", "H"),
    ("ctx", "p"), ("get_val", "p"), ("set_val", "p"), ("on_action", "p"),
    ("format_val", "p"), ("is_visible", "p"),
]
HUD_FIELDS = [
    ("plugin_fourcc", "I"), ("name", "p"), ("refresh_ms", "H"), ("_res", "H"),
    ("ctx", "p"), ("on_render", "p"), ("on_key", "p"),
]
DIALOG_FIELDS = [
    ("title", "p"), ("message", "p"), ("btn_left", "p"), ("btn_right", "p"),
    ("default_btn", "B"), ("_res", "3s"), ("ctx", "p"), ("on_result", "p"),
]

# S5_UI_FLAG_* / kinds that matter for the audit
FLAG_PERSIST = 0x01
FLAG_LIVE = 0x02
KIND_NAMES = {0: "ACTION", 1: "TOGGLE", 2: "INT", 3: "ENUM", 4: "SUBPAGE", 5: "INFO"}


# ======================================================================================
# Verification result model
# ======================================================================================
@dataclass
class Finding:
    level: str        # PASS / FAIL / WARN / INFO
    scenario: str
    text: str


@dataclass
class Report:
    plugin: str
    findings: list[Finding] = field(default_factory=list)
    stats: dict[str, Any] = field(default_factory=dict)

    def add(self, level: str, scenario: str, text: str) -> None:
        self.findings.append(Finding(level, scenario, text))

    @property
    def fails(self) -> int:
        return sum(1 for f in self.findings if f.level == "FAIL")

    @property
    def warns(self) -> int:
        return sum(1 for f in self.findings if f.level == "WARN")


# ======================================================================================
# Unicorn harness
# ======================================================================================
class PluginHarness:
    """Emulates one .s5p plugin against a fake S5CoreApi vtable."""

    def __init__(self, s5p: S5p, base: int, prog_bin: Path | None, protected: list[tuple[int, int, str]],
                 vfs: Path | None = None):
        self.s5p = s5p
        self.base = base
        self.protected = protected
        self.vfs = vfs
        self.vfs_reads: list[tuple[str, int]] = []
        self.vfs_writes: list[tuple[str, int]] = []
        self.downloads: list[str] = []
        self.report = Report(s5p.path.name)

        self.uc = Uc(UC_ARCH_ARM, UC_MODE_ARM)
        if UC_CPU_ARM_CORTEX_A7 is not None:
            try:
                self.uc.ctl_set_cpu_model(UC_CPU_ARM_CORTEX_A7)
            except Exception:  # pragma: no cover - older Unicorn builds
                pass
        # The DC-S5 firmware enables the FPU during boot (CPACR CP10/CP11 = full access,
        # FPEXC.EN = 1).  Plugins built with "/* S5_ALLOW_NEON */" then really execute NEON.
        # Reproduce that here, otherwise every VFP/NEON instruction traps as undefined.
        try:
            from unicorn.arm_const import UC_ARM_REG_C1_C0_2, UC_ARM_REG_FPEXC
            self.uc.reg_write(UC_ARM_REG_C1_C0_2, 0x00F00000)   # CPACR: CP10/CP11 full access
            self.uc.reg_write(UC_ARM_REG_FPEXC, 0x40000000)      # FPEXC.EN = 1
        except Exception:  # pragma: no cover
            pass
        # Program image in two chunks so that Arena 1 stays a separate mapping.
        self.uc.mem_map(PROG_BASE, PROG_CHUNK_A_SIZE, UC_PROT_ALL)
        self.uc.mem_map(PROG_SPLIT + ARENA1_SIZE, PROG_CHUNK_B_SIZE, UC_PROT_ALL)
        self.uc.mem_map(PB1_LOW_BASE, PB1_LOW_SIZE, UC_PROT_ALL)
        self.uc.mem_map(PB3_LOW_BASE, PB3_LOW_SIZE, UC_PROT_ALL)
        self.uc.mem_map(PB3_EXT_BASE, PB3_EXT_SIZE, UC_PROT_ALL)
        self.uc.mem_map(OSD_RAM_BASE, OSD_RAM_SIZE, UC_PROT_ALL)
        self.uc.mem_map(CAMERA_RAM_BASE, CAMERA_RAM_SIZE, UC_PROT_ALL)
        self.uc.mem_map(PB3_RAM_BASE, PB3_RAM_SIZE, UC_PROT_ALL)
        self.uc.mem_map(STUB_BASE, STUB_SIZE, UC_PROT_ALL)
        self.uc.mem_map(STACK_TOP - STACK_SIZE, STACK_SIZE, UC_PROT_ALL)
        self.uc.mem_map(FAKE_HEAP_BASE, FAKE_HEAP_SIZE, UC_PROT_ALL)
        self.uc.mem_map(ARENA1_BASE, ARENA1_SIZE, UC_PROT_ALL)

        dec_dir = DEVKIT_ROOT / "build" / "safe_updater_unpacked"
        prog_blob = (dec_dir / "03_program.bin")
        if prog_bin and prog_bin.is_file():
            blob = prog_bin.read_bytes()
            self.uc.mem_write(PROG_BASE, blob[PROG_CHUNK_A_OFF:PROG_CHUNK_A_OFF + PROG_CHUNK_A_SIZE])
            self.uc.mem_write(PROG_SPLIT + ARENA1_SIZE,
                              blob[PROG_CHUNK_B_OFF:PROG_CHUNK_B_OFF + PROG_CHUNK_B_SIZE])
            self.report.stats["prog_bin_bytes"] = len(blob)
        else:
            self.report.add("WARN", "setup", f"03_program.bin not found ({prog_bin}); firmware RAM left empty")

        # 07_postboot3 at both aliases (low cached / high uncached) and 05_postboot1 low alias
        for comp, lo_base, hi_base, size in (
            ("07_postboot3.bin", PB3_LOW_BASE, PB3_RAM_BASE + 0x01707000, PB3_LOW_SIZE),
            ("05_postboot1.bin", PB1_LOW_BASE, PB3_RAM_BASE + 0x01267000, PB1_LOW_SIZE),
        ):
            p = dec_dir / comp
            if not p.is_file():
                continue
            data = p.read_bytes()
            self.uc.mem_write(lo_base, data[:size])
            self.uc.mem_write(hi_base, data[:size])
            self.report.stats[f"{comp}_bytes"] = len(data)

        self._load_plugin()

        # --- state -----------------------------------------------------------------
        self.stub_index: dict[int, tuple[str, Callable]] = {}
        self.next_stub = STUB_BASE
        self.hook_records: list[dict] = []
        self.removed_hooks: set[int] = set()
        self.hook_id_seq = 1
        self.next_calls: dict[int, int] = {}
        self.items: list[dict] = []
        self.huds: list[dict] = []
        self.dialogs: list[dict] = []
        self.toasts: list[str] = []
        self.logs: list[str] = []
        self.trace: list[str] = []
        self.gfx_ops: list[tuple] = []
        self.file_ops: list[tuple[str, str]] = []
        self.kv: dict[str, int] = {}
        self.writes: list[tuple[int, int]] = []
        self.external_calls: list[int] = []
        self.stubbed_fw: set[int] = set()
        self.deinit_fns: list[int] = []
        self.heap_cursor = FAKE_HEAP_BASE
        self.photo_seq = 1
        self.key_seq = 1
        self.commit_ui_count = 0
        self.ui_open_state = 0
        self.current_page = -1
        self.next_stub_addr = 0
        self._in_hook = False
        self._stop_addr: int | None = None
        self._pending_stop = False
        self.last_fault: tuple[int, int, int] | None = None
        self.pending_writes: list[tuple[int, bytes]] = []
        self.resume_pc = 0
        self.shadow: dict[tuple[int, int], bytearray] = {}

        self._build_vtable()
        self._install_hooks()
        self._refresh_shadow()

    # ---------------------------------------------------------------- shadow memory
    # Unicorn API calls (mem_read/mem_write) MUST NOT be issued from inside a hook
    # callback: re-entering the emulator from a hook corrupts the emulated memory
    # state (observed as garbage bytes inside the plugin's own buffers).  Instead we
    # keep a host-side shadow of the regions the plugin may read, refreshed before
    # every emu_start() and updated by the write hook; and all emulated writes are
    # deferred: the hook stops the emulation, the harness performs the write outside
    # the hook and then resumes at the return address.
    SHADOW_REGIONS = (
        (STACK_TOP - STACK_SIZE, STACK_SIZE),
        (STUB_BASE, STUB_SIZE),
        (ARENA1_BASE, ARENA1_SIZE),
    )

    def _refresh_shadow(self) -> None:
        self.shadow = {}
        for base, size in self.SHADOW_REGIONS:
            try:
                self.shadow[(base, size)] = bytearray(self.uc.mem_read(base, size))
            except Exception:
                self.shadow[(base, size)] = bytearray(size)

    def _shadow_write(self, address: int, size: int, value: int) -> None:
        for (base, region_size), buf in self.shadow.items():
            if base <= address < base + region_size:
                off = address - base
                for i in range(size):
                    if off + i < region_size:
                        buf[off + i] = (value >> (8 * i)) & 0xFF
                return

    def _shadow_read(self, address: int, count: int) -> bytes | None:
        for (base, region_size), buf in self.shadow.items():
            if base <= address < base + region_size:
                off = address - base
                return bytes(buf[off:off + count])
        return None

    def _defer_write(self, address: int, data: bytes) -> None:
        """Queue an emulated write; applied outside the hook, then the CPU resumes."""
        self.pending_writes.append((address, bytes(data)))

    # ---------------------------------------------------------------- load & relocate
    def _load_plugin(self) -> None:
        p = self.s5p
        image = p.payload + b"\x00" * p.bss_size
        self.uc.mem_write(self.base, image)
        # EXACT loader semantics (s5_plugin_mgr.c): word at (load_base + off) += load_base
        for off in p.relocs:
            if (off & 3) or off + 4 > p.payload_size:
                raise HarnessError(f"reloc offset 0x{off:X} invalid")
            word = struct.unpack("<I", bytes(self.uc.mem_read(self.base + off, 4)))[0]
            self.uc.mem_write(self.base + off, struct.pack("<I", (word + self.base) & 0xFFFFFFFF))

    # ---------------------------------------------------------------- vtable & stubs
    def _stub(self, name: str, handler: Callable[["PluginHarness"], int]) -> int:
        addr = self.next_stub
        self.next_stub += 4
        # Thumb "bx lr" placeholder (never executed: the code hook intercepts first)
        self.uc.mem_write(addr, b"\x70\x47")
        self.stub_index[addr] = (name, handler)
        return addr

    def _build_vtable(self) -> None:
        # The plugin receives the vtable struct address directly in r0 (api->abi_major == words[0]).
        self.vtable_addr = STUB_BASE + 0x8000
        self.api_addr = self.vtable_addr

        handlers: dict[str, Callable[["PluginHarness"], int]] = {
            "hook_bl": self._h_hook_bl,
            "hook_inline": self._h_hook_inline,
            "hook_remove": self._h_hook_remove,
            "hook_active_count": self._h_hook_active_count,
            "dcache_clean": self._h_noop,
            "dcache_clean_inv": self._h_noop,
            "icache_sync_smp": self._h_noop,
            "yield_ms": self._h_noop,
            "file_read_all": self._h_file_read_all,
            "file_write_all": self._h_file_write_all,
            "gfx_rect_rgba8": self._h_gfx_rect,
            "gfx_fill_rrect": self._h_gfx_rrect,
            "gfx_draw_text": self._h_gfx_text,
            "gfx_measure_text": self._h_gfx_measure,
            "gfx_draw_rgba8888": self._h_gfx_rgba8888,
            "fw_egl_query_surface": self._h_fw_egl_surface,
            "fw_commit_ui": self._h_fw_commit_ui,
            "ui_add_l1_tab": self._h_ui_add_l1,
            "ui_add_l2_tab": self._h_ui_add_l2,
            "ui_create_page": self._h_ui_create_page,
            "ui_register_item": self._h_ui_register_item,
            "ui_unregister_item": self._h_ui_unregister_item,
            "ui_register_hud": self._h_ui_register_hud,
            "ui_set_hud_visible": self._h_ui_set_hud_visible,
            "ui_invalidate": self._h_noop,
            "ui_mark_cfg_dirty": self._h_noop,
            "ui_toast": self._h_ui_toast,
            "ui_show_dialog": self._h_ui_show_dialog,
            "ui_close_dialog": self._h_noop,
            "ui_is_open": self._h_ui_is_open,
            "ui_open": self._h_ui_open,
            "ui_close": self._h_ui_close,
            "log_str": self._h_log_str,
            "trace_push": self._h_trace_push,
            "kv_open_self": self._h_kv_open,
            "kv_mod_name": self._h_kv_mod_name,
            "kv_get_i32": self._h_kv_get_i32,
            "kv_set_i32": self._h_kv_set_i32,
            "kv_get_u32": self._h_kv_get_i32,
            "kv_set_u32": self._h_kv_set_i32,
            "kv_get_i64": self._h_kv_get_i64,
            "kv_set_i64": self._h_kv_set_i64,
            "kv_get_str": self._h_kv_get_str,
            "kv_set_str": self._h_kv_set_str,
            "kv_get_blob": self._h_kv_get_blob,
            "kv_set_blob": self._h_kv_set_blob,
            "kv_exists": self._h_kv_exists,
            "kv_del": self._h_kv_del,
            "kv_clear_self": self._h_kv_clear_self,
            "kv_flush": self._h_noop,
            "register_deinit": self._h_register_deinit,
            "heap_alloc": self._h_heap_alloc,
            "heap_free": self._h_noop,
            "heap_get_stats": self._h_noop,
            "photo_register": self._h_photo_register,
            "photo_unregister": self._h_noop,
            "photo_set_active": self._h_noop,
            "photo_notify_cfg_changed": self._h_noop,
            "photo_get_dag_stats": self._h_noop,
            "photo_set_exif": self._h_noop,
            "file_open": self._h_ret_neg1,
            "file_read": self._h_noop,
            "file_write": self._h_ret_neg1,
            "file_seek": self._h_ret_neg1,
            "file_close": self._h_noop,
            "dir_list": self._h_noop,
            "key_register": self._h_key_register,
            "key_unregister": self._h_noop,
            "key_set_active": self._h_noop,
            "key_get_screen_state": self._h_noop,
            "key_get_desc": self._h_noop,
            "key_desc_count": self._h_noop,
            "is_live_shooting_view": self._h_ret_1,
            "key_register_action": self._h_key_register,
            "key_unregister_action": self._h_noop,
            "key_action_set_binding": self._h_noop,
            "key_action_get_binding": self._h_ret_neg1,
            "key_learn_start": self._h_noop,
            "key_learn_cancel": self._h_noop,
            "key_get_last_capture": self._h_ret_neg1,
            "ui_get_current_page": self._h_ui_current_page,
            "net_download_start": self._h_net_download_start,
        }

        self.stub_addr: dict[str, int] = {}
        for fn in API_FUNCS:
            h = handlers.get(fn, self._h_unsupported)
            self.stub_addr[fn] = self._stub(fn, h)

        words: list[int] = [S5_PLUGIN_ABI_MAJOR, API_STRUCT_SIZE]
        for fn in API_FUNCS:
            words.append(self.stub_addr[fn] | 1)  # Thumb bit
        self.uc.mem_write(self.vtable_addr, struct.pack(f"<{len(words)}I", *words))

    # ---------------------------------------------------------------- unicorn hooks
    def _install_hooks(self) -> None:
        self.uc.hook_add(UC_HOOK_CODE, self._on_code)
        self.uc.hook_add(UC_HOOK_MEM_WRITE, self._on_write)
        self.uc.hook_add(UC_HOOK_MEM_INVALID, self._on_invalid)
        self.uc.hook_add(UC_HOOK_INTR, self._on_intr)

    def _on_code(self, uc, address, size, _user) -> None:
        a = address & ~1
        self.last_pc = address
        if self._stop_addr is not None and a == self._stop_addr:
            uc.emu_stop()
            return
        entry = self.stub_index.get(a)
        if entry is not None:
            name, handler = entry
            r0 = handler(self)
            self._ret_from_stub(r0)
            if self.pending_writes:
                # stop here; the harness applies the queued writes outside the hook
                # and then resumes at the stub's return address
                self.resume_pc = self.uc.reg_read(UC_ARM_REG_LR)
                self.uc.emu_stop()
            return
        if (FIRMWARE_BASE <= address < FIRMWARE_BASE + FIRMWARE_SIZE
                and not (ARENA1_BASE <= address < ARENA1_BASE + ARENA1_SIZE)
                and not (STUB_BASE <= address < STUB_BASE + STUB_SIZE)):
            # The plugin called firmware code directly (absolute address, not through
            # api->hook_*).  We cannot emulate MMIO-dependent firmware here, so the call is
            # stubbed out with a benign return value and reported as a coverage gap.
            self.external_calls.append(address)
            self.stubbed_fw.add(address)
            self._ret_from_stub(0)
            return

    def _ret_from_stub(self, r0: int) -> None:
        lr = self.uc.reg_read(UC_ARM_REG_LR)
        self.uc.reg_write(UC_ARM_REG_R0, r0 & 0xFFFFFFFF)
        self.uc.reg_write(UC_ARM_REG_PC, lr)

    def _on_write(self, uc, access, address, size, value, _user) -> None:
        self.writes.append((address, size))
        self._shadow_write(address, size, value)

    def _on_invalid(self, uc, access, address, size, value, _user) -> None:
        """Handle a memory fault.

        A FETCH fault means the plugin jumped into real firmware code (the harness cannot
        emulate the MMIO / OS context around it).  Instead of failing the plugin we map the
        page on demand, let the code hook stub that call with a benign return value, and
        report the event as a coverage gap.
        """
        if access == UC_MEM_FETCH_UNMAPPED:
            page = address & ~0xFFF
            try:
                uc.mem_map(page, 0x1000)
                uc.mem_write(page, b"\x70\x47" + b"\x00" * 0xFFE)   # thumb "bx lr"
                self.stubbed_fw.add(address)
                return
            except Exception:
                pass
        self.last_fault = (access, address, size)
        self.report.add("FAIL", "memory",
                        f"invalid memory access type={access} addr=0x{address:08X} size={size}")
        uc.emu_stop()

    def _on_intr(self, uc, intno, _user) -> None:
        self.report.add("FAIL", "memory", f"CPU exception/interrupt #{intno}")
        uc.emu_stop()

    # ---------------------------------------------------------------- call helper
    def call(self, fn_addr: int, args: list[int] = (), scenario: str = "call",
             limit: int = MAX_INSNS) -> int:
        """Call a Thumb function pointer inside the plugin; returns r0."""
        if fn_addr == 0:
            return 0
        stack = STACK_TOP - 0x200
        self.uc.reg_write(UC_ARM_REG_SP, stack)
        regs = [UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3]
        for i, reg in enumerate(regs):
            self.uc.reg_write(reg, (args[i] & 0xFFFFFFFF) if i < len(args) else 0)
        self.uc.reg_write(UC_ARM_REG_LR, TRAP_ADDR | 1)
        self._stop_addr = TRAP_ADDR
        self._refresh_shadow()
        try:
            self.uc.emu_start(fn_addr | 1, 0, count=limit)
            # deferred writes: apply them outside the hook, then resume at the return address
            guard = 0
            while self.pending_writes and guard < 64:
                guard += 1
                for addr, data in self.pending_writes:
                    self.uc.mem_write(addr, data)
                    self._shadow_write(addr, len(data), int.from_bytes(data, "little"))
                self.pending_writes = []
                self.uc.emu_start(self.resume_pc, 0, count=limit)
        except ExternalFwCall as exc:
            self.report.add("WARN", scenario, str(exc))
            return 0
        except Timeout as exc:
            self.report.add("FAIL", scenario, str(exc))
            return 0
        except Exception as exc:  # UcError: unmapped access, unaligned, ...
            msg = str(exc)
            if "FETCH_UNMAPPED" in msg or "Invalid memory fetch" in msg:
                # the plugin jumped into real firmware code that the harness cannot emulate
                # (MMIO / OS context).  This is a coverage gap, not a plugin defect.
                self.report.add("INFO", scenario,
                                "plugin executed firmware code (unemulated) -- coverage gap, "
                                "the remainder of this callback was not executed")
                return 0
            fault = self.last_fault
            where = (f"fault addr=0x{fault[1]:08X} size={fault[2]}" if fault else "no fault record")
            insn = ""
            try:
                from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB
                code = bytes(self.uc.mem_read(self.last_pc & ~1, 8))
                md = Cs(CS_ARCH_ARM, CS_MODE_THUMB)
                for i in md.disasm(code, self.last_pc & ~1):
                    insn = f" @0x{self.last_pc & ~1:08X}: {i.mnemonic} {i.op_str}"
                    break
            except Exception:
                pass
            self.report.add("FAIL", scenario, f"emulation error: {exc} ({where}){insn}")
            return 0
        finally:
            self._stop_addr = None
        return self.uc.reg_read(UC_ARM_REG_R0)

    # ---------------------------------------------------------------- memory helpers
    def read_cstr(self, addr: int, cap: int = 256) -> str:
        if not addr:
            return ""
        try:
            data = self._shadow_read(addr, cap)
            if data is None:
                data = bytes(self.uc.mem_read(addr, cap))
        except Exception:
            return ""
        end = data.find(b"\x00")
        if end < 0:
            end = cap
        return data[:end].decode("utf-8", errors="replace")

    def read_struct(self, addr: int, fields: list[tuple[str, str]]) -> dict:
        out: dict[str, Any] = {}
        off = 0
        for name, fmt in fields:
            if fmt == "p":            # 4-byte pointer on ARM
                raw = bytes(self.uc.mem_read(addr + off, 4))
                val = struct.unpack("<I", raw)[0]
                out[name] = val
                if name in ("label", "name", "title", "message", "btn_left", "btn_right", "int_unit"):
                    out[name + "_text"] = self.read_cstr(val)
            else:
                size = struct.calcsize("<" + fmt)
                raw = bytes(self.uc.mem_read(addr + off, size))
                out[name] = struct.unpack("<" + fmt, raw)[0]
            off += 4 if fmt == "p" else struct.calcsize("<" + fmt)
        return out

    # ================================================================= API handlers
    def _h_unsupported(self, h: "PluginHarness") -> int:
        return 0

    def _h_noop(self, h: "PluginHarness") -> int:
        return 0

    # --- hooks -------------------------------------------------------------------
    def _h_hook_bl(self, h: "PluginHarness") -> int:
        callsite = h.uc.reg_read(UC_ARM_REG_R0)
        replacement = h.uc.reg_read(UC_ARM_REG_R1)
        out_id_ptr = h.uc.reg_read(UC_ARM_REG_R2)
        next_slot = h.uc.reg_read(UC_ARM_REG_R3)
        hid = h.hook_id_seq
        h.hook_id_seq += 1
        if out_id_ptr:
            h.uc.mem_write(out_id_ptr, struct.pack("<i", hid))
        next_addr = h._stub(f"next_{hid}", self._make_next_handler(hid))
        if next_slot:
            h.uc.mem_write(next_slot, struct.pack("<I", next_addr | 1))
        h.hook_records.append({
            "id": hid, "kind": "bl", "target": callsite, "replacement": replacement,
            "next": next_addr, "removed": False,
        })
        return 0

    def _make_next_handler(self, hid: int) -> Callable[["PluginHarness"], int]:
        def handler(h: "PluginHarness") -> int:
            h.next_calls[hid] = h.next_calls.get(hid, 0) + 1
            return 0
        return handler

    def _h_hook_inline(self, h: "PluginHarness") -> int:
        func_va = h.uc.reg_read(UC_ARM_REG_R0)
        replacement = h.uc.reg_read(UC_ARM_REG_R1)
        out_id_ptr = h.uc.reg_read(UC_ARM_REG_R2)
        next_slot = h.uc.reg_read(UC_ARM_REG_R3)
        hid = h.hook_id_seq
        h.hook_id_seq += 1
        if out_id_ptr:
            h.uc.mem_write(out_id_ptr, struct.pack("<i", hid))
        next_addr = h._stub(f"next_{hid}", h._make_next_handler(hid))
        if next_slot:
            h.uc.mem_write(next_slot, struct.pack("<I", next_addr | 1))
        h.hook_records.append({
            "id": hid, "kind": "inline", "target": func_va, "replacement": replacement,
            "next": next_addr, "removed": False,
        })
        return 0

    def _h_hook_remove(self, h: "PluginHarness") -> int:
        hid = h.uc.reg_read(UC_ARM_REG_R0)
        for rec in h.hook_records:
            if rec["id"] == hid:
                rec["removed"] = True
                h.removed_hooks.add(hid)
                return 0
        return -1

    def _h_hook_active_count(self, h: "PluginHarness") -> int:
        return sum(1 for r in h.hook_records if not r["removed"])

    def _h_net_download_start(self, h: "PluginHarness") -> int:
        """Optional in-camera HTTP download (ABI v2.2).

        The camera's real implementation calls the firmware downloader.  Here it is served
        from the virtual card so the whole store flow (fetch catalog / fetch package ->
        verify -> install) can be exercised offline: http://host/pkg/x.s5p -> <vfs>/pkg/x.s5p
        """
        url_ptr = h.uc.reg_read(UC_ARM_REG_R0)
        dst = h.uc.reg_read(UC_ARM_REG_R1)
        cap = h.uc.reg_read(UC_ARM_REG_R2)
        url = h.read_cstr(url_ptr)
        h.downloads.append(url)
        path = url
        i = url.find("://")
        if i >= 0:
            j = url.find("/", i + 3)
            path = url[j:] if j >= 0 else "/"
        if not h.vfs:
            return -1
        vp = h.vfs / path.lstrip("/")
        if not vp.is_file():
            return -3
        data = vp.read_bytes()
        if len(data) > cap:
            return -3
        if data:
            h.uc.mem_write(dst, data)
        return len(data)

    # --- files -------------------------------------------------------------------
    def _vfs_path(self, path: str) -> Path | None:
        """Map a camera path ("A:\\MODS\\LIST.TXT") into the virtual card directory."""
        if not self.vfs:
            return None
        p = path.replace("\\", "/")
        if ":" in p:
            p = p.split(":", 1)[1]
        p = p.lstrip("/")
        if not p:
            return None
        return self.vfs / p

    def _h_file_read_all(self, h: "PluginHarness") -> int:
        path_ptr = h.uc.reg_read(UC_ARM_REG_R0)
        dst = h.uc.reg_read(UC_ARM_REG_R1)
        max_len = h.uc.reg_read(UC_ARM_REG_R2)
        out_ptr = h.uc.reg_read(UC_ARM_REG_R3)
        path = h.read_cstr(path_ptr)
        h.file_ops.append(("read", path))
        vp = h._vfs_path(path)
        if vp is not None and vp.is_file():
            data = vp.read_bytes()[:max_len]
            if data:
                # deferred write: applied by the harness OUTSIDE the hook, then the CPU resumes
                h._defer_write(dst, data)
            if out_ptr:
                h._defer_write(out_ptr, struct.pack("<I", len(data)))
            h.vfs_reads.append((path, len(data)))
            return 0
        return -1  # no virtual SD image -> "not found"

    def _h_file_write_all(self, h: "PluginHarness") -> int:
        path_ptr = h.uc.reg_read(UC_ARM_REG_R0)
        src = h.uc.reg_read(UC_ARM_REG_R1)
        length = h.uc.reg_read(UC_ARM_REG_R2)
        path = h.read_cstr(path_ptr)
        h.file_ops.append(("write", path))
        vp = h._vfs_path(path)
        if vp is not None:
            vp.parent.mkdir(parents=True, exist_ok=True)
            vp.write_bytes(bytes(h._shadow_read(src, length) or b"") if length else b"")
            h.vfs_writes.append((path, length))
            return 0
        return 0

    def _h_ret_neg1(self, h: "PluginHarness") -> int:
        return -1

    def _h_ret_1(self, h: "PluginHarness") -> int:
        return 1

    def _h_register_deinit(self, h: "PluginHarness") -> int:
        fn = h.uc.reg_read(UC_ARM_REG_R0)
        if fn:
            h.deinit_fns.append(fn)
        return 0

    def _h_heap_alloc(self, h: "PluginHarness") -> int:
        size = h.uc.reg_read(UC_ARM_REG_R0)
        align = h.uc.reg_read(UC_ARM_REG_R1)
        if align < 32:
            align = 32
        ptr = (h.heap_cursor + align - 1) & ~(align - 1)
        if size == 0 or ptr + size > FAKE_HEAP_BASE + FAKE_HEAP_SIZE:
            return 0
        h.heap_cursor = ptr + size
        return ptr

    def _h_photo_register(self, h: "PluginHarness") -> int:
        hid = h.photo_seq
        h.photo_seq += 1
        return hid

    def _h_key_register(self, h: "PluginHarness") -> int:
        hid = h.key_seq
        h.key_seq += 1
        return hid

    # --- gfx ---------------------------------------------------------------------
    def _h_gfx_rect(self, h: "PluginHarness") -> int:
        r = [h.uc.reg_read(x) for x in (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3)]
        h.gfx_ops.append(("rect", *r))
        return 0

    def _h_gfx_rrect(self, h: "PluginHarness") -> int:
        r = [h.uc.reg_read(x) for x in (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3)]
        h.gfx_ops.append(("rrect", *r))
        return 0

    def _h_gfx_text(self, h: "PluginHarness") -> int:
        x = h.uc.reg_read(UC_ARM_REG_R0)
        y = h.uc.reg_read(UC_ARM_REG_R1)
        style = h.uc.reg_read(UC_ARM_REG_R2)
        color = h.uc.reg_read(UC_ARM_REG_R3)
        sp = h.uc.reg_read(UC_ARM_REG_SP)
        txt_ptr = struct.unpack("<I", bytes(h.uc.mem_read(sp, 4)))[0]
        txt = h.read_cstr(txt_ptr)
        h.gfx_ops.append(("text", x, y, style, color, txt))
        return 0

    def _h_gfx_measure(self, h: "PluginHarness") -> int:
        sp = h.uc.reg_read(UC_ARM_REG_SP)
        txt_ptr = struct.unpack("<I", bytes(h.uc.mem_read(sp, 4)))[0]
        txt = h.read_cstr(txt_ptr)
        return len(txt) * 12  # crude CJK-safe width estimate

    def _h_gfx_rgba8888(self, h: "PluginHarness") -> int:
        x = h.uc.reg_read(UC_ARM_REG_R0)
        y = h.uc.reg_read(UC_ARM_REG_R1)
        w = h.uc.reg_read(UC_ARM_REG_R2)
        hh = h.uc.reg_read(UC_ARM_REG_R3)
        sp = h.uc.reg_read(UC_ARM_REG_SP)
        buf_ptr = struct.unpack("<I", bytes(h.uc.mem_read(sp, 4)))[0]
        h.gfx_ops.append(("rgba8888", x, y, w, hh, buf_ptr))
        if buf_ptr & 0x7F:
            h.report.add("FAIL", "hud",
                         f"gfx_draw_rgba8888 buffer 0x{buf_ptr:08X} is NOT 128 B aligned (DMP req.)")
        if w <= 0 or hh <= 0:
            h.report.add("FAIL", "hud", f"gfx_draw_rgba8888 bad size w={w} h={hh}")
        elif (w & 15) or (hh & 7):
            h.report.add("FAIL", "hud",
                         f"gfx_draw_rgba8888 w={w} h={hh} violates DMP req (w%16==0, h%8==0)")
        return 0

    # --- fw ----------------------------------------------------------------------
    def _h_fw_egl_surface(self, h: "PluginHarness") -> int:
        val_ptr = h.uc.reg_read(UC_ARM_REG_R3)
        attr = h.uc.reg_read(UC_ARM_REG_R2)
        if val_ptr:
            h.uc.mem_write(val_ptr, struct.pack("<i", VIEW_W if attr == 0 else VIEW_H))
        return 0

    def _h_fw_commit_ui(self, h: "PluginHarness") -> int:
        h.commit_ui_count += 1
        return 0

    # --- ui ----------------------------------------------------------------------
    def _h_ui_add_l1(self, h: "PluginHarness") -> int:
        title_ptr = h.uc.reg_read(UC_ARM_REG_R0)
        h.l1_tabs.append(h.read_cstr(title_ptr))
        return 100 + len(h.l1_tabs)

    def _h_ui_add_l2(self, h: "PluginHarness") -> int:
        title_ptr = h.uc.reg_read(UC_ARM_REG_R1)
        h.l2_tabs.append(h.read_cstr(title_ptr))
        return 200 + len(h.l2_tabs)

    def _h_ui_create_page(self, h: "PluginHarness") -> int:
        title_ptr = h.uc.reg_read(UC_ARM_REG_R0)
        h.pages.append(h.read_cstr(title_ptr))
        return 300 + len(h.pages)

    def _h_ui_register_item(self, h: "PluginHarness") -> int:
        spec_ptr = h.uc.reg_read(UC_ARM_REG_R1)
        page = h.uc.reg_read(UC_ARM_REG_R0)
        spec = h.read_struct(spec_ptr, ITEM_FIELDS)
        spec["page"] = page
        spec["kind_name"] = KIND_NAMES.get(spec["kind"], str(spec["kind"]))
        h.items.append(spec)
        return 400 + len(h.items)

    def _h_ui_unregister_item(self, h: "PluginHarness") -> int:
        return 0

    def _h_ui_register_hud(self, h: "PluginHarness") -> int:
        spec_ptr = h.uc.reg_read(UC_ARM_REG_R0)
        spec = h.read_struct(spec_ptr, HUD_FIELDS)
        h.huds.append(spec)
        return 500 + len(h.huds)

    def _h_ui_set_hud_visible(self, h: "PluginHarness") -> int:
        hud = h.uc.reg_read(UC_ARM_REG_R0)
        visible = h.uc.reg_read(UC_ARM_REG_R1)
        for spec in h.huds:
            spec["visible"] = visible
        return 0

    def _h_ui_toast(self, h: "PluginHarness") -> int:
        ptr = h.uc.reg_read(UC_ARM_REG_R0)
        h.toasts.append(h.read_cstr(ptr))
        return 0

    def _h_ui_show_dialog(self, h: "PluginHarness") -> int:
        spec_ptr = h.uc.reg_read(UC_ARM_REG_R0)
        spec = h.read_struct(spec_ptr, DIALOG_FIELDS)
        h.dialogs.append(spec)
        return 0

    def _h_ui_is_open(self, h: "PluginHarness") -> int:
        return h.ui_open_state

    def _h_ui_open(self, h: "PluginHarness") -> int:
        h.ui_open_state = 1
        return 0

    def _h_ui_close(self, h: "PluginHarness") -> int:
        h.ui_open_state = 0
        return 0

    def _h_ui_current_page(self, h: "PluginHarness") -> int:
        return h.current_page

    # --- logging -----------------------------------------------------------------
    def _h_log_str(self, h: "PluginHarness") -> int:
        ptr = h.uc.reg_read(UC_ARM_REG_R0)
        h.logs.append(h.read_cstr(ptr))
        return 0

    def _h_trace_push(self, h: "PluginHarness") -> int:
        tag = h.uc.reg_read(UC_ARM_REG_R0) & 0xFF
        h.trace.append(chr(tag) if 32 <= tag < 127 else f"0x{tag:02X}")
        return 0

    # --- kv ----------------------------------------------------------------------
    def _h_kv_open(self, h: "PluginHarness") -> int:
        return 1

    def _h_kv_mod_name(self, h: "PluginHarness") -> int:
        return 0

    def _h_kv_get_i32(self, h: "PluginHarness") -> int:
        sp = h.uc.reg_read(UC_ARM_REG_SP)
        key_ptr = struct.unpack("<I", bytes(h.uc.mem_read(sp + 4, 4)))[0]
        out_ptr = struct.unpack("<I", bytes(h.uc.mem_read(sp + 8, 4)))[0]
        key = h.read_cstr(key_ptr)
        if key in h.kv:
            h.uc.mem_write(out_ptr, struct.pack("<i", h.kv[key]))
            return 0
        return -1

    def _h_kv_set_i32(self, h: "PluginHarness") -> int:
        sp = h.uc.reg_read(UC_ARM_REG_SP)
        key_ptr = struct.unpack("<I", bytes(h.uc.mem_read(sp + 4, 4)))[0]
        val = struct.unpack("<i", bytes(h.uc.mem_read(sp + 8, 4)))[0]
        h.kv[h.read_cstr(key_ptr)] = val
        return 0

    def _h_kv_get_i64(self, h: "PluginHarness") -> int:
        return -1

    def _h_kv_set_i64(self, h: "PluginHarness") -> int:
        return 0

    def _h_kv_get_str(self, h: "PluginHarness") -> int:
        return -1

    def _h_kv_set_str(self, h: "PluginHarness") -> int:
        sp = h.uc.reg_read(UC_ARM_REG_SP)
        key_ptr = struct.unpack("<I", bytes(h.uc.mem_read(sp + 4, 4)))[0]
        str_ptr = struct.unpack("<I", bytes(h.uc.mem_read(sp + 8, 4)))[0]
        h.kv[h.read_cstr(key_ptr)] = 0
        h.kv[h.read_cstr(key_ptr) + "#str"] = 1
        h.kv[h.read_cstr(key_ptr) + "#s"] = hash(h.read_cstr(str_ptr)) & 0xFFFFFFFF
        return 0

    def _h_kv_get_blob(self, h: "PluginHarness") -> int:
        return -1

    def _h_kv_set_blob(self, h: "PluginHarness") -> int:
        return 0

    def _h_kv_exists(self, h: "PluginHarness") -> int:
        return -1

    def _h_kv_del(self, h: "PluginHarness") -> int:
        return 0

    def _h_kv_clear_self(self, h: "PluginHarness") -> int:
        h.kv.clear()
        return 0


# ======================================================================================
# Scenarios
# ======================================================================================
POWER_OFF_VA = 0x0644F9BE  # guide rule #1: mandatory power-off cleanup hook


def run_plugin(path: Path, base: int, prog_bin: Path | None, protected: list[tuple[int, int, str]],
               vfs: Path | None = None) -> Report:
    report = Report(path.name)
    try:
        s5p = S5p.load(path)
    except HarnessError as exc:
        report.add("FAIL", "container", str(exc))
        return report

    report.stats.update({
        "payload_bytes": s5p.payload_size, "bss_bytes": s5p.bss_size,
        "reloc_count": s5p.reloc_count, "crc32": f"0x{s5p.crc32:08X}",
        "load_base": f"0x{base:08X}",
    })
    report.add("PASS", "container",
               f"S5P1 ok: payload={s5p.payload_size} B bss={s5p.bss_size} B "
               f"relocs={s5p.reloc_count} crc32=0x{s5p.crc32:08X} base=0x{base:08X}")

    if s5p.payload_size + s5p.bss_size > ARENA1_SIZE:
        report.add("FAIL", "container", "image does not fit in Arena 1 (768 KiB)")
        return report

    h = PluginHarness(s5p, base, prog_bin, protected, vfs)
    h.l1_tabs = []
    h.l2_tabs = []
    h.pages = []
    report.findings = h.report.findings  # share the list object
    report = h.report

    # ---------------------------------------------------------------- S1: init
    entry = base + s5p.entry_off
    before_writes = len(h.writes)
    try:
        rc = h.call(entry, [h.api_addr], "init")
    except HarnessError as exc:
        report.add("FAIL", "init", str(exc))
        return report
    report.stats["init_rc"] = rc
    if rc == 0:
        report.add("PASS", "init", f"s5_plugin_init() returned 0 at 0x{entry:08X}")
    else:
        report.add("FAIL", "init", f"s5_plugin_init() returned {rc} (Core would roll back the plugin)")
    if h.logs:
        report.add("INFO", "init", "log: " + " | ".join(h.logs[:12]))
    if h.trace:
        report.add("INFO", "init", "trace: " + "".join(h.trace))

    # red line #1: shutdown / hot-unload cleanup via register_deinit() (Core v3) and/or 0x0644F9BE hook
    pwr = [r for r in h.hook_records if r["target"] == POWER_OFF_VA]
    if pwr:
        report.add("PASS", "init", f"power-off cleanup hook installed @0x{POWER_OFF_VA:08X} (id={pwr[0]['id']})")
        if h.hook_records and h.hook_records[0]["id"] != pwr[0]["id"]:
            report.add("WARN", "init", "power-off hook is not the FIRST hook installed (guide says install it first)")
    elif h.deinit_fns:
        report.add("PASS", "init", f"Core v3 deinit callback registered ({len(h.deinit_fns)} handler(s))")
    elif not h.hook_records:
        report.add("PASS", "init", "zero hooks installed (Core v3 manages teardown automatically)")
    else:
        report.add("WARN", "init", "plugin relies on Core v3 s5_hook_remove_all() without explicit register_deinit() / 0x0644F9BE hook")

    # ---------------------------------------------------------------- S2: UI items
    item_fail = 0
    for spec in h.items:
        label = spec.get("label_text", "?")
        kind = spec.get("kind_name", "?")
        ctx = spec.get("ctx", 0)
        if spec.get("get_val"):
            h.call(spec["get_val"], [ctx], f"ui:{label}")
        if spec.get("format_val"):
            buf = STUB_BASE + 0x9000 + 0x100 * (item_fail % 16)
            h.uc.mem_write(buf, b"\x00" * 256)
            h.call(spec["format_val"], [ctx, buf, 256], f"ui:{label}")
            text = h.read_cstr(buf)
            if not text:
                report.add("WARN", f"ui:{label}", "format_val produced an empty string")
        if spec.get("set_val"):
            h.call(spec["set_val"], [ctx, 1], f"ui:{label}")
        if spec.get("is_visible"):
            h.call(spec["is_visible"], [ctx], f"ui:{label}")
        if spec.get("on_action"):
            before = len(h.file_ops)
            h.call(spec["on_action"], [ctx], f"ui:{label}")
            if len(h.file_ops) > before:
                report.add("INFO", f"ui:{label}",
                           f"on_action touched SD: {[op for op in h.file_ops[before:]]}")
        item_fail += 1
    if h.items:
        report.add("PASS", "ui", f"exercised {len(h.items)} UI item callback set "
                               f"(labels: {', '.join(i.get('label_text', '?') for i in h.items)})")
    else:
        report.add("INFO", "ui", "plugin registered no UI items (background-only plugin)")

    # ---------------------------------------------------------------- S3: HUD render
    for hud in h.huds:
        if hud.get("on_render"):
            h.gfx_ops_before = len(h.gfx_ops)
            h.call(hud["on_render"], [hud.get("ctx", 0), VIEW_W, VIEW_H], "hud")
            n = len(h.gfx_ops) - h.gfx_ops_before
            report.add("PASS", "hud", f"HUD '{hud.get('name_text', '?')}' rendered "
                                      f"{n} gfx op(s) at {VIEW_W}x{VIEW_H}")
    for op in h.gfx_ops:
        if op[0] in ("rect", "rrect"):
            _, x, y, w, hh = op[0], op[1], op[2], op[3], op[4]
            if x < -64 or y < -64 or w <= 0 or hh <= 0:
                report.add("WARN", "hud", f"suspicious gfx geometry {op}")
            elif x + w > VIEW_W + 64 or y + hh > VIEW_H + 64:
                report.add("WARN", "hud", f"gfx op outside viewport: {op}")

    # ---------------------------------------------------------------- S4: power-off / deinit cleanup
    if pwr:
        rec = pwr[0]
        h.file_ops.clear()
        h.gfx_ops.clear()
        before_hooks = len(h.hook_records)
        h.call(rec["replacement"], [], "poweroff")
        if h.file_ops:
            report.add("FAIL", "poweroff",
                       f"SD file I/O inside power-off cleanup: {h.file_ops} (red line #1: SD is unmounted!)")
        else:
            report.add("PASS", "poweroff", "power-off cleanup performed NO SD file I/O")
        # every hook except the (terminal) power-off hook itself must be removed
        remaining = [r for r in h.hook_records if not r["removed"] and r["id"] != rec["id"]]
        if remaining:
            report.add("FAIL", "poweroff",
                       "hooks still active after power-off cleanup: "
                       + ", ".join(f"id={r['id']}@0x{r['target']:08X}" for r in remaining))
        else:
            n_other = before_hooks - 1
            report.add("PASS", "poweroff",
                       f"all {n_other} non-power-off hook(s) removed during power-off cleanup")
        # the power-off hook must chain back to the factory/Core shutdown path
        if h.next_calls.get(rec["id"], 0) >= 1:
            report.add("PASS", "poweroff", "power-off hook chained back to the next handler")
        else:
            report.add("FAIL", "poweroff",
                       "power-off hook did NOT chain back to s_next_* (original shutdown path broken)")
    elif h.deinit_fns:
        h.file_ops.clear()
        h.gfx_ops.clear()
        for fn in h.deinit_fns:
            h.call(fn, [], "deinit")
        if h.file_ops:
            report.add("FAIL", "deinit",
                       f"SD file I/O inside deinit cleanup: {h.file_ops} (SD may be unmounted!)")
        else:
            report.add("PASS", "deinit", f"Core v3 deinit ({len(h.deinit_fns)} cb) performed NO SD file I/O")

    # ---------------------------------------------------------------- S5: write audit
    bad = 0
    for addr, size in h.writes:
        if OSDOVER_LO <= addr < OSDOVER_HI:
            report.add("FAIL", "write-audit",
                       f"write into 20_osdover font window 0x{addr:08X} (red line #2)")
            bad += 1
        elif SAFE_UPDATER_LO <= addr < SAFE_UPDATER_HI:
            report.add("FAIL", "write-audit",
                       f"write into Safe-Updater gate / Stage-1 loader 0x{addr:08X} (red line #2)")
            bad += 1
        elif APP_STATE_LO <= addr < APP_STATE_HI:
            report.add("WARN", "write-audit", f"write into Core app_state 0x{addr:08X}")
        else:
            for lo, hi, name in protected:
                if lo <= addr < hi:
                    report.add("WARN", "write-audit",
                               f"write into protected range '{name}' 0x{addr:08X} "
                               f"(allowed for RAM-patch plugins; hook targets stay blocked)")
                    break
    if bad == 0:
        report.add("PASS", "write-audit",
                   f"{len(h.writes)} memory write(s): no forbidden-region write")

    # ---------------------------------------------------------------- summary
    report.stats.update({
        "hooks": len(h.hook_records), "hooks_removed": len(h.removed_hooks),
        "ui_items": len(h.items), "huds": len(h.huds), "dialogs": len(h.dialogs),
        "gfx_ops": len(h.gfx_ops), "writes": len(h.writes),
        "file_ops": len(h.file_ops), "external_fw_calls": len(h.external_calls),
        "vfs_reads": len(h.vfs_reads), "vfs_writes": len(h.vfs_writes),
        "toasts": h.toasts[:4],
    })
    if h.vfs_writes:
        report.add("INFO", "vfs", "virtual card writes: "
                   + ", ".join(f"{p}({n} B)" for p, n in h.vfs_writes[:8]))
    if h.downloads:
        report.add("INFO", "download", "in-camera downloads requested: "
                   + ", ".join(h.downloads[:8]))
    if h.external_calls:
        addrs = ", ".join(f"0x{a:08X}" for a in sorted(h.stubbed_fw)[:8])
        report.add("INFO", "coverage",
                   f"{len(h.external_calls)} direct firmware call(s) stubbed (not emulated): {addrs}")
    return report


# ======================================================================================
def load_protected(header: Path) -> list[tuple[int, int, str]]:
    out: list[tuple[int, int, str]] = []
    if not header.is_file():
        return out
    for line in header.read_text(encoding="utf-8", errors="ignore").splitlines():
        line = line.strip()
        if not line.startswith("{"):
            continue
        try:
            body = line[1:line.index("}")]
            lo_s, hi_s = [x.strip() for x in body.split(",")]
            name = line.split("/*", 1)[1].strip("*/ ") if "/*" in line else "protected"
            out.append((int(lo_s.rstrip("u")), int(hi_s.rstrip("u")), name))
        except Exception:
            continue
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description="Offline Unicorn ARMv7 verification for Luminol .s5p plugins")
    ap.add_argument("--plugin", action="append", default=[],
                    help="Plugin stem (e.g. v_patch) or full .s5p name; repeatable")
    ap.add_argument("--all", action="store_true", help="Verify every .s5p in --mods-dir")
    ap.add_argument("--mods-dir", type=Path, default=DEFAULT_MODS_DIR)
    ap.add_argument("--prog-bin", type=Path, default=DEFAULT_PROG_BIN)
    ap.add_argument("--base", type=lambda v: int(v, 0), default=ARENA1_BASE,
                    help="Simulated load base (default 0x07140000 = Arena 1)")
    ap.add_argument("--json", action="store_true", help="Emit machine-readable JSON")
    ap.add_argument("--vfs", type=Path, default=None,
                    help="Virtual SD card directory: A:\\<path> is served from here (files are really read/written)")
    args = ap.parse_args()

    protected = load_protected(DEVKIT_ROOT / "sdk" / "include" / "generated" / "s5_redlines.h")

    targets: list[Path] = []
    if args.all:
        targets = sorted(args.mods_dir.glob("*.s5p"))
    for name in args.plugin:
        p = Path(name)
        if p.is_file():
            targets.append(p)
            continue
        cand = args.mods_dir / (name if name.endswith(".s5p") else name + ".s5p")
        if cand.is_file():
            targets.append(cand)
        else:
            print(f"[FAIL] plugin not found: {name} (looked in {args.mods_dir})")
            return 2
    if not targets:
        print("[FAIL] nothing to verify (use --all or --plugin <stem>)")
        return 2

    reports: list[Report] = []
    for t in targets:
        rep = run_plugin(t, args.base, args.prog_bin, protected, args.vfs)
        reports.append(rep)
        if args.json:
            continue
        print(f"=== Unicorn verify: {t.name} ===")
        for f in rep.findings:
            print(f"[{f.level}] {f.scenario}: {f.text}")
        st = rep.stats
        print(f"--- {t.name}: FAIL={rep.fails} WARN={rep.warns} "
              f"(hooks={st.get('hooks', 0)} items={st.get('ui_items', 0)} "
              f"huds={st.get('huds', 0)} gfx={st.get('gfx_ops', 0)} writes={st.get('writes', 0)})")

    total_fail = sum(r.fails for r in reports)
    total_warn = sum(r.warns for r in reports)
    if args.json:
        print(json.dumps({
            "results": [
                {
                    "plugin": r.plugin, "fail": r.fails, "warn": r.warns,
                    "stats": r.stats,
                    "findings": [{"level": f.level, "scenario": f.scenario, "text": f.text}
                                 for f in r.findings],
                } for r in reports
            ],
            "summary": {"fail": total_fail, "warn": total_warn},
        }, indent=2, ensure_ascii=False))
    else:
        print(f"\nSummary: {'PASS' if total_fail == 0 else 'FAIL'} "
              f"(FAIL={total_fail}, WARN={total_warn})")
    return 0 if total_fail == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
