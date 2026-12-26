// SPDX-License-Identifier: BSD-2-Clause-Patent
// tb321fu-rotated: 4-way native display rotation agent for TB321FU macOS 27.3.
// Runs in both LoginWindow and Aqua sessions via /Library/LaunchAgents/org.tb321fu.rotated.plist.
// Uses private MonitorPanel.framework (+[MPDisplayMgr sharedMgr], -[MPDisplay setOrientation:])
// with strict ObjC method type-encoding verification and CGDisplayRotation readback.
//
// Controls:
//   defaults write org.tb321fu.rotated TargetDegrees -int <0|90|180|270>
//   defaults write org.tb321fu.rotated Locked -bool <true|false>
//   notifyutil -p org.tb321fu.rotated.prefs   (or SIGHUP)
// CLI:
//   tb321fu-rotated --probe
//   tb321fu-rotated --set <0|90|180|270> [--no-save]
//   tb321fu-rotated --stderr
#import <Foundation/Foundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/hid/IOHIDManager.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <notify.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <os/log.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define APP_DOMAIN "org.tb321fu.rotated"
#define PREFS_NOTIFY APP_DOMAIN ".prefs"

static os_log_t gLog;
static bool gStderr = false;

static void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void note(const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (gLog) os_log(gLog, "%{public}s", line);
    if (gStderr) fprintf(stderr, "tb321fu-rotated: %s\n", line);
}

static bool validDegrees(int d) {
    return d == 0 || d == 90 || d == 180 || d == 270;
}

static int readBootDefaultDegrees(void) {
    char bootargs[2048] = {};
    size_t n = sizeof(bootargs) - 1;
    if (sysctlbyname("kern.bootargs", bootargs, &n, NULL, 0) == 0) {
        bootargs[n < sizeof(bootargs) ? n : sizeof(bootargs) - 1] = 0;
        const char *p = strstr(bootargs, "tb321fu-rotate-default=");
        if (p) {
            int v = (int)strtol(p + strlen("tb321fu-rotate-default="), NULL, 10);
            if (validDegrees(v)) return v;
        }
    }
    // Default landscape (270° puts Y700 Power/Vol buttons on top edge and side USB-C on bottom edge).
    return 270;
}

static CGDirectDisplayID panelDisplay(void) {
    CGDirectDisplayID ids[8];
    uint32_t n = 0;
    if (CGGetOnlineDisplayList(8, ids, &n) == kCGErrorSuccess) {
        for (uint32_t i = 0; i < n; ++i) {
            if (CGDisplayIsBuiltin(ids[i])) return ids[i];
        }
        if (n > 0) return ids[0];
    }
    return CGMainDisplayID();
}

static int degreesShown(CGDirectDisplayID d) {
    if (!d) return -1;
    int deg = ((int)(CGDisplayRotation(d) + 0.5) % 360 + 360) % 360;
    return validDegrees(deg) ? deg : -1;
}

static bool onConsole(void) {
    CFDictionaryRef s = CGSessionCopyCurrentDictionary();
    if (!s) return true; // LoginWindow session
    CFBooleanRef b = (CFBooleanRef)CFDictionaryGetValue(s, kCGSessionOnConsoleKey);
    bool on = b && CFGetTypeID(b) == CFBooleanGetTypeID() && CFBooleanGetValue(b);
    CFRelease(s);
    return on;
}

static struct {
    bool ready;
    char why[200];
    Class mgr, display;
    SEL shared, withID, can, get, set;
} gMp;

static bool typesAre(Method m, const char *want) {
    if (!m) return false;
    const char *t = method_getTypeEncoding(m);
    char s[64];
    size_t k = 0;
    for (; t && *t && k + 1 < sizeof(s); ++t) {
        if (*t < '0' || *t > '9') s[k++] = *t;
    }
    s[k] = 0;
    return strcmp(s, want) == 0;
}

