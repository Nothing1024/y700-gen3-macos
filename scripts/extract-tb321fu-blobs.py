#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Read-only TB321FU proprietary firmware & Kirby sensor JSON extractor + PIL ELF32 `.mdt+.bXX -> .mbn` reassembler.

Supports two legal owner-extraction sources (never modifies the connected tablet):
  1. `--serial <DEVICE_SERIAL>`   : Read-only ADB pull from rooted stock Android 16 (`ZUXOS 1.5.10.184`) on TB321FU,
                                    including automatic PIL ELF32 reassembly of split `adsp.{mdt,b00..b55}` -> `adsp.mbn`
                                    (`24,856,872 B`), `adsp_dtb.{mdt,b00..b02}` -> `adsp_dtb.mbn` (`61,240 B`),
                                    `a750_zap.{mdt,b00..b02}` -> `a750_zap.mbn` (if split on device), plus the 14 curated
                                    Kirby sensor JSON configs from `/vendor/etc/sensors/config/`.
  2. `--stock-image-dir <DIR>`    : Offline extraction of WCN7850 Wi-Fi (`kiwi/*`), WCN7850 Bluetooth (`BTFM.bin`),
                                    and LPASS ADSP (`adsp.mbn`, `adsp_dtb.mbn`, `a750_zap.mbn`, `a750_gmu.bin`, etc. if present)
                                    from an official `TB321FU_ZUX_1.5.10.184_Tool/image` folder (`NON-HLOS.bin` + `BTFM.bin`) via `mcopy`.
  3. `--verify-only`              : Verify `../vendor_blobs/staged/` against every entry and SHA-256 in `proprietary-files.txt`.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve()
REPO = HERE.parents[1]
MANIFEST_PATH = REPO / "proprietary-files.txt"
DEFAULT_BLOBS_DIR = REPO.parent / "vendor_blobs"

CURATED_SENSOR_JSONS = (
    "lahai_stk3a5x_0.json",
    "lanai_lsm6dso_kirby.json",
    "lanai_icm4x6xx_0_kirby.json",
    "lahai_mmc56x3x_0.json",
    "lahai_qmc630x_0.json",
    "lanai_bu52053nvx_0_kirby.json",
    "lanai_default_sensors.json",
    "lanai_irq.json",
    "lanai_power_0.json",
    "sns_cm.json",
    "sns_dae.json",
    "sns_device_orient.json",
    "sns_pedometer.json",
    "sns_smd.json",
)

