# 视频全能解锁 + MP4 Lite 低码率插件说明与技术取证（`v_patch.c` / `mp4l.c`）

> **当前生产状态（2026-12-03 实机验证）**
> - 原独立开发的 **`mp4l.c`（MP4 Lite 低码率编码器 Hook）已完整合并进主视频插件 [`plugins/v_patch.c`](v_patch.c)（V2.2.0）**，`out/mods/v_patch.s5p` 已实机部署并通过 `deploy_sd.py audit PASS (FAIL=0, WARN=0)`。
> - 部署合并后的 `v_patch.s5p` 时，**务必从 SD 卡 `MODS/LIST.TXT` 中移除旧 `mp4l.s5p`**，避免对 `0x065AF25C / 0x065A6742 / 0x065A3D40` 双重挂钩。
> - 原 [`plugins/mp4l.c`](mp4l.c) 源码暂留仓库作为独立单功能参考实现（方便未来按需拆 PR）。

---

## 第一部分：`v_patch.c` V2.2.0 合并版能力总览

### 1.1 两大子系统融合

1. **可定制 15 槽位视频规格解锁（原地修改 4 份联动菜单表）**：
   - 支持自由勾选解锁档位与替换原厂非必要槽位（共 15 个可配槽位，内置「一键恢复默认槽位」，默认对齐上游 Luminol 配置）。
   - 自动按「**高分辨率 → 低分辨率、高码率 → 低码率、高帧率 → 低帧率**」排序，方便实机盲选。
   - 支持已验证档位（参考 `rileydeacon/s5-unlocker`）与标注「实验性」的扩展档位，含 6K/5.9K/5.4K OpenGate（NTSC 精确 `0x00ED/0x00F0/0x00F1/0x00F4`）、400M ALL-I、47.95p 升格、4K-A (`3328×2496`) 等。
   - 同步修正隐藏 MOV 格式跳转表 `0x067E6DD8 + (qid - 2) * 4`（`0x03FA → 0x03FC`，避免录出被回退为 1080p）。
2. **统一低码率开关（MP4 Lite：4K + 5K/6K 全覆盖）**：
   - 单一总开关 + 目标码率挡位，按当前拍摄分辨率自动生效（支持 **4K / C4K / 4K-A 3328×2496** 以及 **5.4K / 5.9K / 6K HEVC 4:2:0**）。
   - **按需动态挂钩**：低码率开关关闭时零编码器 Hook；开启后同步挂载三张联动码控表（`0x065AF25C` / `0x065A6742` / `0x065A3D40`），避免早期 V0.2.0 单改 `RCP.w[6]` 导致的 `Max < Avg` 录制死机。
   - 严格守卫 `profile_id < 0x2000`（仅作用于 4:2:0 H.264/HEVC，10-bit 4:2:2 H.264 MOV 原样透传）。
   - 实机零遮挡右下角实时 HUD 角标（`y = sh - 166`）：直读实时 QID 与 `0x08AA45E0`，自动在回放（`0x08AA0CA7 == 2`）、原生主菜单（`(0x08A9288C & 0xF000) != 0x1000`）与 Luminol 菜单中隐藏。

### 1.2 UI 布局（全部遵守 3~4 字 L2 栏宽防截断规范）

- L1 一级菜单：`视频增强`
- L2 二级子页：`低码率` / `高分OG` / `ALL-I` / `升格档` / `4K-A` / `原厂档` / `状态页`
- 每个槽位页第 0 行均显示实时 `已用槽位: X / 15` 计数器；状态页显示版本号、当前实时 QID/码率与一键恢复默认。

---

## 第二部分：MP4 Lite 固件取证与可行性结论（V2.90 永久存档）

> **取证环境**：`MC801` V2.90 官方固件解包（`03_program.bin` @ `0x06280000`、`05_postboot1.bin`、`07_postboot3.bin`），`capstone 5.0.7` 反汇编 + 实机探针 `MP4L.LOG` 校验。
> **可复跑取证脚本**：`tools/scan_fw_tokens.py`、`tools/dump_fw_strings.py`、`tools/find_profile_refs.py`、`tools/disasm_thumb.py`、`tools/resolve_rcp_table.py`、`tools/enum_rcp_table.py`。

### 2.1 核心工程结论

| 命题 | 结论 | 说明 |
| :--- | :--- | :--- |
| 原生 MP4 容器封装 | **机内已完整具备** | `07_postboot3` 内含完整 ISO-BMFF muxer（`ftyp/mp42/avc1/hvc1/qt  /pana` @ `0x0771D21C`、`stts/stsc/stco/co64/stsz/ctts` @ `0x07717D60`、`StcMovEncController` @ `0x0787xxxx`） |
| 降低现有 4K/5K/6K 档位码率（Lite 体积） | **已实现并实机验证** | 三表同步缩放（`0x065AF25C` + `0x065A6742` + `0x065A3D40`），32B 对齐轮转副本 + `dcache_clean`，零重编码、零写固件 |
| 4K 现有描述符表是否存在 32M/50M 条目 | **不存在** | 档位名池（`0x07686D00`）虽有 `MP4_3840x2160_*_IPPP_32M/50M` 字符串，但 RCP 描述符表（`0x06A028F8`）里 4K 仅有 `100M` 和 `72M` 两族，因此必须通过编码器 Hook 动态覆盖副本码控参数 |
| 插件自写 MP4 封装器/转码 | **不可行且不必要** | 违背 Zero-FPU/栈/硬件编码器独占约束 |

