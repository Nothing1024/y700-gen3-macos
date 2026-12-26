// SPDX-License-Identifier: BSD-2-Clause-Patent
// PMIC_RTR_ADSP_APPS is shared with other devices. Handle only this
// tablet's battery and USB-online GET replies, one request in flight.
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSMetaClass.h>
#include <kern/thread.h>
#include <mach/kmod.h>
#include <mach/mach_time.h>
#include <string.h>
extern "C" void proc_selfname(char *, int);
extern "C" kmod_info_t g_kernel_kmod_info;
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
#include <IOKit/IOUserClient.h>
#include <kern/task.h>
#include "Tb321fuSmcProtocol.h"
extern "C" void tb321fu_battery_static_init(void) __asm__("__GLOBAL__sub_I_Tb321fuBattery.cpp");
#endif
#include <pexpert/pexpert.h>
#include "Tb321fuProfile.h"
#include "ShengAdsp.h"
#include "Tb321fuBatteryGet.h"
#include "Tb321fuPowerProto.h"
#include "PadThermal.h"

extern "C" volatile int32_t tb321fu_battery_temp_mc = PAD_THERMAL_NONE;

namespace {
uint64_t lastRoundAbs, lastTempAbs; // GET round completion times under guard
struct Stats {
    int stage,percent,published;
    unsigned up,down,rounds,sent,accepted,timeout,errors,ignored,lost,late;
    Tb321fuBatteryReading last;
    unsigned samples,online,charging,full,cableChanges,statusChanges,failedPublications;
    unsigned temperatures;
    struct {
        unsigned dicts,stable,failed,online,charging,full,temps,lastRound;
        unsigned requests,hits,fields;
    } service;
    int32_t lowTemp,highTemp;
#if defined(TB321FU_BATTERY_SNAPSHOT) && TB321FU_BATTERY_SNAPSHOT
    struct { unsigned first,grouped,same; } snapshot;
#endif
};
bool temperatureValid(const Tb321fuBatteryReading &r) {
    // Firmware and IOPM use hundredths of a degree. This is a telemetry
    // plausibility filter only, never a charging or thermal policy.
    return (r.valid&(1u<<TbTemperature)) && r.values[TbTemperature]>=-4000 &&
           r.values[TbTemperature]<=9000;
}
void observe(Stats &s,const Tb321fuBatteryReading &r,bool previous) {
    ++s.samples;
    if (r.values[TbOnline]) ++s.online;
    if (r.values[TbStatus]==1) ++s.charging;
    if (r.values[TbStatus]==4) ++s.full;
    if (previous) {
        if (r.values[TbOnline]!=s.last.values[TbOnline]) ++s.cableChanges;
        if (r.values[TbStatus]!=s.last.values[TbStatus]) ++s.statusChanges;
    }
    if (temperatureValid(r)) {
        const auto temp=r.values[TbTemperature];
        if (!s.temperatures || temp<s.lowTemp) s.lowTemp=temp;
        if (!s.temperatures || temp>s.highTemp) s.highTemp=temp;
        ++s.temperatures;
        lastTempAbs=lastRoundAbs;
        __atomic_store_n(&tb321fu_battery_temp_mc, temp * 10, __ATOMIC_RELEASE);
    }
}
Stats counts;
unsigned mode;
ShengAdspChannel *channel;
IOSimpleLock *guard;
unsigned generation,wanted;
bool linked;
int response;
int32_t answer;
bool waitingSet;
uint32_t waitingSetOp, waitingSetProp;
int setResponse;
tb321fupower::TbChargeLimitState chgLimit;
uint32_t chgLimitHwEnabled;
uint32_t chgLimitCmdSent, chgLimitCmdOk, chgLimitCmdErr;

// A process name is only a diagnostic hint, never a permission decision.
// Ignore resident boots. No PID, path, payload or caller name is logged.
bool sampleService;
unsigned verifiedRound;
#if !(defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX)
bool serviceWindow(unsigned selected,unsigned seconds) {
    return selected==2 && seconds>=85 && seconds<=600;
}
#endif
bool powerServiceCaller() {
    char caller[17]={};
    proc_selfname(caller,sizeof(caller));
    return !strcmp(caller,"powerd");
}
unsigned serviceField(const char *name) {
    if (!name) return 0;
    const char *const fields[]={kIOPMPSBatteryTemperatureKey,kIOPMPSExternalConnectedKey,
        kIOPMPSIsChargingKey,kIOPMFullyChargedKey,kIOPMPSCurrentCapacityKey,
        kIOPMPSMaxCapacityKey,kIOPMPSVoltageKey,kIOPMPSBatteryInstalledKey};
    for (unsigned i=0;i<sizeof(fields)/sizeof(fields[0]);++i)
        if (!strcmp(name,fields[i])) return 1u<<i;
    return 0;
}
unsigned snapshotRound() {
    IOSimpleLockLock(guard);
    const unsigned round=verifiedRound;
    IOSimpleLockUnlock(guard);
    return round;
}

void onState(void *,int up) {
    IOSimpleLockLock(guard);
    linked=up!=0;
    verifiedRound=0;
    ++generation;
    if (linked) ++counts.up;
    else ++counts.down;
    wanted=TbFields;
    waitingSet=false;
    IOSimpleLockUnlock(guard);
}
void onMessage(void *,const uint8_t *message,uint32_t size) {
    Tb321fuBatteryReading reading={};
    IOSimpleLockLock(guard);
    if (linked && waitingSet && !setResponse && message && size >= TbMessage &&
        tb321fu_battery_word(message) == TbBatteryOwner &&
        tb321fu_battery_word(message + 4) == 1u &&
        tb321fu_battery_word(message + 8) == waitingSetOp &&
        tb321fu_battery_word(message + 12) == waitingSetProp) {
        setResponse = (tb321fu_battery_word(message + 20) == 0u) ? 1 : -1;
        ++counts.accepted;
        IOSimpleLockUnlock(guard);
        return;
    }
    int result=tb321fu_battery_receive(&reading,wanted,message,size);
    if (linked && result && !response) {
        answer=reading.values[wanted];
        response=result;
        ++counts.accepted;
    } else ++counts.ignored;
    IOSimpleLockUnlock(guard);
}

// Verified TB321FU SM8650P qti_battery_charger.ko request/reply SET (one request in flight):
//   op=0x31, batt_id=0, prop=0x18 (24 = charge_control_en), val=0|1.
bool sendBatterySet(unsigned epoch, uint32_t op, uint32_t prop, uint32_t value) {
    uint8_t frame[TbMessage] = {};
    const uint32_t words[6] = { TbBatteryOwner, 1u, op, 0u, prop, value };
    for (unsigned i = 0; i < TbMessage; ++i) frame[i] = static_cast<uint8_t>(words[i / 4] >> ((i % 4) * 8));
    IOSimpleLockLock(guard);
    if (generation != epoch || !linked) {
        IOSimpleLockUnlock(guard);
        return false;
    }
    waitingSet = true;
    waitingSetOp = op;
    waitingSetProp = prop;
    setResponse = 0;
    ++chgLimitCmdSent;
    IOSimpleLockUnlock(guard);

    if (sheng_adsp_send(channel, frame, sizeof(frame)) != 0) {
        IOSimpleLockLock(guard);
        waitingSet = false;
        ++chgLimitCmdErr;
        IOSimpleLockUnlock(guard);
        return false;
    }
    for (unsigned i = 0; i < 200u; ++i) {
        IOSleep(5);
        IOSimpleLockLock(guard);
        if (!linked || generation != epoch || setResponse != 0 || i == 199u) {
            const bool ok = (linked && generation == epoch && setResponse == 1);
            waitingSet = false;
            if (ok) ++chgLimitCmdOk;
            else ++chgLimitCmdErr;
            IOSimpleLockUnlock(guard);
            return ok;
        }
        IOSimpleLockUnlock(guard);
    }
    return false;
}

bool query(Tb321fuBatteryReading &reading,unsigned epoch,unsigned index) {
    uint8_t frame[TbMessage];
    if (tb321fu_battery_get(frame,index)!=sizeof frame) return false;
    IOSimpleLockLock(guard);
    if (generation!=epoch || !linked) {
        IOSimpleLockUnlock(guard);
        return false;
    }
    response=0;wanted=index;
    IOSimpleLockUnlock(guard);
    int rc=sheng_adsp_send(channel,frame,sizeof frame);
    if (rc) {
        IOSimpleLockLock(guard);
        ++counts.lost;wanted=TbFields;
        IOSimpleLockUnlock(guard);
        return false;
    }
    IOSimpleLockLock(guard);
    ++counts.sent;
    IOSimpleLockUnlock(guard);
    for (unsigned i=0;i<200;++i) {
        IOSleep(5);
        IOSimpleLockLock(guard);
        if (!linked || generation!=epoch || response || i==199) {
            bool same=linked && generation==epoch;
            wanted=TbFields;
            if (!same) ++counts.late;
            else if (response==1) {
                reading.values[index]=answer;
                reading.valid|=1u<<index;
            } else if (response<0) ++counts.errors;
            else ++counts.timeout;
            IOSimpleLockUnlock(guard);
            return same;
        }
        IOSimpleLockUnlock(guard);
    }
    return false;
}

} // namespace

