<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 安全红线、常见问答（FAQ）与紧急救砖恢复手册

---

## 一、TB321FU 绝对不可触碰的 7 条安全红线

| # | 红线 | 后果与说明 |
|---|---|---|
| R1 | **永不擦写身份与校准分区**：`persist` / `fsg` / `modemst1` / `modemst2` / `devinfo` / `frp` / `keystore` / `bluetooth_*` | 丢失且无备份将导致陀螺仪 / Wi-Fi / 蓝牙 / SN 永久失效 |
| R2 | **无备份不开刷** | 刷盘前必须留存 GPT + 活动槽引导分区 + 身份分区只读备份并核对 SHA-256 |
| R3 | **严禁直刷 macOS 到 `recovery_<slot>`** | TB321FU `recovery_<slot>` 是 GKI v4 纯 ramdisk（`kernel_size=0`），ABL 拒启并将当前槽标 `slot-unbootable=yes` |
| R4 | **严禁 `fastboot erase misc`** | 会抹除 `0x8000+` 联想 OEM/SKU 区；清 BCB 只允许清零前 2048 字节 |
| R5 | **严禁盲目 `fastboot set_active` 跨槽切换 & 严禁回锁 BL** | 非活动槽常为 `slot-unbootable=yes`；非原厂签名下回锁 BL 必然爆红 |
| R6 | **严禁将 `--dev-diagd` 开发镜像刷入 `boot_<slot>`** | 开发版监听 `:17321` 端口，仅限纯内存 `fastboot boot` 联调 |
| R7 | **每条命令必须显式带 `-s <DEVICE_SERIAL>`，刷写期间不断电/不拔线、电量 ≥ 40%** | 防止误刷宿主机连接的其他设备或中途断电损坏写入 |

---

## 二、常见问答（FAQ）

### Q1：为什么仓库不直接提供现成的 `*.img` 下载？只有单个 `boot.img` 就能启动 macOS 吗？
- **版权与合规红线**：完整可启动镜像内包含 Qualcomm/Lenovo 专有固件以及来自 Apple 官方 macOS IPSW 的运行组件，均不可再分发；本仓库只公开开源驱动、补丁、构建脚本与策略头，用户须使用自有设备固件和 Apple 官方 IPSW 本地构建。
- **光有 `boot.img` 不够**：无论是纯 `fastboot boot` 还是持久化 `boot_<slot>` 双系统，都需要先一次性完成 [`FIRST_TIME_INSTALL.md`](FIRST_TIME_INSTALL.md) 将 17.6 GiB `userdata-root.img` 写入独立的 `sda17 (unixnu)` 分区并初始化 APFS Data 卷。

### Q2：`fastboot devices` 为空，或一直卡在 `< waiting for any device >`？
1. **检查 Y700 三代双 USB-C 口**：本机有两个 C 口，**Bootloader Fastboot 仅在主口稳定枚举**，请换插另一个 C 口或更换数据线；
2. **确认不是 `fastbootd`**：运行 `python3 scripts/check-tb321fu-prereqs.py` 确认 `is-userspace=no`（若为 `yes` 则处于用户态 `fastbootd`，请执行 `fastboot -s <SERIAL> reboot bootloader` 切回 Bootloader Fastboot）；
3. **强制传 `-s <DEVICE_SERIAL>`**：多设备接入时 `scripts/boot-tb321fu-macos.sh` 会主动拦截无 `--serial` 调用。

### Q3：macOS 开机卡死、黑屏或无响应怎么办？
- 若引导的是带看门狗的镜像（`autoreset=180`），静等 3 分钟会自动硬复位重启；
- 随时可**长按「电源键 + 音量下键」约 8–10 秒**强制进入 Bootloader Fastboot；
- 若为持久化双系统 `boot_<slot>` 异常，按下方「10 秒无损回滚」刷回原厂 `boot_<slot>.img` 即可。

