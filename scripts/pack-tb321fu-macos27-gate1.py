#!/usr/bin/env python3
"""Pack the TB321FU macOS 27.3 Gate-1 image with the verified BootShim+FD+payload layout.

The verified TB321FU fastboot layout embeds BootShim + SILICIUM_UEFI.fd + the
FAT payload volume in the Android boot.img v4 kernel field. BootShim loads the
FD at 0xA7100000; DarwinBoot then finds the payload volume at 0xA8301000.
"""
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys

HERE = Path(__file__).resolve()
DEVICE = Path(os.environ.get('UNIXNU_DEVICE', HERE.parents[1])).resolve()
UNIXNU = DEVICE.parent
CORE = UNIXNU / 'refs/UniXNU'
UEFI = UNIXNU / 'mu-silicium'
WORK = CORE / 'out/tb321fu/macos-27.3-26C5035r/tb321fu_macos'
FD_PATH = UEFI / 'Build/tb321fuPkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd'
PAYLOAD_PATH = WORK / 'payload/payload.img'
KERNEL_PATH = WORK / 'kernel/kernel.macho'
OUT_DIR = UNIXNU / 'out_images'
OUT_IMG = OUT_DIR / 'tb321fu_macos27_gate1_pac_smp.img'
OUT_JSON = OUT_DIR / 'tb321fu_macos27_gate1_pac_smp.json'
CLANG_BIN = UNIXNU / 'toolchain-llvm23'

FD_BASE = 0xA7100000
FD_SIZE = 0x300000
EMBED_OFFSET = 0x301000  # PA 0xA8000000 + 0x301000 = 0xA8301000
MAX_IMAGE_BYTES = 204480512


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def pad4k(data):
    rem = len(data) & 4095
    return data + (b'\x00' * (4096 - rem) if rem else b'')