#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
// macOS 27.3 powerd polls AppleSmartBatteryPack -> AppleSmartBatteryBank every 250 ms
// while a bank child is absent (_readPackAndBankBatteryData). Publish a single-bank pack.
class AppleSmartBatteryPack : public IOService {
    OSDeclareDefaultStructors(AppleSmartBatteryPack)
};
OSDefineMetaClassAndStructors(AppleSmartBatteryPack, IOService)

class AppleSmartBatteryBank : public IOService {
    OSDeclareDefaultStructors(AppleSmartBatteryBank)
};
OSDefineMetaClassAndStructors(AppleSmartBatteryBank, IOService)
#endif

class Tb321fuBattery final : public IOPMPowerSource {
    OSDeclareDefaultStructors(Tb321fuBattery)
    bool registrationRequested=false;
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    AppleSmartBatteryPack *pack=nullptr;
    AppleSmartBatteryBank *bank=nullptr;
    void updatePackAndBank(const Tb321fuBatteryReading &r,unsigned percent,unsigned mv,
                           uint32_t designMah,uint32_t fullMah,uint32_t rawCurMah,
                           int ma,bool full) {
        OSDictionary *bd=OSDictionary::withCapacity(16);
        if (!bd) return;
        auto setU32=[&](const char *k,uint32_t v){
            if (OSNumber *n=OSNumber::withNumber(v,32)){bd->setObject(k,n);n->release();}
        };
        auto setI64=[&](const char *k,int64_t v){
            if (OSNumber *n=OSNumber::withNumber(static_cast<uint64_t>(v),64)){bd->setObject(k,n);n->release();}
        };
        const int64_t dK=temperatureValid(r)?static_cast<int64_t>((r.values[TbTemperature]+27315)/10):3000;
        setI64("Temperature",dK);
        setI64("VirtualTemperature",dK);
        setU32("Voltage",mv);
        setU32("StateOfCharge",percent);
        setU32("DesignCapacity",designMah);
        setU32("FullChargeCapacity",fullMah);
        setU32("MaxCapacity",fullMah);
        setU32("RemainingCapacity",rawCurMah);
        setU32("NominalChargeCapacity",fullMah);
        setU32("AppleRawCurrentCapacity",rawCurMah);
        setU32("AppleRawMaxCapacity",fullMah);
        setU32("AvgTimeToEmpty",65535u);
        setI64("AverageCurrent",ma);
        setI64("InstantAmperage",ma);
        setU32("FullyCharged",full?1u:0u);
        if ((r.valid&(1u<<TbCycleCount)) && r.values[TbCycleCount]>=0)
            setU32("CycleCount",static_cast<uint32_t>(r.values[TbCycleCount]));
        if (OSString *sn=OSString::withCString("TB321FU-PACK0")) {
            bd->setObject("Serial",sn);
            setProperty("Serial",sn);
            sn->release();
        }
        setProperty("BatteryData",bd);
        setProperty("built-in",kOSBooleanTrue);
        setProperty("TelemetryValid",kOSBooleanTrue);
        setProperty("DeviceName","tb321fu-battmgr");
        setProperty("Manufacturer","Lenovo");
        if (pack && bank) {
            pack->setProperty("BatteryData",bd);
            bank->setProperty("BatteryData",bd);
        } else {
            AppleSmartBatteryPack *p=OSTypeAlloc(AppleSmartBatteryPack);
            AppleSmartBatteryBank *b=OSTypeAlloc(AppleSmartBatteryBank);
            if (p && p->init() && b && b->init() &&
                p->setProperty("ID",static_cast<uint64_t>(0),32) &&
                p->setProperty("BankCount",static_cast<uint64_t>(1),32) &&
                p->setProperty("BatteryData",bd) &&
                b->setProperty("ID",static_cast<uint64_t>(0),32) &&
                b->setProperty("BatteryData",bd) &&
                p->attach(this)) {
                if (b->attach(p)) {
                    pack=p;
                    bank=b;
                    pack->registerService(kIOServiceSynchronous);
                    bank->registerService(kIOServiceSynchronous);
                } else {
                    p->detach(this);
                    OSSafeReleaseNULL(b);
                    OSSafeReleaseNULL(p);
                }
            } else {
                OSSafeReleaseNULL(b);
                OSSafeReleaseNULL(p);
            }
        }
        bd->release();
    }
public:
    void free() override {
        OSSafeReleaseNULL(bank);
        OSSafeReleaseNULL(pack);
        IOPMPowerSource::free();
    }
private:
#endif

#if defined(TB321FU_BATTERY_SNAPSHOT) && TB321FU_BATTERY_SNAPSHOT
    // The worker is the only writer. Keep all nine registry values together
    // across a transition. The last key (Temperature) can be absent.
    struct Publication {
        const OSSymbol *keys[9];
        OSDictionary *prior;
        bool restore;
    };
    bool install(const Publication &p,OSDictionary *values) {
        for (auto *key:p.keys) {
            auto *next=values->getObject(key);
            auto *now=getProperty(key);
            if (now==next || (next && now && next->isEqualTo(now))) continue;
            if (!next) removeProperty(key);
            else if (!setProperty(key,next)) return false;
        }
        return true;
    }
    static IOReturn publishLocked(OSObject *target,void *arg,void *,void *,void *) {
        auto *s=static_cast<Tb321fuBattery *>(target);
        auto &p=*static_cast<Publication *>(arg);
        if (p.restore) return s->install(p,p.prior)?kIOReturnSuccess:kIOReturnError;
        for (auto *key:p.keys) {
            auto *old=s->getProperty(key);
            if (old && !p.prior->setObject(key,old)) return kIOReturnNoMemory;
            if (key!=p.keys[8] && !s->properties->getObject(key)) return kIOReturnBadArgument;
        }
        if (s->install(p,s->properties)) return kIOReturnSuccess;
        s->install(p,p.prior);
        return kIOReturnError;
    }
    bool publishSample(const OSSymbol *fullKey) {
        if (!registrationRequested || !settingsChangedSinceUpdate) {
            updateStatus();
            return !settingsChangedSinceUpdate;
        }
        const auto *tempKey=OSSymbol::withCString(kIOPMPSBatteryTemperatureKey);
        auto *prior=OSDictionary::withCapacity(9);
        bool ok=false;
        if (tempKey && prior) {
            Publication p={{batteryInstalledKey,externalConnectedKey,chargingKey,fullKey,currentCapacityKey,
                            maxCapacityKey,voltageKey,timeRemainingKey,tempKey},prior,false};
            if (runPropertyAction(publishLocked,this,&p)==kIOReturnSuccess) {
                // XNU copies the same values and notifies clients outside the
                // registry lock. If its iterator failed, preserve the last sample.
                updateStatus();
                ok=!settingsChangedSinceUpdate;
                if (!ok) {
                    p.restore=true;
                    runPropertyAction(publishLocked,this,&p);
                }
            }
        }
        if (prior) prior->release();
        if (tempKey) tempKey->release();
        return ok;
    }
#endif
    bool matches(const char *key,unsigned value) {
        auto *n=OSDynamicCast(OSNumber,getProperty(key));
        return n && n->unsigned32BitValue()==value;
    }
    bool temperature(const Tb321fuBatteryReading &r) {
        if (!temperatureValid(r)) {
            // Do not leave a previous reading visible when a GET was lost.
            if (properties->getObject(kIOPMPSBatteryTemperatureKey) ||
                getProperty(kIOPMPSBatteryTemperatureKey)) {
                properties->removeObject(kIOPMPSBatteryTemperatureKey);
#if defined(TB321FU_BATTERY_SNAPSHOT) && TB321FU_BATTERY_SNAPSHOT
                if (!registrationRequested) removeProperty(kIOPMPSBatteryTemperatureKey);
#else
                removeProperty(kIOPMPSBatteryTemperatureKey);
#endif
                settingsChangedSinceUpdate=true;
            }
            return true;
        }
        const auto *key=OSSymbol::withCString(kIOPMPSBatteryTemperatureKey);
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
        // macOS powerd / System Settings expects deci-Kelvin (centi-C + 27315) / 10.
        const uint32_t tempVal=static_cast<uint32_t>((r.values[TbTemperature]+27315)/10);
#else
        const uint32_t tempVal=static_cast<uint32_t>(r.values[TbTemperature]);
#endif
        auto *n=OSNumber::withNumber(tempVal,32);
        const bool ok=key && n;
        if (ok) setPSProperty(key,n);
        if (n) n->release();
        if (key) key->release();
        return ok;
    }
public:
    // The base class retains and serializes the same objects as before.
    // Count requests only, without looking inside the caller's serializer.
    // No registry call, process lookup or allocation runs under the stats lock.
    bool serializeProperties(OSSerialize *output) const override {
        if (!sampleService || !powerServiceCaller())
            return IOPMPowerSource::serializeProperties(output);
        const unsigned before=snapshotRound();
        const bool result=IOPMPowerSource::serializeProperties(output);
        IOSimpleLockLock(guard);
        auto &s=counts.service;
        ++s.dicts;
        if (!result) ++s.failed;
        else if (before && before==verifiedRound) {
            ++s.stable;
            const auto &r=counts.last;
            if (r.values[TbOnline]) ++s.online;
            if (r.values[TbStatus]==1) ++s.charging;
            if (r.values[TbStatus]==4) ++s.full;
            if (temperatureValid(r)) ++s.temps;
            s.lastRound=before;
        }
        IOSimpleLockUnlock(guard);
        return result;
    }
    using IOPMPowerSource::copyProperty;
    OSPtr<OSObject> copyProperty(const char *key) const override {
        const unsigned field=sampleService?serviceField(key):0;
        if (!field || !powerServiceCaller()) return IOPMPowerSource::copyProperty(key);
        const unsigned before=snapshotRound();
        auto value=IOPMPowerSource::copyProperty(key);
        IOSimpleLockLock(guard);
        auto &s=counts.service;
        ++s.requests;
        if (value && before && before==verifiedRound) {
            ++s.hits;
            s.fields|=field;
            s.lastRound=before;
        }
        IOSimpleLockUnlock(guard);
        return value;
    }

#if defined(TB321FU_BATTERY_SNAPSHOT) && TB321FU_BATTERY_SNAPSHOT
    enum Disposition { First, Grouped, Same };
    bool publish(const Tb321fuBatteryReading &r,unsigned percent,Disposition *kind=nullptr) {
#else
    bool publish(const Tb321fuBatteryReading &r,unsigned percent) {
#endif
        const bool online=r.values[TbOnline]==1;
        const bool charging=r.values[TbStatus]==1;
        const bool full=r.values[TbStatus]==4;
        const unsigned mv=static_cast<unsigned>(r.values[TbVoltage]/1000);
        setBatteryInstalled(r.values[TbPresent]==1);
        setExternalConnected(online);
        setIsCharging(charging);
        setCurrentCapacity(percent);
        setMaxCapacity(100);
        setVoltage(mv);
        setTimeRemaining(0xffff);
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
        setExternalChargeCapable(online);
        setProperty("AppleRawExternalConnected",online?kOSBooleanTrue:kOSBooleanFalse);
        const uint32_t designMah=((r.valid&(1u<<TbDesignCap)) && r.values[TbDesignCap]>1000000)
            ? static_cast<uint32_t>(r.values[TbDesignCap]/1000) : 6550u;
        const uint32_t fullMah=((r.valid&(1u<<TbFullCap)) && r.values[TbFullCap]>1000000)
            ? static_cast<uint32_t>(r.values[TbFullCap]/1000) : designMah;
        const uint32_t rawCurMah=(fullMah*percent)/100u;
        setProperty("DesignCapacity",designMah,32);
        if ((r.valid&(1u<<TbCycleCount)) && r.values[TbCycleCount]>=0)
            setCycleCount(static_cast<unsigned>(r.values[TbCycleCount]));
        int ma=0;
        if (r.valid&(1u<<TbCurrent)) {
            ma=static_cast<int>(r.values[TbCurrent]/1000);
            setAmperage(ma);
            setProperty("InstantAmperage",static_cast<uint64_t>(static_cast<int64_t>(ma)),64);
        }
        setProperty("AppleRawCurrentCapacity",rawCurMah,32);
        setProperty("AppleRawMaxCapacity",fullMah,32);
        setProperty("NominalChargeCapacity",fullMah,32);
        updatePackAndBank(r,percent,mv,designMah,fullMah,rawCurMah,ma,full);
        setAdapterInfo(online?1:0);
        if (online) {
            if (OSDictionary *ad=OSDictionary::withCapacity(4)) {
                auto setU=[&](const char *k,uint32_t v){
                    if (OSNumber *num=OSNumber::withNumber(v,32)){ad->setObject(k,num);num->release();}
                };
                setU("Watts",15u); setU("AdapterVoltage",5000u); setU("Current",3000u);
                ad->setObject("IsWireless",kOSBooleanFalse);
                setProperty("AdapterDetails",ad);
                ad->release();
            }
        } else {
            removeProperty("AdapterDetails");
        }
#endif
        const OSSymbol *key=OSSymbol::withCString(kIOPMFullyChargedKey);
        if (!key) return false;
        setPSProperty(key,full?kOSBooleanTrue:kOSBooleanFalse);
#if defined(TB321FU_BATTERY_SNAPSHOT) && TB321FU_BATTERY_SNAPSHOT
        const bool ready=temperature(r);
        if (kind) *kind=!registrationRequested?First:(settingsChangedSinceUpdate?Grouped:Same);
        const bool applied=ready && publishSample(key);
        key->release();
        if (!applied || !matches(kIOPMPSTimeRemainingKey,0xffff)) {
            settingsChangedSinceUpdate=true;
            return false;
        }
#else
        key->release();
        if (!temperature(r)) return false;
        updateStatus();
#endif
        // Check the registry that clients read. Force a fresh copy next poll
        // after a failed update even if no input values change in between.
        if (!matches(kIOPMPSCurrentCapacityKey,percent) || !matches(kIOPMPSMaxCapacityKey,100) ||
            !matches(kIOPMPSVoltageKey,mv) ||
            getProperty(kIOPMPSBatteryInstalledKey)!=kOSBooleanTrue ||
            getProperty(kIOPMPSExternalConnectedKey)!=(online?kOSBooleanTrue:kOSBooleanFalse) ||
            getProperty(kIOPMPSIsChargingKey)!=(charging?kOSBooleanTrue:kOSBooleanFalse) ||
            getProperty(kIOPMFullyChargedKey)!=(full?kOSBooleanTrue:kOSBooleanFalse) ||
            (temperatureValid(r) ? !matches(kIOPMPSBatteryTemperatureKey,
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
                                            static_cast<uint32_t>((r.values[TbTemperature]+27315)/10))
#else
                                            static_cast<uint32_t>(r.values[TbTemperature]))
#endif
                                 : getProperty(kIOPMPSBatteryTemperatureKey)!=nullptr)) {
            settingsChangedSinceUpdate=true;
            return false;
        }
        if (sampleService) {
            // Registration itself can synchronously trigger the first read.
            IOSimpleLockLock(guard);
            if (linked && !counts.down) verifiedRound=counts.rounds;
            IOSimpleLockUnlock(guard);
        }
        if (!registrationRequested) {
            registerService(kIOServiceSynchronous);
            registrationRequested=true;
        }
        return (getState()&kIOServiceRegisteredState)!=0;
    }
};
OSDefineMetaClassAndStructors(Tb321fuBattery,IOPMPowerSource)

