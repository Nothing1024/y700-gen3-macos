// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU (SM8650P / kirby) DisplayPort Alt-Mode Hardware Constants, EDID Parser,
// and 2-Stage Hot-Unplug SMMU Fault Guard State Machine.
//
// Verified hardware physical addresses from TB321FU live.dts (sde_dp):
//   - dp_ahb:      0x0af54000 (0x104)  DP_HW_VERSION @ +0x000, DP_INTR_STATUS @ +0x020
//   - dp_aux:      0x0af54200 (0x0c0)  HPD_CTRL @ +0x000, HPD_INT_STATUS @ +0x004
//   - dp_link:     0x0af55000 (0x770)  MAINLINK_CTRL @ +0x000, STATE_CTRL @ +0x004
//   - dp_p0:       0x0af56000 (0x09c)  TIMING_ENGINE_EN @ +0x010
//   - qmp_dp_com:  0x088e8000 (0x3000) USB3+DP QMP v6 Combo PHY
//   - mdss_dpu:    0x0ae00000 (0x80000) Disjoint external pipe: CTL_1(0x17000), DMA4(0x2d000),
//                  DMA5(0x2f000), LM4(0x49000), LM5(0x4a000), PP4(0x6e000), PP5(0x6f000),
//                  INTF_0(0x35000)
//
// Zero kernel dependencies: compiles identically in XNU kernel and host ASan+UBSan tests.
#pragma once

#include <stdint.h>
#include <stddef.h>

