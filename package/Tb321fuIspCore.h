// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU (SM8650P / Titan 880) Clean-Room Fixed-Point RAW10 -> BGRA8888 ISP Core:
//   1) MIPI CSI-2 RAW10 5-byte group unpacker (4 x 10-bit pixels, strict bounds checks)
//   2) Black-level subtraction + Gray-World AWB gain estimator (Q8.8 fixed point, zero-div safe)
//   3) 2x2 RGGB Bayer quad-replicated box demosaic + 9-point sRGB 10-bit->8-bit gamma LUT -> BGRA8888
//
// Zero kernel dependencies & zero floating-point: compiles identically in XNU kernel,
// CoreMediaIO userland camera extension, and host ASan+UBSan tests.
#pragma once

#include <stdint.h>
#include <stddef.h>

namespace tb_isp {

// Unpack one row of `width` (must be > 0, divisible by 4, and <= outPixels) MIPI CSI-2 RAW10
// pixels into `out10[0..width-1]` (10-bit values 0..1023).
// MIPI RAW10 layout per 5 bytes (4 pixels):
//   byte 0..3 = MSBs [9:2] of p0..p3
//   byte 4    = LSBs [1:0] packed: p0=[1:0], p1=[3:2], p2=[5:4], p3=[7:6]
static inline bool unpackRaw10Row(const uint8_t *src, size_t srcBytes,
                                  uint16_t *out10, size_t outPixels, uint32_t width) {
    if (!src || !out10 || width == 0u || (width & 3u) != 0u) return false;
    if (static_cast<size_t>(width) > outPixels) return false;
    const size_t groups = static_cast<size_t>(width) / 4u;
    if (groups > srcBytes / 5u) return false;

    for (size_t g = 0; g < groups; ++g) {
        const uint8_t *in = src + g * 5u;
        const uint8_t lsb = in[4];
        out10[g * 4u + 0u] = static_cast<uint16_t>((uint16_t(in[0]) << 2) | ((lsb >> 0) & 3u));
        out10[g * 4u + 1u] = static_cast<uint16_t>((uint16_t(in[1]) << 2) | ((lsb >> 2) & 3u));
        out10[g * 4u + 2u] = static_cast<uint16_t>((uint16_t(in[2]) << 2) | ((lsb >> 4) & 3u));
        out10[g * 4u + 3u] = static_cast<uint16_t>((uint16_t(in[3]) << 2) | ((lsb >> 6) & 3u));
    }
    return true;
}

// Piece-wise linear sRGB gamma approximation mapping 10-bit linear (0..1023) -> 8-bit sRGB (0..255).
// Strictly monotonic, zero FP, zero heap.
static inline uint8_t linear10ToSrgb8(uint32_t v10) {
    if (v10 >= 1023u) return 255u;
    // 9-point non-uniform sRGB curve table (higher knot density near shadows).
    static const uint16_t kX[9] = { 0u, 16u, 48u, 128u, 256u, 448u, 640u, 832u, 1023u };
    static const uint8_t  kY[9] = { 0u, 37u, 63u, 100u, 137u, 177u, 208u, 234u,  255u };
    for (size_t i = 0; i < 8u; ++i) {
        if (v10 <= kX[i + 1u]) {
            const uint32_t dx = kX[i + 1u] - kX[i];
            const uint32_t dy = uint32_t(kY[i + 1u]) - uint32_t(kY[i]);
            const uint32_t off = v10 - kX[i];
            return static_cast<uint8_t>(kY[i] + (off * dy + dx / 2u) / dx);
        }
    }
    return 255u;
}

struct AwbGainsQ8 {
    uint16_t rGain; // Q8.8 (256 = 1.0x), clamped to [128, 1024]
    uint16_t gGain; // Q8.8 (256 = 1.0x)
    uint16_t bGain; // Q8.8 (256 = 1.0x), clamped to [128, 1024]
};

static inline uint16_t clampGainQ8(uint64_t g) {
    if (g < 128u) return 128u;
    if (g > 1024u) return 1024u;
    return static_cast<uint16_t>(g);
}

// Compute Gray-World AWB gains from an unpacked RGGB 10-bit frame (width & height even >= 2).
static inline AwbGainsQ8 estimateGrayWorldAwb(const uint16_t *bayer10, uint32_t width, uint32_t height,
                                              uint16_t blackLevel) {
    AwbGainsQ8 unity = { 256u, 256u, 256u };
    if (!bayer10 || width < 2u || height < 2u || (width & 1u) || (height & 1u)) return unity;

    uint64_t sumR = 0u, sumG2 = 0u, sumB = 0u;
    for (uint32_t y = 0; y < height; y += 2u) {
        const uint16_t *row0 = bayer10 + static_cast<size_t>(y) * width;
        const uint16_t *row1 = bayer10 + static_cast<size_t>(y + 1u) * width;
        for (uint32_t x = 0; x < width; x += 2u) {
            const uint32_t r  = (row0[x]     > blackLevel) ? (row0[x]     - blackLevel) : 0u;
            const uint32_t g1 = (row0[x + 1] > blackLevel) ? (row0[x + 1] - blackLevel) : 0u;
            const uint32_t g2 = (row1[x]     > blackLevel) ? (row1[x]     - blackLevel) : 0u;
            const uint32_t b  = (row1[x + 1] > blackLevel) ? (row1[x + 1] - blackLevel) : 0u;
            sumR  += r;
            sumG2 += g1 + g2; // Unbiased 2x green sum -> multiply by 128 instead of 256
            sumB  += b;
        }
    }
    if (sumG2 == 0u || sumR == 0u || sumB == 0u) return unity;
    return {
        clampGainQ8((sumG2 * 128ULL + sumR / 2ULL) / sumR),
        256u,
        clampGainQ8((sumG2 * 128ULL + sumB / 2ULL) / sumB),
    };
}

static inline uint32_t applyBlackAndGain(uint16_t raw10, uint16_t blackLevel, uint16_t gainQ8) {
    const uint32_t sub = (raw10 > blackLevel) ? static_cast<uint32_t>(raw10 - blackLevel) : 0u;
    const uint32_t scaled = (sub * static_cast<uint32_t>(gainQ8) + 128u) >> 8;
    return (scaled > 1023u) ? 1023u : scaled;
}

// Demosaic a 2x2 RGGB Bayer 10-bit frame into packed BGRA8888 (outBytes >= width * height * 4)
// using fast 2x2 quad-replicated box demosaic (zero OOB border reads, deterministic preview).
static inline bool demosaicRggbToBgra8(const uint16_t *bayer10, uint32_t width, uint32_t height,
                                        uint16_t blackLevel, const AwbGainsQ8 &gains,
                                        uint8_t *outBgra, size_t outBytes) {
    if (!bayer10 || !outBgra || width < 2u || height < 2u || (width & 1u) || (height & 1u)) return false;
    const size_t pixels = static_cast<size_t>(width) * static_cast<size_t>(height);
    if (pixels > outBytes / 4u) return false;

    for (uint32_t y = 0; y < height; y += 2u) {
        const uint16_t *r0 = bayer10 + static_cast<size_t>(y) * width;
        const uint16_t *r1 = bayer10 + static_cast<size_t>(y + 1u) * width;
        uint8_t *d0 = outBgra + static_cast<size_t>(y) * width * 4u;
        uint8_t *d1 = outBgra + static_cast<size_t>(y + 1u) * width * 4u;
        for (uint32_t x = 0; x < width; x += 2u) {
            const uint32_t rv = applyBlackAndGain(r0[x],     blackLevel, gains.rGain);
            const uint32_t g1 = applyBlackAndGain(r0[x + 1], blackLevel, gains.gGain);
            const uint32_t g2 = applyBlackAndGain(r1[x],     blackLevel, gains.gGain);
            const uint32_t bv = applyBlackAndGain(r1[x + 1], blackLevel, gains.bGain);
            const uint8_t R = linear10ToSrgb8(rv);
            const uint8_t G = linear10ToSrgb8((g1 + g2 + 1u) >> 1);
            const uint8_t B = linear10ToSrgb8(bv);

            const size_t off0 = static_cast<size_t>(x) * 4u;
            const size_t off1 = static_cast<size_t>(x + 1u) * 4u;
            d0[off0 + 0] = B; d0[off0 + 1] = G; d0[off0 + 2] = R; d0[off0 + 3] = 255u;
            d0[off1 + 0] = B; d0[off1 + 1] = G; d0[off1 + 2] = R; d0[off1 + 3] = 255u;
            d1[off0 + 0] = B; d1[off0 + 1] = G; d1[off0 + 2] = R; d1[off0 + 3] = 255u;
            d1[off1 + 0] = B; d1[off1 + 1] = G; d1[off1 + 2] = R; d1[off1 + 3] = 255u;
        }
    }
    return true;
}

} // namespace tb_isp
