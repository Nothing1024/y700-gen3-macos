// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU SM8650 DWC3 USB Device Controller (AppleUSBXDCI + AppleUSBDeviceNCM) for macOS 27.3 (26C5035r).
//
// Hardware invariants verified on live TB321FU:
//   1) Bootloader hands off DWC3 (0x0a60c000, GSNPSID 0x33313130, 64-bit AWIDTH 0x4020400a) with
//      GCC USB30_PRIM clocks/GDSC (0x00139000) running and external NXP eUSB2 repeater + PHY live.
//      Never reset QUSB2PHY_PRIM_BCR or touch SPMI/external I2C repeater registers.
//   2) Gunyah hypervisor pre-assigns USB SID 0x40 exclusively to Apps SMMU (0x15000000) Context Bank 4
//      (0x15084000, CBAR=0x1f000, CBA2R=1) and write-protects global SMR/S2CR/CBAR pages. Only CB4 is
//      programmed here with a 64 GiB L1 (1 GiB block) Normal WB-ISH identity table covering all low/high DRAM.
//   3) QSCRATCH HS_PHY_CTRL (0x0a6f8810) bit 20 asserts peripheral VBUS valid; GIC SPI 133 (INTID 165)
//      delivers DWC3 device events; "ncmBringup" + AppleUSBDeviceNCM brings up live Mac<->TB321FU CDC-NCM.

#include "OriginalUsbXdciABI.h"
#include "Tb321fuDisplayDomains.h"
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSKext.h>
#include <libkern/OSKextLib.h>
#include <kern/thread.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void tb321fu_usb27_static_init(void) __asm__("__GLOBAL__sub_I_Tb321fuUsbMacos27.cpp");

extern "C" {
int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
int armcpu_spi_mask(uint32_t, bool);
void tb321fu_ramoops_flush(void);

volatile int32_t tb321fu_usb27_stage = 0;
volatile uint32_t tb321fu_usb27_irqs = 0;
volatile uint32_t tb321fu_usb27_power_ons = 0;
volatile uint32_t tb321fu_usb27_resets = 0;
volatile uint32_t tb321fu_usb27_maps = 0;
}

