/*
 * cpu.c - runtime CPU feature detection
 * Copyright (c) 2026, the yah264 authors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "cpu.h"
#include "env.h"
#include <string.h>
#include <unistd.h>              /* sysconf, the portable core count */
#if defined(__APPLE__)
#  include <sys/sysctl.h>        /* hw.nperflevels, for the asymmetric budget */
#endif
#if defined(__linux__)
#  include <sched.h>             /* sched_getaffinity */
#endif
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>

#if defined(__x86_64__) || defined(_M_X64)
#include <cpuid.h>

static uint32_t detect_x86(void)
{
    uint32_t flags = 0;
    unsigned a, b, c, d;

    if (!__get_cpuid(1, &a, &b, &c, &d))
        return 0;
    if (d & (1u << 26)) flags |= Y264_CPU_SSE2;
    if (c & (1u << 9))  flags |= Y264_CPU_SSSE3;
    if ((c & (1u << 19)) && (c & (1u << 20))) flags |= Y264_CPU_SSE4;   /* 4.1 & 4.2 */
    int have_osxsave = (c & (1u << 27)) != 0;
    int have_avx     = (c & (1u << 28)) != 0;
    if (c & (1u << 12)) flags |= Y264_CPU_FMA3;

    /* AVX and beyond need OS support for the wider register state (XCR0). */
    int ymm_ok = 0, zmm_ok = 0;
    if (have_osxsave) {
        uint32_t xcr0_lo, xcr0_hi;
        __asm__ volatile("xgetbv" : "=a"(xcr0_lo), "=d"(xcr0_hi) : "c"(0));
        ymm_ok = (xcr0_lo & 0x6) == 0x6;            /* XMM + YMM */
        zmm_ok = (xcr0_lo & 0xe6) == 0xe6;          /* + opmask, ZMM hi16, ZMM */
    }
    if (have_avx && ymm_ok)
        flags |= Y264_CPU_AVX;

    if (__get_cpuid_count(7, 0, &a, &b, &c, &d)) {
        if ((flags & Y264_CPU_AVX) && (b & (1u << 5)))
            flags |= Y264_CPU_AVX2;
        if (b & (1u << 8))
            flags |= Y264_CPU_BMI2;
        if (zmm_ok) {
            if (b & (1u << 16)) flags |= Y264_CPU_AVX512F;
            if (b & (1u << 30)) flags |= Y264_CPU_AVX512BW;
            if (b & (1u << 31)) flags |= Y264_CPU_AVX512VL;
        }
        /* AVX-VNNI (the AVX-encoded VNNI, distinct from AVX-512 VNNI) sits in
 * CPUID.(EAX=7,ECX=1):EAX bit 4. */
        unsigned a1, b1, c1, d1;
        if (__get_cpuid_count(7, 1, &a1, &b1, &c1, &d1)) {
            if (a1 & (1u << 4))
                flags |= Y264_CPU_AVXVNNI;
        }
    }
    return flags;
}
#endif /* x86 */

#if defined(__aarch64__) || defined(_M_ARM64)
#if defined(__APPLE__)
#include <sys/sysctl.h>

static int sysctl_flag(const char *name)
{
    int value = 0;
    size_t len = sizeof(value);
    if (sysctlbyname(name, &value, &len, NULL, 0) != 0)
        return 0;
    return value != 0;
}

static uint32_t detect_arm(void)
{
    uint32_t flags = Y264_CPU_NEON;   /* mandatory on aarch64 */
    if (sysctl_flag("hw.optional.arm.FEAT_DotProd"))
        flags |= Y264_CPU_DOTPROD;
    if (sysctl_flag("hw.optional.arm.FEAT_I8MM"))
        flags |= Y264_CPU_I8MM;
    return flags;
}
#else /* Linux / other aarch64 */
#include <sys/auxv.h>
#ifndef HWCAP_ASIMDDP
#define HWCAP_ASIMDDP (1 << 20)
#endif
#ifndef HWCAP2_I8MM
#define HWCAP2_I8MM (1 << 13)
#endif
#ifndef HWCAP_SVE
#define HWCAP_SVE (1 << 22)
#endif
#ifndef HWCAP2_SVE2
#define HWCAP2_SVE2 (1 << 1)
#endif
#if Y264_HAVE_SVE
int y264_sve_cntb(void);   /* src/dsp/arm/metrics_sve.c, built for SVE */
#endif

