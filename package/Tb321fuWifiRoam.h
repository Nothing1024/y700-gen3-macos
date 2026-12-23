// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU (SM8650P / WCN7850) Clean-Room Wi-Fi Roaming Hysteresis, 802.11 Power Save Policy,
// and Passive / Receive-Off AWDL/DBS Feasibility State Machine.
//
// Non-disturbance invariant:
//   AWDL receive mode is ALWAYS locked to AWDL_RECV_OFF (0) by default; this module NEVER
//   enables AirDrop "Everyone" or broadcasts unsolicited frames.
//
// Zero kernel dependencies: compiles identically in XNU kernel and host ASan+UBSan tests.
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>

namespace tb_wifi {

// ---------------------------------------------------------------------------
// 1. 5 GHz -75 dBm Background Roaming Hysteresis Engine
// ---------------------------------------------------------------------------
constexpr int32_t  kRoamTriggerDbm    = -75;    // Trigger roam scan strictly below -75 dBm
constexpr int32_t  kRoamMinCandDbm    = -72;    // Candidate must be >= -72 dBm
constexpr int32_t  kRoamHysteresisDb  = 10;     // Candidate score must beat current by >= 10 dB
constexpr int32_t  kBandBonus5GhzDb   = 6;      // Prefer 5 GHz / 6 GHz over congested 2.4 GHz
constexpr uint32_t kRoamWeakStreak    = 3u;     // 3 consecutive weak samples (~1.5 s)
constexpr uint64_t kRoamCooldownMs    = 30000u; // >= 30 s between roam background scans
constexpr uint32_t kBssMaxAgeMs       = 20000u; // Reject stale scan cache entries > 20 s

struct RoamCandidate {
    uint8_t  bssid[6];
    uint32_t freqMhz;
    int32_t  rssiDbm;
    uint32_t ageMs;
    bool     ssidMatch;
};

struct RoamState {
    uint32_t weakSamples;
    uint64_t lastScanMs;
    uint32_t scansTriggered;
    uint32_t candidatesFound;
    int32_t  lastRssiDbm;
    int32_t  bestCandRssiDbm;
    uint32_t bestCandFreqMhz;
    uint8_t  bestCandBssid[6];
    bool     hasBestCand;
};

static inline void roamInit(RoamState &st) {
    memset(&st, 0, sizeof(st));
}

static inline int32_t bandScoreDbm(uint32_t freqMhz, int32_t rssiDbm) {
    return (freqMhz >= 4900u) ? (rssiDbm + kBandBonus5GhzDb) : rssiDbm;
}

// Feed periodic RSSI sample (e.g. every 500 ms) while linked.
// Returns true iff a background roam scan should be initiated now.
static inline bool roamOnRssiSample(RoamState &st, bool linked, int32_t rssiDbm, uint64_t nowMs) {
    if (!linked || rssiDbm >= 0 || rssiDbm < -120) {
        st.weakSamples = 0u;
        return false;
    }
    st.lastRssiDbm = rssiDbm;
    // Check cooldown BEFORE counting weak samples so stale pre-cooldown samples cannot
    // trigger a scan on the very first post-cooldown tick.
    if (st.scansTriggered > 0u &&
        (nowMs < st.lastScanMs || (nowMs - st.lastScanMs) < kRoamCooldownMs)) {
        st.weakSamples = 0u;
        return false;
    }
    if (rssiDbm < kRoamTriggerDbm) {
        if (st.weakSamples < 0xffffu) st.weakSamples++;
    } else {
        st.weakSamples = 0u;
        return false;
    }
    if (st.weakSamples < kRoamWeakStreak) return false;
    st.lastScanMs = nowMs;
    st.weakSamples = 0u;
    st.scansTriggered++;
    return true;
}

// Evaluate scan cache candidates against the current AP. Returns true iff a strictly better
// same-SSID roaming target passes all anti-ping-pong hysteresis guards.
static inline bool roamSelectBest(RoamState &st, const uint8_t curBssid[6], uint32_t curFreqMhz,
                                  int32_t curRssiDbm, const RoamCandidate *cands, size_t count) {
    st.hasBestCand = false;
    st.bestCandRssiDbm = -127;
    st.bestCandFreqMhz = 0u;
    memset(st.bestCandBssid, 0, sizeof(st.bestCandBssid));
    if (!curBssid || !cands || count == 0u || curRssiDbm >= 0 || curRssiDbm < -120) return false;

    const int32_t curScore = bandScoreDbm(curFreqMhz, curRssiDbm);
    int32_t bestScore = curScore + kRoamHysteresisDb - 1;
    bool found = false;
    size_t bestIdx = 0u;

    for (size_t i = 0; i < count; ++i) {
        const RoamCandidate &c = cands[i];
        if (!c.ssidMatch) continue;
        if (c.ageMs > kBssMaxAgeMs) continue;
        if (c.rssiDbm < kRoamMinCandDbm || c.rssiDbm >= 0) continue;
        if (memcmp(c.bssid, curBssid, 6u) == 0) continue;
        const int32_t score = bandScoreDbm(c.freqMhz, c.rssiDbm);
        if (score > bestScore) {
            bestScore = score;
            bestIdx = i;
            found = true;
        }
    }

    if (found) {
        st.hasBestCand = true;
        st.bestCandRssiDbm = cands[bestIdx].rssiDbm;
        st.bestCandFreqMhz = cands[bestIdx].freqMhz;
        memcpy(st.bestCandBssid, cands[bestIdx].bssid, 6u);
        st.candidatesFound++;
    }
    return found;
}

// ---------------------------------------------------------------------------
// 2. 802.11 Power Save (PS) Policy
// ---------------------------------------------------------------------------
constexpr uint64_t kPsIdleThresholdMs = 2000u;

struct PsState {
    bool     enabled;       // Opt-in via wifi-ps=1
    bool     inPowerSave;
    bool     hasIdleSince;
    uint64_t idleSinceMs;
    uint32_t entries;
    uint32_t exits;
};

static inline void psInit(PsState &ps, bool enabled) {
    memset(&ps, 0, sizeof(ps));
    ps.enabled = enabled;
}

// Evaluate whether 802.11 PS should be entered or exited. Returns true on transition.
static inline bool psStep(PsState &ps, bool linked, bool busyTraffic, bool displayAsleep, uint64_t nowMs) {
    if (!ps.enabled || !linked) {
        ps.hasIdleSince = false;
        ps.idleSinceMs = 0u;
        if (ps.inPowerSave) {
            ps.inPowerSave = false;
            ps.exits++;
            return true;
        }
        return false;
    }
    if (busyTraffic && !displayAsleep) {
        ps.hasIdleSince = false;
        ps.idleSinceMs = 0u;
        if (ps.inPowerSave) {
            ps.inPowerSave = false;
            ps.exits++;
            return true;
        }
        return false;
    }
    if (displayAsleep) {
        if (!ps.inPowerSave) {
            ps.inPowerSave = true;
            ps.entries++;
            return true;
        }
        return false;
    }
    if (!ps.hasIdleSince || nowMs < ps.idleSinceMs) {
        ps.hasIdleSince = true;
        ps.idleSinceMs = nowMs;
        return false;
    }
    if (!ps.inPowerSave && (nowMs - ps.idleSinceMs) >= kPsIdleThresholdMs) {
        ps.inPowerSave = true;
        ps.entries++;
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// 3. Passive / Receive-Off WCN7850 AWDL/DBS Feasibility Scaffold
// ---------------------------------------------------------------------------
enum AwdlRecvMode : uint32_t {
    AWDL_RECV_OFF      = 0u, // Strictly passive / non-disturbing (ONLY mode permitted unattended)
    AWDL_RECV_CONTACTS = 1u,
};

struct AwdlScaffold {
    bool         probed;
    bool         dbsSupported;   // WCN7850 20070c18 requires verified 2nd vdev DBS support
    AwdlRecvMode recvMode;       // Locked to AWDL_RECV_OFF
    uint8_t      awdlMac[6];
    uint32_t     socialChan5g;   // 149 (CN/US) or 44 (EU/JP)
    uint32_t     socialFreqMhz;
};

static inline void awdlDeriveMac(const uint8_t primaryMac[6], uint8_t outMac[6]) {
    if (!primaryMac || !outMac) return;
    memcpy(outMac, primaryMac, 6u);
    outMac[0] = static_cast<uint8_t>((outMac[0] | 0x02u) & ~0x01u); // locally administered unicast
    outMac[5] = static_cast<uint8_t>(outMac[5] ^ 0x01u);
}

static inline void awdlInitPassive(AwdlScaffold &a, const uint8_t primaryMac[6], const char *country,
                                   bool firmwareHasDbs) {
    memset(&a, 0, sizeof(a));
    a.probed = true;
    a.dbsSupported = firmwareHasDbs;
    a.recvMode = AWDL_RECV_OFF; // NEVER enable Everyone / unsolicited broadcast!
    awdlDeriveMac(primaryMac, a.awdlMac);
    // CN/US/global social channel policy: ch 149 (5745 MHz) for CN/US, ch 44 (5220 MHz) otherwise.
    const bool isCnOrUs = country && country[0] != '\0' &&
        ((country[0] == 'C' && country[1] == 'N') || (country[0] == 'U' && country[1] == 'S'));
    a.socialChan5g = isCnOrUs ? 149u : 44u;
    a.socialFreqMhz = isCnOrUs ? 5745u : 5220u;
}

} // namespace tb_wifi
