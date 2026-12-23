// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU (SM8650P / kirby) Single-DWC3 Dual Type-C Concurrent Arbiter Kernel Driver.
//
// Hardware (verified from TB321FU dtbo_36.dts & live.dts):
//   - TLMM GPIO 29 (0x0f11d000): usb3phy_portselect_gpio (0 = Port A, 1 = Port B)
//   - Single dwc3@0x0a600000 shared across both Type-C ports
//   - qupv3_se6_i2c@0x00a98000 (shared): redriver_ps5169@30, fsa4480@43 (Port A), fsa4480_sub@42 (Port B)
//
// Safe default: strictly read-only TLMM GPIO 29 snapshot at init; physical GPIO 29 mux
// writes only occur when explicitly opted in via boot-arg `dualc-hw=1` AND only after
// Tb321fuDualCArbiter grants ACT_SWITCH_MUX_PORT (and after any active Port A DP teardown).
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLocks.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "Tb321fuDualCArbiter.h"

extern "C" {
void tb321fu_dp_notify_port_a(bool dpAllowed, uint32_t seq) __attribute__((weak_import));
}

namespace {

constexpr uint64_t kTlmmGpio29Phys = 0x0f100000ULL + 29ULL * 0x1000ULL;
constexpr uint32_t kTlmmCfgOff     = 0x00u;
constexpr uint32_t kTlmmInOutOff   = 0x04u;
constexpr uint32_t kTlmmOeBit      = (1u << 9);
constexpr uint32_t kTlmmFuncMask   = (0xfu << 2);

IOLock *gLock = nullptr;
IOMemoryMap *gGpioMap = nullptr;
volatile uint32_t *gGpioBase = nullptr;
tb_dualc::ArbiterState gState{};
volatile int gInitOnce = 0;
volatile int gInited = 0;
bool gHwWriteEnabled = false;
uint32_t gBootGpio29Raw = 0u;
uint32_t gBootGpio29Cfg = 0u;
uint32_t gLastAction = 0u;
uint32_t gDpNotifySeq = 0u;

// Gunyah EL2 ISV=1 single-register 32-bit MMIO helpers.
__attribute__((noinline))
uint32_t mmioRd32(volatile uint32_t *base, uint32_t off) {
    uint32_t val = 0u;
    volatile uint32_t *addr = base + (off >> 2);
    __asm__ volatile("ldr %w0, [%1]" : "=r"(val) : "r"(addr) : "memory");
    return val;
}

__attribute__((noinline))
void mmioWr32(volatile uint32_t *base, uint32_t off, uint32_t val) {
    volatile uint32_t *addr = base + (off >> 2);
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" :: "r"(val), "r"(addr) : "memory");
}

bool mapGpio29(bool writable) {
    IODeviceMemory *mem = IODeviceMemory::withRange(kTlmmGpio29Phys, 4096u);
    if (!mem) return false;
    const IOOptionBits opts = kIOMapAnywhere | kIOMapInhibitCache | (writable ? 0u : kIOMapReadOnly);
    IOMemoryMap *m = mem->map(opts);
    mem->release();
    if (!m) return false;
    volatile uint32_t *va = reinterpret_cast<volatile uint32_t *>(m->getVirtualAddress());
    if (!va) {
        m->release();
        return false;
    }
    gGpioMap = m;
    gGpioBase = va;
    return true;
}

} // namespace

extern "C" void tb321fu_dualc_init(void) {
    if (__atomic_exchange_n(&gInitOnce, 1, __ATOMIC_ACQ_REL)) return;
    gLock = IOLockAlloc();
    if (!gLock) return;

    unsigned hwOpt = 0u;
    PE_parse_boot_argn("dualc-hw", &hwOpt, sizeof(hwOpt));
    gHwWriteEnabled = (hwOpt != 0u);

    char usbModeStr[16] = {};
    tb_dualc::UsbControllerMode mode = tb_dualc::CTRL_DEVICE;
    if (PE_parse_boot_argn("usb-mode", usbModeStr, sizeof(usbModeStr)) &&
        strcmp(usbModeStr, "host") == 0) {
        mode = tb_dualc::CTRL_HOST;
    }

    uint32_t bootLevel = 0u;
    if (mapGpio29(gHwWriteEnabled)) {
        gBootGpio29Cfg = mmioRd32(gGpioBase, kTlmmCfgOff);
        gBootGpio29Raw = mmioRd32(gGpioBase, kTlmmInOutOff);
        // Only trust GPIO_OUT (bit 1) when OE (bit 9) is driven; otherwise sample GPIO_IN (bit 0).
        bootLevel = (gBootGpio29Cfg & kTlmmOeBit) ? ((gBootGpio29Raw >> 1) & 1u) : (gBootGpio29Raw & 1u);
    }

    uint32_t ownerSnap = tb_dualc::PORT_A;
    IOLockLock(gLock);
    tb_dualc::init(gState, bootLevel, mode);
    if (mode == tb_dualc::CTRL_DEVICE) {
        (void)tb_dualc::onPortEvent(gState, gState.ownerPort, tb_dualc::ROLE_DATA_DEVICE);
    }
    ownerSnap = gState.ownerPort;
    IOLockUnlock(gLock);

    __atomic_store_n(&gInited, 1, __ATOMIC_RELEASE);
    printf("[TB321FU-DUALC] init: boot_gpio29=%u(cfg=0x%x,raw=0x%x) owner=%s mode=%s hw_mux=%u\n",
           bootLevel, gBootGpio29Cfg, gBootGpio29Raw, ownerSnap == tb_dualc::PORT_A ? "A" : "B",
           mode == tb_dualc::CTRL_HOST ? "host" : "device", gHwWriteEnabled ? 1u : 0u);
}

