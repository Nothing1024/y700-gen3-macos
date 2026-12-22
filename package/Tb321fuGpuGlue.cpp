// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU SM8650 Adreno 750v2 (0x43051401) GPU bring-up glue & ArmCpu owned-SPI adapters.
#include <IOKit/IOLib.h>
#if defined(TB321FU_FENCE_STATUS) && TB321FU_FENCE_STATUS==1
#include "Tb321fuFenceStatus.h"
#endif
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <stdint.h>
#include "QcomScm.h"
#include "Tb321fuGpuTrace.inc"
#if defined(TB321FU_GPU_WAKE_TEST)
#include "Tb321fuGpuWake.h"
extern "C" bool nt01_hwsched_fences(uint32_t *,uint32_t *);
extern "C" volatile uint64_t native_legacy_e1_stats[16];
static tb_gpu::Wake wakeTest;
#endif

struct processor;
extern "C" int cpu_number(void);
extern "C" struct processor *cpu_to_processor(int cpu);
extern "C" struct processor *thread_bind(struct processor *processor);

extern "C" {
extern volatile uint32_t armcpu_gic_ready;
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                           uint32_t *readback, uint64_t *router);
IOReturn armcpu_spi_mask(uint32_t intid, bool masked);
uint64_t armcpu_spi_count(uint32_t intid);
void tb321fu_ramoops_flush(void);

// GMU / RPMh bring-up entry points from qvanise/kernel/gmu
void nt01_active_and_levels(uint32_t *active, uint32_t *levels);
void nt01_rpmh_attach_irq(const uint32_t *status, volatile uint32_t *r);
void nt01_arm_gpu_trace(volatile uint32_t *record);
void nt01_arm_cold_cx(uint32_t tag, const uint32_t *active, volatile uint32_t *record);
void nt01_gpu_cx_test(uint32_t tag, uint32_t *claims);
unsigned nt01_seq_readback(uint32_t *out, unsigned words);
bool nt01_get_core_trace(uint32_t *out, unsigned words);
unsigned nt01_gmu_route_snapshot(uint32_t *out, unsigned words);
void nt01_gmu_arc_report(unsigned stage);
void nt01_gmu_bcm_parameters(uint32_t *out);
void nt01_bcm_boot_votes(uint32_t *out);
void nt01_hfi_cnoc(uint32_t *out);
unsigned nt01_get_gfx_cb_evidence(uint32_t *out, unsigned capacity);
unsigned nt01_get_gfx_owner_evidence(uint32_t *out, unsigned capacity);
uint32_t native_adreno_publish_stats(uint32_t *closed);
bool native_adreno_fences(uint32_t *submitted, uint32_t *retired);
}

// ---------------------------------------------------------------------------
// ArmCpu owned-SPI adapters expected by qvanise RPMh / GMU IRQ bridges
// ---------------------------------------------------------------------------
namespace {
constexpr unsigned kMaxOwnedSpis = 16;
struct OwnedSpi {
    uint32_t intid;
    void *owner;
};
OwnedSpi gOwnedSpis[kMaxOwnedSpis]{};
volatile uint32_t gOwnedSpiCount = 0;

int findOwnedSpi(uint32_t intid) {
    const uint32_t n = __atomic_load_n(&gOwnedSpiCount, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < n && i < kMaxOwnedSpis; ++i) {
        if (gOwnedSpis[i].intid == intid) return static_cast<int>(i);
    }
    return -1;
}
}  // namespace

extern "C" bool armcpu_spi_observe(uint32_t intid, uint32_t *slots, uint64_t *count) {
    if (slots) *slots = 0;
    if (count) *count = 0;
    if (!__atomic_load_n(&armcpu_gic_ready, __ATOMIC_ACQUIRE)) return false;
    if (slots) *slots = (findOwnedSpi(intid) >= 0) ? 1u : 0u;
    if (count) *count = armcpu_spi_count(intid);
    return true;
}

