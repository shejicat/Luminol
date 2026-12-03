# 固件路线评估：官方基座 vs 分区替换 vs 全量重写

> 决策记录，2026-12-02。基于 48 分区实包体量与本仓库已验证的工具链。
> 结论先行：**"官方固件臃肿"其实是【数据】臃肿，不是【代码】臃肿**；全量重写不可行，
> 但**"单分区替换"是真实可走的第二条路线**，且本仓库已经备好了它需要的全部工具。

---

## 一、86.1 MiB 的真实构成（48 分区实测）

| 分组 | 体量 | 内容 | 性质 |
| :--- | ---: | :--- | :--- |
| `osdover` + `osddata` | **20.5 MiB** | OSD 字体 / 多语言字库 / 字符串表 | **数据**（20_osdover 10 MiB 是实时字库，红线禁写） |
| `hm_d_nw` + `hm_d_nw_sng` | **8.0 MiB** | **CDNN 神经网络权重**：`person` / `person_face` / `animal_face` / `bird_face` / `PVANET-lite` | **训练好的模型** |
| Linux 域：`zimage`+`dtb`+`rootfs1`+`rootfs2`+`postboot1`+`wifi_info` | **20.1 MiB** | Linux 3.18 + rootfs + curl/OpenSSL/lighttpd/DLNA/Samba/Wi-Fi | **代码+系统**（网络/传图/网页服务） |
| `program` | **15.9 MiB** | μITRON RTOS：AF/AE/快门/OSD 合成/FS/USB/按键/传感器 | **代码**（相机控制面） |
| 标定与数据库：`lens_hist` `ninsho_db` `koutei_kao` `fileinfo` `history` `music` | **5.6 MiB** | 镜头历史/对焦标定/面部 DB/文件索引/曲调库 | **数据**（厂商积累） |
| `ipu_data` + `ipu_code` + `hm_c_prog` + `hr_c_prog` + `rc_code` + `nr_code` | **0.4 MiB** | ISP 图像处理固件 + AI 推理代码 + 遥控/网络中继代码（各 64 KB 级代码分区） | **代码**（真正的"算法层"） |
| 引导链 `loader1/2/3` + `zboot` + `dram_sleep` | 94 KiB | 自举、DDR 自刷新、闪存更新 | **硬件契约** |

**⇒ 34 MiB（40%）是数据，不是"臃肿的代码"**：
字体你自己写不会更好，神经网络权重你要自己训练，镜头标定库只能采不能写。
真正"自己写才有意义"的代码 ≈ 36 MiB，其中 RTOS 15.9 MiB + Linux 域 20.1 MiB + 各 `_code` 0.4 MiB。

---

## 二、三条路线的可行性

### Route B：全量重写固件 —— **不可行**
必须自己重建的东西没有替代来源：
- **ISP 固件**（`ipu_code` 64 KB）：降噪/白平衡/色彩矩阵/JPEG 编码都在这颗独立 IPU 上跑；
- **标定库**（`lens_hist` / `ninsho_db` / `koutei_kao`）：没有它就没有 AF、没有画质；
- **引导链**（DDR 自刷新、NAND/eMMC 驱动、USB 服务模式 04DA:2370 协议）：PC 工具链全依赖它；
- **传感器/镜头驱动**：官方私有。
→ 代价是"从零造一台相机"，年/人月级，且失败即变砖。

### Route C：单分区替换 —— **真实可行的第二条路线**
分区是 **48 项独立可加载单元**（表项：name/off/size/iv/sha256，见
`tools/pack_from_safe_updater.mjs` 的 `parseEntry`）。用你自己的代码替换其中一项，
其余 47 项保持官方 0 字节差异。

