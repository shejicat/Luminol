# Luminol 插件商店（`lstore.s5p` + `tools/lstore.py`）与机身联网下载侦察

> **源码与配套文件**
> - 机身端插件：[`plugins/lstore.c`](lstore.c) → `out/mods/lstore.s5p`
> - PC 端命令行客户端：[`tools/lstore.py`](../tools/lstore.py)（仅标准库）、[`tools/lstore_refresh.py`](../tools/lstore_refresh.py)
> - Host 单测：[`tests/lstore_host_test.c`](../tests/lstore_host_test.c)
> - 目录真源：[`store/catalog.json`](../store/catalog.json)

---

## 第一部分：插件商店架构与使用指南

### 1.1 整体架构（PC 端下载 + 机身端浏览/冲突检测/安全装卸）

在固件下载原语正式绑定到 `api->net_download_start`（ABI v2.2 可选槽位）之前，下载由 PC 侧完成，机身侧负责分类浏览、详情查看、3 段竞技场冲突预检与带备份回滚的 `LIST.TXT` 装卸：

```text
公网/局域网商店站 (静态)           PC 端 lstore.py                     SD 卡                机身
https://<site>/catalog.json  →  search / show / install  →  A:\PKGS\<stem>.s5p   →  Luminol 菜单
                                  sha256+crc32+S5P1 校验      A:\PKGS\CATALOG.TXT     设置→其他→Luminol→插件商店
                                  3 段竞技场冲突预检            A:\MODS\<stem>.s5p      分类浏览/详情/冲突/装卸
                                  LIST.TXT 改写(保留注释)      A:\MODS\LIST.TXT       (写前备份 LIST.BAK+回读+回滚)
```

### 1.2 PC 端客户端常用命令（`tools/lstore.py`）

```powershell
$py = "D:\lumix\S5mod\Luminol\.venv\Scripts\python.exe"
$ls = "D:\lumix\S5mod\Luminol\tools\lstore.py"

& $py $ls --catalog-url https://<site>/catalog.json search                          # 在线浏览 (可 --category / --text)
& $py $ls --catalog-url https://<site>/catalog.json show lut17                      # 插件详情 (版本/大小/竞技场/校验/标签/互斥)
& $py $ls --catalog-url https://<site>/catalog.json install neontst --target G:\    # 下载 + 校验 + 冲突检测 + 安装
& $py $ls --catalog-url https://<site>/catalog.json conflicts --target G:\          # 全量冲突报告
& $py $ls list --target G:\                                                         # 查看卡上已装/已启用及竞技场占用
& $py $ls uninstall sfx --target G:\                                                # 仅从 LIST.TXT 移除
& $py $ls uninstall sfx --target G:\ --purge                                        # 移除并删除 MODS\sfx.s5p
& $py $ls prune --target G:\                                                        # 删除 MODS\ 下未启用的残留 .s5p
& $py $ls export --target G:\                                                       # 生成 A:\PKGS\CATALOG.TXT + STORE.JSN
& $py $ls serve --port 8080 --root store\site                                       # 启动本地静态站 (离线开发)
& $py tools/lstore_refresh.py                                                       # 用最新 .s5p 回填 catalog.json 校验值
```

- **冲突引擎与 Core 同源**：按 `peak = payload + relocs*4` 判定、`commit = payload + bss` 占用，精确模拟 3 段 Best-Fit 竞技场（`Arena 0 392K + Arena 1 512K + Arena 2 108K = 1,012 KiB`，另保留 `256 KiB` DevLink 暂存区）。
- **硬冲突阻断项**：文件名非 8.3 / ABI 不匹配 / 竞技场放不下 / 超过 16 个插件 / 与已启用插件互斥。

### 1.3 机身端商店插件（`lstore.s5p`）

- 菜单入口：**设置 → 其他 → Luminol → 插件商店**，包含：
  - `分类`：按分类浏览 → 插件详情页（名称版本 / 安装包 / 竞技场占用 / 说明 / 标签 / 状态 / 独立 `install` 与 `remove` 按钮）
  - `已安装`：当前 `LIST.TXT` 启用列表、竞技场占用，及 **`repair stale rows`**（清理指向已不存在 `.s5p` 的坏行）
  - `冲突检测`：竞技场已用/剩余、插件数、互斥冲突、目录状态、缺失安装包
  - `服务器`：读取 `A:\PKGS\SERVER.TXT` 显示当前地址与直连状态，支持 `sync catalog from server`
- **原子级安全写入**：改写 `A:\MODS\LIST.TXT` 前先备份 `LIST.BAK`，写后逐字节回读校验，失败直接用内存原始副本回滚。
- **安装/卸载生效时机**：Core 仅开机加载 `LIST.TXT`，操作后提示拨电源 OFF → ON 生效。
- **清理须知**：机身无删除文件 API，**严禁把 `.s5p` 截断成 0 字节**（会触发 `deploy_sd.py audit` CRC 报错）；物理删除请使用 PC 端 `--purge` / `prune`。

### 1.4 目录与服务器配置文件格式

- **`A:\PKGS\CATALOG.TXT`**（由 `lstore.py export` 生成）：
  ```text
  LUMINOL-STORE 1
  CORE abi=2 arena=1298432 max=16
  CAT|image|影像处理
  PKG|lut17|lut17.s5p|image|LUT 直出|1.1.0|28100|<sha256>|0xA8F08727|2|26528|178812|385
  DESC|lut17|17³/33³ 直出 LUT…
  TAGS|lut17|LUT,JPEG
  CONF|<id>|<互斥插件 id>
  AFTER|<id>|<建议排在其后的插件 id>
  ```