extern "C" IOReturn armcpu_spi_attach_owned(uint32_t intid, void (*handler)(void *), void *owner, uint32_t *readback) {
    if (!handler || !owner || intid < 32u || intid >= 1020u) return kIOReturnBadArgument;
    if (!__atomic_load_n(&armcpu_gic_ready, __ATOMIC_ACQUIRE)) return kIOReturnNotReady;
    if (findOwnedSpi(intid) >= 0) return kIOReturnExclusiveAccess;
    const uint32_t idx = __atomic_load_n(&gOwnedSpiCount, __ATOMIC_ACQUIRE);
    if (idx >= kMaxOwnedSpis) return kIOReturnNoResources;
    uint32_t rb = 0;
    uint64_t rtr = 0;
    const IOReturn rc = armcpu_spi_attach(intid, false, handler, owner, &rb, &rtr);
    if (rc != kIOReturnSuccess) return rc;
    gOwnedSpis[idx].intid = intid;
    gOwnedSpis[idx].owner = owner;
    __atomic_store_n(&gOwnedSpiCount, idx + 1u, __ATOMIC_RELEASE);
    if (readback) *readback = rb;
    return kIOReturnSuccess;
}

extern "C" IOReturn armcpu_spi_mask_owned(uint32_t intid, void *owner, bool masked) {
    const int idx = findOwnedSpi(intid);
    if (idx < 0) return kIOReturnNotFound;
    if (gOwnedSpis[idx].owner != owner) return kIOReturnNotPrivileged;
    return armcpu_spi_mask(intid, masked);
}