namespace {
void batteryWorker(void *,wait_result_t) {
    thread_set_thread_name(current_thread(),"tb321fu-battery");
    Tb321fuBattery *source=nullptr;
    unsigned consecutive=0,seen=0;
    for (;;) {
        IOSimpleLockLock(guard);
        const bool up=linked;
        const unsigned epoch=generation;
        IOSimpleLockUnlock(guard);
        if (!up) {IOSleep(500);continue;}
        if (epoch!=seen) {consecutive=0;seen=epoch;}
        Tb321fuBatteryReading reading={};
        for (unsigned k=0;k<TbFields;++k)
            if (!query(reading,epoch,k)) break;
        const int percent=tb321fu_battery_percent(&reading);
        const uint64_t roundAbs=mach_absolute_time();
        IOSimpleLockLock(guard);
        if (!linked || generation!=epoch) {IOSimpleLockUnlock(guard);continue;}
        verifiedRound=0;
        ++counts.rounds;
        lastRoundAbs=roundAbs;
        if (percent>=0) observe(counts,reading,consecutive>0);
        counts.last=reading;
        counts.percent=percent;
        counts.stage=percent>=0?3:-3;
        const tb321fupower::TbChgAction chgAct = tb321fupower::tbChargeLimitPlan(
            chgLimit, percent >= 0, reading.values[TbOnline] == 1,
            percent >= 0 ? static_cast<uint32_t>(percent) : 0u);
        const bool hwEn = (chgLimitHwEnabled != 0u);
        if (!hwEn && chgAct != tb321fupower::TB_CHG_NONE) {
            // Software/AppleSMC-advisory mode commits immediately; hardware mode commits ONLY on ADSP ACK.
            tb321fupower::tbChargeLimitCommit(chgLimit, chgAct);
        }
        IOSimpleLockUnlock(guard);
        if (hwEn && chgAct != tb321fupower::TB_CHG_NONE) {
            // Verified TB321FU qti_battery_charger.ko: op=0x31, prop=0x18 (24), val=1 pauses / val=0 resumes.
            const uint32_t val = (chgAct == tb321fupower::TB_CHG_PAUSE) ? 1u : 0u;
            if (sendBatterySet(epoch, 0x31u, 0x18u, val)) {
                IOSimpleLockLock(guard);
                tb321fupower::tbChargeLimitCommit(chgLimit, chgAct);
                IOSimpleLockUnlock(guard);
            }
        }
        consecutive=percent>=0?consecutive+1:0;
        if (mode==2 && consecutive>=2) {
            if (!source) {
                source=OSTypeAlloc(Tb321fuBattery);
                IOService *provider=IOService::getPlatform();
                if (!source || !provider || !source->init() || !source->attach(provider)) {
                    OSSafeReleaseNULL(source);
                } else if (!source->start(provider)) {
                    source->detach(provider);
                    OSSafeReleaseNULL(source);
                } else source->setName("TB321FU Battery");
            }
#if defined(TB321FU_BATTERY_SNAPSHOT) && TB321FU_BATTERY_SNAPSHOT
            Tb321fuBattery::Disposition kind=Tb321fuBattery::First;
            bool published=source && source->publish(reading,static_cast<unsigned>(percent),&kind);
            IOSimpleLockLock(guard);
            if (published) {
                ++counts.published;
                if (kind==Tb321fuBattery::First) ++counts.snapshot.first;
                else if (kind==Tb321fuBattery::Grouped) ++counts.snapshot.grouped;
                else ++counts.snapshot.same;
            } else ++counts.failedPublications;
#else
            bool published=source && source->publish(reading,static_cast<unsigned>(percent));
            IOSimpleLockLock(guard);
            if (published) ++counts.published;
            else ++counts.failedPublications;
#endif
            counts.stage=published?4:-4;
            IOSimpleLockUnlock(guard);
            // A registry failure must not permanently stop the GET worker.
        }
        IOSleep(10000);
    }
    (void)thread_terminate(current_thread());
}
}
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
namespace {
volatile uint64_t gSmcChargeState = 0;
volatile uint32_t gSmcCalls = 0;

bool smcHoldsEntitlement(task_t task, const char *name) {
    OSObject *value = IOUserClient::copyClientEntitlement(task, name);
    const bool held = value == kOSBooleanTrue;
    OSSafeReleaseNULL(value);
    return held;
}
}  // namespace

