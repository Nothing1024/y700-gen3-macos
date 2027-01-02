#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build 100% pure-RAM offline GPT check / apply / rollback boot images (Boot Image v4) for TB321FU.

Why this tool exists:
  On Lenovo Legion Y700 Gen 3 (TB321FU / Android 14 GKI Boot Image v4), LUN0 (`/dev/block/sda`)
  cannot have its GPT rewritten safely while Android `/data` (`sda16`) is mounted, and ABL fastboot
  cannot atomically write + read-back-verify the LUN0 backup GPT at the end of UFS storage.

  This builder takes the user's backed-up stock `boot_<slot>.img` + `recovery_<slot>.img` and the
  output directory of `scripts/plan-tb321fu-sda17-gpt.py`, compiles the freestanding ARM64 pre-kernel
  FDT/initrd stub and static PID-1 `/ux` shim from `tools/tb321fu-gpt-ramrec/`, patches the stock
  recovery `sepolicy` in pure Python (`permissive recovery`, zero Docker / zero `magiskpolicy`), and
  emits pure-RAM `fastboot -s <SERIAL> boot` images:
    - `ramrec_check.img`          : Zero-write dry run (verifies `/data` unmounted + disk geometry + live `before` GPT)
    - `ramrec_apply_bl.img`       : Sequential write (backup GPT + readback -> primary GPT + readback -> 2048B misc BCB clear -> reboot bootloader)
    - `ramrec_rollback_clear.img` : Restore `before` GPT only if both live tables match `after`, then clear 2048B misc BCB
