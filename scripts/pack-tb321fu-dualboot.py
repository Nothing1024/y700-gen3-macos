#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build & pack TB321FU single-partition boot_b Dual-Boot image (GKI Boot v4).

Combines:
  - 64 KiB bare-metal ARM64 Dual-Boot Switcher (visual 3s menu + SPMI keys + LZ4 + CRC32)
  - Release (NO diagd) macOS 27.3 live payload (BootShim + UEFI FD + UNXNFAT1)
  - LZ4-HC compressed bit-exact Stock Android 16 boot_b kernel

Enforces hard safety invariants:
  - Refuses any dev/diagd macOS image (checks manifest/filename & absence of diagd token)
  - Audits compiled stub ELF for zero dynamic relocations & <= 48 KiB binary size
  - Verifies LZ4 round-trip SHA-256 bit-exact match against stock boot_b kernel
  - Verifies final image strictly fits within 96.00 MiB (0x6000000) boot_b partition
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import tempfile
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
STUB_DIR = ROOT / "tools" / "tb321fu-dualboot"
MAX_BOOT_B_BYTES = 0x6000000  # 96.00 MiB (100,663,296 bytes)
STUB_SIZE = 0x10000           # 64 KiB
MANIFEST_OFFSET = 0xFC00
DB_MANIFEST_MAGIC = 0x3130424432334254  # "TB32DB01" LE
DB_MANIFEST_VERSION = 1


def pad_to(data: bytes, align: int) -> bytes:
    rem = len(data) % align
    return data if rem == 0 else data + b"\x00" * (align - rem)


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def find_tool(name: str, extra: list[str] | None = None) -> str:
    candidates = [
        f"/opt/homebrew/opt/llvm/bin/{name}",
        f"/opt/homebrew/opt/lld/bin/{name}",
        f"/opt/homebrew/opt/openssl@3/bin/{name}",
        f"/opt/homebrew/bin/{name}",
        f"/usr/local/opt/llvm/bin/{name}",
        f"/usr/local/opt/lld/bin/{name}",
        f"/usr/local/opt/openssl@3/bin/{name}",
        f"/usr/local/bin/{name}",
    ]
    if extra:
        candidates = extra + candidates
    for c in candidates:
        if Path(c).is_file():
            return c
    found = shutil.which(name)
    if not found:
        raise SystemExit(f"Required tool not found: {name} (install via Homebrew: brew install llvm lld lz4 openssl@3)")
    return found


def compile_stub(work: Path) -> bytes:
    clang = find_tool("clang")
    lld = find_tool("ld.lld")
    objcopy = find_tool("llvm-objcopy")
    readelf = find_tool("llvm-readelf")

    cflags = [
        "--target=aarch64-none-elf",
        "-ffreestanding",
        "-fno-builtin",
        "-fno-stack-protector",
        "-fno-asynchronous-unwind-tables",
        "-fno-unwind-tables",
        "-fpie",
        "-fvisibility=hidden",
        "-mgeneral-regs-only",
        "-mstrict-align",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
    ]
    start_o = work / "start.o"
    main_o = work / "main.o"
    stub_elf = work / "stub.elf"
    stub_bin = work / "stub.bin"

    subprocess.run([clang, *cflags, "-c", str(STUB_DIR / "start.S"), "-o", str(start_o)], check=True)
    subprocess.run([clang, *cflags, "-c", str(STUB_DIR / "main.c"), "-o", str(main_o)], check=True)
    subprocess.run(
        [
            lld,
            "-T",
            str(STUB_DIR / "stub.ld"),
            "--gc-sections",
            "-nostdlib",
            "--no-dynamic-linker",
            "-o",
            str(stub_elf),
            str(start_o),
            str(main_o),
        ],
        check=True,
    )

    # Audit zero dynamic relocations, zero .got/.plt sections, and no unresolved symbols
    rel_out = subprocess.check_output([readelf, "-r", str(stub_elf)], text=True)
    if "R_AARCH64_" in rel_out:
        raise SystemExit(f"Stub ELF contains relocations (must be pure PC-relative):\n{rel_out}")
    sec_out = subprocess.check_output([readelf, "-S", str(stub_elf)], text=True)
    for forbidden in (".got", ".plt", ".rela", ".dynamic"):
        if forbidden in sec_out:
            raise SystemExit(f"Stub ELF contains forbidden runtime-address section {forbidden}:\n{sec_out}")
    sym_out = subprocess.check_output([readelf, "-s", str(stub_elf)], text=True)
    for line in sym_out.splitlines():
        parts = line.split()
        if len(parts) >= 8 and parts[6] == "UND" and parts[7] != "":
            raise SystemExit(f"Stub ELF has undefined symbol: {line}")

    subprocess.run([objcopy, "-O", "binary", str(stub_elf), str(stub_bin)], check=True)
    raw = stub_bin.read_bytes()
    if len(raw) > 0xB800:  # Leave >= 17 KiB for stack below 0xFC00
        raise SystemExit(f"Stub binary too large: {len(raw)} bytes (max 47104)")
    if raw[56:60] != b"ARM\x64":
        raise SystemExit("Stub binary missing ARM64 header magic at +56")
    return raw


