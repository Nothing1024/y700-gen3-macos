#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the status sampler with synthetic counters, without starting AppKit."""

from pathlib import Path
import subprocess
import tempfile
import unittest

STATUS = Path(__file__).resolve().parents[1] / "tools/tb321fu-status"


class StatusSamplingTests(unittest.TestCase):
    def test_memory_only_while_open(self):
        harness = r"""
#define main status_app_main
#define sysctlbyname test_sysctl
#define mach_host_self test_host
#define host_statistics test_cpu
#define host_page_size test_page_size
#define host_statistics64 test_vm
#include "Tb321fuStatus.m"
#undef main

static int cpu, total, page, vm;
host_t test_host(void) { return MACH_PORT_NULL; }
kern_return_t test_cpu(host_t host, host_flavor_t flavor, host_info_t out,
                       mach_msg_type_number_t *count) {
    host_cpu_load_info_t ticks = (host_cpu_load_info_t)out;
    *ticks = (host_cpu_load_info_data_t){0};
    ticks->cpu_ticks[CPU_STATE_USER] = ++cpu;
    ticks->cpu_ticks[CPU_STATE_IDLE] = 3 * cpu;
    return KERN_SUCCESS;
}
int test_sysctl(const char *name, void *out, size_t *len, void *in, size_t size) {
    if (strcmp(name, "hw.memsize")) return -1;
    ++total;
    *(uint64_t *)out = 12ULL << 30;
    return 0;
}
kern_return_t test_page_size(host_t host, vm_size_t *size) {
    ++page;
    *size = 4096;
    return KERN_SUCCESS;
}
kern_return_t test_vm(host_t host, host_flavor_t flavor, host_info64_t out,
                      mach_msg_type_number_t *count) {
    ++vm;
    *(vm_statistics64_t)out = (vm_statistics64_data_t){.active_count = 1 << 18};
    return KERN_SUCCESS;
}
int main(void) {
    @autoreleasepool {
        TbStatusDelegate *d = [TbStatusDelegate new];
        for (int i = 0; i < 4; ++i) {
            d.popoverOpen = (i == 2);
            TbMetrics m = {};
            [d sampleCpuAndMem:&m];
            printf("%d %d %d %d %.0f %.0f %.0f\n", cpu, total, page, vm,
                   m.cpuPct, m.memUsedGiB, m.memTotalGiB);
        }
    }
}
"""
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "sampler"
            subprocess.run([
                "clang", "-fobjc-arc", "-fblocks", "-Wall", "-Werror",
                "-I", str(STATUS), "-x", "objective-c", "-", "-o", str(exe),
                "-framework", "AppKit", "-framework", "QuartzCore",
                "-framework", "ApplicationServices", "-framework", "IOKit",
            ], input=harness, text=True, check=True)
            rows = subprocess.check_output([exe], text=True).splitlines()
        # Cumulative CPU/memsize/page-size/VM calls, CPU %, used/total GiB.
        self.assertEqual(rows, ["1 0 0 0 0 0 0", "2 0 0 0 25 0 0",
                                "3 1 1 1 25 1 12", "4 1 1 1 25 0 0"])


if __name__ == "__main__":
    unittest.main()
