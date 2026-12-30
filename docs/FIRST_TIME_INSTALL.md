<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 全新 Y700 三代（TB321FU）从零装机完整教程（`0 → 1`）

本指南面向**首次在一台尚未装过 macOS 的联想拯救者 Y700 第三代（2025 / `TB321FU` / `kirby`）**上部署原生 macOS 27.3 (`26C5035r`) 的用户。

> [!IMPORTANT]
> **无论你后续打算用「纯 `fastboot boot` 启动」还是「持久化免电脑双系统」，本篇的 `0 → 1` 建盘流程都只需做一次。**
> 完成本篇后：
> - 想零改写原厂 `boot_<slot>`、插线即启 → 转到 **[日常纯内存启动指南（BOOT_GUIDE.md）](BOOT_GUIDE.md)**；
> - 想拔线脱离电脑 3 秒菜单切换 Android ↔ macOS → 转到 **[脱线免电脑双系统指南（DUALBOOT_GUIDE.md）](DUALBOOT_GUIDE.md)**。

---

## 全流程总览（只需做一次）

```text
[1] 机型/BL/Root 核验 → [2] 全量只读备份 (GPT + 身份/引导分区)
         ↓
[3] 划出独立 sda17 (unixnu) 分区 (默认 32 GiB；可选进阶 150 GiB)
         ↓
[4] 提取专有固件 + 本地传感器配置 → [5] 在 Mac 上构建内核、UX 套件与系统镜像
         ↓
[6] 12 项护栏流式写入 userdata-root.img 到 sda17
         ↓
[7] 首次纯内存 *_initdata.img 初始化 APFS Data 卷 → [8] 切回 *_live.img 正常使用
```

---

## 一、实机硬件、外部材料与宿主机硬要求

### 0. 外部材料准备清单（先核对清楚哪些必须、哪些是救砖底线）

| 材料 | 是否必需 | 实际用途与来源 |
|---|---|---|
| **1. 本机 24 个专有固件（[`proprietary-files.txt`](../proprietary-files.txt)）+ 14 份 Kirby 传感器 JSON** | **必需（`0→1` 本地构建期）** | 用于驱动 Adreno 750v2 / WCN7850 Wi-Fi & BT / NT36523N 触控 / ADSP & AW882xx 音频 / Iris33 与自动亮度/IMU。<br>**一键提取（二选一）**：① 用 [`scripts/extract-tb321fu-blobs.py --serial <SERIAL>`](../scripts/extract-tb321fu-blobs.py) 从已 Root 平板只读拉取并自动合并 PIL 分段 `adsp.mbn` / `adsp_dtb.mbn`；② 从对应版本官方 9008 固件包提取。 |
| **2. 同版本官方 9008 线刷救砖包**（如 `TB321FU_ZUX_1.5.10.184_Tool`，含匹配该版本的 `prog_firehose_ddr.elf` + 完整官方分区镜像） | **改分区表 / 缩容前强烈建议必留底线；日常纯 `boot` 不需要** | 正常刷入流程不会直接拿它来刷机，但在**划分 `sda17` / F2FS 缩容改 GPT** 前务必提前备好作为终极救砖兜底（9008 救砖时严禁擦除身份分区）；也可配合 `--stock-image-dir` 离线提取 Wi-Fi / BT / ADSP 固件。 |
| **3. 9008 物理工程线（黑+绿短接）** | **绝大多数情况不需要** | Y700 三代通常彻底关机按住 **音量上键 + 插主 USB-C 口** 即可进 9008 端口；仅极端进不去 9008 / 卡 CrashDump 时才需要。 |
| **4. Apple 官方 macOS 27.3 (`26C5035r`) IPSW** | **必需（`0→1` 建盘一次）** | 用于生成 `17.6 GiB userdata-root.img` 系统卷与 APFS Data 种子（纯 `fastboot boot` 和双系统都只需建一次盘）。 |

### 1. 目标平板核对（切勿跨机型盲试）

