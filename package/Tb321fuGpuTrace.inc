// SPDX-License-Identifier: BSD-2-Clause-Patent
// Timed observations only. Record the bounds of GPU addresses, never buffer contents.
// Called from serialized VM map/unmap and GPU retirement paths. No VM pointer is retained.
#include "Tb321fuMetalCounters.h"
namespace { tb_metal::Notes notes={}; }
#if defined(TB321FU_POSTER_STATS) && TB321FU_POSTER_STATS == 1
#include "TbPosterCounters.h"
namespace { tb_poster::Journal tbPoster{}; }
extern "C" void tb321fu_poster_event(unsigned,unsigned,unsigned);
extern "C" void tb321fu_poster_event(unsigned key,unsigned action,unsigned value){
    uint64_t ticks=0;
    __asm__ volatile("isb\n\tmrs %0,cntpct_el0":"=r"(ticks)::"memory");
    tbPoster.append(key,action,value,ticks);
}
#endif
#if defined(TB321FU_QDESK_AB)
#include "Tb321fuQuartzDesktop.h"
namespace { tb_qdesk::Observations qdesk={}; }
#endif
namespace {
struct TbGpuBeat { uint64_t tick,dt,cp,xo; };
static TbGpuBeat earlyBeats[12]{};
}
extern "C" void tb321fu_gpu_beat(unsigned beat,uint64_t dt,uint64_t cp,uint64_t xo);
extern "C" void tb321fu_gpu_beat(unsigned beat,uint64_t dt,uint64_t cp,uint64_t xo) {
    if(!beat || beat>12 || !__atomic_load_n(&notes.enabled,__ATOMIC_ACQUIRE))return;
    auto &r=earlyBeats[beat-1];
    if(__atomic_load_n(&r.tick,__ATOMIC_RELAXED))return;
    uint64_t now=0;
    __asm__ volatile("isb\n\tmrs %0,cntpct_el0":"=r"(now)::"memory");
    r.dt=dt;r.cp=cp;r.xo=xo;
    __atomic_store_n(&r.tick,now,__ATOMIC_RELEASE);
}
extern "C" void tb321fu_gpu_beats(uint64_t first);
extern "C" void tb321fu_gpu_beats(uint64_t first) {
#if defined(TB321FU_POSTER_STATS) && TB321FU_POSTER_STATS == 1
    {
        const auto p=tbPoster.read(first);
        printf("[TB321FU-POSTER] n=%u mounted=%u open=%u close=%u notes=%u/%u queue=%u submit=%u wait=%u fail=%u/%u/%u exits=%u matched=%u groups=%u bad=%u\n",
            p.clients,p.mounted,p.opens,p.closes,p.openNotes,p.cacheNotes,p.queues,p.submits,p.waits,
            p.apiFaults,p.submitFaults,p.errorNotes,p.exits,p.matched,p.n,p.invalid);
        printf("[TB321FU-POSTER-MS] open=%u/%u submit=%u exit=%u/%u span=%u/%u\n",
            p.firstOpen,p.lastOpen,p.firstSubmit,p.firstExit,p.lastExit,p.minSpan,p.maxSpan);
        for(unsigned i=0;i<p.n && i<tb_poster::kGroups;i++){
            const auto &g=p.groups[i];
            printf("[TB321FU-POSTER-GROUP] i=%u n=%u last=%u api=%u seen=%x fail=%x fault=%u/%u exit=%u sig=%u status=%u pressure=%u reason=%u\n",
                i,g.count,g.step&15u,(g.step>>4)&31u,g.activity,g.failKinds,(g.step>>9)&31u,g.step>>14,
                g.end>>19,g.end&127u,(g.end>>7)&255u,
                (g.end>>15)&1u,(g.end>>16)&7u);
        }
    }
#endif
    const unsigned timer=__atomic_load_n(&notes.timer.state,__ATOMIC_ACQUIRE);
    const unsigned invalid=__atomic_load_n(&notes.timer.invalid,__ATOMIC_ACQUIRE);
    if(timer || invalid)
        printf("[TB321FU-CA-TIMER] valid=%u state=%u\n",unsigned(timer && !invalid),timer);
    if(__atomic_load_n(&notes.costs.owner,__ATOMIC_ACQUIRE) ||
       __atomic_load_n(&notes.costs.invalid,__ATOMIC_ACQUIRE)){
        const unsigned valid=notes.costSource();
        for(unsigned i=0;i<7;++i) {
            const auto &v=notes.costs.rows[i];
            if(__atomic_load_n(&v.ready,__ATOMIC_ACQUIRE)!=2)break;
            if(!i && v.bands)printf("[TB321FU-NV-ROWS] bands=%u\n",v.bands);
            printf("[TB321FU-NV-COST] valid=%u i=%u first=%u us=%u/%u cpu=%u/%u\n",valid,i,
                   v.first,v.us[0],v.us[1],v.cpu[0],v.cpu[1]);
        }
    }
    for(unsigned i=0;i<12;++i) {
        const auto &r=earlyBeats[i];
        const uint64_t t=__atomic_load_n(&r.tick,__ATOMIC_ACQUIRE);
        if(!first || t<=first)continue;
        printf("[TB321FU-GX-TIME] b=%u end_ms=%llu us=%llu cp=%llu xo=%llu\n",i+1,
               (unsigned long long)((t-first)/19200),(unsigned long long)r.dt,
               (unsigned long long)r.cp,(unsigned long long)r.xo);
    }
}
extern "C" void tb321fu_orient_state_report(uint64_t first);
extern "C" void tb321fu_orient_state_report(uint64_t first) {
#if defined(TB321FU_ORIENTATION_LAYOUT_TEST)
#if defined(TB321FU_LAYER_TEST)
    {
        const auto &layers=notes.layers;
        const unsigned length=__atomic_load_n(&layers.count,__ATOMIC_ACQUIRE);
        unsigned bad=__atomic_load_n(&layers.invalid,__ATOMIC_ACQUIRE);
        for(unsigned i=0;i<length && i<12;++i) {
            const auto &r=layers.rows[i];
            if(!__atomic_load_n(&r.ready,__ATOMIC_ACQUIRE) || !first || r.ticks<=first){bad=1;continue;}
            const unsigned *v=r.v;
            printf("[TB321FU-LAYER] i=%u pid=%u ms=%u role=%u tex=%ux%u io=%ux%u pitch=%u/%u/%u bytes=%u/%u/%u off=%u fmt=%u rot=%u cpp=%u\n",
                   i,r.pid,unsigned((r.ticks-first)/19200ull),v[0],v[1],v[2],v[3],v[4],v[5],v[6],v[7],
                   v[8],v[9],v[10],v[11],v[12],v[13],v[14]);
        }
        printf("[TB321FU-LAYER-SUM] rows=%u invalid=%u\n",length,bad);
#if defined(TB321FU_LAYER_STORE)
        printf("[TB321FU-LAYER-STORE] width=564 height=2560 pitch=2304\n");
#endif
    }
#endif
    const auto &layout=notes.layout;
    const unsigned rows=__atomic_load_n(&layout.count,__ATOMIC_ACQUIRE);
    unsigned invalid=__atomic_load_n(&layout.invalid,__ATOMIC_ACQUIRE);
    for(unsigned i=0;i<rows && i<tb_metal::Layout::capacity;++i) {
        const auto &row=layout.rows[i];
        if(!__atomic_load_n(&row.ready,__ATOMIC_ACQUIRE) || !first || row.ticks<=first){invalid=1;continue;}
        const unsigned ms=unsigned((row.ticks-first)/19200ull);
        const unsigned *v=row.v;
        printf("[TB321FU-RT] i=%u pid=%u ms=%u role=%u dir=%u tex=%ux%u io=%ux%u pitch=%u/%u/%u rt=%ux%u fmt=%u tile=%u rot=%u\n",
               i,row.pid,ms,v[0],v[1],v[2],v[3],v[4],v[5],v[6],v[7],v[8],v[9],v[10],v[11],v[12],v[13]);
    }
    printf("[TB321FU-RT-SUM] rows=%u invalid=%u\n",rows,invalid);
#endif
#if defined(TB321FU_GPU_PATTERN_TEST)
    {
        const auto &pattern=notes.pattern;
        const unsigned length=__atomic_load_n(&pattern.count,__ATOMIC_ACQUIRE);
        unsigned bad=__atomic_load_n(&pattern.invalid,__ATOMIC_ACQUIRE);
        for(unsigned i=0;i<length && i<6;++i) {
            const auto &r=pattern.rows[i];
            if(!__atomic_load_n(&r.ready,__ATOMIC_ACQUIRE) || !first || r.ticks<=first){bad=1;continue;}
            const unsigned *v=r.v;
            printf("[TB321FU-PATTERN] i=%u pid=%u ms=%u angle=%u cw=%u ccw=%u inverse=%u empty=%u white=%u src=%u guards=%u changed=%u store_us=%u load_us=%u\n",
                   i,r.pid,unsigned((r.ticks-first)/19200ull),v[1],v[2],v[3],v[4],v[5],v[6],v[7],v[8],v[9],v[10],v[11]);
        }
        printf("[TB321FU-PATTERN-SUM] rows=%u invalid=%u\n",length,bad);
    }
#endif
    const auto &watch=notes.watch;
    const unsigned count=__atomic_load_n(&watch.count,__ATOMIC_ACQUIRE);
    const unsigned bad=__atomic_load_n(&watch.invalid,__ATOMIC_ACQUIRE);
    if(count || bad) {
        unsigned changes=0,maxGap=0,last=0;
        for(unsigned i=0;i<count;++i){
            const auto &r=watch.rows[i];
            const unsigned ms=first && r.ticks>first ? unsigned((r.ticks-first)/19200ull) : 0;
            if(i && ms-last>maxGap)maxGap=ms-last;
            last=ms;
            if(r.service)printf("[TB321FU-ORIENT-SERVICE] i=%u ms=%u mask=%u\n",i,ms,r.service);
            if(i && !r.differs(watch.rows[i-1]))continue;
            if(++changes>32)continue;
            printf("[TB321FU-ORIENT-CALLBACK] i=%u ms=%u ok=%u err=%u state=%u dir=%u\n",
                   i,ms,r.success,r.errors,r.flags,r.direction);
        }
        printf("[TB321FU-ORIENT-WATCH] pid=%u samples=%u changes=%u last_ms=%u max_gap=%u invalid=%u\n",
               count?watch.owner:0,count,changes,last,maxGap,bad);
    }
    if(!__atomic_load_n(&notes.ostate.samples,__ATOMIC_ACQUIRE))return;
    const unsigned changes=__atomic_load_n(&notes.ostate.changes,__ATOMIC_ACQUIRE);
    printf("[TB321FU-ORIENT-STATE] samples=%u changes=%u\n",notes.ostate.samples,changes);
    for(unsigned i=0;i<changes && i<tb_metal::OState::kMax;++i)
        printf("[TB321FU-ORIENT-STATE] n=%u a=%u b=%u c=%u d=%u\n",i+1,
               notes.ostate.rows[i].a,notes.ostate.rows[i].b,notes.ostate.rows[i].c,notes.ostate.rows[i].d);
    if(__atomic_load_n(&notes.ogate.samples,__ATOMIC_ACQUIRE)){
        const unsigned gc=__atomic_load_n(&notes.ogate.changes,__ATOMIC_ACQUIRE);
        printf("[TB321FU-ORIENT-GATE] samples=%u changes=%u\n",notes.ogate.samples,gc);
        for(unsigned i=0;i<gc && i<tb_metal::OGate::kMax;++i){
            const auto &v=notes.ogate.rows[i].v;
            printf("[TB321FU-ORIENT-GATE] n=%u e=%llx i=%llx l=%llx d=%llx u=%llx r=%llx c=%llx f=%llx h=%llx\n",
                   i+1,v[0],v[1],v[2],v[3],v[4],v[5],v[6],v[7],v[8]);
        }
    }
    if(__atomic_load_n(&notes.ohook.ohk,__ATOMIC_ACQUIRE) || __atomic_load_n(&notes.ohook.ohkr,__ATOMIC_ACQUIRE))
        printf("[TB321FU-ORIENT-HOOK] ohk=%u ohkr=%u cmt=%u c=%u s=%u\n", notes.ohook.ohk, notes.ohook.ohkr, notes.ohook.cmt, notes.ohook.cmt_last, notes.ohook.cmt_state);
    if(__atomic_load_n(&notes.ocm.samples,__ATOMIC_ACQUIRE)){
        const unsigned cc=__atomic_load_n(&notes.ocm.changes,__ATOMIC_ACQUIRE);
        printf("[TB321FU-ORIENT-CM] samples=%u changes=%u\n",notes.ocm.samples,cc);
        for(unsigned i=0;i<cc && i<tb_metal::OCM::kMax;++i){
            const auto &v=notes.ocm.rows[i].v;
            printf("[TB321FU-ORIENT-CM] n=%u mg=%llx mi=%llx a=%llx b=%llx c=%llx d=%llx\n",
                   i+1,v[0],v[1],v[2],v[3],v[4],v[5]);
        }
    }
}
extern "C" void tb321fu_metal_note(const char *p,unsigned n,unsigned pid);
extern "C" void tb321fu_metal_note(const char *p,unsigned n,unsigned pid) {
    uint64_t now=0;
    if(p && n>=7 && (!memcmp(p,"M2A_CMW",7)
#if defined(TB321FU_ORIENTATION_LAYOUT_TEST)
#if defined(TB321FU_GPU_PATTERN_TEST)
                     || !memcmp(p,"M2A_TPG",7)
#endif
#if defined(TB321FU_LAYER_TEST)
                     || !memcmp(p,"M2A_TBE",7)
#endif
                     || !memcmp(p,"M2A_TBL",7)
#endif
                     ))
        __asm__ volatile("isb\n\tmrs %0,cntpct_el0":"=r"(now)::"memory");
    notes.add(p,n,pid,now);
#if defined(TB321FU_QDESK_AB)
    qdesk.add(p,n,pid);
#endif
}
extern "C" { unsigned tb321fu_vm_trace = 0; }
namespace {
struct TbVmRecord {
    uint64_t base, bytes;
    unsigned sequence, asid, kind, removed;
};
constexpr unsigned kTbVmHistory = 4096;
TbVmRecord *history;
unsigned mapSerial, faultSamples, observedJobs, tracedJobs;
uint64_t lastGpuFar;

#if defined(TB321FU_ORIENTATION_RANGES)
struct TbTurnEdge {
    unsigned ready, fence, same, owner, found, kind, removed, nextKind, nextEnd;
    uint64_t bytes, gap, nextBytes;
};
// Two possible owners for each of the existing twelve retirement samples.
// Retain dimensions and distances only. Do not copy the address or pixels.
TbTurnEdge turnEdges[24];
unsigned turnSlots;
static void tbTurnMapReport() {
    unsigned count=__atomic_load_n(&turnSlots,__ATOMIC_ACQUIRE);
    printf("[TB321FU-TURN-MAP] jobs=%u rows=%u\n",observedJobs,count);
    for(unsigned i=0;i<count && i<24;i++) {
        const TbTurnEdge &r=turnEdges[i];
        if(!__atomic_load_n(&r.ready,__ATOMIC_ACQUIRE))continue;
        printf("[TB321FU-TURN-EDGE] i=%u fence=%u same=%u owner=%u found=%u size=%llu kind=%u removed=%u gap=%llu next=%llu/%u/%u\n",
               i,r.fence,r.same,r.owner,r.found,(unsigned long long)r.bytes,r.kind,r.removed,
               (unsigned long long)r.gap,(unsigned long long)r.nextBytes,r.nextKind,r.nextEnd);
    }
}
#endif

void tbGpuTraceStart() {
    unsigned trace = 0, seconds = 0;
    PE_parse_boot_argn("tb321fu-vm-diag", &trace, sizeof(trace));
    PE_parse_boot_argn("tb321fu-capture-sec", &seconds, sizeof(seconds));
    if(seconds)__atomic_store_n(&notes.enabled,1u,__ATOMIC_RELEASE);
#if defined(TB321FU_QDESK_AB)
    qdesk.start(seconds);
#endif
#if defined(TB321FU_ORIENTATION_RANGES)
    if(seconds==180)trace=1;
#endif
    if (trace == 1 && seconds) {
        history = static_cast<TbVmRecord *>(IOMallocZero(sizeof(TbVmRecord) * kTbVmHistory));
        if (history) __atomic_store_n(&tb321fu_vm_trace, 1u, __ATOMIC_RELEASE);
    }
}
void tbGpuTraceReport() {
    if(__atomic_load_n(&notes.enabled,__ATOMIC_ACQUIRE)) {
        const auto t=notes.read();
        printf("[TB321FU-PACK] opens=%u backboard=%u entries=%u hits=%llu nv=%u size=%ux%u source=%u pitch=%u bytes=%u errors=%u lost=%u\n",
               t.opens,t.board,t.pack,(unsigned long long)t.hits,t.pixels,t.width,t.height,t.source,t.pitch,t.bytes,
               t.errors,t.incomplete);
#if defined(TB321FU_QDESK_AB)
        const auto q=qdesk.read(notes);
        printf("[TB321FU-QDESK] valid=%u pid=%u seen=%u/%u n=%u/%u first=%u/%u ok=%u/%u a=%u/%u b=%u/%u\n",
               q.valid,q.pid,q.seen[0],q.seen[1],q.items[0].n,q.items[1].n,q.items[0].first,q.items[1].first,
               q.items[0].ok,q.items[1].ok,q.items[0].a,q.items[1].a,q.items[0].b,q.items[1].b);
#endif
#if defined(TB321FU_APP_CLIENTS)
        const auto &a=t.clients;
        printf("[TB321FU-APPS] core=%u/%u/%u pids=%u/%u/%u apps=%u/%u/%u/%u/%u/%u hit=%x poster=%u/%u other=%u bad=%u\n",
               a.core[0],a.core[1],a.core[2],a.pids[0],a.pids[1],a.pids[2],
               a.apps[0],a.apps[1],a.apps[2],a.apps[3],a.apps[4],a.apps[5],
               a.hits,a.poster,a.posterPids,a.other,a.invalid);
#endif
    }
#if defined(TB321FU_NV12_SIZES)
    {
        const auto &sizes=notes.sizes;
        unsigned n=__atomic_load_n(&sizes.count,__ATOMIC_ACQUIRE);
        unsigned invalid=__atomic_load_n(&sizes.invalid,__ATOMIC_ACQUIRE);
#if defined(TB321FU_NV12_BATCH)
        unsigned batches=__atomic_load_n(&sizes.batches,__ATOMIC_ACQUIRE);
        if(batches!=7)invalid=1;
        for(unsigned i=0;i<batches && i<7;i++){
            const auto &b=sizes.batch[i];
            if(!__atomic_load_n(&b.ready,__ATOMIC_ACQUIRE)){invalid=1;continue;}
            printf("[TB321FU-NV-BATCH] pid=%u size=%u first=%u pairs=%u us=%u\n",b.pid,b.v[0],b.v[1],b.v[2],b.v[3]);
        }
#endif
        for(unsigned i=0;i<n && i<24;++i) {
            const auto &r=sizes.rows[i];
            if(!__atomic_load_n(&r.ready,__ATOMIC_ACQUIRE)){invalid=1;continue;}
            const unsigned *v=r.v;
            printf("[TB321FU-NV-SIZES] i=%u pid=%u size=%ux%u a=%u/%u/%u/%u b=%u/%u/%u/%u\n",
                   i,r.pid,v[1],v[2],v[3],v[4],v[5],v[6],v[7],v[8],v[9],v[10]);
        }
        printf("[TB321FU-NV-SIZES-SUM] rows=%u invalid=%u\n",n,invalid);
    }
#endif
#if defined(TB321FU_PHOTO_PIPELINE)
    const auto &photo=notes.photo;
    const unsigned length=__atomic_load_n(&photo.count,__ATOMIC_ACQUIRE);
    unsigned bad=__atomic_load_n(&photo.invalid,__ATOMIC_ACQUIRE);
    for(unsigned i=0;i<length && i<4;++i) {
        const auto &r=photo.rows[i];
        if(!__atomic_load_n(&r.ready,__ATOMIC_ACQUIRE)){bad=1;continue;}
        const unsigned *v=r.v;
        printf("[TB321FU-PHOTO] i=%u pid=%u ops=%u error=%u vs=%u fs=%u tex=%u hw=%u\n",
               i,r.pid,v[1],v[2],v[3],v[4],v[5],v[6]);
    }
    printf("[TB321FU-PHOTO-SUM] rows=%u invalid=%u\n",length,bad);
#endif
#if defined(TB321FU_PHOTO_DRAW)
    {
        const auto &draw=notes.draw;
        unsigned n=__atomic_load_n(&draw.count,__ATOMIC_ACQUIRE);
        unsigned invalid=__atomic_load_n(&draw.invalid,__ATOMIC_ACQUIRE);
        for(unsigned i=0;i<n && i<4;++i) {
            const auto &r=draw.rows[i];
            if(!__atomic_load_n(&r.ready,__ATOMIC_ACQUIRE)){invalid=1;continue;}
            const unsigned *v=r.v;
            printf("[TB321FU-DRAW] i=%u pid=%u error=%u guards=%u base=%u a=%u b=%u c=%u empty=%u white=%u black=%u other=%u\n",
                   i,r.pid,v[1],v[2],v[3],v[4],v[5],v[6],v[7],v[8],v[9],v[10]);
        }
        printf("[TB321FU-DRAW-SUM] rows=%u invalid=%u\n",n,invalid);
    }
#endif
    printf("[TB321FU-GPU-VM] samples=%u trace=%u mappings=%u traced=%u\n",
           __atomic_load_n(&faultSamples, __ATOMIC_RELAXED), tb321fu_vm_trace,
           __atomic_load_n(&mapSerial, __ATOMIC_RELAXED), __atomic_load_n(&tracedJobs, __ATOMIC_RELAXED));
#if defined(TB321FU_ORIENTATION_RANGES)
    tbTurnMapReport();
#endif
}
} // namespace

