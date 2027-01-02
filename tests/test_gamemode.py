# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the Game Mode and thermald handlers without Apple frameworks."""
from pathlib import Path
import subprocess
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parents[1] / "tools"


def handlers() -> str:
    game = (TOOLS / "tb321fu-gamemode/tb321fu-gamemode.m").read_text()
    thermal = (TOOLS / "tb321fu-thermald/tb321fu-thermald.m").read_text()

    def body(source, anchor, end="\n}"):
        start = source.index("{", source.index(anchor))
        return source[start:source.index(end, start)] + "\n}\n"

    code = "void syncLowPowerMode()" + body(thermal, "static void syncLowPowerMode(")
    methods = ("enterGameMode", "exitGameMode", "evaluate")
    for name in methods:
        code += f"void {name}()" + body(game, f"- (void){name} {{")
    for name, anchor, arg in (
        ("screensSleep", "NSWorkspaceScreensDidSleepNotification", "n"),
        ("screensWake", "NSWorkspaceScreensDidWakeNotification", "n"),
        ("manualOn", "notify_register_dispatch(kNotifyOn,", "t"),
        ("manualOff", "notify_register_dispatch(kNotifyOff,", "t"),
    ):
        code += f"void {name}(int {arg} = 0)" + body(game, anchor, "\n    }")
    # Keep the real branches and translate just the Objective-C calls to self.
    for name in methods:
        code = code.replace(f"[self {name}]", f"{name}()")
    return code


STUBS = r"""
#include <stdio.h>
#include <string.h>

using IOPMAssertionID = int;
enum { NO = 0, YES = 1, kIOPMNullAssertionID = 0, kIOReturnSuccess = 0 };
struct { bool active, manualOn, asleep, savedOsLpm; int savedLpm, highGpuStreak, pmAssertion; } self;
struct { struct { bool lowPowerModeEnabled; } processInfo; } NSProcessInfo;
int board, gLastLpm, claims, releases;
bool frontmostAppIsFullscreen() { return true; }
int readGpuBusyPct() { return 40; }
int sysctlbyname(const char *key, void *out, size_t *, void *in, size_t) {
    if (strcmp(key, "kern.tb321fu.lpm")) return -1;
    if (in) board = *(int *)in;
    else *(int *)out = board;
    return 0;
}
#define IOPMAssertionCreateWithName(type, level, name, id) (*(id) = ++claims, kIOReturnSuccess)
#define IOPMAssertionRelease(id) (++releases)
#define os_log(...) ((void)0)
const bool gLog = false;
void writeState(bool, bool) {}
void notify_post(const char *) {}
"""

CASES = r"""
void power(bool enabled) {
    NSProcessInfo.processInfo.lowPowerModeEnabled = enabled;
    syncLowPowerMode();
}
void start(bool enabled) {
    self = {};
    claims = releases = 0;
    gLastLpm = -1;
    power(enabled);
}
int failures;
void check(bool ok, const char *name) {
    if (!ok) { puts(name); ++failures; }
}
int main() {
    start(true);
    screensSleep();
    manualOn();
    check(self.manualOn && !self.active && !claims && board, "manual request while asleep");
    screensWake();
    check(self.active && claims == 1 && !board, "manual request resumes on wake");
    screensSleep();
    check(!self.active && releases == 1 && board, "sleep releases assertion and restores LPM");

    start(false);
    evaluate();
    screensSleep();
    screensWake();  // Wake itself evaluates one busy sample.
    check(!claims && !self.active, "pre-sleep sample counted after wake");
    evaluate();
    check(claims == 1 && self.active, "two fresh samples must activate");
    manualOff();

    for (int initial = 0; initial <= 1; ++initial) {
        for (int final = 0; final <= 1; ++final) {
            start(initial);
            manualOn();
            check(self.active && !board && claims == 1, "game must clear LPM on entry");
            if (initial != final) power(final);
            manualOff();
            if (board != final) {
                printf("wrong LPM after OS %d -> %d: board=%d\n", initial, final, board);
                ++failures;
            }
            check(!self.savedLpm && releases == 1, "exit must discard saved LPM and release once");
        }
    }

    start(false);
    board = 1;  // Set by hand: the OS never reports Low Power Mode.
    manualOn();
    check(self.active && !board, "game must clear a hand-set LPM on entry");
    manualOff();
    check(board && !self.savedLpm, "exit must restore a hand-set LPM");
    return failures != 0;
}
"""


class GameModeTests(unittest.TestCase):
    def test_sleep_and_low_power_restoration(self) -> None:
        with tempfile.TemporaryDirectory(prefix="tb321fu-gamemode-") as td:
            src = Path(td) / "game.cpp"
            exe = Path(td) / "game"
            src.write_text(STUBS + handlers() + CASES)
            subprocess.run(
                ["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", str(src), "-o", str(exe)],
                check=True,
            )
            result = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
