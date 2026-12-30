<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 存量用户无损升级指南（100% 保留个人数据与设置）

本指南面向**已经完成过 `0 → 1` 装机、平板 `sda17` 上已有持久化 APFS Data 卷**的用户，介绍如何在**完全不丢失个人文件、已装应用和系统配置**的前提下升级到最新版内核、驱动、用户态套件或 macOS 系统卷。

> [!CAUTION]
> **存量升级两条铁律（绝不可违反）**：
> 1. **严禁再次启动 `*_initdata.img`**（内含 `data-reset=1`，会清空 APFS Data 卷）；
> 2. **严禁向 `stream-tb321fu-sda17-root.py` 传入 `--wipe-data`**（必须保持默认 `--preserve-data`）。

---

## 选哪条升级路线？

| 你要升级的内容 | 推荐路线 | 是否动 `sda17` 系统卷 | 是否动 `boot_<slot>` |
|---|---|:---:|:---:|
| 更新内核驱动 / `NativeMetal V2` / 液态玻璃锁屏键盘 / ALS 自动亮度 / 触控修复（如 Wave 5 → Wave 6） | **路线 1：仅更新引导镜像（最快，1 分钟）** | 否 | 纯 `boot` 否；双系统需重刷 `boot_<slot>` + 锁槽 |
| 更新 macOS 系统窗口（如小版本 `26C5035r → 26C62` 或重建 `userdata-root.img`） | **路线 2：`--preserve-data` 无损刷写 `sda17` 系统窗口** | 是（仅前 16.4 GiB 系统窗口，Data 0 改动） | 同路线 1 同步更新引导镜像 |

---

## 一、路线 1：仅升级引导镜像（内核 / 驱动 / 随行 UX 套件，保留 100% Data）

当仓库发布了新的内核补丁、驱动（如 ALS 自动亮度、背光曲线）或用户态工具（如 `tb321fu-liquidkbd`、`tb321fu-touch-control`）时，**完全不需要重刷 `sda17`**，只需重新构建并替换引导镜像即可。

### 1.1 同步源码并干净重编（确保 `kernel build_id == pack build_id`、`bootguard stale=0`）

```bash
# 1. 拉取最新代码
git pull --ff-only origin main

# 2. 更新内核归档与 prelink（若本次更新包含内核驱动改动）
cd ../refs/UniXNU
export PATH="/opt/homebrew/opt/llvm/bin:$PATH"
env -u SDKROOT ./unixnu build kernel -D ../../y700-gen3-macos --os macos-27

# 3. 重编 UX/系统工具并运行全量宿主机单元测试
cd ../../y700-gen3-macos
env -u SDKROOT python3 scripts/build-tb321fu-ux-tools.py
env -u SDKROOT python3 -m unittest discover -s tests -p 'test_*.py' -v

# 4. 仅打包 *_live.img（加 --live-only，绝不生成/不误用 initdata；发行版禁用 diagd、autoreset=0）
env -u SDKROOT python3 scripts/pack-tb321fu-macos27-gate2.py \
  --tag wave6_als_lock \
  --live-only \
  --autoreset 0
```

### 1.2 应用新版镜像（二选一）

#### A. 纯 `fastboot boot` 用户
直接用新版 `*_live.img` 启动即可（0 写盘，原有 APFS Data 自动 `Open::Resumed` 续接）：
```bash
bash scripts/boot-tb321fu-macos.sh \
  --serial <DEVICE_SERIAL> \
  --image ../out_images/tb321fu_macos27_wave6_als_lock_live.img
```

#### B. 持久化双系统 `boot_<slot>` 用户
1. 先用上方 `boot-tb321fu-macos.sh` 纯内存验稳新版 `*_live.img`；
2. 用新版 `*_live.img` 重新打包 96.00 MiB AVB 1.0 双系统镜像并仅刷写 `boot_<slot>`：
   ```bash
   env -u SDKROOT python3 scripts/pack-tb321fu-dualboot.py \
     --stock-boot "$BACKUP_DIR/boot_b.img" \
     --macos-live ../out_images/tb321fu_macos27_wave6_als_lock_live.img \
     --output ../out_images/tb321fu_dualboot_wave6_150g_release.img \
     --default-os macos \
     --timeout-ms 3000

   python3 scripts/check-tb321fu-prereqs.py \
     --serial <DEVICE_SERIAL> \
     --image ../out_images/tb321fu_dualboot_wave6_150g_release.img

   fastboot -s <DEVICE_SERIAL> flash boot_b ../out_images/tb321fu_dualboot_wave6_150g_release.img
   ```
