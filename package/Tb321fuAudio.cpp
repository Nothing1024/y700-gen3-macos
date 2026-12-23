// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU (SM8650P / kirby) speaker audio driver for macOS 27.3:
//   - Apps SMMU CB68 (0x150c4000) Stage-1 Bypass for SMR[103..105] (0x1001, 0x1081, 0x1061)
//   - 128 KiB <4 GiB WC DMA period buffer @ 0xB7000000 (dspAddr = 0x1B7000000)
//   - QUP2 SE0 I2C (0x00880000, GPIO 0/1, GCC 0x52010 bit 4 via Tb321fuQup2VoteLock.h) -> 2x AW88461 (0x34 L / 0x37 R)
//   - AW88461 reset GPIOs 120 (L) & 128 (R); Secondary TDM GPIOs 121..124
//   - AudioReach Secondary TDM sink (0x0700100E, 8 slots x 32-bit @ 48 kHz) over GLINK "adsp_apps"
//   - Publishes ShengAudio IOKit service for /Library/Audio/Plug-Ins/HAL/ShengAudio.driver
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSSharedPtr.h>
#include <libkern/c++/OSMetaClass.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>
#include <string.h>

#include "PadPlatformLock.h"
#include "Tb321fuQup2VoteLock.h"
extern "C" {
#include "ShengAdsp.h"
#include "ShengGpr.h"
#include "GeniI2c.h"
#include "QcomRpmh.h"
#include "ShengAudioAbi.h"
#include "PadAudioReach.h"
#include "Tb321fuAw88461.h"
}

extern kmod_info_t g_kernel_kmod_info;
extern "C" void sheng_audio_service_static_init(void) __asm__("__GLOBAL__sub_I_ShengAudioService.cpp");
extern "C" void sheng_audio_service_start(void);
extern "C" volatile int32_t native_audio_service[8];
extern "C" volatile uint64_t native_audio_clock[4];
extern "C" volatile uint32_t tb321fu_gpu_stage __attribute__((weak_import));