static uint32_t detect_arm(void)
{
    uint32_t flags = Y264_CPU_NEON;
    unsigned long hw = getauxval(AT_HWCAP);
    unsigned long hw2 = getauxval(AT_HWCAP2);
    if (hw & HWCAP_ASIMDDP)
        flags |= Y264_CPU_DOTPROD;
    if (hw2 & HWCAP2_I8MM)
        flags |= Y264_CPU_I8MM;
    if (hw & HWCAP_SVE) {
        flags |= Y264_CPU_SVE;
        if (hw2 & HWCAP2_SVE2)
            flags |= Y264_CPU_SVE2;
#if Y264_HAVE_SVE
        /* the vector length the kernels will see, read by an SVE instruction
         * and only once the hwcap has said the instruction exists */
        if (y264_sve_cntb() >= 32)
            flags |= Y264_CPU_SVE256;
#endif
    }
    return flags;
}
#endif
#endif /* aarch64 */

/* Detected once, under pthread_once; published through the release store on
 * y264_cpu_ready_ that the inline fast path in cpu.h acquires. The old
 * `if (done) return cached;` guard was a data race on first use; this keeps
 * pthread_once as the slow-path arbiter while the settled fast path is one
 * inlined load + branch. */
uint32_t y264_cpu_cached_;
uint32_t y264_asm_off_;
_Atomic int y264_cpu_ready_;
static pthread_once_t g_cpu_once = PTHREAD_ONCE_INIT;

static uint32_t parse_asm_off(const char *s)
{
    static const struct { const char *name; uint32_t bit; } tbl[] = {
        { "pixel", Y264_ASM_PIXEL }, { "dct", Y264_ASM_DCT },
        { "quant", Y264_ASM_QUANT }, { "mc", Y264_ASM_MC },
        { "hpel", Y264_ASM_HPEL },   { "pred", Y264_ASM_PRED },
        { "deblock", Y264_ASM_DEBLOCK }, { "ssd", Y264_ASM_SSD },
        { "scan", Y264_ASM_SCAN },
        { "all", Y264_ASM_ALL },
    };
    uint32_t off = 0;
    while (*s) {
        while (*s == ',' || *s == ' ')
            s++;
        size_t n = 0;
        while (s[n] && s[n] != ',' && s[n] != ' ')
            n++;
        for (size_t i = 0; i < sizeof(tbl) / sizeof(tbl[0]); i++)
            if (n == strlen(tbl[i].name) && !strncmp(s, tbl[i].name, n))
                off |= tbl[i].bit;
        s += n;
    }
    return off;
}

/* Y264_SIMD_FORCE=none|sse4|avx2|avx512|neon|sve128|sve|sve2 -- run ONE binary at a lower tier by
 * clearing the feature bits above the named one, so an AVX2 box can be asked
 * what the SSE4.2 build would have done without being rebuilt. That makes the
 * tier an A/B axis, with YAH264_NO_ASM=1 as the control column, instead of a
 * second build directory. It is also the axis the x86 identity cmp runs on:
 * the output must not move across it, because every kernel is bit-exact with
 * its C reference.
 *
 * `none` clears everything, on any architecture, and is the twin of
 * YAH264_NO_ASM. The three x86 tier names clear only x86 bits, so on aarch64
 * they are inert rather than wrong: there is one NEON tier and nothing above
 * it to cap. An unrecognised value changes nothing on purpose -- this is
 * measurement scaffolding, and a typo that silently dropped to C would be read
 * as a result. Returns the bits to CLEAR. */
static uint32_t parse_simd_force(const char *s)
{
    const uint32_t above_avx2 =
        Y264_CPU_AVX512F | Y264_CPU_AVX512BW | Y264_CPU_AVX512VL |
        Y264_CPU_AVXVNNI;
    const uint32_t above_sse4 =
        above_avx2 | Y264_CPU_AVX | Y264_CPU_AVX2 | Y264_CPU_FMA3 |
        Y264_CPU_BMI2;
    if (!strcmp(s, "none"))   return 0xffffffffu;
    if (!strcmp(s, "sse4"))   return above_sse4;
    if (!strcmp(s, "avx2"))   return above_avx2;
    if (!strcmp(s, "avx512")) return 0;
    /* The aarch64 names, inert on x86-64 for the same reason: `neon` drops
     * every SVE kernel, `sve128` keeps SVE but dispatches as a 128-bit part
     * would (the A/B a 256-bit box needs to price its width), `sve` drops
     * SVE2 only, `sve2` caps nothing. */
    if (!strcmp(s, "neon"))   return Y264_CPU_SVE | Y264_CPU_SVE2 | Y264_CPU_SVE256;
    if (!strcmp(s, "sve128")) return Y264_CPU_SVE256;
    if (!strcmp(s, "sve"))    return Y264_CPU_SVE2;
    if (!strcmp(s, "sve2"))   return 0;
    return 0;
}

