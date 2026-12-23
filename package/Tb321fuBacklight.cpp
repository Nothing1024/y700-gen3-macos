// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU KTZ8866 backlight engine on QUP2 SE10 (0x00888000 @ 0x11) with
// arm64e AppleARMBacklight metaclass conformance for macOS 27.3 CoreBrightness/libEDR.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSSharedPtr.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSData.h>
#include <libkern/OSKextLib.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <string.h>
extern "C" void proc_selfname(char *, int);
#include <pexpert/pexpert.h>
#include "Tb321fuProfile.h"
#include "Tb321fuBacklightBus.h"

extern "C" {
volatile int32_t tb321fu_bl_stage_live = 0;
volatile uint32_t tb321fu_bl_shown_live = 0;
volatile uint32_t tb321fu_bl_writes_live = 0;
}

namespace {
constexpr uint32_t kMinNits = 2u;
constexpr uint32_t kMidNits = 280u;
constexpr uint32_t kMaxNits = 500u;
constexpr uint32_t kDefaultInitLevel = 1380u; // ~67% KTZ8866 linear (~337 nits); bl-init-lvl=0 keeps ABL

struct Window {
    OSSharedPtr<IOMemoryMap> mapping;
    volatile uint32_t *ptr = nullptr;
    bool writable = false;
    bool map(uint64_t phys) {
        switch (phys) {
            case 0x0f108000: case 0x0f109000: case 0x0f157000:
            case 0x00152000: case 0x00123000: case 0x0011e000: break;
            case 0x00888000: writable = true; break;
            default: return false;
        }
        IODeviceMemory *mem = IODeviceMemory::withRange(phys, 4096);
        if (!mem) return false;
        const IOOptionBits flags = kIOMapAnywhere | kIOMapInhibitCache | (writable ? 0u : kIOMapReadOnly);
        mapping = OSSharedPtr<IOMemoryMap>(mem->map(flags), OSNoRetain);
        mem->release();
        if (mapping && mapping->getPhysicalAddress() == phys && mapping->getLength() == 4096)
            ptr = reinterpret_cast<volatile uint32_t *>(mapping->getVirtualAddress());
        return ptr != nullptr;
    }
    uint32_t read(unsigned reg) const { return ptr[reg / 4]; }
    void write(unsigned reg, uint32_t value) {
        if (!writable || reg >= 4096 || (reg & 3u)) return;
        ptr[reg / 4] = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }
};

struct Report {
    int stage, timing;
    unsigned initialScl, lineState;
    unsigned mode, dim, restored, sda, scl, enCfg, enPin, before, after, clocks;
    unsigned fw, iface, clk, sclCount, status, irq, err, level, enable, transfers;
};
Report stats = {};
struct UiStatus {
    uint64_t target;
    unsigned requests, denied, unknown, applied, failed, shown, raw, metadata;
    uint32_t sleepWanted, sleepActive, savedLevel;
};
UiStatus ui = {};

uint32_t ioRead(void *ctx, uint32_t reg) {
    return static_cast<Window *>(ctx)->read(reg);
}
void ioWrite(void *ctx, uint32_t reg, uint32_t value) {
    if (reg == GENI_SE_IRQ_EN) value &= ~GENI_SE_M_IRQ_EN;
    static_cast<Window *>(ctx)->write(reg, value);
}
void delayUs(unsigned us) { IODelay(us); }
void sleepMs(unsigned ms) { IOSleep(ms); }

struct Engine {
    Window sda, scl, en, votes, ahb, branch, se;
    TbBlBus bus = {};
    unsigned halted() const {
        return ((ahb.read(0x2a4) >> 31) << 3) | ((ahb.read(0x294) >> 31) << 0) |
               ((ahb.read(0x28c) >> 31) << 2) | ((ahb.read(0x290) >> 31) << 1) |
               ((branch.read(0x274) >> 31) << 6);
    }
    int start() {
        if (!sda.map(0x0f108000) || !scl.map(0x0f109000) || !en.map(0x0f157000)) return -1;
        stats.sda = sda.read(0); stats.scl = scl.read(0);
        stats.enCfg = en.read(0); stats.enPin = en.read(4);
        if (!tb_bl_pin_ready(stats.sda, stats.scl, stats.enCfg, stats.enPin)) return -2;

        if (!votes.map(0x00152000) || !ahb.map(0x00123000) || !branch.map(0x0011e000)) return -3;
        const uint32_t mask = 0x4fu;
        stats.before = votes.read(0x10);
        if (stats.before == 0xffffffffu) return -4;
        stats.after = votes.read(0x10);
        if ((stats.after & mask) != mask) return -5;
        for (unsigned i = 0; i < 1000 && halted(); ++i) IODelay(5);
        stats.clocks = halted();
        if (stats.clocks || !se.map(0x00888000)) return -6;
        stats.fw = se.read(GENI_FW_REVISION); stats.iface = se.read(GENI_IF_DISABLE);
        stats.clk = se.read(GENI_CLK_CFG); stats.sclCount = se.read(GENI_SCL_COUNTERS);
        stats.status = se.read(TB_BL_STATUS);
        GeniIo io = {ioRead, ioWrite, &se};
        stats.initialScl = stats.sclCount;
        stats.lineState = se.read(0x908);
        if (stats.mode == 3) {
            stats.timing = tb_bl_timing(&io, sleepMs);
            stats.sclCount = se.read(GENI_SCL_COUNTERS);
            if (stats.timing < 0 || stats.sclCount != 0x503018u) return -50 + stats.timing;
        }
        const int prepared = tb_bl_prepare(&bus, &io, delayUs);
        if (prepared) return -10 + prepared;
        uint8_t enabled = 0;
        unsigned level = 0;
        int rc = tb_bl_initial(&bus, &level, &enabled);
        int result = rc ? -20 + rc : 1;
        if (!rc && stats.mode == 2) {
            const int test = tb_bl_pulse(&bus, level, &stats.dim, &stats.restored, sleepMs);
            result = test ? -30 + test : 2;
        }
        stats.irq = bus.se.error_status; stats.err = bus.se.error;
        stats.transfers = bus.completed; stats.enable = enabled; stats.level = level;
        return result;
    }
};

void worker(void *, wait_result_t) {
    int stage;
    { Engine engine; stage = engine.start(); }
    __atomic_store_n(&stats.stage, stage, __ATOMIC_RELEASE);
    __atomic_store_n(&tb321fu_bl_stage_live, stage, __ATOMIC_RELEASE);
    (void)thread_terminate(current_thread());
}
} // namespace