namespace {
constexpr uint32_t kPort = 0x2001u;
constexpr uint32_t kRate = SHENG_AUDIO_RATE;
constexpr uint32_t kOutChannels = SHENG_AUDIO_OUT_CHANNELS;
constexpr uint32_t kTdmChannels = 8u;
constexpr uint32_t kPeriodFrames = SHENG_AUDIO_PERIOD_FRAMES;             // 480 frames (10 ms)
constexpr uint32_t kTdmPeriodBytes = kPeriodFrames * kTdmChannels * 4u;   // 15360 bytes
constexpr uint32_t kSlotStride = 16384u;
constexpr uint32_t kSlots = 8u;
constexpr uint32_t kCapOffset = kSlots * kSlotStride;                     // 128 KiB (0x20000)
constexpr uint32_t kCapSlotStride = 4096u;
constexpr uint32_t kCapSlots = 16u;                                       // 64 KiB capture region
constexpr uint32_t kCapBytes = kPeriodFrames * SHENG_AUDIO_IN_CHANNELS * 2u; // 960 bytes (10 ms mono S16)
constexpr uint32_t kBufferBytes = kCapOffset + kCapSlots * kCapSlotStride;   // 192 KiB (< 0xB7408000 ABL FDT)
constexpr uint32_t kRingFrames = SHENG_AUDIO_RING_FRAMES;
constexpr uint32_t kInFlight = 4u;
constexpr uint32_t kLeadFrames = 30u * kPeriodFrames;                     // 300 ms
constexpr uint32_t kKeepMs = 5000u;
constexpr uint32_t kMsgRing = 64u;
constexpr uint32_t kMsgMax = 128u;
constexpr uint32_t kMicUp[2] = { PAD_AR_SG_MIC, PAD_AR_SG_CAPTURE };
constexpr uint32_t kMicDown[2] = { PAD_AR_SG_CAPTURE, PAD_AR_SG_MIC };
constexpr uint64_t kLpassTlmm = 0x06e80000ULL;

constexpr uint64_t kGcc = 0x00100000ULL;
constexpr uint64_t kTlmm = 0x0f100000ULL;
constexpr uint64_t kSmmu = 0x15000000ULL;
constexpr uint64_t kSmmuSize = 0x000d0000ULL;
constexpr uint64_t kQup2Se0 = 0x00880000ULL;
constexpr uint64_t kSeSize = 0x4000ULL;
constexpr unsigned kAudioSmmuBank = 68u;
constexpr unsigned kAudioSmrBase = 103u; // SMR[103..105] -> 0x1001, 0x1081, 0x1061
constexpr uint16_t kAudioStreams[3] = { 0x1001u, 0x1081u, 0x1061u };

// QUP2 SE0 I2C 400 kHz timing (19.2 MHz / 2 = 9.6 MHz, matches Tb321fuBacklightBus.h)
constexpr uint32_t kSe0ClkCfg = (2u << 4) | 1u;
constexpr uint32_t kSe0SclCounters = 0x00503018u;

struct Region {
    OSSharedPtr<IOMemoryMap> keep;
    uintptr_t va = 0;
};

bool mapRegion(uint64_t phys, uint64_t length, Region &region, IOOptionBits cache = kIOMapInhibitCache) {
    IODeviceMemory *memory = IODeviceMemory::withRange(phys, length);
    if (!memory) return false;
    region.keep = OSSharedPtr<IOMemoryMap>(memory->map(kIOMapAnywhere | cache), OSNoRetain);
    memory->release();
    region.va = region.keep ? static_cast<uintptr_t>(region.keep->getVirtualAddress()) : 0;
    return region.va != 0;
}

inline uint32_t rd32(uintptr_t base, uint32_t reg) { return *reinterpret_cast<volatile uint32_t *>(base + reg); }
inline void wr32(uintptr_t base, uint32_t reg, uint32_t value) {
    *reinterpret_cast<volatile uint32_t *>(base + reg) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}
__attribute__((noinline))
void lpiWr32(uintptr_t base, uint32_t reg, uint32_t value) {
    volatile uint32_t *addr = reinterpret_cast<volatile uint32_t *>(base + reg);
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" :: "r"(value), "r"(addr) : "memory");
}

void cacheClean(const void *p, size_t len) {
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const size_t line = 4u << ((ctr >> 16) & 15u);
    for (uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~(line - 1), end = reinterpret_cast<uintptr_t>(p) + len;
         a < end; a += line)
        __asm__ volatile("dc cvac, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

uint32_t ioRd(void *ctx, uint32_t reg) { return rd32(reinterpret_cast<uintptr_t>(ctx), reg); }
void ioWr(void *ctx, uint32_t reg, uint32_t value) {
    if (reg == GENI_SE_IRQ_EN) value &= ~GENI_SE_M_IRQ_EN;
    wr32(reinterpret_cast<uintptr_t>(ctx), reg, value);
}

uint64_t nowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

struct AudioState {
    Region gcc, smmu, se0, lowBuf, lpiTlmm;
    Region pins[10];
    unsigned pinCount = 0;
    GeniI2c bus{};

    uint8_t *bufferVa = nullptr;
    uint64_t bufferPa = 0;
    uint64_t dspAddr = 0;

    OSSharedPtr<IOBufferMemoryDescriptor> control, outRing, inRing;
    ShengAudioControl *ctl = nullptr;
    int16_t *out = nullptr;
    int16_t *in = nullptr;

    ShengAdspChannel *channel = nullptr;
    volatile uint32_t glinkUp = 0;

    IOLock *lock = nullptr;
    IOSimpleLock *ringLock = nullptr;
    struct { uint32_t length; uint8_t data[kMsgMax]; } ring[kMsgRing]{};
    uint32_t ringHead = 0, ringCount = 0;

    uint32_t token = 100, handle = 0;
    volatile uint32_t want = 0;
    volatile uint32_t serving = 0;
    bool running = false, statusRead = false;
    uint64_t next = 0, done = 0, first = 0, stopAsked = 0;
    uint32_t inFlight = 0;
    int64_t baseLead = 0;

    // Built-in LPASS digital microphone (opt-in via `audio-mic=1`; CODEC_DMA_SOURCE capture path)
    bool micReady = false, capturing = false, micFailed = false;
    uint64_t capNext = 0, capDone = 0, capPos = 0;
    uint32_t capInFlight = 0;
    int64_t baseCapture = 0;
    uint8_t micCmdBuf[GPR_MAX_PACKET]{};
    volatile int32_t micStage = 0;
    volatile int32_t capLastStatus = 0;
    volatile uint32_t capAsked = 0, capBack = 0, capPeak = 0, capStarts = 0, capStops = 0, capResyncs = 0;

    volatile int32_t stage = 0;
    volatile int32_t lastStatus = 0;
    volatile uint32_t answers = 0;
    volatile uint32_t lastOpcode = 0;
    volatile uint32_t smmuMask = 0;
    volatile uint32_t busCfg = 0;
    volatile uint32_t i2cFail = 0;
    volatile uint32_t audioRails = 0;
    volatile uint32_t ampsFound = 0;
    volatile uint32_t ampsLocked = 0;
    volatile uint16_t ampIds[TB321FU_AW_AMPS]{};
    volatile uint16_t ampSysst[TB321FU_AW_AMPS]{};
    volatile uint32_t sentPeriods = 0;
    volatile uint32_t donePeriods = 0;
    volatile uint32_t starts = 0;
    volatile uint32_t stops = 0;
    volatile uint32_t resyncs = 0;
    volatile uint32_t bootMs = 0;
    volatile uint32_t peakOut = 0;
};

AudioState gAudio;
volatile unsigned gStarted = 0;

void setStage(int32_t s) { __atomic_store_n(&gAudio.stage, s, __ATOMIC_RELEASE); }

void dspState(void *, int up) {
    __atomic_store_n(&gAudio.glinkUp, up ? 1u : 0u, __ATOMIC_RELEASE);
    if (gAudio.lock) IOLockWakeup(gAudio.lock, &gAudio.ringCount, false);
}

void dspReceive(void *, const uint8_t *data, uint32_t length) {
    IOSimpleLockLock(gAudio.ringLock);
    if (gAudio.ringCount < kMsgRing) {
        auto &slot = gAudio.ring[(gAudio.ringHead + gAudio.ringCount) % kMsgRing];
        slot.length = length < kMsgMax ? length : kMsgMax;
        memcpy(slot.data, data, slot.length);
        gAudio.ringCount++;
    }
    IOSimpleLockUnlock(gAudio.ringLock);
    IOLockWakeup(gAudio.lock, &gAudio.ringCount, false);
}

bool nextAnswer(PadArAnswer &a, uint32_t ms) {
    const uint64_t end = nowMs() + ms;
    for (;;) {
        uint8_t data[kMsgMax];
        uint32_t length = 0;
        IOSimpleLockLock(gAudio.ringLock);
        if (gAudio.ringCount) {
            auto &slot = gAudio.ring[gAudio.ringHead];
            length = slot.length;
            memcpy(data, slot.data, length);
            gAudio.ringHead = (gAudio.ringHead + 1u) % kMsgRing;
            gAudio.ringCount--;
        }
        IOSimpleLockUnlock(gAudio.ringLock);
        if (length) {
            if (pad_ar_parse(data, length, &a) == PadArBad) continue;
            gAudio.answers = gAudio.answers + 1;
            gAudio.lastOpcode = a.opcode;
            return true;
        }
        const uint64_t now = nowMs();
        if (now >= end) return false;
        uint64_t deadline = 0;
        clock_interval_to_deadline(static_cast<uint32_t>(end - now), kMillisecondScale, &deadline);
        IOLockLock(gAudio.lock);
        if (!gAudio.ringCount) IOLockSleepDeadline(gAudio.lock, &gAudio.ringCount, deadline, THREAD_UNINT);
        IOLockUnlock(gAudio.lock);
    }
}

bool sendPacket(const uint8_t *packet, uint32_t length) {
    return length && gAudio.channel && sheng_adsp_send(gAudio.channel, packet, length) == 0;
}

void handleAnswer(const PadArAnswer &a);

bool runCommand(uint32_t length, const uint8_t *packet, uint32_t opcode) {
    if (!sendPacket(packet, length)) return false;
    PadArAnswer a{};
    const uint64_t end = nowMs() + 2500;
    while (nowMs() < end) {
        if (!nextAnswer(a, 2500)) break;
        if (a.opcode == PAD_AR_OP_MEM_MAP_DONE && opcode == PAD_AR_OP_MEM_MAP) {
            gAudio.handle = a.handle;
            return true;
        }
        if (a.opcode == GPR_OP_BASIC_RESULT && a.result_opcode == opcode) {
            gAudio.lastStatus = static_cast<int32_t>(a.status);
            return a.status == 0;
        }
        if (a.opcode == PAD_AR_OP_PRM_REQUEST_DONE && opcode == PAD_AR_OP_PRM_REQUEST) {
            gAudio.lastStatus = static_cast<int32_t>(a.status);
            return a.status == 0;
        }
        if (gAudio.serving && (a.opcode == PAD_AR_OP_WRITE_DONE || a.opcode == PAD_AR_OP_READ_DONE)) handleAnswer(a);
    }
    gAudio.lastStatus = -60;
    return false;
}

int geniPollTransfer(GeniI2c &g) {
    for (int stageLeft = 3; stageLeft > 0; --stageLeft) {
        for (unsigned i = 0; i < 500; ++i) {
            const int r = geni_i2c_poll(&g);
            if (r == GeniDone) return 0;
            if (r == GeniFailed) { gAudio.i2cFail = gAudio.i2cFail + 1; return -1; }
            IODelay(20);
        }
        if (geni_i2c_timeout(&g) != GeniPending) break;
    }
    gAudio.i2cFail = gAudio.i2cFail + 1;
    return -2;
}

int awRead16(void *, uint8_t addr, uint8_t reg, uint16_t *out) {
    if (!out) return -1;
    GeniI2c &g = gAudio.bus;
    g.address = addr;
    if (geni_i2c_start_read_bytes(&g, &reg, 1, 2) != 0) return -2;
    if (geniPollTransfer(g) != 0) return -3;
    const uint8_t hi = static_cast<uint8_t>(g.rx & 0xffu);
    const uint8_t lo = static_cast<uint8_t>((g.rx >> 8) & 0xffu);
    *out = static_cast<uint16_t>((static_cast<uint16_t>(hi) << 8) | lo);
    return 0;
}

int awWrite16(void *, uint8_t addr, uint8_t reg, uint16_t val) {
    GeniI2c &g = gAudio.bus;
    g.address = addr;
    const uint8_t bytes[3] = { reg, static_cast<uint8_t>(val >> 8), static_cast<uint8_t>(val & 0xffu) };
    if (geni_i2c_start_write_bytes(&g, bytes, 3) != 0) return -2;
    return geniPollTransfer(g);
}

void awSleepMs(void *, uint32_t ms) { IOSleep(ms); }
const Tb321fuAwIo kAwIo = { nullptr, awRead16, awWrite16, awSleepMs };

bool setupBuffer() {
    // 0xB7000000..0xB7030000 (192 KiB: 128 KiB playback + 64 KiB capture) lies in the unused UEFI
    // Kernel gap between KERNEL_EMBED_PAYLOAD_MAX (0xB7000000) and ABL FDT (0xB7408000).
    uint64_t pa = 0xB7000000ULL;
    PE_parse_boot_argn("audio-pa", &pa, sizeof(pa));
    if ((pa & 0x3fffULL) || pa + kBufferBytes > 0x100000000ULL) return false;
    if (!mapRegion(pa, kBufferBytes, gAudio.lowBuf, kIOMapWriteCombineCache)) return false;
    gAudio.bufferPa = pa;
    gAudio.dspAddr = pa | (1ULL << 32); // stream index 1 (0x1001 & 0xf)
    gAudio.bufferVa = reinterpret_cast<uint8_t *>(gAudio.lowBuf.va);
    memset(gAudio.bufferVa, 0, kBufferBytes);
    cacheClean(gAudio.bufferVa, kBufferBytes);
    return true;
}

bool setupShared() {
    const IOOptionBits shared = static_cast<IOOptionBits>(kIODirectionInOut) |
                                static_cast<IOOptionBits>(kIOMemoryKernelUserShared);
    gAudio.control = OSSharedPtr<IOBufferMemoryDescriptor>(
        IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, shared, 4096, 4096), OSNoRetain);
    gAudio.outRing = OSSharedPtr<IOBufferMemoryDescriptor>(
        IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, shared, kRingFrames * kOutChannels * 2u, 4096), OSNoRetain);
    gAudio.inRing = OSSharedPtr<IOBufferMemoryDescriptor>(
        IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, shared, kRingFrames * SHENG_AUDIO_IN_CHANNELS * 2u, 4096), OSNoRetain);
    if (!gAudio.control || !gAudio.outRing || !gAudio.inRing) return false;
    gAudio.ctl = static_cast<ShengAudioControl *>(gAudio.control->getBytesNoCopy());
    gAudio.out = static_cast<int16_t *>(gAudio.outRing->getBytesNoCopy());
    gAudio.in = static_cast<int16_t *>(gAudio.inRing->getBytesNoCopy());
    memset(gAudio.ctl, 0, 4096);
    memset(gAudio.out, 0, kRingFrames * kOutChannels * 2u);
    memset(gAudio.in, 0, kRingFrames * SHENG_AUDIO_IN_CHANNELS * 2u);

