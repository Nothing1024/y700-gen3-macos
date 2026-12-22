// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native direct-touch slot router for TB321FU macOS 27.3 (ported from TouchNative.h).
#pragma once
#include <stdint.h>
#include "Tb321fuTouchScreenHid.h"

namespace tb321futouch {

struct NativeContact {
    uint8_t id;
    bool palm;
    int32_t x, y;  // physical panel coordinates (0..maxX, 0..maxY)
};

enum class NativeSlotState : uint8_t { free, touching, lifting };
struct NativeSlotRec {
    NativeSlotState state = NativeSlotState::free;
    uint8_t track = 0;
    uint16_t x = 0, y = 0;
};

struct NativeRouter {
    NativeSlotRec slot[kScreenSlots];
    bool blocked = false;
    uint32_t reports = 0, downs = 0, ups = 0, cancels = 0, palms = 0, full = 0, maxFingers = 0;
};

constexpr unsigned kNativeMaxReports = 2;
struct NativeOut {
    unsigned count = 0;
    uint8_t report[kNativeMaxReports][kScreenReportBytes];
};

inline void nativeReset(NativeRouter &r) { r = NativeRouter{}; }

namespace detail {
inline void nativeEmit(NativeRouter &r, NativeOut &o, const ScreenSlot slots[kScreenSlots]) {
    if (o.count >= kNativeMaxReports) return;
    screenReport(slots, o.report[o.count++]);
    ++r.reports;
}
inline void nativeCancelAll(NativeRouter &r, NativeOut &o) {
    ScreenSlot a[kScreenSlots] = {}, b[kScreenSlots] = {};
    bool any = false;
    for (unsigned s = 0; s < kScreenSlots; ++s) {
        NativeSlotRec &k = r.slot[s];
        if (k.state != NativeSlotState::touching) continue;
        any = true;
        a[s] = ScreenSlot{uint8_t(kSlotTip | kSlotInRange | kSlotValid | kSlotUntouch), uint8_t(s + 1), k.x, k.y};
        b[s] = ScreenSlot{uint8_t(kSlotValid), uint8_t(s + 1), k.x, k.y};
    }
    for (NativeSlotRec &k : r.slot) k = NativeSlotRec{};
    if (!any) return;
    ++r.cancels;
    nativeEmit(r, o, a);
    nativeEmit(r, o, b);
}
}  // namespace detail

inline void nativeCancel(NativeRouter &r, NativeOut &o) {
    o = NativeOut{};
    detail::nativeCancelAll(r, o);
    r.blocked = false;
}

inline void nativeUpdate(NativeRouter &r, const NativeContact *c, unsigned n, int32_t panelW, int32_t panelH,
                         NativeOut &o) {
    o = NativeOut{};
    for (NativeSlotRec &k : r.slot)
        if (k.state == NativeSlotState::lifting) k = NativeSlotRec{};
    if (r.blocked) {
        if (n == 0) r.blocked = false;
        return;
    }
    for (unsigned i = 0; i < n; ++i) {
        if (!c[i].palm) continue;
        for (const NativeSlotRec &k : r.slot) {
            if (k.state == NativeSlotState::touching && k.track == c[i].id) {
                ++r.palms;
                detail::nativeCancelAll(r, o);
                r.blocked = n > 0;
                return;
            }
        }
    }
    auto pos = [&](const NativeContact &k, uint16_t &x, uint16_t &y) {
        x = screenScale(k.x, panelW);
        y = screenScale(k.y, panelH);
    };
    ScreenSlot out[kScreenSlots] = {};
    bool send = false;
    for (unsigned s = 0; s < kScreenSlots; ++s) {
        NativeSlotRec &k = r.slot[s];
        if (k.state != NativeSlotState::touching) continue;
        const NativeContact *found = nullptr;
        for (unsigned i = 0; i < n && !found; ++i)
            if (!c[i].palm && c[i].id == k.track) found = &c[i];
        send = true;
        if (found) {
            pos(*found, k.x, k.y);
            out[s] = ScreenSlot{uint8_t(kSlotTip | kSlotInRange | kSlotValid), uint8_t(s + 1), k.x, k.y};
        } else {
            out[s] = ScreenSlot{uint8_t(kSlotValid), uint8_t(s + 1), k.x, k.y};
            k.state = NativeSlotState::lifting;
            ++r.ups;
        }
    }
    for (unsigned i = 0; i < n; ++i) {
        if (c[i].palm) continue;
        bool known = false;
        for (const NativeSlotRec &k : r.slot) known = known || (k.state != NativeSlotState::free && k.track == c[i].id);
        if (known) continue;
        unsigned s = 0;
        while (s < kScreenSlots && r.slot[s].state != NativeSlotState::free) ++s;
        if (s == kScreenSlots) {
            ++r.full;
            continue;
        }
        NativeSlotRec &k = r.slot[s];
        k.state = NativeSlotState::touching;
        k.track = c[i].id;
        pos(c[i], k.x, k.y);
        out[s] = ScreenSlot{uint8_t(kSlotTip | kSlotInRange | kSlotValid), uint8_t(s + 1), k.x, k.y};
        send = true;
        ++r.downs;
    }
    unsigned touching = 0;
    for (const NativeSlotRec &k : r.slot) touching += (k.state == NativeSlotState::touching);
    if (touching > r.maxFingers) r.maxFingers = touching;
    if (send) detail::nativeEmit(r, o, out);
}

}  // namespace tb321futouch