3. **🔴 刷完务必再做一次锁槽**：`fastboot -s <DEVICE_SERIAL> reboot` → 在 3 秒菜单按音量下键进一次 Android 桌面 → `adb -s <DEVICE_SERIAL> reboot bootloader` → `python3 scripts/check-tb321fu-prereqs.py --serial <DEVICE_SERIAL>` 核对 `slot-successful:b=yes` → `fastboot -s <DEVICE_SERIAL> reboot` 冷启直进新版 macOS！

---

## 二、路线 2：无损升级 `sda17` 系统窗口（保留 APFS Data）

适用于需要更新 `userdata-root.img`（或跨小版本 `26C5035r → 26C62`，跨版本内核夹具核验清单另见 [`wave5c-26c62-readiness.md`](wave5c-26c62-readiness.md)）。

[`scripts/stream-tb321fu-sda17-root.py`](../scripts/stream-tb321fu-sda17-root.py) 默认启用 `--preserve-data` 与 **12 项写前物理护栏**（强制核验序列号、仅允许 `PARTN=17 / PARTNAME=unixnu`、精确比对 `start/size`、物理阻断覆盖 `DATA_WINDOW_START_BYTES = 17,603,493,888 B` 之后的 APFS Data 卷）：

```bash
SERIAL="<DEVICE_SERIAL>"
# 预检和写入都用本次升级前记录的活动槽后缀（_a 或 _b）。槽位不符时请暂停升级，切勿改填当前值。
EXPECTED_SLOT="<RECORDED_SLOT>"
ROOT_IMG="../refs/UniXNU/out/tb321fu/macos-27.3-26C5035r/tb321fu_macos/userdata/userdata-root.img"

# 读取当前 sda17 精确 512B 扇区参数（适配 32 GiB 与 150 GiB）
START512=$(adb -s "$SERIAL" shell "su -c 'cat /sys/class/block/sda17/start'" | tr -d '\r\n')
SIZE512=$(adb -s "$SERIAL" shell "su -c 'cat /sys/class/block/sda17/size'" | tr -d '\r\n')

# 1. 只读 Dry-Run（0 字节写入，确认 12 项护栏全绿）
python3 scripts/stream-tb321fu-sda17-root.py \
  --serial "$SERIAL" \
  --image "$ROOT_IMG" \
  --expected-slot "$EXPECTED_SLOT" \
  --expected-start-512 "$START512" \
  --expected-size-512 "$SIZE512" \
  --preserve-data \
  --dry-run

# 2. 确认输出 "PASS all 12 pre-write guards" 后去掉 --dry-run 执行无损流式写入与全盘 SHA-256 回读
python3 scripts/stream-tb321fu-sda17-root.py \
  --serial "$SERIAL" \
  --image "$ROOT_IMG" \
  --expected-slot "$EXPECTED_SLOT" \
  --expected-start-512 "$START512" \
  --expected-size-512 "$SIZE512" \
  --preserve-data
```

随后按「路线 1」同步启动/更新对应的 `*_live.img` 或 `boot_<slot>` 双系统镜像即可。

---

## 三、升级后快速验收清单

进入新版 macOS 27.3 桌面后，在终端逐项确认（均为只读命令）：

```bash
# 1. 确认个人数据卷无损续接
df -h /System/Volumes/Data

# 2. 确认液态玻璃键盘与锁屏虚拟 HID 就绪（预期 liquidkbd_ready=1 sls_ready=1 vhid_ready=1 ua_on=0）
/private/var/ngpu/bin/tb321fu-liquidkbd --probe

# 3. 确认自动亮度传感器（ALS）、6 轴 IMU 与背光中点（预期 LmidProduct=280，als ev>0）
ioreg -r -c AppleARMBacklight -l | grep -E "LmidProduct|brightness-nits"
sysctl -n kern.tb321fu.perf | grep -E "als\(|als_hid|fastrpc\(|accel\("
```
