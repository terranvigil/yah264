/*
 * Copyright (c) 2026, the yah264 authors
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * test_threadpool -- verifies the W1 wavefront substrate: (1) the neighbour
 * ordering guarantee (a cell only runs after its left + top + top-right cells),
 * (2) exactly-once cell invocation, and (3) determinism -- an identical result
 * grid at every thread count. If the ordering guarantee holds, a recurrence that
 * reads those neighbours produces a thread-count-independent grid, which is the
 * property the byte-identical threaded encode relies on.
 */
#if defined(__linux__)
#  include <sched.h>
#endif
#include "common/threadpool.h"
#include "common/cpu.h"
#include "common/env.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>

#define NR 37
#define NC 53

struct grid {
    long v[NR][NC];
    _Atomic int done[NR][NC];
    _Atomic long calls;
    _Atomic int order_fail;
};

static void cell(void *ctx, int thread_idx, int r, int c)
{
    struct grid *g = ctx;
    (void)thread_idx;
    atomic_fetch_add(&g->calls, 1);

    /* every neighbour the H.264 raster scan would have finished must be done */
    int ok = 1;
    if (r > 0 && !atomic_load(&g->done[r - 1][c])) ok = 0;              /* top */
    if (r > 0 && c + 1 < NC && !atomic_load(&g->done[r - 1][c + 1])) ok = 0; /* top-right */
    if (r > 0 && c > 0 && !atomic_load(&g->done[r - 1][c - 1])) ok = 0; /* top-left */
    if (c > 0 && !atomic_load(&g->done[r][c - 1])) ok = 0;             /* left */
    if (!ok)
        atomic_store(&g->order_fail, 1);

    /* a recurrence over those neighbours -- deterministic iff ordering holds */
    long up   = (r > 0) ? g->v[r - 1][c] : 1;
    long left = (c > 0) ? g->v[r][c - 1] : 1;
    long tr   = (r > 0 && c + 1 < NC) ? g->v[r - 1][c + 1] : 0;
    g->v[r][c] = (up * 1000003L + left * 31L + tr * 7L + r * 13L + c) & 0x3fffffff;

    atomic_store(&g->done[r][c], 1);
}

static int run(int nthreads, long v_out[NR][NC])
{
    ntp_pool_t *p = ntp_pool_create(nthreads);
    if (!p) { fprintf(stderr, "pool create failed (nthreads=%d)\n", nthreads); return 1; }
    if (ntp_pool_nthreads(p) != nthreads) { fprintf(stderr, "nthreads mismatch\n"); return 1; }

    struct grid *g = calloc(1, sizeof *g);
    ntp_wavefront(p, NR, NC, NULL, cell, g);

    int fail = 0;
    if (atomic_load(&g->order_fail)) { fprintf(stderr, "ORDER violation (nthreads=%d)\n", nthreads); fail = 1; }
    if (atomic_load(&g->calls) != (long)NR * NC) {
        fprintf(stderr, "call count %ld != %d (nthreads=%d)\n",
                (long)atomic_load(&g->calls), NR * NC, nthreads); fail = 1;
    }
    for (int r = 0; r < NR; r++)
        for (int c = 0; c < NC; c++)
            if (!atomic_load(&g->done[r][c])) { fprintf(stderr, "cell (%d,%d) never ran\n", r, c); fail = 1; }

    memcpy(v_out, g->v, sizeof g->v);
    free(g);
    ntp_pool_destroy(p);
    return fail;
}

/* W2 background worker: submitted tasks run in order, exactly once, and their
 * writes are visible after ntp_bg_sync (the pipeline relies on this handoff). */
struct bgjob { long in, out; };
static void bg_task(void *arg)
{
    struct bgjob *j = arg;
    j->out = j->in * 2654435761u + 12345;   /* some work touching the arg */
}
static int test_bg(void)
{
    ntp_bg_t *b = ntp_bg_create();
    if (!b) { fprintf(stderr, "bg create failed\n"); return 1; }
    int fail = 0;
    for (int k = 0; k < 5000; k++) {
        struct bgjob j = { k, -1 };
        ntp_bg_submit(b, bg_task, &j);
        ntp_bg_sync(b);                      /* after sync, j.out must be written */
        long want = (long)((unsigned long)k * 2654435761u + 12345);
        if (j.out != want) { fprintf(stderr, "bg iter %d: %ld != %ld\n", k, j.out, want); fail = 1; break; }
    }
    ntp_bg_destroy(b);
    /* a create/destroy with no task submitted must not hang */
    ntp_bg_t *b2 = ntp_bg_create(); ntp_bg_destroy(b2);
    return fail;
}

/* A home-hinted job must run even when only a worker outside its home is
 * free: worker 0 (the home is the last worker's domain) goes free while all
 * others sit in units that wait for that job. A hang fails. */
struct hold { ntp_pool_t *p; int n; _Atomic int in, free0, go, ran; };
static void hold_unit(void *ctx, int t, int i)
{
    struct hold *h = ctx;
    (void)i;
    atomic_fetch_add(&h->in, 1);
    while (!atomic_load(t == 0 ? &h->free0 : &h->go)) {}
}
static void hold_all(void *arg)
{
    struct hold *h = arg;
    ntp_parallel_for(h->p, h->n, hold_unit, h);
}
static void release_unit(void *ctx, int t, int i)
{
    struct hold *h = ctx;
    (void)i;
    atomic_store(&h->ran, t);
    atomic_store(&h->go, 1);
}
static int test_home_live(int nthreads)
{
    ntp_pool_t *p = ntp_pool_create(nthreads);
    ntp_bg_t *b = ntp_bg_create();
    int fail = 0;
    for (int k = 0; k < 100; k++) {
        struct hold h = { .p = p, .n = nthreads, .ran = -1 };
        ntp_bg_submit(b, hold_all, &h);
        while (atomic_load(&h.in) < h.n) {}
        atomic_store(&h.free0, 1);
        ntp_home_hint();
        ntp_parallel_for(p, 1, release_unit, &h);
        ntp_bg_sync(b);
        if (atomic_load(&h.ran) != 0) {
            fprintf(stderr, "home job ran on worker %d, not 0\n", atomic_load(&h.ran));
            fail = 1;
        }
    }
    ntp_bg_destroy(b);
    ntp_pool_destroy(p);
    return fail;
}

