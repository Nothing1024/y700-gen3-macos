#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host ASan+UBSan tests for TB321FU DP Alt-Mode 2-stage hot-unplug SMMU guard & EDID parser."""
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
#include <cstring>
#include "Tb321fuDpAltMode.h"

static void makeEdid1080p60(uint8_t edid[128]) {
    std::memset(edid, 0, 128);
    const uint8_t hdr[8] = {0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};
    std::memcpy(edid, hdr, 8);
    // 148.50 MHz -> 14850 (0x3a02)
    edid[54] = 0x02; edid[55] = 0x3a;
    // HActive=1920 (0x780), HBlank=280 (0x118)
    edid[56] = 0x80; edid[57] = 0x18; edid[58] = 0x71;
    // VActive=1080 (0x438), VBlank=45 (0x02d)
    edid[59] = 0x38; edid[60] = 0x2d; edid[61] = 0x40;
    edid[126] = 1; // 1 CEA ext block
    uint8_t sum = 0;
    for (int i = 0; i < 127; ++i) sum = uint8_t(sum + edid[i]);
    edid[127] = uint8_t(0u - sum);
}

int main() {
    using namespace tb_dp;

    // 1. Normal plug -> active -> premature unmap & duplicate plug MUST be blocked!
    HotUnplugGuard g{};
    guardInit(g);
    assert(guardIsSmmuUnmapSafe(g));
    assert(guardOnHpdPlug(g));
    assert(!guardOnHpdPlug(g)); // Already PROBING
    assert(guardOnActivate(g));
    assert(g.phase == PHASE_ACTIVE && g.surfaceMapped && g.timingEngineEnabled);
    assert(!guardOnHpdPlug(g)); // Duplicate plug while ACTIVE must NOT overwrite phase!
    assert(!guardIsSmmuUnmapSafe(g));
    assert(!guardTryBeginSmmuUnmap(g));
    assert(g.prematureUnmapBlocked == 1u);

    // 2. Cable yank (HPD drop) -> Stage 1 QUIESCING (timing off, SMMU unmap STILL blocked!)
    assert(guardOnHpdDrop(g, 1000ULL));
    assert(g.phase == PHASE_QUIESCING && !g.timingEngineEnabled);
    assert(!guardIsSmmuUnmapSafe(g));
    assert(!guardTryBeginSmmuUnmap(g));
    assert(g.prematureUnmapBlocked == 2u);
    // New plug during active quiesce must wait until drain finishes.
    assert(!guardOnHpdPlug(g));

    // 3. Poll while DMA still busy (< 32 ms) -> stays QUIESCING
    assert(!guardPollQuiesce(g, false, 1015ULL));
    assert(g.phase == PHASE_QUIESCING);

    // 4. DMA drains cleanly -> Stage 2 UNMAP_SAFE -> new plug STILL blocked until SMMU unmap finishes!
    assert(guardPollQuiesce(g, true, 1020ULL));
    assert(g.phase == PHASE_UNMAP_SAFE && g.quiesceCleanDrains == 1u);
    assert(!guardOnHpdPlug(g)); // surfaceMapped is still true!
    assert(guardIsSmmuUnmapSafe(g));
    assert(guardTryBeginSmmuUnmap(g));
    assert(g.phase == PHASE_DISCONNECTED && !g.surfaceMapped);

    // 5. Timeout fallback (stuck DMA >= 32 ms) still releases safely so host never deadlocks.
    assert(guardOnHpdPlug(g));
    assert(guardOnActivate(g));
    assert(guardOnHpdDrop(g, 5000ULL));
    assert(!guardPollQuiesce(g, false, 5031ULL));
    assert(guardPollQuiesce(g, false, 5032ULL));
    assert(g.quiesceTimeouts == 1u && g.phase == PHASE_UNMAP_SAFE);
    assert(guardTryBeginSmmuUnmap(g));
    assert(g.phase == PHASE_DISCONNECTED);

    // 6. EDID parser: valid 1080p60, bad checksum, truncated buffer, bad magic.
    uint8_t edid[128];
    makeEdid1080p60(edid);
    EdidTiming t{};
    assert(parseEdidBase(edid, sizeof(edid), t));
    assert(t.hActive == 1920u && t.vActive == 1080u && t.refreshHz == 60u && t.pixelClockKhz == 148500u && t.extBlocks == 1u);
    assert(!parseEdidBase(edid, 64u, t));
    edid[127] ^= 1u;
    assert(!parseEdidBase(edid, sizeof(edid), t));
    edid[127] ^= 1u;
    edid[0] = 0x55u;
    assert(!parseEdidBase(edid, sizeof(edid), t));

    std::printf("PASS: dp_altmode_asan_ubsan (blocked=%u drains=%u timeouts=%u)\n",
                g.prematureUnmapBlocked, g.quiesceCleanDrains, g.quiesceTimeouts);
    return 0;
}
"""


class DpAltModeTests(unittest.TestCase):
    def test_dp_altmode_asan_ubsan(self) -> None:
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
            self.assertIn("PASS: dp_altmode_asan_ubsan", out)


if __name__ == "__main__":
    unittest.main()