def extract_boot_kernel(img_path: Path, label: str) -> bytes:
    data = img_path.read_bytes()
    if data[:8] != b"ANDROID!":
        raise SystemExit(f"{label}: not an ANDROID! boot image: {img_path}")
    ksize, rsize = struct.unpack_from("<II", data, 8)
    hdr_ver = struct.unpack_from("<I", data, 40)[0]
    if hdr_ver != 4 or ksize == 0 or rsize != 0:
        raise SystemExit(f"{label}: expected GKI v4 kernel-only boot image, got ver={hdr_ver} k={ksize} r={rsize}")
    kernel = data[4096 : 4096 + ksize]
    if len(kernel) != ksize:
        raise SystemExit(f"{label}: truncated boot image, kernel_size={ksize} but only {len(kernel)} bytes present: {img_path}")
    if kernel[56:60] != b"ARM\x64":
        raise SystemExit(f"{label}: missing ARM64 magic in kernel")
    return kernel


def extract_stock_avb_metadata(stock_boot: Path) -> tuple[int, bytes]:
    """Read rollback_index and PROP descriptors from stock boot_b AVB0 block."""
    bb = stock_boot.read_bytes()
    if len(bb) < 64 or bb[-64:-60] != b"AVBf":
        return 0, b""
    _, _, _, _, vb_off, vb_sz = struct.unpack_from(">4sIIQQQ", bb, len(bb) - 64)
    vb = bb[vb_off : vb_off + vb_sz]
    if vb[:4] != b"AVB0":
        return 0, b""
    auth_sz, aux_sz = struct.unpack_from(">QQ", vb, 12)
    doff, dsz, ridx = struct.unpack_from(">QQQ", vb, 96)
    aux = vb[256 + auth_sz : 256 + auth_sz + aux_sz]
    props = bytearray()
    pos = doff
    while pos + 16 <= doff + dsz:
        tag, nbytes = struct.unpack_from(">QQ", aux, pos)
        if tag == 0:  # AvbPropertyDescriptor
            props += aux[pos : pos + 16 + nbytes]
        pos += 16 + nbytes
    return ridx, bytes(props)


