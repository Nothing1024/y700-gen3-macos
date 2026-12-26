#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Adapted for Lenovo Legion Y700 Gen 3 (TB321FU) from OPD2515 driver_obj_audit.py.
"""Static binary object safety audit for TB321FU arm64e.kernel drivers.

Shared by:
  - scripts/build-tb321fu-macos27.py (pre-archive hard gate)
  - standalone CLI (`python3 scripts/driver_obj_audit.py --tree <build_dir>`)

Blocks on:
  1) Any forbidden undefined weak external symbol (ELF `w` or Mach-O
     `(undefined) weak external` outside internal board static-archive hook
     prefixes, preventing XnuPrelink chained-fixup failures on Apple symbols).
  2) Any `___chkstk_darwin` (>= 4 KiB single-function stack frame) outside the
     frozen legacy allowlist.
  3) Any immediate `sub sp, sp, #N` > 512 B (or above frozen legacy ceiling
     for pre-existing verified drivers; ceilings must never be raised).
  4) Any standalone MMIO helper violating Gunyah EL2 ISV=1 single-instruction
     ldr/str rules (no non-sp ldp/stp, no pre/post-indexed writeback, required
     single-instruction access width).

For split prologues above 512 B, a separate note includes the pre-indexed
STP allocation. The stack gate and max_stack still use the SUB immediate.
"""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
from typing import Iterable, Sequence

DEFAULT_MAX_STACK = 512

# Frozen legacy ceilings for pre-existing verified TB321FU driver objects (never raise).
LEGACY_STACK_CEILING: dict[str, int] = {
    "AdrenoHfiStartup.kit.o": 768,
    "IrisBuffers.o": 912,
    "NativeAdrenoPublish.o": 3600,
    "NativeAdrenoSubmit.o": 3440,
    "NativeHidInput.late.o": 736,
    "NativeHidInput.o": 736,
    "NativeUfs.late.o": 1008,
    "NativeUfs.o": 1008,
    "Nt01DisplayCmdDb.o": 752,
    "Nt01GmuRelease.o": 1248,
    "Nt01GmuResources.o": 2480,
    "PadIrisFirmware.o": 640,
    "PadRpmhVote.o": 672,
    "QcomQrtr.o": 528,
    "ShengQrtr.o": 528,
    "Tb321fuAudio.o": 656,
    "Tb321fuBluetooth.o": 672,
    "Tb321fuCpuFreq.o": 736,
    "Tb321fuDiagSysctl.o": 800,
    "Tb321fuDpuScanout27.o": 560,
    "Tb321fuGpuGlue.o": 2144,
    "Tb321fuKeyStoreStandIn.late.o": 2256,
    "Tb321fuKeyStoreStandIn.o": 2256,
    "Tb321fuTouchProbe.o": 2064,
    "Tb321fuWifiPower.o": 528,
    "Tb321fuWifiRuntime.o": 1680,
    "VtHost.o": 1328,
    "WifiFirmware.o": 672,
    "WifiNet.o": 2080,
    "ath12k_core.o": 528,
    "ath12k_qmi.o": 560,
    "cfg80211_mlme.o": 656,
    "cfg80211_sme.o": 880,
    "mac80211_ibss.o": 608,
    "mac80211_link.o": 544,
    "mac80211_mlme.o": 848,
    "nw_cfg80211_control.o": 896,
    "nw_mainline.o": 816,
    "nw_wifi.o": 576,
    "qbt_tty.o": 544,
    "xnu_crypto.o": 1600,
}

# Frozen legacy ___chkstk_darwin allowlist (exact function names).
LEGACY_CHKSTK_FUNCS: dict[str, set[str]] = {
    "NativeRamBlock.o": {"__ZN14NativeRamBlock11attachStoreEv"},
    "NativeRamBlock.late.o": {"__ZN14NativeRamBlock11attachStoreEv"},
}

