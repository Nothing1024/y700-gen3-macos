<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Lenovo Legion Y700 Gen 3 (TB321FU) — 持久化刷入、双系统切换与无损升级指南

本指南专为 **联想拯救者 Y700 第三代（2025 / `TB321FU` / `kirby`，SM8650P / Adreno 750v2 / UFS 4.0）** 编写，完整覆盖：
- 本机硬件分区特性与红线边界（**切勿照搬 OPPO GBL/SuperFb 或 OnePlus 清盘脚本**）；
- 刷前全量只读备份与 9008 救砖底线核验；
- **纯内存零写盘引导（`fastboot boot`）** 与 **已真机验通的单分区 `boot_<slot>` 脱线免电脑双系统（3 秒可视化菜单 + AVB 1.0 签名，保留原厂 `recovery_<slot>` 与关机充电）**；
- **无损系统升级（`--preserve-data`）** 与 **实机已验证的存储扩容（C2：`sda17` 32 GiB → 150 GiB / 130 GiB APFS Data，含 F2FS 缩容防坑红线）**；
- 10 秒回滚与 9008 应急恢复流程。

---

## 1. TB321FU 分区特性与不可逾越的红线

与采用 OPPO GBL/SuperFb（`efisp`）或 OnePlus Stage-0 整盘重划的设备不同，TB321FU 采用标准高通 **XBL → ABL Android A/B 槽位**架构：

| 分区 | 实测容量 | 用途与安全边界 |
|---|---|---|
| `boot_a` / `boot_b` | `96.00 MiB` (`0x6000000`) | 原厂 Android GKI Boot v4 内核槽位（实测 `kernel_size=35.36 MiB, ramdisk_size=0`）；**默认保留活动槽 `boot_<slot>` 0 字节不动** |
| `recovery_a` / `recovery_b` | `100.00 MiB` (`0x6400000`) | **GKI Boot v4 纯 ramdisk 分区**（实测 `kernel_size=0, ramdisk_size=16.17 MiB`）；**实机已证实 ABL 拒绝直接引导 `kernel_size>0` 的独立 BootShim 镜像**（会安全回弹 Fastboot 并将当前槽置 `slot-unbootable=yes`） |
| `init_boot_<slot>` / `vendor_boot_<slot>` | `8 MiB` / `96 MiB` | 原厂 Android ramdisk / Magisk Root 所在分区；**严禁触碰** |
| `sda16` (`userdata`) | 原厂 F2FS（默认 ~424.8 GiB；扩容 C2 后 `306.818 GiB`） | 原厂 Android 用户数据区；驱动级锁定 **macOS 永不访问** |
| `sda17` (`unixnu`) | 独立 `32.00 GiB`（**实机已验证扩容至 `150.000 GiB`**） | macOS 27.3 独占分区（驱动动态硬锁 `first_lba ∈ [84043520..114976512], last_lba=123365119`）：`VerifiedRoot` 三窗口（~16.4 GiB）+ APFS `Data`（`13 GiB` / `130 GiB`）+ 加密 Swap |
| `misc` | `1.00 MiB` (`0x100000`) | `0x0000..0x07FF` 为 Android BCB；`0x8000+` 存有联想 OEM/SKU 数据（`roms`）；**严禁 `fastboot erase misc`** |
| `persist` / `fsg` / `modemst1` / `modemst2` / `devinfo` / `frp` / `keystore` / `bluetooth_*` | 身份与校准分区 | **🔴 绝对红线：任何脚本永不擦写！丢失且无备份将导致陀螺仪/Wi-Fi/蓝牙/SN 永久异常** |

