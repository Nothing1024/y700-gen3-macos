// SPDX-License-Identifier: BSD-2-Clause-Patent
// tb321fu-liquidkbd: Liquid Glass K1-K5 Virtual Keyboard with BSD-clean built-in Chinese Pinyin engine
// and native macOS Lock Screen / LoginWindow support via SkyLight SLSSpaceSetAbsoluteLevel(500) +
// IOHIDUserDevice virtual USB HID keyboard (immune to Secure Event Input).
//
// Features:
//   - Non-activating translucent NSVisualEffectView NSPanel (never steals focus)
//   - Full K1-K5 rows (Esc/Numbers, QWERTY, ASDF, ZXCV, Modifiers/Space/Arrows + En/中 toggle)
//   - Candidate bar with clickable Pinyin candidates + paging + Latin fallback
//   - Seamless Lock Screen & LoginWindow presentation positioned cleanly above Enter Password
//     and below the Lock Screen clock, auto-dismissing upon unlock
//   - Hardware-keyboard IOKit auto-hide via Tb321fuOskPolicy.h
//   - Darwin notifications: org.tb321fu.liquidkbd.{toggle,show,hide}
//   - CLI: tb321fu-liquidkbd [--daemon|--show|--hide|--toggle|--probe]
#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/hid/IOHIDKeys.h>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <notify.h>
#include <os/log.h>
#include <unistd.h>
#include <string>
#include <vector>
#include "Tb321fuOskPolicy.h"
#include "Tb321fuLockKbdPolicy.h"
#include "Tb321fuPinyinCore.h"

static NSString *const kNotifyToggle = @"org.tb321fu.liquidkbd.toggle";
static NSString *const kNotifyShow   = @"org.tb321fu.liquidkbd.show";
static NSString *const kNotifyHide   = @"org.tb321fu.liquidkbd.hide";

typedef Boolean (*UABoolGetFn)(void);
typedef void (*UAVirtualKeyboardSetFn)(Boolean enabled,
                                       Boolean dwell,
                                       Boolean startStopAssistiveControl,
                                       Boolean startStopDwell);

typedef struct {
    bool ready;
    UABoolGetFn isEnabled;
    UAVirtualKeyboardSetFn setEnabled;
} LegacyUaBridge;

static LegacyUaBridge gLegacyUa;

static bool loadLegacyUaBridge(void) {
    if (gLegacyUa.ready) return true;
    static const char *const kLibs[] = {
        "/System/Library/PrivateFrameworks/UniversalAccess.framework/Frameworks/UniversalAccessCore.framework/UniversalAccessCore",
        "/System/Library/PrivateFrameworks/UniversalAccess.framework/UniversalAccess",
        "/usr/lib/libUniversalAccess.dylib",
    };
    for (size_t i = 0; i < sizeof(kLibs) / sizeof(kLibs[0]); ++i) {
        void *h = dlopen(kLibs[i], RTLD_LAZY | RTLD_LOCAL);
        if (!h) continue;
        UABoolGetFn isEn = (UABoolGetFn)dlsym(h, "UAVirtualKeyboardIsEnabled");
        UAVirtualKeyboardSetFn setEn = (UAVirtualKeyboardSetFn)dlsym(h, "UAVirtualKeyboardSetEnabled");
        if (isEn && setEn) {
            gLegacyUa.ready = true;
            gLegacyUa.isEnabled = isEn;
            gLegacyUa.setEnabled = setEn;
            return true;
        }
    }
    return false;
}

// SkyLight high-level space bridge so Liquid Glass keyboard renders directly over macOS Lock Screen / LoginWindow.
typedef uint32_t CGSConnectionID;
typedef uint64_t CGSSpaceID;
typedef CGSConnectionID (*SLSMainConnFn)(void);
typedef CGSSpaceID (*SLSSpaceCreateFn)(CGSConnectionID, int, CFDictionaryRef);
typedef int (*SLSSpaceSetLevelFn)(CGSConnectionID, CGSSpaceID, int);
typedef void (*SLSSpacesArrayFn)(CGSConnectionID, CFArrayRef);
typedef void (*SLSWinSpacesFn)(CGSConnectionID, CFArrayRef, CFArrayRef);
typedef void (*SLSSpaceDestroyFn)(CGSConnectionID, CGSSpaceID);

typedef struct {
    bool ready;
    SLSMainConnFn mainCid;
    SLSSpaceCreateFn spaceCreate;
    SLSSpaceSetLevelFn spaceSetLevel;
    SLSSpacesArrayFn showSpaces;
    SLSSpacesArrayFn hideSpaces;
    SLSWinSpacesFn addWins;
    SLSWinSpacesFn removeWins;
    SLSSpaceDestroyFn spaceDestroy;
    CGSSpaceID lockSpace;
} SkyLightBridge;

static SkyLightBridge gSls;

static bool loadSkyLightBridge(void) {
    if (gSls.ready) return true;
    void *sl = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY | RTLD_LOCAL);
    if (!sl) return false;
    gSls.mainCid = (SLSMainConnFn)dlsym(sl, "SLSMainConnectionID");
    gSls.spaceCreate = (SLSSpaceCreateFn)dlsym(sl, "SLSSpaceCreate");
    gSls.spaceSetLevel = (SLSSpaceSetLevelFn)dlsym(sl, "SLSSpaceSetAbsoluteLevel");
    gSls.showSpaces = (SLSSpacesArrayFn)dlsym(sl, "SLSShowSpaces");
    gSls.hideSpaces = (SLSSpacesArrayFn)dlsym(sl, "SLSHideSpaces");
    gSls.addWins = (SLSWinSpacesFn)dlsym(sl, "SLSAddWindowsToSpaces");
    gSls.removeWins = (SLSWinSpacesFn)dlsym(sl, "SLSRemoveWindowsFromSpaces");
    gSls.spaceDestroy = (SLSSpaceDestroyFn)dlsym(sl, "SLSSpaceDestroy");
    gSls.ready = (gSls.mainCid && gSls.spaceCreate && gSls.spaceSetLevel &&
                  gSls.showSpaces && gSls.hideSpaces && gSls.addWins && gSls.removeWins);
    return gSls.ready;
}

