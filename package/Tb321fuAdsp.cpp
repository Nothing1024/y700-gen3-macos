// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU (SM8650P / kirby) Audio DSP (ADSP / LPASS) driver for macOS 27.3:
//   - PAS 36 adsp_dtb.mbn @ 0x9de80000 (0x80000) and PAS 1 adsp.mbn @ 0x9df00000 (0x4080000)
//   - QCOM_SCM_WAITQ_WAKE-capable SMC calls via PadQualcommScm.h
//   - Coordinated lcx.lvl / lmx.lvl RPMh proxy votes via PadRpmhVote.h (DRV2 TCS 2)
//   - Reads /private/var/ngpu/firmware/lpass/{adsp_dtb.mbn, adsp.mbn} via Tb321fuFwReader.c
//   - Brings up SMEM/SMP2P/AOSS QMP/GLINK + ShengQrtr service locator + exposes sheng_adsp_channel/send
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <kern/thread.h>
#include <sys/errno.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "PadQualcommScm.h"
#include "PadRpmhVote.h"
extern "C" {
#include "QcomGlink.h"
#include "QcomMdt.h"
#include "QcomQmp.h"
#include "QcomScm.h"
#include "QcomSmem.h"
#include "QcomSmp2p.h"
#include "ShengAdsp.h"
int sheng_fw_open(const char *path, void **handle, uint64_t *size);
int sheng_fw_read(void *handle, uint64_t offset, void *to, size_t length);
void sheng_fw_close(void *handle);
void sheng_qrtr_start(void);
}

extern "C" int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *) __attribute__((weak_import));
extern "C" {
extern volatile int32_t native_adsp_stats[16];
char native_adsp_text[96];
volatile int32_t native_adsp_audio[8];
extern volatile int32_t native_qrtr_stats[16] __attribute__((weak_import));
extern char native_qrtr_text[96] __attribute__((weak_import));
}

namespace {
enum Stage {
    StMapped = 1, StSurveyed = 2, StFirmware = 3, StSmp2p = 4, StDoorbells = 5,
    StLoadState = 6, StRails = 7, StDtb = 8, StLoaded = 9, StStarted = 10,
    StReady = 11, StGlink = 12, StChannel = 13,
};
constexpr uint64_t kSmem = 0x81d00000ULL, kSmemSize = 0x200000ULL;
constexpr uint64_t kMutex = 0x01f40000ULL + 3 * 0x1000ULL;
constexpr uint64_t kIpcc = 0x00406000ULL, kAoss = 0x0c300000ULL;
// Verified TB321FU (kirby) SM8650P carveouts (dtb_6.dts / live.dts / iomem.txt):
constexpr uint64_t kDtbBase = 0x9de80000ULL, kDtbSize = 0x00080000ULL;
constexpr uint64_t kAdspBase = 0x9df00000ULL, kAdspSize = 0x04080000ULL;
constexpr uint32_t kPasAdsp = 1u, kPasDtb = 36u, kRemotePid = 2u;
constexpr uint32_t kItemIn = 443u, kItemOut = 429u, kItemCrash = 423u;
constexpr uint32_t kItemGlinkDesc = 478u, kItemGlinkTx = 479u, kItemGlinkRx = 480u, kGlinkFifo = 0x4000u;
constexpr uint32_t kSpiIpcc = 229u;
constexpr uint32_t kFatal = 1u << 0, kReady = 1u << 1, kHandover = 1u << 2;
constexpr uint32_t kEvSmp2p = 1u, kEvGlink = 2u, kEvAop = 4u, kEvSend = 16u;
constexpr unsigned kClients = 6u, kQueue = 16u;

struct Window { IOMemoryMap *map; volatile uint8_t *va; };
bool mapWindow(Window &w, uint64_t base, uint64_t size, IOOptionBits cache = kIOMapInhibitCache) {
    IODeviceMemory *memory = IODeviceMemory::withRange(base, size);
    w.map = memory ? memory->map(kIOMapAnywhere | cache) : nullptr;
    if (memory) memory->release();
    w.va = w.map ? reinterpret_cast<volatile uint8_t *>(w.map->getVirtualAddress()) : nullptr;
    return w.va != nullptr;
}
void unmap(Window &w) { if (w.map) w.map->release(); w = {}; }
uint32_t rd(const Window &w, uint64_t at) { return *reinterpret_cast<volatile uint32_t *>(w.va + at); }
void wr(const Window &w, uint64_t at, uint32_t value) {
    *reinterpret_cast<volatile uint32_t *>(w.va + at) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}
void fail(int step, int error) { native_adsp_stats[1] = error; native_adsp_stats[0] = -step; }
void stage(int value) { native_adsp_stats[0] = value; }
void note(const char *prefix, const char *text) {
    size_t at = 0;
    for (; prefix[at] && at < sizeof(native_adsp_text) - 1; ++at) native_adsp_text[at] = prefix[at];
    for (size_t i = 0; text[i] && at < sizeof(native_adsp_text) - 1; ++i) native_adsp_text[at++] = text[i];
    native_adsp_text[at] = 0;
}

Window gSmemW, gMutex, gIpcc, gAoss;
QcomSmem gSmem;
QcomSmemPartition gPart;
QcomSmp2p gP2p;
int gStopEntry = -1;
QcomQmp gQmp;
QcomGlink gGlink;
bool gGlinkStarted;
volatile uint32_t gPending;

struct Message { uint32_t length; uint8_t data[SHENG_ADSP_MAX_MESSAGE]; };
} // namespace

