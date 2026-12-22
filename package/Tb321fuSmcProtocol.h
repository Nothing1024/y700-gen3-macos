// SPDX-License-Identifier: BSD-2-Clause-Patent
// AppleSMC CHLS (charge limit) & GET_KEY_FROM_INDEX wire contract for TB321FU macOS 27.3.
// Ported from onepluspad-2pro-macos SmcChargeLimit.h (eliminates PerfPowerServices 100% CPU spin
// on GET_KEY_FROM_INDEX and supports powerd CHLS charge-limit queries).
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace tb321fupower {

constexpr uint32_t smcFourCC(char a, char b, char c, char d) {
    return (uint32_t(uint8_t(a)) << 24) | (uint32_t(uint8_t(b)) << 16) |
           (uint32_t(uint8_t(c)) << 8) | uint32_t(uint8_t(d));
}
constexpr uint32_t kSmcKeyChls = smcFourCC('C', 'H', 'L', 'S');

constexpr uint32_t kSmcKeyDataBytes = 0x50;
constexpr uint32_t kSmcKeyDataV2Bytes = 0xa8;
constexpr uint32_t kSmcLibClientType = 0, kSmcClientType = 1;
constexpr uint8_t kSmcCmdReadBytes = 5, kSmcCmdWriteBytes = 6, kSmcCmdGetKeyFromIndex = 8, kSmcCmdReadKeyInfo = 9;
constexpr uint8_t kSmcResultOk = 0, kSmcResultNotFound = 0x84, kSmcResultKeyIndexOutOfBounds = 0xb8;

struct SmcKeyData {
    uint32_t key;
    uint8_t vers[6];
    uint8_t reserved0[2];
    uint8_t pLimit[16];
    uint32_t dataSize;
    uint32_t dataType;
    uint8_t dataAttributes;
    uint8_t reserved1[3];
    uint8_t result;
    uint8_t status;
    uint8_t data8;
    uint8_t reserved2;
    uint32_t data32;
    uint8_t bytes[32];
};
static_assert(sizeof(SmcKeyData) == kSmcKeyDataBytes, "AppleSMC SMCKeyData size");
static_assert(offsetof(SmcKeyData, bytes) + 120 == kSmcKeyDataV2Bytes, "AppleSMC 0xa8 SMCKeyData size");

struct SmcChargeLimit {
    bool valid = false;
    unsigned limit = 0;
    uint8_t flags = 0;
};

struct SmcChargeState {
    unsigned limit = 0;
    uint8_t flags = 0;
};

constexpr uint64_t packSmcChargeState(unsigned limit, uint8_t flags) {
    return uint64_t(limit) | (uint64_t(flags) << 32);
}

constexpr SmcChargeState unpackSmcChargeState(uint64_t state) {
    return SmcChargeState{unsigned(uint32_t(state)), uint8_t(state >> 32)};
}

enum class SmcOpenStatus : uint8_t { Allowed, Unsupported, NotPrivileged };

constexpr bool validSmcClientType(uint32_t type) {
    return type == kSmcLibClientType || type == kSmcClientType;
}

inline SmcOpenStatus smcOpenStatus(uint32_t type, bool socEntitlement, bool smcEntitlement, bool platformBinary) {
    if (!validSmcClientType(type)) return SmcOpenStatus::Unsupported;
    return socEntitlement && smcEntitlement && platformBinary ? SmcOpenStatus::Allowed : SmcOpenStatus::NotPrivileged;
}

constexpr bool validSmcChargeLimit(unsigned percent) {
    return percent == 0u || (percent >= 55u && percent <= 100u);
}

inline SmcChargeLimit decodeSmcChargeLimit(uint8_t percent, uint8_t flags) {
    SmcChargeLimit value;
    value.flags = flags;
    if (!validSmcChargeLimit(percent)) return value;
    value.valid = true;
    value.limit = percent;
    return value;
}

enum class SmcCallStatus : uint8_t { Ok, BadArgument, Unsupported };

struct SmcCallResult {
    SmcCallStatus status = SmcCallStatus::Ok;
    bool apply = false;
    SmcChargeLimit value;
};

inline SmcCallResult smcCall(const SmcKeyData &in, unsigned currentLimit, uint8_t currentFlags, SmcKeyData &out) {
    SmcCallResult result;
    out = {};
    out.data8 = in.data8;
    if (in.data8 == kSmcCmdGetKeyFromIndex) {
        out.result = kSmcResultKeyIndexOutOfBounds;
        return result;
    }
    out.key = in.key;
    out.dataSize = in.dataSize;
    if (in.key != kSmcKeyChls) {
        out.result = kSmcResultNotFound;
        return result;
    }
    if (in.data8 == kSmcCmdReadKeyInfo) {
        out.dataSize = 2;
        out.result = kSmcResultOk;
        return result;
    }
    if (in.data8 == kSmcCmdReadBytes) {
        out.dataSize = 2;
        out.bytes[0] = validSmcChargeLimit(currentLimit) ? uint8_t(currentLimit) : 0;
        out.bytes[1] = currentFlags;
        out.result = kSmcResultOk;
        return result;
    }
    if (in.data8 == kSmcCmdWriteBytes) {
        if (in.dataSize != 2) {
            result.status = SmcCallStatus::BadArgument;
            return result;
        }
        const SmcChargeLimit next = decodeSmcChargeLimit(in.bytes[0], in.bytes[1]);
        if (!next.valid) {
            result.status = SmcCallStatus::BadArgument;
            return result;
        }
        out.result = kSmcResultOk;
        result.apply = true;
        result.value = next;
        return result;
    }
    result.status = SmcCallStatus::Unsupported;
    return result;
}

struct SmcEndpointResult {
    SmcCallStatus status = SmcCallStatus::Ok;
    bool apply = false;
    SmcChargeLimit value;
    uint32_t outputSize = 0;
};

struct SmcEndpointArgs {
    uint32_t selector = 0;
    const void *inBuf = nullptr;
    uint32_t inSize = 0;
    void *outBuf = nullptr;
    uint32_t outSize = 0;
    uint32_t scalarInCount = 0;
    uint32_t scalarOutCount = 0;
    bool hasInDesc = false;
    bool hasOutDesc = false;
    bool active = false;
};

inline SmcEndpointResult smcEndpointCall(const SmcEndpointArgs &args, unsigned currentLimit, uint8_t currentFlags) {
    SmcEndpointResult result;
    if (!args.active) {
        result.status = SmcCallStatus::Unsupported;
        return result;
    }
    if (args.selector == 0 || args.selector == 1) {
        if (args.inSize || args.outSize || args.scalarInCount || args.scalarOutCount || args.hasInDesc || args.hasOutDesc) {
            result.status = SmcCallStatus::BadArgument;
        }
        return result;
    }
    if (args.selector != 2) {
        result.status = SmcCallStatus::Unsupported;
        return result;
    }
    if (args.scalarInCount || args.scalarOutCount || args.hasInDesc || args.hasOutDesc ||
        !args.inBuf || !args.outBuf || args.inSize != args.outSize ||
        (args.inSize != kSmcKeyDataBytes && args.inSize != kSmcKeyDataV2Bytes)) {
        result.status = SmcCallStatus::BadArgument;
        return result;
    }
    SmcKeyData in = {};
    SmcKeyData out = {};
    memcpy(&in, args.inBuf, sizeof(in));
    const SmcCallResult call = smcCall(in, currentLimit, currentFlags, out);
    result.status = call.status;
    result.apply = call.apply;
    result.value = call.value;
    if (call.status != SmcCallStatus::Ok) return result;
    memset(args.outBuf, 0, args.outSize);
    memcpy(args.outBuf, &out, sizeof(out));
    result.outputSize = args.outSize;
    return result;
}

}  // namespace tb321fupower
