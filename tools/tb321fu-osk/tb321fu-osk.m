// SPDX-License-Identifier: BSD-2-Clause-Patent
// tb321fu-osk: event-driven LaunchAgent that shows macOS's native Accessibility Keyboard
// when no external physical keyboard is attached, and hides it when one connects.
// Runs in both LoginWindow and Aqua sessions via /Library/LaunchAgents/org.tb321fu.osk.plist.
// Requires entitlement: com.apple.private.accessibility.visuals = true.
//
// CLI:
//   tb321fu-osk --probe | --once | --show | --hide | --toggle [--stderr]
#import <Foundation/Foundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/hid/IOHIDKeys.h>
#include <IOKit/hid/IOHIDUsageTables.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <notify.h>
#include <os/log.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "Tb321fuOskPolicy.h"

#define APP_ID "org.tb321fu.osk"
#define PREFS_NOTIFY APP_ID ".prefs"
#define UA_DOMAIN CFSTR("com.apple.universalaccess")
#define UA_CHANGED CFSTR("UniversalAccessDomainAssistiveControlSettingsDidChangeNotification")

typedef Boolean (*UABoolGetFn)(void);
typedef void (*UAVirtualKeyboardSetFn)(Boolean enabled,
                                       Boolean dwell,
                                       Boolean startStopAssistiveControl,
                                       Boolean startStopDwell);

typedef struct {
    bool ready;
    const char *library;
    UABoolGetFn isEnabled;
    UAVirtualKeyboardSetFn setEnabled;
    UABoolGetFn switchControlEnabled;
    UABoolGetFn outsideLoginWindow;
    char error[160];
} UaBackend;

typedef struct {
    uint64_t regId;
    uint32_t primaryUsagePage;
    uint32_t primaryUsage;
    char transport[64];
    char product[128];
} ExternalKeyboard;

static os_log_t gLog;
static bool gStderr = false;
static bool gRunning = false;
static UaBackend gUa;
static Tb321fuOskPolicy gPolicy;
static IONotificationPortRef gPort = NULL;
static io_iterator_t gHidMatchIter = 0;
static io_iterator_t gHidTermIter = 0;
enum { kMaxExternalKeyboards = 32 };
static ExternalKeyboard gExternals[kMaxExternalKeyboards];
static unsigned gExternalCount = 0;

static void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void note(const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (gLog) os_log(gLog, "%{public}s", line);
    if (gStderr) fprintf(stderr, "tb321fu-osk: %s\n", line);
}

static bool loadUaBackend(void) {
    static const char *const kLibs[] = {
        "/System/Library/PrivateFrameworks/UniversalAccess.framework/Frameworks/UniversalAccessCore.framework/UniversalAccessCore",
        "/System/Library/PrivateFrameworks/UniversalAccess.framework/UniversalAccess",
        "/usr/lib/libUniversalAccess.dylib",
    };
    memset(&gUa, 0, sizeof(gUa));
    for (size_t i = 0; i < sizeof(kLibs) / sizeof(kLibs[0]); ++i) {
        void *handle = dlopen(kLibs[i], RTLD_LAZY | RTLD_LOCAL);
        if (!handle) continue;
        UABoolGetFn isEn = (UABoolGetFn)dlsym(handle, "UAVirtualKeyboardIsEnabled");
        UAVirtualKeyboardSetFn setEn = (UAVirtualKeyboardSetFn)dlsym(handle, "UAVirtualKeyboardSetEnabled");
        if (!isEn || !setEn) continue;
        gUa.ready = true;
        gUa.library = kLibs[i];
        gUa.isEnabled = isEn;
        gUa.setEnabled = setEn;
        gUa.switchControlEnabled = (UABoolGetFn)dlsym(handle, "UASwitchControlIsEnabled");
        gUa.outsideLoginWindow = (UABoolGetFn)dlsym(handle, "UAIsRunningOutsideLoginWindowSession");
        return true;
    }
    snprintf(gUa.error, sizeof(gUa.error), "UniversalAccessCore symbols unavailable");
    return false;
}