# Internal static-archive weak hooks resolved by static ld inside XNU (never Apple kext C++ symbols).
ALLOWED_WEAK_EXTERNAL_PREFIXES: tuple[str, ...] = (
    "_tb321fu_",
    "_opd2404_",
    "_native_",
    "_armcpu_",
    "_sheng_",
    "_nt01_",
    "_pad_",
    "_gTb",
    "_gNt01",
    "_erhai_",
    "_boot_progress_",
    "_boot_log_export_",
    "_vt_host_",
    "_vt_paravirt_",
    "_iris_media_",
)

ALLOWED_WEAK_EXTERNAL_EXACT: frozenset[str] = frozenset({
    "__GLOBAL__sub_I_NativeAdrenoAccelerator.cpp",
    "_arm64_platform_sleep_hook",
    "_cpu_to_processor",
    "_iokit_physical_descriptor_close_notify",
    "_ml_static_mfree_prepare",
    "_proc_selfname",
    "_thread_bind",
})

_WEAK_MACHO_RE = re.compile(r"\(undefined\)\s+weak\s+external\s+(\S+)")

# Match only a contiguous arm64e entry sequence. The offset stores save
# registers in space already allocated by the first STP with writeback.
_INSN = r"[ \t]*[0-9a-f]+:[ \t]+[0-9a-f]{8}[ \t]+"
_IMM = r"(?:0x[0-9a-f]+|[0-9]+)"
_SPLIT_FRAME_RE = re.compile(
    r"^[0-9a-f]+ <([^\n]+)>:\n"
    rf"(?:{_INSN}pacibsp\n)?"
    rf"{_INSN}stp[ \t]+x\d+, x\d+, \[sp, #-({_IMM})\]!\n"
    rf"(?:{_INSN}stp[ \t]+x\d+, x\d+, \[sp, #{_IMM}\]\n)*"
    rf"(?:{_INSN}add[ \t]+x29, sp, #{_IMM}\n)?"
    rf"{_INSN}sub[ \t]+sp, sp, #({_IMM})$",
    re.MULTILINE,
)

# Symbol classifier for standalone MMIO helpers audited for Gunyah EL2 ISV=1.
_MMIO_RD32_RE = re.compile(
    r"(barRd32|mmioRd32|kitRead32|_bt_rd32|4rd32Em$|^_read32$)"
)
_MMIO_WR32_RE = re.compile(
    r"(barWr32|mmioWr32|kitWrite32|_bt_wr32|4wr32Emj$|^_write32$)"
)
_MMIO_RD64_RE = re.compile(r"(barRd64|mmioRd64|kitRead64|^_read64$)")
_MMIO_WR64_RE = re.compile(r"(barWr64|mmioWr64|kitWrite64|^_write64$)")

_ISV_LDR32_RE = re.compile(
    r"\bldr\s+w\d+,\s+\[(?!sp\b)x\d+(?:,\s*(?:#-?(?:0x[0-9a-f]+|\d+)|x\d+))?\](?!\s*[,!])"
)
_ISV_STR32_RE = re.compile(
    r"\bstr\s+w(?:\d+|zr),\s+\[(?!sp\b)x\d+(?:,\s*(?:#-?(?:0x[0-9a-f]+|\d+)|x\d+))?\](?!\s*[,!])"
)
_ISV_LDR64_RE = re.compile(
    r"\bldr\s+x\d+,\s+\[(?!sp\b)x\d+(?:,\s*(?:#-?(?:0x[0-9a-f]+|\d+)|x\d+))?\](?!\s*[,!])"
)
_ISV_STR64_RE = re.compile(
    r"\bstr\s+x(?:\d+|zr),\s+\[(?!sp\b)x\d+(?:,\s*(?:#-?(?:0x[0-9a-f]+|\d+)|x\d+))?\](?!\s*[,!])"
)
_NON_SP_PAIR_RE = re.compile(r"\b(ldp|stp)\b[^\n]*\[(?!sp\b)x\d+")
_MMIO_WRITEBACK_RE = re.compile(
    r"\b(?:ldr|str)\s+[wx](?:\d+|zr),\s+\[(?!sp\b)x\d+[^\]]*\](?:!|\s*,\s*#)"
)