struct ShengAdspChannel {
    char name[QCOM_GLINK_NAME];
    uint32_t intent_size, intent_count;
    int initiator;
    ShengAdspClient client;
    void *context;
    uint8_t *storage;
    QcomGlinkChannel *glink;
    Message *queue;
    uint32_t head, count;
};

namespace {
ShengAdspChannel gClients[kClients];
uint32_t gClientCount;
IOLock *gClientLock;
Opd2404RpmhInfo gLcxInfo{}, gLmxInfo{};

void wake(uint32_t bits) {
    __atomic_fetch_or(&gPending, bits, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&gPending);
}

void ipccIrq(void *) {
    uint32_t bits = 0;
    for (unsigned n = 0; n < 32; ++n) {
        const uint32_t id = rd(gIpcc, QCOM_IPCC_RECV_ID);
        if (id == QCOM_IPCC_NONE) break;
        wr(gIpcc, QCOM_IPCC_RECV_CLEAR, id);
        if (id == qcom_ipcc_id(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P)) bits |= kEvSmp2p;
        else if (id == qcom_ipcc_id(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_GLINK_QMP)) bits |= kEvGlink;
        else if (id == qcom_ipcc_id(QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP)) bits |= kEvAop;
    }
    native_adsp_stats[2] = native_adsp_stats[2] + 1;
    if (bits) wake(bits);
}

uint32_t waitEvents(uint32_t ms) {
    uint32_t bits = __atomic_exchange_n(&gPending, 0, __ATOMIC_ACQ_REL);
    if (bits) return bits;
    assert_wait_timeout((event_t)&gPending, THREAD_UNINT, ms, kMillisecondScale);
    bits = __atomic_exchange_n(&gPending, 0, __ATOMIC_ACQ_REL);
    if (bits) { clear_wait(current_thread(), THREAD_AWAKENED); return bits; }
    thread_block(THREAD_CONTINUE_NULL);
    return __atomic_exchange_n(&gPending, 0, __ATOMIC_ACQ_REL);
}

void ring(uint32_t client, uint32_t signal) { wr(gIpcc, QCOM_IPCC_SEND, qcom_ipcc_id(client, signal)); }
void kickAop(void *) { ring(QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP); }
void kickGlink(void *) { ring(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_GLINK_QMP); }
void kickSmp2p() { ring(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P); }

bool lockSmem() {
    for (unsigned i = 0; i < 1000; ++i) {
        wr(gMutex, 0, 1);
        if (rd(gMutex, 0) == 1) return true;
        IODelay(10);
    }
    return false;
}
void unlockSmem() { wr(gMutex, 0, 0); }
int allocItem(uint16_t item, uint32_t size) {
    if (!lockSmem()) return -16;
    const int rc = qcom_smem_alloc(&gSmem, &gPart, item, size);
    unlockSmem();
    return rc == QcomSmemExists ? 0 : rc;
}
volatile uint8_t *findItem(uint16_t id, uint32_t *size) {
    uint32_t at = 0, bytes = 0;
    if (qcom_smem_find(&gSmem, &gPart, id, &at, &bytes)) return nullptr;
    if (size) *size = bytes;
    return gSmemW.va + at;
}

void readCrashReason() {
    QcomSmemPartition global;
    uint32_t at = 0, size = 0;
    if (qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global) ||
        qcom_smem_find(&gSmem, &global, kItemCrash, &at, &size) || !size) return;
    char text[80];
    size_t n = 0;
    for (; n < sizeof(text) - 1 && n < size; ++n) {
        const char c = (char)gSmemW.va[at + n];
        if (!c) break;
        text[n] = (c >= 32 && c < 127) ? c : '.';
    }
    text[n] = 0;
    if (n) note("crash: ", text);
}

