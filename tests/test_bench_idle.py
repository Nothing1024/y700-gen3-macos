#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests running `tb321fu-bench --suite idle` against faked interrupt counters."""

from __future__ import annotations

import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[1]
SRC = REPO_ROOT / "tools/tb321fu-bench/tb321fu-bench.mm"

# Only the counter read, the clock and sleep() are replaced; main() and the JSON path are the real ones.
HARNESS = r"""
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <unistd.h>

/* Five locked-idle windows recorded on TB321FU (26C5035r): ns, timer and IPI deltas. */
static const uint64_t kNs[] = {10002984000, 10005849000, 10005726000, 10007969000, 10009251000};
static const uint64_t kTimer[] = {5984, 5201, 5654, 5815, 5533};
static const uint64_t kIpi[] = {14218, 11016, 14144, 15488, 11204};
static uint64_t gNow = 1000000000, gTimer = 700000, gIpi = 900000;
static int gWindow = 0;

static unsigned fakeSleep(unsigned sec) {
    fprintf(stderr, "sleep %u\n", sec);
    if (sec == 10) {
        gNow += kNs[gWindow];
        gTimer += kTimer[gWindow];
        gIpi += kIpi[gWindow++];
    } else {
        gNow += sec * 1000000000ull;
        gTimer += 9999;  /* activity while settling must not be counted */
    }
    return 0;
}

static kern_return_t fakeInfo(natural_t *ncpu, processor_info_array_t *info, mach_msg_type_number_t *n) {
    if (getenv("FAKE_REFUSE")) return KERN_FAILURE;
    *ncpu = 8;
    *n = 8 * PROCESSOR_CPU_STAT64_COUNT;
    vm_address_t mem = 0;
    if (vm_allocate(mach_task_self(), &mem, *n * sizeof(integer_t), VM_FLAGS_ANYWHERE)) abort();
    auto *cpu = reinterpret_cast<processor_cpu_stat64_data_t *>(mem);
    for (int i = 0; i < 7; ++i) { cpu[i].timer_cnt = gTimer / 8; cpu[i].ipi_cnt = gIpi / 8; }
    cpu[7].timer_cnt = gTimer - 7 * (gTimer / 8);
    cpu[7].ipi_cnt = gIpi - 7 * (gIpi / 8);
    *info = reinterpret_cast<processor_info_array_t>(mem);
    return KERN_SUCCESS;
}

#define sleep(s) fakeSleep(s)
#define mach_absolute_time() gNow
#define mach_timebase_info(t) (*(t) = {1, 1})
#define host_processor_info(host, flavor, ncpu, info, n) fakeInfo(ncpu, info, n)
#include "tb321fu-bench.mm"
"""


class BenchIdleTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        harness = Path(cls.tmp.name) / "harness.mm"
        cls.exe = Path(cls.tmp.name) / "bench"
        harness.write_text(HARNESS)
        subprocess.run(
            ["clang++", "-std=c++17", "-fobjc-arc", "-I", str(SRC.parent), str(harness), "-o", str(cls.exe),
             "-framework", "Foundation", "-framework", "Metal", "-lz"],
            check=True,
        )

    def run_idle(self, exit_code: int = 0, **env: str) -> tuple[dict, str]:
        out = Path(self.tmp.name) / "report.json"
        res = subprocess.run(
            [str(self.exe), "--suite", "idle", "--json", str(out)],
            env={**os.environ, **env}, capture_output=True, text=True,
        )
        self.assertEqual(res.returncode, exit_code, res.stderr)
        return json.loads(out.read_text()), res.stderr

    def test_rates_use_measured_interval_and_all_cpus(self) -> None:
        report, err = self.run_idle()
        self.assertEqual([int(s) for s in err.replace("sleep", "").split()], [5, 10, 10, 10, 10, 10])
        idle = report["idle"]
        self.assertAlmostEqual(idle["timer_per_s_median"], 565.08, places=2)
        self.assertAlmostEqual(idle["ipi_per_s_median"], 1413.59, places=2)
        self.assertEqual(
            [round(w["timer_per_s"], 2) for w in idle["windows"]], [598.22, 519.80, 565.08, 581.04, 552.79])
        self.assertAlmostEqual(idle["windows"][0]["interval_s"], 10.002984, places=6)
        self.assertGreater(idle["uptime_s"], 0)
        self.assertIn("build_id", report["env"])

    def test_refused_read_fails_and_is_missing_not_zero(self) -> None:
        report, err = self.run_idle(exit_code=1, FAKE_REFUSE="1")
        self.assertNotIn("idle", report)
        self.assertIn("Interrupt counters unavailable", err)


if __name__ == "__main__":
    unittest.main()
