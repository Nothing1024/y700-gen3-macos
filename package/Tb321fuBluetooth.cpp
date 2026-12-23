// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU (SM8650P / kirby) WCN7850 Bluetooth UART driver:
//   - QUP2 SE6 (0x00898000, GENI FIFO mode -> zero SMMU changes), GIC SPI 461 (INTID 493)
//   - Shared GCC QUP2 vote 0x00152010 serialized via Tb321fuQup2VoteLock.h (0x40f)
//   - Kirby 300 MHz RCG 0x1e760 (115200: m=384, n=15625, div=4; 3000000: m=4, n=25, div=1)
//   - TLMM GPIO 24..27 {4, 5, 7, 4} + BT_EN GPIO 17
//   - Reads /private/var/ngpu/firmware/qca/{hmtbtfw20.tlv, hmtnv20.bin} via Tb321fuFwReader.c
//   - Uses PadBluetoothHciShim.inc so stock macOS 27.3 bluetoothd/BlueTool attach /dev/cu.BLTH cleanly
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSData.h>
#include <kern/thread.h>
#include <sys/errno.h>
#include <sys/ttycom.h>
#include <IOKit/IOLocks.h>
#include "qbt.h"
#include "qbt_transport.h"
#include "qbt_geni_regs.h"
#include "PadBluetoothHci.h"
#include "Tb321fuBtHciShim.h"
#include "Tb321fuQup2VoteLock.h"

extern "C" int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
extern "C" int armcpu_spi_mask(uint32_t, bool);
extern "C" void opd2404_bt_tty_finish_close(void);
extern "C" uint32_t opd2404_bt_tty_drain_waiters;
extern "C" bool opd2404_bt_tty_wire_idle(void);
extern "C" int tb321fu_bt_fw_read(const char *name, const uint8_t **out_data, size_t *out_size);
extern "C" void tb321fu_bt_fw_release(const uint8_t *data, size_t size);

static bool tb321fu_read_or_derive_bdaddr(uint8_t out[6]) {
    auto *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    auto *node = IORegistryEntry::fromPath("/arm-io/bluetooth", gIODTPlane);
    auto *boot = chosen ? OSDynamicCast(OSData, chosen->getProperty("mac-address-bluetooth0")) : nullptr;
    auto *local = node ? OSDynamicCast(OSData, node->getProperty("local-mac-address")) : nullptr;
    const uint8_t zero[6]{};
    bool ok = false;
    if (local && local->getLength() == 6) {
        memcpy(out, local->getBytesNoCopy(), 6);
        ok = !(out[0] & 1) && memcmp(out, zero, 6) != 0;
    } else if (boot && boot->getLength() == 6) {
        memcpy(out, boot->getBytesNoCopy(), 6);
        ok = !(out[0] & 1) && memcmp(out, zero, 6) != 0;
    }
    if (!ok) {
        // Deterministic locally-administered unicast BD_ADDR derived from /chosen/unique-chip-id.
        uint64_t ecid = 0xee3f1d09ULL;
        auto *ecidData = chosen ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
        if (ecidData && ecidData->getLength() >= 4) {
            ecid = 0;
            const unsigned n = ecidData->getLength() >= 8 ? 8 : 4;
            memcpy(&ecid, ecidData->getBytesNoCopy(), n);
        }
        out[0] = 0x02;
        out[1] = 0x32;
        out[2] = static_cast<uint8_t>((ecid >> 24) & 0xffu);
        out[3] = static_cast<uint8_t>((ecid >> 16) & 0xffu);
        out[4] = static_cast<uint8_t>((ecid >> 8) & 0xffu);
        out[5] = static_cast<uint8_t>(ecid & 0xffu);
        ok = true;
    }
    if (chosen) chosen->setProperty("mac-address-bluetooth0", out, 6);
    if (node) node->setProperty("local-mac-address", out, 6);
    OSSafeReleaseNULL(node);
    OSSafeReleaseNULL(chosen);
    return ok;
}