void survey() {
    int32_t bits = 0;
    if (!qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_APPS, kRemotePid, &gPart)) {
        bits |= 1 << 8;
        const uint16_t ids[5] = { kItemIn, kItemOut, kItemGlinkDesc, kItemGlinkTx, kItemGlinkRx };
        for (unsigned i = 0; i < 5; ++i) if (findItem(ids[i], nullptr)) bits |= 1 << i;
    }
    QcomSmemPartition global;
    if (!qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global)) bits |= 1 << 9;
    native_adsp_stats[4] = bits;
    native_adsp_stats[3] = -1;
    if (volatile uint8_t *in = findItem(kItemIn, nullptr)) {
        QcomSmp2p view = {};
        view.in = reinterpret_cast<volatile uint32_t *>(in);
        view.local_pid = 0; view.remote_pid = kRemotePid;
        const int idx = qcom_smp2p_check_in(view.in, 0, kRemotePid) ? -1 : qcom_smp2p_find_in(&view, "slave-kernel");
        if (idx >= 0) native_adsp_stats[3] = (int32_t)qcom_smp2p_in_value(&view, idx);
    }
    const uint32_t up = 0xffffu;
    native_adsp_stats[5] = (rd(gAoss, 0) == 0x4d41494cu ? 1 : 0) << 12 | (rd(gAoss, 0xc) == up) << 8 |
                           (rd(gAoss, 0x24) == up) << 9 | (rd(gAoss, 0x14) == up) << 10 | (rd(gAoss, 0x2c) == up) << 11;
    readCrashReason();
}

int voteProxy(uint32_t lcx, uint32_t lmx) {
    if (!gLcxInfo.address || !gLmxInfo.address) return -2;
    const uint32_t addrs[2] = { gLcxInfo.address, gLmxInfo.address };
    const uint32_t vals[2] = { lcx, lmx };
    const bool ok = opd2404_rpmh_send(OPD2404_RPMH_CLIENT_ADSP, addrs, vals, 2);
    native_adsp_stats[15] = (int32_t)(lcx | (lmx << 8) | (ok ? 0 : (1u << 15)));
    return ok ? 0 : -5;
}

bool scmPil(uint32_t command, uint32_t arginfo, uint64_t a, uint64_t b = 0, uint64_t c = 0) {
    const auto res = padScmCall(qcom_scm_fn(QCOM_SCM_SVC_PIL, command), arginfo, a, b, c, 0);
    native_adsp_stats[13] = (int32_t)res.transport;
    native_adsp_stats[14] = (int32_t)res.result;
    return res.transport == 0 && res.result == 0;
}

