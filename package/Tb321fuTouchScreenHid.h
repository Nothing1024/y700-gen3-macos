// SPDX-License-Identifier: BSD-2-Clause-Patent
// Standard HID 1.11 multi-touch Touch Screen (Digitizer 0x0D / Touch Screen 0x04) for TB321FU macOS 27.3.
// Ported from UniXNU-xiaomipad8pro / onepluspad-2pro-macos TouchScreenHid.h with TB321FU 8.8" CSOT NT36523N
// physical panel dimensions (1600x2560 @ 343 PPI -> 118.5 x 189.6 mm = 1185 x 1896 tenths of mm).
//
// Report (ID 1, 49 bytes): eight 6-byte slots.
//   byte 0: bit 0 Tip Switch, bit 1 In Range, bit 2 Touch Valid, bit 3 Untouch (with Tip: cancel), bits 4-7 zero
//   byte 1: Contact Identifier (0 = empty; slot + 1 keeps BackBoard path index < 30)
//   bytes 2-3: X (LE16, 0..32767)
//   bytes 4-5: Y (LE16, 0..32767)
#pragma once
#include <stdint.h>

namespace tb321futouch {

// Non-Apple VID/PID (NEVER use Apple VID 0x05ac or "Apple" manufacturer, or AppleMultitouchHIDService hijacks it).
constexpr uint32_t kScreenVendorId = 0x1af4;
constexpr uint32_t kScreenProductId = 0x5453;
constexpr uint32_t kScreenLocationId = 0x54425453;  // 'TBTS'
constexpr unsigned kScreenSlots = 8;
constexpr unsigned kScreenSlotBytes = 6;
constexpr unsigned kScreenReportBytes = 1 + kScreenSlots * kScreenSlotBytes;  // 49
constexpr uint8_t kScreenReportId = 1;
constexpr int32_t kScreenMax = 32767;
// TB321FU 8.8" 1600x2560 @ 343 PPI portrait panel: 118.5 mm x 189.6 mm (in 0.1 mm units).
constexpr int32_t kScreenPhysW = 1185;
constexpr int32_t kScreenPhysH = 1896;

constexpr uint8_t kPageGenericDesktop = 0x01, kPageDigitizer = 0x0d;
constexpr uint8_t kUsageX = 0x30, kUsageY = 0x31;
constexpr uint8_t kUsageTouchScreen = 0x04, kUsageFinger = 0x22, kUsageInRange = 0x32, kUsageUntouch = 0x34,
                  kUsageTipSwitch = 0x42, kUsageTouchValid = 0x47, kUsageContactId = 0x51;
constexpr uint8_t kSlotTip = 0x01, kSlotInRange = 0x02, kSlotValid = 0x04, kSlotUntouch = 0x08;

struct ScreenDescriptor {
    uint8_t bytes[768];
    unsigned length;
};

constexpr ScreenDescriptor makeScreenDescriptor(int32_t physW = kScreenPhysW, int32_t physH = kScreenPhysH) {
    ScreenDescriptor d = {};
    unsigned n = 0;
    auto item = [&](uint8_t tag, int32_t value, unsigned size) {
        d.bytes[n++] = uint8_t(tag | size);
        for (unsigned i = 0; i < size; ++i) d.bytes[n++] = uint8_t(uint32_t(value) >> (8 * i));
    };
    item(0x04, kPageDigitizer, 1); item(0x08, kUsageTouchScreen, 1);   // Usage Page (Digitizer), Usage (Touch Screen)
    item(0xa0, 0x01, 1);                                               // Collection (Application)
    item(0x84, kScreenReportId, 1);                                    //   Report ID (1)
    for (unsigned s = 0; s < kScreenSlots; ++s) {
        item(0x04, kPageDigitizer, 1); item(0x08, kUsageFinger, 1);    //   Usage Page (Digitizer), Usage (Finger)
        item(0xa0, 0x02, 1);                                           //   Collection (Logical)
        item(0x64, 0, 1); item(0x54, 0, 1);                            //     Unit (none), Unit Exponent (0)
        item(0x34, 0, 1); item(0x44, 0, 1);                            //     Physical 0..0 (= logical)
        item(0x08, kUsageTipSwitch, 1); item(0x08, kUsageInRange, 1);  //     Usage (Tip Switch), Usage (In Range)
        item(0x08, kUsageTouchValid, 1); item(0x08, kUsageUntouch, 1); //     Usage (Touch Valid), Usage (Untouch)
        item(0x14, 0, 1); item(0x24, 1, 1);                            //     Logical 0..1
        item(0x74, 1, 1); item(0x94, 4, 1); item(0x80, 0x02, 1);       //     1 bit x 4, Input (Data, Var, Abs)
        item(0x94, 4, 1); item(0x80, 0x03, 1);                         //     1 bit x 4, Input (Const, Var): pad
        item(0x08, kUsageContactId, 1);                                //     Usage (Contact Identifier)
        item(0x24, 255, 2);                                            //     Logical 0..255
        item(0x74, 8, 1); item(0x94, 1, 1); item(0x80, 0x02, 1);       //     8 bits, Input (Data, Var, Abs)
        item(0x04, kPageGenericDesktop, 1);                            //     Usage Page (Generic Desktop)
        item(0x24, kScreenMax, 2);                                     //     Logical 0..32767
        item(0x64, 0x11, 1); item(0x54, 0x0e, 1);                      //     Unit (cm), Exp (-2) -> 0.1 mm
        item(0x74, 16, 1); item(0x94, 1, 1);                           //     16 bits x 1
        item(0x44, physW, 2); item(0x08, kUsageX, 1);                  //     Physical 0..physW, Usage (X)
        item(0x80, 0x02, 1);                                           //     Input (Data, Var, Abs)
        item(0x44, physH, 2); item(0x08, kUsageY, 1);                  //     Physical 0..physH, Usage (Y)
        item(0x80, 0x02, 1);                                           //     Input (Data, Var, Abs)
        d.bytes[n++] = 0xc0;                                           //   End Collection
    }
    d.bytes[n++] = 0xc0;                                               // End Collection
    d.length = n;
    return d;
}

constexpr ScreenDescriptor kScreenDescriptor = makeScreenDescriptor();
static_assert(kScreenDescriptor.length < sizeof kScreenDescriptor.bytes, "descriptor buffer");

struct ScreenSlot {
    uint8_t flags;    // kSlotTip | kSlotInRange | kSlotValid | kSlotUntouch
    uint8_t contact;  // 0: empty
    uint16_t x, y;    // 0..32767
};

inline uint16_t screenScale(int32_t v, int32_t size) {
    if (size < 2) return 0;
    if (v < 0) v = 0;
    if (v > size - 1) v = size - 1;
    return uint16_t(int64_t(v) * kScreenMax / (size - 1));
}

inline bool screenUuidValid(const char *u) {
    if (!u) return false;
    for (unsigned i = 0; i < 36; ++i) {
        const char c = u[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') return false;
        } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
            return false;
        }
    }
    return u[36] == 0;
}

inline unsigned screenReport(const ScreenSlot slots[kScreenSlots], uint8_t out[kScreenReportBytes]) {
    out[0] = kScreenReportId;
    for (unsigned s = 0; s < kScreenSlots; ++s) {
        uint8_t *p = out + 1 + s * kScreenSlotBytes;
        p[0] = uint8_t(slots[s].flags & 0x0f);
        p[1] = slots[s].contact;
        p[2] = uint8_t(slots[s].x);
        p[3] = uint8_t(slots[s].x >> 8);
        p[4] = uint8_t(slots[s].y);
        p[5] = uint8_t(slots[s].y >> 8);
    }
    return kScreenReportBytes;
}

}  // namespace tb321futouch
