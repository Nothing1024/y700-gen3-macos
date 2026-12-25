#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Plan and offline-patch TB321FU LUN0 GPT backup dumps to carve out `sda17 (unixnu)` (32 GiB or 150 GiB).

Wraps `../refs/UniXNU/scripts/dual_sys/gpt.py` with TB321FU's exact 4 KiB LBA hard-lock boundaries
(`package/Tb321fuPartition.h` / `scripts/check-tb321fu-prereqs.py`) and prints the exact safe
`f2fs-shrink` byte ceiling (>= 16 MiB safety margin below the new `sda16` end) so users never
guess sector math or trigger an Android `fs_mgr` / `dm-verity` mismatch.

This tool operates strictly on local GPT backup files (`sda-gpt-primary.bin` / `sda-gpt-backup.bin`)
and NEVER writes directly to a connected device.
"""
from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import struct
import sys
import uuid

HERE = Path(__file__).resolve()
REPO = HERE.parents[1]
DEFAULT_UNIXNU = REPO.parent / "refs/UniXNU"

SECTOR_BYTES = 4096
TB321FU_SDA17_LAST_4K = 123_365_119
PRESET_FIRST_4K = {
    32: 114_976_512,   # 32.000 GiB sda17 (safe baseline)
    150: 84_043_520,   # 150.000 GiB sda17 (expanded 130 GiB APFS Data)
}
# Linux basic data GUID used for unixnu sda17
LINUX_DATA_GUID = uuid.UUID("0FC63DAF-8483-4772-8E79-3D69D8477DE4")
SAFETY_MARGIN_BYTES = 16 * 1024 * 1024  # 16 MiB headroom below new sda16 end for f2fs-shrink


def guid_to_mixed_endian(u: uuid.UUID) -> bytes:
    d1, d2, d3 = struct.unpack(">IHH", u.bytes[:8])
    return struct.pack("<IHH", d1, d2, d3) + u.bytes[8:]


def compute_plan(gib: int, current_sda16_first_4k: int = 3_613_096) -> dict:
    if gib not in PRESET_FIRST_4K:
        raise ValueError(f"Unsupported preset {gib} GiB (choose 32 or 150)")
    sda17_first = PRESET_FIRST_4K[gib]
    sda17_last = TB321FU_SDA17_LAST_4K
    new_sda16_last = sda17_first - 1
    if new_sda16_last <= current_sda16_first_4k + 1_048_576:
        raise ValueError("Invalid sda16 first LBA for requested sda17 split")
    new_sda16_bytes = (new_sda16_last - current_sda16_first_4k + 1) * SECTOR_BYTES
    f2fs_target_bytes = ((new_sda16_bytes - SAFETY_MARGIN_BYTES) // SECTOR_BYTES) * SECTOR_BYTES
    sda17_bytes = (sda17_last - sda17_first + 1) * SECTOR_BYTES
    return {
        "preset_gib": gib,
        "sector_bytes": SECTOR_BYTES,
        "sda16_userdata": {
            "first_4k": current_sda16_first_4k,
            "new_last_4k": new_sda16_last,
            "new_bytes": new_sda16_bytes,
            "new_gib": round(new_sda16_bytes / (1024**3), 3),
            "safe_f2fs_shrink_bytes": f2fs_target_bytes,
            "safe_f2fs_shrink_4k_blocks": f2fs_target_bytes // SECTOR_BYTES,
            "safety_margin_mib": SAFETY_MARGIN_BYTES // (1024 * 1024),
        },
        "sda17_unixnu": {
            "partn": 17,
            "name": "unixnu",
            "first_4k": sda17_first,
            "last_4k": sda17_last,
            "start_512": sda17_first * 8,
            "size_512": (sda17_last - sda17_first + 1) * 8,
            "bytes": sda17_bytes,
            "gib": round(sda17_bytes / (1024**3), 3),
            "recommended_data_seed_gib": 13 if gib == 32 else 130,
        },
    }


def patch_gpt_dumps(
    primary_in: Path,
    backup_in: Path,
    out_dir: Path,
    gib: int,
    unixnu_dir: Path = DEFAULT_UNIXNU,
) -> dict:
    dual_sys = unixnu_dir / "scripts/dual_sys"
    if not (dual_sys / "gpt.py").is_file():
        raise SystemExit(f"Missing {dual_sys / 'gpt.py'} (check refs/UniXNU)")
    sys.path.insert(0, str(dual_sys))
    import gpt  # type: ignore
    import zlib

    pri_raw = primary_in.read_bytes()
    bak_raw = backup_in.read_bytes()
    if len(pri_raw) < 2 * SECTOR_BYTES:
        raise ValueError(f"{primary_in}: short primary GPT dump ({len(pri_raw)} B)")
    # Backup header LBA is stored at offset 32 of the primary GPT header (LBA 1)
    backup_lba = struct.unpack_from("<Q", pri_raw, SECTOR_BYTES + 32)[0]
    total_lbas = backup_lba + 1

    parsed = gpt.GPT(pri_raw, bak_raw, SECTOR_BYTES, total_lbas)
    by_idx = {e["index"]: e for e in parsed.entries}
    sda16 = by_idx.get(16)
    if not sda16 or sda16["name"] != "userdata":
        raise ValueError(f"Expected partition 16 to be 'userdata', got {sda16}")

    existing_17 = by_idx.get(17)
    plan = compute_plan(gib, current_sda16_first_4k=sda16["start"])

    if existing_17 is None:
        pri_after, bak_after, split_info = parsed.split(gib * (1 << 30), userdata_index=16)
        if (
            split_info["unixnu_index"] != 17
            or split_info["unixnu_start"] != plan["sda17_unixnu"]["first_4k"]
            or split_info["unixnu_end"] != plan["sda17_unixnu"]["last_4k"]
        ):
            raise ValueError(f"Split geometry {split_info} did not match TB321FU sda17 hard-lock {plan['sda17_unixnu']}")
    elif existing_17["name"] == "unixnu" and existing_17["end"] == TB321FU_SDA17_LAST_4K:
        # Existing 32 GiB -> 150 GiB unixnu expansion (preserves partition 17 GUID)
        table = bytearray(parsed.table)
        struct.pack_into("<Q", table, 15 * 128 + 40, plan["sda16_userdata"]["new_last_4k"])
        struct.pack_into("<QQ", table, 16 * 128 + 32, plan["sda17_unixnu"]["first_4k"], plan["sda17_unixnu"]["last_4k"])
        pri_mut, bak_mut = bytearray(pri_raw), bytearray(bak_raw)
        pri_mut[2 * SECTOR_BYTES : 2 * SECTOR_BYTES + len(table)] = table
        bak_mut[: len(table)] = table
        for region, offset in ((pri_mut, SECTOR_BYTES), (bak_mut, len(bak_mut) - SECTOR_BYTES)):
            struct.pack_into("<I", region, offset + 88, zlib.crc32(table))
            struct.pack_into("<I", region, offset + 16, 0)
            struct.pack_into("<I", region, offset + 16, zlib.crc32(region[offset : offset + 92]))
        pri_after, bak_after = bytes(pri_mut), bytes(bak_mut)
    else:
        raise ValueError(f"Partition 17 is unexpectedly occupied by {existing_17}")

    # Re-validate patched primary + backup GPT CRC32, MBR, non-overlap, and exact LBA bounds
    verified = gpt.GPT(pri_after, bak_after, SECTOR_BYTES, total_lbas)
    v_by_idx = {e["index"]: e for e in verified.entries}
    assert v_by_idx[16]["end"] == plan["sda16_userdata"]["new_last_4k"]
    assert v_by_idx[17]["name"] == "unixnu"
    assert v_by_idx[17]["start"] == plan["sda17_unixnu"]["first_4k"]
    assert v_by_idx[17]["end"] == plan["sda17_unixnu"]["last_4k"]

    out_dir.mkdir(parents=True, exist_ok=True)
    pri_before_out = out_dir / "gpt-primary.before"
    bak_before_out = out_dir / "gpt-backup.before"
    pri_out = out_dir / "gpt-primary.after"
    bak_out = out_dir / "gpt-backup.after"
    pri_before_out.write_bytes(pri_raw)
    bak_before_out.write_bytes(bak_raw)
    pri_out.write_bytes(pri_after)
    bak_out.write_bytes(bak_after)

    backup_blocks = len(bak_raw) // SECTOR_BYTES
    plan["outputs"] = {
        "total_disk_4k_lbas": total_lbas,
        "total_disk_bytes": total_lbas * SECTOR_BYTES,
        "primary_blocks": len(pri_raw) // SECTOR_BYTES,
        "backup_blocks": backup_blocks,
        "backup_start_4k_lba": total_lbas - backup_blocks,
        "gpt_primary_before": str(pri_before_out),
        "gpt_primary_before_sha256": hashlib.sha256(pri_raw).hexdigest(),
        "gpt_backup_before": str(bak_before_out),
        "gpt_backup_before_sha256": hashlib.sha256(bak_raw).hexdigest(),
        "gpt_primary_after": str(pri_out),
        "gpt_primary_after_sha256": hashlib.sha256(pri_after).hexdigest(),
        "gpt_backup_after": str(bak_out),
        "gpt_backup_after_sha256": hashlib.sha256(pri_after).hexdigest(),
    }
    # Fix typo guard: ensure backup_after hash is computed over bak_after
    plan["outputs"]["gpt_backup_after_sha256"] = hashlib.sha256(bak_after).hexdigest()
    (out_dir / "sda17-gpt-plan.json").write_text(json.dumps(plan, indent=2) + "\n")
    return plan


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--gib", type=int, choices=(32, 150), default=32, help="Target sda17 (unixnu) size in GiB (32 or 150)")
    ap.add_argument("--primary-in", type=Path, default=None, help="Backed-up sda-gpt-primary.bin (24 KiB = 6 x 4K sectors)")
    ap.add_argument("--backup-in", type=Path, default=None, help="Backed-up sda-gpt-backup.bin (20 KiB = 5 x 4K sectors)")
    ap.add_argument("--out-dir", type=Path, default=None, help="Directory to write patched gpt-primary.after & gpt-backup.after")
    ap.add_argument("--unixnu-dir", type=Path, default=DEFAULT_UNIXNU)
    args = ap.parse_args()

    if args.primary_in and args.backup_in:
        out_dir = (args.out_dir or args.primary_in.parent / f"sda17-{args.gib}g-plan").resolve()
        res = patch_gpt_dumps(
            args.primary_in.resolve(),
            args.backup_in.resolve(),
            out_dir,
            args.gib,
            unixnu_dir=args.unixnu_dir.resolve(),
        )
    else:
        res = compute_plan(args.gib)

    print(json.dumps(res, indent=2))


if __name__ == "__main__":
    main()