namespace {

constexpr uint64_t kGccUsb30    = 0x00139000ULL;
constexpr uint64_t kDwc3Apple   = 0x0a60c000ULL;
constexpr uint64_t kQscratchPage= 0x0a6f8000ULL; // QSCRATCH @ 0x0a6f8800 (offset +0x800 in page)
constexpr uint64_t kAppsSmmuGr0 = 0x15000000ULL;
constexpr uint64_t kAppsSmmuGr1 = 0x15001000ULL;
constexpr uint64_t kAppsSmmuCb4 = 0x15084000ULL;
constexpr uint32_t kUsbIntId    = 32u + 133u;    // GIC SPI 133 -> INTID 165
constexpr uint32_t kVbusValid   = 1u << 20;      // QSCRATCH HS_PHY_CTRL (+0x810) bit 20
constexpr uint32_t kCbFaultMask = 0xc00001feu;

inline void barrier() { __asm__ volatile("dsb sy; isb" ::: "memory"); }

struct Page {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *p = nullptr;
    bool open(uint64_t pa, bool writable) {
        IODeviceMemory *mem = IODeviceMemory::withRange(pa, 4096);
        if (!mem) return false;
        const IOOptionBits opts = kIOMapAnywhere | kIOMapInhibitCache | (writable ? 0u : kIOMapReadOnly);
        map = mem->map(opts);
        mem->release();
        if (!map || map->getPhysicalAddress() != pa || map->getLength() != 4096) return false;
        p = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        return p != nullptr;
    }
    uint32_t get(unsigned off) const { return p[off >> 2]; }
    void set(unsigned off, uint32_t v) { p[off >> 2] = v; }
};

Page gGcc, gDwc3, gQscratch, gSmmuGr0, gSmmuGr1, gSmmuCb4;
IOBufferMemoryDescriptor *gL1Table = nullptr;
uint64_t gL1TablePa = 0;
uint32_t gEventServed = 0;  // the driver has acknowledged a USB event since the last interrupt

void setStage(int32_t st) {
    __atomic_store_n(&tb321fu_usb27_stage, st, __ATOMIC_RELEASE);
}

bool clocksRunning() {
    auto branchOn = [](uint32_t v) { return (v & 0x80000001u) == 1u; };
    return !(gGcc.get(0x00) & 1u) &&
           gGcc.get(0x04) != ~0u &&
           (gGcc.get(0x04) >> 31) &&
           branchOn(gGcc.get(0x18)) &&
           branchOn(gGcc.get(0x24)) &&
           branchOn(gGcc.get(0x28));
}

bool ensureDwc3Halted() {
    const uint32_t id = gDwc3.get(0x120);
    if ((id >> 16) != 0x3331u && (id >> 16) != 0x3332u && (id >> 16) != 0x5533u) return false;
    // Ensure device controller is halted before switching CB4 Stage-1 translation.
    if (gDwc3.get(0x704) & (1u << 31)) {
        gDwc3.set(0x704, gDwc3.get(0x704) & ~(1u << 31));
        barrier();
    }
    for (unsigned i = 0; i < 500; ++i) {
        if ((gDwc3.get(0x70c) & (1u << 22)) && !(gDwc3.get(0x704) & 0xc0000000u)) return true;
        IODelay(100);
    }
    return (gDwc3.get(0x70c) & (1u << 22)) != 0;
}

bool programCb4Identity() {
    const uint32_t cr0 = gSmmuGr0.get(0x00);
    const uint32_t idr0 = gSmmuGr0.get(0x20);
    const uint32_t gfsr = gSmmuGr0.get(0x48);
    if ((cr0 & 1u) != 0u || idr0 != 0x4c017e6bu) {
        printf("[TB321FU-USB27] SMMU global not ready: cr0=0x%x idr0=0x%x gfsr=0x%x\n", cr0, idr0, gfsr);
        return false;
    }
    Tb321fuDomain dom{};
    if (!tb321fu_domain(gSmmuGr0, gSmmuGr1, gSmmuCb4, 4u, 0x40u, dom) ||
        dom.cbar != 0x1f000u || dom.cba2r != 1u) {
        printf("[TB321FU-USB27] unexpected CB4 domain: users=%u matches=%u stream=%u ctl=0x%x cbar=0x%x cba2r=0x%x fsr=0x%x\n",
               dom.users, dom.matches, dom.stream, dom.control, dom.cbar, dom.cba2r, dom.fsr);
        return false;
    }
    gL1Table = IOBufferMemoryDescriptor::withOptions(
        static_cast<IOOptionBits>(kIODirectionInOut) |
        static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        4096, 4096);
    if (!gL1Table || gL1Table->prepare() != kIOReturnSuccess) {
        printf("[TB321FU-USB27] gL1Table alloc/prepare failed\n");
        return false;
    }
    IOByteCount segLen = 0;
    gL1TablePa = gL1Table->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
    if (!gL1TablePa || segLen < 4096 || (gL1TablePa >> 36) != 0) {
        printf("[TB321FU-USB27] bad gL1TablePa=0x%llx segLen=0x%llx\n",
               static_cast<unsigned long long>(gL1TablePa), static_cast<unsigned long long>(segLen));
        return false;
    }

    uint64_t *l1 = static_cast<uint64_t *>(gL1Table->getBytesNoCopy());
    memset(l1, 0, 4096);
    // T0SZ=28 -> 36-bit (64 GiB) L1 table with 1 GiB blocks (2 GiB .. 64 GiB Normal WB-ISH RW AF).
    for (uint64_t gi = 2; gi < 64; ++gi) {
        l1[gi] = (gi << 30) | (1ULL << 10) | (3ULL << 8) | (1ULL << 6) | (0ULL << 2) | 1ULL;
    }
    for (uintptr_t a = reinterpret_cast<uintptr_t>(l1); a < reinterpret_cast<uintptr_t>(l1) + 4096u; a += 64u) {
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    }
    barrier();

    // Disable CB4 M bit if previously enabled, clear any stale FSR, program L1 table, sync TLB, enable Stage-1.
    if (gSmmuCb4.get(0x00) & 1u) {
        gSmmuCb4.set(0x00, 0xe0u);
        barrier();
    }
    gSmmuCb4.set(0x58, gSmmuCb4.get(0x58));
    gSmmuCb4.set(0x10, 0x38001u); // TCR2: OAS=1 (36-bit), SEP=7
    gSmmuCb4.set(0x30, 28u | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23)); // TCR: T0SZ=28, 4K, WB-ISH, EPD1
    gSmmuCb4.set(0x20, static_cast<uint32_t>(gL1TablePa));
    gSmmuCb4.set(0x24, static_cast<uint32_t>(gL1TablePa >> 32));
    gSmmuCb4.set(0x28, 0u);
    gSmmuCb4.set(0x2c, 0u);
    gSmmuCb4.set(0x38, 0xffu);    // MAIR0 Attr0 = Normal WB-RWA
    gSmmuCb4.set(0x3c, 0u);
    barrier();
    gSmmuCb4.set(0x618, 0u);      // TLBIALL
    gSmmuCb4.set(0x610, 0u);      // TLBIASID
    gSmmuCb4.set(0x7f0, 0u);      // TLBSYNC
    barrier();
    for (unsigned i = 0; i < 10000 && (gSmmuCb4.get(0x7f4) & 1u); ++i) IODelay(5);
    gSmmuCb4.set(0x58, gSmmuCb4.get(0x58));
    if (gSmmuCb4.get(0x58) & kCbFaultMask) {
        printf("[TB321FU-USB27] CB4 pre-enable fault fsr=0x%x\n", gSmmuCb4.get(0x58));
        return false;
    }
    // SCTLR: M=1, TRE=1, AFE=1, CFRE=1, ASIDPNE=1 (0x1027, local fault termination, no shared global IRQ)
    constexpr uint32_t kCbSctlrEnable = 1u | (1u << 1) | (1u << 2) | (1u << 5) | (1u << 12);
    gSmmuCb4.set(0x00, kCbSctlrEnable);
    barrier();
    __atomic_store_n(&tb321fu_usb27_maps, 62u, __ATOMIC_RELEASE);
    const uint32_t ctlAfter = gSmmuCb4.get(0x00);
    const uint32_t fsrAfter = gSmmuCb4.get(0x58);
    printf("[TB321FU-USB27] CB4 enabled: cr0=0x%x gfsr=0x%x pa=0x%llx ctl=0x%x fsr=0x%x\n",
           cr0, gfsr, static_cast<unsigned long long>(gL1TablePa), ctlAfter, fsrAfter);
    return (ctlAfter & 0x21u) == 0x21u && !(fsrAfter & kCbFaultMask);
}

