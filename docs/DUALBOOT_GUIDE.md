<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 持久化单分区 `boot_<slot>` 脱线免电脑双系统指南（Android 16 ↔ macOS 27.3）

本指南介绍如何为已完成 `0 → 1` 建盘（[`FIRST_TIME_INSTALL.md`](FIRST_TIME_INSTALL.md)）的 **Y700 三代（`TB321FU`）** 部署**实机冷启验通的单分区 `boot_<slot>` 脱线双系统**——以后无需插电脑，按电源键开机即可在 **3 秒可视化双系统菜单**中选择进入 macOS 27.3 或原厂 Android 16 + Magisk。

---

## ⚠️ 动手前必读：为什么 TB321FU 只能走 `boot_<slot>` 而严禁刷 `recovery_<slot>`

实机硬件与原厂镜像头剖析已证实：

| 分区 | 原厂格式 | `kernel_size` | `ramdisk_size` | ABL 实机行为 |
|---|:-:|---:|---:|---|
| `boot_<slot>` (`96 MiB`) | GKI Boot v4 + `AVBf` | `35.36 MiB` | `0` | **唯一合法内核加载源** |
| `recovery_<slot>` (`100 MiB`) | GKI Boot v4 + `AVBf` | **`0`** | **`16.17 MiB`** | **纯 ramdisk 分区**；直刷 `kernel_size>0` 镜像会被 ABL 拒启回弹 Fastboot 并置 `slot-unbootable=yes` |

因此，本仓库实现并验通了**单分区自包含 `boot_<slot>` 双系统方案**（[`tools/tb321fu-dualboot/`](../tools/tb321fu-dualboot/) + [`scripts/pack-tb321fu-dualboot.py`](../scripts/pack-tb321fu-dualboot.py)）：

| 内部组成 | 体积 | 作用 |
|---|---:|---|
| 裸机 ARM64 切换桩 | `16.2 KiB`（占 `64 KiB` 槽） | 零 `.got` / 零重定位 / MMU-off 对齐安全；直写 `0xD5100000` 显存渲染 3 秒菜单，监听 TB321FU SPMI 物理音量/电源键 |
| 发行版无 `diagd` macOS 27.3 | `~68.6 MiB` | 原样内嵌 `BootShim + UEFI FD + UNXNFAT1`（关闭 `:17321` 端口，`autoreset=0`） |
| LZ4-HC 原厂 Android 16 内核 | `15.82 MiB` | 运行时解压还原 `33.72 MiB` 比特级原厂内核 + 全量 IEEE CRC32 校验 + 30 指令 PIC 跳板回位启动 |
| AOSP AVB 1.0 哈希脚标（`AVB0` + `AVBf`） | 补齐至精确 `96.00 MiB` | `SHA256_RSA4096` 签名、继承原厂 `rollback_index` 与 `PROP` 描述符 |

**原厂功能 100% 保留**：
- **原厂 Recovery / RescueParty 0 改动**：检测到 Recovery 引导（`initrd >= 18 MiB` 或 `androidboot.mode=recovery`）自动跳过菜单秒进原厂内核 + `recovery_<slot>`；
- **关机充电 0 改动**：检测到 `#BOOTCONFIG` 中 `androidboot.mode=charger` 自动跳过菜单直进原厂关机充电；
- **Magisk `init_boot_<slot>` 0 改动**：原厂 Android Root 完整保留；
- **Fastboot 救砖入口 0 改动**：关机按 **电源 + 音量下** 在 `boot_<slot>` 运行前即进入 Fastboot。

---

## 前置安全检查（全部通过才可继续）

1. 已通过 [`BOOT_GUIDE.md`](BOOT_GUIDE.md) 用纯内存 `fastboot boot` 实机验通本次要刷入的**同一版发行版 `*_live.img`**；
2. 本地已保存并校验过原厂 `boot_<slot>.img` 与身份分区备份（`$BACKUP_DIR`）；
3. 电量 `>= 40%`，数据线连接在主 USB-C 口，且已知晓目标序列号 `<DEVICE_SERIAL>`。

---

## 标准 4 步部署流程（以活动槽 `b` 为例；如为 `a` 则替换为 `a`）

### 第 1 步：打包 96.00 MiB AVB 1.0 发行版双系统镜像

> 严禁传入含 `--dev-diagd` 的开发版镜像（打包脚本会默认拒绝）。

