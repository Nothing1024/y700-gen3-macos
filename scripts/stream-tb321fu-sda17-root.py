#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Safe 12-guard streaming writer of macOS 27.x userdata-root.img strictly to /dev/block/sda17 on TB321FU.

Enforces all TB321FU dual-boot non-negotiable redlines:
  - Always passes explicit `-s <serial>` to adb (never broadcasts to default device).
  - Refuses any path other than `/dev/block/sda17` (hard-blocks sda16 / Android userdata).
  - Verifies live model=TB321FU, expected serial, expected slot (default _b), PARTN=17, PARTNAME=unixnu,
    expected 512B start LBA, partition size >= image size (supports both 32 GiB and 150 GiB
    expanded sda17 layouts), unmounted status in /proc/mounts, and blockdev --getsize64.
  - Lossless `--preserve-data` mode (DEFAULT SAFE MODE): strictly enforces that the streamed
    System image fits entirely below `DATA_WINDOW_START_BYTES` (4K block 4297728 = 17,603,493,888 B)
    and NEVER touches PersistOverlay or APFS Data volume blocks.
  - Clearing PersistOverlay/Data superblocks requires explicit `--wipe-data` (mutually exclusive
    with `--preserve-data`).
  - Streams over `adb -s <serial> exec-in` and verifies full on-device SHA-256 readback against
    userdata-root.json.