### 红线与人工门禁
1. **永远带 `-s <DEVICE_SERIAL>`**：宿主机可能连接多台设备，所有 `adb` / `fastboot` 命令必须显式指定目标序列号。
2. **无备份不开刷**：执行任何 `fastboot flash` 或分区表修改前，必须先确认本机 EDL 身份分区备份、LUN0 主备 GPT 备份、以及待改写分区的原厂镜像（如 `recovery_<slot>.img` / `boot_<slot>.img`）均已落盘且 SHA-256 校验通过。
3. **不盲目 `fastboot set_active` 跨槽切换**：出厂常见非活动槽处于 `slot-unbootable:yes` 状态，强行换槽极易触发 AVB 校验失败或卡 Fastboot；仅在当前活动槽被 ABL 置为 `slot-unbootable=yes` 时，对**同一活动槽**执行 `fastboot set_active <当前槽>` 复位标志。
4. **严禁 `fastboot erase misc`**：会破坏联想 `0x8000+` 区域数据；若确需清零 BCB，只允许覆盖前 `2048` 字节。
5. **刷写途中严禁断电、拔线或中途强制开机**，操作期间电量须 `>= 40%`。
6. **严禁回锁 Bootloader（`flashing lock`）**：运行非原厂签名引导镜像时绝不可回锁 BL，否则必然爆红卡 Fastboot。
7. **9008 通路预验证**：确保已具备对应版本的官方 9008 线刷包，并知晓按键进 9008（彻底关机 → 按住音量上插数据线）及 `fastboot oem clearindex` 救砖底线。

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

| 方案 | 写入目标 | 原厂 Android 影响 | 免电脑启动 macOS | 回滚难度 | 当前状态与推荐 |
|---|---|---|:-:|---|---|
| **方案 0：纯内存零写盘引导（当前推荐）** | 无（`boot`/`recovery` 0 字节写盘） | 0 影响 | 需电脑 `fastboot boot`（约 11–18s 进桌面） | 无需回滚（重启即回原厂 Android） | **100% 真机验稳，日常首选** |
| **直刷 `recovery_<slot>`（已实机证伪）** | 活动槽 `recovery_<slot>` | 触发 `slot-unbootable=yes` 回弹 Fastboot | **不可行**（GKI Boot v4 `recovery` 为纯 ramdisk） | 10 秒刷回原厂 `recovery_<slot>.img` + `set_active <slot>` | **严禁使用**（见下方实机结论） |
| **方案 1：单分区 `boot_<slot>` 真·脱线双系统（已真机验通，推荐）** | 仅活动槽 `boot_<slot>`（`96 MiB` AVB 1.0 镜像） | 原厂 `recovery_<slot>` / Magisk `init_boot_<slot>` / 关机充电 0 改动 | **完全脱线支持**（3 秒可视化菜单：音量键切系统、电源键秒进） | **10 秒**刷回原厂 `boot_<slot>.img` | **日常免电脑双系统首选（已实机冷启验通）** |
| **方案 2：`sda17` 存储扩容（C2 门禁）** | 缩容 `sda16` F2FS + 重写 LUN0 GPT | Android 缩至 `306.818 GiB`（需提前全量备份个人数据） | 独立于引导方案，可自由组合 | 高风险人工门禁（见下方 F2FS 红线） | **已真机验通**（`150 GiB sda17` / `130 GiB` APFS Data） |

---

### 方案 0：纯内存零写盘启动（100% 真机验稳，当前推荐）

**永远使用发行版无 diagd 镜像**（`*_live.img`，不含 `:17321` 调试端口）：

```bash
fastboot -s "$SERIAL" boot out_images/tb321fu_macos27_wave5_150g_live.img
```

- 原厂 `boot_<slot>`、`recovery_<slot>`、`init_boot_<slot>` 全程 0 字节改动；macOS 用户文件、应用与配置全部持久化保存在独立分区 `sda17` 的 APFS `Data` 卷中，重启后自动 `Open::Resumed` 无损续接。
- 启动后内置看门狗 `tb321fu-bootguard` 会在 `WindowServer` 与 `NativeAdrenoMetal` 连续健康 10 秒后自动解除 `autoreset=180`，无需电脑持续连接。
- 如需返回原厂 Android，点击菜单栏  →「重新启动…」即可。

