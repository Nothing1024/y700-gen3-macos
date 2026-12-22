// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU / SM8650P 4-domain CPU EPSS + L3 DVFS driver.
// Hardware domains on SM8650P:
//   domain 0 (0x17d91000): cpu 0, 1       (2x Cortex-A520, E cluster, up to 2.27 GHz)
//   domain 1 (0x17d92000): cpu 5, 6       (2x Cortex-A720-low, P cluster, up to 2.96 GHz)
//   domain 2 (0x17d93000): cpu 7          (1x Cortex-X4, Prime cluster, up to 3.30 GHz)
//   domain 3 (0x17d94000): cpu 2, 3, 4    (3x Cortex-A720-high, P cluster, up to 3.15 GHz)
//   L3 EPSS  (0x17d90000): shared-offset vote 0x90, LUT 0x100
// Note: gDdrEnable defaults to 0 on TB321FU because Adreno 750 holds DRV2 MC0/SH0 >= 1780
// (nt01_enter_gpu_ddr()); down-voting MC0/SH0 from CPU DVFS would violate the GPU DDR floor.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <pexpert/pexpert.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <string.h>
#include "PadPlatformLock.h"
#include "PadRpmhVote.h"
#include "PadThermal.h"

extern "C" {
extern uint64_t sheng_cpu_idle_mach(int cpu) __attribute__((weak_import));
extern volatile uint32_t native_adreno_method_stats[22][4] __attribute__((weak_import));
extern volatile uint32_t nt01_gpu_published __attribute__((weak_import));
extern void tb321fu_dpu_power_apply_ddr_floor(void) __attribute__((weak_import));
volatile uint32_t tb321fu_prime_hot = 0u;
}

