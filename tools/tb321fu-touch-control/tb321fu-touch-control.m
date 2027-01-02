// SPDX-License-Identifier: BSD-2-Clause-Patent
// tb321fu-touch-control: event-driven Aqua LaunchAgent dispatching TB321FU 11-gesture actions
// (Mission Control, App Expose, Spaces, Launchpad, Show Desktop, Pinch Zoom, 4-finger Touch<->Trackpad
// mode switch with translucent Liquid Glass HUD, and 5-finger Liquid Keyboard toggle).
//
// CLI:
//   tb321fu-touch-control [--status|--mode direct|trackpad|toggle|--sync-defaults|--daemon]
#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#include <dlfcn.h>
#include <notify.h>
#include <os/log.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

enum {
    TB_ACT_NONE = 0,
    TB_ACT_MISSION_CONTROL = 1,
    TB_ACT_APP_EXPOSE = 2,
    TB_ACT_SPACE_NEXT = 3,
    TB_ACT_SPACE_PREV = 4,
    TB_ACT_LAUNCHPAD = 5,
    TB_ACT_SHOW_DESKTOP = 6,
    TB_ACT_ZOOM_IN = 7,
    TB_ACT_ZOOM_OUT = 8,
    TB_ACT_MODE_DIRECT = 9,
    TB_ACT_MODE_TRACKPAD = 10,
    TB_ACT_OSK_TOGGLE = 11,
};

typedef void (*CoreDockSendNotificationFn)(CFStringRef notification, void *unknown);
static CoreDockSendNotificationFn gCoreDockSend = NULL;
static os_log_t gLog = NULL;

static void initCoreDock(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *h = dlopen("/System/Library/Frameworks/ApplicationServices.framework/ApplicationServices", RTLD_LAZY);
        if (h) {
            gCoreDockSend = (CoreDockSendNotificationFn)dlsym(h, "CoreDockSendNotification");
        }
    });
}

static bool isChineseLocale(void) {
    NSArray<NSString *> *langs = [NSLocale preferredLanguages];
    return langs.count > 0 && [langs.firstObject hasPrefix:@"zh"];
}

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

