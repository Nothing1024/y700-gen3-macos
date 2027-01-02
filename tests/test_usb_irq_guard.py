# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host test of the interrupt storm guard in package/Tb321fuUsbMacos27.cpp, run on the real Tb321fuUsbNub27 class."""

import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "package/Tb321fuUsbMacos27.cpp"
CLASS_BEGIN = "class Tb321fuUsbNub27 : public IOService {"
CLASS_END = "OSDefineMetaClassAndStructors(Tb321fuUsbNub27, IOService)"

GUARD_LIMIT = 2000000  # interrupts the current guard lets through before it masks the line
RUN = 2 * GUARD_LIMIT  # interrupts offered in each scenario

HARNESS = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

using IOReturn = int;
class IOService;
class OSObject {};
typedef void (*IOInterruptAction)(OSObject *, void *, IOService *, int);
struct IOPMPowerState {};
enum { kIOReturnSuccess, kIOReturnNoInterrupt, kIOReturnNoResources, kIOReturnNotReady };
enum { IOPMAckImplied = 0, kIOInterruptTypeLevel = 1 };
class IOService : public OSObject {
public:
    virtual IOReturn setPowerState(unsigned long, IOService *) = 0;
    virtual IOReturn getInterruptType(int, int *) = 0;
    virtual IOReturn registerInterrupt(int, OSObject *, IOInterruptAction, void *) = 0;
    virtual IOReturn unregisterInterrupt(int) = 0;
    virtual IOReturn enableInterrupt(int) = 0;
    virtual IOReturn disableInterrupt(int) = 0;
    void PMinit() {}
    void joinPMtree(IOService *) {}
    void registerPowerDriver(IOService *, IOPMPowerState *, unsigned long) {}
    void makeUsable() {}
    void changePowerStateToPriv(unsigned long) {}
};
#define OSDeclareDefaultStructors(c) public:
[[maybe_unused]] static IOService *getPMRootDomain() { return nullptr; }
[[maybe_unused]] static IOPMPowerState gNubPowerStates[2];
constexpr uint32_t kUsbIntId = 165;
volatile uint32_t tb321fu_usb27_irqs = 0;

// Level-triggered line: high while the controller has unacknowledged events or something else holds it.
static uint32_t gEvents = 0;
static bool gHeld = false, gMasked = true;
static void (*gIsr)(void *) = nullptr;
static void *gIsrCtx = nullptr;
static int armcpu_spi_attach(uint32_t, bool, void (*isr)(void *), void *ctx, uint32_t *, uint64_t *) {
    gIsr = isr;
    gIsrCtx = ctx;
    return 0;
}
static int armcpu_spi_mask(uint32_t, bool masked) {
    gMasked = masked;
    return 0;
}
// The only controller register modelled is GEVNTCOUNT(0): bytes of unacknowledged events.
struct Dwc3 {
    uint32_t get(unsigned off) const {
        assert(off == 0x40c);
        return gEvents * 4u;
    }
};
[[maybe_unused]] static Dwc3 gDwc3;

#include "nub.inc"

// XNU's IOInterruptEventSource disables a level source, runs the driver on its work loop, then enables it again.
// An IOFilterInterruptEventSource whose filter declines leaves it enabled.
static bool gDeclined = false, gWork = false;
static void occurred(OSObject *, void *, IOService *provider, int source) {
    if (gDeclined) return;
    provider->disableInterrupt(source);
    gWork = true;
}

int main(int argc, char **argv) {
    assert(argc == 3);
    const char *scenario = argv[1];
    const uint32_t run = static_cast<uint32_t>(strtoul(argv[2], nullptr, 10));
    const bool served = !strcmp(scenario, "served");
    const bool held = !strcmp(scenario, "held");
    gDeclined = !strcmp(scenario, "declined");
    assert(served || held || gDeclined || !strcmp(scenario, "ignored"));

    static Tb321fuUsbNub27 nub;
    static OSObject owner;
    assert(nub.registerInterrupt(0, &owner, occurred, nullptr) == kIOReturnSuccess);
    assert(nub.enableInterrupt(0) == kIOReturnSuccess);

    gHeld = held;
    gEvents = 1;
    uint32_t taken = 0;
    while (taken < run && !gMasked && (gEvents || gHeld)) {
        gIsr(gIsrCtx);
        ++taken;
        if (!gWork) continue;
        gWork = false;
        if (served || held) gEvents = 0;  // the driver acknowledges what it was given
        nub.enableInterrupt(0);
        if (served || (held && taken % 10000u == 0)) gEvents = 1;  // next real event
    }
    printf("%u\n", taken);
    return 0;
}
"""


class UsbIrqGuardTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        text = SOURCE.read_text(encoding="utf-8")
        nub = text[text.index(CLASS_BEGIN) : text.index(CLASS_END)]
        with tempfile.TemporaryDirectory(prefix="tb321fu-usb-irq-test-") as td:
            src = Path(td) / "harness.cpp"
            exe = Path(td) / "harness"
            src.write_text(HARNESS)
            (Path(td) / "nub.inc").write_text(nub)
            subprocess.run(
                ["clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", "-fno-sanitize-recover=all", str(src), "-o", str(exe)],
                check=True,
            )
            # One process per scenario is one boot: every scenario starts with fresh guard state.
            cls.taken = {
                s: int(subprocess.run([str(exe), s, str(RUN)], check=True, capture_output=True, text=True).stdout)
                for s in ("served", "ignored", "declined", "held")
            }

    # Known bug: the guard counts every interrupt since boot, so a healthy link loses USB until reboot.
    # Remove the decorator together with the fix.
    @unittest.expectedFailure
    def test_served_interrupts_do_not_use_up_the_guard(self) -> None:
        self.assertEqual(self.taken["served"], RUN)

    def test_line_nobody_serves_is_cut_off(self) -> None:
        for scenario in ("ignored", "declined"):
            with self.subTest(scenario):
                self.assertLessEqual(self.taken[scenario], GUARD_LIMIT + 1)

    def test_stuck_line_is_cut_off_despite_some_real_traffic(self) -> None:
        self.assertLess(self.taken["held"], RUN)


if __name__ == "__main__":
    unittest.main()