// Virtual kernel HID Boot Keyboard (IOHIDUserDevice) for Lock Screen / LoginWindow password entry
// (authorized by com.apple.developer.hid.virtual.device; routes through AppleUserHIDEventDriver like
// a real hardware keyboard and is completely immune to Secure Event Input).
typedef CFTypeRef (*UhidCreateFn)(CFAllocatorRef, CFDictionaryRef);
typedef IOReturn (*UhidReportFn)(CFTypeRef, const uint8_t *, CFIndex);

typedef struct {
    bool symbolsLoaded;
    UhidCreateFn createFn;
    UhidReportFn reportFn;
    CFTypeRef dev;
} VirtualHidKbdBridge;

static VirtualHidKbdBridge gVirtKbd;

static const uint8_t kVirtKbdReportDesc[] = {
    0x05, 0x01,       // Usage Page (Generic Desktop)
    0x09, 0x06,       // Usage (Keyboard)
    0xA1, 0x01,       // Collection (Application)
    0x05, 0x07,       //   Usage Page (Keyboard/Keypad)
    0x19, 0xE0,       //   Usage Minimum (Left Control)
    0x29, 0xE7,       //   Usage Maximum (Right GUI)
    0x15, 0x00,       //   Logical Minimum (0)
    0x25, 0x01,       //   Logical Maximum (1)
    0x75, 0x01,       //   Report Size (1)
    0x95, 0x08,       //   Report Count (8)
    0x81, 0x02,       //   Input (Data, Variable, Absolute) - Modifier byte
    0x95, 0x01,       //   Report Count (1)
    0x75, 0x08,       //   Report Size (8)
    0x81, 0x01,       //   Input (Constant) - Reserved byte
    0x95, 0x06,       //   Report Count (6)
    0x75, 0x08,       //   Report Size (8)
    0x15, 0x00,       //   Logical Minimum (0)
    0x25, 0x65,       //   Logical Maximum (101)
    0x05, 0x07,       //   Usage Page (Keyboard/Keypad)
    0x19, 0x00,       //   Usage Minimum (0)
    0x29, 0x65,       //   Usage Maximum (101)
    0x81, 0x00,       //   Input (Data, Array) - 6 keycode slots
    0xC0              // End Collection
};

static bool loadVirtualKbdSymbols(void) {
    if (gVirtKbd.symbolsLoaded) return (gVirtKbd.createFn && gVirtKbd.reportFn);
    gVirtKbd.symbolsLoaded = true;
    void *iok = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY | RTLD_LOCAL);
    if (!iok) return false;
    gVirtKbd.createFn = (UhidCreateFn)dlsym(iok, "IOHIDUserDeviceCreate");
    gVirtKbd.reportFn = (UhidReportFn)dlsym(iok, "IOHIDUserDeviceHandleReport");
    return (gVirtKbd.createFn && gVirtKbd.reportFn);
}

static CFTypeRef createVirtualKbdInstance(void) {
    if (!loadVirtualKbdSymbols()) return NULL;
    NSData *desc = [NSData dataWithBytes:kVirtKbdReportDesc length:sizeof(kVirtKbdReportDesc)];
    NSDictionary *props = @{
        @"ReportDescriptor": desc,
        @"Product": @"TB321FU Virtual Keyboard",
        @"VendorID": @(0x05AC),
        @"ProductID": @(0x0280),
        @"CountryCode": @(0),
        @"KeyboardType": @(40),
        @"Built-In": @(YES),
        @"Transport": @"Virtual",
        @"PrimaryUsagePage": @(0x01),
        @"PrimaryUsage": @(0x06),
    };
    return gVirtKbd.createFn(kCFAllocatorDefault, (__bridge CFDictionaryRef)props);
}

static bool ensureVirtualKbdActive(bool enable) {
    if (enable) {
        if (gVirtKbd.dev) return true;
        gVirtKbd.dev = createVirtualKbdInstance();
        os_log(OS_LOG_DEFAULT, "tb321fu-liquidkbd: virtual HID keyboard create=%{public}s",
               gVirtKbd.dev ? "ok" : "failed");
        return gVirtKbd.dev != NULL;
    }
    if (gVirtKbd.dev) {
        CFRelease(gVirtKbd.dev);
        gVirtKbd.dev = NULL;
        os_log(OS_LOG_DEFAULT, "tb321fu-liquidkbd: virtual HID keyboard destroyed");
    }
    return true;
}

static bool dispatchVirtualHidKey(uint32_t usage, uint8_t modMask) {
    if (!usage || usage > 0x65u) return false;
    if (!gVirtKbd.dev && !ensureVirtualKbdActive(true)) return false;
    uint8_t dn[8] = { modMask, 0u, (uint8_t)usage, 0u, 0u, 0u, 0u, 0u };
    uint8_t up[8] = { 0u,      0u, 0u,             0u, 0u, 0u, 0u, 0u };
    IOReturn r1 = gVirtKbd.reportFn(gVirtKbd.dev, dn, (CFIndex)sizeof(dn));
    usleep(8000);
    IOReturn r2 = gVirtKbd.reportFn(gVirtKbd.dev, up, (CFIndex)sizeof(up));
    if (r1 != kIOReturnSuccess || r2 != kIOReturnSuccess) {
        os_log_error(OS_LOG_DEFAULT, "tb321fu-liquidkbd: virtual HID report failed r1=0x%x r2=0x%x", r1, r2);
        return false;
    }
    return true;
}

static bool isScreenLockedOrLoginWindowNow(void) {
    CFDictionaryRef d = CGSessionCopyCurrentDictionary();
    if (!d) return true; // Pre-login LoginWindow session has no Aqua CGSession dict
    bool locked = false;
    CFTypeRef v = CFDictionaryGetValue(d, CFSTR("CGSSessionScreenIsLocked"));
    if (v && CFGetTypeID(v) == CFBooleanGetTypeID()) {
        locked = CFBooleanGetValue((CFBooleanRef)v) != false;
    } else if (v && CFGetTypeID(v) == CFNumberGetTypeID()) {
        int n = 0;
        if (CFNumberGetValue((CFNumberRef)v, kCFNumberIntType, &n)) locked = (n != 0);
    }
    CFRelease(d);
    return locked;
}

typedef struct {
    const char *label;
    const char *shiftLabel;
    CGKeyCode keyCode;
    double weight;
    int special;  // 0=normal, 1=shift, 2=ctrl, 3=opt, 4=cmd, 5=lang, 6=hide, 7=caps, 8=bksp, 9=enter, 10=space
} KeySpec;