class AppleSMC : public IOService {
    OSDeclareDefaultStructors(AppleSMC)
    IOReturn openClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                        IOUserClient **handler);
public:
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                           IOUserClient **handler) override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) override;
};
OSDefineMetaClassAndStructors(AppleSMC, IOService)

class AppleSMCClient : public IOUserClient {
    OSDeclareDefaultStructors(AppleSMCClient)
    AppleSMC *fOwner = nullptr;
public:
    bool start(IOService *provider) override;
    IOReturn clientClose() override;
    void free() override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *dispatch,
                            OSObject *target, void *reference) override;
};
OSDefineMetaClassAndStructors(AppleSMCClient, IOUserClient)

IOReturn AppleSMC::openClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                              IOUserClient **handler) {
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;
    const bool check = tb321fupower::validSmcClientType(type) && owningTask;
    const bool soc = check && smcHoldsEntitlement(owningTask, "com.apple.private.iokit.soc-limit");
    const bool smc = check && smcHoldsEntitlement(owningTask, "com.apple.private.applesmc.user-access");
    const bool platform = check && task_get_platform_binary(owningTask) != 0;
    switch (tb321fupower::smcOpenStatus(type, soc, smc, platform)) {
    case tb321fupower::SmcOpenStatus::Allowed:
        break;
    case tb321fupower::SmcOpenStatus::Unsupported:
        return kIOReturnUnsupported;
    case tb321fupower::SmcOpenStatus::NotPrivileged:
    default:
        return kIOReturnNotPrivileged;
    }
    AppleSMCClient *client = OSTypeAlloc(AppleSMCClient);
    if (!client) return kIOReturnNoMemory;
    if (!client->initWithTask(owningTask, securityID, type, properties) || !client->attach(this)) {
        client->release();
        return kIOReturnError;
    }
    if (!client->start(this)) {
        client->detach(this);
        client->release();
        return kIOReturnError;
    }
    *handler = client;
    return kIOReturnSuccess;
}

