// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU (SM8650P / kirby) WCN7850 power rails, PCIe0 RC/PHY bring-up, and
// conflict-free Apps SMMU CB69 / SMR[106] (SID 0x1401) 128 MiB DMA arena.
//   - 7 WCN RPMh VRM rails via DRV2 TCS 1 (Tb321fuWcnPower.h, voltage + mode=7 + enable=1)
//   - TLMM GPIOs: WLAN_EN=16, PERST#=94, CLKREQ_N=95, WAKE_N=96 (leaves BT_EN=17 to BT driver)
//   - GCC PCIe0 GDSCs/clocks/resets + TCSR 0x01ff1100
//   - 115-entry Kirby PCIe0 PHY sequence (Tb321fuPciePhyData.h)
//   - Fixed Apps SMMU CB69 (0x150c5000) / SMR[106] = 0x80001401 -> 128 MiB WC arena @ IOVA 0x98000000
//   - PARF BDF-to-SID hash table (0x01c02054 = 0x01000100)
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/c++/OSSharedPtr.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "PadPlatformLock.h"
#include "Tb321fuWcnPower.h"
#include "Tb321fuPciePhyData.h"
extern "C" {
#include "QcomRpmh.h"
}

extern "C" {
void opd2404_wifi_start(void) __attribute__((weak_import));
void tb321fu_bluetooth_start(void) __attribute__((weak_import));
extern volatile uint32_t tb321fu_gpu_stage __attribute__((weak_import));

extern uint8_t *native_ufs_extra_va;
extern volatile uint32_t native_ufs_extra_iova;
extern volatile uint32_t native_ufs_extra_bytes;
extern volatile uint32_t native_ufs_extra_uncached;
extern volatile uint32_t native_ufs_extra_stream;
}