static void cpu_detect_once(void)
{
#if defined(__x86_64__) || defined(_M_X64)
    y264_cpu_cached_ = detect_x86();
#elif defined(__aarch64__) || defined(_M_ARM64)
    y264_cpu_cached_ = detect_arm();
#else
    y264_cpu_cached_ = 0;
#endif
    const char *force = y264_env("Y264_SIMD_FORCE");
    if (force)
        y264_cpu_cached_ &= ~parse_simd_force(force);
    if (y264_env("YAH264_NO_ASM"))       /* measurement hook: force scalar C */
        y264_cpu_cached_ = 0;
    const char *off = y264_env("Y264_ASM_OFF");
    y264_asm_off_ = off ? parse_asm_off(off) : 0;
    atomic_store_explicit(&y264_cpu_ready_, 1, memory_order_release);
}
uint32_t y264_cpu_detect_slow(void)
{
    pthread_once(&g_cpu_once, cpu_detect_once);
    return y264_cpu_cached_;
}

void y264_cpu_name(uint32_t flags, char *buf, int size)
{
    static const struct { uint32_t bit; const char *name; } tbl[] = {
        { Y264_CPU_SSE2, "sse2" }, { Y264_CPU_SSSE3, "ssse3" },
        { Y264_CPU_SSE4, "sse4" }, { Y264_CPU_AVX, "avx" },
        { Y264_CPU_AVX2, "avx2" }, { Y264_CPU_FMA3, "fma3" },
        { Y264_CPU_BMI2, "bmi2" }, { Y264_CPU_AVX512F, "avx512f" },
        { Y264_CPU_AVX512BW, "avx512bw" }, { Y264_CPU_AVX512VL, "avx512vl" },
        { Y264_CPU_AVXVNNI, "avxvnni" }, { Y264_CPU_NEON, "neon" },
        { Y264_CPU_DOTPROD, "dotprod" }, { Y264_CPU_I8MM, "i8mm" },
        { Y264_CPU_SVE, "sve" }, { Y264_CPU_SVE2, "sve2" },
        { Y264_CPU_SVE256, "sve256" },
    };
    buf[0] = '\0';
    int off = 0;
    for (size_t i = 0; i < sizeof(tbl) / sizeof(tbl[0]); i++) {
        if (!(flags & tbl[i].bit))
            continue;
        int n = snprintf(buf + off, size - off, "%s%s",
                         off ? " " : "", tbl[i].name);
        if (n < 0 || n >= size - off)
            break;
        off += n;
    }
    if (off == 0)
        snprintf(buf, size, "scalar");
}

static int quota_cpus_(long long quota, long long period)
{
    if (quota <= 0 || period <= 0)
        return 0;
    long long n = quota / period + (quota % period != 0);
    return n > 65536 ? 65536 : (int)n;
}

int y264_cgroup2_cpus(const char *cpu_max)
{
    long long q, p;
    return sscanf(cpu_max, "%lld %lld", &q, &p) == 2 ? quota_cpus_(q, p) : 0;
}

int y264_cgroup1_cpus(const char *cfs_quota, const char *cfs_period)
{
    long long q, p;
    if (sscanf(cfs_quota, "%lld", &q) != 1 || sscanf(cfs_period, "%lld", &p) != 1)
        return 0;
    return quota_cpus_(q, p);
}

#if defined(__linux__)
static int read_small_(const char *path, char *buf, size_t size)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    size_t n = fread(buf, 1, size - 1, f);
    fclose(f);
    buf[n] = '\0';
    return n > 0;
}

/* smallest limit from dir up to root; 0 = none */
static int cgroup_walk_(char *dir, size_t root_len, int v2)
{
    int best = 0;
    for (;;) {
        char path[4200], a[64], b[64];
        int n = 0;
        if (v2) {
            snprintf(path, sizeof(path), "%s/cpu.max", dir);
            if (read_small_(path, a, sizeof(a)))
                n = y264_cgroup2_cpus(a);
        } else {
            snprintf(path, sizeof(path), "%s/cpu.cfs_quota_us", dir);
            if (read_small_(path, a, sizeof(a))) {
                snprintf(path, sizeof(path), "%s/cpu.cfs_period_us", dir);
                if (read_small_(path, b, sizeof(b)))
                    n = y264_cgroup1_cpus(a, b);
            }
        }
        if (n > 0 && (!best || n < best))
            best = n;
        char *slash = strrchr(dir, '/');
        if (!slash || (size_t)(slash - dir) < root_len)
            return best;
        *slash = '\0';
    }
}

