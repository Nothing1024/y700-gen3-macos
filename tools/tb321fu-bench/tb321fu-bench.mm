// SPDX-License-Identifier: BSD-2-Clause-Patent
// tb321fu-bench: Self-contained offline native CPU + GPU + Sustained Thermal benchmark suite
// for Lenovo Legion Y700 Gen 3 (TB321FU / SM8650P / Adreno 750v2) on macOS 27.3 (arm64e).
// Outputs deterministic JSON + human-readable summary for strict before/after comparisons.
// `--suite idle` (not part of `all`) reports idle timer/IPI rates instead of running a load.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <CommonCrypto/CommonCryptor.h>
#include <CommonCrypto/CommonDigest.h>
#include <arm_neon.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

namespace {

static mach_timebase_info_data_t gTbInfo = {0, 0};

static inline uint64_t nowNs() {
    if (!gTbInfo.denom) mach_timebase_info(&gTbInfo);
    return (mach_absolute_time() * gTbInfo.numer) / gTbInfo.denom;
}

static std::string sysctlStr(const char *name) {
    for (int attempt = 0; attempt < 3; ++attempt) {
        size_t len = 0;
        if (sysctlbyname(name, nullptr, &len, nullptr, 0) != 0 || len == 0) return "";
        len += 4096;
        std::string out(len, '\0');
        if (sysctlbyname(name, &out[0], &len, nullptr, 0) == 0) {
            out.resize(len);
            while (!out.empty() && out.back() == '\0') out.pop_back();
            return out;
        }
        if (errno != ENOMEM) return "";
    }
    return "";
}

static int64_t sysctlInt64(const char *name, int64_t def = -1) {
    int64_t v = 0;
    size_t len = sizeof(v);
    if (sysctlbyname(name, &v, &len, nullptr, 0) == 0) {
        if (len == 4) {
            int32_t v32 = 0;
            memcpy(&v32, &v, 4);
            return v32;
        }
        return v;
    }
    return def;
}

// Reports get shared, so redact the diagd bearer token as tb321fu-collect-diag does.
static NSString *redactedBootargs() {
    NSMutableString *s = [NSMutableString stringWithUTF8String:sysctlStr("kern.bootargs").c_str()];
    [s replaceOccurrencesOfString:@"(tb321fu-diagd-token=)\\S+"
                       withString:@"$1<REDACTED-TOKEN>"
                          options:NSRegularExpressionSearch
                            range:NSMakeRange(0, s.length)];
    return s;
}

struct PerfSnap {
    double d_mhz[4] = {};
    double d_temp[4] = {};
    double gpu_temp = 0.0;
    double cpuss_temp = 0.0;
    uint32_t d_thr[4] = {};
    uint32_t d_tot[4] = {};
    double l3_mhz = 0.0;
    int gpu_lvl = -1;
    int gpu_mhz = 0;
    int gpu_cap = -1;
    int gpu_bw = 0;
    int gpu_busy = 0;
    int gpu_tsteps = 0;
    double batt_temp = 0.0;
    int batt_ma = 0;
    int batt_mv = 0;
    int therm_lvl = -1;
    uint64_t dpu_flips = 0;
    uint64_t dpu_gpu_wait = 0;
    std::string raw;
};

static PerfSnap readPerfSnap() {
    PerfSnap s;
    s.raw = sysctlStr("kern.tb321fu.perf");
    if (s.raw.empty()) return s;

    const char *p = s.raw.c_str();
    while (*p) {
        const char *nl = strchr(p, '\n');
        std::string line = nl ? std::string(p, nl - p) : std::string(p);
        unsigned dom = 0, mhz = 0, thr = 0, tot = 0;
        if (sscanf(line.c_str(), " d%u(", &dom) == 1 && dom < 4) {
            const char *st = strstr(line.c_str(), "state=");
            if (st) s.d_mhz[dom] = atof(st + 6);
            const char *th = strstr(line.c_str(), "thr=");
            if (th && sscanf(th, "thr=%u/%u", &thr, &tot) == 2) {
                s.d_thr[dom] = thr;
                s.d_tot[dom] = tot;
            }
        } else if (line.find("  L3:") == 0) {
            const char *at = strchr(line.c_str(), '@');
            if (at) s.l3_mhz = atof(at + 1);
        } else if (line.find("TB321FU thermal:") == 0) {
            for (int d = 0; d < 4; ++d) {
                char key[8];
                snprintf(key, sizeof(key), " d%d=", d);
                const char *k = strstr(line.c_str(), key);
                if (k) s.d_temp[d] = atof(k + strlen(key));
            }
            if (const char *k = strstr(line.c_str(), " cpuss=")) s.cpuss_temp = atof(k + 7);
            if (const char *k = strstr(line.c_str(), " gpu=")) s.gpu_temp = atof(k + 5);
        } else if (line.find("TB321FU thermal-level:") == 0) {
            if (const char *k = strstr(line.c_str(), "level=")) s.therm_lvl = atoi(k + 6);
        } else if (line.find("TB321FU gpu-dcvs:") == 0) {
            sscanf(line.c_str(), "TB321FU gpu-dcvs: lvl=%d(%dMHz) bw=%d cap=%d",
                   &s.gpu_lvl, &s.gpu_mhz, &s.gpu_bw, &s.gpu_cap);
            if (const char *k = strstr(line.c_str(), "busy=")) s.gpu_busy = atoi(k + 5);
            if (const char *k = strstr(line.c_str(), "tsteps=")) s.gpu_tsteps = atoi(k + 7);
        } else if (line.find("TB321FU battery:") == 0) {
            if (const char *k = strstr(line.c_str(), "mv=")) s.batt_mv = atoi(k + 3);
            if (const char *k = strstr(line.c_str(), "ma=")) s.batt_ma = atoi(k + 3);
            if (const char *k = strstr(line.c_str(), "temp_cC=")) s.batt_temp = atoi(k + 8) / 100.0;
        } else if (line.find("TB321FU dpu-scanout:") == 0) {
            if (const char *k = strstr(line.c_str(), "flips=")) s.dpu_flips = strtoull(k + 6, nullptr, 10);
            if (const char *k = strstr(line.c_str(), "gpu_wait=")) s.dpu_gpu_wait = strtoull(k + 9, nullptr, 10);
        }
        if (!nl) break;
        p = nl + 1;
    }
    return s;
}

static NSDictionary *snapToDict(const PerfSnap &s) {
    return @{
        @"d0_mhz": @(s.d_mhz[0]), @"d1_mhz": @(s.d_mhz[1]),
        @"d2_mhz": @(s.d_mhz[2]), @"d3_mhz": @(s.d_mhz[3]),
        @"l3_mhz": @(s.l3_mhz),
        @"d0_temp_c": @(s.d_temp[0]), @"d1_temp_c": @(s.d_temp[1]),
        @"d2_temp_c": @(s.d_temp[2]), @"d3_temp_c": @(s.d_temp[3]),
        @"cpuss_temp_c": @(s.cpuss_temp), @"gpu_temp_c": @(s.gpu_temp),
        @"d0_thr": @(s.d_thr[0]), @"d1_thr": @(s.d_thr[1]),
        @"d2_thr": @(s.d_thr[2]), @"d3_thr": @(s.d_thr[3]),
        @"gpu_lvl": @(s.gpu_lvl), @"gpu_mhz": @(s.gpu_mhz),
        @"gpu_cap": @(s.gpu_cap), @"gpu_bw": @(s.gpu_bw),
        @"gpu_busy_pct": @(s.gpu_busy), @"gpu_tsteps": @(s.gpu_tsteps),
        @"batt_temp_c": @(s.batt_temp), @"batt_ma": @(s.batt_ma), @"batt_mv": @(s.batt_mv),
        @"therm_lvl": @(s.therm_lvl),
        @"dpu_flips": @(s.dpu_flips), @"dpu_gpu_wait": @(s.dpu_gpu_wait),
    };
}

// Reusable pthread barrier (macOS lacks pthread_barrier_t)
struct Barrier {
    pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
    int count = 0, waiting = 0, gen = 0;
    explicit Barrier(int n) : count(n) {}
    void wait() {
        pthread_mutex_lock(&mu);
        int g = gen;
        if (++waiting == count) {
            waiting = 0;
            gen++;
            pthread_cond_broadcast(&cv);
        } else {
            while (g == gen) pthread_cond_wait(&cv, &mu);
        }
        pthread_mutex_unlock(&mu);
    }
};

// -------------------- CPU BENCHMARKS --------------------

static volatile double gSink = 0.0;

__attribute__((noinline))
static double kernelFp32Fma(uint64_t iters, float seed) {
    float32x4_t a0 = vdupq_n_f32(1.0001f + seed * 1e-4f);
    float32x4_t a1 = vdupq_n_f32(1.0002f + seed * 1e-4f);
    float32x4_t a2 = vdupq_n_f32(1.0003f + seed * 1e-4f);
    float32x4_t a3 = vdupq_n_f32(1.0004f + seed * 1e-4f);
    float32x4_t a4 = vdupq_n_f32(1.0005f + seed * 1e-4f);
    float32x4_t a5 = vdupq_n_f32(1.0006f + seed * 1e-4f);
    float32x4_t a6 = vdupq_n_f32(1.0007f + seed * 1e-4f);
    float32x4_t a7 = vdupq_n_f32(1.0008f + seed * 1e-4f);
    float32x4_t m = vdupq_n_f32(0.0000013f);
    float32x4_t c = vdupq_n_f32(0.9999991f);
    for (uint64_t i = 0; i < iters; ++i) {
        a0 = vfmaq_f32(a0, m, c);
        a1 = vfmaq_f32(a1, m, c);
        a2 = vfmaq_f32(a2, m, c);
        a3 = vfmaq_f32(a3, m, c);
        a4 = vfmaq_f32(a4, m, c);
        a5 = vfmaq_f32(a5, m, c);
        a6 = vfmaq_f32(a6, m, c);
        a7 = vfmaq_f32(a7, m, c);
        __asm__ volatile("" : "+w"(a0), "+w"(a1), "+w"(a2), "+w"(a3), "+w"(a4), "+w"(a5), "+w"(a6), "+w"(a7));
    }
    float32x4_t s = vaddq_f32(vaddq_f32(vaddq_f32(a0, a1), vaddq_f32(a2, a3)),
                              vaddq_f32(vaddq_f32(a4, a5), vaddq_f32(a6, a7)));
    return double(vaddvq_f32(s));
}

__attribute__((noinline))
static double kernelFp64Fma(uint64_t iters, double seed) {
    float64x2_t a0 = vdupq_n_f64(1.0001 + seed * 1e-4);
    float64x2_t a1 = vdupq_n_f64(1.0002 + seed * 1e-4);
    float64x2_t a2 = vdupq_n_f64(1.0003 + seed * 1e-4);
    float64x2_t a3 = vdupq_n_f64(1.0004 + seed * 1e-4);
    float64x2_t a4 = vdupq_n_f64(1.0005 + seed * 1e-4);
    float64x2_t a5 = vdupq_n_f64(1.0006 + seed * 1e-4);
    float64x2_t a6 = vdupq_n_f64(1.0007 + seed * 1e-4);
    float64x2_t a7 = vdupq_n_f64(1.0008 + seed * 1e-4);
    float64x2_t m = vdupq_n_f64(0.00000013);
    float64x2_t c = vdupq_n_f64(0.99999991);
    for (uint64_t i = 0; i < iters; ++i) {
        a0 = vfmaq_f64(a0, m, c);
        a1 = vfmaq_f64(a1, m, c);
        a2 = vfmaq_f64(a2, m, c);
        a3 = vfmaq_f64(a3, m, c);
        a4 = vfmaq_f64(a4, m, c);
        a5 = vfmaq_f64(a5, m, c);
        a6 = vfmaq_f64(a6, m, c);
        a7 = vfmaq_f64(a7, m, c);
        __asm__ volatile("" : "+w"(a0), "+w"(a1), "+w"(a2), "+w"(a3), "+w"(a4), "+w"(a5), "+w"(a6), "+w"(a7));
    }
    float64x2_t s = vaddq_f64(vaddq_f64(vaddq_f64(a0, a1), vaddq_f64(a2, a3)),
                              vaddq_f64(vaddq_f64(a4, a5), vaddq_f64(a6, a7)));
    return vaddvq_f64(s);
}

struct FmaArg {
    int tid;
    bool fp64;
    qos_class_t qos;
    uint64_t warmupMs;
    uint64_t durMs;
    Barrier *bar;
    std::atomic<uint64_t> *totalOps;
    double outSum;
};

static void *fmaWorker(void *vp) {
    auto *a = static_cast<FmaArg *>(vp);
    pthread_set_qos_class_self_np(a->qos, 0);
    const uint64_t chunk = a->fp64 ? 400000ULL : 500000ULL;
    const uint64_t flopsPerIter = a->fp64 ? 32ULL : 64ULL; // 8 regs * (2 or 4) lanes * 2 FLOPs(FMA)
    double acc = 0.0;
    if (a->warmupMs > 0) {
        uint64_t endW = nowNs() + a->warmupMs * 1000000ULL;
        while (nowNs() < endW) {
            acc += a->fp64 ? kernelFp64Fma(chunk / 4, a->tid) : kernelFp32Fma(chunk / 4, float(a->tid));
        }
    }
    a->bar->wait();
    uint64_t endT = nowNs() + a->durMs * 1000000ULL;
    uint64_t iters = 0;
    while (nowNs() < endT) {
        acc += a->fp64 ? kernelFp64Fma(chunk, a->tid) : kernelFp32Fma(chunk, float(a->tid));
        iters += chunk;
    }
    a->bar->wait();
    a->outSum = acc;
    a->totalOps->fetch_add(iters * flopsPerIter, std::memory_order_relaxed);
    return nullptr;
}

static double runFmaBench(int nthreads, bool fp64, qos_class_t qos, uint64_t warmupMs, uint64_t durMs) {
    Barrier bar(nthreads);
    std::atomic<uint64_t> totalFlops{0};
    std::vector<pthread_t> th(nthreads);
    std::vector<FmaArg> args(nthreads);
    for (int i = 0; i < nthreads; ++i) {
        args[i] = {i, fp64, qos, warmupMs, durMs, &bar, &totalFlops, 0.0};
    }
    uint64_t t0 = 0, t1 = 0;
    // Measure strictly across barrier-synchronized duration via main thread participating as tid 0
    for (int i = 1; i < nthreads; ++i) {
        pthread_create(&th[i], nullptr, fmaWorker, &args[i]);
    }
    pthread_set_qos_class_self_np(qos, 0);
    const uint64_t chunk = fp64 ? 400000ULL : 500000ULL;
    const uint64_t flopsPerIter = fp64 ? 32ULL : 64ULL;
    double acc = 0.0;
    if (warmupMs > 0) {
        uint64_t endW = nowNs() + warmupMs * 1000000ULL;
        while (nowNs() < endW) acc += fp64 ? kernelFp64Fma(chunk / 4, 0) : kernelFp32Fma(chunk / 4, 0.0f);
    }
    bar.wait();
    t0 = nowNs();
    uint64_t endT = t0 + durMs * 1000000ULL;
    uint64_t iters = 0;
    while (nowNs() < endT) {
        acc += fp64 ? kernelFp64Fma(chunk, 0) : kernelFp32Fma(chunk, 0.0f);
        iters += chunk;
    }
    bar.wait();
    t1 = nowNs();
    totalFlops.fetch_add(iters * flopsPerIter, std::memory_order_relaxed);
    for (int i = 1; i < nthreads; ++i) {
        pthread_join(th[i], nullptr);
        acc += args[i].outSum;
    }
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    gSink += acc;
    double sec = double(t1 - t0) * 1e-9;
    return sec > 0 ? (double(totalFlops.load()) / sec * 1e-9) : 0.0;
}

// STREAM Triad (a[i] = b[i] + q * c[i]) & Copy across cache/DRAM sizes
struct StreamArg {
    int tid, nthreads;
    size_t n;
    double *a, *b, *c;
    double q;
    int reps;
    int mode; // 0=copy, 1=triad
    Barrier *bar;
};

static void *streamWorker(void *vp) {
    auto *s = static_cast<StreamArg *>(vp);
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    size_t lo = (s->n * size_t(s->tid)) / size_t(s->nthreads);
    size_t hi = (s->n * size_t(s->tid + 1)) / size_t(s->nthreads);
    s->bar->wait();
    for (int r = 0; r < s->reps; ++r) {
        double *__restrict a = s->a;
        const double *__restrict b = s->b;
        const double *__restrict c = s->c;
        const double q = s->q;
        if (s->mode == 0) {
            for (size_t i = lo; i < hi; ++i) a[i] = b[i];
        } else {
            for (size_t i = lo; i < hi; ++i) a[i] = b[i] + q * c[i];
        }
        s->bar->wait();
    }
    return nullptr;
}

static double runStreamGBs(size_t arrayBytes, int nthreads, int mode) {
    size_t n = arrayBytes / sizeof(double);
    if (n < 64) n = 64;
    double *a = nullptr, *b = nullptr, *c = nullptr;
    if (posix_memalign(reinterpret_cast<void **>(&a), 64, n * sizeof(double)) ||
        posix_memalign(reinterpret_cast<void **>(&b), 64, n * sizeof(double)) ||
        posix_memalign(reinterpret_cast<void **>(&c), 64, n * sizeof(double))) {
        free(a); free(b); free(c);
        return 0.0;
    }
    for (size_t i = 0; i < n; ++i) {
        a[i] = 1.0; b[i] = 2.0 + double(i & 7) * 0.01; c[i] = 3.0;
    }
    // Choose reps so each test takes ~150-400 ms
    int reps = int(std::max<uint64_t>(4ULL, std::min<uint64_t>(40000ULL, (1024ULL * 1024ULL * 1024ULL) / (arrayBytes * (mode == 0 ? 2 : 3)))));
    if (arrayBytes >= 64ULL * 1024 * 1024) reps = 8;

    // Warmup 2 passes
    for (int w = 0; w < 2; ++w) {
        for (size_t i = 0; i < n; ++i) a[i] = b[i] + 1.0001 * c[i];
    }

    Barrier bar(nthreads);
    std::vector<pthread_t> th(nthreads);
    std::vector<StreamArg> args(nthreads);
    for (int i = 0; i < nthreads; ++i) {
        args[i] = {i, nthreads, n, a, b, c, 1.0000001, reps, mode, &bar};
    }
    for (int i = 1; i < nthreads; ++i) pthread_create(&th[i], nullptr, streamWorker, &args[i]);
    size_t lo = 0, hi = n / size_t(nthreads);
    bar.wait();
    uint64_t t0 = nowNs();
    for (int r = 0; r < reps; ++r) {
        if (mode == 0) {
            for (size_t i = lo; i < hi; ++i) a[i] = b[i];
        } else {
            for (size_t i = lo; i < hi; ++i) a[i] = b[i] + 1.0000001 * c[i];
        }
        bar.wait();
    }
    uint64_t t1 = nowNs();
    for (int i = 1; i < nthreads; ++i) pthread_join(th[i], nullptr);
    gSink += a[n / 2];
    free(a); free(b); free(c);
    double sec = double(t1 - t0) * 1e-9;
    double bytesMoved = double(n) * sizeof(double) * (mode == 0 ? 2.0 : 3.0) * double(reps);
    return sec > 0 ? (bytesMoved / sec * 1e-9) : 0.0;
}

// CoreCrypto AES-256-CBC & SHA-256 throughput (MB/s)
static NSDictionary *runCryptoBench() {
    const size_t sz = 32ULL * 1024 * 1024;
    std::vector<uint8_t> src(sz), dst(sz + 64);
    for (size_t i = 0; i < sz; ++i) src[i] = uint8_t((i * 131u + 17u) & 0xffu);
    uint8_t key[32] = {};
    uint8_t iv[16] = {};
    for (int i = 0; i < 32; ++i) key[i] = uint8_t(i * 7 + 3);

    // Warmup
    size_t moved = 0;
    CCCrypt(kCCEncrypt, kCCAlgorithmAES, 0, key, 32, iv, src.data(), 1024 * 1024, dst.data(), dst.size(), &moved);

    // AES-256-CBC ST (4x32 MiB = 128 MiB)
    uint64_t t0 = nowNs();
    for (int r = 0; r < 4; ++r) {
        CCCrypt(kCCEncrypt, kCCAlgorithmAES, 0, key, 32, iv, src.data(), sz, dst.data(), dst.size(), &moved);
    }
    uint64_t t1 = nowNs();
    double aesStMbs = (4.0 * double(sz) / (1024.0 * 1024.0)) / (double(t1 - t0) * 1e-9);

    // SHA-256 ST (4x32 MiB = 128 MiB)
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(src.data(), 1024 * 1024, digest);
    t0 = nowNs();
    for (int r = 0; r < 4; ++r) {
        CC_SHA256(src.data(), CC_LONG(sz), digest);
    }
    t1 = nowNs();
    double shaStMbs = (4.0 * double(sz) / (1024.0 * 1024.0)) / (double(t1 - t0) * 1e-9);
    gSink += double(dst[0]) + double(digest[0]);

    // zlib deflate level 1 & level 6 + inflate on 16 MiB deterministic mixed corpus
    const size_t zsz = 16ULL * 1024 * 1024;
    std::vector<uint8_t> corpus(zsz);
    uint32_t rng = 0x12345678u;
    for (size_t i = 0; i < zsz; ++i) {
        if ((i & 31) < 24) corpus[i] = uint8_t("{\"id\":1042,\"status\":\"ok\",\"val\":3.14159}\n"[i % 41]);
        else { rng = rng * 1664525u + 1013904223u; corpus[i] = uint8_t(rng >> 24); }
    }
    uLongf cBound = compressBound(zsz);
    std::vector<uint8_t> comp(cBound), decomp(zsz);

    uLongf cLen1 = cBound;
    t0 = nowNs();
    compress2(comp.data(), &cLen1, corpus.data(), zsz, 1);
    t1 = nowNs();
    double zDef1Mbs = (double(zsz) / (1024.0 * 1024.0)) / (double(t1 - t0) * 1e-9);

    uLongf cLen6 = cBound;
    t0 = nowNs();
    compress2(comp.data(), &cLen6, corpus.data(), zsz, 6);
    t1 = nowNs();
    double zDef6Mbs = (double(zsz) / (1024.0 * 1024.0)) / (double(t1 - t0) * 1e-9);

    uLongf dLen = zsz;
    t0 = nowNs();
    uncompress(decomp.data(), &dLen, comp.data(), cLen6);
    t1 = nowNs();
    double zInfMbs = (double(zsz) / (1024.0 * 1024.0)) / (double(t1 - t0) * 1e-9);
    gSink += double(decomp[zsz - 1]);

    return @{
        @"aes256_cbc_st_mbs": @(aesStMbs),
        @"sha256_st_mbs": @(shaStMbs),
        @"zlib_deflate1_st_mbs": @(zDef1Mbs),
        @"zlib_deflate6_st_mbs": @(zDef6Mbs),
        @"zlib_inflate_st_mbs": @(zInfMbs),
        @"zlib_ratio6": @(double(cLen6) / double(zsz)),
    };
}

static NSDictionary *runCpuSuite(uint64_t warmupMs) {
    printf("[CPU] Running FP32/FP64 FMA (ST, 2T, 4T, 6P, 8T, E-only)...\n");
    fflush(stdout);
    PerfSnap before = readPerfSnap();

    double fp32_st   = runFmaBench(1, false, QOS_CLASS_USER_INTERACTIVE, warmupMs, 1500);
    double fp32_2t   = runFmaBench(2, false, QOS_CLASS_USER_INTERACTIVE, 200, 1200);
    double fp32_4t   = runFmaBench(4, false, QOS_CLASS_USER_INTERACTIVE, 200, 1200);
    double fp32_6p   = runFmaBench(6, false, QOS_CLASS_USER_INTERACTIVE, 200, 1500);
    double fp32_8t   = runFmaBench(8, false, QOS_CLASS_USER_INTERACTIVE, 200, 1500);
    double fp32_e1   = runFmaBench(1, false, QOS_CLASS_BACKGROUND,       200, 1000);
    double fp32_e2   = runFmaBench(2, false, QOS_CLASS_BACKGROUND,       200, 1000);

    double fp64_st   = runFmaBench(1, true,  QOS_CLASS_USER_INTERACTIVE, 200, 1200);
    double fp64_8t   = runFmaBench(8, true,  QOS_CLASS_USER_INTERACTIVE, 200, 1200);

    printf("[CPU] Running STREAM Cache & DRAM Bandwidth ladder...\n");
    fflush(stdout);
    double stream_l1_st     = runStreamGBs(32ULL * 1024,          1, 1);
    double stream_l2_st     = runStreamGBs(512ULL * 1024,         1, 1);
    double stream_l3_mt8    = runStreamGBs(4ULL * 1024 * 1024,    8, 1);
    double stream_dram_st   = runStreamGBs(64ULL * 1024 * 1024,   1, 1);
    double stream_dram_mt8  = runStreamGBs(64ULL * 1024 * 1024,   8, 1);
    double stream_copy_mt8  = runStreamGBs(64ULL * 1024 * 1024,   8, 0);

    printf("[CPU] Running CoreCrypto AES-256 / SHA-256 / zlib...\n");
    fflush(stdout);
    NSDictionary *crypto = runCryptoBench();
    PerfSnap after = readPerfSnap();

    printf("[CPU] FP32 ST=%.2f 6P=%.2f 8T=%.2f E1=%.2f GFLOPS | FP64 ST=%.2f 8T=%.2f | STREAM DRAM ST=%.2f MT8=%.2f GB/s (Copy=%.2f) | AES=%.0f SHA=%.0f zlib6=%.0f MB/s\n",
           fp32_st, fp32_6p, fp32_8t, fp32_e1, fp64_st, fp64_8t,
           stream_dram_st, stream_dram_mt8, stream_copy_mt8,
           [crypto[@"aes256_cbc_st_mbs"] doubleValue],
           [crypto[@"sha256_st_mbs"] doubleValue],
           [crypto[@"zlib_deflate6_st_mbs"] doubleValue]);
    fflush(stdout);

    return @{
        @"fp32_gflops": @{
            @"st": @(fp32_st), @"t2": @(fp32_2t), @"t4": @(fp32_4t),
            @"p6": @(fp32_6p), @"t8": @(fp32_8t),
            @"e1_bg": @(fp32_e1), @"e2_bg": @(fp32_e2),
        },
        @"fp64_gflops": @{
            @"st": @(fp64_st), @"t8": @(fp64_8t),
        },
        @"stream_gbs": @{
            @"l1_32k_triad_st": @(stream_l1_st),
            @"l2_512k_triad_st": @(stream_l2_st),
            @"l3_4m_triad_mt8": @(stream_l3_mt8),
            @"dram_64m_triad_st": @(stream_dram_st),
            @"dram_64m_triad_mt8": @(stream_dram_mt8),
            @"dram_64m_copy_mt8": @(stream_copy_mt8),
        },
        @"crypto_zlib": crypto,
        @"perf_before": snapToDict(before),
        @"perf_after": snapToDict(after),
    };
}

// -------------------- GPU METAL BENCHMARKS --------------------

static NSString *const kBenchMsl = @R"MSL(
#include <metal_stdlib>
using namespace metal;

kernel void alu_fp32(device float4 *dst [[buffer(0)]],
                     constant uint &iters [[buffer(1)]],
                     uint gid [[thread_position_in_grid]]) {
    float4 a = float4(1.0001f + float(gid & 255u) * 1e-4f, 1.0002f, 1.0003f, 1.0004f);
    float4 b = float4(0.999991f, 0.999992f, 0.999993f, 0.999994f);
    float4 c = float4(0.000011f, 0.000012f, 0.000013f, 0.000014f);
    float4 d = a * 1.0007f;
    float4 e = a * 0.9993f;
    float4 f = a * 1.0013f;
    for (uint i = 0; i < iters; ++i) {
        a = fma(a, b, c);
        d = fma(d, b, c);
        e = fma(e, b, c);
        f = fma(f, b, c);
    }
    dst[gid] = a + d + e + f;
}

kernel void alu_fp16(device half4 *dst [[buffer(0)]],
                     constant uint &iters [[buffer(1)]],
                     uint gid [[thread_position_in_grid]]) {
    half4 a = half4(half(1.001f + float(gid & 63u) * 1e-3f), half(1.002f), half(1.003f), half(1.004f));
    half4 b = half4(half(0.9995f), half(0.9995f), half(0.9995f), half(0.9995f));
    half4 c = half4(half(0.0005f), half(0.0006f), half(0.0007f), half(0.0008f));
    half4 d = a;
    half4 e = a;
    half4 f = a;
    for (uint i = 0; i < iters; ++i) {
        a = fma(a, b, c);
        d = fma(d, b, c);
        e = fma(e, b, c);
        f = fma(f, b, c);
    }
    dst[gid] = a + d + e + f;
}

kernel void bw_float4(device const float4 *src [[buffer(0)]],
                      device float4 *dst [[buffer(1)]],
                      uint gid [[thread_position_in_grid]]) {
    dst[gid] = src[gid] * 1.0001f + 0.0001f;
}

kernel void bw_half4(device const half4 *src [[buffer(0)]],
                     device half4 *dst [[buffer(1)]],
                     uint gid [[thread_position_in_grid]]) {
    dst[gid] = src[gid] * half4(1.001h) + half4(0.001h);
}

kernel void sgemm_tiled(device const float *A [[buffer(0)]],
                        device const float *B [[buffer(1)]],
                        device float *C [[buffer(2)]],
                        constant uint &N [[buffer(3)]],
                        uint2 gid [[thread_position_in_grid]],
                        uint2 lid [[thread_position_in_threadgroup]]) {
    threadgroup float As[16][16];
    threadgroup float Bs[16][16];
    float acc = 0.0f;
    uint tiles = N / 16u;
    for (uint t = 0; t < tiles; ++t) {
        As[lid.y][lid.x] = A[gid.y * N + t * 16u + lid.x];
        Bs[lid.y][lid.x] = B[(t * 16u + lid.y) * N + gid.x];
        threadgroup_barrier(mem_flags::mem_threadgroup);
        for (uint k = 0; k < 16u; ++k) {
            acc = fma(As[lid.y][k], Bs[k][lid.x], acc);
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    C[gid.y * N + gid.x] = acc;
}

kernel void noop_touch(device float *buf [[buffer(0)]], uint gid [[thread_position_in_grid]]) {
    buf[gid] = buf[gid] + 1.0f;
}

struct VIn {
    float3 pos [[attribute(0)]];
    float3 nrm [[attribute(1)]];
    float2 uv  [[attribute(2)]];
};

struct VOut {
    float4 pos [[position]];
    float3 nrm;
    float3 world;
    float2 uv;
};

struct Uniforms {
    float4x4 mvp;
    float4x4 model;
    float4 lightDir;
    float4 eyePos;
};

vertex VOut raster_vs(VIn in [[stage_in]], constant Uniforms &u [[buffer(1)]]) {
    VOut o;
    float4 wp = u.model * float4(in.pos, 1.0f);
    o.pos = u.mvp * float4(in.pos, 1.0f);
    o.world = wp.xyz;
    o.nrm = normalize((u.model * float4(in.nrm, 0.0f)).xyz);
    o.uv = in.uv;
    return o;
}

fragment float4 raster_fs(VOut in [[stage_in]],
                          constant Uniforms &u [[buffer(1)]],
                          texture2d<float> tex [[texture(0)]],
                          sampler smp [[sampler(0)]]) {
    float3 N = normalize(in.nrm);
    float3 L1 = normalize(u.lightDir.xyz);
    float3 L2 = normalize(float3(-0.6f, 0.7f, 0.4f));
    float3 V = normalize(u.eyePos.xyz - in.world);
    float3 H1 = normalize(L1 + V);
    float3 H2 = normalize(L2 + V);
    float3 albedo = tex.sample(smp, in.uv).rgb;
    float diff1 = max(dot(N, L1), 0.0f);
    float diff2 = max(dot(N, L2), 0.0f) * 0.45f;
    float spec1 = pow(max(dot(N, H1), 0.0f), 32.0f) * 0.5f;
    float spec2 = pow(max(dot(N, H2), 0.0f), 16.0f) * 0.25f;
    float fresnel = pow(1.0f - max(dot(N, V), 0.0f), 3.0f) * 0.2f;
    float3 col = albedo * (0.15f + diff1 + diff2) + float3(spec1 + spec2 + fresnel);
    return float4(col, 1.0f);
}
)MSL";

struct RasterVertex {
    float px, py, pz;
    float nx, ny, nz;
    float u, v;
};

struct RasterUniforms {
    float mvp[16];
    float model[16];
    float lightDir[4];
    float eyePos[4];
};

static void matMul(float out[16], const float a[16], const float b[16]) {
    float r[16] = {};
    for (int c = 0; c < 4; ++c)
        for (int i = 0; i < 4; ++i)
            for (int k = 0; k < 4; ++k)
                r[c * 4 + i] += a[k * 4 + i] * b[c * 4 + k];
    memcpy(out, r, sizeof(r));
}

static void matPersp(float m[16], float fovy, float aspect, float zn, float zf) {
    memset(m, 0, 64);
    float f = 1.0f / tanf(fovy * 0.5f);
    m[0] = f / aspect; m[5] = f;
    m[10] = zf / (zn - zf); m[11] = -1.0f;
    m[14] = (zn * zf) / (zn - zf);
}

static void matRotY(float m[16], float ang, float tz) {
    memset(m, 0, 64);
    float c = cosf(ang), s = sinf(ang);
    m[0] = c; m[2] = -s; m[5] = 1.0f; m[8] = s; m[10] = c; m[14] = tz; m[15] = 1.0f;
}

struct GpuCtx {
    id<MTLDevice> dev = nil;
    id<MTLCommandQueue> q = nil;
    id<MTLLibrary> lib = nil;
    id<MTLComputePipelineState> psoFp32 = nil;
    id<MTLComputePipelineState> psoFp16 = nil;
    id<MTLComputePipelineState> psoBwF4 = nil;
    id<MTLComputePipelineState> psoBwH4 = nil;
    id<MTLComputePipelineState> psoSgemm = nil;
    id<MTLComputePipelineState> psoNoop = nil;
    id<MTLRenderPipelineState> rpso = nil;
    id<MTLDepthStencilState> dss = nil;
    id<MTLBuffer> vbuf = nil;
    id<MTLBuffer> ibuf = nil;
    uint32_t indexCount = 0;
    id<MTLTexture> tex = nil;
    id<MTLSamplerState> smp = nil;
    id<MTLTexture> colorRT[3] = {nil, nil, nil};
    id<MTLTexture> depthRT[3] = {nil, nil, nil};
    double compileMs = 0.0;
};

static bool initGpuCtx(GpuCtx &g) {
    g.dev = MTLCreateSystemDefaultDevice();
    if (!g.dev) return false;
    g.q = [g.dev newCommandQueue];
    NSError *err = nil;
    uint64_t t0 = nowNs();
    g.lib = [g.dev newLibraryWithSource:kBenchMsl options:nil error:&err];
    uint64_t t1 = nowNs();
    g.compileMs = double(t1 - t0) * 1e-6;
    if (!g.lib) {
        fprintf(stderr, "MSL compile error: %s\n", err.localizedDescription.UTF8String);
        return false;
    }
    auto makeC = [&](NSString *name) -> id<MTLComputePipelineState> {
        id<MTLFunction> fn = [g.lib newFunctionWithName:name];
        if (!fn) return nil;
        NSError *e = nil;
        id<MTLComputePipelineState> p = [g.dev newComputePipelineStateWithFunction:fn error:&e];
        if (!p) fprintf(stderr, "PSO %s err: %s\n", name.UTF8String, e.localizedDescription.UTF8String);
        return p;
    };
    g.psoFp32 = makeC(@"alu_fp32");
    g.psoFp16 = makeC(@"alu_fp16");
    g.psoBwF4 = makeC(@"bw_float4");
    g.psoBwH4 = makeC(@"bw_half4");
    g.psoSgemm = makeC(@"sgemm_tiled");
    g.psoNoop = makeC(@"noop_touch");

    // 3D raster pipeline (1600x2560 offscreen BGRA8 + Depth32Float, ~72,000 tris across 3 overlapping curved grids)
    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
    vd.attributes[1].format = MTLVertexFormatFloat3; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
    vd.attributes[2].format = MTLVertexFormatFloat2; vd.attributes[2].offset = 24; vd.attributes[2].bufferIndex = 0;
    vd.layouts[0].stride = sizeof(RasterVertex);

    MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
    rpd.vertexFunction = [g.lib newFunctionWithName:@"raster_vs"];
    rpd.fragmentFunction = [g.lib newFunctionWithName:@"raster_fs"];
    rpd.vertexDescriptor = vd;
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    g.rpso = [g.dev newRenderPipelineStateWithDescriptor:rpd error:&err];

    MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
    dsd.depthCompareFunction = MTLCompareFunctionLess;
    dsd.depthWriteEnabled = YES;
    g.dss = [g.dev newDepthStencilStateWithDescriptor:dsd];

    // Procedural 3-layer undulating mesh: 3 layers * (110x110 quads * 2 tris) = 72,600 triangles, ~2.5x screen overdraw
    const int G = 110, L = 3;
    std::vector<RasterVertex> verts;
    std::vector<uint32_t> inds;
    verts.reserve(size_t(L) * (G + 1) * (G + 1));
    inds.reserve(size_t(L) * G * G * 6);
    for (int l = 0; l < L; ++l) {
        uint32_t base = uint32_t(verts.size());
        float zOff = -0.35f * float(l);
        for (int y = 0; y <= G; ++y) {
            for (int x = 0; x <= G; ++x) {
                float u = float(x) / float(G), v = float(y) / float(G);
                float px = (u * 2.0f - 1.0f) * 1.45f;
                float py = (v * 2.0f - 1.0f) * 2.10f;
                float pz = zOff + 0.14f * sinf(px * 4.5f + float(l)) * cosf(py * 4.5f);
                float nx = -0.63f * cosf(px * 4.5f + float(l)) * cosf(py * 4.5f);
                float ny =  0.63f * sinf(px * 4.5f + float(l)) * sinf(py * 4.5f);
                float nz = 1.0f;
                float inv = 1.0f / sqrtf(nx * nx + ny * ny + nz * nz);
                verts.push_back({px, py, pz, nx * inv, ny * inv, nz * inv, u * 4.0f, v * 4.0f});
            }
        }
        for (int y = 0; y < G; ++y) {
            for (int x = 0; x < G; ++x) {
                uint32_t i0 = base + uint32_t(y * (G + 1) + x);
                uint32_t i1 = i0 + 1;
                uint32_t i2 = i0 + uint32_t(G + 1);
                uint32_t i3 = i2 + 1;
                inds.push_back(i0); inds.push_back(i2); inds.push_back(i1);
                inds.push_back(i1); inds.push_back(i2); inds.push_back(i3);
            }
        }
    }
    g.vbuf = [g.dev newBufferWithBytes:verts.data() length:verts.size() * sizeof(RasterVertex) options:MTLResourceStorageModeShared];
    g.ibuf = [g.dev newBufferWithBytes:inds.data() length:inds.size() * sizeof(uint32_t) options:MTLResourceStorageModeShared];
    g.indexCount = uint32_t(inds.size());

    // 1024x1024 procedural albedo texture
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:1024 height:1024 mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead;
    g.tex = [g.dev newTextureWithDescriptor:td];
    std::vector<uint32_t> pix(1024 * 1024);
    for (uint32_t y = 0; y < 1024; ++y)
        for (uint32_t x = 0; x < 1024; ++x) {
            uint8_t r = uint8_t(((x ^ y) & 0xffu));
            uint8_t gg = uint8_t(((x + y) >> 1) & 0xffu);
            uint8_t b = uint8_t(((x * 3 + y * 5) >> 2) & 0xffu);
            pix[y * 1024 + x] = 0xff000000u | (uint32_t(b) << 16) | (uint32_t(gg) << 8) | r;
        }
    [g.tex replaceRegion:MTLRegionMake2D(0, 0, 1024, 1024) mipmapLevel:0 withBytes:pix.data() bytesPerRow:1024 * 4];

    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = MTLSamplerMinMagFilterLinear;
    sd.magFilter = MTLSamplerMinMagFilterLinear;
    sd.sAddressMode = MTLSamplerAddressModeRepeat;
    sd.tAddressMode = MTLSamplerAddressModeRepeat;
    g.smp = [g.dev newSamplerStateWithDescriptor:sd];

    for (int i = 0; i < 3; ++i) {
        MTLTextureDescriptor *cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:1600 height:2560 mipmapped:NO];
        cd.usage = MTLTextureUsageRenderTarget;
        cd.storageMode = MTLStorageModePrivate;
        g.colorRT[i] = [g.dev newTextureWithDescriptor:cd];

        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                                                      width:1600 height:2560 mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget;
        dd.storageMode = MTLStorageModePrivate;
        g.depthRT[i] = [g.dev newTextureWithDescriptor:dd];
    }
    return g.psoFp32 && g.psoBwF4 && g.rpso && g.colorRT[0];
}

static NSDictionary *runRaster3D(GpuCtx &g, double durationSec, bool doWarmup = true) {
    dispatch_semaphore_t inflight = dispatch_semaphore_create(3);
    std::vector<double> frameMs;
    frameMs.reserve(1024);

    float proj[16];
    matPersp(proj, 1.0f, 1600.0f / 2560.0f, 0.1f, 50.0f);

    // Warmup 5 frames
    for (int w = 0; doWarmup && w < 5; ++w) {
        @autoreleasepool {
            id<MTLCommandBuffer> cb = [g.q commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = g.colorRT[w % 3];
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.15, 0.25, 1.0);
            rp.depthAttachment.texture = g.depthRT[w % 3];
            rp.depthAttachment.loadAction = MTLLoadActionClear;
            rp.depthAttachment.storeAction = MTLStoreActionDontCare;
            rp.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:g.rpso];
            [enc setDepthStencilState:g.dss];
            [enc setVertexBuffer:g.vbuf offset:0 atIndex:0];
            RasterUniforms u{};
            matRotY(u.model, 0.1f * float(w), -3.2f);
            matMul(u.mvp, proj, u.model);
            u.lightDir[0] = 0.6f; u.lightDir[1] = 0.8f; u.lightDir[2] = 0.5f;
            u.eyePos[2] = 0.5f;
            [enc setVertexBytes:&u length:sizeof(u) atIndex:1];
            [enc setFragmentBytes:&u length:sizeof(u) atIndex:1];
            [enc setFragmentTexture:g.tex atIndex:0];
            [enc setFragmentSamplerState:g.smp atIndex:0];
            [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:g.indexCount
                             indexType:MTLIndexTypeUInt32 indexBuffer:g.ibuf indexBufferOffset:0];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
        }
    }

