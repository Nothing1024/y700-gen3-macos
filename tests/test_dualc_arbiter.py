#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host ASan+UBSan tests for TB321FU Single-DWC3 Dual Type-C Concurrent Arbiter."""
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
#include "Tb321fuDualCArbiter.h"

int main() {
    using namespace tb_dualc;

    // 1. Port A active DP+USB + 100x Port B charger plug/unplug storm: ZERO GPIO 29 toggles & ZERO DWC3 resets!
    ArbiterState st{};
    init(st, 0u, CTRL_HOST);
    assert(st.ownerPort == PORT_A && st.gpio29Level == 0u);

    auto r = onPortEvent(st, PORT_A, ROLE_DP_PLUS_USB);
    assert(r.action == ACT_ACTIVATE_DP && r.dpAllowed && !r.resetDwc3);
    assert(st.dpActive && st.gpio29Toggles == 0u && st.dwc3Resets == 0u);

    for (unsigned i = 0; i < 100u; ++i) {
        auto p1 = onPortEvent(st, PORT_B, ROLE_POWER_ONLY);
        assert(p1.action == ACT_UPDATE_PD_ONLY);
        assert(p1.preservedActiveSession && !p1.resetDwc3 && p1.gpio29Level == 0u && p1.dpAllowed);
        auto p2 = onPortEvent(st, PORT_B, ROLE_NONE);
        assert(p2.action == ACT_UPDATE_PD_ONLY);
        assert(p2.preservedActiveSession && !p2.resetDwc3 && p2.gpio29Level == 0u && p2.dpAllowed);
    }
    assert(st.gpio29Toggles == 0u);
    assert(st.dwc3Resets == 0u);
    assert(st.concurrentChargePreserved == 200u);

    // 2. Port B requests DP Alt-Mode while Port A holds DP -> rejected safely, Port A untouched!
    auto rDpB = onPortEvent(st, PORT_B, ROLE_DP_ALTMODE);
    assert(rDpB.action == ACT_REJECT_PORTB_DP);
    assert(rDpB.preservedActiveSession && !rDpB.resetDwc3 && st.ownerPort == PORT_A);
    assert(st.dpRejections == 1u && st.gpio29Toggles == 0u);

    // 3. Port B plugs USB data while Port A holds DP -> queued without stealing mux mid-session.
    auto rDataB = onPortEvent(st, PORT_B, ROLE_DATA_HOST);
    assert(rDataB.action == ACT_NONE && rDataB.preservedActiveSession && st.ownerPort == PORT_A);
    assert(st.gpio29Toggles == 0u);

    // 4. Port A detaches DP+USB -> clean handoff to waiting Port B data session!
    auto rDetachA = onPortEvent(st, PORT_A, ROLE_NONE);
    assert(rDetachA.action == ACT_SWITCH_MUX_PORT);
    assert(rDetachA.targetPort == PORT_B && rDetachA.gpio29Level == 1u && rDetachA.resetDwc3 && !rDetachA.dpAllowed);
    assert(st.ownerPort == PORT_B && st.gpio29Toggles == 1u && st.dwc3Resets == 1u && !st.dpActive);

    // 5. Symmetric invariant: Port B holds DATA_HOST, Port A plugs/unplugs PD charger -> ZERO mux disruption!
    auto rPdA = onPortEvent(st, PORT_A, ROLE_POWER_ONLY);
    assert(rPdA.action == ACT_UPDATE_PD_ONLY && rPdA.preservedActiveSession);
    assert(st.ownerPort == PORT_B && st.gpio29Level == 1u && st.gpio29Toggles == 1u && st.dwc3Resets == 1u);

    // 6. Controller mode switch refused while active, permitted once quiesced!
    assert(!requestControllerMode(st, CTRL_DEVICE, false));
    auto rDetachB = onPortEvent(st, PORT_B, ROLE_NONE);
    assert(rDetachB.action == ACT_NONE && st.controllerQuiesced);
    assert(requestControllerMode(st, CTRL_DEVICE, false));
    assert(st.ctrlMode == CTRL_DEVICE && st.dwc3Resets == 2u);

    // 7. Invalid port ID ignored safely.
    auto rBad = onPortEvent(st, 99u, ROLE_DATA_HOST);
    assert(rBad.action == ACT_NONE);

    // 8. Case B: Port A idle -> Port B requests DP_PLUS_USB -> downgraded to DATA_HOST, mux switches cleanly to Port B.
    ArbiterState st2{};
    init(st2, 0u, CTRL_HOST);
    auto rB2 = onPortEvent(st2, PORT_B, ROLE_DP_PLUS_USB);
    assert(rB2.action == ACT_SWITCH_MUX_PORT && rB2.targetPort == PORT_B && rB2.gpio29Level == 1u && !rB2.dpAllowed);
    assert(st2.dpRejections == 1u && st2.ownerPort == PORT_B && st2.role[PORT_B] == ROLE_DATA_HOST);
    // Port B owner requesting DP_ALTMODE is downgraded to POWER_ONLY and never enables DP.
    auto rB3 = onPortEvent(st2, PORT_B, ROLE_DP_ALTMODE);
    assert(rB3.action == ACT_REJECT_PORTB_DP && !st2.dpActive && st2.role[PORT_B] == ROLE_POWER_ONLY);

    std::printf("PASS: dualc_arbiter_asan_ubsan (preserved=%u toggles=%u resets=%u)\n",
                st.concurrentChargePreserved, st.gpio29Toggles, st.dwc3Resets);
    return 0;
}
"""


class DualCArbiterTests(unittest.TestCase):
    def test_dualc_arbiter_asan_ubsan(self) -> None:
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
            self.assertIn("PASS: dualc_arbiter_asan_ubsan", out)


if __name__ == "__main__":
    unittest.main()