void setVbusOverride(bool on) {
    if (!gQscratch.p) return;
    const uint32_t cur = gQscratch.get(0x810);
    gQscratch.set(0x810, on ? (cur | kVbusValid) : (cur & ~kVbusValid));
    barrier();
}

static IOPMPowerState gNubPowerStates[2] = {
    {kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
};

}  // namespace

class Tb321fuUsbNub27 : public IOService {
    OSDeclareDefaultStructors(Tb321fuUsbNub27)
    IOInterruptAction action = nullptr;
    OSObject *target = nullptr;
    void *refcon = nullptr;
    bool enabled = false;
    bool lineAttached = false;
    uint32_t unserved = 0;  // interrupts since boot that led to no such event

    static void primaryIrq(void *ctx) {
        auto *self = static_cast<Tb321fuUsbNub27 *>(ctx);
        __atomic_add_fetch(&tb321fu_usb27_irqs, 1u, __ATOMIC_RELAXED);
        // Storm guard: an interrupt that led to real work does not count towards the limit.
        if (self && !__atomic_exchange_n(&gEventServed, 0u, __ATOMIC_RELAXED)) ++self->unserved;
        if (!self || self->unserved > 2000000u) {
            armcpu_spi_mask(kUsbIntId, true);
            return;
        }
        IOInterruptAction fn = __atomic_load_n(&self->action, __ATOMIC_ACQUIRE);
        if (fn && __atomic_load_n(&self->enabled, __ATOMIC_ACQUIRE)) {
            fn(self->target, self->refcon, self, 0);
        } else {
            armcpu_spi_mask(kUsbIntId, true);
        }
    }

public:
    IOReturn setPowerState(unsigned long, IOService *) override { return IOPMAckImplied; }

    void startPm() {
        PMinit();
        if (IOService *root = getPMRootDomain()) {
            root->joinPMtree(this);
        }
        registerPowerDriver(this, gNubPowerStates, 2);
        makeUsable();
        changePowerStateToPriv(1);
    }

    IOReturn getInterruptType(int source, int *type) override {
        if (source != 0 || !type) return kIOReturnNoInterrupt;
        *type = kIOInterruptTypeLevel;
        return kIOReturnSuccess;
    }