// ---------------------------------------------------------------------------
// Optional non-GPU diagnostic globals referenced by qvanise GMU/Adreno files
// (Mach-O static kernel linker requires definitions even for weak_import syms)
// ---------------------------------------------------------------------------
extern "C" {
#if !defined(XNU_TARGET_OS_OSX)
// macOS 27 builds the real NativeLegacyDisplay backend; these 21H461 link
// placeholders now live in build/native-legacy-display instead.
volatile uint32_t native_legacy_vsync_count = 0;
volatile uint32_t native_legacy_rej_reason = 0;
volatile uint32_t native_legacy_rej_size[2] = {};
volatile uint64_t native_legacy_rej_surface[7] = {};
#endif
volatile int32_t native_adsp_stats[16] = {};
volatile uint32_t tb321fu_gpu_stage = 0;
volatile uint32_t tb321fu_gpu_prereq_mask = 0;
static char gGpuReport[1536] = "(gpu report not ready)";

extern "C" {
extern volatile int native_gpu_addon_files __attribute__((weak_import));
extern volatile int native_gpu_addon_written __attribute__((weak_import));
extern volatile int native_gpu_addon_same __attribute__((weak_import));
extern volatile int native_gpu_addon_failed __attribute__((weak_import));
extern volatile int native_gpu_addon_error __attribute__((weak_import));
extern volatile int native_gpu_addon_stage __attribute__((weak_import));
extern volatile int native_gpu_addon_status __attribute__((weak_import));
struct Tb321fuMetalDiagView {
    uint32_t opens, busy, bad, closes, reports, property_reads, foreign_opens, foreign_type, name_reads,
             calls, last_selector, last_status, ext_entries, ext_selector, ext_status, ext_in, ext_out,
             tunnel_calls, probes, sel_bits[8], mb_maps, mb_calls, marks_total, marks[16],
             chk_macf, chk_res, chk_type, type_pass_lo, type_pass_hi, attach_status,
             inflight, inflight_since_calls, forced_unmaps;
    char opener[3][17];
    char reader[3][17];
    char name_reader[17];
    char starter[3][17];
    char report[64];
    char report2[64];
    uint32_t grants;
};
extern struct Tb321fuMetalDiagView native_adreno_metal_diag;
}

void tb321fu_gpu_dump_report(void) {
    tbGpuTraceReport();
#if defined(TB321FU_GPU_WAKE_TEST)
    const auto w=wakeTest.totals();
    printf("[TB321FU-GPU-WAKE] armed=%u gpu=%u check=%u replaced=%u canceled=%u unknown=%u ignored=%u pending=%u sent=%u irq=%llu timeout=%llu\n",
           w.armed,w.fromGpu,w.fromCheck,w.replaced,w.canceled,w.unknown,w.ignored,w.pending,
           w.delivered,native_legacy_e1_stats[12],native_legacy_e1_stats[13]);
#endif
    uint32_t closed = 0, opened = native_adreno_publish_stats(&closed);
    uint32_t fSub = 0, fRet = 0;
#if defined(TB321FU_FENCE_STATUS) && TB321FU_FENCE_STATUS==1
    const char fenceStatus=tb_fence::read(&fSub,&fRet);
    printf("[TB321FU-FENCE-LAST] state=%c\n",fenceStatus);
#else
    (void)native_adreno_fences(&fSub, &fRet);
#endif
    uint32_t bcmDiag[16] = {}, seq[57] = {};
    nt01_bcm_boot_votes(bcmDiag);
    const unsigned seqn = nt01_seq_readback(seq, 57);
    printf("%s\n", gGpuReport);
    printf("[TB321FU-GPU-LIVE] stage=%u open=%u/%u fence=%u/%u addon=(f=%d w=%d s=%d fl=%d e=%d stg=%d st=%d) "
           "bcm=(%u,%x,%x,%x,%x,%x,e=%u) hs(%u)=(%x,%u,%x,%x,%x,%x)\n",
           tb321fu_gpu_stage, opened, closed, fSub, fRet,
           &native_gpu_addon_files ? native_gpu_addon_files : -9,
           &native_gpu_addon_written ? native_gpu_addon_written : -9,
           &native_gpu_addon_same ? native_gpu_addon_same : -9,
           &native_gpu_addon_failed ? native_gpu_addon_failed : -9,
           &native_gpu_addon_error ? native_gpu_addon_error : -9,
           &native_gpu_addon_stage ? native_gpu_addon_stage : -9,
           &native_gpu_addon_status ? native_gpu_addon_status : -9,
           bcmDiag[1], bcmDiag[4], bcmDiag[5], bcmDiag[6], bcmDiag[7], bcmDiag[8], bcmDiag[14],
           seqn, seq[0], seq[1], seq[9], seq[11], seq[14], seq[15]);
    printf("[TB321FU-METAL] opens=%u grants=%u bad=%u props=%u nameRd=%u(%s) calls=%u last=%u/0x%x "
           "open0=%s start0=%s rpt=\"%.48s\" rpt2=\"%.48s\"\n",
           native_adreno_metal_diag.opens, native_adreno_metal_diag.grants,
           native_adreno_metal_diag.bad, native_adreno_metal_diag.property_reads,
           native_adreno_metal_diag.name_reads, native_adreno_metal_diag.name_reader,
           native_adreno_metal_diag.calls, native_adreno_metal_diag.last_selector,
           native_adreno_metal_diag.last_status, native_adreno_metal_diag.opener[0],
           native_adreno_metal_diag.starter[0], native_adreno_metal_diag.report,
           native_adreno_metal_diag.report2);
    uint32_t gfxCb[40] = {}, gfxOwn[24] = {};
    const unsigned cbn = nt01_get_gfx_cb_evidence(gfxCb, 40);
    const unsigned ownn = nt01_get_gfx_owner_evidence(gfxOwn, 24);
    printf("[TB321FU-GFX] cb(%u)=%x/%u cr0=%x id=%x/%x/%x gfsr=%x m=%x/%x/%x/%x irq=%u/%u/%u | "
           "own(%u)=%x/%u act=%x prg=%x/%u att=%x/%u st=%x/%x/%x/%x sc=%x/%u/%u/%x\n",
           cbn, gfxCb[0], gfxCb[1], gfxCb[2], gfxCb[3], gfxCb[4], gfxCb[5], gfxCb[6],
           gfxCb[7], gfxCb[8], gfxCb[9], gfxCb[10], gfxCb[20], gfxCb[21], gfxCb[22],
           ownn, gfxOwn[0], gfxOwn[1], gfxOwn[3], gfxOwn[4], gfxOwn[5], gfxOwn[6], gfxOwn[7],
           gfxOwn[8], gfxOwn[9], gfxOwn[10], gfxOwn[14],
           gfxOwn[15], gfxOwn[16], gfxOwn[17], gfxOwn[19]);
}

#if !defined(XNU_TARGET_OS_OSX)
unsigned native_legacy_prepare_report(char *out, unsigned cap) {
    if (out && cap) out[0] = '\0';
    return 0;
}
#endif
__attribute__((weak)) void native_legacy_dpu_irq_stats(uint32_t out[8]) {
    if (out) memset(out, 0, 8u * sizeof(uint32_t));
}

volatile uint32_t native_gpu_dcvs[15] = {};

void native_adreno_submit_rejected(uint32_t stage, uint32_t index, uint32_t status,
                                   uint64_t handle, uint64_t iova, uint64_t bytes,
                                   uint64_t mapped_iova, uint64_t mapped_bytes, uint64_t detail) {
    printf("[TB321FU-GPU] submit_rejected stg=%u idx=%u st=0x%x h=%llu iova=0x%llx len=%llu map=0x%llx/%llu det=0x%llx\n",
           stage, index, status, (unsigned long long)handle, (unsigned long long)iova,
           (unsigned long long)bytes, (unsigned long long)mapped_iova,
           (unsigned long long)mapped_bytes, (unsigned long long)detail);
}

#if !defined(XNU_TARGET_OS_OSX)
unsigned int native_pmap_user_mappings(ppnum_t, void **, uint64_t *, char *) { return 0; }

kern_return_t iokit_physical_descriptor_close_notify(void *, void (*)(void *), void *) {
    return KERN_NOT_SUPPORTED;
}

OSObject *native_legacy_default_surface_create(OSObject *, uint32_t, uint32_t) { return nullptr; }
#endif

void nt01_time_attach(volatile uint32_t *, unsigned) {}

int boot_log_export_put(uint32_t, uint32_t, uint32_t, const void *, uint32_t) { return -1; }

void nt01_cpufreq_log(const char *) {}
}  // extern "C"

