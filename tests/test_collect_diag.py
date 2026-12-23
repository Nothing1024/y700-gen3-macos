#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for tools/tb321fu-collect-diag/tb321fu-collect-diag.m PII redaction."""

from __future__ import annotations

from pathlib import Path
import re
import subprocess
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[1]
SRC = REPO_ROOT / "tools/tb321fu-collect-diag/tb321fu-collect-diag.m"


class CollectDiagRedactionTests(unittest.TestCase):
    def test_uuid_preserving_pii_redaction(self) -> None:
        self.assertTrue(SRC.is_file(), f"Missing {SRC}")
        sample = "\n".join([
            "IOPlatformSerialNumber = TB321TEST01",
            "IOPlatformUUID = 12345678-1234-5678-9ABC-DEF012345678",
            "second_ref = 12345678-1234-5678-9abc-def012345678",
            "other_uuid = AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE",
            "ether = aa:bb:cc:dd:ee:ff",
            "SSID = MyHomeWifi5G",
            "email = user.name+tag@icloud.com",
            "ip_lan = 192.168.1.42",
            "ip_usb = 192.168.73.2",
            "ip_lo = 127.0.0.1",
            "ip_v6_pub = 2409:8d02:106:5d10:4ee:f871:283a:e20f",
            "bootargs = vsync=120 tb321fu-diagd=1 tb321fu-diagd-token=deadbeef0123456789abcdef",
        ]) + "\n"
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "collect_diag_host"
            subprocess.run(
                [
                    "clang", "-fobjc-arc", "-Wall", "-Wextra", "-Werror",
                    str(SRC), "-o", str(exe),
                    "-framework", "Foundation",
                ],
                check=True,
            )
            res = subprocess.run(
                [str(exe), "--redact-stdin", "--serial", "TB321TEST01"],
                input=sample,
                text=True,
                capture_output=True,
                check=True,
            )
            out = res.stdout
            self.assertNotIn("TB321TEST01", out)
            self.assertNotIn("12345678-1234-5678-9ABC-DEF012345678", out)
            self.assertNotIn("aa:bb:cc:dd:ee:ff", out)
            self.assertNotIn("MyHomeWifi5G", out)
            self.assertNotIn("user.name+tag@icloud.com", out)
            self.assertNotIn("192.168.1.42", out)
            self.assertNotIn("2409:8d02:106:5d10", out)
            self.assertIn("<REDACTED-IPV6>", out)
            self.assertNotIn("deadbeef0123456789abcdef", out)
            # Local loopback & USB CDC-NCM diagnostic address preserved.
            self.assertIn("127.0.0.1", out)
            self.assertIn("192.168.73.2", out)
            # Same UUID maps to identical pseudonym; distinct UUID maps to distinct pseudonym.
            uuids = re.findall(r"UUID-[0-9a-f]{8}", out)
            self.assertEqual(len(uuids), 3, out)
            self.assertEqual(uuids[0], uuids[1], out)
            self.assertNotEqual(uuids[0], uuids[2], out)


if __name__ == "__main__":
    unittest.main()