static bool readAutoShowPref(void) {
    CFStringRef domain = CFSTR(APP_ID);
    CFPreferencesAppSynchronize(domain);
    Boolean valid = false;
    Boolean v = CFPreferencesGetAppBooleanValue(CFSTR("AutoShow"), domain, &valid);
    return valid ? (v != false) : true;
}

static bool readBoolProp(io_service_t service, CFStringRef key, bool *out) {
    if (!service) return false;
    CFTypeRef v = IORegistryEntryCreateCFProperty(service, key, kCFAllocatorDefault, 0);
    bool ok = false;
    if (v) {
        if (CFGetTypeID(v) == CFBooleanGetTypeID()) {
            *out = CFBooleanGetValue((CFBooleanRef)v) != false;
            ok = true;
        } else if (CFGetTypeID(v) == CFNumberGetTypeID()) {
            long n = 0;
            if (CFNumberGetValue((CFNumberRef)v, kCFNumberLongType, &n)) {
                *out = (n != 0);
                ok = true;
            }
        }
        CFRelease(v);
    }
    return ok;
}

static bool readU32Prop(io_service_t service, CFStringRef key, uint32_t *out) {
    if (!service) return false;
    CFTypeRef v = IORegistryEntryCreateCFProperty(service, key, kCFAllocatorDefault, 0);
    bool ok = false;
    if (v) {
        if (CFGetTypeID(v) == CFNumberGetTypeID()) {
            long long n = 0;
            if (CFNumberGetValue((CFNumberRef)v, kCFNumberLongLongType, &n) && n >= 0) {
                *out = (uint32_t)n;
                ok = true;
            }
        }
        CFRelease(v);
    }
    return ok;
}

static void readStrProp(io_service_t service, CFStringRef key, bool searchParents, char *out, size_t cap) {
    if (!cap) return;
    out[0] = '\0';
    if (!service) return;
    CFTypeRef v = searchParents
        ? IORegistryEntrySearchCFProperty(service, kIOServicePlane, key, kCFAllocatorDefault,
                                          kIORegistryIterateRecursively | kIORegistryIterateParents)
        : IORegistryEntryCreateCFProperty(service, key, kCFAllocatorDefault, 0);
    if (v) {
        if (CFGetTypeID(v) == CFStringGetTypeID()) {
            CFStringGetCString((CFStringRef)v, out, (CFIndex)cap, kCFStringEncodingUTF8);
        }
        CFRelease(v);
    }
}

static bool inspectExternalKeyboard(io_service_t service, ExternalKeyboard *info) {
    memset(info, 0, sizeof(*info));
    IORegistryEntryGetRegistryEntryID(service, &info->regId);
    readU32Prop(service, CFSTR(kIOHIDPrimaryUsagePageKey), &info->primaryUsagePage);
    readU32Prop(service, CFSTR(kIOHIDPrimaryUsageKey), &info->primaryUsage);
    readStrProp(service, CFSTR(kIOHIDTransportKey), true, info->transport, sizeof(info->transport));
    readStrProp(service, CFSTR(kIOHIDProductKey), false, info->product, sizeof(info->product));
    bool builtIn = false;
    readBoolProp(service, CFSTR(kIOHIDBuiltInKey), &builtIn);
    return tb_osk_is_external_keyboard(builtIn, info->transport, info->product,
                                       info->primaryUsagePage, info->primaryUsage);
}

static bool addExternal(const ExternalKeyboard *info) {
    for (unsigned i = 0; i < gExternalCount; ++i) {
        if (gExternals[i].regId == info->regId) return false;
    }
    if (gExternalCount >= kMaxExternalKeyboards) return false;
    gExternals[gExternalCount++] = *info;
    return true;
}

static bool removeExternal(uint64_t regId) {
    for (unsigned i = 0; i < gExternalCount; ++i) {
        if (gExternals[i].regId == regId) {
            gExternals[i] = gExternals[--gExternalCount];
            return true;
        }
    }
    return false;
}

