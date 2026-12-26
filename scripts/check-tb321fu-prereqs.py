#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""100% read-only prerequisite & health checker for Lenovo Legion Y700 Gen 3 (TB321FU / kirby).

Never writes to any partition, never reboots, never modifies slot flags.
Verifies host tools, explicit multi-device serial selection, Android ADB or Bootloader Fastboot
preconditions, sda17 (unixnu) dynamic 32-150 GiB bounds, backup completeness, and boot image metadata.
"""
from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
from typing import Any

# TB321FU LUN0 4 KiB LBA hard-lock window matching package/Tb321fuPartition.h
SDA17_MIN_FIRST_4K = 84_043_520     # 150.000 GiB lower bound
SDA17_MAX_FIRST_4K = 114_976_512    # 32.000 GiB upper bound
SDA17_EXPECTED_LAST_4K = 123_365_119
BOOT_PART_EXPECTED_BYTES = 0x6000000      # 96.00 MiB
RECOVERY_PART_EXPECTED_BYTES = 0x6400000  # 100.00 MiB

MANDATORY_BACKUP_IDENTITY = (
    "persist.img",
    "fsg.img",
    "modemst1.img",
    "modemst2.img",
    "devinfo.img",
    "sda-gpt-primary.bin",
    "sda-gpt-backup.bin",
)


def run_cmd(cmd: list[str], timeout: float = 8.0) -> tuple[int, str, str]:
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        return p.returncode, p.stdout, p.stderr
    except FileNotFoundError:
        return 127, "", f"not found: {cmd[0]}"
    except subprocess.TimeoutExpired:
        return 124, "", f"timeout after {timeout}s"


def parse_adb_devices(output: str) -> list[tuple[str, str]]:
    out: list[tuple[str, str]] = []
    for line in output.splitlines():
        line = line.strip()
        if not line or line.startswith("List of devices") or line.startswith("*"):
            continue
        parts = line.split()
        if len(parts) >= 2:
            out.append((parts[0], parts[1]))
    return out


def parse_fastboot_devices(output: str) -> list[tuple[str, str]]:
    out: list[tuple[str, str]] = []
    for line in output.splitlines():
        line = line.strip()
        if not line:
            continue
        parts = line.split()
        if len(parts) >= 2:
            out.append((parts[0], parts[1]))
    return out


def parse_fastboot_var(output: str, key: str) -> str | None:
    pattern = re.compile(rf"^\s*{re.escape(key)}\s*:\s*(.*?)\s*$", re.MULTILINE)
    m = pattern.search(output)
    return m.group(1).strip() if m else None


def select_device(
    devices: list[tuple[str, str]],
    requested_serial: str | None,
    transport_name: str,
) -> tuple[str | None, str | None]:
    """Select target device safely. Refuses implicit selection when >1 device is connected."""
    if requested_serial:
        for ser, state in devices:
            if ser == requested_serial:
                return ser, None
        return None, f"{transport_name}: requested serial '{requested_serial}' not found (attached: {[d[0] for d in devices]})"
    if len(devices) == 0:
        return None, None
    if len(devices) > 1:
        return None, (
            f"{transport_name}: multiple devices attached ({[d[0] for d in devices]}); "
            "pass --serial <DEVICE_SERIAL> explicitly to prevent touching the wrong device"
        )
    return devices[0][0], None


def validate_sda17_window(start_512: int, size_512: int) -> dict[str, Any]:
    """Validate sda17 (unixnu) 512B sector geometry against TB321FU's 32-150 GiB dynamic driver lock."""
    aligned = (start_512 % 8 == 0) and (size_512 % 8 == 0) and (size_512 > 0)
    first_4k = start_512 // 8
    count_4k = size_512 // 8
    last_4k = first_4k + count_4k - 1 if count_4k > 0 else -1
    gib = (size_512 * 512) / float(1024 ** 3)
    in_bounds = (
        aligned
        and SDA17_MIN_FIRST_4K <= first_4k <= SDA17_MAX_FIRST_4K
        and last_4k == SDA17_EXPECTED_LAST_4K
    )
    return {
        "ok": in_bounds,
        "start_512": start_512,
        "size_512": size_512,
        "first_4k": first_4k,
        "last_4k": last_4k,
        "size_gib": round(gib, 3),
        "aligned_4k": aligned,
        "expected_first_4k_range": [SDA17_MIN_FIRST_4K, SDA17_MAX_FIRST_4K],
        "expected_last_4k": SDA17_EXPECTED_LAST_4K,
    }


