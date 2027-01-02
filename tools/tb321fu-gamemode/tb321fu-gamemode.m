// SPDX-License-Identifier: BSD-2-Clause-Patent
// tb321fu-gamemode: clean-room, 100% reversible userland Game Mode LaunchAgent for TB321FU macOS 27.3.
// - Auto-activates when frontmost app is fullscreen AND GPU busy >= 40% for 2 consecutive samples (or manual toggle)
// - Disables LPM ceiling (kern.tb321fu.lpm=0) and holds a clean IOPM display/idle assertion
// - Restores LPM and releases IOPM assertion immediately on exit, sleep, session resign, or SIGTERM
//
// CLI: tb321fu-gamemode [--daemon|--on|--off|--toggle|--status]
#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <IOKit/pwr_mgt/IOPMLib.h>
#include <notify.h>
#include <os/log.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

static const char *kNotifyToggle = "org.tb321fu.gamemode.toggle";
static const char *kNotifyOn     = "org.tb321fu.gamemode.on";
static const char *kNotifyOff    = "org.tb321fu.gamemode.off";

static NSString *stateFilePath(void) {
    NSString *dir = [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Caches"];
    [[NSFileManager defaultManager] createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
    return [dir stringByAppendingPathComponent:@"org.tb321fu.gamemode.state"];
}

static int readGpuBusyPct(void) {
    char buf[16384] = {};
    size_t sz = sizeof(buf) - 1;
    if (sysctlbyname("kern.tb321fu.perf", buf, &sz, NULL, 0) != 0) return 0;
    const char *p = strstr(buf, "TB321FU gpu-dcvs:");
    if (!p) return 0;
    const char *b = strstr(p, "busy=");
    return b ? (int)strtol(b + 5, NULL, 10) : 0;
}

static bool frontmostAppIsFullscreen(void) {
    NSRunningApplication *front = [[NSWorkspace sharedWorkspace] frontmostApplication];
    if (!front || front.processIdentifier <= 0) return false;
    if ([front.bundleIdentifier isEqualToString:@"com.apple.finder"]) return false;

    CFArrayRef wins = CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
                                                 kCGNullWindowID);
    if (!wins) return false;
    CGRect mainBounds = CGDisplayBounds(CGMainDisplayID());
    bool full = false;
    CFIndex n = CFArrayGetCount(wins);
    for (CFIndex i = 0; i < n; ++i) {
        CFDictionaryRef d = (CFDictionaryRef)CFArrayGetValueAtIndex(wins, i);
        CFNumberRef ownerPid = (CFNumberRef)CFDictionaryGetValue(d, kCGWindowOwnerPID);
        CFDictionaryRef bDict = (CFDictionaryRef)CFDictionaryGetValue(d, kCGWindowBounds);
        int pid = 0;
        CGRect r = CGRectZero;
        if (ownerPid && CFNumberGetValue(ownerPid, kCFNumberIntType, &pid) &&
            pid == front.processIdentifier && bDict && CGRectMakeWithDictionaryRepresentation(bDict, &r)) {
            if (r.size.width >= mainBounds.size.width * 0.98 &&
                r.size.height >= mainBounds.size.height * 0.96) {
                full = true;
                break;
            }
        }
    }
    CFRelease(wins);
    return full;
}

static void writeState(bool active, bool manual) {
    NSString *txt = [NSString stringWithFormat:@"active=%d manual=%d\n", active ? 1 : 0, manual ? 1 : 0];
    [txt writeToFile:stateFilePath() atomically:YES encoding:NSUTF8StringEncoding error:nil];
}

@interface TbGameModeApp : NSObject <NSApplicationDelegate>
@property (assign) BOOL active;
@property (assign) BOOL manualOn;
@property (assign) BOOL asleep;
@property (assign) int savedLpm;
@property (assign) BOOL savedOsLpm;
@property (assign) int highGpuStreak;
@property (assign) IOPMAssertionID pmAssertion;
@property (strong) NSTimer *checkTimer;
@property (strong) os_log_t log;
@property (strong) dispatch_source_t termSrc;
@end

@implementation TbGameModeApp

- (void)enterGameMode {
    if (self.active || self.asleep) return;
    self.active = YES;
    int lpm = 0;
    size_t sz = sizeof(lpm);
    if (sysctlbyname("kern.tb321fu.lpm", &lpm, &sz, NULL, 0) == 0) {
        self.savedLpm = lpm;
        self.savedOsLpm = NSProcessInfo.processInfo.lowPowerModeEnabled;
        if (lpm != 0) {
            int zero = 0;
            (void)sysctlbyname("kern.tb321fu.lpm", NULL, NULL, &zero, sizeof(zero));
        }
    }
    if (self.pmAssertion == kIOPMNullAssertionID) {
        IOPMAssertionID aid = kIOPMNullAssertionID;
        if (IOPMAssertionCreateWithName(kIOPMAssertionTypePreventUserIdleDisplaySleep,
                                        kIOPMAssertionLevelOn,
                                        CFSTR("TB321FU Game Mode"), &aid) == kIOReturnSuccess) {
            self.pmAssertion = aid;
        }
    }
    writeState(true, self.manualOn);
    os_log(self.log, "GameMode ON (manual=%d)", self.manualOn ? 1 : 0);
    notify_post("org.tb321fu.gamemode.changed");
}

- (void)exitGameMode {
    self.highGpuStreak = 0;
    if (!self.active) return;
    self.active = NO;
    if (self.pmAssertion != kIOPMNullAssertionID) {
        IOPMAssertionRelease(self.pmAssertion);
        self.pmAssertion = kIOPMNullAssertionID;
    }
    // thermald may already have mirrored a switch out of Low Power Mode.
    // A limit found while that mode was off was set by hand: put it back.
    if (self.savedLpm != 0 && (!self.savedOsLpm || NSProcessInfo.processInfo.lowPowerModeEnabled)) {
        int v = self.savedLpm;
        (void)sysctlbyname("kern.tb321fu.lpm", NULL, NULL, &v, sizeof(v));
    }
    self.savedLpm = 0;
    writeState(false, self.manualOn);
    os_log(self.log, "GameMode OFF");
    notify_post("org.tb321fu.gamemode.changed");
}

- (void)evaluate {
    if (self.asleep) {
        [self exitGameMode];
        return;
    }
    if (self.manualOn) {
        [self enterGameMode];
        return;
    }
    bool full = frontmostAppIsFullscreen();
    if (full && readGpuBusyPct() >= 40) {
        self.highGpuStreak += 1;
        if (self.highGpuStreak >= 2) [self enterGameMode];
    } else {
        self.highGpuStreak = 0;
        if (!full && self.active) [self exitGameMode];
    }
}

- (void)applicationDidFinishLaunching:(NSNotification *)note {
    (void)note;
    self.log = os_log_create("org.tb321fu.gamemode", "main");
    self.pmAssertion = kIOPMNullAssertionID;
    writeState(false, false);

    NSNotificationCenter *wc = [[NSWorkspace sharedWorkspace] notificationCenter];
    NSOperationQueue *mq = [NSOperationQueue mainQueue];
    [wc addObserverForName:NSWorkspaceDidActivateApplicationNotification object:nil queue:mq usingBlock:^(NSNotification *n) {
        (void)n; [self evaluate];
    }];
    [wc addObserverForName:NSWorkspaceScreensDidSleepNotification object:nil queue:mq usingBlock:^(NSNotification *n) {
        (void)n; self.asleep = YES; [self exitGameMode];
    }];
    [wc addObserverForName:NSWorkspaceWillSleepNotification object:nil queue:mq usingBlock:^(NSNotification *n) {
        (void)n; self.asleep = YES; [self exitGameMode];
    }];
    [wc addObserverForName:NSWorkspaceSessionDidResignActiveNotification object:nil queue:mq usingBlock:^(NSNotification *n) {
        (void)n; self.asleep = YES; [self exitGameMode];
    }];
    [wc addObserverForName:NSWorkspaceScreensDidWakeNotification object:nil queue:mq usingBlock:^(NSNotification *n) {
        (void)n; self.asleep = NO; [self evaluate];
    }];
    [wc addObserverForName:NSWorkspaceDidWakeNotification object:nil queue:mq usingBlock:^(NSNotification *n) {
        (void)n; self.asleep = NO; [self evaluate];
    }];
    [wc addObserverForName:NSWorkspaceSessionDidBecomeActiveNotification object:nil queue:mq usingBlock:^(NSNotification *n) {
        (void)n; self.asleep = NO; [self evaluate];
    }];

    signal(SIGTERM, SIG_IGN);
    self.termSrc = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, dispatch_get_main_queue());
    dispatch_source_set_event_handler(self.termSrc, ^{
        [self exitGameMode];
        exit(0);
    });
    dispatch_resume(self.termSrc);

    int t1 = 0, t2 = 0, t3 = 0;
    notify_register_dispatch(kNotifyToggle, &t1, dispatch_get_main_queue(), ^(int t) {
        (void)t;
        self.manualOn = !self.manualOn;
        if (self.manualOn) [self enterGameMode];
        else [self exitGameMode];
    });
    notify_register_dispatch(kNotifyOn, &t2, dispatch_get_main_queue(), ^(int t) {
        (void)t; self.manualOn = YES; [self enterGameMode];
    });
    notify_register_dispatch(kNotifyOff, &t3, dispatch_get_main_queue(), ^(int t) {
        (void)t; self.manualOn = NO; [self exitGameMode];
    });

    self.checkTimer = [NSTimer scheduledTimerWithTimeInterval:5.0 target:self selector:@selector(evaluate) userInfo:nil repeats:YES];
    self.checkTimer.tolerance = 1.0;
}

- (void)applicationWillTerminate:(NSNotification *)note {
    (void)note;
    [self exitGameMode];
}

@end

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc > 1) {
            if (!strcmp(argv[1], "--toggle")) { notify_post(kNotifyToggle); return 0; }
            if (!strcmp(argv[1], "--on"))     { notify_post(kNotifyOn); return 0; }
            if (!strcmp(argv[1], "--off"))    { notify_post(kNotifyOff); return 0; }
            if (!strcmp(argv[1], "--status")) {
                NSString *s = [NSString stringWithContentsOfFile:stateFilePath() encoding:NSUTF8StringEncoding error:nil];
                printf("%s", s ? s.UTF8String : "active=0 manual=0\n");
                return 0;
            }
            if (strcmp(argv[1], "--daemon") != 0) {
                fprintf(stderr, "usage: tb321fu-gamemode [--daemon|--on|--off|--toggle|--status]\n");
                return 2;
            }
        }
        NSApplication *app = [NSApplication sharedApplication];
        app.activationPolicy = NSApplicationActivationPolicyProhibited;
        TbGameModeApp *del = [[TbGameModeApp alloc] init];
        app.delegate = del;
        [app run];
    }
    return 0;
}