    mach_timebase_info_data_t tb{};
    clock_timebase_info(&tb);
    ShengAudioControl *c = gAudio.ctl;
    c->rate = kRate;
    c->out_channels = kOutChannels;
    c->in_channels = SHENG_AUDIO_IN_CHANNELS;
    c->period_frames = kPeriodFrames;
    c->ring_frames = kRingFrames;
    c->lead_frames = kLeadFrames;
    // 128-bit math avoids 64-bit overflow for SM8650 19.2 MHz timer (timebase 625/12 -> exact 400 << 32).
    c->ticks_per_frame_q32 = (tb.numer && tb.denom)
        ? static_cast<uint64_t>((static_cast<__uint128_t>(1000000000ULL) * tb.denom << 32) /
                                (static_cast<uint64_t>(kRate) * tb.numer))
        : (400ULL << 32);
    c->out_anchor_host = mach_absolute_time();
    c->in_anchor_host = c->out_anchor_host;
    c->version = SHENG_AUDIO_VERSION;
    __atomic_store_n(&c->magic, SHENG_AUDIO_MAGIC, __ATOMIC_RELEASE);
    return true;
}

bool setupSmmu() {
    if (!mapRegion(kSmmu, kSmmuSize, gAudio.smmu)) return false;
    PadPlatformGuard guard(PadPlatformResource::AppsSmmu);
    if (!guard) return false;
    const uintptr_t base = gAudio.smmu.va;
    const uint32_t idr0 = rd32(base, 0x20);
    const uint32_t idr1 = rd32(base, 0x24);
    const unsigned count = idr0 & 255u;
    const unsigned banks = idr1 & 255u;
    const unsigned pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    if (kAudioSmmuBank >= banks || kAudioSmrBase + 2 >= count) return false;

    const uint32_t cb = (pages + kAudioSmmuBank) * 4096u;
    wr32(base, cb, 0u);
    wr32(base, 0x1800u + 4u * kAudioSmmuBank, 1u);       // CBA2R.VA64 = 1
    wr32(base, 0x1000u + 4u * kAudioSmmuBank, 0x10000u); // CBAR = S1_TRANS_S2_BYPASS
    if (rd32(base, cb) != 0u || rd32(base, 0x1800u + 4u * kAudioSmmuBank) != 1u ||
        rd32(base, 0x1000u + 4u * kAudioSmmuBank) != 0x10000u) return false;

    uint32_t mask = 0;
    for (unsigned s = 0; s < 3; ++s) {
        const unsigned slot = kAudioSmrBase + s;
        const uint16_t sid = kAudioStreams[s];
        wr32(base, 0x0c00u + 4u * slot, kAudioSmmuBank);
        wr32(base, 0x0800u + 4u * slot, 0x80000000u | sid);
        if (rd32(base, 0x0c00u + 4u * slot) == kAudioSmmuBank &&
            rd32(base, 0x0800u + 4u * slot) == (0x80000000u | sid)) {
            mask |= (1u << s);
        }
    }
    gAudio.smmuMask = (kAudioSmmuBank << 8) | mask;
    return (mask & 1u) != 0;
}

bool setupPins() {
    auto mapPin = [](unsigned gpio) -> uintptr_t {
        if (gAudio.pinCount >= 10 || !mapRegion(kTlmm + static_cast<uint64_t>(gpio) * 0x1000ULL, 0x1000, gAudio.pins[gAudio.pinCount]))
            return 0;
        return gAudio.pins[gAudio.pinCount++].va;
    };
    auto writeTlmmCfg = [](uintptr_t p, uint32_t cfg) {
        // SM8650 TLMM island-shared GPIOs (e.g. GPIO 0/1) have EGPIO_PRESENT (bit 11) set.
        // Clearing EGPIO_ENABLE (bit 12) routes the pin to LPASS/SSC island instead of APPS TLMM!
        // Assert bit 12 whenever bit 11 is present so QUP2 SE0 owns the physical SDA/SCL pads.
        if (rd32(p, 0) & (1u << 11)) cfg |= (1u << 12);
        wr32(p, 0, cfg);
    };
    // QUP2 SE0 I2C (GPIO 0 SDA, GPIO 1 SCL): func 1, 2 mA, pull-up (+ EGPIO_ENABLE -> APPS TLMM)
    const unsigned i2cPins[2] = { 0u, 1u };
    for (unsigned pin : i2cPins) {
        uintptr_t p = mapPin(pin);
        if (!p) return false;
        writeTlmmCfg(p, (1u << 2) | 3u);
    }
    // AW88461 reset GPIOs 120 (Left) & 128 (Right): output low 2 ms -> high 5 ms
    uintptr_t rstL = mapPin(120u), rstR = mapPin(128u);
    if (!rstL || !rstR) return false;
    wr32(rstL, 4, 0u); writeTlmmCfg(rstL, 0x200u);
    wr32(rstR, 4, 0u); writeTlmmCfg(rstR, 0x200u);
    IOSleep(2);
    wr32(rstL, 4, 2u);
    wr32(rstR, 4, 2u);
    IOSleep(5);

    // Secondary TDM (GPIO 121..124): func 1, 6 mA; GPIO 124 pull-down (LPASS TDM1 — do NOT assert EGPIO_ENABLE)
    const unsigned tdmPins[4] = { 121u, 122u, 123u, 124u };
    for (unsigned pin : tdmPins) {
        uintptr_t p = mapPin(pin);
        if (!p) return false;
        const uint32_t pull = (pin == 124u) ? 1u : 0u;
        wr32(p, 0, (1u << 2) | (2u << 6) | pull);
    }
    return true;
}

