// SPDX-License-Identifier: BSD-2-Clause-Patent
// Coordinated APSS RSC DRV2 (TCS 2) RPMh vote aggregator + shared PadPlatformLock for TB321FU / SM8650P.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/libkern.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>

#include "PadPlatformLock.h"
#include "PadRpmhVote.h"
#include "QcomRpmh.h"

extern "C" IOLock *padPlatformLock(PadPlatformResource resource) {
    static IOLock *locks[static_cast<unsigned>(PadPlatformResource::Count)];
    const unsigned idx = static_cast<unsigned>(resource);
    if (idx >= static_cast<unsigned>(PadPlatformResource::Count)) return nullptr;
    IOLock *&lock = locks[idx];
    IOLock *expected = __atomic_load_n(&lock, __ATOMIC_ACQUIRE);
    if (expected) return expected;
    IOLock *fresh = IOLockAlloc();
    if (!fresh) return nullptr;
    if (__atomic_compare_exchange_n(&lock, &expected, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return fresh;
    IOLockFree(fresh);
    return expected;
}

namespace {

constexpr uint64_t kCmdDbPhys  = 0x81c60000ull;
constexpr size_t   kCmdDbBytes = 0x20000u;
constexpr uint64_t kRscPhys    = 0x17a20000ull;
constexpr size_t   kRscBytes   = 0x10000u;
constexpr uint32_t kRscTcsOff  = 0xd00u;
constexpr unsigned kOwnedTcs   = 2u;
constexpr unsigned kMaxTracked = 16u;

struct TrackedRes {
    uint32_t addr;
    uint8_t slave;
    uint32_t votes[OPD2404_RPMH_CLIENT_COUNT];
    uint32_t active;
    uint32_t lastAgg;
};

IOSimpleLock *gTableLock = nullptr;
TrackedRes gTracked[kMaxTracked]{};
unsigned gTrackedCount = 0;

IOLock *gDbLock = nullptr;
uint8_t *gCmdDbCopy = nullptr;
IOMemoryMap *gRscMap = nullptr;
volatile uint32_t *gRscVa = nullptr;
uint32_t gSendStats[3] = {};

static inline uint32_t rd32(volatile uint32_t *base, uint32_t off) { return base[off / 4u]; }
static inline void wr32(volatile uint32_t *base, uint32_t off, uint32_t v) { base[off / 4u] = v; }
static inline uint16_t le16(const uint8_t *p) { return uint16_t(p[0] | (uint16_t(p[1]) << 8)); }
static inline uint32_t le32(const uint8_t *p) { return uint32_t(le16(p)) | (uint32_t(le16(p + 2)) << 16); }

static void ensureLocks() {
    if (!__atomic_load_n(&gTableLock, __ATOMIC_ACQUIRE)) {
        IOSimpleLock *l = IOSimpleLockAlloc();
        IOSimpleLock *empty = nullptr;
        if (l && !__atomic_compare_exchange_n(&gTableLock, &empty, l, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
            IOSimpleLockFree(l);
    }
    if (!__atomic_load_n(&gDbLock, __ATOMIC_ACQUIRE)) {
        IOLock *l = IOLockAlloc();
        IOLock *empty = nullptr;
        if (l && !__atomic_compare_exchange_n(&gDbLock, &empty, l, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
            IOLockFree(l);
    }
}

static bool ensureCmdDb() {
    if (__atomic_load_n(&gCmdDbCopy, __ATOMIC_ACQUIRE)) return true;
    ensureLocks();
    if (!gDbLock) return false;
    IOLockLock(gDbLock);
    if (!gCmdDbCopy) {
        auto *desc = IOMemoryDescriptor::withPhysicalAddress(
            kCmdDbPhys, kCmdDbBytes,
            static_cast<IODirection>(IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryMapperNone)));
        IOMemoryMap *map = desc ? desc->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (desc) desc->release();
        uint8_t *copy = map ? static_cast<uint8_t *>(IOMallocData(kCmdDbBytes)) : nullptr;
        if (map && copy) {
            auto *src = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
            auto *dst = reinterpret_cast<uint32_t *>(copy);
            for (size_t i = 0; i < kCmdDbBytes / 4u; ++i) dst[i] = src[i];
            if (le32(copy + 4u) == QCOM_CMD_DB_MAGIC) {
                __atomic_store_n(&gCmdDbCopy, copy, __ATOMIC_RELEASE);
                copy = nullptr;
            }
        }
        if (copy) IOFreeData(copy, kCmdDbBytes);
        if (map) map->release();
    }
    const bool ok = gCmdDbCopy != nullptr;
    IOLockUnlock(gDbLock);
    return ok;
}

static volatile uint32_t *ensureRsc() {
    volatile uint32_t *va = __atomic_load_n(&gRscVa, __ATOMIC_ACQUIRE);
    if (va) return va;
    ensureLocks();
    if (!gDbLock) return nullptr;
    IOLockLock(gDbLock);
    if (!gRscVa) {
        auto *desc = IOMemoryDescriptor::withPhysicalAddress(
            kRscPhys, kRscBytes,
            static_cast<IODirection>(IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryMapperNone)));
        gRscMap = desc ? desc->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (desc) desc->release();
        if (gRscMap) {
            auto *p = reinterpret_cast<volatile uint32_t *>(gRscMap->getVirtualAddress());
            if (rd32(p, 0u) == 0x30200u)
                __atomic_store_n(&gRscVa, p, __ATOMIC_RELEASE);
        }
    }
    va = gRscVa;
    IOLockUnlock(gDbLock);
    return va;
}

static uint32_t mergeBcmLocked(const TrackedRes &r, uint32_t commitBit) {
    uint32_t sumX = 0, maxY = 0;
    bool anyValid = false;
    for (unsigned c = 0; c < OPD2404_RPMH_CLIENT_COUNT; ++c) {
        if (!(r.active & (1u << c))) continue;
        const uint32_t w = r.votes[c];
        if (!(w & (1u << 29))) continue;
        anyValid = true;
        // SM8650 BCM TCS layout (matches Nt01DdrLease & Linux bcm-voter):
        //   bits[27:14] = VOTE_X (AB/avg, summed across clients)
        //   bits[13:0]  = VOTE_Y (IB/peak, maxed across clients; bitmask OR for ACV 0x50068)
        const uint32_t y = w & 0x3fffu;
        const uint32_t x = (w >> 14) & 0x3fffu;
        sumX += x;
        maxY = (r.addr == 0x50068u) ? (maxY | y) : ((y > maxY) ? y : maxY);
    }
    if (!anyValid) return commitBit;
    if (sumX > 0x3fffu) sumX = 0x3fffu;
    if (maxY > 0x3fffu) maxY = 0x3fffu;
    return commitBit | (1u << 29) | (sumX << 14) | maxY;
}

static uint32_t mergeArcLocked(const TrackedRes &r) {
    uint32_t best = 0;
    for (unsigned c = 0; c < OPD2404_RPMH_CLIENT_COUNT; ++c) {
        if ((r.active & (1u << c)) && r.votes[c] > best) best = r.votes[c];
    }
    return best;
}

} // namespace

extern "C" uint32_t opd2404_rpmh_merge_write(unsigned client, uint32_t addr, uint32_t rawWord) {
    if (client >= OPD2404_RPMH_CLIENT_COUNT || !addr) return rawWord;
    const uint8_t slave = static_cast<uint8_t>((addr >> 16) & 7u);
    if (slave != 3u && slave != 5u) return rawWord;
    if (slave == 3u && (addr & 0x4u)) return rawWord;
    ensureLocks();
    if (!gTableLock) return rawWord;
    const IOInterruptState st = IOSimpleLockLockDisableInterrupt(gTableLock);
    TrackedRes *slot = nullptr;
    for (unsigned i = 0; i < gTrackedCount; ++i) {
        if (gTracked[i].addr == addr) { slot = &gTracked[i]; break; }
    }
    if (!slot && gTrackedCount < kMaxTracked) {
        slot = &gTracked[gTrackedCount++];
        slot->addr = addr;
        slot->slave = slave;
    }
    uint32_t out = rawWord;
    if (slot) {
        slot->votes[client] = rawWord;
        slot->active |= (1u << client);
        out = (slave == 3u) ? mergeArcLocked(*slot)
                            : mergeBcmLocked(*slot, rawWord & (1u << 30));
        slot->lastAgg = out;
    }
    IOSimpleLockUnlockEnableInterrupt(gTableLock, st);
    return out;
}

extern "C" bool opd2404_rpmh_lookup(const char *name, Opd2404RpmhInfo *out) {
    if (!name || !out || !ensureCmdDb()) return false;
    bzero(out, sizeof(*out));
    const uint8_t *db = __atomic_load_n(&gCmdDbCopy, __ATOMIC_ACQUIRE);
    char id[8] = {};
    for (unsigned i = 0; i < 8u && name[i]; ++i) id[i] = name[i];
    for (unsigned s = 0; s < 8u; ++s) {
        const uint8_t *sl = db + 8u + 16u * s;
        const uint16_t sid = le16(sl);
        if (!sid) break;
        const size_t heads = 144u + le16(sl + 2u);
        const size_t data = 144u + le16(sl + 4u);
        const size_t count = le16(sl + 6u);
        if (heads + count * 24u > kCmdDbBytes) return false;
        for (size_t e = 0; e < count; ++e) {
            const uint8_t *en = db + heads + 24u * e;
            if (memcmp(en, id, 8u) != 0) continue;
            const uint32_t addr = le32(en + 16u);
            const size_t auxLen = le16(en + 20u);
            const size_t auxAt = data + le16(en + 22u);
            if (!addr || auxAt + auxLen > kCmdDbBytes) return false;
            out->address = addr;
            if (sid == 5u && auxLen == 8u) {
                out->unit = le32(db + auxAt);
                out->width = le16(db + auxAt + 4u);
                out->vcd = db[auxAt + 6u];
            } else if (sid == 3u) {
                for (size_t l = 0; l + 1u < auxLen && out->level_count < 16u; l += 2u) {
                    const uint16_t lv = le16(db + auxAt + l);
                    if (out->level_count && !lv) break;
                    out->levels[out->level_count++] = lv;
                }
            }
            return true;
        }
    }
    return false;
}

extern "C" uint32_t opd2404_rpmh_arc_index(const Opd2404RpmhInfo *info, uint32_t level) {
    if (!info || !info->level_count || !level) return 0u;
    for (unsigned i = 0; i < info->level_count; ++i) {
        if (info->levels[i] >= level) return i;
    }
    return info->level_count - 1u;
}

extern "C" uint32_t opd2404_rpmh_encode_bcm(const Opd2404RpmhInfo *info, uint64_t abKbps,
                                            uint64_t ibKbps, uint32_t busWidth, bool commit) {
    uint32_t word = commit ? (1u << 30) : 0u;
    if (!info || !info->unit || !info->width || !busWidth || (!abKbps && !ibKbps)) return word;
    auto toVote = [&](uint64_t kbps) -> uint32_t {
        if (!kbps) return 0u;
        const uint64_t bps = (kbps * 1000ull * info->width + busWidth - 1u) / busWidth;
        const uint64_t v = (bps + info->unit - 1u) / info->unit;
        if (v > 0x3fffull) return 0x3fffu;
        return v ? static_cast<uint32_t>(v) : 1u;
    };
    const uint32_t x = toVote(abKbps);
    const uint32_t y = toVote(ibKbps);
    return word | (1u << 29) | (x << 14) | y;
}

extern "C" bool opd2404_rpmh_send(unsigned client, const uint32_t *addrs, const uint32_t *vals,
                                  unsigned count) {
    if (!addrs || !vals || !count || count > 4u) return false;
    volatile uint32_t *rsc = ensureRsc();
    if (!rsc) { __atomic_fetch_add(&gSendStats[1], 1u, __ATOMIC_RELAXED); return false; }

    const QcomRscLayout layout = qcom_rsc_layout(rd32(rsc, 0u));
    const uint32_t bit = 1u << kOwnedTcs;
    const uint32_t own = kRscTcsOff + kOwnedTcs * layout.tcs_stride;

    PadPlatformGuard guard(PadPlatformResource::Rpmh);
    if (!guard) { __atomic_fetch_add(&gSendStats[1], 1u, __ATOMIC_RELAXED); return false; }

    // A busy TCS must not leave rejected client votes in the merge table.
    if (rd32(rsc, own + layout.status) != 1u) {
        __atomic_fetch_add(&gSendStats[2], 1u, __ATOMIC_RELAXED);
        return false;
    }

    uint32_t merged[4] = {};
    for (unsigned i = 0; i < count; ++i)
        merged[i] = opd2404_rpmh_merge_write(client, addrs[i], vals[i]);

    QcomRpmhWrite ops[32];
    unsigned n = qcom_rpmh_active_request(&layout, kOwnedTcs, addrs, merged, count, ops, 32u);
    if (!n) { __atomic_fetch_add(&gSendStats[1], 1u, __ATOMIC_RELAXED); return false; }

    // Poll TCS 2 per-command completion without enabling IRQ_ENABLE bit 2 so GIC SPI 5 stays GPU-only.
    for (unsigned i = 0; i < n; ++i) wr32(rsc, kRscTcsOff + ops[i].offset, ops[i].value);
    __asm__ volatile("dsb sy" ::: "memory");
    constexpr uint32_t kCmdDone = (1u << 16) | (1u << 8);
    bool done = false;
    for (unsigned i = 0; i < 3000u; ++i) {
        bool allDone = (rd32(rsc, own + layout.status) == 1u);
        for (unsigned c = 0; c < count && allDone; ++c) {
            if ((rd32(rsc, own + 0x40u + c * layout.cmd_stride) & kCmdDone) != kCmdDone) allDone = false;
        }
        if (allDone) {
            done = true;
            break;
        }
        IODelay(10);
    }
    wr32(rsc, own + layout.control, 1u << 16);
    n = qcom_rpmh_finish(&layout, kOwnedTcs, ops, 32u);
    for (unsigned i = 0; i < n; ++i) wr32(rsc, kRscTcsOff + ops[i].offset, ops[i].value);
    wr32(rsc, own + layout.wait_for_cmpl, 0u);
    wr32(rsc, kRscTcsOff + layout.irq_clear, bit);
    __asm__ volatile("dsb sy" ::: "memory");

    __atomic_fetch_add(&gSendStats[done ? 0u : 1u], 1u, __ATOMIC_RELAXED);
    return done;
}

extern "C" unsigned opd2404_rpmh_report(char *buf, size_t size) {
    if (!buf || size < 32u) return 0u;
    size_t len = 0;
    auto app = [&](const char *fmt, ...) __attribute__((format(printf, 2, 3))) {
        if (len + 1u >= size) return;
        va_list ap;
        va_start(ap, fmt);
        int w = vsnprintf(buf + len, size - len, fmt, ap);
        va_end(ap);
        if (w > 0) len += (size_t(w) < size - len) ? size_t(w) : (size - len - 1u);
    };
    app("RPMH_VOTE: ok=%u fail=%u busy=%u tracked=%u",
        __atomic_load_n(&gSendStats[0], __ATOMIC_RELAXED),
        __atomic_load_n(&gSendStats[1], __ATOMIC_RELAXED),
        __atomic_load_n(&gSendStats[2], __ATOMIC_RELAXED),
        gTrackedCount);
    if (gTableLock) {
        TrackedRes snap[kMaxTracked];
        unsigned cnt = 0;
        const IOInterruptState st = IOSimpleLockLockDisableInterrupt(gTableLock);
        cnt = gTrackedCount;
        for (unsigned i = 0; i < cnt; ++i) snap[i] = gTracked[i];
        IOSimpleLockUnlockEnableInterrupt(gTableLock, st);
        for (unsigned i = 0; i < cnt; ++i) {
            const auto &r = snap[i];
            app(" [%#x=%#x:", r.addr, r.lastAgg);
            static const char kTag[5] = {'D', 'C', 'I', 'P', 'A'};
            for (unsigned c = 0; c < OPD2404_RPMH_CLIENT_COUNT; ++c) {
                if (r.active & (1u << c)) app("%c=%x,", kTag[c], r.votes[c]);
            }
            app("]");
        }
    }
    app("\n");
    return static_cast<unsigned>(len);
}