static const KeySpec kRow1[] = {
    {"Esc", "Esc", 53, 1.2, 0}, {"1", "!", 18, 1.0, 0}, {"2", "@", 19, 1.0, 0}, {"3", "#", 20, 1.0, 0},
    {"4", "$", 21, 1.0, 0}, {"5", "%", 23, 1.0, 0}, {"6", "^", 22, 1.0, 0}, {"7", "&", 26, 1.0, 0},
    {"8", "*", 28, 1.0, 0}, {"9", "(", 25, 1.0, 0}, {"0", ")", 29, 1.0, 0}, {"-", "_", 27, 1.0, 0},
    {"=", "+", 24, 1.0, 0}, {"⌫", "⌫", 51, 1.7, 8},
};
static const KeySpec kRow2[] = {
    {"Tab", "Tab", 48, 1.4, 0}, {"q", "Q", 12, 1.0, 0}, {"w", "W", 13, 1.0, 0}, {"e", "E", 14, 1.0, 0},
    {"r", "R", 15, 1.0, 0}, {"t", "T", 17, 1.0, 0}, {"y", "Y", 16, 1.0, 0}, {"u", "U", 32, 1.0, 0},
    {"i", "I", 34, 1.0, 0}, {"o", "O", 31, 1.0, 0}, {"p", "P", 35, 1.0, 0}, {"[", "{", 33, 1.0, 0},
    {"]", "}", 30, 1.0, 0}, {"\\", "|", 42, 1.3, 0},
};
static const KeySpec kRow3[] = {
    {"Caps", "Caps", 57, 1.6, 7}, {"a", "A", 0, 1.0, 0}, {"s", "S", 1, 1.0, 0}, {"d", "D", 2, 1.0, 0},
    {"f", "F", 3, 1.0, 0}, {"g", "G", 5, 1.0, 0}, {"h", "H", 4, 1.0, 0}, {"j", "J", 38, 1.0, 0},
    {"k", "K", 40, 1.0, 0}, {"l", "L", 37, 1.0, 0}, {";", ":", 41, 1.0, 0}, {"'", "\"", 39, 1.0, 0},
    {"⏎", "⏎", 36, 2.0, 9},
};
static const KeySpec kRow4[] = {
    {"⇧", "⇧", 56, 2.1, 1}, {"z", "Z", 6, 1.0, 0}, {"x", "X", 7, 1.0, 0}, {"c", "C", 8, 1.0, 0},
    {"v", "V", 9, 1.0, 0}, {"b", "B", 11, 1.0, 0}, {"n", "N", 45, 1.0, 0}, {"m", "M", 46, 1.0, 0},
    {",", "<", 43, 1.0, 0}, {".", ">", 47, 1.0, 0}, {"/", "?", 44, 1.0, 0}, {"⇧", "⇧", 60, 2.1, 1},
};
static const KeySpec kRow5[] = {
    {"中/En", "中/En", 0, 1.5, 5}, {"⌃", "⌃", 59, 1.1, 2}, {"⌥", "⌥", 58, 1.1, 3}, {"⌘", "⌘", 55, 1.2, 4},
    {"Space", "Space", 49, 4.6, 10}, {"⌘", "⌘", 54, 1.1, 4},
    {"←", "←", 123, 1.0, 0}, {"↑", "↑", 126, 0.9, 0}, {"↓", "↓", 125, 0.9, 0}, {"→", "→", 124, 1.0, 0},
    {"⌨", "⌨", 0, 1.1, 6},
};

static void clearModifiersOnHidTap(CGEventSourceRef src, CGEventFlags flags) {
    if (!flags) return;
    const CGKeyCode modCodes[4] = { 59 /* Ctrl */, 56 /* Shift */, 58 /* Opt */, 55 /* Cmd */ };
    const CGEventFlags modMasks[4] = {
        kCGEventFlagMaskControl, kCGEventFlagMaskShift,
        kCGEventFlagMaskAlternate, kCGEventFlagMaskCommand
    };
    for (int i = 0; i < 4; ++i) {
        if (flags & modMasks[i]) {
            CGEventRef mup = CGEventCreateKeyboardEvent(src, modCodes[i], false);
            if (mup) {
                CGEventSetType(mup, kCGEventFlagsChanged);
                CGEventSetFlags(mup, 0);
                CGEventPost(kCGHIDEventTap, mup);
                CFRelease(mup);
            }
        }
    }
    CGEventRef clr = CGEventCreate(src);
    if (clr) {
        CGEventSetType(clr, kCGEventFlagsChanged);
        CGEventSetFlags(clr, 0);
        CGEventPost(kCGHIDEventTap, clr);
        CFRelease(clr);
    }
}

static void sendKeyCode(CGKeyCode code, CGEventFlags flags, bool preferVirtualHid) {
    if (preferVirtualHid) {
        const uint32_t usage = tb_mac_keycode_to_hid_usage(code);
        const uint8_t modMask = tb_mac_flags_to_hid_modifiers((uint64_t)flags);
        if (usage && dispatchVirtualHidKey(usage, modMask)) {
            return;
        }
    }
    // Use private source state and explicitly clear modifier flags on keyUp + FlagsChanged(0)
    // so WindowServer never latches Shift/Ctrl/Opt/Cmd stuck down across subsequent touches.
    CGEventSourceRef src = CGEventSourceCreate(kCGEventSourceStatePrivate);
    CGEventRef dn = CGEventCreateKeyboardEvent(src, code, true);
    CGEventRef up = CGEventCreateKeyboardEvent(src, code, false);
    if (dn && up) {
        CGEventSetFlags(dn, flags);
        CGEventSetFlags(up, 0);
        CGEventPost(kCGHIDEventTap, dn);
        if (flags != 0) usleep(8000);
        CGEventPost(kCGHIDEventTap, up);
    }
    if (flags != 0) {
        usleep(4000);
        clearModifiersOnHidTap(src, flags);
    }
    if (dn) CFRelease(dn);
    if (up) CFRelease(up);
    if (src) CFRelease(src);
}

