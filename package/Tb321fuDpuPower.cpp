// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU / SM8650P MDSS DPU clock & RPMh SVS power controller.
//
// Safely downclocks DISPCC_MDSS_MDP_CLK_SRC from UEFI's NOM (514 MHz) to SVS
// (325 MHz, OPP index 2 — +13.1% margin above 1600x2560@120Hz dual-LM 287.3 MHz
// fudge-factored pipe rate) via glitch-free Lucid OLE PLL1 parking before voting
// mmcx.lvl & mx.lvl down from NOM (256) to SVS (128). Once active, signals
// tb321fu_dpu_power_holds_mmcx() == true so Iris33 autosuspend can release its
// mmcx.lvl / MM1 NOM vote cleanly without cutting display power.
//
// Kill-switch boot-arg: `dpu-power=0` skips clock/voltage changes completely.
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "PadRpmhVote.h"
#include "Tb321fuDpuPower.h"

namespace {

constexpr uint64_t kGccDispPhys = 0x00127000ull;
constexpr uint64_t kDispCcPhys  = 0x0af00000ull;
constexpr uint64_t kMdpIntf1Phys = 0x0ae36000ull; // MDSS_MDP INTF_1 (frame/underrun counters)
constexpr uint32_t kXoKhz       = 19200u;

constexpr uint32_t kGccDispAhb  = 0x04u;
constexpr uint32_t kCcPll0      = 0x0000u;
constexpr uint32_t kCcPll1      = 0x1000u;
constexpr uint32_t kCcMdpCbcr   = 0x800cu;
constexpr uint32_t kCcAhbCbcr   = 0x80a4u;
constexpr uint32_t kCcMdpRcg    = 0x80d8u;
constexpr uint32_t kCcGdsc      = 0x9000u;

struct MdpOpp {
    uint32_t mdpKhz;
    uint32_t vcoKhz;
    uint32_t corner;  // RPMh ARC corner (mmcx.lvl & mx.lvl)
    uint32_t mmKbps;  // MNOC MM0/MM1 peak kB/s
    uint32_t ddrKbps; // DDR MC0/SH0 display floor peak kB/s
};

constexpr unsigned kOppCount = 5u;
constexpr MdpOpp kOpps[kOppCount] = {
    {150000u,  450000u,  56u,  3000000u, 1500000u}, // 0: LOW_SVS_D1 (never used for active 120Hz)
    {200000u,  600000u,  64u,  4000000u, 2000000u}, // 1: LOW_SVS    (never used for active 120Hz)
    {325000u,  975000u, 128u,  6000000u, 2500000u}, // 2: SVS        (target active floor for 1600x2560@120Hz)
    {402000u, 1206000u, 192u,  9000000u, 3000000u}, // 3: SVS_L1
    {514000u, 1542000u, 256u, 12000000u, 4000000u}, // 4: NOM
};
constexpr unsigned kTargetOpp = 2u; // 325 MHz / SVS (128)

struct MmioWin {
    IOMemoryMap *map;
    volatile uint32_t *va;
};

static uint32_t gReady = 0;
static uint32_t gHoldsMmcx = 0;
static uint32_t gBootKhz = 0;
static uint32_t gCurKhz = 0;
static uint32_t gCurOpp = 0;
static uint32_t gMmcxIdx = 0;
static uint32_t gMxIdx = 0;
static uint32_t gDdrFloorOk = 0;
static int32_t gErr = 0;
static Opd2404RpmhInfo gMc0{};
static Opd2404RpmhInfo gSh0{};
static MmioWin gIntf1{};

static inline uint32_t rd32(volatile uint32_t *base, uint32_t off) {
    return base[off / 4u];
}
static inline void wr32(volatile uint32_t *base, uint32_t off, uint32_t val) {
    base[off / 4u] = val;
}
static inline void dsb() {
    __asm__ volatile("dsb sy" ::: "memory");
}

static MmioWin mapWin(uint64_t phys, size_t size) {
    MmioWin w{};
    auto *desc = IOMemoryDescriptor::withPhysicalAddress(
        phys, size, static_cast<IODirection>(IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryMapperNone)));
    if (!desc) return w;
    w.map = desc->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
    desc->release();
    if (w.map) w.va = reinterpret_cast<volatile uint32_t *>(w.map->getVirtualAddress());
    return w;
}

static void unmapWin(MmioWin &w) {
    if (w.map) { w.map->release(); w.map = nullptr; }
    w.va = nullptr;
}

