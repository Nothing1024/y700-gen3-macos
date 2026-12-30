# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check Bluetooth cache reuse without downloading Linux sources."""
import os
from pathlib import Path
import runpy
import tempfile
import unittest
from unittest.mock import patch


class BluetoothStagingTests(unittest.TestCase):
    def test_partial_linux_cache_needs_staging(self):
        script = Path(__file__).resolve().parents[1] / "scripts/prepare-tb321fu-kernel-deps.py"
        with tempfile.TemporaryDirectory() as tmp:
            device = Path(tmp) / "board"
            with patch.dict(os.environ, UNIXNU_DEVICE=str(device)):
                stage = runpy.run_path(str(script))["stage_qca_bluetooth"]

            work = device / ".cache/QcaBluetooth-work"
            (work / "src").mkdir(parents=True)
            (work / "src/qbt_tty.c").touch()
            (work / "out/linux").mkdir(parents=True)
            (work / "out/linux/btqca.c").touch()

            # prepare-linux.py stages the C file first. A failed header fetch
            # must reach the dependency check on retry, even without a checkout.
            with self.assertRaisesRegex(SystemExit, "Missing refs/QcaBluetooth"):
                stage()

            (work / "out/linux/btqca.h").touch()
            stage()  # A complete cache remains usable offline.