"""
from __future__ import annotations

import argparse
from dataclasses import dataclass
import hashlib
import json
from pathlib import Path
import subprocess
import time

TARGET_DEV = "/dev/block/sda17"
CHUNK = 4 * 1024 * 1024  # 4 MiB
LBA_4K = 4096
# 4K block index inside sda17 where APFS Data / PersistOverlay begins on TB321FU.
DATA_WINDOW_START_4K = 4297728
DATA_WINDOW_START_BYTES = DATA_WINDOW_START_4K * LBA_4K  # 17,603,493,888 B
PERSIST_OVERLAY_START_4K = 4718487
PERSIST_OVERLAY_BLOCKS = 105
DEFAULT_32G_START_512 = 919812096   # 4K LBA 114976512 * 8
DEFAULT_32G_SIZE_512 = 67108864     # 34,359,738,368 B (32.000 GiB)


@dataclass(frozen=True)
class PartitionSnapshot:
    model: str
    serial: str
    slot: str
    uevent: str
    start512: int
    size512: int
    bdev_bytes: int
    mounts: str


def validate_target_device(target_dev: str) -> None:
    if target_dev != TARGET_DEV or "sda16" in target_dev:
        raise ValueError(f"FATAL GUARD: target must be {TARGET_DEV}, got {target_dev!r}")


def validate_stream_geometry(
    img_bytes: int,
    meta_bytes: int,
    header_magic: bytes,
    partition_bytes: int,
    preserve_data: bool,
    data_window_start_bytes: int = DATA_WINDOW_START_BYTES,
) -> int:
    """Validate image header, alignment, and non-overlap bounds. Returns 4 MiB chunk count."""
    if header_magic[:8] != b"SHNGROOT":
        raise ValueError("userdata-root.img missing SHNGROOT magic")
    if img_bytes <= 0 or img_bytes != meta_bytes:
        raise ValueError(f"Image size mismatch: file={img_bytes} meta={meta_bytes}")
    if img_bytes % CHUNK != 0:
        raise ValueError(f"Image size {img_bytes} is not a multiple of {CHUNK} B")
    if img_bytes >= partition_bytes:
        raise ValueError(f"Image size {img_bytes} exceeds partition capacity {partition_bytes}")
    if preserve_data and img_bytes > data_window_start_bytes:
        raise ValueError(
            f"LOSSY OVERLAP BLOCKED: --preserve-data requires image ({img_bytes} B) "
            f"<= data window start ({data_window_start_bytes} B)"
        )
    return img_bytes // CHUNK


def validate_live_guards(
    snap: PartitionSnapshot,
    expected_serial: str,
    expected_start_512: int,
    expected_size_512: int,
    expected_slot: str = "_b",
) -> None:
    """Enforce all 12 hardware, slot, GPT identity, geometry, and mount guards."""
    if not expected_serial or not expected_serial.strip():
        raise ValueError("Guard 0 failed: explicit device serial is required")
    if snap.model != "TB321FU":
        raise ValueError(f"Guard 1 failed: model={snap.model!r} != 'TB321FU'")
    if snap.serial != expected_serial:
        raise ValueError(f"Guard 2 failed: serial={snap.serial!r} != {expected_serial!r}")
    if snap.slot != expected_slot:
        raise ValueError(f"Guard 3 failed: slot={snap.slot!r} != {expected_slot!r}")
    if "PARTN=17" not in snap.uevent:
        raise ValueError("Guard 4 failed: PARTN=17 missing from uevent")
    if "PARTNAME=unixnu" not in snap.uevent:
        raise ValueError("Guard 5 failed: PARTNAME=unixnu missing from uevent")
    if "DEVNAME=sda17" not in snap.uevent:
        raise ValueError("Guard 6 failed: DEVNAME=sda17 missing from uevent")
    if snap.start512 != expected_start_512:
        raise ValueError(f"Guard 7 failed: start512={snap.start512} != {expected_start_512}")
    if snap.size512 != expected_size_512:
        raise ValueError(f"Guard 8 failed: size512={snap.size512} != {expected_size_512}")
    expected_bytes = expected_size_512 * 512
    if snap.bdev_bytes != expected_bytes:
        raise ValueError(f"Guard 9 failed: blockdev size={snap.bdev_bytes} != {expected_bytes}")
    if "sda17" in snap.mounts or "unixnu" in snap.mounts:
        raise ValueError("Guard 10 failed: sda17/unixnu appears mounted in /proc/mounts")


def adb_su(serial: str, cmd: str, timeout: int = 30) -> str:
    if not serial:
        raise SystemExit("FATAL GUARD: adb serial must be explicitly provided")
    if "sda16" in cmd:
        raise SystemExit("FATAL GUARD: sda16 mentioned in command")
    res = subprocess.run(
        ["adb", "-s", serial, "shell", f"su -c '{cmd}'"],
        capture_output=True, text=True, timeout=timeout,
    )
    if res.returncode != 0:
        raise SystemExit(f"adb su command failed ({cmd}): rc={res.returncode} stderr={res.stderr}")
    return res.stdout.strip()


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    ap = argparse.ArgumentParser(
        description="Safe 12-guard streaming writer of macOS 27.x userdata-root.img to TB321FU /dev/block/sda17"
    )
    ap.add_argument("--serial", required=True, help="Explicit adb device serial (always passed via -s)")
    ap.add_argument("--image", required=True, type=Path, help="Path to userdata-root.img")
    ap.add_argument("--meta", type=Path, default=None, help="Path to userdata-root.json (defaults beside --image)")
    ap.add_argument("--expected-slot", choices=("_a", "_b"), default="_b", help="Require this active slot without switching it")
    ap.add_argument("--target", default=TARGET_DEV, help="Target block device (hard-locked to /dev/block/sda17)")
    ap.add_argument("--expected-start-512", type=int, default=DEFAULT_32G_START_512,
                    help="Expected /sys/class/block/sda17/start (512B sectors)")
    ap.add_argument("--expected-size-512", type=int, default=DEFAULT_32G_SIZE_512,
                    help="Expected /sys/class/block/sda17/size (512B sectors; update after 150 GiB expansion)")
    mode = ap.add_mutually_exclusive_group()
    mode.add_argument("--preserve-data", action="store_true", default=True,
                      help="Lossless System-only flash: never wipes APFS Data or PersistOverlay (DEFAULT)")
    mode.add_argument("--wipe-data", action="store_true", default=False,
                      help="Fresh provision: also zero PersistOverlay & Data superblocks after streaming System")
    ap.add_argument("--dry-run", action="store_true", help="Run all 12 pre-write guards without writing any blocks")
    return ap.parse_args(argv)


def main(argv: list[str] | None = None) -> None:
    args = parse_args(argv)
    preserve_data = not args.wipe_data
    meta_path = args.meta if args.meta is not None else args.image.with_suffix(".json")

    try:
        validate_target_device(args.target)
    except ValueError as exc:
        raise SystemExit(str(exc)) from exc

    if not args.image.is_file() or not meta_path.is_file():
        raise SystemExit(f"Missing {args.image} or {meta_path}")

    meta = json.loads(meta_path.read_text())
    img_bytes = args.image.stat().st_size
    exp_sha = meta["image_sha256"]
    with args.image.open("rb") as f:
        hdr = f.read(16)

    expected_part_bytes = args.expected_size_512 * 512
    try:
        chunks_total = validate_stream_geometry(
            img_bytes=img_bytes,
            meta_bytes=int(meta["image_bytes"]),
            header_magic=hdr,
            partition_bytes=expected_part_bytes,
            preserve_data=preserve_data,
        )
    except ValueError as exc:
        raise SystemExit(str(exc)) from exc

    print(f"=== [1/4] Running 12 live hardware & GPT partition guards (preserve_data={preserve_data}) ===", flush=True)
    snap = PartitionSnapshot(
        model=adb_su(args.serial, "getprop ro.product.model"),
        serial=adb_su(args.serial, "getprop ro.serialno"),
        slot=adb_su(args.serial, "getprop ro.boot.slot_suffix"),
        uevent=adb_su(args.serial, "cat /sys/class/block/sda17/uevent"),
        start512=int(adb_su(args.serial, "cat /sys/class/block/sda17/start")),
        size512=int(adb_su(args.serial, "cat /sys/class/block/sda17/size")),
        bdev_bytes=int(adb_su(args.serial, "blockdev --getsize64 /dev/block/sda17")),
        mounts=adb_su(args.serial, "cat /proc/mounts"),
    )
    try:
        validate_live_guards(
            snap=snap,
            expected_serial=args.serial,
            expected_slot=args.expected_slot,
            expected_start_512=args.expected_start_512,
            expected_size_512=args.expected_size_512,
        )
    except ValueError as exc:
        raise SystemExit(str(exc)) from exc

    print(
        f"PASS all 12 pre-write guards: {snap.model} slot={snap.slot} sda17(unixnu) "
        f"start={snap.start512} size={snap.bdev_bytes} B chunks={chunks_total}",
        flush=True,
    )
    if args.dry_run:
        print("DRY-RUN complete: zero blocks written to device.", flush=True)
        return

    print(f"=== [2/4] Streaming {img_bytes} bytes ({chunks_total} x 4 MiB) -> {TARGET_DEV} ===", flush=True)
    t0 = time.time()
    proc = subprocess.Popen(
        ["adb", "-s", args.serial, "exec-in", f"su -c 'dd of={TARGET_DEV} bs={CHUNK} conv=notrunc,fsync status=none'"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    )
    assert proc.stdin is not None
    sent = 0
    stream_hash = hashlib.sha256()
    last_log = t0
    with args.image.open("rb") as f:
        while sent < img_bytes:
            buf = f.read(CHUNK)
            if not buf:
                break
            stream_hash.update(buf)
            proc.stdin.write(buf)
            sent += len(buf)
            now = time.time()
            if now - last_log >= 10.0 or sent == img_bytes:
                rate = (sent / (1024 * 1024)) / max(0.001, now - t0)
                pct = sent * 100.0 / img_bytes
                print(f"  streamed {sent >> 20}/{img_bytes >> 20} MiB ({pct:.1f}%) @ {rate:.1f} MiB/s", flush=True)
                last_log = now
    proc.stdin.close()
    _out_b, err_b = proc.communicate(timeout=120)
    if proc.returncode != 0 or sent != img_bytes:
        raise SystemExit(f"Stream write failed: rc={proc.returncode} sent={sent} err={err_b.decode(errors='replace')}")
    if stream_hash.hexdigest() != exp_sha:
        raise SystemExit(f"Local stream hash mismatch: {stream_hash.hexdigest()} != {exp_sha}")
    print(f"Stream write complete in {time.time() - t0:.1f}s!", flush=True)

    if preserve_data:
        print("=== [3/4] --preserve-data active: skipping Data & PersistOverlay superblock wipe ===", flush=True)
        adb_su(args.serial, "sync", timeout=30)
    else:
        print("=== [3/4] --wipe-data active: clearing stale PersistOverlay & Data headers inside sda17 tail ===", flush=True)
        adb_su(
            args.serial,
            f"dd if=/dev/zero of={TARGET_DEV} bs=4096 seek={DATA_WINDOW_START_4K} count=4096 conv=notrunc,fsync status=none",
            timeout=60,
        )
        adb_su(
            args.serial,
            f"dd if=/dev/zero of={TARGET_DEV} bs=4096 seek={PERSIST_OVERLAY_START_4K} count={PERSIST_OVERLAY_BLOCKS} conv=notrunc,fsync status=none",
            timeout=60,
        )
        adb_su(args.serial, "sync", timeout=30)

    print(f"=== [4/4] On-device full {chunks_total}-chunk SHA-256 readback verification ===", flush=True)
    tv = time.time()
    rb = adb_su(args.serial, f"dd if={TARGET_DEV} bs={CHUNK} count={chunks_total} status=none | sha256sum", timeout=300)
    got_sha = rb.split()[0].strip()
    print(f"  expected sha256:  {exp_sha}", flush=True)
    print(f"  on-device sha256: {got_sha} ({time.time() - tv:.1f}s)", flush=True)
    if got_sha != exp_sha:
        raise SystemExit(f"ON-DEVICE SHA256 MISMATCH: {got_sha} != {exp_sha}")
    print("SUCCESS: /dev/block/sda17 provisioned and 100% bit-for-bit verified!", flush=True)


if __name__ == "__main__":
    main()
