#!/usr/bin/env python3
"""Build the TB321FU arm64e source UFS runtime and signed root-policy handoff.

Compiles the public IOBlockStorageDevice implementation, the TB321FU hard-locked
ShengUfs source (only LUN0 sda17 unixnu, 4 KiB LBA 84043520..123365119 [32-150 GiB], staged
transfers / native-ufs-zerocopy=0), RamBlock, and the owner-verified root policy
anchor into build/tb321fu-source-storage/libTbSourceStorage.a.
"""
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DEVICE = Path(os.environ.get('UNIXNU_DEVICE', str(ROOT))).resolve()
UFS_REV = '8f7ea0f20edef952a62233275c2e1ac659f281e2'
UFS_PATCH = DEVICE / 'patches/shengufs-tb321fu-dualboot-zerocopy.patch'
STORAGE_REV = '7edb88fbae296fb7c8ce2f64e115e116e566d51c'


def helper(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def prepare_ufs(dest):
    if dest.exists():
        shutil.rmtree(dest)
    dest.mkdir(parents=True)
    archive = subprocess.check_output(['git', '-C', str(ROOT / 'drivers/ShengUfs'), 'archive', UFS_REV])
    with tarfile.open(fileobj=io.BytesIO(archive)) as files:
        files.extractall(dest, filter='data')
    env = dict(os.environ, GIT_CEILING_DIRECTORIES=str(dest.parent))
    subprocess.run(['git', 'apply', '--whitespace=error', str(UFS_PATCH.resolve())],
                   cwd=dest, env=env, check=True)
    if not (dest / 'Tb321fuPartition.h').is_file():
        raise SystemExit('TB321FU storage patch did not apply')
    # Adapt NativeUfs.cpp's CB3 DPU stage-1 tables for TB321FU (SM8650P 36-bit OAS,
    # 76-page L1->L2->L3 mapping 0xD5100000 1600x2560x4 + 4x32 MiB slots @ 0x10000000,
    # SCTLR = 0x21 M+CFRE without CFIE — matching verified Tb321fuScanout.h/Tb321fuScanBank.h).
    ufs_cpp = dest / 'NativeUfs.cpp'
    txt = ufs_cpp.read_text()
    old_dpu = '''static void dpuEnable (uintptr_t smmu, uintptr_t cb, uint32_t bank, uint32_t oldSctlr)
{
  (void) smmu;
  const size_t bytes = (2 + kDpuSlots * kDpuSlotTables) * 4096;
  IOBufferMemoryDescriptor *tables = IOBufferMemoryDescriptor::inTaskWithOptions (
    kernel_task, static_cast<IOOptionBits> (kIODirectionInOut) | static_cast<IOOptionBits> (kIOMemoryPhysicallyContiguous) |
    static_cast<IOOptionBits> (kIOMemoryMapperNone), bytes, 4096);
  gDpuLock = IOLockAlloc ();
  if (!tables || !gDpuLock) {native_ufs_dpu_state = 0xdead0002U; return;}
  uint64_t *l1 = static_cast<uint64_t *> (tables->getBytesNoCopy ()), *l2 = l1 + 512;
  const uint64_t pa = tables->getPhysicalSegment (0, nullptr, kIOMemoryMapperNone);
  bzero (l1, bytes);
  // Normal non-cacheable (attribute 0 = 0x44), not shareable, access flag, readable and writable at both privilege levels.
  const uint64_t attrs = (1ULL << 10) | (1ULL << 6);
  // i564: the first fetch faulted at once with FSYNR0 level 0, so the walk may start at level 0 although T0SZ 32 means level 1. One table
  // serves every level: [0] points back at itself (level 0 -> level 1, level 1 -> level 2 for the window), [2] and [3] are the 1 GiB
  // blocks, [128 + t] the window's level 3 tables. The second page stays unused.
  (void) l2;
  l1[0] = pa | 3;
  l1[2] = 0x80000000ULL | attrs | 1;
  l1[3] = 0xc0000000ULL | attrs | 1;
  for (uint32_t t = 0; t < kDpuSlots * kDpuSlotTables; ++t) l1[(kDpuWindow >> 21) + t] = (pa + (2 + t) * 4096ULL) | 3;
  dpuClean (l1, bytes);
  const uint32_t old[5] = {read32 (cb, 0x20), read32 (cb, 0x24), read32 (cb, 0x10), read32 (cb, 0x30), read32 (cb, 0x38)};
  gDpuLiveCb = cb;
  write32 (cb, 0x20, static_cast<uint32_t> (pa)); write32 (cb, 0x24, static_cast<uint32_t> (pa >> 32));
  // TCR2 (PASIZE bits 2:0, SEP bits 17:15): 48-bit output and SEP 7 (the sign extension comes from the upstream address, as arm-smmu's AArch64 contexts set it). SEP 0 takes
  // IA[31] as the sign bit, so every address with bit 31 set but zero above it (the display's own framebuffer at 0xb90f7500: i564, and the
  // first fetch of every earlier try) is out of TTBR0's range and faults at level 0.
  write32 (cb, 0x10, 5U | (7U << 15));
  write32 (cb, 0x30, 32U | (1U << 23));               // T0SZ 32, non-cacheable walks, 4 KiB granule, no TTBR1
  write32 (cb, 0x38, 0x44);                           // MAIR attribute 0: normal non-cacheable
  __asm__ volatile ("dsb sy" ::: "memory");
  volatile uint32_t *c = native_ufs_dpu_check;
  c[0] = read32 (cb, 0x20); c[1] = read32 (cb, 0x30); c[2] = read32 (cb, 0x58);
  const auto undo = [&] (uint32_t why) {
    write32 (cb, 0x0, oldSctlr);
    __asm__ volatile ("dsb sy; isb" ::: "memory");
    write32 (cb, 0x20, old[0]); write32 (cb, 0x24, old[1]); write32 (cb, 0x10, old[2]); write32 (cb, 0x30, old[3]); write32 (cb, 0x38, old[4]);
    const uint32_t fsr = read32 (cb, 0x58);
    if (fsr & (1U << 30)) write32 (cb, 0x8, 1);        // RESUME: terminate a stalled transaction
    if (fsr & kDpuFaults) write32 (cb, 0x58, fsr);     // write one to clear
    dpuTlbFlush (cb);
    native_ufs_dpu_state = why;
  };
  if (c[0] != static_cast<uint32_t> (pa) || c[1] != (32U | (1U << 23))) {undo (0xdead0003U); return;}   // the bank ignores our writes
  if (!dpuTlbFlush (cb)) {undo (0xdead0004U); return;}
  write32 (cb, 0x0, 1U | (1U << 5) | (1U << 6));      // SCTLR: M, CFRE, CFIE; a fault terminates instead of stalling the display'''
    new_dpu = '''static void dpuEnable (uintptr_t smmu, uintptr_t cb, uint32_t bank, uint32_t oldSctlr)
{
  (void) smmu;
  constexpr uint32_t kTbBoot = 0xd5100000U, kTbBootStart = 0xd5000000U;
  constexpr uint32_t kTbFramePages = (6400U * 2560U) / 4096U; // 4000 pages (16,384,000 B)
  constexpr uint32_t kTbBootL3 = 9U;                          // 0xd5000000..0xd61fffff
  constexpr uint32_t kTbPrefixPages = 3U + kTbBootL3;         // 12 pages: L1 + L2(0G) + L2(3G) + 9 boot L3
  const size_t bytes = (kTbPrefixPages + kDpuSlots * kDpuSlotTables) * 4096U; // 76 pages
  IOBufferMemoryDescriptor *tables = IOBufferMemoryDescriptor::inTaskWithOptions (
    kernel_task, static_cast<IOOptionBits> (kIODirectionInOut) | static_cast<IOOptionBits> (kIOMemoryPhysicallyContiguous) |
    static_cast<IOOptionBits> (kIOMemoryMapperNone), bytes, 4096);
  gDpuLock = IOLockAlloc ();
  if (!tables || !gDpuLock) {native_ufs_dpu_state = 0xdead0002U; return;}
  uint64_t *l1 = static_cast<uint64_t *> (tables->getBytesNoCopy ());
  IOByteCount contig = 0;
  const uint64_t pa = tables->getPhysicalSegment (0, &contig, kIOMemoryMapperNone);
  if (!l1 || !pa || (pa & 4095U) || contig < bytes) {native_ufs_dpu_state = 0xdead0002U; return;}
  bzero (l1, bytes);
  // TB321FU 3-level 4 KiB stage-1 tables (matches verified Tb321fuScanout.h):
  // Read-only (EL0/EL1), AF, normal NC, page descriptor.
  const uint64_t readPage = (1ULL << 10) | (3ULL << 6) | 3ULL;
  l1[0] = (pa + 4096ULL) | 3ULL;       // L2 for 0x00000000..0x3fffffff (direct slots @ 0x10000000)
  l1[3] = (pa + 8192ULL) | 3ULL;       // L2 for 0xc0000000..0xffffffff (boot GOP @ 0xd5100000)
  for (uint32_t i = 0; i < kTbBootL3; ++i)
    l1[2U * 512U + ((kTbBootStart >> 21) & 511U) + i] = (pa + (3ULL + i) * 4096ULL) | 3ULL;
  for (uint32_t i = 0; i < kTbFramePages; ++i)
    l1[3U * 512U + (kTbBoot - kTbBootStart) / 4096U + i] = (static_cast<uint64_t> (kTbBoot) + static_cast<uint64_t> (i) * 4096ULL) | readPage;
  for (uint32_t t = 0; t < kDpuSlots * kDpuSlotTables; ++t)
    l1[512U + (kDpuWindow >> 21) + t] = (pa + (static_cast<uint64_t> (kTbPrefixPages) + t) * 4096ULL) | 3ULL;
  dpuClean (l1, bytes);
  const uint32_t old[5] = {read32 (cb, 0x20), read32 (cb, 0x24), read32 (cb, 0x10), read32 (cb, 0x30), read32 (cb, 0x38)};
  gDpuLiveCb = cb;
  write32 (cb, 0x20, static_cast<uint32_t> (pa)); write32 (cb, 0x24, static_cast<uint32_t> (pa >> 32));
  // TB321FU SM8650P MMU-500: OAS=36 (PASIZE=1), upstream SEP=7, T0SZ=32, 4 KiB granule, NC walks.
  write32 (cb, 0x10, 1U | (7U << 15));
  write32 (cb, 0x30, 32U | (1U << 23));
  write32 (cb, 0x38, 0x44);
  __asm__ volatile ("dsb sy" ::: "memory");
  volatile uint32_t *c = native_ufs_dpu_check;
  c[0] = read32 (cb, 0x20); c[1] = read32 (cb, 0x30); c[2] = read32 (cb, 0x58);
  const auto undo = [&] (uint32_t why) {
    write32 (cb, 0x0, oldSctlr);
    __asm__ volatile ("dsb sy; isb" ::: "memory");
    write32 (cb, 0x20, old[0]); write32 (cb, 0x24, old[1]); write32 (cb, 0x10, old[2]); write32 (cb, 0x30, old[3]); write32 (cb, 0x38, old[4]);
    const uint32_t fsr = read32 (cb, 0x58);
    if (fsr & (1U << 30)) write32 (cb, 0x8, 1);        // RESUME: terminate a stalled transaction
    if (fsr & kDpuFaults) write32 (cb, 0x58, fsr);     // write one to clear
    dpuTlbFlush (cb);
    native_ufs_dpu_state = why;
  };
  if (c[0] != static_cast<uint32_t> (pa) || c[1] != (32U | (1U << 23))) {undo (0xdead0003U); return;}
  if (!dpuTlbFlush (cb)) {undo (0xdead0004U); return;}
  write32 (cb, 0x0, 1U | (1U << 5));                  // SCTLR: M + CFRE only (no unowned CFIE IRQ)'''
    if old_dpu not in txt:
        raise SystemExit('Expected dpuEnable anchor in NativeUfs.cpp')
    txt = txt.replace(old_dpu, new_dpu, 1)

    old_map = '''extern "C" uint32_t native_ufs_dpu_map (unsigned slot, const uint64_t *pages, unsigned count)
{
  if (!gDpuTables || slot >= kDpuSlots || count > kDpuSlotBytes / 4096) return 0;
  uint64_t *l3 = gDpuTables + 1024 + static_cast<size_t> (slot) * kDpuSlotTables * 512;
  const uint64_t attrs = (1ULL << 10) | (1ULL << 6);
  for (unsigned i = 0; i < kDpuSlotTables * 512; ++i) {
    if (i < count && (pages[i] & 0xfff)) return 0;
    l3[i] = i < count ? (pages[i] | attrs | 3) : 0;
  }'''
    new_map = '''extern "C" uint32_t native_ufs_dpu_map (unsigned slot, const uint64_t *pages, unsigned count)
{
  if (!gDpuTables || slot >= kDpuSlots || count > kDpuSlotBytes / 4096) return 0;
  uint64_t *l3 = gDpuTables + 12U * 512U + static_cast<size_t> (slot) * kDpuSlotTables * 512;
  const uint64_t readPage = (1ULL << 10) | (3ULL << 6) | 3ULL;
  for (unsigned i = 0; i < kDpuSlotTables * 512; ++i) {
    if (i < count && (pages[i] & 0xfff)) return 0;
    l3[i] = i < count ? (pages[i] | readPage) : 0;
  }'''
    if old_map not in txt:
        raise SystemExit('Expected native_ufs_dpu_map anchor in NativeUfs.cpp')
    txt = txt.replace(old_map, new_map, 1)

    # Wave 3 opt-in UFS 4.0 Auto-Hibern8 (`ufs-ah8=<ms>` + `ufs-ah8-force=1` due to TB321FU live.dts
    # `qcom,broken-ahit-wa` erratum) and `ufs-coherent=1` (covers all 4 cache helpers, default 0 = off).
    replacements = [
        (
            'static void cacheClean (const void *start, size_t length)\n{',
            'static uint32_t gTbUfsCoherent = 0;\nstatic void cacheClean (const void *start, size_t length)\n{\n  if (gTbUfsCoherent) { __asm__ volatile ("dsb sy" ::: "memory"); return; }',
        ),
        (
            'static void cacheCleanInvalidate (const void *start, size_t length)\n{',
            'static void cacheCleanInvalidate (const void *start, size_t length)\n{\n  if (gTbUfsCoherent) { __asm__ volatile ("dsb sy" ::: "memory"); return; }',
        ),
        (
            'static void cacheCivac (const void *start, size_t length)\n{',
            'static void cacheCivac (const void *start, size_t length)\n{\n  if (gTbUfsCoherent) { __asm__ volatile ("dsb sy" ::: "memory"); return; }',
        ),
        (
            'static void cacheInvalidate (const void *start, size_t length)\n{',
            'static void cacheInvalidate (const void *start, size_t length)\n{\n  if (gTbUfsCoherent) { __asm__ volatile ("dsb sy" ::: "memory"); return; }',
        ),
        (
            '  // NOP OUT proves the transport before touching the SCSI layer.\n  if (hostNop () != kIOReturnSuccess) {',
            '  uint32_t ufsCoh = 0, ufsAh8 = 0, ufsAh8Force = 0;\n  if (PE_parse_boot_argn ("ufs-coherent", &ufsCoh, sizeof (ufsCoh)) && ufsCoh) gTbUfsCoherent = 1U;\n  // NOP OUT proves the transport before touching the SCSI layer.\n  if (hostNop () != kIOReturnSuccess) {',
        ),
        (
            '    if (hostScsi (0, tur, 6, false, 0, 200000, &scsi) == kIOReturnSuccess) {\n      gHost.ready = true;\n      hostEnableInterrupt ();\n      return true;\n    }',
            '    if (hostScsi (0, tur, 6, false, 0, 200000, &scsi) == kIOReturnSuccess) {\n      if (PE_parse_boot_argn ("ufs-ah8", &ufsAh8, sizeof (ufsAh8)) && ufsAh8 > 0U) {\n        (void)PE_parse_boot_argn ("ufs-ah8-force", &ufsAh8Force, sizeof (ufsAh8Force));\n        const uint32_t cap = read32 (gHost.hc, 0x00);\n        if (!ufsAh8Force) {\n          printf ("[TB321FU-UFS] qcom,broken-ahit-wa present (cap=0x%x) -> skipping AHIT unless ufs-ah8-force=1\\n", cap);\n        } else if (cap & (1U << 23)) {\n          const uint32_t ms = (ufsAh8 == 1U) ? 150U : (ufsAh8 > 1000U ? 1000U : ufsAh8);\n          const uint32_t ahit = (3U << 10) | ms;\n          write32 (gHost.hc, 0x18, ahit);\n          __asm__ volatile ("dsb sy" ::: "memory");\n          gRootDiagnostic.ahit = read32 (gHost.hc, 0x18);\n          printf ("[TB321FU-UFS] Auto-Hibern8 forced: ms=%u ahit=0x%x coherent=%u\\n", ms, gRootDiagnostic.ahit, gTbUfsCoherent);\n        }\n      }\n      gHost.ready = true;\n      hostEnableInterrupt ();\n      return true;\n    }',
        ),
    ]
    for old_s, new_s in replacements:
        if old_s not in txt:
            raise SystemExit(f'Expected NativeUfs.cpp Wave 3 anchor not found: {old_s[:48]!r}')
        txt = txt.replace(old_s, new_s, 1)
    ufs_cpp.write_text(txt)


def main():
    build_id = os.environ.get('UNIXNU_IPSW_BUILD')
    if build_id != '26C5035r':
        raise SystemExit(f'TB321FU source storage requires UNIXNU_IPSW_BUILD=26C5035r (got {build_id!r})')
    if os.environ.get('UNIXNU_XNU_ARCH', 'arm64e') != 'arm64e':
        raise SystemExit('TB321FU source storage requires the arm64e kernel profile')
    if os.environ.get('UNIXNU_XNU_TARGET') != 'macosx':
        raise SystemExit('TB321FU source storage requires the macOS target')
    if int(os.environ.get('UNIXNU_IOS_VERSION', '0').split('.')[0]) < 26:
        raise SystemExit('TB321FU source storage requires iOS/macOS 26 or later')

    build = helper('source_compile', ROOT / 'scripts/build-sheng-source-drivers.py')
    headers = helper('source_headers', ROOT / 'scripts/prepare-storage-headers.py')
    target = helper('source_target', ROOT / 'scripts/kernel_target.py')

    out = ROOT / 'build/tb321fu-source-storage'
    out.mkdir(parents=True, exist_ok=True)
    if out.exists():
        for stale in out.glob('*.o'):
            stale.unlink()
    ufs = out / 'ShengUfs'
    prepare_ufs(ufs)

    storage = (ROOT / 'refer/IOStorageFamily').resolve()
    header_report = headers.prepare(storage, STORAGE_REV, out / 'headers')
    sdk = Path(header_report['sdk'])

    # Signed root-policy handoff (owner anchor + 544-byte signed headers; the
    # block hash tables stay a userdata input on macOS).
    policy_root = DEVICE / 'scripts/policies/macos-27.3-26C5035r'
    if not policy_root.is_dir():
        policy_root = ROOT / 'scripts/policies/macos-27.3-26C5035r'
    selected = ['OS', 'SystemOS', 'App']
    tables_in_userdata = os.environ.get('XNU_SOURCE_STORAGE_TABLES', '') == 'userdata'
    key = (policy_root / selected[0] / 'trusted-key.bin').read_bytes()
    if len(key) != 395 or any(key != (policy_root / name / 'trusted-key.bin').read_bytes() for name in selected):
        raise SystemExit('All selected policies must share the same complete explicit owner anchor')
    expected = {
        'OS': (os.environ.get('UNIXNU_ROOT_OS_SHA256'), os.environ.get('UNIXNU_ROOT_OS_UUID', '').upper()),
        'SystemOS': (os.environ.get('UNIXNU_ROOT_SYSTEMOS_SHA256'), os.environ.get('UNIXNU_ROOT_SYSTEMOS_UUID', '').upper()),
        'App': (os.environ.get('UNIXNU_ROOT_APP_SHA256'), os.environ.get('UNIXNU_ROOT_APP_UUID', '').upper()),
    }
    manifests = []
    for name in selected:
        folder = policy_root / name
        verification = json.loads((folder / 'verification.json').read_text())
        digest, identity = expected[name]
        if not digest or not identity:
            raise SystemExit(f'OS profile has no [root] digest/UUID for {name}')
        if (verification.get('real_c_signature_and_block_verification') is not True or
                verification.get('image_sha256') != digest or verification.get('volume_uuid') != identity or
                verification.get('trusted_key_sha256') != hashlib.sha256(key).hexdigest()):
            raise SystemExit(f'{name}: verification.json does not match the selected macOS profile')
        if tables_in_userdata:
            header_path = folder / 'manifest.header.bin'
            data = header_path.read_bytes()
            if len(data) != 544 or data[56:88].hex() != digest:
                raise SystemExit(f'{header_path}: policy header does not describe the selected image')
        else:
            manifest_path = folder / 'manifest.bin'
            if not manifest_path.is_file():
                raise SystemExit(f'{manifest_path}: full policy manifest missing (use CONFIG_XNU_SOURCE_STORAGE_TABLES="userdata" for Gate-1)')
            data = manifest_path.read_bytes()
            if len(data) < 544 or data[56:88].hex() != digest:
                raise SystemExit(f'{manifest_path}: manifest does not describe the selected image')
        manifests.append(data)
    cursor = 32 + 16 * len(manifests)
    table = bytearray()
    for data in manifests:
        table += struct.pack('<QQ', cursor, len(data))
        cursor += len(data)
    bundle = struct.pack('<8sQQQ', b'VROOTB01', 1, len(manifests), cursor) + table + b''.join(manifests)
    (out / 'root-policies.bin').write_bytes(bundle)
    anchor = out / 'RootAnchor.c'
    anchor.write_text('#include <stdint.h>\nconst uint8_t verified_root_key[395] = {' +
                      ','.join(str(b) for b in key) + '};\n')

    # The source IOBlockStorageDevice metaclass registers late below the original
    # class loaded from the kernel collection.
    original = (storage / 'IOBlockStorageDevice.cpp').read_text()
    macro = 'OSDefineMetaClassAndAbstractStructors(IOBlockStorageDevice,IOService)'
    if original.count(macro) != 1:
        raise SystemExit('Pinned IOBlockStorageDevice registration macro changed')
    base = out / 'IOBlockStorageDevice.cpp'
    base.write_text(original.replace(macro, '''
extern "C" const OSMetaClass *native_source_storage_parent(void);
OSDefineMetaClassWithInit(IOBlockStorageDevice, IOService, )
IOBlockStorageDevice::MetaClass::MetaClass()
    : OSMetaClass("UniXNUBlockStorageDevice", native_source_storage_parent(), sizeof(IOBlockStorageDevice)) {}
OSDefineAbstractStructors(IOBlockStorageDevice, IOService)
OSDefineOperatorMethods(IOBlockStorageDevice)
'''))

    obj = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
    cpp = json.loads((obj / 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
    c = json.loads((obj / 'osfmk/DEVELOPMENT/startup.o.json').read_text().strip().rstrip(','))
    bsd = json.loads((obj / 'bsd/DEVELOPMENT/kern_exec.o.json').read_text().strip().rstrip(','))

    includes = ['-I', str(out / 'headers/include'), '-I', str(ROOT / 'kits/VerifiedRoot/include'),
                '-I', str(ROOT / 'drivers/VirtioMmioBlock'), '-I', str(out / 'ShengUfs'),
                '-I', str(ROOT / '.cache/xnu-work/osfmk')]
    flags = ['-DNATIVE_UFS_SOURCE_API=1', '-DNATIVE_VERIFIED_BLOCK=1',
             '-DNATIVE_VERIFIED_BLOCK_MULTI_POLICY=1', '-DNATIVE_VERIFIED_POLICY_HANDOFF=1']
    # The macOS IOStorageFamily adds TARGET_OS_OSX members; the kernel record
    # keeps the iOS target triple, so force the macOS view for this compile.
    osx = out / 'macos-target.h'
    osx.write_text('/* Generated: the macOS IOStorageFamily ABI on the iOS-triple kernel. */\n'
                   '#include <TargetConditionals.h>\n#undef TARGET_OS_OSX\n#define TARGET_OS_OSX 1\n')
    flags += ['-include', str(osx)]

    package = DEVICE / 'package'
    sources = [
        (base, cpp, flags + ['-Wno-error'], True),
        (ufs / 'NativeUfs.cpp', cpp, flags, True),
        (ROOT / 'drivers/RamBlock/NativeRamBlock.cpp', cpp, flags, True),
        (package / 'TbSourceStorage.cpp', cpp, flags, False),
        (package / 'TbSourceRootPolicies.cpp', cpp, flags, False),
        (package / 'TbSourceRootBinding.cpp', cpp, flags, False),
        (ROOT / 'kits/VerifiedRoot/src/verified_root.c', c, ['-I', str(ROOT / 'kits/VerifiedRoot/include')], False),
        (ROOT / 'kits/VerifiedRoot/adapters/xnu_crypto.c', c, ['-I', str(ROOT / 'kits/VerifiedRoot/include')], False),
        (anchor, c, [], False),
        (package / 'Tb321fuWatchdogPolicy.c', bsd, ['-mgeneral-regs-only', '-Wno-error'], False),
    ]
    objcopy = shutil.which('llvm-objcopy') or '/opt/homebrew/opt/llvm/bin/llvm-objcopy'
    if not Path(objcopy).is_file():
        raise SystemExit('llvm-objcopy not found')
    objects = []
    inputs = {}
    for source, record, extra, late in sources:
        if not source.is_file():
            raise SystemExit(f'Missing source: {source}')
        output = out / (source.stem + '.o')
        command = build.compile_command(record, source, output, includes, extra)
        (out / (source.stem + '.command.json')).write_text(json.dumps(command, indent=2) + '\n')
        result = subprocess.run(command, cwd=record['directory'], text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        (out / (source.stem + '.log')).write_text(result.stdout)
        if result.returncode:
            raise SystemExit(f'{source.name}: compile failed\n{result.stdout[-6000:]}')
        target.check_object(output.read_bytes(), source.name)
        if late:
            late_obj = output.with_suffix('.late.o')
            subprocess.run([objcopy, '--remove-section=__DATA,__mod_init_func',
                            f'--globalize-symbol=__GLOBAL__sub_I_{source.name}', output, late_obj], check=True)
            output = late_obj
        objects.append(output)
        inputs[str(source)] = sha(source)

    archive = out / 'libTbSourceStorage.a'
    archive.unlink(missing_ok=True)
    subprocess.run(['xcrun', 'ar', 'rcs', str(archive), *map(str, objects)], check=True)
    # Keep the catalog's ShengUfs output stable for compatibility sync.
    catalog_output = ROOT / 'build/sheng-ufs/libShengUfs.a'
    catalog_output.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(archive, catalog_output)
    report = dict(archive=str(archive), archive_sha256=sha(archive), sources=inputs,
                  headers=header_report, target=target.TRIPLE,
                  policy_bundle_sha256=sha(out / 'root-policies.bin'),
                  trusted_key_sha256=hashlib.sha256(key).hexdigest(),
                  hard_lock='unixnu LUN0 4096-byte LBA [84043520..114976512]..123365119 (32-150 GiB sda17)',
                  zerocopy=False, runtime_qualified=False)
    (out / 'report.json').write_text(json.dumps(report, indent=2) + '\n')
    print(f'PASS: built {archive} ({archive.stat().st_size} bytes)')


if __name__ == '__main__':
    main()
