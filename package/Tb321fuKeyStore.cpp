// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU AppleKeyStoreState platform hooks (no SEP; software state & wrapping keyed by /chosen/unique-chip-id).
#include <IOKit/IOService.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSKext.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>

extern kmod_info_t g_kernel_kmod_info;
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
extern "C" void native_keyevents_static_init(void) __asm__("__GLOBAL__sub_I_Tb321fuKeyStoreStandIn.cpp");
#else
extern "C" void native_keyevents_static_init(void) __asm__("__GLOBAL__sub_I_NativeKeyStoreEvents.cpp");
#endif
extern "C" IOService *native_keyevents_allocate(void);

extern "C" {
volatile uint32_t native_keyevents_stage = 0;
volatile uint32_t native_keyevents_refused_opens = 0;
volatile int native_keyevents_status = -1;
volatile uint64_t native_keyevents_service = 0;
volatile uint32_t native_aks_opens = 0;
volatile uint32_t native_aks_calls = 0;
volatile uint32_t native_aks_devid_len = 0;

void native_keyevents_open_refused(void) {
    native_keyevents_refused_opens = native_keyevents_refused_opens + 1;
}

bool native_aks_state_enabled(void) {
    static int cached = -1;
    if (cached < 0) {
        unsigned value = 0;
        cached = PE_parse_boot_argn("aks", &value, sizeof(value)) && value == 1;
    }
    return cached == 1;
}

// aks-sls=<n>: reported lock state (0 = unlocked, 3 = MobileKeyBag "no passcode").
uint32_t native_aks_lock_state(void) {
    static int cached = -1;
    if (cached < 0) {
        unsigned value = 0;
        if (!PE_parse_boot_argn("aks-sls", &value, sizeof(value)) || value > 7) value = 0;
        cached = (int)value;
    }
    return (uint32_t)cached;
}

size_t native_aks_device_id(uint8_t *out, size_t capacity) {
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    OSData *id = chosen ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
    size_t n = 0;
    if (id && id->getLength() >= 8 && id->getLength() <= capacity) {
        const uint8_t *bytes = static_cast<const uint8_t *>(id->getBytesNoCopy());
        bool nonzero = false;
        for (unsigned i = 0; i < id->getLength(); ++i) {
            out[i] = bytes[i];
            nonzero |= (bytes[i] != 0);
        }
        if (nonzero) n = id->getLength();
    }
    if (chosen) chosen->release();
    native_aks_devid_len = static_cast<uint32_t>(n);
    return n;
}

void native_aks_opened(void) {
    native_aks_opens = native_aks_opens + 1;
}

void native_aks_call(uint32_t selector, int32_t result) {
    (void)selector;
    (void)result;
    native_aks_calls = native_aks_calls + 1;
}

void native_keystore_probe(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("offline-key-events", &enabled, sizeof(enabled)) || enabled != 1 ||
        native_keyevents_stage) {
        return;
    }
    native_keyevents_stage = 1;
    native_keyevents_status = kIOReturnNotPermitted;

    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (!chosen) {
        native_keyevents_status = kIOReturnNoDevice;
        return;
    }
    OSData *data = OSDynamicCast(OSData, chosen->getProperty("ephemeral-storage"));
    uint32_t ephemeral = 0;
    if (data && data->getLength() == sizeof(ephemeral)) {
        memcpy(&ephemeral, data->getBytesNoCopy(), sizeof(ephemeral));
    }
    OSSafeReleaseNULL(chosen);

    if (ephemeral != 1 && !native_aks_state_enabled()) {
        return;
    }
    const OSSymbol *name = OSSymbol::withCString("AppleKeyStore");
    bool absent = name && !OSMetaClass::getMetaClassWithName(name);
    OSSafeReleaseNULL(name);
    if (!absent) return;

    IOService *provider = IOService::getResourceService();
    if (!provider) return;

    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return;
    native_keyevents_static_init();
    native_keyevents_status = OSMetaClass::postModLoad(handle);
    if (native_keyevents_status) return;

    native_keyevents_stage = 2;
    IOService *service = native_keyevents_allocate();
    bool initialized = service && service->init();
    bool attached = initialized && service->attach(provider);
    bool started = attached && service->start(provider);
    if (!started) {
        if (attached) service->detach(provider);
        OSSafeReleaseNULL(service);
        native_keyevents_status = kIOReturnError;
        return;
    }
    uint8_t devIdProbe[16] = {};
    (void)native_aks_device_id(devIdProbe, sizeof(devIdProbe));
    native_keyevents_service = reinterpret_cast<uintptr_t>(service);
    native_keyevents_status = kIOReturnSuccess;
    native_keyevents_stage = 3;
    IOLog("[TB321FU] AppleKeyStore published: stage=%u status=%d aks=%u sls=%u devid_len=%u\n",
          native_keyevents_stage, native_keyevents_status,
          native_aks_state_enabled() ? 1U : 0U, native_aks_lock_state(), native_aks_devid_len);
}
}
