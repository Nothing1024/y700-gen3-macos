// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU staged Novatek NT36523N / NT36523 SPI touch bring-up & runtime digitizer producer.
// Active when boot-arg touch=<1..4> is set (4 = full firmware download + IRQ point scanning).
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <libkern/c++/OSSharedPtr.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
#include "GeniSpi.h"
#include "Tb321fuTouchBoard.h"
#include "Tb321fuNvtProtocol.h"
extern const uint8_t tb321fu_touch_firmware[] __attribute__((weak_import));
extern const uint32_t tb321fu_touch_firmware_size __attribute__((weak_import));
extern int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *) __attribute__((weak_import));
extern int armcpu_spi_mask(uint32_t, bool) __attribute__((weak_import));
extern void tb321fu_ramoops_flush(void);
extern void tb321fu_touch_pointer_frame(unsigned count, const int *ids, const int *xs, const int *ys,
                                        unsigned maxX, unsigned maxY) __attribute__((weak_import));
extern volatile uint32_t tb321fu_ptr_ready __attribute__((weak_import));
extern void tb321fu_touch_screen_frame(unsigned count, const int *ids, const int *xs, const int *ys,
                                       unsigned maxX, unsigned maxY) __attribute__((weak_import));
extern void tb321fu_touch_screen_cancel(void) __attribute__((weak_import));
extern volatile uint32_t tb321fu_screen_ready __attribute__((weak_import));
extern void tb321fu_cpufreq_input_boost(void) __attribute__((weak_import));
extern void tb321fu_gpu_input_boost(void) __attribute__((weak_import));
}

extern "C" {
volatile uint32_t native_touch_stage_req = 0, native_touch_stage_done = 0, native_touch_step = 0;
volatile uint32_t native_touch_frames = 0, native_touch_valid = 0, native_touch_contacts = 0, native_touch_hid_reports = 0;
volatile uint32_t native_touch_split_spi = 0;
volatile int native_touch_error = 0;
volatile int native_touch_last_x = -1, native_touch_last_y = -1;
volatile uint32_t native_touch_irq_stats[4];  // [0] 0=off,1=armed,2=err,9=storm; [1] irqs; [2] bad; [3] attach_rc
volatile uint32_t native_touch_seq = 0;
volatile uint32_t native_touch_count = 0;
volatile int native_touch_xs[12], native_touch_ys[12], native_touch_ids[12];
}

