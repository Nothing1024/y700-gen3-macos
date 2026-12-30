# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline Gate-2 image selection using only synthetic bytes and reports."""
from contextlib import redirect_stderr, redirect_stdout
import hashlib
import io
import json
from pathlib import Path
import runpy
import tempfile
import unittest

CHECK = Path(__file__).resolve().parents[1] / "scripts/check-tb321fu-live-data.py"
main = runpy.run_path(str(CHECK))["main"]


def sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


class LiveDataTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        self.image = root / "selected_live.img"
        self.image.write_bytes(b"new live")
        self.current = root / "current_report.json"
        self.report = root / "candidate_report.json"
        self.live = {"image_sha256": sha(b"old live"), "kernel_args": "data-persist=2"}
        self.pack = {"data_seed_sha256": sha(b"original seed"), "variants": {"live": self.live}}
        self.current.write_text(json.dumps(self.pack), encoding="utf-8")
        self.live["image_sha256"] = sha(b"new live")

    def check(self, code, message):
        self.report.write_text(json.dumps(self.pack), encoding="utf-8")
        output = io.StringIO()
        with redirect_stdout(output), redirect_stderr(output):
            result = main([
                "--current-report", str(self.current), "--report", str(self.report), "--image", str(self.image)
            ])
        self.assertEqual(result, code, output.getvalue())
        self.assertIn(message, output.getvalue())

    def test_live_only_allows_new_kernel_and_unrelated_arguments(self):
        self.live["kernel_args"] += " autoreset=0 log-reserve=1024"
        self.check(0, "PASS")

    def test_two_variant_pack_rejects_renamed_initdata(self):
        self.pack["variants"]["initdata"] = {
            "image_sha256": sha(b"initdata"), "kernel_args": "data-persist=2 data-reset=1"
        }
        self.check(0, "PASS")
        self.image.write_bytes(b"initdata")
        self.check(1, "live SHA-256")

    def test_stale_report(self):
        self.image.write_bytes(b"other live")
        self.check(1, "live SHA-256")

    def test_changed_seed(self):
        self.pack["data_seed_sha256"] = sha(b"rebuilt seed")
        self.check(1, "Data seed changed")

    def test_unsafe_live_arguments(self):
        for args, reason in [
            ("data-persist=2 data-reset=1", "data-reset"),
            ("data-persist=2 data-reset=2", "data-reset"),
            ("data-persist=1", "data-persist"),
            ("data-persist=2 log-reserve=512", "log-reserve"),
        ]:
            with self.subTest(args=args):
                self.live["kernel_args"] = args
                self.check(1, reason)

    def test_incomplete_report(self):
        self.pack["data_seed_sha256"] = ""
        self.check(1, "data_seed_sha256")
        del self.pack["data_seed_sha256"]
        self.check(1, "complete Gate-2 live report")