namespace {
constexpr unsigned kDomains = 4;
constexpr unsigned kCpus = 8;
constexpr uint64_t kDomainBase[kDomains] = {0x17d91000ULL, 0x17d92000ULL, 0x17d93000ULL, 0x17d94000ULL};
constexpr unsigned kDomainCpus[kDomains] = {2, 2, 1, 3};
constexpr unsigned kCpuDomain[kCpus] = {0, 0, 3, 3, 3, 1, 1, 2};
constexpr uint64_t kL3Base = 0x17d90000ULL;
constexpr uint64_t kWindowSize = 0x1000ULL;
constexpr uint32_t kRegEnable = 0x0;
constexpr uint32_t kRegDomainState = 0x20;
constexpr uint32_t kRegL3Vote = 0x90;
constexpr uint32_t kRegDcvsCtrl = 0xb0;
constexpr uint32_t kRegFreqLut = 0x100;
constexpr uint32_t kRegPerfState = 0x320;
constexpr unsigned kLutEntries = 40;
constexpr uint32_t kXoKHz = 19200;
constexpr uint32_t kGpllHalfKHz = 300000;

struct Window {
    IOMemoryMap *map;
    uintptr_t va;
    int voted;
    uint32_t votedKHz;
    uint32_t preKHz;
    uint32_t minKHz;
    uint32_t maxKHz;
    unsigned rawRows;
    unsigned usableRows;
    uint32_t dcvsCtrl;
};

struct Levels {
    unsigned count;
    uint8_t index[kLutEntries];
    uint32_t khz[kLutEntries];
};

Window gDomain[kDomains], gL3;
Levels gLevels[kDomains], gL3Levels;
unsigned gMode = 4;
unsigned gL3Enable = 1;
unsigned gDdrEnable = 1;
uint32_t gCapKHz = 0;
uint32_t gFloorKHz = 0;
unsigned gFrameMs = 100;
unsigned gFramePct = 55;
IOLock *gLock = nullptr;
unsigned gStarted = 0;
volatile uint32_t gStage = 0;
volatile uint32_t gGovChanges[kDomains];
volatile uint32_t gGovMeanMHz[kDomains];
volatile uint32_t gGovMeanBusy[kDomains];
volatile uint32_t gThrottleBusy[kDomains];
volatile uint32_t gThrottleHits[kDomains];
volatile uint32_t gThrottleMinMHz[kDomains];
volatile uint32_t gFrameWindows = 0;
volatile uint32_t gCurBusyPm[kDomains];
volatile uint64_t gInputBoostEnd = 0;
volatile uint32_t gInputBoosts = 0;
uint64_t gInputBoostDurAbs = 0;

// CPU-side LPDDR5X (MC0) + LLCC (SH0) + ACV dynamic RPMh voting via PadRpmhVote (DRV2 TCS 2).
// PadRpmhVote merges per-client votes (max/sum for SH0/MC0, bitwise-OR for ACV 0x50068), so CPU can
// safely drop to level 0 (release) at idle without disturbing Nt01DdrLease, and assert ACV bit 2
// (LPDDR5X low-latency perfmode) at level >= 6 without clobbering GPU's bit 3 (0x8).
constexpr unsigned kDdrLevels = 10u;
constexpr uint32_t kCpuDdrKbps[kDdrLevels] = {
    0u, 2136718u, 3000000u, 6074218u, 6671875u,
    8171875u, 10687500u, 12449218u, 14398437u, 16500000u
};
struct CpuDdrState {
    bool ready = false;
    unsigned count = 0;
    uint32_t addrs[3] = {};
    uint32_t words[kDdrLevels][3] = {};
    unsigned curLevel = 0u;
    uint32_t votesOk = 0;
    uint32_t votesFail = 0;
} gDdr;

void initCpuDdr() {
    if (!gDdrEnable || gDdr.ready) return;
    Opd2404RpmhInfo sh0{}, mc0{}, acv{};
    if (!opd2404_rpmh_lookup("SH0", &sh0) || !opd2404_rpmh_lookup("MC0", &mc0) ||
        !sh0.address || !sh0.unit || !mc0.address || !mc0.unit) {
        return;
    }
    const bool haveAcv = opd2404_rpmh_lookup("ACV", &acv) && acv.address != 0u;
    Opd2404RpmhInfo list[3] = { sh0, mc0, acv };
    const uint32_t busw[3] = { 16u, 4u, 0u };
    gDdr.count = haveAcv ? 3u : 2u;
    for (unsigned j = 0; j < gDdr.count; ++j) {
        gDdr.addrs[j] = list[j].address;
        const bool commit = (j + 1u == gDdr.count) || (list[j].vcd != list[j + 1u].vcd);
        for (unsigned i = 0; i < kDdrLevels; ++i) {
            if (j == 2u) {
                uint32_t w = commit ? 0x40000000u : 0u;
                if (kCpuDdrKbps[i] >= 10687500u) w |= (0x20000000u | 4u);
                gDdr.words[i][j] = w;
            } else {
                gDdr.words[i][j] = opd2404_rpmh_encode_bcm(
                    &list[j], kCpuDdrKbps[i], kCpuDdrKbps[i], busw[j], commit);
            }
        }
    }
    gDdr.curLevel = 0u;
    gDdr.ready = true;
}

void setCpuDdrLevel(unsigned level) {
    if (!gDdrEnable || !gDdr.ready) return;
    // Wait until Adreno GPU bringup finishes enterBcmLease() + publishMetal() before touching DRV2 BCMs.
    static int sGpuPower = -1;
    if (sGpuPower < 0) {
        unsigned gp = 0u;
        PE_parse_boot_argn("gpu-power", &gp, sizeof(gp));
        sGpuPower = (gp != 0u) ? 1 : 0;
    }
    if (sGpuPower > 0) {
        if (!(&nt01_gpu_published) || __atomic_load_n(&nt01_gpu_published, __ATOMIC_ACQUIRE) == 0u) return;
    }
    if (&tb321fu_dpu_power_apply_ddr_floor) tb321fu_dpu_power_apply_ddr_floor();
    if (level >= kDdrLevels) level = kDdrLevels - 1u;
    if (level == gDdr.curLevel) return;
    uint32_t vals[3] = { gDdr.words[level][0], gDdr.words[level][1], gDdr.words[level][2] };
    if (opd2404_rpmh_send(OPD2404_RPMH_CLIENT_CPU, gDdr.addrs, vals, gDdr.count)) {
        gDdr.curLevel = level;
        ++gDdr.votesOk;
    } else {
        ++gDdr.votesFail;
    }
}

inline uint32_t rd32(uintptr_t base, uint32_t reg) {
    return *reinterpret_cast<volatile uint32_t *>(base + reg);
}

inline void wr32(uintptr_t base, uint32_t reg, uint32_t value) {
    *reinterpret_cast<volatile uint32_t *>(base + reg) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}

inline uint32_t lutKHz(uint32_t row) {
    const uint32_t src = row >> 30;
    const uint32_t lval = row & 0xff;
    return src ? kXoKHz * lval : kGpllHalfKHz;
}

bool mapWindow(Window &w, uint64_t base) {
    IODeviceMemory *mem = IODeviceMemory::withRange(base, kWindowSize);
    w.map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (mem) mem->release();
    w.va = w.map ? static_cast<uintptr_t>(w.map->getVirtualAddress()) : 0;
    w.voted = -1;
    return w.va != 0;
}

void buildLevels(Window &w, Levels &l, bool filterTurbo) {
    l.count = 0;
    w.rawRows = 0;
    uint32_t prev = 0;
    for (unsigned i = 0; i < kLutEntries; ++i) {
        const uint32_t row = rd32(w.va, kRegFreqLut + i * 4);
        const uint32_t khz = lutKHz(row);
        if (!khz || (i > 0 && khz == prev)) break;
        w.rawRows = i + 1;
        prev = khz;
        if (filterTurbo && ((row >> 16) & 7) == 1) continue;
        if (gCapKHz && khz > gCapKHz) continue;
        unsigned at = l.count;
        while (at > 0 && l.khz[at - 1] > khz) {
            l.khz[at] = l.khz[at - 1];
            l.index[at] = l.index[at - 1];
            --at;
        }
        l.khz[at] = khz;
        l.index[at] = static_cast<uint8_t>(i);
        ++l.count;
    }
    if (!l.count && filterTurbo) {
        buildLevels(w, l, false);
        return;
    }
    if (gFloorKHz && l.count > 1) {
        unsigned first = 0;
        while (first + 1 < l.count && l.khz[first] < gFloorKHz) ++first;
        for (unsigned i = first; i < l.count; ++i) {
            l.khz[i - first] = l.khz[i];
            l.index[i - first] = l.index[i];
        }
        l.count -= first;
    }
    w.usableRows = l.count;
    w.minKHz = l.count ? l.khz[0] : 0;
    w.maxKHz = l.count ? l.khz[l.count - 1] : 0;
}

void setDomainLevel(unsigned d, unsigned at) {
    Window &w = gDomain[d];
    const uint32_t level = gLevels[d].index[at];
    wr32(w.va, kRegPerfState, level);
    const uint32_t dcvs = rd32(w.va, kRegDcvsCtrl);
    w.dcvsCtrl = dcvs;
    if (dcvs & 1) {
        for (unsigned c = 1; c < kDomainCpus[d]; ++c) {
            wr32(w.va, kRegPerfState + c * 4, level);
        }
    }
    w.voted = static_cast<int>(level);
    w.votedKHz = gLevels[d].khz[at];
}

void setL3Level(unsigned at) {
    if (!gL3Enable || !gL3.va || at >= gL3Levels.count) return;
    const uint32_t level = gL3Levels.index[at];
    if (gL3.voted == static_cast<int>(level)) return;
    wr32(gL3.va, kRegL3Vote, level);
    gL3.voted = static_cast<int>(level);
    gL3.votedKHz = gL3Levels.khz[at];
}

void initEnabledWindows(bool applyStaticVote) {
    for (unsigned d = 0; d < kDomains; ++d) {
        Window &w = gDomain[d];
        if (!w.va || !(rd32(w.va, kRegEnable) & 1)) continue;
        if (!w.usableRows) {
            w.preKHz = (rd32(w.va, kRegDomainState) & 0xff) * kXoKHz;
            w.dcvsCtrl = rd32(w.va, kRegDcvsCtrl);
            buildLevels(w, gLevels[d], kDomainCpus[d] > 1);
        }
        if (applyStaticVote && w.voted < 0 && gLevels[d].count) {
            setDomainLevel(d, gLevels[d].count - 1);
        }
    }
    if (gL3.va && (rd32(gL3.va, kRegEnable) & 1)) {
        if (!gL3.usableRows) {
            buildLevels(gL3, gL3Levels, false);
        }
        if (applyStaticVote && gL3.voted < 0 && gL3Levels.count) {
            setL3Level(gL3Levels.count - 1);
        }
    }
}

void governorThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "tb321fu-cpufreq");
    uint64_t lastIdle[kCpus] = {};
    uint64_t lastT = mach_absolute_time();
    for (unsigned c = 0; c < kCpus; ++c) {
        lastIdle[c] = &sheng_cpu_idle_mach ? sheng_cpu_idle_mach(static_cast<int>(c)) : 0;
    }
    unsigned cur[kDomains] = {};
    unsigned down[kDomains] = {};
    bool ready[kDomains] = {};
    bool l3Ready = false;
    unsigned curL3 = 0;
    unsigned downL3 = 0;

    uint64_t frameAbs = 0, frameEnd = 0;
    nanoseconds_to_absolutetime(static_cast<uint64_t>(gFrameMs) * 1000000ull, &frameAbs);
    uint32_t submits = &native_adreno_method_stats
        ? (native_adreno_method_stats[5][0] + native_adreno_method_stats[19][0] + native_adreno_method_stats[21][0])
        : 0;

    uint64_t winNs = 0;
    uint64_t khzNs[kDomains] = {};
    uint64_t busyNs[kDomains] = {};
    uint32_t changes[kDomains] = {};
    bool fastPoll = false;
    bool idlePoll = false;
    unsigned thermTick = 0;
    unsigned downDdr = 0;
    uint64_t ewmaBusy[kDomains] = {};
    uint64_t ewmaPBusy = 0;
    bool multiCoreHeavy = false;
    uint8_t highStreak[kDomains] = {};
    uint32_t lastStateKHz[kDomains] = {};
    int32_t lastMaxCpuTempMc = 0;
    initCpuDdr();

    for (;;) {
        IOSleep(fastPoll ? 8 : (idlePoll ? 64 : 16));
        if ((++thermTick & 7u) == 0u && (!idlePoll || lastMaxCpuTempMc >= 82000)) {
            tb321fu_thermal_sample();
        }
        int32_t domTempMc[kDomains] = {0, 0, 0, 0};
        int32_t maxCpuTempMc = 0;
        for (unsigned d = 0; d < kDomains; ++d) {
            const int32_t tmc = __atomic_load_n(&tb321fu_thermal_now[d], __ATOMIC_RELAXED);
            if (tmc > 0 && tmc < 150000) {
                domTempMc[d] = tmc;
                if (tmc > maxCpuTempMc) maxCpuTempMc = tmc;
            }
        }
        const int32_t cpuss = __atomic_load_n(&tb321fu_thermal_now[PAD_TG_CPUSS], __ATOMIC_RELAXED);
        if (cpuss > maxCpuTempMc && cpuss < 150000) maxCpuTempMc = cpuss;
        lastMaxCpuTempMc = maxCpuTempMc;
        const int32_t otherMc = __atomic_load_n(&tb321fu_thermal_now[PAD_TG_OTHER], __ATOMIC_RELAXED);
        const int32_t battMc = (&tb321fu_battery_temp_mc)
            ? __atomic_load_n(&tb321fu_battery_temp_mc, __ATOMIC_RELAXED) : PAD_THERMAL_NONE;
        const bool lpm = (__atomic_load_n(&tb321fu_lpm_enabled, __ATOMIC_ACQUIRE) != 0u);
        const bool crit = (__atomic_load_n(&tb321fu_thermal_crit_active, __ATOMIC_ACQUIRE) != 0u);

        const uint64_t t = mach_absolute_time();
        const uint64_t dt = t - lastT;
        lastT = t;
        if (!dt) continue;

        uint64_t ns = 0;
        absolutetime_to_nanoseconds(dt, &ns);
        winNs += ns;

        uint32_t submitDelta = 0u;
        if (frameAbs && &native_adreno_method_stats) {
            const uint32_t now = native_adreno_method_stats[5][0] + native_adreno_method_stats[19][0] + native_adreno_method_stats[21][0];
            submitDelta = now - submits;
            if (submitDelta >= 2u) {
                frameEnd = t + frameAbs;
            }
            submits = now;
        }
        const uint64_t inputEnd = __atomic_load_n(&gInputBoostEnd, __ATOMIC_RELAXED);
        const bool touchActive = (t < inputEnd);
        const bool framing = (t < frameEnd) || touchActive;
        if (framing) __atomic_fetch_add(&gFrameWindows, 1u, __ATOMIC_RELAXED);

        // Per-domain max core busy (matching Caihong PadCpuFreq.cpp) so 3 lightly-loaded
        // background desktop cores do not sum to 750pm and falsely slam d3/L3/DDR to max OPP,
        // while sustained single-core & multi-core workloads ramp to full turbo within 2 ticks.
        uint64_t busy[kDomains] = {};
        uint64_t pBusyPm = 0;
        for (unsigned c = 0; c < kCpus; ++c) {
            const uint64_t idle = &sheng_cpu_idle_mach ? sheng_cpu_idle_mach(static_cast<int>(c)) : 0;
            const uint64_t di = idle - lastIdle[c];
            lastIdle[c] = idle;
            const uint64_t b = di >= dt ? 0 : (dt - di) * 1000 / dt;
            const unsigned d = kCpuDomain[c];
            if (b > busy[d]) busy[d] = b;
            if (d > 0u) pBusyPm += b;
        }
        unsigned activePDomains = 0;
        for (unsigned d = 0; d < kDomains; ++d) {
            if (busy[d] > 1000u) busy[d] = 1000u;
            if (busy[d] >= 820u) {
                if (highStreak[d] < 8) ++highStreak[d];
            } else {
                highStreak[d] = 0;
            }
            if (highStreak[d] >= 2) {
                ewmaBusy[d] = (ewmaBusy[d] + busy[d] * 3u) / 4u;
            } else {
                ewmaBusy[d] = (ewmaBusy[d] * 3u + busy[d]) / 4u;
            }
            if (d > 0u && ewmaBusy[d] >= 500u) ++activePDomains;
        }
        ewmaPBusy = (ewmaPBusy * 3u + pBusyPm) / 4u;
        if (!multiCoreHeavy) {
            if (ewmaPBusy >= 2500u || (activePDomains == 3u && ewmaPBusy >= 2100u)) multiCoreHeavy = true;
        } else {
            if (ewmaPBusy < 1800u && activePDomains < 3u) multiCoreHeavy = false;
        }

        uint64_t maxPBusy = 0;
        for (unsigned d = 1; d < kDomains; ++d) {
            if (ewmaBusy[d] > maxPBusy) maxPBusy = ewmaBusy[d];
        }
        const uint64_t avgPBusy = (ewmaBusy[1] * 2u + ewmaBusy[2] + ewmaBusy[3] * 3u) / 6u;
        const uint64_t blendedPBusy = (avgPBusy > maxPBusy / 2u) ? avgPBusy : (maxPBusy / 2u);
        const uint64_t busPBusy = (maxPBusy >= 820u || multiCoreHeavy) ? maxPBusy : blendedPBusy;
        const unsigned downHold = fastPoll ? 5u : 3u;

        uint32_t effectiveSpeedLimitPct = 100u;
        IOLockLock(gLock);
        for (unsigned d = 0; d < kDomains; ++d) {
            const uint64_t effBusy = ewmaBusy[d];
            gCurBusyPm[d] = static_cast<uint32_t>(effBusy);
            Window &w = gDomain[d];
            if (!w.va || !(rd32(w.va, kRegEnable) & 1)) continue;
            Levels &l = gLevels[d];
            if (!ready[d]) {
                if (!w.usableRows) {
                    w.preKHz = (rd32(w.va, kRegDomainState) & 0xff) * kXoKHz;
                    w.dcvsCtrl = rd32(w.va, kRegDcvsCtrl);
                    buildLevels(w, l, kDomainCpus[d] > 1);
                }
                if (!l.count) continue;
                cur[d] = l.count - 1;
                setDomainLevel(d, cur[d]);
                ready[d] = true;
            }

            unsigned want = l.count - 1;
            const bool uiBurst = touchActive || (framing && submitDelta >= 2u);
            const uint64_t effLoad = ((uiBurst || highStreak[d] >= 2u) && d > 0 && busy[d] > effBusy)
                ? busy[d] : effBusy;
            const uint64_t maxJumpBusy = (touchActive && d > 0) ? 680u : 820u;
            if (effLoad < maxJumpBusy) {
                const uint64_t utilMul = (touchActive && d > 0) ? 150u : (uiBurst && d > 0 ? 135u : 125u);
                uint64_t need = static_cast<uint64_t>(l.khz[cur[d]]) * effLoad * utilMul / 100000;
                // Gentle anti-trap ramp only for genuine sustained load (>=35% PELT busy) so brief
                // desktop wakeups stay in the low-voltage 480-900 MHz band.
                if (effLoad >= 350u) {
                    const uint64_t prop = static_cast<uint64_t>(l.khz[l.count - 1]) * effLoad / 900u;
                    if (prop > need) need = prop;
                }
                want = 0;
                while (want + 1 < l.count && l.khz[want] < need) ++want;
            }
            const uint32_t stateKHz = (rd32(w.va, kRegDomainState) & 0xff) * kXoKHz;
            lastStateKHz[d] = stateKHz;
            if (effBusy >= 500 && cur[d] < l.count) {
                gThrottleBusy[d] = gThrottleBusy[d] + 1;
                if (stateKHz && stateKHz * 5 < l.khz[cur[d]] * 4) {
                    gThrottleHits[d] = gThrottleHits[d] + 1;
                    const uint32_t stateMHz = stateKHz / 1000;
                    if (!gThrottleMinMHz[d] || stateMHz < gThrottleMinMHz[d]) gThrottleMinMHz[d] = stateMHz;
                }
            }
            if ((touchActive && d > 0 && (effBusy >= 150u || busy[d] >= 220u)) ||
                (uiBurst && d > 0 && effBusy >= 320u)) {
                // Interactive UI deadline boost: lift P/Prime on touch or active 60/120 Hz animations.
                const unsigned boostPct = (touchActive && d == 2 && busy[d] >= 450u) ? 85u : gFramePct;
                const uint32_t floorKHz = static_cast<uint32_t>(
                    (static_cast<uint64_t>(l.khz[l.count - 1]) * boostPct) / 100u);
                while (want + 1 < l.count && l.khz[want] < floorKHz) ++want;
            }

            // Per-rail SM8650P thermal/battery/LPM/critical ceiling (lowest wins):
            //   - d1 (cpu5..6) & d2 (cpu7 X4) share VDD_APC1 + apc1_cluster LMh (95 C cliff):
            //     step proactively before 95 C so VDD_APC1 sustains ~2.3-2.6 GHz instead of
            //     tripping hardware LMh's 1.48 GHz / 480 MHz lockstep collapse.
            //   - d3 (cpu2..4, 3.15 GHz) owns independent rail VDD_APC2: never throttle d3
            //     from d2's hotspot; use d3's own temperature (bounded only by cpuss >= 93 C).
            unsigned capPct = 100u;
            if (crit) {
                capPct = 1u;
            } else {
                int32_t effTempMc = domTempMc[d];
                if (d == 1u || d == 2u) {
                    const int32_t apc1Mc = (domTempMc[1] > domTempMc[2]) ? domTempMc[1] : domTempMc[2];
                    effTempMc = multiCoreHeavy ? apc1Mc : domTempMc[d];
                } else if (d == 3u && cpuss >= 93000 && cpuss < 150000 && cpuss > effTempMc) {
                    effTempMc = cpuss;
                }
                if (!multiCoreHeavy) {
                    if (effTempMc >= 108000) capPct = 1u;
                    else if (effTempMc >= 103000) capPct = 30u;
                    else if (effTempMc >= 100000) capPct = 45u;
                    else if (effTempMc >= 97000) capPct = (d == 2u) ? 60u : 70u;
                    else if (effTempMc >= 95000) capPct = (d == 2u) ? 74u : 85u;
                    else if (effTempMc >= 93000) capPct = (d == 2u) ? 84u : 94u;
                    else if (effTempMc >= 91000 && d == 2u) capPct = 92u;
                } else if (effTempMc >= 87000) {
                    if (effTempMc >= 106000) capPct = 1u;
                    else if (effTempMc >= 101000) capPct = 35u;
                    else if (d == 2u) {
                        if (effTempMc >= 96000) capPct = 55u;
                        else if (effTempMc >= 93000) capPct = 68u;
                        else if (effTempMc >= 90000) capPct = 76u;
                        else capPct = 84u;
                    } else if (d == 1u) {
                        if (effTempMc >= 97000) capPct = 58u;
                        else if (effTempMc >= 94000) capPct = 72u;
                        else if (effTempMc >= 91000) capPct = 80u;
                        else if (effTempMc >= 88000) capPct = 86u;
                    } else if (d == 3u) {
                        if (effTempMc >= 98000) capPct = 58u;
                        else if (effTempMc >= 95000) capPct = 76u;
                        else if (effTempMc >= 92000) capPct = 84u;
                        else if (effTempMc >= 89000) capPct = 92u;
                    } else {
                        // Keep high-efficiency E-cores (d0) strong during 8T loads (aligned with Caihong SM8650).
                        if (effTempMc >= 99000) capPct = 50u;
                        else if (effTempMc >= 95000) capPct = 70u;
                        else if (effTempMc >= 92000) capPct = 82u;
                        else if (effTempMc >= 89000) capPct = 92u;
                    }
                }
                // Battery pack thermal protection (>= 45.5 / 47.0 / 49.0 C).
                if (battMc != PAD_THERMAL_NONE && battMc >= 45500 && battMc <= 90000) {
                    unsigned bCap = 100u;
                    if (battMc >= 49000) bCap = 35u;
                    else if (battMc >= 47000) bCap = 60u;
                    else bCap = multiCoreHeavy ? 88u : 92u;
                    if (bCap < capPct) capPct = bCap;
                }
                // macOS Low Power Mode ceiling (d0<=1.5G, d1/d3<=2.0G, d2<=2.2G).
                if (lpm) {
                    static constexpr uint32_t kLpmMaxKHz[kDomains] = { 1500000u, 2000000u, 2200000u, 2000000u };
                    const unsigned lpmPct = l.khz[l.count - 1]
                        ? static_cast<unsigned>((static_cast<uint64_t>(kLpmMaxKHz[d]) * 100u) / l.khz[l.count - 1])
                        : 65u;
                    if (lpmPct < capPct) capPct = lpmPct;
                }
            }
            if (d > 0 && capPct < effectiveSpeedLimitPct) effectiveSpeedLimitPct = capPct;
            bool clampedDown = false;
            if (l.count > 1 && capPct < 100u) {
                unsigned maxIdx = 0;
                if (capPct > 1u) {
                    const uint32_t capKHz = static_cast<uint32_t>(
                        (static_cast<uint64_t>(l.khz[l.count - 1]) * capPct) / 100u);
                    while (maxIdx + 1 < l.count && l.khz[maxIdx + 1] <= capKHz) ++maxIdx;
                }
                if (want > maxIdx) { want = maxIdx; clampedDown = true; }
            }

            if (want > cur[d]) {
                cur[d] = want;
                down[d] = 0;
                setDomainLevel(d, want);
                ++changes[d];
            } else if (want < cur[d]) {
                if (crit || clampedDown || ++down[d] >= downHold) {
                    cur[d] = want;
                    down[d] = 0;
                    setDomainLevel(d, want);
                    ++changes[d];
                }
            } else {
                down[d] = 0;
            }
            const uint32_t actualKHz = stateKHz ? stateKHz : l.khz[cur[d]];
            khzNs[d] += static_cast<uint64_t>(actualKHz) / 1000 * ns;
            busyNs[d] += busy[d] * ns / 10;
        }
        __atomic_store_n(&tb321fu_cpu_speed_limit_pct, effectiveSpeedLimitPct, __ATOMIC_RELEASE);
        // Proactive thermal-aware 1T Prime handoff: before Cortex-X4 hits Qualcomm's 95 C VDD_APC1
        // LMh cliff (>=92 C & slowed <2.85 GHz, or >=93.5 C) while independent-rail d3 (3.15 GHz)
        // is cool (<87 C), set tb321fu_prime_hot=1 so scheduler actively evicts CPU 7 onto d3.
        const uint32_t prevHot = __atomic_load_n(&tb321fu_prime_hot, __ATOMIC_RELAXED);
        uint32_t nextHot = prevHot;
        if (multiCoreHeavy || domTempMc[2] < 85000 || domTempMc[3] >= 90000) {
            nextHot = 0u;
        } else if (!multiCoreHeavy && domTempMc[3] > 0 && domTempMc[3] < 87000 &&
                   (domTempMc[2] >= 93500 ||
                    (domTempMc[2] >= 92000 && lastStateKHz[2] > 0u && lastStateKHz[2] < 2850000u))) {
            nextHot = 1u;
        }
        if (nextHot != prevHot) __atomic_store_n(&tb321fu_prime_hot, nextHot, __ATOMIC_RELEASE);

        fastPoll = touchActive || maxPBusy >= 500u;
        idlePoll = !framing && maxPBusy < 120u && ewmaBusy[0] < 200u;
        if (gL3Enable && gL3.va && (rd32(gL3.va, kRegEnable) & 1)) {
            if (!l3Ready) {
                if (!gL3.usableRows) buildLevels(gL3, gL3Levels, false);
                if (gL3Levels.count) {
                    curL3 = gL3Levels.count - 1;
                    setL3Level(curL3);
                    l3Ready = true;
                }
            }
            if (l3Ready && gL3Levels.count) {
                const uint64_t l3Load = (busPBusy > ewmaBusy[0] / 2u) ? busPBusy : (ewmaBusy[0] / 2u);
                unsigned wantL3 = gL3Levels.count - 1;
                if (l3Load < 800u) {
                    wantL3 = static_cast<unsigned>(l3Load * (gL3Levels.count - 1) / 800u);
                    if (touchActive && wantL3 < (gL3Levels.count - 1) / 2) {
                        wantL3 = (gL3Levels.count - 1) / 2;
                    }
                }
                // Keep full 2035 MHz L3 up to 96 C on 1T/2T (!multiCoreHeavy) so single-core
                // latency/bandwidth peaks, and share VDD_L3/CPUSS thermal headroom during hot
                // sustained 8T loads (>=89/93 C) so cores stay out of Qualcomm's 95 C LMh cliff.
                unsigned l3CapPct = crit ? 1u : 100u;
                const int32_t l3TempMc = (otherMc > maxCpuTempMc && otherMc < 150000) ? otherMc : maxCpuTempMc;
                if (!crit) {
                    if (multiCoreHeavy) {
                        if (l3TempMc >= 105000) l3CapPct = 1u;
                        else if (l3TempMc >= 98000) l3CapPct = 45u;
                        else if (l3TempMc >= 93000) l3CapPct = 68u;
                        else if (l3TempMc >= 89000) l3CapPct = 80u;
                    } else {
                        if (l3TempMc >= 105000) l3CapPct = 1u;
                        else if (l3TempMc >= 100000) l3CapPct = 50u;
                        else if (l3TempMc >= 96000) l3CapPct = 75u;
                    }
                    if (battMc != PAD_THERMAL_NONE && battMc >= 47000 && battMc <= 90000) {
                        const unsigned bL3 = (battMc >= 49000) ? 35u : 65u;
                        if (bL3 < l3CapPct) l3CapPct = bL3;
                    }
                    if (lpm && l3CapPct > 60u) l3CapPct = 60u;
                }
                if (l3CapPct < 100u) {
                    unsigned maxL3 = (l3CapPct <= 1u) ? 0u : ((gL3Levels.count - 1) * l3CapPct / 100u);
                    if (wantL3 > maxL3) wantL3 = maxL3;
                }
                if (wantL3 > curL3) {
                    curL3 = wantL3;
                    downL3 = 0;
                    setL3Level(curL3);
                } else if (wantL3 < curL3) {
                    if (crit || ++downL3 >= 6) {
                        curL3 = wantL3;
                        downL3 = 0;
                        setL3Level(curL3);
                    }
                } else {
                    downL3 = 0;
                }
            }
        }
        // Dynamic CPU LPDDR5X/LLCC + ACV perfmode voting (0..9) driven by PELT-smoothed busPBusy
        // so single-tick background wakeups keep DDR at 0/9 (and ACV released) at desktop idle,
        // while sustained 1T/8T CPU bursts claim Level 9 (16.5 GB/s/ch + ACV bit 2) within ~32ms.
        unsigned wantDdr = 0u;
        if (!crit) {
            if (busPBusy >= 780u || multiCoreHeavy) wantDdr = 9u;
            else if (busPBusy >= 500u) wantDdr = 7u;
            else if (busPBusy >= 260u || touchActive) wantDdr = 5u;
            else if (busPBusy >= 120u || ewmaBusy[0] >= 550u) wantDdr = 2u;
            else wantDdr = 0u;
            if (lpm && wantDdr > 4u) wantDdr = 4u;
            if (battMc != PAD_THERMAL_NONE && battMc >= 47000 && battMc <= 90000) {
                const unsigned bDdr = (battMc >= 49000) ? 2u : 5u;
                if (wantDdr > bDdr) wantDdr = bDdr;
            }
            if (otherMc >= 96000 && otherMc < 150000 && wantDdr > 4u) wantDdr = 4u;
        }
        IOLockUnlock(gLock);

        if (gDdrEnable && gDdr.ready) {
            if (wantDdr > gDdr.curLevel) {
                downDdr = 0;
                setCpuDdrLevel(wantDdr);
            } else if (wantDdr < gDdr.curLevel) {
                if (crit || ++downDdr >= 8u) {
                    downDdr = 0;
                    setCpuDdrLevel(wantDdr);
                }
            } else {
                downDdr = 0;
            }
        }

        if (winNs >= 5000000000ull) {
            for (unsigned d = 0; d < kDomains; ++d) {
                gGovChanges[d] = changes[d];
                gGovMeanMHz[d] = static_cast<uint32_t>(khzNs[d] / winNs);
                gGovMeanBusy[d] = static_cast<uint32_t>(busyNs[d] / winNs);
                changes[d] = 0;
                khzNs[d] = 0;
                busyNs[d] = 0;
            }
            winNs = 0;
        }
    }
}
}  // namespace

