#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host ASan+UBSan tests for TB321FU clean-room MIPI RAW10 -> BGRA8888 fixed-point ISP core."""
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
#include "Tb321fuIspCore.h"

int main() {
    using namespace tb_isp;

    // 1. MIPI RAW10 bit-exact unpack (4 pixels = 5 bytes) + bounds/alignment rejection.
    const uint16_t expect[4] = { 0x3ffu, 0x2a5u, 0x15au, 0x001u };
    uint8_t packed[5] = {
        uint8_t(expect[0] >> 2),
        uint8_t(expect[1] >> 2),
        uint8_t(expect[2] >> 2),
        uint8_t(expect[3] >> 2),
        uint8_t(((expect[0] & 3u) << 0) | ((expect[1] & 3u) << 2) |
                ((expect[2] & 3u) << 4) | ((expect[3] & 3u) << 6)),
    };
    uint16_t unpacked[4] = {};
    assert(unpackRaw10Row(packed, sizeof(packed), unpacked, 4u, 4u));
    for (int i = 0; i < 4; ++i) assert(unpacked[i] == expect[i]);
    assert(!unpackRaw10Row(packed, 4u, unpacked, 4u, 4u)); // truncated input
    assert(!unpackRaw10Row(packed, sizeof(packed), unpacked, 2u, 4u)); // undersized output
    assert(!unpackRaw10Row(packed, sizeof(packed), unpacked, 4u, 3u)); // non-multiple of 4

    // 2. sRGB gamma LUT strictly monotonic across all 0..1023 values.
    uint8_t prev = 0u;
    for (uint32_t v = 0u; v <= 1023u; ++v) {
        uint8_t g = linear10ToSrgb8(v);
        assert(g >= prev);
        prev = g;
    }
    assert(linear10ToSrgb8(0u) == 0u && linear10ToSrgb8(1023u) == 255u);

    // 3. Gray-World AWB: all-black frame returns unity (no div-by-zero); color-cast computes & clamps gains.
    uint16_t black[16] = {};
    auto gBlk = estimateGrayWorldAwb(black, 4u, 4u, 64u);
    assert(gBlk.rGain == 256u && gBlk.gGain == 256u && gBlk.bGain == 256u);
    // Warm cast: R=564 (500 net), G=314 (250 net), B=74 (10 net) -> rGain=128 (0.5x), bGain=1024 (clamped 4.0x).
    uint16_t warmCast[4] = { 564u, 314u, 314u, 74u };
    auto gCast = estimateGrayWorldAwb(warmCast, 2u, 2u, 64u);
    assert(gCast.rGain == 128u && gCast.gGain == 256u && gCast.bGain == 1024u);

    // 4. RGGB demosaic on red-tinted quad: R channel > G/B, alpha = 255, zero OOB.
    uint16_t redPatch[4] = { 900u, 100u, 100u, 100u }; // R=900, G1=100, G2=100, B=100
    uint8_t bgra[16] = {};
    AwbGainsQ8 unity = { 256u, 256u, 256u };
    assert(demosaicRggbToBgra8(redPatch, 2u, 2u, 64u, unity, bgra, sizeof(bgra)));
    for (int p = 0; p < 4; ++p) {
        assert(bgra[p * 4 + 2] > bgra[p * 4 + 1]); // R > G
        assert(bgra[p * 4 + 2] > bgra[p * 4 + 0]); // R > B
        assert(bgra[p * 4 + 3] == 255u);           // A == 255
    }
    // Reject undersized output buffer cleanly.
    assert(!demosaicRggbToBgra8(redPatch, 2u, 2u, 64u, unity, bgra, 12u));

    std::printf("PASS: isp_core_asan_ubsan (red_px=%u,%u,%u)\n", bgra[2], bgra[1], bgra[0]);
    return 0;
}
"""


class IspCoreTests(unittest.TestCase):
    def test_isp_core_asan_ubsan(self) -> None:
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
            self.assertIn("PASS: isp_core_asan_ubsan", out)


if __name__ == "__main__":
    unittest.main()
