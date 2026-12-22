// SPDX-License-Identifier: BSD-2-Clause-Patent
// tb321fu-thermald: Zero-polling event-driven LaunchDaemon for TB321FU macOS 27.3.
// 1. Bridges AppleSMCSensorDispatcher IORegistry "thermal-state" (0..3) property changes
//    to com.apple.system.thermalpressurelevel (NSProcessInfo.thermalState / powerd).
// 2. Mirrors NSProcessInfo.processInfo.lowPowerModeEnabled into kern.tb321fu.lpm (0/1)
//    so macOS Low Power Mode caps CPU/GPU frequencies immediately.
#import <Foundation/Foundation.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <libkern/OSThermalNotification.h>
#include <notify.h>
#include <os/log.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <errno.h>

static os_log_t gLog;
static IONotificationPortRef gPort = NULL;
static io_iterator_t gMatchIter = 0;
static io_service_t gService = 0;
static io_object_t gInterest = 0;
static int gNotifyToken = NOTIFY_TOKEN_INVALID;
static uint64_t gLastPressure = UINT64_MAX;
static int gLastLpm = -1;

static uint64_t pressureFromState(int64_t st) {
    switch (st) {
    case 0: return kOSThermalPressureLevelNominal;
    case 1: return kOSThermalPressureLevelModerate;
    case 2: return kOSThermalPressureLevelHeavy;
    case 3: return kOSThermalPressureLevelTrapping;
    default: return UINT64_MAX;
    }
}

static void publishPressure(int64_t rawState) {
    const uint64_t p = pressureFromState(rawState);
    if (gNotifyToken == NOTIFY_TOKEN_INVALID || p == UINT64_MAX || p == gLastPressure) return;
    const char *key = kOSThermalNotificationPressureLevelName
                          ? kOSThermalNotificationPressureLevelName
                          : "com.apple.system.thermalpressurelevel";
    if (notify_set_state(gNotifyToken, p) == NOTIFY_STATUS_OK &&
        notify_post(key) == NOTIFY_STATUS_OK) {
        gLastPressure = p;
        if (gLog) os_log(gLog, "thermal-state %lld -> pressure %llu", (long long)rawState, (unsigned long long)p);
    }
}

static void syncLowPowerMode(void) {
    int lpm = NSProcessInfo.processInfo.lowPowerModeEnabled ? 1 : 0;
    if (lpm == gLastLpm) return;
    if (sysctlbyname("kern.tb321fu.lpm", NULL, NULL, &lpm, sizeof(lpm)) == 0) {
        gLastLpm = lpm;
        if (gLog) os_log(gLog, "Low Power Mode %d -> kern.tb321fu.lpm", lpm);
    }
}

static void syncFromService(io_service_t svc) {
    if (!svc) return;
    CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, CFSTR("thermal-state"), kCFAllocatorDefault, 0);
    int64_t st = -1;
    if (prop && CFGetTypeID(prop) == CFNumberGetTypeID()) {
        CFNumberGetValue((CFNumberRef)prop, kCFNumberSInt64Type, &st);
    }
    if (prop) CFRelease(prop);
    if (st >= 0) publishPressure(st);
}

static void detachService(void) {
    if (gInterest) { IOObjectRelease(gInterest); gInterest = 0; }
    if (gService) { IOObjectRelease(gService); gService = 0; }
}

static void onInterest(void *refcon, io_service_t svc, uint32_t msgType, void *arg) {
    (void)refcon; (void)arg;
    if (msgType == kIOMessageServicePropertyChange) {
        syncFromService(svc);
    } else if (msgType == kIOMessageServiceIsTerminated) {
        detachService();
    }
}

static void onMatched(void *refcon, io_iterator_t it) {
    (void)refcon;
    for (io_service_t s; (s = IOIteratorNext(it)) != 0;) {
        detachService();
        gService = s;
        if (gPort) {
            IOServiceAddInterestNotification(gPort, gService, kIOGeneralInterest, onInterest, NULL, &gInterest);
        }
        syncFromService(gService);
    }
}

int main(void) {
    @autoreleasepool {
        gLog = os_log_create("com.tb321fu.thermald", "daemon");
        const char *key = kOSThermalNotificationPressureLevelName
                              ? kOSThermalNotificationPressureLevelName
                              : "com.apple.system.thermalpressurelevel";
        if (notify_register_check(key, &gNotifyToken) != NOTIFY_STATUS_OK) return 1;

        gPort = IONotificationPortCreate(kIOMainPortDefault);
        if (!gPort) return 1;
        CFRunLoopAddSource(CFRunLoopGetCurrent(), IONotificationPortGetRunLoopSource(gPort), kCFRunLoopDefaultMode);

        if (IOServiceAddMatchingNotification(gPort, kIOFirstPublishNotification,
                                             IOServiceMatching("AppleSMCSensorDispatcher"),
                                             onMatched, NULL, &gMatchIter) == KERN_SUCCESS) {
            onMatched(NULL, gMatchIter);
        }

        [NSNotificationCenter.defaultCenter addObserverForName:NSProcessInfoPowerStateDidChangeNotification
                                                        object:nil
                                                         queue:NSOperationQueue.mainQueue
                                                    usingBlock:^(NSNotification *n) {
                                                        (void)n;
                                                        syncLowPowerMode();
                                                    }];
        syncLowPowerMode();
        CFRunLoopRun();
        return 0;
    }
}
