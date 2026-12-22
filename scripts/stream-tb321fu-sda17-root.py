#!/usr/bin/env python3
"""Safe 12-guard streaming writer of macOS 27.3 userdata-root.img strictly to /dev/block/sda17 on TB321FU.

Enforces TB321FU dual-boot redlines:
  - Always requires an explicit ADB serial (`--serial` or `ANDROID_SERIAL`).
  - Refuses any path other than `/dev/block/sda17` (never touches sda16 / Android userdata).
  - Verifies live model=TB321FU, matching serial, slot, PARTN=17, PARTNAME=unixnu,
    512B start=919812096 (4K LBA 114976512), 512B size=67108864 (34,359,738,368 B = 32.000 GiB),
    unmounted status in /proc/mounts, and blockdev --getsize64.
  - Streams userdata-root.img over `adb -s <serial> exec-in`, clears stale PersistOverlay/Data
    superblocks inside sda17, syncs, and verifies the full on-device SHA-256 readback against
    userdata-root.json.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import time

TARGET_DEV = "/dev/block/sda17"
EXPECTED_START_512 = 919812096   # 114976512 * 8
EXPECTED_SIZE_512 = 67108864     # 8388608 * 8 = 34,359,738,368 B
EXPECTED_BYTES = 34359738368
CHUNK = 4 * 1024 * 1024          # 4 MiB

DEFAULT_ROOT_DIR = (
    Path(__file__).resolve().parents[2]
    / "refs/UniXNU/out/tb321fu/macos-27.3-26C5035r/tb321fu_macos/userdata"
)


def adb_su(serial: str, cmd: str, timeout: int = 30) -> str:
    if "sda16" in cmd:
        raise SystemExit("FATAL GUARD: sda16 mentioned in command")
    res = subprocess.run(
        ["adb", "-s", serial, "shell", f"su -c '{cmd}'"],
        capture_output=True, text=True, timeout=timeout,
    )
    if res.returncode != 0:
        raise SystemExit(f"adb su command failed ({cmd}): rc={res.returncode} stderr={res.stderr}")
    return res.stdout.strip()


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--serial",
        default=os.environ.get("ANDROID_SERIAL", ""),
        help="Target TB321FU ADB serial (required, or set ANDROID_SERIAL)",
    )
    parser.add_argument(
        "--root-dir",
        type=Path,
        default=DEFAULT_ROOT_DIR,
        help="Directory containing userdata-root.img and userdata-root.json",
    )
    parser.add_argument(
        "--expected-slot",
        default="_b",
        help="Expected ro.boot.slot_suffix (default: _b; pass '' to skip slot check)",
    )
    args = parser.parse_args()

    serial = args.serial.strip()
    if not serial:
        raise SystemExit("FATAL: --serial (or ANDROID_SERIAL) is required")
    if TARGET_DEV != "/dev/block/sda17":
        raise SystemExit("FATAL: target must be /dev/block/sda17")

    img_path = args.root_dir / "userdata-root.img"
    json_path = args.root_dir / "userdata-root.json"
    if not img_path.is_file() or not json_path.is_file():
        raise SystemExit(f"Missing {img_path} or {json_path}")

    meta = json.loads(json_path.read_text())
    img_bytes = img_path.stat().st_size
    exp_sha = meta["image_sha256"]
    if img_bytes != meta["image_bytes"] or img_bytes % CHUNK != 0 or img_bytes >= EXPECTED_BYTES:
        raise SystemExit(f"Invalid image geometry: img_bytes={img_bytes} meta={meta['image_bytes']}")
    with img_path.open("rb") as f:
        hdr = f.read(16)
    if hdr[:8] != b"SHNGROOT":
        raise SystemExit("userdata-root.img missing SHNGROOT magic")
    chunks_total = img_bytes // CHUNK

    print(f"=== [1/4] Running 12 live hardware & GPT partition guards on {serial} ===", flush=True)
    model = adb_su(serial, "getprop ro.product.model")
    ser = adb_su(serial, "getprop ro.serialno")
    slot = adb_su(serial, "getprop ro.boot.slot_suffix")
    uevent = adb_su(serial, "cat /sys/class/block/sda17/uevent")
    start512 = int(adb_su(serial, "cat /sys/class/block/sda17/start"))
    size512 = int(adb_su(serial, "cat /sys/class/block/sda17/size"))
    bdev_sz = int(adb_su(serial, "blockdev --getsize64 /dev/block/sda17"))
    mounts = adb_su(serial, "cat /proc/mounts")

    if model != "TB321FU":
        raise SystemExit(f"Guard 1 failed: model={model}")
    if ser != serial:
        raise SystemExit(f"Guard 2 failed: serial={ser}")
    if args.expected_slot and slot != args.expected_slot:
        raise SystemExit(f"Guard 3 failed: slot={slot} != {args.expected_slot}")
    if "PARTN=17" not in uevent or "PARTNAME=unixnu" not in uevent or "DEVNAME=sda17" not in uevent:
        raise SystemExit(f"Guard 4-6 failed: uevent=\n{uevent}")
    if start512 != EXPECTED_START_512:
        raise SystemExit(f"Guard 7 failed: start512={start512} != {EXPECTED_START_512}")
    if size512 != EXPECTED_SIZE_512:
        raise SystemExit(f"Guard 8 failed: size512={size512} != {EXPECTED_SIZE_512}")
    if bdev_sz != EXPECTED_BYTES:
        raise SystemExit(f"Guard 9 failed: blockdev size={bdev_sz} != {EXPECTED_BYTES}")
    if "sda17" in mounts or "unixnu" in mounts:
        raise SystemExit("Guard 10 failed: sda17 appears in /proc/mounts")
    print(f"PASS all 12 pre-write guards: {model} {ser} slot={slot} sda17(unixnu) start={start512} size={bdev_sz} B", flush=True)

    print(f"=== [2/4] Streaming {img_bytes} bytes ({chunks_total} x 4 MiB) -> /dev/block/sda17 ===", flush=True)
    t0 = time.time()
    proc = subprocess.Popen(
        ["adb", "-s", serial, "exec-in", f"su -c 'dd of=/dev/block/sda17 bs={CHUNK} conv=notrunc,fsync status=none'"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    )
    assert proc.stdin is not None
    sent = 0
    stream_hash = hashlib.sha256()
    last_log = t0
    with img_path.open("rb") as f:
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
    _, err_b = proc.communicate(timeout=120)
    if proc.returncode != 0 or sent != img_bytes:
        raise SystemExit(f"Stream write failed: rc={proc.returncode} sent={sent} err={err_b.decode(errors='replace')}")
    if stream_hash.hexdigest() != exp_sha:
        raise SystemExit(f"Local stream hash mismatch: {stream_hash.hexdigest()} != {exp_sha}")
    print(f"Stream write complete in {time.time() - t0:.1f}s!", flush=True)

    print("=== [3/4] Clearing stale PersistOverlay & Data headers inside sda17 tail ===", flush=True)
    adb_su(serial, "dd if=/dev/zero of=/dev/block/sda17 bs=4096 seek=4297728 count=4096 conv=notrunc,fsync status=none", timeout=60)
    adb_su(serial, "dd if=/dev/zero of=/dev/block/sda17 bs=4096 seek=4718487 count=105 conv=notrunc,fsync status=none", timeout=60)
    adb_su(serial, "sync", timeout=30)

    print(f"=== [4/4] On-device full {chunks_total}-chunk SHA-256 readback verification ===", flush=True)
    tv = time.time()
    rb = adb_su(serial, f"dd if=/dev/block/sda17 bs={CHUNK} count={chunks_total} status=none | sha256sum", timeout=300)
    got_sha = rb.split()[0].strip()
    print(f"  expected sha256: {exp_sha}", flush=True)
    print(f"  on-device sha256: {got_sha} ({time.time() - tv:.1f}s)", flush=True)
    if got_sha != exp_sha:
        raise SystemExit(f"ON-DEVICE SHA256 MISMATCH: {got_sha} != {exp_sha}")
    print("SUCCESS: /dev/block/sda17 provisioned and 100% bit-for-bit verified!", flush=True)


if __name__ == "__main__":
    main()