/* CPU quota of this process's cgroup, v2 and v1; 0 = unlimited or unknown */
static int cgroup_cpus_(void)
{
    FILE *f = fopen("/proc/self/cgroup", "r");
    if (!f)
        return 0;
    char line[4096], dir[4096];
    int best = 0;
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\n")] = '\0';
        char *ctl = strchr(line, ':');
        char *cg = ctl ? strchr(ctl + 1, ':') : NULL;
        if (!cg)
            continue;
        *ctl++ = '\0';
        *cg++ = '\0';
        int v2 = !strcmp(line, "0") && !*ctl, cpu = 0;
        for (char *sv, *t = strtok_r(ctl, ",", &sv); t; t = strtok_r(NULL, ",", &sv))
            cpu |= !strcmp(t, "cpu");
        if (!v2 && !cpu)
            continue;
        const char *root = v2 ? "/sys/fs/cgroup" : "/sys/fs/cgroup/cpu";
        snprintf(dir, sizeof(dir), "%s%s", root, cg);
        int n = cgroup_walk_(dir, strlen(root), v2);
        if (n > 0 && (!best || n < best))
            best = n;
    }
    fclose(f);
    return best;
}
#endif

/* The machine's thread budget, resolved once.
 *
 * Apple Silicon is asymmetric, so "how many cores" has more than one answer.
 * hw.nperflevels enumerates the performance levels and hw.perflevelN.logicalcpu
 * gives each one's width; on the M5 Max that reads two levels of 6 and 12. The
 * levels are enumerated rather than interpreted because the informal "N
 * performance plus M efficiency" description and sysctl's ordering do not agree
 * about which tier is level 0, and a policy that hardcoded an interpretation
 * would silently invert on another part.
 *
 * TODAY'S POLICY IS THE SUM, i.e. every online core. That is a measurement, not
 * an assumption: at 450 frames of 1080p the full count beat two thirds of it on
 * both input shapes, with and without a decoder competing in the same process
 * (docs/threading.md). An earlier reading said the opposite
 * and was an artefact of streaming the source off an external disk, where I/O
 * and not the thread count was the constraint.
 *
 * On Linux the cgroup CPU quota caps the count too, so a 2-CPU container on a
 * 32-CPU node gets 2. The affinity mask is applied per call, below.
 *
 * The caller still clamps to yah264_frame_thread_cap: this answers "how much
 * machine is there", never "how much of it can this picture use". */
int y264_machine_threads_uncached(void)
{
    long n = 0;
#if defined(__APPLE__)
    unsigned int levels = 0;
    size_t sz = sizeof(levels);
    if (sysctlbyname("hw.nperflevels", &levels, &sz, NULL, 0) == 0 && levels > 0) {
        for (unsigned int i = 0; i < levels; i++) {
            char key[64];
            int cpus = 0;
            sz = sizeof(cpus);
            snprintf(key, sizeof(key), "hw.perflevel%u.logicalcpu", i);
            if (sysctlbyname(key, &cpus, &sz, NULL, 0) == 0 && cpus > 0)
                n += cpus;
        }
    }
#endif
    if (n <= 0) {
#if defined(_SC_NPROCESSORS_ONLN)
        n = sysconf(_SC_NPROCESSORS_ONLN);
#endif
    }
#if defined(__linux__)
    int q = cgroup_cpus_();
    if (q > 0 && (n <= 0 || q < n))
        n = q;
#endif
    if (n < 1)
        n = 1;
    if (n > 256)
        n = 256;
    return (int)n;
}

int y264_machine_threads(void)
{
    static int cached;                  /* 0 until resolved; benign if raced */
    int v = cached;
    if (!v) {
        v = y264_machine_threads_uncached();
        if (v < 1)
            v = 1;
        cached = v;
    }
#if defined(__linux__)
    /* per call, not cached: the mask belongs to the calling thread */
    cpu_set_t set;
    if (sched_getaffinity(0, sizeof(set), &set) == 0) {
        int c = CPU_COUNT(&set);
        if (c > 0 && c < v)
            v = c;
    }
#endif
    return v;
}

#if defined(__linux__)
/* Mark each CPU of a sysfs list ("0-7,16-23") still at -2 as domain `val`. */
static void mark_cpu_list(const char *s, signed char *dom, int val)
{
    while (*s >= '0' && *s <= '9') {
        char *e;
        long a = strtol(s, &e, 10), b = a;
        if (*e == '-')
            b = strtol(e + 1, &e, 10);
        for (long c = a; c <= b && c < Y264_L3_MAXCPU; c++)
            if (dom[c] == -2) dom[c] = (signed char)val;
        s = (*e == ',') ? e + 1 : e;
    }
}