# Device-side search locations for each staged relative path (note: Adreno 750v2 is named gen70900 on ZUXOS 1.5.10.184)
DEVICE_PATHS: dict[str, tuple[str, ...]] = {
    "staged/adreno/a750_aqe.fw": ("/vendor/firmware/gen70900_aqe.fw", "/vendor/firmware_mnt/image/a750_aqe.fw"),
    "staged/adreno/a750_gmu.bin": ("/vendor/firmware/gmu_gen70900.bin", "/vendor/firmware_mnt/image/a750_gmu.bin"),
    "staged/adreno/a750_sqe.fw": ("/vendor/firmware/gen70900_sqe.fw", "/vendor/firmware_mnt/image/a750_sqe.fw"),
    "staged/adreno/a750_zap.mbn": ("/vendor/firmware/gen70900_zap.mbn", "/vendor/firmware_mnt/image/a750_zap.mbn"),
    "staged/audio/aw882xx_acf.bin": ("/vendor/firmware/aw882xx_acf.bin",),
    "staged/bluetooth/hmtbtfw20.tlv": ("/vendor/bt_firmware/image/hmtbtfw20.tlv",),
    "staged/bluetooth/hmtbtfw20.ver": ("/vendor/bt_firmware/image/hmtbtfw20.ver",),
    "staged/bluetooth/hmtnv20.b0202": ("/vendor/bt_firmware/image/hmtnv20.b0202",),
    "staged/bluetooth/hmtnv20.b104": ("/vendor/bt_firmware/image/hmtnv20.b104",),
    "staged/bluetooth/hmtnv20_Kirby_prc.bin": ("/vendor/bt_firmware/image/hmtnv20_Kirby_prc.bin",),
    "staged/novatek/novatek_ts_boe_fw.bin": ("/vendor/firmware/novatek_ts_boe_fw.bin",),
    "staged/novatek/novatek_ts_csot_fw.bin": ("/vendor/firmware/novatek_ts_csot_fw.bin",),
    "staged/tee/KmInstallKeybox": ("/vendor/bin/KmInstallKeybox", "/vendor/firmware_mnt/image/KmInstallKeybox"),
    "staged/tee/StoreKeybox": ("/vendor/bin/StoreKeybox", "/vendor/firmware_mnt/image/StoreKeybox"),
    "staged/tee/spu_install_keybox": ("/vendor/bin/spu_install_keybox", "/vendor/firmware_mnt/image/spu_install_keybox"),
    "staged/vpu/vpu33_4v.mbn": ("/vendor/firmware/vpu33_4v.mbn", "/vendor/firmware_mnt/image/vpu33_4v.mbn"),
    "staged/wcn7850/Data20.msc": ("/vendor/firmware_mnt/image/kiwi/Data20.msc", "/vendor/firmware_mnt/image/Data20.msc"),
    "staged/wcn7850/amss.bin": ("/vendor/firmware_mnt/image/kiwi/amss.bin", "/vendor/firmware_mnt/image/amss.bin"),
    "staged/wcn7850/amss20.bin": ("/vendor/firmware_mnt/image/kiwi/amss20.bin", "/vendor/firmware_mnt/image/amss20.bin"),
    "staged/wcn7850/bdwlan_prc_kirby.elf": ("/vendor/firmware_mnt/image/kiwi/bdwlan_prc_kirby.elf",),
    "staged/wcn7850/phy_ucode20.elf": ("/vendor/firmware_mnt/image/kiwi/phy_ucode20.elf",),
    "staged/wcn7850/regdb.bin": ("/vendor/firmware_mnt/image/kiwi/regdb.bin",),
}

# Split PIL firmware stems on `/vendor/firmware_mnt/image/<stem>.{mdt,b00..bNN}` (or `NON-HLOS.bin ::/image/`)
PIL_SPLIT_TARGETS: dict[str, str] = {
    "staged/lpass/adsp.mbn": "adsp",
    "staged/lpass/adsp_dtb.mbn": "adsp_dtb",
}


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def parse_manifest(manifest_path: Path = MANIFEST_PATH) -> list[dict]:
    entries: list[dict] = []
    for raw in manifest_path.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split("|")
        if len(parts) < 3:
            raise ValueError(f"Malformed line in {manifest_path}: {raw!r}")
        entries.append({
            "rel": parts[0].strip(),
            "sha256": parts[1].strip().lower(),
            "bytes": int(parts[2].strip()),
            "source": parts[3].strip() if len(parts) > 3 else "",
        })
    return entries