def main():
    for path in (FD_PATH, PAYLOAD_PATH, KERNEL_PATH, UEFI / 'BootShim/BootShim.S'):
        if not path.is_file():
            raise SystemExit(f'missing build input: {path}')
    fd = FD_PATH.read_bytes()
    if len(fd) != FD_SIZE:
        raise SystemExit(f'FD size mismatch: 0x{len(fd):x} != 0x{FD_SIZE:x}')
    payload = PAYLOAD_PATH.read_bytes()
    if len(payload) < 512 or payload[510:512] != b'\x55\xaa' or not (payload[54:57] == b'FAT' or payload[82:85] == b'FAT'):
        raise SystemExit('payload.img is not a FAT volume')
    if len(payload) > EMBED_OFFSET + MAX_IMAGE_BYTES:
        raise SystemExit('payload exceeds the boot image budget')
    embed_end = EMBED_OFFSET + len(pad4k(payload))
    image_bytes = 4096 + embed_end
    if image_bytes > MAX_IMAGE_BYTES:
        raise SystemExit(f'boot image {image_bytes} exceeds max_image_bytes {MAX_IMAGE_BYTES}')

    OUT_DIR.mkdir(parents=True, exist_ok=True)
    scratch = WORK / 'gate1-pack'
    scratch.mkdir(parents=True, exist_ok=True)
    shim_o = scratch / 'shim.o'
    shim_bin = scratch / 'shim.bin'
    import shutil as _shutil
    clang = next(
        (Path(c) for c in (CLANG_BIN / 'clang', '/opt/homebrew/opt/llvm/bin/clang', '/usr/local/opt/llvm/bin/clang', _shutil.which('clang') or '') if str(c) and Path(c).is_file()),
        None,
    )
    objcopy = next(
        (Path(c) for c in (CLANG_BIN / 'llvm-objcopy', '/opt/homebrew/opt/llvm/bin/llvm-objcopy', '/usr/local/opt/llvm/bin/llvm-objcopy', _shutil.which('llvm-objcopy') or '') if str(c) and Path(c).is_file()),
        None,
    )
    if not clang or not objcopy:
        raise SystemExit('clang / llvm-objcopy not found (run: brew install llvm)')
    subprocess.run([
        str(clang), '--target=aarch64-none-elf', '-c',
        f'-DFD_BASE={FD_BASE}', f'-DFD_SIZE={FD_SIZE}', '-DREQUIRES_KERNEL_HEADER=1',
        str(UEFI / 'BootShim/BootShim.S'), '-o', str(shim_o),
    ], check=True)
    subprocess.run([str(objcopy), '-O', 'binary', str(shim_o), str(shim_bin)], check=True)
    shim = shim_bin.read_bytes()
    if shim[56:60] != b'ARM\x64':
        raise SystemExit('BootShim missing ARM64 magic')
    shim_text, shim_size = struct.unpack_from('<QQ', shim, 8)
    if shim_text != FD_BASE or shim_size != FD_SIZE + len(shim):
        raise SystemExit('BootShim header does not describe the FD window')

    prefix = pad4k(shim + fd)
    if len(prefix) != EMBED_OFFSET:
        raise SystemExit(f'prefix size 0x{len(prefix):x} != 0x{EMBED_OFFSET:x}')
    kernel = bytearray(prefix + pad4k(payload))
    struct.pack_into('<Q', kernel, 8, 0)             # text_offset = 0 -> loads at 0xA8000000
    struct.pack_into('<Q', kernel, 16, len(kernel))  # image_size = BootShim + FD + payload
    struct.pack_into('<Q', kernel, 24, 0xA)          # LE, 4 KiB pages, anywhere

    hdr = bytearray(4096)
    struct.pack_into('<8sIIII', hdr, 0, b'ANDROID!', len(kernel), 0, 0, 1584)
    struct.pack_into('<I', hdr, 40, 4)               # header_version = 4
    struct.pack_into('<I', hdr, 1580, 0)             # v4 signature size = 0
    image = bytes(hdr) + bytes(kernel)
    if len(image) > MAX_IMAGE_BYTES:
        raise SystemExit('packed image exceeds max_image_bytes')
    OUT_IMG.write_bytes(image)

    # Strict read-back checks.
    check = OUT_IMG.read_bytes()
    if len(check) != len(image) or check[:8] != b'ANDROID!':
        raise SystemExit('read-back image header mismatch')
    if struct.unpack_from('<I', check, 40)[0] != 4 or struct.unpack_from('<I', check, 20)[0] != 1584:
        raise SystemExit('read-back header is not Android boot header v4')
    ks, rs = struct.unpack_from('<II', check, 8)
    if ks != len(kernel) or rs != 0:
        raise SystemExit('read-back kernel/ramdisk size mismatch')
    if check[4096 + 56:4096 + 60] != b'ARM\x64':
        raise SystemExit('read-back BootShim ARM64 magic missing')
    if check[4096 + 8:4096 + 12] != b'\x00\x00\x00\x00':
        raise SystemExit('read-back text_offset mismatch')
    if struct.unpack_from('<Q', check, 4096 + 16)[0] != len(kernel):
        raise SystemExit('read-back BootShim image_size mismatch')
    if check[4096 + len(shim):4096 + len(shim) + len(fd)] != fd:
        raise SystemExit('embedded firmware volume differs from SILICIUM_UEFI.fd')
    bpb = check[4096 + EMBED_OFFSET:4096 + EMBED_OFFSET + 512]
    if bpb[510:512] != b'\x55\xaa' or not (bpb[54:57] == b'FAT' or bpb[82:85] == b'FAT'):
        raise SystemExit('read-back embedded payload FAT invalid')
    tot32 = struct.unpack_from('<I', bpb, 32)[0]
    if tot32 * 512 != len(payload):
        raise SystemExit('embedded payload FAT size differs from payload.img')

    report = dict(
        image=str(OUT_IMG), image_bytes=len(check), image_sha256=sha(OUT_IMG),
        header_version=4, pagesize=4096, header_size=1584,
        bootshim_fd_base=hex(FD_BASE), bootshim_fd_size=hex(FD_SIZE),
        embed_offset=hex(EMBED_OFFSET), max_image_bytes=MAX_IMAGE_BYTES,
        kernel_sha256=sha(KERNEL_PATH), payload_sha256=sha(PAYLOAD_PATH),
        fd_sha256=sha(FD_PATH), shim_sha256=hashlib.sha256(shim).hexdigest(),
        payload_bytes=len(payload), payload_fat_sectors=tot32,
        kernel_macho_header=dict(text_offset=0, image_size=len(kernel), flags=0xA),
    )
    OUT_JSON.write_text(json.dumps(report, indent=2) + '\n')
    print(f'[OK] Packed {OUT_IMG}')
    print(f'     size       : {len(check)} bytes ({len(check) / (1024 * 1024):.2f} MiB) / max {MAX_IMAGE_BYTES}')
    print(f'     header     : ANDROID! v4, pagesize 4096, header_size 1584, kernel_size 0x{len(kernel):x}, ramdisk 0')
    print(f'     BootShim   : FD base 0x{FD_BASE:x}, FD size 0x{FD_SIZE:x}, payload PA 0x{0xA8000000 + EMBED_OFFSET:x}')
    print(f'     SHA256     : {report["image_sha256"]}')


if __name__ == '__main__':
    main()