    uint64_t tStart = nowNs();
    uint64_t tEnd = tStart + uint64_t(durationSec * 1e9);
    int f = 0;
    pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_t *muPtr = &mu;
    std::vector<double> *frameMsPtr = &frameMs;
    while (nowNs() < tEnd) {
        dispatch_semaphore_wait(inflight, DISPATCH_TIME_FOREVER);
        @autoreleasepool {
            uint64_t fStart = nowNs();
            id<MTLCommandBuffer> cb = [g.q commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = g.colorRT[f % 3];
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.12, 0.22, 1.0);
            rp.depthAttachment.texture = g.depthRT[f % 3];
            rp.depthAttachment.loadAction = MTLLoadActionClear;
            rp.depthAttachment.storeAction = MTLStoreActionDontCare;
            rp.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:g.rpso];
            [enc setDepthStencilState:g.dss];
            [enc setVertexBuffer:g.vbuf offset:0 atIndex:0];
            RasterUniforms u{};
            matRotY(u.model, 0.02f * float(f), -3.2f);
            matMul(u.mvp, proj, u.model);
            u.lightDir[0] = 0.6f; u.lightDir[1] = 0.8f; u.lightDir[2] = 0.5f;
            u.eyePos[2] = 0.5f;
            [enc setVertexBytes:&u length:sizeof(u) atIndex:1];
            [enc setFragmentBytes:&u length:sizeof(u) atIndex:1];
            [enc setFragmentTexture:g.tex atIndex:0];
            [enc setFragmentSamplerState:g.smp atIndex:0];
            [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:g.indexCount
                             indexType:MTLIndexTypeUInt32 indexBuffer:g.ibuf indexBufferOffset:0];
            [enc endEncoding];
            [cb addCompletedHandler:^(id<MTLCommandBuffer> _Nonnull) {
                double ms = double(nowNs() - fStart) * 1e-6;
                pthread_mutex_lock(muPtr);
                frameMsPtr->push_back(ms);
                pthread_mutex_unlock(muPtr);
                dispatch_semaphore_signal(inflight);
            }];
            [cb commit];
            ++f;
        }
    }
    for (int i = 0; i < 3; ++i) dispatch_semaphore_wait(inflight, DISPATCH_TIME_FOREVER);
    uint64_t tDone = nowNs();
    for (int i = 0; i < 3; ++i) dispatch_semaphore_signal(inflight);
    double elapsed = double(tDone - tStart) * 1e-9;
    double fps = elapsed > 0 ? double(f) / elapsed : 0.0;
    std::sort(frameMs.begin(), frameMs.end());
    auto pct = [&](double p) {
        if (frameMs.empty()) return 0.0;
        size_t idx = size_t(p * double(frameMs.size() - 1));
        return frameMs[idx];
    };
    return @{
        @"frames": @(f),
        @"elapsed_s": @(elapsed),
        @"fps": @(fps),
        @"p50_ms": @(pct(0.50)),
        @"p95_ms": @(pct(0.95)),
        @"p99_ms": @(pct(0.99)),
        @"triangles": @(g.indexCount / 3),
        @"resolution": @"1600x2560",
    };
}