"""
from __future__ import annotations

import argparse
from dataclasses import dataclass
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile

HERE = Path(__file__).resolve()
REPO = HERE.parents[1]
TOOL_SRC_DIR = REPO / "tools/tb321fu-gpt-ramrec"

VALID_MODES = ("check", "apply", "apply_bl", "rollback", "rollback_clear")
LZ4_LEGACY_MAGIC = b"\x02\x21\x4c\x18"
SELINUX_MAGIC = 0xF97CFF8C


@dataclass
class CpioEntry:
    name: str
    ino: int
    mode: int
    uid: int
    gid: int
    nlink: int
    mtime: int
    devmajor: int
    devminor: int
    rdevmajor: int
    rdevminor: int
    data: bytes


def find_llvm_tool(name: str, llvm_dir: Path | None = None) -> str:
    candidates: list[Path] = []
    if llvm_dir:
        candidates.append(llvm_dir / name)
    for prefix in (
        Path("/opt/homebrew/opt/llvm/bin"),
        Path("/usr/local/opt/llvm/bin"),
        REPO.parent / "toolchain-llvm23",
    ):
        candidates.append(prefix / name)
    for c in candidates:
        if c.is_file() and os.access(c, os.X_OK):
            return str(c)
    found = shutil.which(name)
    if found:
        return found
    raise SystemExit(f"Required LLVM tool '{name}' not found (install Homebrew `llvm`: `brew install llvm`)")


def find_lz4() -> str:
    for c in ("/opt/homebrew/bin/lz4", "/usr/local/bin/lz4", shutil.which("lz4")):
        if c and Path(c).is_file() and os.access(c, os.X_OK):
            return str(c)
    raise SystemExit("Required `lz4` CLI not found (`brew install lz4`)")


def parse_newc_cpio(blob: bytes) -> list[CpioEntry]:
    entries: list[CpioEntry] = []
    off = 0
    n = len(blob)
    while off + 110 <= n:
        magic = blob[off : off + 6]
        if magic not in (b"070701", b"070702"):
            raise ValueError(f"Invalid newc CPIO magic at offset {off}: {magic!r}")
        fields = [int(blob[off + 6 + 8 * i : off + 14 + 8 * i], 16) for i in range(13)]
        (
            ino,
            mode,
            uid,
            gid,
            nlink,
            mtime,
            filesize,
            devmajor,
            devminor,
            rdevmajor,
            rdevminor,
            namesize,
            _check,
        ) = fields
        name_start = off + 110
        name_end = name_start + namesize
        if name_end > n:
            raise ValueError("Truncated CPIO filename")
        raw_name = blob[name_start:name_end].rstrip(b"\x00").decode("utf-8", errors="surrogateescape")
        data_start = (name_end + 3) & ~3
        data_end = data_start + filesize
        if data_end > n:
            raise ValueError(f"Truncated CPIO data for {raw_name}")
        data = blob[data_start:data_end]
        off = (data_end + 3) & ~3
        if raw_name == "TRAILER!!!":
            break
        norm_name = raw_name[2:] if raw_name.startswith("./") else raw_name.lstrip("/")
        entries.append(
            CpioEntry(
                name=norm_name,
                ino=ino,
                mode=mode,
                uid=uid,
                gid=gid,
                nlink=nlink,
                mtime=mtime,
                devmajor=devmajor,
                devminor=devminor,
                rdevmajor=rdevmajor,
                rdevminor=rdevminor,
                data=data,
            )
        )
    return entries


def serialize_newc_cpio(entries: list[CpioEntry]) -> bytes:
    out = bytearray()

    def emit(entry: CpioEntry, raw_name_str: str) -> None:
        name_bytes = raw_name_str.encode("utf-8", errors="surrogateescape") + b"\x00"
        hdr = (
            "070701"
            f"{entry.ino & 0xFFFFFFFF:08x}"
            f"{entry.mode & 0xFFFFFFFF:08x}"
            f"{entry.uid & 0xFFFFFFFF:08x}"
            f"{entry.gid & 0xFFFFFFFF:08x}"
            f"{entry.nlink & 0xFFFFFFFF:08x}"
            f"{entry.mtime & 0xFFFFFFFF:08x}"
            f"{len(entry.data) & 0xFFFFFFFF:08x}"
            f"{entry.devmajor & 0xFFFFFFFF:08x}"
            f"{entry.devminor & 0xFFFFFFFF:08x}"
            f"{entry.rdevmajor & 0xFFFFFFFF:08x}"
            f"{entry.rdevminor & 0xFFFFFFFF:08x}"
            f"{len(name_bytes) & 0xFFFFFFFF:08x}"
            "00000000"
        ).encode("ascii")
        out.extend(hdr)
        out.extend(name_bytes)
        while len(out) & 3:
            out.append(0)
        out.extend(entry.data)
        while len(out) & 3:
            out.append(0)

    for e in entries:
        emit(e, "." if e.name == "" else e.name)

    emit(
        CpioEntry(
            name="TRAILER!!!",
            ino=0,
            mode=0,
            uid=0,
            gid=0,
            nlink=1,
            mtime=0,
            devmajor=0,
            devminor=0,
            rdevmajor=0,
            rdevminor=0,
            data=b"",
        ),
        "TRAILER!!!",
    )
    while len(out) & 511:
        out.append(0)
    return bytes(out)


def patch_sepolicy_permissive_recovery(raw: bytes, target_type: str = "recovery") -> bytes:
    """Set `target_type` (default: `recovery`) in SELinux binary policydb v24+ `permissive_map`."""
    if len(raw) < 68:
        raise ValueError("sepolicy blob too short")
    magic, slen = struct.unpack_from("<II", raw, 0)
    if magic != SELINUX_MAGIC or raw[8 : 8 + slen] != b"SE Linux":
        raise ValueError(f"Unexpected SELinux policydb header (magic={magic:#x})")
    off = 8 + slen
    policyvers, _config, _sym_num, _ocon_num = struct.unpack_from("<IIII", raw, off)
    if policyvers < 24:
        raise ValueError(f"Unsupported SELinux policyvers={policyvers} (expected >= 24)")
    off += 16

    # Skip policycaps ebitmap
    _cap_unit, _cap_high, cap_count = struct.unpack_from("<III", raw, off)
    pmap_start = off + 12 + 12 * cap_count

    # Read permissive_map ebitmap
    pmap_unit, _pmap_high, pmap_count = struct.unpack_from("<III", raw, pmap_start)
    if pmap_unit not in (0, 64):
        raise ValueError(f"Unexpected permissive_map mapunit={pmap_unit}")
    nodes: dict[int, int] = {}
    cur = pmap_start + 12
    for _ in range(pmap_count):
        sbit, mask = struct.unpack_from("<IQ", raw, cur)
        nodes[sbit] = mask
        cur += 12
    pmap_end = cur

    # Locate type_datum for target_type (`len, value, properties, bounds` + key)
    tbytes = target_type.encode("ascii")
    tlen_prefix = struct.pack("<I", len(tbytes))
    candidates: set[int] = set()
    for m in re.finditer(re.escape(tlen_prefix), raw):
        pos = m.start()
        if pos + 16 + len(tbytes) > len(raw):
            continue
        if raw[pos + 16 : pos + 16 + len(tbytes)] != tbytes:
            continue
        _klen, val, props, bounds = struct.unpack_from("<4I", raw, pos)
        if 1 <= val <= 65535 and (props & ~0x1F) == 0 and bounds <= 65535:
            candidates.add(val)
    if len(candidates) != 1:
        raise ValueError(f"Could not uniquely locate SELinux type {target_type!r}: found IDs {sorted(candidates)}")
    type_val = next(iter(candidates))

    sbit = (type_val // 64) * 64
    nodes[sbit] = nodes.get(sbit, 0) | (1 << (type_val - sbit))
    sorted_nodes = sorted(nodes.items())
    new_high = (sorted_nodes[-1][0] + 64) if sorted_nodes else 0
    new_pmap = bytearray(struct.pack("<III", 64, new_high, len(sorted_nodes)))
    for sb, mask in sorted_nodes:
        new_pmap.extend(struct.pack("<IQ", sb, mask))

    return raw[:pmap_start] + bytes(new_pmap) + raw[pmap_end:]


def render_worker_script(mode: str, meta: dict) -> bytes:
    if mode not in VALID_MODES:
        raise ValueError(f"Invalid mode: {mode}")
    expect_tag = "after" if mode in ("rollback", "rollback_clear") else "before"
    write_tag = "before" if mode in ("rollback", "rollback_clear") else "after"
    reboot_target = "reboot,bootloader" if mode == "apply_bl" else "reboot"
    reboot_bin_arg = "bootloader" if mode == "apply_bl" else ""
    sha = meta["sha256"]

    script = f"""#!/system/bin/sh