IOReturn AppleSMC::newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                                 IOUserClient **handler) {
    return openClient(owningTask, securityID, type, properties, handler);
}

IOReturn AppleSMC::newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) {
    return openClient(owningTask, securityID, type, nullptr, handler);
}

bool AppleSMCClient::start(IOService *provider) {
    fOwner = OSDynamicCast(AppleSMC, provider);
    return fOwner && IOUserClient::start(provider);
}

IOReturn AppleSMCClient::clientClose() {
    __atomic_store_n(&fOwner, nullptr, __ATOMIC_RELEASE);
    if (!isInactive()) terminate();
    return kIOReturnSuccess;
}

void AppleSMCClient::free() {
    __atomic_store_n(&fOwner, nullptr, __ATOMIC_RELEASE);
    IOUserClient::free();
}

IOReturn AppleSMCClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *,
                                        OSObject *, void *) {
    if (!args) return kIOReturnBadArgument;
    __atomic_fetch_add(&gSmcCalls, 1u, __ATOMIC_RELAXED);
    const tb321fupower::SmcChargeState current =
        tb321fupower::unpackSmcChargeState(__atomic_load_n(&gSmcChargeState, __ATOMIC_ACQUIRE));
    const tb321fupower::SmcEndpointArgs request = {
        selector,
        args->structureInput,
        args->structureInputSize,
        args->structureOutput,
        args->structureOutputSize,
        args->scalarInputCount,
        args->scalarOutputCount,
        args->structureInputDescriptor != nullptr,
        args->structureOutputDescriptor != nullptr,
        !isInactive() && __atomic_load_n(&fOwner, __ATOMIC_ACQUIRE) != nullptr,
    };
    const tb321fupower::SmcEndpointResult result =
        tb321fupower::smcEndpointCall(request, current.limit, current.flags);
    if (result.status == tb321fupower::SmcCallStatus::BadArgument) return kIOReturnBadArgument;
    if (result.status == tb321fupower::SmcCallStatus::Unsupported) return kIOReturnUnsupported;
    if (result.apply) {
        __atomic_store_n(&gSmcChargeState,
                         tb321fupower::packSmcChargeState(result.value.limit, result.value.flags),
                         __ATOMIC_RELEASE);
        if (guard) {
            IOSimpleLockLock(guard);
            tb321fupower::tbChargeLimitSet(chgLimit, result.value.limit);
            IOSimpleLockUnlock(guard);
        }
    }
    args->structureOutputSize = result.outputSize;
    return kIOReturnSuccess;
}

