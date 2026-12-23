// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU (SM8650P / Titan 880) Read-Only Camera Subsystem TZ/MMIO Feasibility Probe.
//
// Hardware bases verified from TB321FU live.dts:
//   - GCC base:               0x00100000  (GCC_CAMERA_AHB_CLK @ +0x26004 per gcc-pineapple)
//   - CAM_CC v2 base:         0x0ade0000  (size 0x20000; qcom,pineapple-camcc-v2)
//       * cam_cc_titan_top_gdsc:  0x0adf32bc (+0x132bc, POLL_CFG_GDSCR @ +0x132c0)
//       * cam_cc_cpas_ahb_cbcr:   0x0adf3220 (+0x13220 per SM8650 camcc-pineapple)
//       * cam_cc_core_ahb_cbcr:   0x0adf32d0 (+0x132d0 per SM8650 camcc-pineapple)
//   - CAM_CPAS:               0x0ac13000  (qcom,cam-cpas; requires cpas_ahb_clk + cpas_core_ahb_clk)
//   - CAM_CSIPHY0:            0x0ace4000
//
// Strictly opt-in (`cam-probe=1`, default OFF) and strictly READ-ONLY so normal macOS boots
// never touch unclocked/collapsed camera power domains or trigger Gunyah EL2 SErrors.
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLocks.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

namespace {

constexpr uint64_t kGccCamPage    = 0x00126000ULL;
constexpr uint32_t kGccCamAhbOff  = 0x004u;
constexpr uint64_t kCamCcPage13   = 0x0adf3000ULL; // 0x0ade0000 + 0x13000
constexpr uint32_t kCamCpasAhbOff = 0x220u;        // 0x0adf3220
constexpr uint32_t kCamGdscOff    = 0x2bcu;        // 0x0adf32bc
constexpr uint32_t kCamCfgGdscOff = 0x2c0u;        // 0x0adf32c0 (POLL_CFG_GDSCR)
constexpr uint32_t kCamCoreAhbOff = 0x2d0u;        // 0x0adf32d0
constexpr uint64_t kCamCpasPage   = 0x0ac13000ULL;

enum ProbeStatus : uint32_t {
    CAM_PROBE_DISABLED       = 0u,
    CAM_PROBE_GCC_AHB_OFF    = 1u,
    CAM_PROBE_GDSC_COLLAPSED = 2u,
    CAM_PROBE_MMIO_READABLE  = 3u,
};

IOLock *gLock = nullptr;
volatile int gInitOnce = 0;
volatile int gInited = 0;
ProbeStatus gStatus = CAM_PROBE_DISABLED;
uint32_t gGccAhb = 0u;
uint32_t gTitanGdsc = 0u;
uint32_t gTitanCfgGdsc = 0u;
uint32_t gCpasAhb = 0u;
uint32_t gCoreAhb = 0u;
uint32_t gCpasVer = 0u;

// Gunyah EL2 ISV=1 single-register 32-bit MMIO read helper.
__attribute__((noinline))
uint32_t mmioRd32(volatile uint32_t *base, uint32_t off) {
    uint32_t val = 0u;
    volatile uint32_t *addr = base + (off >> 2);
    __asm__ volatile("ldr %w0, [%1]" : "=r"(val) : "r"(addr) : "memory");
    return val;
}

bool readRegRo(uint64_t phys, uint32_t off, uint32_t *outVal) {
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, 4096u);
    if (!mem) return false;
    IOMemoryMap *m = mem->map(kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly);
    mem->release();
    if (!m) return false;
    volatile uint32_t *va = reinterpret_cast<volatile uint32_t *>(m->getVirtualAddress());
    if (!va) {
        m->release();
        return false;
    }
    const uint32_t v = mmioRd32(va, off);
    m->release();
    if (outVal) *outVal = v;
    return true;
}

static inline bool cbcrLive(uint32_t v) {
    return v != UINT32_MAX && (v & 1u) != 0u && !((v & (1u << 31)) && !(v & 2u));
}

} // namespace