static void backendInit(void) {
    if (!dlopen("/System/Library/PrivateFrameworks/MonitorPanel.framework/MonitorPanel", RTLD_LAZY)) {
        snprintf(gMp.why, sizeof(gMp.why), "MonitorPanel dlopen failed: %s", dlerror());
        return;
    }
    gMp.mgr = objc_getClass("MPDisplayMgr");
    gMp.display = objc_getClass("MPDisplay");
    gMp.shared = sel_registerName("sharedMgr");
    gMp.withID = sel_registerName("displayWithID:");
    gMp.can = sel_registerName("canChangeOrientation");
    gMp.get = sel_registerName("orientation");
    gMp.set = sel_registerName("setOrientation:");
    const char *missing =
        !gMp.mgr ? "class MPDisplayMgr" :
        !gMp.display ? "class MPDisplay" :
        !typesAre(class_getClassMethod(gMp.mgr, gMp.shared), "@@:") ? "+[MPDisplayMgr sharedMgr]" :
        !typesAre(class_getInstanceMethod(gMp.mgr, gMp.withID), "@@:i") ? "-[MPDisplayMgr displayWithID:]" :
        !typesAre(class_getInstanceMethod(gMp.display, gMp.can), "B@:") ? "-[MPDisplay canChangeOrientation]" :
        !typesAre(class_getInstanceMethod(gMp.display, gMp.get), "i@:") ? "-[MPDisplay orientation]" :
        !typesAre(class_getInstanceMethod(gMp.display, gMp.set), "v@:i") ? "-[MPDisplay setOrientation:]" :
        NULL;
    if (missing) {
        snprintf(gMp.why, sizeof(gMp.why), "MonitorPanel missing %s", missing);
        return;
    }
    gMp.ready = true;
    snprintf(gMp.why, sizeof(gMp.why), "MonitorPanel MPDisplay -setOrientation:");
}

static id mpDisplay(CGDirectDisplayID d) {
    if (!gMp.ready || !d) return nil;
    id mgr = ((id (*)(Class, SEL))objc_msgSend)(gMp.mgr, gMp.shared);
    return mgr ? ((id (*)(id, SEL, int))objc_msgSend)(mgr, gMp.withID, (int)d) : nil;
}

static bool mpCanRotate(id display) {
    if (!display) return false;
    return ((BOOL (*)(id, SEL))objc_msgSend)(display, gMp.can) ? true : false;
}

static void syncKernelTouchRot(int degrees) {
    if (!validDegrees(degrees)) return;
    int val = degrees;
    (void)sysctlbyname("kern.tb321fu.touch_rot", NULL, NULL, &val, sizeof(val));
}

static int applyRotation(CGDirectDisplayID d, int degrees, char *why, size_t cap) {
    if (!gMp.ready) {
        snprintf(why, cap, "%s", gMp.why);
        return 0;
    }
    id display = mpDisplay(d);
    if (!display) {
        snprintf(why, cap, "MonitorPanel has no display %#x", d);
        return 0;
    }
    if (!mpCanRotate(display)) {
        snprintf(why, cap, "canChangeOrientation=NO for display %#x", d);
        return 0;
    }
    ((void (*)(id, SEL, int))objc_msgSend)(display, gMp.set, degrees);
    // Poll readback briefly to confirm WindowServer committed the orientation.
    for (int i = 0; i < 20; ++i) {
        if (degreesShown(d) == degrees) {
            syncKernelTouchRot(degrees);
            snprintf(why, cap, "applied=%d", degrees);
            return 1;
        }
        usleep(50000);
    }
    int finalShown = degreesShown(d);
    if (finalShown == degrees) syncKernelTouchRot(degrees);
    snprintf(why, cap, "requested=%d shown=%d", degrees, finalShown);
    return finalShown == degrees ? 1 : 0;
}

static int readPrefTargetDegrees(bool *hasPref) {
    CFStringRef domain = CFSTR(APP_DOMAIN);
    CFPreferencesAppSynchronize(domain);
    Boolean valid = false;
    CFIndex v = CFPreferencesGetAppIntegerValue(CFSTR("TargetDegrees"), domain, &valid);
    if (hasPref) *hasPref = (valid && validDegrees((int)v));
    if (valid && validDegrees((int)v)) return (int)v;
    return readBootDefaultDegrees();
}

static void savePrefTargetDegrees(int degrees) {
    CFStringRef domain = CFSTR(APP_DOMAIN);
    CFNumberRef num = CFNumberCreate(NULL, kCFNumberIntType, &degrees);
    if (num) {
        CFPreferencesSetAppValue(CFSTR("TargetDegrees"), num, domain);
        CFPreferencesAppSynchronize(domain);
        CFRelease(num);
    }
}

static bool readPrefAutoRotate(void) {
    CFStringRef domain = CFSTR(APP_DOMAIN);
    CFPreferencesAppSynchronize(domain);
    Boolean valid = false;
    Boolean val = CFPreferencesGetAppBooleanValue(CFSTR("AutoRotate"), domain, &valid);
    return valid && val;
}

