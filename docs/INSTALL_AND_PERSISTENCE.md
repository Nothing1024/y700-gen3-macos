<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Lenovo Legion Y700 Gen 3 (`TB321FU`) — 刷入、启动、双系统与升级总导航

为便于不同阶段的用户快速定位操作步骤（避免混淆「一次性建盘」「纯 `fastboot boot` 启动」与「持久化免电脑双系统」），原单体指南已拆分为一套按任务分层的完整文档体系：

---

## 一眼看懂：我应该看哪一篇？

| 你的当前场景 | 直达文档 | 说明 |
|---|---|---|
| **全新 Y700 三代，第一次装 macOS 27.3（`0 → 1`）** | **[FIRST_TIME_INSTALL.md](FIRST_TIME_INSTALL.md)** | 解锁/备份 → 划出 `sda17`（32G 或 150G）→ 提取固件 → 构建镜像 → 写系统卷 → 首次 `initdata` 建盘（**纯 boot 和双系统用户都只需做一次**） |
| **已建好 `sda17`，想零写盘插线启动 macOS（`fastboot boot`）** | **[BOOT_GUIDE.md](BOOT_GUIDE.md)** | 原厂 `boot_<slot>` 0 字节改动，使用 `scripts/boot-tb321fu-macos.sh` 一键拉起，附日常使用速查 |
| **已验稳纯 `boot`，想拔线免电脑 3 秒菜单切换双系统** | **[DUALBOOT_GUIDE.md](DUALBOOT_GUIDE.md)** | 单分区 `boot_<slot>` AVB 1.0 打包 → 纯内存双路预检 → 仅刷 `boot_<slot>` → **强制首启 Android 锁 `slot-successful=yes`** → 10 秒回滚 |
| **已是存量用户，想无损升级到最新版（100% 保留 Data）** | **[UPGRADE_GUIDE.md](UPGRADE_GUIDE.md)** | 仅更新引导镜像，或 `--preserve-data` 无损刷写系统卷；跨小版本另见 [`wave5c-26c62-readiness.md`](wave5c-26c62-readiness.md) |
| **遇到报错、卡 Fastboot、想查红线或 9008 应急救砖** | **[FAQ_AND_RECOVERY.md](FAQ_AND_RECOVERY.md)** | 7 条绝对红线、双 USB-C 口/锁屏键盘/ALS 排障、`slot-unbootable` 10 秒恢复、9008 救砖 7 项底线 |
| **贡献代码 / 让 AI Agent 自动协助操作** | **[../AGENTS.md](../AGENTS.md)** · **[LESSONS_LEARNED.md](LESSONS_LEARNED.md)** | AI 安全红线与 5 种标准化引导模式 + TB321FU 真机踩坑沉淀（F2FS 缩容 APEX 避坑、GKI v4 `recovery_b`、锁槽与防卡键等） |

---

## 核心两阶段边界总览

| 阶段 | 操作内容 | 纯 `fastboot boot` 用户 | 持久化双系统用户 |
|---|---|:---:|:---:|
| **阶段 0–1（`0 → 1` 建盘）** | 全量备份 + 划出 `sda17 (unixnu)` + 写 17.6G `userdata-root.img` + 首次 `*_initdata.img` | **必做（一次）** | **必做（一次）** |
| **阶段 2A（纯内存引导）** | 每次 `boot-tb321fu-macos.sh --image *_live.img`；原厂 `boot_<slot>` 0 改动 | **日常使用** | 首次验稳必走 |
| **阶段 2B（持久化双系统）** | 刷入 96 MiB AVB 1.0 `tb321fu_dualboot_*_release.img` 到 `boot_<slot>` + 首启一次 Android 锁槽 | 不需要 | **日常使用** |

---

## 只读体检与防呆工具速查

```bash
# 1. 100% 只读前置体检（核对宿主机工具、设备槽位/解锁态/sda17 边界、备份目录与镜像头）
python3 scripts/check-tb321fu-prereqs.py --serial <DEVICE_SERIAL>

# 2. 零写盘一键纯内存启动（禁止 flash、默认拦截误传 initdata 或 dev/diagd 镜像）
bash scripts/boot-tb321fu-macos.sh \
  --serial <DEVICE_SERIAL> \
  --image ../out_images/tb321fu_macos27_wave6_als_lock_live.img
```