void cleanToPoc(const void *start, size_t length) {
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = static_cast<uintptr_t>(4) << ((ctr >> 16) & 15u);
    for (uintptr_t a = reinterpret_cast<uintptr_t>(start) & ~(line - 1);
         a < reinterpret_cast<uintptr_t>(start) + length; a += line)
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

struct Image {
    void *file;
    uint64_t size;
    QcomMdtImage mdt;
    IOBufferMemoryDescriptor *meta;
};
Image gDtbImage, gAdspImage;
int fileRead(void *ctx, uint64_t offset, void *to, size_t length) { return sheng_fw_read(ctx, offset, to, length); }
void releaseImage(Image &img) {
    if (img.file) sheng_fw_close(img.file);
    if (img.meta) img.meta->release();
    img.file = nullptr; img.meta = nullptr;
}
int openImage(Image &img, const char *path) {
    int rc = sheng_fw_open(path, &img.file, &img.size);
    if (rc) { img.file = nullptr; return rc; }
    rc = qcom_mdt_parse(&img.mdt, img.size, fileRead, img.file);
    return rc ? 1000 - rc : 0;
}
int authenticateHeader(Image &img, uint32_t pas, uint64_t base) {
    const uint64_t bytes = qcom_mdt_metadata_size(&img.mdt);
    img.meta = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous,
        bytes, 0x0000fffffffff000ULL);
    if (!img.meta || img.meta->prepare() != kIOReturnSuccess) return -12;
    uint8_t *va = static_cast<uint8_t *>(img.meta->getBytesNoCopy());
    if (qcom_mdt_metadata(&img.mdt, fileRead, img.file, va, bytes)) return -5;
    cleanToPoc(va, bytes);
    const uint64_t phys = img.meta->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    if (!scmPil(QCOM_SCM_PAS_INIT_IMAGE, qcom_scm_args(2, QCOM_SCM_VAL, QCOM_SCM_RW, 0), pas, phys)) return -1;
    if (img.mdt.relocatable && !scmPil(QCOM_SCM_PAS_MEM_SETUP, qcom_scm_args(3, 0, 0, 0), pas, base, qcom_mdt_span(&img.mdt)))
        return -2;
    return 0;
}
int loadSegments(Image &img, uint64_t base, uint64_t size) {
    Window region = {};
    if (!mapWindow(region, base, size, kIOMapWriteCombineCache)) return -12;
    constexpr size_t kChunk = 256 * 1024;
    uint8_t *bounce = static_cast<uint8_t *>(IOMallocData(kChunk));
    int rc = bounce ? 0 : -12;
    for (unsigned i = 0; !rc && i < img.mdt.count; ++i) {
        const QcomMdtSegment &s = img.mdt.segment[i];
        uint64_t at = 0;
        if (!s.load) continue;
        if (qcom_mdt_place(&img.mdt, i, base, size, &at)) { rc = -7; break; }
        uint8_t *to = const_cast<uint8_t *>(region.va) + at;
        for (uint64_t done = 0; !rc && done < s.file_size;) {
            const size_t n = s.file_size - done < kChunk ? (size_t)(s.file_size - done) : kChunk;
            if (sheng_fw_read(img.file, s.file_offset + done, bounce, n)) { rc = -5; break; }
            memcpy(to + done, bounce, n);
            done += n;
        }
        if (!rc && s.memory_size > s.file_size) bzero(to + s.file_size, (size_t)(s.memory_size - s.file_size));
    }
    __asm__ volatile("dsb sy" ::: "memory");
    if (bounce) IOFreeData(bounce, kChunk);
    unmap(region);
    return rc;
}

uint32_t gSlave;
bool gHandedOver;
void serviceSmp2p() {
    if (!gP2p.in) {
        if (volatile uint8_t *in = findItem(kItemIn, nullptr)) gP2p.in = reinterpret_cast<volatile uint32_t *>(in);
        else return;
    }
    uint32_t value = 0, changed = 0;
    if (qcom_smp2p_service(&gP2p, "slave-kernel", &value, &changed)) kickSmp2p();
    gSlave = value;
    native_adsp_stats[3] = (int32_t)value;
    if (changed & value & kFatal) readCrashReason();
    if ((value & kHandover) && !gHandedOver) {
        gHandedOver = true;
        voteProxy(0, 0);
    }
}

