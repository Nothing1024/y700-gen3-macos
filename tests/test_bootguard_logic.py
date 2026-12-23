#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests compiling and exercising tools/tb321fu-bootguard/bootguard_health.h."""

from __future__ import annotations

from pathlib import Path
import subprocess
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[1]
HEADER = REPO_ROOT / "tools/tb321fu-bootguard/bootguard_health.h"


class BootguardHealthTests(unittest.TestCase):
    def test_bootguard_health_state_machine(self) -> None:
        self.assertTrue(HEADER.is_file(), f"Missing {HEADER}")
        harness = r"""
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "bootguard_health.h"

int main(void) {
    /* Real kern.tb321fu.perf format captured from TB321FU (plus TB321FU gpu-live). */
    const char *good_perf =
        "TB321FU wifi-power: ready=1 attempts=1 step=18 rails=7\n"
        "TB321FU ath12k: stage=4 start=0 driver=4 err=0 scans=3 bss=59 frames=2028 station=6 dma_kib=48940 fail=0\n"
        "TB321FU dpu-scanout: state=0x80000003 flips=1608 maps=3 fail=0 late=0 max_latch_us=8401 cpu_fb=0 gpu_wait=1540 vblank_irq=(en=1 cnt=1592 emp=0 storm=0 hit=1369)\n"
        "TB321FU dpu-power: ready=1 holds_mmcx=1 boot_khz=325000 cur_khz=325000 opp=2 mmcx_idx=3 mx_idx=3 ddr_floor=1 fc=10779 st=0x1 intr=0xa00 err=0\n"
        "TB321FU gpu-dcvs: lvl=1(231MHz) bw=1 cap=12(903MHz) busy=0% gpu_t=58.8C batt_t=32.5C lpm=0 votes=15 fail=0 tsteps=0 drains=2 ifpc=1(272,gx=3,p=0,fe=0) acd=2/7\n"
        "TB321FU gpu-live: sub=2777 ret=2777 to=0 err=0\n";

    const char *good_tel =
        "{\"build_id\":\"4ff294b7dd06\","
        "\"touch\":{\"stage\":4,\"error\":0,\"frames\":0,\"hid_reports\":0,\"irqs\":0},"
        "\"touch_screen\":{\"ready\":1,\"uuid_on_svc\":1,\"reports\":0,\"downs\":0,\"ups\":0,\"cancels\":0,\"max_fingers\":0,\"errors\":0},"
        "\"gpu\":{\"stage\":3,\"prereq_mask\":511,\"clients_opened\":21,\"clients_closed\":2,\"fence_submitted\":2139,\"fence_retired\":2139}}";

    TbBootguardState st;
    tb_bootguard_init(&st, 10);

    // 1. 9 healthy ticks with same WindowServer PID=192 does not disarm yet.
    for (int i = 0; i < 9; ++i) {
        assert(tb_bootguard_step(&st, 192, 1, good_perf, good_tel) == 0);
        assert(st.consecutive_ok == i + 1);
        assert(st.ws_pid == 192);
    }

    // 2. WindowServer PID respawn mid-streak resets streak to 1 (prevents crash-loop disarm).
    assert(tb_bootguard_step(&st, 205, 1, good_perf, good_tel) == 0);
    assert(st.consecutive_ok == 1);
    assert(st.ws_pid == 205);

    // 3. WindowServer death resets streak to 0.
    assert(tb_bootguard_step(&st, 0, 1, good_perf, good_tel) == 0);
    assert(st.consecutive_ok == 0);
    assert(st.ws_pid == 0);

    // 4. Fail-closed checks: missing any required section must reject!
    assert(tb_bootguard_perf_healthy(good_perf, good_tel) == 1);
    assert(tb_bootguard_perf_healthy("", good_tel) == 0);
    assert(tb_bootguard_perf_healthy(good_perf, "") == 0);

    // Missing gpu-live line must reject (fail-closed).
    const char *missing_gpu_live =
        "TB321FU wifi-power: ready=1\n"
        "TB321FU ath12k: err=0 fail=0\n"
        "TB321FU dpu-scanout: flips=100 fail=0 storm=0\n"
        "TB321FU dpu-power: ready=1 err=0\n"
        "TB321FU gpu-dcvs: fail=0\n";
    assert(tb_bootguard_perf_healthy(missing_gpu_live, good_tel) == 0);

    // GPU live error or timeout blocks disarm.
    const char *bad_gpu_err =
        "TB321FU wifi-power: ready=1\n"
        "TB321FU ath12k: err=0 fail=0\n"
        "TB321FU dpu-scanout: flips=100 fail=0 storm=0\n"
        "TB321FU dpu-power: ready=1 err=0\n"
        "TB321FU gpu-dcvs: fail=0\n"
        "TB321FU gpu-live: sub=10 ret=9 to=0 err=1\n";
    assert(tb_bootguard_perf_healthy(bad_gpu_err, good_tel) == 0);

    const char *bad_gpu_to =
        "TB321FU wifi-power: ready=1\n"
        "TB321FU ath12k: err=0 fail=0\n"
        "TB321FU dpu-scanout: flips=100 fail=0 storm=0\n"
        "TB321FU dpu-power: ready=1 err=0\n"
        "TB321FU gpu-dcvs: fail=0\n"
        "TB321FU gpu-live: sub=10 ret=9 to=1 err=0\n";
    assert(tb_bootguard_perf_healthy(bad_gpu_to, good_tel) == 0);

    // Zero flips or IRQ storm or scanout fail blocks disarm.
    const char *zero_flips =
        "TB321FU wifi-power: ready=1\n"
        "TB321FU ath12k: err=0 fail=0\n"
        "TB321FU dpu-scanout: flips=0 fail=0 storm=0\n"
        "TB321FU dpu-power: ready=1 err=0\n"
        "TB321FU gpu-dcvs: fail=0\n"
        "TB321FU gpu-live: sub=10 ret=10 to=0 err=0\n";
    assert(tb_bootguard_perf_healthy(zero_flips, good_tel) == 0);

    const char *irq_storm =
        "TB321FU wifi-power: ready=1\n"
        "TB321FU ath12k: err=0 fail=0\n"
        "TB321FU dpu-scanout: flips=100 fail=0 storm=1\n"
        "TB321FU dpu-power: ready=1 err=0\n"
        "TB321FU gpu-dcvs: fail=0\n"
        "TB321FU gpu-live: sub=10 ret=10 to=0 err=0\n";
    assert(tb_bootguard_perf_healthy(irq_storm, good_tel) == 0);

    // Wi-Fi error blocks disarm.
    const char *bad_wifi =
        "TB321FU wifi-power: ready=1\n"
        "TB321FU ath12k: err=1 fail=0\n"
        "TB321FU dpu-scanout: flips=100 fail=0 storm=0\n"
        "TB321FU dpu-power: ready=1 err=0\n"
        "TB321FU gpu-dcvs: fail=0\n"
        "TB321FU gpu-live: sub=10 ret=10 to=0 err=0\n";
    assert(tb_bootguard_perf_healthy(bad_wifi, good_tel) == 0);

    // Touch error in telemetry_json blocks disarm.
    const char *bad_touch_tel =
        "{\"touch\":{\"stage\":4,\"error\":1},\"touch_screen\":{\"errors\":0},\"gpu\":{\"stage\":3}}";
    assert(tb_bootguard_perf_healthy(good_perf, bad_touch_tel) == 0);

    const char *bad_screen_tel =
        "{\"touch\":{\"stage\":4,\"error\":0},\"touch_screen\":{\"errors\":2},\"gpu\":{\"stage\":3}}";
    assert(tb_bootguard_perf_healthy(good_perf, bad_screen_tel) == 0);

    // 5. 10 clean consecutive ticks with stable PID=300 triggers disarm (returns 1).
    tb_bootguard_init(&st, 10);
    for (int i = 0; i < 9; ++i) {
        assert(tb_bootguard_step(&st, 300, 1, good_perf, good_tel) == 0);
    }
    assert(tb_bootguard_step(&st, 300, 1, good_perf, good_tel) == 1);
    assert(st.consecutive_ok == 10);
    assert(st.ws_pid == 300);

    // 6. Stale build_id detection.
    assert(tb_bootguard_is_stale("4a986a3", "4a986a3\n") == 0);
    assert(tb_bootguard_is_stale("4a986a3", "deadbeef\n") == 1);
    assert(tb_bootguard_is_stale("unknown", "4a986a3") == 0);
    assert(tb_bootguard_is_stale("4a986a3", "") == 0);

    // 7. Diagd boot-arg gating & constant-time compare.
    char tok[128] = {0};
    assert(tb_bootarg_enabled("vsync=120 autoreset=180", "tb321fu-diagd") == 0);
    assert(tb_bootarg_enabled("vsync=120 tb321fu-diagd=1 autoreset=180", "tb321fu-diagd") == 1);
    assert(tb_bootarg_enabled("tb321fu-diagd=0", "tb321fu-diagd") == 0);
    assert(tb_bootarg_value("a=1 tb321fu-diagd-token=abc123def b=2", "tb321fu-diagd-token", tok, sizeof(tok)) == 1);
    assert(strcmp(tok, "abc123def") == 0);
    assert(tb_consttime_eq("abc123", "abc123") == 1);
    assert(tb_consttime_eq("abc123", "abc124") == 0);
    assert(tb_consttime_eq("abc123", "abc12") == 0);
    puts("PASS");
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "test_bg.c"
            exe = Path(td) / "test_bg"
            src.write_text(harness)
            subprocess.run(
                ["clang", "-Wall", "-Wextra", "-Werror", "-I", str(HEADER.parent), str(src), "-o", str(exe)],
                check=True,
            )
            out = subprocess.check_output([str(exe)], text=True).strip()
            self.assertEqual(out, "PASS")


if __name__ == "__main__":
    unittest.main()