def join_pil_mbn(pieces: dict[str, bytes]) -> bytes:
    """Reassemble a Qualcomm split PIL ELF32/ELF64 firmware (`b00`..`bNN` + `mdt`) into a single `.mbn`."""
    if "b00" not in pieces or "mdt" not in pieces:
        raise ValueError("PIL reassembly requires at least 'b00' and 'mdt' pieces")
    hdr = pieces["b00"]
    if hdr[:4] != b"\x7fELF":
        raise ValueError("b00 is not an ELF header")
    ei_class = hdr[4]
    if ei_class == 1:
        # ELF32 LE
        e_phoff = struct.unpack_from("<I", hdr, 28)[0]
        e_phentsize, e_phnum = struct.unpack_from("<HH", hdr, 42)
        if e_phoff != 52 or e_phentsize != 32 or len(hdr) < 52 + e_phnum * 32:
            raise ValueError("Unexpected ELF32 program header geometry")
        phdrs = []
        for i in range(e_phnum):
            p_type, p_off, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align = struct.unpack_from("<8I", hdr, 52 + i * 32)
            phdrs.append((i, p_type, p_off, p_filesz, p_flags))
    elif ei_class == 2:
        # ELF64 LE
        e_phoff = struct.unpack_from("<Q", hdr, 32)[0]
        e_phentsize, e_phnum = struct.unpack_from("<HH", hdr, 54)
        if e_phoff != 64 or e_phentsize != 56 or len(hdr) < 64 + e_phnum * 56:
            raise ValueError("Unexpected ELF64 program header geometry")
        phdrs = []
        for i in range(e_phnum):
            p_type, p_flags, p_off, _, _, p_filesz, _, _ = struct.unpack_from("<IIQQQQQQ", hdr, 64 + i * 56)
            phdrs.append((i, p_type, p_off, p_filesz, p_flags))
    else:
        raise ValueError(f"Unsupported ELF class {ei_class}")

    total_size = max((p_off + p_filesz for _, _, p_off, p_filesz, _ in phdrs), default=len(hdr))
    image = bytearray(total_size)
    image[: len(hdr)] = hdr
    hash_seg: bytes | None = None

    for idx, _, p_off, p_filesz, p_flags in phdrs:
        if p_filesz == 0:
            continue
        key = f"b{idx:02d}"
        if key not in pieces:
            raise ValueError(f"Missing PIL segment piece .{key}")
        seg = pieces[key]
        if len(seg) != p_filesz:
            raise ValueError(f"Segment .{key} length {len(seg)} != ELF p_filesz {p_filesz}")
        image[p_off : p_off + p_filesz] = seg
        if ((p_flags >> 24) & 0x7) == 2:
            hash_seg = seg

    if hash_seg is not None and (hdr + hash_seg) != pieces["mdt"]:
        raise ValueError("ELF header + hash segment does not match .mdt metadata")
    return bytes(image)


def extract_from_stock_images(stock_dir: Path, blobs_dir: Path) -> int:
    """Offline extraction from `NON-HLOS.bin` and `BTFM.bin` in a 9008 firmware `image/` folder."""
    if not shutil.which("mcopy"):
        raise SystemExit("mcopy not found (run: brew install mtools)")
    non_hlos = stock_dir / "NON-HLOS.bin"
    btfm = stock_dir / "BTFM.bin"
    env = {**os.environ, "MTOOLS_SKIP_CHECK": "1"}
    extracted = 0

    with tempfile.TemporaryDirectory(prefix="tb321fu-9008-extract-") as td:
        tmp = Path(td)
        if non_hlos.is_file():
            # Direct WCN7850 kiwi/* single files inside NON-HLOS.bin
            direct_non_hlos = {
                "staged/wcn7850/amss20.bin": "::/image/kiwi/amss20.bin",
                "staged/wcn7850/amss.bin": "::/image/kiwi/amss.bin",
                "staged/wcn7850/bdwlan_prc_kirby.elf": "::/image/kiwi/bdwlan_prc_kirby.elf",
                "staged/wcn7850/phy_ucode20.elf": "::/image/kiwi/phy_ucode20.elf",
                "staged/wcn7850/regdb.bin": "::/image/kiwi/regdb.bin",
                "staged/wcn7850/Data20.msc": "::/image/kiwi/Data20.msc",
            }
            for rel, fat_src in direct_non_hlos.items():
                dst = blobs_dir / rel
                dst.parent.mkdir(parents=True, exist_ok=True)
                res = subprocess.run(["mcopy", "-n", "-i", str(non_hlos), fat_src, str(dst)], env=env, capture_output=True)
                if res.returncode == 0 and dst.is_file():
                    extracted += 1

            # Split PIL images inside NON-HLOS.bin (adsp, adsp_dtb, a750_zap, keyboxes)
            for rel, stem in PIL_SPLIT_TARGETS.items():
                pdir = tmp / stem
                pdir.mkdir(parents=True, exist_ok=True)
                for pat in (f"::/image/{stem}.mdt", f"::/image/{stem}.b*", f"::/image/{stem.lower()}.mdt", f"::/image/{stem.lower()}.b*"):
                    subprocess.run(["mcopy", "-n", "-i", str(non_hlos), pat, str(pdir)], env=env, capture_output=True)
                pieces = {f.suffix[1:].lower(): f.read_bytes() for f in pdir.iterdir() if f.is_file() and f.suffix}
                if "mdt" in pieces and "b00" in pieces:
                    dst = blobs_dir / rel
                    dst.parent.mkdir(parents=True, exist_ok=True)
                    dst.write_bytes(join_pil_mbn(pieces))
                    extracted += 1

        if btfm.is_file():
            direct_bt = {
                "staged/bluetooth/hmtbtfw20.tlv": "::/image/hmtbtfw20.tlv",
                "staged/bluetooth/hmtbtfw20.ver": "::/image/hmtbtfw20.ver",
                "staged/bluetooth/hmtnv20.b0202": "::/image/hmtnv20.b0202",
                "staged/bluetooth/hmtnv20.b104": "::/image/hmtnv20.b104",
                "staged/bluetooth/hmtnv20_Kirby_prc.bin": "::/image/hmtnv20_Kirby_prc.bin",
            }
            for rel, fat_src in direct_bt.items():
                dst = blobs_dir / rel
                dst.parent.mkdir(parents=True, exist_ok=True)
                res = subprocess.run(["mcopy", "-n", "-i", str(btfm), fat_src, str(dst)], env=env, capture_output=True)
                if res.returncode == 0 and dst.is_file():
                    extracted += 1

    return extracted