def resolve_llvm_tool(name: str) -> str:
    for candidate in (
        shutil.which(name),
        f"/opt/homebrew/opt/llvm/bin/{name}",
        f"/usr/local/opt/llvm/bin/{name}",
    ):
        if candidate and Path(candidate).is_file():
            return candidate
    raise SystemExit(f"driver_obj_audit: missing required tool '{name}'")


def classify_mmio_helper(fn_name: str) -> str | None:
    if _MMIO_WR64_RE.search(fn_name):
        return "wr64"
    if _MMIO_RD64_RE.search(fn_name):
        return "rd64"
    if _MMIO_WR32_RE.search(fn_name):
        return "wr32"
    if _MMIO_RD32_RE.search(fn_name):
        return "rd32"
    return None


def _is_allowed_weak_external(sym: str) -> bool:
    norm = sym
    if norm.startswith("l_") and norm.endswith(".ptrauth"):
        norm = "_" + norm[2:-8]
    elif norm.endswith(".ptrauth"):
        norm = norm[:-8]
    return norm in ALLOWED_WEAK_EXTERNAL_EXACT or norm.startswith(ALLOWED_WEAK_EXTERNAL_PREFIXES)


def _audit_one_object(
    obj_path: Path,
    llvm_nm: str,
    llvm_objdump: str,
) -> tuple[str, int, int, list[str]]:
    name = obj_path.name
    errs: list[str] = []

    nm_u = subprocess.check_output([llvm_nm, "-u", str(obj_path)], text=True)
    for line in nm_u.splitlines():
        if re.match(r"^\s*w\s+", line):
            errs.append(f"{name}: forbidden undefined weak import: {line.strip()}")

    nm_m = subprocess.check_output([llvm_nm, "-m", str(obj_path)], text=True)
    for line in nm_m.splitlines():
        m = _WEAK_MACHO_RE.search(line)
        if m:
            sym = m.group(1)
            if not _is_allowed_weak_external(sym):
                errs.append(f"{name}: forbidden weak external import: {sym}")

    has_chkstk = "___chkstk_darwin" in nm_u
    dis_out = subprocess.check_output([llvm_objdump, "-dr", str(obj_path)], text=True)

    # Report split frames separately. Frozen ceilings apply to the SUB below.
    for symbol, save, alloc in _SPLIT_FRAME_RE.findall(dis_out):
        saved, local = int(save, 0), int(alloc, 0)
        if saved + local > DEFAULT_MAX_STACK:
            sys.stderr.write(
                f"NOTE: {name}: {symbol} frame {saved + local} B "
                f"({saved} B STP + {local} B SUB, max_stack and limit use SUB only)\n"
            )

    fn = "<unknown>"
    limit = LEGACY_STACK_CEILING.get(name, DEFAULT_MAX_STACK)
    chk_fns: set[str] = set()
    mmio_fns: dict[str, tuple[str, list[str]]] = {}
    max_seen = 0

    for line in dis_out.splitlines():
        if re.match(r"^[0-9a-f]+ <.*>:$", line):
            fn = line.split("<", 1)[1].split(">", 1)[0]
            kind = classify_mmio_helper(fn)
            if kind is not None:
                mmio_fns[fn] = (kind, [])
            continue

        if fn in mmio_fns:
            mmio_fns[fn][1].append(line)

        if "___chkstk_darwin" in line:
            chk_fns.add(fn)

        m = re.search(r"\bsub\s+sp,\s+sp,\s+#(0x[0-9a-f]+|\d+)", line)
        if m:
            sz = int(m.group(1), 0)
            if sz > max_seen:
                max_seen = sz
            if sz > limit:
                errs.append(f"{name}: {fn} stack {sz} B > limit {limit} B")

    if has_chkstk:
        allowed = LEGACY_CHKSTK_FUNCS.get(name, set())
        bad = sorted(chk_fns - allowed)
        if bad or not chk_fns:
            errs.append(
                f"{name}: forbidden ___chkstk_darwin (>=4KiB stack) in {bad or ['<unknown>']}"
            )

    for mfn, (kind, mlines) in mmio_fns.items():
        txt = "\n".join(mlines)
        if _NON_SP_PAIR_RE.search(txt):
            errs.append(
                f"{name}: {mfn} uses multi-reg ldp/stp on non-sp base (violates Gunyah ISV=1)"
            )
        if _MMIO_WRITEBACK_RE.search(txt):
            errs.append(
                f"{name}: {mfn} uses pre/post-indexed writeback ldr/str on non-sp base (violates Gunyah ISV=1)"
            )
        if kind == "rd32" and not _ISV_LDR32_RE.search(txt):
            errs.append(f"{name}: {mfn} missing single-instruction ldr wN, [xM] (ISV=1)")
        elif kind == "wr32" and not _ISV_STR32_RE.search(txt):
            errs.append(f"{name}: {mfn} missing single-instruction str wN, [xM] (ISV=1)")
        elif kind == "wr64" and not _ISV_STR64_RE.search(txt):
            errs.append(f"{name}: {mfn} missing single-instruction str xN, [xM] (ISV=1)")
        elif kind == "rd64" and not (_ISV_LDR64_RE.search(txt) or _ISV_LDR32_RE.search(txt)):
            errs.append(f"{name}: {mfn} missing single-instruction ldr xN/wN, [xM] (ISV=1)")

    return name, max_seen, len(mmio_fns), errs


