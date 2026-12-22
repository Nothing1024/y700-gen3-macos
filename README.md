# Lenovo Legion Y700 Gen 3 (TB321FU) — macOS 27.3 Port

基于 [UniXNU](https://github.com/loolooc/UniXNU) 的 **联想拯救者 Y700 第三代（2025 / `TB321FU` / `kirby`）** 原生 **macOS 27.3 (`26C5035r`, `arm64e`, 4 KiB 页)** 板级适配仓库。

> [!WARNING]
> **高风险实验性项目，风险自负（No Warranty）**
> - 本项目采用 **纯内存引导（`fastboot boot`）+ 独立 32 GiB `unixnu` 分区（`sda17`）** 双系统方案，**严禁执行 `fastboot flash`**，请务必提前备份全盘 GPT 与重要数据。
> - 本仓库 **不包含** 任何 Qualcomm / Lenovo 专有固件二进制（`.bin` / `.mbn` / `.fw` / `.tlv` / `FirmwareBytes.inc` / `Nt01ZapImage.h`），也 **不包含** 任何 Apple macOS IPSW 镜像。用户须从自有设备合法提取固件（参见 [`proprietary-files.txt`](proprietary-files.txt)）。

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
| 存储 | UFS 4.0，驱动级硬锁 `LUN0 sda17`（32 GiB `unixnu` 分区，4K LBA `114976512..123365119`），不触碰 Android `sda16` |
| 无线 | Qualcomm WCN7850 Wi-Fi 6/7（`Ath12kWifi`）+ Bluetooth（`QcaBluetooth`） |
| 音频 | Qualcomm AudioReach ADSP + 双 AW882xx 功放 + `ShengAudio.driver` CoreAudio HAL |
| 视频硬解 | Qualcomm Iris33 VPU（`QcomIris` + `Tb321fuVideoService.bundle`） |
| 目标系统 | macOS 27.3（`26C5035r`），`arm64e`，XNU `12377.121.6`，原生 `4 KiB` 页 |

---

## 适配状态矩阵

| 模块 | 状态 | 说明 |
|---|---|---|
| **CPU / SMP / PAC** | 已完成 | 8 核全部上线，8 核 EL1 `FEAT_PAuth`（五组密钥 + `PACIA`/`AUTIA`）验证通过；EPSS 分簇调频、L3/DDR 调频、AOSS QMP 空闲睡眠、WFI 跳过冗余缓存刷写 |
| **GPU / Metal** | 可用（持续优化） | Adreno 750v2 GMU + HWSCHED + 纯 C11/Non-ARC ObjC `Metal2Adreno.bundle`；`903 MHz` OPP + LLCC + DCVS + GX 0 V IFPC + 12 档 ACD；见下方待上机验证项 |
| **显示 / 刷新率 / 旋转** | 已完成 | `1600×2560 @ 120 Hz` DPU SMMU CB3 直出、VBlank IRQ 动态门控（空载 `-98%`）、DPU MDP 无毛刺降频（`514 → 325 MHz` SVS）、KTZ8866 亮度调节、HiDPI 覆盖（150%/175%/200%）、四向自动/手动旋转（`tb321fu-rotated`）、去除 `Mac17,11` 刘海/圆角裁切 |
| **触控 / 按键 / 软键盘** | 已完成 | Novatek NT36523N 多点触控（`NativeHidInput`，1:1 无错位坐标映射）、音量/电源物理键、悬浮软键盘（`tb321fu-osk`）、状态栏工具（`Tb321fuStatus.app`） |
| **存储 / 持久化 / 安全** | 已完成 | `VerifiedRoot` 三窗口（`OS` + `SystemOS` + `App`，64 MiB 哈希缓存）+ 13 GiB 持久化 APFS `Data` + 加密 Swap + `AppleKeyStore` 替身；`ShengUfs` 驱动硬锁 `sda17` 保障 Android 双系统安全 |
| **Wi-Fi (WCN7850)** | 可用 | `Ath12kWifi` + 4K 签名 `unixnu-wpa_supplicant` + `tb321fu-airportd-kick`；实测 5 GHz 关联 `5180 MHz` / `780 Mbps`；已修复 6 GHz 回退扫描卡死与 `cfg80211` 扫描看门狗 |
| **视频硬解 (Iris33)** | 可用（持续优化） | H.264 / HEVC / VP9 / AV1 硬件解码（`QcomIris` + `Tb321fuVideoService.bundle`）；支持 Iris33 空闲自动挂起释放 `mmcx`/`mxc`/`MM1` |
| **音频 (AudioReach + AW882xx)** | 基本可用 | ADSP PAS 启动 + 双 AW882xx 扬声器驱动 + `ShengAudio.driver` HAL |
| **温控 / 电池 / SMC** | 已完成 | TSENS 多温区采样（`PadThermal` / `Tb321fuThermalLevel`）+ 四层温控守护（`tb321fu-thermald`）+ 电量/充电状态与 SMC 协议上报（`Tb321fuBattery`） |
| **USB-C & 零重启调试** | 已完成 | USB Host (`xHCI`) + Device (`xDCI` CDC-NCM) + `tb321fu-diagd`（`:17321`）+ 主机客户端 `scripts/tb321fu-diag.py` |
| **蓝牙 (WCN7850)** | 部分可用（WIP） | `QcaBluetooth` HCI UART 初始化与扫描已打通，配对/重连稳定性仍需完善 |
| **原生 16 KiB 页 (R7-16K)** | 计划中 | 当前运行原生 4 KiB 页；16 KiB 迁移待后续推进 |
| **整机休眠 / 唤醒** | 未支持 | 当前设置 `sleep-disabled = 1` |
| **麦克风 / 摄像头 / DP AltMode** | 未支持 | 尚未适配 |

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
├── board.toml                         # UniXNU schema v2 板级配置（默认 macOS 27.3 26C5035r）
├── configs/tb321fu_macos_defconfig    # arm64e 4K 内核 defconfig
├── dts/tb321fu.dts                    # TB321FU 设备树（实机 DTB/iomem 核验）
├── feeds.toml / unixnu.lock           # 上游 SoC 与开源依赖锁版本
├── local.toml.example                 # 本地 UniXNU 工作区覆盖模板（复制为 local.toml）
├── proprietary-files.txt              # 需自提取的专有固件清单与 SHA-256 校验值
├── package/                           # 板级内核驱动与协议实现（显示/触控/GPU胶水/电池/温控/音频/Iris33/Wi-Fi/BT/USB/UFS策略）
│   ├── iris33/                        # Iris33 时钟与 APPS SMMU 驱动
│   └── gpu_gen/README.md              # Adreno 750v2 固件头文件生成说明（二进制不入库）
├── patches/
│   ├── xnu-12377/                     # XNU 12377.121.6 (macOS 27.3) 37 项板级补丁与 series
│   ├── iris33/                        # QcomIris 编解码修复补丁
│   ├── shengufs-tb321fu-dualboot-zerocopy.patch  # ShengUfs sda17 硬锁 + 双系统安全补丁
│   └── xnu/                           # ArmCpu / GPU SMMU 交接 / WCN 只读查询辅助补丁
├── scripts/                           # 内核归档构建、Metal2Adreno 构建、固件打包、Gate-1/2 镜像组装与验证脚本
│   ├── *-26C5035r.json                # macOS 27.3 26C5035r 符号/类 ABI 夹具
│   └── policies/macos-27.3-26C5035r/  # VerifiedRoot 公开公钥锚点（VROOTKEY）与三窗口签名头
└── tools/                             # 用户态工具与守护进程（diagd / bench / rotated / osk / status / thermald / video-service / wifi-kick / persist / bt-probe / apfs_boot_util）
```

---

## 构建与使用指南

### 1. 工作区目录约定

建议将本仓库与 UniXNU 上游仓库并列放置在同一工作目录（例如 `workspace/`）下：

```text
workspace/
├── y700-gen3-macos/              # 本仓库
├── mu-silicium/                  # UEFI 固件树（含 Platforms/Lenovo/tb321fuPkg 与 Mu_Basecore）
├── vendor_blobs/staged/          # 按 proprietary-files.txt 自提取的专有固件
├── clt-ios-toolchain/            # iPhoneOS.sdk（如未安装完整 Xcode，可通过 UNIXNU_IOS_SDKROOT 指定）
└── refs/
    ├── UniXNU/                   # UniXNU 核心框架
    ├── UniXNU-sm8650-common/     # SM8650 SoC 通用配置与补丁
    ├── UniXNU-qvanise/           # SM8650 Adreno 750 / GMU 参考实现
    ├── Metal2Adreno/             # Metal2Adreno 源码
    ├── ShengUfs/                 # UFS 驱动
    ├── Ath12kWifi/               # WCN7850 Wi-Fi 驱动与 wpa_supplicant
    ├── QcaBluetooth/             # WCN7850 Bluetooth 驱动
    └── QcomIris/                 # Iris33 视频解码驱动
```

### 2. 环境准备与固件提取

1. 复制本地源配置模板：
   ```sh
   cp local.toml.example local.toml
   ```
2. 从你自己的 TB321FU 官方固件（`ZUXOS 1.5.10.184` 或兼容版本）提取 [`proprietary-files.txt`](proprietary-files.txt) 中列出的专有文件，核对 SHA-256 后放入 `../vendor_blobs/staged/`。
3. 生成本地 Adreno 750v2 固件头文件（`.gitignore` 已忽略，不会入库）：
   ```sh
   python3 scripts/stage-tb321fu-adreno-fw.py
   ```

### 3. 构建内核与用户态组件

```sh
# 1) 配置 macOS 27.3 (26C5035r) arm64e 目标
cd ../refs/UniXNU
./unixnu defconfig tb321fu_macos_defconfig -D ../../y700-gen3-macos --os macos-27

# 2) 拉取 IPSW 摘要 / 构建内核与 userdata root 镜像
#    如仅安装了 Command Line Tools，请设置 UNIXNU_IOS_SDKROOT 与 LLVM PATH
export UNIXNU_IOS_SDKROOT="$(cd ../.. && pwd)/clt-ios-toolchain/iPhoneOS.sdk"
export PATH="/opt/homebrew/opt/llvm/bin:$PATH"
./unixnu build kernel --os macos-27
./unixnu build userdata --os macos-27

# 3) 构建 Metal2Adreno.bundle、用户态 UX 工具、Wi-Fi 运行时与 diagd
cd ../../y700-gen3-macos
python3 scripts/build-tb321fu-m2a-macos27.py
python3 scripts/build-tb321fu-ux-tools.py
python3 scripts/stage-tb321fu-wifi-runtime.py .cache/tb321fu-wifi-stage
python3 tools/tb321fu-diagd/build.py .cache/tb321fu-diagd-stage
```

### 4. 写入独立分区（仅首次）与纯内存引导

1. **首次写入 `sda17`（仅限已规划 32 GiB `unixnu` 分区的设备）**：
   ```sh
   # 带 12 项硬件/GPT/容量/未挂载保护及写后全量 SHA-256 回读校验
   python3 scripts/stream-tb321fu-sda17-root.py --serial <你的设备序列号>
   ```
2. **打包引导镜像**：
   ```sh
   # 首次初始化 13 GiB Data 分区时生成 initdata + live 两个镜像；日常迭代可加 --live-only
   python3 scripts/pack-tb321fu-macos27-gate2.py --live-only
   ```
3. **纯内存引导（切勿 `flash`）**：
   ```sh
   fastboot -s <你的设备序列号> boot ../out_images/tb321fu_macos27_gate2_live.img
   ```

### 5. 零重启实时诊断（`tb321fu-diag.py`）

开机后可通过 USB CDC-NCM 或局域网连接设备上的 `tb321fu-diagd`（端口 `17321`）：

```sh
python3 scripts/tb321fu-diag.py ping
python3 scripts/tb321fu-diag.py telemetry
python3 scripts/tb321fu-diag.py disarm          # 解除 180s 自动重启保护（autoreset=0）
python3 scripts/tb321fu-diag.py screenshot /tmp/screen.png
```

---

## 已知问题与后续计划

- **已实机验收的最新修复（2026-12-22）**：
  - `Metal2Adreno`：禁用存在竞态的 `WebKit.GPU` `xproc_ubwc` 路径（消除 Safari 网页闪屏）、为双平面视频 `IOSurface`（`420v`/`420f`/`x420`/`xf20`）增加命令级引用计数并修正 NV12 DMA 同步（消除视频与广告抽搐）
  - `Adreno 750`：增加 `IOSimpleLock` 引用计数 `gxKeepaliveAcquire/Release` 与 DCVS `autoIfpcPause`（120 Hz 视频/滚动期间保持供电零 IFPC 抖动，空闲 400 ms 后自动释放回落 0 V IFPC）
  - `Tb321fuDpuPower` + `PadRpmhVote`：修正 SM8650 BCM `VOTE_X`/`VOTE_Y` 位域与聚合顺序，将 `MC0`/`SH0` `2500 MB/s` 显示 DDR 底线延后至 `nt01_gpu_published == 1` 后生效（避免提前覆盖 UEFI 峰值投票阻塞 GPU `enterBcmLease()`），并输出 `MDP_INTF_1` 帧计数与状态遥测
- **已知限制**：
  - 蓝牙设备连接/音频稳定性待修复
  - 尚未支持原生 16 KiB 页（`R7-16K`）、系统休眠唤醒、麦克风、摄像头与 USB-C DP AltMode
  - 依赖 `fastboot boot` 纯内存引导，重启后回到原厂 Android 系统

---

## 致谢与许可

本项目深度依赖并借鉴了以下开源社区项目，特此致谢：

- [UniXNU](https://github.com/loolooc/UniXNU) 及 `UniXNU-sm8650-common`、`UniXNU-sheng`、`UniXNU-caihong`、`UniXNU-qvanise`
- [onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos)（OnePlus Pad Pro macOS 生态适配与内核/用户态优化思路）
- `Metal2Adreno`、`Mu-Silicium`、`Ath12kWifi`、`QcaBluetooth`、`QcomIris`、`ShengUfs`

除非个别文件另有 SPDX 声明，本仓库代码采用 **BSD-2-Clause-Patent** 许可证发布，详见 [`LICENSE`](LICENSE)。
