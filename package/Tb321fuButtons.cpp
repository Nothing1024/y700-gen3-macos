// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU hardware buttons (Power, VolDown via PMK8550 PON ppid 0x013; VolUp via PM8550 GPIO6 ppid 0x18d)
// over SM8650 SPMI PMIC Arbiter v7 + PDC pin 1 -> GIC SPI 481 (INTID 513). Active when buttons=1.
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include "Tb321fuTouchBoard.h"

extern "C" int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *) __attribute__((weak_import));
extern "C" bool tb321fu_display_is_asleep(void) __attribute__((weak_import));
extern "C" int tb321fu_display_set_sleep(bool asleep) __attribute__((weak_import));
extern "C" {
// [0] stage (1 mapped, 2 configured, 3 armed, <0 failed), [1] irqs, [2] reports, [3] pressed mask,
// [4] PON APID, [5] GPIO6 APID, [6] other APIDs cleared, [7] PDC ver, [8] last error, [9] spurious irqs
volatile int32_t native_buttons_stats[10];
}

namespace {
// SPMI PMIC Arbiter v7 constants (verified from TB321FU live.dts spmi@c400000)
constexpr uint64_t kCore   = 0x0c400000ULL;
constexpr uint64_t kCnfg   = 0x0c42d000ULL;
constexpr uint64_t kObsrvr = 0x0c440000ULL;
constexpr uint64_t kIntr   = 0x0c4c0000ULL;
constexpr uint64_t kChnls  = 0x0c500000ULL;

constexpr uint32_t kVerV7Min = 0x70000000u, kVerV8Min = 0x80000000u;
constexpr uint32_t kFeatures = 0x04u, kApidMask = 0x7ffu;
constexpr uint32_t kApidMap  = 0x2000u, kCnfgOwner = 0x00u;
constexpr uint32_t kObsApidStride = 0x20u, kChnlApidStride = 0x1000u;
constexpr uint32_t kCmd = 0x00u, kStatus = 0x08u, kWdata0 = 0x10u, kRdata0 = 0x18u;
constexpr uint32_t kAccEnable = 0x100u, kIrqStatus = 0x104u, kIrqClear = 0x108u;

constexpr uint32_t kPonPpid = 0x013u, kGpioPpid = 0x18du;
constexpr uint8_t  kPowerBit = 1u << 7, kResinBit = 1u << 6, kGpioBit = 1u << 0;
constexpr uint8_t  kRtSts = 0x10u, kSetType = 0x11u, kPolHigh = 0x12u, kPolLow = 0x13u, kLatchedClr = 0x14u, kEnSet = 0x15u;
constexpr uint32_t kPdcPin = 1u, kGicSpi = 481u, kIntid = 32u + kGicSpi;

// Report 2 bits in NativeHidInput: bit 1 Power, bit 2 Volume+, bit 3 Volume-
constexpr uint32_t kReportPower = 1u << 1, kReportVolUp = 1u << 2, kReportVolDown = 1u << 3;

struct Window { IOMemoryMap *map; volatile uint32_t *va; };
Window gCore, gCnfg, gObs, gChn, gIntr, gPdc, gApssCfg;
uint32_t gApids = 0, gPdcVer = 0;
int gPon = -1, gGpio = -1;
volatile uint32_t gEvents = 0;
void (*volatile gSink)(void *, uint32_t) = nullptr;
void *volatile gSinkCtx = nullptr;

bool mapWindow(Window &w, uint64_t base, uint64_t size) {
    IODeviceMemory *m = IODeviceMemory::withRange(base, size);
    w.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (m) m->release();
    w.va = w.map ? reinterpret_cast<volatile uint32_t *>(w.map->getVirtualAddress()) : nullptr;
    return w.va != nullptr;
}

volatile uint32_t *apidReg(int apid, uint32_t reg) {
    return gChn.va + (kChnlApidStride * static_cast<uint32_t>(apid) + reg) / 4u;
}

int spmiWait(volatile uint32_t *ch) {
    for (unsigned n = 0; n < 100000u; ++n) {
        uint32_t s = ch[kStatus / 4u];
        if (s & 1u) return (s & 0xeu) ? 2 : 0;
    }
    return 1;
}

int spmiRead8(int apid, uint8_t addr, uint8_t *val) {
    volatile uint32_t *ch = gObs.va + (kObsApidStride * static_cast<uint32_t>(apid)) / 4u;  // EE 0
    ch[kCmd / 4u] = (1u << 27) | (static_cast<uint32_t>(addr) << 4);
    int rc = spmiWait(ch);
    if (rc) return rc;
    *val = static_cast<uint8_t>(ch[kRdata0 / 4u]);
    return 0;
}

int spmiWrite8(int apid, uint8_t addr, uint8_t val) {
    volatile uint32_t *ch = gChn.va + (kChnlApidStride * static_cast<uint32_t>(apid)) / 4u;
    ch[kWdata0 / 4u] = val;
    ch[kCmd / 4u] = (0u << 27) | (static_cast<uint32_t>(addr) << 4);
    return spmiWait(ch);
}

void fail(int step, int err) {
    native_buttons_stats[8] = err;
    native_buttons_stats[0] = -step;
    printf("[TB321FU-BTN] fail step=%d err=%d pon=%d volup=%d pdc=0x%x\n",
           step, err, gPon, gGpio, gPdcVer);
}

int findApid(uint32_t ppid) {
    int found = -1;
    for (uint32_t i = 0; i < gApids; ++i) {
        uint32_t map = gCore.va[(kApidMap + 4u * i) / 4u];
        if (!map || ((map >> 8) & 0xfffu) != ppid) continue;
        const bool irqOwner = ((map >> 24) & 1u) != 0;
        if (irqOwner && (gCnfg.va[(kCnfgOwner + 4u * i) / 4u] & 7u) == 0u) found = static_cast<int>(i);
    }
    return found;
}

int armPeripheral(int apid, uint8_t bits) {
    for (unsigned attempt = 0; ; ++attempt) {
        uint8_t type = 0, high = 0, low = 0;
        int rc = spmiRead8(apid, kSetType, &type);
        unsigned step = 1;
        if (!rc) { step = 2; rc = spmiRead8(apid, kPolHigh, &high); }
        if (!rc) { step = 3; rc = spmiRead8(apid, kPolLow, &low); }
        if (!rc) { step = 4; rc = spmiWrite8(apid, kSetType, type | bits); }
        if (!rc) { step = 5; rc = spmiWrite8(apid, kPolHigh, high | bits); }
        if (!rc) { step = 6; rc = spmiWrite8(apid, kPolLow, low | bits); }
        if (!rc) { step = 7; rc = spmiWrite8(apid, kLatchedClr, bits); }
        if (!rc) { step = 8; rc = spmiWrite8(apid, kEnSet, bits); }
        if (!rc) { *apidReg(apid, kAccEnable) = 1u; __asm__ volatile("dsb sy" ::: "memory"); return 0; }
        if (attempt == 3u) return static_cast<int>((step << 2) | static_cast<unsigned>(rc));
        IOSleep(25);
    }
}

void buttonsIrq(void *) {
    bool ours = false;
    for (uint32_t word = 0; word * 32u < gApids; ++word) {
        uint32_t pending = gIntr.va[word];
        while (pending) {
            const int apid = static_cast<int>(word * 32u + static_cast<uint32_t>(__builtin_ctz(pending)));
            pending &= pending - 1u;
            if (apid != gPon && apid != gGpio) {
                *apidReg(apid, kIrqClear) = 0xffu;
                native_buttons_stats[6] = native_buttons_stats[6] + 1;
                continue;
            }
            const uint32_t st = *apidReg(apid, kIrqStatus);
            *apidReg(apid, kIrqClear) = st;
            if (st) (void)spmiWrite8(apid, kLatchedClr, static_cast<uint8_t>(st));
            ours = true;
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    static uint32_t idle = 0;
    if (!ours) {
        native_buttons_stats[9] = native_buttons_stats[9] + 1;
        if (++idle >= 1000u) {
            if (gPdcVer >= 0x30200u) gPdc.va[TB_PDC_IRQ_CFG(kPdcPin) / 4u] = TB_PDC_LEVEL_HIGH;
            else gPdc.va[TB_PDC_ENABLE_BANK(kPdcPin) / 4u] &= ~(1u << (kPdcPin % 32u));
            __asm__ volatile("dsb sy" ::: "memory");
            native_buttons_stats[0] = -9;
        }
        return;
    }
    idle = 0;
    native_buttons_stats[1] = native_buttons_stats[1] + 1;
    __atomic_fetch_add(&gEvents, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&gEvents);
}

uint32_t readPressed() {
    uint8_t pon = 0, gpio = 0xffu;
    uint32_t mask = 0;
    if (!spmiRead8(gPon, kRtSts, &pon)) {
        if (pon & kPowerBit) mask |= kReportPower;
        if (pon & kResinBit) mask |= kReportVolDown;
    }
    if (gGpio >= 0 && !spmiRead8(gGpio, kRtSts, &gpio) && !(gpio & kGpioBit)) {
        mask |= kReportVolUp;
    }
    return mask;
}

bool setup() {
    if (!mapWindow(gCore, kCore, 0x3000) || !mapWindow(gCnfg, kCnfg, 0x4000) ||
        !mapWindow(gIntr, kIntr, 0x1000) || !mapWindow(gPdc, TB_PDC_BASE, TB_PDC_SIZE) ||
        !mapWindow(gApssCfg, TB_APSS_SPI_CFG_BASE, TB_APSS_SPI_CFG_SIZE)) {
        fail(1, -12); return false;
    }
    const uint32_t ver = gCore.va[0];
    gApids = gCore.va[kFeatures / 4u] & kApidMask;
    if (ver < kVerV7Min || ver >= kVerV8Min || !gApids || gApids > 1024u) {
        fail(2, static_cast<int>(ver)); return false;
    }
    if (!mapWindow(gObs, kObsrvr, ((uint64_t)kObsApidStride * gApids + 0xfffULL) & ~0xfffULL) ||
        !mapWindow(gChn, kChnls, (uint64_t)kChnlApidStride * gApids)) {
        fail(3, -12); return false;
    }
    gPon = findApid(kPonPpid);
    gGpio = findApid(kGpioPpid);
    native_buttons_stats[4] = gPon;
    native_buttons_stats[5] = gGpio;
    if (gPon < 0) { fail(4, -2); return false; }

    int rc = armPeripheral(gPon, kPowerBit | kResinBit);
    if (!rc && gGpio >= 0) rc = armPeripheral(gGpio, kGpioBit);
    if (rc) { fail(5, rc); return false; }

    gPdcVer = gPdc.va[TB_PDC_VERSION / 4u];
    native_buttons_stats[7] = static_cast<int32_t>(gPdcVer);
    // Mask PDC pin 1, set LEVEL_HIGH and APSS_GIC_SPI_CFG bit = 1 (level)
    if (gPdcVer >= 0x30200u) gPdc.va[TB_PDC_IRQ_CFG(kPdcPin) / 4u] = TB_PDC_LEVEL_HIGH;
    else {
        gPdc.va[TB_PDC_ENABLE_BANK(kPdcPin) / 4u] &= ~(1u << (kPdcPin % 32u));
        gPdc.va[TB_PDC_IRQ_CFG(kPdcPin) / 4u] = TB_PDC_LEVEL_HIGH;
    }
    const uint32_t spiReg = TB_APSS_SPI_CFG_REG(kGicSpi);
    const uint32_t spiBit = TB_APSS_SPI_CFG_BIT(kGicSpi);
    gApssCfg.va[spiReg / 4u] |= spiBit;
    __asm__ volatile("dsb sy" ::: "memory");
    native_buttons_stats[0] = 2;

    if (!armcpu_spi_attach) { fail(6, -78); return false; }
    for (unsigned tries = 0; ; ++tries) {
        rc = armcpu_spi_attach(kIntid, false, buttonsIrq, nullptr, nullptr, nullptr);
        if (rc != kIOReturnNotReady || tries >= 240u) break;
        IOSleep(250);
    }
    if (rc) { fail(6, rc); return false; }

    if (gPdcVer >= 0x30200u) gPdc.va[TB_PDC_IRQ_CFG(kPdcPin) / 4u] = TB_PDC_CFG_ENABLE | TB_PDC_LEVEL_HIGH;
    else gPdc.va[TB_PDC_ENABLE_BANK(kPdcPin) / 4u] |= (1u << (kPdcPin % 32u));
    __asm__ volatile("dsb sy" ::: "memory");
    native_buttons_stats[0] = 3;
    printf("[TB321FU-BTN] armed: spmi=0x%08x apids=%u pon=%d volup=%d pdc=0x%x intid=%u\n",
           ver, gApids, gPon, gGpio, gPdcVer, kIntid);
    return true;
}

void buttonsThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "tb321fu-buttons");
    if (!setup()) return;
    uint32_t seen = gEvents, last = 0;
    for (;;) {
        uint32_t mask = readPressed();
        if (mask != last) {
            last = mask;
            native_buttons_stats[3] = static_cast<int32_t>(mask);
            if (mask != 0u && &tb321fu_display_is_asleep && &tb321fu_display_set_sleep &&
                tb321fu_display_is_asleep()) {
                (void)tb321fu_display_set_sleep(false);
                // Consume the wake button press so it does not also trigger volume/power UI.
                assert_wait((event_t)&gEvents, THREAD_UNINT);
                if (gEvents != seen) clear_wait(current_thread(), THREAD_AWAKENED);
                else thread_block(THREAD_CONTINUE_NULL);
                seen = gEvents;
                continue;
            }
            void (*sink)(void *, uint32_t) = __atomic_load_n(&gSink, __ATOMIC_ACQUIRE);
            if (sink) {
                sink(gSinkCtx, mask);
                native_buttons_stats[2] = native_buttons_stats[2] + 1;
            }
        }
        assert_wait((event_t)&gEvents, THREAD_UNINT);
        if (gEvents != seen) clear_wait(current_thread(), THREAD_AWAKENED);
        else thread_block(THREAD_CONTINUE_NULL);
        seen = gEvents;
    }
}
}  // namespace

extern "C" void native_buttons_set_sink(void (*sink)(void *, uint32_t), void *context) {
    gSinkCtx = context;
    __atomic_store_n(&gSink, sink, __ATOMIC_RELEASE);
}

extern "C" void tb321fu_buttons_probe(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("buttons", &enabled, sizeof(enabled)) || enabled != 1u || native_buttons_stats[0]) return;
    native_buttons_stats[0] = 1;
    thread_t th = nullptr;
    if (kernel_thread_start(buttonsThread, nullptr, &th) == KERN_SUCCESS) thread_deallocate(th);
    else fail(7, -12);
}
