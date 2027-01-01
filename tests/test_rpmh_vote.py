# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check busy TCS rejection with the board's vote table and a mock RSC."""
from pathlib import Path
import subprocess
import tempfile
import unittest

PACKAGE = Path(__file__).resolve().parents[1] / "package"


def vote_code():
    source = (PACKAGE / "PadRpmhVote.cpp").read_text()

    def part(start, end):
        pos = source.index(start)
        return source[pos:source.index(end, pos)]

    # Keep the merge functions and the send path up to command construction.
    return (part("namespace {", "IOSimpleLock *gTableLock") +
            part("TrackedRes gTracked[", "IOLock *gDbLock") +
            part("uint32_t gSendStats[", "static inline void wr32") +
            part("static uint32_t mergeBcmLocked", 'extern "C" bool opd2404_rpmh_lookup') +
            part('extern "C" bool opd2404_rpmh_send', "    QcomRpmhWrite ops[") +
            "    return true;\n}\n")


STUBS = r"""
#include <cstdio>
#include "PadRpmhVote.h"
using IOInterruptState = int;
constexpr bool gTableLock = true;
void ensureLocks() {}
int IOSimpleLockLockDisableInterrupt(bool) { return 0; }
void IOSimpleLockUnlockEnableInterrupt(bool, int) {}
enum class PadPlatformResource { Rpmh };
struct PadPlatformGuard {
    explicit PadPlatformGuard(PadPlatformResource) {}
    explicit operator bool() const { return true; }
};
uint32_t regs[0x10000 / 4];
uint32_t *ensureRsc() { return regs; }
struct QcomRscLayout { uint32_t tcs_stride, status; };
QcomRscLayout qcom_rsc_layout(uint32_t) { return {0x100, 0x14}; }
"""

CASES = r"""
#define CHECK(expr) do { if (!(expr)) { puts(#expr); return 1; } } while (0)
int main() {
    const auto layout = qcom_rsc_layout(0);
    auto &status = regs[(kRscTcsOff + kOwnedTcs * layout.tcs_stride + layout.status) / 4];
    const unsigned dpu = OPD2404_RPMH_CLIENT_DPU, peer = OPD2404_RPMH_CLIENT_IRIS;
    const uint32_t rail = 0x30000, high = 2, off = 0;

    // A rejected increase must not raise another client's next vote.
    CHECK(!opd2404_rpmh_send(dpu, &rail, &high, 1));
    CHECK(opd2404_rpmh_merge_write(peer, rail, 1) == 1);

    // A rejected withdrawal must not remove the last accepted vote either.
    status = 1;
    CHECK(opd2404_rpmh_send(dpu, &rail, &high, 1));
    status = 0;
    CHECK(!opd2404_rpmh_send(dpu, &rail, &off, 1));
    CHECK(opd2404_rpmh_merge_write(peer, rail, 1) == high);
    CHECK(gSendStats[2] == 2);
}
"""


class RpmhVoteTests(unittest.TestCase):
    def test_busy_tcs_preserves_peer_votes(self):
        with tempfile.TemporaryDirectory(prefix="tb321fu-vote-") as td:
            exe = Path(td) / "vote"
            subprocess.run(
                ["clang++", "-std=c++17", "-I", str(PACKAGE), "-x", "c++", "-", "-o", str(exe)],
                input=STUBS + vote_code() + CASES, text=True, check=True,
            )
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