### Q4：锁屏键盘没弹出 / 桌面触控异常 / 自动亮度没反应怎么排查？
在平板终端执行以下只读体检命令：
```bash
# 1. 检查液态玻璃键盘与虚拟 HID（正常：liquidkbd_ready=1 sls_ready=1 vhid_ready=1 ua_on=0）
/private/var/ngpu/bin/tb321fu-liquidkbd --probe

# 2. 检查是否意外接了外置蓝牙/USB 键盘（ext_kbd=1 时软键盘会自动隐藏）
# 3. 检查环境光传感器与背光曲线（正常：als suid=1 ev>0，LmidProduct=280）
sysctl -n kern.tb321fu.perf | grep -E "als\(|als_hid|fastrpc\(|touch-gesture"
ioreg -r -c AppleARMBacklight -l | grep -E "LmidProduct|brightness-nits"
```
> 若之前使用过旧版 `Wave 5` 镜像且未启用本地传感器 JSON 暂存，请确认 `../vendor_blobs/vendor_extracted/etc/sensors/config/` 中具备 14 份 Kirby 传感器 JSON 后重新编译内核（[`scripts/stage-tb321fu-sensor-reg.py`](../scripts/stage-tb321fu-sensor-reg.py)）。

### Q5：刷完 `boot_b` 后忘了进一次 Android 锁槽，连续启 macOS 多次后卡 Fastboot 了怎么办？
这就是 `slot-retry-count` 耗尽触发了 `slot-unbootable:b=yes`（数据 100% 未丢）。按下方「场景 1」10 秒即可复位。

### Q6：安全机制（SIP / AMFI / FileVault / 持久化）当前处于什么状态？
- 系统保留原生 AMFI 与 Owner Static TrustCache 校验，用户文件保存在独立 `sda17` APFS `Data` 卷并开启加密 Swap；
- 发行版镜像默认**关闭** `tb321fu-diagd`（无 `:17321` 监听端口），并禁用 `tb321fu-persist` 外的调试后门；
- 暂不支持开启 FileVault 全盘加密（切勿在系统设置中手动开启 FileVault）。

---

## 三、紧急恢复与 9008 救砖速查

### 场景 1：`slot-unbootable:b=yes` 或误刷 `recovery_b`（10 秒 100% 无损恢复，实机已验证）

```bash
SERIAL="<DEVICE_SERIAL>"

# 若误刷了 recovery_b，先还原原厂 recovery_b.img（若刷的是 boot_b 则还原 boot_b.img）
fastboot -s "$SERIAL" flash recovery_b "$BACKUP_DIR/recovery_b.img"
# （或：fastboot -s "$SERIAL" flash boot_b "$BACKUP_DIR/boot_b.img"）

# 关键：仅对【当前活动槽】执行 set_active 复位 slot-unbootable=no（严禁跨槽切到 a！）
fastboot -s "$SERIAL" set_active b
fastboot -s "$SERIAL" getvar slot-unbootable:b 2>&1   # 必须变为 no
fastboot -s "$SERIAL" reboot
```
> 若因 `recovery_b` 残留了 `boot-recovery` BCB，首次重启会进入原厂 Recovery，直接选择 Reboot 消费 BCB 后即可正常回原厂 Android。

### 场景 2：刷入双系统 `boot_b` 后想 10 秒退回原厂单系统

```bash
SERIAL="<DEVICE_SERIAL>"
fastboot -s "$SERIAL" flash boot_b "$BACKUP_DIR/boot_b.img"
fastboot -s "$SERIAL" set_active b
fastboot -s "$SERIAL" reboot
```

### 场景 3：爆红 / 校验异常（切勿回锁 BL！）

1. 保持 Bootloader 解锁态，先执行幂等清回滚：
   ```bash
   fastboot -s "$SERIAL" oem clearindex
   ```
2. 刷回与本机版本逐比特一致的原厂 `boot_<slot>.img`、`init_boot_<slot>.img`、`vbmeta_<slot>.img`、`recovery_<slot>.img` 并对当前槽 `set_active <slot>`。

### 场景 4：极端情况 — Qualcomm 9008（EDL）救砖底线

1. **进入 9008 端口**：彻底关机 → 按住 **音量上键** 插入主 USB-C 数据线连接电脑（若按键进不去需使用工程线/短接点）。
2. **使用与本机版本匹配的官方 9008 线刷包**：
   - **🔴 严禁勾选或擦除** `persist`、`fsg`、`modemst1`、`modemst2`、`devinfo`、`frp`、`keystore`、`bluetooth_*`；
   - `super` 相关分段必须全勾选且路径有效。
3. **救回后 7 项必检验收红线**：
   - 无爆红正常进入原厂 Android；
   - 陀螺仪（自动旋转）、Wi-Fi、蓝牙、本机 SN、前后相机、触控全部正常。