| 检查项 | 实机已验证真值 | 说明 |
|---|---|---|
| 设备型号 | **联想拯救者 Y700 第三代（2025 / `TB321FU` / `kirby`）** | 严禁用于二代（2023）或其他非 SM8650P 机型 |
| 处理器与显卡 | 高通骁龙 8 Gen 3（`SM8650P`）+ Adreno 750v2 (`0x43051401`) | 依赖本机 DTB 与 A750v2 固件 |
| 内存与存储 | `16 GiB LPDDR5X` + `512 GiB UFS 4.0`（12 GiB 可用高内存窗口） | 12 GB 内存或 256 GB 机型请先只读核对 `sda17` 起止 LBA 与 `owned_memory_size` |
| 原厂 Android 系统 | `ZUXOS 1.5.10.184`（Android 16，已解锁 BL + Root） | 已完整实测通过；跨版本请先核对 [`proprietary-files.txt`](../proprietary-files.txt) 与槽位 |
| 电量与线材 | 电量 `>= 40%`，稳定 USB-C 数据线 | 注意 Y700 三代有**双 USB-C 口**，**Bootloader Fastboot 仅在主口正常枚举** |

### 2. 宿主机环境（推荐 Apple Silicon Mac）

```bash
# 安装基础工具（macOS Homebrew；bison/ninja 用于 Mesa IR3 编译，mtools 用于 EFI FAT 打包，lld/lz4 用于双系统裸机桩打包）
brew install android-platform-tools bison dtc lld llvm lz4 mtools ninja openssl@3 python@3.12

# NativeMetal V2 Rust FFI 桥接需安装 nightly Rust（支持 -Z build-std 与 arm64e-apple-darwin）
rustup toolchain install nightly && rustup component add rust-src --toolchain nightly

# 确认工具与 Python 版本（建议 Python >= 3.11）
python3 scripts/check-tb321fu-prereqs.py
```

> 如需本地交叉编译内核与用户态组件，需准备 Xcode（含 `MacOSX27.3.sdk`）或 `clt-ios-toolchain/iPhoneOS.sdk`（通过 `UNIXNU_IOS_SDKROOT` 指定）与 Apple 官方 `26C5035r` IPSW。

---

## 二、第 1 步：解锁 Bootloader、获取 Root 与确认 9008 底线

> [!WARNING]
> **切勿拿 Y700 二代（2023）教程套三代（2025 / `TB321FU`）！**
> 网上常见的“降级 ZUI15 替换 `abl`”属于二代方案，不适用于三代。三代能否解锁取决于出厂 Bootloader 底层能力与对应社区解锁工具；解锁会清空 Android 数据，请务必先导出个人资料。

动手前须同时满足以下 4 项前提：
1. **Bootloader 已解锁**：进入 Bootloader Fastboot 后 `fastboot -s <SERIAL> getvar unlocked` 必须返回 `yes`（且 `is-userspace` 返回 `no`）；
2. **Android 已具备 Root（如 Magisk `init_boot_<slot>`）**：用于只读备份身份/引导分区及流式写入 `sda17`；
3. **已知晓本机 9008（EDL）救砖底线**：备好与当前版本匹配的官方 9008 线刷包，确认按键进 9008 方式（彻底关机 → 按住音量上键插数据线）及 `fastboot -s <SERIAL> oem clearindex` 应急方式；
4. **明确记录本机序列号 `<DEVICE_SERIAL>`**：后续**每一条** `adb` / `fastboot` 命令都必须带 `-s <DEVICE_SERIAL>`，防止误操作宿主机连接的其他设备。

---

## 三、第 2 步：强制全量只读备份（无备份不开刷！）

在原厂 Android（已开 USB 调试并授予 Root）下一次性备份 LUN0 主备 GPT、当前活动槽全部引导分区以及全部**身份/校准分区**，并做双向 SHA-256 核对：

```bash
SERIAL="<DEVICE_SERIAL>"
BACKUP_DIR="tb321fu-backup-$(date +%Y%m%d)"
mkdir -p "$BACKUP_DIR"

# 1. 只读体检与获取活动槽（常见为 _b 或 _a）
python3 scripts/check-tb321fu-prereqs.py --serial "$SERIAL"
SLOT=$(adb -s "$SERIAL" shell "getprop ro.boot.slot_suffix" | tr -d '\r\n')
echo "Active slot: ${SLOT}"

# 2. 在设备端只读导出 GPT 与 10 个关键分区并计算设备端 SHA-256
adb -s "$SERIAL" shell "su -c '
  mkdir -p /data/local/tmp/bk
  dd if=/dev/block/sda of=/data/local/tmp/bk/sda-gpt-primary.bin bs=4096 count=6
  LAST_LBA=\$((\$(blockdev --getsize64 /dev/block/sda) / 4096))
  dd if=/dev/block/sda of=/data/local/tmp/bk/sda-gpt-backup.bin bs=4096 skip=\$((LAST_LBA - 5)) count=5
  for p in boot${SLOT} recovery${SLOT} init_boot${SLOT} vbmeta${SLOT} vbmeta_system${SLOT} persist fsg modemst1 modemst2 devinfo; do
    dd if=/dev/block/by-name/\$p of=/data/local/tmp/bk/\${p}.img bs=4194304
  done
  sha256sum /data/local/tmp/bk/* > /data/local/tmp/bk/DEVICE_SHA256SUMS.txt
'"

# 3. 拉回宿主机并复核 SHA-256
adb -s "$SERIAL" pull /data/local/tmp/bk/. "$BACKUP_DIR/"
adb -s "$SERIAL" shell "su -c 'rm -rf /data/local/tmp/bk'"
shasum -a 256 "$BACKUP_DIR"/*.bin "$BACKUP_DIR"/*.img > "$BACKUP_DIR/SHA256SUMS.txt"

# 4. 用只读体检脚本验收备份完整性（必须输出 PASS）
python3 scripts/check-tb321fu-prereqs.py --serial "$SERIAL" --backup-dir "$BACKUP_DIR"
```

