#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build and stage Gate-2 userspace/firmware addon directories required by `pack-tb321fu-macos27-gate2.py`.

Stages under `<device-repo>/.cache/`:
  1. `tb321fu-absent-stage/bin/unixnu-absentd`               (4 KiB-signed Mach-O from `refs/UniXNU/scripts/absent-service/absentd.c`)
  2. `tb321fu-diagd-stage/`                                  (4 KiB-signed `tb321fu-diagd` + plist via `tools/tb321fu-diagd/build.py`)
  3. `tb321fu-audio-hal-stage/ShengAudio.driver`             (4 KiB-signed CoreAudio HAL via `refs/UniXNU-sheng/scripts/build-sheng-audio-hal.py`)
  4. `tb321fu-iris-fw-stage/firmware/qcom/sm8650/tb321fu/`   (`vpu33_4v.mbn` from `../vendor_blobs/staged/`)
  5. `tb321fu-bt-fw-stage/firmware/qca/`                     (`hmtbtfw20.tlv` + `hmtnv20.bin` from `../vendor_blobs/staged/`)
  6. `tb321fu-lpass-fw-stage/firmware/lpass/`                (`adsp.mbn` + `adsp_dtb.mbn` if extracted under `../vendor_blobs/`)
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve()
DEVICE = Path(os.environ.get("UNIXNU_DEVICE", str(HERE.parents[1]))).resolve()
WORKSPACE = DEVICE.parent
CORE = WORKSPACE / "refs/UniXNU"
SHENG = WORKSPACE / "refs/UniXNU-sheng"
BLOBS = WORKSPACE / "vendor_blobs"
CACHE = DEVICE / ".cache"


def clean_env() -> dict[str, str]:
    env = dict(os.environ)
    env.pop("SDKROOT", None)
    return env


def build_absentd(force: bool = False) -> None:
    out = CACHE / "tb321fu-absent-stage"
    exe = out / "bin/unixnu-absentd"
    if not force and exe.is_file():
        print(f"[OK] unixnu-absentd already staged at {exe}")
        return

    src = CORE / "scripts/absent-service/absentd.c"
    if not src.is_file():
        raise SystemExit(f"Missing absentd.c at {src} (check refs/UniXNU)")

    env = clean_env()
    sdk = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True, env=env).strip()
    exe.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(
        [
            "xcrun", "--sdk", "macosx", "clang",
            "-target", "arm64e-apple-macos27.0",
            "-isysroot", sdk,
            "-O2", "-Wall", "-Wextra", "-Werror",
            "-Wl,-segalign,0x1000",
            "-fblocks",
            "-framework", "CoreFoundation",
            "-o", str(exe),
            str(src),
        ],
        env=env,
        check=True,
    )
    subprocess.run(["xcrun", "strip", "-x", str(exe)], env=env, check=True)
    subprocess.run(
        ["codesign", "--force", "--sign", "-", "--pagesize", "4096", "--identifier", "org.unixnu.absentd", str(exe)],
        env=env,
        check=True,
    )
    subprocess.run(["codesign", "--verify", "--strict", str(exe)], env=env, check=True)
    detail = subprocess.run(
        ["codesign", "--display", "--verbose=4", str(exe)], env=env, check=True, capture_output=True, text=True
    ).stderr
    m = re.search(r"^CDHash=([0-9a-f]{40})$", detail, re.M)
    if not m or "Page size=4096" not in detail:
        raise SystemExit(f"Invalid 4K signature on {exe}:\n{detail}")
    sha = hashlib.sha256(exe.read_bytes()).hexdigest()
    (out / "report.json").write_text(
        json.dumps({"built": True, "target": "macos27", "cdhash": m.group(1), "files": {"bin/unixnu-absentd": sha}}, indent=2) + "\n"
    )
    print(f"[OK] Built & 4K-signed unixnu-absentd (cdhash={m.group(1)})")


