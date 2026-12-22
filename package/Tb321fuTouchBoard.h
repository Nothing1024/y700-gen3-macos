// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lenovo Legion Y700 Gen 3 (TB321FU / SM8650 / pineapple) touch & PDC board constants.
// Every address, clock bit, GPIO, SMMU SID, and PDC mapping was verified against stock TB321FU DTB + gcc-pineapple.ko.
#ifndef TB321FU_TOUCH_BOARD_H
#define TB321FU_TOUCH_BOARD_H
#include <stdint.h>

// QUPv3 wrapper 1 & SE4 SPI (live.dts: qupv3_1_geni_se@ac0000, spi@a90000, iommus = <&apps_smmu 0xa3 0x00>)
#define TB_QUP_WRAPPER_BASE 0x00ac0000ULL
#define TB_SE_BASE          0x00a90000ULL
#define TB_SE_SIZE          0x4000ULL
#define TB_QUP_SMMU_SID     0xa3u
#define TB_APPS_SMMU_BASE   0x15000000ULL
#define TB_APPS_SMMU_SIZE   0xd0000ULL

// GCC clocks (verified bit-exact in stock vendor_boot gcc-pineapple.ko)
#define TB_GCC_BASE           0x00100000ULL
#define TB_GCC_VOTE_ENABLE    0x52008u
#define TB_GCC_GPLL0_ENABLE   0x52020u
#define TB_GCC_GPLL0_MODE     0x0u
#define TB_VOTE_WRAP1_CORE_2X (1u << 18)  // halt 0x23154
#define TB_VOTE_WRAP1_CORE    (1u << 19)  // halt 0x23144
#define TB_VOTE_WRAP1_M_AHB   (1u << 20)  // halt 0x2313c
#define TB_VOTE_WRAP1_S_AHB   (1u << 21)  // halt 0x23140
#define TB_VOTE_WRAP1_S4      (1u << 26)  // halt 0x183bc
#define TB_VOTE_ALL (TB_VOTE_WRAP1_CORE_2X | TB_VOTE_WRAP1_CORE | TB_VOTE_WRAP1_M_AHB | TB_VOTE_WRAP1_S_AHB | TB_VOTE_WRAP1_S4)
#define TB_HALT_CORE_2X 0x23154u
#define TB_HALT_CORE    0x23144u
#define TB_HALT_M_AHB   0x2313cu
#define TB_HALT_S_AHB   0x23140u
#define TB_HALT_S4      0x183bcu
#define TB_CBCR_CLK_OFF (1u << 31)
#define TB_S4_RCG       0x183c8u
#define TB_RCG_CMD      0x0u
#define TB_RCG_CFG      0x4u
#define TB_RCG_DFSR_CMD 0x14u
#define TB_RCG_PERF_CFG(l) (0x1cu + 4u * (l))
#define TB_RCG_PERF_M(l)   (0x5cu + 4u * (l))
#define TB_RCG_PERF_N(l)   (0x9cu + 4u * (l))
#define TB_DFS_LEVELS   8u

// TLMM (pinctrl@f000000 + tile 0x100000 = 0x0f100000, stride 0x1000)
#define TB_TLMM_BASE      0x0f100000ULL
#define TB_GPIO_STRIDE    0x1000u
#define TB_GPIO_SPI_MISO  48u
#define TB_GPIO_SPI_MOSI  49u
#define TB_GPIO_SPI_CLK   50u
#define TB_GPIO_SPI_CS    51u
#define TB_GPIO_IRQ       162u  // novatek,irq-gpio = <&tlmm 0xa2 0x2001> (rising edge)
#define TB_TLMM_INTR_WAKEUP_PRESENT (1u << 6)
#define TB_TLMM_INTR_WAKEUP_EN      (1u << 7)

// PDC (0x0b220000) & APSS_GIC_SPI_CFG (0x174000f0): gpio162 -> PDC pin 86 -> GIC SPI 480+86=566 (INTID 598)
#define TB_PDC_BASE           0x0b220000ULL
#define TB_PDC_SIZE           0x2000ULL
#define TB_PDC_VERSION        0x1000u
#define TB_PDC_IRQ_CFG(pin)   (0x110u + 4u * (unsigned)(pin))
#define TB_PDC_ENABLE_BANK(p) (0x10u + 4u * ((unsigned)(p) / 32u))
#define TB_PDC_LEVEL_HIGH     4u
#define TB_PDC_EDGE_RISING    6u
#define TB_PDC_CFG_ENABLE     (1u << 3)
#define TB_PDC_TOUCH_PIN      86u
#define TB_TOUCH_GIC_SPI      (0x1e0u + TB_PDC_TOUCH_PIN)
#define TB_TOUCH_INTID        (32u + TB_TOUCH_GIC_SPI)