bool setupClocksAndBus() {
    if (!mapRegion(kGcc, 0x60000, gAudio.gcc)) return false;
    auto *gcc = reinterpret_cast<volatile uint32_t *>(gAudio.gcc.va);

    // Check QUP2 SE0 RCG @ 0x1e010 DFS mode before touching CFG_RCGR.
    // On SM8650 QUPv3 SEs with hardware DFS enabled (dfs & 1), CFG_RCGR is ignored
    // and SE_GENI_CLK_SEL (0x7c) selects the active DFS table entry (look for 19.2 MHz BI_TCXO).
    const uint32_t dfs = rd32(gAudio.gcc.va, 0x1e010u + 0x14u);
    uint32_t dfsLevel = 0u;
    bool dfsFound = false;
    if (dfs & 1u) {
        for (unsigned l = 0; l < 8u; ++l) {
            const uint32_t cfg = rd32(gAudio.gcc.va, 0x1e010u + 0x1cu + 4u * l);
            const uint32_t src = (cfg >> 8) & 7u;
            const uint32_t hid = cfg & 0x1fu;
            if (src == 0u && hid <= 1u) { // BI_TCXO 19.2 MHz / 1
                dfsLevel = l;
                dfsFound = true;
                break;
            }
        }
    } else {
        // Non-DFS fallback: route RCG directly to 19.2 MHz BI_TCXO (parent 0)
        wr32(gAudio.gcc.va, 0x1e014u, 0u);
        wr32(gAudio.gcc.va, 0x1e010u, rd32(gAudio.gcc.va, 0x1e010u) | 1u);
        for (unsigned i = 0; i < 1000 && (rd32(gAudio.gcc.va, 0x1e010u) & 1u); ++i) IODelay(5);
    }

    // Vote AHB (0x0f) + QUP2 SE0 (1<<4) under shared QUP2 vote lock
    if (tb321fu_qup2_vote_enable(gcc, 0x1fu) == UINT32_MAX) return false;

    const uint32_t halts[5] = { 0x232a4u, 0x23294u, 0x2328cu, 0x23290u, 0x1e004u };
    bool ok = false;
    for (unsigned i = 0; i < 2000 && !ok; ++i) {
        ok = true;
        for (uint32_t reg : halts) {
            const uint32_t v = rd32(gAudio.gcc.va, reg);
            if ((v & (1u << 31)) && !(v & 2u)) ok = false;
        }
        if (!ok) IODelay(10);
    }
    if (!ok) return false;

    if (!mapRegion(kQup2Se0, kSeSize, gAudio.se0)) return false;
    const uintptr_t se = gAudio.se0.va;
    const uint32_t proto = (rd32(se, GENI_FW_REVISION) >> 8) & 0xffu;
    const uint32_t oldSel = rd32(se, 0x7cu);
    const uint32_t oldClk = rd32(se, GENI_CLK_CFG);
    const uint32_t oldScl = rd32(se, GENI_SCL_COUNTERS);
    gAudio.busCfg = (proto << 24) | (oldClk & 0xffffffu);
    if (proto != GENI_PROTO_I2C) return false;

    wr32(se, 0x28u, rd32(se, 0x28u) | 0x7fu);   // GENI_CGC_CTRL
    wr32(se, 0xe30u, rd32(se, 0xe30u) | 0xfu);  // SE_DMA_GENERAL_CFG
    wr32(se, 0x24u, 0x7fu);                     // GENI_OUTPUT_CTRL
    wr32(se, 0x20u, 1u);                        // GENI_FORCE_DEFAULT_REG
    wr32(se, 0xe18u, 0u);                       // SE_GSI_EVENT_EN
    wr32(se, GENI_SE_IRQ_EN, rd32(se, GENI_SE_IRQ_EN) & ~GENI_SE_M_IRQ_EN);
    wr32(se, 0x7cu, dfsFound ? dfsLevel : 0u);  // SE_GENI_CLK_SEL -> 19.2 MHz DFS entry
    wr32(se, GENI_CLK_CFG, kSe0ClkCfg);
    wr32(se, GENI_SCL_COUNTERS, kSe0SclCounters);

    printf("[TB321FU-AUDIO] QUP2 SE0 bus: dfs=0x%x lv=%u(f=%u) sel=%x->%x clk=%x->%x scl=%x->%x ifdis=%x st=%x ios=%x\n",
           dfs, dfsLevel, dfsFound ? 1u : 0u, oldSel, rd32(se, 0x7cu), oldClk, rd32(se, GENI_CLK_CFG),
           oldScl, rd32(se, GENI_SCL_COUNTERS), rd32(se, GENI_IF_DISABLE), rd32(se, 0x40u), rd32(se, 0x908u));

    const GeniIo io = { ioRd, ioWr, reinterpret_cast<void *>(se) };
    uint32_t cfg = 0;
    if (geni_i2c_prepare(&gAudio.bus, &io, 0x34, &cfg) != 0) return false;
    gAudio.busCfg = cfg;
    return true;
}

bool voteAudioRails() {
    constexpr size_t kDbSize = 0x20000;
    uint8_t *db = static_cast<uint8_t *>(IOMallocData(kDbSize));
    if (!db) return false;
    Region dbw, rsc;
    uint32_t mask = 0;
    bool ok = mapRegion(0x81c60000ULL, kDbSize, dbw) && mapRegion(0x17a20000ULL, 0x10000, rsc);
    if (ok) {
        for (size_t i = 0; i < kDbSize; i += 4) {
            const uint32_t w = rd32(dbw.va, static_cast<uint32_t>(i));
            memcpy(db + i, &w, 4);
        }
        PadPlatformGuard guard(PadPlatformResource::Rpmh);
        if (guard) {
            const QcomRscLayout l = qcom_rsc_layout(rd32(rsc.va, 0));
            constexpr unsigned kTcs = 2u;
            const uintptr_t tcs = rsc.va + 0xd00u;
            const uintptr_t own = tcs + kTcs * l.tcs_stride;
            auto sendOne = [&](uint32_t addr, uint32_t val) {
                QcomRpmhWrite writes[16]{};
                const unsigned n = qcom_rpmh_active_request(&l, kTcs, &addr, &val, 1, writes, 16);
                if (!n) return;
                for (unsigned i = 0; i < n; ++i) wr32(tcs, writes[i].offset, writes[i].value);
                constexpr uint32_t kResp = (1u << 16) | (1u << 8);
                for (unsigned w = 0; w < 1000; ++w) {
                    if (rd32(own, l.status) == 1u && (rd32(own, 0x40u) & kResp) == kResp) break;
                    IODelay(10);
                }
                wr32(own, l.control, 1u << 16);
                const unsigned m = qcom_rpmh_finish(&l, kTcs, writes, 16);
                for (unsigned i = 0; i < m; ++i) wr32(tcs, writes[i].offset, writes[i].value);
                wr32(own, l.wait_for_cmpl, 0);
                wr32(tcs, l.irq_clear, 1u << kTcs);
            };
            // SM8650 audio subsystem I/O & codec rails: ldob15 (1.8 V), ldoc3 (1.2 V), bobb1 (3.296 V), ldob1 (1.8 V)
            static const struct { const char *name; uint32_t mv; bool setNpm; } kRails[] = {
                { "ldob15", 1800u, true  },
                { "ldoc3",  1200u, true  },
                { "bobb1",  3296u, false },
                { "ldob1",  1800u, true  },
            };
            for (unsigned i = 0; i < sizeof(kRails) / sizeof(kRails[0]); ++i) {
                QcomRpmhResource res{};
                if (qcom_cmd_db_find(db, kDbSize, kRails[i].name, &res) != 0) continue;
                if (kRails[i].setNpm) sendOne(res.address + 8u, 7u);
                sendOne(res.address, kRails[i].mv);
                sendOne(res.address + 4u, 1u);
                mask |= (1u << i);
            }
        }
    }
    IOFreeData(db, kDbSize);
    gAudio.audioRails = mask;
    if (mask) IOSleep(10);
    return mask != 0;
}