namespace {
constexpr size_t kDmaBytes = 64 * 1024;
struct Region { OSSharedPtr<IOMemoryMap> keep; uintptr_t va = 0; };

bool mapRegion(uint64_t phys, uint64_t length, Region &r) {
    IODeviceMemory *m = IODeviceMemory::withRange(phys, length);
    if (!m) return false;
    r.keep = OSSharedPtr<IOMemoryMap>(m->map(kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
    m->release();
    r.va = r.keep ? static_cast<uintptr_t>(r.keep->getVirtualAddress()) : 0;
    return r.va != 0;
}

uint32_t rd32(uintptr_t base, uint32_t reg) { return *reinterpret_cast<volatile uint32_t *>(base + reg); }
void wr32(uintptr_t base, uint32_t reg, uint32_t val) {
    *reinterpret_cast<volatile uint32_t *>(base + reg) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

void cacheRange(void *p, size_t len, int op) {
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const size_t line = 4u << ((ctr >> 16) & 15u);
    uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~(line - 1u);
    const uintptr_t end = reinterpret_cast<uintptr_t>(p) + len;
    for (; a < end; a += line) {
        if (op == 0) __asm__ volatile("dc cvac, %0" :: "r"(a) : "memory");
        else if (op == 1) __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
        else __asm__ volatile("dc ivac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

void dmaClean(void *, void *p, size_t len)      { cacheRange(p, len, 0); }
void dmaCleanInval(void *, void *p, size_t len) { cacheRange(p, len, 1); }
void dmaInval(void *, void *p, size_t len)      { cacheRange(p, len, 2); }
uint32_t smmuRd(void *ctx, unsigned off)        { return rd32(reinterpret_cast<uintptr_t>(ctx), off); }
void smmuWr(void *ctx, unsigned off, uint32_t v){ wr32(reinterpret_cast<uintptr_t>(ctx), off, v); }
uint32_t ioRd(void *ctx, uint32_t reg)          { return rd32(reinterpret_cast<uintptr_t>(ctx), reg); }
void ioWr(void *ctx, uint32_t reg, uint32_t v)  { wr32(reinterpret_cast<uintptr_t>(ctx), reg, v); }

void ioDelayUs(void *, unsigned us) {
    if (us > 50u) { IODelay(us); return; }
    uint64_t freq = 0, start = 0, now = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(start));
    const uint64_t ticks = (freq ? freq : 19200000ULL) * us / 1000000ULL + 1ULL;
    do { __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(now)); } while (now - start < ticks);
}

struct Session {
    Region gccLow, gccS4, gccHalt, gccVote, tlmmIrq, tlmmSpi, wrapper, se, smmu, pdc, apssSpiCfg;
    IOBufferMemoryDescriptor *dmaMem = nullptr;
    uint64_t dmaPhys = 0;
    int smmuSlot = -1, smmuBank = -1;
    struct geni_spi spi = {};
    struct tb_nvt_bus bus = {};
    struct tb_nvt_chip chip = {};
    struct tb_nvt_fw fw = {};
    uint8_t *tx = nullptr, *rx = nullptr, *frame = nullptr;
    uint64_t levelHz[TB_DFS_LEVELS] = {};
    unsigned level = 0, div = 0, modeUsed = 0, orient = 0;
    uint64_t actualHz = 0;
    uint32_t pdcVer = 0, pdcCfg = 0, spiCfgBefore = 0, spiCfgAfter = 0, gicRb = 0;
    uint64_t gicRtr = 0;
    int lastRc = 0;
};

int busXfer(void *ctx, const uint8_t *tx, uint8_t *rx, size_t len) {
    Session *s = static_cast<Session *>(ctx);
    int rc = geni_spi_transfer(&s->spi, tx, rx, len, 0);
    if (rc && !s->lastRc) s->lastRc = rc;
    return rc;
}

int busXferSplit(void *ctx, const uint8_t *tx, size_t tx_len, uint8_t *rx, size_t rx_len) {
    Session *s = static_cast<Session *>(ctx);
    int rc = geni_spi_transfer(&s->spi, tx, nullptr, tx_len, 1);
    if (rc) {
        if (!s->lastRc) s->lastRc = rc;
        uint8_t dummy = 0;
        (void)geni_spi_transfer(&s->spi, &dummy, nullptr, 1, 0);
        return rc;
    }
    // In DMA TX-only mode, GENI_DMA_DONE fires once bytes leave DDR into the TX FIFO,
    // before the SPI serializer finishes shifting bits out on the wire. Wait for
    // GENI_STATUS_M_ACTIVE to clear before issuing Phase 2 (RX_ONLY) to avoid M_CMD_OVERRUN.
    for (unsigned wait = 0; wait < 5000u; ++wait) {
        if ((rd32(s->se.va, SE_GENI_STATUS) & GENI_STATUS_M_ACTIVE) == 0u) break;
        ioDelayUs(nullptr, 1);
    }
    rc = geni_spi_transfer(&s->spi, nullptr, rx, rx_len, 0);
    if (rc) {
        if (!s->lastRc) s->lastRc = rc;
        uint8_t dummy = 0;
        (void)geni_spi_transfer(&s->spi, &dummy, nullptr, 1, 0);
    }
    return rc;
}

void busDelay(void *, unsigned ms) { IOSleep(ms); }

void fail(unsigned step, int code) {
    if (!native_touch_error) {
        native_touch_step = step;
        native_touch_error = code ? code : -1;
    }
}

void (*volatile gTouchSink)(void *) = nullptr;
void *volatile gTouchSinkCtx = nullptr;
IOLock *gMailboxLock = nullptr;
volatile uint32_t gIrqEvents = 0, gIrqBurst = 0;
volatile uint32_t gTouchAsleep = 0;

extern "C" void tb321fu_touch_set_sleep(bool asleep) {
    const uint32_t nv = asleep ? 1u : 0u;
    const uint32_t prev = __atomic_exchange_n(&gTouchAsleep, nv, __ATOMIC_ACQ_REL);
    if (prev == nv) return;
    // Only mask/unmask GIC IRQ if IRQ is armed and NOT latched off by storm guard (stats[0] == 1).
    if (armcpu_spi_mask && __atomic_load_n(&native_touch_irq_stats[0], __ATOMIC_ACQUIRE) == 1u) {
        (void)armcpu_spi_mask(TB_TOUCH_INTID, asleep);
    }
    // Wake touchThread on BOTH sleep and wake so touchThread performs serialized contact cancellation
    // without racing publishContacts().
    thread_wakeup((event_t)&gIrqEvents);
}

void touchIrq(void *) {
    native_touch_irq_stats[1] = native_touch_irq_stats[1] + 1;
    if (__atomic_add_fetch(&gIrqBurst, 1u, __ATOMIC_RELAXED) > 4096u ||
        __atomic_load_n(&native_touch_irq_stats[0], __ATOMIC_RELAXED) == 9u) {
        if (armcpu_spi_mask) armcpu_spi_mask(TB_TOUCH_INTID, true);
        // Leave the storm masked. Wake a sleeping consumer exactly once
        // so it can switch to the existing attach-failure polling path.
        if (__atomic_exchange_n(&native_touch_irq_stats[0], 9u, __ATOMIC_ACQ_REL) == 9u) return;
    }
    __atomic_fetch_add(&gIrqEvents, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&gIrqEvents);
}

void publishContacts(const struct tb_nvt_pt_state &st, unsigned orient,
                     unsigned *outCnt, int *outX, int *outY) {
    int ids[TB_NVT_MAX_FINGERS], xs[TB_NVT_MAX_FINGERS], ys[TB_NVT_MAX_FINGERS];
    unsigned cnt = 0;
    for (unsigned i = 0; i < TB_NVT_MAX_FINGERS; ++i) {
        if (!(st.mask & (1u << i))) continue;
        int x = static_cast<int>(st.slots[i].x);
        int y = static_cast<int>(st.slots[i].y);
        if (orient & 4u) {
            // swapXY with rescaling between 16000 and 25600
            int nx = static_cast<int>((static_cast<uint64_t>(y) * TB_TOUCH_MAX_X) / TB_TOUCH_MAX_Y);
            int ny = static_cast<int>((static_cast<uint64_t>(x) * TB_TOUCH_MAX_Y) / TB_TOUCH_MAX_X);
            x = nx; y = ny;
        }
        if (orient & 1u) x = static_cast<int>(TB_TOUCH_MAX_X) - x;
        if (orient & 2u) y = static_cast<int>(TB_TOUCH_MAX_Y) - y;
        if (x < 0) x = 0;
        if (x > static_cast<int>(TB_TOUCH_MAX_X)) x = static_cast<int>(TB_TOUCH_MAX_X);
        if (y < 0) y = 0;
        if (y > static_cast<int>(TB_TOUCH_MAX_Y)) y = static_cast<int>(TB_TOUCH_MAX_Y);
        ids[cnt] = static_cast<int>(i + 1u);
        xs[cnt] = x;
        ys[cnt] = y;
        ++cnt;
    }
    if (gMailboxLock) IOLockLock(gMailboxLock);
    const uint32_t seq = __atomic_load_n(&native_touch_seq, __ATOMIC_RELAXED);
    __atomic_store_n(&native_touch_seq, seq + 1u, __ATOMIC_RELAXED);
    __asm__ volatile("dmb ish" ::: "memory");
    native_touch_count = cnt;
    for (unsigned i = 0; i < cnt; ++i) {
        native_touch_ids[i] = ids[i];
        native_touch_xs[i] = xs[i];
        native_touch_ys[i] = ys[i];
    }
    __asm__ volatile("dmb ish" ::: "memory");
    __atomic_store_n(&native_touch_seq, seq + 2u, __ATOMIC_RELEASE);
    native_touch_contacts = cnt;
    if (cnt > 0) {
        native_touch_last_x = xs[0];
        native_touch_last_y = ys[0];
    }
    if (gMailboxLock) IOLockUnlock(gMailboxLock);

    if (cnt > 0 && &tb321fu_cpufreq_input_boost != nullptr) {
        tb321fu_cpufreq_input_boost();
    }
    if (cnt > 0 && &tb321fu_gpu_input_boost != nullptr) {
        tb321fu_gpu_input_boost();
    }
    const bool screenActive = (&tb321fu_touch_screen_frame != nullptr) &&
                              (&tb321fu_screen_ready != nullptr) &&
                              (__atomic_load_n(&tb321fu_screen_ready, __ATOMIC_ACQUIRE) != 0u);
    const bool ptrActive = !screenActive &&
                           (&tb321fu_touch_pointer_frame != nullptr) &&
                           (&tb321fu_ptr_ready != nullptr) &&
                           (__atomic_load_n(&tb321fu_ptr_ready, __ATOMIC_ACQUIRE) != 0u);
    if (screenActive) {
        // Native macOS 27.3 Direct Multi-Touch (Digitizer 0x0D/0x04 with Untouch & displayUUID binding).
        tb321fu_touch_screen_frame(cnt, ids, xs, ys, TB_TOUCH_MAX_X, TB_TOUCH_MAX_Y);
        native_touch_hid_reports = native_touch_hid_reports + 1u;
    } else if (ptrActive) {
        // Fallback macOS absolute pointer mode (touch-native=0).
        tb321fu_touch_pointer_frame(cnt, ids, xs, ys, TB_TOUCH_MAX_X, TB_TOUCH_MAX_Y);
        native_touch_hid_reports = native_touch_hid_reports + 1u;
    } else if (void (*sink)(void *) = __atomic_load_n(&gTouchSink, __ATOMIC_ACQUIRE)) {
        sink(gTouchSinkCtx);
    }
    if (outCnt) *outCnt = cnt;
    if (outX) *outX = cnt > 0 ? xs[0] : -1;
    if (outY) *outY = cnt > 0 ? ys[0] : -1;
}

bool stage1Snapshot(Session &s) {
    native_touch_step = 1;
    if (!mapRegion(TB_GCC_BASE + 0x0000, 0x1000, s.gccLow) ||
        !mapRegion(TB_GCC_BASE + 0x18000, 0x1000, s.gccS4) ||
        !mapRegion(TB_GCC_BASE + 0x23000, 0x1000, s.gccHalt) ||
        !mapRegion(TB_GCC_BASE + 0x52000, 0x1000, s.gccVote) ||
        !mapRegion(TB_TLMM_BASE + tb_tlmm_ctl(TB_GPIO_IRQ), 0x1000, s.tlmmIrq) ||
        !mapRegion(TB_TLMM_BASE + tb_tlmm_ctl(TB_GPIO_SPI_MISO), 4 * TB_GPIO_STRIDE, s.tlmmSpi)) {
        fail(1, -12); return false;
    }
    for (unsigned l = 0; l < TB_DFS_LEVELS; ++l) {
        uint32_t cfg = rd32(s.gccS4.va, (TB_S4_RCG + TB_RCG_PERF_CFG(l)) & 0xfffu);
        uint32_t m   = rd32(s.gccS4.va, (TB_S4_RCG + TB_RCG_PERF_M(l)) & 0xfffu);
        uint32_t n   = rd32(s.gccS4.va, (TB_S4_RCG + TB_RCG_PERF_N(l)) & 0xfffu);
        s.levelHz[l] = tb_dfs_level_hz(cfg, m, n);
    }
    printf("[TB321FU-TOUCH] s1: vote=0x%08x gpll0=0x%08x dfsr=0x%08x dfs0=%llu dfs1=%llu irqIo=0x%x\n",
           rd32(s.gccVote.va, TB_GCC_VOTE_ENABLE & 0xfffu),
           rd32(s.gccLow.va, TB_GCC_GPLL0_MODE),
           rd32(s.gccS4.va, (TB_S4_RCG + TB_RCG_DFSR_CMD) & 0xfffu),
           static_cast<unsigned long long>(s.levelHz[0]),
           static_cast<unsigned long long>(s.levelHz[1]),
           rd32(s.tlmmIrq.va, 4));
    return true;
}

bool stage2Enable(Session &s) {
    native_touch_step = 2;
    wr32(s.gccVote.va, TB_GCC_GPLL0_ENABLE & 0xfffu, rd32(s.gccVote.va, TB_GCC_GPLL0_ENABLE & 0xfffu) | 1u);
    for (unsigned i = 0; i < 10000u && !(rd32(s.gccLow.va, TB_GCC_GPLL0_MODE) & (1u << 31)); ++i) IODelay(10);
    wr32(s.gccVote.va, TB_GCC_VOTE_ENABLE & 0xfffu, rd32(s.gccVote.va, TB_GCC_VOTE_ENABLE & 0xfffu) | TB_VOTE_ALL);

    auto running = [](uint32_t cbcr) { return !(cbcr & TB_CBCR_CLK_OFF) || (cbcr & 2u); };
    bool ok = false;
    for (unsigned i = 0; i < 2000u && !ok; ++i) {
        ok = running(rd32(s.gccHalt.va, TB_HALT_M_AHB & 0xfffu)) &&
             running(rd32(s.gccHalt.va, TB_HALT_S_AHB & 0xfffu)) &&
             !(rd32(s.gccHalt.va, TB_HALT_CORE & 0xfffu) & TB_CBCR_CLK_OFF) &&
             !(rd32(s.gccHalt.va, TB_HALT_CORE_2X & 0xfffu) & TB_CBCR_CLK_OFF) &&
             !(rd32(s.gccS4.va, TB_HALT_S4 & 0xfffu) & TB_CBCR_CLK_OFF);
        if (!ok) IODelay(10);
    }
    if (!ok) {
        printf("[TB321FU-TOUCH] s2 clock timeout: m=%08x s=%08x c=%08x c2=%08x s4=%08x\n",
               rd32(s.gccHalt.va, TB_HALT_M_AHB & 0xfffu), rd32(s.gccHalt.va, TB_HALT_S_AHB & 0xfffu),
               rd32(s.gccHalt.va, TB_HALT_CORE & 0xfffu), rd32(s.gccHalt.va, TB_HALT_CORE_2X & 0xfffu),
               rd32(s.gccS4.va, TB_HALT_S4 & 0xfffu));
        fail(2, -110); return false;
    }

    const uint32_t cfg = tb_pin_cfg(TB_FUNC_QUP1_SE4, TB_DRIVE_6MA);
    for (unsigned i = 0; i < 4u; ++i) wr32(s.tlmmSpi.va, i * TB_GPIO_STRIDE, cfg);

    native_touch_step = 3;
    if (!mapRegion(TB_QUP_WRAPPER_BASE, 0x2000, s.wrapper) || !mapRegion(TB_SE_BASE, TB_SE_SIZE, s.se)) {
        fail(3, -12); return false;
    }
    s.spi.se      = (struct geni_io){reinterpret_cast<void *>(s.se.va), ioRd, ioWr, ioDelayUs};
    s.spi.wrapper = (struct geni_io){reinterpret_cast<void *>(s.wrapper.va), ioRd, ioWr, ioDelayUs};
    int r = geni_spi_read_info(&s.spi);
    printf("[TB321FU-TOUCH] s2: rc=%d qup=0x%08x fw=0x%08x proto=%u fifo_dis=%d hw0=0x%08x\n",
           r, s.spi.info.qup_hw_version, s.spi.info.fw_revision, s.spi.info.protocol,
           s.spi.info.fifo_disabled, s.spi.info.hw_param0);
    if (r) { fail(3, r); return false; }
    return true;
}

bool prepareDma(Session &s) {
    native_touch_step = 41;
    s.dmaMem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        2 * kDmaBytes, 0xfffffff000ULL);
    if (!s.dmaMem || s.dmaMem->prepare() != kIOReturnSuccess) { fail(41, -12); return false; }
    addr64_t segLen = 0;
    s.dmaPhys = s.dmaMem->getPhysicalSegment(0, &segLen);
    uint8_t *virt = static_cast<uint8_t *>(s.dmaMem->getBytesNoCopy());
    if (!virt || !s.dmaPhys || segLen < 2 * kDmaBytes) { fail(42, -14); return false; }
    memset(virt, 0, 2 * kDmaBytes);
    cacheRange(virt, 2 * kDmaBytes, 1);

    if (!mapRegion(TB_APPS_SMMU_BASE, TB_APPS_SMMU_SIZE, s.smmu)) { fail(43, -12); return false; }
    struct smmu_io io = {reinterpret_cast<void *>(s.smmu.va), smmuRd, smmuWr};
    struct smmu_plan plan = smmu_plan_bypass(&io, TB_QUP_SMMU_SID, s.dmaPhys, 2 * kDmaBytes);
    const char *err = plan.error ? plan.error : smmu_configure_bypass(&io, &plan, TB_QUP_SMMU_SID);
    s.smmuSlot = static_cast<int>(plan.slot);
    s.smmuBank = static_cast<int>(plan.bank);
    if (err) {
        printf("[TB321FU-TOUCH] SMMU bypass failed: %s (slot=%d bank=%d pa=0x%llx)\n",
               err, s.smmuSlot, s.smmuBank, static_cast<unsigned long long>(s.dmaPhys));
        fail(44, -101); return false;
    }

    s.spi.use_dma = 1;
    s.spi.dma.ctx = nullptr;
    s.spi.dma.clean = dmaClean;
    s.spi.dma.clean_inval = dmaCleanInval;
    s.spi.dma.inval = dmaInval;
    s.spi.dma.tx_virt = virt;
    s.spi.dma.rx_virt = virt + kDmaBytes;
    s.spi.dma.tx_phys = s.dmaPhys;
    s.spi.dma.rx_phys = s.dmaPhys + kDmaBytes;
    s.spi.dma.size = kDmaBytes;
    printf("[TB321FU-TOUCH] DMA ready: pa=0x%llx smmu slot=%d bank=%d reuse=%d ready=%d\n",
           static_cast<unsigned long long>(s.dmaPhys), s.smmuSlot, s.smmuBank, plan.reuse, plan.bank_ready);
    return true;
}

bool stage3Identify(Session &s, unsigned hz) {
    native_touch_step = 4;
    s.spi.poll_limit = 400000;
    s.spi.poll_only = 2;
    if (s.spi.info.fifo_disabled && !prepareDma(s)) return false;
    int r = geni_spi_init(&s.spi);
    if (r) { fail(4, r); return false; }

    struct tb_clock_choice choice = {};
    if (tb_choose_clock(s.levelHz, TB_DFS_LEVELS, s.spi.oversampling, hz, &choice)) { fail(5, -22); return false; }
    s.level = choice.level; s.div = choice.div; s.actualHz = choice.actual_hz;
    if ((r = geni_spi_set_clock(&s.spi, hz, static_cast<unsigned>(choice.sclk_hz), choice.level))) { fail(5, r); return false; }
    if ((r = geni_spi_setup(&s.spi, TB_SPI_MODE, 0))) { fail(5, r); return false; }

    s.tx    = static_cast<uint8_t *>(IOMallocData(TB_NVT_TRANSFER_LEN + 8));
    s.rx    = static_cast<uint8_t *>(IOMallocData(TB_NVT_READ_MAX + 2));
    s.frame = static_cast<uint8_t *>(IOMallocData(TB_NVT_POINT_FRAME_LEN + 16));
    if (!s.tx || !s.rx || !s.frame) { fail(6, -12); return false; }

    // Loopback self-test
    static const uint8_t pat[8] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    uint8_t lrx[8] = {};
    geni_spi_setup(&s.spi, GENI_SPI_LOOP, 0);
    int lrc = geni_spi_transfer(&s.spi, pat, lrx, sizeof(pat), 0);
    geni_spi_setup(&s.spi, 0, 0);
    printf("[TB321FU-TOUCH] s3 clk: L%u/%u %lluHz (dma=%d) loop rc=%d rx=%02x%02x%02x%02x\n",
           s.level, s.div, static_cast<unsigned long long>(s.actualHz),
           s.spi.use_dma, lrc, lrx[0], lrx[1], lrx[2], lrx[3]);

    s.bus = (struct tb_nvt_bus){&s, busXfer, busDelay, nullptr};
    static const unsigned order[4] = {0, 3, 1, 2};
    unsigned forced = 4;
    PE_parse_boot_argn("touch-mode", &forced, sizeof(forced));
    r = TB_NVT_ERR_CHIP;
    for (unsigned i = 0; i < 4u && r; ++i) {
        unsigned m = forced < 4u ? forced : order[i];
        geni_spi_setup(&s.spi, ((m & 1u) ? GENI_SPI_CPHA : 0u) | ((m & 2u) ? GENI_SPI_CPOL : 0u), 0);
        memset(&s.chip, 0, sizeof(s.chip));
        s.chip.bus = &s.bus;
        s.chip.scratch = s.tx;
        s.chip.rxbuf = s.rx;
        r = tb_nvt_identify(&s.chip);
        s.modeUsed = m;
        printf("[TB321FU-TOUCH] identify mode=%u rc=%d id=%02x%02x%02x%02x%02x%02x map=%s casc=%d\n",
               m, r, s.chip.id[0], s.chip.id[1], s.chip.id[2], s.chip.id[3], s.chip.id[4], s.chip.id[5],
               s.chip.map ? s.chip.map->name : "-", s.chip.cascade);
        if (forced < 4u) break;
    }
    if (r) { fail(7, r); return false; }
    return true;
}

bool armTouchIrq(Session &s) {
    if (!mapRegion(TB_PDC_BASE, TB_PDC_SIZE, s.pdc) ||
        !mapRegion(TB_APSS_SPI_CFG_BASE, TB_APSS_SPI_CFG_SIZE, s.apssSpiCfg)) {
        native_touch_irq_stats[0] = 2u; native_touch_irq_stats[3] = 0xfff1u;
        return false;
    }
    volatile uint32_t *pin = reinterpret_cast<volatile uint32_t *>(s.tlmmIrq.va);
    pin[0] = pin[0] & ~((1u << 9) | (15u << 2));  // GPIO mux=0, OE=0, preserve board pull
    uint32_t intrCfg = pin[0x8 / 4u] & ~1u;      // route via PDC pin 86 (disable summary INTR_ENABLE)
    if (intrCfg & TB_TLMM_INTR_WAKEUP_PRESENT) intrCfg |= TB_TLMM_INTR_WAKEUP_EN;
    pin[0x8 / 4u] = intrCfg;
    pin[0xc / 4u] = 0u;
    __asm__ volatile("dsb sy" ::: "memory");

    s.pdcVer = rd32(s.pdc.va, TB_PDC_VERSION);
    if (s.pdcVer >= 0x30200u) wr32(s.pdc.va, TB_PDC_IRQ_CFG(TB_PDC_TOUCH_PIN), TB_PDC_EDGE_RISING);
    else {
        wr32(s.pdc.va, TB_PDC_ENABLE_BANK(TB_PDC_TOUCH_PIN),
             rd32(s.pdc.va, TB_PDC_ENABLE_BANK(TB_PDC_TOUCH_PIN)) & ~(1u << (TB_PDC_TOUCH_PIN % 32u)));
        wr32(s.pdc.va, TB_PDC_IRQ_CFG(TB_PDC_TOUCH_PIN), TB_PDC_EDGE_RISING);
    }
    const uint32_t spiReg = TB_APSS_SPI_CFG_REG(TB_TOUCH_GIC_SPI);
    const uint32_t spiBit = TB_APSS_SPI_CFG_BIT(TB_TOUCH_GIC_SPI);
    s.spiCfgBefore = rd32(s.apssSpiCfg.va, spiReg);
    s.spiCfgAfter = s.spiCfgBefore & ~spiBit;  // 0 = edge
    wr32(s.apssSpiCfg.va, spiReg, s.spiCfgAfter);

    int rc = kIOReturnUnsupported;
    if (armcpu_spi_attach) {
        for (unsigned tries = 0; ; ++tries) {
            rc = armcpu_spi_attach(TB_TOUCH_INTID, true, touchIrq, nullptr, &s.gicRb, &s.gicRtr);
            if (rc != kIOReturnNotReady || tries >= 240u) break;
            IOSleep(250);
        }
    }
    native_touch_irq_stats[3] = static_cast<uint32_t>(rc);
    if (rc) {
        native_touch_irq_stats[0] = 2u;
        printf("[TB321FU-TOUCH] IRQ attach failed rc=0x%x intid=%u -> fallback polling\n", rc, TB_TOUCH_INTID);
        return false;
    }
    if (s.pdcVer >= 0x30200u) wr32(s.pdc.va, TB_PDC_IRQ_CFG(TB_PDC_TOUCH_PIN), TB_PDC_CFG_ENABLE | TB_PDC_EDGE_RISING);
    else wr32(s.pdc.va, TB_PDC_ENABLE_BANK(TB_PDC_TOUCH_PIN),
              rd32(s.pdc.va, TB_PDC_ENABLE_BANK(TB_PDC_TOUCH_PIN)) | (1u << (TB_PDC_TOUCH_PIN % 32u)));
    s.pdcCfg = rd32(s.pdc.va, TB_PDC_IRQ_CFG(TB_PDC_TOUCH_PIN));
    // A burst can arrive as soon as PDC is enabled. Preserve its latch.
    uint32_t off = 0;
    (void)__atomic_compare_exchange_n(&native_touch_irq_stats[0], &off, 1u, false,
                                      __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    if (__atomic_load_n(&gTouchAsleep, __ATOMIC_ACQUIRE) && armcpu_spi_mask) {
        (void)armcpu_spi_mask(TB_TOUCH_INTID, true);
    }
    printf("[TB321FU-TOUCH] IRQ armed: gpio162->pdc86->spi%u(intid=%u) pdcVer=0x%x cfg=0x%x spiCfg=0x%x->0x%x\n",
           TB_TOUCH_GIC_SPI, TB_TOUCH_INTID, s.pdcVer, s.pdcCfg, s.spiCfgBefore, s.spiCfgAfter);
    return true;
}

__attribute__((noinline))
bool stage4DownloadFw(Session &s) {
    if (!&tb321fu_touch_firmware || !&tb321fu_touch_firmware_size || !tb321fu_touch_firmware_size) {
        fail(8, -2); return false;
    }
    native_touch_step = 8;
    int r = tb_nvt_fw_parse(&s.fw, tb321fu_touch_firmware, tb321fu_touch_firmware_size);
    if (r) { fail(8, r); return false; }
    printf("[TB321FU-TOUCH] fw parsed: %u bytes parts=%u casc=%d dlm_magic=%d ILM=0x%x@0x%x DLM=0x%x@0x%x\n",
           tb321fu_touch_firmware_size, s.fw.count, s.fw.cascade_2nd_header, s.fw.cascade_dlm_magic,
           s.fw.part[0].size, s.fw.part[0].sram_addr, s.fw.part[1].size, s.fw.part[1].sram_addr);

    native_touch_step = 9;
    s.chip.reset_retries = 60;
    r = tb_nvt_download_firmware(&s.chip, &s.fw);
    if (r) {
        printf("[TB321FU-TOUCH] fw download FAILED rc=%d try=%u st=%u wait=0x%02x polls=%u rst=%02x%02x crc_fl=0x%02x ilm=%08x/%08x dlm=%08x/%08x\n",
               r, s.chip.dl_attempt, s.chip.dl_stage, s.chip.dl_wait_value, s.chip.dl_polls,
               s.chip.dl_reset_state[0], s.chip.dl_reset_state[1], s.chip.crc_flags,
               s.chip.crc_golden[0], s.chip.crc_result[0], s.chip.crc_golden[1], s.chip.crc_result[1]);
        fail(9, r); return false;
    }
    return true;
}

void touchThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "tb321fu-touch");
    Session *s = static_cast<Session *>(IOMallocData(sizeof(Session)));
    if (!s) { fail(0, -12); return; }
    memset(s, 0, sizeof(*s));

    unsigned stage = native_touch_stage_req;
    unsigned hz = TB_SPI_DEFAULT_HZ;
    PE_parse_boot_argn("touch-hz", &hz, sizeof(hz));
    if (hz < 100000u || hz > TB_SPI_MAX_HZ) hz = TB_SPI_DEFAULT_HZ;
    PE_parse_boot_argn("touch-orient", &s->orient, sizeof(s->orient));

    do {
        if (!stage1Snapshot(*s)) break;
        native_touch_stage_done = 1;
        tb321fu_ramoops_flush();
        if (stage < 2u) break;

        if (!stage2Enable(*s)) break;
        native_touch_stage_done = 2;
        tb321fu_ramoops_flush();
        if (stage < 3u) break;

        if (!stage3Identify(*s, hz)) break;
        native_touch_stage_done = 3;
        tb321fu_ramoops_flush();
        if (stage < 4u) break;

        if (!stage4DownloadFw(*s)) break;

        native_touch_step = 10;
        int r = 0;
        unsigned splitSpi = 1u;
        PE_parse_boot_argn("touch-split-spi", &splitSpi, sizeof(splitSpi));
        struct tb_nvt_fw_info info;
        if (splitSpi) {
            s->bus.xfer_split = busXferSplit;
            r = tb_nvt_start_point_scanning(&s->chip, &info);
            if (r == 0) {
                native_touch_split_spi = 1u;
            } else {
                printf("[TB321FU-TOUCH] split-SPI self-check failed rc=%d -> falling back to full-duplex\n", r);
                s->bus.xfer_split = nullptr;
                s->lastRc = 0;
                native_touch_split_spi = 0u;
                r = tb_nvt_start_point_scanning(&s->chip, &info);
            }
        } else {
            s->bus.xfer_split = nullptr;
            native_touch_split_spi = 0u;
            r = tb_nvt_start_point_scanning(&s->chip, &info);
        }
        printf("[TB321FU-TOUCH] s4 PASS! fw_ver=0x%02x pid=0x%04x xy=%ux%u abs=%ux%u def=%d rst=0x%02x rc=%d orient=%u split_spi=%u\n",
               info.fw_ver, info.pid, info.x_num, info.y_num, info.abs_x_max, info.abs_y_max,
               info.defaulted, s->chip.dl_reset_state[0], r, s->orient, native_touch_split_spi);
        if (r && r != TB_NVT_ERR_FW) { fail(10, r); break; }
        native_touch_stage_done = 4;
        tb321fu_ramoops_flush();

        native_touch_step = 11;
        unsigned pollOnly = 0;
        PE_parse_boot_argn("touch-poll", &pollOnly, sizeof(pollOnly));
        // An edge arriving during attach can be low again by the first pin read.
        uint32_t seen = __atomic_load_n(&gIrqEvents, __ATOMIC_ACQUIRE);
        const bool irqArmed = !pollOnly && armTouchIrq(*s);
        const auto irqActive = [&] {
            return irqArmed && __atomic_load_n(&native_touch_irq_stats[0], __ATOMIC_ACQUIRE) != 9u;
        };
        tb321fu_ramoops_flush();

        struct tb_nvt_pt_state ptState = {};
        struct tb_nvt_pt_changes ptChanges = {};
        bool initialDrain = (rd32(s->tlmmIrq.va, 4) & 1u) != 0;
        unsigned esdCount = 0, spiErrCount = 0, staleTimeoutCount = 0, logged = 0;

        for (;;) {
            if (__atomic_load_n(&gTouchAsleep, __ATOMIC_ACQUIRE)) {
                // Cancel before publishing an empty frame so sleep cannot complete a tap.
                if (&tb321fu_touch_screen_cancel) tb321fu_touch_screen_cancel();
                if (ptState.mask != 0) {
                    memset(&ptState, 0, sizeof(ptState));
                    publishContacts(ptState, s->orient, nullptr, nullptr, nullptr);
                }
                while (__atomic_load_n(&gTouchAsleep, __ATOMIC_ACQUIRE)) {
                    assert_wait_timeout((event_t)&gIrqEvents, THREAD_UNINT, 250u, 1000u * NSEC_PER_USEC);
                    if (!__atomic_load_n(&gTouchAsleep, __ATOMIC_ACQUIRE)) {
                        clear_wait(current_thread(), THREAD_AWAKENED);
                        break;
                    }
                    (void)thread_block(THREAD_CONTINUE_NULL);
                }
                seen = __atomic_load_n(&gIrqEvents, __ATOMIC_ACQUIRE);
                __atomic_store_n(&gIrqBurst, 0u, __ATOMIC_RELAXED);
                continue;
            }
            bool fromTimeout = false;
            if (irqActive() && !initialDrain) {
                const bool pinHigh = (rd32(s->tlmmIrq.va, 4) & 1u) != 0;
                if (!pinHigh && __atomic_load_n(&gIrqEvents, __ATOMIC_ACQUIRE) == seen) {
                    // When idle (no finger down), sleep on the rising-edge IRQ with a 250 ms
                    // heartbeat only to re-check GPIO 162 level (NEVER poll SPI while idle).
                    // When a finger is down (ptState.mask != 0), wake every 16 ms so a missed
                    // release edge can never leave a stuck mouse button or dropped lift.
                    const uint32_t waitMs = (ptState.mask != 0) ? 16u : 250u;
                    assert_wait_timeout((event_t)&gIrqEvents, THREAD_UNINT, waitMs, 1000u * NSEC_PER_USEC);
                    if (__atomic_load_n(&gIrqEvents, __ATOMIC_ACQUIRE) != seen ||
                        (rd32(s->tlmmIrq.va, 4) & 1u) != 0) {
                        clear_wait(current_thread(), THREAD_AWAKENED);
                    } else {
                        const wait_result_t wr = thread_block(THREAD_CONTINUE_NULL);
                        if (wr == THREAD_TIMED_OUT &&
                            __atomic_load_n(&gIrqEvents, __ATOMIC_ACQUIRE) == seen &&
                            (rd32(s->tlmmIrq.va, 4) & 1u) == 0) {
                            if (ptState.mask == 0) {
                                continue;
                            }
                            fromTimeout = true;
                        }
                    }
                }
            }
            initialDrain = false;
            for (;;) {
                if (__atomic_load_n(&gTouchAsleep, __ATOMIC_ACQUIRE)) break;
                seen = __atomic_load_n(&gIrqEvents, __ATOMIC_ACQUIRE);
                __atomic_store_n(&gIrqBurst, 0u, __ATOMIC_RELAXED);
                if (tb_nvt_read_point_frame(&s->chip, s->frame)) {
                    (void)tb_nvt_set_page(&s->chip, s->chip.map->event_buf);
                    if (fromTimeout) {
                        if (++staleTimeoutCount >= 8u && ptState.mask != 0) {
                            staleTimeoutCount = 0;
                            memset(&ptState, 0, sizeof(ptState));
                            publishContacts(ptState, s->orient, nullptr, nullptr, nullptr);
                        }
                    } else if (++spiErrCount > 25u) {
                        spiErrCount = 0;
                        if (s->bus.xfer_split) {
                            printf("[TB321FU-TOUCH] SPI read recovery -> disabling split-SPI and re-downloading fw\n");
                            s->bus.xfer_split = nullptr;
                            native_touch_split_spi = 0u;
                        } else {
                            printf("[TB321FU-TOUCH] SPI read recovery -> re-downloading fw\n");
                        }
                        if (!tb_nvt_download_firmware(&s->chip, &s->fw)) {
                            (void)tb_nvt_set_page(&s->chip, s->chip.map->event_buf);
                            if (ptState.mask != 0) {
                                memset(&ptState, 0, sizeof(ptState));
                                publishContacts(ptState, s->orient, nullptr, nullptr, nullptr);
                            }
                        }
                    }
                    break;
                }
                const int st = tb_nvt_decode_point_109(s->frame, TB_TOUCH_MAX_X, TB_TOUCH_MAX_Y, &ptState, &ptChanges);
                if (st == TB_NVT_DEC_SPECIAL) {
                    if (s->frame[1] == 0xfdu || s->frame[1] == 0xfeu) {
                        if (++esdCount > 10u) {
                            esdCount = 0;
                            printf("[TB321FU-TOUCH] ESD 0x%02x -> re-downloading fw\n", s->frame[1]);
                            if (!tb_nvt_download_firmware(&s->chip, &s->fw)) {
                                (void)tb_nvt_set_page(&s->chip, s->chip.map->event_buf);
                                if (ptState.mask != 0) {
                                    memset(&ptState, 0, sizeof(ptState));
                                    publishContacts(ptState, s->orient, nullptr, nullptr, nullptr);
                                }
                            }
                        }
                    }
                    break;
                }
                if (st != TB_NVT_DEC_OK) {
                    if (fromTimeout) {
                        if (++staleTimeoutCount >= 8u && ptState.mask != 0) {
                            staleTimeoutCount = 0;
                            memset(&ptState, 0, sizeof(ptState));
                            publishContacts(ptState, s->orient, nullptr, nullptr, nullptr);
                        }
                    } else {
                        native_touch_irq_stats[2] = native_touch_irq_stats[2] + 1;
                        (void)tb_nvt_set_page(&s->chip, s->chip.map->event_buf);
                        if (++spiErrCount > 25u) {
                            spiErrCount = 0;
                            if (s->bus.xfer_split) {
                                printf("[TB321FU-TOUCH] decode recovery -> disabling split-SPI and re-downloading fw\n");
                                s->bus.xfer_split = nullptr;
                                native_touch_split_spi = 0u;
                            } else {
                                printf("[TB321FU-TOUCH] decode recovery -> re-downloading fw\n");
                            }
                            if (!tb_nvt_download_firmware(&s->chip, &s->fw)) {
                                (void)tb_nvt_set_page(&s->chip, s->chip.map->event_buf);
                                if (ptState.mask != 0) {
                                    memset(&ptState, 0, sizeof(ptState));
                                    if (&tb321fu_touch_screen_cancel != nullptr && &tb321fu_screen_ready != nullptr &&
                                        __atomic_load_n(&tb321fu_screen_ready, __ATOMIC_ACQUIRE) != 0u) {
                                        tb321fu_touch_screen_cancel();
                                    } else {
                                        publishContacts(ptState, s->orient, nullptr, nullptr, nullptr);
                                    }
                                }
                            }
                        }
                    }
                    break;
                }
                esdCount = 0;
                spiErrCount = 0;
                staleTimeoutCount = 0;
                native_touch_frames = native_touch_frames + 1;
                native_touch_valid = native_touch_valid + 1;
                if (ptState.mask != 0 || ptChanges.up != 0) {
                    unsigned cnt = 0;
                    publishContacts(ptState, s->orient, &cnt, nullptr, nullptr);
                    if ((ptChanges.down || ptChanges.up) && logged < 32u) {
                        ++logged;
                        printf("[TB321FU-TOUCH-EV] mask=0x%03x dn=0x%x up=0x%x c=%u hid=%u irq=%u\n",
                               ptState.mask, ptChanges.down, ptChanges.up, cnt,
                               native_touch_hid_reports, native_touch_irq_stats[1]);
                    }
                }
                if (!irqActive()) break;
                if (__atomic_load_n(&gIrqEvents, __ATOMIC_ACQUIRE) == seen &&
                    (rd32(s->tlmmIrq.va, 4) & 1u) == 0) break;
                fromTimeout = false;
            }
            if (!irqActive()) IOSleep(pollOnly ? 5 : 10);
        }
    } while (0);

    if (native_touch_error) {
        printf("[TB321FU-TOUCH] STOPPED stage=%u/%u step=%u err=%d lastRc=%d\n",
               native_touch_stage_done, native_touch_stage_req, native_touch_step, native_touch_error, s->lastRc);
        tb321fu_ramoops_flush();
    }
}
}  // namespace

extern "C" void native_touch_set_sink(void (*sink)(void *), void *context) {
    gTouchSinkCtx = context;
    __atomic_store_n(&gTouchSink, sink, __ATOMIC_RELEASE);
}

extern "C" void tb321fu_touch_probe(void) {
    unsigned stage = 0;
    if (!PE_parse_boot_argn("touch", &stage, sizeof(stage)) || !stage || native_touch_stage_req) return;
    if (stage > 4u) stage = 4u;
    if (!gMailboxLock) gMailboxLock = IOLockAlloc();
    native_touch_stage_req = stage;
    thread_t th = nullptr;
    if (kernel_thread_start(touchThread, nullptr, &th) == KERN_SUCCESS) thread_deallocate(th);
    else fail(0, -12);
}