/* the shared_cpu_list of the cache whose level file reads 3, or 0 */
static int read_l3_list(int cpu, char *buf, int len)
{
    for (int i = 0; i < 8; i++) {
        char path[96], lv[8] = {0};
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cache/index%d/level", cpu, i);
        FILE *f = fopen(path, "r");
        if (!f)
            return 0;
        int ok = fgets(lv, sizeof lv, f) && atoi(lv) == 3;
        fclose(f);
        if (!ok)
            continue;
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cache/index%d/shared_cpu_list", cpu, i);
        f = fopen(path, "r");
        if (!f)
            return 0;
        ok = fgets(buf, len, f) != NULL;
        fclose(f);
        return ok;
    }
    return 0;
}
#endif

/* Domain of each mask CPU into d (-1 outside); the domain count, or 1. */
static int l3_map(signed char d[Y264_L3_MAXCPU], int nthreads, int alone)
{
    int ncpu = 0, ndom = 0;
    const char *fake = y264_env("Y264_L3_FAKE");
    int nfake = fake ? atoi(fake) : 0;
    memset(d, -1, Y264_L3_MAXCPU);
    /* -2 = in the mask, domain not yet known */
#if defined(__linux__)
    cpu_set_t m;
    if (sched_getaffinity(0, sizeof m, &m) != 0)
        return 1;
    for (int c = 0; c < Y264_L3_MAXCPU && c < CPU_SETSIZE; c++)
        if (CPU_ISSET(c, &m)) { d[c] = -2; ncpu++; }
#else
    if (nfake < 2)
        return 1;
    ncpu = y264_machine_threads();
    for (int c = 0; c < ncpu && c < Y264_L3_MAXCPU; c++) d[c] = -2;
#endif
    if (nthreads < ncpu && !alone)
        return 1;
    if (nfake >= 2) {
        if (nfake > ncpu) nfake = ncpu;
        if (nfake > Y264_L3_MAXDOM) nfake = Y264_L3_MAXDOM;
        for (int c = 0, k = 0; c < Y264_L3_MAXCPU; c++)
            if (d[c] == -2) d[c] = (signed char)(k++ * nfake / ncpu);
        ndom = nfake;
    }
#if defined(__linux__)
    for (int c = 0; c < Y264_L3_MAXCPU && nfake < 2; c++) {
        char buf[4096];
        if (d[c] != -2)
            continue;
        if (ndom == Y264_L3_MAXDOM || !read_l3_list(c, buf, sizeof buf))
            return 1;
        mark_cpu_list(buf, d, ndom);
        if (d[c] == -2)                 /* a list that leaves out its own CPU */
            return 1;
        ndom++;
    }
#endif
    if (ndom < 2)
        return 1;
    int cnt[Y264_L3_MAXDOM] = {0};
    for (int c = 0; c < Y264_L3_MAXCPU; c++)
        if (d[c] >= 0) cnt[d[c]]++;
    for (int k = 0; k < ndom; k++)
        if (cnt[k] < 2)                 /* binding to one CPU would be hard pinning */
            return 1;
    return ndom;
}

int y264_l3_domains(signed char dom[Y264_L3_MAXCPU], int nthreads, int alone)
{
    signed char d[Y264_L3_MAXCPU];
    int ndom = l3_map(d, nthreads, alone);
    if (ndom < 2)
        return 1;
    int cnt[Y264_L3_MAXDOM] = {0}, ncpu = 0;
    for (int c = 0; c < Y264_L3_MAXCPU; c++)
        if (d[c] >= 0) { cnt[d[c]]++; ncpu++; }
    if (nthreads < ncpu) {
        if (2 * nthreads > ncpu)        /* binding these costs time at veryfast */
            return 1;
        /* narrow pool: whole domains from the current CPU's, enough for the pool */
        int first = 0, keep[Y264_L3_MAXDOM] = {0}, n = 0, k = 0;
#if defined(__linux__)
        int cur = sched_getcpu();
        if (cur >= 0 && cur < Y264_L3_MAXCPU && d[cur] >= 0)
            first = d[cur];
#endif
        for (; k < ndom && n < nthreads; k++) {
            keep[(first + k) % ndom] = 1;
            n += cnt[(first + k) % ndom];
        }
        if (k == ndom)
            return 1;
        for (int c = 0; c < Y264_L3_MAXCPU; c++)
            if (d[c] >= 0 && !keep[d[c]]) d[c] = -1;
    }
    memcpy(dom, d, sizeof d);
    return ndom;
}
