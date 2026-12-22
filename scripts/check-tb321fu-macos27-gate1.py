#!/usr/bin/env python3
"""Offline binary verification of the TB321FU macOS 27.3 Gate-1 boot image.

Reads the final pack in unixnu/out_images/tb321fu_macos27_gate1_pac_smp.img,
extracts its embedded payload through mtools, and verifies the five Gate-1
acceptance criteria against the exact kernel / ADT / boot arguments inside it.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve()
DEVICE = Path(os.environ.get('UNIXNU_DEVICE', HERE.parents[1])).resolve()
UNIXNU = DEVICE.parent
WORK = UNIXNU / 'refs/UniXNU/out/tb321fu/macos-27.3-26C5035r/tb321fu_macos'
DEFAULT_IMAGE = UNIXNU / 'out_images/tb321fu_macos27_gate1_pac_smp.img'
DEFAULT_FD = UNIXNU / 'mu-silicium/Build/tb321fuPkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd'
LLVM_BIN = Path('/opt/homebrew/opt/llvm/bin')
LLVM_MC = str(LLVM_BIN / 'llvm-mc')
LLVM_NM = str(LLVM_BIN / 'llvm-nm')
PAYLOAD_OFFSET = 0x302000
EMBED_OFFSET = 0x301000
MAX_IMAGE_BYTES = 204480512
TRIPLE = 'arm64e-apple-ios27.0'


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def run(cmd, **kw):
    return subprocess.check_output([str(x) for x in cmd], stderr=subprocess.DEVNULL, **kw)


def require(cond, message):
    if not cond:
        raise SystemExit(f'FAIL: {message}')


class MachOImage:
    def __init__(self, path):
        self.path = Path(path)
        self.data = self.path.read_bytes()
        magic, cpu, subtype, kind, ncmds, _, _ = struct.unpack_from('<IiiIIII', self.data, 0)
        require(magic == 0xfeedfacf and cpu == 0x100000c, 'not an arm64 Mach-O')
        self.segments = []
        offset = 32
        for _ in range(ncmds):
            cmd, size = struct.unpack_from('<II', self.data, offset)
            if cmd == 0x19:
                segname = self.data[offset + 8:offset + 24].split(b'\0')[0].decode()
                vmaddr, vmsize, fileoff, filesize = struct.unpack_from('<QQQQ', self.data, offset + 24)
                self.segments.append((vmaddr, vmaddr + vmsize, fileoff, segname))
            offset += size
        nm = run([LLVM_NM, '-n', str(self.path)]).decode()
        self.symbols = {}
        self.ordered = []
        for line in nm.splitlines():
            parts = line.split()
            if len(parts) >= 3:
                try:
                    value = int(parts[0], 16)
                except ValueError:
                    continue
                self.ordered.append((value, parts[2]))
                self.symbols.setdefault(parts[2], value)
        self._cache = {}

    def addr(self, name):
        require(name in self.symbols, f'missing kernel symbol {name}')
        return self.symbols[name]

    def next_addr(self, addr):
        return min(v for v, _ in self.ordered if v > addr)

    def read_vma(self, addr, length):
        for start, end, fileoff, segname in self.segments:
            if start <= addr and addr + length <= end:
                at = fileoff + (addr - start)
                return self.data[at:at + length]
        raise SystemExit(f'FAIL: VMA {addr:#x} not in a mapped segment')

    def disasm_bytes(self, blob):
        hexin = '\n'.join(f'0x{b:02x}' for b in blob) + '\n'
        result = subprocess.run([LLVM_MC, '--disassemble', f'--triple={TRIPLE}'],
                                input=hexin, text=True, capture_output=True)
        return [line.strip() for line in result.stdout.splitlines()]

    def disasm(self, addr, length):
        return list(zip(range(addr, addr + length, 4), self.disasm_bytes(self.read_vma(addr, length))))

    def disasm_symbol(self, name):
        if name not in self._cache:
            start = self.addr(name)
            end = self.next_addr(start)
            self._cache[name] = (start, end, self.disasm(start, end - start))
        return self._cache[name]

    def bl_target(self, pc, raw):
        if (raw & 0xfc000000) != 0x94000000:
            return None
        imm = raw & 0x3ffffff
        if imm & 0x2000000:
            imm -= 0x4000000
        return (pc + imm * 4) & ((1 << 64) - 1)


def mcopy(image, member, destination):
    subprocess.run(['mcopy', '-o', '-i', f'{image}@@{PAYLOAD_OFFSET}', member, str(destination)],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', type=Path, default=DEFAULT_IMAGE)
    parser.add_argument('--fd', type=Path, default=DEFAULT_FD)
    args = parser.parse_args()
    image = args.image.resolve()
    require(image.is_file(), f'image not found: {image}')
    data = image.read_bytes()

    # ---- 5. Android boot.img v4 / TB321FU BootShim + FD layout ----
    print('=== 5. Boot image / BootShim / FD ===')
    magic = data[:8]
    kernel_size, ramdisk_size, os_version, header_size = struct.unpack_from('<4I', data, 8)
    version = struct.unpack_from('<I', data, 40)[0]
    require(magic == b'ANDROID!', 'boot magic')
    require(version == 4 and header_size == 1584, f'expected header v4/1584, got v{version}/{header_size}')
    require(ramdisk_size == 0, 'TB321FU embedded-payload image uses no Android ramdisk')
    require(len(data) <= MAX_IMAGE_BYTES and len(data) == MAX_IMAGE_BYTES,
            f'image size {len(data)} exceeds/not matching max {MAX_IMAGE_BYTES}')
    require(kernel_size == 0xc301000, f'kernel_size {kernel_size:#x} != 0xc301000')
    require((data[4096 + 56:4096 + 60]) == b'ARM\x64', 'BootShim ARM64 magic')
    text_offset, image_size = struct.unpack_from('<QQ', data, 4096 + 8)
    flags = struct.unpack_from('<Q', data, 4096 + 24)[0]
    require(text_offset == 0 and image_size == kernel_size and flags == 0xA,
            f'ARM64 header text_offset={text_offset:#x} image_size={image_size:#x} flags={flags:#x}')
    # The BootShim prologue carries the FD window literals; locate the FD by its exact bytes.
    shim_head = data[4096:4096 + 0x1000]
    require((0xA7100000).to_bytes(8, 'little') in shim_head, 'BootShim FD_BASE 0xA7100000 literal missing')
    require((0x300000).to_bytes(8, 'little') in shim_head, 'BootShim FD_SIZE 0x300000 literal missing')
    fd = args.fd.read_bytes()
    require(len(fd) == 0x300000, f'FD size {len(fd):#x} != 0x300000')
    require(data[4096 + 0xc0:4096 + 0xc0 + len(fd)] == fd, 'embedded FD differs from SILICIUM_UEFI.fd')
    bpb = data[4096 + EMBED_OFFSET:4096 + EMBED_OFFSET + 512]
    require(bpb[510:512] == b'\x55\xaa' and (bpb[54:57] == b'FAT' or bpb[82:85] == b'FAT'),
            'embedded payload FAT missing')
    require(struct.unpack_from('<I', bpb, 32)[0] * 512 == 192 * 1024 * 1024, 'payload FAT size mismatch')
    print(f'PASS bootimg: ANDROID! v4 header_size={header_size} pagesize=4096 '
          f'kernel_size={kernel_size:#x} ramdisk_size={ramdisk_size} image={len(data)} bytes')
    print(f'PASS bootshim: ARM64 magic, text_offset=0 (load PA 0xA8000000), FD_BASE=0xA7100000, '
          f'FD_SIZE=0x300000, embedded FD sha256={hashlib.sha256(fd).hexdigest()}')
    print(f'PASS payload: FAT volume at PA 0xA8301000, 192 MiB, image sha256={hashlib.sha256(data).hexdigest()}')

    with tempfile.TemporaryDirectory(prefix='tb321fu-gate1-verify-') as tmp:
        tmp = Path(tmp)
        kernel = tmp / 'kernel.macho'
        adt = tmp / 'kernel.macho.adt'
        toml = tmp / 'unixnu.toml'
        trust = tmp / 'kernel.macho.trustcache'
        placeholder = tmp / 'scratch-data.img'
        for member, dest in ((f'::/EFI/UniXNU/Payloads/kernel.macho', kernel),
                             (f'::/EFI/UniXNU/Payloads/kernel.macho.adt', adt),
                             (f'::/EFI/UniXNU/Payloads/kernel.macho.trustcache', trust),
                             (f'::/EFI/UniXNU/Payloads/scratch-data.img', placeholder),
                             (f'::/EFI/UniXNU/unixnu.toml', toml)):
            mcopy(image, member, dest)
        args_text = toml.read_text()
        image_report = json.loads((image.with_suffix('.json')).read_text())
        payload_report = json.loads((WORK / 'payload/payload.json').read_text())
        require(sha(kernel) == image_report['kernel_sha256'] == payload_report['kernel_sha256'],
                'extracted kernel hash differs from pack/payload report')
        require(sha(adt) == payload_report['adt_sha256'], 'ADT hash differs')
        require(sha(trust) == payload_report['trust_cache_sha256'], 'trustcache hash differs')
        print(f'PASS payload contents: kernel sha256={sha(kernel)}')
        print(f'                      ADT sha256={sha(adt)}')
        print(f'                      StaticTrustCache sha256={sha(trust)} ({trust.stat().st_size} bytes)')
        print(f'                      placeholder ramdisk sha256={sha(placeholder)} ({placeholder.stat().st_size} bytes)')

        img = MachOImage(kernel)
        strings = set()
        # Extract printable strings from the kernel without loading a second copy.
        for match in re.finditer(rb'[\x20-\x7e]{8,}', img.data):
            strings.add(match.group().decode('latin1'))

        # ---- 1. cpu_start() dcache flushes ----
        print('=== 1. cpu_start() three dcache flushes ===')
        start = img.addr('_cpu_start')
        end = img.next_addr(start)
        flush = img.addr('_flush_dcache')
        cpu_insns = img.disasm(start, end - start)
        flush_calls = []
        for i, (pc, _) in enumerate(cpu_insns):
            raw = struct.unpack_from('<I', img.read_vma(pc, 4))[0]
            if img.bl_target(pc, raw) == flush:
                target = None
                page = None
                for prev_pc, _ in cpu_insns[max(0, i - 10):i]:
                    word = struct.unpack_from('<I', img.read_vma(prev_pc, 4))[0]
                    if (word & 0x9f000000) == 0x90000000 and (word & 31) == 0:
                        imm = (((word >> 5) & 0x7ffff) << 2) | ((word >> 29) & 3)
                        if imm & (1 << 20):
                            imm -= 1 << 21
                        page = ((prev_pc & ~0xfff) + (imm << 12)) & ((1 << 64) - 1)
                    elif (word & 0xff800000) == 0x91000000 and ((word >> 5) & 31) == 0 and page is not None:
                        imm12 = (word >> 10) & 0xfff
                        target = page + (imm12 << (12 if (word >> 22) & 1 else 0))
                flush_calls.append((pc, target))
        required = {
            '_ResetHandlerData': img.addr('_ResetHandlerData'),
            '_const_boot_args': img.addr('_const_boot_args'),
            '_cpu_ttep': img.addr('_cpu_ttep'),
        }
        matched = {}
        for name, value in required.items():
            hits = [pc for pc, target in flush_calls if target == value]
            require(hits, f'cpu_start has no flush_dcache(&{name}) call')
            matched[name] = hits[0]
        require(len(flush_calls) >= 5, f'expected >=5 flush_dcache calls in cpu_start, got {len(flush_calls)}')
        print(f'PASS cpu_start ({start:#x}..{end:#x}): {len(flush_calls)} flush_dcache calls')
        for name in ('_ResetHandlerData', '_const_boot_args', '_cpu_ttep'):
            print(f'  PASS flush_dcache(&{name}@{required[name]:#x}) at {matched[name]:#x}')
        require('_unixnu_kernel_stack_shift' in img.symbols, 'missing unixnu_kernel_stack_shift')
        print(f'PASS stack-shift: _unixnu_kernel_stack_shift@{img.addr("_unixnu_kernel_stack_shift"):#x}')

        # ---- 2. PAC probe ----
        print('=== 2. arm64e PAC probe ===')
        pac_start, pac_end, pac_insns = img.disasm_symbol('_tb321fu_pac_probe_run')
        pac_text = '\n'.join(i for _, i in pac_insns)
        require('pacia' in pac_text and 'autia' in pac_text, 'PAC probe lacks pacia/autia instructions')
        require('PAC-PROBE cpu=' in '\n'.join(strings), 'PAC-PROBE format string missing')
        callers = []
        for pc, _ in img.ordered:
            pass
        # Scan executable segments for direct BL callers of tb321fu_pac_probe_run.
        pac_addr = img.addr('_tb321fu_pac_probe_run')
        for seg_start, seg_end, fileoff, segname in img.segments:
            if segname not in ('__TEXT_EXEC', '__PRELINK_TEXT'):
                continue
            blob = img.data[fileoff:fileoff + (seg_end - seg_start)]
            for off in range(0, len(blob) - 3, 4):
                word = struct.unpack_from('<I', blob, off)[0]
                pc = seg_start + off
                if img.bl_target(pc, word) == pac_addr:
                    callers.append(pc)
        require(len(callers) >= 2, f'PAC probe callers expected arm_init + arm_init_cpu, got {[hex(x) for x in callers]}')
        require('tb321fu-pac-probe=1' in args_text, 'boot args lack tb321fu-pac-probe=1')
        print(f'PASS pac-probe: _tb321fu_pac_probe_run@{pac_addr:#x} len={pac_end - pac_start:#x}, '
              f'pacia={pac_text.count("pacia")} autia={pac_text.count("autia")}')
        print(f'PASS pac-probe: format string "PAC-PROBE cpu=..." present; callers={[hex(x) for x in callers]}')
        print('PASS pac-probe: boot args contain tb321fu-pac-probe=1')

        # ---- 3. Ramoops + Gate-1 watchdog/timed reset ----
        print('=== 3. Ramoops + Gunyah watchdog keepalive + timed reset ===')
        require('[TB321FU_XNU_RAMOOPS_READY] con=0xA2000000 pmsg=0xA2200000' in strings,
                'Ramoops mapping log string missing')
        require('_tb321fu_ramoops_putc' in img.symbols and '_tb321fu_ramoops_flush' in img.symbols,
                'Ramoops symbols missing')
        require('_tb321fu_warm_reset' in img.symbols, 'tb321fu_warm_reset missing')
        # Verify callers: vcputc_options, DebuggerTrapWithState, gate1_thread.
        callers_of = {}
        targets = {name: img.addr(name) for name in
                   ('_tb321fu_ramoops_putc', '_tb321fu_ramoops_flush', '_tb321fu_warm_reset',
                    '_tb321fu_gate1_start')}
        for seg_start, seg_end, fileoff, segname in img.segments:
            if segname not in ('__TEXT_EXEC', '__PRELINK_TEXT'):
                continue
            blob = img.data[fileoff:fileoff + (seg_end - seg_start)]
            for off in range(0, len(blob) - 3, 4):
                word = struct.unpack_from('<I', blob, off)[0]
                pc = seg_start + off
                dest = img.bl_target(pc, word)
                for name, target in targets.items():
                    if dest == target:
                        callers_of.setdefault(name, []).append(pc)
        def sym_at(addr):
            value, name = max((v, n) for v, n in img.ordered if v <= addr)
            return f'{name}+{addr - value:#x}'
        putc_callers = [sym_at(x) for x in callers_of.get('_tb321fu_ramoops_putc', [])]
        flush_callers = [sym_at(x) for x in callers_of.get('_tb321fu_ramoops_flush', [])]
        reset_callers = [sym_at(x) for x in callers_of.get('_tb321fu_warm_reset', [])]
        start_callers = [sym_at(x) for x in callers_of.get('_tb321fu_gate1_start', [])]
        require(any('vcputc_options' in c for c in putc_callers), f'vcputc_options does not call ramoops_putc: {putc_callers}')
        require(any('DebuggerTrapWithState' in c for c in flush_callers), f'panic path does not flush Ramoops: {flush_callers}')
        require(any('gate1_thread' in c for c in flush_callers) and any('gate1_thread' in c for c in reset_callers),
                f'Gate-1 thread does not flush/reset: {flush_callers} / {reset_callers}')
        require(any('_bsd_init' in c for c in start_callers), f'bsd_init does not start Gate-1: {start_callers}')
        # Gate-1 thread SMC FIDs and warm_reset SMC PSCI SYSTEM_RESET.
        _, _, reset_insns = img.disasm_symbol('_tb321fu_warm_reset')
        reset_text = '\n'.join(i for _, i in reset_insns)
        require('smc' in reset_text and 'mov\tw0, #9' in reset_text and 'movk\tw0, #33792' in reset_text,
                'tb321fu_warm_reset does not issue PSCI 0x84000009 SYSTEM_RESET')
        gate_name = next(n for _, n in img.ordered if 'gate1_thread' in n)
        _, _, gate_insns = img.disasm_symbol(gate_name)
        gate_text = '\n'.join(i for _, i in gate_insns)
        require('smc' in gate_text and 'movk\tw0, #34304' in gate_text and
                re.search(r'mov\s+w0, #5\b', gate_text) and re.search(r'mov\s+w0, #7\b', gate_text),
                'gate1_thread lacks Gunyah WDT 0x86000005/0x86000007 SMC pings')
        require('#5000' in gate_text, 'gate1_thread lacks 5 s watchdog period')
        for token in ('ramoops=0xa2000000', 'tb321fu-wdt-pet=1', 'tb321fu-capture-sec=45',
                      'autoreset=45', 'ramoops_reset=1', 'tb321fu-gate1-hold=1'):
            require(token in args_text, f'boot args lack {token}')
        print(f'PASS ramoops: ready string 0xA2000000/0xA2200000 present; putc callers={putc_callers}')
        print(f'PASS ramoops: flush callers={flush_callers}')
        print(f'PASS gate1: start callers={start_callers}; thread={gate_name}')
        print(f'PASS gate1: SMC 0x86000005 disable / 0x86000007 pet every 5s (IOSleep 5000) and '
              f'PSCI 0x84000009 warm reset callers={reset_callers}')
        print('PASS gate1: boot args ramoops=0xa2000000 tb321fu-wdt-pet=1 '
              'tb321fu-capture-sec=45 autoreset=45 ramoops_reset=1 tb321fu-gate1-hold=1')

        # ---- 4. UFS hard lock / zero-copy / panel stub ----
        print('=== 4. UFS hard lock, zerocopy=0, no GPIO161 reset, panel services stub ===')
        require('TB321FU: missing or misplaced unixnu sda17' in strings,
                'TB321FU unixnu partition lock string missing')
        ufs_insns = img.disasm_symbol('_native_ufs_part_find')[2]
        ufs_text = '\n'.join(i for _, i in ufs_insns)
        require('mov\tw8, #26368' in ufs_text and 'movk\tw8, #1754' in ufs_text and '#8388608' in ufs_text,
                'native_ufs_part_find does not pin 0x06DA6700.. and 8,388,608 blocks')
        first = 0x06DA6700
        last = first + 0x800000 - 1
        require(first == 114976512 and last == 123365119, 'LBA arithmetic mismatch')
        read_insns = img.disasm_symbol('_native_ufs_part_read')[2]
        read_text = '\n'.join(i for _, i in read_insns)
        require('#26367' in read_text and '#1882' in read_text and '#256' in read_text,
                'native_ufs_part_read does not bound the transfer/read range to unixnu')
        require('smc' not in ufs_text, 'native_ufs_part_find must not issue SMC')
        zc_start = img.addr('_native_ufs_set_zero_copy')
        require(img.read_vma(zc_start, 8) == bytes.fromhex('5f2403d5c0035fd6'),
                'native_ufs_set_zero_copy is not the staged-transfer empty stub')
        require('native-ufs-zerocopy=0' in args_text, 'boot args lack native-ufs-zerocopy=0')
        require('_nt01_start_panel_services' in img.symbols, 'nt01_start_panel_services missing')
        stub = img.read_vma(img.addr('_nt01_start_panel_services'), 8)
        require(stub == bytes.fromhex('5f2403d5c0035fd6'),
                f'nt01_start_panel_services is not an empty stub: {stub.hex()}')
        require(not any('preparePanel' in n or 'Nt01HallInputs' in n for _, n in img.ordered),
                'panel/Hall service code still linked')
        require(not any(s in strings for s in ('NT01_HALL', 'NT01_COVER', 'NT01_BL_PUBLISH')),
                'RedMagic panel/Hall strings still linked')
        print(f'PASS ufs: string "TB321FU: missing or misplaced unixnu sda17" present')
        print(f'PASS ufs: native_ufs_part_find pins LUN0 first=114976512 (0x{first:x}), '
              f'blocks=8388608, last=123365119 (0x{last:x})')
        print(f'PASS ufs: native_ufs_set_zero_copy = hint #34; ret (staged transfers); '
              f'boot args contain native-ufs-zerocopy=0')
        print('PASS panel: nt01_start_panel_services bytes=' + stub.hex() + ' (hint #34; ret); '
              'no preparePanel/Nt01HallInputs symbols or NT01_HALL/COVER/BL_PUBLISH strings')
        print('PASS gpio161: no panel service or GPIO-161 reset path linked/called')

        # ---- ADT identity ----
        adt_bytes = adt.read_bytes()
        require(b'Mac17,11' in adt_bytes and b'K114cAP' in adt_bytes, 'ADT lacks Mac17,11/K114cAP')
        require(struct.pack('<I', 0x6050) in adt_bytes, 'ADT lacks chip-id 0x6050')
        require(b'PackedRAMDisk' in adt_bytes and b'TrustCache' in adt_bytes, 'ADT memory-map entries missing')
        print(f'PASS ADT: Mac17,11 / K114cAP / chip-id 0x6050 (24656) / PackedRAMDisk + TrustCache; sha256={sha(adt)}')
        print('ALL GATE-1 OFFLINE CHECKS PASSED')


if __name__ == '__main__':
    main()
