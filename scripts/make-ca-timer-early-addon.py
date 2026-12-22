#!/usr/bin/env python3
"""Add a stock-derived backboardd launchd environment overlay to a CA timer GPU addon.

The output addon is for a RAM-only 600 s direct desktop CA timer test. It keeps the
base addon entries and appends daemons/com.apple.backboardd.plist whose fields equal
the stock 21H461 job plus EnvironmentVariables CA_FORCE_TIMER=1. The overlay is
installed into /private/var/ngpu/daemons and shown over /System/Library/LaunchDaemons
by the existing kernel union mount. No device, host system volume or Android partition
is accessed or modified.
"""
import argparse
import hashlib
import plistlib
import shutil
import struct
import subprocess
import sys
import zlib
from pathlib import Path

BOARD = Path(__file__).resolve().parents[1]
CORE = BOARD.parent / 'refs/UniXNU'
DEFAULT_IPSW = CORE / 'out/ipsw/21H461/044-76040-038.dmg'
LAUNCHD_MEMBER = 'System/Library/xpc/launchd.plist'
JOB_KEY = '/System/Library/LaunchDaemons/com.apple.backboardd.plist'
OVERLAY = 'daemons/com.apple.backboardd.plist'


def need(ok, message):
    if not ok:
        raise SystemExit(message)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def pad8(data):
    return data + bytes(-len(data) % 8)


def stock_job(ipsw):
    archiver = shutil.which('7zz') or shutil.which('7z')
    need(archiver, '7zz or 7z is required for the local OS image')
    raw = subprocess.check_output([archiver, 'e', '-so', '-bd', '-bb0', '-sns-', str(ipsw), LAUNCHD_MEMBER])
    jobs = plistlib.loads(raw)['LaunchDaemons']
    job = jobs[JOB_KEY]
    need(job.get('Label') == 'com.apple.backboardd' and job.get('ProgramArguments') == ['/usr/libexec/backboardd']
         and isinstance(job.get('MachServices'), dict) and job.get('UserName') == 'mobile',
         'unexpected stock backboardd job')
    need('EnvironmentVariables' not in job or isinstance(job['EnvironmentVariables'], dict),
         'unexpected stock EnvironmentVariables')
    return job


def overlay_plist(job):
    job = plistlib.loads(plistlib.dumps(job))
    env = dict(job.get('EnvironmentVariables', {}))
    env['CA_FORCE_TIMER'] = '1'
    job['EnvironmentVariables'] = env
    data = plistlib.dumps(job, fmt=plistlib.FMT_XML, sort_keys=True)
    check = plistlib.loads(data)
    need(check.get('Label') == 'com.apple.backboardd' and check.get('ProgramArguments') == ['/usr/libexec/backboardd']
         and check.get('MachServices') == job['MachServices'] and check.get('UserName') == 'mobile'
         and check.get('EnvironmentVariables', {}).get('CA_FORCE_TIMER') == '1',
         'overlay did not preserve the stock job')
    return data


def parse_entries(blob):
    magic, count, reserved, total = struct.unpack_from('<8sIIQ', blob)
    need(magic == b'NGPUADD2' and reserved == 0 and total == len(blob) and 1 <= count <= 4096,
         'not a valid NGPUADD2 addon')
    at = 24
    names, entries = set(), []
    for _ in range(count):
        need(len(blob) - at >= 24, 'truncated addon entry')
        n, mode, size, packed = struct.unpack_from('<IIQQ', blob, at)
        at += 24
        need(1 <= n <= 256 and blob[at + n - 1] == 0 and b'\0' not in blob[at:at + n - 1], 'bad addon path')
        name = blob[at:at + n - 1].decode()
        need(name not in names, 'duplicate addon path ' + name)
        names.add(name)
        name_pad, data_pad = (n + 7) & ~7, (packed + 7) & ~7
        need(len(blob) - at >= name_pad + data_pad and (mode & ~0o777) == 0 and 0 < packed <= len(blob),
             'bad addon entry bounds')
        at += name_pad
        entries.append((name, blob[at:at + packed], size))
        at += data_pad
    need(at == len(blob), 'addon trailing bytes')
    return count, at, entries, names


def decompress_entry(entry):
    name, compressed, size = entry
    z = zlib.decompressobj()
    data = z.decompress(compressed, size + 1)
    need(z.eof and not z.unused_data and len(data) == size, 'compressed addon entry mismatch: ' + name)
    return data


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--base-addon', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--ipsw', type=Path, default=DEFAULT_IPSW)
    args = p.parse_args()
    need(args.output.resolve() != args.base_addon.resolve(), 'output must differ from base addon')
    need(not args.output.exists() and not args.output.is_symlink(), 'refuse to overwrite ' + str(args.output))
    base = args.base_addon.read_bytes()
    count, body_end, entries, names = parse_entries(base)
    need(OVERLAY not in names, 'base addon already has the daemon overlay')
    driver = next((decompress_entry(e) for e in entries if e[0] == 'addons/Metal2Adreno.bundle/Metal2Adreno'), None)
    need(driver and b'CA_FORCE_TIMER' in driver and b'M2A_TBTIMER state=' in driver,
         'base addon is not an isolated CA timer bundle')
    job = stock_job(args.ipsw)
    overlay = overlay_plist(job)
    name = (OVERLAY + '\0').encode()
    packed = zlib.compress(overlay, 9)
    entry = struct.pack('<IIQQ', len(name), 0o644, len(overlay), len(packed)) + pad8(name) + pad8(packed)
    count += 1
    total = len(base) + len(entry)
    output = struct.pack('<8sIIQ', b'NGPUADD2', count, 0, total) + base[24:] + entry
    check_count, _, _, check_names = parse_entries(output)
    need(check_count == count and OVERLAY in check_names, 'output addon validation failed')
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(output)
    print(f'base:   {args.base_addon} sha256 {sha(base)}')
    print(f'stock:  {args.ipsw} / {JOB_KEY} sha256 {sha(plistlib.dumps(job))}')
    print(f'overlay: {OVERLAY} sha256 {sha(overlay)} bytes {len(overlay)}')
    print(f'output: {args.output} entries {count} bytes {len(output)} sha256 {sha(output)}')


if __name__ == '__main__':
    main()