extern "C" int tb321fu_dualc_event(uint32_t port, uint32_t role) {
    if (!__atomic_load_n(&gInited, __ATOMIC_ACQUIRE) || !gLock) return -1;
    if (port > tb_dualc::PORT_B || role > tb_dualc::ROLE_DP_PLUS_USB) return -2;

    IOLockLock(gLock);
    const bool prevDp = gState.dpActive;
    const tb_dualc::StepResult res = tb_dualc::onPortEvent(
        gState, port, static_cast<tb_dualc::PortRole>(role));
    gLastAction = static_cast<uint32_t>(res.action);
    const bool dpAllowed = res.dpAllowed;
    const bool needDpTeardown = prevDp && !dpAllowed;
    const bool needDpEnable = !prevDp && dpAllowed;
    const bool needMuxSwitch = (res.action == tb_dualc::ACT_SWITCH_MUX_PORT && gHwWriteEnabled && gGpioBase != nullptr);
    const uint32_t muxLevel = res.gpio29Level;
    const uint32_t seq = (needDpTeardown || needDpEnable) ? ++gDpNotifySeq : 0u;
    IOLockUnlock(gLock);

    // Ordering invariant: always notify DP teardown BEFORE switching GPIO 29 away from Port A.
    if (needDpTeardown && &tb321fu_dp_notify_port_a) {
        tb321fu_dp_notify_port_a(false, seq);
    }

    if (needMuxSwitch) {
        IOLockLock(gLock);
        // Re-verify desired GPIO 29 level under lock before actuating hardware.
        if (gState.gpio29Level == muxLevel && gGpioBase) {
            const uint32_t cfg = (mmioRd32(gGpioBase, kTlmmCfgOff) & ~kTlmmFuncMask) | kTlmmOeBit;
            mmioWr32(gGpioBase, kTlmmInOutOff, muxLevel ? (1u << 1) : 0u);
            mmioWr32(gGpioBase, kTlmmCfgOff, cfg);
        }
        IOLockUnlock(gLock);
    }

    if (needDpEnable && &tb321fu_dp_notify_port_a) {
        tb321fu_dp_notify_port_a(true, seq);
    }
    return 0;
}

extern "C" bool tb321fu_dualc_is_host_mode(void) {
    if (!__atomic_load_n(&gInited, __ATOMIC_ACQUIRE) || !gLock) return false;
    IOLockLock(gLock);
    const bool isHost = (gState.ctrlMode == tb_dualc::CTRL_HOST);
    IOLockUnlock(gLock);
    return isHost;
}

extern "C" unsigned tb321fu_dualc_report(char *out, size_t room) {
    if (!__atomic_load_n(&gInited, __ATOMIC_ACQUIRE) || !gLock || !out || room < 64u) return 0u;
    IOLockLock(gLock);
    const tb_dualc::ArbiterState snap = gState;
    const uint32_t lastAct = gLastAction;
    IOLockUnlock(gLock);

    const int n = snprintf(out, room,
        "TB321FU dualc: owner=%s gpio29=%u(cfg=0x%x,raw=0x%x) hw=%u mode=%s portA=%s portB=%s dp=%u "
        "toggles=%u resets=%u pd_preserved=%u dp_rej=%u last_act=%u\n",
        snap.ownerPort == tb_dualc::PORT_A ? "A" : "B",
        snap.gpio29Level, gBootGpio29Cfg, gBootGpio29Raw, gHwWriteEnabled ? 1u : 0u,
        snap.ctrlMode == tb_dualc::CTRL_HOST ? "host" : "device",
        tb_dualc::roleName(snap.role[tb_dualc::PORT_A]),
        tb_dualc::roleName(snap.role[tb_dualc::PORT_B]),
        snap.dpActive ? 1u : 0u,
        snap.gpio29Toggles, snap.dwc3Resets,
        snap.concurrentChargePreserved, snap.dpRejections, lastAct);
    if (n <= 0) return 0u;
    return (static_cast<size_t>(n) < room) ? static_cast<unsigned>(n) : static_cast<unsigned>(room - 1u);
}