class Tb321fuBacklight final : public IOService {
    OSDeclareDefaultStructors(Tb321fuBacklight)
public:
    static inline const OSMetaClass *gAppleClass = nullptr;
    static inline bool gImpersonating = false;

    static bool impersonate() {
        (void)OSKextLoadKextWithIdentifier("com.apple.driver.AppleARMPlatform");
        const OSSymbol *name = OSSymbol::withCString("AppleARMBacklight");
        gAppleClass = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
        OSSafeReleaseNULL(name);
        if (!gAppleClass) return false;
#if __has_feature(ptrauth_calls)
        __atomic_store_n(&gImpersonating, true, __ATOMIC_RELEASE);
        return true;
#else
        return false;
#endif
    }

    static unsigned levelForNits(int32_t fixed) {
        if (fixed <= 0) return TB_BL_MIN;
        const uint64_t scale = static_cast<uint64_t>(kMaxNits) << 16;
        const uint64_t scaled = (static_cast<uint64_t>(fixed) * TB_BL_MAX + scale / 2) / scale;
        return tb_bl_clamp(static_cast<int32_t>(scaled));
    }

    void publishCalibration() {
        const int32_t table[] = {
            static_cast<int32_t>(kMinNits << 16),
            static_cast<int32_t>(kMidNits << 16),
            static_cast<int32_t>(kMaxNits << 16),
        };
        if (OSData *marketing = OSData::withBytes(table, sizeof(table))) {
            setProperty("backlight-marketing-table", marketing);
            marketing->release();
        }
        if (OSData *value = OSData::withBytes(&table[2], sizeof(table[2]))) {
            setProperty("LmaxProduct", value);
            value->release();
        }
        const struct { const char *key; uint32_t nits; } products[] = {
            {"LminProduct", kMinNits}, {"LmidProduct", kMidNits},
        };
        for (const auto &product : products) {
            if (OSNumber *value = OSNumber::withNumber(product.nits, 32)) {
                setProperty(product.key, value);
                value->release();
            }
        }
        OSDictionary *calibration = OSDictionary::withCapacity(6);
        if (!calibration) return;
        const struct { const char *key; uint32_t nits; } fields[] = {
            {"lMinProduct", kMinNits}, {"lMidProduct", kMidNits}, {"lMaxProduct", kMaxNits},
            {"lMinPanel", kMinNits}, {"lMidPanel", kMidNits}, {"lMaxPanel", kMaxNits},
        };
        for (const auto &field : fields) {
            if (OSNumber *number = OSNumber::withNumber(static_cast<uint64_t>(field.nits) << 16, 32)) {
                calibration->setObject(field.key, number);
                number->release();
            }
        }
        setProperty("backlight-calibration-parameters", calibration);
        calibration->release();
    }

