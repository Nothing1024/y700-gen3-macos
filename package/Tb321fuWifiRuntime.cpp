// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU WCN7850 ath12k kernel runtime (ported cleanly from UniXNU-caihong PadWifiRuntime.cpp).
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLocks.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSSharedPtr.h>
#include <kern/thread.h>
#include <kern/cpu_data.h>
#include <kern/task.h>
#include <pexpert/pexpert.h>
#include <sys/kern_control.h>
#include <sys/kern_control_private.h>
#include <sys/kpi_mbuf.h>
#include <sys/errno.h>
#include <stdarg.h>
#include "nw_abi.h"
#include "nw_control_endpoint.h"
#include "WifiFirmware.h"
#include "Tb321fuWifiRoam.h"

extern "C" bool tb321fu_display_is_asleep(void) __attribute__((weak_import));

extern "C" uint8_t *native_ufs_extra_va;
extern "C" volatile uint32_t native_ufs_extra_iova, native_ufs_extra_bytes;
extern "C" int tb321fu_wifi_extra_fault(uint32_t *);
extern "C" void native_wifi_logf(int, const char *, ...);
extern "C" void sheng_wifi_net_start(const uint8_t *);
extern "C" void sheng_wifi_wake(void);
extern "C" void nwk_nw_wifi_rx_state(char *, int);
extern "C" void nwk_nw_wifi_ring_state(char *, int);
extern "C" void opd2404_wifi_notify_link_lost(int) __attribute__((weak_import));
extern "C" bool opd2404_wifi_retrain_pci(void) __attribute__((weak_import));
extern "C" int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *) __attribute__((weak_import));
extern "C" int armcpu_spi_mask(uint32_t, bool) __attribute__((weak_import));