namespace {
constexpr uint32_t kWifiIova = 0x98000000u;
constexpr uint32_t kWifiArenaSize = 128u << 20;
constexpr unsigned kWifiSmmuBank = 69u;
constexpr unsigned kWifiSmmuSlot = 106u;
constexpr uint32_t kSmmuFaultMask = 0xc00001feu;

struct WifiPowerState {
    unsigned attempts, step, rails, phy, ltssm, root;
    uint32_t core, domain, clocks, endpoint, bar, version, bhi, ee, bank, slot;
    uint32_t sidRoot, sidRadio, sidConfig;
};

WifiPowerState gWifiPower{};
volatile unsigned gWifiPowerReady = 0;
volatile unsigned gWifiStarted = 0;

IOMemoryMap *gSmmuKeep = nullptr;
uintptr_t gSmmuVa = 0;
uintptr_t gCbVa = 0;

inline uint32_t rd32(uintptr_t base, unsigned offset) {
    return *reinterpret_cast<volatile uint32_t *>(base + offset);
}
inline void wr32(uintptr_t base, unsigned offset, uint32_t value) {
    *reinterpret_cast<volatile uint32_t *>(base + offset) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}
inline void setBits(uintptr_t base, unsigned offset, uint32_t mask, uint32_t value) {
    wr32(base, offset, (rd32(base, offset) & ~mask) | value);
}

OSSharedPtr<IOMemoryMap> mapMmio(uint64_t pa, size_t size) {
    IODeviceMemory *mem = IODeviceMemory::withRange(pa, size);
    IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (mem) mem->release();
    return OSSharedPtr<IOMemoryMap>(map, OSNoRetain);
}

bool waitBits(uintptr_t base, unsigned offset, uint32_t mask, uint32_t value, unsigned attempts) {
    while (attempts--) {
        const uint32_t reg = rd32(base, offset);
        if (reg != UINT32_MAX && (reg & mask) == value) return true;
        IODelay(10);
    }
    return false;
}

void cleanToPoc(const void *start, size_t length) {
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = static_cast<uintptr_t>(4) << ((ctr >> 16) & 15u);
    for (uintptr_t a = reinterpret_cast<uintptr_t>(start) & ~(line - 1);
         a < reinterpret_cast<uintptr_t>(start) + length; a += line) {
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

bool tlbFlush(uintptr_t cb) {
    wr32(cb, 0x618, 0); // TLBIASID
    wr32(cb, 0x7f0, 0); // TLBSYNC
    for (unsigned i = 0; i < 100000; ++i) {
        if ((rd32(cb, 0x7f4) & 1u) == 0) return true;
        IODelay(1);
    }
    return false;
}

// Vote all 7 WCN7850 VRM rails via APSS RSC DRV2 active TCS slot 2 (voltage, mode=7, enable=1)
// without touching IRQ_ENABLE so Nt01RpmhController keeps exclusive ownership of GIC SPI 5 (TCS 0/1).
bool voteWcnRails(WifiPowerState &state) {
    PadPlatformGuard guard(PadPlatformResource::Rpmh);
    if (!guard) return false;

    constexpr unsigned kSlot = 2u;
    constexpr uint32_t kBit = 1u << kSlot;
    auto rsc = mapMmio(0x17a20000ULL, 0x10000);
    if (!rsc) return false;
    const uintptr_t root = rsc->getVirtualAddress();
    const uint32_t id = rd32(root, 0);
    if (id != 0x00030200u || rd32(root, 0xc) != 0x800c8104u) return false;

    const auto l = qcom_rsc_layout(id);
    const uintptr_t tcs = root + 0xd00;
    const uintptr_t own = tcs + kSlot * l.tcs_stride;
    if (rd32(own, l.status) != 1 || rd32(own, l.cmd_enable) || rd32(own, l.control)) {
        return false;
    }

    state.step = 2;
    for (unsigned i = 0; i < tb_wcn::supplies; ++i) {
        const uint32_t base = tb_wcn::base[i];
        const uint32_t addresses[3] = { base, base + 8u, base + 4u };
        const uint32_t values[3] = { tb_wcn::millivolts[i], 7u, 1u };
        QcomRpmhWrite writes[24]{};
        const unsigned count = qcom_rpmh_active_request(&l, kSlot, addresses, values, 3, writes, 24);
        if (!count) return false;
        for (unsigned j = 0; j < count; ++j) wr32(tcs, writes[j].offset, writes[j].value);
        constexpr uint32_t kResp = (1u << 16) | (1u << 8);
        bool completed = false;
        for (unsigned w = 0; w < 2000; ++w) {
            bool allDone = (rd32(own, l.status) == 1u);
            for (unsigned k = 0; k < 3 && allDone; ++k) {
                if ((rd32(own, 0x40 + k * l.cmd_stride) & kResp) != kResp) allDone = false;
            }
            if (allDone) { completed = true; break; }
            IODelay(10);
        }
        wr32(own, l.control, 1u << 16);
        const unsigned end = qcom_rpmh_finish(&l, kSlot, writes, 24);
        for (unsigned j = 0; j < end; ++j) wr32(tcs, writes[j].offset, writes[j].value);
        wr32(own, l.wait_for_cmpl, 0);
        wr32(tcs, l.irq_clear, kBit);
        if (!completed) return false;
        ++state.rails;
    }
    return true;
}

bool setupOutboundAtu(uintptr_t atu, unsigned region, uint32_t base, uint32_t bytes,
                      uint32_t target, uint32_t type) {
    const uintptr_t r = atu + region * 0x200;
    wr32(r, 4, 0);
    if (!waitBits(r, 4, 1u << 31, 0, 100)) return false;
    wr32(r, 8, base); wr32(r, 0xc, 0);
    wr32(r, 0x10, base + bytes - 1); wr32(r, 0x20, 0);
    wr32(r, 0x14, target); wr32(r, 0x18, 0);
    wr32(r, 0, type); wr32(r, 4, 1u << 31);
    return waitBits(r, 4, 1u << 31, 1u << 31, 100);
}

bool setupWifiDmaDomain(WifiPowerState &s, uintptr_t cfg, uintptr_t parf) {
    PadPlatformGuard guard(PadPlatformResource::AppsSmmu);
    if (!guard) return false;

    if ((rd32(cfg, 4) & 4u) || rd32(cfg, 0) != 0x110717cbu) return false;
    if (!gSmmuKeep) {
        auto m = mapMmio(0x15000000ULL, 0xd0000);
        if (!m) return false;
        gSmmuKeep = m.detach();
        gSmmuVa = gSmmuKeep->getVirtualAddress();
    }
    const uintptr_t smmu = gSmmuVa;
    const uint32_t scr0 = rd32(smmu, 0);
    if ((scr0 & 9u) || scr0 == UINT32_MAX) return false;

    const uint32_t id0 = rd32(smmu, 0x20);
    const uint32_t id1 = rd32(smmu, 0x24);
    const uint32_t id2 = rd32(smmu, 0x28);
    const unsigned nsmr = id0 & 255u;
    const unsigned banks = id1 & 255u;
    const unsigned pages = 1u << (((id1 >> 28) & 7u) + 1u);
    const uint32_t ps = (id2 >> 4) & 15u;
    if (kWifiSmmuSlot >= nsmr || kWifiSmmuBank >= banks || ps > 5u) return false;

    const uintptr_t cb = smmu + (pages + kWifiSmmuBank) * 4096u;
    s.step = 14;
    s.bank = kWifiSmmuBank;
    s.slot = kWifiSmmuSlot;

    if (gCbVa == cb && native_ufs_extra_va && native_ufs_extra_bytes == kWifiArenaSize) {
        const uint32_t staleFsr = rd32(cb, 0x58);
        if (staleFsr & kSmmuFaultMask) wr32(cb, 0x58, staleFsr);
        bzero(native_ufs_extra_va, kWifiArenaSize);
        if (!tlbFlush(cb)) return false;
        wr32(cb, 0, 0x61);
        __asm__ volatile("isb" ::: "memory");
        if ((rd32(cb, 0) & 0x61) != 0x61 || (rd32(cb, 0x58) & kSmmuFaultMask)) return false;
        s.step = 17;
    } else {
        constexpr unsigned kLeaves = kWifiArenaSize >> 21; // 64 L3 pages for 128 MiB
        constexpr unsigned kTableBytes = (2 + kLeaves) * 4096u;
        const IOOptionBits opts = static_cast<IOOptionBits>(kIODirectionInOut) |
                                  static_cast<IOOptionBits>(kIOMemoryMapperNone);
        OSSharedPtr<IOBufferMemoryDescriptor> tables(IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task, opts, kTableBytes, 4096), OSNoRetain);
        OSSharedPtr<IOBufferMemoryDescriptor> arena(IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task, opts | kIOMapWriteCombineCache, kWifiArenaSize, 4096), OSNoRetain);
        s.step = 15;
        if (!tables || !arena || !tables->getBytesNoCopy() || !arena->getBytesNoCopy()) return false;
        if (tables->prepare() != kIOReturnSuccess || arena->prepare() != kIOReturnSuccess) return false;

        auto *words = static_cast<uint64_t *>(tables->getBytesNoCopy());
        bzero(words, kTableBytes);
        uint64_t root = 0;
        for (unsigned i = 0; i < 2 + kLeaves; ++i) {
            IOByteCount len = 0;
            const uint64_t pa = tables->getPhysicalSegment(i * 4096u, &len, kIOMemoryMapperNone);
            if (!pa || pa >= (1ULL << 36) || (pa & 4095u) || len < 4096u) return false;
            if (i == 0) root = pa;
            else if (i == 1) words[kWifiIova >> 30] = pa | 3ULL;
            else words[512 + ((kWifiIova >> 21) & 511u) + (i - 2)] = pa | 3ULL;
        }
        for (unsigned at = 0; at < kWifiArenaSize;) {
            IOByteCount len = 0;
            const uint64_t pa = arena->getPhysicalSegment(at, &len, kIOMemoryMapperNone);
            if (!pa || pa >= (1ULL << 36) || (pa & 4095u) || !len || (len & 4095u) ||
                len > kWifiArenaSize - at || len > (1ULL << 36) - pa) return false;
            for (unsigned j = 0; j < len; j += 4096u) {
                words[1024 + ((at + j) >> 12)] = (pa + j) | (3ULL << 53) | (1u << 10) | (1u << 6) | 3ULL;
            }
            at += static_cast<unsigned>(len);
        }
        bzero(arena->getBytesNoCopy(), kWifiArenaSize);
        cleanToPoc(words, kTableBytes);

        s.step = 16;
        wr32(cb, 0, 0);
        wr32(smmu, 0x1800 + 4u * kWifiSmmuBank, 1u);       // CBA2R.VA64 = 1
        wr32(smmu, 0x1000 + 4u * kWifiSmmuBank, 0x10000u); // CBAR = S1_TRANS_S2_BYPASS
        if (rd32(smmu, 0x1800 + 4u * kWifiSmmuBank) != 1u ||
            rd32(smmu, 0x1000 + 4u * kWifiSmmuBank) != 0x10000u) return false;

        const uint32_t staleFsr = rd32(cb, 0x58);
        if (staleFsr & kSmmuFaultMask) wr32(cb, 0x58, staleFsr);
        if (rd32(cb, 0x58) & kSmmuFaultMask) return false;

        wr32(cb, 0x10, ps | (7u << 15));                   // TCR2: SEP=7, PASIZE=1 (36-bit)
        wr32(cb, 0x20, static_cast<uint32_t>(root));
        wr32(cb, 0x24, static_cast<uint32_t>(root >> 32));
        wr32(cb, 0x30, 32u | (1u << 23));                  // TCR: T0SZ=32, 4K TG0, NC walks
        wr32(cb, 0x38, 0x44u);                             // MAIR0: Normal NC matching WC
        if (rd32(cb, 0x20) != static_cast<uint32_t>(root) ||
            rd32(cb, 0x24) != static_cast<uint32_t>(root >> 32) ||
            rd32(cb, 0x30) != (32u | (1u << 23)) || !tlbFlush(cb)) return false;

        // Route SMR[106] = 0x80001401 -> S2CR[106] = CB69
        wr32(smmu, 0x0c00 + 4u * kWifiSmmuSlot, kWifiSmmuBank);
        wr32(smmu, 0x0800 + 4u * kWifiSmmuSlot, 0x80001401u);
        if (rd32(smmu, 0x0c00 + 4u * kWifiSmmuSlot) != kWifiSmmuBank ||
            rd32(smmu, 0x0800 + 4u * kWifiSmmuSlot) != 0x80001401u) return false;

        // Keep backing allocations pinned for the boot once hardware holds root PA.
        uint8_t *arenaVa = static_cast<uint8_t *>(arena->getBytesNoCopy());
        (void)tables.detach();
        (void)arena.detach();
        wr32(cb, 0, 0x61u); // M | CFRE | CFIE
        __asm__ volatile("isb" ::: "memory");
        if ((rd32(cb, 0) & 0x61u) != 0x61u || (rd32(cb, 0x58) & kSmmuFaultMask)) return false;

        gCbVa = cb;
        native_ufs_extra_va = arenaVa;
        native_ufs_extra_iova = kWifiIova;
        native_ufs_extra_bytes = kWifiArenaSize;
        native_ufs_extra_uncached = 1;
        native_ufs_extra_stream = 0x80000000u | kWifiSmmuSlot | (kWifiSmmuBank << 16);
        s.step = 17;
    }

    // Program PCIe0 PARF BDF-to-SID hash table (CRC-8/ATM of RID 0x0100 = 0x15 -> +0x2054 = 0x01000100).
    uint8_t hash = 0;
    for (unsigned byte = 0; byte < 2; ++byte) {
        hash ^= (byte == 0) ? 1u : 0u;
        for (unsigned bit = 0; bit < 8; ++bit)
            hash = static_cast<uint8_t>((static_cast<unsigned>(hash) << 1) ^ ((hash & 0x80u) ? 7u : 0u));
    }
    const unsigned entry = 0x2000u + 4u * hash;
    constexpr uint32_t kSid = (0x100u << 16) | (1u << 8);
    setBits(parf, 0x2c00, 1u, 0u);
    for (unsigned i = 0; i < 256; ++i) wr32(parf, 0x2000u + 4u * i, 0u);
    wr32(parf, entry, kSid);
    s.sidRoot = rd32(parf, 0x2000);
    s.sidRadio = rd32(parf, entry);
    s.sidConfig = rd32(parf, 0x2c00);
    if (s.sidRoot || s.sidRadio != kSid || (s.sidConfig & 1u)) return false;
    s.step = 18;
    return true;
}

void enumerateEndpoint(uintptr_t root, uintptr_t parf, WifiPowerState &s) {
    constexpr uint32_t kCfg = 0x60100000u, kBar = 0x60400000u, kBarBytes = 0x200000u;
    auto atu = mapMmio(0x60001000ULL, 0x1000);
    auto cfg = mapMmio(kCfg, 0x1000);
    if (!atu || !cfg) return;
    const uintptr_t a = atu->getVirtualAddress(), c = cfg->getVirtualAddress();

    wr32(root, 0x18, (rd32(root, 0x18) & 0xff000000u) | 0x00010100u);
    if (!setupOutboundAtu(a, 0, kCfg, 0x100000u, 0x01000000u, 4u)) return;
    s.step = 10;

    for (unsigned i = 0; i < 40; ++i) {
        s.endpoint = rd32(c, 0);
        if (s.endpoint == 0x110717cbu) break;
        IOSleep(5);
    }
    if (s.endpoint != 0x110717cbu) return;

    uint32_t command = rd32(c, 4) & 0xffffu;
    if (command & 4u) {
        wr32(c, 4, command & ~7u);
        command = rd32(c, 4) & 0xffffu;
    }
    const uint32_t origBar = rd32(c, 0x10);
    if ((command & 4u) || (origBar & 1u) || ((origBar >> 1) & 3u) == 1u) return;

    wr32(c, 4, command & ~3u);
    wr32(c, 0x10, UINT32_MAX);
    const uint32_t mask = rd32(c, 0x10);
    wr32(c, 0x10, origBar);
    if ((mask & ~15u) != ~(kBarBytes - 1u) || (mask & 1u) ||
        !setupOutboundAtu(a, 1, kBar, kBarBytes, kBar, 0u)) {
        wr32(c, 4, command);
        return;
    }
    s.step = 11;
    wr32(root, 0x20, ((kBar + kBarBytes - 1u) & 0xfff00000u) | (kBar >> 16));
    wr32(root, 4, (rd32(root, 4) & 0xffffu) | 6u);
    wr32(c, 0x10, kBar | (mask & 15u));
    if ((mask & 6u) == 4u) wr32(c, 0x14, 0u);
    s.bar = rd32(c, 0x10);
    if ((s.bar & ~15u) != kBar) return;
    wr32(c, 4, (command & ~4u) | 2u); // MMIO only until SMMU domain is programmed
    if ((rd32(c, 4) & 6u) != 2u) return;

    auto regs = mapMmio(kBar, 0x20000);
    if (!regs) return;
    s.step = 12;
    const uintptr_t m = regs->getVirtualAddress();
    bool bhiReady = false;
    for (unsigned i = 0; i < 100; ++i) {
        s.version = rd32(m, 8);
        s.bhi = rd32(m, 0x28);
        if (s.bhi && !(s.bhi & 3u) && s.bhi <= 0x20000u - 0x40u) {
            s.ee = rd32(m, s.bhi + 0x28u);
            if (s.ee < 8u) { bhiReady = true; break; }
        } else {
            s.ee = UINT32_MAX;
        }
        IOSleep(5);
    }
    if (!bhiReady) return;
    s.step = 13;
    (void)setupWifiDmaDomain(s, c, parf);
}

void trainPcie0(WifiPowerState &s, bool isRetry) {
    s.step = 3;
    s.clocks = 0; s.phy = 0; s.ltssm = 0; s.root = 0;
    s.endpoint = 0; s.bar = 0; s.version = 0; s.bhi = 0; s.ee = 0;
    s.sidRoot = 0; s.sidRadio = 0; s.sidConfig = 0;

    auto gpio = mapMmio(0x0f110000ULL, 0x1000); // GPIO 16 WLAN_EN
    auto pins = mapMmio(0x0f15e000ULL, 0x3000); // GPIO 94 PERST#, 95 CLKREQ_N, 96 WAKE_N
    auto gcc  = mapMmio(0x00100000ULL, 0x70000);
    auto ref  = mapMmio(0x01ff1000ULL, 0x1000);
    if (!gpio || !pins || !gcc || !ref) return;
    const uintptr_t w = gpio->getVirtualAddress();
    const uintptr_t p = pins->getVirtualAddress();
    const uintptr_t g = gcc->getVirtualAddress();

    // Assert PERST#, configure CLKREQ/WAKE, cycle WLAN_EN (leave BT_EN GPIO 17 untouched).
    setBits(p, 4, 2, 0);
    setBits(p, 0, 0x3ff, 0x201);
    setBits(p, 0x1000, 0x3ff, 7);
    setBits(p, 0x2000, 0x3ff, 3);
    setBits(w, 4, 2, 0);
    setBits(w, 0, 0x3ff, (1u << 9) | (7u << 6) | 3u);
    IOSleep(isRetry ? 100 : 60);
    setBits(w, 4, 2, 2);
    IOSleep(isRetry ? 100 : 80);

    s.step = 4;
    setBits(g, 0x5214c, 9, 0);
    setBits(g, 0x6b004, 1, 0);
    setBits(g, 0x6c000, 1, 0);
    const bool coreOn = waitBits(g, 0x6b004, 1u << 31, 1u << 31, 2000);
    const bool phyOn  = waitBits(g, 0x6c000, 1u << 31, 1u << 31, 2000);
    s.core = rd32(g, 0x6b004);
    s.domain = rd32(g, 0x6c000);
    if (!coreOn || !phyOn) return;

    s.step = 5;
    setBits(g, 0x6b078, 0x71f, 0); setBits(g, 0x6b074, 1, 1);
    setBits(g, 0x6b05c, 0x71f, 0x605); setBits(g, 0x6b058, 1, 1);
    if (!waitBits(g, 0x6b074, 1, 0, 500) || !waitBits(g, 0x6b058, 1, 0, 500)) return;
    setBits(g, 0x6b070, 3, 2);
    setBits(g, 0x52008, 0x7f, 0x7f);
    constexpr uint32_t kVote0 = (1u << 12) | (1u << 19) | (1u << 22);
    setBits(g, 0x52000, kVote0, kVote0);
    setBits(ref->getVirtualAddress(), 0x100, 1, 1);

    constexpr unsigned kBranches[4] = { 0x6b020, 0x6b02c, 0x6b038, 0x6b03c };
    for (unsigned i = 0; i < 4; ++i) {
        if (waitBits(g, kBranches[i], 1u << 31, 0, 1000)) s.clocks |= (1u << i);
    }
    if (s.clocks != 15u) return;

    s.step = 6;
    constexpr unsigned kResets[2] = { 0x6b000, 0x6c01c };
    for (unsigned off : kResets) {
        setBits(g, off, 1, 1); IOSleep(1); setBits(g, off, 1, 0); IOSleep(1);
    }

    auto parf = mapMmio(0x01c00000ULL, 0x3000);
    auto phy  = mapMmio(0x01c06000ULL, 0x2000);
    auto dbi  = mapMmio(0x60000000ULL, 0x1000);
    if (!parf || !phy || !dbi) return;
    const uintptr_t f = parf->getVirtualAddress();
    const uintptr_t q = phy->getVirtualAddress();
    const uintptr_t d = dbi->getVirtualAddress();

    setBits(f, 0x1b0, 1u << 8, 0);
    wr32(f, 0x1000, 4); setBits(f, 0x40, 1, 0);
    wr32(f, 0x350, 0); wr32(f, 0, 0x365e);
    setBits(f, 0x174, 1u << 4, 1u << 4);
    wr32(f, 0x358, 0x4000000);

    // TB321FU Kirby 115-entry PCIe0 PHY sequence (1.5.10.184 dtb_6.dts).
    for (const auto &word : tb_pcie::phySequence) {
        wr32(q, word.offset, word.value);
    }
    const bool ready = waitBits(q, 0x214, 1u << 6, 0, 2000);
    s.phy = rd32(q, 0x214);
    if (!ready) return;

    s.step = 7;
    setBits(g, 0x6b070, 3, 0);
    if (!waitBits(g, 0x6b048, 1u << 31, 0, 1000)) return;
    s.root = rd32(d, 0);
    if ((s.root & 0xffffu) != 0x17cbu) return;

    setBits(p, 4, 2, 2); // Deassert PERST#
    IOSleep(20);
    setBits(f, 0x1b0, 1u << 8, 1u << 8); // LTSSM_EN
    s.step = 8;
    for (unsigned i = 0; i < 1000; ++i) {
        s.ltssm = rd32(d, 0x728) & 63u;
        if (s.ltssm == 0x11u && (rd32(d, 0x72c) & 16u)) { s.step = 9; break; }
        IOSleep(1);
    }
    if (s.step == 9) enumerateEndpoint(d, f, s);
}

void wifiPowerWorker(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "tb321fu-wcn-power");

