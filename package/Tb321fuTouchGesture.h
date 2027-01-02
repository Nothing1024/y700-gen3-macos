// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU 11-gesture multi-touch engine, Q8 1-Euro anti-drift filter, bezel palm rejection,
// inertial scroll, and 4-finger Touch <-> Trackpad mode switcher.
// Zero kernel dependencies: compiles identically inside XNU and host ASan+UBSan unit tests.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace tb321futouch {

enum TbTouchMode : uint32_t {
    TB_TOUCH_MODE_DIRECT = 0u,
    TB_TOUCH_MODE_TRACKPAD = 1u,
};

enum TbTouchAction : uint8_t {
    TB_ACT_NONE = 0,
    TB_ACT_MISSION_CONTROL = 1,   // 3-finger swipe UP
    TB_ACT_APP_EXPOSE = 2,        // 3-finger swipe DOWN
    TB_ACT_SPACE_NEXT = 3,        // 3-finger swipe LEFT
    TB_ACT_SPACE_PREV = 4,        // 3-finger swipe RIGHT
    TB_ACT_LAUNCHPAD = 5,         // 4-finger pinch IN
    TB_ACT_SHOW_DESKTOP = 6,      // 4-finger spread OUT
    TB_ACT_ZOOM_IN = 7,           // 2-finger spread OUT (trackpad)
    TB_ACT_ZOOM_OUT = 8,          // 2-finger pinch IN (trackpad)
    TB_ACT_MODE_DIRECT = 9,       // 4-finger tap -> Direct Touch
    TB_ACT_MODE_TRACKPAD = 10,    // 4-finger tap -> Trackpad
    TB_ACT_OSK_TOGGLE = 11,       // 5-finger tap -> Toggle Liquid Keyboard
};

struct TbGestureContact {
    uint8_t id;
    int32_t x;  // raw panel 0..maxX (16000 on TB321FU)
    int32_t y;  // raw panel 0..maxY (25600 on TB321FU)
};

struct TbGestureOutput {
    bool passToScreen = false;     // forward filtered contacts to Tb321fuTouchScreenHID
    bool cancelScreen = false;     // cancel in-flight direct touches (Untouch 0x34)
    bool sendRel = false;          // emit relative Trackpad HID report
    uint8_t buttons = 0;           // bit 0 = left held (tap-drag), bit 1 = right
    uint8_t clickPulseBtn = 0;     // 1 = left tap click, 2 = right tap click
    int16_t relDx = 0;
    int16_t relDy = 0;
    int8_t wheel = 0;
    int8_t pan = 0;
    TbTouchAction action = TB_ACT_NONE;
    int16_t actionArg = 0;
    unsigned filteredCount = 0;
    int filteredIds[10] = {};
    int filteredXs[10] = {};
    int filteredYs[10] = {};
};

struct TbGestureSlot {
    bool active = false;
    bool bezelSuppressed = false;
    uint8_t id = 0;
    bool gestureOwned = false;
    bool directCancelled = false;
    int32_t rawX = 0, rawY = 0;
    int32_t q8X = 0, q8Y = 0;       // Q8 filtered position
    int32_t anchorX = 0, anchorY = 0;
};

struct TbTouchActionEvent {
    uint32_t seq = 0;
    uint8_t action = TB_ACT_NONE;
    int16_t arg = 0;
};

struct TbTouchActionRing {
    static constexpr uint32_t kCap = 32u;
    TbTouchActionEvent buf[kCap] = {};
    uint32_t head = 0;
    uint32_t tail = 0;
    uint32_t nextSeq = 1u;

    void reset() {
        head = tail = 0;
        nextSeq = 1u;
    }

    uint32_t push(TbTouchAction act, int16_t arg = 0) {
        if (act == TB_ACT_NONE) return 0u;
        const uint32_t seq = nextSeq++;
        if (nextSeq == 0u) nextSeq = 1u;
        if (head - tail >= kCap) {
            tail = head - kCap + 1u;  // drop oldest when userspace is stalled
        }
        TbTouchActionEvent &e = buf[head % kCap];
        e.seq = seq;
        e.action = static_cast<uint8_t>(act);
        e.arg = arg;
        ++head;
        return seq;
    }

