#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check a Gate-2 live image against trusted pack reports before reusing APFS Data.

Use the report from the working installation and the report shipped with the
candidate. This offline check cannot authenticate reports or inspect the tablet.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import sys


def read_live(path: Path) -> tuple[str, str, str]:
    report = json.loads(path.read_text(encoding="utf-8"))
    try:
        seed = report["data_seed_sha256"]
        live = report["variants"]["live"]
        digest = live["image_sha256"]
        args = live["kernel_args"]
    except (KeyError, TypeError) as exc:
        raise ValueError(f"{path.name} lacks a complete Gate-2 live report") from exc
    for name, value in (("data_seed_sha256", seed), ("image_sha256", digest)):
        if not isinstance(value, str) or not re.fullmatch(r"[0-9a-f]{64}", value):
            raise ValueError(f"{path.name} has an invalid {name}")
    if not isinstance(args, str):
        raise ValueError(f"{path.name} lacks live kernel arguments")

    settings = {}
    for arg in args.split():
        key, _, value = arg.partition("=")
        if key in ("data-reset", "data-persist", "log-reserve"):
            if not value or (key in settings and settings[key] != value):
                raise ValueError(f"{path.name} has an ambiguous {key}")
            settings[key] = value
    if settings.get("data-reset", "0") != "0":
        raise ValueError(f"{path.name} requests data-reset in its live variant")
    if settings.get("data-persist") != "2":
        raise ValueError(f"{path.name} requires data-persist=2 for writable Data")
    # ShengUfs places the store below a default 1024 MiB reserve, even with logging off.
    return digest, seed, settings.get("log-reserve", "1024")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--current-report", required=True, type=Path, help="Known working *_report.json")
    parser.add_argument("--report", required=True, type=Path, help="Candidate *_report.json")
    parser.add_argument("--image", required=True, type=Path, help="Selected live .img")
    args = parser.parse_args(argv)
    try:
        _, previous_seed, previous_reserve = read_live(args.current_report)
        expected, seed, reserve = read_live(args.report)
        digest = hashlib.sha256()
        with args.image.open("rb") as image:
            while chunk := image.read(1024 * 1024):
                digest.update(chunk)
        if digest.hexdigest() != expected:
            raise ValueError("Selected image does not match the live SHA-256. Check for initdata or a stale report.")
        if seed != previous_seed:
            raise ValueError("Data seed changed. Repack with the original --data-seed.")
        if reserve != previous_reserve:
            raise ValueError("Different log-reserve settings can move the Data store.")
    except (OSError, ValueError) as exc:
        print(f"FAIL {exc}", file=sys.stderr)
        return 1
    print(f"PASS selected live SHA-256 {expected}, matching Data seed and store settings")
    return 0


if __name__ == "__main__":
    sys.exit(main())