def inspect_boot_image(path: Path) -> dict[str, Any]:
    """Read-only inspection of an Android boot image (magic, GKI version, size, AVBf footer, flags)."""
    res: dict[str, Any] = {
        "path": str(path),
        "exists": path.is_file(),
        "ok": False,
    }
    if not path.is_file():
        res["error"] = "file not found"
        return res

    size = path.stat().st_size
    h = hashlib.sha256()
    with path.open("rb") as f:
        header = f.read(64)
        h.update(header)
        while True:
            chunk = f.read(1024 * 1024)
            if not chunk:
                break
            h.update(chunk)
        tail = b""
        if size >= 64:
            f.seek(size - 64)
            tail = f.read(64)

    magic_ok = len(header) >= 44 and header[:8] == b"ANDROID!"
    hdr_ver = struct.unpack_from("<I", header, 40)[0] if magic_ok else -1
    kernel_size = struct.unpack_from("<I", header, 8)[0] if magic_ok else 0
    ramdisk_size = struct.unpack_from("<I", header, 12)[0] if magic_ok else 0
    has_avb_footer = len(tail) == 64 and tail[:4] == b"AVBf"
    name_low = path.name.lower()
    is_dev_diagd = ("diagd" in name_low) or ("_dev_" in name_low)
    is_initdata = "initdata" in name_low
    image_ok = magic_ok and hdr_ver == 4
    if image_ok and size < 4096 + kernel_size:  # v4: one 4 KiB header page, then the kernel
        image_ok = False
        res["error"] = f"truncated: header page + kernel need {4096 + kernel_size} bytes, file has {size}"

    res.update({
        "ok": image_ok,
        "size_bytes": size,
        "size_mib": round(size / float(1024 * 1024), 2),
        "sha256": h.hexdigest(),
        "android_magic": magic_ok,
        "header_version": hdr_ver,
        "kernel_size": kernel_size,
        "ramdisk_size": ramdisk_size,
        "has_avb_footer": has_avb_footer,
        "is_dev_diagd": is_dev_diagd,
        "is_initdata": is_initdata,
        "fits_boot_b": size <= BOOT_PART_EXPECTED_BYTES,
        "safe_for_boot_b_flash": (
            magic_ok
            and hdr_ver == 4
            and has_avb_footer
            and size == BOOT_PART_EXPECTED_BYTES
            and not is_dev_diagd
            and not is_initdata
        ),
    })
    return res


def check_backup_dir(backup_dir: Path, slot: str = "b") -> dict[str, Any]:
    slot_suffix = slot if slot.startswith("_") else f"_{slot}"
    required = list(MANDATORY_BACKUP_IDENTITY) + [
        f"boot{slot_suffix}.img",
        f"recovery{slot_suffix}.img",
        f"init_boot{slot_suffix}.img",
        f"vbmeta{slot_suffix}.img",
    ]
    missing: list[str] = []
    empty: list[str] = []
    present: list[str] = []
    for name in required:
        p = backup_dir / name
        if not p.is_file():
            missing.append(name)
        elif p.stat().st_size == 0:
            empty.append(name)
        else:
            present.append(name)
    has_sums = (backup_dir / "SHA256SUMS.txt").is_file()
    return {
        "dir": str(backup_dir),
        "exists": backup_dir.is_dir(),
        "ok": backup_dir.is_dir() and not missing and not empty,
        "present_count": len(present),
        "required_count": len(required),
        "missing": missing,
        "empty": empty,
        "has_sha256sums": has_sums,
    }


def check_host_tools() -> dict[str, Any]:
    required = ("adb", "fastboot", "python3")
    optional_build = ("clang", "dtc", "codesign")
    found_req = {t: shutil.which(t) for t in required}
    found_opt = {t: shutil.which(t) for t in optional_build}
    py_ok = sys.version_info >= (3, 10)
    return {
        "ok": all(found_req.values()) and py_ok,
        "python_version": f"{sys.version_info.major}.{sys.version_info.minor}.{sys.version_info.micro}",
        "python_ge_310": py_ok,
        "required": {k: bool(v) for k, v in found_req.items()},
        "optional_build": {k: bool(v) for k, v in found_opt.items()},
    }