/* every narrower pool keeps whole domains, adjacent from some start, that just cover it */
static int test_l3_narrow(int ncpu, int nfake)
{
    static signed char full[Y264_L3_MAXCPU], dom[Y264_L3_MAXCPU];
    int cnt[Y264_L3_MAXDOM] = {0}, lo = ncpu, hi = 0;
    y264_l3_domains(full, ncpu, 1);
    for (int c = 0; c < Y264_L3_MAXCPU; c++)
        if (full[c] >= 0) cnt[full[c]]++;
    for (int k = 0; k < nfake; k++) {
        if (cnt[k] < lo) lo = cnt[k];
        if (cnt[k] > hi) hi = cnt[k];
    }
    for (int w = 2; w < ncpu; w++) {
        if (y264_l3_domains(dom, w, 0) != 1) {
            fprintf(stderr, "L3: narrow pool at width %d bound beside another pool\n", w);
            return 1;
        }
        memset(dom, 0, sizeof dom);
        int nd = y264_l3_domains(dom, w, 1), ok;
        if (nd == 1) {
            ok = ncpu - hi < w;             /* only when every domain is needed */
        } else {
            int keep[Y264_L3_MAXDOM] = {0}, kept = 0, nkeep = 0, first = -1;
            ok = nd == nfake && ncpu - lo >= w;
            for (int c = 0; c < Y264_L3_MAXCPU; c++) {
                if (dom[c] >= 0 && dom[c] != full[c]) ok = 0;
                if (dom[c] >= 0 && !keep[dom[c]]) { keep[dom[c]] = 1; nkeep++; }
                kept += dom[c] >= 0;
            }
            for (int c = 0; c < Y264_L3_MAXCPU; c++)
                if (full[c] >= 0 && dom[c] < 0 && keep[full[c]]) ok = 0;   /* split domain */
            for (int k = 0; k < nfake; k++)
                if (keep[k] && !keep[(k + nfake - 1) % nfake]) first = first < 0 ? k : nfake;
            ok = ok && first >= 0 && first < nfake && kept >= w
                 && kept - cnt[(first + nkeep - 1) % nfake] < w;
        }
        if (!ok) { fprintf(stderr, "L3 narrow pick wrong at width %d (ret %d)\n", w, nd); return 1; }
    }
    return 0;
}

int main(void)
{
    static long ref[NR][NC];
    int fail = run(1, ref);                        /* 1-thread reference */

    int counts[] = { 2, 3, 4, 8, 16, 64 };
    const int most = counts[sizeof counts / sizeof counts[0] - 1];

    /* under Y264_L3_FAKE the split must engage, or the runs below prove nothing */
    const char *fake = y264_env("Y264_L3_FAKE");
    int skipped = 0;
#if defined(__linux__)
    cpu_set_t mask;                     /* the split counts the affinity mask, not the quota */
    int ncpu = sched_getaffinity(0, sizeof mask, &mask) == 0 ? CPU_COUNT(&mask) : 0;
#else
    int ncpu = y264_machine_threads();
#endif
    if (fake && ncpu >= 2 * atoi(fake) && ncpu <= most) {
        static signed char dom[Y264_L3_MAXCPU];
        if (y264_l3_domains(dom, most, 1) != atoi(fake)) {
            fprintf(stderr, "Y264_L3_FAKE=%s did not split the CPUs\n", fake);
            fail = 1;
        }
        fail |= test_l3_narrow(ncpu, atoi(fake));
    } else if (fake) {
        printf("note: %d CPUs, outside the %d to %d the split needs; L3 split check skipped\n",
               ncpu, 2 * atoi(fake), most);
        skipped = 1;
    }

    for (size_t i = 0; i < sizeof counts / sizeof counts[0]; i++) {
        static long cur[NR][NC];
        fail |= run(counts[i], cur);
        if (memcmp(ref, cur, sizeof ref) != 0) {
            fprintf(stderr, "NONDETERMINISTIC: grid at %d threads != 1-thread reference\n", counts[i]);
            fail = 1;
        }
    }

    /* run the same pool through many wavefronts to exercise job reuse */
    ntp_pool_t *p = ntp_pool_create(8);
    for (int k = 0; k < 200; k++) {
        struct grid *g = calloc(1, sizeof *g);
        ntp_wavefront(p, NR, NC, NULL, cell, g);
        if (atomic_load(&g->order_fail) || atomic_load(&g->calls) != (long)NR * NC) {
            fprintf(stderr, "reuse iter %d failed\n", k); fail = 1;
        }
        if (memcmp(g->v, ref, sizeof ref) != 0) { fprintf(stderr, "reuse iter %d nondeterministic\n", k); fail = 1; }
        free(g);
    }
    ntp_pool_destroy(p);

    fail |= test_bg();
    if (ncpu >= 2)
        fail |= test_home_live(ncpu < most ? ncpu : most);

    printf(fail ? "test_threadpool: FAIL\n" : "test_threadpool: OK\n");
    return fail ? 1 : skipped ? 77 : 0;      /* 77: meson skip */
}