> [!CAUTION]
> **🔴 绝对红线**：`persist`、`fsg`、`modemst1`、`modemst2`、`devinfo`、`frp`、`keystore`、`bluetooth_*` 是机身唯一身份与传感器校准数据。备份文件务必妥善冷存到电脑以外的位置，任何脚本永不擦写这些分区。

---

## 四、第 3 步：划出独立分区 `sda17 (unixnu)`（`32 GiB` 或 `150 GiB`）

macOS 27.3 运行在独立分区 `LUN0 /dev/block/sda17`（分区名 `unixnu`），驱动级 `ShengUfs` 动态硬锁以下 4 KiB LBA 边界，**物理阻断对 Android `sda16` (`userdata`) 的任何访问**：

- **安全基线（`32.000 GiB`，推荐首次尝鲜）**：`first_4k = 114,976,512`、`last_4k = 123,365,119`（APFS Data 卷默认 `13 GiB`）；
- **进阶大空间（`150.000 GiB`，实机已验通）**：`first_4k = 84,043,520`、`last_4k = 123,365,119`（Android `sda16` 缩为 `306.818 GiB`，macOS APFS Data 卷 `130 GiB` / 可用 `128 GiB`）。

> [!CAUTION]
> **动分区表 / 缩容 F2FS 前必读三条真机血泪红线（详见 [LESSONS_LEARNED.md](LESSONS_LEARNED.md)）**：
> 1. **先备份全部 Android 个人数据**：恢复 GPT 无法撤销已执行的 F2FS 块搬迁。
> 2. **缩容前务必先清理 `/data/apex/decompressed/*.decompressed.apex`**：真机 kmsg 根因诊断证实，Linux 6.1 在 `dm-default-key` 加密 F2FS 上执行在线 `F2FS_IOC_RESIZE_FS` 时，可能损坏处于 loop 挂载状态的已解压 APEX 缓存块，触发 `dm-verity` 硬重启循环并进入原厂 Recovery RescueParty 清盘。缩容前删除该一次性缓存（开机会自动从 `/system/apex/*.capex` 无损重建）可有效规避。
> 3. **严禁在 `f2fs-shrink` 与 GPT 写入之间重启进入 Android**：Android `fs_mgr` 的 `resize` 标志会在开机瞬间将 F2FS 撑回旧分区大小。正确操作顺序是：清理 APEX 解压缓存 → F2FS 缩容至严格小于新 `sda16` 上限（留 ≥ 16 MiB 余量）→ **立刻 `adb -s <SERIAL> reboot bootloader`** → 先写入并回读校验备份 GPT，再写入并回读校验主 GPT → 重启进原厂 Android 验收完整开机零报错，确认正常后再动 `sda17`。

可使用本仓库的只读分区规划工具和离线 GPT 镜像构建器。镜像从内存启动，但 `apply_bl` 和 `rollback_clear` 会写入存储设备。只有 `check` 用于只读自检。构建过程无需 Docker 或 `magiskpolicy`。

> **回滚条件**：`ramrec_rollback_clear.img` 要求当前主、备 GPT 分别与计划中的两份 `after` 完全一致。写入中断时，主、备 GPT 可能处于不同状态。这时回滚检查会在写入前退出。请停止操作，保留原始备份和计划，先核实两份 GPT 的实际状态。
> 只有确认需要恢复原分区表且两份 GPT 都与本次计划的 `after` 匹配时，才可在 Bootloader Fastboot 下运行 `fastboot -s "$SERIAL" boot "$BACKUP_DIR/sda17-32g-plan/ramrec_out/ramrec_rollback_clear.img"`。恢复分区表不会恢复文件系统或用户数据。