static void reconcile(const char *trigger) {
    if (!gUa.ready) return;
    CFPreferencesAppSynchronize(UA_DOMAIN);
    const bool enabled = gUa.isEnabled() != false;
    const bool switchCtrl = gUa.switchControlEnabled ? (gUa.switchControlEnabled() != false) : false;
    const bool autoShow = readAutoShowPref();
    const Tb321fuOskDecision d = tb_osk_evaluate(&gPolicy, gExternalCount, enabled, switchCtrl, autoShow);

    if (d.action == TB_OSK_SHOW) {
        gUa.setEnabled(true, false, true, true);
        note("trigger=%s ext=%u -> SHOW (%s) enabled=%d->%d",
             trigger, gExternalCount, d.reason, enabled ? 1 : 0, gUa.isEnabled() ? 1 : 0);
    } else if (d.action == TB_OSK_HIDE) {
        gUa.setEnabled(false, false, true, true);
        note("trigger=%s ext=%u -> HIDE (%s) enabled=%d->%d",
             trigger, gExternalCount, d.reason, enabled ? 1 : 0, gUa.isEnabled() ? 1 : 0);
    } else if (!strcmp(trigger, "startup")) {
        note("trigger=%s ext=%u -> NONE (%s) enabled=%d auto=%d",
             trigger, gExternalCount, d.reason, enabled ? 1 : 0, autoShow ? 1 : 0);
    }
}

static void hidMatched(void *ctx, io_iterator_t iter) {
    (void)ctx;
    bool changed = false;
    io_service_t svc = 0;
    while ((svc = IOIteratorNext(iter)) != 0) {
        ExternalKeyboard info;
        if (inspectExternalKeyboard(svc, &info) && addExternal(&info)) {
            note("external keyboard attached: id=%#llx transport=%s product=%s",
                 (unsigned long long)info.regId, info.transport, info.product);
            changed = true;
        }
        IOObjectRelease(svc);
    }
    if (changed && gRunning) reconcile("hid-attached");
}

static void hidTerminated(void *ctx, io_iterator_t iter) {
    (void)ctx;
    bool changed = false;
    io_service_t svc = 0;
    while ((svc = IOIteratorNext(iter)) != 0) {
        uint64_t regId = 0;
        IORegistryEntryGetRegistryEntryID(svc, &regId);
        if (removeExternal(regId)) {
            note("external keyboard removed: id=%#llx", (unsigned long long)regId);
            changed = true;
        }
        IOObjectRelease(svc);
    }
    if (changed && gRunning) reconcile("hid-removed");
}

static void armHidWatches(void) {
    gPort = IONotificationPortCreate(kIOMainPortDefault);
    if (!gPort) return;
    IONotificationPortSetDispatchQueue(gPort, dispatch_get_main_queue());

    // Arm termination BEFORE first-match so early removals aren't missed.
    CFMutableDictionaryRef tm = IOServiceMatching("IOHIDDevice");
    if (tm && IOServiceAddMatchingNotification(gPort, kIOTerminatedNotification, tm, hidTerminated, NULL, &gHidTermIter) == KERN_SUCCESS) {
        io_service_t svc = 0;
        while ((svc = IOIteratorNext(gHidTermIter)) != 0) IOObjectRelease(svc);
    }
    CFMutableDictionaryRef fm = IOServiceMatching("IOHIDDevice");
    if (fm && IOServiceAddMatchingNotification(gPort, kIOFirstMatchNotification, fm, hidMatched, NULL, &gHidMatchIter) == KERN_SUCCESS) {
        hidMatched(NULL, gHidMatchIter);
    }
}