- **`A:\PKGS\SERVER.TXT`**（一行一个 base URL，严格 8.3 文件名，改文件即换服）：
  ```powershell
  & $py tools/lstore.py server set --target G:\ --url http://192.168.1.10:8080   # 局域网
  & $py tools/lstore.py server set --target G:\ --url https://store.example.com  # 公网 HTTPS
  & $py tools/lstore.py server show --target G:\
  ```

### 1.5 商店门禁

| 门禁 | 位置 | 验证内容 |
| :--- | :--- | :--- |
| Gate 2B | `build_devkit.py --mod-only` | `tests/lstore_host_test.c`：目录解析、竞技场/互斥冲突、安装、卸载、写入截断回滚 |
| Gate 3+ | `build_devkit.py --mod-only --unicorn-verify` | `tools/unicorn_verify.py --vfs <虚拟卡目录>`：虚拟 SD 卡实跑 init / UI / 安装 / 关机清理 |

---

## 第二部分：机身联网下载能力侦察报告（DC-S5 / MC801 V2.90）

> **核心结论**：DC-S5 机身原生具备「从网络下载文件到指定地址」的完整链路（相机「检查固件更新」即走此路径）；插件商店直连缺的不是轮子，而是将现成固件下载原语绑定到 ABI v2.2 的 `api->net_download_start` 槽位。

### 2.1 三域组件全景（已解包验证）

只读解包命令（不改固件）：
```powershell
node tools/pack_from_safe_updater.mjs --unpack --in build\S5___V29_SAFE_UPDATER_V2.bin `
     --out-dir build\recon --indices 8,9,25,28,29,30,31,35,36,37,38
```

| 域 | 组件 | 角色 |
| :--- | :--- | :--- |
| RTOS (CPU0–2) | `03_program` | 插件运行域；含 NetMW 客户端栈（`NETMW_*` 179 个符号） |
| 网络中间件 | `09_postboot5` (NetMW) | 下载器实现（`dl_*` API 族）、DLNA、Samba 上传、BT 遥控 |
| Linux (CPU3) | `30/31_rootfs1/2` + `29_zimage` + `28_dtb` | 真实 IP 协议栈：`curl` / `libcurl 4.4.0` / `openssl` / `lighttpd` / `dhcpcd` / `wpa_supplicant` |
| 跨域桥 | `07_postboot3` | 已有验证过的跨域调用范例 `s5_fw_pb3_get_image_desc` @ `0x87864ACC` + 跳板池 `0x879F7900` |

### 2.2 已验证关键 API 族

- **RTOS 侧（`03_program`）**：
  - `app_net_if_start_download` / `app_net_if_stop_download` / `app_net_if_send_contents` / `app_net_if_get_connect_state`
  - `app_net_if_set_target_device` / `NETMW_set_target` / `NETMW_connect_target` / `Netmw_get_dm_target_ip()->ip = %s`
  - RTOS URL 拼装样板：`https://club.Panasonic.jp/r/?v=1&h=.&s=...` @ `03_program 0x0061BA0C`
- **NetMW 侧（`09_postboot5`）**：
  - 「先取目录，再逐项下载」模型：`dl_start_download` → `dl_get_contents_num` → `dl_set_contents_currents` → `dl_read_single_contents` → `dl_end_download`
  - 进度/取消/落点原语：`dl_callback(%d)%d`、`Netmw_dl_check_running/cancel`、`NLW_getaddrinfo()`、`NETMW_WLV_CAMINF_FW_DOWNLOAD_ADDRESS addr = %x , size = %ld`
- **Linux 侧（`rootfs`）**：
  - `/mnt/rfs2/usr/bin/curl`、`/mnt/rfs2/usr/lib/libcurl.so.4.4.0`、`/mnt/rfs2/usr/lib/libssl.so.1.0.0`、`/mnt/rfs2/usr/pvc/lib/libpcurl.so`

### 2.3 三个关键问题结论与绑定红线

| 问题 | 结论 | 依据 |
| :--- | :--- | :--- |
| ① 下载目标地址/URL 能否任意指定？ | **能**（来自登记目标设备 IP / RTOS URL 拼装） | `NETMW_set_target`、`Netmw_get_dm_target_ip()`、`net_ap_regist_manual` |
| ② 下载落点能否落到 RAM/SD 而非 NAND？ | **能**（落点地址与大小由 RTOS 指定） | `NETMW_WLV_CAMINF_FW_DOWNLOAD_ADDRESS addr = %x , size = %ld` |
| ③ 有无进度/完成/失败回调？ | **有** | `dl_callback(%d)%d`、`NETMW_notify_wlv_contents(type, result)` |

> ⚠️ **实现红线**：固件更新原路径默认目标落点是 NAND 分区；绑定至 `api->net_download_start` 时**必须强制写入调用方传入的 RAM 缓冲**再由插件安全落盘至 `A:\PKGS\`，绝不允许触发 NAND 写入！

### 2.4 后续绑定实施步骤

1. 在 `03_program.bin`（基址 `0x06280000`）定位 `app_net_if_start_download` 实现地址（注意 Thumb-2 的 `adr` 相对寻址）。
2. 确认完整参数签名（URL/目标 ID、落点 RAM 地址与上限、回调与超时）及任意 IP 目标登记流程（`net_ap_regist_manual` / `NETMW_set_target_device`）。
3. 将已验证符号与 `expected_hex` 写入 `registry/s5_v29.json` → 跑 `python tools/sdkgen.py` → 在 Core 填充 `api->net_download_start`。