void applyClients();
void pumpSends();
void serviceGlink() {
    if (!gGlinkStarted) return;
    if (!gGlink.rx.data) {
        uint32_t size = 0;
        if (volatile uint8_t *rx = findItem(kItemGlinkRx, &size)) qcom_glink_set_rx(&gGlink, rx, size);
    }
    qcom_glink_poll(&gGlink);
    pumpSends();
    uint32_t up = 0;
    for (unsigned i = 0; i < gClientCount; ++i) if (gClients[i].glink && gClients[i].glink->up) up |= 1u << i;
    native_adsp_stats[9] = (int32_t)gGlink.rx_messages;
    native_adsp_stats[10] = (int32_t)gGlink.tx_messages;
    native_adsp_stats[11] = (int32_t)(up | ((uint32_t)gGlink.version_agreed << 14) | ((uint32_t)gGlink.broken << 15));
    native_adsp_stats[12] = (int32_t)gGlink.unknown_opens;
    if (gGlink.unknown_opens && strncmp(native_adsp_text, "crash: ", 7)) note("open: ", gGlink.unknown_names);
    if (gGlink.version_agreed && native_adsp_stats[0] >= StReady && native_adsp_stats[0] < StGlink) stage(StGlink);
    if (up && native_adsp_stats[0] >= StGlink) stage(StChannel);
}
void service(uint32_t bits) {
    if (bits & kEvAop) qcom_qmp_step(&gQmp);
    if (bits & (kEvSmp2p | kEvGlink)) serviceSmp2p();
    if (bits & (kEvGlink | kEvSend)) { applyClients(); serviceGlink(); }
}
template <typename F> bool waitUntil(uint32_t ms, F done) {
    uint64_t deadline;
    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
    while (!done()) {
        const uint64_t now = mach_absolute_time();
        if (now >= deadline) return done();
        uint64_t left = 0;
        absolutetime_to_nanoseconds(deadline - now, &left);
        service(waitEvents((uint32_t)(left / 1000000) + 1));
    }
    return true;
}

void clientState(void *ctx, QcomGlinkChannel *, int up) {
    auto *c = static_cast<ShengAdspChannel *>(ctx);
    if (c->client.state) c->client.state(c->context, up);
}
void clientReceive(void *ctx, QcomGlinkChannel *, const uint8_t *data, uint32_t length) {
    auto *c = static_cast<ShengAdspChannel *>(ctx);
    if (c->client.receive) c->client.receive(c->context, data, length);
}
void applyClients() {
    if (!gGlinkStarted) return;
    const QcomGlinkClient glue = { clientState, clientReceive };
    IOLockLock(gClientLock);
    for (unsigned i = 0; i < gClientCount; ++i) {
        ShengAdspChannel &c = gClients[i];
        if (!c.glink) c.glink = qcom_glink_channel(&gGlink, c.name, c.intent_size, c.intent_count, c.storage, &glue, &c, c.initiator);
    }
    IOLockUnlock(gClientLock);
}
void noteChannel(const ShengAdspChannel &c, int rc, uint32_t length) {
    if (strcmp(c.name, "adsp_apps")) return;
    if (rc == QcomGlinkOk) native_adsp_audio[0] = native_adsp_audio[0] + 1;
    else if (rc == QcomGlinkAgain) { native_adsp_audio[1] = native_adsp_audio[1] + 1; native_adsp_audio[7] = (int32_t)length; }
    else native_adsp_audio[2] = native_adsp_audio[2] + 1;
    native_adsp_audio[3] = (int32_t)c.count;
    native_adsp_audio[4] = c.glink->intent_asked;
}
void pumpSends() {
    for (unsigned i = 0; i < gClientCount; ++i) {
        ShengAdspChannel &c = gClients[i];
        if (!c.glink || !c.glink->up) continue;
        for (;;) {
            IOLockLock(gClientLock);
            if (!c.count) { IOLockUnlock(gClientLock); break; }
            Message *m = &c.queue[c.head];
            IOLockUnlock(gClientLock);
            const int rc = qcom_glink_send(&gGlink, c.glink, m->data, m->length);
            noteChannel(c, rc, m->length);
            if (rc != QcomGlinkOk) break;
            IOLockLock(gClientLock);
            c.head = (c.head + 1) % kQueue;
            c.count--;
            IOLockUnlock(gClientLock);
        }
    }
}

