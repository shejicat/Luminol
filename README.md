# Luminol (shejicat Fork) — 松下 LUMIX DC-S5 扩展固件与热插拔插件套件

> 本仓库是 **[LumiMod/Luminol](https://github.com/LumiMod/Luminol)** 的深度定制维护分支（已同步上游至 `050b66a`），在完整继承上游防变砖底座、链式 Hook 引擎、16 MiB 托管 DRAM 堆、97 键统一按键服务与照片处理管线的基础上，持续围绕**视频实拍工作流、格式转换、机内插件管理与日常交互体验**做了大量实机验证的专属增强。

**Luminol** 是为 **Panasonic LUMIX DC-S5（含 DC-S5D，官方固件 V2.90）** 打造的模块化扩展固件套件。你只需刷入一次轻量级防变砖底座，之后所有功能都运行在 **SD 卡上的独立 `.s5p` 插件** 中——日常增删功能或升级无需再次刷机，**拔掉 SD 卡立即 100% 回到纯净原厂系统**。

---

## ✨ 本 Fork 核心差异与专属增强（vs 上游原版）

| 差异维度 | 上游原版（`LumiMod/Luminol`） | 本 Fork（`shejicat/Luminol`）实机增强 |
| :--- | :--- | :--- |
| **视频增强 + 低码率 (`v_patch` V2.2.6)** | 64 项大菜单 + `250M/265M` VBV2 提速路线，不含低码率压缩与实时 Q 菜单角标 | **15 槽位自由勾选排序 + 内置 MP4/6K Lite 低码率融合版**：6 个原厂 10-bit 档位也可取消腾槽、自动高→低排序与一键恢复默认；低码率按需三表联动（关闭时 0 编码器 Hook，4K/C4K/4K-A/5.4K/5.9K/6K 4:2:0 省空间，10-bit 4:2:2 与 1080p 原厂不动）；右下角零遮挡胶囊（`y=492..518`）支持取景与 **4×3 Tile Q 菜单（`0x70C5`）**、跟随 `DISP.` 键显隐、拍照档自动隐藏（详见 [`VPATCH_MP4L_README.md`](plugins/VPATCH_MP4L_README.md)） |
| **格式工厂后台转换 (`fmtfac`)** | 无此插件 | **本 Fork 专属**：机内后台完成 **HSP → HEIF**、**RW2 → S5M2 兼容**、**视频转实况照片（Live Photo）** 与图片工坊合成，支持菜单内嵌进度/预览 HUD（详见 [`FMTFAC_README.md`](plugins/FMTFAC_README.md)） |
| **LUT 直出与交互体验 (`lut17`)** | 实时预览默认关闭，快捷切 LUT 不联动预览；左下角标压麦克风图标且视频档仍显示 | **实机体验深度打磨**：快捷选择器（`AF ON` / 自定义键）切 LUT **自动激活实时 3D-LUT 预览**（新装默认开）；左下角标上移至 `y=472..502` 避让麦克风电平图标并**绑定 `DISP.` 键显隐**；**视频模式全隔离**（视频档与录像中自动关闭 LUT 预览并刷脏还原原厂硬件槽、隐藏角标并完全放行 Fn 快捷键回归原厂） |
| **机内「插件列表」一键启停** | 需拔卡手工编辑 `MODS\LIST.TXT` | **本 Fork 专属 Core 能力**：开机自动扫描 `MODS\*.s5p`，在 **「全局设置 → 插件列表」** 直接查看状态并一键启用/停用，内置 16 插件上限校验、`lut17`↔`spktr` / `v_patch`↔`mp4l` 互斥拦截与 `LIST.BAK` 备份回读校验 |
| **插件停用保配置 & 容量扩容** | 开机自动 `s5_kv_prune_disabled()` 物理擦除停用插件 KV；UI 上限 `224` 项 | **非破坏性启停**：移除开机自动擦除，停用插件重启后再启用 **100% 保留原用户配置**；KV 池扩至 **`24 模块 / 256 条目`**，Core UI 扩至 **`80 页 / 384 条目`** |
| **云端构建与免拔卡增量更新 (OTA 阶段 1)** | 需本地编完手动拷卡或手工调用 `s5_dev.py` | 新增 GitHub Actions `OTA Auto-Build`（自动发布 `ota-latest` + `ota_manifest.json`）与 `tools/ota_sync.py` / `tools/ota_update.bat`，USB-C `PC (Tether)` 按 CRC32 增量推送 + SHA-256 双验 + 活跃插件 RAM 热重载 |
| **UI 设计规范与无 QEMU 离线仿真工具链** | 主要依赖 Linux/QEMU 验证 | 新增 [`UI_UX_DESIGN_SPEC.md`](docs/UI_UX_DESIGN_SPEC.md)、[`AGENT_PLUGIN_DEV_GUIDE.md`](docs/AGENT_PLUGIN_DEV_GUIDE.md)、单插件秒级构建 `tools/build_one_plugin.py` 与离线 ARMv7 动态验证框架 `tools/unicorn_verify.py` |

---

## 核心功能与内置插件一览

| 功能模块 | 带来的机身体验 | 默认 / 推荐 |
| :--- | :--- | :---: |
| **视频全能解锁 + MP4/6K Lite (`v_patch` V2.2.6)** | **15 槽位自由勾选排序**（涵盖 6K/5.9K/5.4K Open Gate、6 组 400M ALL-I、升格、4K-A 与 6 个可替换原厂 10-bit 档位）+ 解除录制时长限制 + **按需三表联动低码率压缩**（支持 4K/C4K/4K-A/5.4K/5.9K/6K 4:2:0）+ 取景/Q 菜单共享零遮挡角标（跟随 `DISP.` 键显隐、仅视频档显示）与 `VPAT.LOG` 诊断轨迹 | 默认开启 |
| **实时 3D LUT 直出与监看 (`lut17`)** | 直接放置 `.S5L` / `.VLT` / `.CUB`（exFAT 支持 `.CUBE`）于 `LUT\` 目录，支持 **17³ / 33³ 机内直出 JPEG**（3 核 SMP + 交错 NEON，24MP 约 450 ms/张）、快捷选择器即时预览、左下角标避让麦克风并随 `DISP.` 键显隐、**视频档自动退出预览/角标/快捷键**、EXIF 写入与复古石英日期水印 | 默认开启 |
| **格式工厂后台转换 (`fmtfac`)** | 本 Fork 专属：支持 HSP→HEIF、RW2→S5M2、视频转实况照片（Live Photo）与图片工坊合成，零阻塞后台处理并带菜单内进度/预览展示（详见 [`FMTFAC_README.md`](plugins/FMTFAC_README.md)） | 可选开启 |
| **自定义机身提示音与对焦静音 (`sfx`)** | 管理全部 28 个机身提示音槽位：一键安全关闭对焦音，或放自定义 48 kHz `.WAV` 替换开关机/菜单提示音（接入 16 MiB 官方动态 DRAM 堆，设置断电持久保存） | 可选开启 |
| **闪光灯四合一优化 (`flash`)** | 缩短外接闪光灯 TTL 快门时滞、解除挂灯 60fps 锁频（支持 120Hz）、修复 M 档机械高速连拍锁速、支持 Fn2 环境光实时预览与机内曝光参数调校（详见 [`FLASH_PLUGIN_GUIDE.md`](docs/FLASH_PLUGIN_GUIDE.md)） | 可选开启 |
| **官方菜单自定义壁纸 (`menu_bg`)** | 为官方松下深色菜单注入 `960×640` 自定义壁纸（[`tools/make_bg.py`](tools/make_bg.py) 转换 `.S5B` 放入 `BG\`），支持半透明磨砂斑马纹条目与 LiveView 零功耗自动停用 | 可选开启 |
| **硬件波形图与矢量示波器 (`wfm`)** | 直驱 Venus Engine 内置硬件示波器（`AVIO_SetWfm`，零 CPU 像素开销），支持亮度波形图 / 矢量示波器、小/中/大尺寸、硬件透明度、四角停靠、LCD/EVF 自适应与可选外部 IRE 刻度框 | 可选开启 |
| **录制监控 HUD / 手动双原生 ISO (`cinhud` / `dualiso`)** | `cinhud` 提供录制红框、多画幅辅助线（含 3:2 Open Gate 自适应）与 NTC 温度/计时状态栏；`dualiso` 基于 32-bit 原子 CAS 在机内手动锁定双原生 ISO 档位 | 可选开启 |
| **SpektraFilm 物理胶片模拟 (`spktr`) [Beta]** | 81 波长全光谱物理胶片/放大机/相纸/扫描仪引擎（20 款胶卷 × 8 款相纸、10-bit HLG `.HSP` 管线与 9³ 实时监看）；与 `lut17` 互斥，需配合 [`tools/pack_spektra.py`](tools/pack_spektra.py) 生成的 `A:\SPK\` 资产包 | 可选开启（Beta） |
| **独立 MP4 Lite 参考 (`mp4l`)** | 纯低码率独立参考实现（**已整合进 `v_patch.s5p`，切勿与 `v_patch.s5p` 同时启用**） | 仅作参考 |
| **LidarEye (`lidareye`) [不稳定测试版]** | 绕过 `09_postboot5` 中 S5D 专属 USB-C PTP 对焦门禁，可选零改 `eep_fix` 伪装为 `DC-S5D` 接入 DJI LiDAR（目前仅 QEMU 验证） | 可选开启（实验） |
| **原生风格中文菜单 & 机内插件管理 (`Luminol`)** | 在机身 **「设置（扳手）→ 其他 → `Luminol`」** 打开全中文控制面板，复用原生矢量字库，内置 **全局设置 → 插件列表 / 配置管理 / 按键映射** | 内置 |

---

## 相机用户快速上手

### 1. 适用机型与准备
- **适用设备**：Panasonic LUMIX DC-S5 / DC-S5D（官方 V2.90 固件）。
- **必备物品**：满电原厂电池（电量 `>= 80%`）、SD 卡（FAT32 或 exFAT）、USB 数据线（首次解锁底座或 USB-C 增量更新需要）。

### 2. 新机首次安装（仅需一次）
首次从官方 V2.90 安装底座固件前，工具会强制先备份你的 **机身唯一出厂校准数据（EEPROM）**，并通过安全校验与纯内存解锁引导你从相机官方菜单完成刷入。

👉 **完整图文步骤、备份命令与应急救砖请直接阅读：[`新机部署与应急救砖指南`](docs/NEW_CAMERA_DEPLOY_GUIDE.md)**

### 3. 日常使用、机内开关插件与热更新
- **打开菜单**：插好配完的 SD 卡开机，进入 **MENU → 设置（扳手图标）→ 其他 → `Luminol`**。
- **机内一键启停插件（免拔卡编辑）**：进入 **`Luminol → 全局设置 → 插件列表`**，选中任意 `.s5p` 按 `SET` 即可一键启用或停用并自动备份/校验 `LIST.TXT`，重启生效；**临时停用插件不会丢失其已保存的用户设置**，重新启用即刻恢复。
- **导入自定义 LUT / 提示音**：
  - 直接将 `.S5L` / `.VLT` / `.CUB`（exFAT 支持 `.CUBE`）或用 [`tools/bake_s5l.py`](tools/bake_s5l.py) 烘焙好的 `.S5L` 放入 SD 卡 `LUT\` 目录即可；
  - 开启 `sfx` 后可将 16-bit 48 kHz `.WAV` 命名为 `00.WAV`～`27.WAV` 放入 SD 卡 `SFX\` 目录。
- **两种日常更新方式（无需重刷机身固件）**：
  1. **USB-C 免拔卡增量更新（推荐）**：相机设 `USB 模式 = PC (Tether)` 连接电脑，运行：
     ```powershell
     # 自动从本 Fork 的 ota-latest 拉取并按 CRC32 增量推送，校验通过后支持活跃插件 RAM 热重载
     python tools/ota_sync.py update
     # Windows 用户也可直接双击运行 tools/ota_update.bat
     ```
  2. **读卡器同步 SD 卡**（保留现有 `LIST.TXT`、照片、LUT 与 KV 用户配置）：
     ```bash
     python3 tools/deploy_sd.py sync-mods --target /path/to/sd_card
     python3 tools/deploy_sd.py audit --target /path/to/sd_card
     ```
- **一键恢复原厂**：
  - 临时恢复：直接拔掉含插件的 SD 卡（或重命名 `S5_DK.BIN`），重启即 100% 原厂；
  - 彻底刷回官方 V2.90：底座刷完后机身显示 `Ver.2.0`，直接把官方 `S5___V29.bin` 放入 SD 卡按常规菜单更新即可一键刷回。

---

## 安全保护与两条使用须知

Luminol 在 PC 端与相机机内均内置了 **Safe-Updater 防变砖硬门禁**，严格锁定引导链、外部充电芯片与全部出厂校准分区，同时完整保留相机底层的离线救砖通道（详见 [`safe-updater/README.md`](safe-updater/README.md)）。

使用前请牢记两条铁律：
1. **保持 SD 卡短文件名**：相机对 `<= 32 GB` 的 FAT32 存储卡仅支持传统 8.3 短文件名（主名 `<= 8` 字符、后缀 `<= 3` 字符、仅英文数字与下划线，如 `S5_DK.BIN`、`MY_LUT.S5L`）。
2. **严禁放入 `MC801e.upd`**：切勿在任何 SD 卡根目录放置名为 `MC801e.upd` 的文件；通道 4 离线救砖仅使用 `MC801.upd` 且必须使用满电原厂电池。

---

## 面向开发者与 AI Agent

如果你想编写自定义 `.s5p` 插件、修改核心运行时与 UI 框架、运行本地 Unicorn / QEMU 仿真测试，或查阅 DC-S5 硬件/固件底层逆向资料，请移步开发者文档体系（采用单一权威源架构，**按需只读对应 1 篇**）：

- **🚀 开发者与 AI Agent 统一入口（推荐先读）**：[`AGENTS.md`](AGENTS.md) — 仓库目录、三层架构、内存简表、红线规则、构建与测试门禁命令
- **🤖 本机插件开发权威指南（AI Agent 交接版）**：[`docs/AGENT_PLUGIN_DEV_GUIDE.md`](docs/AGENT_PLUGIN_DEV_GUIDE.md) — 工具链路径、S5P1 ABI 门禁、关机清理与按需 Hook 铁律、里程碑版本号规范、已验证 V2.90 地址、标准脚手架与自检清单
- **🎨 插件 UI 视觉与相机交互设计规范**：[`docs/UI_UX_DESIGN_SPEC.md`](docs/UI_UX_DESIGN_SPEC.md) — 松下原厂统一调色板与几何符号体系、`key_register_action` 按键零冲突、六场景显隐矩阵（含 Tile Q 菜单 `0x70C5` 与 `DISP.` `0x08CC54C1`）、`960×640` 零遮挡安全区地图与拍照/视频模式隔离标准
- **🤝 贡献者指南与 PR 规范**：[`CONTRIBUTING.md`](CONTRIBUTING.md) — 硬件安全准则、代码与 PR 规范、UI 美观度与易用性、内存防泄漏与 L0–L3 自测清单
- **🔌 写一个新插件（新手实战）**：[`docs/PLUGIN_LIFECYCLE_GUIDE.md`](docs/PLUGIN_LIFECYCLE_GUIDE.md) — 零字体依赖编译环境、插件完整模板、UI/弹窗/KV API、SD 目录与错误码
- **⚡ USB-C PTP 零拔卡热加载与实时调试（DevLink）**：[`docs/DEVLINK_USB_PTP.md`](docs/DEVLINK_USB_PTP.md) — `PC (Tether)` 联机配置、Linux udev 免 `sudo` 规则、`s5_dev.py` 命令速查与 `0x9D01..0x9D0B` 协议规范
- **🛠️ 核心工程、铁律与领域剧本**：[`docs/DEVKIT_ENGINEERING_GUIDE.md`](docs/DEVKIT_ENGINEERING_GUIDE.md) — 权威内存地图、硬件铁律、Hook/OpenVG/FDL/关机生命周期、非破坏性 KV 持久化与视频/LUT/CDU/NEON 实战
- **🧭 固件路线评估（官方基座 / 分区替换 / 全量重写）**：[`docs/FIRMWARE_ROUTES.md`](docs/FIRMWARE_ROUTES.md) — 48 分区实测体量、三条路线的成本与风险、推荐顺序
- **📸 照片处理管线与公共 SDK 指南**：[`docs/PHOTO_PIPELINE_GUIDE.md`](docs/PHOTO_PIPELINE_GUIDE.md) — Still DAG 串行化、CDU 8 槽 LRU 精确一次切片、Live View/回放 AVIO 状态机与 3 核 SMP 零开销 SDK 规范
- **🎬 6K Open Gate 与 400M ALL-I 视频解锁踩坑总录**：[`docs/VPATCH_OPENGATE_PITFALLS.md`](docs/VPATCH_OPENGATE_PITFALLS.md) — 原地直接写内存架构、实机踩坑根因、4K ALL-I vs 6K HEVC 编码器/VCL 池对比与开发红线
- **💡 闪光灯四合一优化插件官方指南**：[`docs/FLASH_PLUGIN_GUIDE.md`](docs/FLASH_PLUGIN_GUIDE.md) — `flash.s5p` 解耦开关、EVF 120Hz、TTL 高速连拍与参数调校说明
- **📐 ABI 线格式与系统接口参考**：[`FIRMWARE_FEATURES.md`](FIRMWARE_FEATURES.md) — `S5DK`/`S5P1` 二进制头、`S5CoreApi` 全量 vtable、状态/错误码与内置插件规格
- **🧪 自动化测试与双层 QEMU 仿真**：[`docs/TESTING_AND_QEMU_GUIDE.md`](docs/TESTING_AND_QEMU_GUIDE.md) · [`qemu/README.md`](qemu/README.md) — L0–L3 验证金字塔、14 大 QEMU 套件与 `pvc03v` 全启动链模型
- **🔬 硬件架构与原生固件符号字典**：[`docs/S5_HARDWARE_AND_FIRMWARE_ARCH.md`](docs/S5_HARDWARE_AND_FIRMWARE_ARCH.md) — SoC、MMU、MMIO、UPD-v2 48 分区、启动链与已核验固件地址
- **🛡️ 防变砖安全规范（Safe-Updater v2.1）**：[`safe-updater/docs/SPEC.md`](safe-updater/docs/SPEC.md) — 23 硬锁分区、48 核心保护区与机内硬门禁实现细节

### 本 Fork 专属插件文档（位于 `plugins/` 目录）

- **🎬 视频全能解锁 + MP4/6K Lite 低码率（`v_patch.s5p` / `mp4l.s5p`）**：[`plugins/VPATCH_MP4L_README.md`](plugins/VPATCH_MP4L_README.md) — 15 槽位自由定制解锁、按需三表同步低码率 Hook、固件取证与实机红线
- **🎞️ 格式工厂后台转换（`fmtfac.s5p`）**：[`plugins/FMTFAC_README.md`](plugins/FMTFAC_README.md) — HSP→HEIF、RW2→S5M2、实况工坊与后台转换说明

---

> **致谢与免责声明**：本 Fork 基于 [LumiMod/Luminol](https://github.com/LumiMod/Luminol) 持续演进。本项目仅供个人学习、硬件研究与合法设备定制。尽管内置多层静态审计、机内硬门禁与离线救砖通道，刷写固件仍存在固有风险，请务必使用满电原厂电池并在操作前完成 EEPROM 备份。
