<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Lenovo Legion Y700 Gen 3 (TB321FU) — 持久化刷入、双系统切换与无损升级指南

本指南专为 **联想拯救者 Y700 第三代（2025 / `TB321FU` / `kirby`，SM8650P / Adreno 750v2 / UFS 4.0）** 编写，完整覆盖：
- 本机硬件分区特性与红线边界（**切勿照搬 OPPO GBL/SuperFb 或 OnePlus 清盘脚本**）；
- 刷前全量只读备份与 9008 救砖底线核验；
- **纯内存零写盘引导** vs **脱线免电脑双系统持久化（`recovery_<slot>` 方案）**；
- **无损系统升级（`--preserve-data`）** 与 **可选存储扩容（C2：`sda17` 32 GiB → 150 GiB）**；
- 10 秒回滚与 9008 应急恢复流程。

---

## 1. TB321FU 分区特性与不可逾越的红线

与采用 OPPO GBL/SuperFb（`efisp`）或 OnePlus Stage-0 整盘重划的设备不同，TB321FU 采用标准高通 **XBL → ABL Android A/B 槽位**架构：

| 分区 | 实测容量 | 用途与安全边界 |
|---|---|---|
| `boot_a` / `boot_b` | `96.00 MiB` (`0x6000000`) | 原厂 Android 内核槽位；**默认保留活动槽 `boot_<slot>` 0 字节不动** |
| `recovery_a` / `recovery_b` | `100.00 MiB` (`0x6400000`) | 活动槽恢复分区；macOS 27.3 UNXNFAT1 压缩启动镜像仅 **~68.6 MiB**，可宽裕容纳 |
| `init_boot_<slot>` / `vendor_boot_<slot>` | `8 MiB` / `96 MiB` | 原厂 Android ramdisk / Magisk Root 所在分区；**严禁触碰** |
| `sda16` (`userdata`) | 原厂 F2FS（约 424.8 GiB） | 原厂 Android 用户数据区；驱动级锁定 **macOS 永不访问** |
| `sda17` (`unixnu`) | 独立 `32.00 GiB`（可选扩容至 `150 GiB`） | macOS 27.3 独占分区：`VerifiedRoot` 三窗口（~16.4 GiB）+ APFS `Data` + 加密 Swap |
| `persist` / `fsg` / `modemst1` / `modemst2` / `devinfo` / `frp` / `keystore` / `bluetooth_*` | 身份与校准分区 | **🔴 绝对红线：任何脚本永不擦写！丢失且无备份将导致陀螺仪/Wi-Fi/蓝牙/SN 永久异常** |

### 红线与人工门禁
1. **永远带 `-s <DEVICE_SERIAL>`**：宿主机可能连接多台设备，所有 `adb` / `fastboot` 命令必须显式指定目标序列号。
2. **无备份不开刷**：执行任何 `fastboot flash` 或分区表修改前，必须先确认本机 EDL 身份分区备份、LUN0 主备 GPT 备份、以及待改写分区的原厂镜像（如 `recovery_<slot>.img`）均已落盘且 SHA-256 校验通过。
3. **不盲目 `fastboot set_active` 换槽**：在未同步另一槽 `vbmeta` / `super` 时强行换槽容易触发 AVB 校验失败或爆红；优先停留在当前原厂活动槽操作。
4. **刷写途中严禁断电、拔线或中途强制开机**，操作期间电量须 `>= 40%`。
5. **严禁回锁 Bootloader（`flashing lock`）**：运行非原厂签名引导镜像时绝不可回锁 BL，否则必然爆红卡 Fastboot。
6. **9008 通路预验证**：确保已具备对应版本的官方 9008 线刷包，并知晓按键进 9008（彻底关机 → 按住音量上插数据线）及 `fastboot oem clearindex` 救砖底线。

---

## 2. 刷前必做：全量只读备份与环境体检

在原厂 Android（已开启 USB 调试与 Root）下执行只读体检与关键分区备份：

