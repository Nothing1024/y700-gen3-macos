#!/usr/bin/env python3
"""Build pure-C11 + Non-ARC ObjC Metal2Adreno.bundle for macOS 27.3 (arm64e, 4 KiB pages).

Leaves ../refs/Metal2Adreno completely untouched by copying source into
<device-repo>/.cache/m2a-macos27/src, applying the 5 macOS 27.3 adaptations:
  1) ios_adreno.c matches "IOAccelerator" / "AGXAccelerator" as well as "IOAcceleratorES"
  2) M2ADevice.m disables iPadOS 24A446/24B156 CARenderServerStart vm_write under TARGET_OS_OSX
  3) M2ADevice.m adds M2AMacDiscoveryDevice : IOGPUMetalDevice + pure-C/Non-ARC ObjC IOGPUMetalDeviceShim
  4) Links -F .../PrivateFrameworks -framework IOGPU, sets NSPrincipalClass=M2AMacDiscoveryDevice,
     LSMinimumSystemVersion=27.0, macOS bundle layout Contents/MacOS/Metal2Adreno
  5) Ad-hoc codesigns with --pagesize 4096 and verifies zero C++ symbols and valid 4K CDHash.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import subprocess

HERE = Path(__file__).resolve()
DEVICE = HERE.parents[1]
UNIXNU_DIR = DEVICE.parent
M2A_REF = (
    UNIXNU_DIR / "refs/metal2adreno"
    if (UNIXNU_DIR / "refs/metal2adreno/.git").exists()
    else UNIXNU_DIR / "refs/Metal2Adreno"
)
M2A_DEPS = UNIXNU_DIR / ".cache/m2a-deps"
CACHE_ROOT = DEVICE / ".cache/m2a-macos27"
M2A_BASE_PATCH = DEVICE / "patches/metal2adreno/tb321fu-macos27-m2a-base.patch"
MESA_25_URL = "https://archive.mesa3d.org/mesa-25.0.7.tar.xz"
MESA_25_SHA256 = "592272df3cf01e85e7db300c449df5061092574d099da275d19e97ef0510f8a6"

M2A_NV12_P010_H = r"""// SPDX-License-Identifier: MIT
#ifndef M2A_NV12_H
#define M2A_NV12_H

#include <Accelerate/Accelerate.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

enum {
    M2A_420F = 0x34323066u, /* '420f' NV12 full range */
    M2A_420V = 0x34323076u, /* '420v' NV12 video range */
    M2A_X420 = 0x78343230u, /* 'x420' P010 10-bit video range */
    M2A_XF20 = 0x78663230u, /* 'xf20' P010 10-bit full range */
};

static inline bool m2a_nv12_is_fourcc(uint32_t fmt) {
    return fmt == M2A_420F || fmt == M2A_420V || fmt == M2A_X420 || fmt == M2A_XF20;
}

static inline bool m2a_nv12_pitch_fits(size_t stride, size_t rows, size_t need, size_t room) {
    return rows && need && stride >= need && room >= need && rows-1 <= (room-need)/stride;
}

static inline uint8_t m2a_clamp_u8(int v) {
    return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

// Convert 8-bit NV12 ('420v'/'420f') or 10-bit P010 ('x420'/'xf20') two-plane IOSurface to BGRA8.
static inline bool m2a_nv12_to_bgra(uint32_t format, size_t width, size_t height,
                                     void *allocation, size_t bytes,
                                     void *luma, size_t y_pitch, void *chroma, size_t uv_pitch,
                                     void *dest, size_t dest_pitch, size_t dest_bytes) {
    const uintptr_t base = (uintptr_t)allocation;
    const uintptr_t yp = (uintptr_t)luma, uv = (uintptr_t)chroma, dst = (uintptr_t)dest;
    const bool p010 = (format == M2A_X420 || format == M2A_XF20);
    const size_t planeNeed = p010 ? (width * 2u) : width;
    if (!m2a_nv12_is_fourcc(format) || !base || !yp || !uv || !dst ||
        !width || !height || ((width | height) & 1u) || width > 16384u || height > 16384u ||
        bytes > UINTPTR_MAX - base || dest_bytes > UINTPTR_MAX - dst ||
        !(dst + dest_bytes <= base || base + bytes <= dst) ||
        yp < base || uv <= yp || uv - base >= bytes ||
        !m2a_nv12_pitch_fits(y_pitch, height, planeNeed, uv - yp) ||
        !m2a_nv12_pitch_fits(uv_pitch, height / 2u, planeNeed, bytes - (uv - base)) ||
        !m2a_nv12_pitch_fits(dest_pitch, height, width * 4u, dest_bytes)) {
        return false;
    }
    if (p010) {
        const bool full = (format == M2A_XF20);
        const uint8_t *yBase = (const uint8_t *)luma;
        const uint8_t *uvBase = (const uint8_t *)chroma;
        uint8_t *dBase = (uint8_t *)dest;
        for (size_t row = 0; row < height; ++row) {
            const uint16_t *yRow = (const uint16_t *)(yBase + row * y_pitch);
            const uint16_t *uvRow = (const uint16_t *)(uvBase + (row >> 1) * uv_pitch);
            uint8_t *dRow = dBase + row * dest_pitch;
            for (size_t col = 0; col < width; col += 2u) {
                const int d = (int)(uvRow[col] >> 8) - 128;
                const int e = (int)(uvRow[col + 1u] >> 8) - 128;
                const int rOff = full ? (403 * e + 128) : (459 * e + 128);
                const int gOff = full ? (-48 * d - 120 * e + 128) : (-55 * d - 136 * e + 128);
                const int bOff = full ? (475 * d + 128) : (541 * d + 128);
                for (size_t k = 0; k < 2u; ++k) {
                    const int y8 = (int)(yRow[col + k] >> 8);
                    const int c = full ? (y8 * 256) : ((y8 - 16) * 298);
                    uint8_t *px = dRow + (col + k) * 4u;
                    px[0] = m2a_clamp_u8((c + bOff) >> 8);
                    px[1] = m2a_clamp_u8((c + gOff) >> 8);
                    px[2] = m2a_clamp_u8((c + rOff) >> 8);
                    px[3] = 255u;
                }
            }
        }
        return true;
    }
    const vImage_YpCbCrPixelRange full = {0,128,255,255,255,0,255,1};
    const vImage_YpCbCrPixelRange video = {16,128,235,240,255,0,255,1};
    const vImage_YpCbCrPixelRange *range = format == M2A_420F ? &full : &video;
    vImage_YpCbCrToARGB conversion;
    if (vImageConvert_YpCbCrToARGB_GenerateConversion(kvImage_YpCbCrToARGBMatrix_ITU_R_709_2,
            range, &conversion, kvImage420Yp8_CbCr8, kvImageARGB8888, kvImageNoFlags)) {
        return false;
    }
    const vImage_Buffer y = {luma, height, width, y_pitch};
    const vImage_Buffer cbcr = {chroma, height/2u, width/2u, uv_pitch};
    const vImage_Buffer out = {dest, height, width, dest_pitch};
    const uint8_t bgra[4] = {3,2,1,0};
    return vImageConvert_420Yp8_CbCr8ToARGB8888(&y, &cbcr, &out, &conversion,
                                               bgra, 255, kvImageDoNotTile) == kvImageNoError;
}
#endif
"""

M2A_NEW_LIBRARY_WITH_SOURCE_OBJC = r"""
#ifdef __APPLE__
static bool m2a_codegen_service_request(uint32_t reqType,
                                        const uint8_t *reqBytes,
                                        size_t reqLen,
                                        const char *cacheDir,
                                        NSData **outMetallibRetained,
                                        bool *outCached,
                                        char *errOut,
                                        size_t errCap);

static NSString *m2a_msl_quote_arg(NSString *text) {
    if (!text) {
        return @"";
    }
    NSCharacterSet *cs = [NSCharacterSet characterSetWithCharactersInString:@" \t\"'"];
    if ([text rangeOfCharacterFromSet:cs].location == NSNotFound) {
        return text;
    }
    NSString *esc = [[text stringByReplacingOccurrencesOfString:@"\\" withString:@"\\\\"]
                     stringByReplacingOccurrencesOfString:@"\"" withString:@"\\\""];
    return [NSString stringWithFormat:@"\"%@\"", esc];
}

static NSString *m2a_msl_build_args(MTLCompileOptions *options, NSString *source) {
    NSMutableArray *args = [NSMutableArray arrayWithObjects:@"--driver-mode=metal", @"-x", @"metal", nil];
    NSUInteger version = (options && options.languageVersion)
                             ? (NSUInteger)options.languageVersion
                             : (NSUInteger)0x00030001u; /* MTLLanguageVersion3_1 */
    unsigned major = (unsigned)(version >> 16);
    unsigned minor = (unsigned)(version & 0xffffu);
    [args addObject:[NSString stringWithFormat:(major >= 3u ? @"-std=metal%u.%u" : @"-std=macos-metal%u.%u"),
                                               major, minor]];

    SEL modeSel = sel_registerName("mathMode");
    SEL fnSel = sel_registerName("mathFloatingPointFunctions");
    NSString *modeName = nil;
    NSString *fnName = nil;
    if (options && [options respondsToSelector:modeSel] && [options respondsToSelector:fnSel]) {
        NSInteger m = ((NSInteger (*)(id, SEL))objc_msgSend)(options, modeSel);
        NSInteger f = ((NSInteger (*)(id, SEL))objc_msgSend)(options, fnSel);
        if (m == 0) modeName = @"safe";
        else if (m == 1) modeName = @"relaxed";
        else if (m == 2) modeName = @"fast";
        if (f == 0) fnName = @"fast";
        else if (f == 1) fnName = @"precise";
    }
    if (modeName && fnName) {
        [args addObject:[@"-fmetal-math-mode=" stringByAppendingString:modeName]];
        [args addObject:[@"-fmetal-math-fp32-functions=" stringByAppendingString:fnName]];
    } else {
        SEL fastSel = sel_registerName("fastMathEnabled");
        BOOL fast = (options && [options respondsToSelector:fastSel])
                        ? ((BOOL (*)(id, SEL))objc_msgSend)(options, fastSel)
                        : YES;
        [args addObject:(fast ? @"-ffast-math" : @"-fno-fast-math")];
    }
    if (options && [options respondsToSelector:@selector(preserveInvariance)] && options.preserveInvariance) {
        [args addObject:@"-fpreserve-invariance"];
    }
    if (options && [options respondsToSelector:@selector(optimizationLevel)] &&
        options.optimizationLevel == MTLLibraryOptimizationLevelSize) {
        [args addObject:@"-Os"];
    }
    NSDictionary *macros = options ? options.preprocessorMacros : nil;
    if (macros && [macros count] > 0u) {
        NSArray *keys = [[macros allKeys] sortedArrayUsingSelector:@selector(compare:)];
        for (NSString *k in keys) {
            id v = [macros objectForKey:k];
            if (k && v) {
                [args addObject:m2a_msl_quote_arg([NSString stringWithFormat:@"-D%@=%@", k, v])];
            }
        }
    }
    NSString *extraArgs = nil;
    SEL extraSel = sel_registerName("additionalCompilerArguments");
    if (options && [options respondsToSelector:extraSel]) {
        id raw = ((id (*)(id, SEL))objc_msgSend)(options, extraSel);
        if ([raw isKindOfClass:[NSString class]] && [(NSString *)raw length] > 0u) {
            extraArgs = (NSString *)raw;
            [args addObject:extraArgs];
        }
    }
    if ((extraArgs && [extraArgs rangeOfString:@"_BUILDING_CORE_IMAGE_LIB_"].location != NSNotFound) ||
        (source && [source rangeOfString:@"CIKernelMetalLib.h"].location != NSNotFound)) {
        if (access("/System/Library/Frameworks/CoreImage.framework/Versions/A/Headers/CIKernelMetalLib.h", R_OK) == 0) {
            [args addObject:@"-I/System/Library/Frameworks/CoreImage.framework/Versions/A/Headers"];
        }
    }
    char modDir[512];
    modDir[0] = '\0';
    uid_t euid = geteuid();
    if (euid == 88u || euid == 0u) {
        snprintf(modDir, sizeof(modDir), "/private/var/tmp/NativeAdrenoMetal.cache/m2a_msl_mod_%u", (unsigned)euid);
        (void)mkdir(modDir, 0700);
    }
    if (modDir[0] == '\0' || access(modDir, W_OK | X_OK) != 0) {
        char baseDir[384];
        size_t n = confstr(_CS_DARWIN_USER_CACHE_DIR, baseDir, sizeof(baseDir));
        if (n == 0u || n >= sizeof(baseDir)) {
            n = confstr(_CS_DARWIN_USER_TEMP_DIR, baseDir, sizeof(baseDir));
        }
        if (n > 1u && n < sizeof(baseDir)) {
            while (n > 2u && baseDir[n - 2u] == '/') { baseDir[--n - 1u] = '\0'; }
            snprintf(modDir, sizeof(modDir), "%s/m2a_msl_mod_%u", baseDir, (unsigned)euid);
            (void)mkdir(modDir, 0700);
        }
    }
    if (modDir[0] == '\0' || access(modDir, W_OK | X_OK) != 0) {
        const char *tmp = getenv("TMPDIR");
        if (tmp && tmp[0] != '\0') {
            snprintf(modDir, sizeof(modDir), "%s/m2a_msl_mod_%u", tmp, (unsigned)euid);
            (void)mkdir(modDir, 0700);
        }
    }
    if (modDir[0] != '\0' && access(modDir, W_OK | X_OK) == 0) {
        NSString *md = [NSString stringWithUTF8String:modDir];
        if (md) {
            [args addObject:m2a_msl_quote_arg([@"-fmodules-cache-path=" stringByAppendingString:md])];
        }
    }
    return [args componentsJoinedByString:@" "];
}
#endif

- (id<MTLLibrary>)newLibraryWithSource:(NSString *)source
                               options:(MTLCompileOptions *)options
                                 error:(NSError **)error {
    if (!source || [source length] == 0u) {
        if (error) {
            *error = [NSError errorWithDomain:MTLLibraryErrorDomain
                                         code:MTLLibraryErrorCompileFailure
                                     userInfo:[NSDictionary dictionaryWithObject:@"Empty MSL source"
                                                                          forKey:NSLocalizedDescriptionKey]];
        }
        return nil;
    }
#ifdef __APPLE__
    NSData *srcUtf8 = [source dataUsingEncoding:NSUTF8StringEncoding];
    if (!srcUtf8 || [srcUtf8 length] == 0u) {
        if (error) {
            *error = [NSError errorWithDomain:MTLLibraryErrorDomain
                                         code:MTLLibraryErrorCompileFailure
                                     userInfo:[NSDictionary dictionaryWithObject:@"Invalid UTF-8 MSL source"
                                                                          forKey:NSLocalizedDescriptionKey]];
        }
        return nil;
    }
    NSString *optNs = m2a_msl_build_args(options, source);
    const char *optStr = optNs ? [optNs UTF8String] : "";
    if (!optStr) {
        optStr = "";
    }
    uint64_t srcLen = (uint64_t)[srcUtf8 length];
    uint64_t sourceBytes = (srcLen + 1ULL + 3ULL) & ~3ULL;
    uint64_t optionBytes = (uint64_t)strlen(optStr) + 1ULL;
    size_t reqLen = (size_t)(16ULL + sourceBytes + optionBytes);
    uint8_t *req = (uint8_t *)calloc(1u, reqLen);
    if (!req) {
        if (error) {
            *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorInternal userInfo:nil];
        }
        return nil;
    }
    memcpy(req, &sourceBytes, 8u);
    memcpy(req + 8u, &optionBytes, 8u);
    memcpy(req + 16u, [srcUtf8 bytes], (size_t)srcLen);
    memcpy(req + 16u + (size_t)sourceBytes, optStr, (size_t)optionBytes);

    struct m2a_plugin_device_state *st = m2a_plugin_device_state_for((id<MTLDevice>)self);
#ifdef M2A_ENABLE_COMPILER
    const char *cacheDir = (st && st->shader_cache_dir[0] != '\0') ? st->shader_cache_dir : NULL;
#else
    const char *cacheDir = NULL;
    (void)st;
#endif
    NSData *metallib = nil;
    bool cached = false;
    char errBuf[256];
    errBuf[0] = '\0';
    bool ok = m2a_codegen_service_request(13u, req, reqLen, cacheDir, &metallib, &cached, errBuf, sizeof(errBuf));
    free(req);
    (void)cached;

    if (ok && metallib && [metallib length] >= 4u && memcmp([metallib bytes], "MTLB", 4u) == 0) {
        id<MTLLibrary> lib = [self newLibraryWithData:metallib error:error];
        [metallib release];
        return lib;
    }
    [metallib release];
    if (error) {
        NSString *msg = (errBuf[0] != '\0')
                            ? [NSString stringWithUTF8String:errBuf]
                            : @"MTLCompiler MSL compilation failed";
        *error = [NSError errorWithDomain:MTLLibraryErrorDomain
                                     code:MTLLibraryErrorCompileFailure
                                 userInfo:[NSDictionary dictionaryWithObject:(msg ?: @"MSL compile failed")
                                                                      forKey:NSLocalizedDescriptionKey]];
    }
    return nil;
#else
    (void)options;
    (void)error;
    return [self newDefaultLibrary];
#endif
}
"""

IOGPU_SHIM_OBJC = r"""
#if TARGET_OS_OSX
#include <CommonCrypto/CommonDigest.h>
#include <mach/mach_time.h>
#include <objc/runtime.h>
#include <sys/sysctl.h>
#include <unistd.h>

@interface IOGPUMetalDevice : NSObject
@end

@interface M2AMacDiscoveryDevice : IOGPUMetalDevice
- (id)initWithAcceleratorPort:(unsigned int)port;
@end

static io_service_t g_m2a_mac_accel_port = 0u;
static id g_m2a_mac_accel_service = nil;
static uintptr_t g_m2a_mac_wrapper_ptr = 0u;
static pthread_mutex_t g_m2a_mac_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t g_m2a_mac_shim_once = PTHREAD_ONCE_INIT;

static void m2a_iogpu_set_accel_service(id self, SEL _cmd, id svc) {
    (void)self; (void)_cmd;
    pthread_mutex_lock(&g_m2a_mac_lock);
    if (svc != g_m2a_mac_accel_service) {
        [svc retain];
        [g_m2a_mac_accel_service release];
        g_m2a_mac_accel_service = svc;
    }
    pthread_mutex_unlock(&g_m2a_mac_lock);
}
static io_service_t m2a_iogpu_accel_port(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    return g_m2a_mac_accel_port;
}
static void m2a_iogpu_set_wrapper(id self, SEL _cmd, id wrapper) {
    (void)self; (void)_cmd;
    pthread_mutex_lock(&g_m2a_mac_lock);
    g_m2a_mac_wrapper_ptr = (uintptr_t)wrapper;
    pthread_mutex_unlock(&g_m2a_mac_lock);
}
static id m2a_iogpu_get_wrapper(id self, SEL _cmd) {
    (void)_cmd;
    pthread_mutex_lock(&g_m2a_mac_lock);
    id w = (id)g_m2a_mac_wrapper_ptr;
    pthread_mutex_unlock(&g_m2a_mac_lock);
    return w ? w : self;
}
static BOOL m2a_iogpu_yes(id self, SEL _cmd) { (void)self; (void)_cmd; return YES; }
static BOOL m2a_iogpu_no(id self, SEL _cmd) { (void)self; (void)_cmd; return NO; }
static uint64_t m2a_iogpu_zero64(id self, SEL _cmd) { (void)self; (void)_cmd; return 0ULL; }
static uint32_t m2a_iogpu_zero32(id self, SEL _cmd) { (void)self; (void)_cmd; return 0u; }
static uint32_t m2a_iogpu_one32(id self, SEL _cmd) { (void)self; (void)_cmd; return 1u; }
static void m2a_iogpu_noop(id self, SEL _cmd) { (void)self; (void)_cmd; }
static void m2a_iogpu_noop_u64(id self, SEL _cmd, uint64_t v) { (void)self; (void)_cmd; (void)v; }
static BOOL m2a_iogpu_amp_count(id self, SEL _cmd, NSUInteger c) { (void)self; (void)_cmd; return c == 1u; }
static uint64_t m2a_iogpu_cmdbuf_args_size(id self, SEL _cmd) { (void)self; (void)_cmd; return 48ULL; }
static uint64_t m2a_iogpu_workingset(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    return [[NSProcessInfo processInfo] physicalMemory] / 3ULL * 2ULL;
}
static NSUInteger m2a_iogpu_core_count(id self, SEL _cmd) { (void)self; (void)_cmd; return 8u; }
static uint64_t m2a_iogpu_stub(id self, SEL _cmd) { (void)self; (void)_cmd; return 0ULL; }