```bash
# 1. 离线计算 32 GiB（或 --gib 150）的精确 LBA 边界、f2fs-shrink 安全目标字节数与带 CRC32 校验的主备新 GPT
python3 scripts/plan-tb321fu-sda17-gpt.py \
  --gib 32 \
  --primary-in "$BACKUP_DIR/sda-gpt-primary.bin" \
  --backup-in "$BACKUP_DIR/sda-gpt-backup.bin" \
  --out-dir "$BACKUP_DIR/sda17-32g-plan"

# 2. 基于第 2 步备份的原厂 boot<SLOT>.img 与 recovery<SLOT>.img 生成纯内存离线 GPT 自检/写入/回滚镜像
python3 scripts/pack-tb321fu-gpt-ramrec.py \
  --plan-dir "$BACKUP_DIR/sda17-32g-plan" \
  --boot-img "$BACKUP_DIR/boot${SLOT}.img" \
  --recovery-img "$BACKUP_DIR/recovery${SLOT}.img"

# 3. 先在 Bootloader Fastboot 下纯内存跑一次零写入自检（验证未挂载 /data 且当前线上 GPT 与备份 100% 一致）
adb -s "$SERIAL" reboot bootloader
fastboot -s "$SERIAL" boot "$BACKUP_DIR/sda17-32g-plan/ramrec_out/ramrec_check.img"

# 4. 回到原厂 Android：编译/推送 ../refs/UniXNU/scripts/dual_sys/f2fs-shrink.c，
#    先清理已解压 APEX 缓存，再按 sda17-gpt-plan.json 中的 safe_f2fs_shrink_bytes 缩容后**立刻**进 Bootloader（严禁中途重启进 Android！）
#    随后启动 ramrec_apply_bl.img，先写入并回读校验备份 GPT，再写入并回读校验主 GPT。
fastboot -s "$SERIAL" boot "$BACKUP_DIR/sda17-32g-plan/ramrec_out/ramrec_apply_bl.img"
fastboot -s "$SERIAL" reboot
```

分区落盘并确认原厂 Android 正常重启开机后，核验 `sda17` 边界进入驱动白名单：

```bash
python3 scripts/check-tb321fu-prereqs.py --serial "$SERIAL"
# 预期：sda17.ok = True（32.0 GiB ~ 150.0 GiB，last_4k = 123365119）
```

---

## 五、第 4 步：准备工作区、提取本机专有固件与传感器配置

本仓库**不包含**任何 Qualcomm / Lenovo 专有二进制或 Apple IPSW。推荐目录布局如下：

```text
workspace/
├── y700-gen3-macos/              # 本仓库（含 firmware/mu-silicium/ 下的 tb321fuPkg 与 upstream-pins.toml）
├── mu-silicium/                  # UEFI 固件树（uefi-sheng @ e0dcc11，由 build-tb321fu-uefi.py 自动覆盖 tb321fuPkg）
├── vendor_blobs/
│   ├── staged/                   # 按 proprietary-files.txt 提取并核对 SHA-256 的专有固件
│   └── vendor_extracted/etc/sensors/config/  # （可选）原厂 14 份 Kirby 传感器 JSON，用于原生 ALS/IMU
├── clt-ios-toolchain/            # iPhoneOS.sdk（若未装完整 Xcode）
└── refs/                         # 由 sync-tb321fu-deps.py 按 upstream-pins.toml 精确检出：
                                  # UniXNU (7b12379)、UniXNU-sm8650-common (0ecf7ae)、UniXNU-qvanise (c872724)、
                                  # UniXNU-sheng (639d6a0)、UniXNU-caihong (d6e55af)、NativeMetal (7b8620c)、
                                  # ShengUfs (8f7ea0f)、Ath12kWifi (61c3fac)、QcaBluetooth (a474093)
```

0. **一键拉取并校验全部上游开源依赖的精确锁定 commit**（参见 [`upstream-pins.toml`](../upstream-pins.toml)，避免上游分支漂移导致 XNU 补丁冲突，同时自动把 `firmware/mu-silicium/` 下的 `tb321fuPkg` 覆盖进 `../mu-silicium`）：
   ```bash
   python3 scripts/sync-tb321fu-deps.py --sync
   python3 scripts/sync-tb321fu-deps.py --check
   ```
1. 复制本地路径配置：
   ```bash
   cp local.toml.example local.toml
   ```