```bash
SERIAL="<DEVICE_SERIAL>"
BACKUP_DIR="tb321fu-backup-$(date +%Y%m%d)"
mkdir -p "$BACKUP_DIR"

# 1. 核验当前活动槽与关键分区大小（只读）
adb -s "$SERIAL" shell "su -c 'getprop ro.boot.slot_suffix; ls -l /dev/block/by-name/unixnu'"
SLOT=$(adb -s "$SERIAL" shell "getprop ro.boot.slot_suffix" | tr -d '\r\n')
echo "Active slot: ${SLOT}"   # 常见为 _b 或 _a

# 2. 备份 LUN0 主/备 GPT、活动槽 boot/recovery/init_boot/vbmeta 与身份分区（只读）
adb -s "$SERIAL" shell "su -c '
  mkdir -p /data/local/tmp/bk
  dd if=/dev/block/sda of=/data/local/tmp/bk/sda-gpt-primary.bin bs=4096 count=6
  LAST_LBA=\$((\$(blockdev --getsize64 /dev/block/sda) / 4096))
  dd if=/dev/block/sda of=/data/local/tmp/bk/sda-gpt-backup.bin bs=4096 skip=\$((LAST_LBA - 5)) count=5
  for p in boot${SLOT} recovery${SLOT} init_boot${SLOT} vbmeta${SLOT} vbmeta_system${SLOT} persist fsg modemst1 modemst2 devinfo; do
    dd if=/dev/block/by-name/\$p of=/data/local/tmp/bk/\${p}.img bs=4194304
  done
'"
adb -s "$SERIAL" pull /data/local/tmp/bk/. "$BACKUP_DIR/"
adb -s "$SERIAL" shell "su -c 'rm -rf /data/local/tmp/bk'"
shasum -a 256 "$BACKUP_DIR"/* > "$BACKUP_DIR/SHA256SUMS.txt"
cat "$BACKUP_DIR/SHA256SUMS.txt"
```

进入 Bootloader Fastboot 后再做 4 项硬前置核对：

```bash
adb -s "$SERIAL" reboot bootloader
fastboot -s "$SERIAL" getvar is-userspace 2>&1             # 必须为 no（bootloader fastboot，非 fastbootd）
fastboot -s "$SERIAL" getvar unlocked 2>&1                 # 必须为 yes
fastboot -s "$SERIAL" getvar current-slot 2>&1             # 记录为 a 或 b
fastboot -s "$SERIAL" getvar partition-size:recovery_b 2>&1 # 应为 0x6400000 (100 MiB)；若槽位为 a 则查 recovery_a
```

---

## 3. 启动与持久化方案选型

### 方案对比

| 方案 | 写入目标 | 原厂 Android 影响 | 免电脑启动 macOS | 回滚难度 | 推荐阶段 |
|---|---|---|:-:|---|---|
| **方案 0：纯内存启动** | 无（0 字节写盘） | 0 影响 | 需电脑 `fastboot boot` | 无需回滚（重启即回 Android） | 每次新镜像**首次验稳必走** |
| **方案 1：`recovery_<slot>` 持久化（推荐）** | 仅活动槽 `recovery_<slot>`（100 MiB） | `boot_<slot>` 0 改动、不换槽、Root/数据零影响 | **支持**（`reboot recovery` / 实体组合键） | **10 秒** `fastboot flash recovery_<slot>` 还原原厂备份 | **日常免电脑双系统首选** |
| **方案 2：`sda17` 存储扩容（C2 门禁）** | 缩容 `sda16` F2FS + 重写 LUN0 GPT | Android 空间缩减（如 425 → 306.8 GiB），保留原厂数据 | 独立于引导方案，可按需组合 | 高风险人工门禁（需完整数据备份） | 需更大 macOS Data 卷（~132 GiB）时 |

---

### 方案 0：纯内存零写盘启动（推荐先验稳）

**永远使用发行版无 diagd 镜像**（`*_live.img`，不含 `:17321` 调试端口）：

```bash
fastboot -s "$SERIAL" boot out_images/tb321fu_macos27_wave5_smooth_live.img
```

- 启动后内置看门狗 `tb321fu-bootguard` 会在 `WindowServer` 与 `NativeAdrenoMetal` 连续健康 10 秒后自动解除 `autoreset=180`，无需电脑干预。
- 如需返回 Android，点击菜单栏  →「重新启动…」即可。

---

### 方案 1：脱线免电脑双系统（写入活动槽 `recovery_<slot>`）

> [!IMPORTANT]
> 1. 仅写入**发行版无 diagd 镜像**（如 `tb321fu_macos27_wave5_smooth_live.img`，约 `68.56 MiB < 100 MiB`），严禁将开启了远程调试端口的开发版（`*_dev_live.img`）长期固化到分区。
> 2. 写入前必须确保已在方案 0 纯内存验证该镜像可正常进入桌面且 `tb321fu-bootguard` 解除看门狗。
> 3. 首次刷入 `recovery_<slot>` 请在电脑旁连接 USB 线完成验证，确认本机 ABL 能正常以 BootShim 入口拉起 `recovery_<slot>` 中的 Android Boot v4 镜像。

