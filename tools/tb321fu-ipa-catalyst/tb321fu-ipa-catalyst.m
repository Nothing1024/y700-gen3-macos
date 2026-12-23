// SPDX-License-Identifier: BSD-2-Clause-Patent
// tb321fu-ipa-catalyst: clean-room ARM64 iOS .ipa -> Mac Catalyst converter + explicit-only TCC helper.
// - Hard-refuses FairPlay encrypted binaries (LC_ENCRYPTION_INFO(_64) cryptid != 0)
// - Rewrites LC_BUILD_VERSION PLATFORM_IOS (2) -> PLATFORM_MACCATALYST (6)
// - Patches Info.plist for Mac Catalyst & ad-hoc signs with 4 KiB page alignment (--pagesize 4096)
// - Explicit-only TCC guidance / manual grant CLI (NEVER invoked at boot!)
#import <Foundation/Foundation.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "Tb321fuIpaCatalystCore.h"

static int runTool(NSString *path, NSArray<NSString *> *args) {
    NSTask *t = [[NSTask alloc] init];
    t.executableURL = [NSURL fileURLWithPath:path];
    t.arguments = args;
    NSError *err = nil;
    if (![t launchAndReturnError:&err]) {
        fprintf(stderr, "exec %s failed: %s\n", path.UTF8String, err.localizedDescription.UTF8String);
        return -1;
    }
    [t waitUntilExit];
    return t.terminationStatus;
}