---

### 实机硬件验证结论：为何 TB321FU 不可直接刷入 `recovery_<slot>`

在 `TB321FU`（`ZUXOS 1.5.10.184` / Android 16，活动槽 `_b`）上通过原厂镜像头剖析与真机实测确认：

| 镜像 | Header 版本 | `kernel_size` | `ramdisk_size` | AVB 尾标 | ABL 行为 |
|---|:-:|---:|---:|---|---|
| 原厂 `boot_b.img` (`96 MiB`) | GKI v4 | `35.36 MiB` (`0x21b8a00`) | `0` | `AVBf` | 唯一内核加载源 |
| 原厂 `recovery_b.img` (`100 MiB`) | GKI v4 | **`0`** | **`16.17 MiB`** (`0xf6ac8c`) | `AVBf` | **纯 ramdisk 分区** |
| `tb321fu_macos27_*_live.img` (`68.56 MiB`) | GKI v4 | `68.56 MiB` (`0x448f000`) | `0` | 无 | `fastboot boot` 纯内存可正常启动 |

- **真机实测结果**：仅将发行版（无 `diagd`）`tb321fu_macos27_wave5_150g_live.img` 刷入 `recovery_b` 并执行 `fastboot reboot recovery` 后，TB321FU ABL 因 GKI Boot v4 规范要求内核必须来自 `boot_<slot>` 而拒绝加载 `recovery_b` 中的 `kernel_size>0` 载荷，**安全回弹至 Fastboot**，同时会将当前槽标记为 `slot-unbootable:b:yes`。
- **若已误刷 `recovery_<slot>`，10 秒 100% 无损恢复命令（实机已验证）**：

```bash
# 以活动槽 b 为例（切勿对非活动槽执行 set_active！）
fastboot -s "$SERIAL" flash recovery_b "$BACKUP_DIR/recovery_b.img"
fastboot -s "$SERIAL" set_active b   # 关键：将 slot-unbootable:b 复位为 no，不换槽
fastboot -s "$SERIAL" reboot         # 首次会进入原厂 Recovery 消费残留的 boot-recovery BCB，随后选择 Reboot 或执行 adb reboot 即回原厂 Android
```

---

### 方案 1（已 100% 真机冷启验通）：单分区 `boot_<slot>` 真·脱线免电脑双系统

由于 TB321FU ABL 仅从 `boot_<slot>` 加载内核且 `vbmeta_<slot>` 对 `boot` 使用链式 AVB 描述符，本仓库实现了**单分区自包含 `boot_<slot>` 脱线双系统引导器**（[`tools/tb321fu-dualboot/`](../tools/tb321fu-dualboot/) + [`scripts/pack-tb321fu-dualboot.py`](../scripts/pack-tb321fu-dualboot.py)）：

| 组成 | 体积 | 说明 |
|---|---:|---|
| 裸机 ARM64 双系统切换桩 | `16.2 KiB`（占 `64 KiB` 槽） | 零重定位、零 `.got`、零 SIMD、`MMU-off` 严格对齐安全；直写 `0xD5100000` 持续闪屏显存渲染 3 秒菜单，读取 TB321FU SPMI 硬件按键（音量上/下切换、电源键立即确认） |
| 发行版无 `diagd` macOS 27.3 载荷 | `68.56 MiB` | 原样内嵌 `BootShim + UEFI FD + UNXNFAT1`（`17321` 调试端口关闭） |
| LZ4-HC 压缩原厂 Android 16 内核 | `15.82 MiB` | 解压为 `33.72 MiB` 比特级原厂内核并校验全量 IEEE CRC32，再通过 30 指令 PIC 跳板精准回位启动 |
| AOSP AVB 1.0 哈希脚标（`AVB0` + `AVBf`） | `2.44 KiB`（补齐至 `96.00 MiB`） | `SHA256_RSA4096` 签名、继承原厂 `rollback_index` 与 `PROP` 描述符，彻底避免 `libavb` `ERROR_INVALID_METADATA`（`Load Error`） |