#define TB_APSS_SPI_CFG_BASE      0x17400000ULL
#define TB_APSS_SPI_CFG_SIZE      0x1000ULL
#define TB_APSS_SPI_CFG_OFF       0x0f0u
#define TB_APSS_SPI_CFG_REG(spi)  (TB_APSS_SPI_CFG_OFF + 4u * ((unsigned)(spi) / 32u))
#define TB_APSS_SPI_CFG_BIT(spi)  (1u << ((unsigned)(spi) % 32u))

#define TB_FUNC_QUP1_SE4   1u
#define TB_DRIVE_6MA       2u
#define TB_PULL_DOWN       1u
#define TB_SPI_MODE        0u
#define TB_SPI_DEFAULT_HZ  9600000u  // live.dts novatek@0 spi-max-frequency = 0x927c00
#define TB_SPI_MAX_HZ      9600000u

// CSOT NT36523N 1600x2560 panel, 0.1 px touch coordinates (verified in nvt_36xxx.ko: 0x3e80 x 0x6400)
#define TB_PANEL_WIDTH     1600u
#define TB_PANEL_HEIGHT    2560u
#define TB_TOUCH_MAX_X     16000u
#define TB_TOUCH_MAX_Y     25600u

static inline uint32_t tb_pin_cfg(unsigned func, unsigned drive_code) {
    return TB_PULL_DOWN | ((func & 15u) << 2) | ((drive_code & 7u) << 6);
}
static inline uint32_t tb_tlmm_ctl(unsigned gpio) { return (uint32_t)gpio * TB_GPIO_STRIDE; }
static inline uint32_t tb_tlmm_io(unsigned gpio)  { return (uint32_t)gpio * TB_GPIO_STRIDE + 4u; }

static inline uint64_t tb_src_hz(unsigned sel) {
    return sel == 0 ? 19200000ULL : sel == 1 ? 600000000ULL : sel == 6 ? 300000000ULL : 0ULL;
}
static inline uint64_t tb_calc_rate(uint64_t prate, uint32_t m, uint32_t n, unsigned mode, unsigned hid) {
    if (hid) { prate *= 2; prate /= hid + 1; }
    if (mode && n) { prate *= m; prate /= n; }
    return prate;
}
static inline uint64_t tb_dfs_level_hz(uint32_t cfg, uint32_t mreg, uint32_t nreg) {
    unsigned src = (cfg >> 8) & 7u, mode = (cfg >> 12) & 3u, hid = cfg & 0x1fu;
    uint32_t m = 0, n = 0;
    if (mode) { m = mreg & 0xffffu; n = ((~nreg) & 0xffffu) + m; }
    return tb_calc_rate(tb_src_hz(src), m, n, mode, hid);
}
struct tb_clock_choice { unsigned level, div; uint64_t sclk_hz, actual_hz; };
static inline int tb_choose_clock(const uint64_t *level_hz, unsigned n, unsigned os, unsigned target, struct tb_clock_choice *out) {
    int found = 0;
    for (unsigned l = 0; l < n; ++l) {
        uint64_t f = level_hz[l];
        if (!f) continue;
        uint64_t d = (f + (uint64_t)os * target - 1) / ((uint64_t)os * target);
        if (d < 1) d = 1;
        if (d > 0xfff) continue;
        uint64_t actual = f / (os * d);
        if (actual > target) continue;
        if (!found || actual > out->actual_hz || (actual == out->actual_hz && d < out->div)) {
            out->level = l; out->div = (unsigned)d; out->sclk_hz = f; out->actual_hz = actual; found = 1;
        }
    }
    return found ? 0 : -1;
}