bool attachIrqs() {
    if (!armcpu_spi_attach) return false;
    int rc = 0;
    for (unsigned tries = 0;; ++tries) {
        rc = armcpu_spi_attach(32 + kSpiIpcc, false, ipccIrq, nullptr, nullptr, nullptr);
        if (rc != kIOReturnNotReady || tries == 240) break;
        IOSleep(250);
    }
    if (rc) { fail(StDoorbells, rc); return false; }
    const uint32_t enable[3] = {
        qcom_ipcc_id(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P),
        qcom_ipcc_id(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_GLINK_QMP),
        qcom_ipcc_id(QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP),
    };
    for (uint32_t id : enable) wr(gIpcc, QCOM_IPCC_RECV_ENABLE, id);
    return true;
}

int openFirmware(Image &dtb, Image &adsp, char *path, size_t size) {
    const char *dir = "/private/var/ngpu/firmware/lpass";
    for (unsigned tries = 0; tries < 240; ++tries) {
        snprintf(path, size, "%s/adsp_dtb.mbn", dir);
        int rc = openImage(dtb, path);
        if (!rc) {
            snprintf(path, size, "%s/adsp.mbn", dir);
            rc = openImage(adsp, path);
            if (!rc) return 0;
            releaseImage(dtb);
        }
        if (rc != EAGAIN && rc != ENOENT) return rc;
        IOSleep(250);
    }
    return ENOENT;
}

void shutdownDsp(bool dtb, bool adsp) {
    if (adsp) scmPil(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPasAdsp);
    if (dtb)  scmPil(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPasDtb);
}