namespace {
using Registers = volatile uint32_t *;
Registers gcc, uart, pins;
qbt *controller;
unsigned started, pending, request, irqMasked, depth;
bool irqAttached, configured, pinOwner, powerOwner, receiver, ready;
bool flowEnabled, rxPaused;
IOLock *modemLock;
bool modemOnline, clientRts = true, clientDtr = true;
uint32_t addedVotes, oldPower[2], oldPins[4];
uint8_t address[6], partial[4];
unsigned pos, count;
IOService *radio;
struct Stats {
    uint32_t stage, fw, mode, status, dfs, baud, div, lines, tx, rx, irqs, product, soc, rom, patch, segments, acks, state;
    uint32_t discovery, replies, reports, rxPauses, rxResumes, txClockSleeps, txClockWakes;
    uint32_t fifoFaults, lastMasterFault, lastSecondaryFault;
    int error;
};
Stats trace;
PadHciStream nativeTxStream{}, nativeRxStream{};
PadHciCommands nativeCommands{}, closedCommands{};
sm8750bt::ErhaiBtHciShim vscShim{};
Tb321fuBtTxGuard txGuard{};
Tb321fuBtFwRetry fwRetry{};
uint32_t btStdErrors = 0;
uint32_t closedGeneration;
#define SET(k, v) __atomic_store_n(&trace.k, (v), __ATOMIC_RELAXED)
#define GET(k) __atomic_load_n(&trace.k, __ATOMIC_RELAXED)
#define ADD(k, v) __atomic_add_fetch(&trace.k, (v), __ATOMIC_RELAXED)

constexpr unsigned irq = 493, rcg = 0x1e760;
constexpr uint32_t rxEvents = (1u << 26) | (1u << 27), txDone = 1;
constexpr uint32_t txFaults = G_CMD_ERRORS | (3u << 28);
constexpr uint32_t rxFaults = G_CMD_ERRORS | (3u << 24);

Registers mapMmio(uint64_t pa, size_t length) {
    auto *d = IOMemoryDescriptor::withPhysicalAddress(pa, length, kIODirectionInOut);
    auto *m = d ? d->map(kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(d);
    return m ? reinterpret_cast<Registers>(m->getVirtualAddress()) : nullptr;
}
void writeReg(Registers r, unsigned reg, uint32_t value) {
    r[reg / 4] = value;
    __asm__ volatile("dsb sy" ::: "memory");
}
void setBits(Registers r, unsigned reg, uint32_t mask, uint32_t val) {
    writeReg(r, reg, (r[reg / 4] & ~mask) | (val & mask));
}
uint64_t nowNs(void *) { uint64_t ns; absolutetime_to_nanoseconds(mach_absolute_time(), &ns); return ns; }
void wake(void *) { __atomic_store_n(&pending, 1, __ATOMIC_RELEASE); thread_wakeup((event_t)&pending); }
void waitUntil(void *, uint64_t end) {
    if (__atomic_exchange_n(&pending, 0, __ATOMIC_ACQ_REL)) return;
    if (end == UINT64_MAX) assert_wait((event_t)&pending, THREAD_UNINT);
    else { uint64_t t; nanoseconds_to_absolutetime(end, &t); assert_wait_deadline((event_t)&pending, THREAD_UNINT, t); }
    if (__atomic_exchange_n(&pending, 0, __ATOMIC_ACQ_REL)) clear_wait(current_thread(), THREAD_AWAKENED);
    else thread_block(THREAD_CONTINUE_NULL);
}
void interrupt(void *) {
    armcpu_spi_mask(irq, true);
    __atomic_store_n(&irqMasked, 1, __ATOMIC_RELEASE);
    ADD(irqs, 1);
    wake(nullptr);
}
bool idleTx(void *) { return !(uart[G_STATUS / 4] & 1) && !(uart[G_TX_FIFO_STATUS / 4] & 0xffffff); }

// Kirby 300 MHz GPLL0_EVEN parent (src=6, hid=1 -> 0x2601):
//   115200  -> m=384, n=15625 (7,372,800 Hz), div=4
//   3000000 -> m=4,   n=25    (48,000,000 Hz), div=1
int setBaud(void *, uint32_t baud) {
    if (baud != 115200 && baud != 3000000) return -EINVAL;
    const unsigned source = (baud == 115200) ? 7372800u : 48000000u;
    const unsigned m = (baud == 115200) ? 384u : 4u;
    const unsigned n = (baud == 115200) ? 15625u : 25u;
    const uint32_t dfs = gcc[(rcg + 0x14) / 4];
    SET(dfs, dfs);
    unsigned div = 0;
    if (dfs == UINT32_MAX) return -ENXIO;
    if (dfs & 1) {
        for (unsigned l = 0; l < 8; ++l) {
            const uint32_t cfg = gcc[(rcg + 0x1c + 4 * l) / 4];
            if (((cfg >> 8) & 7) != 6 || ((cfg >> 12) & 3) != 2) continue;
            const unsigned num = gcc[(rcg + 0x5c + 4 * l) / 4] & 65535;
            const unsigned den = num + (~gcc[(rcg + 0x9c + 4 * l) / 4] & 65535);
            const unsigned hid = (cfg & 31) ? (cfg & 31) + 1 : 2;
            const uint64_t a = 600000000ULL * num, b = uint64_t(baud) * 16 * den * hid;
            if (!a || !b || a % b || a / b > 0xfff) continue;
            div = unsigned(a / b);
            writeReg(uart, G_CLK_SEL, l);
            break;
        }
    } else {
        if (gcc[rcg / 4] & 1) return -EBUSY;
        setBits(gcc, rcg + 8, 65535, m);
        setBits(gcc, rcg + 12, 65535, ~(n - m));
        setBits(gcc, rcg + 16, 65535, ~n);
        setBits(gcc, rcg + 4, 0x371f, 0x2601);
        setBits(gcc, rcg, 1, 1);
        for (unsigned i = 0; i < 100 && (gcc[rcg / 4] & 1); ++i) IODelay(1);
        if (gcc[rcg / 4] & 1) return -ETIMEDOUT;
        div = source / (baud * 16);
    }
    if (!div) return -ENOTSUP;
    writeReg(uart, G_M_CLK, (div << 4) | 1);
    writeReg(uart, G_S_CLK, (div << 4) | 1);
    SET(baud, baud);
    SET(div, div);
    return 0;
}

unsigned readLines() {
    unsigned bits = 0;
    const unsigned gpios[] = { 24, 25, 26, 27, 17, 18 };
    for (unsigned i = 0; i < 6; ++i) bits |= (pins[(0x1000 * gpios[i] + 4) / 4] & 1) << i;
    return bits;
}

size_t uartWrite(void *, const uint8_t *data, size_t length) {
    if (!length || !idleTx(nullptr)) return 0;
    const size_t n = length < depth * 4 ? length : depth * 4;
    if (uart[G_M_IRQ / 4] & txFaults) { wake(nullptr); return 0; }
    writeReg(uart, G_M_CLEAR, txDone);
    writeReg(uart, G_TX_LEN, static_cast<uint32_t>(n));
    writeReg(uart, G_M_CMD, 1u << 27);
    for (size_t i = 0; i < n; i += 4) {
        uint32_t w = 0;
        for (unsigned j = 0; j < 4 && i + j < n; ++j) w |= uint32_t(data[i + j]) << (j * 8);
        writeReg(uart, 0x700, w);
    }
    ADD(tx, static_cast<uint32_t>(n));
    return n;
}

bool receiverReadyLocked() { return flowEnabled && !rxPaused && clientRts; }
void writeRfrLocked() { writeReg(uart, G_MANUAL_RFR, receiverReadyLocked() ? 0 : G_RFR_OFF); }
void setRxPaused(bool paused) {
    if (rxPaused == paused) return;
    IOLockLock(modemLock);
    rxPaused = paused;
    if (paused) {
        writeRfrLocked();
        writeReg(uart, G_S_IRQ_EN, rxFaults);
        ADD(rxPauses, 1);
    } else {
        writeReg(uart, G_S_IRQ_EN, rxEvents | rxFaults);
        writeRfrLocked();
        ADD(rxResumes, 1);
    }
    IOLockUnlock(modemLock);
}

void pump(void *) {
    if (!receiver) return;
    uint32_t m = uart[G_M_IRQ / 4], s = uart[G_S_IRQ / 4];
    if (m) writeReg(uart, G_M_CLEAR, m);
    if (s) writeReg(uart, G_S_CLEAR, s);
    if ((m & txFaults) || (s & rxFaults)) {
        SET(lastMasterFault, m & txFaults);
        SET(lastSecondaryFault, s & rxFaults);
        ADD(fifoFaults, 1);
        static uint32_t sConsecRxOver = 0;
        const bool rxOnlyOverflow = !(m & txFaults) && ((s & rxFaults) == (1u << 25));
        if (rxOnlyOverflow && ++sConsecRxOver <= 8u) {
            // Transient RX FIFO overflow under heavy BLE/ACL burst: drain FIFO cleanly
            // instead of tearing down WCN7850 and killing all active BT connections.
            setRxPaused(true);
            for (unsigned d = 0; d < 64u && (uart[0x804 / 4] & 0x1ffffffu); ++d) {
                (void)uart[0x780 / 4];
            }
            writeReg(uart, G_S_CLEAR, rxFaults);
            setRxPaused(false);
            if (__atomic_exchange_n(&irqMasked, 0, __ATOMIC_ACQ_REL)) armcpu_spi_mask(irq, false);
            return;
        }
        armcpu_spi_mask(irq, true);
        receiver = false;
        qbt_fail(controller, (s & (1u << 25)) ? -EOVERFLOW : -EIO);
        return;
    }
    for (unsigned words = 0;;) {
        if (pos < count) {
            pos += qbt_receive(controller, partial + pos, count - pos);
            if (pos < count) { setRxPaused(true); break; }
        }
        const uint32_t f = uart[0x804 / 4];
        if (!(f & 0x1ffffff)) { setRxPaused(false); break; }
        if (words == 256) { wake(nullptr); break; }
        uint32_t w = uart[0x780 / 4]; count = 4; pos = 0; ++words;
        const unsigned last = (f >> 28) & 7;
        if ((f & 0x1ffffff) == 1 && (f >> 31) && last && last < 4) count = last;
        for (unsigned i = 0; i < count; ++i, w >>= 8) partial[i] = uint8_t(w);
        ADD(rx, count);
    }
    if (__atomic_exchange_n(&irqMasked, 0, __ATOMIC_ACQ_REL)) armcpu_spi_mask(irq, false);
}

int flow(void *, bool enabled) {
    IOLockLock(modemLock);
    flowEnabled = enabled;
    setBits(uart, G_TX_CFG, 2, enabled ? 0 : 2);
    writeRfrLocked();
    IOLockUnlock(modemLock);
    return 0;
}

int clockControl(void *, bool enabled) {
    if (!receiver) return enabled ? 0 : -EBUSY;
    const uint32_t master = uart[G_M_CLK / 4];
    const uint32_t slave = uart[G_S_CLK / 4];
    if (master == UINT32_MAX || !(slave & 1) || slave == UINT32_MAX) return -EIO;
    if (bool(master & 1) == enabled) return 0;
    if (!enabled && (!idleTx(nullptr) || rxPaused || pos < count || qbt_transport_tx_pending())) return -EBUSY;
    const uint32_t value = (master & ~1u) | unsigned(enabled);
    writeReg(uart, G_M_CLK, value);
    if (uart[G_M_CLK / 4] != value) { writeReg(uart, G_M_CLK, master); return -EIO; }
    if (enabled) ADD(txClockWakes, 1); else ADD(txClockSleeps, 1);
    return 0;
}

void *allocBuf(void *, size_t n) { return IOMallocData(n); }
void releaseBuf(void *, void *p, size_t n) { IOFreeData(p, n); }

size_t deliverRawRx(const uint8_t *p, size_t n, bool fromController) {
    size_t accepted = qbt_transport_receive(p, n);
    const uint32_t before = nativeCommands.adverts;
    const uint32_t beforeRej = nativeCommands.rejected;
    padHciCount(nativeRxStream, nativeCommands, p, accepted);
    if (nativeCommands.adverts != before) ADD(reports, nativeCommands.adverts - before);
    if (fromController && nativeCommands.rejected != beforeRej) {
        btStdErrors++;
    }
    return accepted;
}
size_t deliverControllerRx(const uint8_t *p, size_t n) { return deliverRawRx(p, n, true); }
size_t nativeRx(void *, const uint8_t *p, size_t n) { return vscShim.forwardRealRx(p, n, deliverControllerRx); }
size_t deliverShimRx(const uint8_t *p, size_t n) { return deliverRawRx(p, n, false); }

void closeNativeStats() {
    __atomic_add_fetch(&closedGeneration, 1u, __ATOMIC_ACQ_REL);
    __atomic_store_n(&closedCommands.lastTx, nativeCommands.lastTx, __ATOMIC_RELAXED);
    __atomic_store_n(&closedCommands.lastRx, nativeCommands.lastRx, __ATOMIC_RELAXED);
    __atomic_store_n(&closedCommands.lastStatus, nativeCommands.lastStatus, __ATOMIC_RELAXED);
    __atomic_store_n(&closedCommands.firstError, nativeCommands.firstError, __ATOMIC_RELAXED);
    __atomic_store_n(&closedCommands.completed, nativeCommands.completed, __ATOMIC_RELAXED);
    __atomic_store_n(&closedCommands.sent, nativeCommands.sent, __ATOMIC_RELAXED);
    __atomic_add_fetch(&closedGeneration, 1u, __ATOMIC_RELEASE);
}

int getFirmware(void *, const char *name, const uint8_t **bytes, size_t *size) {
    int rc = tb321fu_bt_fw_read(name, bytes, size);
    for (unsigned tries = 0; (rc == -EAGAIN || rc == -ENOENT) && tries < 200; ++tries) {
        IOSleep(100);
        rc = tb321fu_bt_fw_read(name, bytes, size);
    }
    return rc;
}
void dropFirmware(void *, const uint8_t *bytes, size_t size) { tb321fu_bt_fw_release(bytes, size); }
void logBt(void *, int level, const char *line) { if (level <= 3) printf("[TB321FU-BT] %s\n", line); }
void hciLog(void *, bool tx, uint8_t type, const uint8_t *data, size_t n) {
    if (tx && type == 1 && n >= 3) ADD(discovery, 1);
    if (!tx && type == 4 && n >= 2 && (data[0] == 0x0e || data[0] == 0x0f)) ADD(replies, 1);
}

int prepare() {
    if (!gcc)  gcc  = mapMmio(0x00100000ULL, 0x80000);
    if (!uart) uart = mapMmio(0x00898000ULL, 0x4000);
    if (!pins) pins = mapMmio(0x0f100000ULL, 0x20000);
    if (!gcc || !pins || !uart) return -ENOMEM;
    SET(stage, 2);

    constexpr uint32_t kMask = 0x40fu;
    const uint32_t old = tb321fu_qup2_vote_enable(gcc, kMask);
    if (old == UINT32_MAX) return -ENODEV;
    addedVotes = kMask & ~old;

    bool clocks = false;
    for (unsigned i = 0; i < 50 && !clocks; ++i) {
        clocks = true;
        const unsigned cb[] = { 0x232a4, 0x23294, 0x2328c, 0x23290, 0x1e754 };
        for (unsigned j = 0; j < 5; ++j) {
            auto v = gcc[cb[j] / 4];
            if (v == UINT32_MAX || ((v >> 31) && !((j == 2 || j == 3) && (v & 2)))) clocks = false;
        }
        if (!clocks) IODelay(10);
    }
    if (!clocks) return -ETIMEDOUT;

    SET(stage, 3);
    SET(fw, uart[G_FW_REV / 4]);
    SET(mode, uart[0x64 / 4]);
    SET(status, uart[G_STATUS / 4]);
    if (((GET(fw) >> 8) & 255) != 2 || (GET(mode) & 1) || (GET(status) & 0x1001)) return -ENOTSUP;
    depth = (uart[0xe24 / 4] >> 16) & 0xff;
    unsigned rxDepth = (uart[0xe28 / 4] >> 16) & 0xff;
    if (depth < 4 || rxDepth < 4) return -ENXIO;

    int e = setBaud(nullptr, 115200);
    if (e) return e;
    SET(stage, 4);

    for (unsigned i = 0; i < 4; ++i) oldPins[i] = pins[(24 + i) * 1024];
    oldPower[0] = pins[17 * 1024];
    oldPower[1] = pins[17 * 1024 + 1] & 2;

    writeReg(pins, 17 * 4096 + 4, 0);
    writeReg(pins, 17 * 4096, 0x3c0);
    powerOwner = true;
    IOSleep(100);

    writeReg(uart, G_IRQ_EN, 0);
    writeReg(uart, 0xe18, 0);
    writeReg(uart, G_DMA_MODE, 0);
    configured = true;
    setBits(uart, G_CGC, 0x7f, 0x7f);
    writeReg(uart, G_OUTPUT, 0x7f);
    writeReg(uart, G_FORCE_DEFAULT, 1);
    writeReg(uart, 0x240, 0x431c);
    writeReg(uart, G_LOOPBACK, 0);
    writeReg(uart, G_TX_CFG, 0);
    writeReg(uart, G_RX_CFG, 0);
    writeReg(uart, G_TX_WORD, 8);
    writeReg(uart, G_RX_WORD, 8);
    writeReg(uart, G_TX_STOP, 0);
    writeReg(uart, G_TX_PARITY, 0);
    writeReg(uart, G_RX_PARITY, 0);
    writeReg(uart, G_RX_STALE, 160);
    writeReg(uart, G_TX_PACK0, (0xe | (0x10eu << 10)));
    writeReg(uart, G_TX_PACK1, (0x20e | (0x30fu << 10)));
    writeReg(uart, G_RX_PACK0, (0xe | (0x10eu << 10)));
    writeReg(uart, G_RX_PACK1, (0x20e | (0x30fu << 10)));
    writeReg(uart, G_BYTE_GRAN, 0);
    writeReg(uart, G_RX_WM, 1);
    writeReg(uart, G_RX_RFR_WM, rxDepth - 2);

    writeReg(pins, 17 * 4096 + 4, 2);
    IOSleep(150);

    const unsigned active[] = { 4, 5, 7, 4 }; // Kirby GPIO 24..27 CTS/RTS/TX/RX
    for (unsigned i = 0; i < 4; ++i) writeReg(pins, (24 + i) * 4096, active[i]);
    pinOwner = true;

    IOLockLock(modemLock);
    flowEnabled = true;
    rxPaused = false;
    clientRts = clientDtr = true;
    writeRfrLocked();
    IOLockUnlock(modemLock);

    if (!irqAttached) {
        if (armcpu_spi_attach(irq, false, interrupt, nullptr, nullptr, nullptr)) return -EIO;
        irqAttached = true;
    }
    writeReg(uart, G_M_CLEAR, UINT32_MAX);
    writeReg(uart, G_S_CLEAR, UINT32_MAX);
    writeReg(uart, G_M_IRQ_EN, (1u << 31) | txDone | txFaults);
    writeReg(uart, G_S_IRQ_EN, rxEvents | rxFaults);
    writeReg(uart, G_S_CMD, (1u << 27) | (1u << 7));
    receiver = true;
    count = pos = 0;
    writeReg(uart, G_IRQ_EN, 12);
    armcpu_spi_mask(irq, false);
    SET(lines, readLines());
    SET(stage, 5);
    return 0;
}

int stopUart() {
    IOLockLock(modemLock);
    modemOnline = false;
    IOLockUnlock(modemLock);
    if (configured) {
        if (irqAttached) armcpu_spi_mask(irq, true);
        writeReg(uart, G_IRQ_EN, 0);
        writeReg(uart, G_M_IRQ_EN, 0);
        writeReg(uart, G_S_IRQ_EN, 0);
        if (uart[G_STATUS / 4] & 0x1000) writeReg(uart, G_S_CTRL, 4);
        if (uart[G_STATUS / 4] & 1) writeReg(uart, G_M_CTRL, 4);
        for (unsigned i = 0; i < 1000 && (uart[G_STATUS / 4] & 0x1001); ++i) IODelay(1);
        if (uart[G_STATUS / 4] & 0x1000) writeReg(uart, G_S_CTRL, 2);
        if (uart[G_STATUS / 4] & 1) writeReg(uart, G_M_CTRL, 2);
        for (unsigned i = 0; i < 1000 && (uart[G_STATUS / 4] & 0x1001); ++i) IODelay(1);
        receiver = false;
        if (uart[G_STATUS / 4] & 0x1001) return -ETIMEDOUT;
        for (unsigned i = 0; i < 256 && (uart[0x804 / 4] & 0x1ffffff); ++i) (void)uart[0x780 / 4];
        pos = count = 0;
        configured = false;
    }
    if (powerOwner) {
        writeReg(pins, 17 * 4096 + 4, 0);
        writeReg(pins, 17 * 4096, oldPower[0]);
        writeReg(pins, 17 * 4096 + 4, oldPower[1]);
        powerOwner = false;
    }
    if (pinOwner) {
        for (unsigned i = 0; i < 4; ++i) writeReg(pins, (24 + i) * 4096, oldPins[i]);
        pinOwner = false;
    }
    addedVotes = 0;
    return 0;
}

void publishService() {
    if (radio) return;
    IOService *r = new IOService;
    if (!r) return;
    if (!r->init()) { r->release(); return; }
    r->setName("bluetooth");
    r->setProperty("compatible", "qcom,wcn7850-bt");
    r->setProperty("device_type", "bluetooth");
    uint32_t serialEncoding = 3; // macOS 27.3 26C5035r serial HCI transport
    r->setProperty("transport-encoding", &serialEncoding, sizeof(serialEncoding));
    uint32_t speed = GET(baud);
    r->setProperty("transport-speed", &speed, sizeof(speed));
    r->setProperty("local-mac-address", address, 6);
    if (auto *node = IORegistryEntry::fromPath("/arm-io/bluetooth", gIODTPlane)) {
        node->setProperty("transport-encoding", &serialEncoding, sizeof(serialEncoding));
        node->setProperty("transport-speed", &speed, sizeof(speed));
        node->setProperty("local-mac-address", address, 6);
        node->release();
    }
    if (!r->attach(IOService::getPlatform())) { r->release(); return; }
    if (auto *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
        chosen->setProperty("mac-address-bluetooth0", address, 6);
        chosen->release();
    }
    radio = r;
    r->registerService();
}

int powerRequest(void *, bool on) { __atomic_store_n(&request, on ? 1u : 2u, __ATOMIC_RELEASE); wake(nullptr); return 0; }

static inline uint32_t btNowMs32() {
    uint32_t ms = static_cast<uint32_t>(nowNs(nullptr) / 1000000ULL);
    return ms ? ms : 1u;
}

__attribute__((noinline))
void btFlushShimRx() {
    (void)vscShim.drainHeldRx(deliverControllerRx);
    if (vscShim.rxFramer.pos == 0 && vscShim.rxAvailable()) {
        (void)vscShim.drainRx(deliverShimRx);
    }
}

__attribute__((noinline))
int btBootWithRetry(uint32_t curMs, uint32_t &lastTxBytes) {
    const bool isRecovery = txGuard.recover_pending;
    if (isRecovery) tb321fu_bt_txguard_begin_recovery(&txGuard, curMs);
    fwRetry.attempts = 0u;
    qbt_info info{};
    qbt_stats st{};
    int e = 0;
    for (;;) {
        e = (configured || addedVotes) ? stopUart() : 0;
        if (!e) e = prepare();
        if (!e) e = qbt_boot(controller, 3000000, address);
        qbt_get_info(controller, &info);
        SET(state, info.state); SET(product, info.product);
        SET(soc, info.soc); SET(rom, info.rom); SET(patch, info.patch); SET(error, e);
        if (receiver) SET(lines, readLines());
        qbt_get_stats(controller, &st);
        SET(segments, st.tlv_sent); SET(acks, st.tlv_acks);
        if (!e) break;
        printf("[TB321FU-BT] boot attempt %u/%u failed: err=%d stage=%u soc=%x rom=%x\n",
               fwRetry.attempts + 1u, fwRetry.max_attempts, e, GET(stage), info.soc, info.rom);
        stopUart();
        if (!tb321fu_bt_fw_retry_on_fail(&fwRetry)) break;
        IOSleep(150);
    }
    if (isRecovery) tb321fu_bt_txguard_end_recovery(&txGuard, e == 0);
    if (!e) {
        IOLockLock(modemLock);
        modemOnline = true;
        IOLockUnlock(modemLock);
        ready = true;
        lastTxBytes = GET(tx);
        // On auto-recovery boot, preserve consec_recoveries until runtime host TX advances
        // so MAX_AUTO=5 prevents infinite recovery loops on persistent runtime TX failures.
        if (!isRecovery) tb321fu_bt_txguard_on_ok(&txGuard);
        publishService();
        SET(stage, 6);
        printf("[TB321FU-BT] ready: soc=%x rom=%x patch=%x baud=%u segs=%u/%u tries=%u bdaddr=%02x:%02x:%02x:%02x:%02x:%02x\n",
               info.soc, info.rom, info.patch, GET(baud), st.tlv_sent, st.tlv_acks,
               fwRetry.attempts + 1u,
               address[0], address[1], address[2], address[3], address[4], address[5]);
    }
    return e;
}

__attribute__((noinline))
void btPumpHostTx(uint32_t curMs, bool &txMore, bool &txFailed) {
    for (unsigned frames = 0; frames < 128; ++frames) {
        btFlushShimRx();
        const int act = vscShim.pullFrame(qbt_transport_tx_take, curMs);
        if (act == 2) { btFlushShimRx(); if (frames == 127) txMore = true; continue; }
        if (act == 1) {
            if (qbt_transmit_capacity(controller) < vscShim.txHave) { txMore = true; break; }
            int err = qbt_transmit(controller, vscShim.txBuf, vscShim.txHave);
            if (err) {
                txFailed = true;
                if (tb321fu_bt_txguard_on_fail(&txGuard, curMs)) {
                    qbt_fail(controller, err);
                }
                break;
            }
            padHciCount(nativeTxStream, nativeCommands, vscShim.txBuf, vscShim.txHave);
            vscShim.consumeForwarded();
            if (frames == 127) txMore = true;
            continue;
        }
        break;
    }
    btFlushShimRx();
}

void worker(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "tb321fu-bluetooth");
    qbt_platform ops{ nullptr, allocBuf, releaseBuf, nowNs, uartWrite, idleTx, setBaud, flow,
                      clockControl, pump, waitUntil, nativeRx, getFirmware, dropFirmware, logBt, hciLog };
    controller = qbt_create(&ops);
    qbt_transport_ops transport{ nullptr, wake, powerRequest };
    modemLock = IOLockAlloc();
    int e = (controller && modemLock && tb321fu_read_or_derive_bdaddr(address))
                ? qbt_transport_init(&transport)
                : ENXIO;
    SET(stage, 1);
    if (e) { SET(error, e); thread_terminate(current_thread()); return; }

    bool active = false;
    size_t emptyTxCapacity = 0;
    uint32_t txStallStartMs = 0, lastTxBytes = 0;
    tb321fu_bt_txguard_init(&txGuard);
    tb321fu_bt_fw_retry_init(&fwRetry, 3u);
    __atomic_store_n(&request, 1, __ATOMIC_RELEASE);
    for (;;) {
        const uint32_t curMs = btNowMs32();
        unsigned action = __atomic_exchange_n(&request, 0, __ATOMIC_ACQ_REL);
        if (action == 1) {
            if (!ready) {
                e = btBootWithRetry(curMs, lastTxBytes);
                if (!e) txStallStartMs = 0;
            }
            qbt_info current{};
            qbt_get_info(controller, &current);
            qbt_transport_power_result(true, e < 0 ? -e : e, current.firmware, GET(baud));
        } else if (action == 2) {
            int shutdown = ready ? qbt_shutdown(controller) : 0;
            int stopped = stopUart();
            vscShim.resetController();
            e = stopped ? stopped : shutdown;
            ready = false; active = false; SET(state, 0); SET(error, e); SET(stage, 1);
            qbt_transport_power_result(false, e < 0 ? -e : e, nullptr, 0);
        }

        uint64_t deadline = UINT64_MAX;
        if (ready) {
            bool attached = qbt_transport_active();
            if (attached != active) {
                if (attached) {
                    nativeTxStream = {}; nativeRxStream = {}; nativeCommands = {};
                    vscShim.resetSession();
                    txStallStartMs = 0;
                    lastTxBytes = GET(tx);
                    if (tb321fu_bt_txguard_on_fresh_client(&txGuard, ready, curMs)) {
                        printf("[TB321FU-BT] fresh client attach after TX fault -> scheduling recovery\n");
                        qbt_shutdown(controller);
                        stopUart();
                        vscShim.resetController();
                        ready = false; active = false;
                        qbt_transport_power_result(false, EIO, nullptr, 0);
                        __atomic_store_n(&request, 1u, __ATOMIC_RELEASE);
                        deadline = 0;
                        continue;
                    }
                } else {
                    vscShim.resetSession();
                    closeNativeStats();
                    txStallStartMs = 0;
                }
                qbt_set_service(controller, attached);
                if (attached) emptyTxCapacity = qbt_transmit_capacity(controller);
                active = attached;
            }
            btFlushShimRx();
            pump(nullptr);
            if (active) vscShim.tickLeSec(curMs);
            btFlushShimRx();
            bool txMore = false;
            bool txFailed = false;
            if (active && !tb321fu_bt_txguard_should_skip_tx(&txGuard)) {
                btPumpHostTx(curMs, txMore, txFailed);
            }
            qbt_step(controller);
            const uint32_t curTxBytes = GET(tx);
            const bool txQueued = txMore || qbt_transport_tx_pending() || vscShim.txPending() ||
                                  (emptyTxCapacity != 0 && qbt_transmit_capacity(controller) < emptyTxCapacity) ||
                                  !idleTx(nullptr);
            if (curTxBytes != lastTxBytes) {
                lastTxBytes = curTxBytes;
                txStallStartMs = 0;
                if (!txFailed) tb321fu_bt_txguard_on_ok(&txGuard);
            } else if (active && txQueued) {
                if (!txStallStartMs) txStallStartMs = curMs;
                else if (static_cast<uint32_t>(curMs - txStallStartMs) >= TB321FU_BT_TXGUARD_STALL_MS) {
                    printf("[TB321FU-BT] TX stall detected (%u ms without progress) -> tripping TxGuard\n",
                           static_cast<unsigned>(curMs - txStallStartMs));
                    txStallStartMs = 0;
                    (void)tb321fu_bt_txguard_trip_immediate(&txGuard, curMs);
                    qbt_fail(controller, -ETIMEDOUT);
                }
            } else {
                txStallStartMs = 0;
            }
            qbt_info info{};
            qbt_get_info(controller, &info);
            if (info.state == 3 || txGuard.wedged) {
                if (!txGuard.wedged) (void)tb321fu_bt_txguard_trip_immediate(&txGuard, curMs);
                bool cleanHwErrDelivered = false;
                if (active && tb321fu_bt_txguard_take_hw_err(&txGuard)) {
                    static const uint8_t kHwErr[4] = { 0x04u, 0x10u, 0x01u, 0x01u };
                    (void)vscShim.enqueueRx(kHwErr, sizeof(kHwErr));
                    btFlushShimRx();
                    cleanHwErrDelivered = (vscShim.rxFramer.pos == 0 && vscShim.rxAvailable() == 0);
                }
                e = info.error < 0 ? info.error : -EIO;
                SET(state, info.state); SET(error, e); SET(stage, 1);
                qbt_shutdown(controller);
                stopUart();
                vscShim.resetController();
                ready = false; active = false;
                if (!txGuard.recover_pending || !cleanHwErrDelivered) {
                    qbt_transport_power_result(false, -e, nullptr, 0);
                }
                if (txGuard.recover_pending) {
                    printf("[TB321FU-BT] TxGuard auto-recovery #%u scheduled (err=%d)\n",
                           txGuard.consec_recoveries + 1u, e);
                    IOSleep(200);
                    __atomic_store_n(&request, 1u, __ATOMIC_RELEASE);
                    deadline = 0;
                }
            } else {
                deadline = qbt_deadline(controller);
                if (active && (txMore || vscShim.hasReadyWork() || vscShim.hasDrainableRx())) {
                    const uint64_t soon = nowNs(nullptr) + 1000000ULL;
                    if (deadline > soon) deadline = soon;
                }
                if (active && vscShim.leSecWaiting()) {
                    const uint64_t leSoon = nowNs(nullptr) + 200000000ULL;
                    if (deadline > leSoon) deadline = leSoon;
                }
                if (active && txStallStartMs != 0) {
                    const uint64_t stallChk = nowNs(nullptr) + 500000000ULL;
                    if (deadline > stallChk) deadline = stallChk;
                }
                if (active && __atomic_load_n(&opd2404_bt_tty_drain_waiters, __ATOMIC_ACQUIRE)) {
                    if (!vscShim.txPending() &&
                        qbt_transmit_capacity(controller) == emptyTxCapacity && idleTx(nullptr)) {
                        if (!opd2404_bt_tty_wire_idle()) deadline = 0;
                    } else if (deadline == UINT64_MAX) {
                        deadline = nowNs(nullptr) + 1000000;
                    }
                }
            }
        }
        if (!active) opd2404_bt_tty_finish_close();
        if (deadline) waitUntil(nullptr, deadline);
    }
}
} // namespace