static char k_m2a_prio_key;
static char k_m2a_bg_prio_key;
static NSUInteger m2a_iogpu_get_prio(id self, SEL _cmd) {
    (void)_cmd;
    NSNumber *n = objc_getAssociatedObject(self, &k_m2a_prio_key);
    return n ? [n unsignedIntegerValue] : 1u;
}
static NSUInteger m2a_iogpu_get_bg_prio(id self, SEL _cmd) {
    (void)_cmd;
    NSNumber *n = objc_getAssociatedObject(self, &k_m2a_bg_prio_key);
    return n ? [n unsignedIntegerValue] : 2u;
}
static BOOL m2a_iogpu_set_prio(id self, SEL _cmd, NSUInteger p) {
    (void)_cmd;
    objc_setAssociatedObject(self, &k_m2a_prio_key, [NSNumber numberWithUnsignedInteger:p], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    return YES;
}
static BOOL m2a_iogpu_set_prio_off(id self, SEL _cmd, NSUInteger p, NSUInteger off) {
    (void)off;
    return m2a_iogpu_set_prio(self, _cmd, p);
}
static BOOL m2a_iogpu_set_both_prio(id self, SEL _cmd, NSUInteger p, NSUInteger bg) {
    (void)_cmd;
    objc_setAssociatedObject(self, &k_m2a_prio_key, [NSNumber numberWithUnsignedInteger:p], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    objc_setAssociatedObject(self, &k_m2a_bg_prio_key, [NSNumber numberWithUnsignedInteger:bg], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    return YES;
}

static char k_m2a_user_dict_key;
static id m2a_iogpu_user_dict(id self, SEL _cmd) {
    (void)_cmd;
    pthread_mutex_lock(&g_m2a_mac_lock);
    NSMutableDictionary *d = objc_getAssociatedObject(self, &k_m2a_user_dict_key);
    if (!d) {
        d = [NSMutableDictionary dictionary];
        objc_setAssociatedObject(self, &k_m2a_user_dict_key, d, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    pthread_mutex_unlock(&g_m2a_mac_lock);
    return d;
}

static char k_m2a_bchash_key;
static atomic_uint_fast64_t g_m2a_bchash_serial = 1u;
static const void *m2a_iogpu_bitcode_hash(id self, SEL _cmd) {
    (void)_cmd;
    pthread_mutex_lock(&g_m2a_mac_lock);
    NSData *h = objc_getAssociatedObject(self, &k_m2a_bchash_key);
    if (!h) {
        uint64_t s = (uint64_t)atomic_fetch_add_explicit(&g_m2a_bchash_serial, 1u, memory_order_relaxed);
        NSString *nm = [self respondsToSelector:@selector(name)] ? [(id)self performSelector:@selector(name)] : @"?";
        NSString *txt = [NSString stringWithFormat:@"%@#%llu", nm ?: @"?", (unsigned long long)s];
        NSData *bytes = [txt dataUsingEncoding:NSUTF8StringEncoding];
        NSMutableData *dig = [NSMutableData dataWithLength:CC_SHA256_DIGEST_LENGTH];
        CC_SHA256([bytes bytes], (CC_LONG)[bytes length], (unsigned char *)[dig mutableBytes]);
        h = dig;
        objc_setAssociatedObject(self, &k_m2a_bchash_key, h, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    const void *ptr = [h bytes];
    pthread_mutex_unlock(&g_m2a_mac_lock);
    return ptr;
}

static Class m2a_iogpu_ref_class(Class cls) {
    static const struct { const char *m2a; const char *iogpu; } map[] = {
        {"M2ABuffer", "IOGPUMetalBuffer"},
        {"M2ATexture", "IOGPUMetalTexture"},
        {"M2AHeap", "IOGPUMetalHeap"},
        {"M2ACommandQueue", "IOGPUMetalCommandQueue"},
        {"M2ACommandBuffer", "IOGPUMetalCommandBuffer"},
        {"M2ARenderCommandEncoder", "IOGPUMetalRenderCommandEncoder"},
        {"M2AComputeCommandEncoder", "IOGPUMetalComputeCommandEncoder"},
        {"M2ABlitCommandEncoder", "IOGPUMetalBlitCommandEncoder"},
        {"M2ABaseEncoder", "IOGPUMetalCommandEncoder"},
        {"M2AFence", "IOGPUMetalFence"},
        {"M2ASharedEvent", "IOGPUMetalSharedEvent"},
        {"M2AEvent", "IOGPUMetalEvent"},
        {"M2AObject", NULL},
    };
    for (Class c = cls; c != Nil; c = class_getSuperclass(c)) {
        const char *cn = class_getName(c);
        for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
            if (strcmp(cn, map[i].m2a) == 0) {
                return map[i].iogpu ? objc_getClass(map[i].iogpu) : Nil;
            }
        }
    }
    return objc_getClass("IOGPUMetalDevice");
}

static BOOL m2a_iogpu_resolve_stub(id clsObj, SEL _cmd, SEL sel) {
    (void)_cmd;
    Class cls = (Class)clsObj;
    Class ref = m2a_iogpu_ref_class(cls);
    Method m = ref ? class_getInstanceMethod(ref, sel) : NULL;
    if (!m) {
        return NO;
    }
    return class_addMethod(cls, sel, (IMP)m2a_iogpu_stub, method_getTypeEncoding(m));
}

struct m2a_iogpu_mspec {
    const char *name;
    IMP imp;
    const char *types;
    bool force;
};

static void m2a_iogpu_add_methods(Class cls, const struct m2a_iogpu_mspec *specs, size_t n) {
    if (!cls) return;
    for (size_t i = 0; i < n; i++) {
        SEL s = sel_registerName(specs[i].name);
        if (specs[i].force) {
            Method existing = class_getInstanceMethod(cls, s);
            if (existing && !class_addMethod(cls, s, specs[i].imp, specs[i].types)) {
                method_setImplementation(existing, specs[i].imp);
            } else {
                class_addMethod(cls, s, specs[i].imp, specs[i].types);
            }
        } else if (![cls instancesRespondToSelector:s]) {
            class_addMethod(cls, s, specs[i].imp, specs[i].types);
        }
    }
}

static NSString *m2a_iogpu_vendor_name(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    /* Match AppleMetalOpenGLRenderer GLDDeviceRec::initWithDisplayMask vendor whitelist
     * ("NVIDIA") so WebKit/Safari CGLQueryRendererInfo never hits Unknown GPU!! assertion. */
    return @"Qualcomm (NVIDIA-compat)";
}

static uint64_t m2a_iogpu_feature_profile(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    return 10002ULL; /* MTLFeatureProfileMac2 */
}

static BOOL m2a_iogpu_supports_family(id self, SEL _cmd, NSInteger gpuFamily) {
    (void)self; (void)_cmd;
    switch (gpuFamily) {
    case 1001: /* MTLGPUFamilyApple1 */
    case 1002: /* MTLGPUFamilyApple2 */
    case 2001: /* MTLGPUFamilyMac1 */
    case 2002: /* MTLGPUFamilyMac2 */
    case 3001: /* MTLGPUFamilyCommon1 */
    case 3002: /* MTLGPUFamilyCommon2 */
    case 3003: /* MTLGPUFamilyCommon3 */
    case 5001: /* MTLGPUFamilyMetal3 */
        return YES;
    default:
        return NO;
    }
}

static BOOL m2a_iogpu_supports_prim_type(id self, SEL _cmd, NSUInteger primType) {
    (void)self; (void)_cmd;
    return primType <= 4u; /* MTLPrimitiveTypeTriangleStrip */
}

__attribute__((constructor)) static void m2a_honor_ci_mps_boot_arg(void) {
    char ba[1024];
    size_t len = sizeof(ba);
    if (sysctlbyname("kern.bootargs", ba, &len, NULL, 0) == 0 && len > 0u) {
        ba[len < sizeof(ba) ? len : sizeof(ba) - 1u] = '\0';
        if (strstr(ba, "ci-mps=0") != NULL) {
            (void)setenv("CI_ENABLE_MPS", "0", 0);
        }
    }
}

__attribute__((constructor)) static void m2a_triple_buffer_from_boot_args(void) {
    char ba[1024];
    size_t len = sizeof(ba) - 1u;
    memset(ba, 0, sizeof(ba));
    const char *p = getprogname();
    if (!p || strcmp(p, "WindowServer") != 0) return;
    if (sysctlbyname("kern.bootargs", ba, &len, NULL, 0) != 0 || !strstr(ba, "ca-triple-buffer=1")) return;
    void (*setOption)(unsigned, bool) = (void (*)(unsigned, bool))dlsym(RTLD_DEFAULT, "CASetDebugOption");
    if (setOption) {
        setOption(198u, true);
    }
}

static atomic_uint_fast64_t g_m2a_ca_update_began = 0u;
static atomic_uint_fast64_t g_m2a_ca_last_ask = 0u;

static double m2a_ca_host_seconds(uint64_t t) {
    static mach_timebase_info_data_t base = {0, 0};
    if (base.denom == 0u) mach_timebase_info(&base);
    return (double)t * (double)base.numer / (double)base.denom / 1e9;
}

static uint64_t m2a_ca_host_ticks(double seconds) {
    static mach_timebase_info_data_t base = {0, 0};
    if (base.denom == 0u) mach_timebase_info(&base);
    return (uint64_t)(seconds * 1e9 * (double)base.denom / (double)base.numer);
}

__attribute__((constructor)) static void m2a_free_wakeup_from_boot_args(void) {
    char ba[1024];
    size_t len = sizeof(ba) - 1u;
    memset(ba, 0, sizeof(ba));
    const char *p = getprogname();
    if (!p || strcmp(p, "WindowServer") != 0) return;
    if (sysctlbyname("kern.bootargs", ba, &len, NULL, 0) != 0 || !strstr(ba, "ca-free-wakeup=1")) return;
    int hz = 120;
    const char *vs = strstr(ba, "vsync=");
    if (vs) {
        int parsed = atoi(vs + 6);
        if (parsed >= 30 && parsed <= 240) hz = parsed;
    }
    const double refresh = 1.0 / (double)hz;
    Class display = objc_getClass("CAWindowServerDisplay");
    SEL wakeSel = sel_registerName("nextWakeupTime");
    SEL beginSel = sel_registerName("beginExternalUpdate:usingSoftwareRenderer:");
    Method wake = display ? class_getInstanceMethod(display, wakeSel) : NULL;
    Method begin = display ? class_getInstanceMethod(display, beginSel) : NULL;
    if (!wake || !begin || method_getTypeEncoding(wake)[0] != 'd' || method_getNumberOfArguments(begin) != 4u) {
        return;
    }
    double (*wakeGrid)(id, SEL) = (double (*)(id, SEL))method_getImplementation(wake);
    uint64_t (*beginOrig)(id, SEL, void *, uint64_t) =
        (uint64_t (*)(id, SEL, void *, uint64_t))method_getImplementation(begin);
    method_setImplementation(begin, imp_implementationWithBlock(^uint64_t(id self, void *update, uint64_t software) {
        const uint64_t now = mach_absolute_time();
        const uint64_t asked = (uint64_t)atomic_load_explicit(&g_m2a_ca_last_ask, memory_order_relaxed);
        const uint64_t stamp = (asked != 0u && now >= asked && (now - asked) < m2a_ca_host_ticks(0.003)) ? asked : now;
        atomic_store_explicit(&g_m2a_ca_update_began, stamp, memory_order_relaxed);
        return beginOrig(self, beginSel, update, software);
    }));
    method_setImplementation(wake, imp_implementationWithBlock(^double(id self) {
        const double grid = wakeGrid(self, wakeSel);
        atomic_store_explicit(&g_m2a_ca_last_ask, mach_absolute_time(), memory_order_relaxed);
        const uint64_t began = (uint64_t)atomic_load_explicit(&g_m2a_ca_update_began, memory_order_relaxed);
        if (grid <= 0.0 || began == 0u) return grid;
        const double now = m2a_ca_host_seconds(mach_absolute_time());
        const double start = m2a_ca_host_seconds(began);
        if (now - start > 1.0) return grid;
        const double due = start + refresh - 0.0005;
        const double ahead = start + 1.25 * refresh + 0.001;
        if (now < due) return (due < grid) ? due : grid;
        return (now > ahead) ? now : ahead;
    }));
}

static void m2a_install_iogpu_shims_once(void) {
    Class devCls = m2a_plugin_register_device_class();
    static const struct m2a_iogpu_mspec devMethods[] = {
        {"_setAcceleratorService:", (IMP)m2a_iogpu_set_accel_service, "v24@0:8@16", false},
        {"acceleratorPort", (IMP)m2a_iogpu_accel_port, "I16@0:8", true},
        {"_setDeviceWrapper:", (IMP)m2a_iogpu_set_wrapper, "v24@0:8@16", true},
        {"_deviceWrapper", (IMP)m2a_iogpu_get_wrapper, "@16@0:8", true},
        {"vendorName", (IMP)m2a_iogpu_vendor_name, "@16@0:8", true},
        {"featureProfile", (IMP)m2a_iogpu_feature_profile, "Q16@0:8", true},
        {"supportsFamily:", (IMP)m2a_iogpu_supports_family, "B24@0:8q16", true},
        {"supportsPrimitiveType:", (IMP)m2a_iogpu_supports_prim_type, "B24@0:8Q16", true},
        {"supportsArgumentBuffersTier2", (IMP)m2a_iogpu_yes, "B16@0:8", false},
        {"supports32bpcMSAATextures", (IMP)m2a_iogpu_yes, "B16@0:8", false},
        {"supportsBlackOrWhiteSamplerBorderColors", (IMP)m2a_iogpu_yes, "B16@0:8", false},
        {"supportsUnalignedVertexFetch", (IMP)m2a_iogpu_yes, "B16@0:8", false},
        {"supportsTexture2DMultisampleArray", (IMP)m2a_iogpu_no, "B16@0:8", false},
        {"supportsCustomBorderColor", (IMP)m2a_iogpu_no, "B16@0:8", false},
        {"supportsSamplerAddressModeClampToHalfBorder", (IMP)m2a_iogpu_no, "B16@0:8", false},
        {"supportsMirrorClampToEdgeSamplerMode", (IMP)m2a_iogpu_no, "B16@0:8", false},
        {"supportsForceSeamsOnCubemaps", (IMP)m2a_iogpu_no, "B16@0:8", false},
        {"isBuiltIn", (IMP)m2a_iogpu_yes, "B16@0:8", true},
        {"isLowPower", (IMP)m2a_iogpu_no, "B16@0:8", false},
        {"isHeadless", (IMP)m2a_iogpu_no, "B16@0:8", false},
        {"isRemovable", (IMP)m2a_iogpu_no, "B16@0:8", false},
        {"hasUnifiedMemory", (IMP)m2a_iogpu_yes, "B16@0:8", false},
        {"supportPriorityBand", (IMP)m2a_iogpu_no, "B16@0:8", false},
        {"supportsBackgroundAppRole", (IMP)m2a_iogpu_no, "B16@0:8", false},
        {"isSlotted", (IMP)m2a_iogpu_no, "B16@0:8", false},
        {"supportsResourceDetachBacking", (IMP)m2a_iogpu_no, "B16@0:8", false},
        {"supportsVertexAmplification", (IMP)m2a_iogpu_no, "B16@0:8", false},
        {"supportsVertexAmplificationCount:", (IMP)m2a_iogpu_amp_count, "B24@0:8Q16", false},
        {"maxTransferRate", (IMP)m2a_iogpu_zero64, "Q16@0:8", false},
        {"location", (IMP)m2a_iogpu_zero64, "Q16@0:8", false},
        {"locationNumber", (IMP)m2a_iogpu_zero64, "Q16@0:8", false},
        {"peerGroupID", (IMP)m2a_iogpu_zero64, "Q16@0:8", false},
        {"peerIndex", (IMP)m2a_iogpu_zero32, "I16@0:8", false},
        {"peerCount", (IMP)m2a_iogpu_one32, "I16@0:8", false},
        {"dedicatedMemorySize", (IMP)m2a_iogpu_zero64, "Q16@0:8", false},
        {"hwResourcePoolCount", (IMP)m2a_iogpu_zero32, "I16@0:8", false},
        {"cmdBufArgsSize", (IMP)m2a_iogpu_cmdbuf_args_size, "Q16@0:8", false},
        {"kickCleanupQueue", (IMP)m2a_iogpu_noop, "v16@0:8", false},
        {"updateGPUSelectionProperties", (IMP)m2a_iogpu_noop, "v16@0:8", false},
        {"updateResourcePoolPurgeability", (IMP)m2a_iogpu_noop, "v16@0:8", false},
        {"periodicUpdateResourcePoolPurgeability", (IMP)m2a_iogpu_noop, "v16@0:8", false},
        {"cancelPeriodicUpdateResourcePoolPurgeability", (IMP)m2a_iogpu_noop, "v16@0:8", false},
        {"recommendedMaxWorkingSetSize", (IMP)m2a_iogpu_workingset, "Q16@0:8", false},
        {"sharedMemorySize", (IMP)m2a_iogpu_workingset, "Q16@0:8", false},
        {"currentAllocatedSize", (IMP)m2a_iogpu_zero64, "Q16@0:8", false},
        {"gpuCoreCount", (IMP)m2a_iogpu_core_count, "Q16@0:8", false},
    };
    m2a_iogpu_add_methods(devCls, devMethods, sizeof(devMethods) / sizeof(devMethods[0]));
    if (devCls) {
        class_addMethod(object_getClass(devCls), @selector(resolveInstanceMethod:), (IMP)m2a_iogpu_resolve_stub, "B24@0:8:16");
    }

    static const struct m2a_iogpu_mspec qMethods[] = {
        {"getGPUPriority", (IMP)m2a_iogpu_get_prio, "Q16@0:8", false},
        {"getBackgroundGPUPriority", (IMP)m2a_iogpu_get_bg_prio, "Q16@0:8", false},
        {"setGPUPriority:", (IMP)m2a_iogpu_set_prio, "B24@0:8Q16", false},
        {"setGPUPriority:offset:", (IMP)m2a_iogpu_set_prio_off, "B32@0:8Q16Q24", false},
        {"_setGPUPriority:backgroundPriority:", (IMP)m2a_iogpu_set_both_prio, "B32@0:8Q16Q24", false},
    };
    m2a_iogpu_add_methods(objc_getClass("M2ACommandQueue"), qMethods, sizeof(qMethods) / sizeof(qMethods[0]));

    static const struct m2a_iogpu_mspec resMethods[] = {
        {"setResponsibleProcess:", (IMP)m2a_iogpu_noop_u64, "v20@0:8i16", false},
        {"makeAliasable", (IMP)m2a_iogpu_noop, "v16@0:8", false},
    };
    m2a_iogpu_add_methods(objc_getClass("M2ABuffer"), resMethods, 2);
    m2a_iogpu_add_methods(objc_getClass("M2ATexture"), resMethods, 2);

    static const struct m2a_iogpu_mspec cbMethods[] = {
        {"userDictionary", (IMP)m2a_iogpu_user_dict, "@16@0:8", true},
    };
    m2a_iogpu_add_methods(objc_getClass("M2ACommandBuffer"), cbMethods, 1);

    static const struct m2a_iogpu_mspec fnMethods[] = {
        {"bitCodeHash", (IMP)m2a_iogpu_bitcode_hash, "^v16@0:8", false},
    };
    m2a_iogpu_add_methods(objc_getClass("M2AFunction"), fnMethods, 1);

    Class objCls = objc_getClass("M2AObject");
    if (objCls) {
        class_addMethod(object_getClass(objCls), @selector(resolveInstanceMethod:), (IMP)m2a_iogpu_resolve_stub, "B24@0:8:16");
    }
}

@implementation M2AMacDiscoveryDevice
- (id)initWithAcceleratorPort:(unsigned int)port {
    /* Retain self forever so -[IOGPUMetalDevice dealloc] never runs on an uninitialized shell. */
    static NSMutableArray *s_kept = nil;
    pthread_mutex_lock(&g_m2a_mac_lock);
    if (!s_kept) {
        s_kept = [[NSMutableArray alloc] init];
    }
    [s_kept addObject:self];
    if (port != 0u && g_m2a_mac_accel_port == 0u) {
        IOObjectRetain((io_object_t)port);
        g_m2a_mac_accel_port = (io_service_t)port;
    }
    pthread_mutex_unlock(&g_m2a_mac_lock);

    if (port == 0u || m2a_plugin_is_force_disabled()) {
        return nil;
    }
    (void)pthread_once(&g_m2a_mac_shim_once, m2a_install_iogpu_shims_once);
    Class cls = m2a_plugin_register_device_class();
    if (!cls) {
        return nil;
    }
    id dev = [cls alloc];
    SEL initSel = @selector(initWithAcceleratorPort:);
    Method m = class_getInstanceMethod(cls, initSel);
    if (!m) {
        [dev release];
        return nil;
    }
    typedef id (*init_port_fn)(id, SEL, unsigned int);
    init_port_fn fn = (init_port_fn)method_getImplementation(m);
    return fn(dev, initSel, port);
}
@end
#endif /* TARGET_OS_OSX */
"""


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, default=CACHE_ROOT / "out")
    parser.add_argument("--clean", action="store_true")
    args = parser.parse_args()

    os.environ["PATH"] = f"/opt/homebrew/bin:/usr/local/bin:{os.environ.get('PATH', '')}"
    if not (M2A_REF / "CMakeLists.txt").is_file():
        raise SystemExit(
            f"Missing optional Metal2Adreno source tree at {M2A_REF} "
            "(run `python3 scripts/sync-tb321fu-deps.py --sync --include-optional`)"
        )
    sdk = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()
    M2A_DEPS.mkdir(parents=True, exist_ok=True)
    mesa_tar = M2A_DEPS / "mesa-25.0.7.tar.xz"
    venv_py = M2A_DEPS / "venv/bin/python3"
    if not mesa_tar.is_file():
        print(f"[M2A-MACOS27] Downloading {MESA_25_URL} -> {mesa_tar} ...", flush=True)
        subprocess.run(["curl", "-fL", "--retry", "3", "-o", str(mesa_tar), MESA_25_URL], check=True)
    if hashlib.sha256(mesa_tar.read_bytes()).hexdigest() != MESA_25_SHA256:
        raise SystemExit(f"SHA-256 mismatch on {mesa_tar}")
    if not venv_py.is_file():
        print(f"[M2A-MACOS27] Creating Mesa Python build venv in {M2A_DEPS / 'venv'} ...", flush=True)
        subprocess.run(["python3", "-m", "venv", str(M2A_DEPS / "venv")], check=True)
        subprocess.run([str(venv_py), "-m", "pip", "install", "--quiet", "meson", "mako", "pyyaml"], check=True)

    if args.clean and CACHE_ROOT.exists():
        shutil.rmtree(CACHE_ROOT)
    CACHE_ROOT.mkdir(parents=True, exist_ok=True)

    # 1. Build pure-C11 Mesa 25.0.7 for arm64e-apple-macos27.0 (cached across runs)
    mesa_out = CACHE_ROOT / "mesa-purec-macos27"
    if not (mesa_out / "lib/libir3.a").is_file():
        mesa_out.mkdir(parents=True, exist_ok=True)
        cross_file = mesa_out / "macos-arm64e.meson.cross"
        cross_file.write_text(
            "[binaries]\n"
            "c = 'clang'\n"
            "cpp = 'clang++'\n"
            "objc = 'clang'\n"
            "ar = 'ar'\n"
            "strip = 'strip'\n\n"
            "[built-in options]\n"
            f"c_args = ['-target', 'arm64e-apple-macos27.0', '-isysroot', '{sdk}', '-mmacosx-version-min=27.0']\n"
            f"c_link_args = ['-target', 'arm64e-apple-macos27.0', '-isysroot', '{sdk}', '-mmacosx-version-min=27.0']\n"
            f"cpp_args = ['-target', 'arm64e-apple-macos27.0', '-isysroot', '{sdk}', '-mmacosx-version-min=27.0']\n"
            f"cpp_link_args = ['-target', 'arm64e-apple-macos27.0', '-isysroot', '{sdk}', '-mmacosx-version-min=27.0']\n"
            f"objc_args = ['-target', 'arm64e-apple-macos27.0', '-isysroot', '{sdk}', '-mmacosx-version-min=27.0']\n"
            f"objc_link_args = ['-target', 'arm64e-apple-macos27.0', '-isysroot', '{sdk}', '-mmacosx-version-min=27.0']\n\n"
            "[host_machine]\n"
            "system = 'darwin'\n"
            "cpu_family = 'aarch64'\n"
            "cpu = 'arm64e'\n"
            "endian = 'little'\n"
        )
        print("[M2A-MACOS27] Building pure-C11 Mesa 25.0.7 (nir + ir3 + fdl) for arm64e-apple-macos27.0...", flush=True)
        subprocess.run([
            "bash", str(M2A_REF / "tools/build_mesa_purec.sh"),
            "--tarball", str(mesa_tar),
            "--python", str(venv_py),
            "--out", str(mesa_out),
            "--ios", "--ios-sdk", sdk,
            "--cross-file", str(cross_file),
        ], check=True)

    # 2. Prepare clean patched copy of Metal2Adreno source
    src_copy = CACHE_ROOT / "src"
    if src_copy.exists():
        shutil.rmtree(src_copy)
    shutil.copytree(
        M2A_REF, src_copy,
        ignore=shutil.ignore_patterns(".git", ".cache", "build", "build-*", "*.o"),
    )
    if 'm2a_nv12.h' not in (src_copy / "src/plugin/M2AResources.m").read_text() and M2A_BASE_PATCH.is_file():
        subprocess.run(["patch", "--silent", "--batch", "--fuzz=0", "-p1", "-i", str(M2A_BASE_PATCH)], cwd=src_copy, check=True)
    if not (src_copy / "src/plugin/m2a_nv12.h").is_file():
        (src_copy / "src/plugin/m2a_nv12.h").write_text(M2A_NV12_P010_H)

    # 2a. Patch m2a_ios_abi.h defaults & ios_adreno.c for IOAccelerator / AGXAccelerator (0x4147 / NTNL / v2)
    ios_abi_h = src_copy / "include/m2a/m2a_ios_abi.h"
    abi_txt = ios_abi_h.read_text()
    abi_reps = [
        ('#define M2A_IOS_DEFAULT_SERVICE      "AdrenoAccelerator"', '#define M2A_IOS_DEFAULT_SERVICE      "IOAccelerator"'),
        ('#define M2A_IOS_DEFAULT_OPEN_TYPE    0u', '#define M2A_IOS_DEFAULT_OPEN_TYPE    0x4147u'),
        ('#define M2A_IOS_DEFAULT_ABI          M2A_IOS_ABI_AUTO', '#define M2A_IOS_DEFAULT_ABI          M2A_IOS_ABI_V2'),
        ('#define M2A_IOS_DEFAULT_TUNNEL_MAGIC 0u', '#define M2A_IOS_DEFAULT_TUNNEL_MAGIC 0x4e544e4cu'),
    ]
    for old_s, new_s in abi_reps:
        if old_s not in abi_txt:
            raise SystemExit(f"m2a_ios_abi.h: expected anchor not found: {old_s}")
        abi_txt = abi_txt.replace(old_s, new_s, 1)
    ios_abi_h.write_text(abi_txt)

    ios_adr = src_copy / "src/transport/ios_adreno.c"
    adr_txt = ios_adr.read_text()
    old_v2 = '(ctx->tunnel_magic != 0u || strcmp(ctx->service_name, "IOAcceleratorES") == 0)'
    new_v2 = (
        '(ctx->tunnel_magic != 0u || strcmp(ctx->service_name, "IOAcceleratorES") == 0 || '
        'strcmp(ctx->service_name, "IOAccelerator") == 0 || strcmp(ctx->service_name, "AGXAccelerator") == 0)'
    )
    if old_v2 not in adr_txt:
        raise SystemExit("ios_adreno.c: expected v2 probe pattern not found")
    adr_txt = adr_txt.replace(old_v2, new_v2, 1)
    old_fb = '        "IOAcceleratorES",\n        "M2AAdrenoDriver",'
    new_fb = '        "IOAccelerator",\n        "AGXAccelerator",\n        "IOAcceleratorES",\n        "M2AAdrenoDriver",'
    if old_fb not in adr_txt:
        raise SystemExit("ios_adreno.c: expected fallback service list not found")
    adr_txt = adr_txt.replace(old_fb, new_fb, 1)
    ios_adr.write_text(adr_txt)

    # 2b. Patch M2ADevice.m: guard iPadOS 24A446/24B156 vm_write & append M2AMacDiscoveryDevice
    m2a_dev = src_copy / "src/plugin/M2ADevice.m"
    dev_txt = m2a_dev.read_text()
    old_qstart = '    if ([[NSProcessInfo processInfo] operatingSystemVersion].majorVersion >= 26) {\n        start = dlsym(RTLD_DEFAULT, "CARenderServerStart");\n    }'
    new_qstart = (
        '#if !TARGET_OS_OSX\n'
        '    if ([[NSProcessInfo processInfo] operatingSystemVersion].majorVersion >= 26) {\n'
        '        start = dlsym(RTLD_DEFAULT, "CARenderServerStart");\n'
        '    }\n'
        '#endif'
    )
    if old_qstart not in dev_txt:
        raise SystemExit("M2ADevice.m: expected CARenderServerStart block not found")
    dev_txt = dev_txt.replace(old_qstart, new_qstart, 1)

    old_newlib_src = (
        '- (id<MTLLibrary>)newLibraryWithSource:(NSString *)source\n'
        '                               options:(MTLCompileOptions *)options\n'
        '                                 error:(NSError **)error {\n'
        '    (void)source;\n'
        '    (void)options;\n'
        '    (void)error;\n'
        '    return [self newDefaultLibrary];\n'
        '}'
    )
    if old_newlib_src not in dev_txt:
        raise SystemExit("M2ADevice.m: expected newLibraryWithSource stub not found")
    dev_txt = dev_txt.replace(old_newlib_src, M2A_NEW_LIBRARY_WITH_SOURCE_OBJC, 1)

    # 2b-i. Patch M2ADevice.m: sandbox-permitted /com.apple.metal/<owner>/libraries<dec>.data probe & codegen cache
    old_probe_name = '    int n = snprintf(probe, sizeof(probe), "%s/.m2a_probe.%d", dir, (int)getpid());'
    new_probe_name = (
        '    bool isMetalSandbox = (strstr(dir, "/com.apple.metal/") != NULL);\n'
        '    int n = isMetalSandbox\n'
        '                ? snprintf(probe, sizeof(probe), "%s/libraries0.data.tmp", dir)\n'
        '                : snprintf(probe, sizeof(probe), "%s/.m2a_probe.%d", dir, (int)getpid());'
    )
    if old_probe_name not in dev_txt:
        raise SystemExit("M2ADevice.m: expected m2a_probe_cache_dir anchor not found")
    dev_txt = dev_txt.replace(old_probe_name, new_probe_name, 1)

    old_cg_path = '''            uint64_t hi = 0ULL;
            uint64_t lo = 0ULL;
            memcpy(&hi, digest, 8u);
            memcpy(&lo, digest + 8u, 8u);
            snprintf(cachePath, sizeof(cachePath), "%s/stitch_%016llx%016llx.metallib",
                     cacheDir, (unsigned long long)hi, (unsigned long long)lo);'''
    new_cg_path = '''            if (strstr(cacheDir, "/com.apple.metal/") != NULL) {
                uint8_t dec[78];
                memset(dec, 0, sizeof(dec));
                size_t dlen = 1u;
                for (size_t bi = 0u; bi < 32u; bi++) {
                    unsigned byteVal = (unsigned)(digest[bi] ^ (bi == 0u ? 0x5Au : 0u));
                    for (int nib = 1; nib >= 0; nib--) {
                        unsigned carry = (nib == 1) ? (byteVal >> 4u) : (byteVal & 0xfu);
                        for (size_t j = 0u; j < dlen; j++) {
                            unsigned v = 16u * dec[j] + carry;
                            dec[j] = (uint8_t)(v % 10u);
                            carry = v / 10u;
                        }
                        while (carry && dlen < sizeof(dec)) {
                            dec[dlen++] = (uint8_t)(carry % 10u);
                            carry /= 10u;
                        }
                    }
                }
                char decStr[80];
                for (size_t j = 0u; j < dlen; j++) {
                    decStr[j] = (char)('0' + dec[dlen - 1u - j]);
                }
                decStr[dlen] = '\\0';
                snprintf(cachePath, sizeof(cachePath), "%s/libraries%s.data", cacheDir, decStr);
            } else {
                uint64_t hi = 0ULL;
                uint64_t lo = 0ULL;
                memcpy(&hi, digest, 8u);
                memcpy(&lo, digest + 8u, 8u);
                snprintf(cachePath, sizeof(cachePath), "%s/stitch_%016llx%016llx.metallib",
                         cacheDir, (unsigned long long)hi, (unsigned long long)lo);
            }'''
    if old_cg_path not in dev_txt:
        raise SystemExit("M2ADevice.m: expected codegen cachePath anchor not found")
    dev_txt = dev_txt.replace(old_cg_path, new_cg_path, 1)

    old_cg_write = '''    if (cachePath[0] != '\\0' && [builtData length] >= 88u &&
        memcmp([builtData bytes], "MTLB", 4u) == 0) {
        char tmpPath[640];
        snprintf(tmpPath, sizeof(tmpPath), "%s.%d.tmp", cachePath, (int)getpid());
        int wfd = open(tmpPath, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (wfd >= 0) {
            const uint8_t *wb = (const uint8_t *)[builtData bytes];
            size_t wlen = (size_t)[builtData length];
            size_t written = 0u;
            while (written < wlen) {
                ssize_t n = write(wfd, wb + written, wlen - written);
                if (n <= 0) {
                    break;
                }
                written += (size_t)n;
            }
            close(wfd);
            if (written != wlen || rename(tmpPath, cachePath) != 0) {
                (void)unlink(tmpPath);
            }
        }
    }'''
    new_cg_write = '''    if (cachePath[0] != '\\0' && [builtData length] >= 88u &&
        memcmp([builtData bytes], "MTLB", 4u) == 0) {
        bool isMetalTmp = (strstr(cachePath, "/com.apple.metal/") != NULL);
        char tmpPath[640];
        if (isMetalTmp) {
            snprintf(tmpPath, sizeof(tmpPath), "%s.tmp", cachePath);
        } else {
            snprintf(tmpPath, sizeof(tmpPath), "%s.%d.tmp", cachePath, (int)getpid());
        }
        int wfd = open(tmpPath, O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW | (isMetalTmp ? O_NONBLOCK : O_TRUNC), 0600);
        if (wfd >= 0) {
            bool lockedOk = true;
            if (isMetalTmp) {
                struct stat opened, named;
                memset(&opened, 0, sizeof(opened));
                memset(&named, 0, sizeof(named));
                if (flock(wfd, LOCK_EX | LOCK_NB) != 0 || fstat(wfd, &opened) != 0 ||
                    !S_ISREG(opened.st_mode) || opened.st_nlink != 1 ||
                    lstat(tmpPath, &named) != 0 || opened.st_dev != named.st_dev ||
                    opened.st_ino != named.st_ino || ftruncate(wfd, 0) != 0) {
                    lockedOk = false;
                }
            }
            size_t wlen = (size_t)[builtData length];
            size_t written = 0u;
            if (lockedOk) {
                const uint8_t *wb = (const uint8_t *)[builtData bytes];
                while (written < wlen) {
                    ssize_t n = write(wfd, wb + written, wlen - written);
                    if (n <= 0) {
                        break;
                    }
                    written += (size_t)n;
                }
                if (written != wlen || rename(tmpPath, cachePath) != 0) {
                    (void)unlink(tmpPath);
                }
            }
            close(wfd);
        }
    }'''
    if old_cg_write not in dev_txt:
        raise SystemExit("M2ADevice.m: expected codegen write anchor not found")
    dev_txt = dev_txt.replace(old_cg_write, new_cg_write, 1)

    if "#include <sys/file.h>" not in dev_txt:
        dev_txt = "#include <sys/file.h>\n" + dev_txt

    # 2b-ii. Fix macOS sandbox shader cache paths (never probe /private/var/mobile or /private/var/db on macOS!)
    old_cache_probe = '''        char candidates[8][512];
        uint32_t candCount = 0u;
        uid_t euid = geteuid();
#ifdef __APPLE__
        const char *pname = getprogname();
        if (pname && strcmp(pname, "backboardd") == 0) {
            (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                           "/private/var/mobile/Library/Caches/com.apple.backboardd/m2a_shader_cache");
        } else if (pname && strcmp(pname, "iconservicesagent") == 0) {
            (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                           "/private/var/mobile/Library/Caches/com.apple.iconservicesagent/m2a_shader_cache");
            (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                           "/private/var/mobile/Library/Caches/m2a_shader_cache");
        } else if (pname && strcmp(pname, "SpringBoard") == 0) {
            (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                           "/private/var/mobile/Library/Caches/com.apple.springboard/m2a_shader_cache");
            (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                           "/private/var/mobile/Library/Caches/m2a_shader_cache");
        } else if (pname && pname[0] != '\\0') {
            (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                           "/private/var/mobile/Library/Caches/com.apple.%.64s/m2a_shader_cache",
                           pname);
        }
        (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                       "/private/var/mobile/Library/Caches/m2a_shader_cache_u%u",
                       (unsigned)euid);
        (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                       "/private/var/db/m2a_shader_cache_u%u",
                       (unsigned)euid);
#endif
        const char *homeDir = getenv("HOME");
        if (homeDir && homeDir[0] != '\\0' && candCount < 8u) {
            (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                           "%s/Library/Caches/m2a_shader_cache", homeDir);
        }
        if (candCount < 8u) {
            (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                           "/private/var/tmp/m2a_sc_%u", (unsigned)euid);
        }
        const char *tmp = getenv("TMPDIR");
        if (tmp && tmp[0] != '\\0' && candCount < 8u) {
            (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                           "%s/m2a_shader_cache", tmp);
        }
        if (candCount < 8u) {
            (void)snprintf(candidates[candCount++], sizeof(candidates[0]), "/tmp/m2a_shader_cache");
        }'''
    new_cache_probe = '''        char candidates[10][512];
        uint32_t candCount = 0u;
        uid_t euid = geteuid();
#if defined(__APPLE__) && TARGET_OS_OSX
        if (euid == 88u || euid == 0u) {
            (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                           "/private/var/tmp/NativeAdrenoMetal.cache/m2a_u%u", (unsigned)euid);
        }
        {
            char dcache[384];
            size_t dn = confstr(_CS_DARWIN_USER_CACHE_DIR, dcache, sizeof(dcache));
            if (dn > 1u && dn < sizeof(dcache)) {
                while (dn > 2u && dcache[dn - 2u] == '/') { dcache[--dn - 1u] = '\\0'; }
                NSString *bid = [[NSBundle mainBundle] bundleIdentifier];
                const char *owner = (bid && [bid length] > 0u && [bid length] < 128u)
                                        ? [bid UTF8String]
                                        : getprogname();
                if (owner && owner[0] != '\\0' && !strchr(owner, '/') &&
                    strcmp(owner, ".") != 0 && strcmp(owner, "..") != 0 && candCount < 10u) {
                    (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                                   "%s/%s/com.apple.metal/%s", dcache, owner, owner);
                }
                if (owner && owner[0] != '\\0' && !strchr(owner, '/') &&
                    strcmp(owner, ".") != 0 && strcmp(owner, "..") != 0 && candCount < 10u) {
                    (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                                   "%s/com.apple.metal/%s", dcache, owner);
                }
                if (candCount < 10u) {
                    (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                                   "%s/m2a_sc", dcache);
                }
            }
        }
        const char *homeDir = getenv("HOME");
        if (homeDir && homeDir[0] != '\\0' && strcmp(homeDir, "/var/empty") != 0 && candCount < 10u) {
            (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                           "%s/Library/Caches/m2a_shader_cache", homeDir);
        }
        {
            char dtmp[384];
            size_t tn = confstr(_CS_DARWIN_USER_TEMP_DIR, dtmp, sizeof(dtmp));
            if (tn > 1u && tn < sizeof(dtmp) && candCount < 10u) {
                while (tn > 2u && dtmp[tn - 2u] == '/') { dtmp[--tn - 1u] = '\\0'; }
                (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                               "%s/m2a_sc_%u", dtmp, (unsigned)euid);
            }
        }
        const char *tmp = getenv("TMPDIR");
        if (tmp && tmp[0] != '\\0' && candCount < 10u) {
            (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                           "%s/m2a_shader_cache", tmp);
        }
        if (candCount < 10u) {
            (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                           "/private/var/tmp/m2a_sc_%u", (unsigned)euid);
        }
#else
        const char *homeDir = getenv("HOME");
        if (homeDir && homeDir[0] != '\\0' && candCount < 10u) {
            (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                           "%s/Library/Caches/m2a_shader_cache", homeDir);
        }
        if (candCount < 10u) {
            (void)snprintf(candidates[candCount++], sizeof(candidates[0]),
                           "/private/var/tmp/m2a_sc_%u", (unsigned)euid);
        }
#endif'''
    if old_cache_probe not in dev_txt:
        raise SystemExit("M2ADevice.m: expected shader cache probe block not found")
    dev_txt = dev_txt.replace(old_cache_probe, new_cache_probe, 1)

    # 2b-iii. Treat macOS WindowServer as the display compositor (same role as iPadOS backboardd):
    #   - Prevents WindowServer's 1600x2560 scanout IOSurfaces from entering xproc_ubwc_registered
    #     with a 5-second idle flush debounce (which froze the physical display during active rendering!).
    #   - Enables WindowServer to sample client apps' UBWC shadows directly & preload its shader cache.
    old_bb_flag = '    g_m2a_is_bb = (p && strcmp(p, "backboardd") == 0);'
    new_bb_flag = '    g_m2a_is_bb = (p && (strcmp(p, "backboardd") == 0 || strcmp(p, "WindowServer") == 0));'
    if old_bb_flag not in dev_txt:
        raise SystemExit("M2ADevice.m: expected g_m2a_is_bb anchor not found")
    dev_txt = dev_txt.replace(old_bb_flag, new_bb_flag, 1)

    old_bb_init = '            if (pname && strcmp(pname, "backboardd") == 0) {'
    new_bb_init = '            if (pname && (strcmp(pname, "backboardd") == 0 || strcmp(pname, "WindowServer") == 0)) {'
    if old_bb_init not in dev_txt:
        raise SystemExit("M2ADevice.m: expected backboardd init quirk anchor not found")
    dev_txt = dev_txt.replace(old_bb_init, new_bb_init, 1)

    dev_txt = dev_txt + "\n" + IOGPU_SHIM_OBJC
    m2a_dev.write_text(dev_txt)

    # 2b-iv. Fix m2a_shader_cache.c for macOS WindowServer (ruid=0, euid=88) and
    #        Seatbelt-permitted /com.apple.metal/<owner>/libraries<decimal>.data + flock(.tmp) rename.
    sc_c = src_copy / "src/compiler/m2a_shader_cache.c"
    sc_txt = sc_c.read_text()
    if "#include <sys/file.h>" not in sc_txt:
        sc_txt = "#include <sys/file.h>\n" + sc_txt
    old_uid_chk = "    if (st.st_uid != uid || st.st_uid != euid || (st.st_mode & 07777u) != 0700u) {"
    new_uid_chk = (
        "    (void)uid;\n"
        "    bool is_metal_sandbox = (strstr(cache_dir, \"/com.apple.metal/\") != NULL);\n"
        "    if (st.st_uid != euid || (is_metal_sandbox ? ((st.st_mode & 0022u) != 0u) : ((st.st_mode & 07777u) != 0700u))) {"
    )
    if old_uid_chk not in sc_txt:
        raise SystemExit("m2a_shader_cache.c: expected uid/euid check not found")
    sc_txt = sc_txt.replace(old_uid_chk, new_uid_chk, 1)

    old_fmt_hex = """static void
format_digest_hex(const uint8_t digest[32], char out_hex[65])"""
    new_fmt_hex = """static void
format_metal_decimal_name(const uint8_t digest[32], uint8_t tag, char out_name[96])
{
    uint8_t dec[78];
    memset(dec, 0, sizeof(dec));
    size_t dlen = 1u;
    for (size_t bi = 0u; bi < 32u; bi++) {
        unsigned b = (unsigned)(digest[bi] ^ (bi == 0u ? tag : 0u));
        for (int nib = 1; nib >= 0; nib--) {
            unsigned carry = (nib == 1) ? (b >> 4u) : (b & 0xfu);
            for (size_t j = 0u; j < dlen; j++) {
                unsigned v = 16u * dec[j] + carry;
                dec[j] = (uint8_t)(v % 10u);
                carry = v / 10u;
            }
            while (carry && dlen < sizeof(dec)) {
                dec[dlen++] = (uint8_t)(carry % 10u);
                carry /= 10u;
            }
        }
    }
    char dec_str[80];
    for (size_t j = 0u; j < dlen; j++) {
        dec_str[j] = (char)('0' + dec[dlen - 1u - j]);
    }
    dec_str[dlen] = '\\0';
    (void)snprintf(out_name, 96u, "libraries%s.data", dec_str);
}

static void
format_digest_hex(const uint8_t digest[32], char out_hex[65])"""
    if old_fmt_hex not in sc_txt:
        raise SystemExit("m2a_shader_cache.c: expected format_digest_hex anchor not found")
    sc_txt = sc_txt.replace(old_fmt_hex, new_fmt_hex, 1)

    old_apple_write = """    (void)unlink(tmp_path);
    int fd = open(tmp_path,
                  O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                  0600);
    if (fd < 0) {
        int err = errno;
        return is_sandbox_deny_errno(err) ? M2A_OK : M2A_ERR_IO;
    }

    st = write_all_fd(fd, blob, blob_len);
    if (close(fd) != 0 && st == M2A_OK) {
        st = M2A_ERR_IO;
    }
    if (st != M2A_OK) {
        (void)unlink(tmp_path);
        return st;
    }

    if (rename(tmp_path, final_path) != 0) {
        int err = errno;
        (void)unlink(tmp_path);
        return is_sandbox_deny_errno(err) ? M2A_OK : M2A_ERR_IO;
    }
    return M2A_OK;"""
    new_apple_write = """    bool is_metal_sandbox = (strstr(cache_dir, "/com.apple.metal/") != NULL);
    int fd = -1;
    if (is_metal_sandbox) {
        fd = open(tmp_path, O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
        if (fd < 0) {
            int err = errno;
            return is_sandbox_deny_errno(err) ? M2A_OK : M2A_ERR_IO;
        }
        struct stat opened, named;
        memset(&opened, 0, sizeof(opened));
        memset(&named, 0, sizeof(named));
        if (flock(fd, LOCK_EX | LOCK_NB) != 0 || fstat(fd, &opened) != 0 ||
            !S_ISREG(opened.st_mode) || opened.st_nlink != 1 ||
            lstat(tmp_path, &named) != 0 || opened.st_dev != named.st_dev ||
            opened.st_ino != named.st_ino || ftruncate(fd, 0) != 0) {
            close(fd);
            return M2A_OK;
        }
        st = write_all_fd(fd, blob, blob_len);
        if (st == M2A_OK && rename(tmp_path, final_path) != 0) {
            int err = errno;
            (void)unlink(tmp_path);
            st = is_sandbox_deny_errno(err) ? M2A_OK : M2A_ERR_IO;
        } else if (st != M2A_OK) {
            (void)unlink(tmp_path);
        }
        close(fd);
        return st;
    }
    (void)unlink(tmp_path);
    fd = open(tmp_path,
              O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
              0600);
    if (fd < 0) {
        int err = errno;
        return is_sandbox_deny_errno(err) ? M2A_OK : M2A_ERR_IO;
    }

    st = write_all_fd(fd, blob, blob_len);
    if (close(fd) != 0 && st == M2A_OK) {
        st = M2A_ERR_IO;
    }
    if (st != M2A_OK) {
        (void)unlink(tmp_path);
        return st;
    }

    if (rename(tmp_path, final_path) != 0) {
        int err = errno;
        (void)unlink(tmp_path);
        return is_sandbox_deny_errno(err) ? M2A_OK : M2A_ERR_IO;
    }
    return M2A_OK;"""
    if old_apple_write not in sc_txt:
        raise SystemExit("m2a_shader_cache.c: expected apple atomic_write anchor not found")
    sc_txt = sc_txt.replace(old_apple_write, new_apple_write, 1)

    sc_name_reps = [
        (
            '    char hex[65];\n'
            '    char filename[80];\n'
            '    format_digest_hex(key_digest, hex);\n'
            '    (void)snprintf(filename, sizeof(filename), "%s.m2ac", hex);',
            '    char hex[65];\n'
            '    char filename[96];\n'
            '    if (strstr(cache_dir, "/com.apple.metal/") != NULL) {\n'
            '        format_metal_decimal_name(key_digest, 0x00u, filename);\n'
            '    } else {\n'
            '        format_digest_hex(key_digest, hex);\n'
            '        (void)snprintf(filename, sizeof(filename), "%s.m2ac", hex);\n'
            '    }',
        ),
        (
            '    char hex[65];\n'
            '    char final_name[80];\n'
            '    char tmp_name[112];\n'
            '    format_digest_hex(key_digest, hex);\n'
            '    (void)snprintf(final_name, sizeof(final_name), "%s.m2ac", hex);\n'
            '    (void)snprintf(tmp_name, sizeof(tmp_name), ".tmp.%s.%ld.m2ac", hex, (long)getpid());',
            '    char hex[65];\n'
            '    char final_name[96];\n'
            '    char tmp_name[112];\n'
            '    if (strstr(cache_dir, "/com.apple.metal/") != NULL) {\n'
            '        format_metal_decimal_name(key_digest, 0x00u, final_name);\n'
            '        (void)snprintf(tmp_name, sizeof(tmp_name), "%s.tmp", final_name);\n'
            '    } else {\n'
            '        format_digest_hex(key_digest, hex);\n'
            '        (void)snprintf(final_name, sizeof(final_name), "%s.m2ac", hex);\n'
            '        (void)snprintf(tmp_name, sizeof(tmp_name), ".tmp.%s.%ld.m2ac", hex, (long)getpid());\n'
            '    }',
        ),
        (
            '    char hex[65];\n'
            '    char final_name[80];\n'
            '    char tmp_name[112];\n'
            '    format_digest_hex(hash, hex);\n'
            '    (void)snprintf(final_name, sizeof(final_name), "%s.fail", hex);\n'
            '    (void)snprintf(tmp_name, sizeof(tmp_name), ".tmp.%s.%ld.fail", hex, (long)getpid());',
            '    char hex[65];\n'
            '    char final_name[96];\n'
            '    char tmp_name[112];\n'
            '    if (strstr(cache_dir, "/com.apple.metal/") != NULL) {\n'
            '        format_metal_decimal_name(hash, 0xA5u, final_name);\n'
            '        (void)snprintf(tmp_name, sizeof(tmp_name), "%s.tmp", final_name);\n'
            '    } else {\n'
            '        format_digest_hex(hash, hex);\n'
            '        (void)snprintf(final_name, sizeof(final_name), "%s.fail", hex);\n'
            '        (void)snprintf(tmp_name, sizeof(tmp_name), ".tmp.%s.%ld.fail", hex, (long)getpid());\n'
            '    }',
        ),
        (
            '    char hex[65];\n'
            '    char filename[80];\n'
            '    format_digest_hex(hash, hex);\n'
            '    (void)snprintf(filename, sizeof(filename), "%s.fail", hex);',
            '    char hex[65];\n'
            '    char filename[96];\n'
            '    if (strstr(cache_dir, "/com.apple.metal/") != NULL) {\n'
            '        format_metal_decimal_name(hash, 0xA5u, filename);\n'
            '    } else {\n'
            '        format_digest_hex(hash, hex);\n'
            '        (void)snprintf(filename, sizeof(filename), "%s.fail", hex);\n'
            '    }',
        ),
    ]
    for old_sn, new_sn in sc_name_reps:
        if old_sn not in sc_txt:
            raise SystemExit(f"m2a_shader_cache.c: expected filename anchor not found:\n{old_sn}")
        sc_txt = sc_txt.replace(old_sn, new_sn, 1)
    sc_c.write_text(sc_txt)

    # 2c. Patch m2a_nv12.h (add 10-bit P010 x420/xf20 -> BGRA8) & M2AResources.m (bi-planar 500..508 + remoteStorage stubs)
    (src_copy / "src/plugin/m2a_nv12.h").write_text(M2A_NV12_P010_H)

    m2a_res = src_copy / "src/plugin/M2AResources.m"
    res_txt = m2a_res.read_text()
    res_reps = [
        (
            "BOOL allowSharedTiled = (sm == MTLStorageModeShared &&",
            "/* Keep CPU-accessible MTLStorageModeShared textures linear so replaceRegion:/getBytes: use zero-GPU memcpy\n"
            "         * instead of standalone q=2 2D blits (private RTs & DPU scanout bb_shadows retain full UBWC). */\n"
            "        BOOL allowSharedTiled = NO && (sm == MTLStorageModeShared &&",
        ),
        (
            "const BOOL nv12 = iosurface && (NSUInteger)_pixelFormat == 500u;",
            "const BOOL nv12 = iosurface && ((NSUInteger)_pixelFormat >= 500u && (NSUInteger)_pixelFormat <= 508u);",
        ),
        (
            "if ((fourcc != M2A_420F && fourcc != M2A_420V) || iosPlaneCount != 2u ||",
            "if (!m2a_nv12_is_fourcc(fourcc) || iosPlaneCount != 2u ||",
        ),
        (
            "if ((NSUInteger)_pixelFormat == 500u) {",
            "if ((NSUInteger)_pixelFormat >= 500u && (NSUInteger)_pixelFormat <= 508u) {",
        ),
        (
            "if ((NSUInteger)_pixelFormat == 500u) return; // the two-plane source is read-only",
            "if ((NSUInteger)_pixelFormat >= 500u && (NSUInteger)_pixelFormat <= 508u) return; // the two-plane source is read-only",
        ),
    ]
    for old_r, new_r in res_reps:
        if old_r not in res_txt:
            raise SystemExit(f"M2AResources.m: expected NV12 anchor not found: {old_r}")
        res_txt = res_txt.replace(old_r, new_r, 1)

    # 2c-ii. Turnip-parity A750 synchronization fixes in a7xx_blit.c, a7xx_render.c, and M2ACommandQueue.m:
    #        1) a7xx_blit.c: keep SYNC_THREADS=false (CONCURRENT_BIN_DISABLE=1 means BV never runs),
    #           clean+inval both CCU color/depth + WFI before switching RB_CCU_CNTL2 on GMEM->2D transitions,
    #           reset marker/visibility/mode cleanly, and record M2A_FLUSH_BLIT_CACHE on ALL blits so
    #           pipelined SYSMEM 3D RPs never race an in-flight 2D CP_BLIT.
    #        2) a7xx_render.c: emit per-tile CP_WAIT_FOR_IDLE before RM_BIN_RENDER_END (matching Mesa
    #           Turnip tu_cmd_buffer.cc:2296), clean+inval both color+depth CCU + WFI on GMEM->GMEM and
    #           GMEM->SYSMEM transitions (never bare CCU_INVALIDATE without CCU_CLEAN), and bump prologue
    #           CS reserve 384 -> 640 dwords.
    #        3) M2ACommandQueue.m: disable auto_hw_binning (VSC 16 KiB stream has no overflow guard and
    #           omits Turnip's WFI after CP_SET_MODE(1) / WFM before CP_SET_BIN_DATA5_OFFSET).
    blit_c = src_copy / "src/hw/a7xx/a7xx_blit.c"
    blit_txt = blit_c.read_text()

    old_blit_ccu = (
        "        if (flush_st->ccu_mode != 1u) {\n"
        "            if (flush_st->ccu_mode == 2u) {\n"
        "                a7xx_emit_event_write7(cs, M2A_VGT_CCU_INVALIDATE_COLOR, 0u, 0u, 0u);\n"
        "                a7xx_emit_event_write7(cs, M2A_VGT_CCU_INVALIDATE_DEPTH, 0u, 0u, 0u);\n"
        "                if (flush_st->gpu_busy_no_wfi) {\n"
        "                    a7xx_emit_wait_for_idle(cs);\n"
        "                    flush_st->gpu_busy_no_wfi = false;\n"
        "                }\n"
        "            } else {\n"
        "                a7xx_hw_emit_flush(cs, flush_st,\n"
        "                                   M2A_FLUSH_CCU_COLOR | M2A_FLUSH_CCU_DEPTH |\n"
        "                                   M2A_INVAL_CCU_COLOR | M2A_INVAL_CCU_DEPTH);\n"
        "            }\n"
        "            a7xx_emit_sysmem_ccu_cntl(cs, op->chip);\n"
        "            flush_st->ccu_mode = 1u;\n"
        "        }"
    )
    new_blit_ccu = (
        "        if (flush_st->ccu_mode != 1u) {\n"
        "            a7xx_hw_emit_flush(cs, flush_st,\n"
        "                               M2A_FLUSH_CCU_COLOR | M2A_FLUSH_CCU_DEPTH |\n"
        "                               M2A_INVAL_CCU_COLOR | M2A_INVAL_CCU_DEPTH |\n"
        "                               M2A_WAIT_MEM_WRITES | M2A_WAIT_FOR_IDLE);\n"
        "            a7xx_emit_set_marker(cs, M2A_A7XX_RM_DIRECT_RENDER);\n"
        "            a7xx_emit_set_visibility_override(cs, 1u);\n"
        "            a7xx_emit_set_mode(cs, 0u);\n"
        "            a7xx_emit_sysmem_ccu_cntl(cs, op->chip);\n"
        "            flush_st->ccu_mode = 1u;\n"
        "        }"
    )
    if old_blit_ccu not in blit_txt:
        raise SystemExit("a7xx_blit.c: expected sysmem ccu anchor not found")
    blit_txt = blit_txt.replace(old_blit_ccu, new_blit_ccu, 1)

    old_blit_rec = (
        "        uint32_t write_bits = M2A_FLUSH_CCU_COLOR | M2A_INVAL_UCHE;\n"
        "        if (dst_fi->is_depth || dst_fi->is_stencil) {\n"
        "            write_bits |= M2A_FLUSH_CCU_DEPTH | M2A_FLUSH_BLIT_CACHE;\n"
        "        }"
    )
    new_blit_rec = (
        "        uint32_t write_bits = M2A_FLUSH_CCU_COLOR | M2A_FLUSH_BLIT_CACHE | M2A_INVAL_UCHE;\n"
        "        if (dst_fi->is_depth || dst_fi->is_stencil) {\n"
        "            write_bits |= M2A_FLUSH_CCU_DEPTH;\n"
        "        }"
    )
    if old_blit_rec not in blit_txt:
        raise SystemExit("a7xx_blit.c: expected write_bits anchor not found")
    blit_txt = blit_txt.replace(old_blit_rec, new_blit_rec, 1)
    blit_c.write_text(blit_txt)

    render_c = src_copy / "src/hw/a7xx/a7xx_render.c"
    render_txt = render_c.read_text()
    render_reps = [
        (
            "    if (!m2a_cs_reserve(cs, 384u)) {\n        return;\n    }",
            "    if (!m2a_cs_reserve(cs, 640u)) {\n        return;\n    }",
        ),
        (
            "    if (prev_gmem && (pending_all & (M2A_FLUSH_CCU_COLOR | M2A_FLUSH_CCU_DEPTH)) == 0u) {\n"
            "        a7xx_emit_event_write7(cs, M2A_VGT_CCU_INVALIDATE_COLOR, 0u, 0u, 0u);\n"
            "        if (pass->has_ds) {\n"
            "            a7xx_emit_event_write7(cs, M2A_VGT_CCU_INVALIDATE_DEPTH, 0u, 0u, 0u);\n"
            "        }\n"
            "        uint32_t begin_flush = enc->deferred_read_flush_bits |\n"
            "                               consume_gmem_attach_hazards(enc->flush_st, pass, 0u);\n"
            "        if (!pass->tracked_read_hazards) {\n"
            "            begin_flush |= M2A_INVAL_UCHE | (pending_all & M2A_FLUSH_UCHE);\n"
            "        }\n"
            "        if (!same_gmem_ccu && enc->flush_st->gpu_busy_no_wfi) {\n"
            "            begin_flush |= M2A_WAIT_FOR_IDLE;\n"
            "        }",
            "    if (prev_gmem && (pending_all & (M2A_FLUSH_CCU_COLOR | M2A_FLUSH_CCU_DEPTH)) == 0u) {\n"
            "        uint32_t begin_flush = M2A_FLUSH_CCU_COLOR | M2A_FLUSH_CCU_DEPTH |\n"
            "                               M2A_INVAL_CCU_COLOR | M2A_INVAL_CCU_DEPTH |\n"
            "                               M2A_WAIT_MEM_WRITES | M2A_WAIT_FOR_IDLE |\n"
            "                               enc->deferred_read_flush_bits |\n"
            "                               consume_gmem_attach_hazards(enc->flush_st, pass, 0u);\n"
            "        if (!pass->tracked_read_hazards) {\n"
            "            begin_flush |= M2A_INVAL_UCHE | (pending_all & M2A_FLUSH_UCHE);\n"
            "        }",
        ),
        (
            "                    a7xx_emit_set_marker(cs, M2A_A7XX_RM_BIN_RESOLVE | M2A_A7XX_RM_USES_GMEM);\n"
            "                    emit_tile_stores_and_resolves(enc, cs, pass, cfg);\n"
            "                    if (sample_tile) {\n"
            "                        a7xx_emit_prof_timestamp_no_wfi(cs, gts_iova + 64ULL);\n"
            "                    }\n"
            "                    a7xx_emit_set_marker(cs, M2A_A7XX_RM_BIN_RENDER_END);",
            "                    a7xx_emit_set_marker(cs, M2A_A7XX_RM_BIN_RESOLVE | M2A_A7XX_RM_USES_GMEM);\n"
            "                    emit_tile_stores_and_resolves(enc, cs, pass, cfg);\n"
            "                    /* Mesa Turnip tu_cmd_buffer.cc:2296 unconditionally emits WFI after tile stores before BIN_RENDER_END. */\n"
            "                    a7xx_emit_wait_for_idle(cs);\n"
            "                    if (sample_tile) {\n"
            "                        a7xx_emit_prof_timestamp_no_wfi(cs, gts_iova + 64ULL);\n"
            "                    }\n"
            "                    a7xx_emit_set_marker(cs, M2A_A7XX_RM_BIN_RENDER_END);",
        ),
        (
            "    if (clean_gmem_to_sysmem) {\n"
            "        a7xx_emit_event_write7(cs, M2A_VGT_CCU_INVALIDATE_COLOR, 0u, 0u, 0u);\n"
            "        if (pass->has_ds) {\n"
            "            a7xx_emit_event_write7(cs, M2A_VGT_CCU_INVALIDATE_DEPTH, 0u, 0u, 0u);\n"
            "        }\n"
            "        uint32_t read_haz = enc->deferred_read_flush_bits;",
            "    if (clean_gmem_to_sysmem) {\n"
            "        /* Mesa Turnip tu_cmd_buffer.cc:209: always clean+inval BOTH color & depth CCU + WFI before remapping RB_CCU_CNTL2. */\n"
            "        uint32_t read_haz = M2A_FLUSH_CCU_COLOR | M2A_FLUSH_CCU_DEPTH |\n"
            "                            M2A_INVAL_CCU_COLOR | M2A_INVAL_CCU_DEPTH |\n"
            "                            M2A_WAIT_MEM_WRITES | M2A_WAIT_FOR_IDLE |\n"
            "                            enc->deferred_read_flush_bits;",
        ),
    ]
    for old_rnd, new_rnd in render_reps:
        if old_rnd not in render_txt:
            raise SystemExit(f"a7xx_render.c: expected anchor not found:\n{old_rnd}")
        render_txt = render_txt.replace(old_rnd, new_rnd, 1)
    render_c.write_text(render_txt)

    cmdq_m = src_copy / "src/plugin/M2ACommandQueue.m"
    cmdq_txt = cmdq_m.read_text()
    old_hwbin = (
        "    _passDesc.auto_hw_binning =\n"
        "        ((uint64_t)_passDesc.width * (uint64_t)_passDesc.height >= 1500000ULL);"
    )
    new_hwbin = (
        "    /* Force SYSMEM strictly for WindowServer (compositor) to eliminate A750 GMEM pipeline\n"
        "     * deadlocks while preserving full GMEM/MSAA rendering for WebKit.GPU & client 3D apps,\n"
        "     * and disable VSC auto_hw_binning. */\n"
        "    if (m2a_is_backboardd() && _passDesc.mode_pref == A7XX_RP_MODE_AUTO) {\n"
        "        _passDesc.mode_pref = A7XX_RP_MODE_FORCE_SYSMEM;\n"
        "    }\n"
        "    _passDesc.auto_hw_binning = false;"
    )
    if old_hwbin not in cmdq_txt:
        raise SystemExit("M2ACommandQueue.m: expected auto_hw_binning anchor not found")
    cmdq_txt = cmdq_txt.replace(old_hwbin, new_hwbin, 1)
    # TB321FU 1600x2560x4 display scanout IOSurface is 15.625 MiB (16,384,000 B <= 16 MiB);
    # lower the dc civac skip cutoff from 16 MiB -> 15 MiB so WindowServer skips 256,000 dc civac/frame.
    old_dc_cut = "        bo->logical_size > (16ULL * 1024ULL * 1024ULL)) {"
    new_dc_cut = "        bo->logical_size > (15ULL * 1024ULL * 1024ULL)) {"
    if old_dc_cut not in cmdq_txt:
        raise SystemExit("M2ACommandQueue.m: expected 16 MiB dc civac cutoff anchor not found")
    cmdq_txt = cmdq_txt.replace(old_dc_cut, new_dc_cut, 1)

    # Wire explicit compute memoryBarrierWithScope:/memoryBarrierWithResources: to flush UCHE hazards
    old_cs_bar = (
        "- (void)memoryBarrierWithScope:(MTLBarrierScope)scope {\n"
        "    (void)scope;\n"
        "}\n\n"
        "- (void)memoryBarrierWithResources:(const id<MTLResource> *)resources count:(NSUInteger)count {\n"
        "    (void)resources;\n"
        "    (void)count;\n"
        "}"
    )
    new_cs_bar = (
        "- (void)memoryBarrierWithScope:(MTLBarrierScope)scope {\n"
        "    (void)scope;\n"
        "    struct m2a_cmdbuf *coreCB = _commandBuffer ? [_commandBuffer coreCmdBuf] : NULL;\n"
        "    struct m2a_flush_state *fst = coreCB ? m2a_cmdbuf_flush_state(coreCB) : NULL;\n"
        "    if (fst) {\n"
        "        (void)m2a_flush_collect_cb_end(fst);\n"
        "        fst->pending_flush_bits |= M2A_FLUSH_UCHE | M2A_INVAL_UCHE;\n"
        "    }\n"
        "}\n\n"
        "- (void)memoryBarrierWithResources:(const id<MTLResource> *)resources count:(NSUInteger)count {\n"
        "    (void)resources;\n"
        "    (void)count;\n"
        "    [self memoryBarrierWithScope:MTLBarrierScopeBuffers];\n"
        "}"
    )
    if old_cs_bar not in cmdq_txt:
        raise SystemExit("M2ACommandQueue.m: expected compute memoryBarrier anchor not found")
    cmdq_txt = cmdq_txt.replace(old_cs_bar, new_cs_bar, 1)
    cmdq_m.write_text(cmdq_txt)

    # 2c-iii. Round 2 Compute Fast-Path in a7xx_bindless.c & a7xx_compute.c:
    #   1) a7xx_bindless.c: allocate compute Set 0 descriptor table from cb's pre-mapped transient slab
    #      instead of a fresh kernel m2a_bo_alloc() per dispatch; check RAW/WAW/WAR hazards via
    #      m2a_flush_consume_read() BEFORE emit_compute_packets() without prematurely recording writes.
    #   2) a7xx_compute.c: eliminate double-WFI + unconditional post-dispatch WFI between disjoint
    #      compute dispatches (flushing automatically on any BO hazard, non-UCHE hazard, memoryBarrier,
    #      render/blit transition, or CB end); coalesce compute IBs into the primary CS slab via
    #      m2a_cmdbuf_try_append_last_ib() / m2a_cmdbuf_cs_acquire() (1 IB for 200+ dispatches!).
    bindless_c = src_copy / "src/hw/a7xx/a7xx_bindless.c"
    bl_txt = bindless_c.read_text()
    old_bl_haz = (
        "            if (b->kind == M2A_BINDLESS_BUF_IBO_RW || b->kind == M2A_BINDLESS_BUF_RAW_64B) {\n"
        "                m2a_flush_record_write(m2a_cmdbuf_flush_state(cb), b->bo,\n"
        "                                       M2A_FLUSH_UCHE | M2A_INVAL_UCHE);\n"
        "            } else {\n"
        "                (void)m2a_flush_consume_read(m2a_cmdbuf_flush_state(cb), b->bo, M2A_INVAL_UCHE);\n"
        "            }"
    )
    new_bl_haz = (
        "            /* Consume any prior unflushed write hazard on this BO before recording this\n"
        "             * dispatch's own writes (recorded in emit_compute_packets after EXEC_CS). */\n"
        "            (void)m2a_flush_consume_read(m2a_cmdbuf_flush_state(cb), b->bo, M2A_INVAL_UCHE);"
    )
    if old_bl_haz not in bl_txt:
        raise SystemExit("a7xx_bindless.c: expected hazard tracking anchor not found")
    bl_txt = bl_txt.replace(old_bl_haz, new_bl_haz, 1)

    old_bl_alloc = (
        "        struct m2a_bo *tbl_bo = NULL;\n"
        "        m2a_status_t st = m2a_bo_alloc(dev, table_bytes,\n"
        "                                       M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,\n"
        "                                       true, &tbl_bo);\n"
        "        if (st != M2A_OK) {\n"
        "            return st;\n"
        "        }\n"
        "        uint8_t *map = (uint8_t *)m2a_bo_cpu_map(tbl_bo);\n"
        "        if (!map) {\n"
        "            m2a_bo_release(tbl_bo);\n"
        "            return M2A_ERR_IO;\n"
        "        }\n"
        "        uint64_t zero_bytes = (tbl_bo->alloc_size > table_bytes) ? tbl_bo->alloc_size : table_bytes;\n"
        "        memset(map, 0, (size_t)zero_bytes);"
    )
    new_bl_alloc = (
        "        struct m2a_bo *tbl_bo = NULL;\n"
        "        uint64_t tbl_off = 0ULL;\n"
        "        uint8_t *map = NULL;\n"
        "        bool from_slab = false;\n"
        "        if (cb) {\n"
        "            void *tptr = NULL;\n"
        "            if (m2a_cmdbuf_alloc_transient(cb, table_bytes, 64ULL,\n"
        "                                           M2A_BO_DESC_HEAP | M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,\n"
        "                                           &tbl_bo, &tbl_off, &tptr) == M2A_OK && tbl_bo && tptr) {\n"
        "                map = (uint8_t *)tptr;\n"
        "                from_slab = true;\n"
        "            }\n"
        "        }\n"
        "        if (!from_slab) {\n"
        "            m2a_status_t st = m2a_bo_alloc(dev, table_bytes,\n"
        "                                           M2A_BO_GPU_READ_ONLY | M2A_BO_CPU_CACHED,\n"
        "                                           true, &tbl_bo);\n"
        "            if (st != M2A_OK) {\n"
        "                return st;\n"
        "            }\n"
        "            map = (uint8_t *)m2a_bo_cpu_map(tbl_bo);\n"
        "            if (!map) {\n"
        "                m2a_bo_release(tbl_bo);\n"
        "                return M2A_ERR_IO;\n"
        "            }\n"
        "        }\n"
        "        uint64_t zero_bytes = from_slab\n"
        "            ? table_bytes\n"
        "            : ((tbl_bo->alloc_size > table_bytes) ? tbl_bo->alloc_size : table_bytes);\n"
        "        memset(map, 0, (size_t)zero_bytes);"
    )
    if old_bl_alloc not in bl_txt:
        raise SystemExit("a7xx_bindless.c: expected tbl_bo alloc anchor not found")
    bl_txt = bl_txt.replace(old_bl_alloc, new_bl_alloc, 1)

    old_bl_err = "                m2a_bo_release(tbl_bo);\n                return M2A_ERR_BOUNDS;"
    new_bl_err = "                if (!from_slab) { m2a_bo_release(tbl_bo); }\n                return M2A_ERR_BOUNDS;"
    if old_bl_err not in bl_txt:
        raise SystemExit("a7xx_bindless.c: expected bounds err anchor not found")
    bl_txt = bl_txt.replace(old_bl_err, new_bl_err, 1)

    old_bl_fin = (
        "        m2a_bo_sync_cache(tbl_bo, 0ULL, zero_bytes, M2A_CACHE_CLEAN);\n"
        "        if (cb) {\n"
        "            st = m2a_cmdbuf_attach_bo(cb, tbl_bo);\n"
        "            m2a_bo_release(tbl_bo);\n"
        "            if (st != M2A_OK) {\n"
        "                return st;\n"
        "            }\n"
        "        }\n"
        "        out_set_iova[s] = tbl_bo->iova;"
    )
    new_bl_fin = (
        "        if (!from_slab) {\n"
        "            m2a_bo_sync_cache(tbl_bo, 0ULL, zero_bytes, M2A_CACHE_CLEAN);\n"
        "            if (cb) {\n"
        "                m2a_status_t st = m2a_cmdbuf_attach_bo(cb, tbl_bo);\n"
        "                m2a_bo_release(tbl_bo);\n"
        "                if (st != M2A_OK) {\n"
        "                    return st;\n"
        "                }\n"
        "            }\n"
        "        }\n"
        "        out_set_iova[s] = tbl_bo->iova + tbl_off;"
    )
    if old_bl_fin not in bl_txt:
        raise SystemExit("a7xx_bindless.c: expected tbl_bo finalize anchor not found")
    bl_txt = bl_txt.replace(old_bl_fin, new_bl_fin, 1)
    bindless_c.write_text(bl_txt)

    comp_c = src_copy / "src/hw/a7xx/a7xx_compute.c"
    cp_txt = comp_c.read_text()
    old_cp_pre = (
        "    if (flush_st && (flush_st->pending_flush_bits | flush_st->hazard_write_union) != 0u) {\n"
        "        uint32_t pre = m2a_flush_collect_cb_end(flush_st) | M2A_INVAL_UCHE |\n"
        "                       M2A_WAIT_MEM_WRITES | M2A_WAIT_FOR_IDLE;\n"
        "        a7xx_hw_emit_flush(cs, flush_st, pre);\n"
        "    } else if (flush_st && flush_st->gpu_busy_no_wfi) {\n"
        "        a7xx_emit_wait_for_idle(cs);\n"
        "        flush_st->gpu_busy_no_wfi = false;\n"
        "    }"
    )
    new_cp_pre = (
        "    uint32_t non_uche_haz = flush_st\n"
        "        ? (flush_st->hazard_write_union & ~(uint32_t)(M2A_FLUSH_UCHE | M2A_INVAL_UCHE))\n"
        "        : 0u;\n"
        "    if (flush_st && (flush_st->pending_flush_bits != 0u || non_uche_haz != 0u)) {\n"
        "        uint32_t pre = m2a_flush_collect_cb_end(flush_st) | M2A_INVAL_UCHE |\n"
        "                       M2A_WAIT_MEM_WRITES | M2A_WAIT_FOR_IDLE;\n"
        "        a7xx_hw_emit_flush(cs, flush_st, pre);\n"
        "    } else if (flush_st && flush_st->gpu_busy_no_wfi && flush_st->hazard_write_union == 0u) {\n"
        "        a7xx_emit_wait_for_idle(cs);\n"
        "        flush_st->gpu_busy_no_wfi = false;\n"
        "    }"
    )
    if old_cp_pre not in cp_txt:
        raise SystemExit("a7xx_compute.c: expected pre-dispatch flush anchor not found")
    cp_txt = cp_txt.replace(old_cp_pre, new_cp_pre, 1)

    old_cp_post = (
        "    a7xx_emit_exec_cs(cs, gx, gy, gz);\n\n"
        "    uint32_t end_flush = M2A_FLUSH_UCHE | M2A_INVAL_UCHE | M2A_WAIT_MEM_WRITES | M2A_WAIT_FOR_IDLE;\n"
        "    a7xx_hw_emit_flush(cs, flush_st, end_flush);"
    )
    new_cp_post = (
        "    a7xx_emit_exec_cs(cs, gx, gy, gz);\n\n"
        "    if (flush_st && disp->binding_count > 0u && !disp->timestamp_bo) {\n"
        "        bool any_rw = false;\n"
        "        for (uint32_t bi = 0u; bi < disp->binding_count; bi++) {\n"
        "            const struct m2a_compute_buf_binding *b = &disp->bindings[bi];\n"
        "            if (b->bo && (b->kind == M2A_BINDLESS_BUF_IBO_RW || b->kind == M2A_BINDLESS_BUF_RAW_64B)) {\n"
        "                m2a_flush_record_write(flush_st, b->bo, M2A_FLUSH_UCHE | M2A_INVAL_UCHE);\n"
        "                any_rw = true;\n"
        "            }\n"
        "        }\n"
        "        if (any_rw) {\n"
        "            flush_st->gpu_busy_no_wfi = true;\n"
        "        } else {\n"
        "            uint32_t end_flush = M2A_FLUSH_UCHE | M2A_INVAL_UCHE | M2A_WAIT_MEM_WRITES | M2A_WAIT_FOR_IDLE;\n"
        "            a7xx_hw_emit_flush(cs, flush_st, end_flush);\n"
        "        }\n"
        "    } else {\n"
        "        uint32_t end_flush = M2A_FLUSH_UCHE | M2A_INVAL_UCHE | M2A_WAIT_MEM_WRITES | M2A_WAIT_FOR_IDLE;\n"
        "        a7xx_hw_emit_flush(cs, flush_st, end_flush);\n"
        "    }"
    )
    if old_cp_post not in cp_txt:
        raise SystemExit("a7xx_compute.c: expected post-dispatch flush anchor not found")
    cp_txt = cp_txt.replace(old_cp_post, new_cp_post, 1)

    old_cp_ib = (
        "    struct m2a_bo *cs_bo = NULL;\n"
        "    if (m2a_bo_alloc(dev, 4096ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &cs_bo) != M2A_OK) {\n"
        "        return;\n"
        "    }\n\n"
        "    struct m2a_cs local_cs;\n"
        "    if (m2a_cs_init(&local_cs, cs_bo) != M2A_OK) {\n"
        "        m2a_bo_release(cs_bo);\n"
        "        return;\n"
        "    }\n"
        "    if (!m2a_cs_reserve(&local_cs, 160u + disp->const_dword_count + disp->driver_params_dword_count + 8u)) {\n"
        "        m2a_bo_release(cs_bo);\n"
        "        return;\n"
        "    }\n"
        "    emit_compute_packets(&local_cs, flush_st, disp, set_iova, active_sets, bc_iova);\n"
        "    if (m2a_cs_dwords(&local_cs) > 0u) {\n"
        "        m2a_bo_sync_cache(cs_bo, 0ULL, (uint64_t)m2a_cs_dwords(&local_cs) * 4ULL,\n"
        "                          M2A_CACHE_CLEAN);\n"
        "        (void)m2a_cmdbuf_add_ib(cb, cs_bo, m2a_cs_dwords(&local_cs));\n"
        "    }\n"
        "    m2a_bo_release(cs_bo);"
    )
    new_cp_ib = (
        "    uint32_t est_dw = 180u + disp->const_dword_count + disp->driver_params_dword_count + 16u;\n"
        "    if (est_dw <= 512u) {\n"
        "        uint32_t stack_dw[512];\n"
        "        struct m2a_cs local_cs;\n"
        "        if (m2a_cs_init_external(&local_cs, stack_dw, 512u) == M2A_OK) {\n"
        "            emit_compute_packets(&local_cs, flush_st, disp, set_iova, active_sets, bc_iova);\n"
        "            uint32_t dw = m2a_cs_dwords(&local_cs);\n"
        "            if (dw > 0u && !m2a_cmdbuf_try_append_last_ib(cb, stack_dw, dw)) {\n"
        "                struct m2a_bo *slab_bo = NULL;\n"
        "                uint64_t slab_off = 0ULL, slab_cap = 0ULL;\n"
        "                uint64_t copy_bytes = (uint64_t)dw * 4ULL;\n"
        "                if (m2a_cmdbuf_cs_acquire(cb, M2A_CS_SLOT_PRIMARY, copy_bytes,\n"
        "                                          &slab_bo, &slab_off, &slab_cap) == M2A_OK &&\n"
        "                    slab_bo && slab_cap >= copy_bytes) {\n"
        "                    uint8_t *dst = (uint8_t *)m2a_bo_cpu_map(slab_bo);\n"
        "                    if (dst) {\n"
        "                        memcpy(dst + slab_off, stack_dw, (size_t)copy_bytes);\n"
        "                        m2a_cmdbuf_cs_advance(cb, M2A_CS_SLOT_PRIMARY, slab_bo, slab_off, copy_bytes);\n"
        "                        (void)m2a_cmdbuf_add_ib_range(cb, slab_bo, slab_off, dw);\n"
        "                    }\n"
        "                    m2a_bo_release(slab_bo);\n"
        "                    return;\n"
        "                }\n"
        "                if (slab_bo) {\n"
        "                    m2a_bo_release(slab_bo);\n"
        "                }\n"
        "                struct m2a_bo *fb_bo = NULL;\n"
        "                if (m2a_bo_alloc(dev, 4096ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &fb_bo) == M2A_OK) {\n"
        "                    uint8_t *dst = (uint8_t *)m2a_bo_cpu_map(fb_bo);\n"
        "                    if (dst) {\n"
        "                        memcpy(dst, stack_dw, (size_t)copy_bytes);\n"
        "                        m2a_bo_sync_cache(fb_bo, 0ULL, copy_bytes, M2A_CACHE_CLEAN);\n"
        "                        (void)m2a_cmdbuf_add_ib(cb, fb_bo, dw);\n"
        "                    }\n"
        "                    m2a_bo_release(fb_bo);\n"
        "                }\n"
        "            }\n"
        "            return;\n"
        "        }\n"
        "    }\n\n"
        "    struct m2a_bo *cs_bo = NULL;\n"
        "    if (m2a_bo_alloc(dev, 4096ULL, M2A_BO_CMD_STREAM | M2A_BO_CPU_CACHED, true, &cs_bo) != M2A_OK) {\n"
        "        return;\n"
        "    }\n"
        "    struct m2a_cs local_cs;\n"
        "    if (m2a_cs_init(&local_cs, cs_bo) != M2A_OK) {\n"
        "        m2a_bo_release(cs_bo);\n"
        "        return;\n"
        "    }\n"
        "    if (!m2a_cs_reserve(&local_cs, est_dw)) {\n"
        "        m2a_bo_release(cs_bo);\n"
        "        return;\n"
        "    }\n"
        "    emit_compute_packets(&local_cs, flush_st, disp, set_iova, active_sets, bc_iova);\n"
        "    if (m2a_cs_dwords(&local_cs) > 0u) {\n"
        "        m2a_bo_sync_cache(cs_bo, 0ULL, (uint64_t)m2a_cs_dwords(&local_cs) * 4ULL,\n"
        "                          M2A_CACHE_CLEAN);\n"
        "        (void)m2a_cmdbuf_add_ib(cb, cs_bo, m2a_cs_dwords(&local_cs));\n"
        "    }\n"
        "    m2a_bo_release(cs_bo);"
    )
    if old_cp_ib not in cp_txt:
        raise SystemExit("a7xx_compute.c: expected cs_bo IB emit anchor not found")
    cp_txt = cp_txt.replace(old_cp_ib, new_cp_ib, 1)
    comp_c.write_text(cp_txt)
    res_txt = res_txt.replace(
        "@implementation M2ABuffer\n",
        "@implementation M2ABuffer\n"
        "- (id<MTLBuffer>)remoteStorageBuffer { return nil; }\n"
        "- (id<MTLBuffer>)newRemoteBufferViewForDevice:(id<MTLDevice>)device { (void)device; return nil; }\n",
        1,
    ).replace(
        "@implementation M2ATexture\n",
        "@implementation M2ATexture\n"
        "- (id<MTLTexture>)remoteStorageTexture { return nil; }\n"
        "- (id<MTLTexture>)newRemoteTextureViewForDevice:(id<MTLDevice>)device { (void)device; return nil; }\n",
        1,
    )

    # 2c-R5. Metal2Adreno compiler & indirect compute compatibility upgrades:
    #   (a) Expose air/ir3 errBuf in NSError NSLocalizedDescriptionKey for instant diagnosis.
    #   (b) Fix _threadExecutionWidth = bin->double_threadsize ? 128u : 64u.
    #   (c) Bump M2A_SHADER_CACHE_ABI_VER 11u -> 12u to invalidate stale .fail caches.
    #   (d) Implement missing AIR intrinsics: atomic.sub (GravityMark PrefixScan),
    #       atomic.cmpxchg, fast_fmedian3/fmedian3/median3 (replayd), and vector SIMD scan/reduce scalarization.
    #   (e) Implement real dispatchThreadgroupsWithIndirectBuffer: via A7xx CP_EXEC_CS_INDIRECT
    #       + CP_MEM_TO_MEM grid-dim sync into driver_params_bo.
    old_nserr = (
        '                        _compileError = [[NSError errorWithDomain:@"com.metal2adreno.compiler"\n'
        '                                                             code:(NSInteger)cst\n'
        '                                                         userInfo:nil] retain];'
    )
    new_nserr = (
        '                        NSDictionary *cerrInfo = (errBuf[0] != \'\\0\')\n'
        '                            ? [NSDictionary dictionaryWithObject:[NSString stringWithUTF8String:errBuf]\n'
        '                                                          forKey:NSLocalizedDescriptionKey]\n'
        '                            : nil;\n'
        '                        _compileError = [[NSError errorWithDomain:@"com.metal2adreno.compiler"\n'
        '                                                             code:(NSInteger)cst\n'
        '                                                         userInfo:cerrInfo] retain];'
    )
    if old_nserr not in res_txt:
        raise SystemExit("M2AResources.m: expected _compileError NSError anchor not found")
    res_txt = res_txt.replace(old_nserr, new_nserr, 1)

    old_dthread = "                _doubleThreadsize = bin->double_threadsize;"
    new_dthread = (
        "                _doubleThreadsize = bin->double_threadsize;\n"
        "                _threadExecutionWidth = bin->double_threadsize ? 128u : 64u;"
    )
    if old_dthread not in res_txt:
        raise SystemExit("M2AResources.m: expected _doubleThreadsize anchor not found")
    res_txt = res_txt.replace(old_dthread, new_dthread, 1)
    m2a_res.write_text(res_txt)

    comp_h = src_copy / "include/m2a/m2a_compiler.h"
    ch_txt = comp_h.read_text()
    if "#define M2A_SHADER_CACHE_ABI_VER   11u" not in ch_txt:
        raise SystemExit("m2a_compiler.h: expected M2A_SHADER_CACHE_ABI_VER 11u anchor not found")
    comp_h.write_text(ch_txt.replace("#define M2A_SHADER_CACHE_ABI_VER   11u", "#define M2A_SHADER_CACHE_ABI_VER   15u", 1))

    # 2c-R5.1. Patch air_to_nir.c: allow pointer-to-pointer slot_cell match and fall back
    #          constant-offset type-punned local slot stores/loads (e.g. GravityMark EncoderBC67)
    #          to slot_scratch_ptr instead of aborting compilation.
    air_nir = src_copy / "src/air/air_to_nir.c"
    an_txt = air_nir.read_text()
    old_slot_cell = "      if (t && t == want && off == 0)\n         return cell;"
    new_slot_cell = (
        "      if (t && (t == want || (t->kind == AIR_TYPE_POINTER && want && want->kind == AIR_TYPE_POINTER)) && off == 0)\n"
        "         return cell;"
    )
    if old_slot_cell not in an_txt:
        raise SystemExit("air_to_nir.c: expected slot_cell match anchor not found")
    an_txt = an_txt.replace(old_slot_cell, new_slot_cell, 1)

    old_slot_load_base = (
        '      if (slot_base(c, p, &slot)) {\n'
        '         struct air_val *v = slot_at_zero(c->slots[slot].val, in->base.type);\n'
        '         if (!v)\n'
        '            return air_error(c, "instruction: a load from a local that holds a "\n'
        '                                "pointer and has not been written");\n'
        '         air_set(c, &in->base, v);\n'
        '         return true;\n'
        '      }'
    )
    new_slot_load_base = (
        '      if (slot_base(c, p, &slot)) {\n'
        '         if (!c->slots[slot].init && c->slots[slot].scratch_dirty &&\n'
        '             !type_has_pointer(in->base.type, 8)) {\n'
        '            struct air_ptr sp = slot_scratch_ptr(c, slot, NULL, in->base.type);\n'
        '            nir_def *res = air_load_ptr(c, sp, in->base.type, in->align);\n'
        '            if (!res)\n'
        '               return false;\n'
        '            air_set(c, &in->base, air_val_ssa(c, res));\n'
        '            return true;\n'
        '         }\n'
        '         struct air_val *v = slot_at_zero(c->slots[slot].val, in->base.type);\n'
        '         bool vec_mismatch = (v && v->kind == AIR_VAL_SSA && v->def &&\n'
        '                              in->base.type && in->base.type->kind == AIR_TYPE_VECTOR &&\n'
        '                              v->def->num_components != in->base.type->count);\n'
        '         if ((!v || vec_mismatch) && !c->slots[slot].init && !type_has_pointer(in->base.type, 8)) {\n'
        '            struct air_ptr sp = slot_scratch_ptr(c, slot, NULL, in->base.type);\n'
        '            nir_def *res = air_load_ptr(c, sp, in->base.type, in->align);\n'
        '            if (!res)\n'
        '               return false;\n'
        '            air_set(c, &in->base, air_val_ssa(c, res));\n'
        '            return true;\n'
        '         }\n'
        '         if (!v)\n'
        '            return air_error(c, "instruction: a load from a local that holds a "\n'
        '                                "pointer and has not been written");\n'
        '         air_set(c, &in->base, v);\n'
        '         return true;\n'
        '      }'
    )
    if old_slot_load_base not in an_txt:
        raise SystemExit("air_to_nir.c: expected slot_base load anchor not found")
    an_txt = an_txt.replace(old_slot_load_base, new_slot_load_base, 1)

    old_slot_store_base = (
        '      if (slot_base(c, p, &sslot) &&\n'
        '          in->operands[0]->type == c->slots[sslot].type) {\n'
        '         if (c->slots[sslot].init)\n'
        '            return air_error(c, "instruction: a store into a read-only global, which is "\n'
        '                                "where its own initialiser lives");\n'
        '         c->slots[sslot].val = sv;\n'
        '         return true;\n'
        '      }'
    )
    new_slot_store_base = (
        '      if (slot_base(c, p, &sslot) &&\n'
        '          in->operands[0]->type == c->slots[sslot].type) {\n'
        '         if (c->slots[sslot].init)\n'
        '            return air_error(c, "instruction: a store into a read-only global, which is "\n'
        '                                "where its own initialiser lives");\n'
        '         c->slots[sslot].val = sv;\n'
        '         if (c->slots[sslot].has_scratch && sv->kind == AIR_VAL_SSA && sv->def &&\n'
        '             !type_has_pointer(in->operands[0]->type, 8)) {\n'
        '            struct air_ptr sp = slot_scratch_ptr(c, sslot, NULL, in->operands[0]->type);\n'
        '            if (!air_store_ptr(c, sp, sv->def, in->align))\n'
        '               return false;\n'
        '         }\n'
        '         return true;\n'
        '      }'
    )
    if old_slot_store_base not in an_txt:
        raise SystemExit("air_to_nir.c: expected slot_base store anchor not found")
    an_txt = an_txt.replace(old_slot_store_base, new_slot_store_base, 1)

    old_slot_store_const = (
        '         return air_error(c, "instruction: a store into a local that holds a pointer at "\n'
        '                             "byte %u, which names no member of it: a tree of values has "\n'
        '                             "no bytes for an offset that straddles two of them",\n'
        '                          (unsigned)soff);'
    )
    new_slot_store_const = (
        '         if (sv->kind == AIR_VAL_SSA && sv->def &&\n'
        '             !type_has_pointer(in->operands[0]->type, 8)) {\n'
        '            struct air_ptr sp = slot_scratch_ptr(c, sslot, nir_imm_int(&c->b, (int)soff),\n'
        '                                                 in->operands[0]->type);\n'
        '            if (!air_store_ptr(c, sp, sv->def, in->align))\n'
        '               return false;\n'
        '            c->slots[sslot].scratch_dirty = true;\n'
        '            return true;\n'
        '         }\n'
        '         return air_error(c, "instruction: a store into a local that holds a pointer at "\n'
        '                             "byte %u, which names no member of it: a tree of values has "\n'
        '                             "no bytes for an offset that straddles two of them",\n'
        '                          (unsigned)soff);'
    )
    if old_slot_store_const not in an_txt:
        raise SystemExit("air_to_nir.c: expected slot_at_const store error anchor not found")
    an_txt = an_txt.replace(old_slot_store_const, new_slot_store_const, 1)
    air_nir.write_text(an_txt)

    air_intr = src_copy / "src/air/air_intrinsics.c"
    ai_txt = air_intr.read_text()

    old_fmin3_tail = (
        '      else\n'
        '         r = lo ? nir_umin(&c->b, nir_umin(&c->b, a[0], a[1]), a[2])\n'
        '                : nir_umax(&c->b, nir_umax(&c->b, a[0], a[1]), a[2]);\n'
        '   } else if (!strcmp(op, "fast_clamp") || !strcmp(op, "clamp")) {'
    )
    new_fmin3_tail = (
        '      else\n'
        '         r = lo ? nir_umin(&c->b, nir_umin(&c->b, a[0], a[1]), a[2])\n'
        '                : nir_umax(&c->b, nir_umax(&c->b, a[0], a[1]), a[2]);\n'
        '   } else if (!strcmp(op, "fast_fmedian3") || !strcmp(op, "fmedian3") || !strcmp(op, "median3")) {\n'
        '      if (is_float) {\n'
        '         nir_def *lo = nir_fmin(&c->b, a[0], a[1]);\n'
        '         nir_def *hi = nir_fmax(&c->b, a[0], a[1]);\n'
        '         r = nir_fmax(&c->b, lo, nir_fmin(&c->b, hi, a[2]));\n'
        '      } else if (is_signed) {\n'
        '         nir_def *lo = nir_imin(&c->b, a[0], a[1]);\n'
        '         nir_def *hi = nir_imax(&c->b, a[0], a[1]);\n'
        '         r = nir_imax(&c->b, lo, nir_imin(&c->b, hi, a[2]));\n'
        '      } else {\n'
        '         nir_def *lo = nir_umin(&c->b, a[0], a[1]);\n'
        '         nir_def *hi = nir_umax(&c->b, a[0], a[1]);\n'
        '         r = nir_umax(&c->b, lo, nir_umin(&c->b, hi, a[2]));\n'
        '      }\n'
        '   } else if (!strcmp(op, "fast_clamp") || !strcmp(op, "clamp")) {'
    )
    if old_fmin3_tail not in ai_txt:
        raise SystemExit("air_intrinsics.c: expected fmin3/clamp anchor not found")
    ai_txt = ai_txt.replace(old_fmin3_tail, new_fmin3_tail, 1)

    old_simd_scan = (
        '      if (!strcmp(op, "simd_prefix_exclusive_sum") ||\n'
        '          !strcmp(op, "simd_prefix_exclusive_product"))\n'
        '         r = nir_exclusive_scan(&c->b, a[0], .reduction_op = rop);\n'
        '      else if (!strcmp(op, "simd_prefix_inclusive_sum") ||\n'
        '               !strcmp(op, "simd_prefix_inclusive_product"))\n'
        '         r = nir_inclusive_scan(&c->b, a[0], .reduction_op = rop);\n'
        '      else\n'
        '         r = nir_reduce(&c->b, a[0], .reduction_op = rop);'
    )
    new_simd_scan = (
        '      bool is_excl = !strcmp(op, "simd_prefix_exclusive_sum") || !strcmp(op, "simd_prefix_exclusive_product");\n'
        '      bool is_incl = !strcmp(op, "simd_prefix_inclusive_sum") || !strcmp(op, "simd_prefix_inclusive_product");\n'
        '      if (a[0]->num_components > 1) {\n'
        '         nir_def *ch[4];\n'
        '         unsigned nc = a[0]->num_components;\n'
        '         for (unsigned ci = 0; ci < nc; ci++) {\n'
        '            nir_def *el = nir_channel(&c->b, a[0], ci);\n'
        '            ch[ci] = is_excl ? nir_exclusive_scan(&c->b, el, .reduction_op = rop)\n'
        '                   : is_incl ? nir_inclusive_scan(&c->b, el, .reduction_op = rop)\n'
        '                             : nir_reduce(&c->b, el, .reduction_op = rop);\n'
        '         }\n'
        '         r = nir_vec(&c->b, ch, nc);\n'
        '      } else if (is_excl) {\n'
        '         r = nir_exclusive_scan(&c->b, a[0], .reduction_op = rop);\n'
        '      } else if (is_incl) {\n'
        '         r = nir_inclusive_scan(&c->b, a[0], .reduction_op = rop);\n'
        '      } else {\n'
        '         r = nir_reduce(&c->b, a[0], .reduction_op = rop);\n'
        '      }'
    )
    if old_simd_scan not in ai_txt:
        raise SystemExit("air_intrinsics.c: expected simd scan/reduce anchor not found")
    ai_txt = ai_txt.replace(old_simd_scan, new_simd_scan, 1)

    old_cmpxchg = (
        '   if (!strcmp(op, "cmpxchg"))\n'
        '      return air_error(c, "intrinsic: air.atomic.%s.cmpxchg -- compare-exchange, whose "\n'
        '                          "result is the old value and whose `expected` is a pointer "\n'
        '                          "this does not write back yet", where);'
    )
    new_cmpxchg = (
        '   if (!strcmp(op, "cmpxchg")) {\n'
        '      if (in->num_operands < 4)\n'
        '         return air_error(c, "intrinsic: air.atomic.%s.cmpxchg missing operands", where);\n'
        '      struct air_val *ev = air_get(c, in->operands[2]);\n'
        '      if (!ev)\n'
        '         return false;\n'
        '      if (ev->kind != AIR_VAL_PTR)\n'
        '         return air_error(c, "intrinsic: air.atomic.%s.cmpxchg expected is not a pointer", where);\n'
        '      nir_def *exp_val = air_load_ptr(c, ev->ptr, in->base.type, 0);\n'
        '      nir_def *des_val = air_get_ssa(c, in->operands[3]);\n'
        '      if (!exp_val || !des_val)\n'
        '         return false;\n'
        '      nir_def *cr;\n'
        '      if (shared) {\n'
        '         cr = nir_shared_atomic_swap(&c->b, des_val->bit_size, off, exp_val, des_val,\n'
        '                                     .atomic_op = nir_atomic_op_cmpxchg);\n'
        '      } else if (p.class == AIR_PTR_SSBO) {\n'
        '         cr = nir_ssbo_atomic_swap(&c->b, des_val->bit_size,\n'
        '                                   nir_imm_int(&c->b, (int)p.binding), off, exp_val, des_val,\n'
        '                                   .atomic_op = nir_atomic_op_cmpxchg);\n'
        '      } else if (p.class == AIR_PTR_GLOBAL64) {\n'
        '         cr = nir_global_atomic_swap(&c->b, des_val->bit_size, off, exp_val, des_val,\n'
        '                                     .atomic_op = nir_atomic_op_cmpxchg);\n'
        '      } else {\n'
        '         return air_error(c, "intrinsic: an atomic cmpxchg on a pointer that is not a buffer");\n'
        '      }\n'
        '      if (!air_store_ptr(c, ev->ptr, cr, 0))\n'
        '         return false;\n'
        '      if (in->base.type && in->base.type->kind != AIR_TYPE_VOID)\n'
        '         air_set(c, &in->base, air_val_ssa(c, cr));\n'
        '      return true;\n'
        '   }'
    )
    if old_cmpxchg not in ai_txt:
        raise SystemExit("air_intrinsics.c: expected cmpxchg anchor not found")
    ai_txt = ai_txt.replace(old_cmpxchg, new_cmpxchg, 1)

    old_atomic_sub = (
        '   nir_atomic_op aop;\n'
        '   if (!strcmp(op, "add")) aop = nir_atomic_op_iadd;\n'
        '   else if (!strcmp(op, "min")) aop = is_signed ? nir_atomic_op_imin : nir_atomic_op_umin;\n'
        '   else if (!strcmp(op, "max")) aop = is_signed ? nir_atomic_op_imax : nir_atomic_op_umax;\n'
        '   else if (!strcmp(op, "and")) aop = nir_atomic_op_iand;\n'
        '   else if (!strcmp(op, "or")) aop = nir_atomic_op_ior;\n'
        '   else if (!strcmp(op, "xor")) aop = nir_atomic_op_ixor;\n'
        '   else if (!strcmp(op, "xchg")) aop = nir_atomic_op_xchg;\n'
        '   else return air_error(c, "intrinsic: atomic %s", op);\n'
        '\n'
        '   nir_def *v = air_get_ssa(c, in->operands[2]);\n'
        '   if (!v)\n'
        '      return false;'
    )
    new_atomic_sub = (
        '   nir_atomic_op aop;\n'
        '   bool is_sub = false;\n'
        '   if (!strcmp(op, "add")) aop = nir_atomic_op_iadd;\n'
        '   else if (!strcmp(op, "sub")) { aop = nir_atomic_op_iadd; is_sub = true; }\n'
        '   else if (!strcmp(op, "min")) aop = is_signed ? nir_atomic_op_imin : nir_atomic_op_umin;\n'
        '   else if (!strcmp(op, "max")) aop = is_signed ? nir_atomic_op_imax : nir_atomic_op_umax;\n'
        '   else if (!strcmp(op, "and")) aop = nir_atomic_op_iand;\n'
        '   else if (!strcmp(op, "or")) aop = nir_atomic_op_ior;\n'
        '   else if (!strcmp(op, "xor")) aop = nir_atomic_op_ixor;\n'
        '   else if (!strcmp(op, "xchg")) aop = nir_atomic_op_xchg;\n'
        '   else return air_error(c, "intrinsic: atomic %s", op);\n'
        '\n'
        '   nir_def *v = air_get_ssa(c, in->operands[2]);\n'
        '   if (!v)\n'
        '      return false;\n'
        '   if (is_sub)\n'
        '      v = nir_ineg(&c->b, v);'
    )
    if old_atomic_sub not in ai_txt:
        raise SystemExit("air_intrinsics.c: expected atomic add/min/max anchor not found")
    ai_txt = ai_txt.replace(old_atomic_sub, new_atomic_sub, 1)
    air_intr.write_text(ai_txt)

    # Wire real CP_EXEC_CS_INDIRECT into m2a.h, a7xx_pm4.h, a7xx_compute.c, and M2ACommandQueue.m
    m2a_h = src_copy / "include/m2a/m2a.h"
    mh_txt = m2a_h.read_text()
    old_wg_field = "    uint32_t                    workgroups[3];"
    new_wg_field = (
        "    uint32_t                    workgroups[3];\n"
        "    struct m2a_bo              *indirect_bo;\n"
        "    uint64_t                    indirect_offset;"
    )
    if old_wg_field not in mh_txt:
        raise SystemExit("m2a.h: expected workgroups[3] anchor not found")
    m2a_h.write_text(mh_txt.replace(old_wg_field, new_wg_field, 1))

    pm4_h = src_copy / "src/hw/a7xx/a7xx_pm4.h"
    p4_txt = pm4_h.read_text()
    old_exec_cs = (
        "static inline void a7xx_emit_exec_cs(struct m2a_cs *cs, uint32_t ngroups_x,\n"
        "                                     uint32_t ngroups_y, uint32_t ngroups_z) {\n"
        "    if (!m2a_cs_reserve(cs, 5u)) {\n"
        "        return;\n"
        "    }\n"
        "    m2a_cs_pkt7(cs, M2A_CP_EXEC_CS, 4u);\n"
        "    m2a_cs_emit(cs, 0u);\n"
        "    m2a_cs_emit(cs, ngroups_x);\n"
        "    m2a_cs_emit(cs, ngroups_y);\n"
        "    m2a_cs_emit(cs, ngroups_z);\n"
        "}"
    )
    new_exec_cs = (
        old_exec_cs
        + "\n\nstatic inline void a7xx_emit_mem_to_mem_u32(struct m2a_cs *cs, uint64_t dst_addr,\n"
        "                                            uint64_t src_addr) {\n"
        "    if (!m2a_cs_reserve(cs, 6u)) {\n"
        "        return;\n"
        "    }\n"
        "    m2a_cs_pkt7(cs, M2A_CP_MEM_TO_MEM, 5u);\n"
        "    m2a_cs_emit(cs, (1u << 30)); /* WAIT_FOR_MEM_WRITES */\n"
        "    m2a_cs_emit(cs, (uint32_t)(dst_addr & 0xffffffffULL));\n"
        "    m2a_cs_emit(cs, (uint32_t)(dst_addr >> 32));\n"
        "    m2a_cs_emit(cs, (uint32_t)(src_addr & 0xffffffffULL));\n"
        "    m2a_cs_emit(cs, (uint32_t)(src_addr >> 32));\n"
        "}\n\n"
        "static inline void a7xx_emit_exec_cs_indirect(struct m2a_cs *cs, uint64_t indirect_addr,\n"
        "                                              uint32_t lx, uint32_t ly, uint32_t lz) {\n"
        "    if (!m2a_cs_reserve(cs, 5u)) {\n"
        "        return;\n"
        "    }\n"
        "    uint32_t w3 = (((lx - 1u) & 0x3ffu) << 2) |\n"
        "                  (((ly - 1u) & 0x3ffu) << 12) |\n"
        "                  (((lz - 1u) & 0x3ffu) << 22);\n"
        "    m2a_cs_pkt7(cs, M2A_CP_EXEC_CS_INDIRECT, 4u);\n"
        "    m2a_cs_emit(cs, 0u);\n"
        "    m2a_cs_emit(cs, (uint32_t)(indirect_addr & 0xffffffffULL));\n"
        "    m2a_cs_emit(cs, (uint32_t)(indirect_addr >> 32));\n"
        "    m2a_cs_emit(cs, w3);\n"
        "}"
    )
    if old_exec_cs not in p4_txt:
        raise SystemExit("a7xx_pm4.h: expected a7xx_emit_exec_cs anchor not found")
    pm4_h.write_text(p4_txt.replace(old_exec_cs, new_exec_cs, 1))

    cp_txt = comp_c.read_text()
    old_cp_exec = "    a7xx_emit_exec_cs(cs, gx, gy, gz);"
    new_cp_exec = (
        "    if (disp->indirect_bo) {\n"
        "        uint64_t ind_iova = disp->indirect_bo->iova + disp->indirect_offset;\n"
        "        if (disp->driver_params_bo) {\n"
        "            uint64_t dp_iova = disp->driver_params_bo->iova + disp->driver_params_offset;\n"
        "            a7xx_emit_mem_to_mem_u32(cs, dp_iova + 0ULL, ind_iova + 0ULL);\n"
        "            a7xx_emit_mem_to_mem_u32(cs, dp_iova + 4ULL, ind_iova + 4ULL);\n"
        "            a7xx_emit_mem_to_mem_u32(cs, dp_iova + 8ULL, ind_iova + 8ULL);\n"
        "            a7xx_hw_emit_flush(cs, flush_st, M2A_INVAL_UCHE | M2A_WAIT_MEM_WRITES);\n"
        "        }\n"
        "        a7xx_emit_exec_cs_indirect(cs, ind_iova, lx, ly, lz);\n"
        "    } else {\n"
        "        a7xx_emit_exec_cs(cs, gx, gy, gz);\n"
        "    }"
    )
    if old_cp_exec not in cp_txt:
        raise SystemExit("a7xx_compute.c: expected a7xx_emit_exec_cs anchor not found")
    cp_txt = cp_txt.replace(old_cp_exec, new_cp_exec, 1)

    old_cp_attach = (
        "        if (disp->timestamp_bo && m2a_cmdbuf_attach_bo(cb, disp->timestamp_bo) != M2A_OK) {\n"
        "            return;\n"
        "        }"
    )
    new_cp_attach = (
        old_cp_attach
        + "\n        if (disp->indirect_bo && m2a_cmdbuf_attach_bo(cb, disp->indirect_bo) != M2A_OK) {\n"
        "            return;\n"
        "        }"
    )
    if old_cp_attach not in cp_txt:
        raise SystemExit("a7xx_compute.c: expected timestamp_bo attach anchor not found")
    cp_txt = cp_txt.replace(old_cp_attach, new_cp_attach, 1)
    comp_c.write_text(cp_txt)

    cmdq_m = src_copy / "src/plugin/M2ACommandQueue.m"
    cq_txt = cmdq_m.read_text()
    old_disp_sig = (
        "- (void)_dispatchWorkgroups:(MTLSize)workgroups threadsPerThreadgroup:(MTLSize)tpg {\n"
        "    if (_ended || _encodingFailed || !_commandBuffer || ![_commandBuffer coreCmdBuf] || !_pipeline) {"
    )
    new_disp_sig = (
        "- (void)_dispatchWorkgroups:(MTLSize)workgroups threadsPerThreadgroup:(MTLSize)tpg {\n"
        "    [self _dispatchWorkgroups:workgroups threadsPerThreadgroup:tpg indirectBuffer:nil indirectOffset:0u];\n"
        "}\n\n"
        "- (void)_dispatchWorkgroups:(MTLSize)workgroups\n"
        "      threadsPerThreadgroup:(MTLSize)tpg\n"
        "             indirectBuffer:(id<MTLBuffer>)indirectBuffer\n"
        "             indirectOffset:(NSUInteger)indirectOffset {\n"
        "    if (_ended || _encodingFailed || !_commandBuffer || ![_commandBuffer coreCmdBuf] || !_pipeline) {"
    )
    if old_disp_sig not in cq_txt:
        raise SystemExit("M2ACommandQueue.m: expected _dispatchWorkgroups signature anchor not found")
    cq_txt = cq_txt.replace(old_disp_sig, new_disp_sig, 1)

    old_disp_wg = (
        "    disp.workgroups[0] = workgroups.width > 0u ? (uint32_t)workgroups.width : 1u;\n"
        "    disp.workgroups[1] = workgroups.height > 0u ? (uint32_t)workgroups.height : 1u;\n"
        "    disp.workgroups[2] = workgroups.depth > 0u ? (uint32_t)workgroups.depth : 1u;"
    )
    new_disp_wg = (
        old_disp_wg
        + "\n    if (indirectBuffer && [indirectBuffer isKindOfClass:[M2ABuffer class]]) {\n"
        "        M2ABuffer *indBuf = (M2ABuffer *)indirectBuffer;\n"
        "        struct m2a_bo *indBO = [indBuf coreBO];\n"
        "        if (indBO) {\n"
        "            if ([indBuf isMirrored]) {\n"
        "                [indBuf syncMirroredContents];\n"
        "            }\n"
        "            disp.indirect_bo = indBO;\n"
        "            disp.indirect_offset = (uint64_t)indBuf->_heapOffset + (uint64_t)indirectOffset;\n"
        "            if (([indBuf storageMode] == MTLStorageModeShared || [indBuf storageMode] == MTLStorageModeManaged) &&\n"
        "                [indBuf length] >= indirectOffset + 12u) {\n"
        "                m2a_bo_sync_cache(indBO, disp.indirect_offset, 12ULL, M2A_CACHE_CLEAN);\n"
        "            }\n"
        "        }\n"
        "    }"
    )
    if old_disp_wg not in cq_txt:
        raise SystemExit("M2ACommandQueue.m: expected disp.workgroups anchor not found")
    cq_txt = cq_txt.replace(old_disp_wg, new_disp_wg, 1)

    old_ind_stub = (
        "- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)indirectBuffer\n"
        "                          indirectBufferOffset:(NSUInteger)indirectBufferOffset\n"
        "                         threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {\n"
        "    (void)indirectBufferOffset;\n"
        "    [self useResource:indirectBuffer usage:1u];\n"
        "    MTLSize oneWg = { 1u, 1u, 1u };\n"
        "    [self _dispatchWorkgroups:oneWg threadsPerThreadgroup:threadsPerThreadgroup];\n"
        "}"
    )
    new_ind_impl = (
        "- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)indirectBuffer\n"
        "                          indirectBufferOffset:(NSUInteger)indirectBufferOffset\n"
        "                         threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {\n"
        "    [self useResource:indirectBuffer usage:1u];\n"
        "    MTLSize oneWg = { 1u, 1u, 1u };\n"
        "    [self _dispatchWorkgroups:oneWg\n"
        "        threadsPerThreadgroup:threadsPerThreadgroup\n"
        "               indirectBuffer:indirectBuffer\n"
        "               indirectOffset:indirectBufferOffset];\n"
        "}"
    )
    if old_ind_stub not in cq_txt:
        raise SystemExit("M2ACommandQueue.m: expected dispatchThreadgroupsWithIndirectBuffer stub anchor not found")
    cq_txt = cq_txt.replace(old_ind_stub, new_ind_impl, 1)

    # 2c-R7. Fix Safari flickering (disable racy xproc_ubwc) & video twitching (command-scoped
    #        IOSurfaceIncrementUseCount/DecrementUseCount on 2-plane video surfaces + NV12 DMA sync):
    #   (a) xproc_ubwc in WebKit.GPU deferred shadow->linear flush for 5 s while WindowServer cached
    #       a 60-CB negative fastMiss (seed=0) and lacked a cross-process GPU fence on shadow_bo.
    #       Disabling xproc_ubwc keeps fast UBWC rendering + synchronous dirty-rect linear resolve.
    old_xproc_reg = (
        "        if (!entry->xproc_ubwc_attempted && entry->render_count >= 2u &&\n"
        "            entry->shadow_layout.tile_mode == A7XX_TILE_3 &&\n"
        "            entry->shadow_layout.ubwc_enabled) {\n"
        "            entry->xproc_ubwc_attempted = YES;\n"
        "            needRegXproc = YES;\n"
        "        }"
    )
    new_xproc_reg = (
        "        if (0 && !entry->xproc_ubwc_attempted && entry->render_count >= 2u &&\n"
        "            entry->shadow_layout.tile_mode == A7XX_TILE_3 &&\n"
        "            entry->shadow_layout.ubwc_enabled) {\n"
        "            entry->xproc_ubwc_attempted = YES;\n"
        "            needRegXproc = YES;\n"
        "        }"
    )
    if old_xproc_reg not in cq_txt:
        raise SystemExit("M2ACommandQueue.m: expected xproc_ubwc register anchor not found")
    cq_txt = cq_txt.replace(old_xproc_reg, new_xproc_reg, 1)

    old_xproc_lkp = (
        "static BOOL m2a_xproc_shadow_lookup_tex(struct m2a_plugin_device_state *st,\n"
        "                                        M2ATexture *tex,\n"
        "                                        struct m2a_bo **outBO,\n"
        "                                        struct a7xx_tex_layout *outLayout,\n"
        "                                        uint32_t outConst64[16]) {\n"
        "    if (!st || !st->core_dev || !tex || tex->_iosurface == NULL ||"
    )
    new_xproc_lkp = (
        "static BOOL m2a_xproc_shadow_lookup_tex(struct m2a_plugin_device_state *st,\n"
        "                                        M2ATexture *tex,\n"
        "                                        struct m2a_bo **outBO,\n"
        "                                        struct a7xx_tex_layout *outLayout,\n"
        "                                        uint32_t outConst64[16]) {\n"
        "    (void)st; (void)tex; (void)outBO; (void)outLayout; (void)outConst64;\n"
        "    return NO;\n"
        "    if (!st || !st->core_dev || !tex || tex->_iosurface == NULL ||"
    )
    if old_xproc_lkp not in cq_txt:
        raise SystemExit("M2ACommandQueue.m: expected xproc_ubwc lookup anchor not found")
    cq_txt = cq_txt.replace(old_xproc_lkp, new_xproc_lkp, 1)

    #   (b) Command-scoped planar video IOSurface lifetime in M2ACommandBuffer:
    old_cb_init_uv = (
        "        _unalignedIosReadTextures = nil;\n"
        "        _unalignedIosWriteTextures = nil;"
    )
    new_cb_init_uv = (
        "        _unalignedIosReadTextures = nil;\n"
        "        _unalignedIosWriteTextures = nil;\n"
        "        _videoSurfaceTextures = nil;"
    )
    if old_cb_init_uv not in cq_txt:
        raise SystemExit("M2ACommandQueue.m: expected _unalignedIosWriteTextures init anchor not found")
    cq_txt = cq_txt.replace(old_cb_init_uv, new_cb_init_uv, 1)

    old_cb_dealloc_uv = (
        "    [_unalignedIosReadTextures release];\n"
        "    _unalignedIosReadTextures = nil;\n"
        "    [_unalignedIosWriteTextures release];\n"
        "    _unalignedIosWriteTextures = nil;"
    )
    new_cb_dealloc_uv = (
        "    if (_videoSurfaceTextures) {\n"
        "        NSUInteger vsc = [_videoSurfaceTextures count];\n"
        "        for (NSUInteger vsi = 0u; vsi < vsc; vsi++) {\n"
        "            [(M2ATexture *)[_videoSurfaceTextures objectAtIndex:vsi] releaseVideoSurfaceUse];\n"
        "        }\n"
        "        [_videoSurfaceTextures release];\n"
        "        _videoSurfaceTextures = nil;\n"
        "    }\n"
        "    [_unalignedIosReadTextures release];\n"
        "    _unalignedIosReadTextures = nil;\n"
        "    [_unalignedIosWriteTextures release];\n"
        "    _unalignedIosWriteTextures = nil;"
    )
    if old_cb_dealloc_uv not in cq_txt:
        raise SystemExit("M2ACommandQueue.m: expected _unalignedIosWriteTextures dealloc anchor not found")
    cq_txt = cq_txt.replace(old_cb_dealloc_uv, new_cb_dealloc_uv, 1)

    old_cb_track_uv = (
        "- (void)trackUnalignedIOSurfaceTexture:(M2ATexture *)texture isWrite:(BOOL)isWrite {\n"
        "    M2ATexture *root = texture ? [texture unalignedIOSurfaceRoot] : nil;\n"
        "    if (!root) {\n"
        "        return;\n"
        "    }"
    )
    new_cb_track_uv = (
        "- (void)trackUnalignedIOSurfaceTexture:(M2ATexture *)texture isWrite:(BOOL)isWrite {\n"
        "    M2ATexture *vroot = texture ? [texture planarVideoSurfaceRoot] : nil;\n"
        "    if (vroot) {\n"
        "        BOOL addedVideo = NO;\n"
        "        os_unfair_lock_lock(&_retainLock);\n"
        "        if (!_videoSurfaceTextures) {\n"
        "            _videoSurfaceTextures = [[NSMutableArray alloc] init];\n"
        "        }\n"
        "        if ([_videoSurfaceTextures indexOfObjectIdenticalTo:vroot] == NSNotFound) {\n"
        "            [_videoSurfaceTextures addObject:vroot];\n"
        "            addedVideo = YES;\n"
        "        }\n"
        "        os_unfair_lock_unlock(&_retainLock);\n"
        "        if (addedVideo) {\n"
        "            [vroot holdVideoSurfaceUse];\n"
        "        }\n"
        "    }\n"
        "    M2ATexture *root = texture ? [texture unalignedIOSurfaceRoot] : nil;\n"
        "    if (!root) {\n"
        "        return;\n"
        "    }"
    )
    if old_cb_track_uv not in cq_txt:
        raise SystemExit("M2ACommandQueue.m: expected trackUnalignedIOSurfaceTexture anchor not found")
    cq_txt = cq_txt.replace(old_cb_track_uv, new_cb_track_uv, 1)

    old_cb_comp_decl = "    NSArray *unalignedWrites = nil;"
    new_cb_comp_decl = "    NSArray *unalignedWrites = nil;\n    NSArray *videoSurfs = nil;"
    if old_cb_comp_decl not in cq_txt:
        raise SystemExit("M2ACommandQueue.m: expected unalignedWrites decl anchor not found")
    cq_txt = cq_txt.replace(old_cb_comp_decl, new_cb_comp_decl, 1)

    old_cb_comp_pop = (
        "    if (_unalignedIosWriteTextures && [_unalignedIosWriteTextures count] > 0u) {\n"
        "        unalignedWrites = [_unalignedIosWriteTextures copy];\n"
        "        [_unalignedIosWriteTextures removeAllObjects];\n"
        "    }"
    )
    new_cb_comp_pop = (
        old_cb_comp_pop + "\n"
        "    if (_videoSurfaceTextures && [_videoSurfaceTextures count] > 0u) {\n"
        "        videoSurfs = [_videoSurfaceTextures copy];\n"
        "        [_videoSurfaceTextures removeAllObjects];\n"
        "    }"
    )
    if old_cb_comp_pop not in cq_txt:
        raise SystemExit("M2ACommandQueue.m: expected unalignedWrites pop anchor not found")
    cq_txt = cq_txt.replace(old_cb_comp_pop, new_cb_comp_pop, 1)

    old_cb_comp_rel = (
        "        [unalignedWrites release];\n"
        "    }\n\n"
        "    if (sched) {"
    )
    new_cb_comp_rel = (
        "        [unalignedWrites release];\n"
        "    }\n"
        "    if (videoSurfs) {\n"
        "        NSUInteger vsc = [videoSurfs count];\n"
        "        for (NSUInteger vsi = 0u; vsi < vsc; vsi++) {\n"
        "            [(M2ATexture *)[videoSurfs objectAtIndex:vsi] releaseVideoSurfaceUse];\n"
        "        }\n"
        "        [videoSurfs release];\n"
        "    }\n\n"
        "    if (sched) {"
    )
    if old_cb_comp_rel not in cq_txt:
        raise SystemExit("M2ACommandQueue.m: expected unalignedWrites release anchor not found")
    cq_txt = cq_txt.replace(old_cb_comp_rel, new_cb_comp_rel, 1)
    cmdq_m.write_text(cq_txt)

    shims_h = src_copy / "src/plugin/m2a_metal_shims.h"
    sh_txt = shims_h.read_text()
    old_sh_ios = "int32_t IOSurfaceUnlock(IOSurfaceRef buffer, uint32_t options, uint32_t *seed);"
    new_sh_ios = (
        old_sh_ios + "\n"
        "void IOSurfaceIncrementUseCount(IOSurfaceRef buffer);\n"
        "void IOSurfaceDecrementUseCount(IOSurfaceRef buffer);"
    )
    if old_sh_ios not in sh_txt:
        raise SystemExit("m2a_metal_shims.h: expected IOSurfaceUnlock anchor not found")
    shims_h.write_text(sh_txt.replace(old_sh_ios, new_sh_ios, 1))

    plug_h = src_copy / "src/plugin/M2APlugin.h"
    ph_txt = plug_h.read_text()
    old_ph_cb = "    NSMutableArray      *_unalignedIosWriteTextures;"
    new_ph_cb = old_ph_cb + "\n    NSMutableArray      *_videoSurfaceTextures;"
    if old_ph_cb not in ph_txt:
        raise SystemExit("M2APlugin.h: expected _unalignedIosWriteTextures ivar anchor not found")
    ph_txt = ph_txt.replace(old_ph_cb, new_ph_cb, 1)

    old_ph_tex = "    struct m2a_unaligned_ios_shadow_entry *_unalignedIosEntry;\n}"
    new_ph_tex = (
        "    struct m2a_unaligned_ios_shadow_entry *_unalignedIosEntry;\n"
        "    BOOL               _planarVideoSurface;\n"
        "    _Atomic bool       _initialVideoSurfaceUse;\n}"
    )
    if old_ph_tex not in ph_txt:
        raise SystemExit("M2APlugin.h: expected _unalignedIosEntry ivar anchor not found")
    ph_txt = ph_txt.replace(old_ph_tex, new_ph_tex, 1)

    old_ph_decl = "- (M2ATexture *)unalignedIOSurfaceRoot;"
    new_ph_decl = (
        old_ph_decl + "\n"
        "- (M2ATexture *)planarVideoSurfaceRoot;\n"
        "- (void)holdVideoSurfaceUse;\n"
        "- (void)releaseVideoSurfaceUse;"
    )
    if old_ph_decl not in ph_txt:
        raise SystemExit("M2APlugin.h: expected unalignedIOSurfaceRoot decl anchor not found")
    plug_h.write_text(ph_txt.replace(old_ph_decl, new_ph_decl, 1))

    res_m = src_copy / "src/plugin/M2AResources.m"
    rm_txt = res_m.read_text()
    old_rm_ios = (
        "        if (iosurface) {\n"
        "            _iosurface = (IOSurfaceRef)CFRetain(iosurface);\n"
        "            _isDrawable = YES;"
    )
    new_rm_ios = (
        "        if (iosurface) {\n"
        "            _iosurface = (IOSurfaceRef)CFRetain(iosurface);\n"
        "            _isDrawable = YES;\n"
        "            if (iosPlaneCount == 2u && m2a_nv12_is_fourcc(IOSurfaceGetPixelFormat(iosurface))) {\n"
        "                _planarVideoSurface = YES;\n"
        "                IOSurfaceIncrementUseCount(_iosurface);\n"
        "                atomic_store_explicit(&_initialVideoSurfaceUse, true, memory_order_release);\n"
        "            }"
    )
    if old_rm_ios not in rm_txt:
        raise SystemExit("M2AResources.m: expected _iosurface retain anchor not found")
    rm_txt = rm_txt.replace(old_rm_ios, new_rm_ios, 1)

    old_rm_dealloc = (
        "    if (_iosurface) {\n"
        "        CFRelease(_iosurface);\n"
        "        _iosurface = NULL;\n"
        "    }"
    )
    new_rm_dealloc = (
        "    if (_iosurface) {\n"
        "        if (_planarVideoSurface &&\n"
        "            atomic_exchange_explicit(&_initialVideoSurfaceUse, false, memory_order_acq_rel)) {\n"
        "            IOSurfaceDecrementUseCount(_iosurface);\n"
        "        }\n"
        "        CFRelease(_iosurface);\n"
        "        _iosurface = NULL;\n"
        "    }"
    )
    if old_rm_dealloc not in rm_txt:
        raise SystemExit("M2AResources.m: expected _iosurface dealloc anchor not found")
    rm_txt = rm_txt.replace(old_rm_dealloc, new_rm_dealloc, 1)

    old_rm_root = (
        "- (M2ATexture *)unalignedIOSurfaceRoot {\n"
        "    M2ATexture *cur = self;\n"
        "    while (cur->_parentTexture && [cur->_parentTexture isKindOfClass:[M2ATexture class]]) {\n"
        "        cur = (M2ATexture *)cur->_parentTexture;\n"
        "    }\n"
        "    return cur->_unalignedIosShadow ? cur : nil;\n"
        "}"
    )
    new_rm_root = (
        old_rm_root + "\n"
        "- (M2ATexture *)planarVideoSurfaceRoot {\n"
        "    M2ATexture *cur = self;\n"
        "    while (cur->_parentTexture && [cur->_parentTexture isKindOfClass:[M2ATexture class]]) {\n"
        "        cur = (M2ATexture *)cur->_parentTexture;\n"
        "    }\n"
        "    return (cur->_planarVideoSurface && cur->_iosurface) ? cur : nil;\n"
        "}\n"
        "- (void)holdVideoSurfaceUse {\n"
        "    if (!_planarVideoSurface || !_iosurface) {\n"
        "        return;\n"
        "    }\n"
        "    IOSurfaceIncrementUseCount(_iosurface);\n"
        "    if (atomic_exchange_explicit(&_initialVideoSurfaceUse, false, memory_order_acq_rel)) {\n"
        "        IOSurfaceDecrementUseCount(_iosurface);\n"
        "    }\n"
        "}\n"
        "- (void)releaseVideoSurfaceUse {\n"
        "    if (!_planarVideoSurface || !_iosurface) {\n"
        "        return;\n"
        "    }\n"
        "    IOSurfaceDecrementUseCount(_iosurface);\n"
        "}"
    )
    if old_rm_root not in rm_txt:
        raise SystemExit("M2AResources.m: expected unalignedIOSurfaceRoot anchor not found")
    rm_txt = rm_txt.replace(old_rm_root, new_rm_root, 1)

    old_rm_seed = (
        "    uint32_t curSeed = (uint32_t)IOSurfaceGetSeed(_iosurface);\n"
        "    if (_unalignedIosEntry->seed_valid && curSeed == _unalignedIosEntry->synced_seed) {"
    )
    new_rm_seed = (
        "    uint32_t curSeed = (uint32_t)IOSurfaceGetSeed(_iosurface);\n"
        "    const BOOL isNv12Dma = ((NSUInteger)_pixelFormat >= 500u && (NSUInteger)_pixelFormat <= 508u);\n"
        "    if (!isNv12Dma && _unalignedIosEntry->seed_valid && curSeed == _unalignedIosEntry->synced_seed) {"
    )
    if old_rm_seed not in rm_txt:
        raise SystemExit("M2AResources.m: expected syncFromUnalignedIOSurface seed anchor not found")
    res_m.write_text(rm_txt.replace(old_rm_seed, new_rm_seed, 1))

    # Skip unnecessary CPU cache clean on read-only 2-plane video IOSurfaces written by Iris33 DMA.
    dev_m_final = src_copy / "src/plugin/M2ADevice.m"
    dm_txt = dev_m_final.read_text()
    old_dm_sync = "                    bool needSync = (e->writable || reqWrite) && (allocBytes <= (16ULL * 1024ULL * 1024ULL));"
    new_dm_sync = (
        "                    const bool isVideoRo = (!reqWrite && IOSurfaceGetPlaneCount(surf) == 2u);\n"
        "                    bool needSync = !isVideoRo && (e->writable || reqWrite) && (allocBytes <= (16ULL * 1024ULL * 1024ULL));"
    )
    if old_dm_sync not in dm_txt:
        raise SystemExit("M2ADevice.m: expected surface cache needSync anchor not found")
    dev_m_final.write_text(dm_txt.replace(old_dm_sync, new_dm_sync, 1))

    plug_cmake = src_copy / "src/plugin/CMakeLists.txt"
    pc_txt = plug_cmake.read_text()
    pc_txt += (
        '\nif(CMAKE_SYSTEM_NAME STREQUAL "Darwin")\n'
        '    target_compile_options(Metal2Adreno PRIVATE -Wno-deprecated-declarations -Wno-objc-protocol-property-synthesis -Wno-protocol)\n'
        '    target_link_options(Metal2Adreno PRIVATE "-F${CMAKE_OSX_SYSROOT}/System/Library/PrivateFrameworks")\n'
        '    target_link_libraries(Metal2Adreno PRIVATE "-framework IOGPU")\n'
        'endif()\n'
    )
    plug_cmake.write_text(pc_txt)

    info_plist = src_copy / "src/plugin/Info.plist"
    info_plist.write_bytes(plistlib.dumps({
        "CFBundleDevelopmentRegion": "en",
        "CFBundleExecutable": "Metal2Adreno",
        "CFBundleIdentifier": "com.metal2adreno.Metal2Adreno",
        "CFBundleInfoDictionaryVersion": "6.0",
        "CFBundleName": "Metal2Adreno",
        "CFBundlePackageType": "BNDL",
        "CFBundleShortVersionString": "0.2.0",
        "CFBundleVersion": "1",
        "LSMinimumSystemVersion": "27.0",
        "NSPrincipalClass": "M2AMacDiscoveryDevice",
    }, fmt=plistlib.FMT_XML))

    # 2d. Write macos-arm64e.cmake toolchain
    tc_file = src_copy / "cmake/toolchains/macos-arm64e.cmake"
    tc_file.write_text(
        "set(CMAKE_SYSTEM_NAME Darwin)\n"
        "set(CMAKE_SYSTEM_PROCESSOR arm64e)\n"
        f'set(CMAKE_OSX_SYSROOT "{sdk}" CACHE PATH "macOS SDK" FORCE)\n'
        'set(CMAKE_OSX_ARCHITECTURES "arm64e" CACHE STRING "arch" FORCE)\n'
        'set(CMAKE_OSX_DEPLOYMENT_TARGET "27.0" CACHE STRING "min macos" FORCE)\n'
        "set(CMAKE_C_COMPILER clang)\n"
        "set(CMAKE_OBJC_COMPILER clang)\n"
        "set(CMAKE_C_STANDARD 11 CACHE STRING \"C11\" FORCE)\n"
        "set(CMAKE_C_STANDARD_REQUIRED ON CACHE BOOL \"req\" FORCE)\n"
        "set(CMAKE_C_EXTENSIONS OFF CACHE BOOL \"ext\" FORCE)\n"
        f'set(_m2a_mac_flags "-target arm64e-apple-macos27.0 -isysroot {sdk} -mmacosx-version-min=27.0")\n'
        'set(CMAKE_C_FLAGS_INIT "${_m2a_mac_flags} -D_DARWIN_C_SOURCE -std=c11 -Wall -Wextra -Werror")\n'
        'set(CMAKE_OBJC_FLAGS_INIT "${_m2a_mac_flags} -D_DARWIN_C_SOURCE -fno-objc-arc -fblocks -Wall -Wextra -Werror")\n'
        'set(CMAKE_SHARED_LINKER_FLAGS_INIT "${_m2a_mac_flags} -Wl,-segalign,0x1000")\n'
        'set(CMAKE_MODULE_LINKER_FLAGS_INIT "${_m2a_mac_flags} -Wl,-segalign,0x1000")\n'
        'set(CMAKE_EXE_LINKER_FLAGS_INIT "${_m2a_mac_flags} -Wl,-segalign,0x1000")\n'
    )

    # 3. Configure & build Metal2Adreno.bundle
    bdir = CACHE_ROOT / "build"
    if bdir.exists():
        shutil.rmtree(bdir)
    gen = ["-G", "Ninja"] if shutil.which("ninja") else []
    subprocess.run([
        "cmake", "-S", str(src_copy), "-B", str(bdir), *gen,
        f"-DCMAKE_TOOLCHAIN_FILE={tc_file}",
        "-DCMAKE_BUILD_TYPE=Release",
        "-DM2A_PROFILE=release",
        "-DM2A_ENABLE_COMPILER=ON",
        f"-DM2A_MESA_PUREC_DIR={mesa_out}",
        "-DM2A_ENABLE_FAKE_TRANSPORT=OFF",
    ], check=True)
    subprocess.run(["cmake", "--build", str(bdir), "--target", "Metal2Adreno", "-j8"], check=True)

    built_bundle = bdir / "src/plugin/Metal2Adreno.bundle"
    exe = built_bundle / "Contents/MacOS/Metal2Adreno"
    if not exe.is_file():
        raise SystemExit(f"Expected macOS bundle executable not found at {exe}")

    # Verify zero C++ or sanitizer runtime dependencies and arm64e macos 27.0 Mach-O
    otool_l = subprocess.check_output(["otool", "-L", str(exe)], text=True)
    if "libc++" in otool_l or "libclang_rt." in otool_l:
        raise SystemExit(f"Forbidden runtime dependency in {exe}:\n{otool_l}")
    subprocess.run(["strip", "-x", str(exe)], check=True)

    out_dir = args.output.resolve()
    if out_dir.exists():
        shutil.rmtree(out_dir)
    (out_dir / "GPUBundles").mkdir(parents=True, exist_ok=True)
    dst_bundle = out_dir / "GPUBundles/Metal2Adreno.bundle"
    shutil.copytree(built_bundle, dst_bundle)
    # Write gpu-build.json under Contents/Resources for icon-cache generation tracking
    res_dir = dst_bundle / "Contents/Resources"
    res_dir.mkdir(parents=True, exist_ok=True)
    (res_dir / "gpu-build.json").write_text(json.dumps({
        "plugin": "Metal2Adreno",
        "target": "macos27-arm64e",
        "principal_class": "M2AMacDiscoveryDevice",
    }, indent=2) + "\n")

    subprocess.run([
        "codesign", "--force", "--sign", "-",
        "--pagesize", "4096",
        "--identifier", "com.metal2adreno.Metal2Adreno",
        str(dst_bundle),
    ], check=True)
    subprocess.run(["codesign", "--verify", "--strict", str(dst_bundle)], check=True)
    detail = subprocess.run(["codesign", "--display", "--verbose=4", str(dst_bundle)],
                            check=True, capture_output=True, text=True).stderr
    m = re.search(r"^CDHash=([0-9a-f]{40})$", detail, re.M)
    if not m or "Page size=4096" not in detail:
        raise SystemExit(f"Invalid 4K signature on {dst_bundle}:\n{detail}")

    report = {
        "bundle": str(dst_bundle),
        "executable": str(dst_bundle / "Contents/MacOS/Metal2Adreno"),
        "sha256": hashlib.sha256((dst_bundle / "Contents/MacOS/Metal2Adreno").read_bytes()).hexdigest(),
        "cdhash": m.group(1),
    }
    (out_dir / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    print("[M2A-MACOS27] SUCCESS:", json.dumps(report, indent=2), flush=True)


if __name__ == "__main__":
    main()