bool startDsp() {
    char path[128];
    Image &dtb = gDtbImage, &adsp = gAdspImage;
    int rc = openFirmware(dtb, adsp, path, sizeof(path));
    if (rc) { note("fw: ", path); fail(StFirmware, rc); return false; }
    native_adsp_stats[7] = (int32_t)(adsp.size >> 10);
    stage(StFirmware);
    if (native_adsp_stats[3] > 0) { fail(StFirmware, -114); releaseImage(dtb); releaseImage(adsp); return false; }

    if ((rc = allocItem(kItemOut, QCOM_SMP2P_ITEM_BYTES))) { fail(StSmp2p, rc); releaseImage(dtb); releaseImage(adsp); return false; }
    qcom_smp2p_init_out(&gP2p, reinterpret_cast<volatile uint32_t *>(findItem(kItemOut, nullptr)), 0, kRemotePid);
    gStopEntry = qcom_smp2p_add_entry(&gP2p, "master-kernel");
    stage(StSmp2p);
    if (!attachIrqs()) { releaseImage(dtb); releaseImage(adsp); return false; }
    kickSmp2p();
    stage(StDoorbells);

    qcom_qmp_init(&gQmp, reinterpret_cast<volatile uint32_t *>(gAoss.va), 0x400, kickAop, nullptr);
    for (int phase = 0; phase < 4 && qcom_qmp_step(&gQmp) > 0 && gQmp.state != QcomQmpOpen; ++phase)
        waitUntil(1000, [] { return qcom_qmp_step(&gQmp) == QcomQmpOpen || gQmp.state < 0; });
    native_adsp_stats[5] = (native_adsp_stats[5] & ~0xff) | (gQmp.state & 0xff);
    if (gQmp.state != QcomQmpOpen) { fail(StLoadState, gQmp.state); releaseImage(dtb); releaseImage(adsp); return false; }
    qcom_qmp_send(&gQmp, "{class: image, res: load_state, name: adsp, val: on}");
    if (!waitUntil(1000, [] { return qcom_qmp_step(&gQmp) == QcomQmpOpen; })) {
        qcom_qmp_abandon(&gQmp);
        fail(StLoadState, -60); releaseImage(dtb); releaseImage(adsp); return false;
    }
    stage(StLoadState);

    if (!opd2404_rpmh_lookup("lcx.lvl", &gLcxInfo) || !opd2404_rpmh_lookup("lmx.lvl", &gLmxInfo)) {
        fail(StRails, -2); releaseImage(dtb); releaseImage(adsp); return false;
    }
    const uint32_t lcx = opd2404_rpmh_arc_index(&gLcxInfo, 0xffffffffu);
    const uint32_t lmx = opd2404_rpmh_arc_index(&gLmxInfo, 0xffffffffu);
    if ((rc = voteProxy(lcx, lmx))) { fail(StRails, rc); releaseImage(dtb); releaseImage(adsp); return false; }
    stage(StRails);

    if ((rc = authenticateHeader(dtb, kPasDtb, kDtbBase)) || (rc = loadSegments(dtb, kDtbBase, kDtbSize)) ||
        (rc = scmPil(QCOM_SCM_PAS_AUTH_AND_RESET, qcom_scm_args(1, 0, 0, 0), kPasDtb) ? 0 : -3)) {
        fail(StDtb, rc); voteProxy(0, 0); releaseImage(dtb); releaseImage(adsp); return false;
    }
    stage(StDtb);
    if ((rc = authenticateHeader(adsp, kPasAdsp, kAdspBase)) || (rc = loadSegments(adsp, kAdspBase, kAdspSize))) {
        fail(StLoaded, rc); shutdownDsp(true, false); voteProxy(0, 0); releaseImage(dtb); releaseImage(adsp); return false;
    }
    stage(StLoaded);

    const uint64_t began = mach_absolute_time();
    if (!scmPil(QCOM_SCM_PAS_AUTH_AND_RESET, qcom_scm_args(1, 0, 0, 0), kPasAdsp)) {
        fail(StStarted, -3); shutdownDsp(true, false); voteProxy(0, 0); releaseImage(dtb); releaseImage(adsp); return false;
    }
    stage(StStarted);
    const bool ready = waitUntil(5000, [] { return (gSlave & (kReady | kFatal)) != 0; });
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
    native_adsp_stats[8] = (int32_t)(ns / 1000000);
    releaseImage(dtb);
    releaseImage(adsp);
    if (!ready || (gSlave & kFatal)) {
        readCrashReason();
        fail(StReady, ready ? -5 : -60);
        shutdownDsp(true, true);
        if (!gHandedOver) voteProxy(0, 0);
        return false;
    }
    stage(StReady);
    printf("[TB321FU-ADSP] ready in %d ms (slave=0x%x)\n", native_adsp_stats[8], gSlave);
    return true;
}

bool startGlink() {
    int rc = allocItem(kItemGlinkDesc, 32);
    if (!rc) rc = allocItem(kItemGlinkTx, kGlinkFifo);
    uint32_t size = 0;
    volatile uint8_t *desc = findItem(kItemGlinkDesc, nullptr);
    volatile uint8_t *txf = findItem(kItemGlinkTx, &size);
    if (rc || !desc || !txf) { fail(StGlink, rc ? rc : -2); return false; }
    volatile uint32_t *d = reinterpret_cast<volatile uint32_t *>(desc);
    const QcomGlinkFifo tx = { &d[1], &d[0], txf, size };
    const QcomGlinkFifo rx = { &d[3], &d[2], nullptr, 0 };
    qcom_glink_init(&gGlink, tx, rx, kickGlink, nullptr);
    gGlinkStarted = true;
    applyClients();
    serviceGlink();
    return true;
}

void adspThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "tb321fu-adsp");
    unsigned mode = 2;
    PE_parse_boot_argn("adsp", &mode, sizeof(mode));
    if (!mapWindow(gSmemW, kSmem, kSmemSize) || !mapWindow(gMutex, kMutex, 0x1000) ||
        !mapWindow(gIpcc, kIpcc, 0x1000) || !mapWindow(gAoss, kAoss, 0x1000)) {
        fail(StMapped, -12);
        return;
    }
    gSmem = { gSmemW.va, (uint32_t)kSmemSize };
    stage(StMapped);
    survey();
    stage(StSurveyed);
    if (mode < 2 || !startDsp() || !startGlink()) return;
    for (;;) {
        bool pending = false;
        for (unsigned i = 0; i < gClientCount; ++i) pending |= (gClients[i].count != 0);
        service(waitEvents(pending ? 1000 : 3600u * 1000u) | (pending ? kEvSend : 0));
    }
}
} // namespace

