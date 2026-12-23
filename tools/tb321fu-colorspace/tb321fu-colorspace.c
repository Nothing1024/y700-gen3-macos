// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adapted from OPD2515 opd-colorspace.c for Lenovo Legion Y700 Gen 3 (TB321FU).
// Enforces named Display P3 ColorSpace on the synthetic EDID panel when unnamed
// (CGColorSpaceGetName == NULL), eliminating WindowServer CoreAnimation ColorSync pow() overhead.
//
// Usage:
//   tb321fu-colorspace status   # print CGMainDisplayID & CGColorSpaceGetName
//   tb321fu-colorspace p3       # assign /System/Library/ColorSync/Profiles/Display P3.icc
//   tb321fu-colorspace ensure   # assign Display P3.icc only if current colorspace is unnamed
//   tb321fu-colorspace --wait   # wait up to 30s for WindowServer display, then ensure Display P3
//   tb321fu-colorspace reset    # restore default synthetic EDID ICC profile

#include <ApplicationServices/ApplicationServices.h>
#include <ColorSync/ColorSync.h>
#include <CoreFoundation/CoreFoundation.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static const char *kDisplayP3Path = "/System/Library/ColorSync/Profiles/Display P3.icc";

static bool read_cs_name(CGDirectDisplayID did, char *buf, size_t len) {
    snprintf(buf, len, "(null)");
    CGColorSpaceRef cs = CGDisplayCopyColorSpace(did);
    if (!cs) return false;
    CFStringRef name = CGColorSpaceGetName(cs);
    bool named = false;
    if (name && CFStringGetCString(name, buf, (CFIndex)len, kCFStringEncodingUTF8)) {
        named = true;
    }
    CFRelease(cs);
    return named;
}

static int apply_profile(CGDirectDisplayID did, const char *path_or_null) {
    CFUUIDRef uuid = CGDisplayCreateUUIDFromDisplayID(did);
    if (!uuid) {
        fprintf(stderr, "tb321fu-colorspace: CGDisplayCreateUUIDFromDisplayID(%u) failed\n", did);
        return 1;
    }
    CFMutableDictionaryRef dict = CFDictionaryCreateMutable(
        NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!dict) {
        CFRelease(uuid);
        return 1;
    }
    if (path_or_null == NULL) {
        CFDictionarySetValue(dict, kColorSyncDeviceDefaultProfileID, kCFNull);
    } else {
        CFURLRef url = CFURLCreateFromFileSystemRepresentation(
            NULL, (const UInt8 *)path_or_null, (CFIndex)strlen(path_or_null), false);
        if (!url) {
            CFRelease(dict);
            CFRelease(uuid);
            return 1;
        }
        CFDictionarySetValue(dict, kColorSyncDeviceDefaultProfileID, url);
        CFRelease(url);
    }
    bool ok = ColorSyncDeviceSetCustomProfiles(kColorSyncDisplayDeviceClass, uuid, dict);
    CFRelease(dict);
    CFRelease(uuid);
    char after[256];
    read_cs_name(did, after, sizeof(after));
    printf("did=%u ok=%d cs_name=%s\n", did, ok ? 1 : 0, after);
    return ok ? 0 : 1;
}

int main(int argc, char **argv) {
    const char *cmd = (argc >= 2) ? argv[1] : "status";
    if (strcmp(cmd, "--wait") == 0) {
        CGDirectDisplayID did = kCGNullDirectDisplay;
        for (int i = 0; i < 30; ++i) {
            did = CGMainDisplayID();
            if (did != kCGNullDirectDisplay && CGDisplayPixelsWide(did) > 0) break;
            sleep(1);
        }
        if (did == kCGNullDirectDisplay) {
            fprintf(stderr, "tb321fu-colorspace: main display unavailable after 30s\n");
            return 1;
        }
        char cur[256];
        if (read_cs_name(did, cur, sizeof(cur))) {
            printf("did=%u unchanged cs_name=%s\n", did, cur);
            return 0;
        }
        return apply_profile(did, kDisplayP3Path);
    }

    CGDirectDisplayID did = CGMainDisplayID();
    char cur[256];
    bool named = read_cs_name(did, cur, sizeof(cur));

    if (strcmp(cmd, "status") == 0) {
        printf("did=%u cs_name=%s\n", did, cur);
        return 0;
    }
    if (strcmp(cmd, "p3") == 0) {
        return apply_profile(did, kDisplayP3Path);
    }
    if (strcmp(cmd, "ensure") == 0) {
        if (named) {
            printf("did=%u unchanged cs_name=%s\n", did, cur);
            return 0;
        }
        return apply_profile(did, kDisplayP3Path);
    }
    if (strcmp(cmd, "reset") == 0) {
        return apply_profile(did, NULL);
    }
    fprintf(stderr, "usage: %s [status|p3|ensure|--wait|reset]\n", argv[0]);
    return 2;
}