#### 第 1 步：确认镜像体积并刷入活动槽 `recovery_<slot>`

以活动槽为 `b`（`recovery_b`）为例（若 `current-slot` 为 `a` 则替换为 `recovery_a`）：

```bash
IMG="out_images/tb321fu_macos27_wave5_smooth_live.img"
# 校验镜像严格小于 100 MiB (104,857,600 bytes)
test "$(stat -f%z "$IMG")" -lt 104857600 || { echo "Image exceeds recovery partition!"; exit 1; }

# 仅刷写 recovery_b，绝对不动 boot_b / init_boot_b / vbmeta_b / sda16
fastboot -s "$SERIAL" flash recovery_b "$IMG"

# 立刻在电脑旁测试从 recovery_b 冷启进入 macOS 27.3
fastboot -s "$SERIAL" reboot recovery
```

#### 第 2 步：双系统日常脱线切换方式

- **正常按电源键开机**：直接进入原厂 Android（`boot_<slot>` 零改动）。
- **免电脑从 Android 进入 macOS 27.3**：
  - 方式 A（桌面一键）：在 Android 上用 Root 快捷方式 / Termux Widget / Magisk 磁贴执行：
    ```sh
    su -c 'reboot recovery'
    ```
  - 方式 B（关机实体键）：彻底关机状态下按住本机 Recovery 组合键（`recovery-hotkey=1`，电源键 + 音量上键）开机进入 `recovery_<slot>`。
- **从 macOS 27.3 切回 Android**：
  - 点击左上角  →「重新启动…」，或在终端执行 `sudo reboot` → 自动回到默认原厂 Android `boot_<slot>`。

#### 第 3 步：10 秒 100% 无损回滚（或 ABL 拒载时的恢复）

若首次验证发现特定版本 ABL 未按 BootShim 入口引导 `recovery_<slot>`，或你随时希望恢复原厂 Recovery / TWRP：

```bash
# 长按电源键 + 音量下键 10 秒进入 Bootloader Fastboot
fastboot -s "$SERIAL" flash recovery_b "$BACKUP_DIR/recovery_b.img"
fastboot -s "$SERIAL" reboot
```

原厂 Android 系统、数据与分区表全程 0 字节变动。

---

### 方案 2（可选，人工门禁 C2）：`sda17` 存储扩容（32 GiB → 150 GiB）

> [!CAUTION]
> **属于红线 R6 / 人工卡点 C2（在线缩容 Android F2FS + 改写 LUN0 GPT）**：
> 1. 恢复 GPT 无法撤销已执行的 F2FS 数据块迁移，动盘前务必**备份 Android 内全部重要个人文件**与 **macOS Data 内全部个人文件**。
> 2. 必须先在只读预检阶段确认 `sda1..sda15` 字节完全不变、`sda16` 起始 LBA 与 GUID 不变、`sda17` 终止 LBA 与 GUID 不变、1 MiB 对齐且主备 GPT CRC32 校验通过。
> 3. 扩容前建议先在纯内存或方案 1 下验证现有 32 GiB `sda17` 运行满足预期，确实需要约 132 GiB macOS Data 空间（如安装 Xcode CLT / 大型开发工具 / 游戏）时再执行。

核心步骤概要（务必人工逐步核对输出，严禁盲跑）：
1. 备份 LUN0 主备 GPT 与原厂 `sda16`/`sda17` 关键个人数据；
2. 在离线 Recovery 环境下校验 Android `sda16` F2FS 文件系统健康（`fsck.f2fs`），确认已用空间远小于目标容量（如实测 33 GiB ≪ 306.8 GiB）；
3. 先缩容 F2FS 文件系统边界至新 `sda16` 上限以内，再按预检通过的二进制 GPT 写入备表与主表并 `sgdisk --verify /dev/block/sda`；
4. 重启进入 Android 确认原厂系统与数据完好；
5. 重新流式写入 `sda17` 的 `VerifiedRoot` 系统窗口并初始化大容量 APFS Data 种子，完成首次引导验证。

---