namespace {
constexpr uint32_t kPcie0DbiBase = 0x60000000u;
constexpr uint32_t kMsiAddrLo = 0x820u;
constexpr uint32_t kMsiAddrHi = 0x824u;
constexpr uint32_t kMsiEnable0 = 0x828u;
constexpr uint32_t kMsiMask0 = 0x82cu;
constexpr uint32_t kMsiStatus0 = 0x830u;
constexpr uint32_t kMsiSpi = 141u;

volatile uint32_t *gCfg;
volatile uint32_t *gMsiDbi;
volatile uint32_t *bootRegs;
unsigned bhiOffset;
volatile uint32_t gMsiCount, gMsiBits;
bool gMsiLineAttached, gMsiStorm;
int gMsiAttachRc = -1;
unsigned runtimeStage, logGeneration, dpSnapGen;
unsigned wakePending, wakeSignals, idlePolls, activePolls;
unsigned linkedShortTimeouts, linkedLongTimeouts;
unsigned dhcpRequests, dhcpRenewRequests, dhcpAcks, dhcpNaks;
uint64_t dhcpLastRenewMs, dhcpLastAckMs, inputAccounted;
unsigned inputHanded, inputStalls;
unsigned apiRequests[2], apiScans, apiAccepted, apiRejected;
unsigned countryGetsOk, countryGetsFailed, countryGetLength;
int apiJoinError;
int runtimeResult;
char startupMessage[144];
char dpRxState[240], dpTxReasons[160], dpRingState[200], dpLinkState[128];
char dpFailDump[640], dpStallDump[640];
unsigned stallRecoveries, bootRetries;
struct WifiPolicySnap {
    bool roamEnabled;
    tb_wifi::RoamState roam;
    tb_wifi::PsState ps;
    tb_wifi::AwdlScaffold awdl;
};
tb_wifi::RoamState gRoam{};
tb_wifi::PsState gPs{};
tb_wifi::AwdlScaffold gAwdl{};
WifiPolicySnap gPolicySnap{};
nw_bss_info gRoamBssTmp{};
tb_wifi::RoamCandidate gRoamCands[16]{};
bool gRoamEnabled = false;
constexpr unsigned kBootMsgCap = 64;
struct BootMessage { unsigned seq; char line[128]; };
BootMessage bootMessages[kBootMsgCap]{};
unsigned bootCount, nextMessage = 1;
#include "PadAth12kCallbacks.inc"

void pLog(int level, const char *line) {
    const bool startup = __atomic_load_n(&runtimeStage, __ATOMIC_RELAXED) < 4 || nw_wifi_stats.stage < 4;
    const bool joinProgress = !strncmp(line, "wifi-net: auto join ", sizeof("wifi-net: auto join ") - 1) ||
        !strncmp(line, "wifi-net: no Ethernet controller", sizeof("wifi-net: no Ethernet controller") - 1);
    const bool runtimeEvent = level <= 4 ||
        !strncmp(line, "wifi-net: join", 14) ||
        !strncmp(line, "wifi-net: link", 14) ||
        !strncmp(line, "wifi-net: leave", 15) ||
        !strncmp(line, "wifi-net: power", 15) ||
        !strncmp(line, "wifi-net: dhcp", 14) ||
        !strncmp(line, "wifi-net: switching", 19) ||
        !strncmp(line, "wifi-net: ignore", 16) ||
        !strncmp(line, "wifi-net: disconnect", 20) ||
        !strncmp(line, "wifi-net: explicit", 18) ||
        !strncmp(line, "wifi-net: transmit", 18) ||
        !strncmp(line, "wifi: radio", 11) ||
        !strncmp(line, "wifi: rx", 8) ||
        !strncmp(line, "wifi: fw", 8);
    if (level <= 6 && (startup || joinProgress)) {
        __atomic_add_fetch(&logGeneration, 1u, __ATOMIC_ACQ_REL);
        strlcpy(startupMessage, line, sizeof(startupMessage));
        __atomic_add_fetch(&logGeneration, 1u, __ATOMIC_RELEASE);
    }
    if (runtimeEvent || (startup && (joinProgress || !strncmp(line, "wifi: Data firmware", 19) ||
        !strncmp(line, "chip_id", 7) || !strncmp(line, "qmi ", 4) || !strncmp(line, "firmware", 8)))) {
        const unsigned seq = __atomic_add_fetch(&bootCount, 1u, __ATOMIC_RELAXED);
        auto &record = bootMessages[(seq - 1) % kBootMsgCap];
        __atomic_store_n(&record.seq, 0u, __ATOMIC_RELEASE);
        strlcpy(record.line, line, sizeof(record.line));
        if (char *end = strchr(record.line, '\n')) *end = 0;
        __atomic_store_n(&record.seq, seq, __ATOMIC_RELEASE);
    }
}
void setStage(unsigned stage) { __atomic_store_n(&runtimeStage, stage, __ATOMIC_RELEASE); }

void snapshotDpState() {
    char rx[sizeof(dpRxState)]{};
    char tx[sizeof(dpTxReasons)]{};
    char ring[sizeof(dpRingState)]{};
    char link[sizeof(dpLinkState)]{};
    nwk_nw_wifi_rx_state(rx, sizeof(rx));
    nw_wifi_tx_reasons(tx, sizeof(tx));
    nwk_nw_wifi_ring_state(ring, sizeof(ring));
    nw_wifi_link_state(link, sizeof(link));
    __atomic_add_fetch(&dpSnapGen, 1u, __ATOMIC_ACQ_REL);
    memcpy(dpRxState, rx, sizeof(dpRxState));
    memcpy(dpTxReasons, tx, sizeof(dpTxReasons));
    memcpy(dpRingState, ring, sizeof(dpRingState));
    memcpy(dpLinkState, link, sizeof(dpLinkState));
    gPolicySnap.roamEnabled = gRoamEnabled;
    gPolicySnap.roam = gRoam;
    gPolicySnap.ps = gPs;
    gPolicySnap.awdl = gAwdl;
    __atomic_add_fetch(&dpSnapGen, 1u, __ATOMIC_RELEASE);
}

unsigned waitForRadio(unsigned maxMs) {
    const unsigned ms = nw_wifi_wait_ms(maxMs);
    if (!ms || __atomic_exchange_n(&wakePending, 0u, __ATOMIC_ACQUIRE)) return 0;
    if (assert_wait_timeout(event_t(&wakePending), THREAD_UNINT, ms, NSEC_PER_MSEC) != THREAD_WAITING) return 0;
    if (__atomic_exchange_n(&wakePending, 0u, __ATOMIC_ACQUIRE)) {
        clear_wait(current_thread(), THREAD_AWAKENED);
        return 0;
    }
    return thread_block(THREAD_CONTINUE_NULL) == THREAD_TIMED_OUT ? ms : 0;
}

void msiWait(unsigned ms) { (void)waitForRadio(ms); }

void msiIrq(void *) {
    if (!gMsiDbi) {
        if (armcpu_spi_mask) armcpu_spi_mask(32u + kMsiSpi, true);
        return;
    }
    const uint32_t status = gMsiDbi[kMsiStatus0 / 4];
    if (status == 0xffffffffu) {
        if (armcpu_spi_mask) armcpu_spi_mask(32u + kMsiSpi, true);
        gMsiAttached = false;
        gMsiStorm = true;
        sheng_wifi_wake();
        return;
    }
    if (status) {
        gMsiDbi[kMsiStatus0 / 4] = status;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    __atomic_add_fetch(&gMsiCount, 1u, __ATOMIC_RELEASE);
    __atomic_fetch_or(&gMsiBits, status, __ATOMIC_RELAXED);
    if (status) __atomic_fetch_or(&gMsiPending, status, __ATOMIC_RELEASE);
    static uint32_t empty;
    empty = status ? 0u : empty + 1u;
    if (empty > 100000u) {
        gMsiDbi[kMsiEnable0 / 4] = 0u;
        __asm__ volatile("dsb sy" ::: "memory");
        if (armcpu_spi_mask) armcpu_spi_mask(32u + kMsiSpi, true);
        gMsiAttached = false;
        gMsiStorm = true;
    }
    sheng_wifi_wake();
}

void msiProgramAndAttach() {
    uint32_t enableMsi = 1u;
    PE_parse_boot_argn("wifi-msi", &enableMsi, sizeof(enableMsi));
    if (!enableMsi || !gMsiDbi || gMsiStorm) return;
    gMsiDbi[kMsiAddrLo / 4] = static_cast<uint32_t>(gArena.iova);
    gMsiDbi[kMsiAddrHi / 4] = static_cast<uint32_t>(gArena.iova >> 32);
    gMsiDbi[kMsiMask0 / 4] = 0u;
    gMsiDbi[kMsiEnable0 / 4] = 0xffffffffu;
    __asm__ volatile("dsb sy" ::: "memory");
    if (!gMsiLineAttached) {
        if (!armcpu_spi_attach) {
            gMsiAttachRc = -78;
            return;
        }
        gMsiAttachRc = armcpu_spi_attach(32u + kMsiSpi, false, msiIrq, nullptr, nullptr, nullptr);
        gMsiLineAttached = (gMsiAttachRc == 0);
    }
}

void maybeActivateMsiMode() {
    if (!gMsiAttached && gMsiLineAttached && !gMsiStorm &&
        __atomic_load_n(&gMsiCount, __ATOMIC_ACQUIRE) >= 4u) {
        gMsiAttached = true;
        nw_wifi_irq_mode(1);
        native_wifi_logf(6, "wifi: DWC iMSI SPI %u active (count=%u bits=0x%x)",
                         kMsiSpi, __atomic_load_n(&gMsiCount, __ATOMIC_RELAXED),
                         __atomic_load_n(&gMsiBits, __ATOMIC_RELAXED));
    }
}
} // namespace

extern "C" void sheng_wifi_awdl_radio_power(int) {}
extern "C" void opd2404_wifi_dhcp(bool out, unsigned type, bool hasAddress) {
    if (out && type == 3) {
        __atomic_add_fetch(&dhcpRequests, 1u, __ATOMIC_RELAXED);
        if (hasAddress) {
            __atomic_store_n(&dhcpLastRenewMs, pNow(), __ATOMIC_RELAXED);
            __atomic_add_fetch(&dhcpRenewRequests, 1u, __ATOMIC_RELAXED);
        }
    } else if (!out && (type == 5 || type == 6)) {
        if (type == 5) __atomic_store_n(&dhcpLastAckMs, pNow(), __ATOMIC_RELAXED);
        __atomic_add_fetch(type == 5 ? &dhcpAcks : &dhcpNaks, 1u, __ATOMIC_RELAXED);
    }
}
extern "C" void opd2404_wifi_input_progress(unsigned handed, uint64_t accounted, bool beginStall) {
    __atomic_store_n(&inputHanded, handed, __ATOMIC_RELAXED);
    __atomic_store_n(&inputAccounted, accounted, __ATOMIC_RELAXED);
    if (beginStall) __atomic_add_fetch(&inputStalls, 1u, __ATOMIC_RELAXED);
}
extern "C" void native_wifi_logf(int level, const char *fmt, ...) {
    char line[160];
    va_list args; va_start(args, fmt); vsnprintf(line, sizeof(line), fmt, args); va_end(args);
    pLog(level, line);
}
extern "C" void sheng_wifi_wake(void) {
    if (!__atomic_exchange_n(&wakePending, 1u, __ATOMIC_RELEASE)) {
        __atomic_add_fetch(&wakeSignals, 1u, __ATOMIC_RELAXED);
        thread_wakeup(event_t(&wakePending));
    }
}
extern "C" void opd2404_wifi_country_get(unsigned length, int error) {
    __atomic_store_n(&countryGetLength, length, __ATOMIC_RELAXED);
    __atomic_add_fetch(error ? &countryGetsFailed : &countryGetsOk, 1u, __ATOMIC_RELAXED);
}
extern "C" void opd2404_wifi_request_observed(bool userClient, bool scan, bool join, int error) {
    __atomic_add_fetch(&apiRequests[userClient ? 1 : 0], 1u, __ATOMIC_RELAXED);
    if (scan) __atomic_add_fetch(&apiScans, 1u, __ATOMIC_RELAXED);
    if (join) {
        __atomic_store_n(&apiJoinError, error, __ATOMIC_RELAXED);
        __atomic_add_fetch(error ? &apiRejected : &apiAccepted, 1u, __ATOMIC_RELAXED);
    }
}
extern "C" int sheng_wifi_file(const char *name, const uint8_t **data, size_t *size) {
    return pFwGet(name, data, size);
}
extern "C" int opd2404_wifi_is_up(void) {
    if (__atomic_load_n(&runtimeStage, __ATOMIC_ACQUIRE) < 4) return 0;
    nw_wifi_status station{};
    nw_wifi_status_get(&station);
    return station.state == NW_STA_UP ? 1 : 0;
}

__attribute__((noinline))
static unsigned formatWifiRoamReport(char *out, size_t cap) {
    if (!out || cap < 64u) return 0u;
    WifiPolicySnap polSnap{};
    unsigned dpBefore = __atomic_load_n(&dpSnapGen, __ATOMIC_ACQUIRE);
    if (!(dpBefore & 1)) {
        polSnap = gPolicySnap;
    }
    if (dpBefore != __atomic_load_n(&dpSnapGen, __ATOMIC_ACQUIRE)) {
        memset(&polSnap, 0, sizeof(polSnap));
    }
    const int rn = snprintf(out, cap,
        "TB321FU ath12k roam: en=%u rssi=%d trig=%u cands=%u best=(%u:%d@%uMHz) ps=(en=%u in=%u ent=%u ex=%u) awdl=(probed=%u dbs=%u recv=%u ch=%u)\n",
        polSnap.roamEnabled ? 1u : 0u, polSnap.roam.lastRssiDbm, polSnap.roam.scansTriggered,
        polSnap.roam.candidatesFound, polSnap.roam.hasBestCand ? 1u : 0u,
        polSnap.roam.bestCandRssiDbm, polSnap.roam.bestCandFreqMhz,
        polSnap.ps.enabled ? 1u : 0u, polSnap.ps.inPowerSave ? 1u : 0u,
        polSnap.ps.entries, polSnap.ps.exits,
        polSnap.awdl.probed ? 1u : 0u, polSnap.awdl.dbsSupported ? 1u : 0u,
        static_cast<unsigned>(polSnap.awdl.recvMode), polSnap.awdl.socialChan5g);
    return (rn > 0 && static_cast<size_t>(rn) < cap) ? static_cast<unsigned>(rn) : 0u;
}

static unsigned formatWifiReport(char *text, size_t room, bool consumeLogs, unsigned maxRecentLogs) {
    const unsigned stage = __atomic_load_n(&runtimeStage, __ATOMIC_ACQUIRE);
    if (!stage) return 0;
    char message[sizeof(startupMessage)]{};
    unsigned before = __atomic_load_n(&logGeneration, __ATOMIC_ACQUIRE);
    if (!(before & 1)) memcpy(message, startupMessage, sizeof(message));
    if (before != __atomic_load_n(&logGeneration, __ATOMIC_ACQUIRE)) message[0] = 0;
    char rx[sizeof(dpRxState)]{}, tx[sizeof(dpTxReasons)]{}, ring[sizeof(dpRingState)]{}, link[sizeof(dpLinkState)]{};
    char failDump[sizeof(dpFailDump)]{}, stallDump[sizeof(dpStallDump)]{};
    unsigned dpBefore = __atomic_load_n(&dpSnapGen, __ATOMIC_ACQUIRE);
    if (!(dpBefore & 1)) {
        memcpy(rx, dpRxState, sizeof(rx));
        memcpy(tx, dpTxReasons, sizeof(tx));
        memcpy(ring, dpRingState, sizeof(ring));
        memcpy(link, dpLinkState, sizeof(link));
        memcpy(failDump, dpFailDump, sizeof(failDump));
        memcpy(stallDump, dpStallDump, sizeof(stallDump));
    }
    if (dpBefore != __atomic_load_n(&dpSnapGen, __ATOMIC_ACQUIRE)) {
        rx[0] = tx[0] = ring[0] = link[0] = failDump[0] = stallDump[0] = 0;
    }
    nw_wifi_status station{};
    nw_control_stats control{};
    if (stage >= 4) nw_wifi_status_get(&station);
    if (stage >= 4) nw_wifi_control_stats_get(&control);
    uint32_t fault[10]{}, ee = 0, bhi = 0;
    if (stage >= 3) {
        tb321fu_wifi_extra_fault(fault);
        ee = bootRegs[(bhiOffset + 0x28) / 4];
        bhi = bootRegs[(bhiOffset + 0x2c) / 4];
    }
    const int n = snprintf(text, room,
        "TB321FU ath12k: stage=%u start=%d driver=%u err=%d scans=%u bss=%u frames=%u station=%u dma_kib=%u fail=%u ee=%x bhi=%x gfsr=%x fsr=%x far=%x:%08x control=%llu:%llu ops=(%llu/%llu/%u/%u) result=%d freq=%u"
        " ioctl=%u userclient=%u api_scans=%u assoc_ok=%u assoc_err=%u dhcp=%u/%u msi=(att=%u mode=%u cnt=%u rc=%d)\n"
        "TB321FU ath12k dp: rx=[%s] tx=[%s] ring=[%s] link=[%s] startup=[%s]\n",
        stage, runtimeResult, nw_wifi_stats.stage, nw_wifi_stats.last_err,
        nw_wifi_stats.scans, nw_wifi_stats.bss_seen, nw_wifi_stats.frames, station.state,
        unsigned(gArena.peak / 1024), gArena.failures, ee, bhi, fault[0], fault[2], fault[4], fault[3],
        (unsigned long long)control.connections, (unsigned long long)control.active_session,
        (unsigned long long)control.accepted, (unsigned long long)control.dispatched,
        control.last_operation, control.last_status, station.result, station.freq_mhz,
        __atomic_load_n(&apiRequests[0], __ATOMIC_RELAXED), __atomic_load_n(&apiRequests[1], __ATOMIC_RELAXED),
        __atomic_load_n(&apiScans, __ATOMIC_RELAXED), __atomic_load_n(&apiAccepted, __ATOMIC_RELAXED),
        __atomic_load_n(&apiRejected, __ATOMIC_RELAXED),
        __atomic_load_n(&dhcpRequests, __ATOMIC_RELAXED), __atomic_load_n(&dhcpAcks, __ATOMIC_RELAXED),
        gMsiLineAttached ? 1u : 0u, gMsiAttached ? 1u : 0u,
        __atomic_load_n(&gMsiCount, __ATOMIC_RELAXED), gMsiAttachRc,
        rx, tx, ring, link, message);
    if (n <= 0 || size_t(n) >= room) return 0;
    unsigned used = static_cast<unsigned>(n);
    used += formatWifiRoamReport(text + used, room - used);
    const unsigned count = __atomic_load_n(&bootCount, __ATOMIC_ACQUIRE);
    if (!consumeLogs && count && maxRecentLogs) {
        unsigned start = count > maxRecentLogs ? count - maxRecentLogs + 1 : 1;
        if (count >= kBootMsgCap && start <= count - kBootMsgCap) start = count - (kBootMsgCap - 1);
        for (unsigned seq = start; seq <= count; ++seq) {
            const auto &record = bootMessages[(seq - 1) % kBootMsgCap];
            if (__atomic_load_n(&record.seq, __ATOMIC_ACQUIRE) != seq) continue;
            char copy[sizeof(record.line)]; memcpy(copy, record.line, sizeof(copy)); copy[sizeof(copy) - 1] = 0;
            if (__atomic_load_n(&record.seq, __ATOMIC_ACQUIRE) != seq) continue;
            const int bytes = snprintf(text + used, room - used, "TB321FU wifi log %u: %s\n", seq, copy);
            if (bytes <= 0 || size_t(bytes) >= room - used) break;
            used += static_cast<unsigned>(bytes);
        }
    }
    return used;
}

extern "C" unsigned opd2404_wifi_report(char *text, size_t room) {
    return formatWifiReport(text, room, false, 8);
}
extern "C" unsigned opd2404_wifi_sysctl_report(char *text, size_t room) {
    return formatWifiReport(text, room, false, 12);
}

extern "C" void opd2404_wifi_start(void) {
    setStage(1);
    auto map = [](uint32_t address, unsigned bytes) -> IOMemoryMap * {
        auto *region = IODeviceMemory::withRange(address, bytes);
        auto *mapping = region ? region->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(region); return mapping;
    };
    OSSharedPtr<IOMemoryMap> dbi(map(kPcie0DbiBase, 0x1000), OSNoRetain);
    OSSharedPtr<IOMemoryMap> config(map(0x60100000, 0x1000), OSNoRetain);
    OSSharedPtr<IOMemoryMap> bar(map(0x60400000, 0x200000), OSNoRetain);
    if (!config || !bar) {
        IOLog("[TB321FU-WIFI] failed to map PCIe config/BAR0\n");
        return;
    }
    if (dbi) {
        gMsiDbi = reinterpret_cast<volatile uint32_t *>(dbi->getVirtualAddress());
        (void)dbi.detach();
    }
    gCfg = reinterpret_cast<volatile uint32_t *>(config->getVirtualAddress());
    auto *registers = reinterpret_cast<volatile uint32_t *>(bar->getVirtualAddress());
    void *barVa = reinterpret_cast<void *>(bar->getVirtualAddress());
    (void)bar.detach();
    bootRegs = registers;
    publishMac();
    const uint8_t *image = nullptr; size_t bytes = 0;
    setStage(2);
    for (unsigned attempts = 0; attempts < 180 && pFwGet("amss.bin", &image, &bytes); ++attempts) IOSleep(500);
    if (!image || !bytes) {
        IOLog("[TB321FU-WIFI] amss.bin firmware unavailable\n");
        return;
    }
    static const lx_platform platform = {pNow, pSleep, pPoll, pLog, pHalt, hAlloc, hFree, pDmaAlloc,
        pDmaFree, pDmaMap, pDmaSync, pFwGet, pNowNs, pBootNs, pBusyDelayUs, _disable_preemption, _enable_preemption};
    static nw_board board{};
    board.bar = barVa;
    board.bar_len = 0x200000; board.device_id = 0x1107; board.irq_base = 1000;
    board.cfg_read = pCfgRead; board.cfg_write = pCfgWrite; board.msi_target = pMsiTarget;
    nw_wifi_set_platform(&platform);
    runtimeResult = controlStart();
    if (runtimeResult) {
        native_wifi_logf(3, "wifi: control endpoint registration failed: %d", runtimeResult);
        return;
    }
    constexpr unsigned kMaxBootAttempts = 3;
    constexpr uint64_t kBootTimeoutMs = 25000;
    bool published = false;
    for (unsigned attempt = 1; attempt <= kMaxBootAttempts && !published; ++attempt) {
        if (attempt > 1) {
            __atomic_add_fetch(&bootRetries, 1u, __ATOMIC_RELAXED);
            setStage(2);
            gCfg[1] = (gCfg[1] & 0xffff) & ~4u;
            __asm__ volatile("dsb sy" ::: "memory");
            if (!opd2404_wifi_retrain_pci || !opd2404_wifi_retrain_pci()) continue;
        }
        if (!arenaInit() || gCfg[0] != 0x110717cb || (gCfg[4] & ~15u) != 0x60400000 ||
            (gCfg[1] & 6) != 2 || !findCaps()) continue;
        bhiOffset = registers[0x28 / 4];
        if (!bhiOffset || (bhiOffset & 3) || bhiOffset > 0x200000 - 0x40) continue;
        gCfg[1] = (gCfg[1] & 0xffff) | 6;
        __asm__ volatile("dsb sy" ::: "memory");
        if ((gCfg[1] & 6) != 6) continue;
        board.msi_cap = gMsiCap;
        gMsiAttached = false;
        nw_wifi_stats.stage = 0;
        nw_wifi_stats.last_err = 0;
        setStage(3);
        runtimeResult = nw_wifi_start(&platform, &board);
        if (runtimeResult) {
            gCfg[1] = (gCfg[1] & 0xffff) & ~4u;
            __asm__ volatile("dsb sy" ::: "memory");
            continue;
        }
        setStage(4);
        nw_wifi_irq_mode(0);
        const uint64_t bootStartMs = pNow();
        while (!published) {
            const int busy = nw_wifi_step();
            if (nw_wifi_stats.stage >= 4) {
                nw_wifi_status st{}; nw_wifi_status_get(&st);
                sheng_wifi_net_start(st.mac);
                nw_wifi_scan(nullptr, 0);
                published = true;
                printf("[TB321FU-WIFI] published on attempt %u (%llu ms) mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
                       attempt, (unsigned long long)(pNow() - bootStartMs),
                       st.mac[0], st.mac[1], st.mac[2], st.mac[3], st.mac[4], st.mac[5]);
                break;
            }
            const uint64_t elapsed = pNow() - bootStartMs;
            const uint32_t curEe = bootRegs[(bhiOffset + 0x28) / 4];
            const bool fwDead = elapsed >= 5000 && (curEe == 4 || curEe >= 8);
            if (elapsed >= kBootTimeoutMs || fwDead) {
                nw_wifi_stop();
                gCfg[1] = (gCfg[1] & 0xffff) & ~4u;
                __asm__ volatile("dsb sy" ::: "memory");
                break;
            }
            if (busy) thread_yield_to_preemption();
            else {
                __atomic_add_fetch(&activePolls, 1u, __ATOMIC_RELAXED);
                waitForRadio(1);
            }
        }
    }
    if (!published) {
        printf("[TB321FU-WIFI] failed to publish after %u attempts (stage=%u driver=%u err=%d)\n",
               kMaxBootAttempts, __atomic_load_n(&runtimeStage, __ATOMIC_ACQUIRE),
               nw_wifi_stats.stage, nw_wifi_stats.last_err);
        return;
    }

    uint64_t quietSince = 0, nextDpSnap = 0;
    uint32_t quietState = UINT32_MAX;
    unsigned lastWake = 0;
    uint32_t lastFrames = nw_wifi_stats.frames;
    bool activitySinceSnap = false;
    unsigned roamOpt = 0u, psOpt = 0u, awdlOpt = 0u;
    PE_parse_boot_argn("wifi-roam", &roamOpt, sizeof(roamOpt));
    PE_parse_boot_argn("wifi-ps", &psOpt, sizeof(psOpt));
    PE_parse_boot_argn("awdl", &awdlOpt, sizeof(awdlOpt));
    gRoamEnabled = (roamOpt != 0u);
    tb_wifi::roamInit(gRoam);
    tb_wifi::psInit(gPs, psOpt != 0u);
    if (awdlOpt) {
        nw_wifi_status stInit{};
        nw_wifi_status_get(&stInit);
        // Passive receive-off capability scaffold only (WCN7850 20070c18 DBS = false unless proven).
        tb_wifi::awdlInitPassive(gAwdl, stInit.mac, "CN", false);
    }
    snapshotDpState();
    msiProgramAndAttach();
    for (;;) {
        maybeActivateMsiMode();
        const int busy = nw_wifi_step();
        if (busy || nw_wifi_stats.frames != lastFrames) {
            activitySinceSnap = true;
            lastFrames = nw_wifi_stats.frames;
        }
        const uint64_t nowSnap = pNow();
        if (nowSnap >= nextDpSnap) {
            nextDpSnap = nowSnap + 500;
            nw_wifi_status rs{};
            nw_wifi_status_get(&rs);
            const bool linkedNow = (rs.state == NW_STA_UP);
            const bool dispAsleep = (&tb321fu_display_is_asleep) ? tb321fu_display_is_asleep() : false;
            (void)tb_wifi::psStep(gPs, linkedNow, activitySinceSnap, dispAsleep, nowSnap);
            const bool wasBusy = activitySinceSnap;
            activitySinceSnap = false;
            if (gRoamEnabled) {
                if (!linkedNow) {
                    (void)tb_wifi::roamOnRssiSample(gRoam, false, 0, nowSnap);
                } else {
                    const size_t ssidLen = rs.ssid_len <= sizeof(rs.ssid) ? rs.ssid_len : sizeof(rs.ssid);
                    if (!dispAsleep && !wasBusy &&
                        tb_wifi::roamOnRssiSample(gRoam, true, rs.signal_dbm, nowSnap) && ssidLen > 0u) {
                        // Channel-scoped 5 GHz roam probe (avoids 16 s all-band off-channel stall).
                        static const uint32_t kRoamFreqs5g[] = { 5180u, 5200u, 5220u, 5240u, 5745u, 5765u, 5785u, 5805u, 5825u };
                        (void)nw_wifi_scan_frequencies(rs.ssid, ssidLen, kRoamFreqs5g,
                                                       sizeof(kRoamFreqs5g) / sizeof(kRoamFreqs5g[0]));
                    }
                    if (rs.signal_dbm < tb_wifi::kRoamTriggerDbm && ssidLen > 0u) {
                        const int bssCnt = nw_wifi_bss_count();
                        size_t candN = 0u;
                        for (int bi = 0; bi < bssCnt && candN < 16u; ++bi) {
                            if (nw_wifi_bss_get(bi, &gRoamBssTmp) != 0) continue;
                            if (gRoamBssTmp.ssid_len != ssidLen ||
                                memcmp(gRoamBssTmp.ssid, rs.ssid, ssidLen) != 0 ||
                                memcmp(gRoamBssTmp.bssid, rs.bssid, 6u) == 0) {
                                continue;
                            }
                            tb_wifi::RoamCandidate &c = gRoamCands[candN++];
                            memcpy(c.bssid, gRoamBssTmp.bssid, 6u);
                            c.freqMhz = gRoamBssTmp.freq_mhz;
                            c.rssiDbm = gRoamBssTmp.signal_dbm;
                            c.ageMs = gRoamBssTmp.age_ms;
                            c.ssidMatch = true;
                        }
                        if (candN > 0u) {
                            (void)tb_wifi::roamSelectBest(gRoam, rs.bssid, rs.freq_mhz, rs.signal_dbm, gRoamCands, candN);
                        }
                    }
                }
            }
            snapshotDpState();
        }
        if (busy) {
            quietSince = 0;
            thread_yield_to_preemption();
        } else {
            nw_wifi_status station{};
            nw_wifi_status_get(&station);
            const bool idle = (station.state == NW_STA_IDLE || station.state == NW_STA_OFF);
            const bool linked = (station.state == NW_STA_UP);
            unsigned maxMs = gMsiAttached ? 250u : (idle ? 4u : 1u);
            if (!gMsiAttached && (linked || idle)) {
                const unsigned wake = __atomic_load_n(&wakeSignals, __ATOMIC_RELAXED);
                const uint64_t now = pNow();
                if (!quietSince || wake != lastWake || quietState != station.state) quietSince = now;
                lastWake = wake;
                quietState = station.state;
                if (idle && now - quietSince >= 128) maxMs = 16;
                if (linked && now - quietSince >= 32) maxMs = 4;
            } else {
                quietSince = 0;
            }
            __atomic_add_fetch(idle ? &idlePolls : &activePolls, 1u, __ATOMIC_RELAXED);
            (void)waitForRadio(maxMs);
        }
    }
}