// ---------------------------------------------------------------------------
// Real Qualcomm SIP SMC bridge (nt01_scm_call) for ZAP shader & CP SMMU aperture
// ---------------------------------------------------------------------------
namespace {
volatile uint32_t gScmTicketNext = 0;
volatile uint32_t gScmTicketOwner = 0;

struct ScmExecGuard {
    bool bound = false;
    struct processor *prev_bind = nullptr;

    ScmExecGuard() {
        const uint32_t my = __atomic_fetch_add(&gScmTicketNext, 1u, __ATOMIC_ACQUIRE);
        while (__atomic_load_n(&gScmTicketOwner, __ATOMIC_ACQUIRE) != my) {
            IODelay(50);
        }
        struct processor *cpu0 = cpu_to_processor(0);
        if (cpu0) {
            prev_bind = thread_bind(cpu0);
            bound = true;
            for (unsigned t = 0; t < 5 && cpu_number() != 0; ++t) {
                IOSleep(1);
            }
        }
    }

    ~ScmExecGuard() {
        if (bound) thread_bind(prev_bind);
        __atomic_fetch_add(&gScmTicketOwner, 1u, __ATOMIC_RELEASE);
    }
};

void tb321fu_kernel_smc(void *, QcomScmRegs *regs) {
    register uint64_t x0 __asm__("x0") = regs->x0;
    register uint64_t x1 __asm__("x1") = regs->x1;
    register uint64_t x2 __asm__("x2") = regs->x2;
    register uint64_t x3 __asm__("x3") = regs->x3;
    register uint64_t x4 __asm__("x4") = regs->x4;
    register uint64_t x5 __asm__("x5") = regs->x5;
    register uint64_t x6 __asm__("x6") = regs->x6;
    register uint64_t x7 __asm__("x7") = regs->x7;
    __asm__ volatile("smc #0"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                     :: "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "cc", "memory");
    regs->x0 = x0; regs->x1 = x1; regs->x2 = x2; regs->x3 = x3;
    regs->x4 = x4; regs->x5 = x5; regs->x6 = x6; regs->x7 = x7;
}

void tb321fu_scm_sleep_ms(void *, uint32_t ms) { IOSleep(ms ? ms : 1u); }
}  // namespace

extern "C" void nt01_scm_call(uint64_t fn, uint64_t arginfo,
                              uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                              uint32_t max_busy, uint32_t busy_sleep_ms,
                              QcomScmCallResult *out) {
    QcomScmCallResult total = {};
    total.x0 = -1;
    const uint64_t began = mach_absolute_time();
    const uint32_t busy_limit = max_busy ? max_busy : 1u;
    int32_t first_cpu = -1;

    for (uint32_t busy = 0; busy < busy_limit; ++busy) {
        QcomScmCallResult attempt = {};
        {
            ScmExecGuard guard;
            attempt.cpu_start = static_cast<int32_t>(cpu_number());
            if (first_cpu < 0) first_cpu = attempt.cpu_start;
            qcom_scm_execute_smc(fn, arginfo, a0, a1, a2, a3,
                                 1u, 0u, tb321fu_kernel_smc, tb321fu_scm_sleep_ms, nullptr, &attempt);
            attempt.cpu_end = static_cast<int32_t>(cpu_number());
        }
        total.resumes += attempt.resumes;
        total.waitq_sleeps += attempt.waitq_sleeps;
        total.waitq_polls += attempt.waitq_polls;
        total.x0 = attempt.x0;
        total.x1 = attempt.x1;
        total.x2 = attempt.x2;
        total.x3 = attempt.x3;
        total.x6 = attempt.x6;
        total.cpu_start = first_cpu;
        total.cpu_end = attempt.cpu_end;

        if ((attempt.x0 != QCOM_SCM_V2_EBUSY && attempt.x0 != QCOM_SCM_V2_EBUSY_ALT) ||
            (busy + 1u >= busy_limit)) {
            total.busy_retries = busy;
            break;
        }
        IOSleep(busy_sleep_ms ? busy_sleep_ms : 1u);
    }

    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
    total.elapsed_ms = static_cast<uint32_t>(ns / 1000000ULL);
    if (out) *out = total;

    if (total.x0 != 0) {
        printf("NT01_SCM_FAIL fn=0x%llx x0=%lld x1=0x%llx x2=0x%llx x6=0x%llx res=%u wq=%u/%u busy=%u cpu=%d->%d ms=%u\n",
               (unsigned long long)fn, (long long)total.x0, (unsigned long long)total.x1,
               (unsigned long long)total.x2, (unsigned long long)total.x6,
               total.resumes, total.waitq_sleeps, total.waitq_polls, total.busy_retries,
               total.cpu_start, total.cpu_end, total.elapsed_ms);
    }
}

extern "C" bool native_adreno_fences_detail(uint32_t *submitted, uint32_t *retired, uint32_t detail[3]);

namespace {
#if !defined(TB321FU_GPU_WAKE_TEST)
void (*gDisplayWakeCb)(void *ctx) = nullptr;
void *gDisplayWakeCtx = nullptr;
volatile uint32_t gDisplayWatchArmed = 0;
#endif

struct NativeAdrenoSurfaceFenceInfo {
    uint32_t global_submitted;
    uint32_t global_retired;
    uint32_t ring_done[2];
    uint32_t surf_target[2];
    uint32_t recovery_epoch;
    uint32_t detail_state;
    uint32_t flags;
};
}  // namespace

extern "C" {
#if defined(TB321FU_GPU_WAKE_TEST)
void native_legacy_display_gpu_wake(void) {
    wakeTest.signal();
}
void native_adreno_register_display_wake(void (*cb)(void *), void *ctx) {
    unsigned seconds=0,hz=0,profile=0;
    if(cb && (!PE_parse_boot_argn("tb321fu-desktop",&profile,sizeof(profile)) || profile!=4 ||
              !PE_parse_boot_argn("tb321fu-capture-sec",&seconds,sizeof(seconds)) || seconds!=600 ||
              !PE_parse_boot_argn("vsync",&hz,sizeof(hz)) || hz!=120))return;
    wakeTest.install(cb,ctx,[](){IOSleep(1);});
}
void native_adreno_arm_display_watch(uint32_t, uint32_t, uint32_t target, bool surface) {
    wakeTest.arm(target,surface,[](uint32_t &retired){
        uint32_t submitted=0;
        return nt01_hwsched_fences(&submitted,&retired);
    });
}
void native_adreno_disarm_display_watch(void) {
    wakeTest.disarm();
}
#else
void native_legacy_display_gpu_wake(void) {
    if (__atomic_load_n(&gDisplayWatchArmed, __ATOMIC_ACQUIRE)) {
        void (*cb)(void *) = __atomic_load_n(&gDisplayWakeCb, __ATOMIC_ACQUIRE);
        void *ctx = __atomic_load_n(&gDisplayWakeCtx, __ATOMIC_ACQUIRE);
        if (cb) cb(ctx);
    }
}

void native_adreno_register_display_wake(void (*cb)(void *ctx), void *ctx) {
    __atomic_store_n(&gDisplayWakeCtx, ctx, __ATOMIC_RELEASE);
    __atomic_store_n(&gDisplayWakeCb, cb, __ATOMIC_RELEASE);
    if (!cb) __atomic_store_n(&gDisplayWatchArmed, 0u, __ATOMIC_RELEASE);
}

void native_adreno_arm_display_watch(uint32_t, uint32_t, uint32_t, bool) {
    __atomic_store_n(&gDisplayWatchArmed, 1u, __ATOMIC_RELEASE);
}

void native_adreno_disarm_display_watch(void) {
    __atomic_store_n(&gDisplayWatchArmed, 0u, __ATOMIC_RELEASE);
}
#endif

bool native_adreno_surface_fence(uint64_t, uint64_t, uint64_t, NativeAdrenoSurfaceFenceInfo *info) {
    if (!info) return false;
    memset(info, 0, sizeof(*info));
    uint32_t sub = 0, ret = 0, detail[3] = {0, 0, 4};
    if (!native_adreno_fences_detail(&sub, &ret, detail)) return false;
    info->global_submitted = sub;
    info->global_retired = ret;
    info->ring_done[0] = detail[0];
    info->ring_done[1] = detail[1];
    info->detail_state = detail[2];
    info->flags = 1u;  // fallback_job -> wait on global_retired >= global_submitted
    return true;
}
}

// ---------------------------------------------------------------------------
// Staged TB321FU Adreno 750v2 bring-up worker
// ---------------------------------------------------------------------------
namespace {
volatile uint32_t gGpuStarted = 0;
volatile uint32_t gTraceBuf[2048] = {};
volatile uint32_t *const gTraceInside = gTraceBuf + 1024;  // b - 584 used by Nt01GfxOwner::publish(), b - 64 by handshakePhase()
volatile uint32_t gTraceAb[72] = {};
volatile uint32_t gTraceIrq[16] = {};

bool hasServiceOnPath(const char *path, const char *clsName) {
    IORegistryEntry *e = IORegistryEntry::fromPath(path, gIODTPlane);
    bool ok = false;
    if (e) {
        if (IOService *nub = OSDynamicCast(IOService, e)) {
            if (OSIterator *it = nub->getClientIterator()) {
                while (OSObject *o = it->getNextObject()) {
                    IOService *s = OSDynamicCast(IOService, o);
                    if (s && !s->isInactive() && s->metaCast(clsName) && s->getProvider() == nub) {
                        ok = true;
                        break;
                    }
                }
                it->release();
            }
        }
        e->release();
    }
    return ok;
}

void gpuBringupThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "tb321fu-adreno750");
    tb321fu_gpu_stage = 1;

