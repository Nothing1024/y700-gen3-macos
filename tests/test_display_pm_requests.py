# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the display API callback and the optional perf row on the host."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def run_host(code):
    with tempfile.TemporaryDirectory() as work:
        exe = Path(work) / "probe"
        subprocess.run(["clang++", "-std=c++17", "-fsanitize=address,undefined",
                        "-fno-sanitize-recover=all", "-x", "c++", "-", "-o", exe],
                       input=code, text=True, check=True)
        return subprocess.check_output([exe], text=True)


class DisplayPowerRequests(unittest.TestCase):
    def test_api_requests(self):
        src = (ROOT / "scripts/build-tb321fu-macos27.py").read_text()
        start = src.index("IOReturn setAPIPowerState(unsigned long ordinal")
        end = src.index("IOReturn getGammaTable(", start)
        output = run_host(r"""
#include <climits>
#include <initializer_list>
#include <cstdint>
#include <cstdio>
#include <cstring>

using IOReturn = int;
constexpr int kIOReturnUnsupported = 1, kIOReturnNotReady = 2;
struct OSObject {};
struct IOService : OSObject {
    virtual int setAPIPowerState(unsigned long, IOService *) = 0;
};
struct OriginalLegacyStateRequest { uint32_t a, b, c, d; uint8_t changed, pad[11]; };
struct Loop {
    template<class F> int runAction(F f, OSObject *o, void *v) {
        return f(o, v, nullptr, nullptr, nullptr);
    }
};
uint32_t native_legacy_api_power_requests[2];
int result, calls, records;
void native_legacy_pm_observed(unsigned stage, int status, unsigned long ordinal) {
    if (stage != 5 || status != result || ordinal != 1) puts("recorder arguments");
    ++records;
}
struct NativeLegacyDisplay : IOService {
    bool logicalPM = true, primary = true, bootMapping = true;
    Loop loop, *work = &loop;
    char body[0x2200] = {};
    Loop *getWorkLoop() { return work; }
    int applyStateRequest(OriginalLegacyStateRequest *r, bool flag) {
        uint32_t words[2];
        memcpy(words, reinterpret_cast<char *>(this) + 0x21d4, sizeof words);
        if (words[0] != 1 || words[1] != 1 || flag || r->a || !r->b || r->c || !r->d || !r->changed)
            puts("on state");
        ++calls;
        return result;
    }
""" + src[start:end] + r"""
};
int main() {
    NativeLegacyDisplay d;
    auto check = [&](unsigned long ordinal, int status, unsigned off, unsigned on, int forwarded) {
        if (d.setAPIPowerState(ordinal, nullptr) != status || calls != forwarded || records != forwarded)
            puts("changed dispatch");
        if (native_legacy_api_power_requests[0] != off || native_legacy_api_power_requests[1] != on)
            printf("wrong count at %u/%u\n", off, on);
    };
    for (bool *gate : {&d.logicalPM, &d.primary, &d.bootMapping}) {
        *gate = false;
        check(0, kIOReturnUnsupported, 0, 0, 0);
        check(1, kIOReturnUnsupported, 0, 0, 0);
        *gate = true;
    }
    check(2, kIOReturnUnsupported, 0, 0, 0);
    check(ULONG_MAX, kIOReturnUnsupported, 0, 0, 0);
    check(0, kIOReturnUnsupported, 1, 0, 0);
    d.work = nullptr;
    check(0, kIOReturnUnsupported, 2, 0, 0);
    check(1, kIOReturnNotReady, 2, 1, 0);
    d.work = &d.loop;
    check(1, 0, 2, 2, 1);
    result = -7;
    check(1, -7, 2, 3, 2);
}
""")
        self.assertEqual(output, "")

    def test_perf_tail(self):
        src = (ROOT / "package/Tb321fuDiagSysctl.cpp").read_text()
        start = src.index("const uint32_t count = __atomic_load_n(&gExtraReporterCount")
        end = src.index("\n}", start)
        output = run_host(r"""
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

using tb321fu_perf_reporter_t = unsigned (*)(char *, size_t);
uint32_t gExtraReporterCount = 0;
tb321fu_perf_reporter_t gExtraReporters[12];
struct Request { bool oldptr; size_t oldlen; };
size_t report(char (&buf)[16384], size_t used, Request *req, const uint32_t (*counts)[2]) {
#define native_legacy_api_power_requests (*counts)
#define SYSCTL_OUT(req, buf, size) (size)
""" + src[start:end] + r"""
}
int main() {
    const uint32_t calls[][2] = {{0, 0}, {UINT32_MAX, UINT32_MAX-1}};
    char buf[16384];
    for (auto &pair : calls) {
        auto row = "TB321FU display-pm: off_req=" + std::to_string(pair[0]) +
                   " on_req=" + std::to_string(pair[1]) + "\n";
        for (size_t cap : {0u, 8191u, 16383u, 16384u, 32768u}) {
            Request req{cap != 0, cap}; // A null oldptr queries the size.
            for (size_t room = 1; room <= row.size()+2; ++room) {
                size_t used = (cap && cap < sizeof buf ? cap : sizeof buf) - room;
                for (bool present : {false, true}) {
                    memset(buf, 'x', used);
                    buf[used] = 0;
                    size_t n = report(buf, used, &req, present ? &pair : nullptr);
                    auto want = std::string(used, 'x') + (present && room > row.size() ? row : "");
                    if (n != want.size()+1 || memcmp(buf, want.c_str(), n)) {
                        printf("cap=%zu room=%zu present=%d\n", cap, room, present);
                        return 0;
                    }
                }
            }
        }
    }
}
""")
        self.assertEqual(output, "")