set -u
mkdir /tmp/unixnu_gpt_lock 2>/dev/null || exit 0

log() {{
  echo "[UNIXNU_GPT] $*" >> /tmp/gpt.log
  [ -w /dev/pmsg0 ] && echo "[UNIXNU_GPT] $*" > /dev/pmsg0 2>/dev/null || true
  [ -w /dev/kmsg ] && echo "<3>[UNIXNU_GPT] $*" > /dev/kmsg 2>/dev/null || true
}}

finish() {{
  rc=$1
  log "EXIT_CODE=$rc MODE={mode}"
  sync
  [ -w /sys/kernel/reboot/mode ] && echo warm > /sys/kernel/reboot/mode 2>/dev/null || true
  sleep 1
  setprop sys.powerctl {reboot_target}
  sleep 10
  /system/bin/reboot {reboot_bin_arg}
  sleep 30
  exit $rc
}}

i=0
while [ $i -lt 30 ]; do
  [ -b /dev/block/sda ] && break
  sleep 0.5
  i=$((i + 1))
done
sleep 1

log "=== START MODE={mode} ==="
if [ ! -b /dev/block/sda ]; then
  log "FAIL: /dev/block/sda not found"
  finish 10
fi

if grep -E ' /data |sda16|/dev/block/dm-' /proc/mounts >/dev/null 2>&1; then
  log "FAIL: /data or sda16 or dm-* is mounted! Refusing to touch GPT."
  finish 11
fi

SIZE=$(blockdev --getsize64 /dev/block/sda 2>/dev/null || echo 0)
SECT=$(blockdev --getss /dev/block/sda 2>/dev/null || echo 0)
log "DISK: size=$SIZE sector=$SECT"
if [ "$SIZE" != "{meta['total_bytes']}" ] || [ "$SECT" != "{meta['sector']}" ]; then
  log "FAIL: disk geometry mismatch (expected {meta['total_bytes']} / {meta['sector']})"
  finish 12
fi

sha_of() {{
  set -- $(sha256sum "$1" 2>/dev/null)
  echo "${{1:-MISSING}}"
}}

S1=$(sha_of /unixnu/gpt-primary.before)
S2=$(sha_of /unixnu/gpt-backup.before)
S3=$(sha_of /unixnu/gpt-primary.after)
S4=$(sha_of /unixnu/gpt-backup.after)
[ "$S1" = "{sha['gpt-primary.before']}" ] || {{ log "FAIL: bad primary.before sha got=$S1"; finish 13; }}
[ "$S2" = "{sha['gpt-backup.before']}" ] || {{ log "FAIL: bad backup.before sha got=$S2"; finish 14; }}
[ "$S3" = "{sha['gpt-primary.after']}" ] || {{ log "FAIL: bad primary.after sha got=$S3"; finish 15; }}
[ "$S4" = "{sha['gpt-backup.after']}" ] || {{ log "FAIL: bad backup.after sha got=$S4"; finish 16; }}
log "EMBEDDED_SHAS_OK=1"

