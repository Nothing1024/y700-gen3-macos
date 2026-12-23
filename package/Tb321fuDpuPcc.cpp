// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU (SM8650P / kirby) Hardware MDSS DPU 10.0 DSPP0..3 PCC v4.0 Night Shift Controller.
//
// Zero-overhead hardware color temperature (warmth 0..100%) applied directly in MDSS DPU
// DSPP0..3 PCC v4.0 registers (0x0ae55000 + 0x2000*i + 0x1700) and atomically flushed via
// CTL_0 (0x0ae1613c + 4*i, bit 4 = PCC, 0x0ae16018 bit 29 = DSPP flush).
//
// Safety invariants:
//   - Never touches MDSS DPU registers at boot until user explicitly sets warmth > 0.
//   - Verifies GCC DISP_AHB, DISPCC MDSS GDSC, DISPCC MDSS AHB CBCR, DISPCC MDSS MDP CBCR,
//     and !tb321fu_display_is_asleep() before any MDSS register write.
//   - Saves boot-time DSPP0..3 PCC state on first write and restores it verbatim when warmth -> 0
//     (tracking gDirty so a prior flush timeout can never strand the display tinted).
//   - Gunyah EL2 ISV=1 single-register ldr/str MMIO helpers only; IOLock-serialized.
//   - Kill-switch boot-arg: `dpu-pcc=0`.
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLocks.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "Tb321fuDpuPcc.h"

extern "C" {
bool tb321fu_display_is_asleep(void) __attribute__((weak_import));
}

namespace {

constexpr uint64_t kGccDispPhys = 0x00127000ULL;
constexpr uint64_t kDispCcPhys  = 0x0af00000ULL;
constexpr uint64_t kMdssPhys    = 0x0ae00000ULL;
constexpr uint32_t kMdssSize    = 0x00080000u;

constexpr uint32_t kDispCcMdpCbcrOff = 0x800cu;
constexpr uint32_t kDispCcAhbCbcrOff = 0x80a4u;
constexpr uint32_t kDispCcGdscCfgOff = 0x9004u;

constexpr uint32_t kCtl0FlushOff     = 0x16018u;
constexpr uint32_t kCtl0DsppFlush0   = 0x1613cu;
constexpr uint32_t kCtl0DsppFlushBit = (1u << 29);
constexpr uint32_t kDsppPccFlushBit  = (1u << 4);
constexpr unsigned kDsppCount        = 4u;

static inline uint32_t dsppPccOff(unsigned idx) {
    return 0x55000u + 0x2000u * idx + 0x1700u;
}

static inline bool cbcrLive(uint32_t v) {
    return v != UINT32_MAX && (v & 1u) != 0u && !((v & (1u << 31)) && !(v & 2u));
}

IOLock *gLock = nullptr;
IOMemoryMap *gGccMap = nullptr;
IOMemoryMap *gDispCcMap = nullptr;
IOMemoryMap *gMdssMap = nullptr;
volatile uint32_t *gGccVa = nullptr;
volatile uint32_t *gDispCcVa = nullptr;
volatile uint32_t *gMdssVa = nullptr;

volatile int gInitOnce = 0;
volatile int gInited = 0;
bool gEnabled = true;
bool gSaved = false;
bool gDirty = false;
uint32_t gOrigPcc[kDsppCount][34]{};
uint32_t gWarmthPct = 0u;
uint32_t gApplies = 0u;
uint32_t gTimeouts = 0u;
int32_t gLastErr = 0;

__attribute__((noinline))
uint32_t mmioRd32(volatile uint32_t *base, uint32_t off) {
    uint32_t val = 0u;
    volatile uint32_t *addr = base + (off >> 2);
    __asm__ volatile("ldr %w0, [%1]" : "=r"(val) : "r"(addr) : "memory");
    return val;
}

__attribute__((noinline))
void mmioWr32(volatile uint32_t *base, uint32_t off, uint32_t val) {
    volatile uint32_t *addr = base + (off >> 2);
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" :: "r"(val), "r"(addr) : "memory");
}

bool mapWindow(uint64_t phys, uint32_t size, bool writable, IOMemoryMap **outMap, volatile uint32_t **outVa) {
    if (*outVa) return true;
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, size);
    if (!mem) return false;
    const IOOptionBits opts = kIOMapAnywhere | kIOMapInhibitCache | (writable ? 0u : kIOMapReadOnly);
    IOMemoryMap *m = mem->map(opts);
    mem->release();
    if (!m) return false;
    volatile uint32_t *va = reinterpret_cast<volatile uint32_t *>(m->getVirtualAddress());
    if (!va) {
        m->release();
        return false;
    }
    *outMap = m;
    *outVa = va;
    return true;
}

bool displayBusLive() {
    if (!gGccVa || !gDispCcVa || !gMdssVa) return false;
    if (&tb321fu_display_is_asleep && tb321fu_display_is_asleep()) return false;
    const uint32_t ahb = mmioRd32(gGccVa, 0x04u);
    if (!cbcrLive(ahb)) return false;
    const uint32_t gdsc = mmioRd32(gDispCcVa, kDispCcGdscCfgOff);
    if (gdsc == UINT32_MAX || (gdsc & (3u << 15)) != (1u << 16)) return false;
    if (!cbcrLive(mmioRd32(gDispCcVa, kDispCcAhbCbcrOff))) return false;
    if (!cbcrLive(mmioRd32(gDispCcVa, kDispCcMdpCbcrOff))) return false;
    return true;
}

