// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU Zero-Network Untethered "Reached Desktop" BootGuard Daemon.
//
// Monitors WindowServer liveness, IOAccelerator registration, DPU power/scanout,
// and GPU fault counters for 10 consecutive healthy 1-second checks. Once proven
// healthy, writes "autoreset=0" to kern.tb321fu.control so the tablet runs
// untethered without tripping the 180s hardware watchdog, records build_id STALE
// status to /Users/Shared/tb321fu-bootguard.json, and exits cleanly.

#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#include <libproc.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include "bootguard_health.h"

#define BOOTGUARD_STATE_PATH "/Users/Shared/tb321fu-bootguard.json"
#define ADDON_BUILD_ID_PATH  "/private/var/ngpu/etc/tb321fu-build-id"
#define REQUIRED_STREAK      10
#define MAX_POLL_SECONDS     150

static NSString *
read_sysctl_string(const char *name)
{
    for (int attempt = 0; attempt < 2; ++attempt) {
        size_t len = 0;
        if (sysctlbyname(name, NULL, &len, NULL, 0) != 0 || len == 0 || len > (128u << 10)) {
            return @"";
        }
        /* Rolling perf/wifi logs can grow between the size query and the read; add headroom. */
        size_t cap = len + 4096u;
        if (cap > (192u << 10)) {
            cap = (192u << 10);
        }
        char *buf = (char *)calloc(1, cap + 1);
        if (!buf) {
            return @"";
        }
        size_t actual = cap;
        int rc = sysctlbyname(name, buf, &actual, NULL, 0);
        if (rc == 0) {
            if (actual > cap) {
                actual = cap;
            }
            buf[actual] = '\0';
            NSString *s = [NSString stringWithUTF8String:buf] ?: @"";
            free(buf);
            return s;
        }
        int err = errno;
        free(buf);
        if (err != ENOMEM) {
            return @"";
        }
    }
    return @"";
}

static int32_t
find_windowserver_pid(void)
{
    int n = proc_listallpids(NULL, 0);
    if (n <= 0) {
        return 0;
    }
    int cap = n + 64;
    pid_t *pids = (pid_t *)calloc((size_t)cap, sizeof(pid_t));
    if (!pids) {
        return 0;
    }
    int count = proc_listallpids(pids, cap * (int)sizeof(pid_t));
    int32_t found = 0;
    for (int i = 0; i < count; ++i) {
        if (pids[i] <= 0) continue;
        char name[PROC_PIDPATHINFO_MAXSIZE] = {0};
        if (proc_name(pids[i], name, sizeof(name)) > 0 && strcmp(name, "WindowServer") == 0) {
            found = (int32_t)pids[i];
            break;
        }
    }
    free(pids);
    return found;
}

static int
probe_gpu_accelerator(NSString *__autoreleasing *outPluginName)
{
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOAccelerator"));
    if (!svc) {
        return 0;
    }
    if (outPluginName) {
        CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, CFSTR("MetalPluginName"), kCFAllocatorDefault, 0);
        if (prop && CFGetTypeID(prop) == CFStringGetTypeID()) {
            *outPluginName = (__bridge_transfer NSString *)prop;
        } else {
            if (prop) CFRelease(prop);
            *outPluginName = @"unknown";
        }
    }
    IOObjectRelease(svc);
    return 1;
}

static void
write_state_file(NSDictionary *dict)
{
    NSData *json = [NSJSONSerialization dataWithJSONObject:dict options:NSJSONWritingPrettyPrinted error:nil];
    if (json) {
        [json writeToFile:@BOOTGUARD_STATE_PATH atomically:YES];
    }
}

int
main(void)
{
    @autoreleasepool {
        NSString *kernelBuildId = [read_sysctl_string("kern.tb321fu.build_id")
            stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
        NSString *addonBuildId = [[NSString stringWithContentsOfFile:@ADDON_BUILD_ID_PATH
                                                            encoding:NSUTF8StringEncoding
                                                               error:nil] ?: @""
            stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
        int stale = tb_bootguard_is_stale(kernelBuildId.UTF8String, addonBuildId.UTF8String);

        TbBootguardState st;
        tb_bootguard_init(&st, REQUIRED_STREAK);
        NSString *metalPlugin = @"none";
        BOOL disarmed = NO;
        int disarmRc = -1;

        for (int elapsed = 0; elapsed < MAX_POLL_SECONDS; ++elapsed) {
            int32_t wsPid = find_windowserver_pid();
            NSString *plugin = @"none";
            int gpu = probe_gpu_accelerator(&plugin);
            if (gpu) {
                metalPlugin = plugin;
            }
            NSString *perf = read_sysctl_string("kern.tb321fu.perf");
            NSString *telemetry = read_sysctl_string("kern.tb321fu.telemetry_json");
            int ready = tb_bootguard_step(&st, wsPid, gpu, perf.UTF8String, telemetry.UTF8String);

            if (ready) {
                const char *cmd = "autoreset=0";
                disarmRc = sysctlbyname("kern.tb321fu.control", NULL, NULL, (void *)cmd, strlen(cmd));
                disarmed = (disarmRc == 0);
                fprintf(stdout,
                        "[tb321fu-bootguard] desktop healthy for %ds (ws_pid=%d, plugin=%s, kbuild=%s, abuild=%s, stale=%d) -> autoreset=0 rc=%d\n",
                        st.consecutive_ok, st.ws_pid, metalPlugin.UTF8String,
                        kernelBuildId.UTF8String, addonBuildId.UTF8String, stale, disarmRc);
                fflush(stdout);
                write_state_file(@{
                    @"ok": @(disarmed),
                    @"disarmed": @(disarmed),
                    @"disarm_rc": @(disarmRc),
                    @"consecutive_ok": @(st.consecutive_ok),
                    @"ws_pid": @(st.ws_pid),
                    @"elapsed_sec": @(elapsed + 1),
                    @"kernel_build_id": kernelBuildId ?: @"",
                    @"addon_build_id": addonBuildId ?: @"",
                    @"stale": @((BOOL)(stale != 0)),
                    @"metal_plugin": metalPlugin ?: @"unknown",
                });
                return disarmed ? 0 : 1;
            }
            sleep(1);
        }

        fprintf(stderr,
                "[tb321fu-bootguard] timeout after %ds (streak=%d/%d, ws_pid=%d, plugin=%s, stale=%d); keeping autoreset armed\n",
                MAX_POLL_SECONDS, st.consecutive_ok, st.required_streak, st.ws_pid, metalPlugin.UTF8String, stale);
        write_state_file(@{
            @"ok": @NO,
            @"disarmed": @NO,
            @"consecutive_ok": @(st.consecutive_ok),
            @"ws_pid": @(st.ws_pid),
            @"elapsed_sec": @(MAX_POLL_SECONDS),
            @"kernel_build_id": kernelBuildId ?: @"",
            @"addon_build_id": addonBuildId ?: @"",
            @"stale": @((BOOL)(stale != 0)),
            @"metal_plugin": metalPlugin ?: @"unknown",
        });
        return 1;
    }
}
