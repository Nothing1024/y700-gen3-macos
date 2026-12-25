#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compatibility archive entry point forwarding arm64e/macOS 27.3 storage builds to build-tb321fu-source-storage.py."""
from __future__ import annotations

import os
from pathlib import Path
import subprocess
import sys


def main() -> None:
    target = Path(__file__).resolve().with_name("build-tb321fu-source-storage.py")
    arch = os.environ.get("UNIXNU_XNU_ARCH", "")
    ios_ver = str(os.environ.get("UNIXNU_IOS_VERSION", ""))
    xnu_target = os.environ.get("UNIXNU_XNU_TARGET", "")
    if arch and arch != "arm64e" and xnu_target != "macosx" and not ios_ver.startswith("27"):
        raise SystemExit(
            "y700-gen3-macos targets arm64e macOS 27.3 (26C5035r) only; pass --os macos-27 to ./unixnu"
        )
    raise SystemExit(subprocess.call([sys.executable, str(target), *sys.argv[1:]]))


if __name__ == "__main__":
    main()