dd if=/dev/block/sda of=/tmp/primary.live bs={meta['sector']} count={meta['primary_blocks']} 2>/dev/null
dd if=/dev/block/sda of=/tmp/backup.live bs={meta['sector']} skip={meta['backup_lba']} count={meta['backup_blocks']} 2>/dev/null

if ! cmp /tmp/primary.live /unixnu/gpt-primary.{expect_tag} >/dev/null 2>&1; then
  log "FAIL: live primary GPT differs from gpt-primary.{expect_tag} (got $(sha_of /tmp/primary.live))"
  finish 20
fi
if ! cmp /tmp/backup.live /unixnu/gpt-backup.{expect_tag} >/dev/null 2>&1; then
  log "FAIL: live backup GPT differs from gpt-backup.{expect_tag} (got $(sha_of /tmp/backup.live))"
  finish 21
fi
log "EXPECTED_{expect_tag.upper()}_GPT_MATCH=OK"

if [ "{mode}" = "check" ]; then
  log "=== DRYRUN_CHECK_PASS (ZERO WRITES PERFORMED) ==="
  finish 0
fi

log "WRITING_BACKUP_GPT({write_tag}) lba={meta['backup_lba']} blocks={meta['backup_blocks']}"
dd if=/unixnu/gpt-backup.{write_tag} of=/dev/block/sda bs={meta['sector']} seek={meta['backup_lba']} conv=notrunc,fsync 2>/dev/null
sync
dd if=/dev/block/sda of=/tmp/backup.written.read bs={meta['sector']} skip={meta['backup_lba']} count={meta['backup_blocks']} 2>/dev/null
if ! cmp /tmp/backup.written.read /unixnu/gpt-backup.{write_tag} >/dev/null 2>&1; then
  log "FAIL: backup GPT readback mismatch! Primary GPT NOT written."
  finish 30
fi
log "BACKUP_GPT_VERIFIED=OK"

log "WRITING_PRIMARY_GPT({write_tag}) lba=0 blocks={meta['primary_blocks']}"
dd if=/unixnu/gpt-primary.{write_tag} of=/dev/block/sda bs={meta['sector']} seek=0 conv=notrunc,fsync 2>/dev/null
sync
dd if=/dev/block/sda of=/tmp/primary.written.read bs={meta['sector']} count={meta['primary_blocks']} 2>/dev/null
if ! cmp /tmp/primary.written.read /unixnu/gpt-primary.{write_tag} >/dev/null 2>&1; then
  log "FAIL: primary GPT readback mismatch!"
  finish 31
fi
log "PRIMARY_GPT_VERIFIED=OK"

if [ "{mode}" = "rollback_clear" ] || [ "{mode}" = "apply_bl" ]; then
  log "CLEARING_MISC_BCB (first 2048 bytes of /dev/block/by-name/misc)"
  dd if=/dev/zero of=/dev/block/by-name/misc bs=2048 count=1 conv=notrunc,fsync 2>/dev/null
  sync
  log "MISC_BCB_CLEARED=OK"