**原生模式无损保留**：
- **原厂 Recovery / RescueParty 100% 保留**：检测到 Recovery 启动（`initrd >= 18 MiB` 或 `androidboot.mode=recovery`）时自动跳过菜单、零延迟直进原厂内核 + 原厂 `recovery_<slot>`；
- **关机充电 100% 保留**：检测到 `#BOOTCONFIG\n` 中 `androidboot.mode=charger` 时自动跳过菜单直进原厂充电模式；
- **Fastboot 救砖底线 100% 保留**：关机按 **电源 + 音量下** 在 `boot_<slot>` 运行前即进入 Fastboot。

#### 打包、纯内存双路验稳、刷入与锁定 `slot-successful`（标准 4 步）

```bash
# 第 1 步：打包 AVB 1.0 签名的 96.00 MiB 发行版双系统 boot_b 镜像（默认 3 秒自动进 macOS，音量键切 Android）
env -u SDKROOT python3 scripts/pack-tb321fu-dualboot.py \
  --stock-boot "$BACKUP_DIR/boot_b.img" \
  --macos-live ../out_images/tb321fu_macos27_wave5_150g_live.img \
  --output ../out_images/tb321fu_dualboot_wave5_150g_release.img \
  --default-os macos \
  --timeout-ms 3000

# 第 2 步：首次动盘前，务必先用纯内存 fastboot boot 分别验通 Android 与 macOS 两条路（0 字节写盘）
fastboot -s "$SERIAL" boot ../out_images/tb321fu_dualboot_wave5_150g_release.img

# 第 3 步：双路验证无误后，仅刷写活动槽 boot_b（切勿刷入含 diagd 的开发版！）
fastboot -s "$SERIAL" flash boot_b ../out_images/tb321fu_dualboot_wave5_150g_release.img

# 第 4 步（🔴 极其关键）：刷完 boot_b 后必须先启动一次 Android！
# fastboot flash boot_b 会把 slot-successful:b 重置为 no；先在菜单按音量键进一次 Android 桌面，
# 让系统自动写入 slot-successful:b=yes（可用 fastboot getvar slot-successful:b 确认），
# 此后即可无限次默认直进 macOS，彻底杜绝连续启 macOS 7 次触发 slot-unbootable=yes！
fastboot -s "$SERIAL" reboot
```

#### 10 秒 100% 无损回滚原厂单系统

```bash
# 长按电源键 + 音量下键进入 Bootloader Fastboot
fastboot -s "$SERIAL" flash boot_b "$BACKUP_DIR/boot_b.img"
fastboot -s "$SERIAL" set_active b   # 保持在当前活动槽，确保 slot-unbootable:b=no
fastboot -s "$SERIAL" reboot
```

---

### 方案 2（已真机验通，人工门禁 C2）：`sda17` 存储扩容（32 GiB → 150 GiB）

本仓库已实现**驱动级 32–150 GiB 动态 `sda17` 分区硬锁**（`Tb321fuPartition.h` + `RootLayout.h` 在校验 LUN0 主 GPT CRC32 与 `sda16` 零重叠后，运行时锁定 `first_lba ∈ [84043520..114976512], last_lba=123365119, index=16`）与高达 `132 GiB` 的 APFS Data 种子生成器。真机实测结果：

- `sda16` (`userdata`)：`306.818 GiB`（`start512=28904768`, `size512=643443392`），Android 16 正常运行；
- `sda17` (`unixnu`)：`150.000 GiB`（`first_4k=84043520`, `last_4k=123365119`, `start512=672348160`, `size512=314572800`）；
- macOS `/System/Volumes/Data`：**`130 GiB` 总容量 / `128 GiB` 可用**，跨重启 `Open::Resumed` 持久校验通过。