extern "C" ShengAdspChannel *sheng_adsp_channel(const char *name, uint32_t intent_size, uint32_t intent_count,
                                                int initiator, const ShengAdspClient *client, void *context) {
    if (!gClientLock || !name || !client || !intent_size || !intent_count || intent_count > QCOM_GLINK_MAX_LOCAL_INTENTS)
        return nullptr;
    uint8_t *storage = static_cast<uint8_t *>(IOMallocData((vm_size_t)intent_size * intent_count));
    Message *queue = static_cast<Message *>(IOMallocData(sizeof(Message) * kQueue));
    IOLockLock(gClientLock);
    ShengAdspChannel *c = (gClientCount < kClients && storage && queue) ? &gClients[gClientCount] : nullptr;
    if (c) {
        bzero(c, sizeof(*c));
        strlcpy(c->name, name, sizeof(c->name));
        c->intent_size = intent_size; c->intent_count = intent_count; c->initiator = initiator;
        c->client = *client; c->context = context; c->storage = storage; c->queue = queue;
        __atomic_store_n(&gClientCount, gClientCount + 1, __ATOMIC_RELEASE);
    }
    IOLockUnlock(gClientLock);
    if (!c) {
        if (storage) IOFreeData(storage, (vm_size_t)intent_size * intent_count);
        if (queue) IOFreeData(queue, sizeof(Message) * kQueue);
        return nullptr;
    }
    wake(kEvSend);
    return c;
}

extern "C" int sheng_adsp_send(ShengAdspChannel *c, const void *data, uint32_t length) {
    if (!c || !data || !length) return -2;
    if (length > SHENG_ADSP_MAX_MESSAGE) return -1;
    IOLockLock(gClientLock);
    if (c->count == kQueue) { IOLockUnlock(gClientLock); return -1; }
    Message &m = c->queue[(c->head + c->count) % kQueue];
    memcpy(m.data, data, length);
    m.length = length;
    c->count++;
    IOLockUnlock(gClientLock);
    wake(kEvSend);
    return 0;
}

extern "C" void tb321fu_adsp_start(void) {
    unsigned mode = 2;
    PE_parse_boot_argn("adsp", &mode, sizeof(mode));
    if (!mode || native_adsp_stats[0]) return;
    gClientLock = IOLockAlloc();
    if (gClientLock && mode >= 2) sheng_qrtr_start();
    thread_t thread = nullptr;
    if (!gClientLock || kernel_thread_start(adspThread, nullptr, &thread) != KERN_SUCCESS) {
        fail(StMapped, -7);
        return;
    }
    thread_deallocate(thread);
}

extern "C" unsigned tb321fu_adsp_report(char *out, size_t room) {
    const int n = snprintf(out, room,
        "TB321FU adsp: stage=%d err=%d ipcc=%d slave=0x%x items=0x%x qmp=0x%x fw_kib=%d ready_ms=%d glink=(rx=%d tx=%d up=0x%x unk=%d) scm=(%d,%d) votes=0x%x qrtr=(st=%d svcs=%d) text=\"%s\"\n",
        native_adsp_stats[0], native_adsp_stats[1], native_adsp_stats[2], native_adsp_stats[3],
        native_adsp_stats[4], native_adsp_stats[5], native_adsp_stats[7], native_adsp_stats[8],
        native_adsp_stats[9], native_adsp_stats[10], native_adsp_stats[11], native_adsp_stats[12],
        native_adsp_stats[13], native_adsp_stats[14], native_adsp_stats[15],
        &native_qrtr_stats ? native_qrtr_stats[0] : -1,
        &native_qrtr_stats ? native_qrtr_stats[9] : 0,
        native_adsp_text);
    return (n > 0 && static_cast<size_t>(n) < room) ? static_cast<unsigned>(n) : 0;
}
