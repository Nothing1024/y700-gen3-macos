#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for scripts/driver_obj_audit.py."""

from __future__ import annotations

from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

REPO_ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO_ROOT / "scripts"))


class DriverObjAuditTests(unittest.TestCase):
    def _run_with_mock(
        self,
        obj_name: str,
        nm_u_out: str,
        nm_m_out: str,
        objdump_out: str,
    ):
        import driver_obj_audit as doa

        with tempfile.TemporaryDirectory() as td:
            obj = Path(td) / obj_name
            obj.write_bytes(b"\xcf\xfa\xed\xfe")

            def fake_check_output(cmd, text=True):
                if cmd[0].endswith("llvm-nm") and "-m" in cmd:
                    return nm_m_out
                if cmd[0].endswith("llvm-nm") and "-u" in cmd:
                    return nm_u_out
                if cmd[0].endswith("llvm-objdump"):
                    return objdump_out
                raise AssertionError(f"unexpected cmd: {cmd}")

            with mock.patch.object(doa.subprocess, "check_output", side_effect=fake_check_output):
                return doa.audit_objects([obj], llvm_nm="llvm-nm", llvm_objdump="llvm-objdump")

    def test_clean_new_driver_passes(self) -> None:
        dis = """
0000000000000000 <_barRd32>:
   0: f9400008 ldr x8, [x0]
   4: b9400100 ldr w0, [x8, #0x4]
   8: d65f03c0 ret
0000000000000010 <_barWr32>:
  10: b9000001 str w1, [x0, #0x8]
  14: d65f03c0 ret
0000000000000020 <_normalFn>:
  20: d10403ff sub sp, sp, #0x100
  24: d65f03c0 ret
"""
        max_by, mmio_n, errs = self._run_with_mock("NewDriver.o", "", "", dis)
        self.assertEqual(errs, [])
        self.assertEqual(mmio_n, 2)
        self.assertEqual(max_by["NewDriver.o"], 256)

    def test_blocks_stack_over_512_in_new_driver(self) -> None:
        dis = """
0000000000000000 <_bigStack>:
   0: d10a03ff sub sp, sp, #0x280
   4: d65f03c0 ret
"""
        _, _, errs = self._run_with_mock("NewDriver.o", "", "", dis)
        self.assertTrue(any("640 B > limit 512 B" in e for e in errs), errs)

    def test_blocks_unauthorized_chkstk_darwin(self) -> None:
        dis = """
0000000000000000 <_hugeFrame>:
   0: 94000000 bl 0x0 <___chkstk_darwin>
   4: d65f03c0 ret
"""
        _, _, errs = self._run_with_mock("NewDriver.o", "                 U ___chkstk_darwin\n", "", dis)
        self.assertTrue(any("___chkstk_darwin" in e for e in errs), errs)

    def test_blocks_forbidden_apple_weak_external_import(self) -> None:
        nm_m = "                 (undefined) weak external __ZN9IOService5startEPS_\n"
        _, _, errs = self._run_with_mock("NewDriver.o", "", nm_m, "")
        self.assertTrue(any("forbidden weak external" in e for e in errs), errs)

    def test_allows_internal_board_weak_external_hook(self) -> None:
        nm_m = (
            "                 (undefined) weak external _tb321fu_dpu_power_report\n"
            "                 (undefined) weak external l_tb321fu_dpu_power_report.ptrauth\n"
        )
        _, _, errs = self._run_with_mock("NewDriver.o", "", nm_m, "")
        self.assertEqual(errs, [])

    def test_blocks_ptrauth_apple_weak_external_import(self) -> None:
        nm_m = "                 (undefined) weak external l__ZN9IOService5startEPS_.ptrauth\n"
        _, _, errs = self._run_with_mock("NewDriver.o", "", nm_m, "")
        self.assertTrue(any("forbidden weak external" in e for e in errs), errs)

    def test_blocks_non_isv_mmio_writeback_and_pair(self) -> None:
        dis = """
0000000000000000 <_barRd32>:
   0: b8404400 ldr w0, [x0], #4
   4: d65f03c0 ret
0000000000000010 <_barWr32>:
  10: 29000401 stp w1, w1, [x0]
  14: d65f03c0 ret
"""
        _, _, errs = self._run_with_mock("NewDriver.o", "", "", dis)
        self.assertTrue(any("writeback" in e for e in errs), errs)
        self.assertTrue(any("ldp/stp" in e for e in errs), errs)


if __name__ == "__main__":
    unittest.main()
