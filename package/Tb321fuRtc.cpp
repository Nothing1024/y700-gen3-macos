// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU (SM8650P) PMK8550 Hardware RTC Driver (strictly Read-Only SPMI v7 Observer).
//
// Verified hardware bases from live HA24ZP0J live.dts & Tb321fuButtons.cpp:
//   - SPMI PMIC Arbiter v7: core=0x0c400000 (APID map @ +0x2000), cnfg=0x0c42d000, obsrvr=0x0c440000 (stride 0x20, EE=0)
//   - PMK8550 rtc@6100 (PPID 0x061): reg 0x46 RTC_EN (bit 7), reg 0x48..0x4b 32-bit LE hardware seconds.
//
// Zero writes to PMIC SDAM/RTC registers (protects Android PMIC state). Uses IOLock (never blocks under spinlock),
// probes/maps once outside lock in tb321fu_rtc_init(), and exposes read-only kern.tb321fu.rtc_seconds +
// kern.tb321fu.rtc_offset for persisted wall-clock synchronization.
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <libkern/libkern.h>
#include <stdint.h>
#include "Tb321fuPowerProto.h"

extern "C" {
void armdt_platform_clock_register(int (*read)(uint64_t *seconds), void (*set)(uint64_t seconds));
}

using namespace tb321fupower;

namespace {

constexpr uint64_t kSpmiCorePhys   = 0x0c400000ULL;
constexpr uint64_t kSpmiCnfgPhys   = 0x0c42d000ULL;
constexpr uint64_t kSpmiObsPhys    = 0x0c440000ULL;
constexpr uint32_t kVerV7Min       = 0x70000000u;
constexpr uint32_t kVerV8Min       = 0x80000000u;
constexpr uint32_t kFeaturesOff    = 0x04u;
constexpr uint32_t kApidMask       = 0x7ffu;
constexpr uint32_t kApidMapOff     = 0x2000u;
constexpr uint32_t kObsStrideV7    = 0x20u;
constexpr uint32_t kOpExtReadl     = 1u;
constexpr uint32_t kStatusDone     = 1u << 0;
constexpr uint32_t kStatusErrMask  = 0x0eu;

// Gunyah EL2 ISV=1 compliant non-writeback 32-bit MMIO helpers.
__attribute__((noinline))
uint32_t mmioRd32(volatile uint8_t *base, uint32_t off) {
    uint32_t val = 0;
    volatile uint8_t *addr = base + off;
    __asm__ volatile("ldr %w0, [%1]\n\tdsb ld" : "=r"(val) : "r"(addr) : "memory");
    return val;
}

__attribute__((noinline))
void mmioWr32(volatile uint8_t *base, uint32_t off, uint32_t val) {
    volatile uint8_t *addr = base + off;
    __asm__ volatile("dsb st\n\tstr %w0, [%1]\n\tdsb sy" :: "r"(val), "r"(addr) : "memory");
}

IOMemoryMap *mapMmio(uint64_t phys, uint64_t size, volatile uint8_t **outVa, bool readOnly) {
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, size);
    if (!mem) return nullptr;
    IOOptionBits opts = kIOMapAnywhere | kIOMapInhibitCache | (readOnly ? kIOMapReadOnly : 0u);
    IOMemoryMap *m = mem->map(opts);
    mem->release();
    if (!m || !m->getVirtualAddress()) {
        OSSafeReleaseNULL(m);
        return nullptr;
    }
    *outVa = reinterpret_cast<volatile uint8_t *>(m->getVirtualAddress());
    return m;
}

struct RtcState {
    IOLock *lock;
    bool ready;
    uint32_t spmiVer;
    int32_t rtcApid;
    IOMemoryMap *obsMap;
    volatile uint8_t *obsVa;
    int64_t wallOffsetSec;
    bool offsetValid;
    uint32_t readOk;
    uint32_t readMiss;
    uint32_t setCount;
    uint32_t lastRtcSec;
    uint64_t lastWallSec;
};

static RtcState gRtc = {};

