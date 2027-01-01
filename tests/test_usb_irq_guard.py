# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host test of the USB interrupt guard: the real interrupt class and register write of Tb321fuUsbMacos27.cpp on fake events."""

import re
import subprocess
import tempfile
import unittest
from pathlib import Path

SOURCE = Path(__file__).resolve().parents[1] / "package/Tb321fuUsbMacos27.cpp"
GUARD_LIMIT = 2000000  # interrupts without an event before the guard masks the line
RUN = 3 * GUARD_LIMIT  # interrupts offered in each scenario

HARNESS = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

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
static IOService *getPMRootDomain() { return nullptr; }
static IOPMPowerState gNubPowerStates[2];
constexpr uint32_t kUsbIntId = 165;
volatile uint32_t tb321fu_usb27_irqs = 0;
[[maybe_unused]] static uint32_t gEventServed = 0;

static uint32_t gEvents = 0;  // events queued by the controller and not yet acknowledged
static bool gMasked = true, gWork = false;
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
#include "nub.inc"

// Apple's driver acknowledges events by writing their size to GEVNTCOUNT(0), the only register modelled here.
struct AppleUSBXDCI {
    virtual ~AppleUSBXDCI() {}
    virtual void XDCI_WRITE(uint32_t off, uint32_t val) {
        if (off == 0x40c) gEvents -= val / 4u;
    }
};
struct Controller final : AppleUSBXDCI {
#include "write.inc"
};
static Controller gController;
static AppleUSBXDCI &gDriver = gController;

// XNU's event source masks the level line, runs the driver on its work loop and then enables the line again.
static void occurred(OSObject *, void *, IOService *provider, int source) {
    provider->disableInterrupt(source);
    gWork = true;
}

static void switchOff(Tb321fuUsbNub27 &nub) {
    nub.disableInterrupt(0);
    if (gEvents) gDriver.XDCI_WRITE(0x40c, gEvents * 4u);
}

int main(int, char **argv) {
    const uint32_t run = atoi(argv[1]);
    const uint32_t real = atoi(argv[2]);    // one interrupt in this many has events, 0 for none
    const bool deaf = atoi(argv[3]);        // the driver acknowledges nothing
    const uint32_t replug = atoi(argv[4]);  // the driver switches the line off and on every so many interrupts

    static Tb321fuUsbNub27 nub;
    static OSObject owner;
    assert(nub.registerInterrupt(0, &owner, occurred, nullptr) == kIOReturnSuccess);
    assert(nub.enableInterrupt(0) == kIOReturnSuccess);

    uint32_t taken = 0, served = 0;
    while (taken < run && !gMasked) {
        if (real && taken % real == 0) gEvents = 2;
        gIsr(gIsrCtx);
        ++taken;
        if (!gWork) continue;
        gWork = false;
        gDriver.XDCI_WRITE(0x704, 1);  // any other register write is not progress
        if (gEvents && !deaf) {
            for (uint32_t n = gEvents; n; --n) gDriver.XDCI_WRITE(0x40c, 4);
            assert(!gEvents);
            ++served;
        }
        if (replug && taken % replug == 0) switchOff(nub);
        nub.enableInterrupt(0);
    }

    // After a cutoff the line must stay off, also when the driver switches it off and on or registers it again.
    uint32_t again = 0;
    for (int i = 0; gMasked && i < 20; ++i) {
        if (i == 10) {
            nub.unregisterInterrupt(0);
            assert(nub.registerInterrupt(0, &owner, occurred, nullptr) == kIOReturnSuccess);
        }
        gEvents = 1;
        switchOff(nub);
        nub.enableInterrupt(0);
        gIsr(gIsrCtx);
        again += gWork;
        gWork = false;
    }
    printf("%u %u %u\n", taken, served, again);
    return 0;
}
"""


class UsbIrqGuardTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        tmp = tempfile.TemporaryDirectory(prefix="tb321fu-usb-irq-test-")
        cls.addClassCleanup(tmp.cleanup)
        work, text = Path(tmp.name), SOURCE.read_text(encoding="utf-8")
        nub = text[text.index("class Tb321fuUsbNub27 :") : text.index("OSDefineMetaClassAndStructors(Tb321fuUsbNub27")]
        (work / "nub.inc").write_text(nub)
        (work / "write.inc").write_text("".join(re.findall(r"^    void XDCI_WRITE\(.*?^    }\n", text, re.M | re.S)))
        (work / "harness.cpp").write_text(HARNESS)
        cls.exe = work / "harness"
        subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g", "-fsanitize=address,undefined",
                        "-fno-sanitize-recover=all", str(work / "harness.cpp"), "-o", str(cls.exe)], check=True)

    def play(self, real: int = 1, deaf: int = 0, replug: int = 0) -> tuple[int, ...]:
        """One process is one boot. Returns (interrupts taken, those with events, those that reached the driver after a cutoff)."""
        args = [str(self.exe), *map(str, (RUN, real, deaf, replug))]
        return tuple(map(int, subprocess.run(args, check=True, capture_output=True, text=True).stdout.split()))

    def test_working_link_is_never_cut_off(self) -> None:
        for scenario in ({}, {"replug": 1000}):
            with self.subTest(scenario):
                self.assertEqual(self.play(**scenario), (RUN, RUN, 0))

    def test_line_nobody_serves_is_cut_off_and_stays_off(self) -> None:
        for scenario in ({"real": 0}, {"deaf": 1}, {"real": 0, "replug": 1000}):
            with self.subTest(scenario):
                self.assertEqual(self.play(**scenario), (GUARD_LIMIT + 1, 0, 0))

    def test_empty_interrupts_count_even_between_real_ones(self) -> None:
        for real in (10000, 10, 3, 2):
            with self.subTest(real=real):
                taken, served, again = self.play(real=real)
                self.assertLessEqual(taken - served, GUARD_LIMIT + 1)
                self.assertEqual(again, 0)


if __name__ == "__main__":
    unittest.main()