static void sendUnicodeString(NSString *str) {
    if (str.length == 0) return;
    CGEventSourceRef src = CGEventSourceCreate(kCGEventSourceStatePrivate);
    NSUInteger offset = 0;
    while (offset < str.length) {
        NSUInteger chunk = MIN((NSUInteger)16, str.length - offset);
        UniChar u16[16];
        [str getCharacters:u16 range:NSMakeRange(offset, chunk)];
        CGEventRef dn = CGEventCreateKeyboardEvent(src, 0, true);
        CGEventRef up = CGEventCreateKeyboardEvent(src, 0, false);
        if (dn && up) {
            CGEventSetFlags(dn, 0);
            CGEventSetFlags(up, 0);
            CGEventKeyboardSetUnicodeString(dn, (UniCharCount)chunk, u16);
            CGEventKeyboardSetUnicodeString(up, (UniCharCount)chunk, u16);
            CGEventPost(kCGHIDEventTap, dn);
            CGEventPost(kCGHIDEventTap, up);
        }
        if (dn) CFRelease(dn);
        if (up) CFRelease(up);
        offset += chunk;
    }
    if (src) CFRelease(src);
}

static bool hasExternalKeyboardNow(void) {
    io_iterator_t iter = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOHIDDevice"), &iter) != KERN_SUCCESS) {
        return false;
    }
    bool found = false;
    io_service_t svc = 0;
    while (!found && (svc = IOIteratorNext(iter)) != 0) {
        bool builtIn = false;
        uint32_t page = 0, usage = 0;
        char transport[64] = {}, product[128] = {};
        if (CFTypeRef v = IORegistryEntryCreateCFProperty(svc, CFSTR(kIOHIDBuiltInKey), kCFAllocatorDefault, 0)) {
            if (CFGetTypeID(v) == CFBooleanGetTypeID()) builtIn = CFBooleanGetValue((CFBooleanRef)v);
            CFRelease(v);
        }
        if (CFTypeRef v = IORegistryEntryCreateCFProperty(svc, CFSTR(kIOHIDPrimaryUsagePageKey), kCFAllocatorDefault, 0)) {
            if (CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)v, kCFNumberSInt32Type, &page);
            CFRelease(v);
        }
        if (CFTypeRef v = IORegistryEntryCreateCFProperty(svc, CFSTR(kIOHIDPrimaryUsageKey), kCFAllocatorDefault, 0)) {
            if (CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)v, kCFNumberSInt32Type, &usage);
            CFRelease(v);
        }
        if (CFTypeRef v = IORegistryEntrySearchCFProperty(svc, kIOServicePlane, CFSTR(kIOHIDTransportKey),
                                                          kCFAllocatorDefault, kIORegistryIterateRecursively | kIORegistryIterateParents)) {
            if (CFGetTypeID(v) == CFStringGetTypeID()) CFStringGetCString((CFStringRef)v, transport, sizeof(transport), kCFStringEncodingUTF8);
            CFRelease(v);
        }
        if (CFTypeRef v = IORegistryEntryCreateCFProperty(svc, CFSTR(kIOHIDProductKey), kCFAllocatorDefault, 0)) {
            if (CFGetTypeID(v) == CFStringGetTypeID()) CFStringGetCString((CFStringRef)v, product, sizeof(product), kCFStringEncodingUTF8);
            CFRelease(v);
        }
        if (tb_osk_is_external_keyboard(builtIn, transport, product, page, usage)) {
            found = true;
        }
        IOObjectRelease(svc);
    }
    IOObjectRelease(iter);
    return found;
}

@interface TbGlassKeyButton : NSButton
@property (assign) KeySpec spec;
@end
@implementation TbGlassKeyButton
@end

@interface TbLiquidKeyboardApp : NSObject <NSApplicationDelegate> {
    tb321fupinyin::PinyinEngine _pinyin;
    Tb321fuLockKbdPolicy _lockPolicy;
    bool _screenLockedKnown;
    bool _inLockSpace;
    std::string _preedit;
    std::vector<std::string> _candidates;
    size_t _candPage;
    CGFloat _builtWidth;
    IONotificationPortRef _hidPort;
    io_iterator_t _hidIter;
    io_iterator_t _hidTermIter;
}
@property (strong) NSPanel *panel;
@property (strong) NSVisualEffectView *fxView;
@property (strong) NSButton *glassToggleBtn;
@property (strong) NSTextField *preeditLabel;
@property (strong) NSArray<NSButton *> *candButtons;
@property (strong) NSMutableArray<TbGlassKeyButton *> *allKeys;
@property (assign) BOOL liteBackdrop;
@property (assign) BOOL cnMode;
@property (assign) BOOL shiftOn;
@property (assign) BOOL capsOn;
@property (assign) BOOL ctrlOn;
@property (assign) BOOL optOn;
@property (assign) BOOL cmdOn;
@end

@implementation TbLiquidKeyboardApp

- (void)attachPanelToLockSpace:(BOOL)attach {
    if (!self.panel || !loadSkyLightBridge()) return;
    CGSConnectionID cid = gSls.mainCid();
    if (attach) {
        if (!gSls.lockSpace) {
            gSls.lockSpace = gSls.spaceCreate(cid, 1, NULL);
            if (gSls.lockSpace) {
                (void)gSls.spaceSetLevel(cid, gSls.lockSpace, 500);
            }
        }
        if (!gSls.lockSpace) return;
        self.panel.level = (NSWindowLevel)3000;
        NSArray *spArr = @[@(gSls.lockSpace)];
        NSArray *wArr = @[@(self.panel.windowNumber)];
        gSls.showSpaces(cid, (__bridge CFArrayRef)spArr);
        gSls.addWins(cid, (__bridge CFArrayRef)wArr, (__bridge CFArrayRef)spArr);
        (void)ensureVirtualKbdActive(true);
        _inLockSpace = true;
    } else if (_inLockSpace) {
        if (gSls.lockSpace) {
            NSArray *spArr = @[@(gSls.lockSpace)];
            NSArray *wArr = @[@(self.panel.windowNumber)];
            gSls.removeWins(cid, (__bridge CFArrayRef)wArr, (__bridge CFArrayRef)spArr);
            gSls.hideSpaces(cid, (__bridge CFArrayRef)spArr);
            if (gSls.spaceDestroy) {
                gSls.spaceDestroy(cid, gSls.lockSpace);
                gSls.lockSpace = 0;
            }
        }
        (void)ensureVirtualKbdActive(false);
        self.panel.level = NSFloatingWindowLevel;
        _inLockSpace = false;
    }
}