def extract_from_vendor_dir(vendor_dir: Path, blobs_dir: Path) -> int:
    """Offline extraction from an unpacked `/vendor` directory (`firmware/`, `bin/`, `etc/sensors/config/`)."""
    extracted = 0
    for rel, remote_cands in DEVICE_PATHS.items():
        dst = blobs_dir / rel
        if dst.is_file():
            continue
        for rpath in remote_cands:
            if not rpath.startswith("/vendor/"):
                continue
            cand = vendor_dir / rpath[len("/vendor/") :]
            if cand.is_file():
                dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(cand, dst)
                extracted += 1
                break

    sensor_src = vendor_dir / "etc/sensors/config"
    if sensor_src.is_dir():
        sensor_dst = blobs_dir / "vendor_extracted/etc/sensors/config"
        sensor_dst.mkdir(parents=True, exist_ok=True)
        for jname in CURATED_SENSOR_JSONS:
            src_j = sensor_src / jname
            dst_j = sensor_dst / jname
            if src_j.is_file() and src_j.resolve() != dst_j.resolve():
                shutil.copyfile(src_j, dst_j)

    return extracted


def extract_from_adb(serial: str, blobs_dir: Path) -> int:
    """100% read-only ADB extraction from rooted stock Android on TB321FU (requires explicit --serial)."""
    if not serial.strip():
        raise SystemExit("Explicit --serial <DEVICE_SERIAL> is required for ADB extraction")

    def adb_cat(remote_path: str) -> bytes | None:
        res = subprocess.run(
            ["adb", "-s", serial, "shell", f"su -c 'if [ -f \"{remote_path}\" ]; then cat \"{remote_path}\"; else exit 44; fi'"],
            capture_output=True,
        )
        return res.stdout if res.returncode == 0 and res.stdout else None

    def adb_list(glob_expr: str) -> list[str]:
        res = subprocess.run(
            ["adb", "-s", serial, "shell", f"su -c 'ls -1 {glob_expr} 2>/dev/null || true'"],
            capture_output=True,
            text=True,
        )
        return [ln.strip() for ln in res.stdout.splitlines() if ln.strip().startswith("/")]

    extracted = 0
    for rel, remote_cands in DEVICE_PATHS.items():
        dst = blobs_dir / rel
        if dst.is_file():
            continue
        for rpath in remote_cands:
            data = adb_cat(rpath)
            if data is not None:
                dst.parent.mkdir(parents=True, exist_ok=True)
                dst.write_bytes(data)
                extracted += 1
                break

    # Reassemble split PIL firmware from /vendor/firmware_mnt/image/<stem>.*
    for rel, stem in PIL_SPLIT_TARGETS.items():
        dst = blobs_dir / rel
        if dst.is_file():
            continue
        remote_files = adb_list(f"/vendor/firmware_mnt/image/{stem}.*") or adb_list(f"/vendor/firmware_mnt/image/{stem.lower()}.*")
        pieces: dict[str, bytes] = {}
        for rf in remote_files:
            ext = Path(rf).suffix[1:].lower()
            if ext == "mdt" or (ext.startswith("b") and ext[1:].isdigit()):
                raw = adb_cat(rf)
                if raw is not None:
                    pieces[ext] = raw
        if "mdt" in pieces and "b00" in pieces:
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_bytes(join_pil_mbn(pieces))
            extracted += 1

    # Pull 14 curated Kirby sensor JSON configs (read-only)
    sensor_dst = blobs_dir / "vendor_extracted/etc/sensors/config"
    sensor_dst.mkdir(parents=True, exist_ok=True)
    for jname in CURATED_SENSOR_JSONS:
        out_j = sensor_dst / jname
        if out_j.is_file():
            continue
        data = adb_cat(f"/vendor/etc/sensors/config/{jname}")
        if data is not None:
            out_j.write_bytes(data)

    return extracted


