#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host ASan+UBSan unit tests for Tb321fuSensorsProto.h and stage-tb321fu-sensor-reg.py."""
from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[1]
PKG_DIR = REPO / "package"
STAGE_SCRIPT = REPO / "scripts/stage-tb321fu-sensor-reg.py"

HARNESS_CPP = r"""
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "Tb321fuSensorsProto.h"

using namespace tb321fusens;

static uint32_t f2u(float f) {
    uint32_t u = 0;
    memcpy(&u, &f, sizeof(u));
    return u;
}

int main(void) {
    // 1. ieee754ToMilli exactness & edge cases
    assert(ieee754ToMilli(f2u(0.0f)) == 0);
    assert(ieee754ToMilli(f2u(-0.0f)) == 0);
    assert(ieee754ToMilli(f2u(1.0f)) == 1000);
    assert(ieee754ToMilli(f2u(250.5f)) == 250500);
    assert(ieee754ToMilli(f2u(-9.80665f)) == -9807);
    assert(ieee754ToMilli(f2u(0.001f)) == 1);
    assert(ieee754ToMilli(0x7fc00000u) == 0); // NaN -> 0
    assert(ieee754ToMilli(0x7f800000u) == 0); // +Inf -> 0
    assert(ieee754ToMilli(0xff800000u) == 0); // -Inf -> 0
    assert(ieee754ToMilli(f2u(1e20f)) == 2000000000);
    assert(ieee754ToMilli(f2u(-1e20f)) == -2000000000);
    assert(ieee754ToMilli(0x00000001u) == 0); // tiny subnormal -> 0

    // 2. decodeSuidMsg fixed64 + varint encodings
    {
        uint8_t buf[32]{};
        PbWriter w{buf, 0, sizeof(buf), false};
        w.putVarint((1u << 3) | 1u); w.putFixed64(0x1122334455667788ULL);
        w.putVarint((2u << 3) | 1u); w.putFixed64(0x99aabbccddeeff00ULL);
        assert(!w.err);
        uint64_t lo = 0, hi = 0;
        assert(decodeSuidMsg(buf, w.pos, lo, hi));
        assert(lo == 0x1122334455667788ULL && hi == 0x99aabbccddeeff00ULL);
    }
    {
        uint8_t buf[32]{};
        PbWriter w{buf, 0, sizeof(buf), false};
        w.putVarint((1u << 3) | 0u); w.putVarint(42ULL);
        w.putVarint((2u << 3) | 0u); w.putVarint(99ULL);
        uint64_t lo = 0, hi = 0;
        assert(decodeSuidMsg(buf, w.pos, lo, hi));
        assert(lo == 42ULL && hi == 99ULL);
    }

    // 3. decodeStdSensorSample: unpacked (stk3a5x ALS: lux=312.5, raw=420)
    {
        uint8_t buf[64]{};
        PbWriter w{buf, 0, sizeof(buf), false};
        w.putVarint((1u << 3) | 5u); w.putFixed32(f2u(312.5f));
        w.putVarint((1u << 3) | 5u); w.putFixed32(f2u(420.0f));
        w.putVarint((2u << 3) | 0u); w.putVarint(3u); // ACCURACY_HIGH
        assert(!w.err);
        StdSensorSample s{};
        assert(decodeStdSensorSample(buf, w.pos, s));
        assert(s.count == 2u);
        assert(s.valMilli[0] == 312500);
        assert(s.valMilli[1] == 420000);
        assert(s.rawBits[0] == f2u(312.5f));
        assert(s.status == 3u);
    }

    // 4. decodeStdSensorSample: packed repeated float (IMU 3-axis accel)
    {
        uint8_t floats[12]{};
        put32(floats + 0, f2u(0.125f));
        put32(floats + 4, f2u(-0.250f));
        put32(floats + 8, f2u(9.810f));
        uint8_t buf[64]{};
        PbWriter w{buf, 0, sizeof(buf), false};
        w.putBytes(1u, floats, sizeof(floats));
        w.putVarint((2u << 3) | 0u); w.putVarint(2u);
        StdSensorSample s{};
        assert(decodeStdSensorSample(buf, w.pos, s));
        assert(s.count == 3u);
        assert(s.valMilli[0] == 125);
        assert(s.valMilli[1] == -250);
        assert(s.valMilli[2] == 9810);
        assert(s.status == 2u);
    }

    // 5. Truncated / malformed protobuf must fail cleanly without OOB read
    {
        const uint8_t bad1[] = { 0x0a, 0x20, 0x01, 0x02 }; // length exceeds buffer
        const uint8_t bad2[] = { 0x0d, 0x01, 0x02 };       // truncated fixed32
        const uint8_t bad3[] = { 0x0f };                   // invalid wire type 7
        StdSensorSample s{};
        assert(!decodeStdSensorSample(bad1, sizeof(bad1), s));
        assert(!decodeStdSensorSample(bad2, sizeof(bad2), s));
        assert(!decodeStdSensorSample(bad3, sizeof(bad3), s));
        uint64_t lo = 0, hi = 0;
        assert(!decodeSuidMsg(bad1, sizeof(bad1), lo, hi));
    }

    // 6. alsShouldPublish adaptive delta & 1s periodic refresh
    assert(alsShouldPublish(10000, -1, 100, 0));           // first sample always publishes
    assert(!alsShouldPublish(10200, 10000, 500, 100));     // < 500 mlux jitter suppressed
    assert(alsShouldPublish(10500, 10000, 500, 100));      // >= 500 mlux publishes
    assert(alsShouldPublish(10100, 10000, 1100, 100));     // >= 1000ms refreshes
    assert(!alsShouldPublish(101000, 100000, 500, 100));   // 1% change < 2% thresh suppressed
    assert(alsShouldPublish(102500, 100000, 500, 100));    // 2.5% change >= 2% thresh publishes

    printf("SENSORS_PROTO_OK\n");
    return 0;
}
"""


