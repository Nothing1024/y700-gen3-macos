#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build TB321FU SM8650 Adreno 750v2 (0x43051401) GPU + GMU + HWSCHED + AGXAccelerator archive.

Produces build/adreno740/libAdreno740.a containing:
  1) Generic ArmSmmu4K, AdrenoPM4, AdrenoFirmware kits (with qvanise ArmSmmu4KContext.c)
  2) Generic Adreno740 core C++ modules + qvanise SM8650 adreno-nt01 overrides
  3) SM8650 GMU + HWSCHED + RPMh + CmdDB + GPUCC stack (with TB321FU staged a750 blobs
     and neutralized nt01_start_panel_services() so TB321FU LCD panel/GPIOs stay untouched)
  4) Tb321fuGpuGlue.cpp (ArmCpu owned-SPI adapters + tb321fu-adreno750 bring-up worker)
  5) Staged AGXAccelerator (NativeAdrenoAccelerator.late.o + original 21H461 IOAcceleratorES bindings)
"""
from __future__ import annotations

import hashlib
import os
import json
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "build/adreno740"
WORK = ROOT / "build/tb321fu-adreno750"
OUT.mkdir(parents=True, exist_ok=True)
WORK.mkdir(parents=True, exist_ok=True)

DEVICE_DIR = Path(os.environ.get("UNIXNU_DEVICE", str(ROOT))).resolve()
WORKSPACE_DIR = DEVICE_DIR.parent
UNIXNU_CORE = WORKSPACE_DIR / "refs/UniXNU"
QVANISE = WORKSPACE_DIR / "refs/UniXNU-qvanise/kernel"
if not (QVANISE / "gmu/clock/Nt01GmuResources.cpp").is_file():
    raise SystemExit(f"Missing qvanise reference tree at {QVANISE}")

GPU_GEN = ROOT / "kits/tb321fu/gpu_gen"
if not (GPU_GEN / "FirmwareBytes.inc").is_file():
    GPU_GEN = DEVICE_DIR / "package/gpu_gen"
if not (GPU_GEN / "FirmwareBytes.inc").is_file():
    raise SystemExit("Missing gpu_gen/FirmwareBytes.inc — run stage-tb321fu-adreno-fw.py first")

sys.path.insert(0, str(ROOT / "kits/XnuPrelink"))
from native_prelink import macho as _ordinary_macho  # noqa: E402


def macho(data: bytes) -> dict:
    # arm64e objects carry the pointer-authentication ABI flags in the CPU subtype;
    # the shared parser expects the plain ARM64 subtype word.
    if len(data) >= 12 and struct.unpack_from("<I", data, 8)[0] & 0xff == 2:
        data = data[:8] + bytes(4) + data[12:]
    return _ordinary_macho(data)


def compile_from_record(rec_path: Path, src: Path, obj: Path, extra_flags: list[str], opt: str | None = None) -> Path:
    record = json.loads(rec_path.read_text().strip().rstrip(","))
    args = record["arguments"]
    cmd: list[str] = []
    i = 0
    while i < len(args):
        v = args[i]
        if v == record["file"]:
            cmd.append(str(src))
        elif v == "-o":
            cmd += ["-o", str(obj)]
            i += 1
        elif v in ("-MF", "-MJ"):
            i += 1
        elif v == "-Xclang" and i + 1 < len(args) and args[i + 1].startswith("-W"):
            i += 1
        elif opt and re.fullmatch(r"-O[0-3szg]", v):
            cmd.append(opt)
        elif not v.startswith("-W") and v not in ("-MD", "-MP"):
            cmd.append(v)
        i += 1
    cmd += extra_flags
    res = subprocess.run(cmd, cwd=record["directory"], capture_output=True, text=True)
    if res.returncode != 0:
        err_lines = [ln for ln in res.stderr.splitlines() if "error:" in ln]
        tail = "\n".join(err_lines[:40]) + "\n---\n" + res.stderr[-2000:] if err_lines else res.stderr[-4000:]
        sys.stderr.write(f"FAILED compiling {src}:\n{tail}\n")
        raise SystemExit(1)
    return obj


def build_cpu_count(recipe: Path) -> None:
    # Keep ArmCpu itself and the reference trees intact. The device kernel
    # gets the startup count and timebase diagnostics with the native flags.
    from kernel_target import check_object
    folder=WORK/'cpu'
    folder.mkdir(parents=True,exist_ok=True)
    for name,want in (('ArmCpu.cpp','8cc7acb1cbdc20017647cd62c265d209cc0dfa1793c0b1c060fbd1acd6d12030'),
                      ('ArmCpuSleep.h','b5194745e8414caccfc801e5e925f52fca4c712872696eeaecb49374139e3830')):
        f=ROOT/'drivers/ArmCpu'/name
        if hashlib.sha256(f.read_bytes()).hexdigest()!=want:raise SystemExit('Check ArmCpu revision first')
        shutil.copy2(f,folder)
    patch=Path(os.environ['UNIXNU_DEVICE'])/'patches/xnu/tb321fu-armcpu-count.patch'
    subprocess.run(['patch','-s','-F','0','-p1','-i',str(patch)],cwd=folder,check=True)
    timing=os.environ.get('TB321FU_CPU_START_TIMING','0')
    if timing not in ('0','1'):raise SystemExit('Unknown secondary timing profile')
    if timing=='1':
        patch=patch.with_name('tb321fu-armcpu-time.patch')
        subprocess.run(['patch','-s','-F','0','-p1','-i',str(patch)],cwd=folder,check=True)
    dest=ROOT/'build/armcpu'
    flags=['-Wall','-Wextra','-Werror','-Wno-unused-parameter','-Wno-c99-designator',
           '-Wno-reorder-init-list','-Wno-deprecated-enum-enum-conversion','-Wno-unnecessary-virtual-specifier',
           '-I',str(ROOT/'.cache/xnu-work/osfmk')]
    notify=os.environ.get('TB321FU_NOTIFY_TIMING','0')
    if notify not in ('0','1'):raise SystemExit('Unknown notification timing selection')
    if notify=='1':
        if (timing!='1' or os.environ.get('TB321FU_CORE_ENTRY')!='1' or
            os.environ.get('TB321FU_CORE_QUERY')!='1' or os.environ.get('TB321FU_CAPTURE_WARM','0')!='0'):
            raise SystemExit('Notification timing needs the ordinary CPU survey')
        patch=patch.with_name('tb321fu-armcpu-notify.patch')
        subprocess.run(['patch','-s','-F','0','-p1','-i',str(patch)],cwd=folder,check=True)
        flags.append('-DTB321FU_NOTIFY_TIMING=1')
    root_clean=os.environ.get('TB321FU_CPU_ROOT_CLEAN','0')
    if root_clean not in ('0','1'):raise SystemExit('Invalid CPU startup selection')
    if root_clean=='1':
        if notify!='1' or os.environ.get('TB321FU_NOTIFY_SNAPSHOT')!='1':
            raise SystemExit('Boot data clean requires the retained CPU survey')
        extra=Path(os.environ['UNIXNU_DEVICE'])/'patches/cpu/tb321fu-armcpu-root-clean.patch'
        unit=folder/'ArmCpu.cpp'
        if (hashlib.sha256(unit.read_bytes()).hexdigest()!='e76e2ae7b6403c0130b4e66d592a0bff19bad795147318c940a738e2312156bc' or
            hashlib.sha256(extra.read_bytes()).hexdigest()!='9a86e736f552812a18ebb1a71e260edf20ab566e41b87843bd51bc67376f348a'):
            raise SystemExit('Review CPU observer and cache maintenance inputs')
        subprocess.run(['patch','-s','-F','0','-p1','-i',str(extra)],cwd=folder,check=True)
        if hashlib.sha256(unit.read_bytes()).hexdigest()!='eee078d59b156f933970beb65ee8e0b2a617847ca2e358bead56b64ae0599d5b':
            raise SystemExit('Wrong optional ArmCpu source')
        flags.extend(['-DTB321FU_NOTIFY_SNAPSHOT=1','-DTB321FU_CPU_ROOT_CLEAN=1'])
    obj=compile_from_record(recipe,folder/'ArmCpu.cpp',folder/'ArmCpu.o',flags)
    local=subprocess.check_output(['xcrun','nm','-j',str(obj)],text=True).splitlines()
    if local.count('_tb321fu_cpu_root_clean_once')!=int(root_clean):
        raise SystemExit('Unexpected ArmCpu boot data observer')
    check_object(obj.read_bytes(),'ArmCpu')
    # Publish an archive only if its public symbol set is identical.
    def exports(file):
        return set(subprocess.check_output(['xcrun','nm','-gjU',str(file)],text=True).splitlines())
    if exports(obj)!=exports(dest/'ArmCpu.o'):raise SystemExit('Unexpected ArmCpu symbol changes')
    library=folder/'libArmCpu.a'
    library.unlink(missing_ok=True)
    subprocess.run(['xcrun','ar','rcs',library,obj],check=True)
    os.replace(library,dest/library.name)


def prepare_tb321fu_gmu_overrides() -> Path:
    """Create WORK/gmu_override with TB321FU board-specific overrides:
    1) clock/Nt01Hwsched.inc: neutralize nt01_start_panel_services() (no RedMagic OLED/Hall GPIOs)
    2) manager/Nt01DdrLease.h: TB321FU cmd-db BCM units (SH1/SH0=4800000, MC0=4700000, peakVote=1780)
    3) nt01-staged-tables.h: TB321FU HFI DDR bandwidth table encoded for SH0=4.8M / MC0=4.7M
    """
    ov = WORK / "gmu_override"
    if ov.exists():
        shutil.rmtree(ov)
    ov.mkdir(parents=True)
    shutil.copytree(QVANISE / "gmu/clock", ov / "clock")
    shutil.copytree(QVANISE / "gmu/integration", ov / "integration")
    shutil.copytree(QVANISE / "gmu/manager", ov / "manager")
    shutil.copy2(QVANISE / "gmu/nt01-staged-tables.h", ov / "nt01-staged-tables.h")
    shutil.copy2(QVANISE / "gmu/gfx-route-incoming.inc", ov / "gfx-route-incoming.inc")

    # 0) Read-only Adreno SMMU handoff on TB321FU. No global control writes.
    gr = ov / "gfx-route-incoming.inc"
    if hashlib.sha256(gr.read_bytes()).hexdigest()!='ec8a3a81ff174c32859d78199ec4027d301440b751110e112e1d008a52994866':
        raise SystemExit('Review the incoming Adreno SMMU route')
    guard=Path(os.environ['UNIXNU_DEVICE'])/'patches/xnu/tb321fu-gpu-handoff.patch'
    subprocess.run(['patch','-s','-F','0','-p1','-i',str(guard)],cwd=ov,check=True)

    # 0b) Allow Nt01RpmhController on TB321FU alongside usb=1 / wifi / iris33 / adsp:
    #     TB321FU USB does not use RPMh, and Wi-Fi / Iris33 / Audio serialize on DRV2 TCS 2
    #     without touching IRQ_ENABLE (leaving DRV2 TCS 0/1 & GIC SPI 5 exclusively to GPU).
    rsc_cap = ov / "integration/RscCapabilities.inc"
    rsc_txt = rsc_cap.read_text(encoding="utf-8")
    pat_rsc = re.compile(r"bool rscLegacyConsumersOff\(\)\s*\{.*?\n\}", re.S)
    m_rsc = pat_rsc.search(rsc_txt)
    if not m_rsc:
        raise SystemExit("Could not locate rscLegacyConsumersOff() in RscCapabilities.inc")
    rsc_txt = rsc_txt[: m_rsc.start()] + "bool rscLegacyConsumersOff()\n{\n    return true;\n}" + rsc_txt[m_rsc.end() :]
    rsc_cap.write_text(rsc_txt, encoding="utf-8")

    # 0c) Align CP_PROTECT slots 0x865 and 0x872 with upstream Linux a730/a750_protect
    #     so userspace PM4 init (UniXNU/NativeMetal ib_writer.cpp) can write non-security
    #     render tuning registers RB_UNKNOWN_8E79 (0x08e79) and TPL1_DBG_ECO_CNTL1 (0x0b602)
    #     without triggering a fatal HWSCHED CP_PROTECT fault.
    gv_inc = ov / "clock/Nt01GmuGetValue.inc"
    gv_txt = gv_inc.read_text(encoding="utf-8")
    for old_prot, new_prot in (
        ("{0x865,0x08e79,0x09100,1}", "{0x865,0x08e80,0x09100,1}"),
        ("{0x872,0x0b602,0x0b607,1}", "{0x872,0x0b604,0x0b607,1}"),
    ):
        if old_prot not in gv_txt:
            raise SystemExit(f"Could not locate CP_PROTECT entry {old_prot} in Nt01GmuGetValue.inc")
        gv_txt = gv_txt.replace(old_prot, new_prot, 1)
    gv_inc.write_text(gv_txt, encoding="utf-8")

    # 1) Neutralize RedMagic OLED panel / Hall sensor service
    hw = ov / "clock/Nt01Hwsched.inc"
    txt = hw.read_text(encoding="utf-8")
    pat = re.compile(r'extern "C" void nt01_start_panel_services\(\)\s*\{.*?\n\}', re.S)
    m = pat.search(txt)
    if not m:
        raise SystemExit("Could not locate nt01_start_panel_services() in Nt01Hwsched.inc")
    txt = txt[: m.start()] + 'extern "C" void nt01_start_panel_services() {}' + txt[m.end() :]
    # Count all fault reports even if the capture ring overwrites earlier lines.
    # Optional sampling observes status at retirement without changing the SMMU.
    txt = txt.replace('namespace Nt01Hwsched {', '''
extern "C" unsigned tb321fu_vm_trace;
extern "C" void tb321fu_vm_observe(unsigned, unsigned, unsigned, uint64_t);
extern "C" void tb321fu_gpu_beat(unsigned, uint64_t, uint64_t, uint64_t);
namespace Nt01Hwsched {''', 1)
    # Keep a bounded copy of the existing CP and XO counter deltas. Do not
    # introduce another register read, change the beat or vote for a clock.
    beat = '                IOLog("NT01_GX_P b='
    if txt.count(beat)!=1:
        raise SystemExit('Missing GPU performance observation site')
    txt = txt.replace(beat,'                tb321fu_gpu_beat(beat, dtUs, dCp, dXo);\n'+beat)
    observe = '            if (badJob || int32_t(jc.retiredTs - job.ctxTs) >= 0) {'
    report = '            IOLog("NT01_GPU_SMMU_FAULT'
    if txt.count(observe) != 1 or txt.count(report) != 1:
        raise SystemExit('Missing GPU fault observation site')
    txt = txt.replace(observe, observe + '''
                if (tb321fu_vm_trace) {
                    volatile uint32_t *regs = __atomic_load_n(&::Nt01GfxOwner::irqRegs, __ATOMIC_ACQUIRE);
                    if (regs && (loadGpuClock(regs + 0x20058/4) & 0xc00001feu)) {
                        uint64_t addr = loadGpuClock(regs + 0x20060/4);
                        addr |= uint64_t(loadGpuClock(regs + 0x20064/4)) << 32;
                        tb321fu_vm_observe(job.globalFence, jc.asid, loadGpuClock(regs + 0x20024/4) >> 16, addr);
                    }
                }''')
    txt = txt.replace(report, '            tb321fu_vm_observe(0, 0, 0, far);\n' + report)
    # 1b) Adapt publishMetal() in Nt01Hwsched.inc for macOS 27.3 (IOGraphicsFamily IOAccelerator + M2AMacDiscoveryDevice)
    old_pub_metal = (
        '    kextOut = OSKextLoadKextWithIdentifier("com.apple.iokit.IOGPUFamily");\n'
        '    if (kextOut) { rcOut = kextOut; return 0u; }\n'
        '    const OSSymbol *name = OSSymbol::withCString("IOAcceleratorES");\n'
    )
    new_pub_metal = (
        '#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX\n'
        '    kextOut = OSKextLoadKextWithIdentifier("com.apple.iokit.IOGraphicsFamily");\n'
        '    if (kextOut) { rcOut = kextOut; return 0u; }\n'
        '    const OSSymbol *name = OSSymbol::withCString("IOAccelerator");\n'
        '#else\n'
        '    kextOut = OSKextLoadKextWithIdentifier("com.apple.iokit.IOGPUFamily");\n'
        '    if (kextOut) { rcOut = kextOut; return 0u; }\n'
        '    const OSSymbol *name = OSSymbol::withCString("IOAcceleratorES");\n'
        '#endif\n'
    )
    if old_pub_metal not in txt:
        raise SystemExit("Failed patching Nt01Hwsched.inc: publishMetal kext anchor not found")
    txt = txt.replace(old_pub_metal, new_pub_metal, 1)

    old_pub_props = (
        '    accelerator->setProperty("MetalPluginName", "Metal2Adreno");\n'
        '    accelerator->setProperty("NativeSandboxGrantProcess", "*");\n'
        '    accelerator->setProperty("MetalPluginClassName", "M2ADevice");\n'
    )
    new_pub_props = (
        '#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX\n'
        '    char metalSel[16] = {};\n'
        '    const char *pluginName = "NativeAdrenoMetal";\n'
        '    const char *pluginClass = "NativeAdrenoMetalDevice";\n'
        '    if (PE_parse_boot_arg_str("tb321fu-metal", metalSel, int(sizeof(metalSel)))) {\n'
        '        if (strcmp(metalSel, "m2a") == 0) {\n'
        '            pluginName = "Metal2Adreno";\n'
        '            pluginClass = "M2AMacDiscoveryDevice";\n'
        '        } else if (strcmp(metalSel, "turnip") == 0) {\n'
        '            pluginName = "AdrenoMetal";\n'
        '            pluginClass = "NativeAdrenoMetalDevice";\n'
        '        }\n'
        '    }\n'
        '    IOLog("TB321FU publishMetal: plugin=%s class=%s (tb321fu-metal=%s)\\n",\n'
        '          pluginName, pluginClass, metalSel[0] ? metalSel : "default");\n'
        '    accelerator->setProperty("MetalPluginName", pluginName);\n'
        '    accelerator->setProperty("NativeSandboxGrantProcess", "*");\n'
        '    accelerator->setProperty("MetalPluginClassName", pluginClass);\n'
        '    accelerator->setProperty("IOGLBundleName", "AppleMetalOpenGLRenderer");\n'
        '    accelerator->setProperty("IOGLESBundleName", "AppleMetalGLRenderer");\n'
        '    accelerator->setProperty("IOMatchCategory", "IOAccelerator");\n'
        '    accelerator->setProperty("model", "Qualcomm Adreno 750");\n'
        '    accelerator->setProperty("gpu-core-count", 6u, 32u);\n'
        '    {\n'
        '        static constexpr uint32_t kQualcommVendorId = 0x5143u;\n'
        '        static constexpr uint32_t kAdreno750DeviceId = 0x43051401u;\n'
        '        if (OSData *vid = OSData::withBytes(&kQualcommVendorId, sizeof(kQualcommVendorId))) {\n'
        '            accelerator->setProperty("vendor-id", vid);\n'
        '            vid->release();\n'
        '        }\n'
        '        if (OSData *did = OSData::withBytes(&kAdreno750DeviceId, sizeof(kAdreno750DeviceId))) {\n'
        '            accelerator->setProperty("device-id", did);\n'
        '            did->release();\n'
        '        }\n'
        '    }\n'
        '#else\n'
        '    accelerator->setProperty("MetalPluginName", "Metal2Adreno");\n'
        '    accelerator->setProperty("NativeSandboxGrantProcess", "*");\n'
        '    accelerator->setProperty("MetalPluginClassName", "M2ADevice");\n'
        '#endif\n'
    )
    if old_pub_props not in txt:
        raise SystemExit("Failed patching Nt01Hwsched.inc: publishMetal property anchor not found")
    txt = txt.replace(old_pub_props, new_pub_props, 1)

    # 1c) Fix 3 GPU HW context leak/poison bugs in Nt01Hwsched.inc:
    #     - Deterministic 1:1 ctxqGmuVa per slot (eliminates 256-open VA wraparound collision)
    #     - Unregister GMU context (0x381u) if 0x780u succeeded and 0xa86u failed
    #     - In opForgetVm(), retry 0x381u with retiredTs if nextTs rejected; never clear active=false
    #       if ctxqMem is still backed (prevents kIOReturnBusy slot poisoning in ensureCtx())
    old_va = '    c.ctxqGmuVa = kCtxqGmuBase + ((gNextCtxqPage++) & 0xffu) * 4096u;'
    new_va = '    c.ctxqGmuVa = kCtxqGmuBase + freeSlot * 4096u;'
    if old_va not in txt:
        raise SystemExit("Failed patching Nt01Hwsched.inc: ctxqGmuVa anchor not found")
    txt = txt.replace(old_va, new_va, 1)

    old_fail = (
        '    if (!regOk || !ptrOk) {\n'
        '        ++gTotalErrs;\n'
        '        IOLog("NT01_HW_CTX_FAIL slot=%u id=%u asid=%u ok=%u/%u err=0x%x/0x%x st=%u/%u\\n",\n'
        '              freeSlot, c.ctxId, c.asid, unsigned(regOk), unsigned(ptrOk), regErr, ptrErr, regSt, ptrSt);\n'
        '        (void)Nt01GmuMapping::vm.unmap(c.ctxqHandle); c.ctxqHandle = 0;\n'
        '        (void)c.ctxqMem.release();\n'
        '        return kIOReturnIOError;\n'
        '    }'
    )
    new_fail = (
        '    if (!regOk || !ptrOk) {\n'
        '        ++gTotalErrs;\n'
        '        if (regOk && !ptrOk) {\n'
        '            const uint32_t cleanCtx[3] = { 0x381u, c.ctxId, 0u };\n'
        '            uint32_t cErr = 0u, cSt = 0u;\n'
        '            (void)sendHfiCmdLocked(cleanCtx, 3u, cErr, cSt);\n'
        '        }\n'
        '        IOLog("NT01_HW_CTX_FAIL slot=%u id=%u asid=%u ok=%u/%u err=0x%x/0x%x st=%u/%u\\n",\n'
        '              freeSlot, c.ctxId, c.asid, unsigned(regOk), unsigned(ptrOk), regErr, ptrErr, regSt, ptrSt);\n'
        '        (void)Nt01GmuMapping::vm.unmap(c.ctxqHandle); c.ctxqHandle = 0;\n'
        '        (void)c.ctxqMem.release();\n'
        '        return kIOReturnIOError;\n'
        '    }'
    )
    if old_fail not in txt:
        raise SystemExit("Failed patching Nt01Hwsched.inc: NT01_HW_CTX_FAIL anchor not found")
    txt = txt.replace(old_fail, new_fail, 1)

    old_unreg = (
        '        const uint32_t unregCtx[3] = { 0x381u, c.ctxId, c.nextTs };\n'
        '        uint32_t unregErr = 0u, unregSt = 0u;\n'
        '        const bool unregOk = sendHfiCmdLocked(unregCtx, 3u, unregErr, unregSt);\n'
        '        IOLog("NT01_HW_CTX_UNREG slot=%u id=%u ts=%u ok=%u err=0x%x st=%u\\n",\n'
        '              s, c.ctxId, c.nextTs, unregOk ? 1u : 0u, unregErr, unregSt);\n'
        '        if (c.ctxqMem.descriptor() && !c.ctxqMem.acquireDeviceWrites(0, 4096u)) {\n'
        '            auto *cq = reinterpret_cast<volatile uint32_t *>(c.ctxqMem.descriptor()->getBytesNoCopy());\n'
        '            if (cq) {\n'
        '                cq[6] = cq[5];\n'
        '                __asm__ volatile("dsb sy" ::: "memory");\n'
        '                (void)c.ctxqMem.publishForDevice(0, 4096u, true);\n'
        '            }\n'
        '        }\n'
        '        if (unregOk) {\n'
        '            if (c.ctxqHandle) { (void)Nt01GmuMapping::vm.unmap(c.ctxqHandle); c.ctxqHandle = 0; }\n'
        '            if (c.ctxqMem.backed()) (void)c.ctxqMem.release();\n'
        '        } else {\n'
        '            c.ctxqHandle = 0;\n'
        '        }\n'
        '        __atomic_fetch_and(&gActiveCtxMask, ~(1ULL << s), __ATOMIC_RELEASE);\n'
        '        c.ctxqHdr = nullptr; c.ctxqWr = 0; c.ctxqCachedRd = 0;\n'
        '        c.vm = nullptr; c.active = false;'
    )
    new_unreg = (
        '        uint32_t unregTs = c.nextTs;\n'
        '        const uint32_t unregCtx[3] = { 0x381u, c.ctxId, unregTs };\n'
        '        uint32_t unregErr = 0u, unregSt = 0u;\n'
        '        bool unregOk = sendHfiCmdLocked(unregCtx, 3u, unregErr, unregSt);\n'
        '        if (!unregOk) {\n'
        '            const uint32_t retTs = __atomic_load_n(&c.retiredTs, __ATOMIC_ACQUIRE);\n'
        '            if (retTs != unregTs) {\n'
        '                unregTs = retTs;\n'
        '                const uint32_t retryCtx[3] = { 0x381u, c.ctxId, unregTs };\n'
        '                unregOk = sendHfiCmdLocked(retryCtx, 3u, unregErr, unregSt);\n'
        '            }\n'
        '        }\n'
        '        IOLog("NT01_HW_CTX_UNREG slot=%u id=%u ts=%u ok=%u err=0x%x st=%u\\n",\n'
        '              s, c.ctxId, unregTs, unregOk ? 1u : 0u, unregErr, unregSt);\n'
        '        if (c.ctxqMem.descriptor() && !c.ctxqMem.acquireDeviceWrites(0, 4096u)) {\n'
        '            auto *cq = reinterpret_cast<volatile uint32_t *>(c.ctxqMem.descriptor()->getBytesNoCopy());\n'
        '            if (cq) {\n'
        '                cq[6] = cq[5];\n'
        '                __asm__ volatile("dsb sy" ::: "memory");\n'
        '                (void)c.ctxqMem.publishForDevice(0, 4096u, true);\n'
        '            }\n'
        '        }\n'
        '        __atomic_fetch_and(&gActiveCtxMask, ~(1ULL << s), __ATOMIC_RELEASE);\n'
        '        c.ctxqHdr = nullptr; c.ctxqWr = 0; c.ctxqCachedRd = 0; c.vm = nullptr;\n'
        '        if (unregOk) {\n'
        '            if (c.ctxqHandle) { (void)Nt01GmuMapping::vm.unmap(c.ctxqHandle); c.ctxqHandle = 0; }\n'
        '            if (c.ctxqMem.backed()) (void)c.ctxqMem.release();\n'
        '            c.active = false;\n'
        '        } else {\n'
        '            /* Keep slot marked active+bad (vm=nullptr) so ensureCtx() never reuses backed ctxqMem */\n'
        '            c.bad = true;\n'
        '        }'
    )
    if old_unreg not in txt:
        raise SystemExit("Failed patching Nt01Hwsched.inc: opForgetVm unreg anchor not found")
    txt = txt.replace(old_unreg, new_unreg, 1)

    # 1d) Dynamic thermal-aware Adreno 750v2 GPU DCVS + continuous-load drain + unblock 30ms heavyCtx cap:
    #     - Inject gThermalDrain pause at top of opSubmit() (before gHwLock) so HFI 0x41eu thermal down-step
    #       always drains in-flight jobs to 0 within <=50ms even under 100% continuous Metal load.
    #     - Default gpuBgHeavyIntervalUs() to 0u (removes artificial 30ms/33.3 FPS & 120ms/8.3 FPS rate cap);
    #       allow up to 3 in-flight bg jobs when WindowServer is idle (keep 1-deep priority during UI bursts).
    dcvs_externs = (
        'extern "C" {\n'
        'volatile uint32_t nt01_gpu_published = 0u;\n'
        'extern volatile int32_t tb321fu_thermal_now[8] __attribute__((weak_import));\n'
        'extern volatile int32_t tb321fu_battery_temp_mc __attribute__((weak_import));\n'
        'extern volatile uint32_t tb321fu_lpm_enabled __attribute__((weak_import));\n'
        'extern volatile uint32_t tb321fu_thermal_crit_active __attribute__((weak_import));\n'
        'void tb321fu_thermal_sample(void) __attribute__((weak_import));\n'
        'typedef size_t (*tb321fu_dcvs_perf_reporter_t)(char *, size_t);\n'
        'void tb321fu_register_perf_reporter(tb321fu_dcvs_perf_reporter_t) __attribute__((weak_import));\n'
        'bool nt01_hwsched_irq_active(void);\n'
        'void native_adreno_hwsched_status_update(uint32_t submitted, uint32_t retired, uint32_t fault_epoch, bool irq_retire, bool poisoned);\n'
        'void tb321fu_gpu_input_boost(void);\n'
        '}\n'
        'static volatile uint64_t gGpuInputBoostUntilUs = 0ULL;\n'
        'static volatile uint64_t gGpuInputLastWakeUs = 0ULL;\n'
        'static volatile uint32_t gGpuInputBoosts = 0u;\n'
        'static volatile uint32_t gGpuDcvsWakePending = 0u;\n'
        'static volatile uint32_t gGpuDcvsWakeEvent = 0u;\n'
        'static volatile uint32_t gGpuDcvsCurLvlMirror = 12u;\n'
        'static volatile uint32_t gGpuDcvsBoostFloor = 5u;\n'
        'static volatile uint32_t gGpuDcvsIfpcCollapsed = 0u;\n'
        'extern "C" void tb321fu_gpu_input_boost(void) {\n'
        '    const uint64_t nowUs = (boardTicks() * 1000ULL) / 19200ULL;\n'
        '    __atomic_store_n(&gGpuInputBoostUntilUs, nowUs + 600000ULL, __ATOMIC_RELEASE);\n'
        '    __atomic_fetch_add(&gGpuInputBoosts, 1u, __ATOMIC_RELAXED);\n'
        '    const uint32_t cur = __atomic_load_n(&gGpuDcvsCurLvlMirror, __ATOMIC_RELAXED);\n'
        '    const uint32_t floorLvl = __atomic_load_n(&gGpuDcvsBoostFloor, __ATOMIC_RELAXED);\n'
        '    const uint32_t collapsed = __atomic_load_n(&gGpuDcvsIfpcCollapsed, __ATOMIC_RELAXED);\n'
        '    if (cur < floorLvl || collapsed != 0u) {\n'
        '        const uint64_t prevWake = __atomic_load_n(&gGpuInputLastWakeUs, __ATOMIC_RELAXED);\n'
        '        if (nowUs >= prevWake + 50000ULL) {\n'
        '            __atomic_store_n(&gGpuInputLastWakeUs, nowUs, __ATOMIC_RELAXED);\n'
        '            __atomic_store_n(&gGpuDcvsWakePending, 1u, __ATOMIC_RELEASE);\n'
        '            thread_wakeup((event_t)&gGpuDcvsWakeEvent);\n'
        '        }\n'
        '    }\n'
        '}\n'
    )
    txt = dcvs_externs + txt

    old_active_jobs = 'static volatile uint32_t gActiveJobs = 0;'
    new_active_jobs = (
        'static volatile uint32_t gActiveJobs = 0;\n'
        'static volatile uint32_t gHwFaultEpoch = 0;\n'
        'static inline void publishHwStatus() {\n'
        '    native_adreno_hwsched_status_update(\n'
        '        __atomic_load_n(&gLastSubmitted, __ATOMIC_ACQUIRE),\n'
        '        __atomic_load_n(&gLastRetired, __ATOMIC_ACQUIRE),\n'
        '        __atomic_load_n(&gHwFaultEpoch, __ATOMIC_ACQUIRE),\n'
        '        nt01_hwsched_irq_active(),\n'
        '        false);\n'
        '}\n'
        'static volatile uint32_t gThermalDrain = 0;\n'
        'static volatile uint32_t gGpuSubmitSeq = 0;\n'
        'static volatile uint32_t gGpuIfpcReady = 0;\n'
        'static volatile uint32_t gGpuIfpcActive = 0;\n'
        'static volatile uint32_t gGpuIfpcPaused = 0;\n'
        'static volatile uint32_t gGpuAcdState = 0;\n'
        'static volatile uint32_t gGpuAcdStage = 0;\n'
        'static IOSimpleLock *gGxKeepaliveLock = nullptr;\n'
        'static uint32_t gGxKeepaliveRefs = 0;\n'
        'static inline IOSimpleLock *ensureGxKeepaliveLock() {\n'
        '    IOSimpleLock *lk = __atomic_load_n(&gGxKeepaliveLock, __ATOMIC_ACQUIRE);\n'
        '    if (!lk) {\n'
        '        IOSimpleLock *fresh = IOSimpleLockAlloc();\n'
        '        if (fresh) {\n'
        '            IOSimpleLock *empty = nullptr;\n'
        '            if (!__atomic_compare_exchange_n(&gGxKeepaliveLock, &empty, fresh, false, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {\n'
        '                IOSimpleLockFree(fresh);\n'
        '                lk = empty;\n'
        '            } else {\n'
        '                lk = fresh;\n'
        '            }\n'
        '        }\n'
        '    }\n'
        '    return lk;\n'
        '}\n'
        'static inline bool gxPoweredOn() {\n'
        '    return gIo.core && ((loadGpuClock(gIo.core + 0xd0) & 3u) == 0u);\n'
        '}\n'
        'static inline bool gxKeepaliveAcquire(bool requireAwake) {\n'
        '    if (!gIo.core) return false;\n'
        '    if (!__atomic_load_n(&gGpuIfpcActive, __ATOMIC_ACQUIRE)) return true;\n'
        '    IOSimpleLock *lk = ensureGxKeepaliveLock();\n'
        '    if (!lk) return false;\n'
        '    IOInterruptState st = IOSimpleLockLockDisableInterrupt(lk);\n'
        '    const bool wasZero = (gGxKeepaliveRefs == 0u);\n'
        '    if (wasZero) {\n'
        '        write(gIo.core + 0xc3, 1u);\n'
        '        __asm__ volatile("dsb sy" ::: "memory");\n'
        '    }\n'
        '    if (requireAwake && (loadGpuClock(gIo.core + 0xd0) & 3u) != 0u) {\n'
        '        if (wasZero) {\n'
        '            write(gIo.core + 0xc3, 0u);\n'
        '            __asm__ volatile("dsb sy" ::: "memory");\n'
        '        }\n'
        '        IOSimpleLockUnlockEnableInterrupt(lk, st);\n'
        '        return false;\n'
        '    }\n'
        '    ++gGxKeepaliveRefs;\n'
        '    IOSimpleLockUnlockEnableInterrupt(lk, st);\n'
        '    return true;\n'
        '}\n'
        'static inline void gxKeepaliveRelease() {\n'
        '    if (!gIo.core || !__atomic_load_n(&gGpuIfpcActive, __ATOMIC_ACQUIRE)) return;\n'
        '    IOSimpleLock *lk = __atomic_load_n(&gGxKeepaliveLock, __ATOMIC_ACQUIRE);\n'
        '    if (!lk) return;\n'
        '    IOInterruptState st = IOSimpleLockLockDisableInterrupt(lk);\n'
        '    if (gGxKeepaliveRefs > 0u && --gGxKeepaliveRefs == 0u) {\n'
        '        __asm__ volatile("dsb sy" ::: "memory");\n'
        '        write(gIo.core + 0xc3, 0u);\n'
        '        __asm__ volatile("dsb sy" ::: "memory");\n'
        '    }\n'
        '    IOSimpleLockUnlockEnableInterrupt(lk, st);\n'
        '}\n'
        'static inline bool gxKeepaliveBegin() { return gxKeepaliveAcquire(true); }\n'
        'static inline void gxKeepaliveEnd() { gxKeepaliveRelease(); }'
    )
    if old_active_jobs not in txt:
        raise SystemExit("Failed patching Nt01Hwsched.inc: gActiveJobs anchor not found")
    txt = txt.replace(old_active_jobs, new_active_jobs, 1)

    # 1d-pre) Drain HFI DBGQ (queue id=2 at w+30) + set drop_packets (dbg[6]=1) and skip seq=0
    #         in sendHfiCmdLocked so GMU's 1024-dword debug queue never fills up after ~160-175
    #         0x41e votes and deadlocks GMU with NT01_HW_HFI_FAIL st=6 irq0=0x5.
    old_drain_msg = (
        '    auto msg = w + 18;\n'
        '    volatile uint32_t *mr = w + 848 / 4 + 1024;\n'
        '    unsigned rd = msg[10], wr = msg[11];'
    )
    new_drain_msg = (
        '    auto dbg = w + 30;\n'
        '    if (dbg[0] == 1u && dbg[3] == 1024u) {\n'
        '        if (dbg[6] == 0u) dbg[6] = 1u;\n'
        '        const unsigned drd = dbg[10], dwr = dbg[11];\n'
        '        if (drd != dwr && !((drd | dwr) & 3u) && drd < 1024u && dwr < 1024u) {\n'
        '            dbg[10] = dwr;\n'
        '            __asm__ volatile("dmb oshst" ::: "memory");\n'
        '            (void)mem->publishForDevice(0, 4096, true);\n'
        '        }\n'
        '    }\n'
        '    auto msg = w + 18;\n'
        '    volatile uint32_t *mr = w + 848 / 4 + 1024;\n'
        '    unsigned rd = msg[10], wr = msg[11];'
    )
    if old_drain_msg not in txt:
        raise SystemExit("Failed patching Nt01Hwsched.inc: drainHfiMsgqQuiet msg anchor not found")
    txt = txt.replace(old_drain_msg, new_drain_msg, 1)

    old_hfi_seq = '    const uint32_t seq = (gSeq++) & 0xfffu;'
    new_hfi_seq = '    uint32_t seq = (gSeq++) & 0xfffu; if (seq == 0u) seq = (gSeq++) & 0xfffu;'
    if old_hfi_seq not in txt:
        raise SystemExit("Failed patching Nt01Hwsched.inc: sendHfiCmdLocked gSeq anchor not found")
    txt = txt.replace(old_hfi_seq, new_hfi_seq, 1)

    old_heavy_int = '        unsigned v = 30000u; // 30Hz heavy-bg pacing (25ms < 30ms < 33.33ms -> pure 30.0 FPS)'
    new_heavy_int = '        unsigned v = 0u; // Uncapped by default; override via nt01-bg-heavy-interval-us=<us>'
    if old_heavy_int not in txt:
        raise SystemExit("Failed patching Nt01Hwsched.inc: gpuBgHeavyIntervalUs anchor not found")
    txt = txt.replace(old_heavy_int, new_heavy_int, 1)

    old_bg_busy = (
        '    const bool srvBusy = (__atomic_load_n(&gServerInFlight, __ATOMIC_ACQUIRE) > 0u);\n'
        '    const bool bgBusy = (__atomic_load_n(&gBgInFlight, __ATOMIC_ACQUIRE) >= 1u);'
    )
    new_bg_busy = (
        '    const bool srvBusy = (__atomic_load_n(&gServerInFlight, __ATOMIC_ACQUIRE) > 0u);\n'
        '    const uint32_t bgInFlight = __atomic_load_n(&gBgInFlight, __ATOMIC_ACQUIRE);'
    )
    if old_bg_busy not in txt:
        raise SystemExit("Failed patching Nt01Hwsched.inc: bgBusy anchor not found")
    txt = txt.replace(old_bg_busy, new_bg_busy, 1)

    old_bg_ret = '        return (srvBusy || bgBusy) ? 1u : 0u;'
    new_bg_ret = '        return (srvBusy || bgInFlight >= (serverBurst ? 1u : 3u)) ? 1u : 0u;'
    if old_bg_ret not in txt:
        raise SystemExit("Failed patching Nt01Hwsched.inc: bgBusy return anchor not found")
    txt = txt.replace(old_bg_ret, new_bg_ret, 1)

    old_bg_hold = '        if ((srvBusy || bgBusy) && waitUs < 1000u) waitUs = 1000u;'
    new_bg_hold = '        if ((srvBusy || bgInFlight >= 1u) && waitUs < 1000u) waitUs = 1000u;'
    if old_bg_hold not in txt:
        raise SystemExit("Failed patching Nt01Hwsched.inc: bgBusy hold anchor not found")
    txt = txt.replace(old_bg_hold, new_bg_hold, 1)

    old_bg_tail = '    if (srvBusy || bgBusy) {'
    new_bg_tail = '    if (srvBusy || bgInFlight >= 1u) {'
    if old_bg_tail not in txt:
        raise SystemExit("Failed patching Nt01Hwsched.inc: bgBusy tail anchor not found")
    txt = txt.replace(old_bg_tail, new_bg_tail, 1)

    old_sub_lock = '    HwLockGuard guard(gHwLock);\n    const uint64_t subT0 = clockNowUs(nullptr);'
    new_sub_lock = (
        '    if (__atomic_load_n(&gThermalDrain, __ATOMIC_ACQUIRE) != 0u) {\n'
        '        for (unsigned dw = 0u; dw < 60u && __atomic_load_n(&gThermalDrain, __ATOMIC_ACQUIRE) != 0u; ++dw) {\n'
        '            IOSleep(1);\n'
        '        }\n'
        '    }\n'
        '    HwLockGuard guard(gHwLock);\n'
        '    __atomic_fetch_add(&gGpuSubmitSeq, 1u, __ATOMIC_RELAXED);\n'
        '    const uint64_t subT0 = clockNowUs(nullptr);'
    )
    if old_sub_lock not in txt:
        raise SystemExit("Failed patching Nt01Hwsched.inc: opSubmit HwLockGuard anchor not found")
    txt = txt.replace(old_sub_lock, new_sub_lock, 1)

    old_irq_anchor = (
        '        IOLog("NT01_HW_IRQ_INIT en=%u ok=%u mask=0x%x\\n",\n'
        '              gpuIrq, unsigned(irqOk),\n'
        '              Nt01Hwsched::gIo.core ? loadGpuClock(Nt01Hwsched::gIo.core + 0x193) : 0xffffffffu);\n'
        '    }'
    )
    gpu_dcvs_block = (
        old_irq_anchor + '\n'
        '    __atomic_store_n(&nt01_gpu_published, 1u, __ATOMIC_RELEASE);\n\n'
        '    // Dynamic thermal-aware Adreno 750v2 GPU DCVS thread (nt01-gpu-dcvs=1)\n'
        '    {\n'
        '        unsigned dcvsEn = 0u;\n'
        '        PE_parse_boot_argn("nt01-gpu-dcvs", &dcvsEn, sizeof(dcvsEn));\n'
        '        if (dcvsEn != 0u) {\n'
        '            struct TbGpuDcvs {\n'
        '                struct State {\n'
        '                    volatile uint32_t curLvl, curBw, capLvl, busyPct, votes, failVotes, thermSteps, drainWaits;\n'
        '                    volatile uint32_t lpmActive;\n'
        '                    volatile int32_t lastTempMc, lastBattMc;\n'
        '                };\n'
        '                static State &st() { static State s{}; return s; }\n'
        '                static uint32_t mhzOf(uint32_t l) {\n'
        '                    static constexpr uint32_t kMhz[13] = {0,231,310,366,422,500,578,629,680,720,770,834,903};\n'
        '                    return l <= 12u ? kMhz[l] : 0u;\n'
        '                }\n'
        '                static uint32_t bwOf(uint32_t l) {\n'
        '                    static constexpr uint32_t kBw[13] = {0,1,2,3,4,5,6,7,7,8,8,9,9};\n'
        '                    return l <= 12u ? kBw[l] : 1u;\n'
        '                }\n'
        '                static size_t report(char *buf, size_t cap) {\n'
        '                    if (!buf || cap < 128u) return 0u;\n'
        '                    auto &s = st();\n'
        '                    const uint32_t l = __atomic_load_n(&s.curLvl, __ATOMIC_RELAXED);\n'
        '                    const uint32_t c = __atomic_load_n(&s.capLvl, __ATOMIC_RELAXED);\n'
        '                    const int32_t t = __atomic_load_n(&s.lastTempMc, __ATOMIC_RELAXED);\n'
        '                    const int32_t bt = __atomic_load_n(&s.lastBattMc, __ATOMIC_RELAXED);\n'
        '                    const uint32_t ifpcCnt = Nt01Hwsched::gIo.core ? loadGpuClock(Nt01Hwsched::gIo.core + 0x4c) : 0u;\n'
        '                    const uint32_t gxOff = Nt01Hwsched::gIo.core ? (loadGpuClock(Nt01Hwsched::gIo.core + 0xd0) & 3u) : 0u;\n'
        '                    int n = snprintf(buf, cap,\n'
        '                        "TB321FU gpu-dcvs: lvl=%u(%uMHz) bw=%u cap=%u(%uMHz) busy=%u%% gpu_t=%d.%dC batt_t=%d.%dC lpm=%u votes=%u fail=%u tsteps=%u drains=%u ifpc=%u(%u,gx=%u,p=%u,fe=%u) acd=%u/%u iboost=%u\\n"\n'
        '                        "TB321FU gpu-live: sub=%u ret=%u to=%u err=%u\\n",\n'
        '                        l, mhzOf(l), __atomic_load_n(&s.curBw, __ATOMIC_RELAXED),\n'
        '                        c, mhzOf(c), __atomic_load_n(&s.busyPct, __ATOMIC_RELAXED),\n'
        '                        t / 1000, (t >= 0 ? (t % 1000) : ((-t) % 1000)) / 100,\n'
        '                        bt / 1000, (bt >= 0 ? (bt % 1000) : ((-bt) % 1000)) / 100,\n'
        '                        __atomic_load_n(&s.lpmActive, __ATOMIC_RELAXED),\n'
        '                        __atomic_load_n(&s.votes, __ATOMIC_RELAXED),\n'
        '                        __atomic_load_n(&s.failVotes, __ATOMIC_RELAXED),\n'
        '                        __atomic_load_n(&s.thermSteps, __ATOMIC_RELAXED),\n'
        '                        __atomic_load_n(&s.drainWaits, __ATOMIC_RELAXED),\n'
        '                        __atomic_load_n(&Nt01Hwsched::gGpuIfpcActive, __ATOMIC_RELAXED),\n'
        '                        ifpcCnt, gxOff,\n'
        '                        __atomic_load_n(&Nt01Hwsched::gGpuIfpcPaused, __ATOMIC_RELAXED),\n'
        '                        __atomic_load_n(&gGmuAoFenceErrs, __ATOMIC_RELAXED),\n'
        '                        __atomic_load_n(&Nt01Hwsched::gGpuAcdState, __ATOMIC_RELAXED),\n'
        '                        __atomic_load_n(&Nt01Hwsched::gGpuAcdStage, __ATOMIC_RELAXED),\n'
        '                        __atomic_load_n(&gGpuInputBoosts, __ATOMIC_RELAXED),\n'
        '                        __atomic_load_n(&Nt01Hwsched::gTotalSubmits, __ATOMIC_RELAXED),\n'
        '                        __atomic_load_n(&Nt01Hwsched::gTotalRetires, __ATOMIC_RELAXED),\n'
        '                        __atomic_load_n(&Nt01Hwsched::gTotalTimeouts, __ATOMIC_RELAXED),\n'
        '                        __atomic_load_n(&Nt01Hwsched::gTotalErrs, __ATOMIC_RELAXED));\n'
        '                    return (n > 0) ? (size_t(n) < cap ? size_t(n) : cap - 1u) : 0u;\n'
        '                }\n'
        '                static void worker(void *, wait_result_t) {\n'
        '                    auto &s = st();\n'
        '                    unsigned maxLvl = 12u;\n'
        '                    PE_parse_boot_argn("nt01-gx-lvl", &maxLvl, sizeof(maxLvl));\n'
        '                    if (maxLvl < 1u) maxLvl = 1u;\n'
        '                    if (maxLvl > 12u) maxLvl = 12u;\n'
        '                    uint32_t level = maxLvl;\n'
        '                    uint32_t tCap = maxLvl;\n'
        '                    __atomic_store_n(&s.curLvl, level, __ATOMIC_RELAXED);\n'
        '                    __atomic_store_n(&gGpuDcvsCurLvlMirror, level, __ATOMIC_RELAXED);\n'
        '                    __atomic_store_n(&s.curBw, bwOf(level), __ATOMIC_RELAXED);\n'
        '                    __atomic_store_n(&s.capLvl, tCap, __ATOMIC_RELAXED);\n'
        '                    uint64_t prevXo = 0ULL, prevUs = 0ULL;\n'
        '                    uint32_t lastSubmitSeq = __atomic_load_n(&Nt01Hwsched::gGpuSubmitSeq, __ATOMIC_RELAXED);\n'
        '                    unsigned hot99Ms = 0u, hot95Ms = 0u, hot88Ms = 0u, coolMs = 0u, idleMs = 0u;\n'
        '                    unsigned downCooldownMs = 0u, upCooldownMs = 0u, consecFail = 0u;\n'
        '                    bool autoIfpcPause = false;\n'
        '                    unsigned ifpcIdleMs = 0u;\n'
        '                    for (;;) {\n'
        '                        const unsigned pollMs = (autoIfpcPause || level <= 5u) ? 200u : 250u;\n'
        '                        const uint64_t sleepStartUs = Nt01Hwsched::clockNowUs(nullptr);\n'
        '                        if (!__atomic_exchange_n(&gGpuDcvsWakePending, 0u, __ATOMIC_ACQ_REL)) {\n'
        '                            assert_wait_timeout((event_t)&gGpuDcvsWakeEvent, THREAD_UNINT, pollMs, 1000u * NSEC_PER_USEC);\n'
        '                            if (__atomic_exchange_n(&gGpuDcvsWakePending, 0u, __ATOMIC_ACQ_REL)) {\n'
        '                                clear_wait(current_thread(), THREAD_AWAKENED);\n'
        '                            } else {\n'
        '                                (void)thread_block(THREAD_CONTINUE_NULL);\n'
        '                                __atomic_store_n(&gGpuDcvsWakePending, 0u, __ATOMIC_RELAXED);\n'
        '                            }\n'
        '                        }\n'
        '                        const uint64_t wokeUs = Nt01Hwsched::clockNowUs(nullptr);\n'
        '                        const unsigned elapsedMs = (wokeUs > sleepStartUs) ? static_cast<unsigned>((wokeUs - sleepStartUs) / 1000ULL) : 1u;\n'
        '                        const unsigned stepMs = elapsedMs > pollMs ? pollMs : (elapsedMs ? elapsedMs : 1u);\n'
        '                        if (downCooldownMs >= stepMs) downCooldownMs -= stepMs; else downCooldownMs = 0u;\n'
        '                        if (upCooldownMs >= stepMs) upCooldownMs -= stepMs; else upCooldownMs = 0u;\n'
        '                        if (!Nt01Hwsched::gIo.core || !Nt01Hwsched::gHwLock || !activeHfiQueue) continue;\n'
        '                        const uint64_t nowUs = Nt01Hwsched::clockNowUs(nullptr);\n'
        '                        const uint64_t xo = (uint64_t(loadGpuClock(Nt01Hwsched::gIo.core + 0x45)) << 32) |\n'
        '                                            loadGpuClock(Nt01Hwsched::gIo.core + 0x44);\n'
        '                        uint32_t pct = 0u;\n'
        '                        if (prevUs && nowUs > prevUs) {\n'
        '                            const uint64_t dtUs = nowUs - prevUs;\n'
        '                            const uint64_t dXo = (xo >= prevXo) ? (xo - prevXo) : 0ULL;\n'
        '                            const uint64_t xoMax = (dtUs * 192ULL) / 10ULL;\n'
        '                            pct = xoMax ? static_cast<uint32_t>((dXo * 100ULL) / xoMax) : 0u;\n'
        '                            if (pct > 100u) pct = 100u;\n'
        '                        }\n'
        '                        prevXo = xo; prevUs = nowUs;\n'
        '                        __atomic_store_n(&s.busyPct, pct, __ATOMIC_RELAXED);\n'
        '                        int32_t gpuMc = 0;\n'
        '                        if (&tb321fu_thermal_now) {\n'
        '                            gpuMc = __atomic_load_n(&tb321fu_thermal_now[5], __ATOMIC_RELAXED);\n'
        '                            if (gpuMc >= 82000 && &tb321fu_thermal_sample) {\n'
        '                                tb321fu_thermal_sample();\n'
        '                                gpuMc = __atomic_load_n(&tb321fu_thermal_now[5], __ATOMIC_RELAXED);\n'
        '                            }\n'
        '                            __atomic_store_n(&s.lastTempMc, gpuMc, __ATOMIC_RELAXED);\n'
        '                        }\n'
        '                        int32_t battMc = 0;\n'
        '                        if (&tb321fu_battery_temp_mc) {\n'
        '                            battMc = __atomic_load_n(&tb321fu_battery_temp_mc, __ATOMIC_RELAXED);\n'
        '                            __atomic_store_n(&s.lastBattMc, battMc, __ATOMIC_RELAXED);\n'
        '                        }\n'
        '                        const uint32_t lpm = (&tb321fu_lpm_enabled) ? __atomic_load_n(&tb321fu_lpm_enabled, __ATOMIC_RELAXED) : 0u;\n'
        '                        const uint32_t crit = (&tb321fu_thermal_crit_active) ? __atomic_load_n(&tb321fu_thermal_crit_active, __ATOMIC_RELAXED) : 0u;\n'
        '                        __atomic_store_n(&s.lpmActive, lpm ? 1u : 0u, __ATOMIC_RELAXED);\n'
        '                        // Per-band debounced thermal guard + mid-band recovery (fixes shared hotMs flicker bug):\n'
        '                        //   crit or >=105C -> immediate lvl 1 (231MHz);\n'
        '                        //   >=99C (1.0s) -> step down to lvl 2 (310MHz);\n'
        '                        //   >=95C (1.5s) -> step down to lvl 3 (366MHz, avoids GMU HW stutter at lvl 4);\n'
        '                        //   >=88C (2.0s) -> step down to lvl 8 (680MHz);\n'
        '                        //   <=80C (2.0s) -> recover to maxLvl; <=85C -> lvl 9; <=91C -> lvl 6.\n'
        '                        if (crit != 0u || (gpuMc >= 105000 && gpuMc < 150000)) {\n'
        '                            if (tCap > 1u) { tCap = 1u; __atomic_fetch_add(&s.thermSteps, 1u, __ATOMIC_RELAXED); }\n'
        '                            hot99Ms = hot95Ms = hot88Ms = coolMs = 0u;\n'
        '                        } else if (gpuMc >= 99000 && gpuMc < 150000) {\n'
        '                            hot99Ms += stepMs; hot95Ms = hot88Ms = coolMs = 0u;\n'
        '                            if (hot99Ms >= 1000u && tCap > 2u) {\n'
        '                                tCap = (tCap > 5u) ? (tCap - 3u) : 2u; hot99Ms = 0u;\n'
        '                                __atomic_fetch_add(&s.thermSteps, 1u, __ATOMIC_RELAXED);\n'
        '                            }\n'
        '                        } else if (gpuMc >= 95000 && gpuMc < 150000) {\n'
        '                            hot95Ms += stepMs; hot99Ms = hot88Ms = coolMs = 0u;\n'
        '                            if (hot95Ms >= 1500u && tCap > 3u) {\n'
        '                                tCap = (tCap > 5u) ? (tCap - 2u) : 3u; hot95Ms = 0u;\n'
        '                                __atomic_fetch_add(&s.thermSteps, 1u, __ATOMIC_RELAXED);\n'
        '                            }\n'
        '                        } else if (gpuMc >= 88000 && gpuMc < 150000) {\n'
        '                            hot88Ms += stepMs; hot99Ms = hot95Ms = coolMs = 0u;\n'
        '                            if (hot88Ms >= 2000u && tCap > 8u) {\n'
        '                                tCap = (tCap > 10u) ? (tCap - 2u) : 8u; hot88Ms = 0u;\n'
        '                                __atomic_fetch_add(&s.thermSteps, 1u, __ATOMIC_RELAXED);\n'
        '                            }\n'
        '                        } else if (gpuMc > 0 && gpuMc <= 80000) {\n'
        '                            hot99Ms = hot95Ms = hot88Ms = 0u; coolMs += stepMs;\n'
        '                            if (coolMs >= 2000u && tCap < maxLvl) {\n'
        '                                tCap = (tCap + 2u < maxLvl) ? (tCap + 2u) : maxLvl; coolMs = 0u;\n'
        '                            }\n'
        '                        } else if (gpuMc > 0 && gpuMc <= 85000) {\n'
        '                            hot99Ms = hot95Ms = hot88Ms = 0u; coolMs += stepMs;\n'
        '                            const uint32_t hiMax = (maxLvl < 9u) ? maxLvl : 9u;\n'
        '                            if (coolMs >= 2000u && tCap < hiMax) {\n'
        '                                tCap = (tCap + 2u < hiMax) ? (tCap + 2u) : hiMax; coolMs = 0u;\n'
        '                            }\n'
        '                        } else if (gpuMc > 0 && gpuMc <= 91000) {\n'
        '                            hot99Ms = hot95Ms = hot88Ms = 0u; coolMs += stepMs;\n'
        '                            const uint32_t midMax = (maxLvl < 6u) ? maxLvl : 6u;\n'
        '                            if (coolMs >= 2500u && tCap < midMax) {\n'
        '                                tCap = (tCap + 1u < midMax) ? (tCap + 1u) : midMax; coolMs = 0u;\n'
        '                            }\n'
        '                        } else {\n'
        '                            hot99Ms = hot95Ms = hot88Ms = coolMs = 0u;\n'
        '                        }\n'
        '                        uint32_t effCap = tCap;\n'
        '                        if (battMc >= 49000 && battMc < 90000) { if (effCap > 1u) effCap = 1u; }\n'
        '                        else if (battMc >= 47000 && battMc < 90000) { if (effCap > 5u) effCap = 5u; }\n'
        '                        else if (battMc >= 45500 && battMc < 90000) { if (effCap > 9u) effCap = 9u; }\n'
        '                        if (lpm != 0u && effCap > 4u) effCap = 4u;\n'
        '                        if (effCap < 1u) effCap = 1u;\n'
        '                        __atomic_store_n(&s.capLvl, effCap, __ATOMIC_RELAXED);\n'
        '                        __atomic_store_n(&gGpuDcvsBoostFloor, (effCap < 8u) ? effCap : 8u, __ATOMIC_RELAXED);\n'
        '                        // Single-writer serialized HFI 0x41e 4-tier DCVS with split up/down cooldowns:\n'
        '                        //   - Downscale cooldown >=3000ms (anti-thrash), upscale cooldown <=200ms\n'
        '                        //     (zero 3s cold-start penalty on sub-second GPU compute/3D bursts!).\n'
        '                        //   - 4 tiers (all clamped by thermal/battery/LPM effCap):\n'
        '                        //     lvl=1 (231 MHz/bw=1) idle, lvl=7 (629 MHz/bw=7) steady 60/120Hz UI,\n'
        '                        //     lvl=9 (720 MHz/bw=8) touch/scroll/high-rate 120Hz compositing,\n'
        '                        //     effCap (903 MHz/bw=9) heavy 3D/compute.\n'
        '                        const uint32_t curSubmitSeq = __atomic_load_n(&Nt01Hwsched::gGpuSubmitSeq, __ATOMIC_RELAXED);\n'
        '                        const uint32_t submitDelta = curSubmitSeq - lastSubmitSeq;\n'
        '                        lastSubmitSeq = curSubmitSeq;\n'
        '                        // Active-load IFPC suppression (matching caihong PadA750Dcvs):\n'
        '                        // Hold GMU keepalive during sustained 3D/compute or 120 Hz UI/video animation\n'
        '                        // to avoid 120+/s GX 0V power-collapse + AHB fence stalls (200-400 us each),\n'
        '                        // releasing cleanly back to 0V IFPC after 400 ms of quiet.\n'
        '                        const uint64_t boostUntil = __atomic_load_n(&gGpuInputBoostUntilUs, __ATOMIC_ACQUIRE);\n'
        '                        const bool inputBoostActive = (nowUs < boostUntil);\n'
        '                        if (__atomic_load_n(&Nt01Hwsched::gGpuIfpcActive, __ATOMIC_ACQUIRE)) {\n'
        '                            const bool wantPause = inputBoostActive || (pct >= 12u) || (submitDelta >= 6u);\n'
        '                            if (wantPause) {\n'
        '                                ifpcIdleMs = 0u;\n'
        '                                if (!autoIfpcPause && Nt01Hwsched::gxKeepaliveAcquire(false)) {\n'
        '                                    autoIfpcPause = true;\n'
        '                                    __atomic_store_n(&Nt01Hwsched::gGpuIfpcPaused, 1u, __ATOMIC_RELEASE);\n'
        '                                }\n'
        '                            } else if (autoIfpcPause) {\n'
        '                                ifpcIdleMs += stepMs;\n'
        '                                if (ifpcIdleMs >= 400u) {\n'
        '                                    Nt01Hwsched::gxKeepaliveRelease();\n'
        '                                    autoIfpcPause = false;\n'
        '                                    ifpcIdleMs = 0u;\n'
        '                                    __atomic_store_n(&Nt01Hwsched::gGpuIfpcPaused, 0u, __ATOMIC_RELEASE);\n'
        '                                }\n'
        '                            }\n'
        '                            __atomic_store_n(&gGpuDcvsIfpcCollapsed, autoIfpcPause ? 0u : 1u, __ATOMIC_RELAXED);\n'
        '                        } else {\n'
        '                            __atomic_store_n(&gGpuDcvsIfpcCollapsed, 0u, __ATOMIC_RELAXED);\n'
        '                        }\n'
        '                        const bool heavyGpu = (pct >= 32u) || (submitDelta >= 28u && pct >= 10u) || (level >= 7u && pct >= 24u);\n'
        '                        const bool activeUi = inputBoostActive || (submitDelta >= 22u && pct >= 2u);\n'
        '                        const bool lightGpu = ((level == 1u)\n'
        '                            ? ((pct >= 14u) || (submitDelta >= 12u && pct >= 2u))\n'
        '                            : ((pct >= 6u) || (submitDelta >= 10u && pct >= 2u)));\n'
        '                        uint32_t target = level;\n'
        '                        if (heavyGpu) {\n'
        '                            idleMs = 0u;\n'
        '                            target = effCap;\n'
        '                        } else if (activeUi) {\n'
        '                            idleMs = 0u;\n'
        '                            const uint32_t hiUiLvl = (effCap < 9u) ? effCap : 9u;\n'
        '                            target = (level > hiUiLvl && pct >= 10u) ? level : hiUiLvl;\n'
        '                        } else if (lightGpu) {\n'
        '                            idleMs = 0u;\n'
        '                            const uint32_t midLvl = (effCap < 7u) ? effCap : 7u;\n'
        '                            target = (level > midLvl && pct >= 10u) ? level : midLvl;\n'
        '                        } else if (pct < 6u && submitDelta < 6u) {\n'
        '                            if (idleMs < 8000u) idleMs += stepMs;\n'
        '                            if (idleMs >= 4000u) target = 1u;\n'
        '                            else if (level > effCap) target = effCap;\n'
        '                        }\n'
        '                        if (target > effCap) target = effCap;\n'
        '                        const bool isUp = (target > level);\n'
        '                        const bool cooldownReady = isUp ? (upCooldownMs == 0u || (inputBoostActive && consecFail == 0u && upCooldownMs <= 200u)) : (downCooldownMs == 0u || crit != 0u);\n'
        '                        if (target != level && cooldownReady) {\n'
        '                            bool drained = (__atomic_load_n(&Nt01Hwsched::gActiveJobs, __ATOMIC_ACQUIRE) == 0u);\n'
        '                            bool didDrain = false;\n'
        '                            if (!drained) {\n'
        '                                __atomic_store_n(&Nt01Hwsched::gThermalDrain, 1u, __ATOMIC_RELEASE);\n'
        '                                didDrain = true;\n'
        '                                __atomic_fetch_add(&s.drainWaits, 1u, __ATOMIC_RELAXED);\n'
        '                                for (unsigned dw = 0u; dw < 50u; ++dw) {\n'
        '                                    if (Nt01Hwsched::anyCtxCompletedLockless() || Nt01Hwsched::hasUnreadHfiMsgqLockless()) {\n'
        '                                        if (IOLockTryLock(Nt01Hwsched::gHwLock)) {\n'
        '                                            (void)Nt01Hwsched::retireCompletedLocked();\n'
        '                                            IOLockUnlock(Nt01Hwsched::gHwLock);\n'
        '                                        }\n'
        '                                    }\n'
        '                                    if (__atomic_load_n(&Nt01Hwsched::gActiveJobs, __ATOMIC_ACQUIRE) == 0u) {\n'
        '                                        drained = true;\n'
        '                                        break;\n'
        '                                    }\n'
        '                                    IOSleep(1);\n'
        '                                }\n'
        '                            }\n'
        '                            bool ok = false, ranVote = false;\n'
        '                            uint32_t aErr = 0u, fSt = 0u;\n'
        '                            if (drained) {\n'
        '                                const uint32_t vote[4] = { 0x41eu, 1u, target, bwOf(target) };\n'
        '                                IOLockLock(Nt01Hwsched::gHwLock);\n'
        '                                (void)Nt01Hwsched::retireCompletedLocked();\n'
        '                                if (__atomic_load_n(&Nt01Hwsched::gActiveJobs, __ATOMIC_ACQUIRE) == 0u) {\n'
        '                                    ranVote = true;\n'
        '                                    ok = Nt01Hwsched::sendHfiCmdLocked(vote, 4u, aErr, fSt);\n'
        '                                }\n'
        '                                IOLockUnlock(Nt01Hwsched::gHwLock);\n'
        '                            }\n'
        '                            if (didDrain) {\n'
        '                                __atomic_store_n(&Nt01Hwsched::gThermalDrain, 0u, __ATOMIC_RELEASE);\n'
        '                            }\n'
        '                            if (ranVote) {\n'
        '                                if (ok && aErr == 0u) {\n'
        '                                    level = target; consecFail = 0u;\n'
        '                                    upCooldownMs = 200u;\n'
        '                                    downCooldownMs = 3000u;\n'
        '                                    __atomic_store_n(&s.curLvl, level, __ATOMIC_RELAXED);\n'
        '                                    __atomic_store_n(&gGpuDcvsCurLvlMirror, level, __ATOMIC_RELAXED);\n'
        '                                    __atomic_store_n(&s.curBw, bwOf(level), __ATOMIC_RELAXED);\n'
        '                                    __atomic_fetch_add(&s.votes, 1u, __ATOMIC_RELAXED);\n'
        '                                } else {\n'
        '                                    __atomic_fetch_add(&s.failVotes, 1u, __ATOMIC_RELAXED);\n'
        '                                    upCooldownMs = 5000u; downCooldownMs = 5000u;\n'
        '                                    if (++consecFail >= 3u) {\n'
        '                                        upCooldownMs = 15000u; downCooldownMs = 15000u;\n'
        '                                        consecFail = 0u;\n'
        '                                    }\n'
        '                                }\n'
        '                            } else if (didDrain) {\n'
        '                                upCooldownMs = 400u; downCooldownMs = 1000u;\n'
        '                            }\n'
        '                        }\n'
        '                    }\n'
        '                }\n'
        '            };\n'
        '            if (&tb321fu_register_perf_reporter) tb321fu_register_perf_reporter(TbGpuDcvs::report);\n'
        '            thread_t dth = THREAD_NULL;\n'
        '            if (kernel_thread_start(TbGpuDcvs::worker, nullptr, &dth) == KERN_SUCCESS) thread_deallocate(dth);\n'
        '        }\n'
        '    }'
    )
    if old_irq_anchor not in txt:
        raise SystemExit("Failed patching Nt01Hwsched.inc: NT01_HW_IRQ_INIT anchor not found")
    txt = txt.replace(old_irq_anchor, gpu_dcvs_block, 1)

    # 1e) Disable mid-draw FINEGRAIN preemption context flag by default (submission-boundary scheduling
    #     on macOS multi-window desktop prevents A750 rbbm=0xe305c5 pipeline hangs across concurrent clients).
    old_preempt_style = '        unsigned v = 2u; // 0=DEFAULT, 1=RINGBUFFER, 2=FINEGRAIN (KGSL_CONTEXT_PREEMPT_STYLE_FINEGRAIN)'
    new_preempt_style = '        unsigned v = 0u; // 0=DEFAULT (submission-boundary), 1=RINGBUFFER, 2=FINEGRAIN'
    if old_preempt_style not in txt:
        raise SystemExit("Failed patching Nt01Hwsched.inc: gpuPreemptStyle anchor not found")
    txt = txt.replace(old_preempt_style, new_preempt_style, 1)

    # 1f) Log CP_IB1/IB2/STATUS_1/RBBM_STATUS1/2 on NT01_HW_CTX_BAD for exact hang PC visibility.
    old_fault_log = (
        '                    IOLog("NT01_HW_FAULT_REGS rbbm=0x%x st3=0x%x int0=0x%x sqe=0x%x flt=0x%x cpint=0x%x ib0=0x%llx sz=%u cnt=%u\\n",\n'
        '                          rbbm, st3, int0, sqe, flt, cpint,\n'
        '                          static_cast<unsigned long long>(gCtxs[s].lastIb0Va),\n'
        '                          gCtxs[s].lastIb0Bytes, gCtxs[s].lastIbCount);'
    )
    new_fault_log = (
        '                    IOLog("NT01_HW_FAULT_REGS rbbm=0x%x st3=0x%x int0=0x%x sqe=0x%x flt=0x%x cpint=0x%x ib0=0x%llx sz=%u cnt=%u\\n",\n'
        '                          rbbm, st3, int0, sqe, flt, cpint,\n'
        '                          static_cast<unsigned long long>(gCtxs[s].lastIb0Va),\n'
        '                          gCtxs[s].lastIb0Bytes, gCtxs[s].lastIbCount);\n'
        '                    if (gGpu) {\n'
        '                        const uint64_t ib1b = (uint64_t(loadGpuClock(gGpu + 0x929)) << 32) | loadGpuClock(gGpu + 0x928);\n'
        '                        const uint32_t ib1r = loadGpuClock(gGpu + 0x92a);\n'
        '                        const uint64_t ib2b = (uint64_t(loadGpuClock(gGpu + 0x92c)) << 32) | loadGpuClock(gGpu + 0x92b);\n'
        '                        const uint32_t ib2r = loadGpuClock(gGpu + 0x92d);\n'
        '                        const uint32_t cpst1 = loadGpuClock(gGpu + 0x825);\n'
        '                        const uint32_t st1 = loadGpuClock(gGpu + 0x211);\n'
        '                        const uint32_t st2 = loadGpuClock(gGpu + 0x212);\n'
        '                        IOLog("NT01_HW_FAULT_CP ib1=0x%llx rem1=%u ib2=0x%llx rem2=%u cpst1=0x%x st1=0x%x st2=0x%x\\n",\n'
        '                              static_cast<unsigned long long>(ib1b), ib1r,\n'
        '                              static_cast<unsigned long long>(ib2b), ib2r, cpst1, st1, st2);\n'
        '                        volatile uint32_t *smmu2 = __atomic_load_n(&::Nt01GfxOwner::irqRegs, __ATOMIC_ACQUIRE);\n'
        '                        const uint32_t tcr0 = smmu2 ? loadGpuClock(smmu2 + (0x20000 + 0x30) / 4) : 25u;\n'
        '                        const unsigned inBits = 64u - (tcr0 & 0x3fu);\n'
        '                        const unsigned startLvl = (inBits >= 32u && inBits <= 48u) ? (4u - (inBits - 12u + 8u) / 9u) : 1u;\n'
        '                        auto readGpuDw = [&](uint64_t va, uint32_t &out) -> bool {\n'
        '                            uint64_t tbl = gCtxs[s].ptRoot & 0x0000fffffffff000ULL;\n'
        '                            for (unsigned lvl = startLvl; lvl <= 3u; ++lvl) {\n'
        '                                if (tbl < 0x80000000ULL || tbl >= 0x1000000000ULL) return false;\n'
        '                                const unsigned shift = 12u + 9u * (3u - lvl);\n'
        '                                const unsigned idx = unsigned((va >> shift) & 0x1ffu);\n'
        '                                const uint64_t pte = reinterpret_cast<const volatile uint64_t *>(phystokv(tbl))[idx];\n'
        '                                if (!(pte & 1ULL)) return false;\n'
        '                                if (lvl == 3u) {\n'
        '                                    if (!(pte & 2ULL)) return false;\n'
        '                                    const uint64_t pa = (pte & 0x0000fffffffff000ULL) | (va & 0xfffULL);\n'
        '                                    if (pa < 0x80000000ULL || pa >= 0x1000000000ULL) return false;\n'
        '                                    out = *reinterpret_cast<const volatile uint32_t *>(phystokv(pa));\n'
        '                                    return true;\n'
        '                                }\n'
        '                                if (!(pte & 2ULL)) {\n'
        '                                    const uint64_t mask = (1ULL << shift) - 1ULL;\n'
        '                                    const uint64_t pa = (pte & 0x0000fffffffff000ULL & ~mask) | (va & mask);\n'
        '                                    if (pa < 0x80000000ULL || pa >= 0x1000000000ULL) return false;\n'
        '                                    out = *reinterpret_cast<const volatile uint32_t *>(phystokv(pa));\n'
        '                                    return true;\n'
        '                                }\n'
        '                                tbl = pte & 0x0000fffffffff000ULL;\n'
        '                            }\n'
        '                            return false;\n'
        '                        };\n'
        '                        auto dumpWin = [&](const char *tag, uint64_t base) {\n'
        '                            for (int row = 0; row < 4; ++row) {\n'
        '                                uint32_t w[8] = {}; bool ok = false;\n'
        '                                for (int k = 0; k < 8; ++k) ok |= readGpuDw(base + uint64_t(row * 8 + k) * 4ULL, w[k]);\n'
        '                                if (ok) IOLog("NT01_HW_IB_%s +0x%x: %08x %08x %08x %08x %08x %08x %08x %08x\\n",\n'
        '                                              tag, row * 32, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);\n'
        '                            }\n'
        '                        };\n'
        '                        if (ib1b >= 0x1000ULL) { dumpWin("IB1_B", ib1b - 128ULL); dumpWin("IB1_A", ib1b); }\n'
        '                        if (ib2b >= 0x1000ULL) { dumpWin("IB2_B", ib2b - 128ULL); dumpWin("IB2_A", ib2b); }\n'
        '                    }'
    )
    if old_fault_log not in txt:
        raise SystemExit("Failed patching Nt01Hwsched.inc: NT01_HW_FAULT_REGS anchor not found")
    txt = txt.replace(old_fault_log, new_fault_log, 1)

    # 1g) Guard all GX MMIO reads in Nt01Hwsched.inc so releasing OOB_GPU for GMU IFPC never triggers
    #     GX bus faults or wakes GX out of Inter-Frame Power Collapse on the 15s heartbeat.
    for old_gx, new_gx, label in (
        (
            '                    const uint32_t rbbm = gGpu ? loadGpuClock(gGpu + 0x210) : 0u;\n'
            '                    const uint32_t st3 = gGpu ? loadGpuClock(gGpu + 0x213) : 0u;\n'
            '                    const uint32_t int0 = gGpu ? loadGpuClock(gGpu + 0x201) : 0u;\n'
            '                    const uint32_t sqe = gGpu ? loadGpuClock(gGpu + 0x808) : 0u;\n'
            '                    const uint32_t flt = gGpu ? loadGpuClock(gGpu + 0x821) : 0u;\n'
            '                    const uint32_t cpint = gGpu ? loadGpuClock(gGpu + 0x823) : 0u;',
            '                    const bool gxLive = gGpu && gxKeepaliveBegin();\n'
            '                    const uint32_t rbbm = gxLive ? loadGpuClock(gGpu + 0x210) : 0xdead0001u;\n'
            '                    const uint32_t st3 = gxLive ? loadGpuClock(gGpu + 0x213) : 0u;\n'
            '                    const uint32_t int0 = gxLive ? loadGpuClock(gGpu + 0x201) : 0u;\n'
            '                    const uint32_t sqe = gxLive ? loadGpuClock(gGpu + 0x808) : 0u;\n'
            '                    const uint32_t flt = gxLive ? loadGpuClock(gGpu + 0x821) : 0u;\n'
            '                    const uint32_t cpint = gxLive ? loadGpuClock(gGpu + 0x823) : 0u;',
            'ctx_bad_regs',
        ),
        (
            '                    if (gGpu) {\n'
            '                        const uint64_t ib1b = (uint64_t(loadGpuClock(gGpu + 0x929)) << 32) | loadGpuClock(gGpu + 0x928);',
            '                    if (gxLive) {\n'
            '                        const uint64_t ib1b = (uint64_t(loadGpuClock(gGpu + 0x929)) << 32) | loadGpuClock(gGpu + 0x928);',
            'ctx_bad_cp',
        ),
        (
            '                        if (ib1b >= 0x1000ULL) { dumpWin("IB1_B", ib1b - 128ULL); dumpWin("IB1_A", ib1b); }\n'
            '                        if (ib2b >= 0x1000ULL) { dumpWin("IB2_B", ib2b - 128ULL); dumpWin("IB2_A", ib2b); }\n'
            '                    }',
            '                        if (ib1b >= 0x1000ULL) { dumpWin("IB1_B", ib1b - 128ULL); dumpWin("IB1_A", ib1b); }\n'
            '                        if (ib2b >= 0x1000ULL) { dumpWin("IB2_B", ib2b - 128ULL); dumpWin("IB2_A", ib2b); }\n'
            '                    }\n'
            '                    if (gxLive) gxKeepaliveEnd();',
            'ctx_bad_end',
        ),
        (
            '            const uint32_t rbbm = gGpu ? loadGpuClock(gGpu + 0x210) : 0u;\n'
            '            const uint32_t st3 = gGpu ? loadGpuClock(gGpu + 0x213) : 0u;\n'
            '            const uint32_t int0 = gGpu ? loadGpuClock(gGpu + 0x201) : 0u;\n'
            '            const uint32_t sqe = gGpu ? loadGpuClock(gGpu + 0x808) : 0u;\n'
            '            const uint32_t flt = gGpu ? loadGpuClock(gGpu + 0x821) : 0u;\n'
            '            const uint32_t cpint = gGpu ? loadGpuClock(gGpu + 0x823) : 0u;',
            '            const bool gxLive999 = gGpu && gxKeepaliveBegin();\n'
            '            const uint32_t rbbm = gxLive999 ? loadGpuClock(gGpu + 0x210) : 0xdead0001u;\n'
            '            const uint32_t st3 = gxLive999 ? loadGpuClock(gGpu + 0x213) : 0u;\n'
            '            const uint32_t int0 = gxLive999 ? loadGpuClock(gGpu + 0x201) : 0u;\n'
            '            const uint32_t sqe = gxLive999 ? loadGpuClock(gGpu + 0x808) : 0u;\n'
            '            const uint32_t flt = gxLive999 ? loadGpuClock(gGpu + 0x821) : 0u;\n'
            '            const uint32_t cpint = gxLive999 ? loadGpuClock(gGpu + 0x823) : 0u;\n'
            '            if (gxLive999) gxKeepaliveEnd();',
            'ctx_bad_999',
        ),
        (
            '                const uint32_t rbbm = gGpu ? loadGpuClock(gGpu + 0x210) : 0u;',
            '                const bool gxTo = gGpu && gxKeepaliveBegin();\n'
            '                const uint32_t rbbm = gxTo ? loadGpuClock(gGpu + 0x210) : 0xdead0001u;\n'
            '                if (gxTo) gxKeepaliveEnd();',
            'opWait_rbbm',
        ),
        (
            '    // Park persistently to retain all power, clock, SMMU, GMU, HFI, GX & ZAP leases alive.\n'
            '    uint32_t lastMetalSeq = 0u;\n'
            '    unsigned stallLogs = 0u;\n'
            '    uint64_t prevCp0 = 0, prevXo0 = 0, prevPerfUs = 0;',
            '    // Release OOB_GPU once all one-time GX init finishes so GMU Inter-Frame Power Collapse\n'
            '    // (IFPC) can power-collapse GX to 0 V during idle and inter-frame gaps.\n'
            '    {\n'
            '        unsigned noIfpcArg = 0u;\n'
            '        PE_parse_boot_argn("nt01-no-ifpc", &noIfpcArg, sizeof(noIfpcArg));\n'
            '        unsigned noReleaseArg = 0u;\n'
            '        PE_parse_boot_argn("tb321fu-gpu-no-ifpc", &noReleaseArg, sizeof(noReleaseArg));\n'
            '        if (noIfpcArg == 0u && noReleaseArg == 0u && __atomic_load_n(&Nt01Hwsched::gGpuIfpcReady, __ATOMIC_ACQUIRE) != 0u && Nt01Hwsched::gIo.core) {\n'
            '            __atomic_store_n(&Nt01Hwsched::gGpuIfpcActive, 1u, __ATOMIC_RELEASE);\n'
            '            __asm__ volatile("dsb sy" ::: "memory");\n'
            '            write(Nt01Hwsched::gIo.core + 0x194, 1u << 31);\n'
            '            __asm__ volatile("dsb sy" ::: "memory");\n'
            '            IOLog("NT01_IFPC_RELEASE ok=1 gx=0x%x xoclk4=%u\\n",\n'
            '                  loadGpuClock(Nt01Hwsched::gIo.core + 0xd0), loadGpuClock(Nt01Hwsched::gIo.core + 0x4c));\n'
            '        }\n'
            '    }\n'
            '    // Park persistently to retain all power, clock, SMMU, GMU, HFI, GX & ZAP leases alive.\n'
            '    uint32_t lastMetalSeq = 0u;\n'
            '    unsigned stallLogs = 0u;\n'
            '    uint64_t prevCp0 = 0, prevXo0 = 0, prevPerfUs = 0;',
            'ifpc_release',
        ),
        (
            '        const uint32_t rbbm = g ? loadGpuClock(g + 0x210) : 0u;',
            '        const uint32_t rbbm = (g && !__atomic_load_n(&Nt01Hwsched::gGpuIfpcActive, __ATOMIC_ACQUIRE)) ? loadGpuClock(g + 0x210) : 0u;',
            'heartbeat_rbbm',
        ),
        (
            '            const uint64_t cp0 = g ? ((uint64_t(loadGpuClock(g + 0x301)) << 32) | loadGpuClock(g + 0x300)) : 0ULL;',
            '            const uint64_t cp0 = (g && !__atomic_load_n(&Nt01Hwsched::gGpuIfpcActive, __ATOMIC_ACQUIRE))\n'
            '                ? ((uint64_t(loadGpuClock(g + 0x301)) << 32) | loadGpuClock(g + 0x300)) : prevCp0;',
            'heartbeat_cp0',
        ),
        # 1g-stat) Update RO shared 'STAT' status page after submit, retire, fault, and IRQ init
        (
            '                    gCtxs[s].bad = true;\n'
            '                    gCtxs[s].badTs = badTs;',
            '                    gCtxs[s].bad = true;\n'
            '                    gCtxs[s].badTs = badTs;\n'
            '                    __atomic_add_fetch(&gHwFaultEpoch, 1u, __ATOMIC_RELEASE);\n'
            '                    publishHwStatus();',
            'status_ctx_bad',
        ),
        (
            '            IOLog("NT01_HW_CTX_BAD slot=999 id=%u err=0x%x ts=%u\\n",\n'
            '                  badCtxId, badErr, badTs);',
            '            __atomic_add_fetch(&gHwFaultEpoch, 1u, __ATOMIC_RELEASE);\n'
            '            publishHwStatus();\n'
            '            IOLog("NT01_HW_CTX_BAD slot=999 id=%u err=0x%x ts=%u\\n",\n'
            '                  badCtxId, badErr, badTs);',
            'status_ctx_bad_999',
        ),
        (
            '                if (badJob) ++gTotalErrs;\n'
            '                else ++gTotalRetires;',
            '                if (badJob) { ++gTotalErrs; __atomic_add_fetch(&gHwFaultEpoch, 1u, __ATOMIC_RELEASE); }\n'
            '                else ++gTotalRetires;',
            'status_retire_badjob',
        ),
        (
            '        __atomic_store_n(&gLastRetired, prefix, __ATOMIC_RELEASE);\n'
            '        if (native_adreno_hwsched_wake) native_adreno_hwsched_wake();',
            '        __atomic_store_n(&gLastRetired, prefix, __ATOMIC_RELEASE);\n'
            '        publishHwStatus();\n'
            '        if (native_adreno_hwsched_wake) native_adreno_hwsched_wake();',
            'status_retire_pub',
        ),
        (
            '    *fence = gf;\n'
            '    return kIOReturnSuccess;\n'
            '}',
            '    publishHwStatus();\n'
            '    *fence = gf;\n'
            '    return kIOReturnSuccess;\n'
            '}',
            'status_submit_pub',
        ),
        (
            '    __atomic_store_n(&nt01_gpu_published, 1u, __ATOMIC_RELEASE);',
            '    if (Nt01Hwsched::gHwLock) {\n'
            '        Nt01Hwsched::HwLockGuard stGuard(Nt01Hwsched::gHwLock);\n'
            '        Nt01Hwsched::publishHwStatus();\n'
            '    } else {\n'
            '        Nt01Hwsched::publishHwStatus();\n'
            '    }\n'
            '    __atomic_store_n(&nt01_gpu_published, 1u, __ATOMIC_RELEASE);',
            'status_irq_init_pub',
        ),
    ):
        if old_gx not in txt:
            raise SystemExit(f"Failed patching Nt01Hwsched.inc IFPC guard: {label}")
        txt = txt.replace(old_gx, new_gx, 1)

    hw.write_text(txt, encoding="utf-8")

    # 1h) Allow recoverable AO FENCE_ERR (bit 3 = 0x08) under IFPC without masking SPI 337 or aborting handshake.
    irqs_inc = ov / "clock/Nt01GmuIrqs.inc"
    irqs_txt = irqs_inc.read_text(encoding="utf-8")
    old_ao_storm = 'static volatile uint32_t gGmuMsgqIrqStormMasked = 0;'
    new_ao_storm = 'static volatile uint32_t gGmuMsgqIrqStormMasked = 0;\nstatic volatile uint32_t gGmuAoFenceErrs = 0;'
    old_ao_mask = 'if((line.id==336 && (raw&0x8000)) || (line.id==337 && (raw&mask)))'
    new_ao_mask = 'if(line.id==337 && (raw&0x08u))__atomic_add_fetch(&gGmuAoFenceErrs,1u,__ATOMIC_RELAXED);\n        if((line.id==336 && (raw&0x8000)) || (line.id==337 && (raw&0x21u)))'
    if old_ao_storm not in irqs_txt or old_ao_mask not in irqs_txt:
        raise SystemExit("Failed patching Nt01GmuIrqs.inc: AO IRQ mask anchor not found")
    irqs_inc.write_text(irqs_txt.replace(old_ao_storm, new_ao_storm, 1).replace(old_ao_mask, new_ao_mask, 1), encoding="utf-8")

    # 2) Patch Nt01DdrLease.h for TB321FU live cmd-db BCM units:
    #    SH1=0x50008/4800000/64/1, SH0=0x50004/4800000/64/1, ACV=0x50068/1/0/12, MC0=0x50000/4700000/16/0
    ddr_h = ov / "manager/Nt01DdrLease.h"
    ddr_txt = ddr_h.read_text(encoding="utf-8")
    old_peak = (
        "constexpr uint16_t peakVote = (uint64_t(peakKBps) * 4 * 1000) / 4200000;\n"
        'static_assert(peakVote == 2034, "stock peak-only GPU DDR request");\n'
        "inline bool topology(const uint32_t *p) {\n"
        "    // nt01_gmu_bcm_parameters returns SH1, SH0, ACV, MC0 in command-db order.\n"
        "    constexpr uint32_t board[] = {0x50008,4200000,64,1, 0x50004,4200000,64,1,\n"
        "                                  0x50068,1,0,12, 0x50000,4200000,16,0};"
    )
    new_peak = (
        "constexpr uint16_t peakVote = (uint64_t(peakKBps) * 4 * 1000) / 4800000;\n"
        'static_assert(peakVote == 1780, "TB321FU stock peak-only GPU DDR request");\n'
        "inline bool topology(const uint32_t *p) {\n"
        "    // TB321FU cmd-db BCM parameters: SH1, SH0 (4.8M), ACV (1), MC0 (4.7M).\n"
        "    constexpr uint32_t board[] = {0x50008,4800000,64,1, 0x50004,4800000,64,1,\n"
        "                                  0x50068,1,0,12, 0x50000,4700000,16,0};"
    )
    if old_peak not in ddr_txt:
        raise SystemExit("Failed patching Nt01DdrLease.h: board[] pattern not found")
    ddr_txt = ddr_txt.replace(old_peak, new_peak, 1)
    ddr_h.write_text(ddr_txt, encoding="utf-8")

    # 3) Patch nt01-staged-tables.h DDR bandwidth table for TB321FU (SH0=4.8M, MC0=4.7M)
    tbl_h = ov / "nt01-staged-tables.h"
    tbl_txt = tbl_h.read_text(encoding="utf-8")
    bw_replacements = [
        ("0x61fc87f2u, 0x61fc87f2u, 0x60000000u", "0x61bd06f4u, 0x61c6871au, 0x60000000u"),
        ("0x62ca4b29u, 0x62ca4b29u, 0x60000000u", "0x627109c4u, 0x627e49f9u, 0x60000000u"),
        ("0x65a61698u, 0x65a61698u, 0x60000000u", "0x64f153c5u, 0x650c5431u, 0x60000000u"),
        ("0x663498d2u, 0x663498d2u, 0x60000000u", "0x656dd5b7u, 0x658b962eu, 0x60000000u"),
        ("0x67999e66u, 0x67999e66u, 0x60000000u", "0x66a65a99u, 0x66ca9b2au, 0x60000000u"),
        ("0x69f0a7c2u, 0x69f0a7c2u, 0x60000004u", "0x68b2a2cau, 0x68e1e387u, 0x60000004u"),
        ("0x6b942e50u, 0x6b942e50u, 0x60000004u", "0x6a21a886u, 0x6a58e963u, 0x60000004u"),
        ("0x6d643590u, 0x6d643590u, 0x60000004u", "0x6bb7aedeu, 0x6bf76fddu, 0x60000004u"),
        ("0x6f58bd62u, 0x6f58bd62u, 0x60000004u", "0x6d6db5b6u, 0x6db6b6dau, 0x60000004u"),
    ]
    for old_w, new_w in bw_replacements:
        if old_w not in tbl_txt:
            raise SystemExit(f"Failed patching nt01-staged-tables.h: missing {old_w}")
        tbl_txt = tbl_txt.replace(old_w, new_w, 1)
    tbl_h.write_text(tbl_txt, encoding="utf-8")

    # 4) Avoid 16 KiB 4K-page XNU kernel stack overflow during deep nested GMU+HWSCHED bring-up:
    #    - Run tryHandshake's Nt01GfxOwner::withGfxOwner() chain on a fresh kernel thread (full 16 KiB stack)
    #      while the outer bring-up thread synchronously waits and keeps all leases alive.
    #    - Keep probeGxAndHwsched noinline and bw[160] static so inner stack stays <3 KiB.
    hs_inc = ov / "clock/Nt01GmuHandshake.inc"
    hs_txt = hs_inc.read_text(encoding="utf-8")
    old_try = (
        "static void tryHandshake(IOService *n,volatile uint32_t *core,uint32_t *e){\n"
        "    if(loadGpuClock(core)!=1 || !Nt01GmuMapping::activeWalk.io)return;\n"
        "    StartContext c{n,core,e};\n"
        "    Nt01GfxOwner::withGfxOwner(Nt01GmuMapping::fault.registers,36,startWithScratch,&c);\n"
        "}"
    )
    old_fatal_ao = 'return (s[16]&~0x600u) || (s[17]&0x8000) || (s[18]&0x29);'
    new_fatal_ao = 'return (s[16]&~0x600u) || (s[17]&0x8000) || (s[18]&0x21u);'
    if old_fatal_ao not in hs_txt:
        raise SystemExit("Failed patching Nt01GmuHandshake.inc: fatal() AO mask not found")
    hs_txt = hs_txt.replace(old_fatal_ao, new_fatal_ao, 1)
    new_try = (
        "struct Tb321fuHsThreadArg { StartContext ctx; volatile uint32_t done; };\n"
        "static void tb321fuHsWorker(void *p, wait_result_t) {\n"
        "    auto *a = static_cast<Tb321fuHsThreadArg *>(p);\n"
        "    Nt01GfxOwner::withGfxOwner(Nt01GmuMapping::fault.registers, 36, startWithScratch, &a->ctx);\n"
        "    __atomic_store_n(&a->done, 1u, __ATOMIC_RELEASE);\n"
        "    thread_wakeup((event_t)&a->done);\n"
        "}\n"
        "static void tryHandshake(IOService *n,volatile uint32_t *core,uint32_t *e){\n"
        "    if(loadGpuClock(core)!=1 || !Nt01GmuMapping::activeWalk.io)return;\n"
        "    static Tb321fuHsThreadArg arg{};\n"
        "    arg.ctx = StartContext{n, core, e};\n"
        "    __atomic_store_n(&arg.done, 0u, __ATOMIC_RELEASE);\n"
        "    thread_t th = THREAD_NULL;\n"
        "    if (kernel_thread_start(tb321fuHsWorker, &arg, &th) == KERN_SUCCESS) {\n"
        "        thread_deallocate(th);\n"
        "        // Keep the owner stack live. Recheck after arming so early completion cannot be lost.\n"
        "        while (!__atomic_load_n(&arg.done, __ATOMIC_ACQUIRE)) {\n"
        "            assert_wait((event_t)&arg.done, THREAD_UNINT);\n"
        "            if (__atomic_load_n(&arg.done, __ATOMIC_ACQUIRE)) {\n"
        "                clear_wait(current_thread(), THREAD_AWAKENED);\n"
        "                break;\n"
        "            }\n"
        "            (void)thread_block(THREAD_CONTINUE_NULL);\n"
        "        }\n"
        "    } else {\n"
        '        kprintf("TB321FU GPU worker unavailable, stopping before handshake\\n");\n'
        "        return;\n"
        "    }\n"
        "}"
    )
    if old_try not in hs_txt:
        raise SystemExit("Failed patching Nt01GmuHandshake.inc: tryHandshake() not found")
    hs_patched=hs_txt.replace(old_try,new_try,1)
    if hs_patched.count('Nt01GfxOwner::withGfxOwner(')!=1 or 'startWithScratch, &a->ctx' not in hs_patched:
        raise SystemExit('The handshake must only run in tb321fuHsWorker')
    hs_inc.write_text(hs_patched,encoding='utf-8')

    gv_inc = ov / "clock/Nt01GmuGetValue.inc"
    gv_txt = gv_inc.read_text(encoding="utf-8")
    old_hw_preempt = '            unsigned hwPreemptVal=5u; // bit[1:0]=LEVEL(1), bit[2]=USES_GMEM(1), bit[3]=SKIP_SAVE_RESTORE(0); 0xffffffffu=disable'
    new_hw_preempt = '            unsigned hwPreemptVal=0xffffffffu; // disable mid-GMEM 4-RB HW preemption by default on macOS multi-window desktop'
    old_pwr_cnt_en = '            write(io.core+0x40, 0x00000001u);   // GMU_CX_GMU_POWER_COUNTER_ENABLE (0x1f840)'
    new_pwr_cnt_en = '            write(io.core+0x40, 0x00000011u);   // GMU_CX_GMU_POWER_COUNTER_ENABLE: XOCLK_0 (busy) + XOCLK_4 (IFPC)'
    old_pre_core = (
        '    uint32_t featureSnapshot[20];memcpy(featureSnapshot,tableTrace,sizeof(featureSnapshot));\n'
        '    static constexpr uint32_t bail[]={0x40b,17,1,0},core[]={0x20e,0},context[]={0x30c,121,0};\n'
        '    const uint32_t *msgList[]={bail,core,context};const unsigned counts[]={4,2,3};\n'
        '    coreTrace[0]=1;\n'
        '    for(unsigned i=0;i<3;i++){\n'
        '        for(unsigned j=14;j<20;j++)tableTrace[j]=0;\n'
        '        bool ok=sendHfiTable(io,msgList[i],counts[i],7+i,14,i==2);\n'
        '        unsigned at=2+5*i;\n'
        '        for(unsigned j=0;j<4;j++)coreTrace[at+j]=tableTrace[14+j];\n'
        '        coreTrace[at+4]=tableTrace[19];\n'
        '        if(!ok || tableTrace[19] || (i==2 && (tableTrace[17]>1 || ((tableTrace[15]>>8)&255)!=4)))break;\n'
        '        coreTrace[1]=i+1;\n'
        '    }\n'
        '    if(coreTrace[1]==3 && coreTrace[17]){\n'
        '        static constexpr uint32_t bin[]={0x40d,117,1,0x2710f}, aqe[]={0x40b,29,1,0};\n'
        '        const uint32_t *messages[]={bin, aqe};\n'
        '        unsigned next=10;'
    )
    new_pre_core = (
        '    uint32_t featureSnapshot[20];memcpy(featureSnapshot,tableTrace,sizeof(featureSnapshot));\n'
        '    unsigned preSeq = 7u;\n'
        '    // SM8650P HFI 2.6.1 (0x20060001): send ACD (feat=12 + 0x2507 table) and IFPC (feat=9, 0x1680)\n'
        '    // BEFORE CORE_FW_START (0x20e), matching AdrenoHfiStartupEncode / PadA750HfiStartup.inc.\n'
        '    {\n'
        '        unsigned noAcd = 0u;\n'
        '        PE_parse_boot_argn("tb321fu-gpu-no-acd", &noAcd, sizeof(noAcd));\n'
        '        if (noAcd == 0u) {\n'
        '            auto sendAossAcd = [](bool enable, uint32_t &stageOut) -> bool {\n'
        '                stageOut = 1u;\n'
        '                IODeviceMemory *qm = IODeviceMemory::withRange(0x0c300000ULL, 0x400u);\n'
        '                IODeviceMemory *im = IODeviceMemory::withRange(0x00406000ULL, 0x1000u);\n'
        '                IOMemoryMap *qmap = qm ? qm->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;\n'
        '                IOMemoryMap *imap = im ? im->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;\n'
        '                if (qm) qm->release();\n'
        '                if (im) im->release();\n'
        '                if (!qmap || !imap) { if (qmap) qmap->release(); if (imap) imap->release(); return false; }\n'
        '                auto *qb = reinterpret_cast<volatile uint32_t *>(qmap->getVirtualAddress());\n'
        '                auto *ib = reinterpret_cast<volatile uint32_t *>(imap->getVirtualAddress());\n'
        '                auto rdQ = [&](uint32_t off) { return qb[off / 4u]; };\n'
        '                auto wrQ = [&](uint32_t off, uint32_t v) { qb[off / 4u] = v; __asm__ volatile("dsb sy" ::: "memory"); };\n'
        '                auto kick = [&]() { __asm__ volatile("dsb sy" ::: "memory"); ib[0x0cu / 4u] = 0u; __asm__ volatile("dsb sy" ::: "memory"); };\n'
        '                bool ok = false;\n'
        '                do {\n'
        '                    stageOut = 2u;\n'
        '                    if (rdQ(0x00u) != 0x4d41494cu || rdQ(0x04u) != 1u) break;\n'
        '                    const uint32_t mSz = rdQ(0x34u), mOff = rdQ(0x38u);\n'
        '                    if (mSz < 64u || mOff < 0x3cu || (mOff & 3u) || mOff + mSz > 0x400u) break;\n'
        '                    const bool open = rdQ(0x24u) == 0xffffu && rdQ(0x28u) == 0xffffu &&\n'
        '                        rdQ(0x2cu) == 0xffffu && rdQ(0x14u) == 0xffffu && rdQ(0x30u) == 0xffffu;\n'
        '                    if (!open) {\n'
        '                        stageOut = 3u;\n'
        '                        wrQ(0x10u, rdQ(0x0cu)); wrQ(0x24u, 0xffffu); kick();\n'
        '                        bool lr = false;\n'
        '                        for (unsigned k = 0; k < 200u; ++k) { if (rdQ(0x28u) == 0xffffu) { lr = true; break; } IOSleep(1); }\n'
        '                        if (!lr) break;\n'
        '                        stageOut = 4u;\n'
        '                        wrQ(0x2cu, 0xffffu); kick();\n'
        '                        bool uc = false;\n'
        '                        for (unsigned k = 0; k < 200u; ++k) { if (rdQ(0x14u) == 0xffffu) { uc = true; break; } IOSleep(1); }\n'
        '                        if (!uc) break;\n'
        '                        wrQ(0x18u, 0xffffu); kick();\n'
        '                        bool ma = false;\n'
        '                        for (unsigned k = 0; k < 200u; ++k) { if (rdQ(0x30u) == 0xffffu) { ma = true; break; } IOSleep(1); }\n'
        '                        if (!ma) break;\n'
        '                    }\n'
        '                    stageOut = 5u;\n'
        '                    for (unsigned k = 0; k < 50u && rdQ(mOff) != 0u; ++k) IOSleep(1);\n'
        '                    if (rdQ(mOff) != 0u) break;\n'
        '                    const char *msg = enable ? "{class: gpu, res: acd, val: 1}" : "{class: gpu, res: acd, val: 0}";\n'
        '                    uint8_t buf[96]{}; memcpy(buf, msg, strlen(msg));\n'
        '                    const uint32_t mLen = (mSz >= 100u) ? 96u : 32u;\n'
        '                    for (uint32_t o = 0; o < mLen; o += 4u) { uint32_t w = 0; memcpy(&w, buf + o, 4u); qb[(mOff + 4u + o) / 4u] = w; }\n'
        '                    wrQ(mOff, mLen); kick();\n'
        '                    stageOut = 6u;\n'
        '                    for (unsigned k = 0; k < 200u; ++k) { if (rdQ(mOff) == 0u) { stageOut = 7u; ok = true; break; } IOSleep(1); }\n'
        '                    if (!ok) wrQ(mOff, 0u);\n'
        '                } while (false);\n'
        '                qmap->release(); imap->release();\n'
        '                return ok;\n'
        '            };\n'
        '            uint32_t qSt = 0u;\n'
        '            if (sendAossAcd(true, qSt)) {\n'
        '                __atomic_store_n(&Nt01Hwsched::gGpuAcdStage, qSt, __ATOMIC_RELAXED);\n'
        '                static constexpr uint32_t kTbAcd[12] = {\n'
        '                    0xc82f5ffdu, 0xc82c5ffdu, 0xc02e5ffdu, 0xc02d5ffdu,\n'
        '                    0xc02a5ffdu, 0x882c5ffdu, 0x882a5ffdu, 0x882a5ffdu,\n'
        '                    0x882a5ffdu, 0x882a5ffdu, 0x882a5ffdu, 0x882a5ffdu\n'
        '                };\n'
        '                uint32_t acdFeatId = 12u;\n'
        '                uint32_t featMsg[4] = { 0x40bu, 12u, 1u, 0u };\n'
        '                for (unsigned j = 14; j < 20; ++j) tableTrace[j] = 0;\n'
        '                bool fOk = sendHfiTable(io, featMsg, 4u, preSeq++, 14u);\n'
        '                uint32_t fErr = tableTrace[17] | (tableTrace[19] << 16);\n'
        '                bool tOk = false; uint32_t tErr = 0u;\n'
        '                if (fOk && fErr == 0u) {\n'
        '                    static uint32_t acdPkt[37];\n'
        '                    bzero(acdPkt, sizeof(acdPkt));\n'
        '                    acdPkt[0] = (37u << 8) | 7u;\n'
        '                    acdPkt[1] = 1u; acdPkt[2] = 0x1ffeu; acdPkt[3] = 1u; acdPkt[4] = 12u;\n'
        '                    for (unsigned k = 0; k < 12u; ++k) acdPkt[5u + k] = kTbAcd[k];\n'
        '                    for (unsigned j = 14; j < 20; ++j) tableTrace[j] = 0;\n'
        '                    tOk = sendHfiTable(io, acdPkt, 37u, preSeq++, 14u);\n'
        '                    tErr = tableTrace[17] | (tableTrace[19] << 16);\n'
        '                }\n'
        '                if (fOk && fErr == 0u && tOk && tErr == 0u) {\n'
        '                    __atomic_store_n(&Nt01Hwsched::gGpuAcdState, 2u, __ATOMIC_RELAXED);\n'
        '                } else {\n'
        '                    __atomic_store_n(&Nt01Hwsched::gGpuAcdState, 3u, __ATOMIC_RELAXED);\n'
        '                    uint32_t revSt = 0u; (void)sendAossAcd(false, revSt);\n'
        '                }\n'
        '                IOLog("NT01_GMU_ACD qmp=%u feat=%u fok=%u ferr=0x%x tok=%u terr=0x%x st=%u\\n",\n'
        '                      qSt, acdFeatId, unsigned(fOk), fErr, unsigned(tOk), tErr,\n'
        '                      __atomic_load_n(&Nt01Hwsched::gGpuAcdState, __ATOMIC_RELAXED));\n'
        '            } else {\n'
        '                __atomic_store_n(&Nt01Hwsched::gGpuAcdStage, qSt, __ATOMIC_RELAXED);\n'
        '                __atomic_store_n(&Nt01Hwsched::gGpuAcdState, 1u, __ATOMIC_RELAXED);\n'
        '                IOLog("NT01_GMU_ACD qmp_fail=%u\\n", qSt);\n'
        '            }\n'
        '        }\n'
        '    }\n'
        '    {\n'
        '        unsigned noIfpc1 = 0u, noIfpc2 = 0u;\n'
        '        PE_parse_boot_argn("nt01-no-ifpc", &noIfpc1, sizeof(noIfpc1));\n'
        '        PE_parse_boot_argn("tb321fu-gpu-no-ifpc", &noIfpc2, sizeof(noIfpc2));\n'
        '        if (noIfpc1 == 0u && noIfpc2 == 0u) {\n'
        '            uint32_t ifpcMsg[4] = { 0x40bu, 9u, 1u, 0x1680u };\n'
        '            for (unsigned j = 14; j < 20; ++j) tableTrace[j] = 0;\n'
        '            bool iOk = sendHfiTable(io, ifpcMsg, 4u, preSeq++, 14u);\n'
        '            uint32_t iErr = tableTrace[17] | (tableTrace[19] << 16);\n'
        '            if (iOk && iErr == 0u) {\n'
        '                __atomic_store_n(&Nt01Hwsched::gGpuIfpcReady, 1u, __ATOMIC_RELEASE);\n'
        '            }\n'
        '            IOLog("NT01_GMU_IFPC_FEAT ok=%u err=0x%x ready=%u\\n",\n'
        '                  unsigned(iOk), iErr,\n'
        '                  __atomic_load_n(&Nt01Hwsched::gGpuIfpcReady, __ATOMIC_RELAXED));\n'
        '        }\n'
        '    }\n'
        '    static constexpr uint32_t bail[]={0x40b,17,1,0},core[]={0x20e,0},context[]={0x30c,121,0};\n'
        '    const uint32_t *msgList[]={bail,core,context};const unsigned counts[]={4,2,3};\n'
        '    coreTrace[0]=1;\n'
        '    for(unsigned i=0;i<3;i++){\n'
        '        for(unsigned j=14;j<20;j++)tableTrace[j]=0;\n'
        '        bool ok=sendHfiTable(io,msgList[i],counts[i],preSeq++,14,i==2);\n'
        '        unsigned at=2+5*i;\n'
        '        for(unsigned j=0;j<4;j++)coreTrace[at+j]=tableTrace[14+j];\n'
        '        coreTrace[at+4]=tableTrace[19];\n'
        '        if(!ok || tableTrace[19] || (i==2 && (tableTrace[17]>1 || ((tableTrace[15]>>8)&255)!=4)))break;\n'
        '        coreTrace[1]=i+1;\n'
        '    }\n'
        '    if(coreTrace[1]==3 && coreTrace[17]){\n'
        '        static constexpr uint32_t bin[]={0x40d,117,1,0x2710f}, aqe[]={0x40b,29,1,0};\n'
        '        const uint32_t *messages[]={bin, aqe};\n'
        '        unsigned next=preSeq;'
    )
    if ("static void probeGxAndHwsched(" not in gv_txt or "    uint32_t bw[160];\n" not in gv_txt or
        old_hw_preempt not in gv_txt or old_pwr_cnt_en not in gv_txt or old_pre_core not in gv_txt):
        raise SystemExit("Failed patching Nt01GmuGetValue.inc: expected anchors not found")
    gv_txt = gv_txt.replace(
        "static void probeGxAndHwsched(",
        "static __attribute__((noinline)) void probeGxAndHwsched(",
        1,
    ).replace(
        "    uint32_t bw[160];\n",
        "    static uint32_t bw[160];\n",
        1,
    ).replace(
        old_hw_preempt,
        new_hw_preempt,
        1,
    ).replace(
        old_pwr_cnt_en,
        new_pwr_cnt_en,
        1,
    ).replace(
        old_pre_core,
        new_pre_core,
        1,
    )
    gv_inc.write_text(gv_txt, encoding="utf-8")
    if os.environ.get("TB321FU_LPASS") == "1":
        mgr = ov / "manager"
        for file, expected in {
            "AdspTransport.inc":"51b45f1ac31264185830b42fc3db329d8fcadd13a14cf10a26df88fb50803182",
            "BcmReadTransport.inc":"97ffedc334bc39d38aef076b0e46148c6a5cb58b9f347a6afb99726fbeb0fd9b",
        }.items():
            if hashlib.sha256((mgr/file).read_bytes()).hexdigest() != expected:
                raise SystemExit("Recheck TB321FU ACTIVE0 arbitration for "+file)
        patch = Path(os.environ["UNIXNU_DEVICE"])/"patches/xnu/tb321fu-lpass-vote.patch"
        subprocess.run(["patch","-s","-F","0","-p1","-i",str(patch)],cwd=mgr,check=True)
    # The stock NT01 wifi qualification changes voltages. Only build the
    # survey transport here. It cannot issue a write command to a regulator.
    integration = ov / 'integration'
    for source, expected in {
        integration/'Nt01DisplayCmdDb.cpp':'99a72fed3a893f83f63524cdcfd0b8b248351c074f29e72463afb496a5b8eca0',
        QVANISE/'wifi/Nt01WifiPower.inc':'f1df9a90e6aefc3a5b5e6b69a9b76b714b672ae16f90aeb12b18c1c7a0ea2f05',
        QVANISE/'wifi/Nt01WifiRails.h':'15da52f9ed2d0129c13b662c9bb78a6984ced2f01fe16fc5108bfcdd12d1cefa',
        ov/'manager/Nt01VrmRead.h':'4c0d24947c2e0f163498d16f9fa04fb43d675025a6c260108ec5084e76f56196',
    }.items():
        if hashlib.sha256(source.read_bytes()).hexdigest()!=expected:
            raise SystemExit('Check WCN survey transport: '+source.name)
    shutil.copy2(QVANISE/'wifi/Nt01WifiPower.inc',integration)
    patch=Path(os.environ['UNIXNU_DEVICE'])/'patches/xnu/tb321fu-wcn-query.patch'
    subprocess.run(['patch','-s','-F','0','-p1','-i',str(patch)],cwd=integration,check=True)
    wcn=(integration/'Nt01WifiPower.inc').read_text()
    if any(token in wcn for token in ('Operation::Write','bus.write','makeVotes','wifiWriteId')):
        raise SystemExit('WCN survey must be query-only')
    radio=os.environ.get('TB321FU_WCN','0')
    if radio not in tuple(map(str,range(23))):
        raise SystemExit('Unknown WCN build mode')
    bt=os.environ.get('TB321FU_BT','0')
    if bt!='0' and (bt,radio) not in (('1','0'),('2','1'),('3','1'),('4','0'),('5','0'),('6','1'),('7','1'),('8','1'),('9','1'),('10','0'),('11','1')):
        raise SystemExit('Isolate Bluetooth test')
    if radio!='0':
        if os.environ.get("TB321FU_USB","0")!='0' or os.environ.get("TB321FU_LPASS","0")!='0':
            raise SystemExit('Isolate WCN test')
        board=Path(os.environ['UNIXNU_DEVICE'])
        for legacy_helper in ('scripts/prepare-tb321fu-radio.py', 'scripts/check-tb321fu-pcie.py'):
            if not (board / legacy_helper).is_file():
                raise SystemExit(f'TB321FU_WCN={radio} is a legacy iPadOS 17 Stage 5 survey mode ({legacy_helper} omitted in macOS 27.3 release repo)')
        subprocess.run([sys.executable,str(board/'scripts/prepare-tb321fu-radio.py')],check=True)
        subprocess.run([sys.executable,str(board/'scripts/check-tb321fu-pcie.py')],check=True)
        shutil.copy2(board/'package/Tb321fuWcnPower.h',integration)
        if int(bt)>=2:
            header=integration/'Tb321fuWcnPower.h'
            header.write_text('#define TB321FU_BT_RAILS 1\n'+header.read_text())
        patch=board/'patches/xnu/tb321fu-wcn-power.patch'
        subprocess.run(['patch','-s','-F','0','-p1','-i',str(patch)],cwd=integration,check=True)
        # Each active build admits exactly one boot argument. Both the
        # address resolver and the command sender must agree on the mode.
        for file,guard in (('Nt01DisplayCmdDb.cpp','wcnMode'),('Nt01WifiPower.inc','mode')):
            path=integration/file
            src=path.read_text()
            if src.count(guard+'==3')!=1:raise SystemExit('wireless gate changed: '+file)
            check_arg=guard+'=='+str(int(radio)+2)
            if int(bt)>=2:
                key='wcnMode=0,wcnSeconds=0' if guard=='wcnMode' else 'mode=0,seconds=0'
                if src.count(key)!=1:raise SystemExit('BT argument gate changed')
                src=src.replace(key,key+',btMode=0')
                check_arg+=' && PE_parse_boot_argn("tb-bt",&btMode,sizeof btMode) && btMode=='+bt
            path.write_text(src.replace(guard+'==3',check_arg))
    return ov


def build_staged_accelerator(cxx_rec: Path) -> list[Path]:
    """Build NativeAdrenoAccelerator.late.o + original accelerator base bindings."""
    macos27 = (os.environ.get("UNIXNU_XNU_TARGET") == "macosx" and
               os.environ.get("UNIXNU_IPSW_BUILD") == "26C5035r" and
               os.environ.get("UNIXNU_XNU_ARCH") == "arm64e")
    if macos27:
        plan_path = UNIXNU_CORE / "scripts/data/ioaccelerator-base-abi-26C5035r.json"
        plan = json.loads(plan_path.read_text())
        base = plan["base_class"]
        service_entries = 272
        if plan["operational_overrides"] or plan["instance_bytes"] != 136 or plan["virtual_entries"] != service_entries:
            raise SystemExit("Unexpected 26C5035r IOAccelerator ABI plan")
    else:
        plan_path = UNIXNU_CORE / "scripts/data/ioaccelerator-base-abi.json"
        plan = json.loads(plan_path.read_text())
        base = "IOAcceleratorES"
        service_entries = 168
        if plan["operational_overrides"] or plan["instance_bytes"] != 136 or plan["virtual_entries"] != service_entries:
            raise SystemExit("Unexpected 21H461 IOAcceleratorES ABI plan")

    src = UNIXNU_CORE / "drivers/Adreno740/NativeAdrenoAccelerator.cpp"
    obj = WORK / "NativeAdrenoAccelerator.o"
    flags = [
        f"-I{UNIXNU_CORE}/drivers/Adreno740",
        f"-I{UNIXNU_CORE}/drivers/AdrenoMetal",
        f"-I{ROOT}/.cache/xnu-work/osfmk",
        "-Wall", "-Wextra", "-Werror",
        "-Wno-unused-parameter", "-Wno-unnecessary-virtual-specifier",
        "-Wno-c99-designator", "-Wno-reorder-init-list",
        "-Wno-deprecated-enum-enum-conversion", "-Wno-overloaded-virtual",
    ]
    compile_from_record(cxx_rec, src, obj, flags)

    raw = obj.read_bytes()
    im = macho(raw)
    st = next(p for c, p, _ in im["commands"] if c == 2)
    at, count, strings, _ = struct.unpack_from("<4I", raw, st + 8)
    undefined = set()
    for k in range(count):
        ix, kind, _, _, _ = struct.unpack_from("<IBBHQ", raw, at + k * 16)
        name = raw[strings + ix : raw.index(b"\0", strings + ix)].decode()
        if kind == 1 and f"{len(base)}{base}" in name:
            undefined.add(name)

    mangled = f"{len(base)}{base}"
    bindings = {
        f"__ZN{mangled}C2EPK11OSMetaClass": int(plan["protected_compatible_constructor_aliases"][0], 16),
        f"__ZN{mangled}D2Ev": int(plan["nondeleting_destructor"], 16),
        f"__ZN{mangled}10gMetaClassE": int(plan["metaclass"], 16),
    }
    extra = undefined - set(bindings)
    if extra or not (undefined & set(bindings)):
        raise SystemExit(f"Unexpected {base} imports: {sorted(extra)}")

    asm = WORK / "ioaccelerator-bindings.S"
    sdk = Path(os.environ.get("UNIXNU_IOS_SDKROOT", str(WORKSPACE_DIR / "clt-ios-toolchain/iPhoneOS.sdk")))
    try:
        sdk = Path(subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip())
    except Exception:
        pass
    target_triple = os.environ.get(
        "UNIXNU_TARGET_TRIPLE",
        f"{os.environ.get('UNIXNU_XNU_ARCH', 'arm64')}-apple-ios{os.environ.get('UNIXNU_IOS_VERSION', '17.0')}",
    )
    clang = shutil.which("clang") or "/Library/Developer/CommandLineTools/usr/bin/clang"
    clean_env = {k: v for k, v in os.environ.items() if k != "SDKROOT"}
    if macos27:
        slide = int(plan["collection_slide"], 16)
        text, addresses = ".text\n.p2align 2\n", ""
        for n, a in sorted(bindings.items()):
            if n not in undefined:
                continue
            if n.endswith("gMetaClassE"):
                addresses += f".globl {n}\n.set {n}, {a + slide:#x}\n"
            else:
                addresses += f".globl {n}.original\n.set {n}.original, {a + slide:#x}\n"
                text += f".globl {n}\n{n}:\n bti c\n b {n}.original\n"
        asm.write_text(text)
        addresses_path = WORK / "ioaccelerator-addresses.S"
        addresses_path.write_text(addresses)
        bind_objs = []
        for stem, path in (("ioaccelerator-bindings", asm), ("ioaccelerator-addresses", addresses_path)):
            out_obj = WORK / (stem + ".o")
            subprocess.run([clang, "-target", target_triple, "-isysroot", str(sdk), "-c", str(path), "-o", str(out_obj)],
                           check=True, env=clean_env)
            bind_objs.append(out_obj)
    else:
        asm.write_text("".join(f".globl {n}\n.set {n}, {a:#x}\n" for n, a in sorted(bindings.items()) if n in undefined))
        bind_obj = WORK / "ioaccelerator-bindings.o"
        subprocess.run(
            [clang, "-target", "arm64-apple-ios17.0", "-isysroot", str(sdk), "-c", str(asm), "-o", str(bind_obj)],
            check=True, env=clean_env,
        )
        bind_objs = [bind_obj]

    llvm_objcopy = shutil.which("llvm-objcopy") or "/opt/homebrew/opt/llvm/bin/llvm-objcopy"
    late = WORK / "NativeAdrenoAccelerator.late.o"
    subprocess.run(
        [
            llvm_objcopy,
            "--remove-section=__DATA,__mod_init_func",
            "--globalize-symbol=__GLOBAL__sub_I_NativeAdrenoAccelerator.cpp",
            str(obj),
            str(late),
        ],
        check=True,
    )
    return [late, *bind_objs]


def main() -> None:
    c_rec = ROOT / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/bsd_init.o.json"
    cxx_rec = ROOT / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"

    trace_hash = hashlib.sha256()
    for p in sorted((UNIXNU_CORE / "drivers/Adreno740").glob("Native*")):
        if p.is_file():
            trace_hash.update(p.name.encode())
            trace_hash.update(p.read_bytes())
    trace_id = trace_hash.hexdigest()[:16]

    build_cpu_count(cxx_rec)
    gmu_ov = prepare_tb321fu_gmu_overrides()
    objs: list[Path] = []

    # 1. Generic C kits (ArmSmmu4K with qvanise ArmSmmu4KContext.c, AdrenoPM4, AdrenoFirmware)
    kit_c_flags = [
        f"-I{QVANISE}/adreno-nt01",
        f"-I{QVANISE}/package",
        f"-I{UNIXNU_CORE}/kits/ArmSmmu4K",
        f"-I{UNIXNU_CORE}/kits/AdrenoPM4",
        f"-I{UNIXNU_CORE}/kits/AdrenoFirmware",
        f"-I{ROOT}/.cache/xnu-work/osfmk",
        "-Wno-error",
    ]
    c_sources: list[tuple[Path, str]] = []
    for p in sorted((UNIXNU_CORE / "kits/ArmSmmu4K").glob("ArmSmmu4K*.c")):
        if p.name == "ArmSmmu4KContext.c":
            continue
        c_sources.append((p, p.stem + ".kit.o"))
    c_sources.append((QVANISE / "adreno-nt01/ArmSmmu4KContext.c", "ArmSmmu4KContext.kit.o"))
    c_sources.append((QVANISE / "package/QcomRpmh.c", "QcomRpmh.kit.o"))
    c_sources.append((UNIXNU_CORE / "kits/AdrenoPM4/AdrenoPM4.c", "AdrenoPM4.kit.o"))
    for name in ("AdrenoFirmware.c", "AdrenoHfi.c", "AdrenoHfiStartup.c", "AdrenoHfiVotes.c"):
        p = UNIXNU_CORE / "kits/AdrenoFirmware" / name
        if p.is_file():
            c_sources.append((p, p.stem + ".kit.o"))

    for src, oname in c_sources:
        objs.append(compile_from_record(c_rec, src, WORK / oname, kit_c_flags, opt="-Oz"))

    # Compatibility header for XNU 10063 (21H461) missing XNU 11417/12377 GPU-role helpers.
    # The arm64e macOS 27.3 headers already declare task_get_gpu_role().
    macos27_build = (os.environ.get("UNIXNU_XNU_TARGET") == "macosx" and
                     os.environ.get("UNIXNU_IPSW_BUILD") == "26C5035r" and
                     os.environ.get("UNIXNU_XNU_ARCH") == "arm64e")
    compat_h = WORK / "xnu10063_gpu_compat.h"
    compat_h.write_text(
        "#pragma once\n"
        "#include <stdint.h>\n"
        "#include <kern/task.h>\n"
        "#ifndef PRIO_DARWIN_GPU_DENY\n"
        "#define PRIO_DARWIN_GPU_DENY       0x1\n"
        "#define PRIO_DARWIN_GPU_ALLOW      0x2\n"
        "#define PRIO_DARWIN_GPU_BACKGROUND 0x4\n"
        "#define PRIO_DARWIN_GPU_UTILITY    0x8\n"
        "#endif\n"
        + ("" if macos27_build else
           "static inline int32_t task_get_gpu_role(task_t t) { (void)t; return PRIO_DARWIN_GPU_ALLOW; }\n")
    )

    # Create a single unified header+source staging directory so EVERY translation unit sees
    # the exact same NativeAdrenoSubmit.h / NativeAdrenoGpuContext.h / NativeAdrenoVm.h layout
    # (zero C++ ODR / struct-layout skew between core Adreno740 and qvanise adreno-nt01).
    merged = WORK / "adreno_merged"
    if merged.exists():
        shutil.rmtree(merged)
    merged.mkdir(parents=True)
    for h in (UNIXNU_CORE / "drivers/Adreno740").glob("*.h"):
        shutil.copy2(h, merged / h.name)
    for h in (UNIXNU_CORE / "drivers/Adreno740").glob("*.inc"):
        shutil.copy2(h, merged / h.name)
    for h in (QVANISE / "adreno-nt01").glob("*.h"):
        shutil.copy2(h, merged / h.name)

    # 2. Generic Adreno740 C++ core + qvanise adreno-nt01 overrides (all compiled against -I{merged})
    adreno_flags = [
        f"-include", str(compat_h),
        f"-I{merged}",
        f"-I{UNIXNU_CORE}/kits/AdrenoFirmware",
        f"-I{UNIXNU_CORE}/kits/AdrenoPM4",
        f"-I{UNIXNU_CORE}/kits/ArmSmmu4K",
        f"-I{UNIXNU_CORE}/drivers/GopFramebuffer",
        f"-I{ROOT}/.cache/xnu-work/osfmk",
        f"-DNATIVE_GPU_BUILD_ID=0x{trace_id}ULL",
        "-Wno-error",
    ]
    base_cpp_names = [
        "NativeAdrenoBoard.cpp",
        "NativeAdrenoFirmware.cpp",
        "NativeAdrenoPool.cpp",
        "NativeAdrenoPreempt.cpp",
        "NativeAdrenoRing.cpp",
        "NativeAdrenoSha256.cpp",
        "NativeAdrenoSmmuContext.cpp",
        "NativeAdrenoSmmuMemory.cpp",
        "NativeAdrenoTimer.cpp",
    ]
    for name in base_cpp_names:
        src = merged / name
        shutil.copy2(UNIXNU_CORE / "drivers/Adreno740" / name, src)
        objs.append(compile_from_record(cxx_rec, src, WORK / (src.stem + ".o"), adreno_flags, opt="-O2"))

    # Patch merged NativeAdrenoABI.h & NativeAdrenoUserClient.h to add 3872-byte NativeAdrenoAbiSubmitScoped (160 buffers)
    abi_h = merged / "NativeAdrenoABI.h"
    abi_txt = abi_h.read_text(encoding="utf-8")
    abi_anchor = "struct NativeAdrenoAbiMetadata {"
    abi_scoped = (
        "enum {\n"
        "    NativeAdrenoAbiScopedMaxBuffers = 160,\n"
        "    NativeAdrenoSubmitScopedImports = 0x80000000u,\n"
        "    NativeAdrenoSubmitScopedImportMask = 0x0000ffffu\n"
        "};\n"
        "struct NativeAdrenoAbiSubmitScoped {\n"
        "    uint32_t buffer_count;\n"
        "    uint32_t reserved;\n"
        "    uint64_t queue;\n"
        "    uint64_t wait_fence;\n"
        "    uint64_t wait_timeout_ns;\n"
        "    NativeAdrenoAbiSubmitBuffer buffers[NativeAdrenoAbiScopedMaxBuffers];\n"
        "};\n"
        "#if defined(__cplusplus)\n"
        "static_assert(sizeof(NativeAdrenoAbiSubmitScoped) == 3872, \"ABI submit scoped layout\");\n"
        "#endif\n"
        + abi_anchor
    )
    if abi_anchor not in abi_txt:
        raise SystemExit("Failed patching NativeAdrenoABI.h: NativeAdrenoAbiMetadata anchor not found")
    abi_h.write_text(abi_txt.replace(abi_anchor, abi_scoped, 1), encoding="utf-8")

    uch_h = merged / "NativeAdrenoUserClient.h"
    uch_txt = uch_h.read_text(encoding="utf-8")
    uch_req_anchor = "    NativeAdrenoAbiSubmit submit_request_{};   /* the submit request as copied in, for the same reason */\n"
    uch_req_new = (
        uch_req_anchor
        + "    NativeAdrenoAbiSubmitScoped submit_scoped_request_{}; /* 3872-byte scoped submit off kernel stack */\n"
    )
    uch_fn_anchor = "    IOReturn submit(const NativeAdrenoAbiSubmit *,NativeAdrenoAbiSubmitReply *,\n        const NativeAdrenoRingClock *);\n"
    uch_fn_new = (
        uch_fn_anchor
        + "    IOReturn submitScoped(const NativeAdrenoAbiSubmitScoped *,NativeAdrenoAbiSubmitReply *,\n"
        + "        const NativeAdrenoRingClock *);\n"
    )
    if uch_req_anchor not in uch_txt or uch_fn_anchor not in uch_txt:
        raise SystemExit("Failed patching NativeAdrenoUserClient.h: submit anchors not found")
    uch_h.write_text(
        uch_txt.replace(uch_req_anchor, uch_req_new, 1).replace(uch_fn_anchor, uch_fn_new, 1),
        encoding="utf-8",
    )

    # Adapt NativeAdrenoUserClient.cpp to qvanise's NativeAdrenoSubmit.h + enable 'STAT' flag + 3872B submitScoped
    uc_src = merged / "NativeAdrenoUserClient.cpp"
    uc_txt = (UNIXNU_CORE / "drivers/Adreno740/NativeAdrenoUserClient.cpp").read_text(encoding="utf-8")
    uc_replacements = [
        (
            "        NativeAdrenoParamsSubmitManifest | NativeAdrenoParamsSubmitManifestSeed |\n"
            "        (statusPageEnabled()?NativeAdrenoParamsStatusPage:0u)|\n",
            "        (statusPageEnabled()?NativeAdrenoParamsStatusPage:0u)|\n",
        ),
        (
            "    NativeAdrenoWriteTarget target{};\n"
            "    if(!vm_->describeSurfaceTarget(e->mapped,&target))return kIOReturnSuccess;\n"
            "    reply->gen=submit_->querySurfaceGen(target.first_pa,target.mid_pa,target.last_pa,target.byte_len);\n"
            "    return kIOReturnSuccess;\n",
            "    (void)e;\n    return kIOReturnUnsupported;\n",
        ),
        (
            "    if(entry->memory.imported())submit_->trackImportedSurfaceMap(&entry->memory);\n",
            "",
        ),
        (
            "        if(entry->memory.imported())submit_->trackImportedSurfaceUnmap(&entry->memory);\n",
            "",
        ),
        (
            "    submit_->nextIsCompositor(stats_slot_==0);\n"
            "    submit_->nextPriority(submitPriority());\n"
            "    submit_->nextRole(task_get_gpu_role(current_task()));\n"
            "    const IOReturn status=submit_->submit(vm_,buffers,request->buffer_count,\n"
            "        queue_base_+request->queue,&fence,clock,manifest);\n",
            "    (void)manifest;\n"
            "    submit_->nextPriority(submitPriority());\n"
            "    submit_->nextRole(task_get_gpu_role(current_task()));\n"
            "    const IOReturn status=submit_->submit(vm_,buffers,request->buffer_count,\n"
            "        queue_base_+request->queue,&fence,clock);\n",
        ),
        (
            "IOReturn NativeAdrenoUserClient::submitInner(",
            "IOReturn NativeAdrenoUserClient::submitScoped(const NativeAdrenoAbiSubmitScoped *request,\n"
            "    NativeAdrenoAbiSubmitReply *reply,const NativeAdrenoRingClock *clock)\n"
            "{\n"
            "    if(!request || !reply)return kIOReturnBadArgument;reply->fence=0;\n"
            "    if(!open_)return kIOReturnNotReady;\n"
            "    if(!request->buffer_count || request->buffer_count>NativeAdrenoAbiMaxBuffers)\n"
            "        return nativeAdrenoSubmitRejected(kIOReturnBadArgument,NativeAdrenoSubmitRequest,\n"
            "            UINT32_MAX,0,0,request->buffer_count,0,0,request->reserved);\n"
            "    if(request->reserved & ~(NativeAdrenoSubmitScopedImports|NativeAdrenoSubmitScopedImportMask))\n"
            "        return nativeAdrenoSubmitRejected(kIOReturnBadArgument,NativeAdrenoSubmitRequest,\n"
            "            UINT32_MAX,0,0,request->buffer_count,0,0,request->reserved);\n"
            "    if(request->reserved & NativeAdrenoSubmitScopedImports) {\n"
            "        const uint32_t import_count=request->reserved & NativeAdrenoSubmitScopedImportMask;\n"
            "        if(request->buffer_count+import_count>NativeAdrenoAbiScopedMaxBuffers)\n"
            "            return nativeAdrenoSubmitRejected(kIOReturnBadArgument,NativeAdrenoSubmitRequest,\n"
            "                UINT32_MAX,0,0,request->buffer_count,import_count,0,request->reserved);\n"
            "        for(uint32_t i=0;i<import_count;++i) {\n"
            "            const NativeAdrenoAbiSubmitBuffer &imp=request->buffers[request->buffer_count+i];\n"
            "            if(imp.iova!=0 || (imp.bytes!=1 && imp.bytes!=3))\n"
            "                return nativeAdrenoSubmitRejected(kIOReturnBadArgument,NativeAdrenoSubmitRequest,\n"
            "                    request->buffer_count+i,imp.handle,imp.iova,imp.bytes,0,0,request->reserved);\n"
            "            Entry *entry=find(imp.handle);\n"
            "            if(!entry || !entry->mapped_state)\n"
            "                return nativeAdrenoSubmitRejected(kIOReturnBadArgument,NativeAdrenoSubmitHandle,\n"
            "                    request->buffer_count+i,imp.handle,imp.iova,imp.bytes,\n"
            "                    entry?entry->iova:0,entry?entry->memory.bytes():0,entry?1:0);\n"
            "        }\n"
            "    } else if(request->reserved) {\n"
            "        return nativeAdrenoSubmitRejected(kIOReturnBadArgument,NativeAdrenoSubmitRequest,\n"
            "            UINT32_MAX,0,0,request->buffer_count,0,0,request->reserved);\n"
            "    }\n"
            "    NativeAdrenoAbiSubmit &base=submit_request_;\n"
            "    base.buffer_count=request->buffer_count;\n"
            "    base.reserved=0;\n"
            "    base.queue=request->queue;\n"
            "    base.wait_fence=request->wait_fence;\n"
            "    base.wait_timeout_ns=request->wait_timeout_ns;\n"
            "    memcpy(base.buffers,request->buffers,size_t(request->buffer_count)*sizeof(NativeAdrenoAbiSubmitBuffer));\n"
            "    return submitInner(&base,nullptr,reply,clock);\n"
            "}\n"
            "IOReturn NativeAdrenoUserClient::submitInner(",
        ),
        (
            "    if(input_size!=expected_in || output_size!=expected_out) {\n"
            "        if(method==NativeAdrenoMethodSubmit || method==NativeAdrenoMethodSubmitManifest)\n",
            "    const bool submit_scoped=(method==NativeAdrenoMethodSubmit && input_size==sizeof(NativeAdrenoAbiSubmitScoped));\n"
            "    if((!submit_scoped && input_size!=expected_in) || output_size!=expected_out) {\n"
            "        if(method==NativeAdrenoMethodSubmit || method==NativeAdrenoMethodSubmitManifest)\n",
        ),
        (
            "    case NativeAdrenoMethodSubmit: {\n"
            "        NativeAdrenoAbiSubmit &request=submit_request_;\n"
            "        memcpy(&request,input,sizeof(request));\n"
            "        NativeAdrenoAbiSubmitReply reply{};\n"
            "        status=submit(&request,&reply,clock);\n"
            "        if(!status)memcpy(output,&reply,sizeof(reply));\n"
            "        break;\n"
            "    }\n",
            "    case NativeAdrenoMethodSubmit: {\n"
            "        NativeAdrenoAbiSubmitReply reply{};\n"
            "        if(submit_scoped) {\n"
            "            NativeAdrenoAbiSubmitScoped &request=submit_scoped_request_;\n"
            "            memcpy(&request,input,sizeof(request));\n"
            "            status=submitScoped(&request,&reply,clock);\n"
            "        } else {\n"
            "            NativeAdrenoAbiSubmit &request=submit_request_;\n"
            "            memcpy(&request,input,sizeof(request));\n"
            "            status=submit(&request,&reply,clock);\n"
            "        }\n"
            "        if(!status)memcpy(output,&reply,sizeof(reply));\n"
            "        break;\n"
            "    }\n",
        ),
    ]
    for old, new in uc_replacements:
        if old not in uc_txt:
            raise SystemExit(f"Failed adapting NativeAdrenoUserClient.cpp: missing pattern:\n{old}")
        uc_txt = uc_txt.replace(old, new, 1)
    uc_src.write_text(uc_txt, encoding="utf-8")
    objs.append(compile_from_record(cxx_rec, uc_src, WORK / "NativeAdrenoUserClient.o", adreno_flags, opt="-O2"))

    # Patch trailing `bool coherent` parameter in qvanise NativeAdrenoMemory.cpp to match NativeAdrenoMemory.h
    mem_ov = merged / "NativeAdrenoMemory.cpp"
    mem_txt = (QVANISE / "adreno-nt01/NativeAdrenoMemory.cpp").read_text(encoding="utf-8")
    mem_txt = mem_txt.replace(
        "IOReturn NativeAdrenoMemory::prepareSystem(size_t bytes,bool write_combined,NativeAdrenoSystemPages *out,unsigned bits)\n{",
        "IOReturn NativeAdrenoMemory::prepareSystem(size_t bytes,bool write_combined,NativeAdrenoSystemPages *out,unsigned bits,bool coherent)\n{ (void)coherent;",
    ).replace(
        "IOReturn NativeAdrenoMemory::allocateSystem(size_t bytes,unsigned bits,size_t budget,bool write_combined,NativeAdrenoSystemPages *prepared)\n{",
        "IOReturn NativeAdrenoMemory::allocateSystem(size_t bytes,unsigned bits,size_t budget,bool write_combined,NativeAdrenoSystemPages *prepared,bool coherent)\n{ (void)coherent;",
    )
    mem_ov.write_text(mem_txt, encoding="utf-8")

    # Patch NativeAdrenoVm::acquireImported signature in qvanise NativeAdrenoVm.cpp to match NativeAdrenoVm.h
    vm_ov = merged / "NativeAdrenoVm.cpp"
    vm_txt = (QVANISE / "adreno-nt01/NativeAdrenoVm.cpp").read_text(encoding="utf-8")
    old_acq = "IOReturn NativeAdrenoVm::acquireImported()\n{"
    new_acq = "IOReturn NativeAdrenoVm::acquireImported(const uint64_t *retiring_vm_next,size_t retiring_count)\n{ (void)retiring_vm_next; (void)retiring_count;"
    if old_acq not in vm_txt:
        raise SystemExit("Failed adapting NativeAdrenoVm.cpp: acquireImported not found")
    vm_txt = vm_txt.replace(old_acq, new_acq, 1)
    vm_txt = vm_txt.replace('#include "NativeAdrenoVm.h"', '''#include "NativeAdrenoVm.h"
extern "C" void tb321fu_vm_event(unsigned, uint64_t, uint64_t, unsigned, unsigned);''', 1)
    for method, removed in (('insert', 0), ('erase', 1)):
        marker = f'NativeAdrenoVm::{method}(Mapping *record)\n{{'
        if vm_txt.count(marker) != 1:
            raise SystemExit('Missing VM tracking site: ' + method)
        vm_txt = vm_txt.replace(marker, marker +
            '\n    if (record->memory) tb321fu_vm_event(asid(), record->iova, record->memory->bytes(), kindOf(record->memory,record->permissions), '
            + str(removed) + ');')
    vm_ov.write_text(vm_txt, encoding="utf-8")

    nt01_adreno = [
        ("NativeAdrenoPublish.cpp", "-Oz"),
        ("NativeAdrenoGpuContext.cpp", "-Oz"),
        ("NativeAdrenoSubmit.cpp", "-Oz"),
        ("NativeAdrenoSmmuService.cpp", "-O2"),
        ("NativeAdrenoCpu.cpp", "-O2"),
    ]
    poster=os.environ.get('TB321FU_POSTER_STATS','0')
    if poster not in ('0','1') or (poster=='1' and (os.environ.get('TB321FU_LPASS')!='1' or
            any(os.environ.get('TB321FU_'+key,'0')!='0' for key in
                ('APP_TIMES','APP_CLIENTS','QDESK_AB','GPU_WAKE_TEST','FENCE_STATUS','BATTERY_SNAPSHOT')))):
        raise SystemExit('Invalid poster report build')
    for name, opt in nt01_adreno:
        file_flags=adreno_flags
        dst = merged / name
        shutil.copy2(QVANISE / "adreno-nt01" / name, dst)
        if name=="NativeAdrenoPublish.cpp":
            source=dst.read_text()
            note='IOLog("NT01_TU_PROF[%d]: %s'
            if source.count(note)!=1 or source.count('char msg[120]={};')!=1:
                raise SystemExit('Unexpected Metal note source')
            source='extern "C" void tb321fu_metal_note(const char *,unsigned,unsigned);\n'+source.replace(
                note,'tb321fu_metal_note(msg,sizeof msg,proc_selfpid());\n            '+note)
            # Fix 4th GPU context leak: after draining vm on hwsched, ALWAYS unregister the GMU HFI
            # context via forgetVm() even if releaseAll() hit an unreleasable BO or timeout.
            old_close_hw = (
                '            if(vm)nt01_hwsched_drain_vm(vm,2000000);\n'
                '            if(closingCore)status=closingCore->releaseAll(&g.clock,2000000);\n'
                '            if(!status && vm)status=g.submit->forgetVm(vm,&g.clock,2000000);\n'
                '            if(!status && closingSpace)status=g.context->destroyVm(closingSpace);'
            )
            new_close_hw = (
                '            if(vm)nt01_hwsched_drain_vm(vm,2000000);\n'
                '            if(closingCore)status=closingCore->releaseAll(&g.clock,2000000);\n'
                '            if(status)IOLog("NT01_GPU_CLOSE_REL_ERR proc=%s pid=%d rc=0x%x\\n",name_,pid_,status);\n'
                '            if(vm){IOReturn fSt=g.submit->forgetVm(vm,&g.clock,2000000); if(!status)status=fSt;}\n'
                '            if(!status && closingSpace)status=g.context->destroyVm(closingSpace);'
            )
            if old_close_hw not in source:
                raise SystemExit('Unexpected NativeAdrenoPublish.cpp clientClose hwsched teardown')
            source = source.replace(old_close_hw, new_close_hw, 1)

            # Wave 0.5 Phase B: include Tb321fuAdrenoStatusGl*.inc for RO 'STAT' status page,
            # self-contained IOAccelSurface GL broker, variable-size Method 5, and honest vendor/device IDs.
            dev_pkg = Path(os.environ.get("UNIXNU_DEVICE", str(Path(__file__).resolve().parents[1]))).resolve() / "package"
            for inc_name in ("Tb321fuAdrenoStatusGl.inc", "Tb321fuAdrenoStatusGlImpl.inc"):
                shutil.copy2(dev_pkg / inc_name, merged / inc_name)
            pub_patches = [
                (
                    '#include <IOKit/IOUserClient.h>\n',
                    '#include <IOKit/IOUserClient.h>\n#include <libkern/c++/OSData.h>\n',
                    'osdata_inc',
                ),
                (
                    'enum : UInt32 {NativeAdrenoMailboxType=0xC0DE,NativeAdrenoMailboxMagic=0x4d41494c /* \'MAIL\' */};\n',
                    '#include "Tb321fuAdrenoStatusGl.inc"\n'
                    'enum : UInt32 {NativeAdrenoMailboxType=0xC0DE,NativeAdrenoMailboxMagic=0x4d41494c /* \'MAIL\' */};\n',
                    'status_gl_hdr',
                ),
                (
                    '    bool handoffOnly_=false;\n',
                    '    bool handoffOnly_=false;\n'
                    '    bool glSurfaceOnly_=false;\n'
                    '    bool glClosed_=false;\n'
                    '    bool glBrokerUsed_=false;\n'
                    '    task_t owningTask_=nullptr;\n'
                    '    uint32_t surfaceSid_=0;\n'
                    '    void releaseGlSurfaceState();\n'
                    '    IOReturn handleGlSurfaceMethod(uint32_t selector,IOExternalMethodArguments *arguments);\n',
                    'gl_client_fields',
                ),
                (
                    '    void setHandoffOnly() {handoffOnly_=true;}\n',
                    '    void setHandoffOnly() {handoffOnly_=true;}\n'
                    '    void setGlSurfaceOnly(task_t task) {glSurfaceOnly_=true;owningTask_=task;if(task)task_reference(task);}\n',
                    'gl_client_setter',
                ),
                (
                    '            core->setStatsSlot(row);\n',
                    '            core->setStatsSlot(row);\n'
                    '            core->setRenderServer(server);\n',
                    'set_render_server',
                ),
                (
                    'IOReturn AGXDeviceUserClient::clientClose()\n{\n',
                    'IOReturn AGXDeviceUserClient::clientClose()\n{\n'
                    '    if(glSurfaceOnly_) {releaseGlSurfaceState();terminate();return kIOReturnSuccess;}\n',
                    'gl_client_close',
                ),
                (
                    'void AGXDeviceUserClient::free()\n{\n',
                    'void AGXDeviceUserClient::free()\n{\n'
                    '    if(glSurfaceOnly_)releaseGlSurfaceState();\n',
                    'gl_client_free',
                ),
                (
                    '    if(type==NativeAdrenoMailboxType) {\n',
                    '    if(type==NativeAdrenoStatusPageType) {\n'
                    '        if(!__atomic_load_n(&live_,__ATOMIC_ACQUIRE) || !gStatusPageEnabled || !gStatusPage)return kIOReturnNotReady;\n'
                    '        gStatusPage->retain();*memory=gStatusPage;*options=kIOMapAnywhere|kIOMapReadOnly;\n'
                    '        return kIOReturnSuccess;\n'
                    '    }\n'
                    '    if(type==NativeAdrenoMailboxType) {\n',
                    'status_page_map',
                ),
                (
                    'IOReturn AGXDeviceUserClient::externalMethod(uint32_t selector,IOExternalMethodArguments *arguments,\n'
                    '    IOExternalMethodDispatch *,OSObject *target,void *reference)\n'
                    '{\n',
                    'IOReturn AGXDeviceUserClient::externalMethod(uint32_t selector,IOExternalMethodArguments *arguments,\n'
                    '    IOExternalMethodDispatch *,OSObject *target,void *reference)\n'
                    '{\n'
                    '    if(glSurfaceOnly_)return handleGlSurfaceMethod(selector,arguments);\n',
                    'gl_ext_method',
                ),
                (
                    '        {&action,0,sizeof(NativeAdrenoAbiSubmit),0,sizeof(NativeAdrenoAbiSubmitReply)},\n',
                    '        {&action,0,kIOUCVariableStructureSize,0,sizeof(NativeAdrenoAbiSubmitReply)},\n',
                    'submit_var_size',
                ),
                (
                    'extern "C" IOReturn native_adreno_new_user_client(',
                    '#include "Tb321fuAdrenoStatusGlImpl.inc"\n'
                    'extern "C" IOReturn native_adreno_new_user_client(',
                    'status_gl_impl',
                ),
                (
                    '        connection->setHandoffOnly();\n'
                    '        *handler=connection;\n'
                    '        return kIOReturnSuccess;\n'
                    '    }\n',
                    '        connection->setHandoffOnly();\n'
                    '        *handler=connection;\n'
                    '        return kIOReturnSuccess;\n'
                    '    }\n'
                    '    if(owningTask!=kernel_task && (type==NativeAdrenoGlSurfaceOpenType0 || type==NativeAdrenoGlSurfaceOpenType2)) {\n'
                    '        if(macf || resolver!=uint32_t(kIOReturnSuccess)) {\n'
                    '            connection->setProperty("NativeSandboxGrant",kOSBooleanTrue);\n'
                    '            native_adreno_metal_diag.grants=native_adreno_metal_diag.grants+1;\n'
                    '        }\n'
                    '        connection->setGlSurfaceOnly(owningTask);\n'
                    '        *handler=connection;\n'
                    '        return kIOReturnSuccess;\n'
                    '    }\n',
                    'gl_open_types',
                ),
                (
                    '    g.lock=IOLockAlloc();\n'
                    '    NativeAdrenoGpuPublished *service=new NativeAdrenoGpuPublished;\n'
                    '    if(!g.lock || !service || !service->init() || !service->attach(IOService::getPlatform())) {\n'
                    '        if(service)service->release();\n'
                    '        return kIOReturnNoMemory;\n'
                    '    }\n',
                    '    g.lock=IOLockAlloc();\n'
                    '    gGlSurfaceLock=IOLockAlloc();\n'
                    '    gStatusLock=IOSimpleLockAlloc();\n'
                    '    NativeAdrenoGpuPublished *service=new NativeAdrenoGpuPublished;\n'
                    '    if(!g.lock || !gGlSurfaceLock || !gStatusLock || !service || !service->init() || !service->attach(IOService::getPlatform())) {\n'
                    '        if(service)service->release();\n'
                    '        if(gStatusLock){IOSimpleLockFree(gStatusLock);gStatusLock=nullptr;}\n'
                    '        if(gGlSurfaceLock){IOLockFree(gGlSurfaceLock);gGlSurfaceLock=nullptr;}\n'
                    '        if(g.lock){IOLockFree(g.lock);g.lock=nullptr;}\n'
                    '        return kIOReturnNoMemory;\n'
                    '    }\n',
                    'publish_locks',
                ),
                (
                    '    g.service=service;g.published=true;\n',
                    '    tb321fuInitStatusPageAndIds(service,info);\n'
                    '    g.service=service;g.published=true;\n',
                    'publish_stat_and_ids',
                ),
            ]
            for old_p, new_p, lbl in pub_patches:
                if old_p not in source:
                    raise SystemExit(f'Unexpected NativeAdrenoPublish.cpp anchor: {lbl}')
                source = source.replace(old_p, new_p, 1)
            if poster=='1':
                def insert(anchor,body,before=True):
                    nonlocal source
                    if source.count(anchor)!=1:raise SystemExit('Unexpected poster event location')
                    source=source.replace(anchor,body+anchor if before else anchor+body)
                if hashlib.sha256(source.encode()).hexdigest()!='d5983b2775eb5a56df0ac8e01385d94e7ec676c88c2c48cdc9f6fc56897fa40f':
                    raise SystemExit('Unexpected poster client source')
                poster_inc = ROOT / 'kits/tb321fu/TbPosterClient.inc'
                if not poster_inc.is_file():
                    poster_inc = DEVICE_DIR / 'package/TbPosterClient.inc'
                helper = poster_inc.read_text()
                insert('bool AGXDeviceUserClient::mount(bool kernel)\n',helper)
                def record(anchor,line,before=True):
                    insert(anchor,'#if defined(TB321FU_POSTER_STATS) && TB321FU_POSTER_STATS == 1\n'+line+'\n#endif\n',before)
                record('    return ok;\n}\n/* Removes the cached view',
                    '    if(ok && !kernel && tb321fu_is_poster(name_,pid_))tb321fu_poster_event(unsigned(pid_),1u,0u);')
                record('    if(!status)terminate();\n    return status;\n}',
                    '    if(!status && wasLive && !wasKernel && tb321fu_is_poster(name_,pid_))tb321fu_poster_event(unsigned(pid_),2u,0u);')
                record("    return status;\n}\n/* The processes' notes (NativeAdrenoMethodNote)",
                    '    if(tb321fu_is_poster(name_,pid_))tb321fu_poster_method(unsigned(pid_),method,status);')
                record('            memcpy(msg,&note.words[1],nbytes<116?nbytes:116);\n',
                    '            if(tb321fu_is_poster(name_,pid_))tb321fu_poster_mark(unsigned(pid_),msg);',False)
                if hashlib.sha256(source.encode()).hexdigest()!='88404a96e3e5568c3eeaa1d57c407b8a27dba448344c42ecb828c558081c2d4f':
                    raise SystemExit('Unexpected poster observations')
                file_flags=adreno_flags+['-DTB321FU_POSTER_STATS=1']
            dst.write_text(source)
        objs.append(compile_from_record(cxx_rec, dst, WORK / (dst.stem + ".o"), file_flags, opt=opt))
    objs.append(compile_from_record(cxx_rec, mem_ov, WORK / "NativeAdrenoMemory.o", adreno_flags, opt="-O2"))
    objs.append(compile_from_record(cxx_rec, vm_ov, WORK / "NativeAdrenoVm.o", adreno_flags, opt="-O2"))

    # 3. SM8650 GMU + HWSCHED + RPMh + CmdDB + GPUCC objects
    gmu_flags = [
        f"-I{GPU_GEN}",
        f"-I{gmu_ov}",
        f"-I{gmu_ov}/clock",
        f"-I{gmu_ov}/integration",
        f"-I{gmu_ov}/manager",
        f"-I{merged}",
        f"-I{QVANISE}/gmu",
        f"-I{QVANISE}/gmu/clock",
        f"-I{QVANISE}/gmu/firmware",
        f"-I{QVANISE}/gmu/gfx",
        f"-I{QVANISE}/gmu/gfx/command-buffer",
        f"-I{QVANISE}/gmu/gfx/registry",
        f"-I{QVANISE}/gmu/integration",
        f"-I{QVANISE}/gmu/manager",
        f"-I{QVANISE}/package",
        f"-I{QVANISE}/wifi",
        f"-I{UNIXNU_CORE}/kits/AdrenoFirmware",
        f"-I{UNIXNU_CORE}/kits/AdrenoPM4",
        f"-I{UNIXNU_CORE}/kits/ArmSmmu4K",
        f"-I{ROOT}/build/tb321fu-source-storage/headers/include",
        f"-I{ROOT}/build/sheng-source-storage/headers/include",
        f"-I{UNIXNU_CORE}/kits/VerifiedRoot/include",
        f"-I{UNIXNU_CORE}/drivers/VirtioMmioBlock",
        f"-I{ROOT}/.cache/xnu-work/osfmk",
        "-Wno-error",
    ]
    gmu_sources = [
        (gmu_ov / "clock/Nt01SdeResourceProbe.cpp", "-Oz"),
        (gmu_ov / "integration/Nt01DisplayCmdDb.cpp", "-O2"),
        (gmu_ov / "clock/Nt01GmuResources.cpp", "-Oz"),
        (QVANISE / "gmu/firmware/Nt01GmuRelease.cpp", "-O2"),
        (QVANISE / "gmu/firmware/Nt01GmuBuiltin.cpp", "-Oz"),
        (QVANISE / "gmu/gfx/Nt01GfxStore.cpp", "-Oz"),
        (QVANISE / "gmu/gfx/Nt01Scratch.cpp", "-Oz"),
        (QVANISE / "gmu/gfx/registry/Nt01AllocRegistry.cpp", "-Oz"),
        (QVANISE / "gmu/gfx/registry/Nt01AllocScratch.cpp", "-Oz"),
        (QVANISE / "gmu/gfx/FourPagePool.cpp", "-Oz"),
        (QVANISE / "gmu/gfx/command-buffer/Nt01GmuCommandBuffer.cpp", "-Oz"),
    ]
    for src, opt in gmu_sources:
        objs.append(compile_from_record(cxx_rec, src, WORK / (src.stem + ".o"), gmu_flags, opt=opt))

    # 4. TB321FU GPU bring-up glue & ArmCpu owned-SPI adapters
    glue_src = ROOT / "kits/tb321fu/Tb321fuGpuGlue.cpp"
    wake=os.environ.get('TB321FU_GPU_WAKE_TEST','0')
    if wake not in ('0','1') or (wake=='1' and os.environ.get('TB321FU_LPASS')!='1'):
        raise SystemExit('GPU wake test needs the dedicated timed desktop')
    glue_flags=gmu_flags+(['-DTB321FU_GPU_WAKE_TEST=1'] if wake=='1' else [])
    apps=os.environ.get('TB321FU_APP_CLIENTS','0')
    if apps not in ('0','1') or (apps=='1' and os.environ.get('TB321FU_LPASS')!='1'):
        raise SystemExit('app clients require timed desktop')
    if apps=='1':glue_flags+=['-DTB321FU_APP_CLIENTS=1']
    if poster=='1':glue_flags+=['-DTB321FU_POSTER_STATS=1']
    fence=os.environ.get('TB321FU_FENCE_STATUS','0')
    if fence not in ('0','1') or (fence=='1' and apps!='1'):
        raise SystemExit('fence history requires a timed app client test')
    if fence=='1':glue_flags+=['-DTB321FU_FENCE_STATUS=1']
    layout=os.environ.get('TB321FU_ORIENTATION_LAYOUT_TEST','0')
    if layout not in ('0','1') or (layout=='1' and (wake!='0' or
            not all(os.environ.get('TB321FU_'+f)=='1' for f in ('LPASS','ORIENTATION_TIME_TEST',
                    'ORIENTATION_PASSIVE_TEST','ORIENTATION_PRIMARY_TEST')))):
        raise SystemExit('Metal geometry requires an isolated timed primary orientation test')
    if layout=='1':
        glue_flags+=['-DTB321FU_ORIENTATION_LAYOUT_TEST=1']
    pattern=os.environ.get('TB321FU_GPU_PATTERN_TEST','0')
    if pattern not in ('0','1') or (pattern=='1' and layout!='1'):
        raise SystemExit('GPU pattern requires an isolated timed geometry test')
    if pattern=='1':
        glue_flags+=['-DTB321FU_GPU_PATTERN_TEST=1']
    photo=os.environ.get('TB321FU_PHOTO_PIPELINE','0')
    if photo not in ('0','1') or (photo=='1' and (wake!='0' or layout!='0' or pattern!='0' or
            os.environ.get('TB321FU_LPASS','0')!='0')):
        raise SystemExit('Photo pipeline requires an isolated compiler trial')
    if photo=='1':
        glue_flags+=['-DTB321FU_PHOTO_PIPELINE=1']
    draw=os.environ.get('TB321FU_PHOTO_DRAW','0')
    if draw not in ('0','1') or (draw=='1' and photo!='1'):
        raise SystemExit('The draw test needs its hardware pipeline test')
    if draw=='1':
        glue_flags+=['-DTB321FU_PHOTO_DRAW=1']
    sizes=os.environ.get('TB321FU_NV12_SIZES','0')
    if sizes not in ('0','1') or (sizes=='1' and (wake!='0' or layout!='0' or pattern!='0' or
            photo!='0' or os.environ.get('TB321FU_LPASS','0')!='0')):
        raise SystemExit('NV12 size timing requires a separate short display capture')
    if sizes=='1':
        glue_flags+=['-DTB321FU_NV12_SIZES=1']
    batch=os.environ.get('TB321FU_NV12_BATCH','0')
    if batch not in ('0','1') or (batch=='1' and sizes!='1'):
        raise SystemExit('NV12 groups require the generated timing trial')
    if batch=='1':
        glue_flags+=['-DTB321FU_NV12_BATCH=1']
    ranges=os.environ.get('TB321FU_ORIENTATION_RANGES','0')
    if ranges not in ('0','1') or (ranges=='1' and (pattern!='0' or layout!='1' or
            os.environ.get('TB321FU_ORIENTATION_SEQUENCE_TEST')!='1')):
        raise SystemExit('Relative mapping observation requires an isolated 180 second sequence')
    if ranges=='1':
        glue_flags+=['-DTB321FU_ORIENTATION_RANGES=1']
    layer=os.environ.get('TB321FU_LAYER_TEST','0')
    if layer not in ('0','1') or (layer=='1' and ranges!='1'):
        raise SystemExit('Layer observation requires the timed geometry and mapping trial')
    if layer=='1':
        glue_flags+=['-DTB321FU_LAYER_TEST=1']
    store=os.environ.get('TB321FU_LAYER_STORE','0')
    if store not in ('0','1') or (store=='1' and layer!='1'):
        raise SystemExit('Layer stores require the layer observation build')
    if store=='1':
        glue_flags+=['-DTB321FU_LAYER_STORE=1']
    qdesk=os.environ.get('TB321FU_QDESK_AB','0')
    if qdesk not in ('0','1') or (qdesk=='1' and (
        any(os.environ.get('TB321FU_'+v)!='1' for v in ('LPASS','DISPLAY_CANDIDATE','DISPLAY_REFERENCE_USAGE')) or
        any(os.environ.get('TB321FU_'+v,'0')!='0' for v in
            ('APP_CLIENTS','APP_TIMES','GPU_WAKE_TEST','ORIENTATION_LAYOUT_TEST','ORIENTATION_RANGES',
             'ORIENTATION_TIME_TEST','ORIENTATION_PASSIVE_TEST','ORIENTATION_PRIMARY_TEST',
             'ORIENTATION_SEQUENCE_TEST','MOTION_ORDER','FRAME_TIME_TEST','NV12_SIZES','WCN','BT','USB')))):
        raise SystemExit('Quartz desktop comparison requires isolated reference display')
    if qdesk=='1':glue_flags+=['-DTB321FU_QDESK_AB=1']
    app_times=os.environ.get('TB321FU_APP_TIMES','0')
    if app_times not in ('0','1'):
        raise SystemExit('invalid system service timing selection')
    if app_times=='1':
        import runpy, tempfile
        if (any(os.environ.get('TB321FU_'+v)!='1' for v in
                ('LPASS','ORIENTATION_TIME_TEST','ORIENTATION_PASSIVE_TEST')) or
            any(os.environ.get('TB321FU_'+v,'0')!='0' for v in
                ('APP_CLIENTS','GPU_WAKE_TEST','ORIENTATION_LAYOUT_TEST','MOTION_ORDER',
                 'ORIENTATION_SEQUENCE_TEST','DISPLAY_CANDIDATE','WCN','BT','USB'))):
            raise SystemExit('service timings require the passive 180s orientation observer')
        script=Path(os.environ['UNIXNU_DEVICE'])/'scripts/prepare-tb321fu-round9-service-times.py'
        if not script.is_file():
            raise SystemExit('TB321FU_APP_TIMES=1 is a legacy iPadOS 17 Round 9 survey mode (omitted in macOS 27.3 release repo)')
        with tempfile.TemporaryDirectory(dir=WORK,prefix='app-times-') as tmp:
            options=glue_flags+['-I',str(glue_src.parent),'-DTB321FU_APP_TIMES=1','-DTB321FU_GPU_COMPILER_TIMES=1']
            timed=runpy.run_path(str(script))['prepare'](glue_src.parent,Path(tmp)/'observer')
            objs.append(compile_from_record(cxx_rec,timed,WORK/"Tb321fuGpuGlue.o",options,opt="-O2"))
    else:
        objs.append(compile_from_record(cxx_rec, glue_src, WORK / "Tb321fuGpuGlue.o", glue_flags, opt="-O2"))

    # 5. Staged AGXAccelerator (21H461 IOAcceleratorES)
    objs.extend(build_staged_accelerator(cxx_rec))

    # 6. Pre-archive driver object safety audit (weak imports, stack ceilings, EL2 MMIO ISV=1)
    dev_scripts = Path(os.environ.get("UNIXNU_DEVICE", str(Path(__file__).resolve().parents[1]))).resolve() / "scripts"
    for cand in (Path(__file__).resolve().parent, dev_scripts):
        if (cand / "driver_obj_audit.py").is_file():
            if str(cand) not in sys.path:
                sys.path.insert(0, str(cand))
            import driver_obj_audit as doa  # type: ignore
            max_by, mmio_n, errs = doa.audit_objects([Path(o) for o in objs])
            if errs:
                for err in errs:
                    print(f"AUDIT FAIL: {err}", file=sys.stderr)
                raise SystemExit(f"driver_obj_audit rejected {len(errs)} GPU object violation(s)")
            peak_name, peak_bytes = max(max_by.items(), key=lambda kv: kv[1]) if max_by else ("none", 0)
            print(f"PASS: driver_obj_audit checked {len(objs)} GPU objects "
                  f"(mmio_helpers={mmio_n}, max_stack={peak_bytes}B in {peak_name}, errors=0)")
            break

    # 7. Pack everything into build/adreno740/libAdreno740.a
    archive = OUT / "libAdreno740.a"
    archive.unlink(missing_ok=True)
    subprocess.run(["ar", "rcs", str(archive)] + [str(o) for o in objs], check=True)
    subprocess.run(["ranlib", str(archive)], check=True)
    print(f"PASS: built TB321FU SM8650 Adreno 750v2 archive {archive} ({len(objs)} objects, {archive.stat().st_size} bytes)")


if __name__ == "__main__":
    main()
