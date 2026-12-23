#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host ASan+UBSan tests for TB321FU Wi-Fi roaming hysteresis, 802.11 PS, and passive AWDL scaffold."""
from __future__ import annotations

from pathlib import Path
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[1]
HEADER_DIR = REPO / "package"

HARNESS = r"""
#include <cassert>
#include <cstdio>
#include "Tb321fuWifiRoam.h"

int main() {
    using namespace tb_wifi;

    // 1. Roaming trigger: requires 3 consecutive samples < -75 dBm and respects 15s cooldown.
    RoamState r{};
    roamInit(r);
    assert(!roamOnRssiSample(r, true, -74, 1000u));
    assert(!roamOnRssiSample(r, true, -75, 1500u)); // -75 dBm is NOT strictly < -75 dBm
    assert(!roamOnRssiSample(r, true, -78, 2000u));
    assert(!roamOnRssiSample(r, true, -79, 2500u));
    assert(roamOnRssiSample(r, true, -80, 3000u));  // 3rd consecutive weak sample triggers scan!
    assert(r.scansTriggered == 1u);

    // Cooldown anti-storm: next 3 weak samples within 30s MUST NOT trigger a second scan.
    assert(!roamOnRssiSample(r, true, -82, 4000u));
    assert(!roamOnRssiSample(r, true, -82, 4500u));
    assert(!roamOnRssiSample(r, true, -82, 5000u));
    assert(r.scansTriggered == 1u);

    // After 30s cooldown (3000 + 30000 = 33000), requires 3 FRESH weak samples!
    assert(!roamOnRssiSample(r, true, -81, 33000u));
    assert(!roamOnRssiSample(r, true, -81, 33500u));
    assert(roamOnRssiSample(r, true, -81, 34000u));
    assert(r.scansTriggered == 2u);

    // 2. Candidate selection: hysteresis +10 dB, 5 GHz +6 dB preference, stale & self rejection.
    const uint8_t curBssid[6] = {0xaa, 0xbb, 0xcc, 0x00, 0x00, 0x01};
    RoamCandidate cands[4] = {
        { {0xaa, 0xbb, 0xcc, 0x00, 0x00, 0x01}, 5180u, -50, 100u, true  }, // self -> rejected
        { {0xaa, 0xbb, 0xcc, 0x00, 0x00, 0x02}, 5180u, -55, 25000u, true }, // stale > 20s -> rejected
        { {0xaa, 0xbb, 0xcc, 0x00, 0x00, 0x03}, 2412u, -71, 500u, true  }, // 2.4GHz -71 vs 5GHz -78 (score -71 vs -72 = +1 < +10) -> rejected
        { {0xaa, 0xbb, 0xcc, 0x00, 0x00, 0x04}, 5745u, -64, 500u, true  }, // 5GHz -64 (+6 = -58 vs -72 = +14 >= +10) -> selected!
    };
    assert(roamSelectBest(r, curBssid, 5180u, -78, cands, 4u));
    assert(r.hasBestCand && r.bestCandFreqMhz == 5745u && r.bestCandRssiDbm == -64 && r.bestCandBssid[5] == 0x04u);

    // Ping-pong guard: marginal candidate only 5 dB better must NOT trigger roam.
    RoamCandidate marginal[1] = {
        { {0xaa, 0xbb, 0xcc, 0x00, 0x00, 0x05}, 5745u, -73, 500u, true },
    };
    assert(!roamSelectBest(r, curBssid, 5180u, -78, marginal, 1u));

    // 3. 802.11 PS Policy: idle >= 2s enters PS, active traffic exits immediately, display sleep enters immediately.
    PsState ps{};
    psInit(ps, true);
    assert(!psStep(ps, true, false, false, 1000u));
    assert(!psStep(ps, true, false, false, 2999u));
    assert(psStep(ps, true, false, false, 3000u) && ps.inPowerSave && ps.entries == 1u);
    assert(psStep(ps, true, true, false, 3100u) && !ps.inPowerSave && ps.exits == 1u);
    assert(psStep(ps, true, true, true, 3200u) && ps.inPowerSave && ps.entries == 2u);
    assert(psStep(ps, false, false, true, 3300u) && !ps.inPowerSave && ps.exits == 2u);

    // 4. Passive AWDL scaffold: ALWAYS receive-off, locally-administered unicast MAC, CN->149 / EU->44.
    const uint8_t mac[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
    AwdlScaffold awCn{}, awEu{};
    awdlInitPassive(awCn, mac, "CN", false);
    assert(awCn.recvMode == AWDL_RECV_OFF && !awCn.dbsSupported);
    assert(awCn.socialChan5g == 149u && awCn.socialFreqMhz == 5745u);
    assert((awCn.awdlMac[0] & 0x03u) == 0x02u && awCn.awdlMac[5] == 0x54u);
    awdlInitPassive(awEu, mac, "DE", false);
    assert(awEu.recvMode == AWDL_RECV_OFF && awEu.socialChan5g == 44u && awEu.socialFreqMhz == 5220u);
    AwdlScaffold awEmpty{};
    awdlInitPassive(awEmpty, mac, "", false);
    assert(awEmpty.recvMode == AWDL_RECV_OFF && awEmpty.socialChan5g == 44u);

    std::printf("PASS: wifi_roam_ps_awdl_asan_ubsan (scans=%u best=%d ps_en=%u)\n",
                r.scansTriggered, r.bestCandRssiDbm, ps.entries);
    return 0;
}
"""


class WifiRoamTests(unittest.TestCase):
    def test_wifi_roam_ps_awdl_asan_ubsan(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "harness.cpp"
            exe = Path(td) / "harness"
            src.write_text(HARNESS)
            subprocess.check_call([
                "clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                "-I", str(HEADER_DIR), str(src), "-o", str(exe),
            ])
            out = subprocess.check_output([str(exe)], text=True)
            self.assertIn("PASS: wifi_roam_ps_awdl_asan_ubsan", out)


if __name__ == "__main__":
    unittest.main()