    // Wait for GIC + all SM8650 platform nubs to attach and start (single 12s parallel poll)
    for (unsigned ms = 0; ms < 12000u && !__atomic_load_n(&armcpu_gic_ready, __ATOMIC_ACQUIRE); ms += 50u) {
        IOSleep(50);
    }
    struct Prereq { const char *path; const char *cls; };
    static constexpr Prereq kPrereqs[9] = {
        {"/arm-io/nt01-rsc-drv2",      "Nt01RpmhController"},
        {"/arm-io/nt01-command-db",    "Nt01DisplayCmdDb"},
        {"/arm-io/nt01-gpu-smmu",      "NativeAdrenoSmmuService"},
        {"/arm-io/nt01-gmu-resources", "Nt01GmuResources"},
        {"/arm-io/nt01-gpucc",         "Nt01GpuClockResources"},
        {"/arm-io/nt01-gpu-cx-gdsc",   "Nt01GpuCxSupply"},
        {"/arm-io/nt01-gcc",           "Nt01GccDisplayClock"},
        {"/arm-io/nt01-cx",            "Nt01MdpArcSupply"},
        {"/arm-io/nt01-mx",            "Nt01MdpArcSupply"},
    };
    uint32_t mask = 0;
    for (unsigned ms = 0; ms < 12000u; ms += 100u) {
        mask = 0;
        for (unsigned i = 0; i < 9u; ++i) {
            if (hasServiceOnPath(kPrereqs[i].path, kPrereqs[i].cls)) mask |= (1u << i);
        }
        tb321fu_gpu_prereq_mask = mask;
        if (mask == 0x1ffu) break;
        IOSleep(100);
    }