typedef struct {
    int32_t currentDeg;
    int32_t candidateDeg;
    uint32_t stableSamples;
} TbImuFilter;

static TbImuFilter gImu = { 270, -1, 0 };
static int32_t gImuAxes[3] = { 0, 0, 0 };
static uint8_t gImuMask = 0;
static bool gAutoRotateEnabled = false;
static IOHIDManagerRef gImuHidMgr = NULL;

static bool imuFilterSample(TbImuFilter *f, int32_t gx, int32_t gy, int32_t gz, int32_t *outDeg) {
    if (gx > 1300 || gx < -1300 || gy > 1300 || gy < -1300 || gz > 1300 || gz < -1300) {
        f->stableSamples = 0; f->candidateDeg = -1; return false;
    }
    int64_t norm2 = (int64_t)gx * gx + (int64_t)gy * gy + (int64_t)gz * gz;
    if (norm2 < 750LL * 750LL || norm2 > 1250LL * 1250LL) {
        f->stableSamples = 0; f->candidateDeg = -1; return false;
    }
    int32_t ax = gx < 0 ? -gx : gx;
    int32_t ay = gy < 0 ? -gy : gy;
    int32_t az = gz < 0 ? -gz : gz;
    if (az > 640) { f->stableSamples = 0; f->candidateDeg = -1; return false; }
    int32_t cand = -1;
    if (ay >= 680 && ay > ax + 230) cand = (gy > 0) ? 0 : 180;
    else if (ax >= 680 && ax > ay + 230) cand = (gx > 0) ? 270 : 90;
    else { f->stableSamples = 0; f->candidateDeg = -1; return false; }
    if (cand == f->currentDeg) { f->candidateDeg = cand; f->stableSamples = 0; return false; }
    if (cand != f->candidateDeg) { f->candidateDeg = cand; f->stableSamples = 1; return false; }
    if (++f->stableSamples < 5u) return false;
    // Do not advance currentDeg yet; caller commits currentDeg only after applyRotation succeeds.
    f->stableSamples = 0;
    if (outDeg) *outDeg = cand;
    return true;
}

static void onImuHidValue(void *ctx, IOReturn result, void *sender, IOHIDValueRef value) {
    (void)ctx; (void)sender;
    if (result != kIOReturnSuccess || !value || !gAutoRotateEnabled) return;
    IOHIDElementRef el = IOHIDValueGetElement(value);
    if (!el) return;
    uint32_t page = IOHIDElementGetUsagePage(el);
    uint32_t usage = IOHIDElementGetUsage(el);
    if (page != 0x20u) return;
    int32_t mg = (int32_t)IOHIDValueGetIntegerValue(value);
    if (usage == 0x0453u) { gImuAxes[0] = mg; gImuMask |= 1u; }
    else if (usage == 0x0454u) { gImuAxes[1] = mg; gImuMask |= 2u; }
    else if (usage == 0x0455u) { gImuAxes[2] = mg; gImuMask |= 4u; }
    else return;
    if (gImuMask != 7u) return;
    gImuMask = 0u;
    int32_t nextDeg = -1;
    if (imuFilterSample(&gImu, gImuAxes[0], gImuAxes[1], gImuAxes[2], &nextDeg)) {
        if (!onConsole()) return;
        CGDirectDisplayID d = panelDisplay();
        if (d && degreesShown(d) != nextDeg) {
            char why[160] = {};
            int ok = applyRotation(d, nextDeg, why, sizeof(why));
            if (ok) {
                gImu.currentDeg = nextDeg;
                savePrefTargetDegrees(nextDeg);
            }
            note("imu-autorotate -> %d ok=%d (%s)", nextDeg, ok, why);
        } else if (d) {
            gImu.currentDeg = nextDeg;
        }
    }
}

