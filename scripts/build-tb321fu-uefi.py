#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Overlay TB321FU's Mu-Silicium board package (`tb321fuPkg`) and build `SILICIUM_UEFI.fd` + `TianoCompress`.

Why this script exists (GitHub Issue #1):
  `scripts/pack-tb321fu-macos27-gate2.py` embeds `../mu-silicium/Build/tb321fuPkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd`
  (`0x300000` bytes at PA `0xA7100000`) and calls `../mu-silicium/Mu_Basecore/BaseTools/Source/C/bin/TianoCompress`.
  This repository ships the full open-source `Platforms/Lenovo/tb321fuPkg` and `Resources/Configs/tb321fu.toml`
  under `firmware/mu-silicium/`; this helper overlays them into `../mu-silicium` and drives the EDK II build via
  `../refs/UniXNU/unixnu build firmware`.
"""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve()
REPO = HERE.parents[1]
OVERLAY_ROOT = REPO / "firmware/mu-silicium"
DEFAULT_UEFI = REPO.parent / "mu-silicium"
DEFAULT_UNIXNU = REPO.parent / "refs/UniXNU"
EXPECTED_FD_BYTES = 0x300000  # 3 MiB


def overlay_board_package(uefi_dir: Path) -> list[str]:
    if not (OVERLAY_ROOT / "Platforms/Lenovo/tb321fuPkg/tb321fu.dsc").is_file():
        raise SystemExit(f"Missing shipped tb321fuPkg overlay under {OVERLAY_ROOT}")
    if not (uefi_dir / "Silicon/Qualcomm").is_dir():
        raise SystemExit(
            f"Mu-Silicium tree not found at {uefi_dir}\n"
            f"Run `python3 scripts/sync-tb321fu-deps.py --sync` first to clone uefi-sheng + submodules."
        )
    installed: list[str] = []
    for src in sorted(p for p in OVERLAY_ROOT.rglob("*") if p.is_file() and p.name != "README.md"):
        rel = src.relative_to(OVERLAY_ROOT)
        dst = uefi_dir / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(src, dst)
        installed.append(rel.as_posix())
    return installed


def ensure_basetools(edk2_dir: Path) -> None:
    tiano = edk2_dir / "BaseTools/Source/C/bin/TianoCompress"
    genfw = edk2_dir / "BaseTools/Source/C/bin/GenFw"
    if tiano.is_file() and genfw.is_file():
        return
    if not (edk2_dir / "BaseTools/Source/C/Makefile").is_file():
        raise SystemExit(
            f"Mu_Basecore not found at {edk2_dir} (run `python3 scripts/sync-tb321fu-deps.py --sync`)"
        )
    jobs = os.cpu_count() or 4
    env = {k: v for k, v in os.environ.items() if k != "SDKROOT"}
    print(f"[..] Building EDK II BaseTools (GenFw + TianoCompress) in {edk2_dir / 'BaseTools/Source/C'} ...", flush=True)
    subprocess.run(["make", "-C", str(edk2_dir / "BaseTools/Source/C"), f"-j{jobs}"], env=env, check=True)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--uefi-dir", type=Path, default=DEFAULT_UEFI, help="Path to ../mu-silicium checkout")
    ap.add_argument("--unixnu-dir", type=Path, default=DEFAULT_UNIXNU, help="Path to ../refs/UniXNU checkout")
    ap.add_argument(
        "--sync-only",
        action="store_true",
        help="Only overlay Platforms/Lenovo/tb321fuPkg and Resources/Configs/tb321fu.toml into ../mu-silicium",
    )
    ap.add_argument(
        "--cmd-len",
        type=int,
        default=32768,
        help="EDK II `build --cmd-len` threshold to avoid broken response-file splitting on long workspace paths (default: 32768)",
    )
    args = ap.parse_args()

    uefi_dir = args.uefi_dir.resolve()
    installed = overlay_board_package(uefi_dir)
    print(f"[OK] Installed {len(installed)} TB321FU UEFI board files into {uefi_dir}")
    if args.sync_only:
        return

    edk2_dir = uefi_dir / "Mu_Basecore"
    ensure_basetools(edk2_dir)

    unixnu_dir = args.unixnu_dir.resolve()
    if not (unixnu_dir / "unixnu").is_file():
        raise SystemExit(f"UniXNU CLI not found at {unixnu_dir / 'unixnu'}")

    env = {k: v for k, v in os.environ.items() if k != "SDKROOT"}
    env["UNIXNU_UEFI"] = str(uefi_dir)
    for llvm_dir in ("/opt/homebrew/opt/llvm/bin", "/usr/local/opt/llvm/bin"):
        if (Path(llvm_dir) / "clang").is_file():
            env["PATH"] = f"{llvm_dir}:{env.get('PATH', '')}"
            env.setdefault("CLANG_BIN", f"{llvm_dir}/")
            break

    with tempfile.TemporaryDirectory(prefix="tb321fu-edk2-hook-") as hook_dir:
        if args.cmd_len and args.cmd_len > 0:
            # UniXNU's firmware.py invokes `BaseTools/BinWrappers/PosixLike/build` with `PYTHON_COMMAND=python3`
            # and no `--cmd-len` (leaving EDK II's Windows-era 4096-char default, which splits deep workspace
            # paths into cc_resp.txt). Prepend a `python3` exec-shim onto PATH that appends `--cmd-len <N>`
            # exclusively to EDK II `Source/Python/build/build.py` while keeping `Mu_Basecore` 100% git-clean.
            py_shim = Path(hook_dir) / "python3"
            py_shim.write_text(
                f"#!{sys.executable}\n"
                "import os, sys\n"
                f"real_py = {sys.executable!r}\n"
                "argv = list(sys.argv[1:])\n"
                "if any(a.replace('\\\\', '/').endswith('/Source/Python/build/build.py') for a in argv):\n"
                "    if '--cmd-len' not in argv and '-l' not in argv:\n"
                f"        argv.extend(['--cmd-len', '{int(args.cmd_len)}'])\n"
                "os.execv(real_py, [real_py, *argv])\n",
                encoding="utf-8",
            )
            py_shim.chmod(0o755)
            env["PATH"] = f"{hook_dir}:{env.get('PATH', '')}"

        subprocess.run(
            [sys.executable, "./unixnu", "build", "firmware", "-D", str(REPO), "--os", "macos-27", "--uefi", str(uefi_dir)],
            cwd=unixnu_dir,
            env=env,
            check=True,
        )
    fd_path = uefi_dir / "Build/tb321fuPkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd"
    if not fd_path.is_file() or fd_path.stat().st_size != EXPECTED_FD_BYTES:
        raise SystemExit(f"Expected {EXPECTED_FD_BYTES:#x}-byte SILICIUM_UEFI.fd at {fd_path}")
    print(f"[OK] Built {fd_path} ({fd_path.stat().st_size:,} bytes)")


if __name__ == "__main__":
    main()
