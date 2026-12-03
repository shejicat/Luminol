# Lumix DC-S5 (V2.90) Luminol 插件开发权威指南（AI Agent 交接版）

> **目标读者**：接手开发、修改、审计或部署 Panasonic LUMIX DC-S5（`MC801` V2.90 / `pvc03v` ARMv7-A Cortex-A7）Luminol `.s5p` 插件的 AI Coding Agent 与工程师。  
> **文档定位**：本指南合并整合了官方开发规范（`AGENTS.md`、`PLUGIN_LIFECYCLE_GUIDE.md`、`s5_plugin_abi.h`、`s5_ui_abi.h`）、本机工具链配置以及**大量实机录屏/死机排错验证过的硬规范与避坑经验**，作为本机与 AI Agent 交接的唯一综合插件开发手册。  
> **阅读顺序提示**：若上级本地工作区存在统筹维护文档（如上级目录的 `README.md`、`DEV_PLAN.md`、`CHANGELOG.md`、`PITFALLS_LOG.md`），请**优先阅读上级 `README.md` 明确项目维护、需求登记与合并规则**，落到具体插件编码/排错阶段再精读本手册及对应 `plugins/*_README.md`。

---

## 目录

1. [给 AI Agent 的第一屏接手协议](#1-给-ai-agent-的第一屏接手协议)
2. [本地开发环境、工具链与常用命令](#2-本地开发环境工具链与常用命令)
3. [Luminol 三层架构与 `S5P1` ABI 强制门禁](#3-luminol-三层架构与-s5p1-abi-强制门禁)
4. [核心运行时铁律（Hook / 关机恢复 / 内存 / 缓存）](#4-核心运行时铁律hook--关机恢复--内存--缓存)
5. [UI / HUD 与配置持久化开发规范（含实机布局铁律）](#5-ui--hud-与配置持久化开发规范含实机布局铁律)
6. [已验证 DC-S5 V2.90 固件地址与视频/编码器专项红线](#6-已验证-dc-s5-v290-固件地址与视频编码器专项红线)
7. [仿真验证与安全部署工作流（Gate 1–3 + Unicorn + SD 卡）](#7-仿真验证与安全部署工作流gate-13--unicorn--sd-卡)
8. [高发踩坑速查表（Pitfalls & Fixes）](#8-高发踩坑速查表pitfalls--fixes)
9. [标准可编译插件脚手架模板](#9-标准可编译插件脚手架模板)
10. [交付前强制自检 Checklist](#10-交付前强制自检-checklist)

---

## 1. 给 AI Agent 的第一屏接手协议

在写第一行代码前，Agent **必须**确认以下 8 条最高优先级红线（违反任意一条都可能导致构建失败、黑屏、死机重启或写坏用户数据）：

1. **只改 SD 卡层，不碰固件底座**：底座（`0x070F8000` Safe-Updater v2.1 + `0x070FA000` Stage-1 Loader）已刷入机内；日常插件开发只产出 `out/mods/<stem>.s5p` 并写入 SD 卡 `MODS/`，**严禁**向 SD 卡根目录放 `MC801e.upd`，**严禁**修改 `0x070F8000..0x070FBFFF`、`0x0F000000..0x0F9FFFFF`（`20_osdover`）或 49 个运行时保护区。
2. **文件命名严格 FAT32 8.3**：源码 `plugins/<stem>.c`、产物 `<stem>.s5p`、以及代码中读写的任何 SD 卡路径段，主名必须 `1..8` ASCII `[A-Za-z0-9_]`、扩展名 `0..3`（否则 `<= 32 GB` FAT32 卡返 `0xA402` 或 Gate 3 直接拒收）。
3. **唯一真相源（SSOT）**：全部已验证固件地址集中在 `registry/s5_v29.json`；**严禁手改 `sdk/include/generated/*`**，修改注册表后必须跑 `python tools/sdkgen.py`。
4. **关机钩子 `0x0644F9BE` 是所有有状态插件的第一条铁律**：只要插件安装了任意固件 Hook 或直接修改了任何固件 RAM，**必须**在 `s5_plugin_init()` 中**最先**挂接 `0x0644F9BE` (`dram_sleep`)，在回调里卸载全部自装 Hook 并按锚点校验还原 RAM，且**绝对禁止在关机回调里做任何 SD 卡 I/O**。
5. **零外部 libc 与默认 Zero-FPU**：编译选项为 `-nostdlib -mcpu=cortex-a7+nofp -mfloat-abi=soft -mno-unaligned-access`。禁止 `#include <string.h>`/`<stdio.h>`，禁止未加标记使用浮点，禁止无意触发 64 位整数除法 `__aeabi_uldivmod`；若需 NEON，在源文件前 `1024 B` 写入 `/* S5_ALLOW_NEON */`（切到 `softfp`，严禁 `hard`）。
6. **未过验证不部署**：交付 SD 卡前必须通过 Gate 3 静态审计 + `unicorn_verify.py` 动态仿真（涉及固件函数 Hook 的，还须做真实 `03_program.bin` 全链路 Unicorn 桥接验证），且部署后必须跑 `deploy_sd.py audit --target <盘符>:\` 获得 `PASS (FAIL=0, WARN=0)`。
7. **不得破坏用户 SD 卡现有数据**：更新单个插件时，优先只拷贝目标 `.s5p` 并核对 `MODS/LIST.TXT`；**严禁覆盖或删除** `S5_UD_A.BIN`、`S5_UD_B.BIN`、`DCIM/`、`PRIVATE/` 以及未要求变动的其他插件。
8. **合并/替代旧插件必须防双挂（Double-Hook）**：若新插件吸收了旧插件功能，必须从 SD 卡 `MODS/LIST.TXT` 移除旧插件并检查无同址冲突。
9. **里程碑驱动的语义化版本号递增**：采用 `MAJOR.MINOR.PATCH`；围绕下一目标次版本（如 `0.7.0`）规划一组需求/Bug，**在目标全部实现并经实机确认无问题之前，每次修改只递增最后一位 `PATCH`（如 `0.6.0 → 0.6.1 → 0.6.2`）**，验收定版后再升级次版本号 `MINOR`。

---

## 2. 本地开发环境、工具链与常用命令

### 2.1 标准本机路径（Windows 环境参考）

| 组件 | 路径 / 版本 | 说明 |
| :--- | :--- | :--- |
| 仓库根目录 | `d:\lumix\S5mod\Luminol` | 上游对应 `https://github.com/LumiMod/Luminol` |
| 插件源码目录 | `d:\lumix\S5mod\Luminol\plugins\<stem>.c` | 每个 `.c` 编译为一个独立 `.s5p` |
| 插件输出目录 | `d:\lumix\S5mod\Luminol\out\mods\<stem>.s5p` | 封装为 `S5P1` v2 带 CRC32 与重定位表 |
| ARM 交叉工具链 | `D:\lumix\S5mod\toolchains\arm\bin` | `arm-none-eabi-gcc` `14.2.1+`（Cortex-A7 Thumb-2） |
| 宿主 GCC（Gate 2） | `C:\msys64\mingw64\bin` | `gcc`（运行 Host 单测时需要加入 `PATH`） |
| Python 虚拟环境 | `D:\lumix\S5mod\Luminol\.venv\Scripts\python.exe` | Python `3.11+`，内置 `capstone`、`pyelftools`、`unicorn` |
| 已解包 V2.90 主固件 | `build\safe_updater_unpacked\03_program.bin` | **加载基址 VA = `0x06280000`（严禁误用 `0x06000000`！）** |
| 固件符号唯一真相源 | `registry\s5_v29.json` | 含已验证函数符号、RAM 变量与 Hook 序言指纹 |
| 核心 ABI 头文件 | `sdk\include\s5_plugin_abi.h`、`sdk\include\s5_ui_abi.h` | 插件唯一需要 `#include` 的头文件 |

### 2.2 高频开发与验证命令

```powershell
# 1. 环境体检（首次接手先跑一次）
D:\lumix\S5mod\Luminol\.venv\Scripts\python.exe d:\lumix\S5mod\Luminol\tools\doctor.py

# 2. 单插件极速编译 + Gate 3 静态审计（日常迭代首选，秒级完成）
D:\lumix\S5mod\Luminol\.venv\Scripts\python.exe d:\lumix\S5mod\Luminol\tools\build_one_plugin.py <stem>

# 3. 单插件离线 ARMv7 动态仿真审计（加载 + UI + 持久化 + HUD + 关机清理）
D:\lumix\S5mod\Luminol\.venv\Scripts\python.exe d:\lumix\S5mod\Luminol\tools\unicorn_verify.py --plugin <stem>.s5p

# 4. 全量构建 S5_DK.BIN + 全部插件 + Gate 1-3 + Gate 3+ Unicorn
$env:PATH = "C:\msys64\mingw64\bin;" + $env:PATH
D:\lumix\S5mod\Luminol\.venv\Scripts\python.exe d:\lumix\S5mod\Luminol\tools\build_devkit.py --mod-only --unicorn-verify --arm-bin D:\lumix\S5mod\toolchains\arm\bin

# 5. 修改 registry/s5_v29.json 后重新生成 sdk/include/generated/*
D:\lumix\S5mod\Luminol\.venv\Scripts\python.exe d:\lumix\S5mod\Luminol\tools\sdkgen.py

# 6. SD 卡健康审计（替换 G: 为实际盘符）
D:\lumix\S5mod\Luminol\.venv\Scripts\python.exe d:\lumix\S5mod\Luminol\tools\deploy_sd.py audit --target G:\
```

### 2.3 Windows Agent 执行注意事项

- **沙箱与 `arm-none-eabi-gcc`**：在部分受限 Windows 沙箱中运行 `arm-none-eabi-gcc` 会报 `WinError 623 (Illegal System DLL Relocation)`；遇到该错误时须在非沙箱环境（如 `BypassSandbox: true`）运行构建命令。
- **PowerShell 严禁在 `python -c "..."` 内直接写 `<I` / `<H`**：PowerShell 会把 `<` 当作保留的重定向运算符导致解析报错。分析固件/二进制脚本请写成临时 `.py` 文件执行，或使用 `int.from_bytes(..., "little")` 避开 `<`。
- **反汇编 `03_program.bin` 基址铁律**：`03_program.bin` 文件偏移 `off` 与虚拟地址 `va` 的换算永远是 **`off = va - 0x06280000`**（例如 `0x065AF25C` 位于文件偏移 `0x32F25C`）。

---

## 3. Luminol 三层架构与 `S5P1` ABI 强制门禁

### 3.1 系统三层架构与内存分布

```text
Layer 1 [机内 NAND 底座，只刷一次，严禁插件触碰]
  ├── 0x070F8000 (5,224 B) : Safe-Updater v2.1 (强制安全门禁)
  └── 0x070FA000           : Stage-1 Loader (从 A:\ 优先 / B:\ 回退加载 S5_DK.BIN)

Layer 2 [SD 卡热插拔核心运行时 A:\S5_DK.BIN]
  └── 0x07100000 (256 KiB) : 链式 Hook 引擎 / UI 框架 / 原生 FDL 矢量字库 / A/B KV 存储 / 49区防火墙

Layer 3 [SD 卡动态插件 A:\MODS\*.s5p，按 LIST.TXT 顺序加载，最多 16 个]
  └── 3 段 Best-Fit 共享竞技场 (总计 1,012 KiB，另保留 256 KiB DevLink USB 暂存区):
      ├── Arena 0 : 392 KiB
      ├── Arena 1 : 512 KiB (+ 256 KiB DevLink RX 暂存)
      └── Arena 2 : 108 KiB
```

- **原生字库优势**：`S5_DK.BIN` 直接调用相机 `05_postboot1` 原生 FDL 矢量字库引擎，复用 `2,411` 基础/ASCII/标点字形 + `20_osdover` 内置 `21,107` 简中字形（覆盖全部 `20,902` 个 Unicode 基本汉字 `U+4E00..U+9FA5`）。插件文案可自由使用简体中文与英文，**无需打包任何 TTF 字库，也不需改 `20_osdover`**。
- **拔卡还原**：拔出 SD 卡后开机 100% 退回纯净原厂固件，菜单项自动恢复为「在线使用手册」。

### 3.2 插件入口与 `S5CoreApi` ABI 规范

每个插件源文件必须且仅需 `#include "s5_plugin_abi.h"`（内部已含 `s5_ui_abi.h` 与基础类型），并导出唯一入口：

```c
__attribute__((section(".text.s5_plugin_init")))
int s5_plugin_init(const S5CoreApi *api) {
    if (!api || api->abi_major != S5_PLUGIN_ABI_MAJOR)
        return -1;
    /* 若使用 ABI v2.1+ 字段 (gfx_draw_rgba8888 / ui_get_current_page / net_download_start)，必须额外校验：
     * if (api->struct_size < sizeof(S5CoreApi)) return -1; */
    ...
    return 0; /* 返回非 0 时 Core 自动回滚本插件已注册的 UI 项并记录 init_rc */
}
```

#### `S5CoreApi` 常用函数分组速查（权威来源：`sdk/include/s5_plugin_abi.h`）

| 类别 | API 成员 | 关键说明 |
| :--- | :--- | :--- |
| **Hook 引擎** | `hook_bl(callsite, fn, &id, &next)`<br>`hook_inline(addr, fn, &id, &next)`<br>`hook_remove(id)` / `hook_active_count()` | 链式挂钩按 `LIST.TXT` 尾插；`&next` **必须**是 `static` 全局变量，严禁传栈变量！ |
| **缓存/RTOS** | `dcache_clean(addr, len)`<br>`dcache_clean_inv(addr, len)`<br>`icache_sync_smp(addr, len)`<br>`yield_ms(ms)` | 写共享 RAM / 编码器配置结构后必调 `dcache_clean`；改代码/跳转表后必调 `dcache_clean_inv` + `icache_sync_smp`。 |
| **安全文件** | `file_read_all(path, dst, max, &read)`<br>`file_write_all(path, data, len)` | 严格 8.3 路径（如 `"A:\\MYMOD.LOG"`）；内部自动处理安全 open flags（只读必须 `0x0001`，严禁 `0x0401` 触发 `0xA403`）。 |
| **图形绘制** | `gfx_rect_rgba8(x,y,w,h,r,g,b,a)`<br>`gfx_fill_rrect(x,y,w,h,r,rgba8)`<br>`gfx_draw_text(x,y,style,color_id,utf8)`<br>`gfx_measure_text(style, utf8)`<br>`gfx_draw_rgba8888(...)` *(v2.1)* | `rgba8` 格式为 `0xRRGGBBAA`；`color_id` 为 `S5_UI_COL_WHITE(0)` / `DARK(1)` / `MUTED(2)`；文本 `style` 常用 `0`(小/状态)/`1`(正文)/`2`(大标题)。 |
| **声明式 UI** | `ui_add_l1_tab` / `ui_add_l2_tab` / `ui_create_page`<br>`ui_register_item` / `ui_unregister_item`<br>`ui_register_hud` / `ui_set_hud_visible`<br>`ui_invalidate` / `ui_mark_cfg_dirty`<br>`ui_toast` / `ui_show_dialog` / `ui_close_dialog`<br>`ui_is_open` / `ui_open` / `ui_close` | `ui_register_hud` 默认隐藏，必须显式 `ui_set_hud_visible(hud, 1)`；`on_action` 改状态后需 `ui_mark_cfg_dirty()` 才会保存配置。 |
| **KV 持久存储** | `kv_open_self()` / `kv_flush()`<br>`kv_get/set_{i32,u32,i64,str,blob}`<br>`kv_exists` / `kv_del` / `kv_clear_self` | 底层 A/B 乒乓写入 `A:\S5_UD_A.BIN` / `B.BIN` 防断电；单插件配额 `4 KiB`（单值 `<= 1024 B`）。 |
| **日志追踪** | `log_str(msg)` / `trace_push(tag)` | 写入 Core 运行日志 `A:\S5_DK.LOG`（调试关键路径必打日志，高频热路径禁止打日志）。 |

### 3.3 Gate 3 静态门禁硬约束（全部自动校验，任一不通过拒绝生成 `.s5p`）

| 门禁项 | 硬性标准 | 常见踩坑与解法 |
| :--- | :--- | :--- |
| **1. FAT32 8.3 命名** | 文件名 `1..8` ASCII `[A-Za-z0-9_]` + `.s5p` | 缩写如 `v_patch.c`、`mp4l.c`，禁含空格或超 8 字符 |
| **2. 单插件体积** | `.text + .rodata + .data + .bss <= 256 KiB` | 大查找表尽量精简（或用 `api->heap_alloc()` 申请 16 MiB 动态 DRAM）；全局竞技场 `1,012 KiB` 供所有插件共享 |
| **3. 单函数静态栈** | 每函数栈帧 `<= 1,024 B`，严禁 VLA | 超过 64 B 的缓冲区放 `static` `.bss`；勿在函数内开大局部数组 |
| **4. Zero-FPU** | 零 VFP/NEON 指令（默认） | 全整数运算；确需 NEON 时在文件前 `1024 B` 写 `/* S5_ALLOW_NEON */` |
| **5. Zero-ARM-BLX** | 零 ARM 状态 `BLX` 指令 | 裸函数指针强转必须保证 Thumb 位 `addr | 1u` |
| **6. 重定位与零外部符号** | 仅允许 PC 相对 + 4B 对齐 `R_ARM_ABS32`/`TARGET1`，零未定义外部符号 | ① 严禁 `#include <string.h>`；② 大结构体赋值可能被 GCC 隐式转成 `memcpy`/`memset` 调用，须手写 `static` 逐字段拷贝或提供 `static`/裸 `memcpy`；③ **64 位整数除法会隐式引用 `__aeabi_uldivmod`**，务必改为无溢出 32 位分解运算：`q = v / d; r = v - q * d; out = q * n + (r * n) / d;` |

---

## 4. 核心运行时铁律（Hook / 关机恢复 / 内存 / 缓存）

### 4.1 关机钩子 `0x0644F9BE` (`dram_sleep`) 铁律

只要插件安装了任何 Hook 或修改了固件 RAM，**必须严格遵守以下五点**：

1. **最先安装**：`s5_plugin_init()` 中**第一条**安装的 Hook 必须是 `api->hook_inline(0x0644F9BEu, (void *)my_dram_sleep_hook, &s_id_sleep, (void **)&s_next_sleep)`，防止后半段初始化失败时漏掉清理逻辑。
2. **双路径安全恢复**：关机时必须把所有直接改写的固件 RAM 恢复为原始备份值；如果目标位于动态 `.data`（如 UI 表），恢复前必须先校验锚点魔数，确认仍在预期结构内再写回。
3. **卸载自身全部 Hook**：逐一调用 `api->hook_remove(id)` 并将 `id = S5_HOOK_INVALID_ID`、`s_next_* = 0`（最后保留 `next` 局部变量，摘除自己后再调用 `next()` 交还给下一环或原厂 `dram_sleep`）。
4. **关机回调内严禁任何 SD 卡 I/O**：此时相机已卸载 SD 卡文件系统！调用 `file_*`、`kv_flush()` 或刷写 SD 日志会导致死锁或损坏文件系统，且 **`unicorn_verify.py` 会直接自动判 FAIL**。
5. **缓存同步**：还原固件内存后必须执行 `__asm__ volatile("dmb sy" ::: "memory");` + `dcache_clean_inv(...)`（涉及代码/跳转表还需 `icache_sync_smp(...)`）。

### 4.2 `hook_bl` vs `hook_inline` 选型与按需动态挂钩模式

- **优先 `hook_bl(callsite, ...)`**：只拦截特定调用点，零序言冲突风险，最安全（例如 LiveView 专属调用点 vs 全局函数）。
- **使用 `hook_inline(func_addr, ...)` 前必须反汇编确认前 4 字节序言**：若前 4 字节包含 PC 相对加载（`LDR Rd, [PC, #imm]`）、分支或 `IT` 块，Core 会返回 `S5_HOOK_ERR_UNSAFE_PROLOGUE (-5)`。反汇编可用 Capstone 对 `03_program.bin`（基址 `0x06280000`）验证。
- **强烈推荐「按需动态挂钩（On-Demand Hook Mounting）」模式**：
  - 对于风险较高的热路径 Hook（如视频编码器码率控制、图像处理管线），**功能开关关闭时不要挂载 Hook**！
  - 用户开启开关（或开机持久化重放发现开关为开）时再 `hook_inline`/`hook_bl`；用户关闭开关时立即 `hook_remove()`。
  - 好处：用户不用该功能时系统零额外 Hook、零性能开销、100% 原厂执行路径。

### 4.3 49 个运行时红线与缓存/并发规范

- **49 个保护区红线**：详见自动生成的 `sdk/include/generated/s5_redlines.h`，Core 的 `hook_*` 内置防火墙命中即返 `S5_HOOK_ERR_PROTECTED (-2)`；但**直接指针写 RAM 不会经过防火墙**，Agent 必须在编码前人工核对写入地址不在 49 个红线区间、不在 `0x0F000000..0x0F9FFFFF`、不在 `0x070F8000..0x070FBFFF`。
- **多核并发与静态槽轮转（Rotating Pool）**：当 Hook 需要返回指向「修改后的结构副本」的指针给固件（如编码器参数表）时，**绝对不要只用单个全局副本**（录屏初始化会连续调用多个表或被其他线程重入覆盖）。请使用 32 字节对齐的轮转 `.bss` 槽数组（例如 4~8 个槽，`__attribute__((aligned(32)))`），填充完立即 `dcache_clean(slot, sizeof(*slot))` 再返回指针。
- **裸函数调用 Thumb 位**：从插件中通过地址直接调用固件 Thumb 函数时，地址必须 `| 1u`（如 `((fn_t)(0x066B492Au | 1u))(0)`），否则触发 ARM 状态切换直接崩溃。

---

## 5. UI / HUD 与配置持久化开发规范（含实机布局铁律）

> 本节聚焦 UI/HUD 的底层 ABI 与持久化避坑要点；**凡涉及菜单排版、调色板/圆角/符号统一、按键防冲突（`key_register_action`）、六场景显隐矩阵、`960×640` 安全区地图、操作反馈与相机人体工学设计，开发前必须一并精读 [`UI_UX_DESIGN_SPEC.md`](UI_UX_DESIGN_SPEC.md)**！

### 5.1 全局资源上限与菜单层级规范

来自当前 `sdk/include/s5_ui_abi.h` 的真实上限（注：旧版文档中的 `24 页 / 96 条目` 已过时）：

| 资源 | 真实上限 | 实机排版建议 |
| :--- | :---: | :--- |
| 全局页面数 `S5_UI_MAX_PAGES` | **80** | 合理拆分 L2 子页，避免浪费公共名额 |
| 全局控件条目 `S5_UI_MAX_ITEMS` | **384** | 多插件共享（已针对 10+ 插件与商店子页扩容） |
| 全局 HUD `S5_UI_MAX_HUDS` | **8** | 合并插件或按需注册，避免遮挡取景画面 |
| 单页可见行数 `S5_UI_ROWS_PER_PAGE` | **7** | 每 L2 子页尽量 `<= 7` 行，一屏完整展示免翻页 |
| 左侧栏可见槽 `S5_UI_RAIL_ROWS_MAX` | **7** | 单插件 L2 子页建议 `<= 6~7` 个，直观盲选 |
| Toast 文本 `S5_UI_TOAST_MAX` | **48 B** | UTF-8 字节数（中文每字 3 B，建议 `<= 14` 个汉字） |
| 控件右侧值 `S5_UI_VAL_TEXT_MAX` | **64 B** | 保持精短，避免与左侧标签碰撞 |

#### 实机防截断命名铁律（血泪经验）

- **一级菜单（L1）标题**：`2 ~ 5` 个汉字（如 `"视频增强"`、`"电影工具"`）。
- **二级菜单（L2）标题**：**严禁超宽！严格控制在 `3 ~ 4` 个汉字（或 `<= 5` 个窄 ASCII 字符）！**
  - 反例（实机左侧栏明显截断）：`"400M ALL-I"`、`"升格与 4K-A"`、`"MP4 Lite 码率"`。
  - 正例（实机完整清晰）：`"低码率"`、`"高分OG"`、`"ALL-I"`、`"升格档"`、`"4K-A"`、`"原厂档"`、`"状态页"`。
- **共享配额实时反馈**：如果多个 L2 子页共享同一份资源配额（如解锁槽位 `14 / 15`），**每个相关 L2 子页的第 0 行**都应放置只读 `S5_UI_INFO` 计数器，不要只在第一个子页显示。
- **版本号展示**：在状态/诊断页放一行 `S5_UI_INFO` 显示 `插件版本: Vx.y.z`，方便实机一眼核对是否已刷入最新版本。

### 5.2 `format_val` 叶子函数规范

- 所有挂在 `S5UiItemSpec.format_val` 上的回调函数，**必须写成严格叶子函数（Leaf Function）**：不要在内部调用其他自写辅助函数或发生非预期尾调用，直接用极简内联循环向 `buf` 写入字符串并补 `'\0'`。
- 原因：保证极小栈占用且彻底避免 `unicorn_verify.py` 在遍历所有页面回调时触发栈深度或调用链告警。

### 5.3 配置持久化与开机重放（Boot Replay）两大深坑

Luminol 的 `S5_UI_FLAG_PERSIST` 会在开机时自动读取 `S5_UD_A/B.BIN` 并按控件注册顺序逐个回调 `set_val(ctx, saved_val)`，**此时菜单未打开（`api->ui_is_open() == 0`）**！

#### 深坑 #1：开机重放误触发交互限制 / 弹窗 / 配额拒绝

- **现象**：例如一个槽位多选插件有「最多 15 槽位」限制。如果用户先关了某个原厂槽位（在后注册），再开了某个新解锁槽位（在前注册），开机按注册顺序重放 `set_val` 时，前一个新槽位到来时总数为 16，触发 `count >= 15` 拒绝并弹 Toast，导致用户重启后配置丢失！
- **标准写法**：
  ```c
  static void on_slot_toggle(void *ctx, int32_t v) {
      int interactive = (s_api && s_api->ui_is_open && s_api->ui_is_open());
      if (interactive) {
          /* 仅在用户交互打开菜单时执行配额拦截 + Toast 提示 */
          if (v && count_enabled() >= MAX_SLOTS) {
              s_api->ui_toast("槽位已满，请先取消其他档位", 1600u);
              return;
          }
      }
      /* 更新位图状态；若在开机重放阶段，允许暂超并在重建时确定性裁剪/生效 */
      update_state(ctx, v);
      rebuild_and_apply();
  }
  ```

#### 深坑 #2：`S5_UI_ACTION` 回调改状态不会自动标脏落盘

- **现象**：用户点击 `"恢复默认配置"` 这类 `S5_UI_ACTION` 按钮后，内存里的开关状态变了，但按 `Q` 退出菜单时 Core 认为 `S5_UI_CFG_DIRTY` 未置位，**重启后全部变回修改前**！
- **标准写法**：凡是 `on_action` 修改了任何带有 `S5_UI_FLAG_PERSIST` 的后台变量，**必须**紧接着调用：
  ```c
  if (s_api->ui_mark_cfg_dirty)
      s_api->ui_mark_cfg_dirty();
  s_api->ui_invalidate();
  ```
  （若插件还维护了自定义 `kv_*` 键，则同步 `kv_set_*` + `kv_flush()`。）

### 5.4 HUD 悬浮角标开发铁律（显隐 / 状态过滤 / 安全坐标 / 实时数据）

实机开发中 HUD 最容易踩中 **4 个坑**，全部已有确定解法：

#### 1. 默认隐藏陷阱
`api->ui_register_hud(&spec)` 注册后内部 `visible` 默认为 **`0`**！必须在 `s5_plugin_init()` 中紧接着调用 `api->ui_set_hud_visible(s_hud_id, 1)`（或在开关开启时调用）。

#### 2. 必须严格过滤屏幕状态（禁止泄漏到回放界面与原生设置菜单！）
Luminol HUD 回调在每次 OpenVG `eglSwapBuffers` 时被调用，**如果不做界面状态过滤，角标会在回放照片/视频、原生 `MENU/SET` 菜单、以及 Luminol 自身菜单上到处乱飘**！

**已反汇编与实机验证的标准过滤模板（V2.90 精确状态字）**：
```c
#define VA_DISP_MODE_U8   0x08AA0CA7u  /* 2 = 回放模式 (Playback) */
#define VA_UI_STATE_U16   0x08A9288Cu  /* 主 UI 状态字 (0x066C1982):
                                        * 0x1000..0x1FFF = 取景器(0x1001) / 拍摄浮层
                                        * 0x5004/5014/501C = Q 菜单 (UIQMenu.c @ 0x068C22BC)
                                        * 0x3000..0x3FFF = 回放
                                        * 0x5001 / 0x5020+ = 原生主菜单 (UITabMenuCommon.c)
                                        * 0x4xxx / 0x7xxx  = 设置子菜单/系统对话框 */

static int is_viewfinder_or_qmenu(void) {
    if (s_api && s_api->ui_is_open && s_api->ui_is_open())
        return 0; /* Luminol 菜单打开时隐藏 HUD */
    if (*(const volatile uint8_t *)VA_DISP_MODE_U8 == 2u)
        return 0; /* 回放界面隐藏 */
    uint16_t st = *(const volatile uint16_t *)VA_UI_STATE_U16;
    int is_lv    = (st == 0u || (st & 0xF000u) == 0x1000u); /* st==0 兼容 Unicorn */
    int is_qmenu = (st == 0x5004u || st == 0x5014u || st == 0x501Cu);
    return (is_lv || is_qmenu) ? 1 : 0;
}
```

#### 3. 实机视口与零遮挡黄金坐标
- 机背 LCD 帧缓冲逻辑尺寸为 `1024×768`，Core 传给 `on_render(ctx, vp_w, vp_h)` 的可见视口已解析为 LCD `960×640` / EVF `1024×768` / HDMI `1280×720`。
- **各区域占用地图（640p LCD 实拍校准）**：
  - `y = 0 .. 68`：顶部状态栏图标（电池、卡槽、画质、帧率）
  - `y = 38 .. 486`（右半屏 `x = 460..940`）：Q 菜单 4×3 参数瓷砖网格（右上角会直接压住 Q 菜单画质格！）
  - `y = 525 .. 620`：Q 菜单底部选项白色框横滚条
  - `y = 570 .. 640`：取景器底部曝光参数栏（快门/光圈/ISO）
- **通用零遮挡黄金坐标（实机在取景器 + Q 菜单下保持同一锚点且完全无遮挡）**：
  - **右下角安全带**：`x = sw - box_w - ((sw >= 1000) ? 28 : 24)`，`y = (sh * 492) / 640`（640p 下即 `y = 492..518`，高度 `26 px`，恰好居中于 Q 菜单第 4 行瓷砖底边 `~476..486` 与底部白框顶边 `~525..532` 之间的纯黑空隙，同时远离取景器底部曝光栏，EVF/HDMI 下自动等比缩放）。

#### 4. 实时读取状态，严禁展示过期缓存
- HUD 文案（如当前分辨率、码率、模式）**必须从固件实时 RAM 读取**，不要只展示“上一次按录制键时缓存的变量”。否则用户切换到 1080P 或非生效模式时，角标仍会错误残留旧的 `4K` / `6K` 字样。

---

## 6. 已验证 DC-S5 V2.90 固件地址与视频/编码器专项红线

### 6.1 常用实时相机状态 RAM 速查表（`03_program.bin` V2.90 实测验证）

| 地址 (VA) | 类型 | 含义与取值 | 注意事项 |
| :--- | :---: | :--- | :--- |
| `0x08AA0CA7` | `u8` | 显示模式：`2` = 回放，非 `2` = 拍摄/取景 | HUD 防回放泄漏必查 |
| `0x08A9288C` | `u16` | 主 UI 状态字：`0x1xxx` 取景、`0x5004/5014/501C` Q 菜单、`0x3xxx` 回放、`0x5001/5020+/4/7xxx` 原生菜单 | 配合 `0x08AA0CA7` 精准过滤 HUD |
| `0x08A92898` | `u16` | 浮层子屏 ID：`0` = 纯净取景器 | 区分纯取景 vs 叠加浮层 |
| `0x08A928B4` | `u32` | 应用大模式：`1` = 拍摄、`2` = 回放 | 辅助判断 |
| `0x08CC59EC` | `u8` | 系统频率：`0` = NTSC 59.94Hz、`1` = PAL 50.00Hz | 切换视频表前必看频段 |
| `0x08CC59E6` | `u8` | Cinema 24.00Hz 标志（非 0 为 24Hz） | 对应 QID 位于 `0x08CC5A06` (`u16`) |
| `0x08CC4B76` | `u8` | 录制文件格式：`0`=AVCHD、`5`=MP4、`6`=MOV、`7`/`8`=其他 | 决定读取哪个 QID 槽位 |
| `0x08CC5534` / `36` / `38` / `3A` / `561A` / `57E8` | `u16` | 各格式当前选中的 Rec Quality QID（`0x066B492A(0)` 的完整 RAM 镜像） | 实时读取当前视频档位零副作用 |
| `0x08AA45E0` | `u32[10]`×N | UI QID 元数据表（每项 `40 B`，最多 260 项，`w[0]==0x8100` 终止） | **深坑：`entry[0]` 处 `w[0]==0`！判断表是否有效须检查 `entry[1]` (`0x08AA4608 != 0`)，循环中切勿因 `w[0]==0` 提前 break！** |
| `0x08AA819C` | `u16` | 快门物理按键位图：`bit0` = 半按、`bit8` = 全按 | 实时触发判断 |
| `0x08CC1864` | `u8` | 照片格调：`0x0A` = V-Log、`0x0B` = HLG | 实时色彩模式检测 |
| `0x08AA047A` | — | RTC 实时时钟区 | 时间戳读取 |

> `0x08AA45E0` 字段速查（每项 10 个 `uint32_t`）：`w[0]=qid`, `w[1]=fmt`, `w[2]=res_cls`, `w[3]=fps_cls`, `w[5]=mbps`, `w[8]=is_422`, `w[9]=is_10bit`。

### 6.2 视频菜单解锁（Rec Quality Patching）专项铁律

源自实机排查与 `VPATCH_OPENGATE_PITFALLS.md`：

1. **严禁重定向表指针或扩表到 `.bss`**：ROM 中有超过 70 处硬编码引用假定原生菜单表定长/定址，重定向 `0x06462C34/C40` 或 `0x066931B8/1D4` 会直接崩溃。**唯一安全方案是在原生 4 份联动表上原地（In-Place）修改**：
   - **G1** (`0x06F15E30`)、**G2** (`0x07089524`)：固件主菜单表（注意 G1 与 G2 对 `0x009B/9F/A1/A5/A7/A8` 的槽位顺序**不相同**，不可按同一数组下标盲写！）。
   - **G3** (`0x08A68B6C`，锚点 `0x08A68C4C == 0x00CE`)、**G4** (`0x08A6836C`，锚点 `0x08A6844C == 0x00CE` + 可见性表偏移 `0x0104`)：动态 `.data` UI 表，修改/恢复前**必须先验锚点**！
2. **严格保持配对与锚点不变量**：
   - 每个普通档位 `qid` 必须成对存在 `(qid, qid | 0x8000)`；
   - `0x00CE` 锚点固定在第 `14` 槽位不可移动；
   - 原厂回退档 `0x00BE` 必须保留在表中；
   - 修改槽位排序时（如高分辨率→低分辨率、高码率→低码率、高帧率→低帧率），须同步更新四张表的映射关系。
3. **严禁跨频段混入 PAL / NTSC / 24Hz QID**：
   - 把 PAL 档位（如 `0x00EF` 5.4K 25p、`0x00F3` 5.9K 25p）或 Cinema 24Hz（`0x00EE`、`0x00F2`）写入 NTSC MOV 表，实机会出现**选中该项后光标自动弹走**甚至重启！
   - NTSC 正确 QID 示例：`0x00F0`（5.4K OpenGate 29.97p）、`0x00F4`（5.9K 29.97p）、`0x00ED`（6K OpenGate 23.98p）、`0x00F1`（5.9K 23.98p）。新增任何 QID 前必须同时核对 `0x08AA45E0` 的 `w[3]` (`fps_cls`) 与 `0x066B790A` 的频段分支。
4. **隐藏 MOV 格式跳转表 `0x067E6DD8`**：
   - 索引公式 `0x067E6DD8 + (qid - 2) * 4`。部分冷门/ALL-I/47.95p/4K-A 档位原厂值为 `0x03FA`，不改为 `0x03FC` 时开机进入录制会被固件强行回退为 1080p；而 `0x00ED/F0/F1/F4/8B` 原厂已是 `0x03FC`，无需重复修改。
   - 写完 `0x067E6DD8` 或代码区（如 `0x068261B6`）后必须 `dmb sy` + `dcache_clean_inv` + `icache_sync_smp`。

### 6.3 视频编码器码率修改（Encoder Rate Control）专项铁律

源自实机崩溃尸检与成功量产的 `mp4l` / `v_patch` 经验：

1. **严禁单改 `RCP.w[6]` (`+0x18`)！必须三表同步缩放！**
   - 编码器初始化会分别查询三张联动表（均位于 49 个红线之外，且入口前 4B 均为安全的 `cmp.w r0, #0x1000`，可直接 `hook_inline`）：
     - `0x065AF25C`：主 RCP 码率结构（含 `w[6]` MaxBitrate、`w[7]` HEVC/CPB 参数、`w[18]` `+0x48` AveBitrate）
     - `0x065A6742`：`rc12` 双字段码率辅助表
     - `0x065A3D40`：`rc74c`（H.264 `profile_id < 0x1000` 专用码率控表）
   - 如果只降了 `w[6]` 而未同步等比缩放 `w[18]`、`w[7]`、`rc12`、`rc74c`，会导致 `MaxBitrate < AveBitrate`，按录制键瞬间死机重启！
2. **必须用 `profile_id < 0x2000` 精准门禁**：
   - `< 0x1000` = H.264 4:2:0 8-bit；`0x1000 .. 0x1FFF` = HEVC 4:2:0 10-bit（含 4K/5.4K/5.9K/6K）；
   - **`>= 0x2000` 是 10-bit 4:2:2 H.264 MOV**，其 `rc12 = (0, 0)` 且走独立编码路径，绝对不能套用 4:2:0 缩放逻辑，必须原样透传！
3. **绝对红线 — 严禁提高 6K / 5.9K 码率上限超过原厂 200 Mbps**：
   - `w[0]` 编码器 VCL 缓冲池天花板固定为 `91 MiB`，强行拉高 6K 码率、关闭 `w[17]` 或触碰 `0x0656DDAA` / `0x07863E8E` 会直接爆池死机。
4. **注意 4K 变形宽银幕 `4K-A` (`3328×2496`)**：若按分辨率匹配全部 4K 档位，除了 `h == 2160`（UHD/C4K）外，不要漏掉 `w == 3328 && h == 2496`。

---

## 7. 仿真验证与安全部署工作流（Gate 1–3 + Unicorn + SD 卡）

### 7.1 四级验证流水线

```mermaid
flowchart LR
    G1["1. 编译 + Gate 3 静态门禁<br/>build_one_plugin.py <stem>"] --> G2["2. 标准 Unicorn 审计<br/>unicorn_verify.py --plugin <stem>.s5p"]
    G2 --> G3["3. 真实固件桥接 Unicorn<br/>(涉及 firmware hook 时必做)<br/>加载 03_program.bin @ 0x06280000"]
    G3 --> G4["4. SD 卡安全部署 + 审计<br/>deploy_sd.py audit --target G:\<br/>PASS (FAIL=0, WARN=0)"]
```

1. **Gate 3 静态门禁**：`build_one_plugin.py <stem>`（迭代）或 `build_devkit.py --mod-only --unicorn-verify`（合入前全量）。
2. **标准 Unicorn 动态审计**：`tools/unicorn_verify.py --plugin <stem>.s5p` 会自动在 ARMv7 仿真器中执行：
   - 插件加载、重定位、CRC32 校验、`s5_plugin_init()`；
   - 遍历所有注册的 L1/L2 页面和条目回调（`get_val` / `format_val` / `set_val` / 持久化重放）；
   - 渲染所有已注册的 HUD；
   - 触发关机 Hook `0x0644F9BE`，校验零 SD I/O 且 Hook 卸载干净。
3. **真实 `03_program.bin` 桥接测试范式（强烈推荐给涉及固件 Hook 的插件）**：
   - **注意一个框架特性**：`unicorn_verify.py` 中的 `PluginHarness._on_code` 会自动拦截落在 `0x06280000..` 的 ROM 调用并 stub 返回 `0`。
   - 若要端到端验证你的 Hook 与**真实原厂固件函数**的交互（例如校验编码器三表缩放后每个字节、视频菜单表恢复前后 100% 字节一致），可以在 `scratch/` 写一个 50 行 Python 脚本：
     - 实例化一个主 `PluginHarness` 加载你的 `.s5p`；
     - 再实例化一个辅助 `Uc(UC_ARCH_ARM, UC_MODE_THUMB)`，将 `build/safe_updater_unpacked/03_program.bin` 映射到 `0x06280000`；
     - 把 `h.stub_index[hk["next"]]` 桥接到辅助 `Uc` 执行真实原厂函数，再把返回值/结构体内存拷回主 `PluginHarness` 验证你的 Hook 输出！
   - 用这种方法可以在不插卡的情况下提前抓出 99% 的崩溃 Bug（如 `Max < Avg`、字段偏移错位、野指针、结构体对齐错误）。

### 7.2 SD 卡标准布局与安全部署规范

```text
SD 卡根目录 (A:\ 或 B:\)
├── S5_DK.BIN            # Stage-2 核心运行时 (out/S5_DK.BIN)
├── S5_UD_A.BIN          # 统一 KV 用户数据 A 槽 (严禁手动覆盖/删除!)
├── S5_UD_B.BIN          # 统一 KV 用户数据 B 槽 (严禁手动覆盖/删除!)
├── S5_DK.LOG            # 核心开机与插件加载日志 (实机排错第一手证据)
├── S5_UI.LOG            # UI / OpenVG 诊断遥测日志
└── MODS\
    ├── LIST.TXT         # 纯 ASCII，每行一个 .s5p 文件名 (顺序即链式 Hook 顺序)
    ├── v_patch.s5p
    └── <stem>.s5p
```

- **单插件安全更新流程**（避免 `sync-mods` 误删/误覆盖工作区里正在开发的其他未完成插件）：
  1. `Copy-Item -Force d:\lumix\S5mod\Luminol\out\mods\<stem>.s5p G:\MODS\<stem>.s5p`
  2. 检查并按需更新 `G:\MODS\LIST.TXT`（纯 ASCII，无 UTF-8 BOM，每行一个 8.3 `.s5p` 名；确保不含与新插件功能重叠的旧插件）。
  3. 跑健康审计：`tools/deploy_sd.py audit --target G:\`，确认输出 `Summary: PASS (FAIL=0, WARN=0)`。
- **实机诊断与熔断机制**：
  - 插卡开机进「设置 → 其他 → Luminol → 全局设置 → 插件列表」，按 `SET` 可直接查看每个插件的加载基址、payload/bss 大小与 `init_rc`。
  - **自动防变砖熔断（`S5BootGuard`）**：若连续开机崩溃 2 次，Core 会自动熔断进入安全模式（跳过全部插件加载），拔卡或删掉问题插件即可恢复。
  - 若实机异常：拔出 SD 卡立即回到原厂；将卡插回电脑读取 `S5_DK.LOG`（查 `plg=` / `hk=` / `ui=`）与 `S5_UI.LOG`（查 `plg ... st=/rc=` 与 `pages:` 段）定位精确阶段与错误码。
  - 若需验证带 SD 卡 VFS 文件读写行为的插件（如商店/文件工具），可用 `tools/unicorn_verify.py --plugin <stem>.s5p --vfs <虚拟卡目录>` 跑真实虚拟 SD 卡仿真。
  - 若需自写详细运行日志，使用 `api->file_write_all("A:\\MYMOD.LOG", ...)`，但**切勿在关机回调或 60fps HUD 渲染热路径中写 SD 卡**！

### 7.3 按需阅读路由（请勿一次全量加载全部仓库文档）

| 当你的任务涉及… | 只读这一份文档 / 范本源码 |
| :--- | :--- |
| 仓库总体结构与构建门禁速查 | [`AGENTS.md`](../AGENTS.md) |
| 官方标准插件全生命周期入门 / 错误码 | [`docs/PLUGIN_LIFECYCLE_GUIDE.md`](PLUGIN_LIFECYCLE_GUIDE.md) |
| Hook / OpenVG / FDL 字库 / SMP / 15 条硬件铁律 | [`docs/DEVKIT_ENGINEERING_GUIDE.md`](DEVKIT_ENGINEERING_GUIDE.md) |
| 固件 48 分区体量与 Route A/B/C/E 架构路线评估 | [`docs/FIRMWARE_ROUTES.md`](FIRMWARE_ROUTES.md) |
| 全量 `S5CoreApi` / `S5UiItemSpec` / 固件符号表 | [`sdk/include/s5_plugin_abi.h`](../sdk/include/s5_plugin_abi.h)、[`sdk/include/s5_ui_abi.h`](../sdk/include/s5_ui_abi.h)、[`registry/s5_v29.json`](../registry/s5_v29.json) |
| 参考视频解锁 + 低码率编码器 Hook + HUD 实战 | [`plugins/v_patch.c`](../plugins/v_patch.c)、[`plugins/VPATCH_MP4L_README.md`](../plugins/VPATCH_MP4L_README.md) |
| 参考多模块 Hook + 参数调校 + 实时诊断插件 | [`plugins/flash.c`](../plugins/flash.c)、[`docs/FLASH_PLUGIN_GUIDE.md`](FLASH_PLUGIN_GUIDE.md) |
| 参考后台 Core 1 μITRON 线程 + FS Hook + 弹窗 | [`plugins/fmtfac.c`](../plugins/fmtfac.c)、[`plugins/FMTFAC_README.md`](../plugins/FMTFAC_README.md) |
| 参考 NEON SIMD 图像加速（`S5_ALLOW_NEON`） | [`plugins/lut17.c`](../plugins/lut17.c) |

---

## 8. 高发踩坑速查表（Pitfalls & Fixes）

| 现象 / 报错 | 根本原因 | 标准修复方案 |
| :--- | :--- | :--- |
| 构建报 `WinError 623` | Windows 沙箱阻止 `arm-none-eabi-gcc` 重定位系统 DLL | 在非沙箱模式下执行编译命令 |
| PowerShell `python -c` 解析失败 | PowerShell 将 `<I`/`<H` 中的 `<` 解析为重定向符 | 改写为 `.py` 脚本文件，或使用 `int.from_bytes` |
| 用 PowerShell 重写含中文的 `.c` 文件后编译报错 | `Get-Content`/`Set-Content` 在 GBK 下破坏 UTF-8 中文导致 `missing terminating "` | 严禁用 PowerShell 文本命令改写含中文源码，使用 UTF-8 编辑器/写文件工具 |
| Unicorn 报 `fault addr=0x70010000` / 实机菜单崩 | `S5UiItemSpec` 放在栈局部变量上，UI 框架保存的是指针而非拷贝 | 所有传给 `ui_register_item`/`ui_register_hud` 的 `Spec` 结构体必须声明为 `static` |
| 反汇编 `03_program.bin` 全是乱码/错地址 | 误将加载基址当作 `0x06000000` | 必须使用 **`BASE = 0x06280000`** |
| `Reloc Gate FAILED: undefined symbol __aeabi_uldivmod` / `memcpy` | 写了 64 位整数除法，或触发了大结构体隐式拷贝 | 改为 32 位分解防溢出除法；大结构体改手写循环拷贝 |
| `S5_HOOK_ERR_UNSAFE_PROLOGUE (-5)` | `hook_inline` 目标函数前 4B 含 PC 相对指令或 `IT` 块 | 改用 `hook_bl` 拦截其调用点 |
| `S5_HOOK_ERR_PROTECTED (-2)` | 目标落入 49 个运行时红线区 | 严禁绕过；改挂红线外的上游/下游调用点 |
| 关机卡死 / `unicorn_verify` 关机审计失败 | 未先挂 `0x0644F9BE`，或在关机回调里做了 SD 卡 I/O | `s5_plugin_init` 第一条挂 `0x0644F9BE`；回调只做内存恢复 + `hook_remove` + 缓存同步，零 SD I/O |
| L2 左侧子菜单名字显示不全/被截断 | L2 纵向栏物理宽度窄 | 二级标题严格控制在 **3~4 个汉字**（或 `<= 5` 窄 ASCII） |
| 开关开启但 HUD 完全不显示 | `ui_register_hud()` 默认 `visible = 0` | 注册后显式调用 `api->ui_set_hud_visible(hud_id, 1)` |
| HUD 跑到回放界面或原生主菜单里 | 未过滤相机全局 UI 状态 | 检查 `!ui_is_open()`、`*(u8*)0x08AA0CA7 != 2`、`(st == 0 || (st & 0xF000) == 0x1000)` (`st = *(u16*)0x08A9288C`) |
| HUD 在 Q 菜单中遮挡右侧网格或底部条 | 坐标放在右上角或左下角 | 使用通用零遮挡坐标：**右下角 `x = sw - bw - 14`, `y = sh - 166`** |
| 切换分辨率后 HUD 仍显示旧分辨率 | HUD 读了上次录制的静态缓存而非实时 RAM | 每次渲染直读实时 QID (`0x08CC4B76` + `0x08CC5534..`) 并查 `0x08AA45E0` |
| 查 `0x08AA45E0` 表在实机永远返回找不到 | `0x08AA45E0` 的 **`entry[0]` 的 `w[0]` 就是 `0`**，循环遇 0 提前跳出 | 循环前先查 `*(u32*)(0x08AA45E0 + 40) != 0` 判表有效；循环只按 `w[0] == 0x8100` 终止 |
| 重启后部分持久化多选开关丢失/报错 | 开机配置重放时 `ui_is_open() == 0`，却执行了交互式配额拒绝 | 交互拦截与 Toast 必须加 `if (s_api->ui_is_open && s_api->ui_is_open())` 守卫 |
| 点「恢复默认」按钮后重启配置又回滚 | `S5_UI_ACTION` 回调不会自动置位 `S5_UI_CFG_DIRTY` | 回调末尾显式调 `api->ui_mark_cfg_dirty()` + `api->ui_invalidate()` |
| 解锁的 5.4K/5.9K 在菜单里选不中、光标自动弹走 | 把 PAL QID (`0x00EF`/`0x00F3`) 误塞进了 NTSC MOV 表 | NTSC 必须用 `0x00F0` (5.4K 29.97p) / `0x00F4` (5.9K 29.97p)，严禁跨频段混用 |
| 解锁 ALL-I / 4K-A 后实际录出变成 1080p | 漏改隐藏 MOV 格式跳转表 `0x067E6DD8 + (qid-2)*4` | 将对应表项从 `0x03FA` 原地改为 `0x03FC` 并同步 I/D Cache（关机还原） |
| 改视频码率按录制瞬间死机重启 | 只改 `RCP.w[6]` 未同步缩放 `w[18]`/`w[7]`/`rc12`/`rc74c`，或误碰 `>=0x2000` 4:2:2 | 三表 `0x065AF25C`/`0x065A6742`/`0x065A3D40` 同步缩放 + 严格守卫 `profile_id < 0x2000` + 32B 对齐轮转槽 |
| 两个插件装一起开机死机或行为异常 | `LIST.TXT` 同时加载了 Hook 相同地址的新旧插件 | 合并后从 `G:\MODS\LIST.TXT` 移除旧 `.s5p` |

---

## 9. 标准可编译插件脚手架模板

可直接复制为 `plugins/<stem>.c`（严格 `<= 8` 字符）作为新插件起点，已内置全部最佳实践：**关机最先挂钩 + 按需 Hook + 叶子 `format_val` + 开机重放安全 + 动作标脏 + 精准状态过滤零遮挡 HUD**：

```c
#include "s5_plugin_abi.h"

/* 唯一 4 字节插件标识 (FourCC) 与版本号 */
#define FOURCC_DEMO       0x4F4D4544u  /* "DEMO" */
#define PLUGIN_VER_STR    "V0.1.0"

/* 已验证 V2.90 固件地址 */
#define VA_DRAM_SLEEP     0x0644F9BEu  /* 关机钩子 (必须第一个安装!) */
#define VA_DISP_MODE_U8   0x08AA0CA7u  /* 2 = Playback */
#define VA_UI_STATE_U16   0x08A9288Cu  /* 0x1xxx = LiveView/Q-Menu */

typedef void (*dram_sleep_fn)(void);

static const S5CoreApi *s_api        = 0;
static S5HookId         s_id_sleep   = S5_HOOK_INVALID_ID;
static dram_sleep_fn    s_next_sleep = 0;

static S5UiHandle       s_hud_id     = S5_UI_INVALID_HANDLE;
static int32_t          s_enabled    = 0;
static int32_t          s_show_hud   = 1;
static int32_t          s_level      = 50;

/* 按需挂载/卸载功能 Hook（功能关闭时 0 Hook、0 开销） */
static void sync_feature_hooks(void) {
    if (!s_api) return;
    if (s_enabled) {
        /* TODO: 若尚未挂载，在此调用 api->hook_bl / api->hook_inline */
    } else {
        /* TODO: 若已挂载，在此调用 api->hook_remove 并清空 s_next_* */
    }
    if (s_hud_id >= 0) {
        s_api->ui_set_hud_visible(s_hud_id, (s_enabled && s_show_hud) ? 1 : 0);
    }
}

/* 铁律：关机回调严禁任何 SD 卡 I/O！只做 RAM 还原 + 卸载全部 Hook */
static void demo_dram_sleep_hook(void) {
    dram_sleep_fn next = s_next_sleep;
    /* 1. 强制关闭并卸载业务 Hook / 还原直接修改的 RAM（带缓存同步） */
    s_enabled = 0;
    sync_feature_hooks();
    /* 2. 卸载关机 Hook 自身 */
    if (s_api && s_id_sleep != S5_HOOK_INVALID_ID) {
        s_api->hook_remove(s_id_sleep);
        s_id_sleep = S5_HOOK_INVALID_ID;
    }
    s_next_sleep = 0;
    /* 3. 链式交还给下一环或原厂 dram_sleep */
    if (next) next();
}

/* 控件读写回调 */
static int32_t cb_get_i32(void *ctx) { return *(int32_t *)ctx; }

static void cb_set_enabled(void *ctx, int32_t v) {
    (void)ctx;
    s_enabled = v ? 1 : 0;
    sync_feature_hooks();
    if (s_api && s_api->ui_is_open && s_api->ui_is_open()) {
        s_api->ui_toast(s_enabled ? "功能已开启" : "功能已关闭", 1200u);
    }
}

static void cb_set_hud(void *ctx, int32_t v) {
    (void)ctx;
    s_show_hud = v ? 1 : 0;
    sync_feature_hooks();
}

static void cb_set_level(void *ctx, int32_t v) {
    (void)ctx;
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    s_level = v;
}

/* ACTION 回调修改持久化变量后必须 ui_mark_cfg_dirty()！ */
static void cb_reset_default(void *ctx) {
    (void)ctx;
    s_enabled  = 0;
    s_show_hud = 1;
    s_level    = 50;
    sync_feature_hooks();
    if (s_api) {
        if (s_api->ui_mark_cfg_dirty) s_api->ui_mark_cfg_dirty();
        s_api->ui_invalidate();
        s_api->ui_toast("已恢复默认配置", 1400u);
    }
}

/* 铁律：format_val 保持严格叶子函数，不调外部辅助函数 */
static void fmt_ver_leaf(void *ctx, char *buf, uint32_t max_len) {
    static const char k_ver[] = PLUGIN_VER_STR;
    uint32_t i = 0u;
    (void)ctx;
    if (!buf || max_len == 0u) return;
    while (i + 1u < max_len && k_ver[i] != '\0') {
        buf[i] = k_ver[i];
        i++;
    }
    buf[i] = '\0';
}

/* 实机安全 HUD：过滤 Luminol 菜单/回放/原生主菜单，绘制于右下角零遮挡带 */
static void demo_hud_render(void *ctx, int32_t surf_w, int32_t surf_h) {
    (void)ctx;
    if (!s_api || !s_enabled || !s_show_hud) return;
    if (s_api->ui_is_open && s_api->ui_is_open()) return;
    if (*(const volatile uint8_t *)VA_DISP_MODE_U8 == 2u) return;
    {
        uint16_t st = *(const volatile uint16_t *)VA_UI_STATE_U16;
        if (st != 0u && (st & 0xF000u) != 0x1000u) return;
    }

    int32_t sw = (surf_w == 1024 && surf_h == 768) ? 960 : surf_w;
    int32_t sh = (surf_w == 1024 && surf_h == 768) ? 640 : surf_h;
    const char *text = "DEMO ON";
    int32_t tw = s_api->gfx_measure_text(0u, text);
    int32_t bw = tw + 16;
    int32_t bh = 26;
    int32_t bx = sw - bw - 14;
    int32_t by = sh - 166; /* 640p 下 y=474..500，避开 Q 菜单瓷砖与底部栏 */

    s_api->gfx_fill_rrect(bx, by, bw, bh, 5, 0x000000C8u);
    s_api->gfx_draw_text(bx + 8, by + 4, 0u, S5_UI_COL_WHITE, text);
}

__attribute__((section(".text.s5_plugin_init")))
int s5_plugin_init(const S5CoreApi *api) {
    if (!api || api->abi_major != S5_PLUGIN_ABI_MAJOR)
        return -1;
    s_api = api;

    /* 1. 铁律：第一条 Hook 必须是 dram_sleep 关机清理 */
    if (api->hook_inline(VA_DRAM_SLEEP, (void *)demo_dram_sleep_hook,
                         &s_id_sleep, (void **)&s_next_sleep) != S5_HOOK_OK) {
        return -2;
    }

    /* 2. 注册 HUD（默认 visible=0，必须由 sync_feature_hooks/ui_set_hud_visible 显式控制） */
    static const S5UiHudSpec hud = {
        .plugin_fourcc = FOURCC_DEMO,
        .name          = "DEMO_HUD",
        .refresh_ms    = 0u,
        .ctx           = 0,
        .on_render     = demo_hud_render,
        .on_key        = 0,
    };
    s_hud_id = api->ui_register_hud(&hud);

    /* 3. 注册菜单（L2 标题严格 3~4 汉字防截断，单页 <= 7 行） */
    S5UiHandle l1      = api->ui_add_l1_tab("示例功能", FOURCC_DEMO);
    if (l1 < 0) return -3;
    S5UiHandle l2_main = api->ui_add_l2_tab(l1, "主开关");
    S5UiHandle l2_stat = api->ui_add_l2_tab(l1, "状态页");
    if (l2_main < 0 || l2_stat < 0) return -4;

    static const S5UiItemSpec it_en = {
        .plugin_fourcc = FOURCC_DEMO, .item_id = 1u, .kind = S5_UI_TOGGLE,
        .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
        .label = "总开关",
        .ctx = &s_enabled, .get_val = cb_get_i32, .set_val = cb_set_enabled,
    };
    static const S5UiItemSpec it_hud = {
        .plugin_fourcc = FOURCC_DEMO, .item_id = 2u, .kind = S5_UI_TOGGLE,
        .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
        .label = "取景角标显示",
        .ctx = &s_show_hud, .get_val = cb_get_i32, .set_val = cb_set_hud,
    };
    static const S5UiItemSpec it_lvl = {
        .plugin_fourcc = FOURCC_DEMO, .item_id = 3u, .kind = S5_UI_INT,
        .flags = S5_UI_FLAG_PERSIST | S5_UI_FLAG_HIGHLIGHT_ON,
        .label = "强度参数",
        .int_min = 0, .int_max = 100, .int_step = 5, .int_fast_step = 20, .int_unit = "%",
        .ctx = &s_level, .get_val = cb_get_i32, .set_val = cb_set_level,
    };
    static const S5UiItemSpec it_rst = {
        .plugin_fourcc = FOURCC_DEMO, .item_id = 4u, .kind = S5_UI_ACTION,
        .label = "恢复默认配置", .on_action = cb_reset_default,
    };
    static const S5UiItemSpec it_ver = {
        .plugin_fourcc = FOURCC_DEMO, .item_id = 10u, .kind = S5_UI_INFO,
        .label = "插件版本", .format_val = fmt_ver_leaf,
    };

    if (api->ui_register_item(l2_main, &it_en)  < 0) return -5;
    if (api->ui_register_item(l2_main, &it_hud) < 0) return -6;
    if (api->ui_register_item(l2_main, &it_lvl) < 0) return -7;
    if (api->ui_register_item(l2_main, &it_rst) < 0) return -8;
    if (api->ui_register_item(l2_stat, &it_ver) < 0) return -9;

    sync_feature_hooks();
    api->log_str("[demo] init ok\n");
    return 0;
}
```

---

## 10. 交付前强制自检 Checklist

在把 `.s5p` 交付给用户或写入 SD 卡之前，Agent 必须逐项确认并向用户汇报结果：

- [ ] **命名与体积**：`plugins/<stem>.c` 符合严格 FAT32 8.3；`.s5p` payload + bss `<= 256 KiB` 且无多余大数组占用共享竞技场。
- [ ] **Gate 3 静态全绿**：Zero-FPU（或合法 `/* S5_ALLOW_NEON */`）、Zero-ARM-BLX、单函数栈 `<= 1,024 B`、零未定义外部符号。
- [ ] **关机钩子完备**：`0x0644F9BE` 是第一条安装的 Hook；关机回调零 SD I/O、还原全部 RAM 补丁（带锚点校验与 Cache 同步）、卸载全部自装 Hook 并链式调用 `next()`。
- [ ] **UI 实机可用**：L2 标题均 `<= 4` 个汉字不截断；每页 `<= 7` 行；全部 `format_val` 为叶子函数；版本号已更新并展示；`S5_UI_FLAG_PERSIST` 开机重放无误拦截；`S5_UI_ACTION` 改态已调 `ui_mark_cfg_dirty()`。
- [ ] **HUD 无穿帮**：显式调用 `ui_set_hud_visible()`；过滤 Luminol 菜单 + 回放 (`0x08AA0CA7==2`) + 原生菜单 (`(0x08A9288C & 0xF000) != 0x1000`)；坐标避开顶部栏/Q 菜单瓷砖/底部条；展示实时数据而非旧缓存。
- [ ] **仿真验证全绿**：`unicorn_verify.py --plugin <stem>.s5p` 通过；涉及固件 Hook 或直接 RAM 改写的，已用真实 `03_program.bin` (`BASE=0x06280000`) 桥接测试验证功能与恢复字节级一致。
- [ ] **部署审计全绿**：未触碰 `S5_UD_A/B.BIN` 与 `DCIM/`；`G:\MODS\LIST.TXT` 无重复或冲突旧插件；`deploy_sd.py audit --target <盘符>:\` 输出 **`PASS (FAIL=0, WARN=0)`**。
