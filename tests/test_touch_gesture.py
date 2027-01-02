# SPDX-License-Identifier: BSD-2-Clause-Patent
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PKG = ROOT / "package"

HARNESS = r"""
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include "Tb321fuTouchGesture.h"

using namespace tb321futouch;

static constexpr int32_t kMaxX = 16000;
static constexpr int32_t kMaxY = 25600;

static void liftAll(TbGestureEngine &eng, uint64_t t, TbGestureOutput &out) {
    eng.update(nullptr, 0, kMaxX, kMaxY, t, out);
}

static void test_action_ring() {
    TbTouchActionRing ring;
    ring.reset();
    assert(ring.pending() == 0);
    assert(ring.push(TB_ACT_NONE) == 0);
    for (uint32_t i = 0; i < 40; ++i) {
        uint32_t s = ring.push(TB_ACT_MISSION_CONTROL, (int16_t)i);
        assert(s == i + 1);
    }
    // Overflow keeps newest 32 entries (arg 8..39).
    assert(ring.pending() == TbTouchActionRing::kCap);
    TbTouchActionEvent ev;
    assert(ring.pop(ev));
    assert(ev.arg == 8 && ev.seq == 9);
    while (ring.pop(ev)) {}
    assert(ring.pending() == 0);
    assert(!ring.pop(ev));
}

static void test_direct_touch_and_4f_mode_toggle() {
    TbGestureEngine eng;
    eng.reset(TB_TOUCH_MODE_DIRECT, 0);
    TbGestureOutput out;

    // 1-finger in Direct mode forwards to Tb321fuTouchScreenHID.
    TbGestureContact c1 = {1, 8000, 12000};
    eng.update(&c1, 1, kMaxX, kMaxY, 100, out);
    assert(out.passToScreen && !out.cancelScreen && !out.sendRel);
    assert(out.filteredCount == 1);

    // Micro jitter (< 24 raw) stays rock-steady (anti-drift).
    TbGestureContact c1j = {1, 8010, 12012};
    eng.update(&c1j, 1, kMaxX, kMaxY, 108, out);
    assert(out.filteredXs[0] == 8000 && out.filteredYs[0] == 12000);
    liftAll(eng, 150, out);
    assert(out.passToScreen);

    // 4-finger quick tap toggles Direct -> Trackpad (even with staggered finger lift).
    TbGestureContact c4[4] = {{1, 4000, 10000}, {2, 6000, 10000}, {3, 8000, 10000}, {4, 10000, 10000}};
    eng.update(c4, 4, kMaxX, kMaxY, 200, out);
    assert(!out.passToScreen);
    eng.update(c4, 2, kMaxX, kMaxY, 250, out);  // staggered lift
    liftAll(eng, 290, out);
    assert(out.action == TB_ACT_MODE_TRACKPAD);
    assert(eng.mode == TB_TOUCH_MODE_TRACKPAD);

    // 5-finger quick tap toggles Liquid Keyboard without changing mode.
    TbGestureContact c5[5] = {
        {1, 3000, 10000}, {2, 5000, 10000}, {3, 7000, 10000}, {4, 9000, 10000}, {5, 11000, 10000}
    };
    eng.update(c5, 5, kMaxX, kMaxY, 400, out);
    liftAll(eng, 500, out);
    assert(out.action == TB_ACT_OSK_TOGGLE);
    assert(eng.mode == TB_TOUCH_MODE_TRACKPAD);

    // Second 4-finger quick tap toggles Trackpad -> Direct.
    eng.update(c4, 4, kMaxX, kMaxY, 600, out);
    liftAll(eng, 720, out);
    assert(out.action == TB_ACT_MODE_DIRECT);
    assert(eng.mode == TB_TOUCH_MODE_DIRECT);
}

static constexpr TbGestureContact kGroup[] = {
    {1, 4000, 10000}, {2, 6000, 10000}, {3, 8000, 10000}, {4, 10000, 10000}, {5, 12000, 10000}
};
static constexpr TbGestureContact kFresh = {6, 14000, 17000};

static void test_staggered_lift(uint32_t mode) {
    TbGestureEngine eng;
    eng.reset(mode, 0);
    TbGestureOutput out;

    // Sampling the stationary middle pair again must not start a screen touch or pinch.
    eng.update(kGroup, 4, kMaxX, kMaxY, 100, out);
    eng.update(kGroup + 1, 2, kMaxX, kMaxY, 116, out);
    eng.update(kGroup + 1, 2, kMaxX, kMaxY, 132, out);
    assert(!out.passToScreen && !eng.screenActive);
    assert(out.action == TB_ACT_NONE && !out.sendRel);
    liftAll(eng, 148, out);
    assert(out.action == (mode == TB_TOUCH_MODE_DIRECT ? TB_ACT_MODE_TRACKPAD : TB_ACT_MODE_DIRECT));
}

static void test_fresh_contact_on_mode_toggle() {
    TbGestureEngine eng;
    eng.reset(TB_TOUCH_MODE_DIRECT, 0);
    TbGestureOutput out;

    // ID 6 replaces ID 1 without an empty frame. The mode switch must release ID 6.
    eng.update(kGroup, 4, kMaxX, kMaxY, 100, out);
    eng.update(kGroup, 1, kMaxX, kMaxY, 116, out);
    eng.update(&kFresh, 1, kMaxX, kMaxY, 132, out);
    assert(out.passToScreen && out.filteredCount == 1 && out.filteredIds[0] == 6);
    liftAll(eng, 148, out);
    assert(out.action == TB_ACT_MODE_TRACKPAD);
    assert(out.passToScreen && out.filteredCount == 0 && !eng.screenActive);
}

static void test_fresh_contact_during_5f_lift() {
    TbGestureEngine eng;
    eng.reset(TB_TOUCH_MODE_DIRECT, 0);
    TbGestureOutput out;
    const TbGestureContact pair[2] = {kGroup[0], kFresh};

    // ID 1 stays down while ID 6 lands and lifts. Forward only ID 6.
    eng.update(kGroup, 5, kMaxX, kMaxY, 100, out);
    eng.update(pair, 2, kMaxX, kMaxY, 116, out);
    assert(out.passToScreen && out.filteredCount == 1 && out.filteredIds[0] == 6);
    eng.update(pair, 1, kMaxX, kMaxY, 132, out);
    assert(out.passToScreen && out.filteredCount == 0 && !eng.screenActive);
    liftAll(eng, 148, out);
    assert(out.action == TB_ACT_OSK_TOGGLE);
}

static void test_manual_trackpad_switch(bool repeat) {
    TbGestureEngine eng;
    eng.reset(TB_TOUCH_MODE_DIRECT, 0);
    TbGestureOutput out;

    eng.update(kGroup, 2, kMaxX, kMaxY, 100, out);
    assert(out.passToScreen && eng.screenActive);
    eng.screenActive = false;  // NativeHidInput cancels the screen tips before setMode.
    eng.setMode(TB_TOUCH_MODE_TRACKPAD);
    if (repeat) eng.update(kGroup, 2, kMaxX, kMaxY, 132, out);
    liftAll(eng, 148, out);
    assert(!out.sendRel && out.clickPulseBtn == 0);

    // A fresh two-finger tap reusing the same IDs still right-clicks.
    eng.update(kGroup, 2, kMaxX, kMaxY, 164, out);
    liftAll(eng, 196, out);
    assert(out.sendRel && out.clickPulseBtn == 2);
}

static void test_direct_to_3f_cancels_screen_cleanly() {
    TbGestureEngine eng;
    eng.reset(TB_TOUCH_MODE_DIRECT, 0);
    TbGestureOutput out;

    TbGestureContact c1 = {1, 8000, 14000};
    eng.update(&c1, 1, kMaxX, kMaxY, 100, out);
    assert(out.passToScreen);

    // Transition to 3 fingers MUST emit cancelScreen so direct-touch slots never stick.
    TbGestureContact c3[3] = {{1, 6000, 14000}, {2, 8000, 14000}, {3, 10000, 14000}};
    eng.update(c3, 3, kMaxX, kMaxY, 120, out);
    assert(out.cancelScreen && !out.passToScreen);

    // Swipe UP >= 1200 raw -> Mission Control.
    for (int step = 1; step <= 8; ++step) {
        for (int i = 0; i < 3; ++i) c3[i].y = 14000 - step * 300;
        eng.update(c3, 3, kMaxX, kMaxY, 120 + step * 10, out);
        if (out.action == TB_ACT_MISSION_CONTROL) break;
    }
    assert(out.action == TB_ACT_MISSION_CONTROL);
    liftAll(eng, 260, out);

    // 3-finger swipe LEFT in 90-degree rotated mode: physical swipe UP maps to screen RIGHT -> SPACE_PREV.
    eng.setRotation(90);
    TbGestureContact r3[3] = {{1, 8000, 12000}, {2, 8000, 14000}, {3, 8000, 16000}};
    eng.update(r3, 3, kMaxX, kMaxY, 300, out);
    for (int step = 1; step <= 8; ++step) {
        for (int i = 0; i < 3; ++i) r3[i].y -= 300;  // raw dy < 0 -> rot 90 -> sx = -dy > 0 (right)
        eng.update(r3, 3, kMaxX, kMaxY, 300 + step * 10, out);
        if (out.action != TB_ACT_NONE) break;
    }
    assert(out.action == TB_ACT_SPACE_PREV);
    liftAll(eng, 450, out);
}

static void test_4f_pinch_and_spread() {
    TbGestureEngine eng;
    eng.reset(TB_TOUCH_MODE_TRACKPAD, 0);
    TbGestureOutput out;

    // 4-finger pinch IN -> Launchpad.
    TbGestureContact p4[4] = {{1, 3000, 8000}, {2, 13000, 8000}, {3, 3000, 18000}, {4, 13000, 18000}};
    eng.update(p4, 4, kMaxX, kMaxY, 100, out);
    TbTouchAction got = TB_ACT_NONE;
    for (int step = 1; step <= 8; ++step) {
        p4[0].x += 350; p4[0].y += 350;
        p4[1].x -= 350; p4[1].y += 350;
        p4[2].x += 350; p4[2].y -= 350;
        p4[3].x -= 350; p4[3].y -= 350;
        eng.update(p4, 4, kMaxX, kMaxY, 100 + step * 12, out);
        if (out.action != TB_ACT_NONE) got = out.action;
    }
    assert(got == TB_ACT_LAUNCHPAD);
    liftAll(eng, 300, out);

    // 4-finger spread OUT -> Show Desktop.
    TbGestureContact s4[4] = {{1, 7000, 12000}, {2, 9000, 12000}, {3, 7000, 14000}, {4, 9000, 14000}};
    eng.update(s4, 4, kMaxX, kMaxY, 400, out);
    got = TB_ACT_NONE;
    for (int step = 1; step <= 8; ++step) {
        s4[0].x -= 350; s4[0].y -= 350;
        s4[1].x += 350; s4[1].y -= 350;
        s4[2].x -= 350; s4[2].y += 350;
        s4[3].x += 350; s4[3].y += 350;
        eng.update(s4, 4, kMaxX, kMaxY, 400 + step * 12, out);
        if (out.action != TB_ACT_NONE) got = out.action;
    }
    assert(got == TB_ACT_SHOW_DESKTOP);
    liftAll(eng, 600, out);
}

static void test_trackpad_tap_drag_scroll_inertia_pinch_and_bezel() {
    TbGestureEngine eng;
    eng.reset(TB_TOUCH_MODE_TRACKPAD, 0);
    TbGestureOutput out;

    // Bezel palm touch (< 2% X) is rejected in trackpad mode.
    TbGestureContact palm = {9, 100, 12000};
    eng.update(&palm, 1, kMaxX, kMaxY, 100, out);
    assert(out.filteredCount == 0 && eng.stats.bezelRejected == 1);
    liftAll(eng, 120, out);

    // 1-finger tap -> Left Click.
    TbGestureContact c1 = {1, 8000, 12000};
    eng.update(&c1, 1, kMaxX, kMaxY, 200, out);
    liftAll(eng, 280, out);
    assert(out.sendRel && out.clickPulseBtn == 1);

    // Double-tap-and-hold within 280ms -> Tap-Drag (button 1 held while moving, released on lift).
    eng.update(&c1, 1, kMaxX, kMaxY, 400, out);
    bool sawDrag = false;
    for (int step = 1; step <= 6; ++step) {
        c1.x = 8000 + step * 120;
        eng.update(&c1, 1, kMaxX, kMaxY, 400 + step * 10, out);
        if (out.sendRel && (out.buttons & 1u) && out.relDx > 0) sawDrag = true;
    }
    assert(sawDrag);
    liftAll(eng, 500, out);
    assert(out.sendRel && out.buttons == 0);

    // 2-finger tap -> Right Click.
    TbGestureContact c2[2] = {{1, 7000, 12000}, {2, 9000, 12000}};
    eng.update(c2, 2, kMaxX, kMaxY, 600, out);
    liftAll(eng, 720, out);
    assert(out.sendRel && out.clickPulseBtn == 2);

    // 2-finger fast scroll + inertia coasting after lift + instant cancel on touch-down.
    c2[0] = {1, 7000, 12000};
    c2[1] = {2, 9000, 12000};
    eng.update(c2, 2, kMaxX, kMaxY, 800, out);
    int scrollCount = 0;
    for (int step = 1; step <= 8; ++step) {
        c2[0].y += 220;
        c2[1].y += 220;
        eng.update(c2, 2, kMaxX, kMaxY, 800 + step * 8, out);
        if (out.sendRel && out.wheel > 0) ++scrollCount;
    }
    assert(scrollCount >= 3);
    liftAll(eng, 872, out);
    assert(eng.inertiaActive);
    int inertiaTicks = 0;
    for (uint64_t t = 880; t <= 1200; t += 8) {
        if (eng.tickInertia(t, out) && out.wheel > 0) ++inertiaTicks;
    }
    assert(inertiaTicks >= 3);
    // Touch-down cancels remaining inertia immediately.
    eng.update(&c1, 1, kMaxX, kMaxY, 1210, out);
    assert(!eng.inertiaActive);
    liftAll(eng, 1250, out);

    // 2-finger pinch OUT -> ZOOM_IN.
    TbGestureContact z2[2] = {{1, 7500, 12000}, {2, 8500, 12000}};
    eng.update(z2, 2, kMaxX, kMaxY, 1400, out);
    bool zoomedIn = false;
    for (int step = 1; step <= 10; ++step) {
        z2[0].x -= 300;
        z2[1].x += 300;
        eng.update(z2, 2, kMaxX, kMaxY, 1400 + step * 10, out);
        if (out.action == TB_ACT_ZOOM_IN) zoomedIn = true;
    }
    assert(zoomedIn);
    liftAll(eng, 1600, out);

    // 2-finger UPWARD/LEFTWARD (negative delta) scroll must NOT trigger signed-shift UB under UBSan!
    c2[0] = {1, 8000, 14000};
    c2[1] = {2, 10000, 14000};
    eng.update(c2, 2, kMaxX, kMaxY, 1700, out);
    int negScrollCount = 0;
    for (int step = 1; step <= 6; ++step) {
        c2[0].x -= 180; c2[0].y -= 240;
        c2[1].x -= 180; c2[1].y -= 240;
        eng.update(c2, 2, kMaxX, kMaxY, 1700 + step * 8, out);
        if (out.sendRel && out.wheel < 0) ++negScrollCount;
    }
    assert(negScrollCount >= 2);
    liftAll(eng, 1760, out);

    // Tap-drag transitioned to 2 fingers or mode-switch MUST release left button (no stuck button 1).
    c1 = {1, 8000, 12000};
    eng.update(&c1, 1, kMaxX, kMaxY, 1900, out);
    liftAll(eng, 1960, out);
    eng.update(&c1, 1, kMaxX, kMaxY, 2050, out);
    for (int step = 1; step <= 4; ++step) {
        c1.x = 8000 + step * 120;
        eng.update(&c1, 1, kMaxX, kMaxY, 2050 + step * 10, out);
    }
    assert(eng.tapDragging);
    // Landing a second finger immediately releases tap-drag button 1.
    TbGestureContact td2[2] = {c1, {2, 9500, 12000}};
    eng.update(td2, 2, kMaxX, kMaxY, 2100, out);
    assert(out.sendRel && out.buttons == 0 && !eng.tapDragging);
    liftAll(eng, 2150, out);

    // Mode switch while tapDragging returns needBtnRelease=true.
    eng.update(&c1, 1, kMaxX, kMaxY, 2200, out);
    liftAll(eng, 2260, out);
    eng.update(&c1, 1, kMaxX, kMaxY, 2340, out);
    for (int step = 1; step <= 4; ++step) {
        c1.x = 8000 + step * 120;
        eng.update(&c1, 1, kMaxX, kMaxY, 2340 + step * 10, out);
    }
    assert(eng.tapDragging);
    assert(eng.setMode(TB_TOUCH_MODE_DIRECT) == true);
    assert(!eng.tapDragging);
}

int main() {
    test_action_ring();
    test_direct_touch_and_4f_mode_toggle();
    test_staggered_lift(TB_TOUCH_MODE_DIRECT);
    test_staggered_lift(TB_TOUCH_MODE_TRACKPAD);
    test_fresh_contact_on_mode_toggle();
    test_fresh_contact_during_5f_lift();
    test_manual_trackpad_switch(false);
    test_manual_trackpad_switch(true);
    test_direct_to_3f_cancels_screen_cleanly();
    test_4f_pinch_and_spread();
    test_trackpad_tap_drag_scroll_inertia_pinch_and_bezel();
    printf("PASS: all Tb321fuTouchGesture tests passed under ASan+UBSan\n");
    return 0;
}
"""


class TouchGestureTests(unittest.TestCase):
    def test_touch_gesture_engine_asan_ubsan(self) -> None:
        with tempfile.TemporaryDirectory(prefix="tb321fu-gesture-test-") as td:
            src = Path(td) / "harness.cpp"
            exe = Path(td) / "harness"
            src.write_text(HARNESS)
            subprocess.run(
                [
                    "clang++",
                    "-std=c++17",
                    "-O1",
                    "-g",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-fsanitize=address,undefined",
                    "-fno-omit-frame-pointer",
                    "-I",
                    str(PKG),
                    str(src),
                    "-o",
                    str(exe),
                ],
                check=True,
            )
            res = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
            self.assertIn("PASS: all Tb321fuTouchGesture tests passed", res.stdout)


if __name__ == "__main__":
    unittest.main()
