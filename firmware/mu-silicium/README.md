<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# TB321FU Mu-Silicium UEFI Board Package (`tb321fuPkg`)

本目录包含联想拯救者 Y700 第三代（`TB321FU` / `kirby` / SM8650P）在 [`UniXNU/uefi-sheng`](https://github.com/UniXNU/uefi-sheng)（commit `e0dcc1144a02979a356271fa620bddb945475460`）基础上新增的全部开源板级 UEFI 源码与配置：

- `Resources/Configs/tb321fu.toml`：`BootShim` 与 `0xA7100000` (`3 MiB`) `SILICIUM_UEFI.fd` 装载几何
- `Platforms/Lenovo/tb321fuPkg/`：
  - `Library/MemoryMapLib/`：实机 `xbl_config` 与 `/reserved-memory` 内存映射（含 `0xD5100000` `1600x2560` SimpleFB 与高端 `12 GiB` 连续常规 DRAM 窗口）
  - `Library/PlatformSecLib/`：早期 Gunyah 虚拟硬件看门狗喂狗与 CPU 启动初始化
  - `Drivers/Tb321fuKeyInputDxe/`：SPMI PMK8550 物理音量键 / 电源键轮询（ExitBootServices 自动停表，不与 XNU 抢仲裁器）
  - `Drivers/Tb321fuRamDiskDxe/`：`0xA8301000` 内嵌 `UNXNFAT1`（TianoCompress）内存卷解压与挂载
  - `Drivers/Tb321fuBootMemoryDxe/` & `Tb321fuBootGuardDxe/`：高端内存窗口保护与启动阶段看门狗策略

## 一键覆盖与编译

```bash
# 1. 拉取并检出锁定的 ../mu-silicium 与 Mu_Basecore 子模块（如尚未克隆）
python3 scripts/sync-tb321fu-deps.py --sync

# 2. 将本目录覆盖到 ../mu-silicium 并构建 Build/tb321fuPkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd 与 TianoCompress
env -u SDKROOT python3 scripts/build-tb321fu-uefi.py
```