    IOReturn registerInterrupt(int source, OSObject *owner, IOInterruptAction handler, void *context) override {
        if (source != 0 || !owner || !handler) return kIOReturnNoInterrupt;
        if (__atomic_load_n(&action, __ATOMIC_ACQUIRE)) return kIOReturnNoResources;
        target = owner;
        refcon = context;
        __atomic_store_n(&enabled, false, __ATOMIC_RELEASE);
        __atomic_store_n(&action, handler, __ATOMIC_RELEASE);
        if (!lineAttached) {
            if (armcpu_spi_attach(kUsbIntId, false, primaryIrq, this, nullptr, nullptr) != 0) {
                __atomic_store_n(&action, static_cast<IOInterruptAction>(nullptr), __ATOMIC_RELEASE);
                return kIOReturnNoResources;
            }
            lineAttached = true;
        }
        armcpu_spi_mask(kUsbIntId, true);
        return kIOReturnSuccess;
    }

    IOReturn unregisterInterrupt(int source) override {
        if (source != 0) return kIOReturnNoInterrupt;
        __atomic_store_n(&enabled, false, __ATOMIC_RELEASE);
        armcpu_spi_mask(kUsbIntId, true);
        __atomic_store_n(&action, static_cast<IOInterruptAction>(nullptr), __ATOMIC_RELEASE);
        target = nullptr;
        refcon = nullptr;
        return kIOReturnSuccess;
    }

    IOReturn enableInterrupt(int source) override {
        if (source != 0 || !__atomic_load_n(&action, __ATOMIC_ACQUIRE)) return kIOReturnNoInterrupt;
        __atomic_store_n(&enabled, true, __ATOMIC_RELEASE);
        return armcpu_spi_mask(kUsbIntId, false) ? kIOReturnNotReady : kIOReturnSuccess;
    }

    IOReturn disableInterrupt(int source) override {
        if (source != 0) return kIOReturnNoInterrupt;
        __atomic_store_n(&enabled, false, __ATOMIC_RELEASE);
        return armcpu_spi_mask(kUsbIntId, true) ? kIOReturnNotReady : kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(Tb321fuUsbNub27, IOService)

class Tb321fuXdci27 : public AppleUSBXDCI {
    OSDeclareDefaultStructors(Tb321fuXdci27)

    uint32_t readReg(uint32_t off) {
        return (*reinterpret_cast<volatile uint32_t **>(reinterpret_cast<uint8_t *>(this) + 0x450))[off / 4];
    }
    void writeReg(uint32_t off, uint32_t val) {
        (*reinterpret_cast<volatile uint32_t **>(reinterpret_cast<uint8_t *>(this) + 0x450))[off / 4] = val;
        barrier();
    }

public:
    bool start(IOService *provider) override {
        uint8_t *self = reinterpret_cast<uint8_t *>(this);
        IOMemoryMap *map = provider->mapDeviceMemoryWithIndex(0, kIOMapInhibitCache);
        if (!map || map->getPhysicalAddress() != kDwc3Apple || map->getLength() != 4096) {
            OSSafeReleaseNULL(map);
            return false;
        }
        *reinterpret_cast<IOMemoryMap **>(self + 0x448) = map;
        *reinterpret_cast<uint64_t *>(self + 0x450) = map->getVirtualAddress();
        return AppleUSBXDCI::start(provider);
    }

    // Every register write of the driver. It acknowledges each event it takes with a write to GEVNTCOUNT(0).
    void XDCI_WRITE(uint32_t off, uint32_t val) override {
        if (off == 0x40cu && val) __atomic_store_n(&gEventServed, 1u, __ATOMIC_RELAXED);
        AppleUSBXDCI::XDCI_WRITE(off, val);
    }

    bool XDCI_KEEP_CONFIGURATIONS() override { return false; }
    bool XDCI_TRANSPORT_ACTIVE() override { return true; }
    uint32_t XDCI_DESIRED_POWER() override { return 4u; }

    IOReturn XDCI_POWER_ON() override {
        __atomic_add_fetch(&tb321fu_usb27_power_ons, 1u, __ATOMIC_RELAXED);
        setVbusOverride(true);
        return kIOReturnSuccess;
    }

    IOReturn XDCI_POWER_OFF() override {
        return kIOReturnSuccess;
    }

    void XDCI_PARAMETERS() override {
        uint32_t *fields = reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(this) + 0x2628);
        fields[0] = 1;
        fields[1] = 0;
        fields[2] = 4;
        fields[3] = 4;
    }

    IOReturn XDCI_CONTROLLER_RESET() override {
        __atomic_add_fetch(&tb321fu_usb27_resets, 1u, __ATOMIC_RELAXED);
        const IOReturn rc = AppleUSBXDCI::XDCI_CONTROLLER_RESET();
        if (rc != kIOReturnSuccess) return rc;
        uint32_t *fields = reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(this) + 0x2628);
        const uint32_t gctl = readReg(0x110);
        fields[1] = gctl >> 19;
        // Force Device mode (PRTCAPDIR = 2) + DSBLCLKGTNG (bit 0) without core soft reset.
        writeReg(0x110, (gctl & ~(3u << 12)) | (2u << 12) | 1u);
        const uint32_t hw0 = readReg(0x140), hw6 = readReg(0x158), hw7 = readReg(0x15c);
        const uint32_t mdwidth = ((hw0 >> 8) & 0xffu) | (((hw6 >> 8) & 3u) << 8);
        const uint32_t ram2 = hw7 >> 16;
        uint32_t nump = (ram2 * mdwidth / 8u > 40u) ? ((ram2 * mdwidth / 8u - 40u) / 1024u) : 1u;
        fields[2] = nump > 16u ? 16u : (nump ? nump : 1u);
        // Never suspend the inherited eUSB2 HS PHY clock from the DWC3 core.
        writeReg(0x200, readReg(0x200) & ~((1u << 6) | (1u << 8)));
        writeReg(0x2c0, readReg(0x2c0) & ~(1u << 17));
        // High-speed operation over the inherited eUSB2 PHY + NXP repeater.
        writeReg(0x700, readReg(0x700) & ~7u);
        setVbusOverride(true);
        return kIOReturnSuccess;
    }