static inline bool cbcrLive(uint32_t v) {
    return v != UINT32_MAX && (!(v & (1u << 31)) || ((v & 1u) && (v & 2u)));
}

static bool gccDispAhbLive(volatile uint32_t *gcc) {
    if (!gcc) return false;
    const uint32_t ahb = rd32(gcc, kGccDispAhb);
    return ahb != UINT32_MAX && (ahb & 1u) && !((ahb & (1u << 31)) && !(ahb & 2u));
}

static bool mdssGdscLive(volatile uint32_t *cc) {
    if (!cc) return false;
    const uint32_t cfg = rd32(cc, kCcGdsc + 0x4u);
    return cfg != UINT32_MAX && (cfg & (3u << 15)) == (1u << 16);
}

static uint32_t readLucidOleKhz(volatile uint32_t *cc, uint32_t base, uint32_t *outEvenDiv = nullptr) {
    const uint32_t mode = rd32(cc, base + 0x00u);
    const uint32_t op = rd32(cc, base + 0x04u);
    const uint32_t lVal = rd32(cc, base + 0x10u) & 0xffu;
    const uint32_t alpha = rd32(cc, base + 0x14u) & 0xffffu;
    const uint32_t user = rd32(cc, base + 0x18u);
    if (outEvenDiv) {
        const uint32_t ed = (user >> 8) & 0xfu;
        *outEvenDiv = ed ? ed : 1u;
    }
    if (!(mode & (1u << 0)) || !(mode & (1u << 2)) || !(op & 1u) || !lVal) return 0u;
    const uint64_t num = uint64_t(kXoKhz) * ((uint64_t(lVal) << 16) + alpha);
    return static_cast<uint32_t>((num + 32768ull) >> 16);
}

static uint32_t readRcgKhz(uint32_t parentKhz, uint32_t cfg) {
    if (!parentKhz) return 0u;
    const uint32_t srcDiv = cfg & 0x1fu;
    if (srcDiv <= 1u) return parentKhz;
    return static_cast<uint32_t>((uint64_t(parentKhz) * 2ull + (srcDiv + 1u) / 2u) / (srcDiv + 1u));
}

static uint32_t readMdpKhz(volatile uint32_t *gcc, volatile uint32_t *cc) {
    if (!gccDispAhbLive(gcc) || !cc) return 0u;
    const uint32_t cfg = rd32(cc, kCcMdpRcg + 0x4u);
    const uint32_t sel = (cfg >> 8) & 0x7u;
    uint32_t parentKhz = 0u, evenDiv = 1u;
    if (sel == 0u) parentKhz = kXoKhz;
    else if (sel == 1u) parentKhz = readLucidOleKhz(cc, kCcPll0);
    else if (sel == 4u) parentKhz = readLucidOleKhz(cc, kCcPll1);
    else if (sel == 6u) {
        const uint32_t vco = readLucidOleKhz(cc, kCcPll1, &evenDiv);
        parentKhz = evenDiv ? (vco / evenDiv) : vco;
    }
    return readRcgKhz(parentKhz, cfg);
}

static void pllConfigure(volatile uint32_t *cc, uint32_t pll, uint32_t vcoKhz) {
    const uint32_t lVal = vcoKhz / kXoKhz;
    const uint32_t rem = vcoKhz % kXoKhz;
    const uint32_t alpha = static_cast<uint32_t>((uint64_t(rem) << 16) / kXoKhz);
    wr32(cc, pll + 0x10u, lVal | (0x44u << 16) | (0x44u << 24));
    wr32(cc, pll + 0x14u, alpha);
    wr32(cc, pll + 0x20u, 0x20485699u); // CONFIG_CTL
    wr32(cc, pll + 0x24u, 0x00182261u); // CONFIG_CTL_U
    wr32(cc, pll + 0x28u, 0x82aa299cu); // CONFIG_CTL_U1
    wr32(cc, pll + 0x2cu, 0x00000000u); // TEST_CTL
    wr32(cc, pll + 0x30u, 0x00000003u); // TEST_CTL_U
    wr32(cc, pll + 0x34u, 0x00009000u); // TEST_CTL_U1
    wr32(cc, pll + 0x38u, 0x00000034u); // TEST_CTL_U2
    wr32(cc, pll + 0x1cu, 0x00000005u); // USER_CTL_U
    wr32(cc, pll + 0x00u, rd32(cc, pll + 0x00u) & ~1u); // OUTCTRL = 0
    wr32(cc, pll + 0x04u, 0u);                          // STANDBY
    wr32(cc, pll + 0x00u, rd32(cc, pll + 0x00u) | 4u);  // RESET_N = 1
    dsb();
}