static void uaChangedCallback(CFNotificationCenterRef center, void *observer, CFNotificationName name,
                              const void *object, CFDictionaryRef userInfo) {
    (void)center; (void)observer; (void)name; (void)object;
    if (userInfo) {
        CFTypeRef pidVal = CFDictionaryGetValue(userInfo, CFSTR("pid"));
        if (pidVal && CFGetTypeID(pidVal) == CFNumberGetTypeID()) {
            long long pid = 0;
            if (CFNumberGetValue((CFNumberRef)pidVal, kCFNumberLongLongType, &pid) && pid == (long long)getpid()) {
                return; // Skip self-generated notification.
            }
        }
    }
    if (gRunning) {
        // Respect explicit manual close when AutoShow is off; if AutoShow is on and no external keyboard,
        // wait briefly before reconciling so user toggling via menubar doesn't fight immediately.
        reconcile("ua-changed");
    }
}

int main(int argc, char **argv) {
    @autoreleasepool {
        gLog = os_log_create(APP_ID, "osk");
        tb_osk_init(&gPolicy);
        bool doProbe = false, doOnce = false, doShow = false, doHide = false, doToggle = false;
        for (int i = 1; i < argc; ++i) {
            if (!strcmp(argv[i], "--stderr")) gStderr = true;
            else if (!strcmp(argv[i], "--probe")) doProbe = true;
            else if (!strcmp(argv[i], "--once")) doOnce = true;
            else if (!strcmp(argv[i], "--show")) doShow = true;
            else if (!strcmp(argv[i], "--hide")) doHide = true;
            else if (!strcmp(argv[i], "--toggle")) doToggle = true;
            else {
                fprintf(stderr, "usage: tb321fu-osk [--probe|--once|--show|--hide|--toggle] [--stderr]\n");
                return 2;
            }
        }

        if (!loadUaBackend()) {
            note("failed: %s", gUa.error);
            if (doProbe || doShow || doHide || doToggle) printf("ua_ready=0 error=\"%s\"\n", gUa.error);
            return 1;
        }

        if (doShow || doHide || doToggle) {
            bool cur = gUa.isEnabled() != false;
            bool want = doShow ? true : doHide ? false : !cur;
            // Sync AutoShow preference when user manually hides/shows so daemon doesn't immediately revert.
            CFPreferencesSetAppValue(CFSTR("AutoShow"), want ? kCFBooleanTrue : kCFBooleanFalse, CFSTR(APP_ID));
            CFPreferencesAppSynchronize(CFSTR(APP_ID));
            gUa.setEnabled(want, false, true, true);
            notify_post(PREFS_NOTIFY);
            printf("osk_enabled=%d->%d auto_show=%d\n", cur ? 1 : 0, gUa.isEnabled() ? 1 : 0, want ? 1 : 0);
            return 0;
        }

        armHidWatches();

        if (doProbe) {
            printf("ua_ready=1 lib=\"%s\" session=%s osk_enabled=%d switch_ctrl=%d auto_show=%d external_keyboards=%u\n",
                   gUa.library,
                   (gUa.outsideLoginWindow && gUa.outsideLoginWindow()) ? "aqua" : "loginwindow",
                   gUa.isEnabled() ? 1 : 0,
                   (gUa.switchControlEnabled && gUa.switchControlEnabled()) ? 1 : 0,
                   readAutoShowPref() ? 1 : 0,
                   gExternalCount);
            for (unsigned i = 0; i < gExternalCount; ++i) {
                printf("  ext[%u]: id=%#llx transport=\"%s\" product=\"%s\"\n",
                       i, (unsigned long long)gExternals[i].regId,
                       gExternals[i].transport, gExternals[i].product);
            }
            return 0;
        }

        if (doOnce) {
            reconcile("once");
            return 0;
        }

        gRunning = true;
        CFNotificationCenterAddObserver(CFNotificationCenterGetDistributedCenter(),
                                        NULL, uaChangedCallback, UA_CHANGED, NULL,
                                        CFNotificationSuspensionBehaviorCoalesce);

        int tok = 0;
        notify_register_dispatch(PREFS_NOTIFY, &tok, dispatch_get_main_queue(), ^(int t) {
            (void)t;
            reconcile("prefs-notify");
        });

        reconcile("startup");
        dispatch_main();
    }
    return 0;
}
