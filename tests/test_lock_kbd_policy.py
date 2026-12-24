#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host ASan+UBSan unit tests for Tb321fuLockKbdPolicy.h (SkyLight Lock-Screen Liquid Glass keyboard + HID keycode map)."""
from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[1]
OSK_DIR = REPO / "tools/tb321fu-osk"

HARNESS_C = r"""
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "Tb321fuLockKbdPolicy.h"

int main(void) {
    Tb321fuLockKbdPolicy p;
    tb_lock_kbd_init(&p);

    // 1. Unlocked desktop with legacy UA lingering -> disable legacy UA, stay out of lock space.
    Tb321fuLockKbdDecision d = tb_lock_kbd_evaluate(&p, false, false, true);
    assert(!d.enter_lock_space && !d.leave_lock_space);
    assert(!d.show_liquid_panel && !d.hide_liquid_panel);
    assert(d.disable_legacy_ua);
    assert(!p.lock_space_active);

    // 2. Screen locks with NO external keyboard -> enter SLSSpace(500) & show Liquid Glass panel!
    d = tb_lock_kbd_evaluate(&p, true, false, false);
    assert(d.enter_lock_space && d.show_liquid_panel);
    assert(!d.leave_lock_space && !d.hide_liquid_panel);
    assert(!d.disable_legacy_ua);
    assert(p.lock_space_active);

    // 3. External keyboard plugged in while locked -> leave lock space & hide Liquid panel.
    d = tb_lock_kbd_evaluate(&p, true, true, false);
    assert(d.leave_lock_space && d.hide_liquid_panel);
    assert(!d.enter_lock_space && !d.show_liquid_panel);
    assert(!p.lock_space_active);

    // 4. External keyboard unplugged while still locked -> re-enter lock space & show Liquid panel!
    d = tb_lock_kbd_evaluate(&p, true, false, false);
    assert(d.enter_lock_space && d.show_liquid_panel);
    assert(p.lock_space_active);

    // 5. Screen unlocks -> immediately leave lock space & hide lock panel for clean desktop!
    d = tb_lock_kbd_evaluate(&p, false, false, false);
    assert(d.leave_lock_space && d.hide_liquid_panel);
    assert(!d.enter_lock_space && !d.show_liquid_panel);
    assert(!p.lock_space_active);

    // 6. Unlocked steady state with external keyboard -> hide panel.
    d = tb_lock_kbd_evaluate(&p, false, true, false);
    assert(d.hide_liquid_panel && !d.enter_lock_space && !d.leave_lock_space);

    // 7. USB HID Keyboard Usage (Page 0x07) mapping verification for K1..K5 keys.
    assert(tb_mac_keycode_to_hid_usage(0) == 0x04u);   // a
    assert(tb_mac_keycode_to_hid_usage(6) == 0x1du);   // z
    assert(tb_mac_keycode_to_hid_usage(18) == 0x1eu);  // 1
    assert(tb_mac_keycode_to_hid_usage(29) == 0x27u);  // 0
    assert(tb_mac_keycode_to_hid_usage(36) == 0x28u);  // Return
    assert(tb_mac_keycode_to_hid_usage(53) == 0x29u);  // Escape
    assert(tb_mac_keycode_to_hid_usage(51) == 0x2au);  // Backspace
    assert(tb_mac_keycode_to_hid_usage(48) == 0x2bu);  // Tab
    assert(tb_mac_keycode_to_hid_usage(49) == 0x2cu);  // Space
    assert(tb_mac_keycode_to_hid_usage(56) == 0xe1u);  // Left Shift
    assert(tb_mac_keycode_to_hid_usage(55) == 0xe3u);  // Left Cmd
    assert(tb_mac_keycode_to_hid_usage(123) == 0x50u); // Left Arrow
    assert(tb_mac_keycode_to_hid_usage(126) == 0x52u); // Up Arrow
    assert(tb_mac_keycode_to_hid_usage(999) == 0u);    // Unknown

    // 7b. CGEventFlags -> USB HID Boot Keyboard modifier bitmap verification.
    assert(tb_mac_flags_to_hid_modifiers(0ULL) == 0x00u);
    assert(tb_mac_flags_to_hid_modifiers(0x00040000ULL) == 0x01u); // Ctrl
    assert(tb_mac_flags_to_hid_modifiers(0x00020000ULL) == 0x02u); // Shift
    assert(tb_mac_flags_to_hid_modifiers(0x00080000ULL) == 0x04u); // Opt
    assert(tb_mac_flags_to_hid_modifiers(0x00100000ULL) == 0x08u); // Cmd
    assert(tb_mac_flags_to_hid_modifiers(0x001E0000ULL) == 0x0Fu); // All 4

    // 8. Null policy safety.
    d = tb_lock_kbd_evaluate(NULL, true, false, false);
    assert(!d.enter_lock_space && !d.show_liquid_panel);

    printf("LOCK_KBD_POLICY_OK\n");
    return 0;
}
"""


class LockKbdPolicyTest(unittest.TestCase):
    def test_asan_ubsan_policy(self) -> None:
        cc = shutil.which("clang") or "/usr/bin/clang"
        env = {k: v for k, v in os.environ.items() if k != "SDKROOT"}
        with tempfile.TemporaryDirectory(prefix="tb321fu-lockkbd-") as td:
            src = Path(td) / "harness.c"
            exe = Path(td) / "harness"
            src.write_text(HARNESS_C, encoding="utf-8")
            subprocess.run(
                [cc, "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                 "-I", str(OSK_DIR), str(src), "-o", str(exe)],
                check=True, env=env,
            )
            res = subprocess.run([str(exe)], check=True, capture_output=True, text=True, env=env)
            self.assertIn("LOCK_KBD_POLICY_OK", res.stdout)


if __name__ == "__main__":
    unittest.main()