def build_diagd(force: bool = False) -> None:
    out = CACHE / "tb321fu-diagd-stage"
    if not force and (out / "bin/tb321fu-diagd").is_file() and (out / "Library/LaunchDaemons/com.tb321fu.diagd.plist").is_file():
        print(f"[OK] tb321fu-diagd already staged at {out}")
        return
    script = DEVICE / "tools/tb321fu-diagd/build.py"
    subprocess.run([sys.executable, str(script), str(out)], env=clean_env(), check=True)


def build_audio_hal(force: bool = False) -> None:
    out = CACHE / "tb321fu-audio-hal-stage"
    if not force and (out / "ShengAudio.driver/Contents/MacOS/ShengAudio").is_file():
        print(f"[OK] ShengAudio.driver already staged at {out}")
        return
    script = SHENG / "scripts/build-sheng-audio-hal.py"
    if not script.is_file():
        raise SystemExit(f"Missing ShengAudio builder at {script} (check refs/UniXNU-sheng)")
    subprocess.run([sys.executable, str(script), str(out), "arm64e-apple-macos27.0"], env=clean_env(), check=True)


def _find_blob(*rel_candidates: str) -> Path | None:
    for rel in rel_candidates:
        p = BLOBS / rel
        if p.is_file():
            return p
    return None


def stage_optional_firmwares() -> None:
    # 1. Iris33 VPU firmware
    vpu = _find_blob("staged/vpu/vpu33_4v.mbn", "vendor_extracted/firmware/vpu33_4v.mbn")
    if vpu:
        dst = CACHE / "tb321fu-iris-fw-stage/firmware/qcom/sm8650/tb321fu/vpu33_4v.mbn"
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(vpu, dst)
        print(f"[OK] Staged Iris33 firmware -> {dst.relative_to(DEVICE)}")

    # 2. WCN7850 Bluetooth firmware + Kirby board NVM
    tlv = _find_blob("staged/bluetooth/hmtbtfw20.tlv")
    nvm = _find_blob(
        "staged/bluetooth/hmtnv20_Kirby_prc.bin",
        "staged/bluetooth/hmtnv20.bin",
        "staged/bluetooth/hmtnv20.b104",
        "staged/bluetooth/hmtnv20.b0202",
    )
    if tlv and nvm:
        bt_dir = CACHE / "tb321fu-bt-fw-stage/firmware/qca"
        bt_dir.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(tlv, bt_dir / "hmtbtfw20.tlv")
        shutil.copyfile(nvm, bt_dir / "hmtnv20.bin")
        print(f"[OK] Staged Bluetooth firmware ({nvm.name} -> hmtnv20.bin) -> {bt_dir.relative_to(DEVICE)}")

    # 3. Optional ADSP LPASS audio/sensor firmware (adsp.mbn + adsp_dtb.mbn)
    adsp = _find_blob("staged/lpass/adsp.mbn", "staged/audio/adsp.mbn")
    adsp_dtb = _find_blob("staged/lpass/adsp_dtb.mbn", "staged/audio/adsp_dtb.mbn")
    if adsp and adsp_dtb:
        lpass_dir = CACHE / "tb321fu-lpass-fw-stage/firmware/lpass"
        lpass_dir.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(adsp, lpass_dir / "adsp.mbn")
        shutil.copyfile(adsp_dtb, lpass_dir / "adsp_dtb.mbn")
        print(f"[OK] Staged LPASS ADSP firmware -> {lpass_dir.relative_to(DEVICE)}")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--force", action="store_true", help="Force rebuild of all userspace addon binaries")
    args = ap.parse_args()

    build_absentd(force=args.force)
    build_diagd(force=args.force)
    # The HAL and the kernel share ShengAudioAbi.h. A cached HAL can target another pin.
    build_audio_hal(force=True)
    stage_optional_firmwares()


if __name__ == "__main__":
    main()