static bool pllEnable(volatile uint32_t *cc, uint32_t pll) {
    const uint32_t mode = rd32(cc, pll + 0x00u);
    if ((rd32(cc, pll + 0x04u) & 1u) && (mode & 1u) && (mode & (1u << 31))) return true;
    wr32(cc, pll + 0x00u, mode | 4u); // RESET_N = 1
    wr32(cc, pll + 0x04u, 1u);        // RUN
    dsb();
    bool locked = false;
    for (unsigned i = 0; i < 2000u; ++i) {
        if (rd32(cc, pll + 0x00u) & (1u << 31)) { locked = true; break; }
        IODelay(2);
    }
    if (!locked) return false;
    wr32(cc, pll + 0x18u, rd32(cc, pll + 0x18u) | 1u); // PLL_OUT_MAIN
    wr32(cc, pll + 0x00u, rd32(cc, pll + 0x00u) | 1u); // OUTCTRL = 1
    dsb();
    return true;
}

static void pllDisable(volatile uint32_t *cc, uint32_t pll) {
    wr32(cc, pll + 0x00u, rd32(cc, pll + 0x00u) & ~1u); // OUTCTRL = 0
    dsb();
    IODelay(1);
    wr32(cc, pll + 0x18u, rd32(cc, pll + 0x18u) & ~7u);
    wr32(cc, pll + 0x04u, 0u);                          // STANDBY
    dsb();
}

static bool rcgSet(volatile uint32_t *cc, uint32_t rcg, uint32_t cfg) {
    constexpr uint32_t kCfgMask = 0x1fu | (7u << 8) | (3u << 12);
    wr32(cc, rcg, rd32(cc, rcg) | 2u); // CMD_ROOT_EN
    dsb();
    bool ok = false;
    for (unsigned i = 0; i < 500u; ++i) {
        if (!(rd32(cc, rcg) & (1u << 31))) { ok = true; break; }
        IODelay(2);
    }
    if (ok) {
        wr32(cc, rcg + 0x04u, (rd32(cc, rcg + 0x04u) & ~kCfgMask) | (cfg & kCfgMask));
        wr32(cc, rcg, rd32(cc, rcg) | 1u); // CMD_UPDATE
        dsb();
        ok = false;
        for (unsigned i = 0; i < 500u; ++i) {
            if (!(rd32(cc, rcg) & 1u)) { ok = true; break; }
            IODelay(2);
        }
    }
    wr32(cc, rcg, rd32(cc, rcg) & ~2u);
    dsb();
    return ok;
}

static unsigned oppIndexForKhz(uint32_t khz) {
    for (unsigned i = 0; i < kOppCount; ++i) {
        if (khz <= kOpps[i].mdpKhz + 1000u) return i;
    }
    return kOppCount - 1u;
}

static bool voteDpuRpmh(const Opd2404RpmhInfo &mmcx, const Opd2404RpmhInfo &mx,
                        const Opd2404RpmhInfo &mm0, const Opd2404RpmhInfo &mm1,
                        unsigned oppIdx, uint32_t *outMmcxIdx = nullptr, uint32_t *outMxIdx = nullptr) {
    const MdpOpp &o = kOpps[oppIdx];
    const uint32_t mmcxIdx = opd2404_rpmh_arc_index(&mmcx, o.corner);
    const uint32_t mxIdx = opd2404_rpmh_arc_index(&mx, o.corner);
    const uint32_t addrs[4] = { mmcx.address, mx.address, mm0.address, mm1.address };
    const uint32_t vals[4] = {
        mmcxIdx,
        mxIdx,
        opd2404_rpmh_encode_bcm(&mm0, o.mmKbps / 2u, o.mmKbps, 64u, false),
        opd2404_rpmh_encode_bcm(&mm1, o.mmKbps / 2u, o.mmKbps, 64u, true),
    };
    const bool ok = opd2404_rpmh_send(OPD2404_RPMH_CLIENT_DPU, addrs, vals, 4u);
    if (ok) {
        if (outMmcxIdx) *outMmcxIdx = mmcxIdx;
        if (outMxIdx) *outMxIdx = mxIdx;
    }
    return ok;
}

} // namespace

