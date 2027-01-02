# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the thermal sampler, gauge cache and telemetry_json without XNU."""

import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

PACKAGE = Path(__file__).resolve().parents[1] / "package"


def section(text, first, stop):
    start = text.index(first)
    return text[start:text.index(stop, start)]


def harness():
    thermal = (PACKAGE / "PadThermal.cpp").read_text()
    battery = (PACKAGE / "Tb321fuBattery.cpp").read_text()
    diag = (PACKAGE / "Tb321fuDiagSysctl.cpp").read_text()
    # Supply zeroed storage for the other subsystems' weak counters.
    counters = re.findall(r"^extern (volatile (?:uint32_t|int32_t|int) \w+(?:\[\d+\])*) __attribute__", diag, re.M)
    return "\n".join([
        r"""
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include "PadThermal.h"
#include "Tb321fuBatteryGet.h"
#include "Tb321fuPowerProto.h"
using Window = uint32_t[PAD_THERMAL_MAX_SENSORS];
unsigned reads, processor_avail_count = 8;
uint32_t rd(const Window &w, unsigned off) {
    ++reads;
    return w[(off - PAD_THERMAL_TM_STATUS) / 4];
}
uint64_t clockNs = 1000000000;
uint64_t mach_absolute_time() { return clockNs; }
void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
void triggerCriticalHalt(const char *, int32_t) { assert(false); }
bool guard = true, held, linked = true;
void IOSimpleLockLock(bool) { assert(!held); held = true; }
void IOSimpleLockUnlock(bool) { assert(held); held = false; }
unsigned generation, verifiedRound;
tb321fupower::TbChargeLimitState chgLimit;
uint32_t native_adreno_publish_stats(uint32_t *) { return 0; }
bool native_adreno_fences(uint32_t *, uint32_t *) { return true; }
int32_t tb321fu_sensors_get_lux_mlux() { return -1; }
int emit(const char *json, size_t size) {
    assert(!held && strlen(json) + 1 == size && size <= 2048);
    puts(json);
    return 0;
}
#define SYSCTL_HANDLER_ARGS (void *oidp, void *arg1, int arg2)
#define SYSCTL_OUT(req, buf, size) emit(buf, size)
#define TB321FU_BUILD_ID "0123456789ab-dirty"
""",
        *[c + ";" for c in counters],
        section(diag, 'extern volatile uint32_t tb321fu_pac_probe_seen_mask',
                'void tb321fu_set_autoreset_deadline').replace('extern ', ''),
        section(thermal, 'extern "C" {', 'int reboot_kernel') + '}',
        section(thermal, 'Window gTm', 'volatile uint32_t gStarted'),
        section(thermal, 'volatile uint8_t gBusy', 'thread_call_t gHaltCall'),
        section(thermal, 'constexpr int32_t kCriticalDieMc', 'void criticalHaltCb'),
        section(thermal, 'extern "C" void tb321fu_thermal_sample', 'extern "C" void tb321fu_thermal_start'),
        section(battery, 'extern "C" volatile int32_t tb321fu_battery_temp_mc', 'unsigned mode;') + '}',
        section(battery, 'extern "C" uint32_t tb321fu_battery_get_charge_limit',
                'extern "C" unsigned tb321fu_battery_perf_report'),
        section(diag, 'static char gLastControl', 'static tb321fu_perf_reporter_t'),
        """
void completeRound(Tb321fuBatteryReading reading) {
    unsigned epoch = generation, consecutive = 0;
    do {
""",
        section(battery, 'const int percent=tb321fu_battery_percent', 'const tb321fupower::TbChgAction'),
        """
        IOSimpleLockUnlock(guard);
    } while (false);
}
void snapshot() {
    unsigned before = reads, n = tb321fu_thermal_samples;
    assert(sysctl_tb321fu_telemetry(nullptr, nullptr, 0) == 0);
    assert(reads == before && n == tb321fu_thermal_samples);
}
int main() {
    memset(gLastControl, 'x', sizeof(gLastControl) - 1);
    snapshot();
    tb321fu_thermal_stage = 1;
    for (auto &row : gTm) for (auto &v : row) v = 440; // repeated, VALID clear
    tb321fu_thermal_sample();
    assert(reads == 3 * 44 && tb321fu_thermal_now[PAD_TG_GPU] == 44000);
    Tb321fuBatteryReading r = {{1, 1, 9700, 4462000, 1, 3310}, 0x3f};
    completeRound(r);
    snapshot();

    clockNs += 10000000000ULL;
    gTm[2][1] = PAD_THERMAL_STATUS_VALID | 601;
    gTm[2][2] = 601; // tied fallback must not clear hardware confirmation
    tb321fu_thermal_sample();
    r.valid &= ~(1u << TbTemperature);
    r.values[TbTemperature] = 0;
    completeRound(r);
    clockNs += 137000000;
    snapshot();

    gTm[2][2] = 610; // a hotter fallback now wins the same group
    tb321fu_thermal_sample();
    r.valid |= 1u << TbTemperature;
    completeRound(r); // real zero is valid
    snapshot();
    gBusy = 1;
    snapshot(); // no complete sweep available
}
"""])


class TemperatureTelemetryTests(unittest.TestCase):
    def test_temperature_sources(self):
        env = {k: v for k, v in os.environ.items() if k != "SDKROOT"}
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "temperatures"
            subprocess.run(["clang++", "-std=c++17", "-O1", "-Wall", "-Wextra", "-Werror",
                            "-Wno-pointer-bool-conversion", "-fsanitize=address,undefined",
                            "-fno-sanitize-recover=all",
                            "-I", str(PACKAGE), "-x", "c++", "-", "-o", str(exe)],
                           input=harness(), text=True, check=True, timeout=30, env=env)
            rows = subprocess.check_output([exe], text=True, timeout=5, env=env).splitlines()

        empty, fallback, retained, zero, busy = map(json.loads, rows)
        self.assertNotIn("tsens", empty)
        self.assertNotIn("pack", empty)
        for row in (fallback, retained, zero, busy):
            self.assertEqual({k: v for k, v in row.items() if k not in ("tsens", "pack")}, empty)
        self.assertEqual(fallback.keys() - empty.keys(), {"tsens", "pack"})
        self.assertEqual(fallback["pack"]["temp_ok"], 1)
        self.assertEqual(fallback["tsens"]["hw_max_mask"], 0)
        self.assertEqual(fallback["tsens"]["now_mc"], [44000] * 8)
        self.assertEqual(retained["tsens"]["hw_max_mask"], 1 << 5)
        self.assertEqual(retained["tsens"]["now_mc"][5], 60100)
        self.assertEqual(retained["tsens"]["age_ms"], 137)
        self.assertEqual(retained["tsens"]["n"], 2)
        self.assertEqual(retained["pack"], dict(round=2, linked=1, age_ms=137, temp_ok=0,
                                                cache_mc=33100, cache_age_ms=10137))
        self.assertEqual(zero["tsens"]["now_mc"][5], 61000)
        self.assertEqual(zero["tsens"]["hw_max_mask"], 0)
        self.assertEqual(zero["pack"]["temp_ok"], 1)
        self.assertEqual(zero["pack"]["cache_mc"], 0)
        self.assertEqual(zero["pack"]["cache_age_ms"], 0)
        self.assertNotIn("tsens", busy)
        self.assertEqual(busy["pack"], zero["pack"])


if __name__ == "__main__":
    unittest.main()