- (void)buildPanel {
    NSScreen *scr = [NSScreen mainScreen];
    NSRect vf = scr ? scr.visibleFrame : NSMakeRect(0, 0, 1280, 800);
    CGFloat panelW = MIN(MAX(vf.size.width - 24.0, 560.0), 880.0);
    CGFloat panelH = 316.0;
    _builtWidth = panelW;
    NSRect frame = NSMakeRect(vf.origin.x + (vf.size.width - panelW) * 0.5, vf.origin.y + 12.0, panelW, panelH);

    NSPanel *p = [[NSPanel alloc] initWithContentRect:frame
                                            styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
                                              backing:NSBackingStoreBuffered
                                                defer:NO];
    p.opaque = NO;
    p.backgroundColor = NSColor.clearColor;
    p.level = NSFloatingWindowLevel;
    p.floatingPanel = YES;
    p.hidesOnDeactivate = NO;
    p.becomesKeyOnlyIfNeeded = YES;
    p.hasShadow = YES;
    p.movableByWindowBackground = YES;
    p.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorFullScreenAuxiliary;

    NSVisualEffectView *fx = [[NSVisualEffectView alloc] initWithFrame:NSMakeRect(0, 0, panelW, panelH)];
    fx.material = NSVisualEffectMaterialHUDWindow;
    self.liteBackdrop = [[NSWorkspace sharedWorkspace] accessibilityDisplayShouldReduceTransparency];
    fx.blendingMode = self.liteBackdrop ? NSVisualEffectBlendingModeWithinWindow : NSVisualEffectBlendingModeBehindWindow;
    fx.state = NSVisualEffectStateInactive;
    fx.wantsLayer = YES;
    fx.layer.cornerRadius = 20.0;
    fx.layer.masksToBounds = YES;
    fx.layer.borderWidth = 0.8;
    fx.layer.borderColor = [[NSColor colorWithWhite:1.0 alpha:0.22] CGColor];
    self.fxView = fx;
    p.contentView = fx;

    // Candidate bar (top 40pt)
    CGFloat y = panelH - 44.0;
    self.preeditLabel = [NSTextField labelWithString:@"EN"];
    self.preeditLabel.font = [NSFont monospacedSystemFontOfSize:13 weight:NSFontWeightSemibold];
    self.preeditLabel.textColor = NSColor.secondaryLabelColor;
    self.preeditLabel.frame = NSMakeRect(14, y + 6, 120, 24);
    [fx addSubview:self.preeditLabel];

    NSMutableArray<NSButton *> *cbtns = [NSMutableArray array];
    CGFloat cx = 140.0;
    CGFloat avail = panelW - 140.0 - 118.0;
    CGFloat cw = floor(avail / 6.0);
    for (int i = 0; i < 6; ++i) {
        NSButton *b = [NSButton buttonWithTitle:@"" target:self action:@selector(onCandClick:)];
        b.tag = i;
        b.bezelStyle = NSBezelStyleRounded;
        b.font = [NSFont systemFontOfSize:14 weight:NSFontWeightMedium];
        b.frame = NSMakeRect(cx + i * cw, y + 4, cw - 4, 30);
        b.hidden = YES;
        [fx addSubview:b];
        [cbtns addObject:b];
    }
    self.candButtons = cbtns;

    NSButton *btnGlass = [NSButton buttonWithTitle:(self.liteBackdrop ? @"○" : @"◐") target:self action:@selector(onToggleBackdrop:)];
    btnGlass.bezelStyle = NSBezelStyleRounded;
    btnGlass.toolTip = @"Switch Liquid Glass / Lite backdrop (reduces WindowServer blur CPU)";
    btnGlass.frame = NSMakeRect(panelW - 112, y + 4, 32, 30);
    [fx addSubview:btnGlass];
    self.glassToggleBtn = btnGlass;

    NSButton *btnPrev = [NSButton buttonWithTitle:@"◀" target:self action:@selector(onCandPrev:)];
    btnPrev.bezelStyle = NSBezelStyleRounded;
    btnPrev.frame = NSMakeRect(panelW - 76, y + 4, 32, 30);
    [fx addSubview:btnPrev];
    NSButton *btnNext = [NSButton buttonWithTitle:@"▶" target:self action:@selector(onCandNext:)];
    btnNext.bezelStyle = NSBezelStyleRounded;
    btnNext.frame = NSMakeRect(panelW - 42, y + 4, 32, 30);
    [fx addSubview:btnNext];

    // K1..K5 key rows
    self.allKeys = [NSMutableArray array];
    const KeySpec *rows[5] = {kRow1, kRow2, kRow3, kRow4, kRow5};
    const size_t counts[5] = {
        sizeof(kRow1)/sizeof(kRow1[0]), sizeof(kRow2)/sizeof(kRow2[0]),
        sizeof(kRow3)/sizeof(kRow3[0]), sizeof(kRow4)/sizeof(kRow4[0]),
        sizeof(kRow5)/sizeof(kRow5[0]),
    };

    CGFloat rowH = 48.0;
    CGFloat gap = 5.0;
    CGFloat padX = 10.0;
    for (int r = 0; r < 5; ++r) {
        CGFloat ry = panelH - 52.0 - (r + 1) * (rowH + gap) + gap;
        double sumW = 0.0;
        for (size_t i = 0; i < counts[r]; ++i) sumW += rows[r][i].weight;
        CGFloat usableW = panelW - 2 * padX - gap * (CGFloat)(counts[r] - 1);
        CGFloat x = padX;
        for (size_t i = 0; i < counts[r]; ++i) {
            CGFloat kw = usableW * (CGFloat)(rows[r][i].weight / sumW);
            TbGlassKeyButton *btn = [[TbGlassKeyButton alloc] initWithFrame:NSMakeRect(x, ry, kw, rowH)];
            btn.spec = rows[r][i];
            btn.title = [NSString stringWithUTF8String:rows[r][i].label];
            btn.bordered = NO;
            btn.wantsLayer = YES;
            btn.layer.cornerRadius = 9.0;
            btn.layer.backgroundColor = [[NSColor colorWithWhite:1.0 alpha:0.14] CGColor];
            btn.font = [NSFont systemFontOfSize:14 weight:NSFontWeightMedium];
            btn.contentTintColor = NSColor.labelColor;
            btn.target = self;
            btn.action = @selector(onKeyTap:);
            [fx addSubview:btn];
            [self.allKeys addObject:btn];
            x += kw + gap;
        }
    }
    self.panel = p;
}