| 维度 | 现状 | Route C 需要补的 |
| :--- | :--- | :--- |
| 打包器 | 只开放 `[3]program` / `[7]postboot3` / `[20]osdover` | 扩展为"替换任意分区"（表结构已支持，只需放开 + 重算表项 sha256/size） |
| 签名 | 官方 ECDSA 验签 | 已有 RAM 验签开关方案（`0x8631801A`，见 S5UpdateBypass 流程） |
| 安全闸门 | `0x070F8000` 5,224 B Safe-To-Flash v2.1 + `--strict` 校验 | **已在仓库里，`--strict` 强制校验，失败即删临时输出** ✓ |
| 分区差异审计 | 47/48 分区 0 字节差异 | 替换目标分区的差异会被显式列出 ✓ |
| 救援 | 通道 4 早启动盲刷（`MC801.upd`） | 已验证不碰官方更新链 ✓ |
| 分阶段上线 | 先刷底座 → 再逐项加量 | 已有作业流程 ✓ |

**⇒ 代价与边界**：Route C **必须写 NAND**（与插件迭代的"零 NAND 写入"不同级），
失败就可能变砖，但**只影响被替换的那一个分区**，其余 47 项 + 引导链 + IPU + 标定都还是官方的。

**最佳首发候选（按风险从低到高）**：
1. `08_postboot4`（131 KB 纯数据表，头部 `LOAD` + 偏移表）—— 无代码，替换风险最低，用来验证打包/刷写/救援全链路；
2. `09_postboot5`（917 KB NetMW）—— **网络中间件**。替换它 = "机身联网下载/协议栈"完全变成你自己的代码，
   而 RTOS 侧一行不动（RTOS↔NetMW 是 NLW 通道，见 [`plugins/LSTORE_README.md`](../plugins/LSTORE_README.md)）；
3. `rc_code` / `nr_code` / `hm_c_prog` / `hr_c_prog`（各 64 KB 代码）—— 小而独立，适合做"算法层自研"的落点。

### Route E：算法自研、硬件层借用官方 —— **当前架构已覆盖 90%**
"借鉴官方算法逻辑、其余自己写"的正确形态在当前仓库里已经成立：
- **官方 IPU + 标定 = 硬件/画质层**（不动）
- **你的插件 = 算法层**（`lut17` 已在 CDU JPEG 链路上改像素；`spktr` 分支已在写 EXIF + 全流程色彩）
- 中间靠 **hook 交换数据**：CDU 编码前取 YUV、算完写回。

**当前架构的边界**（也正是 Route C 的增量价值）：
| 想做的事 | 现有架构 | 需要什么 |
| :--- | :--- | :--- |
| 新的成像算法 / 风格 | ✅ 插件 hook 即可 | — |
| 自定义菜单 / 拍摄流程 / AF 策略 | ❌ 只能加页，不能改官方行为 | Route C（改 `program` 分区） |
| 自己的网络服务 / App 生态 | ⚠️ 只能调官方 API（逆向而来） | Route C（改 Linux 域或 NetMW） |
| 完全掌控 AF/AE/传感器 | ❌ | 官方无替代品，成本极高 |

---

## 三、建议路线（风险 × 收益）

```
现在          保持 Route A（官方基座 + SD 自定义程序）——零 NAND 风险、迭代最快、功能完整
  │
  ├─ 若诉求是「成像算法」      → 留在 Route A，插件自研（spktr 路线），不必动固件
  ├─ 若诉求是「自己的网络/服务生态」→ Route C 的 09_postboot5 替换（顺带让"机身直连"变成你的代码）
  └─ 若诉求是「改相机的交互行为」  → Route C 的 program 分区替换（风险最高，最后做）
```
**推荐顺序**：先用 `08_postboot4` 走一遍"替换分区 → 刷机 → 验证 → 救援演练"的全链路（低风险、可回滚），
把 NAND 刷写与救援流程练熟，再动真正有价值的分区。
在此之前，**Route A 的一切资产（Core、插件、商店、验证门禁）都继续复用**——它们不与 Route C 冲突。

---

## 四、事实来源
- 分区体量：`build/safe_updater_unpacked/component_table_48.bin`（48 × 92 B 表，name/off/size/iv/sha256）
- 分区内容：`build/recon/*.bin`（用 `pack_from_safe_updater.mjs --unpack --indices` 解出的明文）
- 网络链证据：[`plugins/LSTORE_README.md`](../plugins/LSTORE_README.md)
- 打包/闸门能力：`tools/pack_from_safe_updater.mjs`、`safe-updater/tools/verify_s5_v29_flash_safety.mjs --strict`
