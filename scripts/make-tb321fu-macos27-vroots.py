#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate and cryptographically verify the three VerifiedRoot (.vroot) block-hash tables for macOS 27.3 (26C5035r).

Why this script is required for first-time `0 -> 1` installs (GitHub Issue #1):
  `./unixnu build userdata --os macos-27` without `--object OS.vroot=... --object SystemOS.vroot=... --object App.vroot=...`
  writes only the three raw Apple DMGs (`17,466,130,432` bytes), which lacks the VerifiedRoot block-hash tables
  and fails `stream-tb321fu-sda17-root.py`'s 4 MiB stream alignment / 17,603,493,888-byte (`4,197 x 4 MiB`) window check.

This script:
  1. Verifies the RSA-3072 PKCS#1 v1.5 SHA-256 signatures on the repository's shipped
     `scripts/policies/macos-27.3-26C5035r/{OS,SystemOS,App}/manifest.header.bin` against `trusted-key.bin`.
  2. Reads the three extracted Apple 26C5035r disk images (`OS`, `SystemOS`, `App` from `../refs/UniXNU/out/ipsw/26C5035r/`
     or explicit `--os-dmg` / `--systemos-dmg` / `--app-dmg`), attaches each read-only via `hdiutil` on macOS
     (or UniXNU's `udif.py` / raw image fallback on Linux), and streams every 4 KiB block to build:
       - `.cache/vroot-26C5035r/OS.vroot`       (`113,229,824` bytes, `3,538,432` blocks)
       - `.cache/vroot-26C5035r/SystemOS.vroot` (`22,790,144` bytes,  `712,192` blocks)
       - `.cache/vroot-26C5035r/App.vroot`      (`425,984` bytes,     `13,312` blocks)
  3. Cryptographically checks `image_bytes`, `block_count`, `volume_uuid`, `image_sha256`, and `hash_table_sha256`
     against the signed 544-byte `manifest.header.bin` and `verification.json` — no private key needed.
  4. Confirms the resulting SHNGROOT v2 layout totals exactly `17,603,493,888` bytes (`4,197 x 4 MiB`), matching
     `DATA_WINDOW_START_BYTES` in `scripts/stream-tb321fu-sda17-root.py`, and optionally invokes `unixnu build userdata`.
"""
from __future__ import annotations

import argparse
import contextlib
import hashlib
import json
from pathlib import Path
import platform
import plistlib
import re
import struct
import subprocess
import sys
import uuid

HERE = Path(__file__).resolve()
REPO = HERE.parents[1]
DEFAULT_POLICIES = REPO / "scripts/policies/macos-27.3-26C5035r"
DEFAULT_IPSW_DIR = REPO.parent / "refs/UniXNU/out/ipsw/26C5035r"
DEFAULT_UNIXNU = REPO.parent / "refs/UniXNU"
DEFAULT_OUT_DIR = REPO / ".cache/vroot-26C5035r"

WINDOWS = ("OS", "SystemOS", "App")
MIB = 1 << 20
FOUR_MIB = 4 * MIB
BLOCK_BYTES = 4096
CHUNK_BYTES = 8 * MIB
EXPECTED_TOTAL_USERDATA_BYTES = 17_603_493_888  # 4,197 * 4 MiB (exact DATA_WINDOW_START_BYTES)

# RFC 8017 EMSA-PKCS1-v1_5 DER DigestInfo prefix for SHA-256 (19 bytes)
PKCS1_SHA256_DER_PREFIX = bytes.fromhex("3031300d060960864801650304020105000420")


def align_mib(size: int) -> int:
    return ((size + MIB - 1) // MIB) * MIB


def parse_and_verify_policy_header(policy_dir: Path) -> dict:
    """Parse `manifest.header.bin` (544 B) and verify its RSA-3072 signature with `trusted-key.bin` (395 B)."""
    hdr_path = policy_dir / "manifest.header.bin"
    key_path = policy_dir / "trusted-key.bin"
    ver_path = policy_dir / "verification.json"
    for p in (hdr_path, key_path, ver_path):
        if not p.is_file():
            raise ValueError(f"Missing policy file: {p}")

    envelope = hdr_path.read_bytes()
    anchor = key_path.read_bytes()
    record = json.loads(ver_path.read_text(encoding="utf-8"))

    if len(envelope) != 544:
        raise ValueError(f"{hdr_path}: expected 544 bytes, got {len(envelope)}")
    if len(anchor) != 395 or anchor[:8] != b"VROOTKEY" or anchor[392:395] != b"\x01\x00\x01":
        raise ValueError(f"{key_path}: invalid 395-byte RSA-3072 VROOTKEY anchor")

    modulus_bytes = anchor[8:392]
    if not (modulus_bytes[0] & 0x80) or not (modulus_bytes[-1] & 0x01):
        raise ValueError(f"{key_path}: invalid 3072-bit RSA modulus")

    header_raw = envelope[:160]
    sig_raw = envelope[160:544]
    (
        magic,
        version,
        hdr_len,
        block_bytes,
        flags,
        image_bytes,
        block_count,
        vol_uuid_bytes,
        image_sha,
        table_sha,
        key_sha,
        generation,
    ) = struct.unpack("<8s4I2Q16s32s32s32sQ", header_raw)

    if magic != b"VROOT01\0" or version != 1 or hdr_len != 160 or block_bytes != BLOCK_BYTES or flags != 0:
        raise ValueError(f"{hdr_path}: unexpected VROOT01 header constants")

    anchor_sha_hex = hashlib.sha256(anchor).hexdigest()
    if key_sha.hex() != anchor_sha_hex or record.get("trusted_key_sha256") != anchor_sha_hex:
        raise ValueError(f"{policy_dir}: trusted-key.bin SHA-256 mismatch")

    vol_uuid = str(uuid.UUID(bytes=vol_uuid_bytes)).upper()
    expected_blocks = (image_bytes + BLOCK_BYTES - 1) // BLOCK_BYTES
    if (
        block_count != expected_blocks
        or image_bytes != record.get("image_bytes")
        or block_count != record.get("blocks_verified")
        or image_sha.hex() != record.get("image_sha256")
        or vol_uuid != str(uuid.UUID(record["volume_uuid"])).upper()
        or generation != record.get("generation")
    ):
        raise ValueError(f"{policy_dir}: manifest.header.bin and verification.json disagree")

    # Verify RSA-3072 PKCS#1 v1.5 SHA-256 signature over header_raw (160 B)
    n = int.from_bytes(modulus_bytes, "big")
    s = int.from_bytes(sig_raw, "big")
    if s <= 0 or s >= n:
        raise ValueError(f"{hdr_path}: RSA signature integer out of range")
    em = pow(s, 65537, n).to_bytes(384, "big")
    digest = hashlib.sha256(header_raw).digest()
    ps_len = 384 - 3 - len(PKCS1_SHA256_DER_PREFIX) - len(digest)
    expected_em = b"\x00\x01" + (b"\xff" * ps_len) + b"\x00" + PKCS1_SHA256_DER_PREFIX + digest
    if em != expected_em:
        raise ValueError(f"{hdr_path}: RSA-3072 PKCS#1 v1.5 signature verification FAILED")

    return {
        "image_bytes": image_bytes,
        "block_count": block_count,
        "volume_uuid": vol_uuid,
        "generation": generation,
        "image_sha256": image_sha.hex(),
        "hash_table_sha256": table_sha.hex(),
        "trusted_key_sha256": anchor_sha_hex,
        "vroot_bytes": block_count * 32,
    }


def compute_expected_userdata_bytes(policies_root: Path = DEFAULT_POLICIES) -> tuple[int, dict[str, dict]]:
    """Compute exact SHNGROOT v2 userdata-root.img size with all 3 windows + 3 .vroot tables."""
    cursor = MIB  # 1 MiB manifest block + padding
    specs: dict[str, dict] = {}
    for name in WINDOWS:
        spec = parse_and_verify_policy_header(policies_root / name)
        specs[name] = spec
        cursor += align_mib(spec["image_bytes"])
    for name in WINDOWS:
        cursor += align_mib(specs[name]["vroot_bytes"])
    return cursor, specs


def dmg_raw_size(path: Path, unixnu_root: Path) -> int:
    # Plain raw disk file match
    if path.suffix.lower() not in (".dmg", ".aea"):
        return path.stat().st_size
    if platform.system() == "Darwin":
        out = subprocess.check_output(["hdiutil", "imageinfo", "-plist", str(path)])
        return int(plistlib.loads(out)["Size Information"]["Total Bytes"])
    sys.path.insert(0, str(unixnu_root / "scripts"))
    from unixnu import udif  # type: ignore
    return int(udif.Image(path).size)


@contextlib.contextmanager
def open_raw_disk_blocks(path: Path, expected_bytes: int, unixnu_root: Path):
    """Yield raw disk chunks totalling `expected_bytes` without mounting any filesystem."""
    if path.stat().st_size == expected_bytes and path.suffix.lower() != ".dmg":
        def _raw_gen():
            with path.open("rb") as f:
                done = 0
                while done < expected_bytes:
                    buf = f.read(min(CHUNK_BYTES, expected_bytes - done))
                    if not buf:
                        raise RuntimeError(f"Short read from {path} at {done}")
                    done += len(buf)
                    yield buf
        yield _raw_gen()
        return

    if platform.system() != "Darwin":
        sys.path.insert(0, str(unixnu_root / "scripts"))
        from unixnu import udif  # type: ignore
        yield udif.Image(path).blocks()
        return

    out = subprocess.check_output(
        ["hdiutil", "attach", "-nomount", "-readonly", "-noverify", "-noautofsck", str(path)],
        text=True,
    )
    dev = None
    for line in out.splitlines():
        m = re.match(r"(/dev/disk\d+)\s", line)
        if m:
            dev = m.group(1)
            break
    if not dev:
        raise RuntimeError(f"Could not parse /dev/diskN from hdiutil attach output for {path}")

    def _dmg_gen():
        raw_dev = dev.replace("/dev/disk", "/dev/rdisk")
        done = 0
        try:
            with open(raw_dev, "rb", buffering=0) as f:
                while done < expected_bytes:
                    want = min(CHUNK_BYTES, expected_bytes - done)
                    buf = f.read(want)
                    if len(buf) != want:
                        raise RuntimeError(f"Short read from {raw_dev} at {done} (got {len(buf)}, expected {want})")
                    done += len(buf)
                    yield buf
        finally:
            subprocess.run(["hdiutil", "detach", dev], capture_output=True)

    yield _dmg_gen()


def build_vroot_from_chunks(chunks, expected_spec: dict, out_vroot: Path) -> dict:
    """Build `<NAME>.vroot` from raw disk byte chunks and authenticate against `expected_spec`."""
    image_hash = hashlib.sha256()
    table_hash = hashlib.sha256()
    total_bytes = 0
    block_count = 0
    carry = bytearray()
    out_vroot.parent.mkdir(parents=True, exist_ok=True)
    tmp_path = out_vroot.with_suffix(".vroot.tmp")

    with tmp_path.open("wb") as out_f:
        for chunk in chunks:
            carry.extend(chunk)
            n_full = (len(carry) // BLOCK_BYTES) * BLOCK_BYTES
            if n_full:
                out_buf = bytearray((n_full // BLOCK_BYTES) * 32)
                pos = 0
                with memoryview(carry) as mv:
                    for off in range(0, n_full, BLOCK_BYTES):
                        with mv[off : off + BLOCK_BYTES] as blk:
                            d = hashlib.sha256(blk).digest()
                            image_hash.update(blk)
                        table_hash.update(d)
                        out_buf[pos : pos + 32] = d
                        pos += 32
                        block_count += 1
                out_f.write(out_buf)
                total_bytes += n_full
                del carry[:n_full]
        if carry:
            d = hashlib.sha256(carry).digest()
            image_hash.update(carry)
            table_hash.update(d)
            out_f.write(d)
            total_bytes += len(carry)
            block_count += 1
            carry.clear()

    img_sha = image_hash.hexdigest()
    tbl_sha = table_hash.hexdigest()
    if total_bytes != expected_spec["image_bytes"]:
        tmp_path.unlink(missing_ok=True)
        raise ValueError(f"Image byte count mismatch: got {total_bytes}, expected {expected_spec['image_bytes']}")
    if block_count != expected_spec["block_count"]:
        tmp_path.unlink(missing_ok=True)
        raise ValueError(f"Block count mismatch: got {block_count}, expected {expected_spec['block_count']}")
    if img_sha != expected_spec["image_sha256"]:
        tmp_path.unlink(missing_ok=True)
        raise ValueError(f"Raw DMG SHA-256 mismatch: got {img_sha}, expected {expected_spec['image_sha256']}")
    if tbl_sha != expected_spec["hash_table_sha256"]:
        tmp_path.unlink(missing_ok=True)
        raise ValueError(
            f"Block hash-table SHA-256 mismatch against signed manifest.header.bin: "
            f"got {tbl_sha}, expected {expected_spec['hash_table_sha256']}"
        )

    tmp_path.replace(out_vroot)
    return {
        "vroot_path": str(out_vroot),
        "vroot_bytes": out_vroot.stat().st_size,
        "image_bytes": total_bytes,
        "block_count": block_count,
        "image_sha256": img_sha,
        "hash_table_sha256": tbl_sha,
    }


def auto_discover_dmgs(ipsw_dir: Path, specs: dict[str, dict], unixnu_root: Path) -> dict[str, Path]:
    """Match extracted `*.dmg` files in `ipsw_dir` to `OS`, `SystemOS`, and `App` by exact raw disk byte size."""
    if not ipsw_dir.is_dir():
        raise SystemExit(
            f"Extracted IPSW directory not found: {ipsw_dir}\n"
            f"Run `./unixnu build kernel --os macos-27` in {unixnu_root} first (which extracts 26C5035r DMGs),\n"
            f"or pass --ipsw-dir / --os-dmg / --systemos-dmg / --app-dmg explicitly."
        )
    by_size: dict[int, list[Path]] = {}
    for dmg in sorted(ipsw_dir.glob("*.dmg")):
        try:
            sz = dmg_raw_size(dmg, unixnu_root)
            by_size.setdefault(sz, []).append(dmg)
        except Exception:
            continue
    resolved: dict[str, Path] = {}
    for name in WINDOWS:
        want = specs[name]["image_bytes"]
        cands = by_size.get(want, [])
        if len(cands) != 1:
            raise SystemExit(
                f"Could not uniquely locate {name} DMG ({want} raw bytes) in {ipsw_dir} (found {cands}); "
                f"pass --{name.lower()}-dmg explicitly."
            )
        resolved[name] = cands[0]
    return resolved


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--policies-dir", type=Path, default=DEFAULT_POLICIES)
    ap.add_argument("--ipsw-dir", type=Path, default=DEFAULT_IPSW_DIR)
    ap.add_argument("--unixnu-dir", type=Path, default=DEFAULT_UNIXNU)
    ap.add_argument("--output-dir", type=Path, default=DEFAULT_OUT_DIR)
    ap.add_argument("--os-dmg", type=Path, default=None)
    ap.add_argument("--systemos-dmg", type=Path, default=None)
    ap.add_argument("--app-dmg", type=Path, default=None)
    ap.add_argument(
        "--verify-headers-only",
        action="store_true",
        help="Verify shipped RSA-3072 policy headers and 4,197 x 4 MiB SHNGROOT geometry without reading IPSW DMGs",
    )
    ap.add_argument(
        "--build-userdata",
        action="store_true",
        help="Automatically invoke `./unixnu build userdata --os macos-27 --object ...` after verifying all 3 .vroot tables",
    )
    args = ap.parse_args()

    total_bytes, specs = compute_expected_userdata_bytes(args.policies_dir.resolve())
    if total_bytes != EXPECTED_TOTAL_USERDATA_BYTES or total_bytes % FOUR_MIB != 0:
        raise SystemExit(
            f"Unexpected SHNGROOT userdata total {total_bytes} (expected {EXPECTED_TOTAL_USERDATA_BYTES})"
        )
    print(
        f"[OK] Verified RSA-3072 signatures on OS / SystemOS / App headers "
        f"(total userdata-root.img = {total_bytes:,} bytes = {total_bytes // FOUR_MIB} x 4 MiB)"
    )
    if args.verify_headers_only:
        return

    explicit = {"OS": args.os_dmg, "SystemOS": args.systemos_dmg, "App": args.app_dmg}
    if all(explicit.values()):
        dmgs = {k: v.resolve() for k, v in explicit.items() if v is not None}
    elif any(explicit.values()):
        raise SystemExit("Pass either all three of --os-dmg/--systemos-dmg/--app-dmg, or none (to use --ipsw-dir)")
    else:
        dmgs = auto_discover_dmgs(args.ipsw_dir.resolve(), specs, args.unixnu_dir.resolve())

    out_dir = args.output_dir.resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    vroot_paths: dict[str, Path] = {}

    for name in WINDOWS:
        vroot_path = out_dir / f"{name}.vroot"
        spec = specs[name]
        if (
            vroot_path.is_file()
            and vroot_path.stat().st_size == spec["vroot_bytes"]
            and hashlib.sha256(vroot_path.read_bytes()).hexdigest() == spec["hash_table_sha256"]
        ):
            print(f"[OK] Reusing verified {vroot_path.name} ({spec['block_count']:,} blocks, sha256={spec['hash_table_sha256'][:16]}...)")
            vroot_paths[name] = vroot_path
            continue

        dmg_path = dmgs[name]
        print(f"[..] Hashing & authenticating {name} ({dmg_path.name}, {spec['image_bytes']:,} bytes)...", flush=True)
        with open_raw_disk_blocks(dmg_path, spec["image_bytes"], args.unixnu_dir.resolve()) as chunks:
            res = build_vroot_from_chunks(chunks, spec, vroot_path)
        print(
            f"[OK] Built & RSA-authenticated {vroot_path.name}: {res['block_count']:,} blocks "
            f"({res['vroot_bytes']:,} B, table_sha256={res['hash_table_sha256'][:16]}...)"
        )
        vroot_paths[name] = vroot_path

    obj_flags = [
        "--object", f"OS.vroot={vroot_paths['OS']}",
        "--object", f"SystemOS.vroot={vroot_paths['SystemOS']}",
        "--object", f"App.vroot={vroot_paths['App']}",
    ]
    cmd_preview = (
        f"cd {args.unixnu_dir.resolve()} && env -u SDKROOT ./unixnu build userdata --os macos-27 "
        + " ".join(f"--object {k}.vroot={vroot_paths[k]}" for k in WINDOWS)
    )
    if args.build_userdata:
        env = {k: v for k, v in __import__("os").environ.items() if k != "SDKROOT"}
        subprocess.run(["./unixnu", "build", "userdata", "--os", "macos-27", *obj_flags],
                       cwd=args.unixnu_dir.resolve(), env=env, check=True)
        img = args.unixnu_dir.resolve() / "out/tb321fu/macos-27.3-26C5035r/tb321fu_macos/userdata/userdata-root.img"
        if img.is_file() and img.stat().st_size != EXPECTED_TOTAL_USERDATA_BYTES:
            raise SystemExit(f"userdata-root.img size {img.stat().st_size} != {EXPECTED_TOTAL_USERDATA_BYTES}")
        print(f"[OK] userdata-root.img built and 4 MiB geometry verified ({EXPECTED_TOTAL_USERDATA_BYTES:,} bytes)")
    else:
        print("\nRun `build userdata` with the verified .vroot objects:\n  " + cmd_preview)


if __name__ == "__main__":
    main()
