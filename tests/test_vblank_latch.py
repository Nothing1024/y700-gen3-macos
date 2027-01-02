#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host ASan+UBSan test: a vblank IRQ that beats the coarse latch timer must keep the PLL anchor."""
from __future__ import annotations

import ast
from pathlib import Path
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[1]
BUILD_SCRIPT = REPO / "scripts" / "build-tb321fu-macos27.py"

HARNESS = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>

struct OSObject {};
struct IOInterruptEventSource {};
static uint64_t gNow = 0, gTbDpuVblankAbs = 0;
static uint32_t gTbDpuIrqHits = 0;

struct Timer {
    bool armed = false;
    void cancelTimeout() { armed = false; }
};

// The GopFramebuffer latch rules the callback depends on (planArm()/finishLatch() in NativeLatchSchedule.h).
struct NativeLegacyDisplay : OSObject {
    const void *latchRequest = nullptr, *nextRequest = nullptr;
    bool flushPending = false, latchCoarseWake = false;
    uint64_t vsyncPllAnchor = 0;
    Timer timer, *latchTimer = &timer;

    void fenceTick(bool) {}
    void flip(const void *request) {
        latchRequest = request;
        flushPending = true;
        latchCoarseWake = vsyncPllAnchor != 0; // a coarse sleep needs a known vblank phase
        timer.armed = true;
    }
    void latchTick() {
        if (!latchRequest) return;
        if (flushPending) { latchCoarseWake = false; timer.armed = true; return; } // fine poll
        vsyncPllAnchor = latchCoarseWake ? 0 : gNow; // a coarse overshoot drops the anchor
        latchCoarseWake = false;
        latchRequest = nullptr;
        if (const void *next = nextRequest) { nextRequest = nullptr; flip(next); }
    }
@CALLBACK@
};

int main() {
    constexpr uint64_t us = 24, frame = 200000; // 24 MHz timebase, 120 Hz
    const uint64_t request[3] = {};
    uint64_t edge = 100 * frame;
    NativeLegacyDisplay d;
    auto vblankIrq = [&](bool latched) {
        gTbDpuVblankAbs = edge;
        gNow = edge + 20 * us;
        d.flushPending = !latched;
        NativeLegacyDisplay::tbVblankWakeFired(&d, nullptr, 0);
    };

    // 1. No flip pending: the IRQ only records the vblank phase.
    vblankIrq(true);
    assert(d.vsyncPllAnchor == edge && gTbDpuIrqHits == 0);

    // 2. The IRQ beats the coarse timer: the flip completes and the anchor stays valid.
    gNow = edge + 3000 * us;
    d.flip(&request[0]);
    assert(d.latchCoarseWake && d.timer.armed);
    edge += frame;
    vblankIrq(true);
    assert(!d.latchRequest && !d.latchCoarseWake && !d.timer.armed && gTbDpuIrqHits == 1);
    assert(d.vsyncPllAnchor >= edge);

    // 3. The next flip starts inside latchTick(): it keeps its own coarse sleep and timer.
    gNow = edge + 3000 * us;
    d.flip(&request[1]);
    d.nextRequest = &request[2];
    edge += frame;
    vblankIrq(true);
    assert(d.latchRequest == &request[2] && d.latchCoarseWake && d.timer.armed);

    // 4. The IRQ arrives before CTL_FLUSH clears: the flip stays pending and the timer keeps polling.
    edge += frame;
    vblankIrq(false);
    assert(d.latchRequest == &request[2] && !d.latchCoarseWake && d.timer.armed);

    std::printf("PASS: vblank_latch_asan_ubsan\n");
    return 0;
}
"""


def vblank_callback() -> str:
    for node in ast.parse(BUILD_SCRIPT.read_text(encoding="utf-8")).body:
        if isinstance(node, ast.Assign) and getattr(node.targets[0], "id", "") == "new_fence_cb":
            return ast.literal_eval(node.value)
    raise AssertionError("new_fence_cb not found in build-tb321fu-macos27.py")


class VblankLatchTests(unittest.TestCase):
    def test_vblank_latch_asan_ubsan(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "harness.cpp"
            exe = Path(td) / "harness"
            src.write_text(HARNESS.replace("@CALLBACK@", vblank_callback()))
            subprocess.check_call([
                "clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                str(src), "-o", str(exe),
            ])
            out = subprocess.check_output([str(exe)], text=True)
            self.assertIn("PASS: vblank_latch_asan_ubsan", out)


if __name__ == "__main__":
    unittest.main()