    unsigned wantWifi = 1, wantBt = 1;
    PE_parse_boot_argn("wifi", &wantWifi, sizeof(wantWifi));
    PE_parse_boot_argn("bluetooth", &wantBt, sizeof(wantBt));
    if (!wantWifi && !wantBt) {
        thread_terminate(current_thread());
        return;
    }

    // Give Adreno 750 GMU a moment to finish its initial DRV2 TCS0 boot sequence first.
    if (&tb321fu_gpu_stage) {
        for (unsigned i = 0; i < 600 && tb321fu_gpu_stage < 4; ++i) IOSleep(10);
    }

    printf("[TB321FU-WIFI] worker start gpu_stage=%u\n", &tb321fu_gpu_stage ? tb321fu_gpu_stage : 0u);
    WifiPowerState state{};
    state.step = 1;
    bool railsReady = false;
    for (unsigned v = 0; v < 3; ++v) {
        state.rails = 0;
        if (voteWcnRails(state)) { railsReady = true; break; }
        IOSleep(20);
    }
    printf("[TB321FU-WIFI] railsReady=%u rails=%u\n", railsReady ? 1u : 0u, state.rails);

    if (railsReady && wantWifi) {
        for (unsigned attempt = 1; attempt <= 3; ++attempt) {
            state.attempts = attempt;
            printf("[TB321FU-WIFI] trainPcie0 attempt=%u\n", attempt);
            trainPcie0(state, attempt > 1);
            if (state.step == 18) break;
            printf("[TB321FU-WIFI] power attempt %u stopped at step=%u clocks=%x phy=%x ltssm=%x ep=%08x bhi=%x ee=%x\n",
                   attempt, state.step, state.clocks, state.phy, state.ltssm, state.endpoint, state.bhi, state.ee);
        }
    }
    gWifiPower = state;
    __atomic_store_n(&gWifiPowerReady, 1u, __ATOMIC_RELEASE);
    printf("[TB321FU-WIFI] rails=%u attempts=%u step=%u gdsc=%08x,%08x clocks=%x phy=%x ltssm=%x ep=%08x bar=%08x bhi=%x ee=%x cb=%u slot=%u sid=%08x\n",
           state.rails, state.attempts, state.step, state.core, state.domain, state.clocks, state.phy,
           state.ltssm, state.endpoint, state.bar, state.bhi, state.ee, state.bank, state.slot, state.sidRadio);

