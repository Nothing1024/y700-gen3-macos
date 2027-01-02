#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build TB321FU macOS 27.3 (26C5035r) arm64e board archives.

Produces:
  1) build/native-legacy-display/libNativeLegacyDisplay.late.a
     NativeLegacyDisplay + NativeGOPPresenter + TB321FU probe + AppleKeyStoreState,
     bound against legacy-display-26C5035r.json (483-slot vtable, NATIVE_LEGACY_MACOS).
  2) build/tb321fu-stage3b/libTb321fuStage3B.a
     TB321FU Gate-1 Gunyah watchdog/autoreset service, KTZ8866 backlight (backlight=1),
     SoftwareAES NativeAES (-DNATIVE_AES_DARWIN26=1, software-aes-26C5035r.json,
     IOAESAccelerator registration probe) and NativeHidInput
     (hid-device-26C5035r.json, displayUUID/kUSBContainerID pairing).
  3) build/software-aes/libSoftwareAES.a (compatibility copy of the AES objects).
"""
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts'))
sys.path.insert(0, str(ROOT / 'kits/XnuPrelink'))
from kernel_target import ARCH, IOS_VERSION, TRIPLE, check_object  # noqa: E402

BUILD = os.environ.get('UNIXNU_IPSW_BUILD', '')
if (ARCH != 'arm64e' or IOS_VERSION.split('.')[0] != '27' or
        os.environ.get('UNIXNU_XNU_TARGET') != 'macosx' or BUILD != '26C5035r'):
    raise SystemExit('This TB321FU builder supports the arm64e macOS 27.3 (26C5035r) profile only')

OUT = ROOT / 'build/native-legacy-display'
STAGE = ROOT / 'build/tb321fu-stage3b'
AES_OUT = ROOT / 'build/software-aes'
HID_OUT = ROOT / 'build/tb321fu-hid'
for directory in (OUT, STAGE, AES_OUT, HID_OUT):
    directory.mkdir(parents=True, exist_ok=True)
KITS = ROOT / 'kits/tb321fu'
DRIVERS = ROOT / 'drivers'
CLEAN_ENV = {k: v for k, v in os.environ.items() if k != 'SDKROOT'}
CPP_RECORD = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
C_RECORD = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json'
BSD_RECORD = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/kern_exec.o.json'
KERNELCACHE_SHA = 'd1003b5143ffd88439b4d45b6017f587171cfe6855660bed05370a2ea5db9fe9'


def require(cond, message):
    if not cond:
        raise SystemExit(message)


def resolve_build_id():
    override = os.environ.get('TB321FU_BUILD_ID', '').strip()
    if override:
        return override
    dev_dir = Path(os.environ.get('UNIXNU_DEVICE', str(ROOT))).resolve()
    try:
        sha12 = subprocess.check_output(
            ['git', '-C', str(dev_dir), 'rev-parse', '--short=12', 'HEAD'],
            text=True, stderr=subprocess.DEVNULL, env=CLEAN_ENV).strip()
        dirty = subprocess.run(
            ['git', '-C', str(dev_dir), 'diff', '--quiet', 'HEAD'],
            env=CLEAN_ENV).returncode != 0
        return f'{sha12}-dirty' if dirty else sha12
    except Exception:
        return 'unknown'


TB321FU_BUILD_ID = resolve_build_id()


def run_driver_object_audit(objects):
    dev_scripts = Path(os.environ.get('UNIXNU_DEVICE', str(ROOT))).resolve() / 'scripts'
    for candidate in (Path(__file__).resolve().parent, dev_scripts):
        if (candidate / 'driver_obj_audit.py').is_file():
            if str(candidate) not in sys.path:
                sys.path.insert(0, str(candidate))
            break
    import driver_obj_audit as doa
    max_by, mmio_n, errs = doa.audit_objects(objects)
    if errs:
        joined = '\n'.join(f'  - {e}' for e in errs)
        raise SystemExit(f'FAIL: driver_obj_audit blocked archive ({len(errs)} errors):\n{joined}')
    peak_name, peak_bytes = max(max_by.items(), key=lambda kv: kv[1]) if max_by else ('none', 0)
    print(f'PASS: driver_obj_audit checked {len(objects)} objects '
          f'(mmio_helpers={mmio_n}, max_stack={peak_bytes}B in {peak_name}, errors=0)')


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def run(cmd, **kw):
    kw.setdefault('env', CLEAN_ENV)
    return subprocess.check_output([str(x) for x in cmd], timeout=300, **kw)


def fixture(name):
    path = ROOT / 'scripts' / f'{name}-{BUILD}.json'
    require(path.is_file(), f'missing fixture {path}')
    data = json.loads(path.read_text())
    require(data.get('kernelcache_sha256') == KERNELCACHE_SHA, f'{path}: kernelcache digest differs')
    return path, data


def sdk_path():
    try:
        value = subprocess.check_output(
            ['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True,
            stderr=subprocess.DEVNULL, env=CLEAN_ENV).strip()
        if value and Path(value).is_dir():
            return value
    except Exception:
        pass
    # The iOS SDK comes from the device repository's toolchain cache, next to the core checkout.
    dev_root = Path(os.environ.get('UNIXNU_DEVICE', str(ROOT))).resolve()
    for candidate in (os.environ.get('UNIXNU_IOS_SDKROOT'),
                      str(dev_root.parent / 'clt-ios-toolchain/iPhoneOS.sdk')):
        if candidate and Path(candidate).is_dir():
            return str(candidate)
    raise SystemExit('iPhoneOS SDK not found for assembly compilation')


def objcopy():
    path = shutil.which('llvm-objcopy') or '/opt/homebrew/opt/llvm/bin/llvm-objcopy'
    require(Path(path).is_file(), 'llvm-objcopy not found')
    return path


def late_object(obj, symbol, dest):
    run([objcopy(), '--remove-section=__DATA,__mod_init_func',
         f'--globalize-symbol={symbol}', str(obj), str(dest)])
    return dest


def record_command(record_path, source, destination, extra):
    record = json.loads(Path(record_path).read_text().strip().rstrip(','))
    args = record['arguments']
    cmd, i = [], 0
    while i < len(args):
        value = args[i]
        if value == record['file']:
            cmd.append(str(source))
        elif value == '-o':
            cmd += ['-o', str(destination)]
            i += 1
        elif value in ('-MF', '-MT', '-MJ'):
            i += 1
        elif value == '-Xclang' and i + 1 < len(args) and args[i + 1].startswith('-W'):
            i += 1
        elif not value.startswith('-W') and value not in ('-MD', '-MP'):
            cmd.append(value)
        i += 1
    extra_flags = ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
                   '-Wno-unnecessary-virtual-specifier', '-Wno-c99-designator',
                   '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
                   '-I', str(ROOT / '.cache/xnu-work/osfmk'), '-I', str(KITS),
                   '-I', str(DRIVERS / 'QcomGeniSpi')]
    cmd += extra_flags + list(extra)
    return cmd, record['directory']


def compile_source(record_path, source, destination, extra=(), log_name=None):
    cmd, cwd = record_command(record_path, source, destination, extra)
    result = subprocess.run(cmd, cwd=cwd, env=CLEAN_ENV, text=True,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    log = Path(destination).with_suffix('.log')
    log.write_text(result.stdout)
    if result.returncode:
        raise SystemExit(f'{Path(source).name}: compile failed\n{result.stdout[-6000:]}')
    check_object(Path(destination).read_bytes(), Path(source).name)
    return destination


def compile_cpp(source, destination, extra=()):
    return compile_source(CPP_RECORD, source, destination, extra)


def compile_c(source, destination, record=C_RECORD, extra=()):
    return compile_source(record, source, destination, extra)


def macho(data):
    if len(data) >= 12 and struct.unpack_from('<I', data, 8)[0] & 0xff == 2:
        data = data[:8] + bytes(4) + data[12:]
    magic, cpu, _, _, count = struct.unpack_from('<5I', data)
    require(magic == 0xfeedfacf and cpu == 0x100000c, 'arm64 Mach-O object')
    commands, segments, offset = [], [], 32
    for _ in range(count):
        command, size = struct.unpack_from('<2I', data, offset)
        commands.append((command, offset, size))
        if command == 0x19:
            nsects = struct.unpack_from('<I', data, offset + 64)[0]
            sections = []
            for i in range(nsects):
                at = offset + 72 + 80 * i
                va, length, fileoff = struct.unpack_from('<QQI', data, at + 32)
                sections.append({'name': data[at:at + 16].rstrip(b'\0').decode(), 'va': va,
                                 'size': length, 'fileoff': fileoff, 'command_offset': at})
            segments.append({'sections': sections})
        offset += size
    return {'commands': commands, 'segments': segments}


def object_symbols(data):
    commands = macho(data)['commands']
    st = next(p for c, p, _ in commands if c == 2)
    sy, count, strings, _ = struct.unpack_from('<4I', data, st + 8)
    found = []
    for i in range(count):
        ix, kind, _, _, va = struct.unpack_from('<IBBHQ', data, sy + i * 16)
        found.append((data[strings + ix:data.index(b'\0', strings + ix)].decode(), va, kind))
    return found


def object_vtable(data, found, name, count):
    va = next(v for n, v, _ in found if n == name)
    entries = {}
    for segment in macho(data)['segments']:
        for sec in segment['sections']:
            if sec['va'] <= va < sec['va'] + sec['size']:
                ro, rc = struct.unpack_from('<2I', data, sec['command_offset'] + 56)
                for i in range(rc):
                    offset, bits = struct.unpack_from('<2I', data, ro + i * 8)
                    if bits >> 27 & 1 and bits >> 25 & 3 == 3 and bits >> 28 == 11:
                        entries[sec['va'] + offset] = (found[bits & 0xffffff][0],
                                                       struct.unpack_from('<Q', data, sec['fileoff'] + offset)[0])
    return [entries.get(va + 16 + i * 8) for i in range(count)]


def discriminator(name):
    mask = (1 << 64) - 1
    rotl = lambda x, b: ((x << b) | (x >> (64 - b))) & mask  # noqa: E731
    key = bytes([0xb5, 0xd4, 0xc9, 0xeb, 0x79, 0x10, 0x4a, 0x79, 0x6f, 0xec, 0x8b, 0x1b, 0x42, 0x87, 0x81, 0xd4])
    k0, k1 = struct.unpack('<2Q', key)
    v = [0x736f6d6570736575 ^ k0, 0x646f72616e646f6d ^ k1, 0x6c7967656e657261 ^ k0, 0x7465646279746573 ^ k1]

    def rounds(n):
        for _ in range(n):
            v[0] = (v[0] + v[1]) & mask; v[1] = rotl(v[1], 13) ^ v[0]; v[0] = rotl(v[0], 32)
            v[2] = (v[2] + v[3]) & mask; v[3] = rotl(v[3], 16) ^ v[2]
            v[0] = (v[0] + v[3]) & mask; v[3] = rotl(v[3], 21) ^ v[0]
            v[2] = (v[2] + v[1]) & mask; v[1] = rotl(v[1], 17) ^ v[2]; v[2] = rotl(v[2], 32)
    data = name.encode()
    full = len(data) & ~7
    for i in range(0, full, 8):
        m = struct.unpack_from('<Q', data, i)[0]
        v[3] ^= m; rounds(2); v[0] ^= m
    b = len(data) << 56 & mask
    for i, c in enumerate(data[full:]):
        b |= c << (8 * i)
    v[3] ^= b; rounds(2); v[0] ^= b; v[2] ^= 0xff; rounds(4)
    return (v[0] ^ v[1] ^ v[2] ^ v[3]) % 0xffff + 1


def compile_asm(stem, directory, text, addresses=None):
    path = directory / f'{stem}.S'
    path.write_text(text)
    obj = directory / f'{stem}.o'
    sdk = sdk_path()
    clang = shutil.which('clang') or '/Library/Developer/CommandLineTools/usr/bin/clang'
    run([clang, '-target', TRIPLE, '-isysroot', sdk, '-c', str(path), '-o', str(obj)])
    if addresses is not None:
        addr_path = directory / f'{stem}-addresses.S'
        addr_path.write_text(addresses)
        addr_obj = directory / f'{stem}-addresses.o'
        run([clang, '-target', TRIPLE, '-isysroot', sdk, '-c', str(addr_path), '-o', str(addr_obj)])
        return obj, addr_obj
    return obj, None


# ---------------------------------------------------------------------------
# 1. Legacy display archive (legacy-display-26C5035r.json)
# ---------------------------------------------------------------------------
display_path, abi = fixture('legacy-display')
BASE = abi.get('base_slots', 272)
slide = int(abi['collection_slide'], 16)
slots = [(int(t, 16), int(d, 16)) for t, d in abi['slots']]
D, R, N = abi['display'], abi['request'], abi.get('notify', {})
PROTOTYPES = abi.get('prototypes', {})
by_slot = {slot: name for name, slot in abi['methods'].items()}
PURE_TARGET = int(abi['pure_target'], 16)
pure = {i for i, (t, _) in enumerate(slots) if t == PURE_TARGET}
renames = []
for base, (name, suffix) in abi['names'].items():
    cv = 'K' if PROTOTYPES.get(base, '').endswith(' const') else ''
    mangled = f'_ZN{cv}25IOMobileFramebufferLegacy{len(name)}{name}{suffix}'
    slot = abi['methods'].get(base) or int(base[len('opaque'):])
    require(discriminator(mangled) == slots[slot][1], f'Reviewed name {name} has the diversity of slot {slot}')
    renames.append(f'#define {base} {name}\n')
leaves = ' '.join(f'LEAF({i})' for i in abi['leaves'])
MACOS_CONSTANTS = ('#define NATIVE_LEGACY_MACOS 1\n'
    f"static constexpr unsigned kLegacyCurrentSwap={D['current']};\n"
    f"static constexpr unsigned kRequestDropReasons={R.get('drop_reasons', 0)},kRequestSwapInfoA={R.get('swap_info_a', 0)},kRequestSwapInfoB={R.get('swap_info_b', 0)};\n"
    f"static constexpr unsigned kLegacySwapInfoTime={D.get('swap_info_time', 0)},kLegacySwapInfoHeld={D.get('swap_info_held', 0)};\n"
    f"static constexpr unsigned kNotifyAsyncReference={N.get('async_reference', 0)},kNotifyMask={N.get('mask', 0)},kNotifyLastTime={N.get('last_time', 0)};\n")
header = f'''// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
extern "C" OSObject *native_legacy_default_surface_create(OSObject *,uint32_t,uint32_t);
struct OriginalLegacySwapRequest;
struct OriginalLegacyStateRequest {{uint32_t skipRequested,requested,skipPowered,powered;uint8_t changed;uint8_t pad[11];}};
static constexpr unsigned kLegacyVsyncClients={D['vsync_clients']};
static constexpr unsigned kRequestRect0={R['rect0']},kRequestRect1={R['rect1']},kRequestMasks={R['masks']},kRequestOptions={R['options']},kRequestDims={R['dims']},kRequestSurfaces={R['surfaces']},kRequestNext={R['next']};
#define NATIVE_LEGACY_LEAVES(LEAF) {leaves}
#define NATIVE_LEGACY_DEFAULT_SURFACE 1
#define NATIVE_LEGACY_CANCEL_SWAPS 1
{MACOS_CONSTANTS}static constexpr unsigned kLegacyDefaultSurface={D['default_surface']};
{''.join(renames)}class IOMobileFramebufferLegacy : public IOService {{
 OSDeclareAbstractStructors(IOMobileFramebufferLegacy)
 unsigned char originalPrivate[{abi['instance_size']}-sizeof(IOService)];
public:
 bool installDefaultSurface(uint32_t width,uint32_t height) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  OSObject *root=nullptr,*surface=nullptr;
  memcpy(&surface,self+kLegacyDefaultSurface,sizeof(surface));
  if(surface)return true;
  memcpy(&root,self+{D['surface_root']},sizeof(root));
  if(!root)return false;
  surface=native_legacy_default_surface_create(root,width,height);
  if(!surface)return false;
  memcpy(self+kLegacyDefaultSurface,&surface,sizeof(surface));
  return true;
 }}
 void installBootDimensions(uint32_t width,uint32_t height) {{
  memcpy(reinterpret_cast<unsigned char *>(this)+{D['width']},&width,4);memcpy(reinterpret_cast<unsigned char *>(this)+{D['height']},&height,4);
 }}
 const OriginalLegacySwapRequest *pendingSwapRequest() const {{
  const OriginalLegacySwapRequest *request=nullptr;
  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+{D['head']},sizeof(request));return request;
 }}
 const OriginalLegacySwapRequest *queuedAfter(const OriginalLegacySwapRequest *request) const {{
  if(!request)return nullptr;
  const OriginalLegacySwapRequest *next=nullptr;
  memcpy(&next,reinterpret_cast<const unsigned char *>(request)+kRequestNext,sizeof(next));return next;
 }}
 bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  auto bytes=reinterpret_cast<const unsigned char *>(request);
  const void *current=nullptr,*head=nullptr,*tail=nullptr,*next=nullptr,*previous=nullptr;
  memcpy(&current,self+{D['current']},8);memcpy(&head,self+{D['head']},8);memcpy(&tail,self+{D['tail']},8);
  if(!request || current || head!=request)return false;
  memcpy(&next,bytes+{R['next']},8);memcpy(&previous,bytes+{R['prev']},8);
  if(previous!=self+{D['head']})return false;
  if(next) {{
   const void *link=self+{D['head']};
   memcpy(const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(next))+{R['prev']},&link,8);
  }} else if(tail!=bytes+{R['next']})return false;
  memcpy(self+{D['current']},&request,8);
  if(next) {{memcpy(self+{D['head']},&next,8);}}
  else {{const void *empty=nullptr,*emptyTail=self+{D['head']};memcpy(self+{D['head']},&empty,8);memcpy(self+{D['tail']},&emptyTail,8);}}
  return true;
 }}
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 void systemWillShutdown(IOOptionBits) override;
 IOService *probe(IOService *,SInt32 *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn newUserClient(task_t,void *,UInt32,IOUserClient **) override;
 IOReturn setPowerState(unsigned long,IOService *) override;
'''
for i in range(BASE, len(slots)):
    if i in by_slot:
        header += f' virtual {PROTOTYPES[by_slot[i]]};\n'
    elif i in pure:
        header += f' virtual __attribute__((noreturn)) void opaque{i}()=0;\n'
    else:
        header += f' virtual __attribute__((deprecated("Unclassified ABI: never call from source"))) void opaque{i}();\n'
header += f'}};\nstatic_assert(sizeof(IOMobileFramebufferLegacy)=={abi["instance_size"]},"Actual original instance extent");\n'
(OUT / 'OriginalLegacyFramebufferABI.h').write_text(header)

# Stage a patched copy of NativeLegacyDisplay.cpp for macOS 27.3 IOMFB ABI:
#   1) Split slot 470 (are_timings_enabled() const) from slot 471 (clear_up_swap_queue_gated()):
#      macOS calls slot 470 during normal active swaps; keeping cancelSwapsAfterTimeout on slot 470
#      silently wiped validated[]/gpuRequest and froze WindowServer!
#   2) Implement getDigitalModeBlock (slot 333, 44-byte block 65) so WindowServer gets 120 Hz mode.
#   3) Implement setAPIPowerState (slot 345) + mark controller/panel power ON at 0x21d4/0x21d8.
#   4) Implement getGammaTable / getDisplayMatrix / setDisplayMatrix (eliminate 0xE00002C7 ICC errors).
#   5) Publish DefaultColorSpaceIsSRGB=true & EDID feature bit 0x06.
display_src = OUT / 'NativeLegacyDisplay.cpp'
disp_txt = (DRIVERS / 'GopFramebuffer/NativeLegacyDisplay.cpp').read_text()

q_start = disp_txt.index('    // swap_wait_gated gives up on a swap')
q_end = disp_txt.index('\n    }\n#endif', q_start) + len('\n    }')
require(disp_txt[q_start:q_end].count('bool cancelSwapsAfterTimeout() override') == 1,
        'Expected cancelSwapsAfterTimeout() block in NativeLegacyDisplay.cpp')
macos_swap_queue = '''    // macOS 27.3 slot 470: pure predicate called with an active swap queue.
    bool are_timings_enabled() const override {
        return false;
    }

    // macOS 27.3 slot 471: gated teardown/timeout cleanup; must chain to family base.
    void clear_up_swap_queue_gated() override {
        native_legacy_swap_timeouts=native_legacy_swap_timeouts+1;
        disarmFenceWatch();
        if(fenceTimer)fenceTimer->cancelTimeout();
        if(latchTimer)latchTimer->cancelTimeout();
        directToBoot();
        if(latchRequest && phase1){Phase1Write update;obsInc(4);}
        latchRequest=nullptr;__atomic_store_n(&gTbDpuHasLatch,0u,__ATOMIC_RELEASE);pendingSlot=-1;pendingE1={};
        vsyncPllAnchor=0;latchCoarseWake=false;periodEst.reset();measuredPeriod=0;lastConfirmedLatchAbs=0;
        clearStaged();
        for(auto &tk:takenSwaps)tk={};
        scanReturn.reset();
        snapshotPin.cancelPendingWork();
        fenceFor=nullptr;fenceTarget=0;fenceSince=0;fenceCaptured=false;fenceSlow=false;traceGpuComplete=false;
        for(unsigned i=0;i<8;++i){validated[i]=nullptr;validatedAt[i]=0;validatedAtMach[i]=0;traceRequestIds[i]=0;}
        gpuRequest=nullptr;gpuRetired=false;transferred=false;pendingSwapTime=0;timedKickDeferred=false;
        IOMobileFramebufferLegacy::clear_up_swap_queue_gated();
    }'''
disp_txt = disp_txt[:q_start] + macos_swap_queue + disp_txt[q_end:]

old_gamma = '    IOReturn setGammaTable(void *) override {return kIOReturnSuccess;}'
new_digital_power_color = '''    IOReturn getDigitalModeBlock(task_t, uint32_t block, uint32_t offset,
        const uint64_t *, uint32_t parameterCount, uint8_t *output, size_t length) const override {
        if (block != 65) return kIOReturnUnsupported;
        const uint32_t mode[11] = {0u, static_cast<uint32_t>(kDisplayColorID), static_cast<uint32_t>(kDisplayTimingID)};
        if (offset != 0 || parameterCount != 0 || !output || length != sizeof(mode)) return kIOReturnBadArgument;
        if (!primary || !bootMapping) return kIOReturnNotReady;
        memcpy(output, mode, sizeof(mode));
        return kIOReturnSuccess;
    }
    IOReturn setAPIPowerState(unsigned long ordinal, IOService *) override {
        if (ordinal > 1 || !logicalPM || !primary || !bootMapping) return kIOReturnUnsupported;
        // Count eligible requests even when the display refuses the transition.
        __atomic_add_fetch(&native_legacy_api_power_requests[ordinal], 1u, __ATOMIC_RELAXED);
        if (!ordinal) return kIOReturnUnsupported;
        auto *loop = getWorkLoop();
        if (!loop) return kIOReturnNotReady;
        return loop->runAction([](OSObject *owner, void *argument, void *, void *, void *) -> IOReturn {
            auto *display = static_cast<NativeLegacyDisplay *>(owner);
            const uint32_t on = argument != nullptr ? 1u : 0u;
            if (on) {
                auto *bytes = reinterpret_cast<unsigned char *>(display);
                memcpy(bytes + 0x21d4, &on, sizeof(on));
                memcpy(bytes + 0x21d8, &on, sizeof(on));
            }
            OriginalLegacyStateRequest state{0, on, 0, on, 1, {}};
            const IOReturn status = display->applyStateRequest(&state, false);
            native_legacy_pm_observed(5, status, on);
            return status;
        }, this, reinterpret_cast<void *>(ordinal));
    }
    IOReturn getGammaTable(void *) override { return kIOReturnUnsupported; }
    IOReturn setGammaTable(void *) override { return kIOReturnSuccess; }
    IOReturn getDisplayMatrix(uint32_t, void *) const override { return kIOReturnUnsupported; }
    IOReturn setDisplayMatrix(uint32_t, const void *) override { return kIOReturnSuccess; }'''
require(old_gamma in disp_txt, 'Expected setGammaTable anchor in NativeLegacyDisplay.cpp')
disp_txt = disp_txt.replace(old_gamma, new_digital_power_color, 1)

for old_s, new_s in (
    ('if(!putString(product,"ManufacturerID","UNX") || !putNumber(product,"ProductID",0) || !putNumber(product,"SerialNumber",0) ||\n'
     '               !putString(product,"ProductName","UniXNU Display"))break;',
     '/* macOS 27.3 SkyLight process_display_connect forces DisplayVendorID=0x610 on built-in displays and decodes\n'
     ' * ProductAttributes.ProductID ONLY when low byte is \'A\' + LE ASCII decimal digits of product ID.\n'
     ' * ProductID 0x8650 (34384) -> "A34384" -> 0x343833343341ULL; matches DisplayVendorID-610/DisplayProductID-8650. */\n'
     '            if(!putString(product,"ManufacturerID","LEN") || !putNumber(product,"LegacyManufacturerID",0x30ae) ||\n'
     '               !putNumber(product,"ProductID",0x343833343341ULL,64) || !putNumber(product,"SerialNumber",((uint64_t)width<<16)|height) ||\n'
     '               !putString(product,"ProductName","Legion Y700") || !putNumber(product,"WeekOfManufacture",1) ||\n'
     '               !putNumber(product,"YearOfManufacture",2025))break;'),
    ('if(!putPoint(chromaticity,"Red",41943,21627) || !putPoint(chromaticity,"Green",19661,39322) ||\n'
     '               !putPoint(chromaticity,"Blue",9830,3932) || !putNumber(white,"Gamma",144179))break;',
     '/* Display P3 primaries (CIE xy in 16.16): R(0.680,0.320) G(0.265,0.690) B(0.150,0.060), D65, Gamma 2.2 */\n'
     '            if(!putPoint(chromaticity,"Red",44564,20972) || !putPoint(chromaticity,"Green",17367,45220) ||\n'
     '               !putPoint(chromaticity,"Blue",9830,3932) || !putNumber(white,"Gamma",144179))break;'),
    ('done=setProperty("DisplayAttributes",attributes) && setProperty("Transport",transport) && setProperty("ColorElements",colors) &&\n'
     '                 setProperty("TimingElements",timings) && setProperty("IOMFBMaxSrcPixels",source) && setProperty("IOMFBScalingLimits",scaling);',
     'setProperty("external",kOSBooleanFalse);\n'
     '            setProperty("IOMFBSupportsICC",kOSBooleanFalse);\n'
     '            setProperty("IOMFBRGBMultiPlaneSupportKey",kOSBooleanFalse);\n'
     '            setProperty("IOMFBRGBSupportsCursorOnSCLregionKey",kOSBooleanFalse);\n'
     '            setProperty("IOMFBYUVSupportKey",kOSBooleanFalse);\n'
     '            setProperty("IOMFBYUV420UnSupported",kOSBooleanTrue);\n'
     '            setProperty("IOMFBYUVPackedUnSupported",kOSBooleanTrue);\n'
     '            if(OSDictionary *nl=OSDictionary::withCapacity(1)){putNumber(nl,"MaxNumLayers",1);setProperty("IOMFBNumLayers",nl);nl->release();}\n'
     '            done=setProperty("DisplayAttributes",attributes) && setProperty("Transport",transport) && setProperty("ColorElements",colors) &&\n'
     '                 setProperty("TimingElements",timings) && setProperty("IOMFBMaxSrcPixels",source) && setProperty("IOMFBScalingLimits",scaling);'),
    ('if(surface && surface->metaCast("IOSurface") && !surfaces[1] && !surfaces[2] && !surfaces[3] &&\n'
     '               native_legacy_single_layer_state(word(kRequestMasks),word(kRequestMasks+4),word(kRequestMasks+8))) {\n'
     '                reason=3;bool rectangles=true;\n'
     '                const unsigned rectOffsets[]={kRequestRect0,kRequestRect1};\n'
     '                for(unsigned offset: rectOffsets) {\n'
     '                    uint32_t rect[4]={};memcpy(rect,bytes+offset,sizeof(rect));\n'
     '                    rectangles=rectangles && rect[0]==0 && rect[1]==0 && rect[2]==width && rect[3]==height;\n'
     '                }\n'
     '                bool options=true;for(unsigned offset=kRequestOptions;offset<=kRequestOptions+8;offset+=4)options=options && word(offset)==0;\n'
     '                if(width && height && rectangles && options && word(kRequestDims)==width && word(kRequestDims+4)==height) {',
     '/* macOS 27.3 WindowServer rotation (90/180/270) and HiDPI scaling can set non-zero swap options\n'
     '             * (e.g. drop_reasons/transform flags) or logical rects while still supplying a valid physical\n'
     '             * panel-sized IOSurface in slot 0. Enforce strict backing memory/format/bounds safety below. */\n'
     '            if(surface && surface->metaCast("IOSurface") && (word(kRequestMasks)&1u)) {\n'
     '                reason=3;\n'
     '                if(width && height) {'),
    ('edid[8]=0x55;edid[9]=0xd8;            // manufacturer "UNX", as the display attributes\' ManufacturerID\n'
     '        edid[10]=0x01;                         // product 1',
     'edid[8]=0x30;edid[9]=0xae;            // manufacturer "LEN" (0x30ae)\n'
     '        edid[10]=0x50;edid[11]=0x86;          // product 0x8650'),
    ('edid[24]=0x02;', 'edid[24]=0x06;'),
    ('static constexpr uint32_t kVig[2]={0x4000,0x6000},kCtlFlush=0x15018,kBootIova=0xb8000000U,kBootStride=0x2fa0;',
     'static constexpr uint32_t kVig[2]={0x4000,0x6000},kCtlFlush=0x15018,kBootIova=0xd5100000U,kBootStride=6400U;'),
    # Rotation / swapchain hardening (zero change to sizeof(NativeLegacyDisplay)):
    # 1) Unmap CB3 SMMU L3 PTEs BEFORE unpinning evicted directSlot pages.
    ('slot.memory->complete();OSSafeReleaseNULL(slot.memory);OSSafeReleaseNULL(slot.surface);',
     'native_ufs_dpu_map(unsigned(pick),nullptr,0);slot.memory->complete();OSSafeReleaseNULL(slot.memory);OSSafeReleaseNULL(slot.surface);'),
    # 2) Retire unvalidated queue heads instead of silently returning & wedging WindowServer for 5s.
    ('if(!request || !isValidated(request)){stat(4);return;}',
     'if(!request){stat(4);return;} if(!isValidated(request)){stat(4);finishTransfer(request,true);return;}'),
    # 3) Allow WindowServer blank/fade swaps during rotation even when swap options != 0.
    ('if(!none[0] && !none[1] && !none[2] && !none[3] && width && height && options &&\n'
     '               word(kRequestDims)==width && word(kRequestDims+4)==height && native_legacy_blank_state(',
     'if(!none[0] && !none[1] && !none[2] && !none[3] && width && height &&\n'
     '               word(kRequestDims)==width && word(kRequestDims+4)==height && native_legacy_blank_state('),
    # 4) Track active latchRequest atomically + gate DPU VBlank IRQ dynamically so static desktop
    #    doesn't burn 120 Hz CPU0 wakeups when no flip/latch is pending.
    ('shadowValid=false;pendingSlot=slot;latchRequest=request;transferred=true;',
     'shadowValid=false;pendingSlot=slot;latchRequest=request;tbDpuSetVblankIrq(true);transferred=true;'),
    ('const OriginalLegacySwapRequest *request=latchRequest;latchRequest=nullptr;',
     'const OriginalLegacySwapRequest *request=latchRequest;latchRequest=nullptr;tbDpuSetVblankIrq(false);'),
    ('d->latchRequest=nullptr;d->pendingSlot=-1;d->pendingE1={};',
     'd->latchRequest=nullptr;tbDpuSetVblankIrq(false);d->pendingSlot=-1;d->pendingE1={};'),
):
    require(old_s in disp_txt, f'Expected display color/scanout anchor in NativeLegacyDisplay.cpp: {old_s}')
    disp_txt = disp_txt.replace(old_s, new_s)

# Wire opt-in SM8650P MDSS HW VBlank IRQ (nt01-dpu-irq=1, GIC SPI 83 / INTID 115, INTF_1 VSYNC bit 27)
# using file-scope statics so sizeof(NativeLegacyDisplay) stays strictly unchanged (0x2990).
dpu_irq_helpers = '''
extern "C" IOReturn armcpu_spi_attach_owned(uint32_t,void(*)(void*),void*,uint32_t*) __attribute__((weak_import));
extern "C" IOReturn armcpu_spi_mask_owned(uint32_t,void*,bool) __attribute__((weak_import));
extern "C" { uint32_t native_legacy_api_power_requests[2]; }
static IOMemoryMap *gTbMdssMap=nullptr;
static volatile uint32_t *volatile gTbDpuMdss=nullptr;
static volatile uint32_t *volatile gTbDpuMdp=nullptr;
static IOInterruptEventSource *volatile gTbDpuVblankSource=nullptr;
static IOSimpleLock *gTbDpuIrqLock=nullptr;
static volatile uint32_t gTbDpuIrqEnabled=0,gTbDpuIrqCount=0,gTbDpuIrqEmpty=0,gTbDpuIrqStorm=0,gTbDpuIrqHits=0,gTbDpuHasLatch=0;
static volatile uint32_t gTbDpuIrqLastHw=0,gTbDpuIrqLastSt=0,gTbDpuTopEnBase=0;
static volatile uint64_t gTbDpuVblankAbs=0;
static uint32_t gTbDpuIrqCookie=0;
static constexpr uint32_t kTbDpuMdssSpiIntid=115u;
static constexpr uint32_t kTbDpuMdssHwIntrStatus=0x10u;
static constexpr uint32_t kTbDpuTopIntrEn=0x010u;
static constexpr uint32_t kTbDpuTopIntrSt=0x014u;
static constexpr uint32_t kTbDpuTopIntrClr=0x018u;
static constexpr uint32_t kTbDpuIntfVsyncBit=(1u<<27);
static void tbDpuSetVblankIrq(bool on) {
    __atomic_store_n(&gTbDpuHasLatch,on?1u:0u,__ATOMIC_RELEASE);
    if(__atomic_load_n(&gTbDpuIrqEnabled,__ATOMIC_ACQUIRE)==0u ||
       __atomic_load_n(&gTbDpuIrqStorm,__ATOMIC_ACQUIRE)!=0u)return;
    volatile uint32_t *mdp=__atomic_load_n(&gTbDpuMdp,__ATOMIC_ACQUIRE);
    if(!mdp || !gTbDpuIrqLock)return;
    IOInterruptState st=IOSimpleLockLockDisableInterrupt(gTbDpuIrqLock);
    const uint32_t base=__atomic_load_n(&gTbDpuTopEnBase,__ATOMIC_RELAXED);
    if(on) {
        mdp[kTbDpuTopIntrClr/4]=kTbDpuIntfVsyncBit;
        mdp[kTbDpuTopIntrEn/4]=base|kTbDpuIntfVsyncBit;
    } else {
        mdp[kTbDpuTopIntrEn/4]=base&~kTbDpuIntfVsyncBit;
        mdp[kTbDpuTopIntrClr/4]=kTbDpuIntfVsyncBit;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    IOSimpleLockUnlockEnableInterrupt(gTbDpuIrqLock,st);
}
extern "C" void native_legacy_dpu_irq_stats(uint32_t out[8]) {
    if(!out)return;
    out[0]=__atomic_load_n(&gTbDpuIrqCount,__ATOMIC_RELAXED);
    out[1]=__atomic_load_n(&gTbDpuIrqEmpty,__ATOMIC_RELAXED);
    out[2]=__atomic_load_n(&gTbDpuIrqStorm,__ATOMIC_RELAXED);
    out[3]=__atomic_load_n(&gTbDpuIrqHits,__ATOMIC_RELAXED);
    out[4]=__atomic_load_n(&gTbDpuIrqEnabled,__ATOMIC_RELAXED);
    out[5]=0u;
    out[6]=__atomic_load_n(&gTbDpuIrqLastHw,__ATOMIC_RELAXED);
    out[7]=__atomic_load_n(&gTbDpuIrqLastSt,__ATOMIC_RELAXED);
}
static void tbDpuVsyncIrqHandler(void *cookie) {
    volatile uint32_t *mdp=__atomic_load_n(&gTbDpuMdp,__ATOMIC_ACQUIRE);
    volatile uint32_t *mdss=__atomic_load_n(&gTbDpuMdss,__ATOMIC_ACQUIRE);
    if(!mdp)return;
    const uint32_t st=mdp[kTbDpuTopIntrSt/4];
    const uint32_t hw=mdss?mdss[kTbDpuMdssHwIntrStatus/4]:0u;
    if(st&kTbDpuIntfVsyncBit) {
        mdp[kTbDpuTopIntrClr/4]=st&kTbDpuIntfVsyncBit;
        __asm__ volatile("dsb sy" ::: "memory");
        __atomic_store_n(&gTbDpuIrqEmpty,0u,__ATOMIC_RELAXED);
        __atomic_store_n(&gTbDpuVblankAbs,mach_absolute_time(),__ATOMIC_RELEASE);
        __atomic_add_fetch(&gTbDpuIrqCount,1u,__ATOMIC_RELEASE);
        if(__atomic_load_n(&gTbDpuHasLatch,__ATOMIC_ACQUIRE)!=0u) {
            IOInterruptEventSource *src=__atomic_load_n(&gTbDpuVblankSource,__ATOMIC_ACQUIRE);
            if(src)src->interruptOccurred(nullptr,nullptr,0);
        } else if(gTbDpuIrqLock) {
            IOInterruptState ist=IOSimpleLockLockDisableInterrupt(gTbDpuIrqLock);
            if(__atomic_load_n(&gTbDpuHasLatch,__ATOMIC_ACQUIRE)==0u) {
                mdp[kTbDpuTopIntrEn/4]=__atomic_load_n(&gTbDpuTopEnBase,__ATOMIC_RELAXED)&~kTbDpuIntfVsyncBit;
                mdp[kTbDpuTopIntrClr/4]=kTbDpuIntfVsyncBit;
                __asm__ volatile("dsb sy" ::: "memory");
            }
            IOSimpleLockUnlockEnableInterrupt(gTbDpuIrqLock,ist);
        }
        return;
    }
    __atomic_store_n(&gTbDpuIrqLastHw,hw,__ATOMIC_RELAXED);
    __atomic_store_n(&gTbDpuIrqLastSt,st,__ATOMIC_RELAXED);
    if(__atomic_add_fetch(&gTbDpuIrqEmpty,1u,__ATOMIC_RELAXED)>=32u) {
        mdp[kTbDpuTopIntrEn/4]=mdp[kTbDpuTopIntrEn/4]&~kTbDpuIntfVsyncBit;
        __asm__ volatile("dsb sy" ::: "memory");
        if(&armcpu_spi_mask_owned)armcpu_spi_mask_owned(kTbDpuMdssSpiIntid,cookie,true);
        __atomic_store_n(&gTbDpuIrqStorm,1u,__ATOMIC_RELEASE);
    }
}
'''
old_cls_anchor = 'static NativeLegacyDisplay *gDirectDisplay=nullptr;'
require(old_cls_anchor in disp_txt, 'Expected gDirectDisplay anchor in NativeLegacyDisplay.cpp')
disp_txt = disp_txt.replace(old_cls_anchor, old_cls_anchor + dpu_irq_helpers, 1)

old_fence_cb = '''    static void fenceWakeFired(OSObject *owner,IOInterruptEventSource *,int) {
        static_cast<NativeLegacyDisplay *>(owner)->fenceTick(true);
    }'''
new_fence_cb = '''    static void fenceWakeFired(OSObject *owner,IOInterruptEventSource *,int) {
        static_cast<NativeLegacyDisplay *>(owner)->fenceTick(true);
    }
    static void tbVblankWakeFired(OSObject *owner,IOInterruptEventSource *,int) {
        auto *d=static_cast<NativeLegacyDisplay *>(owner);
        const uint64_t vb=__atomic_load_n(&gTbDpuVblankAbs,__ATOMIC_ACQUIRE);
        if(vb)d->vsyncPllAnchor=vb;
        if(d->latchRequest) {
            __atomic_add_fetch(&gTbDpuIrqHits,1u,__ATOMIC_RELAXED);
            d->latchTick();
            if(!d->latchRequest && d->latchTimer)d->latchTimer->cancelTimeout();
        }
    }'''
require(old_fence_cb in disp_txt, 'Expected fenceWakeFired anchor in NativeLegacyDisplay.cpp')
disp_txt = disp_txt.replace(old_fence_cb, new_fence_cb, 1)

old_direct_done = '''        directOn=true;
        __atomic_store_n(&gDirectDisplay,this,__ATOMIC_RELEASE);
    }'''
new_direct_done = '''        directOn=true;
        __atomic_store_n(&gDirectDisplay,this,__ATOMIC_RELEASE);
        unsigned dpuIrq=0u;
        PE_parse_boot_argn("nt01-dpu-irq",&dpuIrq,sizeof(dpuIrq));
        if(dpuIrq!=0u && &armcpu_spi_attach_owned) {
            IODeviceMemory *mdssMem=IODeviceMemory::withRange(0xae00000,0x1000);
            gTbMdssMap=mdssMem?mdssMem->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
            if(mdssMem)mdssMem->release();
            volatile uint32_t *mdss=gTbMdssMap?reinterpret_cast<volatile uint32_t *>(gTbMdssMap->getVirtualAddress()):nullptr;
            const uint32_t hw0=mdss?mdss[kTbDpuMdssHwIntrStatus/4]:0xffffffffu;
            const uint32_t topen0=mdp[kTbDpuTopIntrEn/4];
            if(mdss && hw0==0u) {
                IOInterruptEventSource *src=IOInterruptEventSource::interruptEventSource(this,&NativeLegacyDisplay::tbVblankWakeFired);
                if(src && loop->addEventSource(src)==kIOReturnSuccess) {
                    src->enable();
                    if(!gTbDpuIrqLock)gTbDpuIrqLock=IOSimpleLockAlloc();
                    __atomic_store_n(&gTbDpuTopEnBase,topen0&~kTbDpuIntfVsyncBit,__ATOMIC_RELEASE);
                    __atomic_store_n(&gTbDpuMdp,mdp,__ATOMIC_RELEASE);
                    __atomic_store_n(&gTbDpuMdss,mdss,__ATOMIC_RELEASE);
                    __atomic_store_n(&gTbDpuVblankSource,src,__ATOMIC_RELEASE);
                    mdp[kTbDpuTopIntrEn/4]=topen0&~kTbDpuIntfVsyncBit;
                    mdp[kTbDpuTopIntrClr/4]=kTbDpuIntfVsyncBit;
                    __asm__ volatile("dsb sy" ::: "memory");
                    uint32_t prior=0u;
                    IOReturn rc=armcpu_spi_attach_owned(kTbDpuMdssSpiIntid,tbDpuVsyncIrqHandler,&gTbDpuIrqCookie,&prior);
                    if(rc==kIOReturnSuccess) {
                        __atomic_store_n(&gTbDpuIrqEnabled,1u,__ATOMIC_RELEASE);
                        if(__atomic_load_n(&gTbDpuHasLatch,__ATOMIC_ACQUIRE)!=0u)tbDpuSetVblankIrq(true);
                    }
                    IOLog("NT01_DPU_IRQ_INIT en=%u gated=1 hw0=0x%x rc=0x%x prior=0x%x topen=0x%x->0x%x\\n",
                          dpuIrq,hw0,unsigned(rc),prior,topen0,mdp[kTbDpuTopIntrEn/4]);
                } else {
                    OSSafeReleaseNULL(src);
                }
            }
        }
    }'''
require(old_direct_done in disp_txt, 'Expected directOn=true anchor in NativeLegacyDisplay.cpp')
disp_txt = disp_txt.replace(old_direct_done, new_direct_done, 1)

display_src.write_text(disp_txt)
display_obj = OUT / 'NativeLegacyDisplay.o'
compile_cpp(display_src, display_obj, extra=('-I', str(OUT), '-I', str(DRIVERS / 'GopFramebuffer')))
raw = display_obj.read_bytes()
image = macho(raw)
found = object_symbols(raw)
compiled = object_vtable(raw, found, '__ZTV19NativeLegacyDisplay', len(slots))
require(all(compiled) and compiled is not None, f'Exact owned {len(slots)}-entry vtable')
for i, (name, word) in enumerate(compiled):
    require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == slots[i][1],
            f'Slot {i} ({name}) signed with the original diversity {slots[i][1]:#x}')
family = range(*(int(x, 16) for x in abi['family_text']))
bindings = {name: int(va, 16) + slide for name, va in abi['bindings'].items()}
owned, native = [], []
for i, (name, _) in enumerate(compiled):
    if name.startswith(('__ZN19NativeLegacyDisplay', '__ZNK19NativeLegacyDisplay')):
        owned.append(i)
    elif '25IOMobileFramebufferLegacy' in name:
        require(i not in pure, f'No unresolved original abstract target at slot {i}')
        require(bindings.get(name, slots[i][0] + slide) == slots[i][0] + slide, 'One original address per name')
        bindings[name] = slots[i][0] + slide
    else:
        require(i < BASE and slots[i][0] not in family, f'Slot {i} ({name}) is inherited unchanged by the original family')
        native.append(i)
require(pure <= set(owned), 'Every original abstract slot is implemented by the owned backend')
undefined = {n for n, _, k in found if k == 1 and 'IOMobileFramebufferLegacy' in n}
require(undefined <= set(bindings), 'Every original-class import is bound: ' + ', '.join(sorted(undefined - set(bindings))))
DATA = {'__ZN25IOMobileFramebufferLegacy10gMetaClassE', '__ZTV25IOMobileFramebufferLegacy'}
text, addresses = '.text\n.p2align 2\n', ''
for name, va in sorted(bindings.items()):
    if name in DATA:
        addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
    else:
        addresses += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
        text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
disp_bind, disp_addr = compile_asm('original-bindings', OUT, text, addresses)
disp_late = late_object(display_obj, '__GLOBAL__sub_I_NativeLegacyDisplay.cpp', OUT / 'NativeLegacyDisplay.late.o')

# Probe/support source: same layout as sheng's LegacyDisplaySupport27, with TB names.
support = OUT / 'LegacyDisplaySupport27.cpp'
support.write_text('''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Generated by build-tb321fu-macos27.py.
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
extern "C" IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
extern "C" OSObject *native_legacy_surface_create(OSObject *,void *,OSDictionary *);
extern "C" IOReturn native_legacy_surface_allocate(OSObject *);
extern "C" uint64_t native_legacy_surface_width(OSObject *),native_legacy_surface_height(OSObject *);
extern "C" uint64_t native_legacy_surface_stride(OSObject *);
extern "C" uint32_t native_legacy_surface_format(OSObject *),native_legacy_surface_planes(OSObject *);
extern "C" OSObject *native_legacy_default_surface_create(OSObject *root,uint32_t width,uint32_t height) {
    if(!root || !width || !height || width>16384 || height>16384)return nullptr;
    const uint64_t stride=(uint64_t(width)*4+127)&~uint64_t(127);
    const uint64_t bytes=(stride*height+4095)&~uint64_t(4095);
    OSDictionary *properties=OSDictionary::withCapacity(6);
    if(!properties)return nullptr;
    const char *keys[]={"IOSurfaceWidth","IOSurfaceHeight","IOSurfaceBytesPerRow",
                        "IOSurfaceBytesPerElement","IOSurfacePixelFormat","IOSurfaceAllocSize"};
    const uint64_t values[]={width,height,stride,4,0x42475241,bytes};
    bool valid=true;
    for(unsigned i=0;i<6 && valid;++i) {
        OSNumber *number=OSNumber::withNumber(values[i],64);
        valid=number && properties->setObject(keys[i],number);
        if(number)number->release();
    }
    OSObject *surface=valid?native_legacy_surface_create(root,nullptr,properties):nullptr;
    properties->release();
    if(!surface){printf("tb321fu-fb: default surface factory failed\\n");return nullptr;}
    IOReturn status=native_legacy_surface_allocate(surface);
    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
    valid=status==kIOReturnSuccess && memory && memory->getLength()>=bytes &&
          native_legacy_surface_width(surface)==width && native_legacy_surface_height(surface)==height &&
          native_legacy_surface_stride(surface)==stride && native_legacy_surface_format(surface)==0x42475241 &&
          native_legacy_surface_planes(surface)==0;
    printf("tb321fu-fb: default surface %p status 0x%x valid %u %ux%u stride %llu bytes %llu\\n",
           surface,status,valid,width,height,stride,bytes);
    if(!valid){surface->release();return nullptr;}
    return surface;
}
extern "C" uint64_t native_legacy_surface_allocation(OSObject *surface) {
    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);return memory?memory->getLength():0;
}
extern "C" {char boot_progress_ext[8][48];}
// Gate-1 keeps vc-text console output visible: scanout prep never mutes it.
extern "C" int boot_progress_prepare_scanout(void) {return 1;}
extern "C" void boot_progress_cancel_scanout(void) {}
extern "C" void boot_progress_stage(const char *) {}
extern "C" int boot_progress_pulse_anchor(uintptr_t,uint64_t,unsigned,unsigned,unsigned) {return 0;}
''')
support_obj = compile_cpp(support, OUT / 'LegacyDisplaySupport27.o', extra=('-I', str(OUT)))

probe_src = KITS / 'Tb321fuLegacyDisplay27.cpp'
probe_obj = compile_cpp(probe_src, OUT / 'Tb321fuLegacyDisplay27.o',
                        extra=('-I', str(OUT), '-I', str(DRIVERS / 'GopFramebuffer'), '-I', str(KITS)))
gop_obj = compile_cpp(DRIVERS / 'GopFramebuffer/NativeGOPPresenter.cpp', OUT / 'NativeGOPPresenter.o',
                      extra=('-I', str(DRIVERS / 'GopFramebuffer'), '-I', str(OUT)))
gop_late = late_object(gop_obj, '__GLOBAL__sub_I_NativeGOPPresenter.cpp', OUT / 'NativeGOPPresenter.late.o')
keystore_src = KITS / 'Tb321fuKeyStore.cpp'
keystore_obj = compile_cpp(keystore_src, OUT / 'Tb321fuKeyStore.o', extra=('-I', str(KITS)))
keystandin_src = KITS / 'Tb321fuKeyStoreStandIn.cpp'
keystandin_raw = compile_cpp(keystandin_src, OUT / 'Tb321fuKeyStoreStandIn.o', extra=('-Os', '-Wno-error', '-I', str(KITS)))
keyevents_late = late_object(keystandin_raw, '__GLOBAL__sub_I_Tb321fuKeyStoreStandIn.cpp', OUT / 'Tb321fuKeyStoreStandIn.late.o')

display_sources = [display_src, ROOT / 'drivers/GopFramebuffer/NativeGOPPresenter.cpp',
                   probe_src, keystore_src, keystandin_src,
                   support, display_path, OUT / 'OriginalLegacyFramebufferABI.h']
display_archive = OUT / 'libNativeLegacyDisplay.late.a'
display_archive.unlink(missing_ok=True)
run(['xcrun', 'ar', 'rcs', display_archive, disp_late, disp_bind, disp_addr, support_obj, probe_obj,
     gop_late, keystore_obj, keyevents_late])
print(f'PASS: built {display_archive} ({len(owned)} owned, {len(native)} native, {len(bindings)} bindings)')

# ---------------------------------------------------------------------------
# 2. SoftwareAES with 26C5035r IOAESAccelerator layout + registration probe
# ---------------------------------------------------------------------------
aes_path, aes_abi = fixture('software-aes')
require(int(aes_abi['instance_size'], 16) == 0x120, 'IOAESAccelerator instance size of OriginalAESABI.h')
aes_obj = compile_cpp(DRIVERS / 'SoftwareAES/NativeAES.cpp', AES_OUT / 'NativeAES.o',
                      extra=('-DNATIVE_AES_DARWIN26=1',))
aes_raw = aes_obj.read_bytes()
aes_found = object_symbols(aes_raw)
aes_slots = [(int(t, 16), int(d, 16)) for t, d in aes_abi['slots']]
aes_pure = int(aes_abi['pure_target'], 16)
aes_bindings = {n: int(v, 16) + slide for n, v in aes_abi['bindings'].items()}
aes_vt = '__ZTV9NativeAES'
aes_family = ('19IOCryptoAccelerator', '16IOAESAccelerator')
aes_entries = object_vtable(aes_raw, aes_found, aes_vt, len(aes_slots) + 1)
require(all(aes_entries[:len(aes_slots)]) and not aes_entries[len(aes_slots)],
        f'{aes_vt}: exactly the {len(aes_slots)} IOAESAccelerator entries')
aes_own = ('__ZN9NativeAES', '__ZNK9NativeAES')
for i, (name, word) in enumerate(aes_entries[:len(aes_slots)]):
    require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == aes_slots[i][1],
            f'{aes_vt} slot {i} ({name}) signed with the original diversity {aes_slots[i][1]:#x}')
    if name.startswith(aes_own):
        continue
    if any(c in name for c in aes_family):
        require(aes_slots[i][0] != aes_pure, f'{aes_vt} slot {i}: the abstract original slot is implemented')
        require(aes_bindings.setdefault(name, aes_slots[i][0] + slide) == aes_slots[i][0] + slide,
                f'{aes_vt} slot {i} ({name}) is the original entry')
    else:
        require(i < BASE, f'{aes_vt} slot {i} ({name}) is a kernel method within the IOService slots')
aes_used = {n for n, _, k in aes_found if k == 1 and any(c in n for c in aes_family)}
require(not (aes_used - set(aes_bindings)), f'AES imports bound to the collection: {sorted(aes_used - set(aes_bindings))}')
aes_used |= {e[0] for e in aes_entries[:len(aes_slots)] if not e[0].startswith(aes_own) and any(c in e[0] for c in aes_family)}
aes_text, aes_addresses = '.text\n.p2align 2\n', ''
for name in sorted(aes_used):
    va = aes_bindings[name]
    if name.endswith('10gMetaClassE') or name.startswith('__ZTV'):
        aes_addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
    else:
        aes_addresses += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
        aes_text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
aes_bind, aes_addr = compile_asm('aes-bindings', AES_OUT, aes_text, aes_addresses)
aes_late = late_object(aes_obj, '__GLOBAL__sub_I_NativeAES.cpp', AES_OUT / 'NativeAES.late.o')
aes_probe_src = KITS / 'Tb321fuSoftwareAesProbe.cpp'
aes_probe = compile_cpp(aes_probe_src, AES_OUT / 'Tb321fuSoftwareAesProbe.o', extra=('-I', str(KITS)))
aes_compat = AES_OUT / 'libSoftwareAES.a'
aes_compat.unlink(missing_ok=True)
run(['xcrun', 'ar', 'rcs', aes_compat, aes_late, aes_bind, aes_addr, aes_probe])
print(f'PASS: AES: {len(aes_used)} original bindings, {aes_vt} matches the original {len(aes_slots)} diversities')

# ---------------------------------------------------------------------------
# 3. NativeHidInput (public IOHIDFamily source API, hid-device-26C5035r.json)
# ---------------------------------------------------------------------------
hid_path, hid_abi = fixture('hid-device')
headers_report = json.loads((ROOT / 'build/tb321fu-source-storage/headers/headers.json').read_text())
hid_sdk = headers_report['sdk']
hid_include = ROOT / 'build/tb321fu-hid/include'
hid_root = (ROOT / 'refer/IOHIDFamily').resolve()
for source_dir, relative in ((hid_root / 'IOHIDFamily', 'IOKit/hid'),
                             (hid_root / 'IOHIDSystem/IOKit/hidsystem', 'IOKit/hidsystem')):
    dest = hid_include / relative
    dest.mkdir(parents=True, exist_ok=True)
    for header in sorted(source_dir.glob('*.h')):
        shutil.copyfile(header, dest / header.name)
# TargetConditionals.h comes from the prepared storage headers tree.
tcond = ROOT / 'build/tb321fu-source-storage/headers/include/TargetConditionals.h'
if tcond.is_file():
    shutil.copyfile(tcond, hid_include / 'TargetConditionals.h')
sdk_kernel = Path(hid_sdk) / 'System/Library/Frameworks/Kernel.framework/Versions/A/Headers'
hid_extra = ['-DNATIVE_HID_SOURCE_API=1', '-I', str(hid_include), '-I', str(KITS),
             '-idirafter', str(sdk_kernel)]
hid_src = KITS / 'NativeHidInput.cpp'
hid_obj = compile_cpp(hid_src, HID_OUT / 'NativeHidInput.o', extra=tuple(hid_extra))
hid_raw = hid_obj.read_bytes()
hid_found = object_symbols(hid_raw)
hid_slots = [(int(t, 16), int(d, 16)) for t, d in hid_abi['slots']]
hid_pure_target = int(hid_abi.get('pure_target', abi['pure_target']), 16)
hid_pure = {i for i, (t, _) in enumerate(hid_slots) if t == hid_pure_target}
hid_bindings = {n: int(v, 16) + slide for n, v in hid_abi['bindings'].items()}
hid_vtables = []
slot_of = {}
for vt_name in sorted({n for n, _, k in hid_found if n.startswith('__ZTV') and k != 1 and '9MetaClassE' not in n}):
    for i, entry in enumerate(object_vtable(hid_raw, hid_found, vt_name, len(hid_slots))):
        if entry and '11IOHIDDevice' in entry[0]:
            require(slot_of.setdefault(entry[0], i) == i, f'{entry[0]}: one slot in every owned vtable')
by_diversity = {}
for i, (_, d) in enumerate(hid_slots):
    by_diversity.setdefault(d, []).append(i)
for name in sorted({n for n, _, k in hid_found if k == 1 and '11IOHIDDevice' in n} - set(hid_bindings)):
    if name in slot_of:
        slot = slot_of[name]
    else:
        matches = by_diversity.get(discriminator(name[1:]), [])
        require(len(matches) == 1, f'{name}: one original IOHIDDevice slot with its discriminator')
        slot = matches[0]
    require(slot not in hid_pure, f'{name}: not an abstract original slot')
    hid_bindings[name] = hid_slots[slot][0] + slide
for vt_name in sorted({n for n, _, k in hid_found if n.startswith('__ZTV') and k != 1 and '9MetaClassE' not in n}):
    hid_entries = object_vtable(hid_raw, hid_found, vt_name, len(hid_slots))
    require(all(hid_entries), f'{vt_name}: at least the {len(hid_slots)} IOHIDDevice entries')
    for i, (name, word) in enumerate(hid_entries):
        require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == hid_slots[i][1],
                f'{vt_name} slot {i} ({name}) signed with the original diversity {hid_slots[i][1]:#x}')
        if '11IOHIDDevice' in name:
            require(hid_bindings.get(name) == hid_slots[i][0] + slide,
                    f'{vt_name} slot {i} ({name}) is the original entry')
    hid_vtables.append(vt_name)
hid_vt = ','.join(hid_vtables)
hid_text, hid_addresses = '.text\n.p2align 2\n', ''
HID_DATA = {'__ZN11IOHIDDevice10gMetaClassE', '__ZTV11IOHIDDevice'}
for name, va in sorted(hid_bindings.items()):
    if name in HID_DATA:
        hid_addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
    else:
        hid_addresses += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
        hid_text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
hid_bind, hid_addr = compile_asm('hid-bindings', HID_OUT, hid_text, hid_addresses)
hid_late = late_object(hid_obj, '__GLOBAL__sub_I_NativeHidInput.cpp', HID_OUT / 'NativeHidInput.late.o')
hid_probe_src = KITS / 'Tb321fuHidProbe27.cpp'
hid_probe = compile_cpp(hid_probe_src, HID_OUT / 'Tb321fuHidProbe27.o', extra=('-I', str(KITS)))
print(f'PASS: HID: {len(hid_bindings)} original IOHIDDevice bindings, vtables {hid_vtables} match {len(hid_slots)} diversities')

# ---------------------------------------------------------------------------
# 4. ShengEthernet (en0, net-ether-26C5035r.json) for IOTimeSyncFamily / WindowServer
# ---------------------------------------------------------------------------
DEVICE = Path(os.environ.get('UNIXNU_DEVICE') or ROOT).resolve()
SHENG_PACKAGE = DEVICE.parent / 'refs/UniXNU-sheng/package'
CAIHONG_ROOT = DEVICE.parent / 'refs/UniXNU-caihong'
ATH12K_ROOT = DEVICE.parent / 'refs/Ath12kWifi'
BT_WORK = DEVICE / '.cache/QcaBluetooth-work'
BT_REQUIRED = (BT_WORK / 'src/qbt_tty.c', BT_WORK / 'out/linux/btqca.c', BT_WORK / 'out/linux/btqca.h')

# Auto-stage QcomIris-work, QcaBluetooth-work, and Ath12kWifi objects on fresh checkouts
_prep_deps = DEVICE / 'scripts/prepare-tb321fu-kernel-deps.py'
if not _prep_deps.is_file():
    _prep_deps = Path(__file__).resolve().with_name('prepare-tb321fu-kernel-deps.py')
if _prep_deps.is_file() and (
    not (DEVICE / '.cache/QcomIris-work/deps/linux/drivers/media/platform/qcom/iris/iris_vpu_buffer.c').is_file()
    or not all(p.is_file() for p in BT_REQUIRED)
    or len(list((DEVICE / '.cache/tb321fu-ath12k-build/objects').glob('*.o'))) <= 10
):
    subprocess.run([sys.executable, str(_prep_deps)], env={**CLEAN_ENV, 'UNIXNU_DEVICE': str(DEVICE)}, check=True)
ETH_OUT = ROOT / 'build/tb321fu-ethernet'
ETH_OUT.mkdir(parents=True, exist_ok=True)
eth_path, eth_abi = fixture('net-ether')
macsdk = subprocess.check_output(['xcrun', '--sdk', 'macosx', '--show-sdk-path'],
                                 text=True, env=CLEAN_ENV).strip()
ionet = None
for cand in (DEVICE / '.cache/IONetworkingFamily-188', ROOT / '.cache/IONetworkingFamily-188'):
    if (cand / 'IONetworkController.h').is_file():
        ionet = cand
        break
if ionet is None:
    ionet = DEVICE / '.cache/IONetworkingFamily-188'
    subprocess.run(['git', 'clone', '-q', '--depth', '1', '--branch', 'IONetworkingFamily-188',
                    'https://github.com/apple-oss-distributions/IONetworkingFamily.git', str(ionet)], check=True)
ionet_include = ETH_OUT / 'include/IOKit'
ionet_include.mkdir(parents=True, exist_ok=True)
if not (ionet_include / 'network').exists():
    (ionet_include / 'network').symlink_to(ionet)
eth_src = SHENG_PACKAGE / 'ShengEthernet.cpp'
eth_obj = compile_cpp(eth_src, ETH_OUT / 'ShengEthernet.o',
                      extra=('-I', str(ETH_OUT / 'include'), '-I', str(SHENG_PACKAGE),
                             '-idirafter', f'{macsdk}/System/Library/Frameworks/Kernel.framework/Headers',
                             f'-DSHENG_ETHERNET_CONTROLLER_SIZE={eth_abi["instance_size"]}',
                             f'-DSHENG_ETHERNET_INTERFACE_SIZE={eth_abi["interface_instance_size"]}'))
eth_raw = eth_obj.read_bytes()
eth_found = object_symbols(eth_raw)
eth_pure = int(eth_abi['pure_target'], 16)
eth_bindings = {n: int(v, 16) + slide for n, v in eth_abi['bindings'].items()}
eth_family = tuple(f'{len(c)}{c}' for c in (
    'IONetworkController', 'IOEthernetController', 'IONetworkMedium',
    'IONetworkInterface', 'IOEthernetInterface', 'IOOutputQueue'))
eth_used = {n for n, _, k in eth_found if k == 1 and any(c in n for c in eth_family)}


def verify_eth_vtable(cls, base, table_slots):
    vt = f'__ZTV{len(cls)}{cls}'
    own = (f'__ZN{len(cls)}{cls}', f'__ZNK{len(cls)}{cls}')
    entries = object_vtable(eth_raw, eth_found, vt, len(table_slots) + 1)
    require(all(entries[:len(table_slots)]) and not entries[len(table_slots)],
            f'{vt}: exactly the {len(table_slots)} {base} entries')
    override_slot = {}
    for i, (name, word) in enumerate(entries[:len(table_slots)]):
        require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == table_slots[i][1],
                f'{vt} slot {i} ({name}) signed with the original diversity {table_slots[i][1]:#x}')
        if name.startswith(own):
            override_slot[name[len(own[0]) if name.startswith(own[0]) else len(own[1]):]] = i
        elif any(c in name for c in eth_family):
            require(table_slots[i][0] != eth_pure, f'{vt} slot {i}: abstract original slot implemented')
            require(eth_bindings.setdefault(name, table_slots[i][0] + slide) == table_slots[i][0] + slide,
                    f'{vt} slot {i} ({name}) is the original entry')
        else:
            require(i < BASE, f'{vt} slot {i} ({name}) is within IOService slots')
    for name in sorted(eth_used - set(eth_bindings)):
        tail = next((name[len(q):] for q in (f'__ZN{len(base)}{base}', f'__ZNK{len(base)}{base}') if name.startswith(q)), None)
        if tail in override_slot:
            eth_bindings[name] = table_slots[override_slot[tail]][0] + slide
    eth_used.update(e[0] for e in entries[:len(table_slots)] if not e[0].startswith(own) and any(c in e[0] for c in eth_family))
    return vt


eth_slots = [(int(t, 16), int(d, 16)) for t, d in eth_abi['slots']]
eth_if_slots = [(int(t, 16), int(d, 16)) for t, d in eth_abi['interface_slots']]
eth_vt = verify_eth_vtable('ShengEthernet', 'IOEthernetController', eth_slots)
eth_if_vt = verify_eth_vtable('ShengWifiInterface', 'IOEthernetInterface', eth_if_slots)
require(not (eth_used - set(eth_bindings)), f'Unbound IONetworkingFamily symbols: {sorted(eth_used - set(eth_bindings))}')
eth_text, eth_addresses = '.text\n.p2align 2\n', ''
for name in sorted(eth_used):
    va = eth_bindings[name]
    if name.endswith('10gMetaClassE') or name.startswith('__ZTV'):
        eth_addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
    else:
        eth_addresses += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
        eth_text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
eth_bind, eth_addr = compile_asm('eth-bindings', ETH_OUT, eth_text, eth_addresses)
eth_late = late_object(eth_obj, '__GLOBAL__sub_I_ShengEthernet.cpp', ETH_OUT / 'ShengEthernet.late.o')
print(f'PASS: Ethernet: {len(eth_used)} bindings, {eth_vt} ({len(eth_slots)}) + {eth_if_vt} ({len(eth_if_slots)})')

# ---------------------------------------------------------------------------
# 5. TB321FU USB Device Controller (Tb321fuUsbMacos27, usb-xdci-26C5035r.json)
# ---------------------------------------------------------------------------
USB_OUT = ROOT / 'build/tb321fu-usb27'
USB_OUT.mkdir(parents=True, exist_ok=True)
xdci_path, xdci_abi = fixture('usb-xdci')
xhci_path, xhci_abi = fixture('usb-xhci')
require(len(xdci_abi['slots']) == 384 and int(xdci_abi['instance_size'], 16) == 0x2650,
        'usb-xdci-26C5035r.json must describe the 384-slot 0x2650 AppleUSBXDCI')
require(len(xhci_abi['slots']) == 427, 'usb-xhci-26C5035r.json must describe the 427-slot AppleUSBXHCI')
usb_slots = [(int(t, 16), int(d, 16)) for t, d in xdci_abi['slots']]
usb_methods = {int(k): v for k, v in xdci_abi['methods'].items()}
usb_base_slots = xdci_abi.get('base_slots', min(usb_methods))
usb_pure = {i for i, (t, _) in enumerate(usb_slots) if t == PURE_TARGET}
usb_names = {int(k): v for k, v in xdci_abi['macros'].items()}
usb_header = '// Generated from usb-xdci-26C5035r.json; opaque AppleUSBXDCI ABI only.\n#pragma once\n#include <IOKit/IOService.h>\n'
for slot, macro in usb_names.items():
    usb_header += f'#define {macro} {usb_methods[slot]["name"]}\n'
usb_header += f'''class AppleUSBXDCI : public IOService {{
 OSDeclareAbstractStructors(AppleUSBXDCI)
 unsigned char originalPrivate[{xdci_abi['instance_size']}-sizeof(IOService)];
public:
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 bool terminate(IOOptionBits options=0) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn callPlatformFunction(const OSSymbol *,bool,void *,void *,void *,void *) override;
 IOReturn setPowerState(unsigned long,IOService *) override;
 unsigned long maxCapabilityForDomainState(IOPMPowerFlags) override;
 unsigned long initialPowerStateForDomainState(IOPMPowerFlags) override;
 IOReturn powerStateWillChangeTo(IOPMPowerFlags,unsigned long,IOService *) override;
 IOReturn powerStateDidChangeTo(IOPMPowerFlags,unsigned long,IOService *) override;
'''
for i in range(usb_base_slots, len(usb_slots)):
    m = usb_methods[i]
    suffix = '=0' if i in usb_pure else ''
    usb_header += f' virtual {m["returns"]} {m["name"]}({m["parameters"]}){suffix};\n'
usb_header += f'}};\nstatic_assert(sizeof(AppleUSBXDCI)=={xdci_abi["instance_size"]},"Original AppleUSBXDCI instance size");\n'
(USB_OUT / 'OriginalUsbXdciABI.h').write_text(usb_header)

usb_src = KITS / 'Tb321fuUsbMacos27.cpp'
usb_obj = compile_cpp(usb_src, USB_OUT / 'Tb321fuUsbMacos27.o', extra=('-I', str(USB_OUT), '-I', str(KITS)))
usb_raw = usb_obj.read_bytes()
usb_found = object_symbols(usb_raw)
usb_bindings = {n: int(v, 16) + slide for n, v in xdci_abi['bindings'].items()}
usb_vt = '__ZTV13Tb321fuXdci27'
usb_entries = object_vtable(usb_raw, usb_found, usb_vt, len(usb_slots))
require(all(usb_entries), f'{usb_vt}: at least {len(usb_slots)} AppleUSBXDCI entries')
for i, (name, word) in enumerate(usb_entries):
    require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == usb_slots[i][1],
            f'{usb_vt} slot {i} ({name}) signed with original diversity {usb_slots[i][1]:#x}')
    if '12AppleUSBXDCI' in name:
        require(i not in usb_pure, f'{usb_vt} slot {i} ({name}) implements an abstract original slot')
        require(usb_bindings.setdefault(name, usb_slots[i][0] + slide) == usb_slots[i][0] + slide, f'{name}: single address')
    elif not name.startswith(('__ZN13Tb321fuXdci27', '__ZNK13Tb321fuXdci27')):
        require(i < usb_base_slots, f'{usb_vt} slot {i} ({name}) inherited from IOService')
usb_slot_by_div = {d: i for i, (_, d) in enumerate(usb_slots)}
for name in sorted({n for n, _, k in usb_found if k == 1 and '12AppleUSBXDCI' in n} - set(usb_bindings)):
    slot = usb_slot_by_div.get(discriminator(name[1:]))
    require(slot is not None and slot not in usb_pure, f'{name}: original concrete AppleUSBXDCI slot')
    usb_bindings[name] = usb_slots[slot][0] + slide
usb_data = {'__ZN12AppleUSBXDCI10gMetaClassE', '__ZTV12AppleUSBXDCI'}
usb_text, usb_addresses = '.text\n.p2align 2\n', ''
for name, va in sorted(usb_bindings.items()):
    if name in usb_data:
        usb_addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
    else:
        usb_addresses += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
        usb_text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
usb_bind, usb_addr = compile_asm('usb-bindings', USB_OUT, usb_text, usb_addresses)
usb_late = late_object(usb_obj, '__GLOBAL__sub_I_Tb321fuUsbMacos27.cpp', USB_OUT / 'Tb321fuUsbMacos27.late.o')
print(f'PASS: USB XDCI: {len(usb_bindings)} bindings, {usb_vt} matches {len(usb_slots)} PAC slots')

# ---------------------------------------------------------------------------
# 6. Gate-2 board objects (watchdog policy, diag sysctl, touch, buttons, backlight) & stage3b archive
# ---------------------------------------------------------------------------
gate1_src = KITS / 'Tb321fuGate1.cpp'
gate1_obj = compile_cpp(gate1_src, STAGE / 'Tb321fuGate1.o', extra=('-I', str(KITS)))
stubs_src = KITS / 'Tb321fuGate1Stubs.cpp'
stubs_obj = compile_cpp(stubs_src, STAGE / 'Tb321fuGate1Stubs.o', extra=('-I', str(KITS)))
diag_src = KITS / 'Tb321fuDiagSysctl.cpp'
diag_obj = compile_cpp(
    diag_src,
    STAGE / 'Tb321fuDiagSysctl.o',
    extra=('-I', str(KITS), f'-DTB321FU_BUILD_ID="{TB321FU_BUILD_ID}"'),
)

# Real Novatek NT36523N SPI touch + staged CSOT firmware + SPMI/PDC hardware buttons
geni_spi_src = DRIVERS / 'QcomGeniSpi/GeniSpi.c'
geni_spi_obj = compile_c(geni_spi_src, STAGE / 'GeniSpi.o', record=BSD_RECORD)
nvt_proto_src = KITS / 'Tb321fuNvtProtocol.c'
nvt_proto_obj = compile_c(nvt_proto_src, STAGE / 'Tb321fuNvtProtocol.o', record=BSD_RECORD)
touch_src = KITS / 'Tb321fuTouchProbe.cpp'
touch_obj = compile_cpp(touch_src, STAGE / 'Tb321fuTouchProbe.o', extra=('-I', str(KITS)))
buttons_src = KITS / 'Tb321fuButtons.cpp'
buttons_obj = compile_cpp(buttons_src, STAGE / 'Tb321fuButtons.o', extra=('-I', str(KITS)))

NVT_FW_BIN = DEVICE.parent / 'vendor_blobs/staged/novatek/novatek_ts_csot_fw.bin'
require(NVT_FW_BIN.is_file(), f'missing staged Novatek firmware at {NVT_FW_BIN}')
nvt_fw_size = NVT_FW_BIN.stat().st_size
nvt_fw_obj, _ = compile_asm(
    'NvtFirmware', STAGE,
    '.section __DATA_CONST,__const\n'
    '.balign 16\n'
    '.globl _tb321fu_touch_firmware, _tb321fu_touch_firmware_size\n'
    '_tb321fu_touch_firmware:\n'
    f'.incbin "{NVT_FW_BIN}"\n'
    '.balign 4\n'
    '_tb321fu_touch_firmware_size:\n'
    f'.long {nvt_fw_size}\n'
)

GENI_SHA = {
    'GeniI2c.c': 'c4c38f298f3e0626076ad8829acf9ca38a208ce542ab2055f3a4651ce7babde9',
    'GeniI2c.h': '82dbf343157f37a883e0843919f360a298984e2c24a978faab6ba0cec6f5ecbe',
}
GENI_DIR = STAGE / 'geni'
GENI_DIR.mkdir(parents=True, exist_ok=True)
for name, expected in GENI_SHA.items():
    require(sha(SHENG_PACKAGE / name) == expected, f'{SHENG_PACKAGE / name}: unexpected GeniI2c pin')
    shutil.copyfile(SHENG_PACKAGE / name, GENI_DIR / name)
geni_obj = compile_c(GENI_DIR / 'GeniI2c.c', STAGE / 'GeniI2c.o', record=BSD_RECORD,
                     extra=('-I', str(GENI_DIR)))
bl_src = KITS / 'Tb321fuBacklight.cpp'
bl_obj = compile_cpp(bl_src, STAGE / 'Tb321fuBacklight.o',
                     extra=('-I', str(KITS), '-I', str(GENI_DIR), '-I', str(DRIVERS / 'QcomGeniSpi')))

# SM8650 RPMh DRV2 TCS2 aggregator, 44-sensor TSENS v2 thermal, mTPL SMC sensor, and 4-domain EPSS CPU DVFS
rpmh_vote_src = KITS / 'PadRpmhVote.cpp'
rpmh_vote_obj = compile_cpp(rpmh_vote_src, STAGE / 'PadRpmhVote.o',
                            extra=('-I', str(KITS), '-I', str(SHENG_PACKAGE)))
thermal_src = KITS / 'PadThermal.cpp'
thermal_obj = compile_cpp(thermal_src, STAGE / 'PadThermal.o', extra=('-I', str(KITS)))
thermal_lvl_src = KITS / 'Tb321fuThermalLevel.cpp'
thermal_lvl_raw = compile_cpp(thermal_lvl_src, STAGE / 'Tb321fuThermalLevel.o', extra=('-I', str(KITS)))
thermal_lvl_late = late_object(thermal_lvl_raw, '__GLOBAL__sub_I_Tb321fuThermalLevel.cpp',
                               STAGE / 'Tb321fuThermalLevel.late.o')
cpufreq_src = KITS / 'Tb321fuCpuFreq.cpp'
cpufreq_obj = compile_cpp(cpufreq_src, STAGE / 'Tb321fuCpuFreq.o', extra=('-I', str(KITS)))
dpu_pwr_src = KITS / 'Tb321fuDpuPower.cpp'
dpu_pwr_obj = compile_cpp(dpu_pwr_src, STAGE / 'Tb321fuDpuPower.o',
                          extra=('-I', str(KITS), '-I', str(SHENG_PACKAGE)))
rtc_src = KITS / 'Tb321fuRtc.cpp'
rtc_obj = compile_cpp(rtc_src, STAGE / 'Tb321fuRtc.o', extra=('-I', str(KITS)))
pwr_idle_src = KITS / 'Tb321fuPowerIdle.cpp'
pwr_idle_obj = compile_cpp(pwr_idle_src, STAGE / 'Tb321fuPowerIdle.o', extra=('-I', str(KITS)))
dualc_src = KITS / 'Tb321fuDualC.cpp'
dualc_obj = compile_cpp(dualc_src, STAGE / 'Tb321fuDualC.o', extra=('-I', str(KITS)))
dp_disp_src = KITS / 'Tb321fuDpDisplay.cpp'
dp_disp_obj = compile_cpp(dp_disp_src, STAGE / 'Tb321fuDpDisplay.o', extra=('-I', str(KITS)))
dpu_pcc_src = KITS / 'Tb321fuDpuPcc.cpp'
dpu_pcc_obj = compile_cpp(dpu_pcc_src, STAGE / 'Tb321fuDpuPcc.o', extra=('-I', str(KITS)))
cam_probe_src = KITS / 'Tb321fuCamProbe.cpp'
cam_probe_obj = compile_cpp(cam_probe_src, STAGE / 'Tb321fuCamProbe.o', extra=('-I', str(KITS)))

# ---------------------------------------------------------------------------
# 7. Track C2: Hardware Video Decode (QcomIris VPU 3.3 + AppleVideoToolboxParavirtualizationDriver)
# ---------------------------------------------------------------------------
IRIS_WORK = DEVICE / '.cache/QcomIris-work'
IRIS_LINUX = IRIS_WORK / 'deps/linux/drivers/media/platform/qcom/iris'
ARM_SMMU_INC = DEVICE.parent / 'refs/UniXNU/kits/ArmSmmu4K'
IRIS_OUT = ROOT / 'build/tb321fu-iris33'
IRIS_OUT.mkdir(parents=True, exist_ok=True)
require((IRIS_WORK / 'kernel/VtParavirt.cpp').is_file() and (IRIS_LINUX / 'iris_vpu_buffer.c').is_file(),
        f'missing staged QcomIris-work at {IRIS_WORK}')

iris_c_inc = (
    '-Os', '-Wno-error', '-mgeneral-regs-only',
    '-I', str(IRIS_WORK / 'include'),
    '-I', str(IRIS_WORK / 'src'),
    '-I', str(IRIS_WORK / 'shim'),
    '-I', str(IRIS_LINUX),
    '-I', str(ARM_SMMU_INC),
    '-I', str(SHENG_PACKAGE),
    '-I', str(KITS),
    '-I', str(KITS / 'iris33'),
)
iris_objects = []
for src in sorted((IRIS_WORK / 'src').glob('*.c')) + [
    IRIS_LINUX / 'iris_vpu_buffer.c',
    KITS / 'iris33/PadIrisClock.c',
    KITS / 'iris33/Sm8550AppsSmmu.c',
    SHENG_PACKAGE / 'QcomMdt.c',
]:
    iris_objects.append(compile_c(src, IRIS_OUT / f'{src.stem}.o', record=C_RECORD, extra=iris_c_inc))

iris_fw_obj = compile_c(
    KITS / 'PadIrisFirmware.c', IRIS_OUT / 'PadIrisFirmware.o', record=BSD_RECORD,
    extra=('-Os', '-I', str(KITS), '-I', str(SHENG_PACKAGE)))
iris_objects.append(iris_fw_obj)

iris_cpp_inc = (
    '-Os', '-Wno-error',
    '-I', str(IRIS_WORK / 'include'),
    '-I', str(IRIS_WORK / 'kernel'),
    '-I', str(IRIS_WORK / 'shim'),
    '-I', str(IRIS_LINUX),
    '-I', str(KITS),
    '-I', str(KITS / 'iris33'),
    '-I', str(SHENG_PACKAGE),
    '-I', str(ARM_SMMU_INC),
)
for src in (
    KITS / 'Tb321fuIrisVideoProbe.cpp',
    IRIS_WORK / 'kernel/IrisMedia.cpp',
    IRIS_WORK / 'kernel/VtHost.cpp',
    IRIS_WORK / 'kernel/VtParavirt.cpp',
):
    obj = compile_cpp(src, IRIS_OUT / f'{src.stem}.o', extra=iris_cpp_inc)
    if src.name == 'VtParavirt.cpp':
        obj = late_object(obj, '__GLOBAL__sub_I_VtParavirt.cpp', IRIS_OUT / 'VtParavirt.late.o')
    iris_objects.append(obj)
print(f'PASS: Iris33 VPU: {len(iris_objects)} objects compiled')

# ---------------------------------------------------------------------------
# 8. Track D1: Wi-Fi (Ath12kWifi WCN7850 + en0 WifiNet + Tb321fuWifiPower/Runtime)
# ---------------------------------------------------------------------------
WIFI_OUT = ROOT / 'build/tb321fu-wifi'
WIFI_OUT.mkdir(parents=True, exist_ok=True)
ATH12K_OBJ_DIR = DEVICE / '.cache/tb321fu-ath12k-build/objects'
ath12k_objs = sorted(ATH12K_OBJ_DIR.glob('*.o'))
require(len(ath12k_objs) > 10, f'missing staged Ath12kWifi objects in {ATH12K_OBJ_DIR}')

# Compose PadAth12kCallbacks.inc + patched WifiFirmware.c + patched WifiNet.cpp (caihong compose_pad_wifi logic)
def _patch_wifi(name):
    patch_name = Path(name).stem + '.patch'
    patch_path = (
        DEVICE / 'patches/wifi' / patch_name
        if (DEVICE / 'patches/wifi' / patch_name).is_file()
        else CAIHONG_ROOT / 'patches/wifi' / patch_name
    )
    return subprocess.check_output(
        ['patch', '--silent', '--batch', '--fuzz=0', '--output=-',
         str(SHENG_PACKAGE / name), str(patch_path)],
        text=True, env=CLEAN_ENV)

wp_src = (SHENG_PACKAGE / 'WifiProbe.cpp').read_text()
def _wp_part(first, end):
    require(wp_src.count(first) == 1 and wp_src.count(end) == 1, f'WifiProbe section {first}')
    return wp_src[wp_src.index(first):wp_src.index(end, wp_src.index(first))]

wp_arena = _wp_part('constexpr unsigned kArenaBlocks', '// Each line carries')
wp_arena = wp_arena.replace('if (&native_ufs_extra_va == nullptr || !native_ufs_extra_va', 'if (!native_ufs_extra_va')
wp_arena = wp_arena.replace('    n = (n + 63)', '    if (!n || n > gArena.bytes) return nullptr;\n    n = (n + 63)')
wp_alloc = _wp_part('void pHalt() {', '// Data-backed firmware files')
wp_alloc = wp_alloc.replace('uint64_t pDmaMap(void *p, size_t, int)', 'uint64_t pDmaMap(void *p, size_t n, int)')
wp_alloc = wp_alloc.replace('return gArena.iova + ((uint8_t *)p - gArena.va);',
                            'const size_t offset=(uint8_t *)p-gArena.va;\n'
                            '    return n <= gArena.bytes-offset ? gArena.iova+offset : 0;')
wp_alloc = wp_alloc.replace('void pDmaSync(uint64_t, size_t, int) {}',
                            'void pDmaSync(uint64_t, size_t, int) { __asm__ volatile("dsb sy" ::: "memory"); }')
wp_fw = _wp_part('struct FwCache {', '// Configuration space of the endpoint')
wp_cfg = _wp_part('uint32_t gPcieCap, gMsiCap;', '// The network side (WifiNet.cpp)')
wp_cfg = wp_cfg.replace('    const uint32_t w = gCfg[(o & ~3u) / 4];',
                        '    if ((size != 1 && size != 2 && size != 4) || o > 4096u-size || (o & (size-1))) return -1;\n'
                        '    const uint32_t w = gCfg[(o & ~3u) / 4];')
wp_cfg = wp_cfg.replace('    if (size == 4)',
                        '    if ((size != 1 && size != 2 && size != 4) || o > 4096u-size || (o & (size-1))) return -1;\n    if (size == 4)')
wp_ctrl = _wp_part('struct ControlClient {', 'void wifiStack(volatile')
(WIFI_OUT / 'PadAth12kCallbacks.inc').write_text(wp_arena + wp_alloc + wp_fw + wp_cfg + wp_ctrl)

wifi_fw_src = WIFI_OUT / 'WifiFirmware.c'
wifi_fw_src.write_text(_patch_wifi('WifiFirmware.c'))
# Upstream UniXNU-sheng WifiNet.cpp (639d6a0) already carries 26C5035r macOS 27.3 support;
# remove only the two optional BootUiTraceProbe calls (boot_kthread_report / boot_cpu_kick).
wifi_net_text = (SHENG_PACKAGE / 'WifiNet.cpp').read_text()
_f1 = wifi_net_text.index("    // Where the interface's input thread stands")
_e1 = wifi_net_text.index('\n  }', _f1)
wifi_net_text = wifi_net_text[:_f1] + wifi_net_text[_e1:]
_f2 = wifi_net_text.index('  if (stalled > 3) return;')
_e2 = wifi_net_text.index('\n}', _f2)
wifi_net_text = wifi_net_text[:_f2] + wifi_net_text[_e2:]
# Compat bridge between UniXNU-sheng 639d6a0 WifiNet.cpp and pinned Ath12kWifi@61c3fac nw_abi.h:
wifi_net_text = wifi_net_text.replace(', on_rx_packet_ex };', ' };')
wifi_net_text = wifi_net_text.replace(
    'static_assert(SHENG_WIFI_SCAN_FREQUENCIES == NW_WIFI_SCAN_FREQUENCIES_MAX',
    'static_assert(SHENG_WIFI_SCAN_FREQUENCIES >= NW_WIFI_SCAN_FREQUENCIES_MAX')
wifi_net_text = wifi_net_text.replace(
    'nw_wifi_scan_frequencies(ssid, ssidLen, freqs, count)',
    'nw_wifi_scan_frequencies(ssid, ssidLen, freqs, count <= NW_WIFI_SCAN_FREQUENCIES_MAX ? count : NW_WIFI_SCAN_FREQUENCIES_MAX)')
wifi_net_text = wifi_net_text.replace(
    'nw_wifi_tx_packet_ex(m, length, mbuf_read, mbuf_release, csumFlags, &wakeNeeded)',
    '(wakeNeeded = 1, nw_wifi_tx_packet(m, length, mbuf_read, mbuf_release))')
wifi_net_compat = (
    '#ifndef NW_CSUM_RX_VALID\n'
    '#define NW_CSUM_RX_VALID 1u\n'
    '#define NW_CSUM_TX_TCP4  1u\n'
    '#define NW_CSUM_TX_UDP4  2u\n'
    '#define NW_CSUM_TX_TCP6  4u\n'
    '#define NW_CSUM_TX_UDP6  8u\n'
    '#endif\n'
    'extern "C" int nw_wifi_teardown_pending(void);\n'
)
# Wire macOS 27.3 link quality (configd/apsd/App Store online state) + kEvScanCacheUpdated (15) + kEvDriverAvailable (55).
wifi_net_text = wifi_net_text.replace(
    'enum { kEvPowerChanged = 1, kEvSsidChanged = 2, kEvBssidChanged = 3, kEvLinkChanged = 4, kEvAssocDone = 9, kEvScanDone = 10 };',
    'enum { kEvPowerChanged = 1, kEvSsidChanged = 2, kEvBssidChanged = 3, kEvLinkChanged = 4, kEvAssocDone = 9, kEvScanDone = 10, kEvScanCacheUpdated = 15, kEvDriverAvailable = 55 };')
wifi_net_text = wifi_net_text.replace(
    'void post_link(bool up) {\n  gLinkUpMs = up ? continuous_ms() : 0;',
    'extern "C" errno_t ifnet_set_link_quality(ifnet_t ifp, int quality);\n'
    'static void tb_wifi_set_link_quality(bool authorized, int32_t rssi_dbm) {\n'
    '  ifnet_t ifp = sheng_ethernet_ifnet();\n'
    '  if (!ifp) return;\n'
    '  const int q = !authorized ? -2 : ((!rssi_dbm || rssi_dbm >= -75) ? 100 : (rssi_dbm >= -82 ? 50 : 20));\n'
    '  (void)ifnet_set_link_quality(ifp, q);\n'
    '}\n'
    'void post_link(bool up) {\n  gLinkUpMs = up ? continuous_ms() : 0;\n'
    '  { nw_wifi_status _lq{}; nw_wifi_status_get(&_lq); tb_wifi_set_link_quality(up, _lq.signal_dbm); }')
wifi_net_text = wifi_net_text.replace(
    '  if (status->signal_dbm >= 0) return;\n  link_event event{}; event.rssi = status->signal_dbm;',
    '  if (status->signal_dbm < 0) tb_wifi_set_link_quality(true, status->signal_dbm);\n  if (status->signal_dbm >= 0) return;\n  link_event event{}; event.rssi = status->signal_dbm;')
wifi_net_text = wifi_net_text.replace(
    'void on_scan_done() { __atomic_store_n(&gScanning, 0u, __ATOMIC_RELEASE); gScanCursor = 0; post_event(kEvScanDone, nullptr, 0); }',
    'thread_call_t gScanCacheNotify;\n'
    'void scan_cache_notify(thread_call_param_t, thread_call_param_t) {\n'
    '  if (!gPower || __atomic_load_n(&gScanning, __ATOMIC_ACQUIRE) || nw_wifi_bss_count() <= 0) return;\n'
    '  post_event(kEvScanCacheUpdated, nullptr, 0);\n'
    '}\n'
    'void on_scan_done() { __atomic_store_n(&gScanning, 0u, __ATOMIC_RELEASE); gScanCursor = 0; '
    'post_event(kEvScanDone, nullptr, 0); '
    'if (gPower && nw_wifi_bss_count() > 0) { '
    'if (!gScanCacheNotify) gScanCacheNotify = thread_call_allocate(scan_cache_notify, nullptr); '
    'if (gScanCacheNotify) { uint64_t at; clock_interval_to_deadline(100, kMillisecondScale, &at); thread_call_enter_delayed(gScanCacheNotify, at); } '
    'else post_event(kEvScanCacheUpdated, nullptr, 0); } }')
wifi_net_src = WIFI_OUT / 'WifiNet.cpp'
wifi_net_src.write_text(wifi_net_compat + wifi_net_text)

wifi_fw_obj = compile_c(wifi_fw_src, WIFI_OUT / 'WifiFirmware.o', record=BSD_RECORD,
                        extra=('-Os', '-Wno-error', '-I', str(SHENG_PACKAGE)))
wifi_net_obj = compile_cpp(wifi_net_src, WIFI_OUT / 'WifiNet.o', extra=(
    '-Os', '-Wno-error',
    '-I', str(WIFI_OUT), '-I', str(SHENG_PACKAGE), '-I', str(ETH_OUT / 'include'),
    '-I', str(ATH12K_ROOT / 'include'), '-I', str(ATH12K_ROOT / 'shim/include'),
    '-idirafter', f'{macsdk}/System/Library/Frameworks/Kernel.framework/Headers'))
wifi_pwr_obj = compile_cpp(KITS / 'Tb321fuWifiPower.cpp', WIFI_OUT / 'Tb321fuWifiPower.o',
                           extra=('-Os', '-I', str(KITS), '-I', str(SHENG_PACKAGE)))
wifi_rt_obj = compile_cpp(KITS / 'Tb321fuWifiRuntime.cpp', WIFI_OUT / 'Tb321fuWifiRuntime.o', extra=(
    '-Os', '-Wno-error',
    '-I', str(WIFI_OUT), '-I', str(KITS), '-I', str(SHENG_PACKAGE),
    '-I', str(ATH12K_ROOT / 'include'), '-I', str(ATH12K_ROOT / 'shim/include')))
wifi_objects = [wifi_fw_obj, wifi_net_obj, wifi_pwr_obj, wifi_rt_obj] + ath12k_objs
print(f'PASS: Wi-Fi: {len(wifi_objects)} objects ({len(ath12k_objs)} ath12k + 4 glue)')

# ---------------------------------------------------------------------------
# 9. Track D2: Bluetooth (QcaBluetooth WCN7850 + /dev/cu.BLTH + HCI VSC Shim)
# ---------------------------------------------------------------------------
BT_OUT = ROOT / 'build/tb321fu-bt'
BT_OUT.mkdir(parents=True, exist_ok=True)
require(all(p.is_file() for p in BT_REQUIRED),
        f'missing staged QcaBluetooth-work at {BT_WORK}')
# Ensure QBT_CHUNK >= 2064 (full-MTU A2DP ACL + GATT MTU=512 frames matching ErhaiBtHciShim::kTxBufBytes).
for _bt_f, _old, _new in (
    (BT_WORK / 'src/qbt_internal.h', '#define QBT_CHUNK 2048u', '#define QBT_CHUNK 2064u'),
    (BT_WORK / 'src/qbt_transport.c', '.spec={2048,16,16}', '.spec={2064,16,16}'),
    (BT_WORK / 'src/qbt_transport.c', 'bt_sk.spec[0]=2048;', 'bt_sk.spec[0]=2064;'),
):
    _t = _bt_f.read_text()
    if _old in _t:
        _bt_f.write_text(_t.replace(_old, _new))
bt_c_inc = (
    '-Os', '-Wno-error', '-Wno-sign-compare',
    '-I', str(BT_WORK / 'include'),
    '-I', str(BT_WORK / 'src'),
    '-I', str(BT_WORK / 'shim'),
    '-I', str(BT_WORK / 'out/linux'),
)
bt_objects = [
    compile_c(BT_WORK / 'src/qbt_core.c', BT_OUT / 'qbt_core.o', record=BSD_RECORD, extra=bt_c_inc),
    compile_c(BT_WORK / 'src/qbt_linux.c', BT_OUT / 'qbt_linux.o', record=BSD_RECORD, extra=bt_c_inc),
    compile_c(BT_WORK / 'src/qbt_tty.c', BT_OUT / 'qbt_tty.o', record=BSD_RECORD, extra=bt_c_inc),
    compile_c(BT_WORK / 'out/linux/btqca.c', BT_OUT / 'btqca.o', record=BSD_RECORD, extra=bt_c_inc),
    compile_cpp(KITS / 'Tb321fuBluetooth.cpp', BT_OUT / 'Tb321fuBluetooth.o',
                extra=('-Os', '-Wno-error', '-I', str(KITS), '-I', str(BT_WORK / 'include'), '-I', str(BT_WORK / 'src'))),
]
print(f'PASS: Bluetooth: {len(bt_objects)} objects compiled')

# ---------------------------------------------------------------------------
# 10. Track D3 & D4: ADSP + Sensors/ALS/FastRPC + Audio (2xAW88461 + AudioReach) + Battery
# ---------------------------------------------------------------------------
ADSP_OUT = ROOT / 'build/tb321fu-adsp-audio'
ADSP_OUT.mkdir(parents=True, exist_ok=True)
SENSOR_REG_DIR = DEVICE / '.cache/tb321fu-sensor-reg'
SENSOR_REG_H = SENSOR_REG_DIR / 'Tb321fuSensorsRegistryData.h'
stage_sensor_script = DEVICE / 'scripts/stage-tb321fu-sensor-reg.py'
if stage_sensor_script.is_file():
    run([sys.executable, str(stage_sensor_script), '--out', str(SENSOR_REG_H)])
require(SENSOR_REG_H.is_file(), f'missing staged sensor registry header at {SENSOR_REG_H}')

fw_reader_obj = compile_c(KITS / 'Tb321fuFwReader.c', ADSP_OUT / 'Tb321fuFwReader.o',
                          record=BSD_RECORD, extra=('-Os',))
adsp_c_inc = ('-Os', '-Wno-error', '-I', str(SHENG_PACKAGE), '-I', str(KITS), '-I', str(CAIHONG_ROOT / 'package'))
adsp_c_objs = [
    compile_c(SHENG_PACKAGE / name, ADSP_OUT / f'{Path(name).stem}.o', record=C_RECORD, extra=adsp_c_inc)
    for name in ('QcomQmp.c', 'QcomGlink.c', 'QcomSmem.c', 'QcomSmp2p.c', 'ShengGpr.c')
]
pad_ar_src = KITS / 'PadAudioReach.c' if (KITS / 'PadAudioReach.c').is_file() else (CAIHONG_ROOT / 'package/PadAudioReach.c')
pad_ar_c = ADSP_OUT / 'PadAudioReach.c'
pad_ar_c.write_text(
    pad_ar_src.read_text().replace(
        '#include "../sources/UniXNU-sheng/package/ShengGpr.h"', '#include "ShengGpr.h"'))
adsp_c_objs.append(compile_c(pad_ar_c, ADSP_OUT / 'PadAudioReach.o',
                             record=C_RECORD, extra=adsp_c_inc))
adsp_c_objs.append(compile_c(KITS / 'Tb321fuAw88461.c', ADSP_OUT / 'Tb321fuAw88461.o',
                             record=C_RECORD, extra=adsp_c_inc))

adsp_obj = compile_cpp(KITS / 'Tb321fuAdsp.cpp', ADSP_OUT / 'Tb321fuAdsp.o',
                       extra=('-Os', '-I', str(KITS), '-I', str(SHENG_PACKAGE)))
fastrpc_obj = compile_cpp(KITS / 'Tb321fuFastRpc.cpp', ADSP_OUT / 'Tb321fuFastRpc.o',
                          extra=('-Os', '-I', str(KITS), '-I', str(SHENG_PACKAGE), '-I', str(SENSOR_REG_DIR)))
sensors_obj = compile_cpp(KITS / 'Tb321fuSensors.cpp', ADSP_OUT / 'Tb321fuSensors.o',
                          extra=('-Os', '-I', str(KITS), '-I', str(SHENG_PACKAGE)))
audio_obj = compile_cpp(KITS / 'Tb321fuAudio.cpp', ADSP_OUT / 'Tb321fuAudio.o',
                        extra=('-Os', '-I', str(KITS), '-I', str(SHENG_PACKAGE), '-I', str(GENI_DIR),
                               '-I', str(CAIHONG_ROOT / 'package')))
audio_svc_raw = compile_cpp(SHENG_PACKAGE / 'ShengAudioService.cpp', ADSP_OUT / 'ShengAudioService.o',
                            extra=('-Os', '-I', str(SHENG_PACKAGE)))
audio_svc_late = late_object(audio_svc_raw, '__GLOBAL__sub_I_ShengAudioService.cpp',
                             ADSP_OUT / 'ShengAudioService.late.o')
batt_raw = compile_cpp(KITS / 'Tb321fuBattery.cpp', ADSP_OUT / 'Tb321fuBattery.o',
                       extra=('-Os', '-I', str(KITS), '-I', str(SHENG_PACKAGE)))
batt_late = late_object(batt_raw, '__GLOBAL__sub_I_Tb321fuBattery.cpp', ADSP_OUT / 'Tb321fuBattery.late.o')
adsp_audio_batt_objects = [fw_reader_obj] + adsp_c_objs + [adsp_obj, fastrpc_obj, sensors_obj, audio_obj, audio_svc_late, batt_late]
print(f'PASS: ADSP/Sensors/Audio/Battery: {len(adsp_audio_batt_objects)} objects compiled')

stage_archive = STAGE / 'libTb321fuStage3B.a'
stage_archive.unlink(missing_ok=True)
stage_objects = [
    gate1_obj, stubs_obj, diag_obj,
    geni_spi_obj, nvt_proto_obj, touch_obj, nvt_fw_obj, buttons_obj,
    geni_obj, bl_obj,
    rpmh_vote_obj, thermal_obj, thermal_lvl_late, cpufreq_obj, dpu_pwr_obj, rtc_obj, pwr_idle_obj,
    dualc_obj, dp_disp_obj, dpu_pcc_obj, cam_probe_obj,
    aes_late, aes_bind, aes_addr, aes_probe,
    hid_late, hid_bind, hid_addr, hid_probe,
    eth_late, eth_bind, eth_addr,
    usb_late, usb_bind, usb_addr,
] + iris_objects + wifi_objects + bt_objects + adsp_audio_batt_objects
run_driver_object_audit([
    disp_late, support_obj, probe_obj, gop_late, keystore_obj, keyevents_late,
    *stage_objects,
])
run(['xcrun', 'ar', 'rcs', stage_archive, *stage_objects])

# The link-time report validates every source input by content.
def rel(path):
    try:
        return str(Path(path).relative_to(ROOT))
    except ValueError:
        try:
            return str(Path(path).resolve().relative_to(ROOT.resolve()))
        except ValueError:
            return str(Path(path).name)

source_paths = display_sources + [
    ROOT / 'drivers/SoftwareAES/NativeAES.cpp', ROOT / 'drivers/SoftwareAES/OriginalAESABI.h',
    aes_probe_src, aes_path, hid_src, hid_path, eth_path, xdci_path, xhci_path,
    KITS / 'Tb321fuHidProbe27.cpp', KITS / 'Tb321fuGate1.cpp', KITS / 'Tb321fuGate1Stubs.cpp',
    KITS / 'Tb321fuDiagSysctl.cpp',
    KITS / 'PadPlatformLock.h', KITS / 'PadRpmhVote.h', rpmh_vote_src,
    KITS / 'PadThermal.h', thermal_src, thermal_lvl_src, cpufreq_src, KITS / 'Tb321fuDpuPower.h', dpu_pwr_src,
    KITS / 'Tb321fuPowerProto.h', rtc_src, pwr_idle_src,
    KITS / 'Tb321fuDualCArbiter.h', dualc_src,
    KITS / 'Tb321fuDpAltMode.h', dp_disp_src,
    KITS / 'Tb321fuDpuPcc.h', dpu_pcc_src,
    KITS / 'Tb321fuWifiRoam.h', KITS / 'Tb321fuWifiRuntime.cpp',
    KITS / 'Tb321fuIspCore.h', cam_probe_src,
    geni_spi_src, nvt_proto_src, touch_src, buttons_src, usb_src,
    KITS / 'Tb321fuBacklight.cpp', GENI_DIR / 'GeniI2c.c', GENI_DIR / 'GeniI2c.h',
    KITS / 'Tb321fuAlsHid.inc', KITS / 'Tb321fuFastRpc.cpp', KITS / 'Tb321fuSensors.cpp',
    KITS / 'Tb321fuSensorsProto.h',
]
source_paths += sorted(hid_include.rglob('*.h'))
source_paths = sorted({p for p in source_paths if Path(p).is_file()})
report = dict(
    build_id=TB321FU_BUILD_ID,
    source_sha256={rel(p): sha(p) for p in source_paths},
    generated_abi_sha256=sha(OUT / 'OriginalLegacyFramebufferABI.h'),
    kernelcache_sha256=KERNELCACHE_SHA,
    compiled_object_sha256=sha(display_obj),
    archive_sha256=sha(display_archive),
    bindings={n: hex(v) for n, v in bindings.items()},
    virtual_entries=len(slots),
    owned_entries=owned,
    inherited_native_entries=native,
    original_bindings='fixed-collection-addresses',
    original_instructions_modified=False,
)
(OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
print(f'PASS: built {stage_archive} ({len(stage_objects)} objects)')
print(f'Built the TB321FU Legacy backend on {BUILD}: {len(owned)} owned, {len(native)} native, {len(bindings)} original bindings')