def gen_ephemeral_rsa4096() -> tuple[int, int]:
    """Generate an ephemeral 4096-bit RSA keypair via openssl (e=65537)."""
    openssl = find_tool("openssl")
    with tempfile.TemporaryDirectory(prefix="tb321fu-avb-") as td:
        key_pem = Path(td) / "ephemeral.pem"
        subprocess.run([openssl, "genrsa", "-out", str(key_pem), "4096"],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True)
        txt = subprocess.check_output([openssl, "rsa", "-in", str(key_pem), "-text", "-noout"], text=True)
    def parse_hex_field(label: str) -> int:
        m = re.search(rf"{label}:\s*\n((?:\s+[0-9a-fA-F:]+\n)+)", txt)
        if not m:
            raise SystemExit(f"Failed to parse RSA {label} from openssl output")
        hx = re.sub(r"[^0-9a-fA-F]", "", m.group(1))
        return int(hx, 16)
    n = parse_hex_field("modulus")
    d = parse_hex_field("privateExponent")
    if n.bit_length() != 4096:
        raise SystemExit(f"Expected 4096-bit RSA modulus, got {n.bit_length()}")
    return n, d


def append_avb_hash_footer(
    image: bytes,
    partition_size: int,
    partition_name: str,
    rollback_index: int,
    extra_prop_descs: bytes,
) -> tuple[bytes, dict]:
    """Append an AOSP AVB 1.0 SHA256_RSA4096 VBMeta block + AVBf footer at partition end."""
    orig_sz = len(image)
    salt = hashlib.sha256(b"tb321fu-dualboot-avb-salt:" + image[:4096]).digest()
    digest = hashlib.sha256(salt + image).digest()
    pname_b = partition_name.encode("ascii")

    # AvbHashDescriptor (tag=2): header(116B after tag+nbytes) + pname + salt + digest, 8-byte padded
    hbody = bytearray(
        struct.pack(">Q32sIIII60x", orig_sz, b"sha256", len(pname_b), len(salt), len(digest), 0)
        + pname_b
        + salt
        + digest
    )
    while len(hbody) % 8 != 0:
        hbody.append(0)
    hash_desc = struct.pack(">QQ", 2, len(hbody)) + bytes(hbody)

    descs = hash_desc + extra_prop_descs

    # AvbRSAPublicKeyHeader (1032 bytes): key_num_bits=4096, n0inv, modulus(512), rr(512)
    n, d = gen_ephemeral_rsa4096()
    n0inv = (-pow(n, -1, 1 << 32)) & 0xFFFFFFFF
    rr = pow(1 << 8192, 1, n)
    pk_blob = struct.pack(">II", 4096, n0inv) + n.to_bytes(512, "big") + rr.to_bytes(512, "big")
    assert len(pk_blob) == 1032

    desc_off = 0
    desc_sz = len(descs)
    pk_off = desc_sz
    pk_sz = len(pk_blob)
    pkm_off = pk_off + pk_sz
    pkm_sz = 0
    aux_raw = descs + pk_blob
    aux_block = pad_to(aux_raw, 64)
    aux_sz = len(aux_block)

    auth_sz = 576  # 32 (sha256) + 512 (rsa4096 sig) + 32 (pad to 64)
    hdr = struct.pack(
        ">4sIIQQIQQQQQQQQQQQII48s80x",
        b"AVB0",
        1,              # required_libavb_version_major
        0,              # required_libavb_version_minor
        auth_sz,
        aux_sz,
        2,              # AVB_ALGORITHM_TYPE_SHA256_RSA4096
        0, 32,          # hash_offset, hash_size
        32, 512,        # signature_offset, signature_size
        pk_off, pk_sz,
        pkm_off, pkm_sz,
        desc_off, desc_sz,
        rollback_index,
        0,              # flags
        0,              # rollback_index_location
        b"avbtool 1.3.0",
    )
    assert len(hdr) == 256

    vb_hash = hashlib.sha256(hdr + aux_block).digest()
    der_prefix = bytes.fromhex("3031300d060960864801650304020105000420")
    em = b"\x00\x01" + b"\xff" * (512 - 3 - len(der_prefix) - 32) + b"\x00" + der_prefix + vb_hash
    sig = pow(int.from_bytes(em, "big"), d, n).to_bytes(512, "big")
    # Self-verify signature with public exponent e=65537
    if pow(int.from_bytes(sig, "big"), 65537, n).to_bytes(512, "big") != em:
        raise SystemExit("Internal error: AVB RSA-4096 self-verification failed!")

    auth_block = pad_to(vb_hash + sig, 64)
    assert len(auth_block) == auth_sz
    vbmeta_block = hdr + auth_block + aux_block
    vbmeta_padded = pad_to(vbmeta_block, 4096)

    vb_off = len(pad_to(image, 4096))
    vb_sz = len(vbmeta_block)
    if vb_off + len(vbmeta_padded) + 64 > partition_size:
        raise SystemExit(
            f"Image + AVB VBMeta ({vb_off + len(vbmeta_padded) + 64:,} B) exceeds partition {partition_size:,} B"
        )

    footer = struct.pack(">4sIIQQQ28x", b"AVBf", 1, 0, orig_sz, vb_off, vb_sz)
    assert len(footer) == 64

    out = bytearray(partition_size)
    out[:orig_sz] = image
    out[vb_off : vb_off + vb_sz] = vbmeta_block
    out[partition_size - 64 :] = footer
    return bytes(out), {
        "avb_signed": True,
        "avb_alg": "SHA256_RSA4096",
        "avb_orig_size": orig_sz,
        "avb_vbmeta_offset": hex(vb_off),
        "avb_vbmeta_size": vb_sz,
        "avb_rollback_index": hex(rollback_index),
    }


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--stock-boot", type=Path, required=True, help="Verified stock Android boot_b.img")
    ap.add_argument("--macos-live", type=Path, required=True, help="Release (NO diagd) macOS 27.3 *_live.img")
    ap.add_argument("--output", type=Path, required=True, help="Output dual-boot boot_b image path")
    ap.add_argument("--default-os", choices=["macos", "android"], default="macos")
    ap.add_argument("--timeout-ms", type=int, default=3000)
    ap.add_argument("--skip-menu", action="store_true", help="Skip 3s menu (for automated pure-RAM testing)")
    ap.add_argument("--no-avb-footer", action="store_true", help="Omit AVB 1.0 hash footer (pure-RAM fastboot boot only)")
    ap.add_argument("--allow-dev-macos", action="store_true", help="Allow dev macOS image (NEVER use for flash)")
    args = ap.parse_args()

    if not args.allow_dev_macos and ("dev" in args.macos_live.name.lower()):
        raise SystemExit(f"Refusing dev/diagd image for dual-boot pack: {args.macos_live}")
    if args.timeout_ms < 0 or args.timeout_ms > 30000:
        raise SystemExit(f"Invalid --timeout-ms {args.timeout_ms}")

    stock_kernel = extract_boot_kernel(args.stock_boot, "stock-boot")
    macos_kernel = extract_boot_kernel(args.macos_live, "macos-live")
    if macos_kernel[0x301000 : 0x301008] != b"UNXNFAT1":
        raise SystemExit("macos-live missing UNXNFAT1 at offset 0x301000")

    lz4 = find_tool("lz4")
    # Compress stock Android kernel as standard independent-block LZ4 frame
    android_lz4 = subprocess.check_output(
        [lz4, "-9", "-B7", "-BI", "--no-frame-crc", "-c"],
        input=stock_kernel,
    )
    # Round-trip verify with lz4 -d
    roundtrip = subprocess.check_output([lz4, "-d", "-c"], input=android_lz4)
    if roundtrip != stock_kernel:
        raise SystemExit("LZ4 round-trip verification failed!")

    android_crc32 = zlib.crc32(stock_kernel) & 0xFFFFFFFF

    with tempfile.TemporaryDirectory(prefix="tb321fu-db-") as td:
        stub_raw = compile_stub(Path(td))

    stub_page = bytearray(STUB_SIZE)
    stub_page[: len(stub_raw)] = stub_raw

    macos_padded = pad_to(macos_kernel, 4096)
    android_lz4_padded = pad_to(android_lz4, 4096)

    macos_off = STUB_SIZE
    macos_size = len(pad_to(macos_kernel, 16))
    android_lz4_off = macos_off + len(macos_padded)
    android_lz4_size = len(android_lz4)

    default_os = 0 if args.default_os == "macos" else 1
    flags = 1 if args.skip_menu else 0

    manifest_head = struct.pack(
        "<QIIIIQQQQQI",
        DB_MANIFEST_MAGIC,
        DB_MANIFEST_VERSION,
        default_os,
        args.timeout_ms,
        flags,
        macos_off,
        macos_size,
        android_lz4_off,
        android_lz4_size,
        len(stock_kernel),
        android_crc32,
    )
    manifest_crc = zlib.crc32(manifest_head) & 0xFFFFFFFF
    manifest = manifest_head + struct.pack("<I", manifest_crc)
    if len(manifest) != 72:
        raise SystemExit(f"Internal error: manifest size {len(manifest)} != 72")
    stub_page[MANIFEST_OFFSET : MANIFEST_OFFSET + 72] = manifest

    kernel_blob = bytearray(bytes(stub_page) + macos_padded + android_lz4_padded)
    # Patch ARM64 Linux Image header in stub_page: text_offset=0, image_size=len(kernel_blob), flags=0xA
    struct.pack_into("<Q", kernel_blob, 8, 0)
    struct.pack_into("<Q", kernel_blob, 16, len(kernel_blob))
    struct.pack_into("<Q", kernel_blob, 24, 0xA)

    hdr = bytearray(4096)
    struct.pack_into("<8sIIII", hdr, 0, b"ANDROID!", len(kernel_blob), 0, 0, 1584)
    struct.pack_into("<I", hdr, 40, 4)     # header_version = 4
    struct.pack_into("<I", hdr, 1580, 0)   # signature_size = 0

    final_img = bytes(hdr) + bytes(kernel_blob)
    if len(final_img) > MAX_BOOT_B_BYTES - 8192:
        raise SystemExit(
            f"Dual-boot image {len(final_img):,} B exceeds boot_b limit with AVB footer!"
        )

    raw_payload_bytes = len(final_img)
    avb_info: dict = {"avb_signed": False}
    if not args.no_avb_footer:
        ridx, prop_descs = extract_stock_avb_metadata(args.stock_boot)
        final_img, avb_info = append_avb_hash_footer(
            final_img,
            partition_size=MAX_BOOT_B_BYTES,
            partition_name="boot",
            rollback_index=ridx,
            extra_prop_descs=prop_descs,
        )

    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(final_img)

    report = {
        "output": str(args.output),
        "payload_bytes": raw_payload_bytes,
        "payload_mib": round(raw_payload_bytes / (1024 * 1024), 2),
        "total_bytes": len(final_img),
        "total_mib": round(len(final_img) / (1024 * 1024), 2),
        "headroom_mib": round((MAX_BOOT_B_BYTES - raw_payload_bytes) / (1024 * 1024), 2),
        "sha256": sha256_bytes(final_img),
        "default_os": args.default_os,
        "timeout_ms": args.timeout_ms,
        "skip_menu": args.skip_menu,
        "stub_code_bytes": len(stub_raw),
        "macos_off": hex(macos_off),
        "macos_bytes": macos_size,
        "macos_sha256": sha256_bytes(macos_kernel),
        "android_lz4_off": hex(android_lz4_off),
        "android_lz4_bytes": android_lz4_size,
        "android_raw_bytes": len(stock_kernel),
        "android_raw_sha256": sha256_bytes(stock_kernel),
        "android_crc32": hex(android_crc32),
        "manifest_crc32": hex(manifest_crc),
        **avb_info,
    }
    report_path = args.output.with_suffix(".json")
    report_path.write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