2. **一键提取本机 24 个专有固件（[`proprietary-files.txt`](../proprietary-files.txt)）与 14 份 Kirby 传感器 JSON 至 `../vendor_blobs/`**：
   - **方式 A（推荐，直接从已 Root 平板原厂 Android 只读提取 + 自动合并 PIL 分段 `adsp.mbn` / `adsp_dtb.mbn` + 自动拉取 14 份传感器 JSON + 全量 SHA-256 核对）**：
     ```bash
     python3 scripts/extract-tb321fu-blobs.py --serial "$SERIAL"
     ```
   - **方式 B（离线从官方 9008 线刷包提取 `NON-HLOS.bin` / `BTFM.bin` 中的 Wi-Fi、蓝牙与 ADSP 固件，再补齐 `vendor` 中的 4 个固件后校验）**：
     ```bash
     python3 scripts/extract-tb321fu-blobs.py --stock-image-dir /path/to/TB321FU_ZUX_1.5.10.184_Tool/image
     python3 scripts/extract-tb321fu-blobs.py --verify-only
     ```
   - *说明：若暂未提取 `/vendor/etc/sensors/config/` 下的 14 份 Kirby 传感器 JSON，[`scripts/stage-tb321fu-sensor-reg.py`](../scripts/stage-tb321fu-sensor-reg.py) 会自动生成空回退表，不影响基础编译。*
3. 生成本地 Adreno 750v2 固件头文件：
   ```bash
   python3 scripts/stage-tb321fu-adreno-fw.py
   ```

---

## 六、第 5 步：构建 UEFI、内核、VerifiedRoot 系统卷、NativeMetal V2 与启动镜像

```bash
# 0. 构建 TB321FU UEFI 固件 (SILICIUM_UEFI.fd, 3 MiB) 与 TianoCompress
env -u SDKROOT python3 scripts/build-tb321fu-uefi.py

# 1. 配置并构建 macOS 27.3 (26C5035r) arm64e 4K 内核
#    （build-tb321fu-macos27.py 会自动调用 prepare-tb321fu-kernel-deps.py 暂存 QcomIris / QcaBluetooth / Ath12kWifi）
cd ../refs/UniXNU
export PATH="/opt/homebrew/opt/llvm/bin:$PATH"
# 如仅安装了 Command Line Tools，取消下行注释：
# export UNIXNU_IOS_SDKROOT="$(cd ../.. && pwd)/clt-ios-toolchain/iPhoneOS.sdk"
./unixnu defconfig tb321fu_macos_defconfig -D ../../y700-gen3-macos --os macos-27
env -u SDKROOT ./unixnu build kernel --os macos-27

# 2. 从 Apple 26C5035r 原始 DMG 生成并做 RSA-3072 验签三张 .vroot 块哈希表（OS / SystemOS / App），
#    随后带 --object {OS,SystemOS,App}.vroot=... 构建精确 17,603,493,888 字节（4,197 × 4 MiB）的 userdata-root.img
cd ../../y700-gen3-macos
env -u SDKROOT python3 scripts/make-tb321fu-macos27-vroots.py --build-userdata
# （等价于先生成 .cache/vroot-26C5035r/{OS,SystemOS,App}.vroot，再在 ../refs/UniXNU 下执行：
#   env -u SDKROOT ./unixnu build userdata --os macos-27 \
#     --object OS.vroot=../../y700-gen3-macos/.cache/vroot-26C5035r/OS.vroot \
#     --object SystemOS.vroot=../../y700-gen3-macos/.cache/vroot-26C5035r/SystemOS.vroot \
#     --object App.vroot=../../y700-gen3-macos/.cache/vroot-26C5035r/App.vroot ）

# 3. 构建 NativeAdrenoMetal.bundle（首次运行会自动调用 build-tb321fu-mesa-compiler.py 编译 Mesa 85fda3b36405 静态库）、
#    UX/系统套件（含锁屏液态玻璃键盘）、Gate-2 运行时组件（absentd / diagd / ShengAudio HAL）与 Wi-Fi 运行时
#    （如有预编译着色器缓存可追加 --seed-pack .cache/nm-macos27/a750-air-cache.nmpack；首次构建无需该参数）
env -u SDKROOT python3 scripts/build-tb321fu-native-metal.py
env -u SDKROOT python3 scripts/build-tb321fu-ux-tools.py
env -u SDKROOT python3 scripts/stage-tb321fu-gate2-runtime.py
env -u SDKROOT python3 scripts/stage-tb321fu-wifi-runtime.py .cache/tb321fu-wifi-stage

# 4. 跑全量宿主机单元测试
env -u SDKROOT python3 -m unittest discover -s tests -p 'test_*.py' -v

# 5. 生成 APFS Data 种子（免 sudo；32 GiB sda17 用 --gib 13；150 GiB 扩容用 --gib 130）
OS_DMG="../refs/UniXNU/out/ipsw/26C5035r/141-22233-021.dmg"
env -u SDKROOT python3 scripts/make-macos-data-seed-nosudo.py "$OS_DMG" .cache/data-macos27-13g.dbr --gib 13
# （若已扩容至 150 GiB sda17，改为：--gib 130 输出 .cache/data-macos27-130g.dbr）

# 6. 打包首次建盘镜像（*_initdata.img）与日常发行版镜像（*_live.img，无 diagd）
env -u SDKROOT python3 scripts/pack-tb321fu-macos27-gate2.py \
  --tag wave6_release \
  --autoreset 180 \
  --data-seed .cache/data-macos27-13g.dbr
```

