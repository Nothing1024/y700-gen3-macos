// SPDX-License-Identifier: BSD-2-Clause-Patent
// Zero-kernel-dependency Wave 3 power, PMK8550 read-only RTC, 80% charge-limit hysteresis,
// display-sleep/s2idle state machine, and UFS 4.0 Auto-Hibern8 (AHIT) protocol core.
// Compiles identically inside XNU and host ASan+UBSan unit tests.
#pragma once
#include <stdbool.h>
#include <stdint.h>

namespace tb321fupower {

// ---- 1. PMK8550 Hardware RTC (SPMI v7 Read-Only Observer, PPID 0x061) ----
constexpr uint32_t kPmkRtcPpid      = 0x061u;
constexpr uint8_t  kPmkRtcRegCtrl   = 0x46u;
constexpr uint8_t  kPmkRtcCtrlEn    = 0x80u;
constexpr uint8_t  kPmkRtcRegData   = 0x48u; // 4-byte LE seconds
constexpr uint64_t kRtcMinValidUnix = 1704067200ULL; // 2024-01-01T00:00:00Z
constexpr uint64_t kRtcMaxValidUnix = 2524608000ULL; // 2050-01-01T00:00:00Z

static inline bool rtcDualReadStable(uint32_t prevSec, uint32_t nextSec) {
    return (nextSec - prevSec) <= 1u;
}

static inline bool rtcComputeWall(uint32_t rtcSec, int64_t offsetSec, uint64_t *outWall) {
    if (!outWall) return false;
    int64_t sum = 0;
    if (__builtin_add_overflow(static_cast<int64_t>(rtcSec), offsetSec, &sum)) {
        return false;
    }
    if (sum < static_cast<int64_t>(kRtcMinValidUnix) || sum > static_cast<int64_t>(kRtcMaxValidUnix)) {
        return false;
    }
    *outWall = static_cast<uint64_t>(sum);
    return true;
}

static inline bool rtcComputeOffset(uint32_t rtcSec, uint64_t targetUnix, int64_t *outOffset) {
    if (!outOffset) return false;
    if (targetUnix < kRtcMinValidUnix || targetUnix > kRtcMaxValidUnix) return false;
    *outOffset = static_cast<int64_t>(targetUnix) - static_cast<int64_t>(rtcSec);
    return true;
}

// ---- 2. 80% Charge Limit Hysteresis Controller (matches AppleSMC CHLS 55..100 / 0) ----
constexpr uint32_t kChgLimitMinPct  = 55u;
constexpr uint32_t kChgLimitMaxPct  = 100u;
constexpr uint32_t kChgLimitHystPct = 5u;

enum TbChgAction : uint8_t {
    TB_CHG_NONE = 0,
    TB_CHG_PAUSE = 1,
    TB_CHG_RESUME = 2,
};

struct TbChargeLimitState {
    uint32_t limitPct = 0u;   // 0 = disabled, 60..99 = active cap, 100 = disabled
    bool paused = false;
    uint32_t pauseCount = 0u;
    uint32_t resumeCount = 0u;
};

static inline bool tbChargeLimitValidPct(uint32_t pct) {
    return pct == 0u || (pct >= kChgLimitMinPct && pct <= kChgLimitMaxPct);
}

static inline void tbChargeLimitSet(TbChargeLimitState &st, uint32_t pct) {
    if (!tbChargeLimitValidPct(pct)) return;
    st.limitPct = (pct == 100u) ? 0u : pct;
}

// Evaluate desired transition without mutating paused state until hardware ACK succeeds
// (call tbChargeLimitCommit() after ADSP/hardware confirms the state change).
static inline TbChgAction tbChargeLimitPlan(const TbChargeLimitState &st, bool validTelemetry,
                                            bool usbOnline, uint32_t socPct) {
    if (st.limitPct == 0u || !validTelemetry || !usbOnline || socPct < 20u) {
        return st.paused ? TB_CHG_RESUME : TB_CHG_NONE;
    }
    const uint32_t resumeFloor = (st.limitPct > kChgLimitHystPct) ? (st.limitPct - kChgLimitHystPct) : 50u;
    if (!st.paused && socPct >= st.limitPct) return TB_CHG_PAUSE;
    if (st.paused && socPct <= resumeFloor) return TB_CHG_RESUME;
    return TB_CHG_NONE;
}

static inline void tbChargeLimitCommit(TbChargeLimitState &st, TbChgAction act) {
    if (act == TB_CHG_PAUSE && !st.paused) {
        st.paused = true;
        ++st.pauseCount;
    } else if (act == TB_CHG_RESUME && st.paused) {
        st.paused = false;
        ++st.resumeCount;
    }
}

static inline TbChgAction tbChargeLimitEval(TbChargeLimitState &st, bool validTelemetry,
                                            bool usbOnline, uint32_t socPct) {
    const TbChgAction act = tbChargeLimitPlan(st, validTelemetry, usbOnline, socPct);
    tbChargeLimitCommit(st, act);
    return act;
}

// ---- 3. Display Sleep & s2idle Sequenced Coordinator ----
enum TbSleepPhase : uint8_t {
    TB_SLEEP_AWAKE = 0,
    TB_SLEEP_DISPLAY_OFF = 1,
    TB_SLEEP_S2IDLE = 2,
};

struct TbSleepState {
    TbSleepPhase phase = TB_SLEEP_AWAKE;
    uint32_t savedBacklight = 0u;
    uint32_t sleepCount = 0u;
    uint32_t wakeCount = 0u;
    uint32_t s2idleCount = 0u;
};

static inline bool tbSleepEnterDisplayOff(TbSleepState &st, uint32_t currentBl) {
    if (st.phase != TB_SLEEP_AWAKE) return false;
    st.savedBacklight = currentBl;
    st.phase = TB_SLEEP_DISPLAY_OFF;
    ++st.sleepCount;
    return true;
}

static inline bool tbSleepEnterS2Idle(TbSleepState &st) {
    if (st.phase != TB_SLEEP_DISPLAY_OFF) return false;
    st.phase = TB_SLEEP_S2IDLE;
    ++st.s2idleCount;
    return true;
}

static inline bool tbSleepWake(TbSleepState &st, uint32_t *outRestoreBl) {
    if (st.phase == TB_SLEEP_AWAKE) return false;
    st.phase = TB_SLEEP_AWAKE;
    ++st.wakeCount;
    if (outRestoreBl) *outRestoreBl = st.savedBacklight;
    return true;
}

// ---- 4. SM8650P PSCI Idle Constants (verified from TB321FU live.dts) ----
constexpr uint32_t kPsciVersionFid     = 0x84000000u;
constexpr uint32_t kPsciFeaturesFid    = 0x8400000au;
constexpr uint32_t kPsciCpuSuspendFid  = 0xc4000001u;
constexpr uint32_t kSm8650PsciC4Param  = 0x40000004u; // per-core rail-pc
constexpr uint32_t kSm8650PsciCl4Param = 0x41000044u; // cluster l3-off

// ---- 5. UFS 4.0 Auto-Hibern8 Idle Timer (UFSHCI REG_AHIT = 0x18) ----
// UFSHCI spec: bits [9:0] = AH8ITV (0..1023), bits [12:10] = TS (0=1us, 1=10us, 2=100us, 3=1ms, 4=10ms, 5=100ms).
static inline uint32_t tbUfsEncodeAhitMs(uint32_t idleMs) {
    if (idleMs == 0u) return 0u;
    if (idleMs <= 1023u) {
        return (3u << 10) | idleMs; // scale 3 = 1 ms
    }
    uint32_t tens = (idleMs + 5u) / 10u;
    if (tens > 1023u) tens = 1023u;
    return (4u << 10) | tens;       // scale 4 = 10 ms
}

}  // namespace tb321fupower