bool setupAmps() {
    auto tryProbe = [&](uint32_t &foundOut, int rcs[TB321FU_AW_AMPS]) {
        foundOut = 0;
        for (unsigned i = 0; i < TB321FU_AW_AMPS; ++i) {
            uint16_t id = 0;
            rcs[i] = tb321fu_aw_init_amp(&kAwIo, i, &id);
            if (rcs[i] == 0) foundOut |= (1u << i);
            gAudio.ampIds[i] = id;
        }
    };
    uint32_t found = 0;
    int rcs[TB321FU_AW_AMPS] = {0, 0};
    tryProbe(found, rcs);
    if (!found && gAudio.se0.va) {
        // Fallback: try 100 kHz I2C timing (div=7, high=10, low=11, cycle=26) + extra settling
        wr32(gAudio.se0.va, GENI_CLK_CFG, (7u << 4) | 1u);
        wr32(gAudio.se0.va, GENI_SCL_COUNTERS, 0x00a02c1au);
        IOSleep(10);
        tryProbe(found, rcs);
        if (!found) {
            // Restore 400 kHz and scan 0x10..0x77 to see what ACKs on QUP2 SE0
            wr32(gAudio.se0.va, GENI_CLK_CFG, kSe0ClkCfg);
            wr32(gAudio.se0.va, GENI_SCL_COUNTERS, kSe0SclCounters);
            uint8_t acks[16]{};
            unsigned ackN = 0;
            for (uint8_t addr = 0x10u; addr <= 0x77u && ackN < 16u; ++addr) {
                uint16_t tmp = 0;
                if (awRead16(nullptr, addr, 0x00u, &tmp) == 0) acks[ackN++] = addr;
            }
            printf("[TB321FU-AUDIO] QUP2 SE0 scan: rails=0x%x acks=%u (%02x %02x %02x %02x) gpio0=%x gpio1=%x rst120=%x/%x rst128=%x/%x\n",
                   gAudio.audioRails, ackN, acks[0], acks[1], acks[2], acks[3],
                   gAudio.pinCount > 0 ? rd32(gAudio.pins[0].va, 0) : 0u,
                   gAudio.pinCount > 1 ? rd32(gAudio.pins[1].va, 0) : 0u,
                   gAudio.pinCount > 2 ? rd32(gAudio.pins[2].va, 0) : 0u,
                   gAudio.pinCount > 2 ? rd32(gAudio.pins[2].va, 4) : 0u,
                   gAudio.pinCount > 3 ? rd32(gAudio.pins[3].va, 0) : 0u,
                   gAudio.pinCount > 3 ? rd32(gAudio.pins[3].va, 4) : 0u);
        }
    }
    gAudio.ampsFound = found;
    printf("[TB321FU-AUDIO] AW88461 probe: rails=0x%x found=0x%x ids=(0x%04x, 0x%04x) rc=(%d,%d) fail=%u busCfg=0x%x line=0x%x err=%u err_st=0x%x\n",
           gAudio.audioRails, found, gAudio.ampIds[0], gAudio.ampIds[1], rcs[0], rcs[1], gAudio.i2cFail, gAudio.busCfg,
           gAudio.se0.va ? rd32(gAudio.se0.va, 0x908u) : 0u, gAudio.bus.error, gAudio.bus.error_status);
    return found != 0;
}

void powerUpAmps() {
    uint32_t locked = 0;
    for (unsigned i = 0; i < TB321FU_AW_AMPS; ++i) {
        if (!(gAudio.ampsFound & (1u << i))) continue;
        uint16_t st = 0;
        if (tb321fu_aw_power_up_amp(&kAwIo, i, &st) == 0) locked |= (1u << i);
        gAudio.ampSysst[i] = st;
    }
    gAudio.ampsLocked = locked;
}

void powerDownAmps() {
    for (unsigned i = 0; i < TB321FU_AW_AMPS; ++i) {
        if (!(gAudio.ampsFound & (1u << i))) continue;
        (void)tb321fu_aw_power_down_amp(&kAwIo, i);
    }
}

void refreshAmpStatus() {
    uint32_t locked = 0;
    for (unsigned i = 0; i < TB321FU_AW_AMPS; ++i) {
        if (!(gAudio.ampsFound & (1u << i))) continue;
        uint16_t st = 0, irq = 0;
        if (tb321fu_aw_read_status(&kAwIo, i, &st, &irq) == 0) {
            gAudio.ampSysst[i] = st;
            if ((st & TB321FU_AW_SYSST_PLL_MASK) == TB321FU_AW_SYSST_PLL_MASK) locked |= (1u << i);
        }
    }
    gAudio.ampsLocked = locked;
}

bool dspReady() {
    uint8_t b[GPR_MAX_PACKET];
    for (unsigned query = 0; query < 100; ++query) {
        GprPacket q{};
        q.dst_domain = GPR_DOMAIN_ADSP;
        q.src_domain = GPR_DOMAIN_APPS;
        q.src_port = kPort;
        q.dst_port = GPR_PORT_APM;
        q.token = ++gAudio.token;
        q.opcode = GPR_OP_APM_GET_SPF_STATE;
        if (sendPacket(b, gpr_encode(b, sizeof(b), &q, nullptr, 0))) {
            const uint64_t end = nowMs() + 1000;
            PadArAnswer a{};
            while (nowMs() < end && nextAnswer(a, 1000)) {
                if (a.opcode == GPR_OP_APM_SPF_STATE) {
                    gAudio.lastStatus = static_cast<int32_t>(a.status);
                    if (a.status == 1) return true;
                    break;
                }
                if (a.opcode == GPR_OP_BASIC_RESULT && a.result_opcode == GPR_OP_APM_GET_SPF_STATE) {
                    gAudio.lastStatus = static_cast<int32_t>(a.status);
                    break;
                }
            }
        }
        IOSleep(100);
    }
    setStage(-52);
    return false;
}

bool openGraphs() {
    uint8_t b[GPR_MAX_PACKET];
    const PadArFormat fmt = { kRate, 32u, kTdmChannels };
    if (!runCommand(pad_ar_open_speaker_device(b, sizeof(b), kPort, ++gAudio.token), b, PAD_AR_OP_GRAPH_OPEN)) { setStage(-54); return false; }
    if (!runCommand(pad_ar_config_speaker_device(b, sizeof(b), kPort, ++gAudio.token, &fmt), b, PAD_AR_OP_SET_CFG)) { setStage(-55); return false; }
    if (!runCommand(pad_ar_open_playback_stream(b, sizeof(b), kPort, ++gAudio.token), b, PAD_AR_OP_GRAPH_OPEN)) { setStage(-56); return false; }
    if (!runCommand(pad_ar_config_playback_stream(b, sizeof(b), kPort, ++gAudio.token, &fmt), b, PAD_AR_OP_SET_CFG)) { setStage(-57); return false; }
    if (!runCommand(pad_ar_config_playback_shmem(b, sizeof(b), kPort, ++gAudio.token, &fmt), b, PAD_AR_OP_SET_CFG)) { setStage(-58); return false; }
    if (!runCommand(pad_ar_map(b, sizeof(b), kPort, ++gAudio.token, gAudio.dspAddr, kBufferBytes), b, PAD_AR_OP_MEM_MAP)) { setStage(-53); return false; }
    return true;
}

bool graphLifecycle(uint32_t opcode) {
    uint8_t b[GPR_MAX_PACKET];
    const uint32_t first = (opcode == PAD_AR_OP_GRAPH_STOP) ? PAD_AR_SG_PLAY : PAD_AR_SG_SPEAKER;
    const uint32_t second = (first == PAD_AR_SG_PLAY) ? PAD_AR_SG_SPEAKER : PAD_AR_SG_PLAY;
    const bool a = runCommand(pad_ar_graph_command(b, sizeof(b), kPort, ++gAudio.token, opcode, first), b, opcode);
    const bool c = runCommand(pad_ar_graph_command(b, sizeof(b), kPort, ++gAudio.token, opcode, second), b, opcode);
    return a && c;
}

uint64_t framesNow() {
    const uint64_t now = mach_absolute_time();
    const uint64_t anchor = gAudio.ctl->out_anchor_host;
    if (now <= anchor) return 0;
    const uint64_t dt = now - anchor;
    const uint64_t q32 = gAudio.ctl->ticks_per_frame_q32;
    if ((q32 & 0xffffffffULL) == 0 && (q32 >> 32) != 0) return dt / (q32 >> 32);
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(dt, &ns);
    return (ns / 1000000ULL) * (kRate / 1000ULL) + ((ns % 1000000ULL) * (kRate / 1000ULL)) / 1000000ULL;
}

void syncPlayback() {
    const uint64_t now = framesNow();
    const uint64_t played = gAudio.done - gAudio.first;
    const int64_t lead = static_cast<int64_t>(gAudio.next * kPeriodFrames) - static_cast<int64_t>(now);
    if (played < 2u * kInFlight) return;
    if (played == 2u * kInFlight) {
        gAudio.baseLead = lead;
        const int64_t want = lead + 2 * static_cast<int64_t>(kPeriodFrames);
        gAudio.ctl->lead_frames = static_cast<uint32_t>(want < static_cast<int64_t>(kLeadFrames) ? kLeadFrames : (want > 24000 ? 24000 : want));
        return;
    }
    const int64_t drift = lead - gAudio.baseLead;
    constexpr int64_t kDriftLimit = 3 * static_cast<int64_t>(kPeriodFrames);
    if (drift > kDriftLimit || drift < -kDriftLimit) {
        gAudio.next = static_cast<uint64_t>(static_cast<int64_t>(now) + gAudio.baseLead + static_cast<int64_t>(kPeriodFrames / 2)) / kPeriodFrames;
        gAudio.resyncs = gAudio.resyncs + 1;
    }
}