extern "C" void tb321fu_cam_probe_init(void) {
    if (__atomic_exchange_n(&gInitOnce, 1, __ATOMIC_ACQ_REL)) return;
    gLock = IOLockAlloc();
    if (!gLock) return;

    unsigned opt = 0u;
    PE_parse_boot_argn("cam-probe", &opt, sizeof(opt));
    if (!opt) {
        __atomic_store_n(&gInited, 1, __ATOMIC_RELEASE);
        return;
    }

    ProbeStatus st = CAM_PROBE_GCC_AHB_OFF;
    uint32_t gccAhb = 0u, gdsc = 0u, cfgGdsc = 0u, cpasAhb = 0u, coreAhb = 0u, cpasVer = 0u;

    if (readRegRo(kGccCamPage, kGccCamAhbOff, &gccAhb) && cbcrLive(gccAhb)) {
        st = CAM_PROBE_GDSC_COLLAPSED;
        IODeviceMemory *ccMem = IODeviceMemory::withRange(kCamCcPage13, 4096u);
        IOMemoryMap *ccMap = ccMem ? ccMem->map(kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly) : nullptr;
        if (ccMem) ccMem->release();
        volatile uint32_t *ccVa = ccMap ? reinterpret_cast<volatile uint32_t *>(ccMap->getVirtualAddress()) : nullptr;
        if (ccVa) {
            gdsc    = mmioRd32(ccVa, kCamGdscOff);
            cfgGdsc = mmioRd32(ccVa, kCamCfgGdscOff);
            cpasAhb = mmioRd32(ccVa, kCamCpasAhbOff);
            coreAhb = mmioRd32(ccVa, kCamCoreAhbOff);
        }
        if (ccMap) ccMap->release();

        // Require POLL_CFG_GDSCR live ((cfg & (3<<15)) == (1<<16)), GDSCR PWR_ON (bit 31),
        // AND BOTH cpas_ahb_clk + core_ahb_clk unhalted before touching CAM_CPAS (0x0ac13000)!
        const bool gdscLive = (gdsc != UINT32_MAX) && (cfgGdsc != UINT32_MAX) &&
                              ((gdsc & (1u << 31)) != 0u) && ((cfgGdsc & (3u << 15)) == (1u << 16));
        if (gdscLive && cbcrLive(cpasAhb) && cbcrLive(coreAhb)) {
            if (readRegRo(kCamCpasPage, 0x000u, &cpasVer) && cpasVer != UINT32_MAX) {
                st = CAM_PROBE_MMIO_READABLE;
            }
        }
    }

    IOLockLock(gLock);
    gStatus = st;
    gGccAhb = gccAhb;
    gTitanGdsc = gdsc;
    gTitanCfgGdsc = cfgGdsc;
    gCpasAhb = cpasAhb;
    gCoreAhb = coreAhb;
    gCpasVer = cpasVer;
    IOLockUnlock(gLock);

    __atomic_store_n(&gInited, 1, __ATOMIC_RELEASE);
    printf("[TB321FU-CAM] ro-probe: status=%u gcc_ahb=0x%x gdsc=0x%x/0x%x cpas_ahb=0x%x core_ahb=0x%x cpas_ver=0x%x\n",
           static_cast<unsigned>(st), gccAhb, gdsc, cfgGdsc, cpasAhb, coreAhb, cpasVer);
}

extern "C" unsigned tb321fu_cam_report(char *out, size_t room) {
    if (!__atomic_load_n(&gInited, __ATOMIC_ACQUIRE) || !gLock || !out || room < 64u) return 0u;
    IOLockLock(gLock);
    const unsigned st = static_cast<unsigned>(gStatus);
    const uint32_t gccAhb = gGccAhb;
    const uint32_t gdsc = gTitanGdsc;
    const uint32_t cfgGdsc = gTitanCfgGdsc;
    const uint32_t cpasAhb = gCpasAhb;
    const uint32_t coreAhb = gCoreAhb;
    const uint32_t cpas = gCpasVer;
    IOLockUnlock(gLock);

    const int n = snprintf(out, room,
        "TB321FU cam: probe_st=%u gcc_ahb=0x%x gdsc=0x%x/0x%x cpas_ahb=0x%x core_ahb=0x%x cpas_ver=0x%x\n",
        st, gccAhb, gdsc, cfgGdsc, cpasAhb, coreAhb, cpas);
    if (n <= 0) return 0u;
    return (static_cast<size_t>(n) < room) ? static_cast<unsigned>(n) : static_cast<unsigned>(room - 1u);
}
