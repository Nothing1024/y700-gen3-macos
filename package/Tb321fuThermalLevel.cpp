// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU macOS AppleSMCSensorDispatcher (mTPL thermal pressure level -> thermalmonitord).
// Follows macOS 27.3 26C5035r thermalmonitord ABI:
//   selector 0: 1 scalar out (number of keys = 1)
//   selector 1: 60 bytes out (15 uint32_t key codes, [0] = 'mTPL')
//   selector 2: 60 bytes out (15 uint32_t values, [0] = OSThermalPressureLevel 0..3)
//   selector 3: 88 bytes in (accepted & counted)
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/clock.h>
#include <mach/kmod.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include "PadThermal.h"

extern kmod_info_t g_kernel_kmod_info;
extern "C" {
int proc_selfpid(void);
void tb321fu_thermal_level_static_init(void) __asm__("__GLOBAL__sub_I_Tb321fuThermalLevel.cpp");
}

namespace {
enum {
    kSelCount = 0,
    kSelKeys = 1,
    kSelValues = 2,
    kSelWrite = 3,
    kSelectors = 4,
    kSlots = 15,
    kArrayBytes = 4 * kSlots,
    kWriteBytes = 88,
    kKeys = 1,
    kInputs = 9, // d0, d1, d2, d3, gpu, cpuss, modem, other(ddr), battery
    kTrips = 3,
    kStaleRounds = 3,
    kClients = 4,
};

constexpr uint32_t kKeyMtpl = 0x6d54504cu; // 'mTPL'
constexpr const char *kEntitlement = "com.apple.private.smcsensor.user-access";
constexpr uint64_t kMinIntervalNs = 500ULL * 1000ULL * 1000ULL;

struct Trip { int32_t mc; int32_t hystMc; };
const uint8_t kInputGroup[kInputs] = {
    PAD_TG_CPU_D0, PAD_TG_CPU_D1, PAD_TG_CPU_D2, PAD_TG_CPU_D3, PAD_TG_GPU,
    PAD_TG_CPUSS, PAD_TG_MODEM, PAD_TG_OTHER, 0xffu /* battery */
};
const Trip kCpuTrips[kTrips]   = { {90000, 2000}, {97000, 2000}, {106000, 2000} };
const Trip kGpuTrips[kTrips]   = { {85000, 2000}, {92000, 2000}, {104000, 2000} };
const Trip kOtherTrips[kTrips] = { {92000, 2000}, {98000, 2000}, {108000, 2000} };
const Trip kBattTrips[kTrips]  = { {42000, 2000}, {45000, 2000}, {48000,  2000} };
const char *const kLevelName[5] = { "nominal", "moderate", "heavy", "trapping", "sleeping" };

IOLock *gLock = nullptr;
volatile int32_t gState = 0;
uint64_t gLastAbs = 0, gMinIntervalAbs = 0;
IOService *gService = nullptr;
const OSSymbol *gSymThermalWarning = nullptr;
const OSSymbol *gSymCpuPowerLimits = nullptr;
int32_t gPublishedState = -1;
uint32_t gPublishedWarn = UINT32_MAX;
uint32_t gPublishedSpeedPct = 0;

struct LevelState {
    uint8_t crossed[kInputs]{};
    uint8_t level = 0, highest = 0;
    uint32_t rounds = 0, changes = 0, lastSamples = 0, sameSamples = 0, stale = 0;
} gLevel;

struct ClientStats {
    uint32_t opens = 0, refused = 0, closes = 0;
    uint32_t counts = 0, lists = 0, writes = 0, badWrites = 0, unsupported = 0;
    struct { int32_t pid; uint32_t reads; } client[kClients]{};
    uint32_t otherReads = 0;
} gUse;

unsigned evalInput(unsigned prevCrossed, int32_t mc, const Trip *trips)
{
    if (mc == PAD_THERMAL_NONE) return 0;
    unsigned lvl = 0;
    for (unsigned t = 0; t < kTrips; ++t) {
        const int32_t thr = prevCrossed > t ? trips[t].mc - trips[t].hystMc : trips[t].mc;
        if (mc < thr) break;
        lvl = t + 1;
    }
    return lvl;
}

unsigned computeLevelLocked()
{
    const uint64_t now = mach_absolute_time();
    if (gLevel.rounds && now - gLastAbs < gMinIntervalAbs) return gLevel.level;
    gLastAbs = now;

    tb321fu_thermal_sample();
    const bool sampled = __atomic_load_n(&tb321fu_thermal_stage, __ATOMIC_ACQUIRE) == 2u;
    const uint32_t samples = __atomic_load_n(&tb321fu_thermal_samples, __ATOMIC_ACQUIRE);

    if (gLevel.rounds && samples == gLevel.lastSamples) {
        if (gLevel.sameSamples < kStaleRounds) gLevel.sameSamples++;
    } else {
        gLevel.sameSamples = 0;
    }
    gLevel.lastSamples = samples;
    const bool usable = sampled && gLevel.sameSamples < kStaleRounds;

    unsigned lvl = 0;
    int32_t battMc = PAD_THERMAL_NONE;
    if (&tb321fu_battery_temp_mc) {
        battMc = __atomic_load_n(&tb321fu_battery_temp_mc, __ATOMIC_ACQUIRE);
    }
    for (unsigned i = 0; i < kInputs; ++i) {
        const unsigned grp = kInputGroup[i];
        int32_t mc = PAD_THERMAL_NONE;
        const Trip *trips = kCpuTrips;
        if (grp == 0xffu) {
            mc = battMc;
            trips = kBattTrips;
        } else {
            mc = usable ? __atomic_load_n(&tb321fu_thermal_now[grp], __ATOMIC_ACQUIRE) : PAD_THERMAL_NONE;
            if (grp == PAD_TG_GPU) {
                trips = kGpuTrips;
            } else if (grp <= PAD_TG_CPU_D3) {
                trips = kCpuTrips;
            } else {
                trips = kOtherTrips;
            }
        }
        gLevel.crossed[i] = static_cast<uint8_t>(evalInput(gLevel.crossed[i], mc, trips));
        if (gLevel.crossed[i] > lvl) lvl = gLevel.crossed[i];
    }
    if (__atomic_load_n(&tb321fu_thermal_crit_active, __ATOMIC_ACQUIRE)) {
        lvl = 3u;
    }
    if (!usable) gLevel.stale++;
    if (lvl != gLevel.level) gLevel.changes++;
    if (lvl > gLevel.highest) gLevel.highest = static_cast<uint8_t>(lvl);
    gLevel.level = static_cast<uint8_t>(lvl);
    gLevel.rounds++;
    return lvl;
}

// Publish real IOPMrootDomain warning level (0/5/10, never 100/110 ThermalTrap) +
// CPU_Speed_Limit so `pmset -g therm` reports live thermal status, and update
// IORegistry `"thermal-state"` for event-driven tb321fu-thermald.
void publishIopm(unsigned lvl)
{
    IOService *svc = __atomic_load_n(&gService, __ATOMIC_ACQUIRE);
    if (!svc) return;
    const uint32_t warnLevel = (lvl >= 3u) ? 10u : (lvl >= 1u ? 5u : 0u);
    uint32_t speedPct = __atomic_load_n(&tb321fu_cpu_speed_limit_pct, __ATOMIC_RELAXED);
    if (speedPct < 1u) speedPct = 1u;
    if (speedPct > 100u) speedPct = 100u;
    if (__atomic_load_n(&tb321fu_thermal_crit_active, __ATOMIC_ACQUIRE)) speedPct = 1u;

    int32_t peakCpu = PAD_THERMAL_NONE;
    for (unsigned g = PAD_TG_CPU_D0; g <= PAD_TG_CPU_D3; ++g) {
        const int32_t v = __atomic_load_n(&tb321fu_thermal_now[g], __ATOMIC_RELAXED);
        if (v != PAD_THERMAL_NONE && (peakCpu == PAD_THERMAL_NONE || v > peakCpu)) peakCpu = v;
    }
    const int32_t gpuMc = __atomic_load_n(&tb321fu_thermal_now[PAD_TG_GPU], __ATOMIC_RELAXED);
    const int32_t battMc = (&tb321fu_battery_temp_mc)
        ? __atomic_load_n(&tb321fu_battery_temp_mc, __ATOMIC_RELAXED) : PAD_THERMAL_NONE;

    static uint32_t sLastLvl = 0xffffffffu, sLastWarn = 0xffffffffu, sLastSpeed = 0xffffffffu;
    static int32_t sLastCpu = PAD_THERMAL_NONE, sLastGpu = PAD_THERMAL_NONE, sLastBatt = PAD_THERMAL_NONE;
    const int32_t cpuDeci = (peakCpu != PAD_THERMAL_NONE) ? (peakCpu / 100) : PAD_THERMAL_NONE;
    const int32_t gpuDeci = (gpuMc != PAD_THERMAL_NONE) ? (gpuMc / 100) : PAD_THERMAL_NONE;
    const int32_t battDeci = (battMc != PAD_THERMAL_NONE) ? (battMc / 100) : PAD_THERMAL_NONE;
    if (lvl != sLastLvl) { svc->setProperty("thermal-state", static_cast<uint64_t>(lvl), 32); sLastLvl = lvl; }
    if (warnLevel != sLastWarn) { svc->setProperty("thermal-warning-level", static_cast<uint64_t>(warnLevel), 32); sLastWarn = warnLevel; }
    if (speedPct != sLastSpeed) { svc->setProperty("cpu-speed-limit", static_cast<uint64_t>(speedPct), 32); sLastSpeed = speedPct; }
    if (cpuDeci != PAD_THERMAL_NONE && cpuDeci != sLastCpu) { svc->setProperty("hottest-cpu-deci-c", static_cast<uint64_t>(cpuDeci), 32); sLastCpu = cpuDeci; }
    if (gpuDeci != PAD_THERMAL_NONE && gpuDeci != sLastGpu) { svc->setProperty("gpu-temp-deci-c", static_cast<uint64_t>(gpuDeci), 32); sLastGpu = gpuDeci; }
    if (battDeci != PAD_THERMAL_NONE && battDeci != sLastBatt) { svc->setProperty("battery-temp-deci-c", static_cast<uint64_t>(battDeci), 32); sLastBatt = battDeci; }

    IOPMrootDomain *root = IOService::getPMRootDomain();
    if (root && gSymThermalWarning && warnLevel != gPublishedWarn) {
        if (root->systemPowerEventOccurred(gSymThermalWarning, warnLevel) == kIOReturnSuccess) {
            gPublishedWarn = warnLevel;
        }
    }
    if (root && gSymCpuPowerLimits &&
        (speedPct != gPublishedSpeedPct || static_cast<int32_t>(lvl) != gPublishedState)) {
        OSDictionary *limits = OSDictionary::withCapacity(3);
        OSNumber *speedNum = OSNumber::withNumber(speedPct, 32);
        OSNumber *cpusNum = OSNumber::withNumber(8ULL, 32);
        OSNumber *schedNum = OSNumber::withNumber(100ULL, 32);
        if (limits && speedNum && cpusNum && schedNum) {
            limits->setObject(kIOPMCPUPowerLimitProcessorSpeedKey, speedNum);
            limits->setObject(kIOPMCPUPowerLimitProcessorCountKey, cpusNum);
            limits->setObject(kIOPMCPUPowerLimitSchedulerTimeKey, schedNum);
            if (root->systemPowerEventOccurred(gSymCpuPowerLimits, limits) == kIOReturnSuccess) {
                gPublishedSpeedPct = speedPct;
            }
        }
        OSSafeReleaseNULL(schedNum);
        OSSafeReleaseNULL(cpusNum);
        OSSafeReleaseNULL(speedNum);
        OSSafeReleaseNULL(limits);
    }
    if (static_cast<int32_t>(lvl) != gPublishedState) {
        gPublishedState = static_cast<int32_t>(lvl);
        svc->messageClients(kIOMessageServicePropertyChange, const_cast<char *>("thermal-state"));
    }
}

void noteReadLocked(int32_t pid)
{
    for (unsigned i = 0; i < kClients; ++i) {
        if (gUse.client[i].reads && gUse.client[i].pid != pid) continue;
        gUse.client[i].pid = pid;
        gUse.client[i].reads++;
        return;
    }
    gUse.otherReads++;
}
} // namespace