static NSDictionary *runGpuSuite(GpuCtx &g) {
    printf("[GPU] Device: %s (MSL compile: %.1f ms)\n", g.dev.name.UTF8String, g.compileMs);
    fflush(stdout);
    PerfSnap before = readPerfSnap();

    // 1. Metal FP32 ALU (batched 8 dispatches x 262,144 threads x 1024 iters x 32 FLOPs = 68.72 GFLOPs)
    const uint32_t aluThreads = 262144u;
    const uint32_t aluIters = 1024u;
    const uint32_t aluDispatches = 8u;
    id<MTLBuffer> bufF4 = [g.dev newBufferWithLength:size_t(aluThreads) * 16 options:MTLResourceStorageModeShared];
    auto runAlu = [&](id<MTLComputePipelineState> pso, id<MTLBuffer> buf, uint32_t iters, uint32_t disp) -> double {
        if (!pso) return 0.0;
        // Warmup 1 dispatch
        {
            id<MTLCommandBuffer> cb = [g.q commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:pso];
            [enc setBuffer:buf offset:0 atIndex:0];
            [enc setBytes:&iters length:4 atIndex:1];
            [enc dispatchThreads:MTLSizeMake(aluThreads, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
        }
        uint64_t t0 = nowNs();
        id<MTLCommandBuffer> cb = [g.q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:buf offset:0 atIndex:0];
        [enc setBytes:&iters length:4 atIndex:1];
        for (uint32_t d = 0; d < disp; ++d) {
            [enc dispatchThreads:MTLSizeMake(aluThreads, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
        }
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        uint64_t t1 = nowNs();
        double sec = double(t1 - t0) * 1e-9;
        // 4 accumulators * 4 lanes * 2 FLOPs (fma) = 32 FLOPs per iter per thread
        double gflops = (double(aluThreads) * double(iters) * 32.0 * double(disp)) / sec * 1e-9;
        return gflops;
    };

    double fp32Gflops = runAlu(g.psoFp32, bufF4, aluIters, aluDispatches);
    id<MTLBuffer> bufH4 = [g.dev newBufferWithLength:size_t(aluThreads) * 8 options:MTLResourceStorageModeShared];
    double fp16Gflops = runAlu(g.psoFp16, bufH4, aluIters * 2u, aluDispatches);

    // 2. Metal Global Memory Bandwidth (32 MiB src + 32 MiB dst, 16 batched dispatches = 1.024 GB)
    const size_t bwBytes = 32ULL * 1024 * 1024;
    auto runMemBw = [&](id<MTLComputePipelineState> pso, size_t elemBytes, MTLResourceOptions opts) -> double {
        if (!pso) return 0.0;
        id<MTLBuffer> s = [g.dev newBufferWithLength:bwBytes options:opts];
        id<MTLBuffer> d = [g.dev newBufferWithLength:bwBytes options:opts];
        uint32_t count = uint32_t(bwBytes / elemBytes);
        // Warmup
        {
            id<MTLCommandBuffer> cb = [g.q commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:pso];
            [enc setBuffer:s offset:0 atIndex:0];
            [enc setBuffer:d offset:0 atIndex:1];
            [enc dispatchThreads:MTLSizeMake(count, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
        }
        const int reps = 16;
        uint64_t t0 = nowNs();
        id<MTLCommandBuffer> cb = [g.q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:s offset:0 atIndex:0];
        [enc setBuffer:d offset:0 atIndex:1];
        for (int r = 0; r < reps; ++r) {
            [enc dispatchThreads:MTLSizeMake(count, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
        }
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        uint64_t t1 = nowNs();
        double sec = double(t1 - t0) * 1e-9;
        return (2.0 * double(bwBytes) * double(reps)) / sec * 1e-9;
    };
    double bwF4Private = runMemBw(g.psoBwF4, 16, MTLResourceStorageModePrivate);
    double bwF4Shared  = runMemBw(g.psoBwF4, 16, MTLResourceStorageModeShared);
    double bwH4Private = runMemBw(g.psoBwH4, 8,  MTLResourceStorageModePrivate);

    // 3. Tiled SGEMM 1024x1024 (8 dispatches in 1 CB)
    const uint32_t N = 1024u;
    id<MTLBuffer> matA = [g.dev newBufferWithLength:size_t(N) * N * 4 options:MTLResourceStorageModeShared];
    id<MTLBuffer> matB = [g.dev newBufferWithLength:size_t(N) * N * 4 options:MTLResourceStorageModeShared];
    id<MTLBuffer> matC = [g.dev newBufferWithLength:size_t(N) * N * 4 options:MTLResourceStorageModeShared];
    {
        float *pa = static_cast<float *>(matA.contents), *pb = static_cast<float *>(matB.contents);
        for (uint32_t i = 0; i < N * N; ++i) { pa[i] = 0.01f; pb[i] = 0.02f; }
    }
    double sgemmGflops = 0.0;
    float sgemmCheck = 0.0f;
    if (g.psoSgemm) {
        auto runGemm = [&](int reps) -> double {
            uint64_t t0 = nowNs();
            id<MTLCommandBuffer> cb = [g.q commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:g.psoSgemm];
            [enc setBuffer:matA offset:0 atIndex:0];
            [enc setBuffer:matB offset:0 atIndex:1];
            [enc setBuffer:matC offset:0 atIndex:2];
            [enc setBytes:&N length:4 atIndex:3];
            for (int r = 0; r < reps; ++r) {
                [enc dispatchThreads:MTLSizeMake(N, N, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
            }
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            uint64_t t1 = nowNs();
            return (2.0 * double(N) * double(N) * double(N) * double(reps)) / (double(t1 - t0) * 1e-9) * 1e-9;
        };
        (void)runGemm(1);
        sgemmGflops = runGemm(8);
        sgemmCheck = static_cast<float *>(matC.contents)[0]; // expected: 1024 * 0.01 * 0.02 = 0.2048
    }

    // 4. Dispatch & Submit Latency (batched independent vs RAW vs sync-warm vs sync-cold-IFPC)
    id<MTLBuffer> tinyBufs[8];
    for (int i = 0; i < 8; ++i) tinyBufs[i] = [g.dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    double batchedIndUs = 0.0, syncWarmUs = 0.0, syncColdUs = 0.0;
    if (g.psoNoop) {
        // Batched 200 independent dispatches in 1 CB
        uint64_t t0 = nowNs();
        id<MTLCommandBuffer> cb = [g.q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:g.psoNoop];
        for (int i = 0; i < 200; ++i) {
            [enc setBuffer:tinyBufs[i & 7] offset:0 atIndex:0];
            [enc dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        }
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        uint64_t t1 = nowNs();
        batchedIndUs = double(t1 - t0) * 1e-3 / 200.0;

        // 40 sync warm submits
        t0 = nowNs();
        for (int i = 0; i < 40; ++i) {
            @autoreleasepool {
                id<MTLCommandBuffer> c = [g.q commandBuffer];
                id<MTLComputeCommandEncoder> e = [c computeCommandEncoder];
                [e setComputePipelineState:g.psoNoop];
                [e setBuffer:tinyBufs[0] offset:0 atIndex:0];
                [e dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [e endEncoding];
                [c commit];
                [c waitUntilCompleted];
            }
        }
        t1 = nowNs();
        syncWarmUs = double(t1 - t0) * 1e-3 / 40.0;

        // 10 sync cold submits (60 ms sleep between submits to trigger GMU IFPC collapse)
        double coldSumUs = 0.0;
        for (int i = 0; i < 10; ++i) {
            usleep(60000);
            @autoreleasepool {
                uint64_t s0 = nowNs();
                id<MTLCommandBuffer> c = [g.q commandBuffer];
                id<MTLComputeCommandEncoder> e = [c computeCommandEncoder];
                [e setComputePipelineState:g.psoNoop];
                [e setBuffer:tinyBufs[0] offset:0 atIndex:0];
                [e dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [e endEncoding];
                [c commit];
                [c waitUntilCompleted];
                coldSumUs += double(nowNs() - s0) * 1e-3;
            }
        }
        syncColdUs = coldSumUs / 10.0;
    }

    // 5. 3D Textured + Lit Rasterization (1600x2560, 72.6k tris, 4.0s)
    printf("[GPU] Running 1600x2560 3D Textured+Lit Rasterization (72.6k tris, 4s)...\n");
    fflush(stdout);
    NSDictionary *raster = runRaster3D(g, 4.0);
    PerfSnap after = readPerfSnap();

    printf("[GPU] FP32=%.1f GFLOPS | FP16=%.1f GFLOPS | BW(f4-priv)=%.2f BW(f4-shr)=%.2f BW(h4-priv)=%.2f GB/s | SGEMM1024=%.1f GFLOPS (chk=%.4f) | disp=%.1f us warm=%.0f us cold=%.0f us | 3D-1600x2560=%.2f FPS (p50=%.2f p99=%.2f ms)\n",
           fp32Gflops, fp16Gflops, bwF4Private, bwF4Shared, bwH4Private, sgemmGflops, sgemmCheck,
           batchedIndUs, syncWarmUs, syncColdUs,
           [raster[@"fps"] doubleValue], [raster[@"p50_ms"] doubleValue], [raster[@"p99_ms"] doubleValue]);
    fflush(stdout);

    return @{
        @"device": g.dev.name ?: @"unknown",
        @"msl_compile_ms": @(g.compileMs),
        @"fp32_gflops": @(fp32Gflops),
        @"fp16_gflops": @(fp16Gflops),
        @"bw_f4_private_gbs": @(bwF4Private),
        @"bw_f4_shared_gbs": @(bwF4Shared),
        @"bw_h4_private_gbs": @(bwH4Private),
        @"sgemm_1024_gflops": @(sgemmGflops),
        @"sgemm_check": @(sgemmCheck),
        @"dispatch_batched_ind_us": @(batchedIndUs),
        @"submit_sync_warm_us": @(syncWarmUs),
        @"submit_sync_cold_ifpc_us": @(syncColdUs),
        @"raster_3d": raster,
        @"perf_before": snapToDict(before),
        @"perf_after": snapToDict(after),
    };
}

// -------------------- SUSTAINED THERMAL SOAK --------------------

static NSDictionary *runThermalSoak(GpuCtx &g, int soakSec) {
    printf("[THERMAL] Running %ds continuous GPU 3D + 4T CPU combined thermal stress test...\n", soakSec);
    fflush(stdout);

    std::atomic<bool> stopFlag{false};
    std::atomic<uint64_t> cpuOps{0};
    auto cpuBurnFn = [](void *vp) -> void * {
        auto *pair = static_cast<std::pair<std::atomic<bool> *, std::atomic<uint64_t> *> *>(vp);
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
        double acc = 0.0;
        float seed = 1.0f;
        while (!pair->first->load(std::memory_order_relaxed)) {
            acc += kernelFp32Fma(400000ULL, seed);
            seed += 0.01f;
            pair->second->fetch_add(400000ULL * 64ULL, std::memory_order_relaxed);
        }
        gSink += acc;
        return nullptr;
    };
    std::pair<std::atomic<bool> *, std::atomic<uint64_t> *> burnCtx{&stopFlag, &cpuOps};
    pthread_t burnTh[4];
    for (int i = 0; i < 4; ++i) pthread_create(&burnTh[i], nullptr, cpuBurnFn, &burnCtx);

    NSMutableArray *samples = [NSMutableArray arrayWithCapacity:soakSec];
    double maxCpuC = 0.0, maxGpuC = 0.0, maxBattC = 0.0;
    double first10Fps = 0.0, last10Fps = 0.0;
    int first10N = 0, last10N = 0;
    int minGpuLvlSeen = 99, maxGpuTsteps = 0, maxThermLvl = 0;

    for (int sec = 1; sec <= soakSec; ++sec) {
        uint64_t ops0 = cpuOps.load(std::memory_order_relaxed);
        uint64_t t0 = nowNs();
        NSDictionary *r = runRaster3D(g, 1.0, sec == 1);
        double dtSec = double(nowNs() - t0) * 1e-9;
        uint64_t ops1 = cpuOps.load(std::memory_order_relaxed);
        PerfSnap sp = readPerfSnap();

        double fps = [r[@"fps"] doubleValue];
        double cpuGflops = dtSec > 0 ? (double(ops1 - ops0) / dtSec * 1e-9) : 0.0;
        double peakCpu = std::max({sp.d_temp[0], sp.d_temp[1], sp.d_temp[2], sp.d_temp[3]});
        maxCpuC = std::max(maxCpuC, peakCpu);
        maxGpuC = std::max(maxGpuC, sp.gpu_temp);
        maxBattC = std::max(maxBattC, sp.batt_temp);
        if (sp.gpu_lvl >= 0) minGpuLvlSeen = std::min(minGpuLvlSeen, sp.gpu_lvl);
        maxGpuTsteps = std::max(maxGpuTsteps, sp.gpu_tsteps);
        maxThermLvl = std::max(maxThermLvl, sp.therm_lvl);

        if (sec <= 10) { first10Fps += fps; first10N++; }
        if (sec > soakSec - 10) { last10Fps += fps; last10N++; }

        [samples addObject:@{
            @"t_s": @(sec),
            @"gpu_fps": @(fps),
            @"gpu_p99_ms": r[@"p99_ms"],
            @"cpu_4t_gflops": @(cpuGflops),
            @"cpu_max_c": @(peakCpu),
            @"gpu_c": @(sp.gpu_temp),
            @"batt_c": @(sp.batt_temp),
            @"d2_mhz": @(sp.d_mhz[2]),
            @"d3_mhz": @(sp.d_mhz[3]),
            @"gpu_lvl": @(sp.gpu_lvl),
            @"gpu_mhz": @(sp.gpu_mhz),
            @"gpu_tsteps": @(sp.gpu_tsteps),
            @"therm_lvl": @(sp.therm_lvl),
        }];
        if (sec == 1 || (sec % 10) == 0 || sec == soakSec) {
            printf("  [t=%2ds] 3D=%.1f FPS (p99=%.1fms) | 4T=%.1f GFLOPS | CPU=%.1fC GPU=%.1fC(lvl=%d %dMHz ts=%d) Batt=%.1fC | mTPL=%d\n",
                   sec, fps, [r[@"p99_ms"] doubleValue], cpuGflops,
                   peakCpu, sp.gpu_temp, sp.gpu_lvl, sp.gpu_mhz, sp.gpu_tsteps, sp.batt_temp, sp.therm_lvl);
            fflush(stdout);
        }
    }
    stopFlag.store(true, std::memory_order_relaxed);
    for (int i = 0; i < 4; ++i) pthread_join(burnTh[i], nullptr);

    double avgFirst = first10N ? first10Fps / first10N : 0.0;
    double avgLast  = last10N  ? last10Fps / last10N   : 0.0;
    double sustainPct = avgFirst > 0 ? (avgLast / avgFirst * 100.0) : 0.0;

    printf("[THERMAL] Summary (%ds): first10=%.1f FPS -> last10=%.1f FPS (sustain=%.1f%%) | peaks: CPU=%.1fC GPU=%.1fC Batt=%.1fC | min_gpu_lvl=%d tsteps=%d max_mTPL=%d\n",
           soakSec, avgFirst, avgLast, sustainPct, maxCpuC, maxGpuC, maxBattC, minGpuLvlSeen, maxGpuTsteps, maxThermLvl);
    fflush(stdout);

    return @{
        @"duration_s": @(soakSec),
        @"first10_fps": @(avgFirst),
        @"last10_fps": @(avgLast),
        @"sustainability_pct": @(sustainPct),
        @"peak_cpu_c": @(maxCpuC),
        @"peak_gpu_c": @(maxGpuC),
        @"peak_batt_c": @(maxBattC),
        @"min_gpu_lvl": @(minGpuLvlSeen),
        @"max_gpu_tsteps": @(maxGpuTsteps),
        @"max_therm_lvl": @(maxThermLvl),
        @"timeline": samples,
    };
}

// -------------------- IDLE INTERRUPT RATES --------------------

struct IrqSnap {
    uint64_t ns = 0;
    uint64_t timer = 0;
    uint64_t ipi = 0;
};

// Interrupt counts since boot, summed over all CPUs. Read-only, needs no root.
static bool readIrqSnap(IrqSnap &s) {
    natural_t ncpu = 0;
    processor_info_array_t info = nullptr;
    mach_msg_type_number_t n = 0;
    if (host_processor_info(mach_host_self(), PROCESSOR_CPU_STAT64, &ncpu, &info, &n) != KERN_SUCCESS) return false;
    s = IrqSnap{};
    s.ns = nowNs();
    const auto *cpu = reinterpret_cast<const processor_cpu_stat64_data_t *>(info);
    for (natural_t i = 0; i < ncpu; ++i) {
        s.timer += cpu[i].timer_cnt;
        s.ipi += cpu[i].ipi_cnt;
    }
    vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(info), n * sizeof(integer_t));
    return true;
}

// The 5 s settle and 5 x 10 s windows are fixed so that reports stay comparable. When comparing
// kernels, also match lock state, power source and uptime_s: with the screen locked, one TB321FU
// boot fell from ~1000 timer interrupts/s at 141 s to ~560/s at 270-750 s and ~385/s at 2.2 h.
// Repeat over several boots; one boot per kernel cannot separate a change from boot-to-boot
// variation. The rates name no interrupt source and are not a power measurement.
static NSDictionary *runIdleSuite() {
    const int windows = 5;
    timeval boot = {};
    size_t len = sizeof(boot);
    sysctlbyname("kern.boottime", &boot, &len, nullptr, 0);
    const long uptime = time(nullptr) - boot.tv_sec;

    printf("[IDLE] uptime=%lds, settling 5s, then %d x 10s windows. Leave the device untouched...\n", uptime, windows);
    fflush(stdout);
    sleep(5);

    IrqSnap snap[windows + 1];
    for (int i = 0; i <= windows; ++i) {
        if (i) sleep(10);
        if (!readIrqSnap(snap[i])) return nil;
    }

    NSMutableArray *samples = [NSMutableArray arrayWithCapacity:windows];
    double timer[windows], ipi[windows];
    for (int i = 0; i < windows; ++i) {
        const double sec = double(snap[i + 1].ns - snap[i].ns) * 1e-9;
        timer[i] = double(snap[i + 1].timer - snap[i].timer) / sec;
        ipi[i] = double(snap[i + 1].ipi - snap[i].ipi) / sec;
        printf("  [%d/%d] %.3fs timer=%.1f/s ipi=%.1f/s\n", i + 1, windows, sec, timer[i], ipi[i]);
        [samples addObject:@{@"interval_s": @(sec), @"timer_per_s": @(timer[i]), @"ipi_per_s": @(ipi[i])}];
    }
    std::sort(timer, timer + windows);
    std::sort(ipi, ipi + windows);
    printf("[IDLE] median timer=%.1f/s (%.1f-%.1f) ipi=%.1f/s\n",
           timer[windows / 2], timer[0], timer[windows - 1], ipi[windows / 2]);

    return @{
        @"uptime_s": @(uptime),
        @"timer_per_s_median": @(timer[windows / 2]),
        @"ipi_per_s_median": @(ipi[windows / 2]),
        @"windows": samples,
    };
}

} // namespace

int main(int argc, char **argv) {
    @autoreleasepool {
        std::string suite = "all";
        std::string jsonOut;
        int soakSec = 30;
        uint64_t warmupMs = 300;
        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--suite") == 0 && i + 1 < argc) suite = argv[++i];
            else if (strcmp(argv[i], "--json") == 0 && i + 1 < argc) jsonOut = argv[++i];
            else if (strcmp(argv[i], "--soak-sec") == 0 && i + 1 < argc) soakSec = atoi(argv[++i]);
            else if (strcmp(argv[i], "--warmup-ms") == 0 && i + 1 < argc) warmupMs = strtoull(argv[++i], nullptr, 10);
            else if (strcmp(argv[i], "--quick") == 0) { suite = "quick"; soakSec = 20; warmupMs = 150; }
        }

        PerfSnap pre = readPerfSnap();
        NSDictionary *envInfo = @{
            @"osversion": @(sysctlStr("kern.osversion").c_str()),
            @"build_id": @(sysctlStr("kern.tb321fu.build_id").c_str()),
            @"osproductversion": @(sysctlStr("kern.osproductversion").c_str()),
            @"model": @(sysctlStr("hw.model").c_str()),
            @"brand": @(sysctlStr("machdep.cpu.brand_string").c_str()),
            @"ncpu": @(sysctlInt64("hw.ncpu")),
            @"memsize": @(sysctlInt64("hw.memsize")),
            @"perflevel0_cpus": @(sysctlInt64("hw.perflevel0.physicalcpu")),
            @"perflevel1_cpus": @(sysctlInt64("hw.perflevel1.physicalcpu")),
            @"perflevel0_l2": @(sysctlInt64("hw.perflevel0.l2cachesize")),
            @"perflevel1_l2": @(sysctlInt64("hw.perflevel1.l2cachesize")),
            @"feat_aes": @(sysctlInt64("hw.optional.arm.FEAT_AES")),
            @"feat_sha256": @(sysctlInt64("hw.optional.arm.FEAT_SHA256")),
            @"bootargs": redactedBootargs(),
        };

        NSMutableDictionary *report = [NSMutableDictionary dictionary];
        report[@"schema_version"] = @1;
        report[@"env"] = envInfo;
        report[@"preflight"] = snapToDict(pre);

        GpuCtx gctx{};
        bool gpuOk = false;
        if (suite == "all" || suite == "gpu" || suite == "thermal" || suite == "quick") {
            gpuOk = initGpuCtx(gctx);
            if (!gpuOk) fprintf(stderr, "[ERROR] Failed to init Metal GpuCtx\n");
        }

        if (suite == "all" || suite == "cpu" || suite == "quick") {
            report[@"cpu"] = runCpuSuite(warmupMs);
        }
        if ((suite == "all" || suite == "gpu" || suite == "quick") && gpuOk) {
            report[@"gpu"] = runGpuSuite(gctx);
        }
        if ((suite == "all" || suite == "thermal" || suite == "quick") && gpuOk && soakSec > 0) {
            report[@"thermal_soak"] = runThermalSoak(gctx, soakSec);
        }
        if (suite == "idle") {
            report[@"idle"] = runIdleSuite();
            if (!report[@"idle"]) fprintf(stderr, "[ERROR] Interrupt counters unavailable\n");
        }

        report[@"postflight"] = snapToDict(readPerfSnap());

        if (!jsonOut.empty()) {
            NSError *jerr = nil;
            NSData *jd = [NSJSONSerialization dataWithJSONObject:report
                                                         options:NSJSONWritingPrettyPrinted | NSJSONWritingSortedKeys
                                                           error:&jerr];
            if (jd) {
                [jd writeToFile:@(jsonOut.c_str()) atomically:YES];
                printf("[OK] Wrote JSON report -> %s\n", jsonOut.c_str());
            }
        }
        // Without its counters an idle run has no result, so scripts must not see success.
        return suite == "idle" && !report[@"idle"] ? 1 : 0;
    }
}