bool waitFlushIdle() {
    for (unsigned i = 0u; i < 55u; ++i) {
        if ((mmioRd32(gMdssVa, kCtl0FlushOff) & kCtl0DsppFlushBit) == 0u) return true;
        IOSleep(1);
    }
    gTimeouts++;
    return false;
}

void saveOriginalPcc() {
    if (gSaved) return;
    for (unsigned i = 0u; i < kDsppCount; ++i) {
        const uint32_t base = dsppPccOff(i);
        for (unsigned n = 0u; n < 34u; ++n) {
            gOrigPcc[i][n] = mmioRd32(gMdssVa, base + 4u * n);
        }
    }
    gSaved = true;
}

} // namespace

extern "C" void tb321fu_dpu_pcc_init(void) {
    if (__atomic_exchange_n(&gInitOnce, 1, __ATOMIC_ACQ_REL)) return;
    gLock = IOLockAlloc();
    if (!gLock) return;
    unsigned opt = 1u;
    PE_parse_boot_argn("dpu-pcc", &opt, sizeof(opt));
    gEnabled = (opt != 0u);
    __atomic_store_n(&gInited, 1, __ATOMIC_RELEASE);
}

extern "C" int tb321fu_dpu_pcc_set_warmth(uint32_t pct) {
    if (pct > 100u) return -1;
    if (!__atomic_load_n(&gInited, __ATOMIC_ACQUIRE) || !gLock) return -2;

    IOLockLock(gLock);
    if (!gEnabled) {
        gLastErr = 1;
        IOLockUnlock(gLock);
        return -3;
    }
    if (!gDirty && pct == gWarmthPct && (pct == 0u || gSaved)) {
        IOLockUnlock(gLock);
        return 0;
    }

    if (!mapWindow(kGccDispPhys, 0x1000u, false, &gGccMap, &gGccVa) ||
        !mapWindow(kDispCcPhys, 0x10000u, false, &gDispCcMap, &gDispCcVa) ||
        !mapWindow(kMdssPhys, kMdssSize, true, &gMdssMap, &gMdssVa)) {
        gLastErr = -10;
        IOLockUnlock(gLock);
        return -10;
    }

    if (!displayBusLive()) {
        gLastErr = -11;
        IOLockUnlock(gLock);
        return -11;
    }

    if (!waitFlushIdle()) {
        gLastErr = -12;
        IOLockUnlock(gLock);
        return -12;
    }

    saveOriginalPcc();
    const tb_disp_sensors::PccDiag pcc = tb_disp_sensors::computeNightShiftPcc(pct);

    for (unsigned i = 0u; i < kDsppCount; ++i) {
        const uint32_t base = dsppPccOff(i);
        if (pcc.enabled) {
            for (unsigned n = 1u; n < 34u; ++n) {
                mmioWr32(gMdssVa, base + 4u * n, 0u);
            }
            mmioWr32(gMdssVa, base + 4u + 1u * 12u + 0u * 4u, pcc.r);
            mmioWr32(gMdssVa, base + 4u + 2u * 12u + 1u * 4u, pcc.g);
            mmioWr32(gMdssVa, base + 4u + 3u * 12u + 2u * 4u, pcc.b);
            mmioWr32(gMdssVa, base, 1u);
        } else {
            for (unsigned n = 1u; n < 34u; ++n) {
                mmioWr32(gMdssVa, base + 4u * n, gOrigPcc[i][n]);
            }
            mmioWr32(gMdssVa, base, gOrigPcc[i][0]);
        }
    }

    for (unsigned i = 0u; i < kDsppCount; ++i) {
        mmioWr32(gMdssVa, kCtl0DsppFlush0 + 4u * i, kDsppPccFlushBit);
    }
    mmioWr32(gMdssVa, kCtl0FlushOff, kCtl0DsppFlushBit);

    const bool ok = waitFlushIdle();
    if (ok) {
        gWarmthPct = pct;
        gDirty = false;
        gApplies++;
        gLastErr = 0;
    } else {
        gDirty = true;
        gLastErr = -13;
    }
    IOLockUnlock(gLock);
    return ok ? 0 : -13;
}

extern "C" uint32_t tb321fu_dpu_pcc_get_warmth(void) {
    if (!__atomic_load_n(&gInited, __ATOMIC_ACQUIRE) || !gLock) return 0u;
    IOLockLock(gLock);
    const uint32_t w = gWarmthPct;
    IOLockUnlock(gLock);
    return w;
}

extern "C" unsigned tb321fu_dpu_pcc_report(char *out, size_t room) {
    if (!__atomic_load_n(&gInited, __ATOMIC_ACQUIRE) || !gLock || !out || room < 64u) return 0u;
    IOLockLock(gLock);
    const uint32_t w = gWarmthPct;
    const uint32_t app = gApplies;
    const uint32_t tmo = gTimeouts;
    const int32_t err = gLastErr;
    const bool sav = gSaved;
    const bool dirty = gDirty;
    IOLockUnlock(gLock);

    const tb_disp_sensors::PccDiag pcc = tb_disp_sensors::computeNightShiftPcc(w);
    const int n = snprintf(out, room,
        "TB321FU dpu-pcc: en=%u warmth=%u%% rgb=(0x%x,0x%x,0x%x) saved=%u dirty=%u applies=%u timeouts=%u err=%d\n",
        gEnabled ? 1u : 0u, w, pcc.r, pcc.g, pcc.b, sav ? 1u : 0u, dirty ? 1u : 0u, app, tmo, err);
    if (n <= 0) return 0u;
    return (static_cast<size_t>(n) < room) ? static_cast<unsigned>(n) : static_cast<unsigned>(room - 1u);
}
