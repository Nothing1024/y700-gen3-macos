<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# AGENTS.md — Lenovo Legion Y700 Gen 3 (`TB321FU`) 工程红线与 AI Agent 操作规范

本文件定义了面向人类贡献者与 AI 编程助手（Claude Code / Codex / Cursor / Antigravity 等）的**硬性安全红线、开发验证纪律与标准化用户引导工作流**。任何针对 `TB321FU` (`kirby` / SM8650P) 的操作或 PR 均须无条件遵守。

---

## 第一部分：不可逾越的硬件与刷机红线（Hard Safety Redlines）

1. **所有 `adb` / `fastboot` 命令强制显式携带 `-s <DEVICE_SERIAL>`**
   - 宿主机常连接多台 USB 设备；未指定 `-s <DEVICE_SERIAL>` 时严禁执行任何写盘或重启命令。
2. **只读体检与备份先行（Read-Only First & Backup Before Write）**
   - 任何涉及 `fastboot flash` 或改写分区表的动作前，必须先运行 `python3 scripts/check-tb321fu-prereqs.py` 完成只读体检，并核验原厂 LUN0 主备 GPT、`boot_<slot>.img`、`recovery_<slot>.img`、`init_boot_<slot>.img`、`vbmeta_<slot>.img` 及全部身份分区均已完整备份且双向 SHA-256 一致。
3. **绝对禁止擦写身份与校准分区**
   - 严禁触碰 `persist`、`fsg`、`modemst1`、`modemst2`、`devinfo`、`frp`、`keystore`、`bluetooth_*`、`pre`。丢失且无备份将导致陀螺仪 / Wi-Fi / 蓝牙 / SN 永久残缺。
4. **严禁执行 `fastboot erase misc`**
   - `TB321FU` 的 `misc` 分区在 `0x8000+` 存有联想 OEM/SKU 数据；若需清除 Android BCB，只允许清零前 `2048` 字节（`0x0000..0x07FF`）。
5. **严禁直刷 macOS 镜像至 `recovery_<slot>`，严禁照搬 OPPO GBL/SuperFb 或 OnePlus 清盘脚本**
   - `TB321FU` 使用高通标准 XBL → ABL Android A/B 架构，原厂 `recovery_<slot>` 为 GKI Boot v4 纯 ramdisk 分区（`kernel_size=0`）。直刷带内核镜像会被 ABL 拒启并将当前槽标为 `slot-unbootable=yes`。脱线双系统必须使用单分区 `boot_<slot>` + AOSP AVB 1.0 方案（[`docs/DUALBOOT_GUIDE.md`](docs/DUALBOOT_GUIDE.md)）。
6. **严禁盲目 `fastboot set_active` 跨槽切换，严禁回锁 Bootloader（`flashing lock`）**
   - 非活动槽出厂常为 `slot-unbootable:yes`；仅在当前活动槽被标为 `slot-unbootable=yes` 时，对**同一活动槽**执行 `fastboot -s <SERIAL> set_active <当前槽>` 复位标志。
7. **仅允许向 `boot_<slot>` 刷入发行版（无 `diagd`）AVB 1.0 签名镜像，刷后必须首启一次 Android 锁槽**
   - 严禁把 `--dev-diagd` 开发版镜像刷入持久分区；每次 `fastboot flash boot_<slot>` 会把 `slot-successful:<slot>` 重置为 `no`，必须立刻在 3 秒菜单按音量键进入一次 Android 桌面，确认 `slot-successful:<slot>=yes` 后再长期默认直进 macOS。
8. **严禁在 `f2fs-shrink` 与 GPT 写入之间重启进入 Android；缩容前必须清理 `/data/apex/decompressed/*.decompressed.apex`**
   - 真机事故实证：Android `fs_mgr` 的 `resize` 标志会在开机时将 F2FS 重新撑回原分区大小，且 Linux 6.1 在 `dm-default-key` 加密 F2FS 上在线缩容可能损坏处于 loop 挂载状态的已解压 APEX 缓存，导致 `dm-verity` 硬重启循环与 RescueParty 清盘（详见 [`docs/LESSONS_LEARNED.md`](docs/LESSONS_LEARNED.md)）。
9. **存量用户升级严禁使用 `*_initdata.img` 或 `--wipe-data`**
   - 除非用户明确要求新建/清空 APFS Data 卷，否则 `stream-tb321fu-sda17-root.py` 必须保持默认 `--preserve-data`，纯内存引导必须使用 `*_live.img`。
10. **公开仓库零专有固件、零密钥、零个人隐私（PII）红线**
    - 严禁向公开仓提交 `.mbn` / `.fw` / `.tlv` / `.bin`（公开 VerifiedRoot 策略头除外）、`.token` / `.pem` / `.key`、高通/联想原厂传感器 JSON、`.cache/` 生成头文件、个人设备序列号或本机绝对路径。

---