class AppleSMCSensorDispatcher : public IOService {
    OSDeclareDefaultStructors(AppleSMCSensorDispatcher)
public:
    bool publish() {
        setProperty("IOUserClientClass", "AppleSMCSensorDispatcherUserClient");
        setProperty("NativeSandboxClients", "*");
        registerService();
        return true;
    }
};
OSDefineMetaClassAndStructors(AppleSMCSensorDispatcher, IOService)

class AppleSMCSensorDispatcherUserClient : public IOUserClient {
    OSDeclareDefaultStructors(AppleSMCSensorDispatcherUserClient)
    int32_t pid = 0;

    static IOReturn sCount(OSObject *, void *, IOExternalMethodArguments *args) {
        args->scalarOutput[0] = kKeys;
        IOLockLock(gLock);
        gUse.counts++;
        IOLockUnlock(gLock);
        return kIOReturnSuccess;
    }
    static IOReturn sKeys(OSObject *, void *, IOExternalMethodArguments *args) {
        if (!args->structureOutput) return kIOReturnBadArgument;
        uint32_t keys[kSlots]{};
        keys[0] = kKeyMtpl;
        memcpy(args->structureOutput, keys, sizeof(keys));
        IOLockLock(gLock);
        gUse.lists++;
        IOLockUnlock(gLock);
        return kIOReturnSuccess;
    }
    static IOReturn sValues(OSObject *target, void *, IOExternalMethodArguments *args) {
        if (!args->structureOutput) return kIOReturnBadArgument;
        uint32_t values[kSlots]{};
        IOLockLock(gLock);
        values[0] = computeLevelLocked();
        noteReadLocked(static_cast<AppleSMCSensorDispatcherUserClient *>(target)->pid);
        IOLockUnlock(gLock);
        memcpy(args->structureOutput, values, sizeof(values));
        return kIOReturnSuccess;
    }
    static IOReturn sWrite(OSObject *, void *, IOExternalMethodArguments *args) {
        if (!args->structureInput) return kIOReturnBadArgument;
        const uint8_t *req = static_cast<const uint8_t *>(args->structureInput);
        IOLockLock(gLock);
        gUse.writes++;
        const bool ok = req[0] <= 5u;
        if (!ok) gUse.badWrites++;
        IOLockUnlock(gLock);
        return ok ? kIOReturnSuccess : kIOReturnBadArgument;
    }

public:
    bool initWithTask(task_t task, void *security, UInt32 type) override {
        OSObject *ent = copyClientEntitlement(task, kEntitlement);
        const bool entitled = (ent == kOSBooleanTrue);
        OSSafeReleaseNULL(ent);
        if (!entitled) {
            IOLockLock(gLock);
            gUse.refused++;
            IOLockUnlock(gLock);
            return false;
        }
        if (!IOUserClient::initWithTask(task, security, type)) return false;
        pid = proc_selfpid();
        return true;
    }
    bool start(IOService *provider) override {
        if (!OSDynamicCast(AppleSMCSensorDispatcher, provider) || !IOUserClient::start(provider)) return false;
        setProperty(kIOUserClientDefaultLockingKey, kOSBooleanTrue);
        IOLockLock(gLock);
        gUse.opens++;
        IOLockUnlock(gLock);
        return true;
    }
    IOReturn clientClose() override {
        IOLockLock(gLock);
        gUse.closes++;
        IOLockUnlock(gLock);
        terminate();
        return kIOReturnSuccess;
    }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *, OSObject *, void *) override {
        static const IOExternalMethodDispatch methods[kSelectors] = {
            { &AppleSMCSensorDispatcherUserClient::sCount,  0, 0,           1, 0 },
            { &AppleSMCSensorDispatcherUserClient::sKeys,   0, 0,           0, kArrayBytes },
            { &AppleSMCSensorDispatcherUserClient::sValues, 0, 0,           0, kArrayBytes },
            { &AppleSMCSensorDispatcherUserClient::sWrite,  0, kWriteBytes, 0, 0 },
        };
        if (selector >= kSelectors) {
            IOLockLock(gLock);
            gUse.unsupported++;
            IOLockUnlock(gLock);
            return kIOReturnUnsupported;
        }
        return IOUserClient::externalMethod(selector, args,
            const_cast<IOExternalMethodDispatch *>(&methods[selector]), this, nullptr);
    }
};
OSDefineMetaClassAndStructors(AppleSMCSensorDispatcherUserClient, IOUserClient)