static bool tb321fu_smc_start(IOService *owner) {
    if (!owner) return false;
    OSDictionary *match = IOService::serviceMatching("AppleSMC");
    IOService *existing = match ? IOService::copyMatchingService(match) : nullptr;
    OSSafeReleaseNULL(match);
    if (existing) {
        existing->release();
        return false;
    }
    AppleSMC *smc = OSTypeAlloc(AppleSMC);
    if (!smc || !smc->init()) {
        OSSafeReleaseNULL(smc);
        return false;
    }
    if (!smc->attach(owner)) {
        smc->release();
        return false;
    }
    smc->registerService();
    smc->release();
    IOLog("[TB321FU] AppleSMC bridge published (GET_KEY_FROM_INDEX=0xb8 + CHLS)\n");
    return true;
}

static uint32_t tb321fu_smc_calls_count(void) {
    return __atomic_load_n(&gSmcCalls, __ATOMIC_RELAXED);
}
#else
static uint32_t tb321fu_smc_calls_count(void) { return 0; }
#endif
extern "C" void tb321fu_battery_open(void) {
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    static volatile int opened=0;
    if (__atomic_exchange_n(&opened,1,__ATOMIC_ACQ_REL)) return;
    unsigned enabled=1, adspMode=2, chgHw=0, initCap=0;
    PE_parse_boot_argn("battery",&enabled,sizeof(enabled));
    PE_parse_boot_argn("adsp",&adspMode,sizeof(adspMode));
    PE_parse_boot_argn("charge-limit-hw",&chgHw,sizeof(chgHw));
    PE_parse_boot_argn("charge-limit",&initCap,sizeof(initCap));
    chgLimitHwEnabled = chgHw ? 1u : 0u;
    if (tb321fupower::tbChargeLimitValidPct(initCap)) {
        const uint32_t normCap = (initCap == 100u) ? 0u : initCap;
        tb321fupower::tbChargeLimitSet(chgLimit, normCap);
        __atomic_store_n(&gSmcChargeState, tb321fupower::packSmcChargeState(normCap, 0u), __ATOMIC_RELEASE);
    }
    if (!enabled || adspMode<2) return;
    mode=2;
    sampleService=false;
    void *mod=OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!mod) return;
    tb321fu_battery_static_init();
    if (OSMetaClass::postModLoad(mod)) return;
    // Publish AppleSMC immediately (fixes PerfPowerServices 100% CPU spin on GET_KEY_FROM_INDEX & powerd CHLS).
    (void)tb321fu_smc_start(IOService::getPlatform());
