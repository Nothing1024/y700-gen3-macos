#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for Wave 5C lossless --preserve-data guards in stream-tb321fu-sda17-root.py."""
from __future__ import annotations

from contextlib import redirect_stdout
from dataclasses import astuple
import hashlib
import importlib.util
import io
import json
from pathlib import Path
import subprocess
import sys
import unittest
from unittest.mock import Mock

REPO = Path(__file__).resolve().parents[1]
SCRIPT_PATH = REPO / "scripts" / "stream-tb321fu-sda17-root.py"


def load_module():
    spec = importlib.util.spec_from_file_location("stream_sda17_root", SCRIPT_PATH)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = mod
    spec.loader.exec_module(mod)
    return mod


class StreamRootGuardTests(unittest.TestCase):
    def setUp(self) -> None:
        self.mod = load_module()
        self.valid_snap = self.mod.PartitionSnapshot(
            model="TB321FU",
            serial="TESTSERIAL01",
            slot="_b",
            uevent="MAJOR=8\nMINOR=17\nDEVNAME=sda17\nPARTN=17\nPARTNAME=unixnu\n",
            start512=self.mod.DEFAULT_32G_START_512,
            size512=self.mod.DEFAULT_32G_SIZE_512,
            bdev_bytes=self.mod.DEFAULT_32G_SIZE_512 * 512,
            mounts="/dev/block/sda16 /data ext4 rw 0 0\n",
        )

    def test_refuses_sda16_or_non_sda17(self) -> None:
        self.mod.validate_target_device("/dev/block/sda17")
        with self.assertRaises(ValueError):
            self.mod.validate_target_device("/dev/block/sda16")
        with self.assertRaises(ValueError):
            self.mod.validate_target_device("/dev/block/sda")

    def test_preserve_data_blocks_data_window_overlap(self) -> None:
        part_bytes_150g = 150 * 1024 * 1024 * 1024
        exact_sys = self.mod.DATA_WINDOW_START_BYTES  # 17,603,493,888 B (4197 x 4 MiB)
        self.assertEqual(
            self.mod.validate_stream_geometry(exact_sys, exact_sys, b"SHNGROOT00000000", part_bytes_150g, True),
            exact_sys // self.mod.CHUNK,
        )
        # Adding even 1 chunk (4 MiB) past DATA_WINDOW_START_BYTES MUST be blocked under --preserve-data!
        oversized = exact_sys + self.mod.CHUNK
        with self.assertRaises(ValueError):
            self.mod.validate_stream_geometry(oversized, oversized, b"SHNGROOT00000000", part_bytes_150g, True)
        # Bad magic and non-4MiB alignment rejected.
        with self.assertRaises(ValueError):
            self.mod.validate_stream_geometry(exact_sys, exact_sys, b"BADMAGIC00000000", part_bytes_150g, True)
        with self.assertRaises(ValueError):
            self.mod.validate_stream_geometry(exact_sys - 4096, exact_sys - 4096, b"SHNGROOT00000000", part_bytes_150g, True)

    def test_cli_expected_slot(self) -> None:
        from contextlib import redirect_stderr, redirect_stdout
        from io import StringIO
        import json
        from unittest.mock import mock_open, patch

        snap = self.valid_snap
        argv = ["--serial", snap.serial, "--image", "root.img", "--dry-run"]
        with (
            patch.object(self.mod, "Path") as path,
            patch.object(self.mod, "adb_su") as probe,
            patch.object(self.mod, "subprocess") as transport,
        ):
            image = path.return_value
            meta = image.with_suffix.return_value
            image.is_file.return_value = meta.is_file.return_value = True
            image.stat.return_value.st_size = self.mod.CHUNK
            image.open = mock_open(read_data=b"SHNGROOT00000000")
            meta.read_text.return_value = json.dumps({"image_bytes": self.mod.CHUNK, "image_sha256": "0" * 64})

            with redirect_stderr(StringIO()), self.assertRaises(SystemExit) as invalid:
                self.mod.main(argv + ["--expected-slot", "_c"])
            self.assertEqual(invalid.exception.code, 2)
            probe.assert_not_called()

            for expected in (None, "_a", "_b"):
                args = argv + (["--expected-slot", expected] if expected else [])
                for live in ("_a", "_b"):
                    with self.subTest(expected=expected, live=live), redirect_stdout(StringIO()) as output:
                        probe.reset_mock()
                        probe.side_effect = (
                            snap.model, snap.serial, live, snap.uevent,
                            str(snap.start512), str(snap.size512), str(snap.bdev_bytes), snap.mounts,
                        )
                        if live == (expected or "_b"):
                            self.mod.main(args)
                            self.assertIn("DRY-RUN complete", output.getvalue())
                        else:
                            with self.assertRaisesRegex(SystemExit, "Guard 3 failed: slot="):
                                self.mod.main(args)
                        probe.assert_any_call(snap.serial, "getprop ro.boot.slot_suffix")
            self.assertEqual(transport.mock_calls, [])

    def test_live_guards_pass_and_catch_all_violations(self) -> None:
        self.mod.validate_live_guards(
            self.valid_snap, "TESTSERIAL01", self.mod.DEFAULT_32G_START_512, self.mod.DEFAULT_32G_SIZE_512
        )
        # Supports expanded 150 GiB sda17 geometry when explicitly passed.
        size_150g_512 = (150 * 1024 * 1024 * 1024) // 512
        snap_150g = self.mod.PartitionSnapshot(
            model="TB321FU", serial="TESTSERIAL01", slot="_b",
            uevent=self.valid_snap.uevent, start512=700000000,
            size512=size_150g_512, bdev_bytes=size_150g_512 * 512, mounts="",
        )
        self.mod.validate_live_guards(snap_150g, "TESTSERIAL01", 700000000, size_150g_512)

        # Mounted sda17 blocked.
        bad_mount = self.mod.PartitionSnapshot(
            **{**self.valid_snap.__dict__, "mounts": "/dev/block/sda17 /mnt/unixnu apfs rw 0 0\n"}
        )
        with self.assertRaises(ValueError):
            self.mod.validate_live_guards(bad_mount, "TESTSERIAL01", self.mod.DEFAULT_32G_START_512, self.mod.DEFAULT_32G_SIZE_512)

        # Wrong slot / wrong model / wrong serial blocked.
        for field, bad_val in (("slot", "_a"), ("model", "OTHER"), ("serial", "WRONG"), ("uevent", "DEVNAME=sda16\n")):
            bad = self.mod.PartitionSnapshot(**{**self.valid_snap.__dict__, field: bad_val})
            with self.assertRaises(ValueError):
                self.mod.validate_live_guards(bad, "TESTSERIAL01", self.mod.DEFAULT_32G_START_512, self.mod.DEFAULT_32G_SIZE_512)

    def test_cli_defaults_to_preserve_data(self) -> None:
        args = self.mod.parse_args(["--serial", "TEST01", "--image", "/tmp/root.img", "--dry-run"])
        self.assertTrue(args.preserve_data)
        self.assertFalse(args.wipe_data)
        self.assertTrue(args.dry_run)

    def test_stream_pipe_completion(self) -> None:
        # Also catch a premature close on Python versions that tolerate it.
        class Receiver(subprocess.Popen):
            def communicate(self, *args, **kwargs):
                self.stdin_closed_on_entry = self.stdin.closed
                return super().communicate(*args, **kwargs)

        data = b"SHNGROOT" + bytes(range(24))
        digest = hashlib.sha256(data).hexdigest()
        args = self.mod.parse_args(["--serial", self.valid_snap.serial, "--image", "fixture.img"])
        args.image = Mock(spec=Path)
        args.image.stat.return_value.st_size = len(data)
        args.meta = Mock(spec=Path)
        args.image.is_file.return_value = args.meta.is_file.return_value = True
        args.meta.read_text.return_value = json.dumps({"image_bytes": len(data), "image_sha256": digest})
        self.mod.parse_args = Mock(return_value=args)
        self.mod.CHUNK = 16
        self.mod.subprocess = Mock(PIPE=subprocess.PIPE)
        guards = astuple(self.valid_snap)
        receiver = (
            "import sys\n"
            "if sys.stdin.buffer.read().hex() != sys.argv[1]: sys.exit('bad payload')\n"
            "sys.stderr.write('received')\n"
            "sys.exit(int(sys.argv[2]))"
        )
        for payload, rc in ((data, 0), (data, 7), (data[:16], 0)):
            with self.subTest(sent=len(payload), rc=rc), redirect_stdout(io.StringIO()):
                args.image.open.side_effect = [io.BytesIO(data), io.BytesIO(payload)]
                self.mod.adb_su = Mock(side_effect=[*guards, "", digest])
                with Receiver(
                    [sys.executable, "-I", "-B", "-S", "-c", receiver, payload.hex(), str(rc)],
                    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                ) as proc:
                    self.mod.subprocess.Popen.return_value = proc
                    if rc or len(payload) != len(data):
                        error = f"Stream write failed: rc={rc} sent={len(payload)} err=received"
                        with self.assertRaisesRegex(SystemExit, error):
                            self.mod.main()
                        self.assertEqual(self.mod.adb_su.call_count, len(guards))
                    else:
                        self.mod.main()
                        self.assertEqual(self.mod.adb_su.call_count, len(guards) + 2)  # sync and readback
                    self.assertFalse(proc.stdin_closed_on_entry)


if __name__ == "__main__":
    unittest.main()