```bash
env -u SDKROOT python3 scripts/pack-tb321fu-dualboot.py \
  --stock-boot "$BACKUP_DIR/boot_b.img" \
  --macos-live ../out_images/tb321fu_macos27_wave6_als_lock_live.img \
  --output ../out_images/tb321fu_dualboot_wave6_150g_release.img \
  --default-os macos \
  --timeout-ms 3000

# 只读核验产物（必须显示 size=96.0 MiB, v4, AVBf=True, dev=False, initdata=False, boot_b_flashable=True）
python3 scripts/check-tb321fu-prereqs.py \
  --image ../out_images/tb321fu_dualboot_wave6_150g_release.img
```

### 第 2 步：首次刷盘前，先纯内存 `fastboot boot` 验通双路径（0 字节写盘）

进入 Bootloader Fastboot 后，先用纯内存引导确认 3 秒菜单可见、按键可切且 Android 与 macOS 两条路都能正常拉起：

```bash
SERIAL="<DEVICE_SERIAL>"
python3 scripts/check-tb321fu-prereqs.py --serial "$SERIAL" --backup-dir "$BACKUP_DIR"

# 纯内存测试（菜单出现后先测按音量下键进 Android，再回 Fastboot 测默认 3 秒进 macOS）
fastboot -s "$SERIAL" boot ../out_images/tb321fu_dualboot_wave6_150g_release.img
```

### 第 3 步：仅刷写活动槽 `boot_b`

回到 Bootloader Fastboot，确认 `is-userspace=no`、`unlocked=yes`、`current-slot=b`、`partition-size:boot_b=0x6000000` 后，**仅刷写 `boot_b`**（不动任何其他分区）：

```bash
python3 scripts/check-tb321fu-prereqs.py \
  --serial "$SERIAL" \
  --backup-dir "$BACKUP_DIR" \
  --image ../out_images/tb321fu_dualboot_wave6_150g_release.img

fastboot -s "$SERIAL" flash boot_b ../out_images/tb321fu_dualboot_wave6_150g_release.img
```

### 第 4 步（🔴 极其关键，不可跳过）：首启一次 Android 永久锁定 `slot-successful:b=yes`

> [!CAUTION]
> 执行 `fastboot flash boot_b` 后，ABL 会把 `slot-successful:b` 重置为 `no`（剩余尝试次数 `slot-retry-count=7`）。
> 如果不先进一次 Android 让 Android 启动框架写回 `slot-successful:b=yes`，连续直接启 macOS 7 次后会耗尽重试计数，触发 ABL 将槽位标记为 `slot-unbootable:b=yes`！

```bash
# 1. 重启并在 3 秒双系统菜单出现时立刻按「音量下键」选中 Android 16，进入 Android 桌面
fastboot -s "$SERIAL" reboot

# 2. 等待 Android 完整开机（boot_completed=1）后切回 Fastboot 核验锁槽结果
adb -s "$SERIAL" wait-for-device
adb -s "$SERIAL" reboot bootloader

# 3. 核验必须同时满足：slot-successful:b = yes 且 slot-unbootable:b = no
python3 scripts/check-tb321fu-prereqs.py --serial "$SERIAL"

# 4. 锁槽完成！拔掉数据线也可以冷启脱线直进新版 macOS 27.3
fastboot -s "$SERIAL" reboot
```

---

## 日常免电脑双系统按键说明

| 开机操作 | 结果 |
|---|---|
| 正常开机，3 秒内不按任何键 | 自动启动默认系统（**macOS 27.3**） |
| 3 秒菜单内按 **音量上 / 音量下** | 在 `macOS 27.3` ↔ `Android 16` 间切换高亮项 |
| 3 秒菜单内按 **电源键** | 立即启动当前高亮项（跳过剩余倒计时） |
| 关机时长按 **电源键 + 音量下键** | 直接进入 Bootloader Fastboot |
| 关机插充电器 | 自动跳过菜单，正常进入原厂关机充电动画 |

---

## 10 秒 100% 无损回滚原厂单系统

任何时候想彻底撤回双系统、恢复 100% 原厂 `boot_b`（不影响 `sda17` 数据，以后仍可随时用纯 `fastboot boot`）：

```bash
# 长按「电源键 + 音量下键」进入 Bootloader Fastboot
SERIAL="<DEVICE_SERIAL>"
fastboot -s "$SERIAL" flash boot_b "$BACKUP_DIR/boot_b.img"
fastboot -s "$SERIAL" set_active b   # 保持当前活动槽，确保 slot-unbootable:b=no
fastboot -s "$SERIAL" reboot
```