### 2.2 编码器三表同步缩放机制（已核实地址，全部在 49 红线外）

1. **`0x065AF25C`（RCP 描述符选择器）**：
   - 首条指令 `cmp.w r0, #0x1000`（4B 安全序言，可直接 `hook_inline`）。
   - 返回静态只读表 `0x06A028F8 + index * 0x74`（每项 `116 B`），**严禁原地覆写**，必须复制到 32B 对齐轮转 `.bss` 槽中修改后 `dcache_clean` 返回。
   - 关键字段偏移：
     - `+0x18` (`w[6]`)：MaxBitrate (bit/s)
     - `+0x1C` (`w[7]`)：HEVC / CPB 参数（需同步缩放）
     - `+0x20` (`w[8]`)：宽（如 `3840 / 4096 / 3328 / 5376 / 5888 / 5952`）
     - `+0x24` (`w[9]`)：高（如 `2160 / 2496 / 3584 / 3312 / 3968`）
     - `+0x28` (`w[10]`)：档位/周期码（`2 / 6 / 9` 等）
     - `+0x48` (`w[18]`)：AveBitrate（**必须与 `w[6]` 同步缩放，否则 `Max < Avg` 瞬间死机**！）
2. **`0x065A6742`（`rc12` 12 B 硬件码控窗口 `{max_kbps, avg_kbps, flags}`）**：
   - 首条指令 `cmp.w r0, #0x1000`，同步按目标比例缩放 `max_kbps` / `avg_kbps`（仅限 `profile_id < 0x2000`）。
3. **`0x065A3D40`（`rc74c` H.264 码控表）**：
   - 首条指令 `cmp.w r0, #0x1000`，针对 `profile_id < 0x1000`（H.264 4:2:0，如 MP4 4K 8-bit）同步缩放，彻底修复早期版本部分 4K H.264 档位降码率不生效或异常的问题。

### 2.3 实机 9/9 描述符表校验记录（`MP4L.LOG` 采集）

全部满足 `(desc - 0x06A028F8) % 0x74 == 0`：

| `profile_id` | 描述符 VA | 表内索引 | 原码率 | 宽×高 | 周期码 |
| ---: | :--- | ---: | ---: | :--- | ---: |
| `0x00001009` | `0x06A07AFC` | +181 | 72 M | 3840×2160 | 6 |
| `0x00001007` | `0x06A07A14` | +179 | 200 M | 5120×2880 | 6 |
| `0x00000031` | `0x06A018A8` | −36 | 100 M | 3840×2160 | 9 |
| `0x0000100B` | `0x06A07BE4` | +183 | 72 M | 3840×2160 | 9 |
| `0x00000044` | `0x06A01DA4` | −25 | 28 M | 1920×1088 | 2 |
| `0x0000005A` | `0x06A02314` | −13 | 21 M | 1920×1088 | 6 |
| `0x00000121` | `0x06A05974` | +107 | 24 M | 1920×1088 | 9 |
| `0x00000020` | `0x06A011DC` | −51 | 100 M | 3840×2160 | 6 |
| `0x00001066` | `0x06A09374` | +235 | 100 M | 3840×2160 | 2 |

### 2.4 绝对红线（视频/码率相关二次开发必读）

1. **严禁单改 `RCP.w[6]`**：必须三表（`0x065AF25C` / `0x065A6742` / `0x065A3D40`）同步缩放。
2. **严禁对 `profile_id >= 0x2000`（10-bit 4:2:2 H.264 MOV）套用 4:2:0 缩放**。
3. **严禁提高 6K / 5.9K 码率上限超过原厂 200 Mbps**（`w[0] = 91 MiB` VCL 缓冲池硬天花板，勿禁 `w[17]` 或动 `0x0656DDAA` / `0x07863E8E`）。
4. **严禁跨频段混入 PAL/NTSC QID**：NTSC 必须使用 `0x00F0` (5.4K 29.97p) / `0x00F4` (5.9K 29.97p)，绝不能把 PAL `0x00EF` / `0x00F3` 写入 NTSC 表。
5. **严禁重定向菜单表指针或扩表到 `.bss`**：仅允许在原生 G1/G2/G3/G4 四表原地修改，保持 `(qid, qid|0x8000)` 配对、`0x00CE` 锚点固定在槽 `[14]` 及 `0x00BE` 回退档存在，关机前按锚点校验完整还原。

---

## 第三部分：构建与部署速查

```powershell
$PY = "D:\lumix\S5mod\Luminol\.venv\Scripts\python.exe"

# 1. 单编 + Gate 3 静态审计
& $PY d:\lumix\S5mod\Luminol\tools\build_one_plugin.py v_patch

# 2. Unicorn 离线 ARMv7 动态审计
& $PY d:\lumix\S5mod\Luminol\tools\unicorn_verify.py --plugin v_patch.s5p

# 3. 安全同步到 SD 卡 (确保 G:\MODS\LIST.TXT 不再包含 mp4l.s5p!)
Copy-Item -Force d:\lumix\S5mod\Luminol\out\mods\v_patch.s5p G:\MODS\v_patch.s5p
& $PY d:\lumix\S5mod\Luminol\tools\deploy_sd.py audit --target G:\
```

> 更多通用插件开发规范、HUD 状态过滤与避坑指南见 [`docs/AGENT_PLUGIN_DEV_GUIDE.md`](../docs/AGENT_PLUGIN_DEV_GUIDE.md)。