    uint32_t XDCI_PERIODIC_USAGE() override {
        return *reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(this) + 0x58c) != 0;
    }
    void XDCI_PERIODIC_SET(uint32_t) override {}
};
OSDefineMetaClassAndStructors(Tb321fuXdci27, AppleUSBXDCI)

namespace {

void usb27Worker(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "tb321fu-usb27");
    // Let early IOKit, GPU RPMh, and IOBSD finish initializing first.
    IOSleep(2500);
    printf("[TB321FU-USB27] worker wake\n");
    setStage(1);
    if (!gGcc.open(kGccUsb30, false) || !clocksRunning()) {
        printf("[TB321FU-USB27] GCC USB30 clocks not handed off\n");
        setStage(-1);
        thread_terminate(current_thread());
        return;
    }
    if (!gDwc3.open(kDwc3Apple, true) || !gQscratch.open(kQscratchPage, true) ||
        !gSmmuGr0.open(kAppsSmmuGr0, false) || !gSmmuGr1.open(kAppsSmmuGr1, false) ||
        !gSmmuCb4.open(kAppsSmmuCb4, true)) {
        printf("[TB321FU-USB27] MMIO map failed\n");
        setStage(-2);
        thread_terminate(current_thread());
        return;
    }
    setStage(2);
    if (!ensureDwc3Halted()) {
        printf("[TB321FU-USB27] DWC3 halt check failed: id=0x%x dctl=0x%x dsts=0x%x\n",
               gDwc3.get(0x120), gDwc3.get(0x704), gDwc3.get(0x70c));
        setStage(-3);
        thread_terminate(current_thread());
        return;
    }
    setStage(3);
    if (!programCb4Identity()) {
        printf("[TB321FU-USB27] CB4 Stage-1 setup failed: ctl=0x%x fsr=0x%x\n",
               gSmmuCb4.get(0x00), gSmmuCb4.get(0x58));
        setStage(-4);
        thread_terminate(current_thread());
        return;
    }
    setVbusOverride(true);
    setStage(4);