class SensorsProtoTest(unittest.TestCase):
    def test_asan_ubsan_proto(self) -> None:
        cxx = shutil.which("clang++") or "/usr/bin/clang++"
        env = {k: v for k, v in os.environ.items() if k != "SDKROOT"}
        with tempfile.TemporaryDirectory(prefix="tb321fu-sens-") as td:
            src = Path(td) / "harness.cpp"
            exe = Path(td) / "harness"
            src.write_text(HARNESS_CPP, encoding="utf-8")
            subprocess.run(
                [cxx, "-std=c++17", "-O1", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                 "-I", str(PKG_DIR), str(src), "-o", str(exe)],
                check=True, env=env,
            )
            res = subprocess.run([str(exe)], check=True, capture_output=True, text=True, env=env)
            self.assertIn("SENSORS_PROTO_OK", res.stdout)

    def test_stage_sensor_reg_fallback_and_sorting(self) -> None:
        with tempfile.TemporaryDirectory(prefix="tb321fu-regstage-") as td:
            td_path = Path(td)
            # 1. Missing vendor dir -> clean empty fallback header (open-source safe)
            empty_out = td_path / "empty.h"
            subprocess.run(
                [sys.executable, str(STAGE_SCRIPT),
                 "--vendor-dir", str(td_path / "missing"),
                 "--out", str(empty_out)],
                check=True,
            )
            txt = empty_out.read_text(encoding="utf-8")
            self.assertIn("kTb321fuSensorConfigCount = 0u;", txt)

            # 2. Synthetic vendor dir -> sorted entries + json.lst + sns_reg_config with sensor_tp
            vdir = td_path / "vendor/config"
            vdir.mkdir(parents=True)
            (vdir / "lahai_stk3a5x_0.json").write_text('{"stk":1}\n', encoding="utf-8")
            (vdir / "lanai_lsm6dso_kirby.json").write_text('{"imu":1}\n', encoding="utf-8")
            pop_out = td_path / "pop.h"
            subprocess.run(
                [sys.executable, str(STAGE_SCRIPT),
                 "--vendor-dir", str(td_path / "vendor"),
                 "--out", str(pop_out), "--require-vendor"],
                check=True,
            )
            pop_txt = pop_out.read_text(encoding="utf-8")
            self.assertIn("kTb321fuSensorConfigCount = 4u;", pop_txt)
            # Verify sorted binary-search order: json.lst < lahai_stk3a5x_0.json < lanai_lsm6dso_kirby.json < sns_reg_config
            idx_json = pop_txt.index('"json.lst"')
            idx_stk = pop_txt.index('"lahai_stk3a5x_0.json"')
            idx_imu = pop_txt.index('"lanai_lsm6dso_kirby.json"')
            idx_cfg = pop_txt.index('"sns_reg_config"')
            self.assertTrue(idx_json < idx_stk < idx_imu < idx_cfg)


if __name__ == "__main__":
    unittest.main()
