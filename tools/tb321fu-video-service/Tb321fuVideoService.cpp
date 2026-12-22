// SPDX-License-Identifier: BSD-2-Clause-Patent
// VideoToolbox XPC factory plugin for sandboxed Safari / Chrome / QuickTime HW video decoding on TB321FU.
// Stock VTDecoderXPCService skips paravirtualized:* decoders unless requested via kVTVideoDecoderSpecification_DecoderID;
// this factory maps avc1/hvc1 directly to TB321FU's QcomIris VPU 3.3 paravirtualized decoder IDs (VtHost.cpp).
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CMFormatDescription.h>
#include <VideoToolbox/VTErrors.h>

typedef CFTypeRef VTVideoDecoderRef;

extern "C" {
extern const CFStringRef kVTVideoDecoderSpecification_DecoderID;
OSStatus VTSelectAndCreateVideoDecoderInstance(CMVideoCodecType codecType, CFAllocatorRef allocator,
                                               CFDictionaryRef specification, VTVideoDecoderRef *decoderOut);

static const char *tb321fuVideoIdForCodec(CMVideoCodecType codecType) {
    switch (codecType) {
    case 'avc1': return "paravirtualized:com.unixnu.videodecoder.iris.avc";
    case 'hvc1':
    case 'hev1': return "paravirtualized:com.unixnu.videodecoder.iris.hevc";
    case 'vp09': return "paravirtualized:com.unixnu.videodecoder.iris.vp9";
    case 'av01': return "paravirtualized:com.unixnu.videodecoder.iris.av1";
    default: return nullptr;
    }
}

OSStatus Tb321fuVideoServiceCreateInstance(CMVideoCodecType codecType, CFAllocatorRef allocator,
                                           VTVideoDecoderRef *decoderOut) {
    const char *vtId = tb321fuVideoIdForCodec(codecType);
    if (!vtId) return kVTCouldNotFindVideoDecoderErr;
    CFStringRef id = CFStringCreateWithCString(allocator, vtId, kCFStringEncodingASCII);
    if (!id) return kVTAllocationFailedErr;
    const void *key = kVTVideoDecoderSpecification_DecoderID, *value = id;
    CFDictionaryRef specification = CFDictionaryCreate(allocator, &key, &value, 1,
                                                       &kCFTypeDictionaryKeyCallBacks,
                                                       &kCFTypeDictionaryValueCallBacks);
    CFRelease(id);
    if (!specification) return kVTAllocationFailedErr;
    OSStatus status = VTSelectAndCreateVideoDecoderInstance(codecType, allocator, specification, decoderOut);
    CFRelease(specification);
    return status;
}
}