#else
    mode=tb321fu_setting("tb-bat",2);
    if(mode!=1 && mode!=2)return;
    unsigned seconds=0;
    PE_parse_boot_argn("tb321fu-capture-sec",&seconds,sizeof(seconds));
    if(tb321fu_setting("tb-dsp",2)!=2 || !tb321fu_dsp_duration(seconds))return;
    sampleService=serviceWindow(mode,seconds);
#endif
    guard=IOSimpleLockAlloc();
    if (!guard) return;
    counts.stage=-1;counts.percent=-1;
    wanted=TbFields;
    static const ShengAdspClient client={onState,onMessage};
    channel=sheng_adsp_channel("PMIC_RTR_ADSP_APPS",1024,4,0,&client,nullptr);
    if (!channel) return;
    counts.stage=2;
    thread_t thread=nullptr;
    if (kernel_thread_start(batteryWorker,nullptr,&thread)!=KERN_SUCCESS) {counts.stage=-2;return;}
    thread_deallocate(thread);
}

extern "C" int tb321fu_battery_set_charge_limit(uint32_t pct) {
    if (!tb321fupower::tbChargeLimitValidPct(pct)) return -1;
    if (guard) {
        IOSimpleLockLock(guard);
        tb321fupower::tbChargeLimitSet(chgLimit, pct);
        IOSimpleLockUnlock(guard);
    } else {
        tb321fupower::tbChargeLimitSet(chgLimit, pct);
    }
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    const uint32_t norm = (pct == 100u) ? 0u : pct;
    const tb321fupower::SmcChargeState cur =
        tb321fupower::unpackSmcChargeState(__atomic_load_n(&gSmcChargeState, __ATOMIC_ACQUIRE));
    __atomic_store_n(&gSmcChargeState, tb321fupower::packSmcChargeState(norm, cur.flags), __ATOMIC_RELEASE);
#endif
    return 0;
}

