#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Stage `.cache/QcomIris-work`, `.cache/QcaBluetooth-work`, and `.cache/tb321fu-ath12k-build/objects` for kernel builds.

`scripts/build-tb321fu-macos27.py` compiles Iris33 VPU, WCN7850 Wi-Fi (Ath12kWifi), and WCN7850 Bluetooth
(QcaBluetooth) objects from staged `.cache/` working trees so that upstream checkouts under `../refs/`
remain clean and unmodified. This helper prepares all three deterministically from `../refs/*` and is
auto-invoked by `build-tb321fu-macos27.py` on a fresh clone whenever any of the three directories is absent.
"""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve()
DEVICE = Path(os.environ.get("UNIXNU_DEVICE", str(HERE.parents[1]))).resolve()
WORKSPACE = DEVICE.parent
SHENG_ROOT = WORKSPACE / "refs/UniXNU-sheng"
CAIHONG_ROOT = WORKSPACE / "refs/UniXNU-caihong"
QBT_ROOT = WORKSPACE / "refs/QcaBluetooth"

IRIS_WORK = DEVICE / ".cache/QcomIris-work"
BT_WORK = DEVICE / ".cache/QcaBluetooth-work"
ATH12K_OBJ_DIR = DEVICE / ".cache/tb321fu-ath12k-build/objects"

IRIS_PATCHES = (
    "caihong-hfi-queues.patch",
    "caihong-vpu33.patch",
    "caihong-codec-fixes.patch",
    "caihong-av1-decode.patch",
)


def stage_qcom_iris(force: bool = False) -> None:
    sentinel = IRIS_WORK / "deps/linux/drivers/media/platform/qcom/iris/iris_vpu_buffer.c"
    if not force and (IRIS_WORK / "kernel/VtParavirt.cpp").is_file() and sentinel.is_file():
        print(f"[OK] QcomIris-work already staged at {IRIS_WORK}")
        return

    sheng_iris = SHENG_ROOT / "drivers/QcomIris"
    patch_dir = DEVICE / "patches/iris33" if (DEVICE / "patches/iris33/caihong-vpu33.patch").is_file() else CAIHONG_ROOT / "patches/iris33"
    if not (sheng_iris / "tools/fetch-sources.py").is_file():
        raise SystemExit(f"Missing QcomIris tree at {sheng_iris} (check refs/UniXNU-sheng)")
    if not (patch_dir / "caihong-codec-fixes.patch").is_file():
        raise SystemExit(f"Missing Iris33 patch set at {patch_dir}")

    if IRIS_WORK.exists():
        shutil.rmtree(IRIS_WORK)
    IRIS_WORK.parent.mkdir(parents=True, exist_ok=True)
    shutil.copytree(sheng_iris, IRIS_WORK)

    for patch_name in IRIS_PATCHES:
        pfile = (
            DEVICE / "patches/iris33" / patch_name
            if (DEVICE / "patches/iris33" / patch_name).is_file()
            else patch_dir / patch_name
        )
        subprocess.run(["patch", "--silent", "--batch", "--fuzz=0", "-p1", "-i", str(pfile)], cwd=IRIS_WORK, check=True)

    subprocess.run([sys.executable, str(IRIS_WORK / "tools/fetch-sources.py")], cwd=IRIS_WORK, check=True)
    if not sentinel.is_file():
        raise SystemExit(f"QcomIris fetch-sources.py did not populate {sentinel}")
    print(f"[OK] Staged QcomIris-work at {IRIS_WORK}")


def stage_qca_bluetooth(force: bool = False) -> None:
    required = ("src/qbt_tty.c", "out/linux/btqca.c", "out/linux/btqca.h")
    if not force and all((BT_WORK / name).is_file() for name in required):
        print(f"[OK] QcaBluetooth-work already staged at {BT_WORK}")
        return

    tty_patch = (
        DEVICE / "patches/bluetooth/qbt_tty.patch"
        if (DEVICE / "patches/bluetooth/qbt_tty.patch").is_file()
        else CAIHONG_ROOT / "patches/bluetooth/qbt_tty.patch"
    )
    if not (QBT_ROOT / "tools/prepare-linux.py").is_file():
        raise SystemExit(f"Missing refs/QcaBluetooth at {QBT_ROOT}")
    if not tty_patch.is_file():
        raise SystemExit(f"Missing Bluetooth TTY patch at {tty_patch}")

    if BT_WORK.exists():
        shutil.rmtree(BT_WORK)
    BT_WORK.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(["git", "clone", str(QBT_ROOT), str(BT_WORK)], check=True)
    subprocess.run([sys.executable, str(BT_WORK / "tools/prepare-linux.py")], cwd=BT_WORK, check=True)

    patched_tty = subprocess.check_output(
        ["patch", "--silent", "--batch", "--fuzz=0", "--output=-", str(BT_WORK / "src/qbt_tty.c"), str(tty_patch)]
    )
    (BT_WORK / "src/qbt_tty.c").write_bytes(patched_tty)
    print(f"[OK] Staged QcaBluetooth-work at {BT_WORK}")


def stage_ath12k(force: bool = False) -> None:
    existing = sorted(ATH12K_OBJ_DIR.glob("*.o")) if ATH12K_OBJ_DIR.is_dir() else []
    if not force and len(existing) > 10:
        print(f"[OK] Ath12kWifi objects already staged ({len(existing)} objects in {ATH12K_OBJ_DIR})")
        return

    builder = DEVICE / "scripts/build-tb321fu-ath12k.py"
    if not builder.is_file():
        builder = HERE.with_name("build-tb321fu-ath12k.py")
    env = {k: v for k, v in os.environ.items() if k != "SDKROOT"}
    env["UNIXNU_DEVICE"] = str(DEVICE)
    subprocess.run([sys.executable, str(builder)], env=env, check=True)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--force", action="store_true", help="Rebuild all three staged driver directories from scratch")
    ap.add_argument("--skip-ath12k", action="store_true", help="Only stage QcomIris-work and QcaBluetooth-work sources")
    args = ap.parse_args()

    stage_qcom_iris(force=args.force)
    stage_qca_bluetooth(force=args.force)
    if not args.skip_ath12k:
        stage_ath12k(force=args.force)


if __name__ == "__main__":
    main()