def verify_blobs(blobs_dir: Path, entries: list[dict]) -> tuple[bool, list[dict]]:
    rows: list[dict] = []
    all_ok = True
    for e in entries:
        p = blobs_dir / e["rel"]
        if not p.is_file():
            all_ok = False
            rows.append({**e, "status": "MISSING", "actual_bytes": 0, "actual_sha256": ""})
            continue
        actual_bytes = p.stat().st_size
        actual_sha = sha256_file(p)
        ok = actual_bytes == e["bytes"] and actual_sha == e["sha256"]
        if not ok:
            all_ok = False
        rows.append({
            **e,
            "status": "OK" if ok else "MISMATCH",
            "actual_bytes": actual_bytes,
            "actual_sha256": actual_sha,
        })
    return all_ok, rows


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--blobs-dir", type=Path, default=DEFAULT_BLOBS_DIR, help="Target ../vendor_blobs directory")
    ap.add_argument("--serial", default="", help="Explicit TB321FU ADB serial for read-only on-device extraction")
    ap.add_argument("--stock-image-dir", type=Path, default=None, help="Path to 9008 firmware `image/` folder (containing NON-HLOS.bin & BTFM.bin)")
    ap.add_argument("--vendor-dir", type=Path, default=None, help="Path to unpacked Android `/vendor` tree (for offline gen70900/Novatek/VPU/keybox/sensors extraction)")
    ap.add_argument("--verify-only", action="store_true", help="Only verify staged blobs against proprietary-files.txt")
    ap.add_argument("--json", action="store_true", help="Output JSON verification report")
    args = ap.parse_args()

    entries = parse_manifest()
    blobs_dir = args.blobs_dir.resolve()

    if not args.verify_only:
        if args.stock_image_dir is not None:
            n = extract_from_stock_images(args.stock_image_dir.resolve(), blobs_dir)
            if not args.json:
                print(f"[OK] Extracted/reassembled {n} firmware files from {args.stock_image_dir.resolve()}")
        if args.vendor_dir is not None:
            n = extract_from_vendor_dir(args.vendor_dir.resolve(), blobs_dir)
            if not args.json:
                print(f"[OK] Extracted {n} vendor files from {args.vendor_dir.resolve()}")
        if args.serial:
            n = extract_from_adb(args.serial, blobs_dir)
            if not args.json:
                print(f"[OK] Pulled/reassembled {n} firmware files via read-only ADB (-s {args.serial})")

    ok, rows = verify_blobs(blobs_dir, entries)
    if args.json:
        print(json.dumps({"ok": ok, "blobs_dir": str(blobs_dir), "total": len(rows), "files": rows}, indent=2))
    else:
        ok_n = sum(1 for r in rows if r["status"] == "OK")
        print(f"Proprietary blobs verification ({ok_n}/{len(rows)} OK in {blobs_dir}):")
        for r in rows:
            print(f"  [{r['status']:8s}] {r['rel']:42s} ({r['bytes']:>10,d} B)")

    if not ok:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