fi
log "=== {mode.upper()}_GPT_PASS (BACKUP+PRIMARY VERIFIED) ==="
finish 0
"""
    return script.encode("utf-8")


def load_plan_metadata(plan_dir: Path) -> tuple[dict, dict[str, bytes]]:
    blobs: dict[str, bytes] = {}
    for fname in ("gpt-primary.before", "gpt-backup.before", "gpt-primary.after", "gpt-backup.after"):
        fpath = plan_dir / fname
        if not fpath.is_file():
            raise SystemExit(f"Missing {fpath} (run scripts/plan-tb321fu-sda17-gpt.py with --primary-in/--backup-in first)")
        blobs[fname] = fpath.read_bytes()

    sector = 4096
    pri_before = blobs["gpt-primary.before"]
    bak_before = blobs["gpt-backup.before"]
    if len(pri_before) < 2 * sector or (len(pri_before) % sector) != 0 or (len(bak_before) % sector) != 0:
        raise SystemExit("Invalid GPT dump block alignment")

    # Backup header LBA is at LBA 1 + offset 32
    backup_hdr_lba = struct.unpack_from("<Q", pri_before, sector + 32)[0]
    total_lbas = backup_hdr_lba + 1
    backup_blocks = len(bak_before) // sector
    backup_lba = total_lbas - backup_blocks

    meta = {
        "sector": sector,
        "total_lbas": total_lbas,
        "total_bytes": total_lbas * sector,
        "primary_blocks": len(pri_before) // sector,
        "backup_blocks": backup_blocks,
        "backup_lba": backup_lba,
        "sha256": {k: hashlib.sha256(v).hexdigest() for k, v in blobs.items()},
    }
    return meta, blobs


def compile_arm64_helpers(work: Path, llvm_dir: Path | None = None) -> tuple[bytes, bytes, int]:
    clang = find_llvm_tool("clang", llvm_dir)
    lld = find_llvm_tool("ld.lld", llvm_dir)
    objcopy = find_llvm_tool("llvm-objcopy", llvm_dir)
    nm = find_llvm_tool("llvm-nm", llvm_dir)

    # 1. Static Linux ARM64 PID-1 shim `/ux`
    ux_o = work / "ux.o"
    ux_bin = work / "ux"
    subprocess.run([clang, "--target=aarch64-linux-gnu", "-c", str(TOOL_SRC_DIR / "ux.S"), "-o", str(ux_o)], check=True)
    subprocess.run([lld, "-static", "--nostdlib", str(ux_o), "-o", str(ux_bin)], check=True)

    # 2. Freestanding position-independent ARM64 pre-kernel stub
    cflags = [
        "--target=aarch64-none-elf",
        "-ffreestanding",
        "-fno-builtin",
        "-fno-stack-protector",
        "-mgeneral-regs-only",
        "-mstrict-align",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
    ]
    entry_o = work / "ramrec_entry.o"
    stub_o = work / "ramrec_stub.o"
    stub_elf = work / "ramrec_stub.elf"
    stub_bin_path = work / "ramrec_stub.bin"
    subprocess.run([clang, *cflags, "-c", str(TOOL_SRC_DIR / "ramrec_entry.S"), "-o", str(entry_o)], check=True)
    subprocess.run([clang, *cflags, "-c", str(TOOL_SRC_DIR / "ramrec_stub.c"), "-o", str(stub_o)], check=True)
    subprocess.run([lld, "-T", str(TOOL_SRC_DIR / "ramrec_stub.ld"), "--nostdlib", str(entry_o), str(stub_o), "-o", str(stub_elf)], check=True)
    subprocess.run([objcopy, "-O", "binary", str(stub_elf), str(stub_bin_path)], check=True)

    nm_out = subprocess.check_output([nm, str(stub_elf)], text=True)
    params_off = None
    for line in nm_out.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[2] == "g_params":
            params_off = int(parts[0], 16)
            break
    if params_off is None:
        raise SystemExit("g_params symbol not found in ramrec_stub.elf")
    stub_bytes = stub_bin_path.read_bytes()
    if len(stub_bytes) > 0x8000:
        raise SystemExit(f"Pre-kernel stub unexpectedly large: {len(stub_bytes)} B")
    if struct.unpack_from("<Q", stub_bytes, params_off + 24)[0] != 0xB0000000:
        raise SystemExit("g_params default dst_initrd_base sanity check failed")
    return ux_bin.read_bytes(), stub_bytes, params_off


def build_ramrec_images(
    plan_dir: Path,
    boot_img: Path,
    recovery_img: Path,
    out_dir: Path,
    modes: tuple[str, ...] = ("check", "apply_bl", "rollback_clear"),
    llvm_dir: Path | None = None,
) -> dict[str, Path]:
    lz4_bin = find_lz4()
    meta, gpt_blobs = load_plan_metadata(plan_dir)

    boot_bytes = boot_img.read_bytes()
    if boot_bytes[:8] != b"ANDROID!" or struct.unpack_from("<I", boot_bytes, 40)[0] != 4:
        raise SystemExit(f"{boot_img}: expected Android Boot Image v4")
    boot_ksize = struct.unpack_from("<I", boot_bytes, 8)[0]
    if boot_ksize < 0x100000:
        raise SystemExit(f"{boot_img}: kernel_size={boot_ksize} (make sure this is boot_<slot>.img, not recovery_<slot>.img)")
    if len(boot_bytes) < 4096 + boot_ksize:
        raise SystemExit(f"{boot_img}: truncated boot image, header + kernel need {4096 + boot_ksize} bytes, file has {len(boot_bytes)}")

    rec_bytes = recovery_img.read_bytes()
    if rec_bytes[:8] != b"ANDROID!" or struct.unpack_from("<I", rec_bytes, 40)[0] != 4:
        raise SystemExit(f"{recovery_img}: expected Android Boot Image v4")
    rec_ksize, rec_rsize = struct.unpack_from("<2I", rec_bytes, 8)
    if rec_rsize == 0:
        raise SystemExit(f"{recovery_img}: ramdisk_size=0 (make sure this is recovery_<slot>.img)")
    rec_off = 4096 + ((rec_ksize + 4095) & ~4095)
    rec_lz4 = rec_bytes[rec_off : rec_off + rec_rsize]

    out_dir.mkdir(parents=True, exist_ok=True)
    built: dict[str, Path] = {}

    with tempfile.TemporaryDirectory(prefix="tb321fu-ramrec-") as td:
        work = Path(td)
        ux_bytes, stub_template, params_off = compile_arm64_helpers(work, llvm_dir=llvm_dir)

        stock_lz4_path = work / "stock_rec.lz4"
        stock_cpio_path = work / "stock_rec.cpio"
        stock_lz4_path.write_bytes(rec_lz4)
        subprocess.run([lz4_bin, "-f", "-d", str(stock_lz4_path), str(stock_cpio_path)], check=True)
        base_entries = parse_newc_cpio(stock_cpio_path.read_bytes())

        sepolicy_entry = next((e for e in base_entries if e.name == "sepolicy"), None)
        if sepolicy_entry is None:
            raise SystemExit(f"{recovery_img}: `/sepolicy` not found inside recovery ramdisk")
        patched_sepolicy = patch_sepolicy_permissive_recovery(sepolicy_entry.data, target_type="recovery")

        max_ino = max((e.ino for e in base_entries), default=300000) + 1

        for mode in modes:
            worker_bytes = render_worker_script(mode, meta)
            entries: list[CpioEntry] = []
            replaced: set[str] = set()
            ino_cur = max_ino

            for e in base_entries:
                if e.name == "sepolicy":
                    entries.append(CpioEntry(**{**e.__dict__, "data": patched_sepolicy, "mode": 0o100644}))
                    replaced.add("sepolicy")
                elif e.name == "system/bin/recovery":
                    entries.append(CpioEntry(**{**e.__dict__, "data": worker_bytes, "mode": 0o100755}))
                    replaced.add("system/bin/recovery")
                elif e.name == "ux" or e.name.startswith("unixnu/") or e.name == "unixnu":
                    continue
                else:
                    entries.append(e)

            if "system/bin/recovery" not in replaced:
                raise SystemExit(f"{recovery_img}: `system/bin/recovery` not found inside recovery ramdisk")

            def add_file(rel_name: str, fmode: int, payload: bytes, nlink: int = 1) -> None:
                nonlocal ino_cur
                entries.append(
                    CpioEntry(
                        name=rel_name,
                        ino=ino_cur,
                        mode=fmode,
                        uid=0,
                        gid=0,
                        nlink=nlink,
                        mtime=0,
                        devmajor=0,
                        devminor=0,
                        rdevmajor=0,
                        rdevminor=0,
                        data=payload,
                    )
                )
                ino_cur += 1

            add_file("ux", 0o100755, ux_bytes)
            add_file("unixnu", 0o040755, b"", nlink=2)
            for gname, gbytes in gpt_blobs.items():
                add_file(f"unixnu/{gname}", 0o100644, gbytes)

            mode_cpio = work / f"ramdisk_{mode}.cpio"
            mode_lz4 = work / f"ramdisk_{mode}.lz4"
            mode_cpio.write_bytes(serialize_newc_cpio(entries))
            subprocess.run([lz4_bin, "-f", "-l", "-9", str(mode_cpio), str(mode_lz4)], check=True)
            ramdisk = mode_lz4.read_bytes()
            if ramdisk[:4] != LZ4_LEGACY_MAGIC:
                raise SystemExit(f"Expected LZ4 legacy magic, got {ramdisk[:4].hex()}")

            stock_kernel = bytearray(boot_bytes[4096 : 4096 + boot_ksize])
            orig_img_size = struct.unpack_from("<Q", stock_kernel, 16)[0]
            stub_off = (max(orig_img_size, len(stock_kernel)) + 0xFFFF) & ~0xFFFF
            overlay_off = 0x10000

            w0, w1 = struct.unpack_from("<II", stock_kernel, 0)
            if (w0 & 0xFC000000) == 0x14000000:
                branch_off, w = 0, w0
            elif (w1 & 0xFC000000) == 0x14000000:
                branch_off, w = 4, w1
            else:
                raise SystemExit(f"Unexpected stock kernel ARM64 entry words: {w0:#x} {w1:#x}")
            imm26 = w & 0x03FFFFFF
            if imm26 & 0x02000000:
                imm26 -= 0x04000000
            orig_entry_off = branch_off + imm26 * 4

            delta_to_stub = (stub_off - branch_off) // 4
            if not (0 < delta_to_stub < (1 << 25)):
                raise SystemExit(f"Stub offset {stub_off:#x} out of ARM64 branch range")
            struct.pack_into("<I", stock_kernel, branch_off, 0x14000000 | delta_to_stub)

            stub_bin = bytearray(stub_template)
            stock_entry_delta = (orig_entry_delta := (orig_entry_off - stub_off)) & ((1 << 64) - 1)
            _ = orig_entry_delta
            struct.pack_into("<QQQQ", stub_bin, params_off, stock_entry_delta, overlay_off, len(ramdisk), 0xB0000000)

            def pad_to(buf: bytes | bytearray, size: int) -> bytes:
                if len(buf) > size:
                    raise ValueError(f"{len(buf):#x} > {size:#x}")
                return bytes(buf) + b"\x00" * (size - len(buf))

            rem = len(ramdisk) & 4095
            ramdisk_4k = ramdisk + (b"\x00" * (4096 - rem) if rem else b"")
            combined_kernel = bytearray(pad_to(stock_kernel, stub_off) + pad_to(stub_bin, overlay_off) + ramdisk_4k)
            struct.pack_into("<Q", combined_kernel, 16, len(combined_kernel))

            hdr = bytearray(boot_bytes[:4096])
            struct.pack_into("<I", hdr, 8, len(combined_kernel))
            struct.pack_into("<I", hdr, 12, 0)
            struct.pack_into("<I", hdr, 1580, 0)

            out_img = out_dir / f"ramrec_{mode}.img"
            out_img.write_bytes(bytes(hdr) + bytes(combined_kernel))
            built[mode] = out_img
            print(
                f"[OK] Built {out_img} ({out_img.stat().st_size:,} B, stub=+{stub_off:#x}, "
                f"overlay={len(ramdisk):,} B, sha256={hashlib.sha256(out_img.read_bytes()).hexdigest()[:16]}...)"
            )
    return built


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--plan-dir", type=Path, required=True, help="Output directory from scripts/plan-tb321fu-sda17-gpt.py")
    ap.add_argument("--boot-img", type=Path, required=True, help="Backed-up stock boot_<slot>.img (Boot Image v4)")
    ap.add_argument("--recovery-img", type=Path, required=True, help="Backed-up stock recovery_<slot>.img (Boot Image v4)")
    ap.add_argument("--out-dir", type=Path, default=None, help="Output directory (default: <plan-dir>/ramrec_out)")
    ap.add_argument(
        "--modes",
        default="check,apply_bl,rollback_clear",
        help="Comma-separated modes to build (default: check,apply_bl,rollback_clear)",
    )
    ap.add_argument("--llvm-dir", type=Path, default=None, help="Optional LLVM bin directory containing clang/ld.lld")
    args = ap.parse_args()

    modes = tuple(m.strip() for m in args.modes.split(",") if m.strip())
    for m in modes:
        if m not in VALID_MODES:
            raise SystemExit(f"Unsupported mode {m!r} (valid: {', '.join(VALID_MODES)})")

    plan_dir = args.plan_dir.resolve()
    out_dir = (args.out_dir or (plan_dir / "ramrec_out")).resolve()
    build_ramrec_images(
        plan_dir=plan_dir,
        boot_img=args.boot_img.resolve(),
        recovery_img=args.recovery_img.resolve(),
        out_dir=out_dir,
        modes=modes,
        llvm_dir=args.llvm_dir.resolve() if args.llvm_dir else None,
    )


if __name__ == "__main__":
    main()
