<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# TB321FU 真机工程踩坑与防重犯清单（Lessons Learned）

本清单沉淀 **Lenovo Legion Y700 Gen 3 (`TB321FU` / `kirby`)** 从零适配 macOS 27.3（Wave 0 → Wave 6 + 150 GiB 扩容 + 单分区 `boot_b` 双系统）期间全部经过现场日志与真机验证的硬教训，供所有维护者与 AI Agent 强制避坑。

---

### L-01：加密 F2FS 在线缩容（`F2FS_IOC_RESIZE_FS`）可能损坏已挂载 APEX 缓存并触发 RescueParty 清盘
- **真实现象**：将 `sda16` 从 `425 GiB` 缩至 `307 GiB` 腾出 `150 GiB sda17` 后，原厂 Android 16 陷入第一屏无限硬复位，最终触发 RescueParty 报「系统损坏」并格式化重置 `/data`（但 `sda17` 与所有引导/身份分区未损）。
- **精确根因（kmsg 实证 `t = 7.017s`）**：
  - `fsck.f2fs` 检查文件系统结构报 `No error`，但 `dm-verity` 在 `loop24`（`/data/apex/decompressed/com.android.permission@360499999.decompressed.apex`）报错 `data block 20 is corrupted` → `verity_handle_err` → `PS_HOLD HARD_RESET`。
  - 叠加因素：Android `fs_mgr` 带 `resize` 标志，缩容后只要进一次 Android 就会把 F2FS 重新撑回原分区边界；连续在线缩容正在被 `dm-default-key` + `loop/dm-verity` 挂载的文件导致单块搬迁错位。
- **固化规避红线**：
  1. 任何缩容前强制要求用户全量备份 Android 个人数据；
  2. 缩容前必须删除 `/data/apex/decompressed/*.decompressed.apex`（可再生缓存，开机自动从只读 `/system/apex/*.capex` 重建）；
  3. 缩容后**严禁进入 Android**，必须立刻 `adb -s <SERIAL> reboot bootloader`，先写入并回读校验备份 GPT，再写入并回读校验主 GPT，写完后再冷启原厂 Android 验稳零 `dm-verity` 报错，最后再动 `sda17`。

### L-02：TB321FU `recovery_<slot>` 为 GKI Boot v4 纯 ramdisk，ABL 拒绝直接启动带内核镜像
- **真实现象**：将发行版 `*_live.img`（`kernel_size=68.56 MiB`）刷入 `recovery_b` 并 `fastboot reboot recovery` 后，ABL 安全回弹 Fastboot 且置 `slot-unbootable:b=yes`。
- **根因**：原厂 `recovery_b` 头信息为 `GKI v4, kernel_size=0, ramdisk_size=16.17 MiB`，ABL 强制内核来自 `boot_<slot>`。
- **固化方案**：永久废弃直刷 `recovery_<slot>`，改用已真机冷启验通的**单分区 `boot_<slot>` 裸机切换桩 + LZ4/CRC32 原厂内核 + AOSP AVB 1.0 签发方案**（[`docs/DUALBOOT_GUIDE.md`](DUALBOOT_GUIDE.md)）。

### L-03：每次 `fastboot flash boot_<slot>` 都会重置 `slot-successful:<slot>=no`，必须立刻首启一次 Android 锁槽
- **根因**：刷写 `boot_<slot>` 后 ABL 将 `slot-successful` 清为 `no` 且启用 `slot-retry-count=7`。macOS 不会写 Android `bootctrl` 成功的元数据，若连续直接启 macOS 7 次会耗尽重试计数并触发 `slot-unbootable=yes`。
- **固化规范**：每次刷完 `boot_<slot>` 后**必须立即在 3 秒菜单按音量键启动一次原厂 Android**，待 `boot_completed=1` 后回 Fastboot 用 `scripts/check-tb321fu-prereqs.py` 确认 `slot-successful:<slot>=yes` 与 `slot-unbootable:<slot>=no`，此后即可无限次冷启直进 macOS。

### L-04：`XnuPrelink` 的 `__PRELINK_TEXT` 与 `__DATA_CONST` 裕量极小，大型只读表必须放入 `__DATA,__data`
- **真实现象**：将 51 KiB 本地暂存传感器配置表 `kTb321fuSensorRegBlob[]` 定义为 `const` 时，`XnuPrelink` 依次触发 `No room in __PRELINK_TEXT` 与 `Native __LASTDATA_CONST overlaps a retained segment`。
- **固化规范**：较大静态数据表须使用非 `const` 且显式 `__attribute__((section("__DATA,__data")))`（如 [`scripts/stage-tb321fu-sensor-reg.py`](../scripts/stage-tb321fu-sensor-reg.py)），并保持公开仓库中零专有 JSON（本地缺失时自动生成空回退表）。

