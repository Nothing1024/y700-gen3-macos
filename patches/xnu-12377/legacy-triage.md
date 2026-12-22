# 17.7.11 旧板补丁迁往 xnu-12377 的分诊（2026-12-19）

旧基线 `patches/xnu/series`（23 个，xnu-10063 / iPadOS 17.7.11 21H461）**不**直接用于
macOS 27.3（xnu-12377.121.6）。下表记录逐项分诊：核心语义待按 xnu-12377 重做；Round 9
合成观测/微测试桩与 17.7.11 专属实现剥离（旧文件保留在基线 commit，不再进新 series）。

| 旧补丁 | 分诊 | 依据 |
|---|---|---|
| `tb321fu-platform-sleep-hook.patch` | 待重做（核心） | 仅定义 `arm64_platform_sleep_hook` 空指针，供板级电源/睡眠调用。 |
| `tb321fu-4k-bootstrap.patch` | 待重做（核心） | arm64e 仍为 4 KiB 页；需按 xnu-12377 pmap 的 BOOTSTRAP_TABLE_SIZE 重写。 |
| `tb321fu-data-ready.patch` | 待重做（核心） | 旧 RamBlock 等待数据卷发布的 `native_owner_data_prepare` 钩子；xnu-12377 macOS 走 owner Data firmlinks，需改为新接口。 |
| `tb321fu-timebase.patch` | 待重做（核心/观测混合） | 每核 timebase source 记录；macOS profile 另有 `timebase-hz=24000000`、timebase-user 补丁，需去重后保留 TB 特有部分。 |
| `tb321fu-stage3a-personality.patch` | 待重做（板级 personality） | 注册 Tb321fuStage3A 类；macOS 板级 package 类尚未移植到 arm64e。 |
| `tb321fu-gpu-config-tables.patch` | 待重做（GPU） | 旧 NativeAdreno SMMU 配置；macOS 需对照 build-gop-legacy-display-27.py 的 Adreno Metal 插件与 26C5035r 类绑定。 |
| `tb321fu-adreno-sandbox-wildcard.patch` | 待重做（GPU） | 旧 21H461 的沙盒通配；arm64e profile 已有 `zzw-native-adreno-sandbox-grant.patch` 系列，需合并去重。 |
| `tb321fu-backlight-protocol.patch` | 剥离（17.7.11 专属） | 21H461 CoreBrightness 特性探测；macOS 27.3 有 `macos-corebrightness-physical-blcontrol.patch` 与新的背光路径。 |
| `tb321fu-watchdog-policy.patch` | 剥离（旧 launchd 策略） | 依赖旧 `sheng_boot_watchdog_policy` 布局；macOS 用自身 `disable-watchdogd` 与新策略，待重做。 |
| `tb321fu-verbose-console.patch` | 剥离（已被取代） | macOS profile 的 `vc-text=1` + `macos-verbose-text-console.patch` 取代。 |
| `tb321fu-ramoops-console.patch`、`tb321fu-ramoops-brief.patch`、`tb321fu-ramoops-panic.patch`、`tb321fu-capture-return.patch`、`tb321fu-shutdown-note.patch` | 剥离（Round 9 观测栈） | `TB321FU_*` 观测/ramoops 调试文字与 `tb321fu_ramoops_*` 钩子，属主机研究/诊断，不是启动必需。 |
| `tb321fu-panel-methods.patch`、`tb321fu-display-job.patch` | 剥离（17.7.11 显示探针） | 依赖旧 `tb321fu_display_job` 与 21H461 面板缓存 plist 机制；macOS 用 `text_fixups` + GRAPH 新路径。 |
| `tb321fu-user-exc-diag.patch`、`tb321fu-core-entry.patch`、`tb321fu-app-exit.patch`、`tb321fu-poster-stats.patch`、`tb321fu-compact-progress.patch`、`tb321fu-c-flag.patch` | 剥离（Round 9 合成微测试桩） | 以 `TB321FU_CPU_C_FLAG`、`TB321FU_CORE_ENTRY`、`TB321FU_APP_TIMES`、`TB321FU_POSTER_STATS`、`TB321FU_COMPACT_PROGRESS` 等宏隔离的观测/计时桩。 |

已迁入本目录 series 的最小核心补丁只有 `tb321fu-cpu-start-dcache-flush.patch`（三处
`flush_dcache`，根治 ~5% 从核漏启）。

## 17.7.11 专属着色器补丁的剥离清单

- `patches/metal2adreno/tb321fu-air21-round9-*.patch`（26 个 Round 9 着色器/管线探针）
- `patches/metal2adreno/tb321fu-air21*.patch`、`tb321fu-ipados17-m2a.patch`、
  `tb321fu-nv12-parallel.patch`、`tb321fu-round9-apps-*.patch` 等旧 21H461 shader 补丁
- `patches/metal/`（map/texture-copy/video/audio 旧 17.6/21H461 试验）
- 它们不进 macOS 27.3 构建；macOS GPU 应由 macOS profile + Adreno Metal 插件 bundle
  （`/Library/GPUBundles`）承担，需另行移植。
