#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for scripts/driver_obj_audit.py."""

from __future__ import annotations

import ast
from pathlib import Path
import subprocess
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

    def test_armcpu_audit_before_archive_replacement(self) -> None:
        # Importing the whole builder requires a staged GPU tree.
        script = REPO_ROOT / "scripts/build-tb321fu-adreno750.py"
        tree = ast.parse(script.read_text(encoding="utf-8"))
        tree.body = [n for n in tree.body if isinstance(n, ast.FunctionDef) and n.name == "build_cpu_count"]
        with tempfile.TemporaryDirectory() as td, mock.patch.dict(sys.modules, kernel_target=mock.Mock()):
            root = Path(td)
            src = root / "drivers/ArmCpu"
            src.mkdir(parents=True)
            for name in ("ArmCpu.cpp", "ArmCpuSleep.h"):
                (src / name).touch()
            obj = root / "cpu/ArmCpu.o"

            def compile_cpu(frame, source, output, flags):
                output.write_text(f"sub sp, sp, #{frame}")
                return output

            hashes = mock.Mock()
            hashes.sha256.return_value.hexdigest.return_value = mock.ANY
            system = mock.Mock(environ={"UNIXNU_DEVICE": str(REPO_ROOT)})
            events = []
            system.replace.side_effect = lambda *args: events.append("replace")

            def run(cmd, *, check, **kwargs):
                if cmd[0] == "patch":
                    return
                self.assertTrue(check)
                if cmd[:2] == ["xcrun", "ar"]:
                    self.assertEqual(cmd[-1], obj)
                    events.append("ar")
                    return
                self.assertEqual(cmd, [sys.executable, REPO_ROOT / "scripts/driver_obj_audit.py", obj])
                events.append("audit")
                _, _, errors = self._run_with_mock(obj.name, "", "", obj.read_text())
                if errors:
                    raise subprocess.CalledProcessError(1, cmd)

            tools = mock.Mock(run=run)
            tools.check_output.return_value = ""  # identical exports, no optional observer
            ns = dict(ROOT=root, WORK=root, DEVICE_DIR=REPO_ROOT, Path=Path, os=system, sys=sys,
                      hashlib=hashes, shutil=mock.Mock(), subprocess=tools, compile_from_record=compile_cpu)
            exec(compile(tree, script.name, "exec"), ns)
            with self.assertRaises(subprocess.CalledProcessError):
                ns["build_cpu_count"](640)
            self.assertEqual(events, ["audit"])
            events.clear()
            ns["build_cpu_count"](512)
            self.assertEqual(events, ["audit", "ar", "replace"])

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

    def test_split_stack_frame_is_reported_once_without_changing_gate(self) -> None:
        dis = """
0000000000000000 <_split>:
   0: d503237f pacibsp
   4: a9ba57f6 stp x22, x21, [sp, #-0x60]!
   8: a9057bfd stp x29, x30, [sp, #0x50]
   c: 910143fd add x29, sp, #0x50
  10: d10783ff sub sp, sp, #0x1e0
"""
        with mock.patch("sys.stderr") as stderr:
            result = self._run_with_mock("Example.o", "", "", dis)
        self.assertEqual(result, ({"Example.o": 480}, 0, []))
        stderr.write.assert_called_once_with(
            "NOTE: Example.o: _split frame 576 B (96 B STP + 480 B SUB, max_stack and limit use SUB only)\n"
        )

    def test_split_stack_note_stays_within_one_prologue(self) -> None:
        dis = """
0000000000000000 <_boundary>:
   0: a9be57f6 stp x22, x21, [sp, #-32]!
   4: d10783ff sub sp, sp, #480
0000000000000008 <_saveOnly>:
   8: a9ba57f6 stp x22, x21, [sp, #-96]!
   c: a8c657f6 ldp x22, x21, [sp], #96
  10: d65f03c0 ret
0000000000000014 <_subOnly>:
  14: d10803ff sub sp, sp, #512
  18: a9057bfd stp x29, x30, [sp, #80]
"""
        with mock.patch("sys.stderr") as stderr:
            result = self._run_with_mock("Example.o", "", "", dis)
        self.assertEqual(result, ({"Example.o": 512}, 0, []))
        stderr.write.assert_not_called()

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
