# Lenovo Legion Y700 Gen 3 (TB321FU) — macOS 27.3 Port

基于 [UniXNU](https://github.com/loolooc/UniXNU) 的 **联想拯救者 Y700 第三代（2025 / `TB321FU` / `kirby`）** 原生 **macOS 27.3 (`26C5035r`, `arm64e`, 4 KiB 页)** 板级适配仓库。

> [!WARNING]
> **高风险实验性项目，风险自负（No Warranty）**
> - 本项目同时支持 **纯内存零写盘引导（`fastboot boot`）** 与 **已真机冷启验通的单分区 `boot_<slot>` 脱线免电脑双系统**（3 秒可视化菜单 + AVB 1.0 签名，保留原厂 `recovery_<slot>`、Magisk `init_boot_<slot>` 与关机充电，配合独立 `sda17` 持久化 APFS Data 卷）。动手前请务必阅读 **[持久化刷入、双系统与扩容指南](docs/INSTALL_AND_PERSISTENCE.md)** 并提前备份全盘 GPT、身份分区及原厂引导分区。
> - 本仓库 **不包含** 任何 Qualcomm / Lenovo 专有固件二进制（`.bin` / `.mbn` / `.fw` / `.tlv` / `FirmwareBytes.inc` / `Nt01ZapImage.h`），也 **不包含** 任何 Apple macOS IPSW 镜像。用户须从自有设备合法提取固件（参见 [`proprietary-files.txt`](proprietary-files.txt)）。

**核心文档导航**：
[从零装机 (0→1)](docs/FIRST_TIME_INSTALL.md) · [纯内存启动 (`fastboot boot`)](docs/BOOT_GUIDE.md) · [持久化免电脑双系统](docs/DUALBOOT_GUIDE.md) · [存量无损升级](docs/UPGRADE_GUIDE.md) · [安全红线 / FAQ / 救砖](docs/FAQ_AND_RECOVERY.md) · [踩坑与防重犯清单](docs/LESSONS_LEARNED.md) · [AI 引导规范 (`AGENTS.md`)](AGENTS.md) · [`26C62` 升级就绪清单](docs/wave5c-26c62-readiness.md) · [专有固件清单](proprietary-files.txt)

---

## 快速选型：纯 `fastboot boot` 还是持久化双系统？

无论是**纯内存零写盘启动**还是**持久化免电脑双系统**，都需要先一次性完成 `0 → 1` 建盘（备份 + 划出独立 `sda17` 分区 + 写入系统卷 + 首次初始化 APFS Data 卷），之后二选一：

| 阶段 / 路线 | 核心做法 | 纯 `boot` 用户 | 持久化双系统用户 | 详细教程 |
|---|---|:---:|:---:|---|
| **阶段 0–1：`0 → 1` 建盘** | 全量备份 + 划出 `sda17`（默认 32G / 实测可扩至 150G）+ 写 `userdata-root.img` + 首次 `*_initdata.img` | **必做（一次）** | **必做（一次）** | [FIRST_TIME_INSTALL.md](docs/FIRST_TIME_INSTALL.md) |
| **路线 A：纯 `fastboot boot`** | 每次 `boot-tb321fu-macos.sh --image *_live.img` 拉起；原厂 `boot_<slot>` 0 改动、重启回安卓 | **日常使用** | 首次验稳必走 | [BOOT_GUIDE.md](docs/BOOT_GUIDE.md) |
| **路线 B：持久化双系统** | 刷入 96 MiB AVB 1.0 `boot_<slot>` + **首启一次 Android 锁槽**；拔线 3 秒菜单切换 | 不需要 | **日常使用** | [DUALBOOT_GUIDE.md](docs/DUALBOOT_GUIDE.md) |
| **路线 C：存量无损升级** | 更新 `*_live.img` / `boot_<slot>` 或 `--preserve-data` 写系统卷（100% 保留 Data） | 按需升级 | 按需升级 | [UPGRADE_GUIDE.md](docs/UPGRADE_GUIDE.md) |

### AI Agent 一句话自动引导

本仓库内置面向 AI 编程助手的硬红线规范 **[AGENTS.md](AGENTS.md)**（只读体检先行、强制 `-s <SERIAL>`、严禁碰身份分区 / `recovery_<slot>` / `erase misc`）。用 **Claude Code / Codex / Cursor / Antigravity** 打开本仓库，直接发送以下任意一句即可按安全门禁带跑：

- **① 全新从零装机（`0 → 1`）**：
  > 请严格阅读并遵守 `AGENTS.md` 与 `docs/FIRST_TIME_INSTALL.md`，先运行 `python3 scripts/check-tb321fu-prereqs.py` 只读体检我这台 Y700 三代 (`TB321FU`) 还缺少哪些前置条件，带我完成全量只读备份、划分 `sda17`、固件提取、源码构建、12 项护栏写入系统卷和首次 `--init-data-confirm` 初始化（所有写盘步骤必须先展示变更清单与回滚命令并经我确认）。
- **② 日常纯内存零写盘启动（`fastboot boot`）**：
  > 请严格遵守 `AGENTS.md` 与 `docs/BOOT_GUIDE.md`，先运行 `python3 scripts/check-tb321fu-prereqs.py` 只读自检，再通过 `bash scripts/boot-tb321fu-macos.sh` 纯内存零写盘启动我的发行版 `*_live.img`（严禁 `flash`、严禁使用 `initdata`）。
- **③ 部署持久化免电脑双系统（单分区 `boot_<slot>` + AVB 1.0）**：
  > 请严格遵守 `AGENTS.md` 与 `docs/DUALBOOT_GUIDE.md`，核验原厂 `boot_<slot>` 与身份分区备份后，打包发行版 96 MiB AVB 1.0 双系统镜像，先用纯内存双路测试验通，经我确认后仅刷写活动槽 `boot_<slot>`，并带我首启一次 Android 永久锁定 `slot-successful=yes`。
- **④ 存量无损升级（100% 保留个人数据）**：
  > 请严格遵守 `AGENTS.md` 与 `docs/UPGRADE_GUIDE.md`（严禁 `*_initdata.img` 与 `--wipe-data`），同步最新源码重编内核与 UX 套件，更新我的发行版 `*_live.img` 或持久化 `boot_<slot>`（刷后锁槽），如需升级系统卷仅使用 `stream-tb321fu-sda17-root.py --preserve-data`。

---

## 真机实拍截图

| macOS 27.3 桌面与悬浮软键盘（无刘海 1:1 渲染） | Cinebench R23 原生多核实测（3,067 pts） |
|---|---|
| ![TB321FU macOS 27.3 桌面](docs/images/desktop-macos27.png) | ![TB321FU Cinebench R23 跑分](docs/images/cinebench-r23-mc.png) |

---

## 硬件平台规格

| 项目 | 规格 |
|---|---|
| 设备型号 | Lenovo Legion Y700 Gen 3 (`TB321FU` / `kirby`) |
| SoC | Qualcomm Snapdragon 8 Gen 3 (`SM8650P` / PineappleP v2)<br>1× Cortex-X4 @ 3.30 GHz + 3× Cortex-A720 @ 3.15 GHz + 2× Cortex-A720 @ 2.96 GHz + 2× Cortex-A520 @ 2.27 GHz |
| GPU | Adreno 750v2 (`0x43051401`)，最高 `903 MHz`（`nt01-gx-lvl=12`），支持 LLCC / DCVS / GX IFPC / ACD |
| 内存 | 12 GiB 可用高内存窗口（DarwinBoot `owned_memory_size = 0x300000000`） |
| 屏幕 | 8.8" CSOT NT36523N LCD，`1600×2560` @ `120 Hz`（`Display_Reserved = 0xD5100000`），KTZ8866 背光 |
| 触控 | Novatek NT36523N SPI 多点触控（`QcomGeniSpi`） |
| 存储 | UFS 4.0，驱动级动态硬锁 `LUN0 sda17`（`32–150 GiB` `unixnu` 分区，4K LBA `84043520..114976512` → `123365119`），不触碰 Android `sda16` |
| 无线 | Qualcomm WCN7850 Wi-Fi 6/7（`Ath12kWifi`）+ Bluetooth（`QcaBluetooth`） |
| 音频 | Qualcomm AudioReach ADSP + 双 AW882xx 功放 + `ShengAudio.driver` CoreAudio HAL |
| 视频硬解 | Qualcomm Iris33 VPU（`QcomIris` + `Tb321fuVideoService.bundle`） |
| 目标系统 | macOS 27.3（`26C5035r`），`arm64e`，XNU `12377.121.6`，原生 `4 KiB` 页 |

---

## 适配状态矩阵

| 模块 | 状态 | 说明 |
|---|---|---|
| **CPU / SMP / PAC** | 已完成 | 8 核全部上线，8 核 EL1 `FEAT_PAuth`（五组密钥 + `PACIA`/`AUTIA`）验证通过；EPSS 分簇调频、L3/DDR 调频、AOSS QMP 空闲睡眠、WFI 跳过冗余缓存刷写 |
| **GPU / Metal (`NativeMetal V2`)** | 已完成 | Adreno 750v2 GMU + HWSCHED + **原生 `UniXNU/NativeMetal V2`（`NativeAdrenoMetal.bundle`，零 Vulkan/Turnip，153 条 A750v2 预编译着色器 + `ci-mps=0` 钩子）**；4 档动态 DCVS（`231/629/720/903 MHz`）+ LLCC + GX 0 V IFPC + 12 档 ACD；实测 `compute_abs_err=0`、零超时 |
| **显示 / 120 Hz / 护眼 / 旋转 / 自动亮度** | 已完成 | `1600×2560 @ 120 Hz` DPU SMMU CB3 直出、VBlank IRQ 动态门控（空载 `-98%`）、**DPU 10.0 DSPP PCC 硬件护眼色温（`kern.tb321fu.nightshift`）**、KTZ8866 亮化背光曲线（`LmidProduct=280`，默认初始亮度 `1380/2047`）、**Sensortek `stk3a5x` 环境光传感器驱动原生 `AppleHIDALSService` / `corebrightnessd` 自动亮度（实机已验证）**、Display P3 持久化、HiDPI 覆盖、**ADSP FastRPC/QRTR SEE 6 轴 IMU（`lsm6dso`/`icm4x6xx`）+ 磁力计 + 霍尔传感器与四向自动旋屏（`tb321fu-rotated`）**、去除 `Mac17,11` 刘海裁切 |
| **触控 / 键盘 / 锁屏 / 工具集** | 已完成 | Novatek NT36523N 分段 SPI-DMA 触控 + **11 项原生触控板手势引擎**（修复合成组合键修饰键抬键清零防止卡键）、**液态玻璃拼音软键盘（`tb321fu-liquidkbd`，含玻璃/轻量切换，并支持锁屏 / LoginWindow 原生悬浮输入：SkyLight `SLSSpace(500)` + `IOHIDUserDevice` 虚拟内建 HID 键盘，解锁自动销毁与退层，实机验通）**、原生 PIN/九宫格锁屏底座（`tb321fu-unlockd`）、IPA Catalyst 转换器、游戏模式、状态栏控制中心（`Tb321fuStatus.app`） |
| **存储 / 双系统 / 持久化 / 安全门禁** | 已完成 | `VerifiedRoot` 三窗口 + 持久化 APFS `Data`（默认 `13 GiB`，**实机已验证 150 GiB `sda17` / `130 GiB` APFS Data**）+ 加密 Swap；`ShengUfs` 动态硬锁 `sda17`（32–150 GiB）；**单分区 `boot_<slot>` 真·脱线双系统引导器（`tb321fu-dualboot`，3 秒可视化菜单 + SPMI 物理键 + LZ4/CRC32 原厂安卓内核 + AVB 1.0 签名）**；无电脑看门狗 `tb321fu-bootguard`、默认关闭且令牌鉴权的 `tb321fu-diagd` |
| **Wi-Fi 7 (WCN7850)** | 已完成 | `Ath12kWifi` + 4K 签名 `unixnu-wpa_supplicant` + `tb321fu-airportd-kick`；实测 5 GHz 650–866 Mbps；支持可选 5 GHz 信道级漫游 / 802.11 PS 及被动 AWDL 底座（默认零干扰关闭） |
| **蓝牙 (WCN7850)** | 已完成 | 原生未修改 `bluetoothd` 常驻（`State: On` / `BCM_4388C2`）、BLE GATT MTU 512、HCI TX-Guard 与 LE/SCO 协议加固 |
| **视频硬解 (Iris33)** | 已完成 | H.264（实测 `151 fps`）/ HEVC（实测 `158 fps`）/ VP9 / AV1 硬件解码（`QcomIris` + `Tb321fuVideoService.bundle`）；空闲自动挂起释放 `mmcx`/`mxc`/`MM1` |
| **音频 (AudioReach + AW882xx)** | 可用 | ADSP PAS 启动 + 双 AW882xx 扬声器驱动 + `ShengAudio.driver` HAL；新增可选 LPASS DMIC 录音通道（`audio-mic=1`） |
| **电池 / RTC / 温控 / 电源** | 已完成 | TSENS 多温区采样 + 四层温控守护；**PMK8550 只读硬件 RTC（跨重启精准校时）**、**80% 充电保护上限（`kern.tb321fu.charge_limit`）**、显示息屏/PSCI 空闲底座 |
| **双 USB-C 并发与 DP Alt-Mode** | 底座就绪（DP 未出图） | USB Host (`xHCI`) / Device (`xDCI` CDC-NCM) 已用；单 DWC3 双 C 口并发仲裁器（`Tb321fuDualC` 保护 PD 充电零断流）与 DP 1.4 控制器只读探针 / 两阶段热拔出 SMMU 防护已就绪，完整 QMP PHY + AUX/Link Training + DPU 第二显示管线出图待补齐 |
| **相机底座 (Titan 880)** | 实验性（默认关） | 可选只读 CAMSS/CPAS 探针（`cam-probe=1`）+ 定点 RAW10 ISP 核心 + CoreMediaIO 扩展骨架 |
| **原生 16 KiB 页 / 完整 S2Idle** | 计划中 | 当前运行原生 4 KiB 页；16 KiB 迁移与完整深度休眠唤醒持续推进中 |

---

## 实测性能与功耗/温控数据

以下数据均在真机 **TB321FU（macOS 27.3 `26C5035r`，arm64e 4K）** 实测取得：

### 空载功耗与温度（亮屏桌面静止，R7-Power Wave 1/2）

| 指标 | 实测值 | 备注 |
|---|---|---|
| 亮屏桌面空载功耗 | **~3.4 W** (`877 mA @ 3.91 V`) | 8 核均回落至最低 OPP（`364 / 499 / 480 / 499 MHz`） |
| CPU 核心温度 | **37.1 – 40.9 °C** | 较早期未优化版本下降 `28–31 °C` |
| GPU 温度 | **38.2 °C** | GX 0 V IFPC 活跃（实测 `27,583` 次硬件掉电，`fail=0`） |
| 电池温度 | **28.7 °C** | 四层温控保护常驻 |
| 显示子系统（Wave 2） | **DPU MDP `325 MHz` (SVS)** | `mmcx` 降至 SVS (`128`)，空载 VBlank IRQ 降低 `98.0%`，Iris33 空闲释放 `mmcx`/`mxc`/`MM1` |

### 基准跑分（真机实测）

#### CPU / 综合基准

| 测试项 | 单核（Single-Core） | 多核（Multi-Core） | 备注 |
|---|---|---|---|
| **Geekbench 6.7.3 CPU** | **1,366**（Int 1,376 / FP 1,349） | **4,214**（Int 4,009 / FP 4,622） | R5 实测；R6 温控收敛态 **1,310 / 4,032**（全程 94.3% 时间 GPU IFPC 掉电，电池 30.9 → 32.9 °C） |
| **Cinebench R23** | **808 pts** | **3,067 pts** | macOS 27.3 原生运行（见上方截图） |
| **7-Zip (`7zz b`, R7)** | **7,258 MIPS**（`3,050 MHz`） | **34,905 MIPS**（8T 持续 `2,753 MHz`） | ARMv8.5-A CRYPTO/AES/SHA 指令启用 |
| **`tb321fu-bench` CPU FP32** | **52.17 GFLOPS** | **288.74**（6P）/ **309.68 GFLOPS**（8T） | FP64：单核 `27.69` / 8T `164.68 GFLOPS` |
| **`tb321fu-bench` CoreCrypto** | AES-256：**1,235 MB/s** | SHA-256：**1,858 MB/s** | zlib6：`61 MB/s` |
| **STREAM DRAM 带宽** | **35.47 GB/s** | **43.97 GB/s**（8T Copy） | 12 GiB 可用 LPDDR5X |

#### GPU（Adreno 750v2 + Metal2Adreno）

| 测试项 | 实测结果 | 备注 |
|---|---|---|
| **Compute 算力** | FP16：**1,392.6 GFLOPS** / FP32：**362.8 GFLOPS** | `903 MHz` OPP + LLCC |
| **GPU 显存带宽** | **45.79 GB/s**（`f4-shr`） | `f4-priv 45.54 GB/s` / `h4-priv 45.32 GB/s` |
| **1600×2560 3D 光栅化** | 平均 **543.02 FPS**（峰值 **583.8 FPS**） | `p50 = 4.53 ms`，`p99 = 7.14 ms`（72.6k tris） |
| **30s GPU+CPU 联合烤机** | 持续性能保持 **81.1%**（`455.8 → 369.6 FPS`） | GPU 稳态 `88.0–89.2 °C`，电池 `28.7 → 29.7 °C`，四层温控保护生效 |

#### 存储（UFS 4.0，`fio` Direct I/O，APFS Data 卷）

| 测试项 | 读取（Read） | 写入（Write） |
|---|---|---|
| **顺序 1 MiB Q8 (`SEQ1M_Q8`)** | **3,141.1 MiB/s**（`3,294 MB/s`） | **2,797.8 MiB/s**（`2,934 MB/s`） |
| **顺序 1 MiB Q1 (`SEQ1M_Q1`)** | **1,137.4 MiB/s** | **890.0 MiB/s** |
| **随机 4 KiB Q64 (`RND4K_Q64`)** | **178.4 MiB/s**（`45,671 IOPS`） | **34.4 MiB/s**（`8,813 IOPS`） |
| **随机 4 KiB Q1 (`RND4K_Q1`)** | **15.5 MiB/s**（`3,976 IOPS`） | **21.9 MiB/s**（`5,619 IOPS`） |

---

## 仓库目录结构

```text
y700-gen3-macos/
├── AGENTS.md                          # AI Agent 与贡献者安全红线、验证门禁与 5 种标准引导工作流
├── board.toml                         # UniXNU schema v2 板级配置（默认 macOS 27.3 26C5035r）
├── configs/tb321fu_macos_defconfig    # arm64e 4K 内核 defconfig
├── docs/                              # 分层用户教程与技术文档（0→1 装机 / 纯 boot / 双系统 / 无损升级 / FAQ救砖 / 踩坑清单）
├── dts/tb321fu.dts                    # TB321FU 设备树（实机 DTB/iomem 核验）
├── feeds.toml / unixnu.lock           # 上游 SoC 与 Apple 开源依赖锁版本
├── firmware/mu-silicium/              # TB321FU UEFI 板级包（Platforms/Lenovo/tb321fuPkg 与 Resources/Configs/tb321fu.toml）
├── upstream-pins.toml                 # Wave 6 实机验证的全部上游仓库 URL 与精确 commit 锁定表（由 sync-tb321fu-deps.py 校验/检出）
├── local.toml.example                 # 本地 UniXNU 工作区覆盖模板（复制为 local.toml）
├── proprietary-files.txt              # 需自提取的专有固件清单与 SHA-256 校验值
├── package/                           # 板级内核驱动与协议实现（显示/触控/GPU胶水/电池/温控/音频/Iris33/Wi-Fi/BT/USB/UFS策略）
│   ├── iris33/                        # Iris33 时钟与 APPS SMMU 驱动
│   └── gpu_gen/README.md              # Adreno 750v2 固件头文件生成说明（二进制不入库）
├── patches/
│   ├── xnu-12377/                     # XNU 12377.121.6 (macOS 27.3) 37 项板级补丁与 series
│   ├── iris33/                        # QcomIris VPU 3.3 全部 4 项编解码与 HFI 队列补丁
│   ├── bluetooth/                     # QcaBluetooth TTY 传输补丁
│   ├── wifi/                          # WifiFirmware 数据卷固件读取补丁
│   ├── nativemetal/ & mesa/           # NativeMetal V2 与 Mesa 85fda3b36405 IR3 纯 C11 补丁
│   ├── metal2adreno/                  # 可选 Metal2Adreno (--metal-backend m2a) 基础适配补丁
│   ├── shengufs-tb321fu-dualboot-zerocopy.patch  # ShengUfs sda17 硬锁 + 双系统安全补丁
│   └── xnu/ & cpu/                    # ArmCpu / GPU SMMU 交接 / WCN 只读查询与可选诊断补丁
├── scripts/                           # 内核构建、NativeMetal/M2A 构建、固件/传感器提取、离线 GPT 规划与纯 RAM 切换、只读体检、12 项护栏刷盘与 AVB 双系统打包脚本
│   ├── *-26C5035r.json                # macOS 27.3 26C5035r 符号/类 ABI 夹具
│   └── policies/macos-27.3-26C5035r/  # VerifiedRoot 公开公钥锚点（VROOTKEY）与三窗口签名头
└── tools/                             # 用户态工具、守护进程与离线 GPT 纯 RAM 引导桩（tb321fu-gpt-ramrec / diagd / bench / rotated / osk / status / thermald / video-service / wifi-kick / persist / bt-probe / apfs_boot_util）
```

---

## 构建与使用指南

### 1. 工作区目录约定

建议将本仓库与 UniXNU 上游仓库并列放置在同一工作目录（例如 `workspace/`）下：

```text
workspace/
├── y700-gen3-macos/              # 本仓库（内置 firmware/mu-silicium/ tb321fuPkg 与 upstream-pins.toml）
├── mu-silicium/                  # UEFI 固件树（UniXNU/uefi-sheng @ e0dcc11 + Mu_Basecore @ cfb9372，自动覆盖 tb321fuPkg）
├── vendor_blobs/staged/          # 按 proprietary-files.txt 自提取的专有固件
├── clt-ios-toolchain/            # iPhoneOS.sdk（如未安装完整 Xcode，可通过 UNIXNU_IOS_SDKROOT 指定）
└── refs/                         # 由 `python3 scripts/sync-tb321fu-deps.py --sync` 一键检出精确 commit：
    ├── UniXNU/                   # UniXNU 核心框架（7b12379）
    ├── UniXNU-sm8650-common/     # SM8650 SoC 通用配置与补丁（0ecf7ae）
    ├── UniXNU-qvanise/           # SM8650 Adreno 750 / GMU 参考实现（c872724）
    ├── UniXNU-sheng/             # QMP/GLINK/SMEM/GPR、ShengEthernet、QcomIris 与 ShengAudio HAL（639d6a0）
    ├── UniXNU-caihong/           # PadAudioReach 与 Iris33 / Wi-Fi / Bluetooth TTY 补丁（d6e55af）
    ├── NativeMetal/              # NativeMetal V2 源码（7b8620c；Mesa 85fda3b36405 自动拉取构建）
    ├── ShengUfs/                 # UFS 驱动（8f7ea0f）
    ├── Ath12kWifi/               # WCN7850 Wi-Fi 驱动与 wpa_supplicant（61c3fac）
    └── QcaBluetooth/             # WCN7850 Bluetooth 驱动（a474093）
```

### 2. 环境准备与固件提取

1. 复制本地源配置模板：
   ```sh
   cp local.toml.example local.toml
   ```
2. **一键提取本机固件与准备救砖底线**（详见 [docs/FIRST_TIME_INSTALL.md](docs/FIRST_TIME_INSTALL.md) 顶部「外部材料准备清单」）：
   - 运行 `python3 scripts/extract-tb321fu-blobs.py --serial <DEVICE_SERIAL>` 从已 Root 的本机原厂 Android 只读拉取 [`proprietary-files.txt`](proprietary-files.txt) 中的全部 24 个专有固件（自动合并 PIL 分段 `adsp.mbn` / `adsp_dtb.mbn` 并校验 SHA-256）以及 `/vendor/etc/sensors/config/` 下的 14 份 Kirby 传感器 JSON（也可配合 `--stock-image-dir` 从官方 9008 固件包离线提取）；
   - **强烈建议在改写 `sda17` 分区表前提前备好同版本官方 9008 线刷包**作为终极救砖底线（正常流程不会直接刷 9008 包，日常纯 `fastboot boot` 也无需使用）。
3. 生成本地 Adreno 750v2 固件头文件（`.gitignore` 已忽略，不会入库）：
   ```sh
   python3 scripts/stage-tb321fu-adreno-fw.py
   ```

### 3. 构建 UEFI、内核、VerifiedRoot 系统卷与用户态组件

```sh
# 0) 同步锁定版上游依赖并构建 TB321FU UEFI (SILICIUM_UEFI.fd + TianoCompress)
python3 scripts/sync-tb321fu-deps.py --sync
env -u SDKROOT python3 scripts/build-tb321fu-uefi.py

# 1) 配置并构建 macOS 27.3 (26C5035r) arm64e 内核（自动暂存 QcomIris / QcaBluetooth / Ath12kWifi）
cd ../refs/UniXNU
# 如仅安装了 Command Line Tools，请设置 UNIXNU_IOS_SDKROOT
# export UNIXNU_IOS_SDKROOT="$(cd ../.. && pwd)/clt-ios-toolchain/iPhoneOS.sdk"
export PATH="/opt/homebrew/opt/llvm/bin:$PATH"
./unixnu defconfig tb321fu_macos_defconfig -D ../../y700-gen3-macos --os macos-27
env -u SDKROOT ./unixnu build kernel --os macos-27

# 2) 生成并 RSA-3072 验签三张 .vroot 块哈希表（OS / SystemOS / App），构建精确 17,603,493,888 B userdata-root.img
cd ../../y700-gen3-macos
env -u SDKROOT python3 scripts/make-tb321fu-macos27-vroots.py --build-userdata

# 3) 构建 NativeAdrenoMetal.bundle（自动引导 Mesa 85fda3b36405 编译器静态库）、用户态 UX/Gate-2 运行时与 Wi-Fi 运行时
env -u SDKROOT python3 scripts/build-tb321fu-native-metal.py
env -u SDKROOT python3 scripts/build-tb321fu-ux-tools.py
env -u SDKROOT python3 scripts/stage-tb321fu-gate2-runtime.py
env -u SDKROOT python3 scripts/stage-tb321fu-wifi-runtime.py .cache/tb321fu-wifi-stage
```

### 4. 写入独立分区、纯内存引导、持久化双系统与存储扩容

完整分步教程、安全红线与救砖恢复请按阶段直达：
- 全新从零装机（含备份、`sda17` 32G/150G 划区与首次建盘）：**[docs/FIRST_TIME_INSTALL.md](docs/FIRST_TIME_INSTALL.md)**
- 日常零写盘纯内存启动（`fastboot boot`）：**[docs/BOOT_GUIDE.md](docs/BOOT_GUIDE.md)**
- 持久化免电脑双系统（单分区 `boot_<slot>` + AVB 1.0 + 锁槽）：**[docs/DUALBOOT_GUIDE.md](docs/DUALBOOT_GUIDE.md)**
- 存量无损升级（保留 100% Data）：**[docs/UPGRADE_GUIDE.md](docs/UPGRADE_GUIDE.md)**
- 安全红线、FAQ 与 9008 救砖：**[docs/FAQ_AND_RECOVERY.md](docs/FAQ_AND_RECOVERY.md)**

常用命令速查：
```bash
# 1. 100% 只读前置体检
python3 scripts/check-tb321fu-prereqs.py --serial <DEVICE_SERIAL>

# 2. 写入或无损升级 sda17 系统窗口（默认 --preserve-data，12 项护栏 + SHA-256 回读）
# --expected-slot 默认为 _b。请用操作前记录的本机活动槽后缀（_a 或 _b）替换 <RECORDED_SLOT>。
python3 scripts/stream-tb321fu-sda17-root.py --serial <DEVICE_SERIAL> --image <userdata-root.img> --expected-slot "<RECORDED_SLOT>" --dry-run

# 3. 打包发行版镜像（无 diagd，autoreset=0）
env -u SDKROOT python3 scripts/pack-tb321fu-macos27-gate2.py --tag wave6_als_lock --live-only --autoreset 0

# 4. 纯内存零写盘启动（禁止 flash，自动拦截误传 initdata / dev 镜像）
bash scripts/boot-tb321fu-macos.sh --serial <DEVICE_SERIAL> --image ../out_images/tb321fu_macos27_wave6_als_lock_live.img
```

### 5. 零重启实时诊断（仅 `--dev-diagd` 开发版镜像）

开机后可通过 USB CDC-NCM 连接带令牌鉴权的 `tb321fu-diagd`（端口 `17321`，未携带令牌返回 `401`）：

```sh
python3 scripts/tb321fu-diag.py --token-file ../out_images/tb321fu_macos27_wave5_smooth_dev_diagd.token ping
python3 scripts/tb321fu-diag.py --token-file ../out_images/tb321fu_macos27_wave5_smooth_dev_diagd.token telemetry
python3 scripts/tb321fu-diag.py --token-file ../out_images/tb321fu_macos27_wave5_smooth_dev_diagd.token metal
python3 scripts/tb321fu-diag.py --token-file ../out_images/tb321fu_macos27_wave5_smooth_dev_diagd.token screenshot /tmp/screen.png
```

---

## 已知问题与后续计划

- **Wave 6 — 原生 ALS 自动亮度、更亮默认背光曲线、锁屏液态玻璃键盘与触控防卡键（2026-12-24，全量实机冷启验通）**：
  - **更亮背光曲线 + 原生 ALS 自动亮度 + 6 轴 IMU / 磁力计 / 霍尔**：KTZ8866 感知中点 `LmidProduct` 提升至 `280`、开机默认亮度 `1380/2047`（支持 `bl-init-lvl=`）并发布 `"brightness-nits"`；通过内核态 ADSP FastRPC (`Tb321fuFastRpc.cpp` + Apps SMMU `compute-cb@4`) + QRTR SEE (`Tb321fuSensors.cpp`) + 虚拟 HID ALS (`Tb321fuAlsHid.inc`) 打通 **Sensortek `stk3a5x` 原生环境光自动亮度**（`AppleUSBALSService` → `corebrightnessd` 实测 `18–535 lux` 动态联动调光至 `61–400 nits`）及 `lsm6dso`/`icm4x6xx` 6 轴 IMU、`mmc56x3x`/`qmc630x` 磁力计与 `bu52053nvx` 霍尔传感器（14 份原厂传感器 JSON 仅通过 `scripts/stage-tb321fu-sensor-reg.py` 本地暂存于 `.cache/`，零专有配置入库）
  - **原生锁屏 / LoginWindow 液态玻璃软键盘 + 防卡键修复**：`tb321fu-liquidkbd` 通过 SkyLight `SLSSpaceSetAbsoluteLevel(500)` 浮层与 Apple 官方 `IOHIDUserDevice`（`com.apple.developer.hid.virtual.device` + Owner TrustCache，模拟内建 Apple ANSI 虚拟 HID 键盘）实现无外接键盘直接锁屏输密码解锁，解锁瞬间自动收起、销毁虚拟 HID 与 `SLSSpaceDestroy`；同步修复 `tb321fu-touch-control` 与 `tb321fu-liquidkbd` 合成 `CGEventPost` 修饰键未清零导致的 `Control` 卡键问题（改用 `kCGEventSourceStatePrivate` + 抬键归零 + `FlagsChanged(0)`）
  - **单分区 `boot_b` 发行版 AVB 1.0 双系统冷启与锁槽验通**：`slot-successful:b=yes`、`slot-unbootable:b=no`、`bootguard stale=0`，28/28 宿主机 ASan+UBSan 与单元测试通过
- **Wave 0 → Wave 5 + 150 GiB 扩容 + 单分区 `boot_b` 真·脱线双系统实机验收里程碑（2026-12-23）**：
  - 默认图形栈切换为 **`UniXNU/NativeMetal V2`**（零 Vulkan/Turnip，153 条预编译着色器 + `ci-mps=0` 钩子 + 4 档 GPU DCVS `231/629/720/903 MHz`），消除 Safari 闪屏
  - 全量落地 Wave 0–5 生态与硬件能力：13 项 XNU 12377 稳定补丁、`tb321fu-bootguard`、`driver_obj_audit`（166 目标 0 错）、11 手势触控、液态玻璃拼音键盘、原生锁屏底座、PMK8550 RO RTC、80% 充电保护、DPU 10.0 PCC 护眼色温、Dual-C 并发仲裁与 DP 热拔出防护、IMU 自动旋屏、`--preserve-data` 无损升级与 `26C62` 就绪清单
  - **150 GiB `sda17` / `130 GiB` APFS Data 动态分区硬锁**真机实测通过（`Open::Resumed` 持久续接、`128 GiB` 可用）
  - **单分区 `boot_b` 真·脱线免电脑双系统（`tb321fu-dualboot` + AOSP AVB 1.0）** 真机冷启验收通过：3 秒可视化菜单默认进 macOS 27.3、音量键切原厂 Android 16 + Magisk、原厂 Recovery 与关机充电 100% 保留、`slot-successful:b=yes` 永久锁定
  - 25/25 宿主机 ASan+UBSan 与单元测试通过
- **已知限制**：
  - 尚未支持原生 16 KiB 页（`R7-16K`）与完整整机深度休眠（S2Idle）
  - 摄像头仅开放可选只读探针与 RAW10 ISP 骨架，尚未完成传感器实机出流；原生双向 AirDrop 仍待 AWDL DBS 链路联调

---

## 致谢与许可

本项目深度依赖并借鉴了以下开源社区项目，特此致谢：

- [UniXNU](https://github.com/loolooc/UniXNU) 及 `UniXNU-sm8650-common`、`UniXNU-sheng`、`UniXNU-caihong`、`UniXNU-qvanise`
- [onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos)（OnePlus Pad Pro macOS 生态适配与内核/用户态优化思路）
- `Metal2Adreno`、`Mu-Silicium`、`Ath12kWifi`、`QcaBluetooth`、`QcomIris`、`ShengUfs`

除非个别文件另有 SPDX 声明，本仓库代码采用 **BSD-2-Clause-Patent** 许可证发布，详见 [`LICENSE`](LICENSE)。