def probe_fastboot(serial: str) -> dict[str, Any]:
    vars_to_read = ("is-userspace", "unlocked", "current-slot")
    values: dict[str, str | None] = {}
    for k in vars_to_read:
        _, out, err = run_cmd(["fastboot", "-s", serial, "getvar", k])
        values[k] = parse_fastboot_var(out + "\n" + err, k)

    slot = values.get("current-slot") or "b"
    for k in (
        f"slot-successful:{slot}",
        f"slot-unbootable:{slot}",
        f"partition-size:boot_{slot}",
        f"partition-size:recovery_{slot}",
    ):
        _, out, err = run_cmd(["fastboot", "-s", serial, "getvar", k])
        values[k] = parse_fastboot_var(out + "\n" + err, k)

    boot_sz_raw = values.get(f"partition-size:boot_{slot}") or ""
    boot_sz_int = int(boot_sz_raw, 16) if boot_sz_raw.lower().startswith("0x") else -1
    issues: list[str] = []
    if values.get("is-userspace") != "no":
        issues.append(f"is-userspace={values.get('is-userspace')} (must be Bootloader Fastboot 'no', not fastbootd)")
    if values.get("unlocked") != "yes":
        issues.append(f"unlocked={values.get('unlocked')} (Bootloader must be unlocked)")
    if values.get(f"slot-unbootable:{slot}") == "yes":
        issues.append(f"slot-unbootable:{slot}=yes (run 'fastboot -s {serial} set_active {slot}' without changing slots)")
    if boot_sz_int != BOOT_PART_EXPECTED_BYTES:
        issues.append(f"partition-size:boot_{slot}={boot_sz_raw} (expected 0x6000000 / 96 MiB)")

    return {
        "serial": serial,
        "slot": slot,
        "vars": values,
        "ok": len(issues) == 0,
        "issues": issues,
        "warnings": (
            [f"slot-successful:{slot} is '{values.get(f'slot-successful:{slot}')}' — boot Android once to lock it to 'yes'"]
            if values.get(f"slot-successful:{slot}") != "yes" else []
        ),
    }