    bool publish(unsigned value) {
        OSDictionary *brightness = OSDictionary::withCapacity(3);
        OSDictionary *milliNits = OSDictionary::withCapacity(3);
        OSDictionary *params = OSDictionary::withCapacity(2);
        OSNumber *minimum = OSNumber::withNumber(static_cast<uint32_t>(TB_BL_MIN), 32);
        OSNumber *maximum = OSNumber::withNumber(static_cast<uint32_t>(TB_BL_MAX), 32);
        OSNumber *current = OSNumber::withNumber(static_cast<uint32_t>(value), 32);
        OSNumber *minMilli = OSNumber::withNumber(kMinNits * 1000ULL, 32);
        OSNumber *maxMilli = OSNumber::withNumber(kMaxNits * 1000ULL, 32);
        OSNumber *curMilli = OSNumber::withNumber(static_cast<uint64_t>(value) * kMaxNits * 1000ULL / TB_BL_MAX, 32);
        const uint32_t curNits16 = static_cast<uint32_t>((static_cast<uint64_t>(value) * (static_cast<uint64_t>(kMaxNits) << 16)) / TB_BL_MAX);
        OSNumber *nitsProp = OSNumber::withNumber(curNits16, 32);
        bool ok = brightness && milliNits && params && minimum && maximum && current &&
                  minMilli && maxMilli && curMilli && nitsProp &&
                  brightness->setObject("min", minimum) && brightness->setObject("max", maximum) &&
                  brightness->setObject("value", current) &&
                  milliNits->setObject("min", minMilli) && milliNits->setObject("max", maxMilli) &&
                  milliNits->setObject("value", curMilli) &&
                  params->setObject("brightness", brightness) &&
                  params->setObject("BrightnessMilliNits", milliNits) &&
                  setProperty("brightness-nits", nitsProp) &&
                  setProperty("IODisplayParameters", params);
        OSSafeReleaseNULL(minimum); OSSafeReleaseNULL(maximum); OSSafeReleaseNULL(current);
        OSSafeReleaseNULL(minMilli); OSSafeReleaseNULL(maxMilli); OSSafeReleaseNULL(curMilli);
        OSSafeReleaseNULL(nitsProp);
        OSSafeReleaseNULL(brightness); OSSafeReleaseNULL(milliNits); OSSafeReleaseNULL(params);
        return ok;
    }

    bool activate(IOService *display, unsigned value) {
        if (!IOService::start(display)) return false;
        setName("backlight");
        uint32_t control = 1;
        PE_parse_boot_argn("backlight-control", &control, sizeof(control));
        const bool imp = (control == 1) && impersonate();
        if (imp) {
            setProperty("NativeSandboxGrantProcess", "backboardd,WindowServer,corebrightnessd");
            setProperty("backlight-control", true);
            const uint8_t force = 1;
            if (OSData *data = OSData::withBytes(&force, sizeof(force))) {
                setProperty("force-brightness-control", data);
                data->release();
            }
        }
        publishCalibration();
        if (!publish(value)) return false;
        registerService();
        printf("[TB321FU-BL-READY] KTZ8866 range=%u..%u initial=%u appleARMBacklight=%d\n",
               TB_BL_MIN, TB_BL_MAX, value, imp ? 1 : 0);
        return true;
    }

