#!/usr/bin/env python3
"""Assemble and offline-verify TB321FU macOS 27.3 (26C5035r) Gate-2+ boot images.

Produces TWO UNXNFAT1-compressed Android boot v4 images (BootShim + SILICIUM_UEFI.fd + UNXNFAT1 payload):
  1. tb321fu_macos27_gate2_initdata.img  (includes data-reset=1 + autoreset=180; boot ONCE to initialize 13 GiB Data)
  2. tb321fu_macos27_gate2_live.img      (NO data-reset=1, autoreset=180; used for all subsequent boots)
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import runpy
import secrets
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib

HERE = Path(__file__).resolve()
DEVICE = Path(os.environ.get("UNIXNU_DEVICE", HERE.parents[1])).resolve()
UNIXNU = DEVICE.parent
CORE = UNIXNU / "refs/UniXNU"
UEFI = UNIXNU / "mu-silicium"
MU_BASECORE = UEFI / "Mu_Basecore"
WORK = CORE / "out/tb321fu/macos-27.3-26C5035r/tb321fu_macos"
FD_PATH = UEFI / "Build/tb321fuPkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd"
KERNEL_PATH = WORK / "kernel/kernel.macho"
APPLE_TRUST = WORK / "apple-trust-26C5035r.bundle"
VROOT_POLICIES = WORK / "tree/build/tb321fu-source-storage/root-policies.bin"
DATA_SEED = DEVICE / ".cache/data-macos27-13g.dbr"
M2A_BUNDLE = DEVICE / ".cache/m2a-macos27/out/GPUBundles/Metal2Adreno.bundle"
NMV2_BUNDLE = DEVICE / ".cache/nm-macos27/out/GPUBundles/NativeAdrenoMetal.bundle"
BOOTSHIM_DIR = DEVICE / ".cache/tb321fu-bootshim-stage/bootshim"
ABSENT_BIN_DIR = DEVICE / ".cache/tb321fu-absent-stage/bin"
DIAGD_STAGE = DEVICE / ".cache/tb321fu-diagd-stage"
IRIS_FW_STAGE = DEVICE / ".cache/tb321fu-iris-fw-stage/firmware"
WIFI_STAGE = DEVICE / ".cache/tb321fu-wifi-stage"
BT_FW_STAGE = DEVICE / ".cache/tb321fu-bt-fw-stage/firmware"
BT_USERLAND_STAGE = DEVICE / ".cache/tb321fu-bt-userland"
LPASS_FW_STAGE = DEVICE / ".cache/tb321fu-lpass-fw-stage/firmware"
AUDIO_HAL_STAGE = DEVICE / ".cache/tb321fu-audio-hal-stage/ShengAudio.driver"
UX_STAGE = DEVICE / ".cache/tb321fu-ux-stage"
OUT_DIR = UNIXNU / "out_images"
CLANG_BIN = UNIXNU / "toolchain-llvm23"

UNIQUE_CHIP_ID = "ee3f1d09"
FD_BASE = 0xA7100000
FD_SIZE = 0x300000
EMBED_OFFSET = 0x301000  # PA 0xA8000000 + 0x301000 = 0xA8301000
MAX_IMAGE_BYTES = 204480512

sys.path.insert(0, str(CORE / "scripts"))
sys.path.insert(0, str(HERE.parent))
from unixnu import cli, payload, ramdisk  # noqa: E402
from unixnu.config import Context  # noqa: E402
from inject_gpu_adt import parse_adt, patch_adt_bytes  # noqa: E402


def resolve_pack_build_id() -> str:
    try:
        sha12 = subprocess.check_output(
            ["git", "-C", str(DEVICE), "rev-parse", "--short=12", "HEAD"],
            text=True, stderr=subprocess.DEVNULL,
        ).strip()
        dirty = subprocess.run(["git", "-C", str(DEVICE), "diff", "--quiet", "HEAD"]).returncode != 0
        pack_id = f"{sha12}-dirty" if dirty else sha12
    except Exception:
        pack_id = "unknown"
    rep_path = WORK / "tree/build/native-legacy-display/build-report.json"
    if rep_path.is_file():
        try:
            k_id = str(json.loads(rep_path.read_text()).get("build_id", "")).strip()
            if k_id and pack_id != "unknown" and k_id != pack_id:
                print(f"[WARN] Pack build_id ({pack_id}) != kernel build_id ({k_id}); bootguard will flag STALE")
        except Exception:
            pass
    return pack_id


def sha_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha_file(path: Path) -> str:
    return sha_bytes(path.read_bytes())


def pad8(b: bytes) -> bytes:
    return b + bytes((-len(b)) % 8)


def pad4k(b: bytes) -> bytes:
    return b + bytes((-len(b)) % 4096)


def write_ngpuadd2(path: Path, entries: list[tuple[str, int, bytes]]) -> None:
    dedup: dict[str, tuple[int, bytes]] = {}
    order: list[str] = []
    for name, mode, body in entries:
        if name not in dedup:
            order.append(name)
        dedup[name] = (mode, body)
    out = bytearray()
    for name in order:
        mode, body = dedup[name]
        raw = name.encode("utf-8") + b"\0"
        if not (1 < len(raw) <= 160) or name.startswith("/") or ".." in Path(name).parts:
            raise SystemExit(f"Invalid NGPUADD2 entry path: {name}")
        packed = zlib.compress(body, 9)
        out += struct.pack("<IIQQ", len(raw), mode, len(body), len(packed))
        out += pad8(raw)
        out += pad8(packed)
    blob = b"NGPUADD2" + struct.pack("<IIQ", len(order), 0, 24 + len(out)) + bytes(out)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(blob)


def add_dir_entries(entries: list[tuple[str, int, bytes]], prefix: str, base: Path) -> None:
    if not base.is_dir():
        raise SystemExit(f"Missing addon staging directory for {prefix}: {base}")
    for p in sorted(x for x in base.rglob("*") if x.is_file()):
        rel = p.relative_to(base).as_posix()
        name = f"{prefix.rstrip('/')}/{rel}" if prefix else rel
        mode = 0o755 if os.access(p, os.X_OK) else 0o644
        entries.append((name, mode, p.read_bytes()))


def verify_and_collect_cdhashes(addon_path: Path) -> tuple[list[str], list[str]]:
    data = addon_path.read_bytes()
    if data[:8] != b"NGPUADD2" or struct.unpack_from("<Q", data, 16)[0] != len(data):
        raise SystemExit("Malformed NGPUADD2 blob")
    count = struct.unpack_from("<I", data, 8)[0]
    at = 24
    names: list[str] = []
    hashes: set[str] = set()
    with tempfile.TemporaryDirectory(prefix="tb321fu-addon-verify-") as td:
        work = Path(td)
        exe_paths: list[tuple[str, Path]] = []
        for _ in range(count):
            plen, mode, size, packed = struct.unpack_from("<IIQQ", data, at)
            at += 24
            name = data[at : at + plen - 1].decode("utf-8")
            at += (plen + 7) & ~7
            body = zlib.decompress(data[at : at + packed])
            at += (packed + 7) & ~7
            if len(body) != size:
                raise SystemExit(f"Size mismatch in NGPUADD2 entry {name}")
            names.append(name)
            dst = work / name
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_bytes(body)
            dst.chmod(mode & 0o777)
            if body[:4] in (b"\xcf\xfa\xed\xfe", b"\xca\xfe\xba\xbe"):
                exe_paths.append((name, dst))
        if at != len(data):
            raise SystemExit("Trailing bytes in NGPUADD2 blob")
        for name, dst in exe_paths:
            # Unchanged Apple system bundles (e.g. BTAudioHALPlugin.driver) may carry Apple v2 signatures
            is_apple_sys = name.startswith("audio/")
            if not is_apple_sys:
                subprocess.run(["codesign", "--verify", "--strict", str(dst)], check=True)
            detail = subprocess.run(
                ["codesign", "--display", "--verbose=4", str(dst)],
                check=True,
                capture_output=True,
                text=True,
            ).stderr
            m = re.search(r"^CDHash=([0-9a-f]{40})$", detail, re.M)
            if not m:
                raise SystemExit(f"No CDHash on {name}")
            hashes.add(m.group(1))
        cache = work / "xpc/launchd.plist"
        if cache.is_file():
            sig = cache.with_suffix(".plist.sig")
            if not sig.is_file():
                raise SystemExit("xpc/launchd.plist missing detached .sig")
            subprocess.run(["codesign", "--verify", "--strict", "--detached", str(sig), str(cache)], check=True)
            detail = subprocess.run(
                ["codesign", "--display", "--verbose=4", "--detached", str(sig), str(cache)],
                check=True,
                capture_output=True,
                text=True,
            ).stderr
            m = re.search(r"^CDHash=([0-9a-f]{40})$", detail, re.M)
            if not m:
                raise SystemExit("No CDHash on detached xpc/launchd.plist")
            hashes.add(m.group(1))
    return names, sorted(hashes)


def build_owner_trust(apple_trust: Path, out_trust: Path, cdhashes: list[str]) -> dict:
    raw = apple_trust.read_bytes()
    count = struct.unpack_from("<I", raw)[0]
    offsets = list(struct.unpack_from(f"<{count}I", raw, 4)) + [len(raw)]
    known: set[str] = set()
    for idx in range(count):
        mod = raw[offsets[idx] : offsets[idx + 1]]
        ver, _, entries = struct.unpack_from("<I16sI", mod)
        stride = {0: 20, 1: 22, 2: 24}[ver]
        if len(mod) != 24 + entries * stride:
            raise SystemExit(f"Invalid trust module {idx}")
        for i in range(entries):
            known.add(mod[24 + i * stride : 44 + i * stride].hex())
    missing = sorted(set(cdhashes) - known)
    if missing:
        subprocess.run(
            [sys.executable, str(CORE / "scripts/trust-append-module.py"), str(apple_trust), str(out_trust), *missing],
            check=True,
        )
    else:
        shutil.copyfile(apple_trust, out_trust)
    # Validate DarwinBoot ValidTrustCaches() bundle layout
    bundle = out_trust.read_bytes()
    bcount = struct.unpack_from("<I", bundle)[0]
    boffs = list(struct.unpack_from(f"<{bcount}I", bundle, 4)) + [len(bundle)]
    if bcount < 3 or boffs[0] != 4 + 4 * bcount:
        raise SystemExit("Invalid owner trust bundle header")
    for idx in range(bcount):
        mod = bundle[boffs[idx] : boffs[idx + 1]]
        ver, _, entries = struct.unpack_from("<I16sI", mod)
        stride = {0: 20, 1: 22, 2: 24}[ver]
        if len(mod) != 24 + entries * stride:
            raise SystemExit(f"Invalid owner trust module {idx}")
    return {"base_modules": count, "final_modules": bcount, "appended_cdhashes": missing}


def build_bootshim(scratch: Path) -> bytes:
    shim_o = scratch / "shim.o"
    shim_bin = scratch / "shim.bin"
    clang = next(
        (
            Path(c)
            for c in (
                CLANG_BIN / "clang",
                Path("/opt/homebrew/opt/llvm/bin/clang"),
                Path("/usr/local/opt/llvm/bin/clang"),
                shutil.which("clang") or "",
            )
            if str(c) and Path(c).is_file()
        ),
        None,
    )
    objcopy = next(
        (
            Path(c)
            for c in (
                CLANG_BIN / "llvm-objcopy",
                Path("/opt/homebrew/opt/llvm/bin/llvm-objcopy"),
                Path("/usr/local/opt/llvm/bin/llvm-objcopy"),
                shutil.which("llvm-objcopy") or "",
            )
            if str(c) and Path(c).is_file()
        ),
        None,
    )
    if not clang or not objcopy:
        raise SystemExit("clang / llvm-objcopy not found (run: brew install llvm)")
    subprocess.run(
        [
            str(clang),
            "--target=aarch64-none-elf",
            "-c",
            f"-DFD_BASE={FD_BASE}",
            f"-DFD_SIZE={FD_SIZE}",
            "-DREQUIRES_KERNEL_HEADER=1",
            str(UEFI / "BootShim/BootShim.S"),
            "-o",
            str(shim_o),
        ],
        check=True,
    )
    subprocess.run([str(objcopy), "-O", "binary", str(shim_o), str(shim_bin)], check=True)
    shim = shim_bin.read_bytes()
    if shim[56:60] != b"ARM\x64":
        raise SystemExit("BootShim missing ARM64 magic")
    shim_text, shim_size = struct.unpack_from("<QQ", shim, 8)
    if shim_text != FD_BASE or shim_size != FD_SIZE + len(shim):
        raise SystemExit("BootShim header mismatch")
    return shim


def patch_fat_adt_and_verify(fat_img: Path) -> dict:
    env = dict(os.environ, MTOOLS_SKIP_CHECK="1", TZ="UTC")
    with tempfile.TemporaryDirectory(prefix="tb321fu-fat-adt-") as td:
        work = Path(td)
        adt_file = work / "kernel.macho.adt"
        toml_file = work / "unixnu.toml"
        subprocess.run(["mcopy", "-i", str(fat_img), "::/EFI/UniXNU/Payloads/kernel.macho.adt", str(adt_file)], check=True, env=env)
        subprocess.run(["mcopy", "-i", str(fat_img), "::/EFI/UniXNU/unixnu.toml", str(toml_file)], check=True, env=env)
        orig_adt = adt_file.read_bytes()
        patched_adt = patch_adt_bytes(orig_adt)
        adt_file.write_bytes(patched_adt)
        subprocess.run(["mdel", "-i", str(fat_img), "::/EFI/UniXNU/Payloads/kernel.macho.adt"], check=True, env=env)
        subprocess.run(["mcopy", "-i", str(fat_img), "-m", str(adt_file), "::/EFI/UniXNU/Payloads/kernel.macho.adt"], check=True, env=env)

        # Read back from FAT and verify all 16 nt01-* nodes + /chosen memory-map keys + text-fixups
        readback = work / "readback.adt"
        subprocess.run(["mcopy", "-i", str(fat_img), "::/EFI/UniXNU/Payloads/kernel.macho.adt", str(readback)], check=True, env=env)
        rb_bytes = readback.read_bytes()
        if rb_bytes != patched_adt:
            raise SystemExit("FAT read-back ADT bytes differ from patched ADT")
        tree, end = parse_adt(rb_bytes)
        if end != len(rb_bytes):
            raise SystemExit("Patched ADT parse length mismatch")

        root_model = dict(tree[0]).get("model", b"").rstrip(b"\0").decode("utf-8", errors="ignore")
        if root_model != "TB321FU":
            raise SystemExit(f"Expected root ADT model 'TB321FU' (non-notched), got {root_model!r}")

        nt01_nodes = []
        memmap_keys = []
        has_text_fixups = False
        bad_product_keys = []
        for props, children in tree[1]:
            pm = dict(props)
            name = pm.get("name", b"").rstrip(b"\0").decode("utf-8", errors="ignore")
            if name == "arm-io":
                for cp, _ in children:
                    cn = dict(cp).get("name", b"").rstrip(b"\0").decode("utf-8", errors="ignore")
                    if cn.startswith("nt01-"):
                        nt01_nodes.append(cn)
            elif name == "product":
                for forbidden in (
                    "partially-occluded-display",
                    "has-round-cornered-mac-display",
                    "thin-bezel",
                    "artwork-device-subtype",
                ):
                    if forbidden in pm:
                        bad_product_keys.append(forbidden)
            elif name == "chosen":
                has_text_fixups = "text-fixups" in pm
                for cp, _ in children:
                    cpm = dict(cp)
                    if cpm.get("name", b"").rstrip(b"\0") == b"memory-map":
                        memmap_keys = [k for k, _ in cp if k != "name"]

        required_map = {"PackedRAMDisk", "TrustCache", "GpuAddon", "RootPolicies"}
        if len(nt01_nodes) != 16:
            raise SystemExit(f"Expected 16 nt01-* GPU nodes in ADT, got {len(nt01_nodes)}: {nt01_nodes}")
        if bad_product_keys:
            raise SystemExit(f"Forbidden notched/letterbox keys still in /product ADT: {bad_product_keys}")
        if not required_map.issubset(set(memmap_keys)):
            raise SystemExit(f"Missing /chosen/memory-map entries: got {memmap_keys}, need {required_map}")
        if not has_text_fixups:
            raise SystemExit("Missing /chosen/text-fixups in ADT")

        toml_text = toml_file.read_text()
        m_args = re.search(r'^args = "([^"]*)"$', toml_text, re.M)
        if not m_args:
            raise SystemExit("Could not find args line in unixnu.toml")
        args_line = m_args.group(1)
        if len(args_line) > 1000:
            raise SystemExit(f"kernel args length {len(args_line)} exceeds 1000-byte DarwinBoot limit")
        return {
            "adt_orig_bytes": len(orig_adt),
            "adt_patched_bytes": len(patched_adt),
            "adt_sha256": sha_bytes(patched_adt),
            "nt01_nodes": len(nt01_nodes),
            "memory_map_keys": memmap_keys,
            "kernel_args": args_line,
            "kernel_args_len": len(args_line),
        }


def pack_boot_image(shim: bytes, fd: bytes, unxnfat_blob: bytes, out_img: Path) -> dict:
    prefix = pad4k(shim + fd)
    if len(prefix) != EMBED_OFFSET:
        raise SystemExit(f"BootShim+FD prefix size 0x{len(prefix):x} != 0x{EMBED_OFFSET:x}")
    kernel = bytearray(prefix + pad4k(unxnfat_blob))
    struct.pack_into("<Q", kernel, 8, 0)            # text_offset = 0 -> loads at PA 0xA8000000
    struct.pack_into("<Q", kernel, 16, len(kernel)) # image_size = BootShim + FD + UNXNFAT1
    struct.pack_into("<Q", kernel, 24, 0xA)         # LE, 4K pages, anywhere

    hdr = bytearray(4096)
    struct.pack_into("<8sIIII", hdr, 0, b"ANDROID!", len(kernel), 0, 0, 1584)
    struct.pack_into("<I", hdr, 40, 4)
    struct.pack_into("<I", hdr, 1580, 0)
    image = bytes(hdr) + bytes(kernel)
    if len(image) > MAX_IMAGE_BYTES:
        raise SystemExit(f"Packed boot.img {len(image)} exceeds max_image_bytes {MAX_IMAGE_BYTES}")
    out_img.parent.mkdir(parents=True, exist_ok=True)
    out_img.write_bytes(image)

    check = out_img.read_bytes()
    if check[:8] != b"ANDROID!" or check[4096 + 56 : 4096 + 60] != b"ARM\x64":
        raise SystemExit("Boot image header verification failed")
    if check[4096 + len(shim) : 4096 + len(shim) + len(fd)] != fd:
        raise SystemExit("Embedded FD mismatch")
    embed_hdr = check[4096 + EMBED_OFFSET : 4096 + EMBED_OFFSET + 24]
    magic, logical_bytes, chunk_size, chunk_count = struct.unpack("<8sQII", embed_hdr)
    if magic != b"UNXNFAT1" or chunk_size != 1024 * 1024:
        raise SystemExit("Embedded UNXNFAT1 magic/header verification failed")
    return {
        "image": str(out_img),
        "image_bytes": len(check),
        "image_mib": round(len(check) / (1024 * 1024), 2),
        "image_sha256": sha_bytes(check),
        "unxnfat1_bytes": len(unxnfat_blob),
        "logical_fat_bytes": logical_bytes,
        "chunk_count": chunk_count,
    }


def build_variant(
    variant_name: str,
    extra_kernel_args: list[str],
    addon_path: Path,
    owner_trust: Path,
    shim: bytes,
    fd: bytes,
    out_img: Path,
    scratch: Path,
    data_seed: Path = DATA_SEED,
) -> dict:
    old_cwd = os.getcwd()
    try:
        os.chdir(CORE)
        cli_args = [
            "build",
            "payload",
            "--os",
            "macos-27",
            "-D",
            str(DEVICE),
            "--unique-chip-id",
            UNIQUE_CHIP_ID,
            "--kernel",
            str(KERNEL_PATH),
            "--data-ramdisk",
            str(data_seed),
            "--owner-trust-cache",
            str(owner_trust),
            "--gpu-addon",
            str(addon_path),
        ]
        for karg in extra_kernel_args:
            cli_args += ["--kernel-arg", karg]
        parsed = cli.parser().parse_args(cli_args)
        ctx = Context(parsed)
        ctx.board["payload"]["runtime"]["enabled"] = False
        payload.begin_build(ctx)
        fat_img = payload.build(ctx)
        payload.finish_build(ctx)
    finally:
        os.chdir(old_cwd)

    variant_fat = scratch / f"payload-{variant_name}.img"
    shutil.copyfile(fat_img, variant_fat)
    adt_info = patch_fat_adt_and_verify(variant_fat)

    packed_fat = scratch / f"payload-{variant_name}.unxnfat1"
    ramdisk.encode(variant_fat, packed_fat, MU_BASECORE)

    # Round-trip decode check on first variant to guarantee lossless TianoCompress
    if variant_name == "initdata":
        decoded_fat = scratch / f"payload-{variant_name}.decoded.img"
        ramdisk.decode(packed_fat, decoded_fat, MU_BASECORE)
        if sha_file(decoded_fat) != sha_file(variant_fat):
            raise SystemExit("UNXNFAT1 round-trip decode SHA-256 mismatch!")
        decoded_fat.unlink()

    img_info = pack_boot_image(shim, fd, packed_fat.read_bytes(), out_img)
    img_info.update(adt_info)
    return img_info


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument(
        "--extra-dir",
        nargs=2,
        action="append",
        default=[],
        metavar=("PREFIX", "DIR"),
        help="Additional PREFIX DIR pairs to include in NGPUADD2 gpuaddon.bin",
    )
    ap.add_argument("--tag", default="gate2", help="Output image tag (default: gate2)")
    ap.add_argument("--live-only", action="store_true", help="Only build the live (non-data-reset) image")
    ap.add_argument("--autoreset", type=int, default=180, help="Fallback autoreset seconds (default: 180)")
    ap.add_argument(
        "--legacy-bt-userland",
        action="store_true",
        help="Include legacy binary-patched bluetoothd/BlueTool/QcaBTType0.dylib (default: off, use stock Apple binaries with ErhaiBtHciShim)",
    )
    ap.add_argument(
        "--dev-diagd",
        action="store_true",
        help="Enable token-authenticated tb321fu-diagd HTTP telemetry daemon (default: OFF for daily/public builds)",
    )
    ap.add_argument(
        "--diagd-token",
        default="",
        help="Explicit hex token for --dev-diagd (default: generate random 32-hex-char token saved to out_images/*_diagd.token)",
    )
    ap.add_argument(
        "--metal-backend",
        choices=("nmv2", "m2a"),
        default="nmv2",
        help="Metal userspace backend to pack into this isolated pure-RAM image (default: nmv2)",
    )
    ap.add_argument(
        "--data-seed",
        type=Path,
        default=None,
        help="Explicit packed DBRDISK1 Data seed (.dbr); defaults to .cache/data-macos27-130g.dbr if present else data-macos27-13g.dbr",
    )
    args = ap.parse_args()

    data_seed = (
        args.data_seed.resolve()
        if args.data_seed is not None
        else (
            DEVICE / ".cache/data-macos27-130g.dbr"
            if (DEVICE / ".cache/data-macos27-130g.dbr").is_file()
            else DATA_SEED
        )
    )
    metal_exe = (
        NMV2_BUNDLE / "Contents/MacOS/NativeAdrenoMetal"
        if args.metal_backend == "nmv2"
        else M2A_BUNDLE / "Contents/MacOS/Metal2Adreno"
    )
    stage_helper = HERE.with_name("stage-tb321fu-gate2-runtime.py")
    if stage_helper.is_file() and (
        not (ABSENT_BIN_DIR / "unixnu-absentd").is_file()
        or not (DIAGD_STAGE / "bin/tb321fu-diagd").is_file()
        or not (AUDIO_HAL_STAGE / "Contents/MacOS/ShengAudio").is_file()
    ):
        clean_env = {k: v for k, v in os.environ.items() if k != "SDKROOT"}
        clean_env["UNIXNU_DEVICE"] = str(DEVICE)
        subprocess.run([sys.executable, str(stage_helper)], env=clean_env, check=True)
    elif stage_helper.is_file():
        # Refresh the paired HAL without restaging unrelated firmware on a warm build.
        runpy.run_path(str(stage_helper))["build_audio_hal"](force=True)

    required = [
        FD_PATH,
        KERNEL_PATH,
        APPLE_TRUST,
        VROOT_POLICIES,
        data_seed,
        metal_exe,
        BOOTSHIM_DIR / "apfs_boot_util",
        ABSENT_BIN_DIR / "unixnu-absentd",
        DIAGD_STAGE / "bin/tb321fu-diagd",
        DIAGD_STAGE / "Library/LaunchDaemons/com.tb321fu.diagd.plist",
        MU_BASECORE / "BaseTools/Source/C/bin/TianoCompress",
    ]
    for req in required:
        if not req.is_file():
            raise SystemExit(f"Missing required Gate-2 input: {req}")

    scratch = WORK / f"{args.tag}-pack"
    scratch.mkdir(parents=True, exist_ok=True)

    # 1. Assemble NGPUADD2 gpuaddon.bin
    build_id = resolve_pack_build_id()
    diagd_token = ""
    if args.dev_diagd:
        diagd_token = args.diagd_token.strip() or secrets.token_hex(16)
        tok_path = OUT_DIR / f"tb321fu_macos27_{args.tag}_diagd.token"
        tok_path.parent.mkdir(parents=True, exist_ok=True)
        if tok_path.is_file():
            prev_path = tok_path.with_name(f"{tok_path.name}.prev.{os.getpid()}")
            shutil.copyfile(tok_path, prev_path)
            os.chmod(prev_path, 0o600)
        tok_path.write_text(diagd_token + "\n")
        os.chmod(tok_path, 0o600)
        print(f"[DEV] tb321fu-diagd enabled (token saved to {tok_path}, mode 0600)")
    entries: list[tuple[str, int, bytes]] = []
    entries.append(("etc/tb321fu-build-id", 0o644, (build_id + "\n").encode("utf-8")))
    if diagd_token:
        entries.append(("etc/tb321fu-diagd.token", 0o600, (diagd_token + "\n").encode("utf-8")))
    if args.metal_backend == "nmv2":
        add_dir_entries(entries, "GPUBundles/NativeAdrenoMetal.bundle", NMV2_BUNDLE)
        entries.append(("GPUBundles/NativeAdrenoMetal.publish", 0o644, b"1\n"))
        m2a_stub = plistlib.dumps(
            {
                "CFBundleIdentifier": "org.unixnu.Metal2Adreno.stub",
                "CFBundleName": "Metal2Adreno",
                "CFBundlePackageType": "BNDL",
                "CFBundleShortVersionString": "1.0",
                "CFBundleVersion": "1",
            },
            fmt=plistlib.FMT_XML,
        )
        entries.append(("GPUBundles/Metal2Adreno.bundle/Contents/Info.plist", 0o644, m2a_stub))
    else:
        add_dir_entries(entries, "GPUBundles/Metal2Adreno.bundle", M2A_BUNDLE)
        entries.append(("GPUBundles/Metal2Adreno.publish", 0o644, b"1\n"))
        stub_plist = plistlib.dumps(
            {
                "CFBundleIdentifier": "org.unixnu.NativeAdrenoMetal.stub",
                "CFBundleName": "NativeAdrenoMetal",
                "CFBundlePackageType": "BNDL",
                "CFBundleShortVersionString": "1.0",
                "CFBundleVersion": "1",
            },
            fmt=plistlib.FMT_XML,
        )
        entries.append(("GPUBundles/NativeAdrenoMetal.bundle/Contents/Info.plist", 0o644, stub_plist))
    add_dir_entries(entries, "bootshim", BOOTSHIM_DIR)
    add_dir_entries(entries, "bin", ABSENT_BIN_DIR)
    add_dir_entries(entries, "bin", DIAGD_STAGE / "bin")
    add_dir_entries(entries, "Library/LaunchDaemons", DIAGD_STAGE / "Library/LaunchDaemons")
    entries.append(("Library/User Template/Non_localized/.skipbuddy", 0o644, b"\n"))

    # Full-machine firmware & userspace runtime payloads (Iris33 VPU, WCN7850 Wi-Fi + supplicant, BT, ADSP LPASS, CoreAudio HAL)
    if IRIS_FW_STAGE.is_dir():
        add_dir_entries(entries, "firmware", IRIS_FW_STAGE)
    if (WIFI_STAGE / "firmware").is_dir():
        add_dir_entries(entries, "firmware", WIFI_STAGE / "firmware")
    if (WIFI_STAGE / "bin").is_dir():
        add_dir_entries(entries, "bin", WIFI_STAGE / "bin")
    if (WIFI_STAGE / "etc").is_dir():
        add_dir_entries(entries, "etc", WIFI_STAGE / "etc")
    if (WIFI_STAGE / "Library/LaunchDaemons").is_dir():
        add_dir_entries(entries, "Library/LaunchDaemons", WIFI_STAGE / "Library/LaunchDaemons")
    if BT_FW_STAGE.is_dir():
        add_dir_entries(entries, "firmware", BT_FW_STAGE)
    if args.legacy_bt_userland:
        if (BT_USERLAND_STAGE / "bin").is_dir():
            add_dir_entries(entries, "sbin", BT_USERLAND_STAGE / "bin")
        if (BT_USERLAND_STAGE / "lib").is_dir():
            add_dir_entries(entries, "lib", BT_USERLAND_STAGE / "lib")
    if LPASS_FW_STAGE.is_dir():
        add_dir_entries(entries, "firmware", LPASS_FW_STAGE)
    if AUDIO_HAL_STAGE.is_dir():
        add_dir_entries(entries, "Library/Audio/Plug-Ins/HAL/ShengAudio.driver", AUDIO_HAL_STAGE)
    if UX_STAGE.is_dir():
        for sub in ("bin", "Library/LaunchAgents", "Library/LaunchDaemons", "Library/Displays", "Applications", "video-plugins", "security-plugins"):
            if (UX_STAGE / sub).is_dir():
                add_dir_entries(entries, sub, UX_STAGE / sub)

    for prefix, directory in args.extra_dir:
        add_dir_entries(entries, prefix, Path(directory).resolve())

    addon_path = scratch / "gpuaddon.bin"
    write_ngpuadd2(addon_path, entries)
    addon_files, cdhashes = verify_and_collect_cdhashes(addon_path)
    print(f"[OK] NGPUADD2 {addon_path.name}: {len(addon_files)} files, {addon_path.stat().st_size} bytes, {len(cdhashes)} Mach-O CDHashes")

    # 2. Build owner-trust-26C5035r.bundle
    owner_trust = scratch / "owner-trust-26C5035r.bundle"
    trust_info = build_owner_trust(APPLE_TRUST, owner_trust, cdhashes)
    print(f"[OK] TrustCache {owner_trust.name}: {trust_info['final_modules']} modules (+{len(trust_info['appended_cdhashes'])} owner CDHashes)")

    # 3. Build BootShim + read FD
    shim = build_bootshim(scratch)
    fd = FD_PATH.read_bytes()
    if len(fd) != FD_SIZE:
        raise SystemExit(f"Unexpected FD size: 0x{len(fd):x}")

    # 4. Build initdata and live variants
    diagd_args = ["tb321fu-diagd=1"] if args.dev_diagd else []
    metal_args = [f"tb321fu-metal={args.metal_backend}"] if args.metal_backend != "nmv2" else []
    variants = {}
    if not args.live_only:
        init_img = OUT_DIR / f"tb321fu_macos27_{args.tag}_initdata.img"
        variants["initdata"] = build_variant(
            "initdata",
            [f"autoreset={args.autoreset}", "data-reset=1", *diagd_args, *metal_args],
            addon_path,
            owner_trust,
            shim,
            fd,
            init_img,
            scratch,
            data_seed=data_seed,
        )
        print(
            f"[OK] Packed {init_img.name}: {variants['initdata']['image_bytes']} bytes "
            f"({variants['initdata']['image_mib']} MiB), args={variants['initdata']['kernel_args_len']}B, "
            f"SHA256={variants['initdata']['image_sha256']}"
        )

    live_img = OUT_DIR / f"tb321fu_macos27_{args.tag}_live.img"
    variants["live"] = build_variant(
        "live",
        [f"autoreset={args.autoreset}", *diagd_args, *metal_args],
        addon_path,
        owner_trust,
        shim,
        fd,
        live_img,
        scratch,
        data_seed=data_seed,
    )
    print(
        f"[OK] Packed {live_img.name}: {variants['live']['image_bytes']} bytes "
        f"({variants['live']['image_mib']} MiB), args={variants['live']['kernel_args_len']}B, "
        f"SHA256={variants['live']['image_sha256']}"
    )

    report = {
        "tag": args.tag,
        "build_id": build_id,
        "dev_diagd": bool(args.dev_diagd),
        "metal_backend": args.metal_backend,
        "kernel_sha256": sha_file(KERNEL_PATH),
        "vroot_policies_sha256": sha_file(VROOT_POLICIES),
        "data_seed": str(data_seed),
        "data_seed_sha256": sha_file(data_seed),
        "fd_sha256": sha_bytes(fd),
        "addon_bytes": addon_path.stat().st_size,
        "addon_sha256": sha_file(addon_path),
        "addon_files": addon_files,
        "addon_cdhashes": cdhashes,
        "owner_trust_sha256": sha_file(owner_trust),
        "trust_info": trust_info,
        "variants": variants,
    }
    report_path = OUT_DIR / f"tb321fu_macos27_{args.tag}_report.json"
    report_path.write_text(json.dumps(report, indent=2) + "\n")
    print(f"[OK] Report written to {report_path}")


if __name__ == "__main__":
    main()