## 4. 无损系统窗口升级（保留全部 macOS 个人数据）

当需要升级同一大版本或跨小版本（如 `26C5035r → 26C62`）的 `sda17` 系统镜像时，使用 [`scripts/stream-tb321fu-sda17-root.py`](../scripts/stream-tb321fu-sda17-root.py)。该脚本默认启用 `--preserve-data` 与 **12 项写前物理护栏**（校验设备序列号、仅允许 `PARTN=17 / PARTNAME=unixnu`、精确比对 LBA 起止扇区、拒绝覆盖 `DATA_WINDOW_START_BYTES = 17,603,493,888 B` 之后的 APFS Data 卷）：

```bash
# 1. 先执行只读 Dry-Run（0 字节写入，校验全部 12 项护栏）
python3 scripts/stream-tb321fu-sda17-root.py \
  --serial "$SERIAL" \
  --image /path/to/userdata-root.img \
  --expected-start-512 <SDA17_START_512> \
  --expected-size-512 <SDA17_SIZE_512> \
  --preserve-data \
  --dry-run

# 2. 确认输出 "PASS all 12 pre-write guards" 后去掉 --dry-run 执行无损流式写入与全盘 SHA-256 回读核验
python3 scripts/stream-tb321fu-sda17-root.py \
  --serial "$SERIAL" \
  --image /path/to/userdata-root.img \
  --expected-start-512 <SDA17_START_512> \
  --expected-size-512 <SDA17_SIZE_512> \
  --preserve-data
```

跨版本（`26C5035r → 26C62`）迁移的内核夹具与 `text_fixups` 核验清单另见 [`docs/wave5c-26c62-readiness.md`](wave5c-26c62-readiness.md)。

---

## 5. 日常使用速查与排障 / 救砖应急

### 日常使用速查
- **默认管理员账户**：用户名 `unixnu`，初始密码 `unixnu`（建议首次登录后在终端执行 `passwd` 修改）。
- **液态玻璃拼音软键盘（`tb321fu-liquidkbd`）**：
  - 底部边缘上滑、点击顶栏 `Y700` 状态图标里的键盘开关即可呼出；点击右下角 `⌨` 收起；
  - 点左下角 `EN` / `中` 切换中英文拼音；点候选栏右侧 `◐ / ○` 可在**液态玻璃透明**与**轻量纯色磨砂**（降低背景视频/网页模糊 CPU 开销）间一键切换；接入外置 USB/蓝牙键盘时自动隐藏。
- **11 项原生触控板手势**：状态栏 `Y700` 图标或四指手势可在「直触模式」与「触控板模式」之间切换。
- **Safari 解锁 120 Hz 网页刷新**：Safari 默认开启 60 fps 网页节能限制，可在「Safari 设置 → 高级 → 勾选显示开发者功能 → 菜单栏 开发 → Feature Flags」取消勾选 `Prefer Page Rendering Updates near 60fps`。
- **80% 电池保护与护眼色温**：通过菜单栏 `Y700`（`Tb321fuStatus.app`）或 `sysctl -w kern.tb321fu.charge_limit=80` / `sysctl -w kern.tb321fu.nightshift=50` 实时调节。
- **采集脱敏排障日志**：在平板终端运行 `/private/var/ngpu/bin/tb321fu-collect-diag`，自动生成不含序列号与密钥的脱敏报告。

### 排障与 9008 救砖应急底线
1. **macOS 启动卡死或黑屏**：保持供电等待 180 秒，内置看门狗（`autoreset=180`）会自动重启回原厂 Android；或长按电源键 + 音量下键 10 秒进入 Fastboot。
2. **刷机后爆红或卡 Fastboot**：
   - 在 Fastboot 下先还原原厂 `recovery_<slot>.img` 或执行幂等清回滚：`fastboot -s "$SERIAL" oem clearindex`；
   - **切勿在未恢复原厂镜像前尝试回锁 Bootloader**。
3. **极端情况（9008 线刷救砖）**：
   - 彻底关机 → 按住音量上键插入数据线进入 Qualcomm 9008（EDL）端口；
   - 使用与本机版本匹配的官方 9008 线刷包写回系统，**严禁勾选擦除 `persist` / `fsg` / `modemst1` / `modemst2` / `devinfo`**；
   - 救回后务必按 7 项验收红线核验：无爆红正常开机、陀螺仪、Wi-Fi、蓝牙、SN、相机与触控全部正常。