// Apps SMMU pass-through stream planner/configurator (shares last bypass bank with UFS)
struct smmu_io {
    void *ctx;
    uint32_t (*rd)(void *ctx, unsigned offset);
    void (*wr)(void *ctx, unsigned offset, uint32_t value);
};
struct smmu_plan {
    unsigned slot, bank, pages;
    int reuse, bank_ready;
    const char *error;
};
static inline unsigned smmu_bits(unsigned code) {
    switch (code) { case 0: return 32; case 1: return 36; case 2: return 40; case 3: return 42; case 4: return 44; case 5: return 48; default: return 0; }
}
static inline struct smmu_plan smmu_plan_bypass(const struct smmu_io *io, uint16_t stream, uint64_t dma, uint64_t bytes) {
    struct smmu_plan p = {0xffffffffu, 0, 0, 0, 0, 0};
    uint32_t idr0 = io->rd(io->ctx, 0x20), idr1 = io->rd(io->ctx, 0x24), idr2 = io->rd(io->ctx, 0x28);
    unsigned count = idr0 & 255u;
    if (!(idr0 & (1u << 30)) || !(idr2 & (1u << 12))) { p.error = "SMMU AArch64 stage 1 unsupported"; return p; }
    for (unsigned shift = 0; shift <= 8; shift += 4) {
        unsigned bits = smmu_bits((idr2 >> shift) & 15u);
        if (!bits || !bytes || dma >= (1ull << bits) || bytes > (1ull << bits) - dma) { p.error = "DMA exceeds SMMU address width"; return p; }
    }
    unsigned banks = idr1 & 255u;
    p.pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    if ((idr1 >> 31) || !count || p.pages > 128u || banks < 2u || banks > 128u || (p.pages + banks) * 4096u > 0xd0000u) {
        p.error = "unsupported SMMU geometry"; return p;
    }
    if (count > 128u) count = 128u;
    p.bank = banks - 1u;
    unsigned matches = 0, sharing = 0;
    for (unsigned i = 0; i < count; ++i) {
        uint32_t smr = io->rd(io->ctx, 0x800u + 4u * i);
        if (!(smr & 0x80000000u)) { if (p.slot == 0xffffffffu) p.slot = i; continue; }
        uint32_t s2cr = io->rd(io->ctx, 0xc00u + 4u * i);
        uint32_t mask = (smr >> 16) & 0x7fffu;
        int ourBank = ((s2cr >> 16) & 3u) == 0u && (s2cr & 255u) == p.bank;
        if (((smr ^ stream) & 0xffffu & ~mask) == 0u) {
            if (++matches > 1u || mask || !ourBank) { p.slot = i; p.error = "conflicting stream mapping"; return p; }
            p.reuse = 1; p.slot = i;
        } else if (ourBank) {
            ++sharing;
        }
    }
    uint32_t sctlr = io->rd(io->ctx, (p.pages + p.bank) * 4096u);
    uint32_t cbar = io->rd(io->ctx, 0x1000u + 4u * p.bank);
    uint32_t cba2r = io->rd(io->ctx, 0x1800u + 4u * p.bank);
    p.bank_ready = (sctlr == 0u && cbar == 0x10000u && (cba2r & ~1u) == 0u && (cba2r & 1u));
    if ((sctlr & 1u) || ((sharing || p.reuse) && !p.bank_ready)) { p.error = "reserved context bank is not a bypass bank"; return p; }
    if (p.slot == 0xffffffffu) p.error = "no free stream-match group";
    return p;
}
static inline const char *smmu_configure_bypass(const struct smmu_io *io, const struct smmu_plan *p, uint16_t stream) {
    if (p->error) return p->error;
    unsigned cb = (p->pages + p->bank) * 4096u;
    if (!p->bank_ready) {
        io->wr(io->ctx, cb, 0u);
        io->wr(io->ctx, 0x1800u + 4u * p->bank, 1u);
        io->wr(io->ctx, 0x1000u + 4u * p->bank, 0x10000u);
    }
    if (io->rd(io->ctx, cb) != 0u || io->rd(io->ctx, 0x1800u + 4u * p->bank) != 1u || io->rd(io->ctx, 0x1000u + 4u * p->bank) != 0x10000u)
        return "SMMU bypass bank readback";
    if (!p->reuse) {
        io->wr(io->ctx, 0xc00u + 4u * p->slot, p->bank);
        if (io->rd(io->ctx, 0xc00u + 4u * p->slot) != p->bank) return "SMMU stream context readback";
        io->wr(io->ctx, 0x800u + 4u * p->slot, 0x80000000u | stream);
    }
    if (io->rd(io->ctx, 0x800u + 4u * p->slot) != (0x80000000u | stream) || io->rd(io->ctx, 0xc00u + 4u * p->slot) != p->bank)
        return "SMMU stream mapping readback";
    return 0;
}

#endif