    IOReturn setProperties(OSObject *properties) override {
        char process[32] = {};
        proc_selfname(process, sizeof(process));
        if (strcmp(process, "backboardd") && strcmp(process, "WindowServer") &&
            strcmp(process, "corebrightnessd") && strcmp(process, "tb321fu-diagd")) {
            __atomic_add_fetch(&ui.denied, 1u, __ATOMIC_RELAXED);
            return kIOReturnNotPermitted;
        }
        OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
        if (!dict) return kIOReturnBadArgument;
        unsigned goal = 0;
        uint64_t ms = 0;
        uint32_t rawReq = 0;
        if (OSNumber *nits = OSDynamicCast(OSNumber, dict->getObject("brightness-nits"))) {
            rawReq = nits->unsigned32BitValue();
            goal = levelForNits(static_cast<int32_t>(rawReq));
        } else if (OSNumber *level = OSDynamicCast(OSNumber, dict->getObject("brightness"))) {
            rawReq = level->unsigned32BitValue();
            goal = tb_bl_clamp(static_cast<int32_t>(rawReq));
            if (OSNumber *fade = OSDynamicCast(OSNumber, dict->getObject("FadePeriod"))) {
                ms = (static_cast<uint64_t>(fade->unsigned32BitValue()) * 1000u) >> 16;
                if (ms > 5000) ms = 5000;
            }
        } else {
            __atomic_add_fetch(&ui.metadata, 1u, __ATOMIC_RELAXED);
            return kIOReturnSuccess;
        }
        if (__atomic_load_n(&ui.failed, __ATOMIC_ACQUIRE)) return kIOReturnIOError;
        if (__atomic_load_n(&ui.sleepWanted, __ATOMIC_ACQUIRE)) {
            // Defer brightness updates while display is asleep so corebrightnessd never re-illuminates it.
            __atomic_store_n(&ui.savedLevel, goal, __ATOMIC_RELEASE);
            return kIOReturnSuccess;
        }
        const uint64_t token = __atomic_add_fetch(&ui.requests, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&ui.raw, rawReq, __ATOMIC_RELAXED);
        __atomic_store_n(&ui.target, (token << 32) | (ms << 16) | goal, __ATOMIC_RELEASE);
        thread_wakeup((event_t)&ui.target);
        return kIOReturnSuccess;
    }
};

#if __has_feature(ptrauth_calls)
Tb321fuBacklight::MetaClass Tb321fuBacklight::gMetaClass;
const OSMetaClass * const Tb321fuBacklight::metaClass = &Tb321fuBacklight::gMetaClass;
const OSMetaClass * const Tb321fuBacklight::superClass = &IOService::gMetaClass;
Tb321fuBacklight::Tb321fuBacklight(const OSMetaClass *meta) : IOService(meta) {}
Tb321fuBacklight::~Tb321fuBacklight() {}
const OSMetaClass *Tb321fuBacklight::getMetaClass() const
{
    return __atomic_load_n(&gImpersonating, __ATOMIC_ACQUIRE) && gAppleClass ? gAppleClass : &gMetaClass;
}
OSMetaClassConstructorInit(Tb321fuBacklight, IOService, )
OSDefineDefaultStructors(Tb321fuBacklight, IOService)
#else
OSDefineMetaClassAndStructors(Tb321fuBacklight, IOService)
#endif