static bool peekMachoMagic(NSString *path) {
    int fd = open(path.fileSystemRepresentation, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return false;
    uint32_t magic = 0;
    ssize_t r = read(fd, &magic, sizeof(magic));
    close(fd);
    if (r != (ssize_t)sizeof(magic)) return false;
    return magic == MH_MAGIC_64 || magic == FAT_MAGIC || magic == FAT_CIGAM;
}

static int patchMachoFile(NSString *path, unsigned *patchedCount) {
    if (!peekMachoMagic(path)) return 0;
    NSError *err = nil;
    NSMutableData *data = [NSMutableData dataWithContentsOfFile:path options:0 error:&err];
    if (!data || data.length < 32) return 0;
    TbIpaPatchReport rep = {};
    TbIpaPatchResult r = tb_ipa_patch_macho_buffer((uint8_t *)data.mutableBytes, data.length, &rep);
    if (r == TB_IPA_NOT_MACHO) return 0;
    if (r == TB_IPA_ERR_ENCRYPTED_FAIRPLAY) {
        fprintf(stderr, "REFUSED: FairPlay encrypted binary (cryptid != 0): %s\n"
                        "Only decrypted / developer-signed ARM64 IPAs are supported.\n",
                path.UTF8String);
        return -2;
    }
    if (r < 0) {
        fprintf(stderr, "ERROR: Mach-O parse failed (%d) for %s\n", (int)r, path.UTF8String);
        return -1;
    }
    if (rep.slices_patched > 0) {
        if (![data writeToFile:path options:NSDataWritingAtomic error:&err]) {
            fprintf(stderr, "ERROR: write failed for %s: %s\n", path.UTF8String, err.localizedDescription.UTF8String);
            return -1;
        }
        *patchedCount += rep.slices_patched;
        printf("  patched Mach-O: %s (platform %u -> %u)\n",
               path.lastPathComponent.UTF8String, rep.orig_platform, rep.new_platform);
    }
    return 1;
}

static int convertIpa(NSString *ipaPath, NSString *outDir) {
    NSFileManager *fm = [NSFileManager defaultManager];
    if (![fm fileExistsAtPath:ipaPath]) {
        fprintf(stderr, "IPA not found: %s\n", ipaPath.UTF8String);
        return 1;
    }
    NSString *tmp = [NSTemporaryDirectory() stringByAppendingPathComponent:
                     [NSString stringWithFormat:@"tb321fu-ipa-%d-%u", (int)getpid(), arc4random()]];
    [fm createDirectoryAtPath:tmp withIntermediateDirectories:YES attributes:nil error:nil];

    int rc = runTool(@"/usr/bin/unzip", @[@"-q", ipaPath, @"-d", tmp]);
    if (rc != 0) {
        fprintf(stderr, "unzip failed rc=%d\n", rc);
        [fm removeItemAtPath:tmp error:nil];
        return 1;
    }

    NSString *payloadDir = [tmp stringByAppendingPathComponent:@"Payload"];
    NSArray<NSString *> *items = [fm contentsOfDirectoryAtPath:payloadDir error:nil];
    NSString *appName = nil;
    for (NSString *it in items) {
        if ([it hasSuffix:@".app"]) { appName = it; break; }
    }
    if (!appName) {
        fprintf(stderr, "No Payload/*.app found inside %s\n", ipaPath.UTF8String);
        [fm removeItemAtPath:tmp error:nil];
        return 1;
    }

    NSString *appDir = [payloadDir stringByAppendingPathComponent:appName];
    NSString *infoPath = [appDir stringByAppendingPathComponent:@"Info.plist"];
    NSMutableDictionary *info = [NSMutableDictionary dictionaryWithContentsOfFile:infoPath];
    if (!info) {
        fprintf(stderr, "Unreadable Info.plist in %s\n", appDir.UTF8String);
        [fm removeItemAtPath:tmp error:nil];
        return 1;
    }

    // Walk all Mach-O binaries inside the .app bundle (main exe + Frameworks + PlugIns)
    unsigned patchedCount = 0;
    NSMutableArray<NSString *> *signedBinaries = [NSMutableArray array];
    NSDirectoryEnumerator *en = [fm enumeratorAtPath:appDir];
    NSString *rel = nil;
    while ((rel = [en nextObject])) {
        NSString *full = [appDir stringByAppendingPathComponent:rel];
        NSDictionary *attrs = [fm attributesOfItemAtPath:full error:nil];
        if (!attrs || ![attrs[NSFileType] isEqualToString:NSFileTypeRegular]) continue;
        int pr = patchMachoFile(full, &patchedCount);
        if (pr < 0) {
            [fm removeItemAtPath:tmp error:nil];
            return 2;
        }
        if (pr > 0) [signedBinaries addObject:full];
    }

    // Remove iOS mobileprovision / CodeSignature before Mac Catalyst ad-hoc signing.
    [fm removeItemAtPath:[appDir stringByAppendingPathComponent:@"embedded.mobileprovision"] error:nil];
    [fm removeItemAtPath:[appDir stringByAppendingPathComponent:@"_CodeSignature"] error:nil];

    info[@"LSRequiresIPhoneOS"] = @NO;
    info[@"CFBundleSupportedPlatforms"] = @[@"MacOSX"];
    if (![info writeToFile:infoPath atomically:YES]) {
        fprintf(stderr, "Failed writing Info.plist\n");
        [fm removeItemAtPath:tmp error:nil];
        return 1;
    }

    // Ad-hoc sign nested Mach-Os first, then the outer .app bundle with 4 KiB page alignment.
    for (NSString *bin in signedBinaries) {
        (void)runTool(@"/usr/bin/codesign", @[@"--force", @"--sign", @"-", @"--pagesize", @"4096", bin]);
    }
    rc = runTool(@"/usr/bin/codesign", @[@"--force", @"--deep", @"--sign", @"-", @"--pagesize", @"4096", appDir]);
    if (rc != 0) {
        fprintf(stderr, "codesign failed rc=%d\n", rc);
        [fm removeItemAtPath:tmp error:nil];
        return 1;
    }

    [fm createDirectoryAtPath:outDir withIntermediateDirectories:YES attributes:nil error:nil];
    NSString *dst = [outDir stringByAppendingPathComponent:appName];
    [fm removeItemAtPath:dst error:nil];
    NSError *mvErr = nil;
    if (![fm moveItemAtPath:appDir toPath:dst error:&mvErr]) {
        fprintf(stderr, "Failed moving converted app to %s: %s\n", dst.UTF8String, mvErr.localizedDescription.UTF8String);
        [fm removeItemAtPath:tmp error:nil];
        return 1;
    }
    [fm removeItemAtPath:tmp error:nil];
    printf("[OK] Converted %s -> %s (%u Mach-O slice(s) rewritten to Mac Catalyst, 4 KiB ad-hoc signed)\n",
           ipaPath.lastPathComponent.UTF8String, dst.UTF8String, patchedCount);
    return 0;
}

static int printTccGuide(const char *bundleId) {
    printf("TB321FU Explicit-Only TCC Permission Guide for %s:\n", bundleId);
    printf("  1. Preferred: System Settings -> Privacy & Security -> grant required toggle for %s.\n", bundleId);
    printf("  2. Reset stale prompt:  tccutil reset All %s\n", bundleId);
    printf("  3. Never run automated TCC database writes at boot; only inspect/grant interactively when needed.\n");
    return 0;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc < 2) {
            fprintf(stderr,
                "usage:\n"
                "  tb321fu-ipa-catalyst convert <input.ipa> [output_dir]\n"
                "  tb321fu-ipa-catalyst --tcc-guide <bundle_id>\n"
                "  tb321fu-ipa-catalyst --probe\n");
            return 2;
        }
        if (!strcmp(argv[1], "--probe")) {
            printf("ipa_catalyst_ready=1 fairplay_guard=strict pagesize=4096 tcc_boot_auto=0\n");
            return 0;
        }
        if (!strcmp(argv[1], "--tcc-guide") && argc >= 3) {
            return printTccGuide(argv[2]);
        }
        if (!strcmp(argv[1], "convert") && argc >= 3) {
            NSString *ipa = [NSString stringWithUTF8String:argv[2]];
            NSString *out = (argc >= 4) ? [NSString stringWithUTF8String:argv[3]]
                                        : [NSHomeDirectory() stringByAppendingPathComponent:@"Applications"];
            return convertIpa(ipa, out);
        }
        fprintf(stderr, "Unknown arguments. Run without args for usage.\n");
        return 2;
    }
}
