<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 纯内存零写盘快速启动指南（`fastboot boot`）

本指南适用于**已经完成 `0 → 1` 建盘**（[`FIRST_TIME_INSTALL.md`](FIRST_TIME_INSTALL.md)）、希望**保持原厂 `boot_<slot>` 与 `recovery_<slot>` 全程 0 字节改动**、通过数据线按需拉起原生 macOS 27.3 的用户。

- **0 写盘安全特性**：原厂 Android 引导分区一字节不改；重启即秒回原厂 Android。
- **数据完全持久化**：你的 macOS 文件、应用、设置与登录态保存在独立的 `sda17` APFS `Data` 卷中，每次 `fastboot boot *_live.img` 自动 `Open::Resumed` 无损续接。
- **启动后即可拔线**：内置 `tb321fu-bootguard` 在 `WindowServer` 与 `NativeAdrenoMetal` 连续健康 10 秒后自动解除 `autoreset` 看门狗，无需电脑持续连接。

---

## 一、如何进入 Bootloader Fastboot

任选其一（**注意：Y700 三代拥有双 USB-C 接口，Bootloader Fastboot 仅在主接口正常枚举；若 `fastboot devices` 为空请换另一个 C 口或重新插拔**）：

1. **在 Android 下（已开 USB 调试）**：
   ```bash
   adb -s <DEVICE_SERIAL> reboot bootloader
   ```
2. **在关机或任意状态下（物理按键）**：
   - 长按 **「电源键 + 音量下键」** 约 8–10 秒，直到屏幕出现 Fastboot 界面即可松手。

---

## 二、第 1 步：只读自检（推荐）

每次启动或排查连线时，先跑只读体检确认处于 Bootloader Fastboot（`is-userspace=no`）、已解锁（`unlocked=yes`）且目标镜像为无 `diagd` 发行版 `*_live.img`：

```bash
python3 scripts/check-tb321fu-prereqs.py \
  --serial <DEVICE_SERIAL> \
  --image ../out_images/tb321fu_macos27_wave6_als_lock_live.img
```

---

## 三、第 2 步：一键纯内存启动

### 方式 1（推荐）：使用防呆引导脚本（严禁 `flash`、自动拦截误传 `initdata` / `dev` 镜像）

```bash
# （可选）先 Dry-Run 只做校验不启动
bash scripts/boot-tb321fu-macos.sh \
  --serial <DEVICE_SERIAL> \
  --image ../out_images/tb321fu_macos27_wave6_als_lock_live.img \
  --dry-run

# 正式纯内存启动（约 15–20 秒进入 macOS 27.3 桌面）
bash scripts/boot-tb321fu-macos.sh \
  --serial <DEVICE_SERIAL> \
  --image ../out_images/tb321fu_macos27_wave6_als_lock_live.img
```

### 方式 2：手动 `fastboot boot` 命令

```bash
# 确认目标序列号在线且使用 *_live.img（切勿使用 *_initdata.img，严禁写错成 fastboot flash！）
fastboot -s <DEVICE_SERIAL> boot ../out_images/tb321fu_macos27_wave6_als_lock_live.img
```

> [!WARNING]
> **日常启动严禁使用 `*_initdata.img`！** `*_initdata.img` 内含 `data-reset=1`，会清空并重建 `sda17` 上的 APFS `Data` 卷。使用 `scripts/boot-tb321fu-macos.sh` 会自动拦截任何文件名含 `initdata` 的镜像。

---

## 四、macOS 27.3 日常使用速查

- **默认账户**：用户名 `unixnu`，初始密码 `unixnu`（建议首次登录后在终端执行 `passwd` 修改）。
- **切回原厂 Android**：点击菜单栏  →「重新启动…」即可（纯 `boot` 模式下直接回到原厂 Android）。
- **液态玻璃拼音软键盘与锁屏输入（`tb321fu-liquidkbd`）**：
  - **桌面呼出/收起**：五指轻点、或点击顶部菜单栏 `Y700` 图标切换键盘；点右下角 `⌨` 收起；插入外接 USB / 蓝牙键盘时自动隐藏；
  - **中英文与玻璃/轻量背景**：左下角 `EN` / `中` 切换内置拼音；候选栏右侧 `◐ / ○` 切换液态玻璃透明或轻量纯色磨砂；
  - **锁屏 / LoginWindow 自动弹出**：锁屏且未接外置键盘时，液态玻璃键盘自动悬浮在锁屏密码框正上方（通过原生 `IOHIDUserDevice` 虚拟内建键盘输入密码并按 `⏎` 解锁），解锁瞬间自动收起并销毁虚拟键盘。
- **自动亮度与更亮背光曲线**：
  - 内置 Sensortek `stk3a5x` 环境光传感器驱动原生 `AppleHIDALSService` / `corebrightnessd` 自动调光（支持系统设置 → 显示器中的自动亮度开关与手动滑块，默认曲线中点 `LmidProduct=280`）。
- **11 项原生触控与触控板模式**：
  - 四指轻点（或菜单栏 `Y700` 图标）在「直触模式」与「触控板模式」间切换；支持三指上/下/左/右切任务视图与桌面、四指捏合/展开等。
- **Safari 解锁 120 Hz 网页刷新**：
  - 「Safari 设置 → 高级 → 勾选显示开发者功能 → 菜单栏 开发 → Feature Flags」取消勾选 `Prefer Page Rendering Updates near 60fps`。
- **80% 电池充电上限与硬件护眼色温**：
  - 菜单栏 `Y700`（`Tb321fuStatus.app`）调节，或终端执行：
    ```bash
    sudo sysctl -w kern.tb321fu.charge_limit=80
    sudo sysctl -w kern.tb321fu.nightshift=50
    ```
- **采集脱敏排障包**：在平板终端运行 `/private/var/ngpu/bin/tb321fu-collect-diag`。