- (void)refreshKeyLabels {
    BOOL upper = (self.shiftOn || self.capsOn);
    for (TbGlassKeyButton *b in self.allKeys) {
        const KeySpec s = b.spec;
        if (s.special == 5) {
            b.title = self.cnMode ? @"中" : @"EN";
            b.layer.backgroundColor = self.cnMode
                ? [[NSColor systemBlueColor] colorWithAlphaComponent:0.45].CGColor
                : [[NSColor colorWithWhite:1.0 alpha:0.14] CGColor];
        } else if (s.special == 1) {
            b.layer.backgroundColor = self.shiftOn
                ? [[NSColor systemBlueColor] colorWithAlphaComponent:0.45].CGColor
                : [[NSColor colorWithWhite:1.0 alpha:0.14] CGColor];
        } else if (s.special == 2) {
            b.layer.backgroundColor = self.ctrlOn
                ? [[NSColor systemBlueColor] colorWithAlphaComponent:0.45].CGColor
                : [[NSColor colorWithWhite:1.0 alpha:0.14] CGColor];
        } else if (s.special == 3) {
            b.layer.backgroundColor = self.optOn
                ? [[NSColor systemBlueColor] colorWithAlphaComponent:0.45].CGColor
                : [[NSColor colorWithWhite:1.0 alpha:0.14] CGColor];
        } else if (s.special == 4) {
            b.layer.backgroundColor = self.cmdOn
                ? [[NSColor systemBlueColor] colorWithAlphaComponent:0.45].CGColor
                : [[NSColor colorWithWhite:1.0 alpha:0.14] CGColor];
        } else if (s.special == 7) {
            b.layer.backgroundColor = self.capsOn
                ? [[NSColor systemBlueColor] colorWithAlphaComponent:0.45].CGColor
                : [[NSColor colorWithWhite:1.0 alpha:0.14] CGColor];
        } else {
            b.title = [NSString stringWithUTF8String:(upper ? s.shiftLabel : s.label)];
        }
    }
}

- (void)refreshCandidates {
    if (_inLockSpace) {
        self.preeditLabel.stringValue = @"LOCK · EN";
        for (NSButton *b in self.candButtons) b.hidden = YES;
        return;
    }
    if (!self.cnMode || _preedit.empty()) {
        self.preeditLabel.stringValue = self.cnMode ? @"拼音" : @"EN";
        for (NSButton *b in self.candButtons) b.hidden = YES;
        return;
    }
    _candidates = _pinyin.query(_preedit, 30);
    if (_candPage * 6 >= _candidates.size()) _candPage = 0;
    self.preeditLabel.stringValue = [NSString stringWithUTF8String:_preedit.c_str()];
    for (size_t i = 0; i < 6; ++i) {
        NSButton *b = self.candButtons[i];
        size_t idx = _candPage * 6 + i;
        if (idx < _candidates.size()) {
            b.title = [NSString stringWithFormat:@"%zu.%s", i + 1, _candidates[idx].c_str()];
            b.hidden = NO;
        } else {
            b.hidden = YES;
        }
    }
}

- (void)commitCandidateAt:(size_t)idx {
    if (idx >= _candidates.size()) return;
    std::string chosen = _candidates[idx];
    _pinyin.recordCommit(_preedit, chosen);
    sendUnicodeString([NSString stringWithUTF8String:chosen.c_str()]);
    _preedit.clear();
    _candidates.clear();
    _candPage = 0;
    [self refreshCandidates];
}

- (void)onCandClick:(NSButton *)sender {
    [self commitCandidateAt:_candPage * 6 + (size_t)sender.tag];
}

- (void)onCandPrev:(id)sender {
    (void)sender;
    if (_candPage > 0) {
        --_candPage;
        [self refreshCandidates];
    }
}

- (void)onCandNext:(id)sender {
    (void)sender;
    if ((_candPage + 1) * 6 < _candidates.size()) {
        ++_candPage;
        [self refreshCandidates];
    }
}

- (void)onToggleBackdrop:(id)sender {
    (void)sender;
    self.liteBackdrop = !self.liteBackdrop;
    if (self.fxView) {
        self.fxView.blendingMode = self.liteBackdrop
            ? NSVisualEffectBlendingModeWithinWindow
            : NSVisualEffectBlendingModeBehindWindow;
        self.fxView.layer.backgroundColor = self.liteBackdrop
            ? [[NSColor windowBackgroundColor] colorWithAlphaComponent:0.92].CGColor
            : NULL;
    }
    if (self.glassToggleBtn) {
        self.glassToggleBtn.title = self.liteBackdrop ? @"○" : @"◐";
    }
}