static void serveDisplay(IOService *provider, Engine &engine) {
    Tb321fuBacklight *display = OSTypeAlloc(Tb321fuBacklight);
    if (!display || !display->init() || !display->attach(provider)) {
        OSSafeReleaseNULL(display);
        __atomic_store_n(&stats.stage, -41, __ATOMIC_RELEASE);
        __atomic_store_n(&tb321fu_bl_stage_live, -41, __ATOMIC_RELEASE);
        return;
    }
    unsigned shown = stats.level;
    uint32_t initLvl = kDefaultInitLevel;
    PE_parse_boot_argn("bl-init-lvl", &initLvl, sizeof(initLvl));
    if (initLvl > 0u) {
        const unsigned goalInit = tb_bl_clamp(static_cast<int32_t>(initLvl));
        if (shown < goalInit && tb_bl_set(&engine.bus, goalInit) == 0) {
            shown = goalInit;
            __atomic_add_fetch(&ui.applied, 1u, __ATOMIC_RELAXED);
            __atomic_add_fetch(&tb321fu_bl_writes_live, 1u, __ATOMIC_RELAXED);
        }
    }
    __atomic_store_n(&ui.shown, shown, __ATOMIC_RELEASE);
    __atomic_store_n(&tb321fu_bl_shown_live, shown, __ATOMIC_RELEASE);
    if (!display->activate(provider, shown)) {
        display->detach(provider);
        display->release();
        __atomic_store_n(&stats.stage, -42, __ATOMIC_RELEASE);
        __atomic_store_n(&tb321fu_bl_stage_live, -42, __ATOMIC_RELEASE);
        return;
    }
    const int activeStage = Tb321fuBacklight::gAppleClass ? 4 : 3;
    __atomic_store_n(&stats.stage, activeStage, __ATOMIC_RELEASE);
    __atomic_store_n(&tb321fu_bl_stage_live, activeStage, __ATOMIC_RELEASE);
    uint64_t last = 0;
    uint32_t lastSleep = 0;
    while (true) {
        const uint64_t request = __atomic_load_n(&ui.target, __ATOMIC_ACQUIRE);
        const uint32_t wantSleep = __atomic_load_n(&ui.sleepWanted, __ATOMIC_ACQUIRE);
        if (request == last && wantSleep == lastSleep) {
            assert_wait((event_t)&ui.target, THREAD_UNINT);
            if (__atomic_load_n(&ui.target, __ATOMIC_ACQUIRE) != last ||
                __atomic_load_n(&ui.sleepWanted, __ATOMIC_ACQUIRE) != lastSleep)
                clear_wait(current_thread(), THREAD_AWAKENED);
            thread_block(THREAD_CONTINUE_NULL);
            continue;
        }
        if (wantSleep != lastSleep) {
            lastSleep = wantSleep;
            const unsigned restore = __atomic_load_n(&ui.savedLevel, __ATOMIC_ACQUIRE);
            const unsigned targetLvl = restore >= TB_BL_MIN ? tb_bl_clamp(static_cast<int32_t>(restore)) : shown;
            if (tb_bl_set_power(&engine.bus, wantSleep ? 0 : 1, targetLvl)) {
                __atomic_store_n(&ui.failed, 1u, __ATOMIC_RELEASE);
                __atomic_store_n(&stats.stage, -43, __ATOMIC_RELEASE);
                __atomic_store_n(&tb321fu_bl_stage_live, -43, __ATOMIC_RELEASE);
                return;
            }
            __atomic_store_n(&ui.sleepActive, wantSleep, __ATOMIC_RELEASE);
            if (!wantSleep) {
                shown = targetLvl;
                __atomic_store_n(&ui.shown, shown, __ATOMIC_RELEASE);
                __atomic_store_n(&tb321fu_bl_shown_live, shown, __ATOMIC_RELEASE);
                display->publish(shown);
            }
            last = request;
            continue;
        }
        if (wantSleep) {
            last = request;
            continue;
        }
        last = request;
        const unsigned goal = tb_bl_clamp(static_cast<int32_t>(request & 0xffffu));
        const unsigned ms = (request >> 16) & 0xffffu;
        const unsigned steps = ms ? (ms + 15u) / 16u : 1u;
        const unsigned start = shown;
        for (unsigned i = 1; i <= steps; ++i) {
            if (i != 1) IOSleep(16);
            if (__atomic_load_n(&ui.target, __ATOMIC_ACQUIRE) != last) break;
            const unsigned next = tb_bl_fade(start, goal, i, steps);
            if (next == shown) continue;
            if (tb_bl_set(&engine.bus, next)) {
                __atomic_store_n(&ui.failed, 1u, __ATOMIC_RELEASE);
                __atomic_store_n(&stats.stage, -43, __ATOMIC_RELEASE);
                __atomic_store_n(&tb321fu_bl_stage_live, -43, __ATOMIC_RELEASE);
                return;
            }
            shown = next;
            __atomic_add_fetch(&ui.applied, 1u, __ATOMIC_RELAXED);
            __atomic_add_fetch(&tb321fu_bl_writes_live, 1u, __ATOMIC_RELAXED);
            __atomic_store_n(&ui.shown, shown, __ATOMIC_RELEASE);
            __atomic_store_n(&tb321fu_bl_shown_live, shown, __ATOMIC_RELEASE);
        }
        display->publish(shown);
    }
}