static void updateImuAutoRotateMonitoring(void) {
    bool want = readPrefAutoRotate();
    gAutoRotateEnabled = want;
    if (want && !gImuHidMgr) {
        CGDirectDisplayID d = panelDisplay();
        int cur = degreesShown(d);
        gImu.currentDeg = validDegrees(cur) ? cur : 270;
        gImu.candidateDeg = -1;
        gImu.stableSamples = 0;
        gImuMask = 0;
        IOHIDManagerRef mgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
        if (mgr) {
            NSArray *matches = @[
                @{ @kIOHIDDeviceUsagePageKey: @(0x20), @kIOHIDDeviceUsageKey: @(0x73) },
                @{ @kIOHIDDeviceUsagePageKey: @(0xff0c), @kIOHIDDeviceUsageKey: @(0x03) },
            ];
            IOHIDManagerSetDeviceMatchingMultiple(mgr, (__bridge CFArrayRef)matches);
            IOHIDManagerRegisterInputValueCallback(mgr, onImuHidValue, NULL);
            IOReturn rc = IOHIDManagerOpen(mgr, kIOHIDOptionsTypeNone);
            if (rc == kIOReturnSuccess) {
                IOHIDManagerSetDispatchQueue(mgr, dispatch_get_main_queue());
                IOHIDManagerSetCancelHandler(mgr, ^{
                    CFRelease(mgr);
                });
                IOHIDManagerActivate(mgr);
                gImuHidMgr = mgr;
                note("imu-autorotate: HID accelerometer listener armed (GCD)");
            } else {
                CFRelease(mgr);
                note("imu-autorotate: HID open rc=0x%x", rc);
            }
        }
    } else if (!want && gImuHidMgr) {
        IOHIDManagerRef old = gImuHidMgr;
        gImuHidMgr = NULL;
        gImuMask = 0;
        gImu.candidateDeg = -1;
        gImu.stableSamples = 0;
        IOHIDManagerClose(old, kIOHIDOptionsTypeNone);
        IOHIDManagerCancel(old);
        note("imu-autorotate: listener stopped");
    }
}

static void syncOrientation(const char *trigger) {
    if (!onConsole()) return;
    CGDirectDisplayID d = panelDisplay();
    if (!d) {
        note("trigger=%s: no online display", trigger);
        return;
    }
    bool hasPref = false;
    int target = readPrefTargetDegrees(&hasPref);
    int cur = degreesShown(d);
    if (cur == target) {
        gImu.currentDeg = cur;
        syncKernelTouchRot(cur);
        note("trigger=%s display=%#x already=%d (pref=%d)", trigger, d, cur, hasPref ? 1 : 0);
        return;
    }
    char why[200] = {};
    int ok = applyRotation(d, target, why, sizeof(why));
    if (ok) gImu.currentDeg = target;
    note("trigger=%s display=%#x %d->%d ok=%d (%s) bounds=%zux%zu",
         trigger, d, cur, target, ok, why, CGDisplayPixelsWide(d), CGDisplayPixelsHigh(d));
}