- (void)onKeyTap:(TbGlassKeyButton *)sender {
    const KeySpec s = sender.spec;
    switch (s.special) {
        case 1: self.shiftOn = !self.shiftOn; [self refreshKeyLabels]; return;
        case 2: self.ctrlOn = !self.ctrlOn; [self refreshKeyLabels]; return;
        case 3: self.optOn = !self.optOn; [self refreshKeyLabels]; return;
        case 4: self.cmdOn = !self.cmdOn; [self refreshKeyLabels]; return;
        case 7: self.capsOn = !self.capsOn; [self refreshKeyLabels]; return;
        case 5:
            if (_inLockSpace) return; // Keep raw ASCII on Lock Screen password entry
            self.cnMode = !self.cnMode;
            _preedit.clear();
            _candPage = 0;
            [self refreshKeyLabels];
            [self refreshCandidates];
            return;
        case 6:
            // Never let user accidentally dismiss the only password keyboard while locked without physical keyboard.
            if (_inLockSpace && !hasExternalKeyboardNow()) return;
            [self showPanel:NO];
            return;
        default: break;
    }

    const bool noCmdMods = (!self.ctrlOn && !self.optOn && !self.cmdOn);
    if (!_inLockSpace && self.cnMode && noCmdMods) {
        if (s.special == 8 && !_preedit.empty()) {
            _preedit.pop_back();
            _candPage = 0;
            [self refreshCandidates];
            return;
        }
        if (s.special == 10 && !_preedit.empty()) {
            [self commitCandidateAt:_candPage * 6];
            return;
        }
        if (s.special == 9 && !_preedit.empty()) {
            sendUnicodeString([NSString stringWithUTF8String:_preedit.c_str()]);
            _preedit.clear();
            [self refreshCandidates];
            return;
        }
        if (s.special == 0 && s.label && strlen(s.label) == 1) {
            char ch = s.label[0];
            if (ch >= 'a' && ch <= 'z' && !self.shiftOn && !self.capsOn) {
                if (_preedit.size() < 24) {
                    _preedit.push_back(ch);
                    _candPage = 0;
                    [self refreshCandidates];
                }
                return;
            }
            if (!_preedit.empty() && ch >= '1' && ch <= '6') {
                [self commitCandidateAt:_candPage * 6 + (size_t)(ch - '1')];
                return;
            }
        }
    }

    CGEventFlags flags = 0;
    const bool isLowerAlpha = (s.special == 0 && s.label && strlen(s.label) == 1 && s.label[0] >= 'a' && s.label[0] <= 'z');
    if (self.shiftOn || (self.capsOn && isLowerAlpha)) flags |= kCGEventFlagMaskShift;
    if (self.ctrlOn) flags |= kCGEventFlagMaskControl;
    if (self.optOn) flags |= kCGEventFlagMaskAlternate;
    if (self.cmdOn) flags |= kCGEventFlagMaskCommand;

    sendKeyCode(s.keyCode, flags, _inLockSpace);

    if (self.shiftOn || self.ctrlOn || self.optOn || self.cmdOn) {
        self.shiftOn = self.ctrlOn = self.optOn = self.cmdOn = NO;
        [self refreshKeyLabels];
    }
}

- (void)rebuildForScreenIfNeeded {
    NSScreen *scr = [NSScreen mainScreen];
    if (!scr) return;
    CGFloat wantW = MIN(MAX(scr.visibleFrame.size.width - 24.0, 560.0), 880.0);
    if (!self.panel || fabs(wantW - _builtWidth) > 4.0) {
        BOOL wasVis = self.panel.isVisible;
        BOOL wasLock = _inLockSpace;
        [self attachPanelToLockSpace:NO];
        [self.panel orderOut:nil];
        self.panel = nil;
        [self buildPanel];
        if (wasLock) [self attachPanelToLockSpace:YES];
        if (wasVis) [self showPanel:YES];
    }
}

- (void)showPanel:(BOOL)show {
    [self rebuildForScreenIfNeeded];
    if (!self.panel) [self buildPanel];
    if (show) {
        NSScreen *scr = [NSScreen mainScreen];
        if (scr) {
            NSRect vf = _inLockSpace ? scr.frame : scr.visibleFrame;
            NSRect f = self.panel.frame;
            f.origin.x = vf.origin.x + (vf.size.width - f.size.width) * 0.5;
            if (_inLockSpace) {
                // Position cleanly between Lock Screen Enter Password (~y=80..200) and Clock (~y=580..720).
                CGFloat lockY = MAX(225.0, vf.size.height * 0.28);
                if (lockY + f.size.height > vf.size.height - 200.0) {
                    lockY = MAX(210.0, vf.size.height - 200.0 - f.size.height);
                }
                f.origin.y = vf.origin.y + lockY;
            } else {
                f.origin.y = vf.origin.y + 12.0;
            }
            [self.panel setFrame:f display:YES];
        }
        if (self.fxView) {
            self.fxView.blendingMode = self.liteBackdrop
                ? NSVisualEffectBlendingModeWithinWindow
                : NSVisualEffectBlendingModeBehindWindow;
            self.fxView.state = NSVisualEffectStateActive;
        }
        [self refreshKeyLabels];
        [self refreshCandidates];
        [self.panel orderFrontRegardless];
        if (_inLockSpace) {
            [self attachPanelToLockSpace:YES];
        }
    } else {
        _preedit.clear();
        if (self.fxView) self.fxView.state = NSVisualEffectStateInactive;
        [self.panel orderOut:nil];
    }
}

- (void)reconcileLockScreenKeyboard:(bool)locked trigger:(const char *)trigger {
    _screenLockedKnown = locked;
    const bool extKbd = hasExternalKeyboardNow();
    const bool uaOn = gLegacyUa.ready ? (gLegacyUa.isEnabled() != false) : false;
    const Tb321fuLockKbdDecision d = tb_lock_kbd_evaluate(&_lockPolicy, locked, extKbd, uaOn);

    if (d.disable_legacy_ua && gLegacyUa.ready) {
        gLegacyUa.setEnabled(false, false, true, true);
    }
    if (d.leave_lock_space) {
        [self attachPanelToLockSpace:NO];
    }
    if (d.hide_liquid_panel && self.panel.isVisible) {
        [self showPanel:NO];
    }
    if (d.enter_lock_space) {
        self.cnMode = NO;
        _preedit.clear();
        [self attachPanelToLockSpace:YES];
    }
    if (d.show_liquid_panel) {
        [self showPanel:YES];
        os_log(OS_LOG_DEFAULT, "tb321fu-liquidkbd: lock space SHOW (trigger=%{public}s reason=%{public}s space=%llu)",
               trigger, d.reason, (unsigned long long)gSls.lockSpace);
    } else if (d.leave_lock_space) {
        os_log(OS_LOG_DEFAULT, "tb321fu-liquidkbd: lock space LEAVE (trigger=%{public}s reason=%{public}s)",
               trigger, d.reason);
    }
}

static void onHidDeviceChanged(void *refcon, io_iterator_t iter) {
    io_service_t svc = 0;
    while ((svc = IOIteratorNext(iter)) != 0) IOObjectRelease(svc);
    TbLiquidKeyboardApp *app = (__bridge TbLiquidKeyboardApp *)refcon;
    if (!app) return;
    const bool locked = app->_screenLockedKnown || isScreenLockedOrLoginWindowNow();
    [app reconcileLockScreenKeyboard:locked trigger:"hid-change"];
}