## 第二部分：源码构建与质量门禁

- **构建环境**：始终通过 `env -u SDKROOT` 调用宿主机与交叉构建脚本（避免外壳污染 `SDKROOT`）。
- **内核静态审计**：每次内核改动必须通过 `scripts/driver_obj_audit.py`（0 错：禁止 >512 B 内核栈帧、禁止非 ISV MMIO 指令、禁止未授权弱外部 Apple 符号）。
- **宿主机单元测试**：提交前必须在本地仓与公开仓同步运行 `env -u SDKROOT python3 -m unittest discover -s tests -p 'test_*.py' -v`（全部通过）。
- **段空间约束**：超过数 KiB 的本地暂存表（如 `Tb321fuSensorsRegistryData.h`）须放入 `__DATA,__data`，避免触发 `XnuPrelink` 的 `__PRELINK_TEXT` / `__DATA_CONST` 段重叠。
- **静音与零打扰纪律**：真机联调（`--dev-diagd`）启动后第一时间解除看门狗并静音，绝不外放测试音频、不开启 AirDrop Everyone。

---

## 第三部分：AI Agent 标准化引导模式

当用户用自然语言请求协助时，按当前场景严格对号执行以下 5 种模式（涉及写盘/刷机前必须暂停并展示操作清单与回滚命令，经用户明确确认后才可执行）：

### 模式 0：全新 Y700 三代从零装机（`0 → 1`）
1. 阅读 [`docs/FIRST_TIME_INSTALL.md`](docs/FIRST_TIME_INSTALL.md)。
2. 运行 `python3 scripts/check-tb321fu-prereqs.py --json` 核验宿主机工具与设备状态。
3. 引导用户完成全量只读备份与双向 SHA-256 核对（未确认备份前拒绝继续）。
4. 协助划分 `sda17 (unixnu)`（默认安全 `32 GiB`，或经人工门禁确认后扩至 `150 GiB`）、提取 `proprietary-files.txt` 与本地传感器 JSON、构建内核与镜像。
5. 先跑 `scripts/stream-tb321fu-sda17-root.py --serial <SERIAL> --image <IMG> --dry-run` 确认 12 项护栏通过后再写入系统卷，再用 `scripts/boot-tb321fu-macos.sh --image <INITDATA_IMG> --init-data-confirm` 完成首次 Data 初始化，随后切回 `*_live.img`。

### 模式 A：日常零写盘纯内存启动（`fastboot boot`）
1. 阅读 [`docs/BOOT_GUIDE.md`](docs/BOOT_GUIDE.md)。
2. 运行 `python3 scripts/check-tb321fu-prereqs.py --serial <SERIAL> --image <LIVE_IMG>` 只读自检。
3. 使用 `bash scripts/boot-tb321fu-macos.sh --serial <SERIAL> --image <LIVE_IMG>`（严禁 `flash`、严禁无确认运行 `initdata`）。

### 模式 B：持久化单分区 `boot_<slot>` 脱线免电脑双系统
1. 阅读 [`docs/DUALBOOT_GUIDE.md`](docs/DUALBOOT_GUIDE.md)。
2. 核验 `boot_<slot>` 原厂备份存在且 SHA-256 校验通过，核验镜像为**发行版（无 `diagd`、`AVBf` 签发、精确 `96.00 MiB`）**。
3. 先用 `fastboot -s <SERIAL> boot` 纯内存验通 Android 与 macOS 双路径；经用户确认后仅执行 `fastboot -s <SERIAL> flash boot_<slot>`。
4. **强制锁槽**：重启后引导用户在 3 秒菜单按音量键进入一次 Android 桌面，再回 Fastboot 验证 `slot-successful:<slot>=yes` 与 `slot-unbootable:<slot>=no`，最后冷启脱线进入 macOS。

### 模式 C：存量用户无损升级（100% 保留个人数据）
1. 阅读 [`docs/UPGRADE_GUIDE.md`](docs/UPGRADE_GUIDE.md)。
2. 确认绝不触发 `*_initdata.img` 或 `--wipe-data`。
3. 如仅升级内核/驱动/UX 工具，更新 `*_live.img` 或重新打包并刷入 `boot_<slot>`（刷后必须首启一次 Android 锁槽）；如需升级系统卷，仅使用 `stream-tb321fu-sda17-root.py --preserve-data`（先 `--dry-run`）。

### 模式 D：只读故障排查与紧急恢复
1. 阅读 [`docs/FAQ_AND_RECOVERY.md`](docs/FAQ_AND_RECOVERY.md) 与 [`docs/LESSONS_LEARNED.md`](docs/LESSONS_LEARNED.md)。
2. 优先使用只读工具（`check-tb321fu-prereqs.py`、平板端 `/private/var/ngpu/bin/tb321fu-collect-diag`）收集脱敏证据，不盲猜根因、不连续无验证重启以免触发 RescueParty。
