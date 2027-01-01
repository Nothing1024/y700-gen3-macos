# SPDX-License-Identifier: BSD-2-Clause-Patent
"""A warm bundle must follow the current audio sources on both entry points."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


class AudioStageTests(unittest.TestCase):
    def test_warm_audio_tracks_pin(self):
        for script, args in (("stage-tb321fu-gate2-runtime.py", []),
                             ("pack-tb321fu-macos27-gate2.py", ["--live-only"])):
            with self.subTest(script=script), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                device = root / "board"
                scripts = device / "scripts"
                scripts.mkdir(parents=True)
                for name in ("stage-tb321fu-gate2-runtime.py", "pack-tb321fu-macos27-gate2.py"):
                    shutil.copyfile(Path(__file__).resolve().parents[1] / "scripts" / name, scripts / name)
                # The packer must stop at its first missing image input.
                core = root / "refs/UniXNU/scripts/unixnu"
                core.mkdir(parents=True)
                (core / "__init__.py").write_text("cli = payload = ramdisk = None\n")
                (core / "config.py").write_text("Context = None\n")
                (scripts / "inject_gpu_adt.py").write_text("parse_adt = patch_adt_bytes = None\n")
                builder = root / "refs/UniXNU-sheng/scripts/build-sheng-audio-hal.py"
                builder.parent.mkdir(parents=True)
                binary = "ShengAudio.driver/Contents/MacOS/ShengAudio"
                builder.write_text(
                    "import sys\nfrom pathlib import Path\n"
                    f"(Path(sys.argv[1]) / {binary!r}).write_bytes(b'current')\n"
                )
                cache = device / ".cache"
                hal = cache / "tb321fu-audio-hal-stage" / binary
                others = [cache / "tb321fu-absent-stage/bin/unixnu-absentd",
                          cache / "tb321fu-diagd-stage/bin/tb321fu-diagd",
                          cache / "tb321fu-diagd-stage/Library/LaunchDaemons/com.tb321fu.diagd.plist"]
                for path in [hal, *others]:
                    path.parent.mkdir(parents=True, exist_ok=True)
                    path.write_bytes(b"old")
                env = dict(os.environ, UNIXNU_DEVICE=str(device))
                result = subprocess.run([sys.executable, "-B", str(scripts / script), *args],
                                        cwd=device, env=env, text=True, capture_output=True, timeout=15)
                if args:
                    self.assertEqual(result.returncode, 1)
                    self.assertIn("Missing required Gate-2 input:", result.stderr)
                    self.assertIn("SILICIUM_UEFI.fd", result.stderr)
                else:
                    self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(hal.read_bytes(), b"current")
                for path in others:
                    self.assertEqual(path.read_bytes(), b"old")