__attribute__((noinline))
int obsRead(volatile uint8_t *obsVa, uint8_t regAddr, uint8_t byteCount, uint32_t *outVal) {
    if (!obsVa || !outVal || byteCount == 0u || byteCount > 4u) return -1;
    const uint32_t cmd = (kOpExtReadl << 27) | (static_cast<uint32_t>(regAddr) << 4) | (byteCount - 1u);
    mmioWr32(obsVa, 0x00u, cmd);
    for (uint32_t i = 0u; i < 20000u; ++i) {
        const uint32_t st = mmioRd32(obsVa, 0x08u);
        if (st & kStatusDone) {
            if (st & kStatusErrMask) return -3;
            uint32_t raw = mmioRd32(obsVa, 0x18u);
            if (byteCount < 4u) raw &= (1u << (byteCount * 8u)) - 1u;
            *outVal = raw;
            return 0;
        }
    }
    return -4;
}

__attribute__((noinline))
int readRtcSecLocked(uint32_t *outSec) {
    if (!gRtc.obsVa) return -1;
    uint32_t ctrl32 = 0u;
    int rc = obsRead(gRtc.obsVa, kPmkRtcRegCtrl, 1u, &ctrl32);
    if (rc != 0) return rc;
    if ((ctrl32 & kPmkRtcCtrlEn) == 0u) return -5;

    uint32_t s0 = 0u, s1 = 0u;
    for (unsigned tries = 0u; tries < 4u; ++tries) {
        rc = obsRead(gRtc.obsVa, kPmkRtcRegData, 4u, &s0);
        if (rc != 0) return rc;
        rc = obsRead(gRtc.obsVa, kPmkRtcRegData, 4u, &s1);
        if (rc != 0) return rc;
        if (rtcDualReadStable(s0, s1)) {
            *outSec = s1;
            return 0;
        }
    }
    return -6;
}

__attribute__((noinline))
void probeOnceUnlocked() {
    volatile uint8_t *core = nullptr, *cnfg = nullptr;
    IOMemoryMap *mCore = mapMmio(kSpmiCorePhys, 0x3000u, &core, true);
    IOMemoryMap *mCnfg = mapMmio(kSpmiCnfgPhys, 0x4000u, &cnfg, true);
    if (!mCore) {
        OSSafeReleaseNULL(mCnfg);
        return;
    }

    const uint32_t ver = mmioRd32(core, 0x0000u);
    gRtc.spmiVer = ver;
    gRtc.rtcApid = -1;
    const uint32_t apids = mmioRd32(core, kFeaturesOff) & kApidMask;
    if (ver >= kVerV7Min && ver < kVerV8Min && apids > 0u && apids <= 1024u) {
        for (uint32_t i = 0u; i < apids; ++i) {
            const uint32_t entry = mmioRd32(core, kApidMapOff + i * 4u);
            if (entry == 0u || ((entry >> 8) & 0xfffu) != kPmkRtcPpid) continue;
            const uint32_t ee = mCnfg ? (mmioRd32(cnfg, i * 4u) & 7u) : 0u;
            if (gRtc.rtcApid < 0 || ee == 0u) {
                gRtc.rtcApid = static_cast<int32_t>(i);
                if (ee == 0u) break;
            }
        }
    }
    OSSafeReleaseNULL(mCore);
    OSSafeReleaseNULL(mCnfg);

    if (gRtc.rtcApid >= 0) {
        const uint64_t exactPa = kSpmiObsPhys + static_cast<uint64_t>(gRtc.rtcApid) * kObsStrideV7;
        const uint64_t pagePa = exactPa & ~0xfffULL;
        const uint32_t pageOff = static_cast<uint32_t>(exactPa & 0xfffULL);
        volatile uint8_t *pageVa = nullptr;
        gRtc.obsMap = mapMmio(pagePa, 0x1000u, &pageVa, false);
        if (gRtc.obsMap && pageVa) {
            gRtc.obsVa = pageVa + pageOff;
            gRtc.ready = true;
        }
    }
}

