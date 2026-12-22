# TB321FU xnu-12377 board patch series (macOS 27.3 26C5035r)

本目录是 TB321FU 从 iPadOS 17.7.11 的 xnu-10063 转向 xnu-12377.121.6 时
保留的最小板级补丁集。

## 已迁入（本系列）

- `tb321fu-cpu-start-dcache-flush.patch`：在 `osfmk/arm64/cpu.c` 的
  `cpu_start(int cpu)` 内、两条 `CpuDataEntries`/`cpu_data_ptr` 的
  `flush_dcache` 之后，补回 `#if !defined(APPLE_ARM64_ARCH_FAMILY)` 的
  三处 `flush_dcache`：
  `ResetHandlerData`、`const_boot_args`、`cpu_ttep`。
  这是此前（xnu-10063 主线）漏 cpu_ttep 导致 ~5% 从核在 MMU off 时读到
  主核脏缓存而漏启的根治。来源：UniXNU-sheng `zzzz-sheng-ipados27-bringup.patch`
  L1191-1196 与 qvanise `nt01-11417-hw.patch` L1151-1156 的同一 hunk。

## 未迁入（待按 xnu-12377 重做，不得直接照搬）

17.7.11 的 `patches/xnu/series` 共 23 个补丁，多数是 21H461 专属或
Round 9 的合成微测试桩（`TB321FU_*` 宏 + 静态探针），**不得**加入本
系列。需要逐项按 xnu-12377 上下文重做（Phase 2 的板级补丁迁移）：

- 可能保留的核心语义：平台 sleep hook、4K bootstrap、timebase、backlight protocol、
  panel/display job、watchdog policy 等，需对照 xnu-12377 源码重写。
- 明确剥离的 Round 9 合成微测试桩（例）：`tb321fu-c-flag.patch`（TB321FU_CPU_C_FLAG 探针）、
  `tb321fu-core-entry.patch`、`tb321fu-app-exit.patch`、`tb321fu-poster-stats.patch`、
  `tb321fu-compact-progress.patch`、`tb321fu-capture-return.patch`、
  `tb321fu-user-exc-diag.patch`、`tb321fu-ramoops-brief.patch` 等（以
  `TB321FU_*` 宏隔离的观测/统计代码为主）。
- 明确剥离的 17.7.11 专属着色器补丁：`patches/metal2adreno/tb321fu-air21-round9-*.patch`
  与 `patches/metal/*` 的 21H461 专用 shader 修复（macOS 27.3 的 GPU 走
  `build-gop-legacy-display-27.py` 的 macOS family 绑定和 macOS bundle，不复用旧着色器）。
  以上旧文件保留在基线 commit 中作历史证据，只是不进入 xnu-12377 系列。

## 已准备的 8 核 EL1 PAC 探针（门禁 1）

按 `docs/porting/arm64e.md`：五密钥寄存器 `APIAKey`、`APIBKey`、`APDAKey`、
`APDBKey`、`APGAKey` 在 EL1 写入不 trap；`PACIA` 改变指针、`AUTIA` 复原，
8 核逐一验证。arm64e profile 已带 `native-pac-keys.patch` /
`native-pac-arm64-user-jop.patch`。

本轮已准备：

- `tb321fu-pac-probe.patch`（在 `osfmk/arm/arm_init.c` 的 boot/从核
  `PE_init_cpu()` 后各调用一次 `tb321fu_pac_probe_run()`）：仅当 boot-arg
  `tb321fu-pac-probe=1` 时运行；每核读 `ID_AA64ISAR1_EL1`/`ID_AA64ISAR2_EL1`，
  保存→写测试值→读回→恢复五对密钥，跑 `PACIA`/`AUTIA` round trip，打印
  `PAC-PROBE cpu=N isar1=... isar2=... keys=... pacia=... autia=...`。
  该补丁已随 `build kernel --os macos-27` 的 bootstrap 编译（`arm_init.o` 内可见
  `PAC-PROBE`、`pacia`、`autia`），未上机运行。
- `scripts/check-tb321fu-pac-probe.py`：主机侧逐核日志校验器（要求 0..7 全部出现且
  FEAT_PAuth/五密钥/PACIA/AUTIA 均通过，退出码 0）。
- 上机 gate-1 仅允许通过 `fastboot -s <serial> boot <img>` 纯内存引导，15 秒未满 8 核立即复位。