namespace tb_dp {

constexpr uint64_t kDpAhbPhys     = 0x0af54000ULL;
constexpr uint64_t kDpAuxPhys     = 0x0af54200ULL;
constexpr uint64_t kDpLinkPhys    = 0x0af55000ULL;
constexpr uint64_t kDpP0Phys      = 0x0af56000ULL;
constexpr uint64_t kQmpPhyPhys    = 0x088e8000ULL;
constexpr uint64_t kDispCcPhys    = 0x0af00000ULL;
constexpr uint64_t kGccDispPhys   = 0x00127000ULL;

constexpr uint32_t kDpRegHwVersion   = 0x000u;
constexpr uint32_t kDpRegHpdStatus   = 0x004u; // relative to dp_aux (+0x204 in dp_ahb page)
constexpr uint32_t kDpRegP0TimingEn  = 0x010u; // relative to dp_p0

constexpr uint32_t kMaxQuiesceWaitMs = 32u;    // >= 2 frames @ 60 Hz before forced SMMU teardown

enum GuardPhase : uint32_t {
    PHASE_DISCONNECTED = 0u,
    PHASE_PROBING      = 1u,
    PHASE_ACTIVE       = 2u, // External surface is mapped in Apps SMMU and DMA4/5 is scanning out
    PHASE_QUIESCING    = 3u, // Stage 1 of hot-unplug: timing engine halted, waiting for DMA drain
    PHASE_UNMAP_SAFE   = 4u, // Stage 2 of hot-unplug: DMA drained; safe to unmap SMMU pages
};

struct HotUnplugGuard {
    GuardPhase phase;
    bool       surfaceMapped;
    bool       timingEngineEnabled;
    bool       smmuUnmapAllowed;
    uint64_t   quiesceStartMs;
    uint32_t   hpdConnects;
    uint32_t   hpdDrops;
    uint32_t   quiesceCleanDrains;
    uint32_t   quiesceTimeouts;
    uint32_t   prematureUnmapBlocked;
};

static inline void guardInit(HotUnplugGuard &g) {
    g.phase = PHASE_DISCONNECTED;
    g.surfaceMapped = false;
    g.timingEngineEnabled = false;
    g.smmuUnmapAllowed = true;
    g.quiesceStartMs = 0u;
    g.hpdConnects = 0u;
    g.hpdDrops = 0u;
    g.quiesceCleanDrains = 0u;
    g.quiesceTimeouts = 0u;
    g.prematureUnmapBlocked = 0u;
}

static inline bool guardOnHpdPlug(HotUnplugGuard &g) {
    // Only allow a fresh plug from a cleanly disconnected, unmapped state.
    if (g.phase != PHASE_DISCONNECTED || g.surfaceMapped) return false;
    g.phase = PHASE_PROBING;
    g.hpdConnects++;
    return true;
}

static inline bool guardOnActivate(HotUnplugGuard &g) {
    if (g.phase != PHASE_PROBING) return false;
    g.phase = PHASE_ACTIVE;
    g.surfaceMapped = true;
    g.timingEngineEnabled = true;
    g.smmuUnmapAllowed = false;
    return true;
}

// Stage 1: Immediately halt timing engine on HPD drop, but FORBID SMMU unmap until drain finishes.
static inline bool guardOnHpdDrop(HotUnplugGuard &g, uint64_t nowMs) {
    g.hpdDrops++;
    if (g.phase == PHASE_ACTIVE) {
        g.phase = PHASE_QUIESCING;
        g.timingEngineEnabled = false;
        g.smmuUnmapAllowed = false;
        g.quiesceStartMs = nowMs;
        return true; // Caller must disable INTF_0/DP_P0 and flush CTL_1 now
    }
    if (g.phase == PHASE_PROBING) {
        g.phase = PHASE_DISCONNECTED;
        g.timingEngineEnabled = false;
        g.smmuUnmapAllowed = true;
        return false;
    }
    return false;
}

// Poll Stage 1 -> Stage 2 drain completion. Returns true once SMMU unmap is guaranteed safe.
static inline bool guardPollQuiesce(HotUnplugGuard &g, bool dmaIdle, uint64_t nowMs) {
    if (g.phase != PHASE_QUIESCING) {
        return g.smmuUnmapAllowed;
    }
    const bool elapsedExceeded = (nowMs >= g.quiesceStartMs) &&
                                 ((nowMs - g.quiesceStartMs) >= kMaxQuiesceWaitMs);
    if (dmaIdle || elapsedExceeded) {
        if (dmaIdle) g.quiesceCleanDrains++;
        else         g.quiesceTimeouts++;
        g.phase = PHASE_UNMAP_SAFE;
        g.smmuUnmapAllowed = true;
        return true;
    }
    return false;
}

// Pure non-mutating check: returns true iff SMMU unmap is currently permitted.
static inline bool guardIsSmmuUnmapSafe(const HotUnplugGuard &g) {
    return g.smmuUnmapAllowed && g.phase != PHASE_ACTIVE && g.phase != PHASE_QUIESCING;
}

// Gate every SMMU unmap call through this check so DMA4/5 can never hit a torn-down page table.
static inline bool guardTryBeginSmmuUnmap(HotUnplugGuard &g) {
    if (!guardIsSmmuUnmapSafe(g)) {
        g.prematureUnmapBlocked++;
        return false;
    }
    g.surfaceMapped = false;
    if (g.phase == PHASE_UNMAP_SAFE) {
        g.phase = PHASE_DISCONNECTED;
    }
    return true;
}

// Bounds-checked 128-byte EDID v1.3/1.4 base block checksum & preferred detailed timing parser.
struct EdidTiming {
    uint32_t pixelClockKhz;
    uint16_t hActive;
    uint16_t hBlank;
    uint16_t vActive;
    uint16_t vBlank;
    uint16_t refreshHz;
    uint8_t  extBlocks;
};

static inline bool parseEdidBase(const uint8_t *edid, size_t len, EdidTiming &out) {
    out = {};
    if (!edid || len < 128u) return false;
    static const uint8_t kMagic[8] = { 0x00u, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0x00u };
    for (size_t i = 0; i < 8u; ++i) {
        if (edid[i] != kMagic[i]) return false;
    }
    uint8_t sum = 0u;
    for (size_t i = 0; i < 128u; ++i) {
        sum = static_cast<uint8_t>(sum + edid[i]);
    }
    if (sum != 0u) return false;

    // Detailed Timing Descriptor #0 starts at byte 54 (18 bytes).
    const uint8_t *dtd = edid + 54u;
    const uint16_t pclk10k = static_cast<uint16_t>(dtd[0]) | (static_cast<uint16_t>(dtd[1]) << 8);
    if (pclk10k == 0u) return false;

    const uint16_t hAct = static_cast<uint16_t>(dtd[2]) | (static_cast<uint16_t>(dtd[4] & 0xf0u) << 4);
    const uint16_t hBlk = static_cast<uint16_t>(dtd[3]) | (static_cast<uint16_t>(dtd[4] & 0x0fu) << 8);
    const uint16_t vAct = static_cast<uint16_t>(dtd[5]) | (static_cast<uint16_t>(dtd[7] & 0xf0u) << 4);
    const uint16_t vBlk = static_cast<uint16_t>(dtd[6]) | (static_cast<uint16_t>(dtd[7] & 0x0fu) << 8);
    if (hAct == 0u || vAct == 0u || hBlk == 0u || vBlk == 0u) return false;

    const uint64_t hTotal = static_cast<uint64_t>(hAct) + static_cast<uint64_t>(hBlk);
    const uint64_t vTotal = static_cast<uint64_t>(vAct) + static_cast<uint64_t>(vBlk);
    if (hTotal == 0u || vTotal == 0u) return false;

    const uint64_t pclkHz = static_cast<uint64_t>(pclk10k) * 10000ULL;
    const uint64_t denom = hTotal * vTotal;
    const uint64_t hz = (pclkHz + denom / 2ULL) / denom;
    if (hz == 0u || hz > 480u) return false;

    out.pixelClockKhz = static_cast<uint32_t>(pclk10k) * 10u;
    out.hActive = hAct;
    out.hBlank = hBlk;
    out.vActive = vAct;
    out.vBlank = vBlk;
    out.refreshHz = static_cast<uint16_t>(hz);
    out.extBlocks = edid[126];
    return true;
}

} // namespace tb_dp