产出物位于 `../out_images/`：
- `tb321fu_macos27_wave6_release_initdata.img`（**仅首次建盘用一次**，初始化 APFS Data 卷）；
- `tb321fu_macos27_wave6_release_live.img`（**日常启动与双系统打包使用**，绝不清空 Data）。

---

## 七、第 6 步：12 项护栏流式写入 `userdata-root.img` 到 `sda17`

在原厂 Android Root ADB 下先跑只读 `--dry-run`，核对 `start` / `size` 与全部 12 项护栏通过后再执行首次写入（首次新建盘传 `--wipe-data`；存量升级务必用默认 `--preserve-data`）：

```bash
ROOT_IMG="../refs/UniXNU/out/tb321fu/macos-27.3-26C5035r/tb321fu_macos/userdata/userdata-root.img"

# 读取当前 sda17 的精确 512B 扇区参数
START512=$(adb -s "$SERIAL" shell "su -c 'cat /sys/class/block/sda17/start'" | tr -d '\r\n')
SIZE512=$(adb -s "$SERIAL" shell "su -c 'cat /sys/class/block/sda17/size'" | tr -d '\r\n')

# 预检和写入都沿用第 2 步备份时记录的 SLOT（_a 或 _b）。槽位不符时请暂停操作，核对备份记录。
# 1. 只读预检（0 字节写入）
python3 scripts/stream-tb321fu-sda17-root.py \
  --serial "$SERIAL" \
  --image "$ROOT_IMG" \
  --expected-slot "$SLOT" \
  --expected-start-512 "$START512" \
  --expected-size-512 "$SIZE512" \
  --wipe-data \
  --dry-run

# 2. 确认输出 "PASS all 12 pre-write guards" 后去掉 --dry-run 执行写入与片上 SHA-256 全量回读
python3 scripts/stream-tb321fu-sda17-root.py \
  --serial "$SERIAL" \
  --image "$ROOT_IMG" \
  --expected-slot "$SLOT" \
  --expected-start-512 "$START512" \
  --expected-size-512 "$SIZE512" \
  --wipe-data
```

---

## 八、第 7 步：首次初始化 APFS Data 卷并切回日常镜像

1. 进入 Bootloader Fastboot（`adb -s "$SERIAL" reboot bootloader`，或关机长按 **电源键 + 音量下键**）。
2. **仅此一次**使用 `*_initdata.img` 纯内存引导初始化持久化 APFS Data 卷（脚本强制要求显式 `--init-data-confirm` 防误清）：
   ```bash
   bash scripts/boot-tb321fu-macos.sh \
     --serial "$SERIAL" \
     --image ../out_images/tb321fu_macos27_wave6_release_initdata.img \
     --init-data-confirm
   ```
3. 首次进入 macOS 27.3 桌面后（默认账户 `unixnu`，初始密码 `unixnu`，建议立刻在终端执行 `passwd` 修改），确认桌面正常显示、触控与液态玻璃键盘工作正常，且 `tb321fu-bootguard` 在约 10 秒后自动解除看门狗。
4. 点击菜单栏  →「重新启动…」，随后**以后永远只使用 `*_live.img`**：
   - 想保持原厂 `boot_<slot>` 0 改动、插线启动 → 见 **[BOOT_GUIDE.md](BOOT_GUIDE.md)**；
   - 想脱线免电脑 3 秒菜单双系统切换 → 见 **[DUALBOOT_GUIDE.md](DUALBOOT_GUIDE.md)**。