static void displayWorker(void *arg, wait_result_t) {
    IOService *provider = static_cast<IOService *>(arg);
    {
        Engine engine;
        int stage = engine.start();
        if (stage == 1) serveDisplay(provider, engine);
        else {
            __atomic_store_n(&stats.stage, stage, __ATOMIC_RELEASE);
            __atomic_store_n(&tb321fu_bl_stage_live, stage, __ATOMIC_RELEASE);
        }
    }
    provider->release();
    (void)thread_terminate(current_thread());
}

static unsigned tb321fu_bl_mode() {
    unsigned mode = tb321fu_setting("tb321fu-bl", 3);
    if (mode == 0) {
        unsigned backlight = 0;
        if (PE_parse_boot_argn("backlight", &backlight, sizeof(backlight)) && backlight == 1)
            mode = 3;
    }
    return mode;
}

extern "C" void tb321fu_bl_display(IOService *provider) {
    unsigned mode = tb321fu_bl_mode();
    if (mode != 3 || !provider || stats.mode) return;
    stats.mode = mode;
    provider->retain();
    thread_t th = nullptr;
    if (kernel_thread_start(displayWorker, provider, &th) == KERN_SUCCESS) thread_deallocate(th);
    else {
        provider->release();
        __atomic_store_n(&stats.stage, -99, __ATOMIC_RELEASE);
        __atomic_store_n(&tb321fu_bl_stage_live, -99, __ATOMIC_RELEASE);
    }
}

extern "C" void tb321fu_bl_start(void) {
    unsigned mode = tb321fu_bl_mode();
    if ((mode != 1 && mode != 2) || stats.mode) return;
    stats.mode = mode;
    thread_t th = nullptr;
    if (kernel_thread_start(worker, nullptr, &th) == KERN_SUCCESS) thread_deallocate(th);
    else __atomic_store_n(&stats.stage, -99, __ATOMIC_RELEASE);
}

extern "C" uint32_t tb321fu_bl_get_level(void) {
    return __atomic_load_n(&ui.shown, __ATOMIC_ACQUIRE);
}

extern "C" void tb321fu_bl_set_sleep(bool asleep) {
    if (stats.mode != 3 || __atomic_load_n(&ui.failed, __ATOMIC_ACQUIRE)) return;
    if (asleep) {
        const uint32_t cur = __atomic_load_n(&ui.shown, __ATOMIC_ACQUIRE);
        if (cur >= TB_BL_MIN) __atomic_store_n(&ui.savedLevel, cur, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&ui.sleepWanted, asleep ? 1u : 0u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&ui.target);
}

extern "C" void tb321fu_bl_report(void) {
    if (!stats.mode) return;
    int stage = __atomic_load_n(&stats.stage, __ATOMIC_ACQUIRE);
    if (stats.mode == 3) {
        printf("\n[TB321FU-BL-UI] requests=%u raw=%u shown=%u writes=%u failure=%u denied=%u unknown=%u metadata=%u\n",
               __atomic_load_n(&ui.requests, __ATOMIC_RELAXED), __atomic_load_n(&ui.raw, __ATOMIC_RELAXED),
               __atomic_load_n(&ui.shown, __ATOMIC_ACQUIRE), __atomic_load_n(&ui.applied, __ATOMIC_RELAXED),
               __atomic_load_n(&ui.failed, __ATOMIC_ACQUIRE), __atomic_load_n(&ui.denied, __ATOMIC_RELAXED),
               __atomic_load_n(&ui.unknown, __ATOMIC_RELAXED), __atomic_load_n(&ui.metadata, __ATOMIC_RELAXED));
    }
    printf("\n[TB321FU-BL] mode=%u stage=%d pins=%x/%x/%x:%x votes=%x/%x halt=%x fw=%x if=%x clk=%x scl=%x st=%x irq=%x err=%u xfers=%u en=%x level=%u dim=%u restored=%u initialScl=%x lines=%x timing=%d\n",
           stats.mode, stage, stats.sda, stats.scl, stats.enCfg, stats.enPin, stats.before, stats.after,
           stats.clocks, stats.fw, stats.iface, stats.clk, stats.sclCount, stats.status, stats.irq, stats.err,
           stats.transfers, stats.enable, stats.level, stats.dim, stats.restored, stats.initialScl, stats.lineState, stats.timing);
}