int rtcClockRead(uint64_t *seconds) {
    if (!seconds || !gRtc.lock || !gRtc.ready) return -1;
    IOLockLock(gRtc.lock);
    uint32_t rtcSec = 0u;
    if (readRtcSecLocked(&rtcSec) == 0) {
        gRtc.lastRtcSec = rtcSec;
        uint64_t wall = 0ULL;
        if ((gRtc.offsetValid && rtcComputeWall(rtcSec, gRtc.wallOffsetSec, &wall)) ||
            rtcComputeWall(rtcSec, 0, &wall)) {
            gRtc.lastWallSec = wall;
            ++gRtc.readOk;
            *seconds = wall;
            IOLockUnlock(gRtc.lock);
            return 0;
        }
    }
    ++gRtc.readMiss;
    IOLockUnlock(gRtc.lock);
    return -1;
}

void rtcClockSet(uint64_t seconds) {
    if (!gRtc.lock || !gRtc.ready) return;
    IOLockLock(gRtc.lock);
    uint32_t rtcSec = 0u;
    int64_t off = 0;
    if (readRtcSecLocked(&rtcSec) == 0 && rtcComputeOffset(rtcSec, seconds, &off)) {
        gRtc.lastRtcSec = rtcSec;
        gRtc.wallOffsetSec = off;
        gRtc.offsetValid = true;
        gRtc.lastWallSec = seconds;
        ++gRtc.setCount;
    }
    IOLockUnlock(gRtc.lock);
}

}  // namespace

extern "C" void tb321fu_rtc_init(void) {
    static volatile int inited = 0;
    if (__atomic_exchange_n(&inited, 1, __ATOMIC_ACQ_REL)) return;
    gRtc.lock = IOLockAlloc();
    if (!gRtc.lock) return;
    probeOnceUnlocked();
    if (gRtc.ready) {
        armdt_platform_clock_register(rtcClockRead, rtcClockSet);
        uint32_t sec = 0;
        IOLockLock(gRtc.lock);
        if (readRtcSecLocked(&sec) == 0) gRtc.lastRtcSec = sec;
        IOLockUnlock(gRtc.lock);
    }
}

extern "C" void tb321fu_rtc_set_offset(int64_t offsetSec) {
    if (!gRtc.lock) return;
    IOLockLock(gRtc.lock);
    gRtc.wallOffsetSec = offsetSec;
    gRtc.offsetValid = true;
    IOLockUnlock(gRtc.lock);
}

extern "C" int64_t tb321fu_rtc_get_offset(void) {
    if (!gRtc.lock) return 0;
    IOLockLock(gRtc.lock);
    const int64_t v = gRtc.offsetValid ? gRtc.wallOffsetSec : 0;
    IOLockUnlock(gRtc.lock);
    return v;
}

extern "C" uint32_t tb321fu_rtc_get_seconds(void) {
    if (!gRtc.lock || !gRtc.ready) return 0u;
    IOLockLock(gRtc.lock);
    uint32_t sec = 0u;
    if (readRtcSecLocked(&sec) == 0) {
        gRtc.lastRtcSec = sec;
    } else {
        sec = gRtc.lastRtcSec;
    }
    IOLockUnlock(gRtc.lock);
    return sec;
}

extern "C" unsigned tb321fu_rtc_perf_report(char *out, size_t cap) {
    if (!out || cap == 0 || !gRtc.lock) return 0;
    IOLockLock(gRtc.lock);
    const RtcState snap = gRtc;
    IOLockUnlock(gRtc.lock);
    const int n = snprintf(out, cap,
        "TB321FU rtc: ver=0x%x apid=%d ro=1 rtc_s=%u off_v=%u off=%lld wall=%llu ok=%u miss=%u set=%u\n",
        snap.spmiVer, snap.rtcApid, snap.lastRtcSec, snap.offsetValid ? 1u : 0u,
        static_cast<long long>(snap.offsetValid ? snap.wallOffsetSec : 0),
        static_cast<unsigned long long>(snap.lastWallSec),
        snap.readOk, snap.readMiss, snap.setCount);
    if (n <= 0) return 0;
    return static_cast<size_t>(n) >= cap ? static_cast<unsigned>(cap - 1u) : static_cast<unsigned>(n);
}
