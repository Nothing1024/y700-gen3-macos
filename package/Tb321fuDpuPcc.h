// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU (SM8650P / kirby) Pure Fixed-Point Display & Sensor Math:
//   1) SM8650 MDSS DPU 10.0 DSPP PCC v4.0 S3.15 Night Shift Warmth Matrix (0..100%)
//   2) Ambient Light Sensor (ALS) Piecewise-Log Auto-Brightness Curve + Anti-Flicker Hysteresis
//   3) 3-Axis Accelerometer Gravity-Vector 4-Way Auto-Rotate Hysteresis Filter
//
// Zero kernel dependencies & zero floating-point: compiles identically in XNU kernel,
// macOS userland daemons, and host ASan+UBSan tests.
#pragma once

#include <stdint.h>
#include <stddef.h>

namespace tb_disp_sensors {

// ---------------------------------------------------------------------------
// 1. DPU 10.0 DSPP PCC v4.0 Hardware Night Shift (S3.15 fixed point, 1.0 = 0x8000)
// ---------------------------------------------------------------------------
constexpr uint32_t kPccUnityS315 = 0x8000u; // 32768 = 1.0 in S3.15
constexpr uint32_t kPccMask18    = 0x3ffffu;

struct PccDiag {
    uint32_t r; // S3.15 (18-bit masked)
    uint32_t g;
    uint32_t b;
    bool     enabled;
};

// Map warmth pct (0..100, clamped) from D65 6500K [1.000, 1.000, 1.000]
// down to warm 2700K [1.000, 0.780, 0.520] smoothly in S3.15 fixed point.
// Guaranteed strictly monotonic decreasing in G and B, never overflowing S3.15.
static inline PccDiag computeNightShiftPcc(uint32_t warmthPct) {
    if (warmthPct == 0u) {
        return { kPccUnityS315, kPccUnityS315, kPccUnityS315, false };
    }
    if (warmthPct > 100u) warmthPct = 100u;
    // G drops by 22% (0.22 * 32768 = 7209) at warmth=100; B drops by 48% (0.48 * 32768 = 15729).
    const uint32_t gDrop = (warmthPct * 7209u + 50u) / 100u;
    const uint32_t bDrop = (warmthPct * 15729u + 50u) / 100u;
    return {
        kPccUnityS315 & kPccMask18,
        (kPccUnityS315 - gDrop) & kPccMask18,
        (kPccUnityS315 - bDrop) & kPccMask18,
        true
    };
}

// ---------------------------------------------------------------------------
// 2. ALS Auto-Brightness Curve (lux -> KTZ8866 12-bit code 40..4095) + Anti-Flicker
// ---------------------------------------------------------------------------
struct AlsCurveState {
    uint32_t currentCode;
    uint32_t candidateCode;
    uint32_t stableCount;
    bool     initialized;
};

static inline void alsInit(AlsCurveState &s, uint32_t initialCode) {
    if (initialCode < 40u) initialCode = 40u;
    if (initialCode > 4095u) initialCode = 4095u;
    s.currentCode = initialCode;
    s.candidateCode = initialCode;
    s.stableCount = 0u;
    s.initialized = true;
}

// Piecewise-linear-in-log-lux target curve calibrated for Y700 8.8" LCD (KTZ8866 12-bit).
static inline uint32_t alsLuxToCode(uint32_t lux) {
    struct Knot { uint32_t lux; uint32_t code; };
    static const Knot kKnots[] = {
        {     0u,   80u }, // pitch dark
        {     5u,  220u }, // dim bedroom
        {    25u,  560u }, // dim indoor
        {   100u, 1150u }, // normal indoor
        {   400u, 1950u }, // bright office
        {  1500u, 2950u }, // window / shade
        {  6000u, 3700u }, // bright daylight
        { 20000u, 4095u }, // direct sun
    };
    constexpr size_t kN = sizeof(kKnots) / sizeof(kKnots[0]);
    if (lux >= kKnots[kN - 1u].lux) return kKnots[kN - 1u].code;
    for (size_t i = 0; i + 1u < kN; ++i) {
        if (lux <= kKnots[i + 1u].lux) {
            const uint64_t dx = kKnots[i + 1u].lux - kKnots[i].lux;
            const uint64_t dy = kKnots[i + 1u].code - kKnots[i].code;
            const uint64_t off = lux - kKnots[i].lux;
            return kKnots[i].code + static_cast<uint32_t>((off * dy + dx / 2ULL) / dx);
        }
    }
    return 4095u;
}

// Apply hysteresis (12% deadband + 3 consecutive samples) and bounded slew step (<= 240 codes/step).
static inline uint32_t alsStep(AlsCurveState &s, uint32_t lux, bool *changed) {
    const uint32_t target = alsLuxToCode(lux);
    if (!s.initialized) {
        alsInit(s, target);
        if (changed) *changed = true;
        return s.currentCode;
    }
    const uint32_t diff = (target > s.currentCode) ? (target - s.currentCode) : (s.currentCode - target);
    const uint32_t deadband = (s.currentCode * 12u) / 100u + 24u;
    if (diff < deadband) {
        s.stableCount = 0u;
        s.candidateCode = s.currentCode;
        if (changed) *changed = false;
        return s.currentCode;
    }
    // Require 3 consecutive samples in the same direction to avoid transient shadow flicker.
    const bool candUp = (s.candidateCode > s.currentCode);
    const bool wantUp = (target > s.currentCode);
    if (s.stableCount == 0u || candUp != wantUp) {
        s.stableCount = 1u;
        s.candidateCode = target;
        if (changed) *changed = false;
        return s.currentCode;
    }
    s.candidateCode = target;
    if (++s.stableCount < 3u) {
        if (changed) *changed = false;
        return s.currentCode;
    }
    // Bounded slew step towards target for smooth visual fade.
    constexpr uint32_t kMaxSlew = 240u;
    if (target > s.currentCode) {
        const uint32_t step = (target - s.currentCode > kMaxSlew) ? kMaxSlew : (target - s.currentCode);
        s.currentCode += step;
    } else {
        const uint32_t step = (s.currentCode - target > kMaxSlew) ? kMaxSlew : (s.currentCode - target);
        s.currentCode -= step;
    }
    if (changed) *changed = true;
    return s.currentCode;
}

// ---------------------------------------------------------------------------
// 3. IMU Gravity-Vector 4-Way Auto-Rotate Filter (millig, zero floating-point)
// ---------------------------------------------------------------------------
struct AutoRotateFilter {
    int32_t  currentDeg;   // 0, 90, 180, 270
    int32_t  candidateDeg; // -1 if none
    uint32_t stableSamples;
};

static inline void autoRotateInit(AutoRotateFilter &f, int32_t initialDeg) {
    if (initialDeg != 0 && initialDeg != 90 && initialDeg != 180 && initialDeg != 270) {
        initialDeg = 270;
    }
    f.currentDeg = initialDeg;
    f.candidateDeg = -1;
    f.stableSamples = 0u;
}

// Feed accelerometer sample in millig (1g ~= 1000 mg).
// Returns true and writes *outDeg when a clean, debounced 4-way orientation transition occurs.
// Rejects free-fall/shakes (|g| outside [0.75g, 1.25g]), flat-on-table (|gz| > 640 mg),
// and ambiguous diagonal tilt (dominant axis must exceed secondary axis by >= 230 mg).
static inline bool autoRotateSample(AutoRotateFilter &f, int32_t gx, int32_t gy, int32_t gz, int32_t *outDeg) {
    if (gx > 1300 || gx < -1300 || gy > 1300 || gy < -1300 || gz > 1300 || gz < -1300) {
        f.stableSamples = 0u;
        f.candidateDeg = -1;
        return false;
    }
    const int64_t norm2 = int64_t(gx) * gx + int64_t(gy) * gy + int64_t(gz) * gz;
    if (norm2 < 750LL * 750LL || norm2 > 1250LL * 1250LL) {
        f.stableSamples = 0u;
        f.candidateDeg = -1;
        return false;
    }
    const int32_t ax = gx < 0 ? -gx : gx;
    const int32_t ay = gy < 0 ? -gy : gy;
    const int32_t az = gz < 0 ? -gz : gz;

    // Flat on table (face up / face down): preserve current orientation.
    if (az > 640) {
        f.stableSamples = 0u;
        f.candidateDeg = -1;
        return false;
    }

    int32_t cand = -1;
    if (ay >= 680 && ay > ax + 230) {
        // Portrait axes: gy > 0 -> upright portrait (0°), gy < 0 -> upside-down (180°)
        cand = (gy > 0) ? 0 : 180;
    } else if (ax >= 680 && ax > ay + 230) {
        // Landscape axes: gx > 0 -> landscape 270° (buttons on top), gx < 0 -> landscape 90°
        cand = (gx > 0) ? 270 : 90;
    } else {
        // Diagonal deadzone
        f.stableSamples = 0u;
        f.candidateDeg = -1;
        return false;
    }

    if (cand == f.currentDeg) {
        f.candidateDeg = cand;
        f.stableSamples = 0u;
        return false;
    }
    if (cand != f.candidateDeg) {
        f.candidateDeg = cand;
        f.stableSamples = 1u;
        return false;
    }
    if (++f.stableSamples < 5u) {
        return false;
    }
    f.currentDeg = cand;
    f.stableSamples = 0u;
    if (outDeg) *outDeg = cand;
    return true;
}

} // namespace tb_disp_sensors
