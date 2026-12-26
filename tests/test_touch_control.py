# SPDX-License-Identifier: BSD-2-Clause-Patent
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HELPER = ROOT / "tools" / "tb321fu-touch-control" / "tb321fu-touch-control.m"

HARNESS = r"""
#include <assert.h>
#include <stdio.h>
#include <string.h>

static int mode = 1, writes, reads, queueReads;
static const char *pending = "1 10 0";  // Four-finger tap just selected Trackpad.
static int sysctlbyname(const char *node, void *out, size_t *len, const void *in, size_t size) {
    if (!strcmp(node, "kern.tb321fu.touch_action")) {
        assert(!in && !size && *len > strlen(pending));
        ++queueReads;
        *len = strlen(pending) + 1;
        memcpy(out, pending, *len);
        pending = "0 0 0";
    } else {
        assert(!strcmp(node, "kern.tb321fu.touch_mode"));
        if (in) {
            assert(size == sizeof(mode) && !out && !len);
            mode = *static_cast<const int *>(in);
            ++writes;
        } else {
            assert(!size && *len == sizeof(mode));
            ++reads;
            if (mode < 0) return -1;
            memcpy(out, &mode, sizeof(mode));
        }
    }
    return 0;
}

static struct { bool asleep; } self;
#define gLog false
#define os_log(...) ((void)0)
#include "poll.inc"

int main() {
    assert(writeTouchMode(0));  // Manual Direct before the next drain.
    pollActions();
    assert(writes == 1 && mode == 0);
    mode = 1;  // Matching Trackpad.
    pending = "2 10 0";
    pollActions();
    mode = -1;  // A failed read must preserve the queued indication.
    pending = "3 10 0";
    pollActions();
    reads = 0;
    pending = "4 11 0";
    pollActions();
    assert(!reads && writes == 1 && queueReads == 8);  // One item and one empty read per poll.
}
"""


class TouchControlTests(unittest.TestCase):
    def test_manual_direct_before_queued_trackpad_hud(self):
        # Compile the real poll loop without AppKit. Capture the action sent to the HUD.
        src = HELPER.read_text(encoding="utf-8")

        def block(start):
            pos = src.index(start)
            return src[pos:src.index("\n}", pos) + 2]

        actions = block("enum {") + ";"
        write = block("static bool writeTouchMode(")
        poll = block("- (void)pollActions {")
        poll = poll.replace("- (void)pollActions", "static void pollActions()")
        poll = poll.replace("[self dispatchAction:act arg:arg]", r'printf("%u\n", act)')
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            (root / "poll.inc").write_text("\n".join([actions, write, poll]))
            (root / "test.cpp").write_text(HARNESS)
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "test.cpp", "-o", "test"], cwd=root, check=True)
            sent = subprocess.check_output([str(root / "test")], cwd=root, text=True)
        # Direct, matching Trackpad, fallback Trackpad, keyboard.
        self.assertEqual(sent.splitlines(), ["9", "10", "10", "11"])


if __name__ == "__main__":
    unittest.main()