    if (railsReady) {
        if (wantBt && tb321fu_bluetooth_start) tb321fu_bluetooth_start();
        if (wantWifi && state.step == 18 && opd2404_wifi_start) opd2404_wifi_start();
    }
    thread_terminate(current_thread());
}
} // namespace

extern "C" int tb321fu_wifi_extra_fault(uint32_t *out) {
    if (!out) return -1;
    bzero(out, 10 * sizeof(uint32_t));
    if (!gSmmuVa || !gCbVa) return -1;
    out[0] = rd32(gSmmuVa, 0x48); // GFSR
    out[1] = rd32(gSmmuVa, 0x4c); // GFSYNR0
    out[2] = rd32(gCbVa, 0x58);   // CB FSR
    out[3] = rd32(gCbVa, 0x60);   // CB FAR_LO
    out[4] = rd32(gCbVa, 0x64);   // CB FAR_HI
    out[5] = rd32(gCbVa, 0x68);   // CB FSYNR0
    return 0;
}

extern "C" bool opd2404_wifi_retrain_pci(void) {
    WifiPowerState state = gWifiPower;
    ++state.attempts;
    trainPcie0(state, true);
    gWifiPower = state;
    __atomic_store_n(&gWifiPowerReady, 1u, __ATOMIC_RELEASE);
    printf("[TB321FU-WIFI] retrain attempts=%u step=%u ltssm=%x ep=%08x bhi=%x ee=%x cb=%u slot=%u\n",
           state.attempts, state.step, state.ltssm, state.endpoint, state.bhi, state.ee, state.bank, state.slot);
    return state.step == 18;
}