    printf("[TB321FU-GPU] prereqs=0x%03x: rsc=%u cmd=%u smmu=%u gmu=%u cc=%u cx=%u gcc=%u rail=%u mx=%u\n",
           mask, (mask>>0)&1u, (mask>>1)&1u, (mask>>2)&1u, (mask>>3)&1u,
           (mask>>4)&1u, (mask>>5)&1u, (mask>>6)&1u, (mask>>7)&1u, (mask>>8)&1u);
    tb321fu_ramoops_flush();
    if (mask != 0x1ffu) {
        tb321fu_gpu_stage = 0xE1u;
        return;
    }
    IOSleep(300);

    tb321fu_gpu_stage = 2;
    uint32_t *buf = static_cast<uint32_t *>(IOMallocZero(512u * sizeof(uint32_t)));
    if (!buf) {
        printf("[TB321FU-GPU] OOM\n");
        tb321fu_gpu_stage = 0xE2u;
        return;
    }
    uint32_t *active = buf;        // 21
    uint32_t *levels = buf + 24;   // 36
    uint32_t *claims = buf + 64;   // 196
    uint32_t *seq    = buf + 260;  // 57
    uint32_t *routes = buf + 420;  // 10

    const uint32_t tag = 0x54423332u;  // 'TB32'
    const unsigned rcnt = nt01_gmu_route_snapshot(routes, 10);
    printf("[TB321FU-GPU] pre: routes=%u mask=0x%x slots=%u/%u/%u\n",
           rcnt, routes[0], routes[1], routes[4], routes[7]);
    nt01_gmu_arc_report(1);