extern "C" void tb321fu_vm_event(unsigned asid, uint64_t base, uint64_t bytes, unsigned kind, unsigned removed) {
    if (!__atomic_load_n(&tb321fu_vm_trace, __ATOMIC_ACQUIRE) || !asid || !bytes) return;
    unsigned n = __atomic_add_fetch(&mapSerial, 1u, __ATOMIC_RELAXED);
    TbVmRecord &r = history[n % kTbVmHistory];
    __atomic_store_n(&r.sequence, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&r.asid, asid, __ATOMIC_RELAXED);
    __atomic_store_n(&r.base, base, __ATOMIC_RELAXED);
    __atomic_store_n(&r.bytes, bytes, __ATOMIC_RELAXED);
    __atomic_store_n(&r.kind, kind, __ATOMIC_RELAXED);
    __atomic_store_n(&r.removed, removed, __ATOMIC_RELAXED);
    __atomic_store_n(&r.sequence, n, __ATOMIC_RELEASE);
}

extern "C" void tb321fu_vm_observe(unsigned fence, unsigned asid, unsigned active, uint64_t far) {
    if (!fence) {
        __atomic_fetch_add(&faultSamples, 1u, __ATOMIC_RELAXED);
        return;
    }
    if (!tb321fu_vm_trace || !far || far == lastGpuFar || observedJobs >= 12) return;
    lastGpuFar = far;
    ++observedJobs;
    const unsigned n = __atomic_load_n(&mapSerial, __ATOMIC_ACQUIRE);
    for (unsigned side = 0; side < 2; ++side) {
        const unsigned owner = side ? active : asid;
        if (side && asid == active) break;
        uint64_t nearest = ~0ull, lo = 0, length = 0, hi = ~0ull, rightLength = 0;
        unsigned idx = 0, kind = 0, removed = 0, rightKind = 0, rightEnd = 0;
        for (unsigned i = 0; i < kTbVmHistory && i < n; ++i) {
            const TbVmRecord &r = history[(n-i) % kTbVmHistory];
            if (__atomic_load_n(&r.sequence, __ATOMIC_ACQUIRE) != n-i ||
                __atomic_load_n(&r.asid, __ATOMIC_RELAXED) != owner) continue;
            const uint64_t base = __atomic_load_n(&r.base, __ATOMIC_RELAXED);
            const uint64_t bytes = __atomic_load_n(&r.bytes, __ATOMIC_RELAXED);
            const unsigned type = __atomic_load_n(&r.kind, __ATOMIC_RELAXED);
            const unsigned end = __atomic_load_n(&r.removed, __ATOMIC_RELAXED);
            if (__atomic_load_n(&r.sequence, __ATOMIC_ACQUIRE) != n-i || !bytes) continue;
            // Keep the newest lower and upper mappings independently. The guard below
            // a successor belongs to the preceding allocation, even near its end.
            if (base > far) {
                if (base < hi) {
                    hi = base; rightLength = bytes; rightKind = type; rightEnd = end;
                }
            } else if (base > lo) {
                lo = base; idx = n-i; kind = type; removed = end; length = bytes;
                nearest = far - base < bytes ? 0 : far - base - bytes + 1;
            }
        }
#if defined(TB321FU_ORIENTATION_RANGES)
        const unsigned slot=__atomic_fetch_add(&turnSlots,1u,__ATOMIC_RELAXED);
        if(slot<24) {
            TbTurnEdge &r=turnEdges[slot];
            r.fence=fence;
            r.same=asid==active;
            r.owner=owner==asid;
            r.found=idx!=0;
            r.kind=kind;
            r.removed=removed;
            r.nextKind=rightKind;
            r.nextEnd=rightEnd;
            r.bytes=length;
            r.gap=idx?nearest:0;
            r.nextBytes=rightLength;
            __atomic_store_n(&r.ready,1u,__ATOMIC_RELEASE);
        }
#else
        printf("[TB321FU-GPU-RANGE] fence=%u job=%u active=%u owner=%u far=%llx last=%u/%u base=%llx len=%llx type=%u removed=%u gap=%llx next=%llx/%llx/%u/%u\n",
               fence, asid, active, owner, (unsigned long long)far, idx, n,
               (unsigned long long)lo, (unsigned long long)length, kind, removed, (unsigned long long)nearest,
               (unsigned long long)hi, (unsigned long long)rightLength, rightKind, rightEnd);
#endif
        __atomic_fetch_add(&tracedJobs, 1u, __ATOMIC_RELAXED);
    }
}