extern "C" void tb321fu_wifi_power_start(void) {
    unsigned idle = 0;
    if (!__atomic_compare_exchange_n(&gWifiStarted, &idle, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;
    thread_t t = THREAD_NULL;
    if (kernel_thread_start(wifiPowerWorker, nullptr, &t) == KERN_SUCCESS)
        thread_deallocate(t);
}

extern "C" unsigned tb321fu_wifi_power_report(char *text, size_t room) {
    if (!text || !room) return 0;
    const unsigned ready = __atomic_load_n(&gWifiPowerReady, __ATOMIC_ACQUIRE);
    const WifiPowerState w = gWifiPower;
    const int n = snprintf(text, room,
        "TB321FU wifi-power: ready=%u attempts=%u step=%u rails=%u gdsc=%08x,%08x clocks=%x phy=%x root=%08x ltssm=%x ep=%08x bar=%08x mhi=%08x bhi=%x ee=%x cb=%u slot=%u sid=%08x,%08x,%08x\n",
        ready, w.attempts, w.step, w.rails, w.core, w.domain, w.clocks, w.phy, w.root, w.ltssm,
        w.endpoint, w.bar, w.version, w.bhi, w.ee, w.bank, w.slot, w.sidRoot, w.sidRadio, w.sidConfig);
    return n > 0 && static_cast<size_t>(n) < room ? static_cast<unsigned>(n) : 0;
}
