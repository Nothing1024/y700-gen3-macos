#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host ASan+UBSan tests for DPU PCC Night Shift, ALS Auto-Brightness, and IMU Auto-Rotate."""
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
#include <initializer_list>
#include "Tb321fuDpuPcc.h"

int main() {
    using namespace tb_disp_sensors;

    // 1. DPU PCC Night Shift S3.15 math: unity at 0, monotonic drop in G and B, clamped > 100.
    auto p0 = computeNightShiftPcc(0u);
    assert(!p0.enabled && p0.r == 0x8000u && p0.g == 0x8000u && p0.b == 0x8000u);
    auto prev = p0;
    for (uint32_t w = 1u; w <= 100u; ++w) {
        auto cur = computeNightShiftPcc(w);
        assert(cur.enabled);
        assert(cur.r == 0x8000u);
        assert(cur.g <= prev.g && cur.b <= prev.b);
        assert(cur.b <= cur.g);
        prev = cur;
    }
    auto pOver = computeNightShiftPcc(999u);
    assert(pOver.r == prev.r && pOver.g == prev.g && pOver.b == prev.b);

    // 2. ALS Auto-Brightness: monotonic lux curve, anti-flicker hysteresis, bounded slew.
    uint32_t lastCode = 0u;
    for (uint32_t lux : {0u, 5u, 25u, 100u, 400u, 1500u, 6000u, 20000u, 100000u}) {
        uint32_t c = alsLuxToCode(lux);
        assert(c >= 80u && c <= 4095u && c >= lastCode);
        lastCode = c;
    }
    AlsCurveState als{};
    alsInit(als, 1150u); // 100 lux baseline
    bool chg = false;
    // Small jitter within deadband -> ignored!
    assert(alsStep(als, 110u, &chg) == 1150u && !chg);
    // Transient single spike -> ignored until 3 consecutive samples!
    assert(alsStep(als, 5000u, &chg) == 1150u && !chg);
    assert(alsStep(als, 5000u, &chg) == 1150u && !chg);
    uint32_t stepped = alsStep(als, 5000u, &chg);
    assert(chg && stepped == 1150u + 240u); // smooth bounded slew!

    // 3. IMU Auto-Rotate: 4 orientations, flat-on-table ignore, high-G shake ignore, 5-sample debounce.
    AutoRotateFilter rot{};
    autoRotateInit(rot, 270);
    int32_t deg = -1;
    // Flat face-up -> never rotates
    for (int i = 0; i < 10; ++i) assert(!autoRotateSample(rot, 50, 50, 990, &deg));
    // High-G shake -> never rotates
    for (int i = 0; i < 10; ++i) assert(!autoRotateSample(rot, 1500, 0, 0, &deg));
    // Diagonal 45 deg -> deadzone, never rotates
    for (int i = 0; i < 10; ++i) assert(!autoRotateSample(rot, 707, 707, 0, &deg));
    // Clean portrait (gy=+1000) -> transitions on 5th sample!
    for (int i = 0; i < 4; ++i) assert(!autoRotateSample(rot, 10, 995, 20, &deg));
    assert(autoRotateSample(rot, 10, 995, 20, &deg) && deg == 0);
    // Clean landscape 90 (gx=-990) -> transitions on 5th sample!
    for (int i = 0; i < 4; ++i) assert(!autoRotateSample(rot, -990, 20, 10, &deg));
    assert(autoRotateSample(rot, -990, 20, 10, &deg) && deg == 90);
    // Upside down 180 (gy=-990) -> transitions on 5th sample!
    for (int i = 0; i < 4; ++i) assert(!autoRotateSample(rot, 0, -990, 0, &deg));
    assert(autoRotateSample(rot, 0, -990, 0, &deg) && deg == 180);

    std::printf("PASS: display_sensors_asan_ubsan (pcc100=%#x/%#x/%#x als=%u rot=%d)\n",
                prev.r, prev.g, prev.b, stepped, deg);
    return 0;
}
"""


class DisplaySensorsTests(unittest.TestCase):
    def test_display_sensors_asan_ubsan(self) -> None:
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
            self.assertIn("PASS: display_sensors_asan_ubsan", out)


if __name__ == "__main__":
    unittest.main()