def probe_adb(serial: str) -> dict[str, Any]:
    props: dict[str, str] = {}
    for p in ("ro.product.model", "ro.boot.slot_suffix", "ro.boot.verifiedbootstate", "sys.boot_completed"):
        rc, out, _ = run_cmd(["adb", "-s", serial, "shell", "getprop", p])
        props[p] = out.strip() if rc == 0 else ""

    slot = props.get("ro.boot.slot_suffix", "").lstrip("_") or "b"
    issues: list[str] = []
    if props.get("ro.product.model") and props["ro.product.model"] != "TB321FU":
        issues.append(f"ro.product.model={props['ro.product.model']} (expected TB321FU)")

    sda17: dict[str, Any] | None = None
    rc, out, _ = run_cmd([
        "adb", "-s", serial, "shell",
        "su -c 'cat /sys/class/block/sda17/start /sys/class/block/sda17/size 2>/dev/null'",
    ])
    lines = [ln.strip() for ln in out.splitlines() if ln.strip().isdigit()]
    if rc == 0 and len(lines) >= 2:
        sda17 = validate_sda17_window(int(lines[0]), int(lines[1]))
        if not sda17["ok"]:
            issues.append(f"sda17 geometry outside TB321FU 32-150 GiB window: {sda17}")
    else:
        sda17 = {"ok": False, "note": "sda17 unreadable (either not yet created or adb root/su not granted)"}

    return {
        "serial": serial,
        "slot": slot,
        "props": props,
        "sda17": sda17,
        "ok": len(issues) == 0,
        "issues": issues,
    }


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--serial", help="Explicit ADB/Fastboot device serial (required when >1 device is attached)")
    ap.add_argument("--backup-dir", type=Path, help="Optional backup directory to verify mandatory partitions & GPT")
    ap.add_argument("--image", type=Path, help="Optional boot image (.img) to inspect read-only")
    ap.add_argument("--slot", default="", help="Override slot (a or b) for backup check when device is offline")
    ap.add_argument("--json", action="store_true", help="Emit machine-readable JSON")
    args = ap.parse_args(argv)

    report: dict[str, Any] = {"ok": True, "errors": [], "warnings": []}
    host = check_host_tools()
    report["host"] = host
    if not host["ok"]:
        report["ok"] = False
        report["errors"].append("Missing required host tools (adb, fastboot, python3 >= 3.10)")

    fb_devs: list[tuple[str, str]] = []
    adb_devs: list[tuple[str, str]] = []
    if host["required"]["fastboot"]:
        _, out, _ = run_cmd(["fastboot", "devices"])
        fb_devs = parse_fastboot_devices(out)
    if host["required"]["adb"]:
        _, out, _ = run_cmd(["adb", "devices"])
        adb_devs = parse_adb_devices(out)

    fb_ser, fb_err = select_device(fb_devs, args.serial, "fastboot")
    adb_ser, adb_err = select_device(adb_devs, args.serial, "adb")
    if fb_err and not adb_ser:
        report["ok"] = False
        report["errors"].append(fb_err)
    if adb_err and not fb_ser:
        report["ok"] = False
        report["errors"].append(adb_err)

    detected_slot = args.slot or "b"
    if fb_ser:
        fb_res = probe_fastboot(fb_ser)
        report["fastboot"] = fb_res
        detected_slot = fb_res["slot"]
        if not fb_res["ok"]:
            report["ok"] = False
            report["errors"].extend(fb_res["issues"])
        report["warnings"].extend(fb_res["warnings"])
    elif adb_ser:
        adb_res = probe_adb(adb_ser)
        report["adb"] = adb_res
        detected_slot = adb_res["slot"]
        if not adb_res["ok"]:
            report["ok"] = False
            report["errors"].extend(adb_res["issues"])
    else:
        report["warnings"].append(
            "No TB321FU detected on ADB or Fastboot (note: on Y700 Gen 3, Bootloader Fastboot enumerates on the primary USB-C port)"
        )

    if args.backup_dir:
        bk = check_backup_dir(args.backup_dir, slot=detected_slot)
        report["backup"] = bk
        if not bk["ok"]:
            report["ok"] = False
            report["errors"].append(f"Incomplete backup under {args.backup_dir}: missing={bk['missing']} empty={bk['empty']}")

    if args.image:
        im = inspect_boot_image(args.image)
        report["image"] = im
        if not im["ok"]:
            report["ok"] = False
            reason = f" ({im['error']})" if "error" in im else ""
            report["errors"].append(f"Invalid boot image: {args.image}{reason}")
        elif im["is_dev_diagd"]:
            report["warnings"].append("Image appears to be a dev/diagd build (pure-RAM fastboot boot only; NEVER flash to boot_b)")
        if im.get("is_initdata"):
            report["warnings"].append("Image is an initdata image (wipes/re-initializes APFS Data volume; first-time install only)")

    if args.json:
        print(json.dumps(report, indent=2, ensure_ascii=False))
    else:
        print(f"=== TB321FU Read-Only Prerequisite Check ({'PASS' if report['ok'] else 'FAIL'}) ===")
        print(f"Host: python={host['python_version']} adb={host['required']['adb']} fastboot={host['required']['fastboot']} build_tools={host['optional_build']}")
        if "fastboot" in report:
            fb = report["fastboot"]
            print(f"Fastboot ({fb['serial']}): slot={fb['slot']} unlocked={fb['vars'].get('unlocked')} is-userspace={fb['vars'].get('is-userspace')} "
                  f"slot-successful={fb['vars'].get('slot-successful:' + fb['slot'])} slot-unbootable={fb['vars'].get('slot-unbootable:' + fb['slot'])} "
                  f"boot_{fb['slot']}={fb['vars'].get('partition-size:boot_' + fb['slot'])}")
        if "adb" in report:
            ad = report["adb"]
            print(f"ADB ({ad['serial']}): model={ad['props'].get('ro.product.model')} slot=_{ad['slot']} boot_completed={ad['props'].get('sys.boot_completed')}")
            if ad.get("sda17"):
                print(f"  sda17 (unixnu): {ad['sda17']}")
        if "backup" in report:
            bk = report["backup"]
            print(f"Backup ({bk['dir']}): {bk['present_count']}/{bk['required_count']} present, SHA256SUMS={bk['has_sha256sums']}")
        if "image" in report:
            im = report["image"]
            print(f"Image ({im['path']}): size={im.get('size_mib')} MiB v{im.get('header_version')} AVBf={im.get('has_avb_footer')} "
                  f"dev={im.get('is_dev_diagd')} initdata={im.get('is_initdata')} boot_b_flashable={im.get('safe_for_boot_b_flash')} "
                  f"sha256={str(im.get('sha256', ''))[:16]}...")
        for w in report["warnings"]:
            print(f"  [WARN] {w}")
        for e in report["errors"]:
            print(f"  [ERR]  {e}")

    return 0 if report["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