extern "C" void tb321fu_thermal_level_start(void)
{
    if (__atomic_load_n(&gState, __ATOMIC_ACQUIRE) != 0) return;
    const uint32_t tstage = __atomic_load_n(&tb321fu_thermal_stage, __ATOMIC_ACQUIRE);
    if (tstage != 1u && tstage != 2u) {
        __atomic_store_n(&gState, -1, __ATOMIC_RELEASE);
        return;
    }
    nanoseconds_to_absolutetime(kMinIntervalNs, &gMinIntervalAbs);
    gLock = IOLockAlloc();
    if (!gLock) {
        __atomic_store_n(&gState, -2, __ATOMIC_RELEASE);
        return;
    }
    static const char *const kClassNames[2] = {
        "AppleSMCSensorDispatcher", "AppleSMCSensorDispatcherUserClient"
    };
    for (const char *name : kClassNames) {
        const OSSymbol *sym = OSSymbol::withCString(name);
        const bool taken = sym && OSMetaClass::getMetaClassWithName(sym);
        OSSafeReleaseNULL(sym);
        if (taken) {
            __atomic_store_n(&gState, -12, __ATOMIC_RELEASE);
            return;
        }
    }
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        __atomic_store_n(&gState, -10, __ATOMIC_RELEASE);
        return;
    }
    tb321fu_thermal_level_static_init();
    if (OSMetaClass::postModLoad(handle)) {
        __atomic_store_n(&gState, -11, __ATOMIC_RELEASE);
        return;
    }
    IOLockLock(gLock);
    computeLevelLocked();
    IOLockUnlock(gLock);

    AppleSMCSensorDispatcher *service = OSTypeAlloc(AppleSMCSensorDispatcher);
    if (!service || !service->init()) {
        OSSafeReleaseNULL(service);
        __atomic_store_n(&gState, -2, __ATOMIC_RELEASE);
        return;
    }
    if (!service->attach(IOService::getPlatform())) {
        service->release();
        __atomic_store_n(&gState, -3, __ATOMIC_RELEASE);
        return;
    }
    if (!service->start(IOService::getPlatform()) || !service->publish()) {
        service->detach(IOService::getPlatform());
        service->release();
        __atomic_store_n(&gState, -3, __ATOMIC_RELEASE);
        return;
    }
    gSymThermalWarning = OSSymbol::withCString(kIOPMThermalLevelWarningKey);
    gSymCpuPowerLimits = OSSymbol::withCString(kIOPMCPUPowerLimitsKey);
    service->retain();
    __atomic_store_n(&gService, service, __ATOMIC_RELEASE);
    __atomic_store_n(&gState, 1, __ATOMIC_RELEASE);
    publishIopm(gLevel.level);
    service->release();
}

