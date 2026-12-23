// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU (SM8650P / kirby) DisplayPort Alt-Mode Controller Probe & 2-Stage Hot-Unplug Guard.
//
// Safely probes SM8650P DP 1.4 controller (0x0af54000) ONLY when GCC DISP_AHB, DISPCC MDSS GDSC,
// DISPCC MDSS AHB CBCR, and DISPCC DPTX0 AUX CBCR are confirmed live and boot-arg `dp-altmode=1`
// is set. Coordinates with Tb321fuDualC via monotonic notification sequence numbers so DP Alt-Mode
// exclusively binds to Port A (fsa4480@43 -> sde_dp) and enforces the 2-stage hot-unplug SMMU
// fault guard before unmapping external display surfaces.
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "Tb321fuDpAltMode.h"

namespace {

IOLock *gLock = nullptr;
tb_dp::HotUnplugGuard gGuard{};
volatile int gInitOnce = 0;
volatile int gInited = 0;
bool gEnabled = false;
bool gBusLive = false;
uint32_t gDpHwVersion = 0u;
uint32_t gDpHpdRaw = 0u;
uint32_t gPortAAllowed = 0u;
uint32_t gLastNotifySeq = 0u;

// Gunyah EL2 ISV=1 single-register 32-bit MMIO helper.
__attribute__((noinline))
uint32_t mmioRd32(volatile uint32_t *base, uint32_t off) {
    uint32_t val = 0u;
    volatile uint32_t *addr = base + (off >> 2);
    __asm__ volatile("ldr %w0, [%1]" : "=r"(val) : "r"(addr) : "memory");
    return val;
}

uint64_t nowMs() {
    uint64_t ns = 0u;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

bool readSingleRegRo(uint64_t phys, uint32_t off, uint32_t *outVal) {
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

static inline bool cbcrEnabledLive(uint32_t v) {
    return v != UINT32_MAX && (v & 1u) != 0u && !((v & (1u << 31)) && !(v & 2u));
}

bool dispBusAndDpAuxLive() {
    uint32_t ahb = 0u, gdsc = 0u, mdssAhb = 0u, dpAuxCbcr = 0u;
    if (!readSingleRegRo(tb_dp::kGccDispPhys, 0x04u, &ahb) || !cbcrEnabledLive(ahb)) return false;
    if (!readSingleRegRo(tb_dp::kDispCcPhys + 0x9000u, 0x04u, &gdsc)) return false;
    if (gdsc == UINT32_MAX || (gdsc & (3u << 15)) != (1u << 16)) return false;
    // Verify BOTH DISPCC_MDSS_AHB_CBCR (0x80a4) and DISPCC_MDSS_DPTX0_AUX_CBCR (0x8058) are enabled & unhalted!
    if (!readSingleRegRo(tb_dp::kDispCcPhys + 0x8000u, 0xa4u, &mdssAhb) || !cbcrEnabledLive(mdssAhb)) return false;
    if (!readSingleRegRo(tb_dp::kDispCcPhys + 0x8000u, 0x58u, &dpAuxCbcr) || !cbcrEnabledLive(dpAuxCbcr)) return false;
    return true;
}

} // namespace

extern "C" void tb321fu_dp_init(void) {
    if (__atomic_exchange_n(&gInitOnce, 1, __ATOMIC_ACQ_REL)) return;
    gLock = IOLockAlloc();
    if (!gLock) return;

    unsigned opt = 0u;
    PE_parse_boot_argn("dp-altmode", &opt, sizeof(opt));
    gEnabled = (opt != 0u);

    IOLockLock(gLock);
    tb_dp::guardInit(gGuard);
    IOLockUnlock(gLock);

    if (gEnabled && dispBusAndDpAuxLive()) {
        gBusLive = true;
        (void)readSingleRegRo(tb_dp::kDpAhbPhys, tb_dp::kDpRegHwVersion, &gDpHwVersion);
        (void)readSingleRegRo(tb_dp::kDpAhbPhys, 0x200u + tb_dp::kDpRegHpdStatus, &gDpHpdRaw);
    }

    __atomic_store_n(&gInited, 1, __ATOMIC_RELEASE);
    printf("[TB321FU-DP] init: enabled=%u bus_live=%u hw_ver=0x%x hpd=0x%x\n",
           gEnabled ? 1u : 0u, gBusLive ? 1u : 0u, gDpHwVersion, gDpHpdRaw);
}

extern "C" void tb321fu_dp_notify_port_a(bool dpAllowed, uint32_t seq) {
    if (!__atomic_load_n(&gInited, __ATOMIC_ACQUIRE) || !gLock) return;
    const uint64_t t = nowMs();
    IOLockLock(gLock);
    // Reject stale/out-of-order concurrent notifications from Tb321fuDualC.
    if (seq != 0u && static_cast<int32_t>(seq - gLastNotifySeq) <= 0) {
        IOLockUnlock(gLock);
        return;
    }
    if (seq != 0u) gLastNotifySeq = seq;
    gPortAAllowed = dpAllowed ? 1u : 0u;
    if (dpAllowed) {
        (void)tb_dp::guardOnHpdPlug(gGuard);
    } else {
        // Stage 1 only: transition ACTIVE -> QUIESCING; NEVER bypass Stage 1 -> Stage 2 drain!
        // The external display/SMMU owner must observe DMA drain (or kMaxQuiesceWaitMs) via
        // tb321fu_dp_poll_quiesce() and then call tb321fu_dp_begin_smmu_unmap().
        (void)tb_dp::guardOnHpdDrop(gGuard, t);
    }
    IOLockUnlock(gLock);
}

extern "C" bool tb321fu_dp_poll_quiesce(bool dmaIdle) {
    if (!__atomic_load_n(&gInited, __ATOMIC_ACQUIRE) || !gLock) return true;
    const uint64_t t = nowMs();
    IOLockLock(gLock);
    const bool ready = tb_dp::guardPollQuiesce(gGuard, dmaIdle, t);
    IOLockUnlock(gLock);
    return ready;
}

// Pure non-mutating query: safe to poll without altering state or counters.
extern "C" bool tb321fu_dp_smmu_unmap_allowed(void) {
    if (!__atomic_load_n(&gInited, __ATOMIC_ACQUIRE) || !gLock) return true;
    IOLockLock(gLock);
    const bool ok = tb_dp::guardIsSmmuUnmapSafe(gGuard);
    IOLockUnlock(gLock);
    return ok;
}

// Mutating Stage-2 gate: called by the SMMU owner immediately before unmapping external pages.
extern "C" bool tb321fu_dp_begin_smmu_unmap(void) {
    if (!__atomic_load_n(&gInited, __ATOMIC_ACQUIRE) || !gLock) return true;
    IOLockLock(gLock);
    const bool ok = tb_dp::guardTryBeginSmmuUnmap(gGuard);
    IOLockUnlock(gLock);
    return ok;
}

extern "C" unsigned tb321fu_dp_report(char *out, size_t room) {
    if (!__atomic_load_n(&gInited, __ATOMIC_ACQUIRE) || !gLock || !out || room < 64u) return 0u;
    IOLockLock(gLock);
    const tb_dp::HotUnplugGuard snap = gGuard;
    const uint32_t portA = gPortAAllowed;
    IOLockUnlock(gLock);

    const int n = snprintf(out, room,
        "TB321FU dp: en=%u bus=%u hw_ver=0x%x hpd=0x%x portA=%u phase=%u "
        "plugs=%u drops=%u drains=%u timeouts=%u blocked=%u\n",
        gEnabled ? 1u : 0u, gBusLive ? 1u : 0u, gDpHwVersion, gDpHpdRaw, portA,
        static_cast<unsigned>(snap.phase), snap.hpdConnects, snap.hpdDrops,
        snap.quiesceCleanDrains, snap.quiesceTimeouts, snap.prematureUnmapBlocked);
    if (n <= 0) return 0u;
    return (static_cast<size_t>(n) < room) ? static_cast<unsigned>(n) : static_cast<unsigned>(room - 1u);
}
