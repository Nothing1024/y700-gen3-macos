#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests: tb321fu-bench must not emit the diagd bearer token from kern.bootargs."""

from __future__ import annotations

import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[1]
SRC = REPO_ROOT / "tools/tb321fu-bench/tb321fu-bench.mm"

# Only kern.bootargs is replaced, so the host's own boot args are never read.
HARNESS = r"""
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <sys/sysctl.h>

static int fakeSysctl(const char *name, void *out, size_t *len, void *in, size_t inLen) {
    if (strcmp(name, "kern.bootargs") != 0) return sysctlbyname(name, out, len, in, inLen);
    const char *args = getenv("FAKE_BOOTARGS");
    *len = strlen(args) + 1;
    if (out) memcpy(out, args, *len);
    return 0;
}

#define sysctlbyname fakeSysctl
#include "tb321fu-bench.mm"
"""


class BenchPrivacyTests(unittest.TestCase):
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

    def run_bench(self, bootargs: str) -> tuple[dict, str]:
        """Return the parsed report and everything the tool emitted. No suite matches `none`."""
        out = Path(self.tmp.name) / "report.json"
        res = subprocess.run(
            [str(self.exe), "--suite", "none", "--json", str(out)],
            env={**os.environ, "FAKE_BOOTARGS": bootargs}, capture_output=True, text=True, check=True,
        )
        text = out.read_text()
        return json.loads(text), text + res.stdout + res.stderr

    def test_diagd_token_is_never_emitted(self) -> None:
        for template in ("tb321fu-diagd-token={} vsync=120", "vsync=120 tb321fu-diagd-token={} autoreset=0",
                         "vsync=120 tb321fu-diagd=1 tb321fu-diagd-token={}"):
            with self.subTest(template=template):
                report, emitted = self.run_bench(template.format("SYNTHETIC-PLACEHOLDER"))
                self.assertEqual(report["env"]["bootargs"], template.format("<REDACTED-TOKEN>"))
                self.assertNotIn("SYNTHETIC", emitted)
                self.assertNotIn("PLACEHOLDER", emitted)

    def test_other_bootargs_and_report_are_unchanged(self) -> None:
        for bootargs in ("", "vsync=120 tb321fu-diagd=1 autoreset=180 -v"):
            with self.subTest(bootargs=bootargs):
                report, _ = self.run_bench(bootargs)
                self.assertEqual(report["env"]["bootargs"], bootargs)
                self.assertEqual(set(report), {"schema_version", "env", "preflight", "postflight"})


if __name__ == "__main__":
    unittest.main()