    const OSReturn xdciLoaded = OSKextLoadKextWithIdentifier("com.apple.driver.AppleUSBXDCI");
    if (xdciLoaded != kOSReturnSuccess && xdciLoaded != kOSKextReturnStartStopError) {
        printf("[TB321FU-USB27] AppleUSBXDCI kext load failed: 0x%x\n", xdciLoaded);
        setStage(-5);
        thread_terminate(current_thread());
        return;
    }
    (void)OSKext::loadKextWithIdentifier("com.apple.iokit.IOUSBDeviceFamily",
        true, false, kOSKextExcludeNone, kOSKextExcludeNone, nullptr);
    (void)OSKext::loadKextWithIdentifier("com.apple.driver.AppleUSBDeviceNCM",
        true, false, kOSKextExcludeNone, kOSKextExcludeNone, nullptr);
    (void)OSKext::loadKextWithIdentifier("com.apple.driver.AppleUSBDeviceMux",
        true, false, kOSKextExcludeNone, kOSKextExcludeNone, nullptr);

    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        setStage(-6);
        thread_terminate(current_thread());
        return;
    }
    tb321fu_usb27_static_init();
    if (OSMetaClass::postModLoad(handle)) {
        setStage(-7);
        thread_terminate(current_thread());
        return;
    }
    setStage(5);

    char cfgMode[24] = "ncmBringup";
    PE_parse_boot_argn("usb-cfg", cfgMode, sizeof(cfgMode));
    cfgMode[sizeof(cfgMode) - 1] = '\0';

    OSData *zero = OSData::withBytes("\0\0\0\0", 1);
    IODeviceMemory *range = IODeviceMemory::withRange(kDwc3Apple, 4096);
    const OSObject *rangeObj = range;
    OSArray *ranges = range ? OSArray::withObjects(&rangeObj, 1) : nullptr;
    Tb321fuUsbNub27 *nub = OSTypeAlloc(Tb321fuUsbNub27);
    IOService *platform = IOService::getPlatform();
    if (!nub || !nub->init() || !ranges || !zero || !platform) {
        setStage(-8);
        thread_terminate(current_thread());
        return;
    }
    nub->setDeviceMemory(ranges);
    nub->setName("usb-drd0");
    nub->setProperty("bus-number", zero);
    nub->setProperty("configuration-string", cfgMode, static_cast<unsigned>(strlen(cfgMode) + 1u));
    nub->setProperty("u1-init-disable", true);
    nub->setProperty("u2-init-disable", true);
    if (!nub->attach(platform)) {
        setStage(-9);
        thread_terminate(current_thread());
        return;
    }
    nub->startPm();
    nub->registerService();
    OSSafeReleaseNULL(ranges);
    OSSafeReleaseNULL(range);
    OSSafeReleaseNULL(zero);
    setStage(6);

    Tb321fuXdci27 *ctrl = OSTypeAlloc(Tb321fuXdci27);
    if (!ctrl || !ctrl->init() || !ctrl->attach(nub)) {
        setStage(-10);
        thread_terminate(current_thread());
        return;
    }
    if (!ctrl->start(nub)) {
        ctrl->detach(nub);
        setStage(-11);
        thread_terminate(current_thread());
        return;
    }
    setStage(7);

    if (IOService *res = IOService::getResourceService()) {
        res->setProperty("AppleUSBCableType", "USBHost");
    }
    const uint32_t before = __atomic_load_n(&tb321fu_usb27_power_ons, __ATOMIC_ACQUIRE);
    (void)ctrl->changePowerStateTo(4);
    for (unsigned w = 0; w < 20 && __atomic_load_n(&tb321fu_usb27_power_ons, __ATOMIC_ACQUIRE) == before; ++w) {
        IOSleep(15);
    }
    if (__atomic_load_n(&tb321fu_usb27_power_ons, __ATOMIC_ACQUIRE) == before) {
        (void)ctrl->powerStateWillChangeTo(kIOPMPowerOn, 4, ctrl);
        (void)ctrl->setPowerState(4, ctrl);
        (void)ctrl->powerStateDidChangeTo(kIOPMPowerOn, 4, ctrl);
    }
    setStage(8);
    printf("[TB321FU-USB27] READY: cfg=%s id=0x%x cb4=0x%x pwrOn=%u resets=%u irqs=%u\n",
           cfgMode, gDwc3.get(0x120), gSmmuCb4.get(0x00),
           __atomic_load_n(&tb321fu_usb27_power_ons, __ATOMIC_ACQUIRE),
           __atomic_load_n(&tb321fu_usb27_resets, __ATOMIC_ACQUIRE),
           __atomic_load_n(&tb321fu_usb27_irqs, __ATOMIC_RELAXED));
    tb321fu_ramoops_flush();
    thread_terminate(current_thread());
}

}  // namespace

extern "C" void tb321fu_usb_macos27_start(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("usb", &enabled, sizeof(enabled)) || !enabled) return;
    static volatile uint32_t started = 0;
    if (__atomic_exchange_n(&started, 1u, __ATOMIC_ACQ_REL)) return;
    thread_t th = THREAD_NULL;
    if (kernel_thread_start(usb27Worker, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    }
}