extern "C" int opd2404_bt_modem_get(int *bits) {
    IOLockLock(modemLock);
    int error = ENXIO;
    if (modemOnline) {
        const uint32_t ios = uart[0x908 / 4];
        if (ios != UINT32_MAX) {
            *bits = TIOCM_DSR | TIOCM_CAR | (clientDtr ? TIOCM_DTR : 0) |
                    ((ios & 2) ? 0 : TIOCM_CTS) | (receiverReadyLocked() ? TIOCM_RTS : 0);
            error = 0;
        } else error = EIO;
    }
    IOLockUnlock(modemLock);
    return error;
}
extern "C" int opd2404_bt_modem_set(int mask, int bits) {
    IOLockLock(modemLock);
    const int error = modemOnline ? 0 : ENXIO;
    if (modemOnline) {
        if (mask & TIOCM_DTR) clientDtr = bits & TIOCM_DTR;
        if (mask & TIOCM_RTS) { clientRts = bits & TIOCM_RTS; writeRfrLocked(); }
    }
    IOLockUnlock(modemLock);
    return error;
}
extern "C" void tb321fu_bluetooth_start(void) {
    if (__atomic_exchange_n(&started, 1, __ATOMIC_ACQ_REL)) return;
    // Publish /arm-io/bluetooth local-mac-address & /chosen/mac-address-bluetooth0 synchronously
    // before launchd spawns stock bluetoothd so FindLocalMacAddress never sees all-00s on boot.
    (void)tb321fu_read_or_derive_bdaddr(address);
    thread_t t = THREAD_NULL;
    if (kernel_thread_start(worker, nullptr, &t) == KERN_SUCCESS) thread_deallocate(t);
}
extern "C" unsigned tb321fu_bluetooth_report(char *out, size_t room) {
    if (!GET(stage)) return 0;
    int n = snprintf(out, room,
        "TB321FU bluetooth: stage=%u err=%d fw=%x baud=%u div=%u lines=%x tx=%u rx=%u irq=%u state=%u soc=%x rom=%x patch=%x segs=%u/%u cmd=%u rep=%u adv=%u opens=%u vsc=%llu scan=%llu le_pb=%llu le_syn=%llu std_err=%u ibs_slp=%u ibs_wk=%u txg=(%u/%u) lesec=(%u/%u) sco_enh=%llu fw_ret=%u\n",
        GET(stage), GET(error), GET(fw), GET(baud), GET(div), GET(lines), GET(tx), GET(rx), GET(irqs),
        GET(state), GET(soc), GET(rom), GET(patch), GET(segments), GET(acks),
        GET(discovery), GET(replies), GET(reports), qbt_transport_activity[2],
        static_cast<unsigned long long>(vscShim.vscCount),
        static_cast<unsigned long long>(vscShim.scanTranslated),
        static_cast<unsigned long long>(vscShim.leAclPbFixed),
        static_cast<unsigned long long>(vscShim.leReadySynth),
        __atomic_load_n(&btStdErrors, __ATOMIC_RELAXED), GET(txClockSleeps), GET(txClockWakes),
        __atomic_load_n(&txGuard.trips, __ATOMIC_RELAXED),
        __atomic_load_n(&txGuard.recoveries, __ATOMIC_RELAXED),
        __atomic_load_n(&vscShim.leSec.injected, __ATOMIC_RELAXED),
        __atomic_load_n(&vscShim.leSec.dropped_late, __ATOMIC_RELAXED),
        static_cast<unsigned long long>(__atomic_load_n(&vscShim.scoTranslated, __ATOMIC_RELAXED)),
        __atomic_load_n(&fwRetry.total_retries, __ATOMIC_RELAXED));
    return (n > 0 && static_cast<size_t>(n) < room) ? static_cast<unsigned>(n) : 0;
}