extern "C" void tb321fu_cpufreq_start(void) {
    unsigned expected = 0;
    if (!__atomic_compare_exchange_n(&gStarted, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;

    unsigned mode = 4, capMHz = 0, minMHz = 0, frameMs = 100, framePct = 55, l3En = 1, ddrEn = 1;
    PE_parse_boot_argn("tb321fu-cpufreq", &mode, sizeof(mode));
    PE_parse_boot_argn("tb321fu-cpufreq-cap", &capMHz, sizeof(capMHz));
    PE_parse_boot_argn("tb321fu-cpufreq-min", &minMHz, sizeof(minMHz));
    PE_parse_boot_argn("tb321fu-cpufreq-frame-ms", &frameMs, sizeof(frameMs));
    PE_parse_boot_argn("tb321fu-cpufreq-frame-pct", &framePct, sizeof(framePct));
    PE_parse_boot_argn("tb321fu-cpufreq-l3", &l3En, sizeof(l3En));
    PE_parse_boot_argn("tb321fu-cpu-ddr", &ddrEn, sizeof(ddrEn));

    gMode = mode;
    gL3Enable = l3En ? 1u : 0u;
    gDdrEnable = ddrEn ? 1u : 0u;
    gCapKHz = capMHz * 1000u;
    gFloorKHz = minMHz * 1000u;
    gFrameMs = frameMs;
    gFramePct = framePct > 100 ? 100 : framePct;
    nanoseconds_to_absolutetime(220ULL * 1000000ULL, &gInputBoostDurAbs);
    if (!gMode) return;

    gLock = IOLockAlloc();
    if (!gLock) return;
    gStage = 1;
    for (unsigned d = 0; d < kDomains; ++d) mapWindow(gDomain[d], kDomainBase[d]);
    mapWindow(gL3, kL3Base);

    IOLockLock(gLock);
    initEnabledWindows(gMode == 3);
    gStage = 2;
    IOLockUnlock(gLock);

    if (gMode >= 4 && &sheng_cpu_idle_mach) {
        thread_t thread = THREAD_NULL;
        if (kernel_thread_start(governorThread, nullptr, &thread) == KERN_SUCCESS) {
            thread_deallocate(thread);
            gStage = 3;
        }
    }
}

extern "C" void tb321fu_cpufreq_input_boost(void) {
    if (!gInputBoostDurAbs) return;
    const uint64_t now = mach_absolute_time();
    const uint64_t end = now + gInputBoostDurAbs;
    const uint64_t prev = __atomic_load_n(&gInputBoostEnd, __ATOMIC_RELAXED);
    if (end > prev) {
        __atomic_store_n(&gInputBoostEnd, end, __ATOMIC_RELEASE);
        __atomic_fetch_add(&gInputBoosts, 1u, __ATOMIC_RELAXED);
    }
}

extern "C" unsigned tb321fu_cpufreq_report(char *out, size_t room) {
    if (!gLock || !room) return 0;
    IOLockLock(gLock);
    size_t used = 0;
    int n = snprintf(out, room, "TB321FU cpufreq: mode=%u stage=%u frame_win=%u input_boosts=%u l3_en=%u\n",
                     gMode, gStage, gFrameWindows, gInputBoosts, gL3Enable);
    if (n > 0 && static_cast<size_t>(n) < room) used += static_cast<size_t>(n);
    for (unsigned d = 0; d < kDomains && used + 1 < room; ++d) {
        const Window &w = gDomain[d];
        if (!w.va) {
            n = snprintf(out + used, room - used, "  d%u: nomap\n", d);
        } else {
            const uint32_t en = rd32(w.va, kRegEnable) & 1;
            const uint32_t stateMHz = (rd32(w.va, kRegDomainState) & 0xff) * kXoKHz / 1000;
            const uint32_t perf = rd32(w.va, kRegPerfState);
            n = snprintf(out + used, room - used,
                         "  d%u(cpus=%u): en=%u state=%uMHz vote=%d@%uMHz pre=%uMHz lut=%u/%u(%u..%uMHz) perf=%u dcvs=%#x busy=%upm avg=%uMHz/%u%% chg=%u thr=%u/%u(min=%u)\n",
                         d, kDomainCpus[d], en, stateMHz, w.voted, w.votedKHz / 1000, w.preKHz / 1000,
                         w.usableRows, w.rawRows, w.minKHz / 1000, w.maxKHz / 1000, perf, w.dcvsCtrl,
                         gCurBusyPm[d], gGovMeanMHz[d], gGovMeanBusy[d], gGovChanges[d],
                         gThrottleHits[d], gThrottleBusy[d], gThrottleMinMHz[d]);
        }
        if (n > 0 && static_cast<size_t>(n) < room - used) used += static_cast<size_t>(n);
    }
    if (used + 1 < room) {
        if (!gL3.va) {
            n = snprintf(out + used, room - used, "  L3: nomap\n");
        } else {
            const uint32_t en = rd32(gL3.va, kRegEnable) & 1;
            n = snprintf(out + used, room - used, "  L3: en=%u vote=%d@%uMHz lut=%u/%u(%u..%uMHz) | DDR: en=%u rdy=%u lvl=%u/9 ok=%u fail=%u | lpm=%u cap=%u%%\n",
                         en, gL3.voted, gL3.votedKHz / 1000, gL3.usableRows, gL3.rawRows,
                         gL3.minKHz / 1000, gL3.maxKHz / 1000,
                         gDdrEnable, gDdr.ready ? 1u : 0u, gDdr.curLevel, gDdr.votesOk, gDdr.votesFail,
                         __atomic_load_n(&tb321fu_lpm_enabled, __ATOMIC_RELAXED),
                         __atomic_load_n(&tb321fu_cpu_speed_limit_pct, __ATOMIC_RELAXED));
        }
        if (n > 0 && static_cast<size_t>(n) < room - used) used += static_cast<size_t>(n);
    }
    IOLockUnlock(gLock);
    return static_cast<unsigned>(used);
}
