# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Test the perf tail and selected mode with host fixtures only."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def run_host(code):
    with tempfile.TemporaryDirectory() as work:
        exe = Path(work) / "probe"
        subprocess.run(["c++", "-std=c++17", "-x", "c++", "-", "-o", exe,
                        "-I", ROOT / "tools/tb321fu-bootguard"],
                       input=code, text=True, check=True)
        return subprocess.check_output([exe], text=True)


class DisplayDiagnostics(unittest.TestCase):
    def test_perf_tail(self):
        src = (ROOT / "package/Tb321fuDiagSysctl.cpp").read_text()
        start = src.index("const uint32_t count = __atomic_load_n(&gExtraReporterCount")
        end = src.index("\n}", start)
        output = run_host(r"""
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include "bootguard_health.h"

using tb321fu_perf_reporter_t = unsigned (*)(char *, size_t);
constexpr char live[] = "TB321FU gpu-live: sub=7 ret=7 to=0\n"; // Missing err= must stay missing.
uint32_t gExtraReporterCount = 1;
tb321fu_perf_reporter_t gExtraReporters[] = {
    [](char *buf, size_t) -> unsigned { memcpy(buf, live, sizeof live); return sizeof live - 1; }
};
struct Request { bool oldptr; size_t oldlen; };
size_t report(char (&buf)[16384], size_t used, Request *req,
              const uint32_t (*formats)[10], const uint64_t *nt01_hw_split_gpu) {
#define native_legacy_formats (*formats)
#define SYSCTL_OUT(req, buf, size) (size)
""" + src[start:end] + r"""
}
int main() {
    const uint32_t f[10] = {1,2,3,4,5,6,7,8,UINT32_MAX,UINT32_MAX};
    const uint64_t jobs[] = {UINT64_MAX,1,2,UINT64_MAX-1,4,5}, zero[6] = {};
    const std::string copy = "TB321FU dpu-copy: cpu8=4294967295 cpu_half=4294967295\n";
    const std::string timed = "TB321FU adreno-timed: server_vm=18446744073709551615 other_vm=18446744073709551614\n";
    char buf[16384];
    Request read{true, 8191};
    const auto n = report(buf, 0, &read, &f, jobs);
    const auto both = live + copy + timed;
    long err;
    if (n != both.size() + 1 || memcmp(buf, both.c_str(), n)) {
        puts("reporter prefix or rows");
        return 0;
    }
    if (tb_parse_kv_after(buf, "TB321FU gpu-live:", "err=", &err)) puts("spurious err");

    gExtraReporterCount = 0;
    auto check = [&](size_t cap, size_t room, auto formats, auto split, std::string rows) {
        Request request{cap != 0, cap}; // A zero cap models a size query.
        const size_t base = (cap && cap < sizeof buf ? cap : sizeof buf) - room;
        memset(buf, 'x', sizeof buf);
        buf[base] = 0;
        const size_t sent = report(buf, base, &request, formats, split);
        const auto want = std::string(base, 'x') + rows;
        if (sent != want.size() + 1 || memcmp(buf, want.c_str(), sent))
            printf("length, bytes or NUL at cap=%zu room=%zu\n", cap, room);
    };
    check(8191, 200, nullptr, nullptr, "");
    check(8191, 200, &f, nullptr, copy);
    check(8191, 200, nullptr, jobs, timed);
    const uint32_t small[10] = {0,0,0,0,0,0,0,0,17,23};
    check(8191, 200, &small, nullptr, "TB321FU dpu-copy: cpu8=17 cpu_half=23\n");
    const std::string shorter = "TB321FU adreno-timed: server_vm=0 other_vm=0\n";
    check(8191, shorter.size() + 1, &f, zero, shorter);
    for (size_t cap : {0u, 8191u, 16383u, 16384u, 32768u}) {
        for (size_t room = 1; room <= copy.size() + timed.size() + 1; ++room) {
            std::string rows;
            if (room > copy.size()) rows += copy;
            if (room > copy.size() + timed.size()) rows += timed;
            check(cap, room, &f, jobs, rows);
        }
    }
}
""")
        self.assertEqual(output, "")

    def test_active_mode_with_identical_backing(self):
        src = (ROOT / "tools/tb321fu-rotated/tb321fu-rotated.m").read_text()
        start = src.index("CFRelease(modes);", src.index("if (doProbe)"))
        start = src.index("}", start) + 1
        probe = src[start:src.rindex("}", start, src.index("return gMp.ready", start))]
        output = run_host(r"""
#include <cstdio>
struct Mode { size_t w, h; double hz; };
using CGDisplayModeRef = const Mode *;
#define CGDisplayCopyDisplayMode(d) chosen
#define CGDisplayModeGetWidth(m) ((m)->w)
#define CGDisplayModeGetHeight(m) ((m)->h)
#define CGDisplayModeGetPixelWidth(m) size_t(2560)
#define CGDisplayModeGetPixelHeight(m) size_t(1600)
#define CGDisplayModeGetRefreshRate(m) ((m)->hz)
#define CGDisplayModeRelease(m) ++released
void show(CGDisplayModeRef chosen) {
    int released = 0;
""" + probe + r"""
    if (released != (chosen != nullptr)) puts("wrong release count");
}
int main() {
    Mode hidpi{1280,800,120}, native{2560,1600,0};
    show(&hidpi);
    show(&native);
    show(nullptr);
}
""")
        self.assertEqual(output, "current_mode=1280x800 backing_px=2560x1600 mode_hz=120.000\n"
                                 "current_mode=2560x1600 backing_px=2560x1600 mode_hz=0.000\n"
                                 "current_mode=unavailable\n")