### L-05：macOS 27.3 锁屏软键盘必须用 SkyLight `SLSSpace(500)` + `IOHIDUserDevice`，不可依赖 `Assistive Control` 或 `IOHIDEventSystemClientDispatchEvent`
- **真实现象**：
  1. macOS 27.3 `LWScreenLock`（`_screenLockSpace`, `layer=2004`）下，拉起苹果自带 `Assistive Control` 进程实际创建了 **0 个可见窗口**；
  2. `WindowServer` 拒收来自 `IOHIDEventSystemClientDispatchEvent` 的合成键盘事件（日志：`no IOHIDServiceRef for unknown senderID:0`、`hid_event_callback: Invalid event type: 3`）。
- **固化方案**：[`Tb321fuLiquidKeyboard.mm`](../tools/tb321fu-osk/Tb321fuLiquidKeyboard.mm) 在锁屏态通过 `SLSSpaceCreate` + `SLSSpaceSetAbsoluteLevel(500)` 悬浮于锁屏之上，并通过 Apple 官方 `IOHIDUserDevice`（`com.apple.developer.hid.virtual.device` + Owner TrustCache，模拟内建 Apple ANSI 虚拟 HID 键盘 `VendorID=0x05AC / ProductID=0x0280 / Built-In=Yes`）向密码框稳定输入；解锁瞬间销毁 `IOHIDUserDevice` 并调用 `SLSSpaceDestroy`。

### L-06：`CGEventPost(kCGHIDEventTap)` 组合键抬键必须清零修饰位并补发 `FlagsChanged(0)`，否则全局卡死 `Control`
- **真实现象**：三指切换桌面（`tb321fu-touch-control` 发送 `Ctrl+右箭头`）后，整个桌面外侧点击全部失效，仅软键盘按钮可点。
- **精确根因**：实机 X-Ray 捕获到 `CGEventSourceFlagsState(kCGEventSourceStateHIDSystemState) == 0x20040000`（`kCGEventFlagMaskControl` 永久锁死），源于原代码使用 `kCGEventSourceStateHIDSystemState` 且在 `keyUp` 上仍保留了 `flags`、从未发 `FlagsChanged(0)` 释放。
- **固化规范**：所有合成 `CGEventPost` 均须使用 `kCGEventSourceStatePrivate`，在 `keyUp` 上显式 `CGEventSetFlags(up, 0)`，并对任何非零修饰键补发对应修饰键的 `kCGEventFlagsChanged(0)` 释放事件。

### L-07：ADSP FastRPC (`sensorspd`) 的 Apps SMMU 映射必须避开 Audio / Touch 既有上下文槽位
- **根因**：SM8650 Apps SMMU 上 Audio 占用 bank 68、Touch 占用 bank 70；FastRPC 选用 `compute-cb@4`（SIDs `{0x1004, 0x1084, 0x1044, 0x1064}`）与独立 256 KiB DMA 窗 `0xB7080000` 实现零冲突，且 RAM RW 覆盖层需至少 `256 × 8 KiB` 槽位（实测 ADSP `sns_registry` 从 14 份 Kirby JSON 动态展开了 `161` 份注册表文件）。

### L-08：`driver_obj_audit` 与 `NativeMetal V2` 流畅度铁律
- **内核静态门禁**：所有新增板级 `.o` 单函数栈帧严禁超过 `512 B`（如多参数 `snprintf` 拆段）、严禁非 ISV MMIO 指令与未授权弱外部 Apple 符号。
- **图形与功耗**：`NativeMetal V2` 必须保留 `ci-mps=0` 避免 CoreImage MPS 热路径卡顿，配合 4 档 GPU DCVS（`231/629/720/903 MHz`）与 GX 0 V IFPC 兼顾 120 Hz 流畅与低功耗。

### L-09：高通内核默认 `hard_reset_enable=1` 会在崩溃重启时清空 `ramoops`
- 排查 Android 极早期启动崩溃时，若 `/sys/fs/pstore` 为空并非无日志，而是 PMIC `PS_HOLD HARD_RESET` 清空了 DRAM；需改用 warm reset 或将 `/dev/kmsg` 实时写至隔离的诊断保留区取证，避免盲目反复重启触发 RescueParty。