> [!CAUTION]
> **动盘前必读三条真机实测红线（红线 R6 / 人工卡点 C2）**：
> 1. **必须先全量备份 Android 与 macOS 全部个人文件**：恢复 GPT 无法撤销已执行的 F2FS 块迁移。
> 2. **严禁在 `f2fs-shrink` 与 `ramrec_apply` 写 GPT 之间启动 Android**：Android `fs_mgr` 的 `resize` 标志会在开机瞬间把 F2FS 重新撑回原 `sda16` 大小，若此时直接写新 GPT 会造成文件系统截断！正确原子顺序必须是：`f2fs-shrink`（缩至新 `sda16` 边界再留 ≥2 MiB 余量）→ **立刻 `adb reboot bootloader`** → 纯内存 Recovery 执行 GPT 改写，**中间 0 次进入 Android**。
> 3. **`f2fs-shrink` 前后务必清理 `/data/apex/decompressed/*.decompressed.apex` 一次性缓存**：真机 kmsg 根因诊断证实，Linux 6.1 在 `dm-default-key` 加密 F2FS 上执行在线 `F2FS_IOC_RESIZE_FS` 时，可能损坏处于 loop 挂载状态的已解压 APEX 缓存中的单个数据块（触发 `dm-verity: data block is corrupted` → `verity_handle_err` → `PS_HOLD HARD_RESET` 循环并进入原厂 Recovery RescueParty）。该目录属于开机自动从只读 `/system/apex/*.capex` 重新解压的缓存，缩容前清理可规避该问题；即便极端情况下触发 RescueParty，原厂 Recovery 仅格式化 `sda16`，**不会破坏已扩好的 150 GiB GPT 与 `sda17` macOS 数据**。

核心操作流程（务必人工逐步核对输出，严禁盲跑）：
1. 全量备份 LUN0 主备 GPT、Android 全部重要个人文件与 macOS `/Users/unixnu` 个人文件；
2. 校验 `sda1..sda15` 字节完全不变、`sda16` 起始 LBA 与 GUID 不变、`sda17` 终止 LBA 与 GUID 不变、1 MiB 对齐且主备 GPT CRC32 校验通过（推荐先用纯内存只读 dry-run 镜像预检）；
3. 清理 `/data/apex/decompressed/*.decompressed.apex`，执行 F2FS 在线缩容至严格小于新 `sda16` 上限（留 ≥2 MiB 余量），**不要重启进 Android，直接 `adb reboot bootloader`**；
4. 用纯内存 Recovery 镜像原子写入新备表与主表并校验 GPT SHA-256；
5. 重启进入 Android 确认原厂系统与 `sda16`（`~307 GiB`）正常；
6. 使用 `scripts/stream-tb321fu-sda17-root.py --wipe-data` 重新流式写入 `17.6 GiB` 的 `userdata-root.img`（含 12 项护栏与全盘 SHA-256 回读），随后通过 `*_initdata.img` 初始化 `130 GiB` APFS Data 卷，再切回 `*_live.img` 正常使用。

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
   - 在 Fastboot 下先还原原厂 `recovery_<slot>.img`（或 `boot_<slot>.img`），检查 `fastboot getvar slot-unbootable:<slot>`；若为 `yes`，对**当前活动槽**执行 `fastboot -s "$SERIAL" set_active <slot>` 复位标志（切勿跨槽切换），必要时执行幂等清回滚：`fastboot -s "$SERIAL" oem clearindex`；
   - **切勿在未恢复原厂镜像前尝试回锁 Bootloader**。
3. **极端情况（9008 线刷救砖）**：
   - 彻底关机 → 按住音量上键插入数据线进入 Qualcomm 9008（EDL）端口；
   - 使用与本机版本匹配的官方 9008 线刷包写回系统，**严禁勾选擦除 `persist` / `fsg` / `modemst1` / `modemst2` / `devinfo`**；
   - 救回后务必按 7 项验收红线核验：无爆红正常开机、陀螺仪、Wi-Fi、蓝牙、SN、相机与触控全部正常。
