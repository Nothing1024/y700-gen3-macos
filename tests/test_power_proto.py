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
#include "Tb321fuPowerProto.h"

using namespace tb321fupower;

int main() {
    // 1. PMK8550 Read-Only RTC dual-read & wall offset math
    assert(rtcDualReadStable(1000, 1000));
    assert(rtcDualReadStable(1000, 1001));
    assert(!rtcDualReadStable(1000, 1002));

    int64_t off = 0;
    uint64_t wall = 0;
    const uint64_t target = 1798000000ULL;  // valid 2026 Unix time
    assert(rtcComputeOffset(50000, target, &off));
    assert(rtcComputeWall(50000, off, &wall) && wall == target);
    assert(rtcComputeWall(50060, off, &wall) && wall == target + 60);
    // Reject out-of-range Unix epoch and extreme INT64_MAX overflow (must not trigger UBSan!)
    assert(!rtcComputeOffset(50000, 1000ULL, &off));
    assert(!rtcComputeWall(50000, 0, &wall));
    assert(!rtcComputeWall(50000, INT64_MAX, &wall));
    assert(!rtcComputeWall(50000, INT64_MIN, &wall));

    // 2. 80% Charge Limit hysteresis, CHLS 55..100 parity, and Plan/Commit ACK contract
    TbChargeLimitState chg;
    assert(tbChargeLimitValidPct(0));
    assert(tbChargeLimitValidPct(55));
    assert(tbChargeLimitValidPct(80));
    assert(!tbChargeLimitValidPct(54));
    assert(!tbChargeLimitValidPct(101));

    tbChargeLimitSet(chg, 80);
    // Plan without Commit must NOT mutate paused state (simulates ADSP send failure)
    assert(tbChargeLimitPlan(chg, true, true, 80) == TB_CHG_PAUSE && !chg.paused);
    tbChargeLimitCommit(chg, TB_CHG_PAUSE);
    assert(chg.paused && chg.pauseCount == 1);
    tbChargeLimitCommit(chg, TB_CHG_RESUME);
    assert(!chg.paused);
    chg.pauseCount = 0; chg.resumeCount = 0;
    assert(tbChargeLimitEval(chg, true, true, 79) == TB_CHG_NONE);
    assert(tbChargeLimitEval(chg, true, true, 80) == TB_CHG_PAUSE);
    assert(chg.paused && chg.pauseCount == 1);
    // Inside hysteresis band (76..79): stay paused
    assert(tbChargeLimitEval(chg, true, true, 77) == TB_CHG_NONE);
    assert(chg.paused);
    // Drops to <= 75 (80 - 5): resume
    assert(tbChargeLimitEval(chg, true, true, 75) == TB_CHG_RESUME);
    assert(!chg.paused && chg.resumeCount == 1);
    // Unplug while paused -> safety resume
    assert(tbChargeLimitEval(chg, true, true, 82) == TB_CHG_PAUSE);
    assert(tbChargeLimitEval(chg, true, false, 82) == TB_CHG_RESUME);
    assert(!chg.paused);
    // Disable while paused -> safety resume
    assert(tbChargeLimitEval(chg, true, true, 85) == TB_CHG_PAUSE);
    tbChargeLimitSet(chg, 100);
    assert(chg.limitPct == 0);
    assert(tbChargeLimitEval(chg, true, true, 85) == TB_CHG_RESUME);

    // 3. Display Sleep & s2idle state machine
    TbSleepState slp;
    assert(slp.phase == TB_SLEEP_AWAKE);
    assert(!tbSleepEnterS2Idle(slp));  // cannot enter s2idle before display off
    assert(tbSleepEnterDisplayOff(slp, 1400));
    assert(slp.phase == TB_SLEEP_DISPLAY_OFF && !tbSleepEnterDisplayOff(slp, 0));
    assert(tbSleepEnterS2Idle(slp) && slp.phase == TB_SLEEP_S2IDLE);
    uint32_t restoreBl = 0;
    assert(tbSleepWake(slp, &restoreBl) && restoreBl == 1400 && slp.phase == TB_SLEEP_AWAKE);
    assert(!tbSleepWake(slp, &restoreBl));

    // 4. UFS 4.0 Auto-Hibern8 AHIT encoder
    assert(tbUfsEncodeAhitMs(0) == 0u);
    assert(tbUfsEncodeAhitMs(150) == ((3u << 10) | 150u));
    assert(tbUfsEncodeAhitMs(2000) == ((4u << 10) | 200u));

    printf("PASS: all Tb321fuPowerProto tests passed under ASan+UBSan\n");
    return 0;
}
"""


class PowerProtoTests(unittest.TestCase):
    def test_power_rtc_charge_sleep_ahit_asan_ubsan(self) -> None:
        with tempfile.TemporaryDirectory(prefix="tb321fu-power-test-") as td:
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
            self.assertIn("PASS: all Tb321fuPowerProto tests passed", res.stdout)


if __name__ == "__main__":
    unittest.main()
