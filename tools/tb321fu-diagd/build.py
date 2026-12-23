#!/usr/bin/env python3
"""Build and 4K-page ad-hoc codesign tb321fu-diagd + LaunchDaemon plist for macOS 27.3 (arm64e)."""
from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import plistlib
import re
import subprocess

HERE = Path(__file__).resolve().parent


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path, help="Staging output directory")
    args = parser.parse_args()
    out = args.output.resolve()
    bin_dir = out / "bin"
    daemons_dir = out / "Library/LaunchDaemons"
    bin_dir.mkdir(parents=True, exist_ok=True)
    daemons_dir.mkdir(parents=True, exist_ok=True)

    sdk = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()
    exe = bin_dir / "tb321fu-diagd"
    ent = out / "entitlements.plist"
    ent.write_bytes(plistlib.dumps({
        "platform-application": True,
        "com.apple.private.security.no-sandbox": True,
        "com.apple.private.security.no-container": True,
        "task_for_pid-allow": True,
        "com.apple.security.iokit-user-client-class": [
            "IOAccelerator",
            "AGXDeviceUserClient",
            "NativeAdrenoUserClient",
            "IOHIDLibUserClient",
            "RootDomainUserClient",
            "IOSurfaceRootUserClient",
        ],
    }, fmt=plistlib.FMT_XML))

    subprocess.run([
        "xcrun", "--sdk", "macosx", "clang",
        "-target", "arm64e-apple-macos27.0",
        "-isysroot", sdk,
        "-O2", "-fobjc-arc", "-Wall", "-Wextra", "-Werror", "-Wno-deprecated-declarations",
        "-Wl,-segalign,0x1000",
        "-framework", "Foundation",
        "-framework", "Metal",
        "-lz",
        "-framework", "CoreGraphics",
        "-framework", "VideoToolbox",
        "-framework", "CoreMedia",
        "-framework", "CoreVideo",
        "-framework", "CoreAudio",
        "-framework", "AudioToolbox",
        "-framework", "IOKit",
        str(HERE / "tb321fu-diagd.m"),
        "-o", str(exe),
    ], check=True)

    subprocess.run([
        "codesign", "--force", "--sign", "-",
        "--pagesize", "4096",
        "--generate-entitlement-der",
        "--entitlements", str(ent),
        "--identifier", "com.tb321fu.diagd",
        str(exe),
    ], check=True)
    subprocess.run(["codesign", "--verify", "--strict", str(exe)], check=True)
    detail = subprocess.run(["codesign", "--display", "--verbose=4", str(exe)],
                            check=True, capture_output=True, text=True).stderr
    m = re.search(r"^CDHash=([0-9a-f]{40})$", detail, re.M)
    if not m or "Page size=4096" not in detail:
        raise SystemExit(f"Invalid 4K signature on {exe}:\n{detail}")
    cdhash = m.group(1)

    plist_path = daemons_dir / "com.tb321fu.diagd.plist"
    plist_path.write_bytes(plistlib.dumps({
        "Label": "com.tb321fu.diagd",
        "ProgramArguments": ["/private/var/ngpu/bin/tb321fu-diagd"],
        "ProcessType": "Interactive",
        "RunAtLoad": True,
        "KeepAlive": {"SuccessfulExit": False},
        "UserName": "root",
        "StandardOutPath": "/private/var/log/tb321fu-diagd.log",
        "StandardErrorPath": "/private/var/log/tb321fu-diagd.log",
    }, fmt=plistlib.FMT_XML))

    report = {
        "executable": str(exe),
        "sha256": hashlib.sha256(exe.read_bytes()).hexdigest(),
        "cdhash": cdhash,
        "plist": str(plist_path),
    }
    (out / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