- (void)applicationDidFinishLaunching:(NSNotification *)note {
    (void)note;
    tb_lock_kbd_init(&_lockPolicy);
    (void)loadLegacyUaBridge();
    (void)loadSkyLightBridge();
    (void)loadVirtualKbdSymbols();
    [self buildPanel];

    _hidPort = IONotificationPortCreate(kIOMainPortDefault);
    if (_hidPort) {
        IONotificationPortSetDispatchQueue(_hidPort, dispatch_get_main_queue());
        CFMutableDictionaryRef termMatch = IOServiceMatching("IOHIDDevice");
        if (termMatch && IOServiceAddMatchingNotification(_hidPort, kIOTerminatedNotification, termMatch,
                                                          onHidDeviceChanged, (__bridge void *)self, &_hidTermIter) == KERN_SUCCESS) {
            io_service_t svc = 0;
            while ((svc = IOIteratorNext(_hidTermIter)) != 0) IOObjectRelease(svc);
        }
        CFMutableDictionaryRef match = IOServiceMatching("IOHIDDevice");
        if (match && IOServiceAddMatchingNotification(_hidPort, kIOFirstMatchNotification, match,
                                                      onHidDeviceChanged, (__bridge void *)self, &_hidIter) == KERN_SUCCESS) {
            io_service_t svc = 0;
            while ((svc = IOIteratorNext(_hidIter)) != 0) IOObjectRelease(svc);
        }
    }

    NSDistributedNotificationCenter *dnc = [NSDistributedNotificationCenter defaultCenter];
    [dnc addObserverForName:@"com.apple.screenIsLocked" object:nil queue:[NSOperationQueue mainQueue]
                 usingBlock:^(NSNotification *n) {
        (void)n;
        [self reconcileLockScreenKeyboard:true trigger:"screenIsLocked"];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(600 * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
            if (self->_screenLockedKnown || isScreenLockedOrLoginWindowNow()) {
                [self reconcileLockScreenKeyboard:true trigger:"screenIsLocked-recheck"];
            }
        });
    }];
    [dnc addObserverForName:@"com.apple.screenIsUnlocked" object:nil queue:[NSOperationQueue mainQueue]
                 usingBlock:^(NSNotification *n) {
        (void)n;
        [self reconcileLockScreenKeyboard:false trigger:"screenIsUnlocked"];
    }];

    NSNotificationCenter *wnc = [[NSWorkspace sharedWorkspace] notificationCenter];
    [wnc addObserverForName:NSWorkspaceScreensDidWakeNotification object:nil queue:[NSOperationQueue mainQueue]
                 usingBlock:^(NSNotification *n) {
        (void)n;
        [self reconcileLockScreenKeyboard:isScreenLockedOrLoginWindowNow() trigger:"screensDidWake"];
    }];
    [wnc addObserverForName:NSWorkspaceDidWakeNotification object:nil queue:[NSOperationQueue mainQueue]
                 usingBlock:^(NSNotification *n) {
        (void)n;
        [self reconcileLockScreenKeyboard:isScreenLockedOrLoginWindowNow() trigger:"workspaceDidWake"];
    }];

    [[NSNotificationCenter defaultCenter] addObserverForName:NSApplicationDidChangeScreenParametersNotification
                                                      object:nil
                                                       queue:[NSOperationQueue mainQueue]
                                                  usingBlock:^(NSNotification *n) {
        (void)n;
        [self rebuildForScreenIfNeeded];
    }];

    int t1 = 0, t2 = 0, t3 = 0;
    notify_register_dispatch(kNotifyToggle.UTF8String, &t1, dispatch_get_main_queue(), ^(int t) {
        (void)t;
        if (self->_screenLockedKnown || isScreenLockedOrLoginWindowNow()) {
            [self reconcileLockScreenKeyboard:true trigger:"toggle-while-locked"];
            return;
        }
        [self showPanel:!self.panel.isVisible];
    });
    notify_register_dispatch(kNotifyShow.UTF8String, &t2, dispatch_get_main_queue(), ^(int t) {
        (void)t;
        if (self->_screenLockedKnown || isScreenLockedOrLoginWindowNow()) {
            [self reconcileLockScreenKeyboard:true trigger:"show-while-locked"];
            return;
        }
        if (!hasExternalKeyboardNow()) [self showPanel:YES];
    });
    notify_register_dispatch(kNotifyHide.UTF8String, &t3, dispatch_get_main_queue(), ^(int t) {
        (void)t;
        if (self->_inLockSpace && !hasExternalKeyboardNow()) return;
        [self showPanel:NO];
    });

    [self reconcileLockScreenKeyboard:isScreenLockedOrLoginWindowNow() trigger:"startup"];
}

@end

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc > 1) {
            if (!strcmp(argv[1], "--toggle")) { notify_post(kNotifyToggle.UTF8String); return 0; }
            if (!strcmp(argv[1], "--show"))   { notify_post(kNotifyShow.UTF8String); return 0; }
            if (!strcmp(argv[1], "--hide"))   { notify_post(kNotifyHide.UTF8String); return 0; }
            if (!strcmp(argv[1], "--probe")) {
                tb321fupinyin::PinyinEngine eng;
                auto v = eng.query("nihao");
                const bool uaReady = loadLegacyUaBridge();
                const bool slsReady = loadSkyLightBridge();
                CFTypeRef testDev = createVirtualKbdInstance();
                const bool vhidReady = (testDev != NULL);
                if (testDev) CFRelease(testDev);
                printf("liquidkbd_ready=1 post_event=%d ext_kbd=%d sls_ready=%d vhid_ready=%d ua_on=%d screen_locked=%d pinyin_sample=%s\n",
                       CGPreflightPostEventAccess() ? 1 : 0,
                       hasExternalKeyboardNow() ? 1 : 0,
                       slsReady ? 1 : 0,
                       vhidReady ? 1 : 0,
                       (uaReady && gLegacyUa.isEnabled()) ? 1 : 0,
                       isScreenLockedOrLoginWindowNow() ? 1 : 0,
                       v.empty() ? "-" : v[0].c_str());
                return 0;
            }
            if (strcmp(argv[1], "--daemon") != 0) {
                fprintf(stderr, "usage: tb321fu-liquidkbd [--daemon|--toggle|--show|--hide|--probe]\n");
                return 2;
            }
        }
        NSApplication *app = [NSApplication sharedApplication];
        app.activationPolicy = NSApplicationActivationPolicyAccessory;
        TbLiquidKeyboardApp *del = [[TbLiquidKeyboardApp alloc] init];
        app.delegate = del;
        [app run];
    }
    return 0;
}