extern "C" void tb321fu_thermal_level_tick(void)
{
    if (__atomic_load_n(&gState, __ATOMIC_ACQUIRE) != 1 || !gLock) return;
    IOLockLock(gLock);
    const unsigned lvl = computeLevelLocked();
    IOLockUnlock(gLock);
    publishIopm(lvl);
}

extern "C" unsigned tb321fu_thermal_level_report(char *out, size_t room)
{
    const int32_t st = __atomic_load_n(&gState, __ATOMIC_ACQUIRE);
    if (!st || !out || room < 2) return 0;
    LevelState ls;
    ClientStats cs;
    if (gLock) {
        IOLockLock(gLock);
        ls = gLevel;
        cs = gUse;
        IOLockUnlock(gLock);
    } else {
        ls = gLevel;
        cs = gUse;
    }
    size_t used = 0;
    int n = snprintf(out, room,
        "TB321FU thermal-level: st=%d level=%u(%s) high=%u rounds=%u chg=%u stale=%u open=%u/%u/%u count=%u list=%u",
        st, ls.level, ls.level < 5 ? kLevelName[ls.level] : "?", ls.highest,
        ls.rounds, ls.changes, ls.stale, cs.opens, cs.refused, cs.closes, cs.counts, cs.lists);
    if (n > 0) used = (static_cast<size_t>(n) < room) ? static_cast<size_t>(n) : (room - 1);
    for (unsigned i = 0; i < kClients && used + 2 < room; ++i) {
        if (!cs.client[i].reads) continue;
        n = snprintf(out + used, room - used, " pid%d=%u", cs.client[i].pid, cs.client[i].reads);
        if (n > 0) used += (static_cast<size_t>(n) < room - used) ? static_cast<size_t>(n) : (room - used - 1);
    }
    if (used + 2 < room) {
        out[used++] = '\n';
        out[used] = '\0';
    }
    return static_cast<unsigned>(used);
}