bool submitPeriod(uint64_t n) {
    uint8_t b[GPR_MAX_PACKET];
    const uint32_t slot = static_cast<uint32_t>(n % kSlots);
    int32_t *dst = reinterpret_cast<int32_t *>(gAudio.bufferVa + slot * kSlotStride);
    const uint32_t at = static_cast<uint32_t>((n * kPeriodFrames) % kRingFrames);
    int32_t peak = 0;

    for (uint32_t i = 0; i < kPeriodFrames; ++i) {
        const uint32_t idx = (at + i) % kRingFrames;
        const int16_t l16 = gAudio.out[2u * idx];
        const int16_t r16 = gAudio.out[2u * idx + 1u];
        gAudio.out[2u * idx] = 0;
        gAudio.out[2u * idx + 1u] = 0;
        const int32_t al = l16 < 0 ? -static_cast<int32_t>(l16) : static_cast<int32_t>(l16);
        const int32_t ar = r16 < 0 ? -static_cast<int32_t>(r16) : static_cast<int32_t>(r16);
        if (al > peak) peak = al;
        if (ar > peak) peak = ar;
        const int32_t l32 = static_cast<int32_t>(l16) << 16;
        const int32_t r32 = static_cast<int32_t>(r16) << 16;
        int32_t *f = dst + i * kTdmChannels;
        f[0] = l32; // Left AW88461 (0x34, slot 0)
        f[1] = r32; // Right AW88461 (0x37, slot 1)
        f[2] = 0; f[3] = 0; f[4] = 0; f[5] = 0; f[6] = 0; f[7] = 0;
    }

    if (static_cast<uint32_t>(peak) > gAudio.peakOut) gAudio.peakOut = static_cast<uint32_t>(peak);
    cacheClean(dst, kTdmPeriodBytes);
    if (!sendPacket(b, pad_ar_write(b, sizeof(b), kPort, static_cast<uint32_t>(n),
                                    gAudio.dspAddr + slot * kSlotStride, gAudio.handle, kTdmPeriodBytes)))
        return false;
    gAudio.sentPeriods = gAudio.sentPeriods + 1;
    gAudio.inFlight++;
    return true;
}

void startOutput() {
    if (gAudio.running) return;
    if (!graphLifecycle(PAD_AR_OP_GRAPH_PREPARE) || !graphLifecycle(PAD_AR_OP_GRAPH_START)) return;
    IOSleep(5);
    powerUpAmps();

    ShengAudioControl *c = gAudio.ctl;
    memset(gAudio.out, 0, kRingFrames * kOutChannels * 2u);
    gAudio.next = gAudio.done = gAudio.first = (framesNow() + kPeriodFrames - 1u) / kPeriodFrames;
    c->out_frames = 0;
    gAudio.inFlight = 0;
    gAudio.statusRead = false;
    gAudio.running = true;
    while (gAudio.inFlight < kInFlight && submitPeriod(gAudio.next)) gAudio.next++;
    __atomic_or_fetch(&c->state, ShengAudioOutputRunning, __ATOMIC_ACQ_REL);
    gAudio.starts = gAudio.starts + 1;
}

void stopOutput() {
    if (!gAudio.running) return;
    gAudio.running = false;
    powerDownAmps();
    graphLifecycle(PAD_AR_OP_GRAPH_STOP);
    __atomic_and_fetch(&gAudio.ctl->state, ~static_cast<uint32_t>(ShengAudioOutputRunning), __ATOMIC_ACQ_REL);
    gAudio.stops = gAudio.stops + 1;
}

__attribute__((noinline))
bool setupMicPath() {
    // Strictly opt-in (`audio-mic=1`) so default boot never touches unverified LPASS LPI macro MMIO.
    unsigned micOpt = 0u;
    PE_parse_boot_argn("audio-mic", &micOpt, sizeof(micOpt));
    if (!micOpt) { gAudio.micStage = 0; return false; }

    // Step 1: Vote LPASS HW_MACRO + HW_DCODEC + TX/VA core clocks via AudioReach PRM and REQUIRE
    // success BEFORE mapping or writing LPI TLMM (0x06e80000), preventing unclocked AHB faults.
    uint8_t *b = gAudio.micCmdBuf;
    gAudio.micStage = 1;
    if (!runCommand(pad_ar_prm_vote(b, GPR_MAX_PACKET, kPort, ++gAudio.token, PAD_AR_HW_MACRO, 1), b, PAD_AR_OP_PRM_REQUEST) ||
        !runCommand(pad_ar_prm_vote(b, GPR_MAX_PACKET, kPort, ++gAudio.token, PAD_AR_HW_DCODEC, 1), b, PAD_AR_OP_PRM_REQUEST) ||
        !runCommand(pad_ar_prm_clock_attr(b, GPR_MAX_PACKET, kPort, ++gAudio.token, PAD_AR_CLK_TX_CORE_MCLK, 19200000u, 1u), b, PAD_AR_OP_PRM_REQUEST) ||
        !runCommand(pad_ar_prm_clock_attr(b, GPR_MAX_PACKET, kPort, ++gAudio.token, PAD_AR_CLK_VA_CORE_MCLK, 19200000u, 1u), b, PAD_AR_OP_PRM_REQUEST)) {
        gAudio.capLastStatus = gAudio.lastStatus;
        gAudio.micStage = -1;
        return false;
    }

    // Step 2: Configure LPI TLMM DMIC01/DMIC23 pins (LPI GPIO 6..9) via Gunyah EL2 ISV=1 writes.
    gAudio.micStage = 2;
    if (!mapRegion(kLpassTlmm, 0x10000u, gAudio.lpiTlmm)) {
        gAudio.micStage = -2;
        return false;
    }
    const uint32_t clkCfg  = (1u << 2) | (3u << 6) | (1u << 9); // func1, 8mA, output-en
    const uint32_t dataCfg = (1u << 2) | (3u << 6);             // func1, 8mA, input
    lpiWr32(gAudio.lpiTlmm.va, 6u * 0x1000u, clkCfg);
    lpiWr32(gAudio.lpiTlmm.va, 7u * 0x1000u, dataCfg);
    lpiWr32(gAudio.lpiTlmm.va, 8u * 0x1000u, clkCfg);
    lpiWr32(gAudio.lpiTlmm.va, 9u * 0x1000u, dataCfg);

    const PadArFormat micFmt = { kRate, 16u, static_cast<uint16_t>(SHENG_AUDIO_IN_CHANNELS) };
    gAudio.micStage = 3;
    if (!runCommand(pad_ar_open_mic_device(b, GPR_MAX_PACKET, kPort, ++gAudio.token), b, PAD_AR_OP_GRAPH_OPEN)) {
        gAudio.capLastStatus = gAudio.lastStatus; gAudio.micStage = -3; return false;
    }
    gAudio.micStage = 4;
    if (!runCommand(pad_ar_config_mic_device(b, GPR_MAX_PACKET, kPort, ++gAudio.token, &micFmt, 1u), b, PAD_AR_OP_SET_CFG)) {
        gAudio.capLastStatus = gAudio.lastStatus; gAudio.micStage = -4; return false;
    }
    gAudio.micStage = 5;
    if (!runCommand(pad_ar_open_capture_stream(b, GPR_MAX_PACKET, kPort, ++gAudio.token), b, PAD_AR_OP_GRAPH_OPEN)) {
        gAudio.capLastStatus = gAudio.lastStatus; gAudio.micStage = -5; return false;
    }
    gAudio.micStage = 6;
    if (!runCommand(pad_ar_config_capture_stream(b, GPR_MAX_PACKET, kPort, ++gAudio.token, &micFmt), b, PAD_AR_OP_SET_CFG)) {
        gAudio.capLastStatus = gAudio.lastStatus; gAudio.micStage = -6; return false;
    }
    gAudio.micReady = true;
    gAudio.micStage = 10;
    return true;
}