    bool pop(TbTouchActionEvent &out) {
        if (tail == head) return false;
        out = buf[tail % kCap];
        ++tail;
        return true;
    }

    uint32_t pending() const { return head - tail; }
};

struct TbGestureStats {
    uint32_t frames = 0;
    uint32_t modeSwitches = 0;
    uint32_t oskToggles = 0;
    uint32_t gestures3f = 0;
    uint32_t gestures4f = 0;
    uint32_t pinches = 0;
    uint32_t tapClicks = 0;
    uint32_t rightClicks = 0;
    uint32_t tapDrags = 0;
    uint32_t scrollTicks = 0;
    uint32_t inertiaTicks = 0;
    uint32_t bezelRejected = 0;
};

static inline int32_t gAbs32(int32_t v) { return v < 0 ? -v : v; }

static inline int32_t gClamp32(int32_t v, int32_t lo, int32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline int16_t gClampI16(int32_t v) {
    return static_cast<int16_t>(gClamp32(v, -32767, 32767));
}

static inline int8_t gClampI8(int32_t v, int32_t lim = 15) {
    return static_cast<int8_t>(gClamp32(v, -lim, lim));
}

// Rotate raw panel displacement (dx, dy) into logical screen coordinates for CGDisplay rotation.
static inline void gRotateDelta(int32_t dx, int32_t dy, uint32_t rotDeg, int32_t &sx, int32_t &sy) {
    switch (rotDeg % 360u) {
        case 90u:
            sx = -dy;
            sy = dx;
            break;
        case 180u:
            sx = -dx;
            sy = -dy;
            break;
        case 270u:
            sx = dy;
            sy = -dx;
            break;
        default:
            sx = dx;
            sy = dy;
            break;
    }
}

// Integer approximation of average Manhattan spread around centroid (avoids sqrt/float in kernel).
static inline int32_t gFingerSpan(const int32_t *xs, const int32_t *ys, unsigned n) {
    if (n < 2u) return 0;
    int64_t cx = 0, cy = 0;
    for (unsigned i = 0; i < n; ++i) {
        cx += xs[i];
        cy += ys[i];
    }
    const int32_t mx = static_cast<int32_t>(cx / static_cast<int64_t>(n));
    const int32_t my = static_cast<int32_t>(cy / static_cast<int64_t>(n));
    int64_t acc = 0;
    for (unsigned i = 0; i < n; ++i) {
        acc += gAbs32(xs[i] - mx) + gAbs32(ys[i] - my);
    }
    return static_cast<int32_t>(acc / static_cast<int64_t>(n));
}

struct TbGestureEngine {
    static constexpr unsigned kMaxSlots = 10u;

    uint32_t mode = TB_TOUCH_MODE_DIRECT;
    uint32_t rotDeg = 0u;

    TbGestureSlot slots[kMaxSlots] = {};
    bool screenActive = false;

    // Group gesture tracking
    unsigned groupFingers = 0;
    unsigned peakFingers = 0;
    uint64_t groupStartMs = 0;
    uint64_t lastFrameMs = 0;
    int32_t startCx = 0, startCy = 0;
    int32_t prevCx = 0, prevCy = 0;
    int32_t startSpan = 0;
    int32_t lastPinchSpan = 0;
    bool groupMoved = false;
    bool groupFired = false;
    bool waitAllLift = false;

    // 1-finger trackpad pointer / tap / tap-drag state
    uint64_t lastTapUpMs = 0;
    bool tapDragging = false;
    bool pendingDoubleTap = false;
    int32_t ptrRemX = 0, ptrRemY = 0;

    // 2-finger scroll + inertia coasting state (Q8 raw units per tick)
    int32_t scrollAccX = 0, scrollAccY = 0;
    bool twoScrolled = false;
    bool twoPinched = false;
    bool inertiaActive = false;
    int32_t inertiaVxQ8 = 0;  // screen-space scroll velocity (raw units * 256 per 8ms)
    int32_t inertiaVyQ8 = 0;
    int32_t inertiaAccX = 0;
    int32_t inertiaAccY = 0;
    uint64_t lastInertiaMs = 0;

    TbGestureStats stats = {};

    void reset(uint32_t initialMode = TB_TOUCH_MODE_DIRECT, uint32_t initialRot = 0u) {
        memset(this, 0, sizeof(*this));
        mode = (initialMode == TB_TOUCH_MODE_TRACKPAD) ? TB_TOUCH_MODE_TRACKPAD : TB_TOUCH_MODE_DIRECT;
        rotDeg = initialRot % 360u;
    }

    // Returns true if a held trackpad tap-drag left button must be released.
    bool setMode(uint32_t newMode) {
        const uint32_t m = (newMode == TB_TOUCH_MODE_TRACKPAD) ? TB_TOUCH_MODE_TRACKPAD : TB_TOUCH_MODE_DIRECT;
        bool needBtnRelease = false;
        if (m != mode) {
            // The mode setter cancels these Direct tips. Only new tracks may start a Trackpad tap.
            if (m == TB_TOUCH_MODE_TRACKPAD && groupFingers && peakFingers <= 2u) {
                for (auto &sl : slots) {
                    if (sl.active && !sl.bezelSuppressed) sl.directCancelled = true;
                }
                groupFingers = peakFingers = 0;
            }
            mode = m;
            if (tapDragging) needBtnRelease = true;
            tapDragging = false;
            pendingDoubleTap = false;
            inertiaActive = false;
            inertiaVxQ8 = inertiaVyQ8 = 0;
        }
        return needBtnRelease;
    }

    // Reset active contact & gesture tracking (e.g. on ESD/SPI recovery cancel).
    // Returns true if a held trackpad tap-drag button must be released.
    bool resetContacts() {
        const bool needBtnRelease = tapDragging;
        memset(slots, 0, sizeof(slots));
        screenActive = false;
        groupFingers = 0;
        peakFingers = 0;
        groupMoved = false;
        groupFired = false;
        waitAllLift = false;
        tapDragging = false;
        pendingDoubleTap = false;
        twoScrolled = false;
        twoPinched = false;
        inertiaActive = false;
        inertiaVxQ8 = inertiaVyQ8 = 0;
        inertiaAccX = inertiaAccY = 0;
        ptrRemX = ptrRemY = 0;
        scrollAccX = scrollAccY = 0;
        return needBtnRelease;
    }

    void setRotation(uint32_t deg) {
        if (deg == 0u || deg == 90u || deg == 180u || deg == 270u) {
            rotDeg = deg;
        }
    }

    // Q8 1-Euro-inspired adaptive low-pass + sliding anchor anti-drift filter.
    void filterContact(TbGestureSlot &s, int32_t rawX, int32_t rawY) {
        const int32_t dx = rawX - s.rawX;
        const int32_t dy = rawY - s.rawY;
        const int32_t spd = gAbs32(dx) + gAbs32(dy);
        s.rawX = rawX;
        s.rawY = rawY;

        // Deadband around sliding anchor kills stationary capacitive drift (<= 2.4 px).
        const int32_t dAnchX = rawX - s.anchorX;
        const int32_t dAnchY = rawY - s.anchorY;
        if (gAbs32(dAnchX) <= 24 && gAbs32(dAnchY) <= 24 && spd <= 30) {
            return;
        }
        s.anchorX = rawX;
        s.anchorY = rawY;

        // Adaptive smoothing factor alpha in [64..244] / 256 (0.25 at micro-motion -> 0.95 at fast swipe).
        int32_t alpha = 64 + (spd * 180) / 500;
        alpha = gClamp32(alpha, 64, 244);

        const int32_t targetQ8X = rawX << 8;
        const int32_t targetQ8Y = rawY << 8;
        s.q8X += static_cast<int32_t>((static_cast<int64_t>(targetQ8X - s.q8X) * alpha) / 256);
        s.q8Y += static_cast<int32_t>((static_cast<int64_t>(targetQ8Y - s.q8Y) * alpha) / 256);
    }

    void resetGroup(uint64_t nowMs, unsigned n, int32_t cx, int32_t cy, int32_t span) {
        groupFingers = n;
        if (n > peakFingers) peakFingers = n;
        groupStartMs = nowMs;
        startCx = prevCx = cx;
        startCy = prevCy = cy;
        startSpan = lastPinchSpan = span;
        groupMoved = false;
        groupFired = false;
        twoScrolled = false;
        twoPinched = false;
        scrollAccX = scrollAccY = 0;
        ptrRemX = ptrRemY = 0;
    }

    // Advance inertial scrolling coasting when no fingers are down (call every ~8 ms while inertiaActive).
    bool tickInertia(uint64_t nowMs, TbGestureOutput &out) {
        out = TbGestureOutput{};
        if (!inertiaActive || mode != TB_TOUCH_MODE_TRACKPAD) {
            inertiaActive = false;
            return false;
        }
        uint64_t dt = (nowMs > lastInertiaMs) ? (nowMs - lastInertiaMs) : 8u;
        if (dt > 50u) dt = 50u;
        lastInertiaMs = nowMs;

        // Exponential decay: 0.998^dt ~= (1000 - 2*dt) / 1000 for dt <= 50ms.
        const int32_t decay = gClamp32(1000 - static_cast<int32_t>(dt * 2u), 800, 998);
        inertiaVxQ8 = static_cast<int32_t>((static_cast<int64_t>(inertiaVxQ8) * decay) / 1000);
        inertiaVyQ8 = static_cast<int32_t>((static_cast<int64_t>(inertiaVyQ8) * decay) / 1000);

        // Stop threshold: < 14 raw units per tick.
        if (gAbs32(inertiaVxQ8) < (14 << 8) && gAbs32(inertiaVyQ8) < (14 << 8)) {
            inertiaActive = false;
            inertiaVxQ8 = inertiaVyQ8 = 0;
            inertiaAccX = inertiaAccY = 0;
            return false;
        }

        // Accumulate scaled to dt (velocity is normalized per 8ms).
        inertiaAccX += (inertiaVxQ8 * static_cast<int32_t>(dt)) / 8;
        inertiaAccY += (inertiaVyQ8 * static_cast<int32_t>(dt)) / 8;

        constexpr int32_t kStepQ8 = 110 << 8;  // ~11 px per wheel tick
        const int32_t wh = inertiaAccY / kStepQ8;
        const int32_t pan = -inertiaAccX / kStepQ8;
        if (wh != 0 || pan != 0) {
            inertiaAccY -= wh * kStepQ8;
            inertiaAccX += pan * kStepQ8;
            out.sendRel = true;
            out.wheel = gClampI8(wh);
            out.pan = gClampI8(pan);
            ++stats.inertiaTicks;
            return true;
        }
        return false;
    }

    void update(const TbGestureContact *contacts, unsigned count,
                int32_t maxX, int32_t maxY, uint64_t nowMs, TbGestureOutput &out) {
        out = TbGestureOutput{};
        ++stats.frames;
        if (maxX < 2 || maxY < 2) return;
        if (count > kMaxSlots) count = kMaxSlots;

        const uint64_t dtMs = (lastFrameMs > 0 && nowMs >= lastFrameMs) ? (nowMs - lastFrameMs) : 8u;
        lastFrameMs = nowMs;

        // 1. Update slot tracking, bezel palm rejection, and Q8 anti-drift filter.
        bool seen[kMaxSlots] = {};
        unsigned existingActive = 0;
        for (unsigned s = 0; s < kMaxSlots; ++s) {
            if (slots[s].active && !slots[s].bezelSuppressed && !slots[s].directCancelled) ++existingActive;
        }

        const int32_t bezelLo = (maxX * 2) / 100;   // outer 2% left bezel (~32 px)
        const int32_t bezelHi = maxX - bezelLo;     // outer 2% right bezel

        for (unsigned i = 0; i < count; ++i) {
            const uint8_t cid = contacts[i].id;
            const int32_t rx = gClamp32(contacts[i].x, 0, maxX);
            const int32_t ry = gClamp32(contacts[i].y, 0, maxY);

            int found = -1;
            for (unsigned s = 0; s < kMaxSlots; ++s) {
                if (slots[s].active && slots[s].id == cid) {
                    found = static_cast<int>(s);
                    break;
                }
            }
            if (found >= 0) {
                seen[found] = true;
                TbGestureSlot &sl = slots[found];
                filterContact(sl, rx, ry);
                if (sl.bezelSuppressed && rx > bezelLo * 2 && rx < (maxX - bezelLo * 2)) {
                    sl.bezelSuppressed = false;
                }
            } else {
                int freeIdx = -1;
                for (unsigned s = 0; s < kMaxSlots; ++s) {
                    if (!slots[s].active) {
                        freeIdx = static_cast<int>(s);
                        break;
                    }
                }
                if (freeIdx < 0) continue;
                seen[freeIdx] = true;
                TbGestureSlot &sl = slots[freeIdx];
                sl.active = true;
                sl.id = cid;
                sl.rawX = sl.anchorX = rx;
                sl.rawY = sl.anchorY = ry;
                sl.q8X = rx << 8;
                sl.q8Y = ry << 8;
                // Reject side-bezel palm/thumb touches that land while another finger is already active
                // (or in trackpad mode where holding the tablet edge should never hijack gestures).
                const bool inBezel = (rx < bezelLo || rx > bezelHi);
                sl.bezelSuppressed = inBezel && (existingActive > 0 || mode == TB_TOUCH_MODE_TRACKPAD);
                if (sl.bezelSuppressed) ++stats.bezelRejected;
            }
        }
        for (unsigned s = 0; s < kMaxSlots; ++s) {
            if (slots[s].active && !seen[s]) {
                slots[s] = TbGestureSlot{};
            }
        }

        // Collect non-suppressed active fingers.
        int32_t fxs[kMaxSlots], fys[kMaxSlots];
        uint8_t fids[kMaxSlots];
        unsigned n = 0, owned = 0;
        for (unsigned s = 0; s < kMaxSlots; ++s) {
            if (!slots[s].active || slots[s].bezelSuppressed || slots[s].directCancelled) continue;
            if (slots[s].gestureOwned) ++owned;
            fids[n] = slots[s].id;
            fxs[n] = slots[s].q8X >> 8;
            fys[n] = slots[s].q8Y >> 8;
            out.filteredIds[n] = static_cast<int>(fids[n]);
            out.filteredXs[n] = fxs[n];
            out.filteredYs[n] = fys[n];
            ++n;
        }
        out.filteredCount = n;
        // A slot keeps its owner only until that contact lifts. A new ID starts unowned.
        if (n >= 4u) {
            for (auto &sl : slots) sl.gestureOwned = sl.active && !sl.bezelSuppressed;
        }

        // Any touch-down cancels inertial coasting immediately.
        if (n > 0 && inertiaActive) {
            inertiaActive = false;
            inertiaVxQ8 = inertiaVyQ8 = 0;
            inertiaAccX = inertiaAccY = 0;
        }

        // 2. All fingers lifted: finalize taps, tap-drag release, or launch inertia coasting.
        if (n == 0u) {
            const uint64_t dur = (nowMs >= groupStartMs) ? (nowMs - groupStartMs) : 0u;
            const bool wasDragging = tapDragging;
            if (wasDragging) {
                out.sendRel = true;
                out.buttons = 0u;
                tapDragging = false;
            }
            if (!groupFired) {
                if (peakFingers == 5u && dur <= 320u && !groupMoved) {
                    out.action = TB_ACT_OSK_TOGGLE;
                    ++stats.oskToggles;
                } else if (peakFingers == 4u && dur <= 300u && !groupMoved) {
                    mode = (mode == TB_TOUCH_MODE_DIRECT) ? TB_TOUCH_MODE_TRACKPAD : TB_TOUCH_MODE_DIRECT;
                    out.action = (mode == TB_TOUCH_MODE_TRACKPAD) ? TB_ACT_MODE_TRACKPAD : TB_ACT_MODE_DIRECT;
                    ++stats.modeSwitches;
                } else if (mode == TB_TOUCH_MODE_TRACKPAD && !wasDragging) {
                    if (peakFingers == 2u && !twoScrolled && !twoPinched && dur <= 260u && !groupMoved) {
                        out.sendRel = true;
                        out.clickPulseBtn = 2u;  // 2-finger tap -> Right Click
                        ++stats.rightClicks;
                    } else if (peakFingers == 1u && dur <= 220u && !groupMoved) {
                        out.sendRel = true;
                        out.clickPulseBtn = 1u;  // 1-finger tap -> Left Click
                        lastTapUpMs = nowMs;
                        ++stats.tapClicks;
                    } else if (peakFingers == 2u && twoScrolled &&
                               (gAbs32(inertiaVxQ8) >= (30 << 8) || gAbs32(inertiaVyQ8) >= (30 << 8))) {
                        inertiaActive = true;
                        inertiaAccX = inertiaAccY = 0;
                        lastInertiaMs = nowMs;
                    }
                }
            }

            if (screenActive) {
                // Release a forwarded tip even if this lift also toggled Direct to Trackpad.
                out.passToScreen = !waitAllLift;
                if (waitAllLift) out.cancelScreen = true;
                screenActive = false;
            }
            groupFingers = 0;
            peakFingers = 0;
            groupMoved = false;
            groupFired = false;
            waitAllLift = false;
            pendingDoubleTap = false;
            twoScrolled = false;
            twoPinched = false;
            return;
        }

        if (waitAllLift) {
            return;
        }

        // Compute centroid and average finger span.
        int64_t sumX = 0, sumY = 0;
        for (unsigned i = 0; i < n; ++i) {
            sumX += fxs[i];
            sumY += fys[i];
        }
        const int32_t cx = static_cast<int32_t>(sumX / static_cast<int64_t>(n));
        const int32_t cy = static_cast<int32_t>(sumY / static_cast<int64_t>(n));
        const int32_t span = gFingerSpan(fxs, fys, n);

        // Finger count transitions.
        const bool liftingMulti = peakFingers >= 4u && n < peakFingers;
        if (n != groupFingers || (liftingMulti && owned)) {
            if (tapDragging && n >= 2u) {
                out.sendRel = true;
                out.buttons = 0u;
                tapDragging = false;
            }
            const bool risingToMulti = (n >= 3u && groupFingers < 3u);
            if (risingToMulti && screenActive) {
                out.cancelScreen = true;
                screenActive = false;
            }
            // If we already fired a 3/4/5-finger gesture or scrolled in 2-finger mode, don't
            // misfire single-finger moves as remaining fingers lift sequentially.
            if (groupFired || (mode == TB_TOUCH_MODE_TRACKPAD && groupFingers == 2u && (twoScrolled || twoPinched) && n < 2u)) {
                waitAllLift = true;
                if (tapDragging) {
                    out.sendRel = true;
                    out.buttons = 0u;
                    tapDragging = false;
                }
                return;
            }
            // Keep the tap pending. Repeated samples of its remaining fingers are not new gestures.
            if (liftingMulti) {
                groupFingers = n;
                prevCx = cx;
                prevCy = cy;
                if (mode == TB_TOUCH_MODE_DIRECT && n <= 2u && (n > owned || screenActive)) {
                    // Forward only newly started tracks, including their final up.
                    out.filteredCount = 0;
                    for (const auto &sl : slots) {
                        if (!sl.active || sl.bezelSuppressed || sl.gestureOwned || sl.directCancelled) continue;
                        const unsigned i = out.filteredCount++;
                        out.filteredIds[i] = sl.id;
                        out.filteredXs[i] = sl.q8X >> 8;
                        out.filteredYs[i] = sl.q8Y >> 8;
                    }
                    out.passToScreen = true;
                    screenActive = out.filteredCount != 0;
                }
                return;
            }
            const bool prevZero = (groupFingers == 0u);
            resetGroup(nowMs, n, cx, cy, span);
            if (mode == TB_TOUCH_MODE_TRACKPAD && n == 1u && prevZero &&
                lastTapUpMs > 0 && nowMs >= lastTapUpMs && (nowMs - lastTapUpMs) <= 280u) {
                pendingDoubleTap = true;
            }
            if (mode == TB_TOUCH_MODE_DIRECT && n <= 2u) {
                out.passToScreen = true;
                screenActive = true;
            }
            return;
        }

        const int32_t rawDx = cx - prevCx;
        const int32_t rawDy = cy - prevCy;
        const int32_t totalRawDx = cx - startCx;
        const int32_t totalRawDy = cy - startCy;
        prevCx = cx;
        prevCy = cy;

        int32_t sDx = 0, sDy = 0, totalSx = 0, totalSy = 0;
        gRotateDelta(rawDx, rawDy, rotDeg, sDx, sDy);
        gRotateDelta(totalRawDx, totalRawDy, rotDeg, totalSx, totalSy);

        // 3. Cross-mode 5-finger gesture (tap-to-toggle OSK).
        if (n >= 5u) {
            if (gAbs32(totalSx) > 500 || gAbs32(totalSy) > 500) groupMoved = true;
            return;
        }

        // 4. Cross-mode 4-finger gestures (tap -> mode toggle, pinch IN -> Launchpad, spread OUT -> Show Desktop).
        if (n == 4u) {
            const int32_t spanDelta = span - startSpan;
            if (gAbs32(totalSx) > 450 || gAbs32(totalSy) > 450 || gAbs32(spanDelta) > 450) {
                groupMoved = true;
            }
            if (!groupFired) {
                if (spanDelta <= -1100) {
                    out.action = TB_ACT_LAUNCHPAD;
                    groupFired = true;
                    ++stats.gestures4f;
                } else if (spanDelta >= 1100) {
                    out.action = TB_ACT_SHOW_DESKTOP;
                    groupFired = true;
                    ++stats.gestures4f;
                }
            }
            return;
        }

        // 5. Cross-mode 3-finger swipes (Mission Control / App Expose / Spaces Left & Right).
        if (n == 3u) {
            const int32_t ax = gAbs32(totalSx);
            const int32_t ay = gAbs32(totalSy);
            if (ax > 350 || ay > 350) groupMoved = true;
            if (!groupFired && (ax >= 1200 || ay >= 1200)) {
                if (ay >= ax) {
                    out.action = (totalSy < 0) ? TB_ACT_MISSION_CONTROL : TB_ACT_APP_EXPOSE;
                } else {
                    out.action = (totalSx < 0) ? TB_ACT_SPACE_NEXT : TB_ACT_SPACE_PREV;
                }
                groupFired = true;
                ++stats.gestures3f;
            }
            return;
        }

        // 6. Direct Touch Mode (1 or 2 fingers): forward directly to Tb321fuTouchScreenHID.
        if (mode == TB_TOUCH_MODE_DIRECT) {
            out.passToScreen = true;
            screenActive = true;
            return;
        }

        // 7. Trackpad Mode: 2-finger Scroll + Inertia + Pinch Zoom.
        if (n == 2u) {
            const int32_t spanDelta = span - startSpan;
            const int32_t moveTotal = gAbs32(totalSx) + gAbs32(totalSy);
            if (moveTotal > 220 || gAbs32(spanDelta) > 300) groupMoved = true;

            // Pinch-to-Zoom when spread/pinch dominates over centroid translation.
            if (!twoScrolled && gAbs32(spanDelta) >= 850 && gAbs32(spanDelta) > moveTotal) {
                const int32_t stepDelta = span - lastPinchSpan;
                if (stepDelta >= 600) {
                    out.action = TB_ACT_ZOOM_IN;
                    out.actionArg = static_cast<int16_t>(gClamp32(stepDelta, 0, 32000));
                    lastPinchSpan = span;
                    twoPinched = true;
                    ++stats.pinches;
                } else if (stepDelta <= -600) {
                    out.action = TB_ACT_ZOOM_OUT;
                    out.actionArg = static_cast<int16_t>(gClamp32(-stepDelta, 0, 32000));
                    lastPinchSpan = span;
                    twoPinched = true;
                    ++stats.pinches;
                }
                return;
            }

            if (twoPinched) return;

            scrollAccX += sDx;
            scrollAccY += sDy;

            // Track instantaneous velocity normalized to 8ms ticks for inertial coasting (no negative left-shift UB).
            const int32_t normDt = gClamp32(static_cast<int32_t>(dtMs), 4, 40);
            const int32_t instVxQ8 = static_cast<int32_t>((static_cast<int64_t>(sDx) * 2048) / normDt);
            const int32_t instVyQ8 = static_cast<int32_t>((static_cast<int64_t>(sDy) * 2048) / normDt);
            inertiaVxQ8 = (inertiaVxQ8 * 3 + instVxQ8) / 4;
            inertiaVyQ8 = (inertiaVyQ8 * 3 + instVyQ8) / 4;

            constexpr int32_t kScrollStep = 110;  // ~11 px on 2560-tall panel per scroll detent
            const int32_t wh = scrollAccY / kScrollStep;
            const int32_t pan = -scrollAccX / kScrollStep;
            if (wh != 0 || pan != 0) {
                scrollAccY -= wh * kScrollStep;
                scrollAccX += pan * kScrollStep;
                out.sendRel = true;
                out.wheel = gClampI8(wh);
                out.pan = gClampI8(pan);
                twoScrolled = true;
                ++stats.scrollTicks;
            }
            return;
        }

        // 8. Trackpad Mode: 1-finger Relative Pointer + Tap-Drag.
        if (n == 1u) {
            const int32_t moveTotal = gAbs32(totalSx) + gAbs32(totalSy);
            if (moveTotal > 180) {
                groupMoved = true;
                if (pendingDoubleTap && !tapDragging) {
                    tapDragging = true;
                    pendingDoubleTap = false;
                    ++stats.tapDrags;
                }
            }
            if (sDx != 0 || sDy != 0) {
                // Non-linear pointer gain: precision at slow speed, brisk traversal across 8.8" screen.
                const int32_t spd = gAbs32(sDx) + gAbs32(sDy);
                const int32_t gainPct = (spd < 80) ? 100 : (spd < 300 ? 155 : 220);
                // Scale raw (0..16000) to logical pointer pixels (~1/10 raw = 1 px).
                ptrRemX += (sDx * gainPct) / 100;
                ptrRemY += (sDy * gainPct) / 100;
                const int32_t outX = ptrRemX / 10;
                const int32_t outY = ptrRemY / 10;
                ptrRemX -= outX * 10;
                ptrRemY -= outY * 10;
                if (outX != 0 || outY != 0) {
                    out.sendRel = true;
                    out.buttons = tapDragging ? 1u : 0u;
                    out.relDx = gClampI16(outX);
                    out.relDy = gClampI16(outY);
                }
            }
        }
    }
};

}  // namespace tb321futouch