    nt01_active_and_levels(active, levels);

    // Attach & arm RPMh completion IRQ bridge (SPI 5 -> INTID 37) before ColdCx voting
    for (unsigned j = 0; j < 16u; ++j) gTraceIrq[j] = 0;
    gTraceIrq[1] = tag; gTraceIrq[2] = ~tag; gTraceIrq[3] = 1; gTraceIrq[4] = 1;
    gTraceIrq[5] = static_cast<uint32_t>(kIOReturnNotReady);
    __asm__ volatile("dsb sy" ::: "memory");
    nt01_rpmh_attach_irq(active, gTraceIrq);
    __asm__ volatile("dsb sy" ::: "memory");
    gTraceIrq[0] = 0x49515231u;
    printf("[TB321FU-GPU] rpmh_irq: stg=%u rc=0x%x rb=0x%x mode=%u raw=0x%x active0=0x%x\n",
           gTraceIrq[4], gTraceIrq[5], gTraceIrq[6], gTraceIrq[8], gTraceIrq[9], active[0]);
    tb321fu_ramoops_flush();

    for (unsigned j = 0; j < 68u; ++j) gTraceInside[j] = 0;
    gTraceInside[1] = tag; gTraceInside[2] = ~tag; gTraceInside[3] = 1;
    __asm__ volatile("dsb sy" ::: "memory");
    nt01_arm_gpu_trace(gTraceInside);

    for (unsigned j = 0; j < 64u; ++j) gTraceAb[j] = 0;
    gTraceAb[1] = tag; gTraceAb[2] = ~tag; gTraceAb[3] = 1;
    __asm__ volatile("dsb sy" ::: "memory");
    gTraceAb[0] = 0x44504131u;
    nt01_arm_cold_cx(tag, active, gTraceAb);

    printf("[TB321FU-GPU] invoking nt01_gpu_cx_test (active[0]=0x%x)...\n", active[0]);
    tb321fu_ramoops_flush();
    tb321fu_gpu_stage = 3;

    nt01_gpu_cx_test(tag, claims);