extern "C" void tb321fu_dpu_power_init(void) {
    unsigned enableArg = 1u;
    PE_parse_boot_argn("dpu-power", &enableArg, sizeof(enableArg));
    if (enableArg == 0u) {
        gErr = 1;
        IOLog("TB321FU_DPU_PWR disabled by boot-arg\n");
        return;
    }

    MmioWin gcc = mapWin(kGccDispPhys, 0x1000u);
    MmioWin cc = mapWin(kDispCcPhys, 0x20000u);
    if (!gcc.va || !cc.va) {
        unmapWin(gcc); unmapWin(cc);
        gErr = -1;
        return;
    }

    if (!gccDispAhbLive(gcc.va) || !mdssGdscLive(cc.va) ||
        !cbcrLive(rd32(cc.va, kCcAhbCbcr)) || !cbcrLive(rd32(cc.va, kCcMdpCbcr))) {
        unmapWin(gcc); unmapWin(cc);
        gErr = -2;
        IOLog("TB321FU_DPU_PWR bus_not_live\n");
        return;
    }

    const uint32_t bootKhz = readMdpKhz(gcc.va, cc.va);
    gBootKhz = bootKhz;
    const unsigned curIdx = bootKhz ? oppIndexForKhz(bootKhz) : (kOppCount - 1u);
    const unsigned peakIdx = (curIdx > kTargetOpp) ? curIdx : kTargetOpp;

    Opd2404RpmhInfo mmcx{}, mx{}, mm0{}, mm1{};
    if (!opd2404_rpmh_lookup("mmcx.lvl", &mmcx) ||
        !opd2404_rpmh_lookup("mx.lvl", &mx) ||
        !opd2404_rpmh_lookup("MM0", &mm0) ||
        !opd2404_rpmh_lookup("MM1", &mm1)) {
        unmapWin(gcc); unmapWin(cc);
        gErr = -3;
        IOLog("TB321FU_DPU_PWR rpmh_lookup_fail\n");
        return;
    }
    // Cache MC0/SH0 descriptors for deferred post-GPU display DDR floor (never write DRV2 MC0/SH0
    // before Adreno GPU completes Nt01RpmhController::enterBcmLease(), which checks UEFI's peak vote).
    (void)opd2404_rpmh_lookup("MC0", &gMc0);
    (void)opd2404_rpmh_lookup("SH0", &gSh0);

    // Step 1: Seed DPU RPMh vote at >= current clock requirement BEFORE touching PLLs.
    uint32_t mIdx = 0u, xIdx = 0u;
    if (!voteDpuRpmh(mmcx, mx, mm0, mm1, peakIdx, &mIdx, &xIdx)) {
        unmapWin(gcc); unmapWin(cc);
        gErr = -4;
        IOLog("TB321FU_DPU_PWR rpmh_seed_fail peak=%u\n", peakIdx);
        return;
    }

    // Step 2: Glitch-free downclock MDP to 325 MHz (SVS) via PLL1 park -> PLL0 relock -> PLL1 off.
    const uint32_t sel = (rd32(cc.va, kCcMdpRcg + 0x4u) >> 8) & 0x7u;
    bool clkOk = (bootKhz >= 320000u && bootKhz <= 330000u && sel == 1u);
    if (!clkOk) {
        const uint32_t targetVco = kOpps[kTargetOpp].vcoKhz; // 975 MHz (/3 = 325 MHz)
        if (sel == 1u) {
            pllDisable(cc.va, kCcPll1);
            pllConfigure(cc.va, kCcPll1, targetVco);
            if (pllEnable(cc.va, kCcPll1) && rcgSet(cc.va, kCcMdpRcg, (4u << 8) | 5u)) {
                pllDisable(cc.va, kCcPll0);
                pllConfigure(cc.va, kCcPll0, targetVco);
                if (pllEnable(cc.va, kCcPll0) && rcgSet(cc.va, kCcMdpRcg, (1u << 8) | 5u)) {
                    pllDisable(cc.va, kCcPll1);
                    clkOk = true;
                }
            }
        } else {
            pllDisable(cc.va, kCcPll0);
            pllConfigure(cc.va, kCcPll0, targetVco);
            if (pllEnable(cc.va, kCcPll0) && rcgSet(cc.va, kCcMdpRcg, (1u << 8) | 5u)) {
                if (sel == 4u) pllDisable(cc.va, kCcPll1);
                clkOk = true;
            }
        }
    }

    const uint32_t afterKhz = readMdpKhz(gcc.va, cc.va);
    gCurKhz = afterKhz;
    unmapWin(gcc);
    unmapWin(cc);

    // NEVER drop voltage unless MDP clock is strictly verified at 325 MHz!
    if (!clkOk || afterKhz < 320000u || afterKhz > 330000u) {
        gCurOpp = peakIdx;
        gMmcxIdx = mIdx;
        gMxIdx = xIdx;
        gErr = -5;
        IOLog("TB321FU_DPU_PWR clk_verify_fail boot=%u after=%u sel=%u\n", bootKhz, afterKhz, sel);
        return;
    }

    // Step 3: Drop DPU RPMh vote to SVS (128) & MM0/MM1 = 3000/6000 MB/s.
    // MC0/SH0 display DDR floor is applied later by tb321fu_dpu_power_apply_ddr_floor() once GPU is published.
    if (!voteDpuRpmh(mmcx, mx, mm0, mm1, kTargetOpp, &mIdx, &xIdx)) {
        gCurOpp = peakIdx;
        gMmcxIdx = mIdx;
        gMxIdx = xIdx;
        gErr = -6;
        IOLog("TB321FU_DPU_PWR rpmh_svs_fail\n");
        return;
    }

    if (!gIntf1.va) gIntf1 = mapWin(kMdpIntf1Phys, 0x1000u);
    gCurOpp = kTargetOpp;
    gMmcxIdx = mIdx;
    gMxIdx = xIdx;
    gErr = 0;
    __atomic_store_n(&gReady, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gHoldsMmcx, 1u, __ATOMIC_RELEASE);
    IOLog("TB321FU_DPU_PWR ok boot_khz=%u cur_khz=%u opp=%u mmcx_idx=%u mx_idx=%u ddr_floor=%u\n",
          bootKhz, afterKhz, kTargetOpp, mIdx, xIdx, gDdrFloorOk);
}