def audit_objects(
    objs: Sequence[Path] | Iterable[Path],
    llvm_nm: str | None = None,
    llvm_objdump: str | None = None,
    max_workers: int | None = None,
) -> tuple[dict[str, int], int, list[str]]:
    """Audit compiled driver `.o` files in parallel.

    Returns `(max_stack_by_name, mmio_helper_count, errors)`.
    """
    nm = llvm_nm or resolve_llvm_tool("llvm-nm")
    od = llvm_objdump or resolve_llvm_tool("llvm-objdump")
    obj_list = [Path(o) for o in objs]
    workers = max_workers or min(8, os.cpu_count() or 4)
    max_by_name: dict[str, int] = {}
    mmio_count = 0
    errors: list[str] = []

    with ThreadPoolExecutor(max_workers=workers) as ex:
        futs = [ex.submit(_audit_one_object, o, nm, od) for o in obj_list]
        for fut in futs:
            name, max_seen, n_mmio, obj_errs = fut.result()
            max_by_name[name] = max(max_by_name.get(name, 0), max_seen)
            mmio_count += n_mmio
            errors.extend(obj_errs)

    return max_by_name, mmio_count, errors


def collect_board_objects(build_tree: Path) -> list[Path]:
    excluded = ("/xnu/", "/corecrypto", "/libpthread")
    return sorted(
        p for p in build_tree.rglob("*.o")
        if not any(tok in p.as_posix() for tok in excluded)
    )


def main(argv: Sequence[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--tree", type=Path, help="Build directory containing driver .o trees")
    ap.add_argument("objects", nargs="*", type=Path, help="Explicit .o files to audit")
    args = ap.parse_args(argv)

    objs: list[Path] = list(args.objects)
    if args.tree:
        objs.extend(collect_board_objects(args.tree))
    if not objs:
        print("driver_obj_audit: no object files specified", file=sys.stderr)
        return 2

    max_by, mmio_n, errs = audit_objects(objs)
    if errs:
        print(f"FAIL: driver_obj_audit found {len(errs)} error(s) across {len(objs)} objects:", file=sys.stderr)
        for e in errs:
            print(f"  - {e}", file=sys.stderr)
        return 1

    peak_name, peak_bytes = max(max_by.items(), key=lambda kv: kv[1]) if max_by else ("none", 0)
    print(
        f"PASS: driver_obj_audit checked {len(objs)} objects "
        f"(mmio_helpers={mmio_n}, max_stack={peak_bytes}B in {peak_name}, errors=0)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
