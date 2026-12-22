#!/usr/bin/env python3
"""Generate TB321FU Adreno 750v2 (0x43051401) firmware C headers from locally staged blobs.

Generates under <device-repo>/package/gpu_gen/:
  - FirmwareBytes.inc (LZ4-raw compressed a750_gmu.bin, a750_sqe.fw, a750_aqe.fw)
  - Nt01ZapImage.h    (kNt01ZapMeta 4044B + kNt01ZapSeg1 1072B from Lenovo TB321FU a750_zap.mbn)
"""
from __future__ import annotations

import hashlib
import os
import struct
import sys
from pathlib import Path

DEVICE_ROOT = Path(__file__).resolve().parents[1]
REPO_ROOT = DEVICE_ROOT.parent
BLOB_DIR = Path(os.environ.get("TB321FU_VENDOR_BLOBS", str(REPO_ROOT / "vendor_blobs/staged/adreno"))).resolve()
OUT_DIR = DEVICE_ROOT / "package/gpu_gen"

sys.path.insert(0, str(REPO_ROOT / "refs/UniXNU-qvanise/scripts"))
from stage_vendor_firmware import generate_firmware_bytes_inc, generate_zap_header


def split_zap_mbn(mbn: bytes) -> tuple[bytes, bytes]:
    if len(mbn) < 52 or mbn[:4] != b"\x7fELF" or mbn[4] != 1:
        raise RuntimeError(f"Expected ELF32 a750_zap.mbn, got {len(mbn)} bytes")
    e_phoff, _, _, _, e_phentsize, e_phnum = struct.unpack_from("<IIIHHH", mbn, 28)
    segs = []
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align = struct.unpack_from("<IIIIIIII", mbn, off)
        segs.append((p_type, p_flags, p_offset, p_filesz))
    if len(segs) < 3:
        raise RuntimeError(f"Unexpected zap ELF program header count: {len(segs)}")
    # ph[0] = ELF header + phdrs (0x0..0x94), ph[1] = loadable code segment (0x1000..0x1430),
    # ph[2] = hash/signature segment (0x2000..0x2f38)
    meta = mbn[segs[0][2] : segs[0][2] + segs[0][3]] + mbn[segs[2][2] : segs[2][2] + segs[2][3]]
    seg1 = mbn[segs[1][2] : segs[1][2] + segs[1][3]]
    return meta, seg1


def main() -> None:
    gmu = (BLOB_DIR / "a750_gmu.bin").read_bytes()
    sqe = (BLOB_DIR / "a750_sqe.fw").read_bytes()
    aqe = (BLOB_DIR / "a750_aqe.fw").read_bytes()
    zap = (BLOB_DIR / "a750_zap.mbn").read_bytes()
    zap_meta, zap_seg1 = split_zap_mbn(zap)

    OUT_DIR.mkdir(parents=True, exist_ok=True)
    (OUT_DIR / "FirmwareBytes.inc").write_text(generate_firmware_bytes_inc(gmu, sqe, aqe), encoding="utf-8")
    (OUT_DIR / "Nt01ZapImage.h").write_text(generate_zap_header(zap_meta, zap_seg1), encoding="utf-8")
    print(f"[OK] Generated {OUT_DIR / 'FirmwareBytes.inc'} (gmu={len(gmu)}, sqe={len(sqe)}, aqe={len(aqe)})")
    print(
        f"[OK] Generated {OUT_DIR / 'Nt01ZapImage.h'} "
        f"(meta={len(zap_meta)} sha={hashlib.sha256(zap_meta).hexdigest()[:12]}, "
        f"seg1={len(zap_seg1)} sha={hashlib.sha256(zap_seg1).hexdigest()[:12]})"
    )


if __name__ == "__main__":
    main()