void syncCapture() {
    const int64_t gap = static_cast<int64_t>(framesNow()) - static_cast<int64_t>(gAudio.capPos);
    if (gAudio.capDone < 2u * kInFlight) return;
    if (gAudio.capDone == 2u * kInFlight) { gAudio.baseCapture = gap; return; }
    constexpr int64_t kDriftLimit = 3 * static_cast<int64_t>(kPeriodFrames);
    if (gap - gAudio.baseCapture > kDriftLimit || gAudio.baseCapture - gap > kDriftLimit) {
        const int64_t nextPos = static_cast<int64_t>(gAudio.capPos) + gap - gAudio.baseCapture;
        gAudio.capPos = (nextPos > 0) ? static_cast<uint64_t>(nextPos) : 0ULL;
        gAudio.capResyncs = gAudio.capResyncs + 1;
    }
}

__attribute__((noinline))
bool askCapture(uint64_t n) {
    uint8_t *b = gAudio.micCmdBuf;
    const uint32_t slot = static_cast<uint32_t>(n % kCapSlots);
    if (!sendPacket(b, pad_ar_read(b, GPR_MAX_PACKET, kPort, static_cast<uint32_t>(n),
                                   gAudio.dspAddr + kCapOffset + slot * kCapSlotStride, gAudio.handle, kCapBytes)))
        return false;
    gAudio.capAsked = gAudio.capAsked + 1;
    gAudio.capInFlight++;
    return true;
}

__attribute__((noinline))
void startInput() {
    if (gAudio.capturing || !gAudio.micReady || gAudio.micFailed) return;
    uint8_t *b = gAudio.micCmdBuf;
    for (uint32_t sg : kMicUp) {
        if (!runCommand(pad_ar_graph_command(b, GPR_MAX_PACKET, kPort, ++gAudio.token, PAD_AR_OP_GRAPH_PREPARE, sg), b, PAD_AR_OP_GRAPH_PREPARE)) {
            gAudio.capLastStatus = gAudio.lastStatus;
            gAudio.micFailed = true;
            __atomic_and_fetch(&gAudio.want, ~static_cast<uint32_t>(ShengAudioInputRunning), __ATOMIC_ACQ_REL);
            return;
        }
    }
    unsigned startedCount = 0;
    for (uint32_t sg : kMicUp) {
        if (!runCommand(pad_ar_graph_command(b, GPR_MAX_PACKET, kPort, ++gAudio.token, PAD_AR_OP_GRAPH_START, sg), b, PAD_AR_OP_GRAPH_START)) {
            gAudio.capLastStatus = gAudio.lastStatus;
            for (unsigned j = 0; j < startedCount; ++j) {
                (void)runCommand(pad_ar_graph_command(b, GPR_MAX_PACKET, kPort, ++gAudio.token, PAD_AR_OP_GRAPH_STOP, kMicUp[j]), b, PAD_AR_OP_GRAPH_STOP);
            }
            gAudio.micFailed = true;
            __atomic_and_fetch(&gAudio.want, ~static_cast<uint32_t>(ShengAudioInputRunning), __ATOMIC_ACQ_REL);
            return;
        }
        ++startedCount;
    }
    ShengAudioControl *c = gAudio.ctl;
    gAudio.capPos = framesNow();
    __atomic_store_n(&c->in_written, gAudio.capPos, __ATOMIC_RELEASE);
    c->in_frames = 0;
    memset(gAudio.in, 0, kRingFrames * SHENG_AUDIO_IN_CHANNELS * 2u);
    gAudio.capNext = gAudio.capDone = 0;
    gAudio.capInFlight = 0;
    gAudio.capturing = true;
    while (gAudio.capInFlight < kInFlight && askCapture(gAudio.capNext)) gAudio.capNext++;
    __atomic_or_fetch(&c->state, ShengAudioInputRunning, __ATOMIC_ACQ_REL);
    gAudio.capStarts = gAudio.capStarts + 1;
}

__attribute__((noinline))
void stopInput() {
    if (!gAudio.capturing) return;
    gAudio.capturing = false;
    uint8_t *b = gAudio.micCmdBuf;
    for (uint32_t sg : kMicDown)
        (void)runCommand(pad_ar_graph_command(b, GPR_MAX_PACKET, kPort, ++gAudio.token, PAD_AR_OP_GRAPH_STOP, sg), b, PAD_AR_OP_GRAPH_STOP);
    __atomic_and_fetch(&gAudio.ctl->state, ~static_cast<uint32_t>(ShengAudioInputRunning), __ATOMIC_ACQ_REL);
    gAudio.capStops = gAudio.capStops + 1;
}

__attribute__((noinline))
void handleCaptured(const PadArAnswer &a) {
    if (gAudio.capInFlight) gAudio.capInFlight--;
    gAudio.capLastStatus = static_cast<int32_t>(a.status);
    if (!gAudio.capturing || a.status != 0u || a.data_bytes == 0u) return;
    const uint64_t capBase = gAudio.dspAddr + kCapOffset;
    const uint64_t capEnd  = gAudio.dspAddr + kBufferBytes;
    if (a.address < capBase || a.address >= capEnd || a.offset >= kCapBytes) return;
    __asm__ volatile("dsb sy" ::: "memory");
    const uint64_t rel = a.address - capBase;
    const uint32_t slot = static_cast<uint32_t>((rel / kCapSlotStride) % kCapSlots);
    const uint32_t offset = a.offset & ~1u;
    const uint32_t bytes = a.data_bytes < (kCapBytes - offset) ? a.data_bytes : (kCapBytes - offset);
    const int16_t *src = reinterpret_cast<const int16_t *>(gAudio.bufferVa + kCapOffset + slot * kCapSlotStride + offset);
    const uint32_t frames = bytes / (SHENG_AUDIO_IN_CHANNELS * 2u);
    syncCapture();
    const uint64_t t = gAudio.capPos;
    uint32_t peak = 0;
    for (uint32_t i = 0; i < frames; ++i) {
        const uint32_t idx = static_cast<uint32_t>((t + i) % kRingFrames);
        const int16_t s0 = src[i];
        gAudio.in[idx] = s0;
        const uint32_t a0 = static_cast<uint32_t>(s0 < 0 ? -static_cast<int32_t>(s0) : static_cast<int32_t>(s0));
        if (a0 > peak) peak = a0;
    }
    if (peak > gAudio.capPeak) gAudio.capPeak = peak;
    gAudio.capPos = t + frames;
    __atomic_store_n(&gAudio.ctl->in_written, gAudio.capPos, __ATOMIC_RELEASE);
    gAudio.capDone++;
    gAudio.capBack = gAudio.capBack + 1;
    gAudio.ctl->in_frames = gAudio.ctl->in_frames + frames;
    if (gAudio.capturing) {
        while (gAudio.capInFlight < kInFlight && askCapture(gAudio.capNext)) gAudio.capNext++;
    }
}

void handleAnswer(const PadArAnswer &a) {
    if (a.opcode == PAD_AR_OP_WRITE_DONE) {
        gAudio.donePeriods = gAudio.donePeriods + 1;
        if (a.status) gAudio.lastStatus = static_cast<int32_t>(a.status);
        if (gAudio.inFlight) gAudio.inFlight--;
        gAudio.done++;
        gAudio.ctl->out_frames = (gAudio.done - gAudio.first) * kPeriodFrames;
        if (gAudio.running) {
            syncPlayback();
            while (gAudio.inFlight < kInFlight && submitPeriod(gAudio.next)) gAudio.next++;
            if (!gAudio.statusRead && gAudio.done - gAudio.first == 10) {
                refreshAmpStatus();
                gAudio.statusRead = true;
            }
        }
    } else if (a.opcode == PAD_AR_OP_READ_DONE) {
        handleCaptured(a);
    } else if (a.opcode == GPR_OP_BASIC_RESULT && a.status) {
        gAudio.lastStatus = static_cast<int32_t>(a.status);
    }
}

bool publishService() {
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return false;
    sheng_audio_service_static_init();
    if (OSMetaClass::postModLoad(handle)) return false;
    sheng_audio_service_start();
    return native_audio_service[0] == 1;
}

void audioThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "tb321fu-audio");
    const uint64_t start = nowMs();

    // Register GLINK "adsp_apps" (stock qcom,intents = <0x200 0x14> -> 512 x 20) IMMEDIATELY
    // before ADSP finishes booting (~360 ms) so QcomGlink never drops ADSP's initial OPEN!
    static const ShengAdspClient client = { dspState, dspReceive };
    for (unsigned tries = 0; tries < 200 && !gAudio.channel; ++tries) {
        gAudio.channel = sheng_adsp_channel("adsp_apps", 512, 20, 0, &client, nullptr);
        if (!gAudio.channel) IOSleep(10);
    }

    // Let Adreno 750 GMU finish its initial DRV2 TCS0 boot sequence before TCS2 audio rail votes.
    if (&tb321fu_gpu_stage) {
        for (unsigned i = 0; i < 400 && tb321fu_gpu_stage < 3; ++i) IOSleep(10);
    }

    setStage(10);
    if (!setupBuffer() || !setupShared()) { setStage(-10); return; }
    if (!setupSmmu()) { setStage(-11); return; }
    (void)voteAudioRails();

    setStage(20);
    if (!setupPins()) { setStage(-20); return; }

    setStage(30);
    if (!setupClocksAndBus()) { setStage(-30); return; }

    setStage(40);
    if (!setupAmps()) { setStage(-40); return; }

    setStage(50);
    for (unsigned tries = 0; tries < 240 && !gAudio.channel; ++tries) {
        gAudio.channel = sheng_adsp_channel("adsp_apps", 512, 20, 0, &client, nullptr);
        if (!gAudio.channel) IOSleep(250);
    }
    if (!gAudio.channel) { setStage(-50); return; }

    const uint64_t waitEnd = nowMs() + 60000ULL;
    while (!__atomic_load_n(&gAudio.glinkUp, __ATOMIC_ACQUIRE)) {
        if (nowMs() >= waitEnd) { setStage(-51); return; }
        IOSleep(50);
    }

    setStage(51);
    if (!dspReady()) return;

    setStage(52);
    if (!openGraphs()) return;

    // Non-fatal built-in digital mic bring-up: speaker output stays ready even if mic graph is skipped/unavailable.
    const bool micOk = setupMicPath();

    setStage(56);
    if (!publishService()) { setStage(-58); return; }
    uint32_t readyBits = ShengAudioOutputReady;
    if (micOk) readyBits |= ShengAudioInputReady;
    __atomic_or_fetch(&gAudio.ctl->state, readyBits, __ATOMIC_RELEASE);
    __atomic_store_n(&gAudio.serving, 1u, __ATOMIC_RELEASE);
    gAudio.bootMs = static_cast<uint32_t>(nowMs() - start);
    setStage(60);
    printf("[TB321FU-AUDIO] ready in %u ms (amps=0x%x handle=0x%x mic=%d)\n",
           gAudio.bootMs, gAudio.ampsFound, gAudio.handle, gAudio.micStage);

    for (;;) {
        const uint32_t want = __atomic_load_n(&gAudio.want, __ATOMIC_ACQUIRE);
        if (want & ShengAudioOutputRunning) {
            gAudio.stopAsked = 0;
            if (!gAudio.running) startOutput();
        } else if (gAudio.running && !gAudio.stopAsked) {
            gAudio.stopAsked = nowMs();
        } else if (gAudio.running && nowMs() - gAudio.stopAsked >= kKeepMs) {
            gAudio.stopAsked = 0;
            stopOutput();
        }
        if (want & ShengAudioInputRunning) {
            if (!gAudio.capturing && gAudio.micReady) startInput();
        } else if (gAudio.capturing) {
            stopInput();
        }
        PadArAnswer a{};
        if (nextAnswer(a, (gAudio.running || gAudio.capturing) ? 50 : 250)) handleAnswer(a);
    }
}
} // namespace

extern "C" IOBufferMemoryDescriptor *sheng_audio_memory(uint32_t type) {
    if (!__atomic_load_n(&gAudio.serving, __ATOMIC_ACQUIRE)) return nullptr;
    IOBufferMemoryDescriptor *m = (type == ShengAudioMemoryControl) ? gAudio.control.get() :
                                  (type == ShengAudioMemoryOutput)  ? gAudio.outRing.get() :
                                  (type == ShengAudioMemoryInput)   ? gAudio.inRing.get()  : nullptr;
    if (m) m->retain();
    return m;
}

extern "C" int sheng_audio_request(uint32_t selector) {
    if (!__atomic_load_n(&gAudio.serving, __ATOMIC_ACQUIRE)) return -1;
    switch (selector) {
    case ShengAudioStartOutput: __atomic_or_fetch(&gAudio.want, ShengAudioOutputRunning, __ATOMIC_ACQ_REL); break;
    case ShengAudioStopOutput:  __atomic_and_fetch(&gAudio.want, ~static_cast<uint32_t>(ShengAudioOutputRunning), __ATOMIC_ACQ_REL); break;
    case ShengAudioStartInput:
        if (!gAudio.micReady || gAudio.micFailed) return -1;
        __atomic_or_fetch(&gAudio.want, ShengAudioInputRunning, __ATOMIC_ACQ_REL);
        break;
    case ShengAudioStopInput:
        __atomic_and_fetch(&gAudio.want, ~static_cast<uint32_t>(ShengAudioInputRunning), __ATOMIC_ACQ_REL);
        break;
    default:                    return -1;
    }
    IOLockWakeup(gAudio.lock, &gAudio.ringCount, false);
    return 0;
}

extern "C" void tb321fu_audio_start(void) {
    unsigned enabled = 1;
    PE_parse_boot_argn("audio", &enabled, sizeof(enabled));
    if (!enabled) return;
    unsigned idle = 0;
    if (!__atomic_compare_exchange_n(&gStarted, &idle, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;
    gAudio.lock = IOLockAlloc();
    gAudio.ringLock = IOSimpleLockAlloc();
    if (!gAudio.lock || !gAudio.ringLock) { setStage(-2); return; }
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(audioThread, nullptr, &thread) == KERN_SUCCESS)
        thread_deallocate(thread);
    else
        setStage(-3);
}

extern "C" unsigned tb321fu_audio_report(char *out, size_t room) {
    const int32_t st = __atomic_load_n(&gAudio.stage, __ATOMIC_ACQUIRE);
    if (!st) return 0;
    const ShengAudioDiag *diag = gAudio.ctl
        ? reinterpret_cast<const ShengAudioDiag *>(reinterpret_cast<const uint8_t *>(gAudio.ctl) + SHENG_AUDIO_DIAG_OFFSET)
        : nullptr;
    const int n = snprintf(out, room,
        "TB321FU audio: stage=%d rails=0x%x pa=0x%llx smmu=0x%x bus=0x%x i2c_fail=%u amps=0x%x ids=(%04x,%04x) lock=0x%x sysst=(%04x,%04x) handle=0x%x status=%d ans=%u sent=%u done=%u starts=%u stops=%u peak=%u mic=(st=%d ask=%u back=%u pk=%u err=%d) svc=%d opens=%d reqs=%d clk=%llu/%u writes=%u vol=%u boot_ms=%u\n",
        st, gAudio.audioRails, static_cast<unsigned long long>(gAudio.bufferPa), gAudio.smmuMask, gAudio.busCfg,
        gAudio.i2cFail, gAudio.ampsFound, gAudio.ampIds[0], gAudio.ampIds[1],
        gAudio.ampsLocked, gAudio.ampSysst[0], gAudio.ampSysst[1],
        gAudio.handle, gAudio.lastStatus, gAudio.answers, gAudio.sentPeriods, gAudio.donePeriods,
        gAudio.starts, gAudio.stops, gAudio.peakOut,
        gAudio.micStage, gAudio.capAsked, gAudio.capBack, gAudio.capPeak, gAudio.capLastStatus,
        native_audio_service[0], native_audio_service[1], native_audio_service[3],
        static_cast<unsigned long long>(native_audio_clock[0]),
        diag ? diag->host_clock : 0u, diag ? diag->writes : 0u, diag ? diag->volume_milli : 0u,
        gAudio.bootMs);
    return (n > 0 && static_cast<size_t>(n) < room) ? static_cast<unsigned>(n) : 0;
}
