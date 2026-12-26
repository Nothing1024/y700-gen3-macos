#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for check-tb321fu-prereqs.py and boot-tb321fu-macos.sh safety guards."""
from __future__ import annotations

import importlib.util
import os
from pathlib import Path
import stat
import struct
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[1]
PREREQS_PATH = REPO / "scripts/check-tb321fu-prereqs.py"
BOOT_SH_PATH = REPO / "scripts/boot-tb321fu-macos.sh"


def load_prereqs_mod():
    spec = importlib.util.spec_from_file_location("check_tb321fu_prereqs", PREREQS_PATH)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def make_boot_v4(path: Path, size: int = 4096, with_avb: bool = False) -> None:
    buf = bytearray(size)
    buf[0:8] = b"ANDROID!"
    struct.pack_into("<I", buf, 8, 1024)   # kernel_size
    struct.pack_into("<I", buf, 12, 0)     # ramdisk_size
    struct.pack_into("<I", buf, 40, 4)     # header_version = 4
    if with_avb and size >= 64:
        buf[size - 64:size - 60] = b"AVBf"
    path.write_bytes(buf)


class PrereqsAndBootHelperTests(unittest.TestCase):
    def test_prereqs_parsers_and_geometry_guards(self) -> None:
        m = load_prereqs_mod()

        # Multi-device guard refuses implicit selection
        devs = [("DEV1", "fastboot"), ("DEV2", "fastboot")]
        ser, err = m.select_device(devs, None, "fastboot")
        self.assertIsNone(ser)
        self.assertIn("multiple devices", err)

        ser, err = m.select_device(devs, "DEV2", "fastboot")
        self.assertEqual(ser, "DEV2")
        self.assertIsNone(err)

        # sda17 32 GiB baseline and 150 GiB expanded geometries pass; out-of-range fails
        g32 = m.validate_sda17_window(114_976_512 * 8, (123_365_119 - 114_976_512 + 1) * 8)
        self.assertTrue(g32["ok"])
        self.assertAlmostEqual(g32["size_gib"], 32.0, places=2)

        g150 = m.validate_sda17_window(84_043_520 * 8, (123_365_119 - 84_043_520 + 1) * 8)
        self.assertTrue(g150["ok"])
        self.assertAlmostEqual(g150["size_gib"], 150.0, places=2)

        g_bad_start = m.validate_sda17_window(80_000_000 * 8, (123_365_119 - 80_000_000 + 1) * 8)
        self.assertFalse(g_bad_start["ok"])
        g_bad_last = m.validate_sda17_window(84_043_520 * 8, 1000 * 8)
        self.assertFalse(g_bad_last["ok"])

        # Fastboot variable parsing
        fb_out = "partition-size:boot_b: 0x6000000\nFinished. Total time: 0.004s\n"
        self.assertEqual(m.parse_fastboot_var(fb_out, "partition-size:boot_b"), "0x6000000")

        with tempfile.TemporaryDirectory(prefix="tb321fu-prereq-") as td:
            tdir = Path(td)
            live = tdir / "tb321fu_macos27_wave6_live.img"
            make_boot_v4(live, 8192, with_avb=False)
            im_live = m.inspect_boot_image(live)
            self.assertTrue(im_live["ok"])
            self.assertFalse(im_live["is_dev_diagd"])
            self.assertFalse(im_live["safe_for_boot_b_flash"])

            dev_img = tdir / "tb321fu_macos27_wave6_dev_live.img"
            make_boot_v4(dev_img, 8192, with_avb=True)
            im_dev = m.inspect_boot_image(dev_img)
            self.assertTrue(im_dev["is_dev_diagd"])
            self.assertFalse(im_dev["safe_for_boot_b_flash"])

            bk = tdir / "bk"
            bk.mkdir()
            self.assertFalse(m.check_backup_dir(bk, slot="b")["ok"])
            for name in list(m.MANDATORY_BACKUP_IDENTITY) + [
                "boot_b.img", "recovery_b.img", "init_boot_b.img", "vbmeta_b.img", "SHA256SUMS.txt"
            ]:
                (bk / name).write_bytes(b"ok")
            bk_res = m.check_backup_dir(bk, slot="b")
            self.assertTrue(bk_res["ok"])
            self.assertTrue(bk_res["has_sha256sums"])

    def test_prereqs_rejects_truncated_boot_image(self) -> None:
        m = load_prereqs_mod()
        needed = 4096 + 1024  # header page + kernel_size written by make_boot_v4()
        with tempfile.TemporaryDirectory(prefix="tb321fu-prereq-") as td:
            img = Path(td) / "tb321fu_macos27_wave6_live.img"
            make_boot_v4(img, needed)
            res = m.inspect_boot_image(img)
            self.assertTrue(res["ok"])
            self.assertNotIn("error", res)

            # Cut inside the kernel, right after the header page, and inside the header page
            for size in (needed - 1, 4096, 64):
                with self.subTest(size=size):
                    make_boot_v4(img, size)
                    res = m.inspect_boot_image(img)
                    self.assertFalse(res["ok"])
                    self.assertIn("truncated", res["error"])

    def test_boot_helper_safety_guards_with_mock_fastboot(self) -> None:
        # Ensure boot-tb321fu-macos.sh contains zero fastboot flash/erase invocations
        sh_text = BOOT_SH_PATH.read_text(encoding="utf-8")
        for line in sh_text.splitlines():
            stripped = line.strip()
            if stripped.startswith("#"):
                continue
            self.assertNotIn("fastboot flash", stripped)
            self.assertNotIn("fastboot erase", stripped)

        with tempfile.TemporaryDirectory(prefix="tb321fu-bootsh-") as td:
            tdir = Path(td)
            bin_dir = tdir / "bin"
            bin_dir.mkdir()
            mock_fb = bin_dir / "fastboot"
            mock_fb.write_text(
                "#!/bin/sh\n"
                "if [ \"$1\" = \"devices\" ]; then\n"
                "  printf '%s' \"$MOCK_FB_DEVICES\"\n"
                "  exit 0\n"
                "fi\n"
                "if [ \"$1\" = \"-s\" ] && [ \"$3\" = \"getvar\" ]; then\n"
                "  case \"$4\" in\n"
                "    is-userspace) echo 'is-userspace: no' ;;\n"
                "    unlocked) echo 'unlocked: yes' ;;\n"
                "    current-slot) echo 'current-slot: b' ;;\n"
                "  esac\n"
                "  exit 0\n"
                "fi\n"
                "echo \"MOCK_RUN: $*\"\n",
                encoding="utf-8",
            )
            mock_fb.chmod(mock_fb.stat().st_mode | stat.S_IXUSR)

            live = tdir / "tb321fu_macos27_wave6_live.img"
            initd = tdir / "tb321fu_macos27_wave6_initdata.img"
            dev = tdir / "tb321fu_macos27_wave6_dev_live.img"
            bad = tdir / "not_an_image.img"
            make_boot_v4(live)
            make_boot_v4(initd)
            make_boot_v4(dev)
            bad.write_bytes(b"NOTMAGIC12345678")

            env = {k: v for k, v in os.environ.items() if k != "SDKROOT"}
            env["PATH"] = f"{bin_dir}:{env.get('PATH', '')}"
            env["MOCK_FB_DEVICES"] = "TBDEV001\tfastboot\n"

            # 1. Clean release live image dry-run passes
            r = subprocess.run(
                ["bash", str(BOOT_SH_PATH), "--image", str(live), "--dry-run"],
                env=env, capture_output=True, text=True,
            )
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn("fastboot -s \"TBDEV001\" boot", r.stdout)

            # 2. initdata image refused without --init-data-confirm
            r_init = subprocess.run(
                ["bash", str(BOOT_SH_PATH), "--image", str(initd), "--dry-run"],
                env=env, capture_output=True, text=True,
            )
            self.assertEqual(r_init.returncode, 3)

            r_init_ok = subprocess.run(
                ["bash", str(BOOT_SH_PATH), "--image", str(initd), "--init-data-confirm", "--dry-run"],
                env=env, capture_output=True, text=True,
            )
            self.assertEqual(r_init_ok.returncode, 0, r_init_ok.stderr)

            # 3. dev/diagd image refused without --allow-dev
            r_dev = subprocess.run(
                ["bash", str(BOOT_SH_PATH), "--image", str(dev), "--dry-run"],
                env=env, capture_output=True, text=True,
            )
            self.assertEqual(r_dev.returncode, 4)

            # 4. Non-ANDROID! magic rejected
            r_bad = subprocess.run(
                ["bash", str(BOOT_SH_PATH), "--image", str(bad), "--dry-run"],
                env=env, capture_output=True, text=True,
            )
            self.assertEqual(r_bad.returncode, 5)

            # 5. Multiple fastboot devices refused unless --serial is passed
            env_multi = dict(env)
            env_multi["MOCK_FB_DEVICES"] = "TBDEV001\tfastboot\nOTHER002\tfastboot\n"
            r_multi = subprocess.run(
                ["bash", str(BOOT_SH_PATH), "--image", str(live), "--dry-run"],
                env=env_multi, capture_output=True, text=True,
            )
            self.assertEqual(r_multi.returncode, 7)

            r_multi_ok = subprocess.run(
                ["bash", str(BOOT_SH_PATH), "--image", str(live), "--serial", "TBDEV001", "--dry-run"],
                env=env_multi, capture_output=True, text=True,
            )
            self.assertEqual(r_multi_ok.returncode, 0, r_multi_ok.stderr)


if __name__ == "__main__":
    unittest.main()