    const unsigned seqn = nt01_seq_readback(seq, 57);
    uint32_t core[64] = {};
    const bool coreOk = nt01_get_core_trace(core, 64);
    uint32_t bcmRows[16] = {}, bcmDiag[16] = {}, cnoc[5] = {};
    nt01_gmu_bcm_parameters(bcmRows);
    nt01_bcm_boot_votes(bcmDiag);
    nt01_hfi_cnoc(cnoc);
    snprintf(gGpuReport, sizeof(gGpuReport),
             "[TB321FU-GPU-RPT] rpmh_irq=stg%u/rc0x%x/rb0x%x/m%u/raw0x%x active0=0x%x\n"
             "  cx: f=0x%x rc=0x%x/0x%x l=%u rel=0x%x c20=%u rc21=0x%x o=%u/%u/%u mx=%u/0x%x/0x%x rl=0x%x/0x%x\n"
             "  tcm0..7=%x %x %x %x %x %x %x %x | tcm8..15=%x %x %x %x %x %x %x %x\n"
             "  bcmRows=%x/%u/%u/%u %x/%u/%u/%u %x/%u/%u/%u %x/%u/%u/%u cnoc=%x/%u/%u/%u/%u\n"
             "  bcmDiag0..15=%x %u %x %u | %x %x %x %x | %x %x %x %u | %x %u %u %x\n"
             "  hs(%u)0..7=%x %x %x %x %x %x %x %x | hs8..15=%x %x %x %x %x %x %x %x\n"
             "  hs44..56=%x %x %x %x %x %x %x %x %x %x %x %x %x\n"
             "  core(%d)0..7=%x %x %x %x %x %x %x %x | clk0..7=%x %x %x %x %x %x %x %x",
             gTraceIrq[4], gTraceIrq[5], gTraceIrq[6], gTraceIrq[8], gTraceIrq[9], active[0],
             claims[0], claims[13], claims[14], claims[15], claims[17], claims[20], claims[21],
             claims[35], claims[36], claims[37], claims[100], claims[103], claims[104], claims[107], claims[108],
             claims[164], claims[165], claims[166], claims[167], claims[168], claims[169], claims[170], claims[171],
             claims[172], claims[173], claims[174], claims[175], claims[176], claims[177], claims[178], claims[179],
             bcmRows[0], bcmRows[1], bcmRows[2], bcmRows[3],
             bcmRows[4], bcmRows[5], bcmRows[6], bcmRows[7],
             bcmRows[8], bcmRows[9], bcmRows[10], bcmRows[11],
             bcmRows[12], bcmRows[13], bcmRows[14], bcmRows[15],
             cnoc[0], cnoc[1], cnoc[2], cnoc[3], cnoc[4],
             bcmDiag[0], bcmDiag[1], bcmDiag[2], bcmDiag[3],
             bcmDiag[4], bcmDiag[5], bcmDiag[6], bcmDiag[7],
             bcmDiag[8], bcmDiag[9], bcmDiag[10], bcmDiag[11],
             bcmDiag[12], bcmDiag[13], bcmDiag[14], bcmDiag[15],
             seqn, seq[0], seq[1], seq[2], seq[3], seq[4], seq[5], seq[6], seq[7],
             seq[8], seq[9], seq[10], seq[11], seq[12], seq[13], seq[14], seq[15],
             seq[44], seq[45], seq[46], seq[47], seq[48], seq[49], seq[50],
             seq[51], seq[52], seq[53], seq[54], seq[55], seq[56],
             coreOk ? 1 : 0, core[0], core[1], core[2], core[3], core[4], core[5], core[6], core[7],
             claims[100], claims[117], claims[113], claims[114], claims[107], claims[108], claims[109], claims[110]);
    printf("%s\n", gGpuReport);
    tb321fu_gpu_stage = (claims[0] == 31u && claims[13] == 0u) ? 4u : 0xE3u;
    tb321fu_ramoops_flush();
    IOFree(buf, 512u * sizeof(uint32_t));
}
}  // namespace

extern "C" void tb321fu_start_gpu_bringup(void) {
    tbGpuTraceStart();
    unsigned mode = 0;
    if (!PE_parse_boot_argn("gpu-power", &mode, sizeof(mode)) || !mode) return;
    if (__atomic_exchange_n(&gGpuStarted, 1u, __ATOMIC_ACQ_REL)) return;
    thread_t th = THREAD_NULL;
    if (kernel_thread_start(gpuBringupThread, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    }
}