int main(int argc, char **argv) {
    @autoreleasepool {
        gLog = os_log_create(APP_DOMAIN, "rotate");
        bool doProbe = false, doSet = false, doDirect = false, savePref = true;
        int setDeg = -1;

        for (int i = 1; i < argc; ++i) {
            if (!strcmp(argv[i], "--stderr")) {
                gStderr = true;
            } else if (!strcmp(argv[i], "--probe")) {
                doProbe = true;
            } else if (!strcmp(argv[i], "--direct")) {
                doDirect = true;
            } else if (!strcmp(argv[i], "--no-save")) {
                savePref = false;
            } else if (!strcmp(argv[i], "--set") && i + 1 < argc) {
                doSet = true;
                setDeg = (int)strtol(argv[++i], NULL, 10);
            } else {
                fprintf(stderr, "usage: tb321fu-rotated [--probe | --set <0|90|180|270> [--no-save] [--direct]] [--stderr]\n");
                return 2;
            }
        }

        backendInit();

        if (doProbe) {
            CGDirectDisplayID d = panelDisplay();
            id mpd = mpDisplay(d);
            bool hasPref = false;
            int target = readPrefTargetDegrees(&hasPref);
            printf("backend_ready=%d why=\"%s\"\n", gMp.ready ? 1 : 0, gMp.why);
            printf("display=%#x builtin=%d vendor=%#x model=%#x px=%zux%zu shown=%d target=%d pref=%d can_rotate=%d\n",
                   d, d ? (CGDisplayIsBuiltin(d) ? 1 : 0) : 0,
                   d ? CGDisplayVendorNumber(d) : 0,
                   d ? CGDisplayModelNumber(d) : 0,
                   d ? CGDisplayPixelsWide(d) : 0,
                   d ? CGDisplayPixelsHigh(d) : 0,
                   degreesShown(d), target, hasPref ? 1 : 0,
                   mpCanRotate(mpd) ? 1 : 0);
            if (d) {
                CFDictionaryRef opts = (__bridge CFDictionaryRef)@{(__bridge NSString *)kCGDisplayShowDuplicateLowResolutionModes: @NO};
                CFArrayRef modes = CGDisplayCopyAllDisplayModes(d, opts);
                if (modes) {
                    CFIndex cnt = CFArrayGetCount(modes);
                    printf("modes=%ld:", (long)cnt);
                    for (CFIndex i = 0; i < cnt; ++i) {
                        CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
                        printf(" %zux%zu(%zux%zupx@%.0fHz)",
                               CGDisplayModeGetWidth(m), CGDisplayModeGetHeight(m),
                               CGDisplayModeGetPixelWidth(m), CGDisplayModeGetPixelHeight(m),
                               CGDisplayModeGetRefreshRate(m));
                    }
                    printf("\n");
                    CFRelease(modes);
                }
                CGDisplayModeRef current = CGDisplayCopyDisplayMode(d);
                if (current) {
                    printf("current_mode=%zux%zu backing_px=%zux%zu mode_hz=%.3f\n",
                           CGDisplayModeGetWidth(current), CGDisplayModeGetHeight(current),
                           CGDisplayModeGetPixelWidth(current), CGDisplayModeGetPixelHeight(current),
                           CGDisplayModeGetRefreshRate(current));
                    CGDisplayModeRelease(current);
                } else {
                    printf("current_mode=unavailable\n");
                }
            }
            return gMp.ready ? 0 : 1;
        }

        if (doSet) {
            if (!validDegrees(setDeg)) {
                fprintf(stderr, "invalid degrees: %d (must be 0, 90, 180, or 270)\n", setDeg);
                return 2;
            }
            CGDirectDisplayID d = panelDisplay();
            char why[200] = {};
            int ok = 0;
            if (savePref && !doDirect) {
                // Single-writer handoff: persist TargetDegrees and notify the resident Aqua daemon
                // instead of racing a second concurrent -[MPDisplay setOrientation:] call.
                savePrefTargetDegrees(setDeg);
                notify_post(PREFS_NOTIFY);
                for (int w = 0; w < 25; ++w) {
                    usleep(80000);
                    d = panelDisplay();
                    if (degreesShown(d) == setDeg) {
                        ok = 1;
                        snprintf(why, sizeof(why), "applied by daemon");
                        break;
                    }
                }
                if (!ok) {
                    // Fallback only if resident daemon is absent/unresponsive after 2.0s.
                    ok = applyRotation(d, setDeg, why, sizeof(why));
                }
            } else {
                if (savePref) savePrefTargetDegrees(setDeg);
                ok = applyRotation(d, setDeg, why, sizeof(why));
            }
            printf("set=%d ok=%d shown=%d px=%zux%zu (%s)\n",
                   setDeg, ok, degreesShown(d),
                   d ? CGDisplayPixelsWide(d) : 0,
                   d ? CGDisplayPixelsHigh(d) : 0, why);
            return ok ? 0 : 1;
        }

        // Daemon mode: apply initial target (retrying briefly during early WindowServer startup),
        // then stay idle with zero polling until prefs notification or SIGHUP arrives.
        note("starting backend_ready=%d (%s)", gMp.ready ? 1 : 0, gMp.why);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(800 * NSEC_PER_MSEC)),
                       dispatch_get_main_queue(), ^{
            syncOrientation("startup");
            updateImuAutoRotateMonitoring();
            // Second pass in case display finished attaching slightly after LoginWindow/Aqua launch.
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2500 * NSEC_PER_MSEC)),
                           dispatch_get_main_queue(), ^{
                syncOrientation("startup-verify");
            });
        });

        int token = 0;
        notify_register_dispatch(PREFS_NOTIFY, &token, dispatch_get_main_queue(), ^(int t) {
            (void)t;
            syncOrientation("prefs-notify");
            updateImuAutoRotateMonitoring();
        });

        signal(SIGHUP, SIG_IGN);
        dispatch_source_t hup = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGHUP, 0, dispatch_get_main_queue());
        dispatch_source_set_event_handler(hup, ^{
            syncOrientation("sighup");
            updateImuAutoRotateMonitoring();
        });
        dispatch_resume(hup);

        dispatch_main();
    }
    return 0;
}