static void postKeyCombo(CGKeyCode keyCode, CGEventFlags flags) {
    // Use private source state and explicitly clear modifier flags on keyUp + FlagsChanged(0)
    // so WindowServer's global HID modifier state never latches Control/Command stuck down.
    CGEventSourceRef src = CGEventSourceCreate(kCGEventSourceStatePrivate);
    CGEventRef dn = CGEventCreateKeyboardEvent(src, keyCode, true);
    CGEventRef up = CGEventCreateKeyboardEvent(src, keyCode, false);
    if (dn && up) {
        CGEventSetFlags(dn, flags);
        CGEventSetFlags(up, 0);
        CGEventPost(kCGHIDEventTap, dn);
        usleep(8000);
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

static int readTouchMode(void) {
    int v = 0;
    size_t sz = sizeof(v);
    if (sysctlbyname("kern.tb321fu.touch_mode", &v, &sz, NULL, 0) != 0) return 0;
    return v ? 1 : 0;
}

static bool writeTouchMode(int v) {
    int nv = v ? 1 : 0;
    return sysctlbyname("kern.tb321fu.touch_mode", NULL, NULL, &nv, sizeof(nv)) == 0;
}

static void syncTrackpadDefaults(void) {
    // Sync standard macOS Trackpad ergonomics for natural scrolling and tap-to-click.
    CFPreferencesSetAppValue(CFSTR("com.apple.swipescrolldirection"), kCFBooleanTrue, kCFPreferencesAnyApplication);
    CFPreferencesSetAppValue(CFSTR("Clicking"), kCFBooleanTrue, CFSTR("com.apple.AppleMultitouchTrackpad"));
    CFPreferencesSetAppValue(CFSTR("TrackpadThreeFingerHorizSwipeGesture"),
                             (__bridge CFNumberRef)@(2), CFSTR("com.apple.AppleMultitouchTrackpad"));
    CFPreferencesAppSynchronize(kCFPreferencesAnyApplication);
    CFPreferencesAppSynchronize(CFSTR("com.apple.AppleMultitouchTrackpad"));
}

@interface TbTouchHudController : NSObject <NSApplicationDelegate>
@property (strong) NSPanel *hudPanel;
@property (strong) NSTextField *hudLabel;
@property (strong) NSTimer *pollTimer;
@property (strong) NSTimer *hideTimer;
@property (assign) BOOL asleep;
@end

@implementation TbTouchHudController

- (void)ensureHudPanel {
    if (self.hudPanel) return;
    NSRect frame = NSMakeRect(0, 0, 260, 56);
    NSPanel *p = [[NSPanel alloc] initWithContentRect:frame
                                            styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
                                              backing:NSBackingStoreBuffered
                                                defer:NO];
    p.opaque = NO;
    p.backgroundColor = NSColor.clearColor;
    p.level = NSFloatingWindowLevel;
    p.ignoresMouseEvents = YES;
    p.hasShadow = YES;
    p.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorTransient;

    NSVisualEffectView *fx = [[NSVisualEffectView alloc] initWithFrame:frame];
    fx.material = NSVisualEffectMaterialHUDWindow;
    fx.blendingMode = NSVisualEffectBlendingModeBehindWindow;
    fx.state = NSVisualEffectStateActive;
    fx.wantsLayer = YES;
    fx.layer.cornerRadius = 18.0;
    fx.layer.masksToBounds = YES;
    fx.layer.borderWidth = 0.75;
    fx.layer.borderColor = [[NSColor colorWithWhite:1.0 alpha:0.22] CGColor];

    NSTextField *lbl = [NSTextField labelWithString:@""];
    lbl.font = [NSFont systemFontOfSize:15 weight:NSFontWeightSemibold];
    lbl.textColor = NSColor.labelColor;
    lbl.alignment = NSTextAlignmentCenter;
    lbl.frame = NSMakeRect(12, 16, 236, 24);
    [fx addSubview:lbl];

    p.contentView = fx;
    self.hudPanel = p;
    self.hudLabel = lbl;
}

- (void)showHud:(NSString *)text {
    [self ensureHudPanel];
    self.hudLabel.stringValue = text;
    NSScreen *scr = [NSScreen mainScreen];
    if (scr) {
        NSRect vf = scr.visibleFrame;
        NSRect f = self.hudPanel.frame;
        f.origin.x = vf.origin.x + (vf.size.width - f.size.width) * 0.5;
        f.origin.y = vf.origin.y + 64.0;
        [self.hudPanel setFrame:f display:YES];
    }
    self.hudPanel.alphaValue = 1.0;
    [self.hudPanel orderFrontRegardless];
    [self.hideTimer invalidate];
    self.hideTimer = [NSTimer scheduledTimerWithTimeInterval:1.25 repeats:NO block:^(NSTimer *t) {
        (void)t;
        [self.hudPanel orderOut:nil];
    }];
}

- (void)dispatchAction:(uint32_t)act arg:(int32_t)arg {
    (void)arg;
    initCoreDock();
    switch (act) {
        case TB_ACT_MISSION_CONTROL:
            if (gCoreDockSend) gCoreDockSend(CFSTR("com.apple.expose.awake"), NULL);
            else postKeyCombo(126 /* Up */, kCGEventFlagMaskControl);
            break;
        case TB_ACT_APP_EXPOSE:
            if (gCoreDockSend) gCoreDockSend(CFSTR("com.apple.expose.front.awake"), NULL);
            else postKeyCombo(125 /* Down */, kCGEventFlagMaskControl);
            break;
        case TB_ACT_SPACE_NEXT:
            postKeyCombo(124 /* Right */, kCGEventFlagMaskControl);
            break;
        case TB_ACT_SPACE_PREV:
            postKeyCombo(123 /* Left */, kCGEventFlagMaskControl);
            break;
        case TB_ACT_LAUNCHPAD:
            if (gCoreDockSend) gCoreDockSend(CFSTR("com.apple.launchpad.toggle"), NULL);
            else postKeyCombo(49 /* Space */, kCGEventFlagMaskCommand);
            break;
        case TB_ACT_SHOW_DESKTOP:
            if (gCoreDockSend) gCoreDockSend(CFSTR("com.apple.showdesktop.awake"), NULL);
            else postKeyCombo(103 /* F11 */, 0);
            break;
        case TB_ACT_ZOOM_IN:
            postKeyCombo(24 /* '=' / '+' */, kCGEventFlagMaskCommand);
            break;
        case TB_ACT_ZOOM_OUT:
            postKeyCombo(27 /* '-' */, kCGEventFlagMaskCommand);
            break;
        case TB_ACT_MODE_DIRECT:
            [self showHud:isChineseLocale() ? @"触控直触模式 (4指轻点切换)" : @"Direct Touch Mode (4-Finger Tap)"];
            notify_post("org.tb321fu.touchmode.changed");
            break;
        case TB_ACT_MODE_TRACKPAD:
            [self showHud:isChineseLocale() ? @"触控板模式 (4指轻点切换)" : @"Trackpad Mode (4-Finger Tap)"];
            notify_post("org.tb321fu.touchmode.changed");
            break;
        case TB_ACT_OSK_TOGGLE:
            notify_post("org.tb321fu.liquidkbd.toggle");
            break;
        default:
            break;
    }
}

- (void)pollActions {
    if (self.asleep) return;
    // Drain up to 8 queued actions per tick.
    for (int i = 0; i < 8; ++i) {
        char buf[64] = {};
        size_t sz = sizeof(buf) - 1;
        if (sysctlbyname("kern.tb321fu.touch_action", buf, &sz, NULL, 0) != 0) break;
        buf[sz < sizeof(buf) ? sz : sizeof(buf) - 1] = '\0';
        unsigned seq = 0, act = 0;
        int arg = 0;
        if (sscanf(buf, "%u %u %d", &seq, &act, &arg) != 3 || seq == 0 || act == 0) break;
        if (gLog) os_log(gLog, "touch action seq=%u act=%u arg=%d", seq, act, arg);
        if (act == TB_ACT_MODE_DIRECT || act == TB_ACT_MODE_TRACKPAD) {
            // A manual switch can supersede a queued HUD. Keep the queued mode if the read fails.
            int mode = 0;
            size_t len = sizeof(mode);
            if (sysctlbyname("kern.tb321fu.touch_mode", &mode, &len, NULL, 0) == 0 && len == sizeof(mode)) {
                act = mode ? TB_ACT_MODE_TRACKPAD : TB_ACT_MODE_DIRECT;
            }
        }
        [self dispatchAction:act arg:arg];
    }
}

- (void)setAsleepState:(BOOL)asleep {
    self.asleep = asleep;
    if (asleep) {
        [self.pollTimer invalidate];
        self.pollTimer = nil;
    } else if (!self.pollTimer) {
        // 40 ms coalesced timer while awake (~0% CPU, zero wakeups during sleep).
        self.pollTimer = [NSTimer scheduledTimerWithTimeInterval:0.04
                                                          target:self
                                                        selector:@selector(pollActions)
                                                        userInfo:nil
                                                         repeats:YES];
        self.pollTimer.tolerance = 0.015;
    }
}

- (void)applicationDidFinishLaunching:(NSNotification *)note {
    (void)note;
    NSNotificationCenter *wc = [[NSWorkspace sharedWorkspace] notificationCenter];
    NSOperationQueue *mq = [NSOperationQueue mainQueue];
    [wc addObserverForName:NSWorkspaceScreensDidSleepNotification object:nil queue:mq usingBlock:^(NSNotification *n) {
        (void)n; [self setAsleepState:YES];
    }];
    [wc addObserverForName:NSWorkspaceWillSleepNotification object:nil queue:mq usingBlock:^(NSNotification *n) {
        (void)n; [self setAsleepState:YES];
    }];
    [wc addObserverForName:NSWorkspaceSessionDidResignActiveNotification object:nil queue:mq usingBlock:^(NSNotification *n) {
        (void)n; [self setAsleepState:YES];
    }];
    [wc addObserverForName:NSWorkspaceScreensDidWakeNotification object:nil queue:mq usingBlock:^(NSNotification *n) {
        (void)n; [self setAsleepState:NO];
    }];
    [wc addObserverForName:NSWorkspaceDidWakeNotification object:nil queue:mq usingBlock:^(NSNotification *n) {
        (void)n; [self setAsleepState:NO];
    }];
    [wc addObserverForName:NSWorkspaceSessionDidBecomeActiveNotification object:nil queue:mq usingBlock:^(NSNotification *n) {
        (void)n; [self setAsleepState:NO];
    }];
    int tok = 0;
    notify_register_dispatch("org.tb321fu.touchmode.hud", &tok, dispatch_get_main_queue(), ^(int t) {
        (void)t;
        const int m = readTouchMode();
        [self dispatchAction:(m ? TB_ACT_MODE_TRACKPAD : TB_ACT_MODE_DIRECT) arg:0];
    });
    [self setAsleepState:NO];
}

@end

int main(int argc, const char **argv) {
    @autoreleasepool {
        gLog = os_log_create("org.tb321fu.touch-control", "gesture");
        if (argc > 1) {
            if (!strcmp(argv[1], "--status")) {
                char gest[256] = {};
                size_t gsz = sizeof(gest) - 1;
                (void)sysctlbyname("kern.tb321fu.touch_gestures", gest, &gsz, NULL, 0);
                printf("touch_mode=%d (%s)\n%s", readTouchMode(),
                       readTouchMode() ? "trackpad" : "direct", gest[0] ? gest : "(unavailable)\n");
                return 0;
            }
            if (!strcmp(argv[1], "--sync-defaults")) {
                syncTrackpadDefaults();
                printf("synced trackpad defaults\n");
                return 0;
            }
            if (!strcmp(argv[1], "--mode") && argc >= 3) {
                int target = readTouchMode();
                if (!strcmp(argv[2], "direct") || !strcmp(argv[2], "0")) target = 0;
                else if (!strcmp(argv[2], "trackpad") || !strcmp(argv[2], "1")) target = 1;
                else if (!strcmp(argv[2], "toggle")) target = target ? 0 : 1;
                else {
                    fprintf(stderr, "usage: tb321fu-touch-control --mode direct|trackpad|toggle\n");
                    return 2;
                }
                if (!writeTouchMode(target)) {
                    fprintf(stderr, "failed to set kern.tb321fu.touch_mode=%d\n", target);
                    return 1;
                }
                notify_post("org.tb321fu.touchmode.hud");
                printf("touch_mode=%d (%s)\n", target, target ? "trackpad" : "direct");
                return 0;
            }
            if (strcmp(argv[1], "--daemon") != 0) {
                fprintf(stderr, "usage: tb321fu-touch-control [--daemon|--status|--mode direct|trackpad|toggle|--sync-defaults]\n");
                return 2;
            }
        }
        NSApplication *app = [NSApplication sharedApplication];
        app.activationPolicy = NSApplicationActivationPolicyAccessory;
        TbTouchHudController *del = [[TbTouchHudController alloc] init];
        app.delegate = del;
        [app run];
    }
    return 0;
}