extern "C" uint32_t tb321fu_battery_get_charge_limit(void) {
    if (!guard) return chgLimit.limitPct;
    IOSimpleLockLock(guard);
    const uint32_t v = chgLimit.limitPct;
    IOSimpleLockUnlock(guard);
    return v;
}

// temp_ok refers to the last round. The thermal cache survives rejected rounds.
extern "C" int tb321fu_pack_json(char *out,size_t room) {
    if (!guard) return 0;
    IOSimpleLockLock(guard);
    const uint64_t roundAt=lastRoundAbs, tempAt=lastTempAbs;
    const unsigned rounds=counts.rounds;
    const bool up=linked, ok=counts.percent>=0 && temperatureValid(counts.last);
    const int32_t cache=__atomic_load_n(&tb321fu_battery_temp_mc,__ATOMIC_ACQUIRE);
    IOSimpleLockUnlock(guard);
    if (!roundAt) return 0;

    const uint64_t now=mach_absolute_time();
    uint64_t ns=0, cacheNs=0;
    absolutetime_to_nanoseconds(now-roundAt,&ns);
    if (tempAt) absolutetime_to_nanoseconds(now-tempAt,&cacheNs);
    return snprintf(out,room,
        ",\"pack\":{\"round\":%u,\"linked\":%d,\"age_ms\":%llu,\"temp_ok\":%d,\"cache_mc\":%d,\"cache_age_ms\":%lld}",
        rounds,up,ns/1000000ULL,ok,cache,tempAt ? static_cast<long long>(cacheNs/1000000ULL) : -1LL);
}

extern "C" unsigned tb321fu_battery_perf_report(char *out,size_t room) {
    if (!guard || !out || !room) return 0;
    IOSimpleLockLock(guard);
    const Stats s=counts;
    const tb321fupower::TbChargeLimitState cl = chgLimit;
    const uint32_t clSent = chgLimitCmdSent, clOk = chgLimitCmdOk, clErr = chgLimitCmdErr, clHw = chgLimitHwEnabled;
    IOSimpleLockUnlock(guard);
    const auto *v=s.last.values;
    const int n=snprintf(out,room,
        "TB321FU battery: stage=%d pct=%d status=%d present=%d mv=%d ma=%d temp_cC=%d online=%d cycles=%d design_mah=%d full_mah=%d up=%u rounds=%u pub=%d valid=0x%x smc_calls=%u chg_lim=(%u%%,p=%u,hw=%u,tx=%u,ok=%u,err=%u)\n",
        s.stage,s.percent,v[TbStatus],v[TbPresent],v[TbVoltage]/1000,v[TbCurrent]/1000,
        v[TbTemperature],v[TbOnline],v[TbCycleCount],v[TbDesignCap]/1000,v[TbFullCap]/1000,
        s.up,s.rounds,s.published,s.last.valid,tb321fu_smc_calls_count(),
        cl.limitPct,cl.paused?1u:0u,clHw,clSent,clOk,clErr);
    return (n>0 && static_cast<size_t>(n)<room)?static_cast<unsigned>(n):0;
}

extern "C" void tb321fu_battery_report(void) {
    if (!guard) return;
    IOSimpleLockLock(guard);
    const Stats s=counts;
    IOSimpleLockUnlock(guard);
    const auto *v=s.last.values;
    printf("[TB321FU-BATT] mode=%u stage=%d up=%u down=%u rounds=%u sent=%u replies=%u timeout=%u error=%u ignored=%u lost=%u late=%u published=%d\n",
            mode,s.stage,s.up,s.down,s.rounds,s.sent,s.accepted,s.timeout,s.errors,s.ignored,s.lost,s.late,s.published);
    printf("[TB321FU-BATT-GET] valid=%x status=%d present=%d capacity=%d uv=%d online=%d temp=%d ua=%d percent=%d\n",
            s.last.valid,v[TbStatus],v[TbPresent],v[TbCapacity],v[TbVoltage],v[TbOnline],v[TbTemperature],v[TbCurrent],s.percent);
    printf("[TB321FU-BATT-OBS] samples=%u online=%u charging=%u full=%u changes=%u/%u temp=%u/%d/%d failed=%u\n",
           s.samples,s.online,s.charging,s.full,s.cableChanges,s.statusChanges,
           s.temperatures,s.lowTemp,s.highTemp,s.failedPublications);
    if (sampleService) {
        const auto &c=s.service;
        printf("[TB321FU-BATT-SVC] dict=%u/%u failed=%u online=%u charging=%u full=%u temp=%u last=%u key=%u/%u mask=%x\n",
               c.stable,c.dicts,c.failed,c.online,c.charging,c.full,c.temps,c.lastRound,
               c.hits,c.requests,c.fields);
#if defined(TB321FU_BATTERY_SNAPSHOT) && TB321FU_BATTERY_SNAPSHOT
        printf("[TB321FU-BATT-SNAPSHOT] first=%u grouped=%u same=%u failed=%u\n",
               s.snapshot.first,s.snapshot.grouped,s.snapshot.same,s.failedPublications);
#endif
    }
}

#if defined(TB321FU_DESKTOP_USB)
extern "C" unsigned tb321fu_usb_power_round(void) {
    if(!guard || mode!=2)return 0;
    IOSimpleLockLock(guard);
    bool connected=linked && counts.up==1 && !counts.down && counts.rounds>=2 &&
        counts.published>0 && counts.percent>=0 && counts.last.values[TbOnline]==1 &&
        (counts.stage==3 || counts.stage==4);
    unsigned result=connected?counts.rounds:0;
    IOSimpleLockUnlock(guard);
    return result;
}
#endif