extern "C" void tb321fu_dpu_power_apply_ddr_floor(void) {
    if (!__atomic_load_n(&gReady, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&gDdrFloorOk, __ATOMIC_ACQUIRE) != 0u ||
        !gMc0.address || !gSh0.address) {
        return;
    }
    const MdpOpp &o = kOpps[kTargetOpp];
    const uint32_t dAddrs[2] = { gMc0.address, gSh0.address };
    const uint32_t dVals[2] = {
        opd2404_rpmh_encode_bcm(&gMc0, o.ddrKbps / 2u, o.ddrKbps, 4u, true),
        opd2404_rpmh_encode_bcm(&gSh0, o.ddrKbps / 2u, o.ddrKbps, 16u, true),
    };
    if (opd2404_rpmh_send(OPD2404_RPMH_CLIENT_DPU, dAddrs, dVals, 2u)) {
        __atomic_store_n(&gDdrFloorOk, 1u, __ATOMIC_RELEASE);
        IOLog("TB321FU_DPU_PWR ddr_floor ok mc0=0x%x sh0=0x%x\n", dVals[0], dVals[1]);
    }
}

extern "C" bool tb321fu_dpu_power_holds_mmcx(void) {
    return __atomic_load_n(&gHoldsMmcx, __ATOMIC_ACQUIRE) != 0u;
}

extern "C" unsigned tb321fu_dpu_power_report(char *dst, size_t cap) {
    if (!dst || cap < 32u) return 0u;
    const uint32_t fc = gIntf1.va ? rd32(gIntf1.va, 0x0acu) : 0u;
    const uint32_t intr = gIntf1.va ? rd32(gIntf1.va, 0x1c4u) : 0u;
    const uint32_t st = gIntf1.va ? rd32(gIntf1.va, 0x26cu) : 0u;
    const int n = snprintf(dst, cap,
        "TB321FU dpu-power: ready=%u holds_mmcx=%u boot_khz=%u cur_khz=%u opp=%u mmcx_idx=%u mx_idx=%u ddr_floor=%u fc=%u st=0x%x intr=0x%x err=%d\n",
        __atomic_load_n(&gReady, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gHoldsMmcx, __ATOMIC_ACQUIRE),
        gBootKhz, gCurKhz, gCurOpp, gMmcxIdx, gMxIdx,
        __atomic_load_n(&gDdrFloorOk, __ATOMIC_ACQUIRE), fc, st, intr, gErr);
    return (n > 0) ? (static_cast<size_t>(n) < cap ? static_cast<unsigned>(n) : static_cast<unsigned>(cap - 1u)) : 0u;
}
