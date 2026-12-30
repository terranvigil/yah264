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
#  include <pthread.h>
#  include <sched.h>
#  include <sys/resource.h>
#  include <time.h>
#endif
#include "common/threadpool.h"
#include "common/cpu.h"
#include "common/env.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>
#include <time.h>

#define NR 37
#define NC 53

static void nap_ms(int ms) { nanosleep(&(struct timespec){ 0, ms * 1000000L }, NULL); }
static void spin_ns(long ns)
{
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    do clock_gettime(CLOCK_MONOTONIC, &b);
    while ((b.tv_sec - a.tv_sec) * 1000000000L + b.tv_nsec - a.tv_nsec < ns);
}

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

/* Paired rows: a pool whose rows were runnable but off the CPU hands the next
 * hinted wavefront out two rows at a time, except where row r + 1's gate is
 * shut; an unhinted one and a pool without samples stay at one. Sleeping behind
 * the row above is not off-CPU time. */
struct pairs {
    struct grid g;
    int nt, nap, gated;                 /* nap 1: every cell, 2: once, in unsampled row 3, 3: spin */
    _Atomic int idx[NR], init[3 * 64], tails, bad;
};
static void pair_init(void *ctx, int t)
{
    atomic_store(&((struct pairs *)ctx)->init[t], 1);
}
static void pair_cell(void *ctx, int t, int r, int c)
{
    struct pairs *w = ctx;
    if (c == 0) atomic_store(&w->idx[r], t);
    if (atomic_load(&w->idx[r]) != t || !atomic_load(&w->init[t])) atomic_store(&w->bad, 1);
    if (w->nap == 1) nanosleep(&(struct timespec){ 0, 300000 }, NULL);
    if (w->nap == 2 && r == 3 && c == 20) nap_ms(300);
    if (w->nap == 3) spin_ns(200000);
    cell(&w->g, t, r, c);
}
static int pair_gate(void *ctx, int r)
{
    struct pairs *w = ctx;              /* opens after the row above: no claim spans it */
    return !w->gated || r == 0 || atomic_load(&w->g.done[r - 1][NC - 1]);
}
static void pair_tail(void *ctx)
{
    nanosleep(&(struct timespec){ 0, 1000000 }, NULL);
    atomic_fetch_add(&((struct pairs *)ctx)->tails, 1);
}
static int pair_run(ntp_pool_t *p, const char *what, int hint, int nap, int gated, int want)
{
    static struct pairs w;
    memset(&w, 0, sizeof w);
    w.nt = ntp_pool_nthreads(p); w.nap = nap; w.gated = gated;
    if (hint) ntp_park_hint();
    ntp_tail_hint(pair_tail, &w);
    ntp_wavefront_gated(p, NR, NC, pair_init, pair_cell, &w, pair_gate, &w);
    int ok = !atomic_load(&w.bad) && !atomic_load(&w.g.order_fail) &&
             atomic_load(&w.g.calls) == (long)NR * NC &&
             atomic_load(&w.tails) == (want ? (NR + 1) / 2 : NR);
    for (int r = 0; r < NR && want; r++)
        if (atomic_load(&w.idx[r]) != (r & 1 ? atomic_load(&w.idx[r - 1]) + w.nt
                                             : atomic_load(&w.idx[r]) % w.nt))
            ok = 0;
    if (!ok) fprintf(stderr, "paired rows: %s at %d threads\n", what, w.nt);
    return !ok;
}
static int test_pairs(int nthreads)
{
    ntp_pool_t *p = ntp_pool_create(nthreads);
    int fail = pair_run(p, "fresh pool", 1, 2, 0, 0);       /* row 4 sleeps behind row 3 */
    fail |= pair_run(p, "after a stall", 1, 1, 0, 0);       /* naps: off the CPU */
    fail |= pair_run(p, "CPUs shared", 1, 0, 0, 1);
    fail |= pair_run(p, "gate shut", 1, 0, 1, 0);
    fail |= pair_run(p, "no hint", 0, 0, 0, 0);
    ntp_pool_destroy(p);
    return fail;
}

/* Parked rows: beside another hinted wavefront, a row keeps one context, no other row has it
 * meanwhile, and any worker runs it. With two workers row 0 holds one: row 1 must leave the
 * other for another job to run, and only row 0's progress brings row 1 back. */
struct park {
    struct grid g;
    ntp_pool_t *p;
    int nt, hint, hold;
    _Atomic int idx[NR], owner[3 * 64], init[3 * 64], tails, bad, live, last, other, at10;
};
static void park_init(void *ctx, int t) { atomic_store(&((struct park *)ctx)->init[t], 1); }
static void park_tail(void *ctx) { atomic_fetch_add(&((struct park *)ctx)->tails, 1); }
static int park_gate(void *ctx, int r)
{
    (void)r;
    atomic_store(&((struct park *)ctx)->live, 1);
    return atomic_load(&((struct park *)ctx)->last);
}
static void park_beside_cell(void *ctx, int t, int r, int c) { (void)ctx, (void)t, (void)r, (void)c; }
static void park_beside(void *ctx)
{
    ntp_park_hint();
    ntp_wavefront_gated(((struct park *)ctx)->p, 1, 1, NULL, park_beside_cell, NULL, park_gate, ctx);
}
static void park_unit(void *ctx, int t, int i)
{
    (void)t, (void)i;
    atomic_store(&((struct park *)ctx)->other, 1);
}
static void park_other(void *ctx)
{
    struct park *w = ctx;
    while (!atomic_load(&w->g.done[1][0])) nap_ms(1);
    ntp_parallel_for(w->p, 2, park_unit, w);
}
static void park_wait(struct park *w, _Atomic int *flag)
{
    for (int i = 0; i < 10000 && !atomic_load(flag); i++) nap_ms(1);
    if (!atomic_load(flag)) atomic_store(&w->bad, 1);
}
static void park_cell(void *ctx, int t, int r, int c)
{
    struct park *w = ctx;
    if (c == 0) atomic_store(&w->idx[r], t), atomic_store(&w->owner[t], r);
    if (atomic_load(&w->idx[r]) != t || atomic_load(&w->owner[t]) != r ||
        !atomic_load(&w->init[t]) || (t >= w->nt) != w->hint) atomic_store(&w->bad, 1);
    if (w->hold && r == 0 && c == NC / 2) park_wait(w, &w->other), nap_ms(5);   /* now the other worker sleeps */
    if (w->hold && r == 0 && c == NC - 2) park_wait(w, &w->g.done[1][NC / 2]);
    if ((r * 7 + c) % 11 == 0) spin_ns(30000);          /* uneven rows: they stall */
    if (r == NR - 1 && c == 0) {
        atomic_store(&w->last, 1);
        ntp_pool_kick(w->p);
    }
    cell(&w->g, t, r, c);
}
static int test_park(int nthreads)
{
    static struct park w;
    ntp_bg_t *b = ntp_bg_create(), *b2 = ntp_bg_create();
    int fail = 0;
    for (int k = 0; k < 12 && !fail; k++) {
        ntp_pool_t *p = ntp_pool_create(nthreads);      /* a new one each run: a pool on a busy machine goes over to pairs */
        ntp_pool_overlap(p);
        memset(&w, 0, sizeof w);
        w.p = p; w.nt = nthreads; w.hint = k % 3 != 2; w.hold = w.hint && nthreads == 2;
        ntp_bg_submit(b, park_beside, &w);
        park_wait(&w, &w.live);
        ntp_bg_submit(b2, park_other, &w);
        if (w.hint) ntp_park_hint();
        ntp_tail_hint(park_tail, &w);
        ntp_wavefront(p, NR, NC, park_init, park_cell, &w);
        ntp_bg_sync(b);
        ntp_bg_sync(b2);
        if (atomic_load(&w.bad) || atomic_load(&w.g.order_fail) ||
            atomic_load(&w.g.calls) != (long)NR * NC || atomic_load(&w.tails) != NR) {
            fprintf(stderr, "parked rows: run %d at %d threads\n", k, nthreads);
            fail = 1;
        }
        ntp_pool_destroy(p);
    }
    ntp_bg_destroy(b);
    ntp_bg_destroy(b2);
    return fail;
}

/* Row 1 starts once row 0 is in cell 10, so it first stalls at column 9. */
static void hold_row1(struct park *w, int r, int c)
{
    if (r == 0 && c == 10) atomic_store(&w->at10, 1);
    if (r == 1 && c == 0) park_wait(w, &w->at10);
}

/* A parked row that becomes ready after a worker's scan and before the worker counts as
 * idle: only the scan before the sleep finds it. The shut gate runs inside the first scan,
 * and row 0 waits there until row 1 is taken up. */
struct rescan { struct park k; _Atomic int go, past, again; };
static _Thread_local int rescan_looks;
static int rescan_gate(void *ctx, int r)
{
    struct rescan *w = ctx;
    (void)r;
    atomic_store(&w->k.live, 1);
    if (rescan_looks && ++rescan_looks == 3) {      /* 2: before the row parks */
        atomic_store(&w->go, 1);
        park_wait(&w->k, &w->past);
    }
    return atomic_load(&w->k.last);
}
static void rescan_beside(void *ctx)
{
    struct rescan *w = ctx;
    ntp_park_hint();
    ntp_wavefront_gated(w->k.p, 1, 1, NULL, park_beside_cell, NULL, rescan_gate, w);
}
static void rescan_cell(void *ctx, int t, int r, int c)
{
    struct rescan *w = ctx;
    (void)t;
    hold_row1(&w->k, r, c);
    if (r == 0 && c == 10) park_wait(&w->k, &w->go);
    if (r == 0 && c == 24) atomic_store(&w->past, 1), park_wait(&w->k, &w->again);
    if (r == 1) rescan_looks = c < 9;
    if (r == 1 && c == 9) atomic_store(&w->again, 1);
    if (r == 1 && c == 31) {
        atomic_store(&w->k.last, 1);
        ntp_pool_kick(w->k.p);
    }
}
static int test_rescan(void)
{
    ntp_pool_t *p = ntp_pool_create(2);
    ntp_pool_overlap(p);
    ntp_bg_t *b = ntp_bg_create();
    static struct rescan w;
    w.k.p = p;
    ntp_bg_submit(b, rescan_beside, &w);
    park_wait(&w.k, &w.k.live);
    ntp_park_hint();
    ntp_wavefront(p, 2, 32, NULL, rescan_cell, &w);
    ntp_bg_sync(b);
    if (atomic_load(&w.k.bad)) fprintf(stderr, "a parked row was ready, and its worker went to sleep\n");
    ntp_bg_destroy(b);
    ntp_pool_destroy(p);
    return atomic_load(&w.k.bad);
}

/* A row that stalls below a parked one parks too, even when its wavefront is the only one
 * left. If it slept, all workers could sleep below a parked row. */
struct below { struct park k; _Atomic int gone; };
static int below_gate(void *ctx, int r) { return r < 2 || atomic_load(&((struct below *)ctx)->gone); }
static void below_beside(void *ctx)
{
    struct below *w = ctx;
    park_beside(&w->k);
    atomic_store(&w->gone, 1);
    ntp_pool_kick(w->k.p);
}
static void below_cell(void *ctx, int t, int r, int c)
{
    struct below *w = ctx;
    (void)t;
    hold_row1(&w->k, r, c);
    if (r != 0 || c != 10) return;
    for (int n = 1; n <= 2; n++) {          /* row 1 parks, the other wavefront ends, row 2 parks */
        for (int i = 0; i < 3000 && ntp_pool_parks(w->k.p) < n; i++) nap_ms(1);
        if (ntp_pool_parks(w->k.p) < n) atomic_store(&w->k.bad, 1);
        atomic_store(&w->k.last, 1);
        ntp_pool_kick(w->k.p);
    }
}
static int test_below(void)
{
    ntp_pool_t *p = ntp_pool_create(2);
    ntp_pool_overlap(p);
    ntp_bg_t *b = ntp_bg_create();
    static struct below w;
    w.k.p = p;
    ntp_bg_submit(b, below_beside, &w);
    park_wait(&w.k, &w.k.live);
    ntp_park_hint();
    ntp_wavefront_gated(p, 3, 32, NULL, below_cell, &w, below_gate, &w);
    ntp_bg_sync(b);
    if (atomic_load(&w.k.bad)) fprintf(stderr, "a worker slept below a parked row\n");
    ntp_bg_destroy(b);
    ntp_pool_destroy(p);
    return atomic_load(&w.k.bad);
}

/* A row opens at the pool's start lead: not one cell sooner, and with the row
 * above going no further. Expected leads are written out, not computed. */
struct lead { int want; _Atomic int started, early, stuck; };
static void lead_cell(void *ctx, int t, int r, int c)
{
    struct lead *w = ctx;
    (void)t;
    if (r == 1 && c == 0) atomic_store(&w->started, 1);
    if (r != 0) return;
    if (c == w->want - 1) {             /* want - 1 cells done: give a worker time to jump in */
        nanosleep(&(struct timespec){ 0, 2000000 }, NULL);
        if (atomic_load(&w->started)) atomic_store(&w->early, 1);
    } else if (c == w->want) {          /* want cells done: row 1 must start now */
        for (int i = 0; i < 10000 && !atomic_load(&w->started); i++)
            nanosleep(&(struct timespec){ 0, 1000000 }, NULL);
        if (!atomic_load(&w->started)) atomic_store(&w->stuck, 1);
    }
}
static int test_lead(void)
{
    static const struct { int threads, ncols, want, side, hint; } k[] = {
        { 2, 120, 16, 0, 0 }, { 4, 120, 15, 0, 0 }, { 8, 120, 7, 0, 0 }, { 16, 120, 3, 0, 0 }, { 24, 120, 2, 0, 0 },
        { 4, 80, 10, 0, 0 }, { 8, 80, 5, 0, 0 }, { 8, 22, 2, 0, 0 }, { 8, 3, 2, 0, 0 }, { 4, 1, 1, 0, 0 },
        { 16, 120, 15, 15, 0 }, { 16, 15, 7, 15, 0 }, { 16, 8, 4, 15, 0 }, { 16, 120, 3, 15, 1 },
    };
    int fail = 0;
    for (size_t i = 0; i < sizeof k / sizeof k[0] && !fail; i++) {
        for (int rep = 0; rep < 5 && !fail; rep++) {
            /* a new pool each time: the sleeps read as shared CPUs, which pairs a hinted job's rows */
            ntp_pool_t *p = ntp_pool_create(k[i].threads);
            ntp_pool_side_lead(p, k[i].side);
            struct lead w = { .want = k[i].want };
            if (k[i].hint) ntp_park_hint();
            ntp_wavefront(p, 3, k[i].ncols, NULL, lead_cell, &w);
            if (atomic_load(&w.early) || atomic_load(&w.stuck)) {
                fprintf(stderr, "row start at %d threads, %d columns: %s cell %d\n", k[i].threads,
                        k[i].ncols, atomic_load(&w.early) ? "before" : "not at", k[i].want);
                fail = 1;
            }
            ntp_pool_destroy(p);
        }
    }
    return fail;
}

/* A kick with the gate shut wakes no worker, and one that opens a row wakes one. A worker that finds the
 * gate shut keeps the pool mutex until it sleeps, so once every worker has looked,
 * the kick finds all of them asleep. Row 0 then waits for a second one to show up. */
struct kick { ntp_pool_t *p; int n; _Atomic int in, looks, open, asleep, up, woke, shut, idle_looks; };
static _Thread_local int kick_worker, kick_seen;
static int kick_gate(void *ctx, int r)
{
    struct kick *k = ctx;
    int open = atomic_load(&k->open);
    atomic_fetch_add(&k->looks, 1);
    if (kick_worker && atomic_load(&k->shut)) atomic_fetch_add(&k->idle_looks, 1);
    if (kick_worker && kick_seen <= open) {     /* this worker's first look since open changed */
        kick_seen = open + 1;
        atomic_fetch_add(open ? &k->up : &k->asleep, 1);
    }
    return r < open;
}
static void kick_cell(void *ctx, int t, int r, int c)
{
    struct kick *k = ctx;
    (void)t;
    if (r || c) return;
    for (int i = 0; i < 50 && atomic_load(&k->up) < 2; i++) nap_ms(1);
    atomic_store(&k->woke, atomic_load(&k->up));
    atomic_store(&k->open, 2);
    ntp_pool_kick(k->p);
}
static void kick_job(void *arg)
{
    struct kick *k = arg;
    ntp_wavefront_gated(k->p, 2, 4, NULL, kick_cell, k, kick_gate, k);
}
static void kick_unit(void *ctx, int t, int i)  /* one per worker: each waits for all */
{
    struct kick *k = ctx;
    (void)t; (void)i;
    kick_worker = 1;
    kick_seen = 0;
    atomic_fetch_add(&k->in, 1);
    while (atomic_load(&k->in) < k->n) nap_ms(1);
}
static int test_kick(int nthreads)
{
    ntp_pool_t *p = ntp_pool_create(nthreads);
    ntp_bg_t *b = ntp_bg_create();
    int fail = 0;
    for (int rep = 0; rep < 3 && !fail; rep++) {
        struct kick k = { .p = p, .n = nthreads };
        ntp_bg_submit(b, kick_job, &k);
        while (!atomic_load(&k.looks)) nap_ms(1);       /* the gated job is in */
        ntp_parallel_for(p, nthreads, kick_unit, &k);
        while (atomic_load(&k.asleep) < nthreads) nap_ms(1);
        ntp_pool_kick(p);                               /* takes the mutex: all sleep now */
        atomic_store(&k.shut, 1);
        ntp_pool_kick(p);
        nap_ms(20);
        atomic_store(&k.shut, 0);
        if (atomic_load(&k.idle_looks)) {
            fprintf(stderr, "kick: a worker of %d woke for a shut gate\n", nthreads);
            fail = 1;
        }
        atomic_store(&k.open, 1);
        ntp_pool_kick(p);
        for (int i = 0; i < 10000 && !atomic_load(&k.up); i++) nap_ms(1);
        if (!atomic_load(&k.up)) {
            fprintf(stderr, "kick: no worker of %d woke\n", nthreads);
            fail = 1;
            ntp_parallel_for(p, 1, kick_unit, &k);      /* a new job wakes one */
        }
        ntp_bg_sync(b);
        if (!fail && atomic_load(&k.woke) != 1) {
            fprintf(stderr, "kick: %d workers of %d woke for one row\n", atomic_load(&k.woke), nthreads);
            fail = 1;
        }
    }
    ntp_bg_destroy(b);
    ntp_pool_destroy(p);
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
    /* a spin here starves release_unit's store under TSan */
    while (!atomic_load(t == 0 ? &h->free0 : &h->go)) nap_ms(1);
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
        if (k & 1) nap_ms(3);       /* worker 0 sleeps: the job has to wake it */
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
            ok = 2 * w > ncpu || ncpu - hi < w;     /* over half, or every domain is needed */
        } else {
            int keep[Y264_L3_MAXDOM] = {0}, kept = 0, nkeep = 0, first = -1;
            ok = nd == nfake && ncpu - lo >= w && 2 * w <= ncpu;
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

#if defined(__linux__)
static int my_cpus(void)
{
    cpu_set_t m;
    return sched_getaffinity(0, sizeof m, &m) ? 0 : CPU_COUNT(&m);
}

/* A lone narrow pool binds, and gives its CPUs up when others load them. */
static _Atomic int load_stop;
static void *load_main(void *arg)
{
    pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), arg);
    while (!atomic_load(&load_stop)) {}
    return NULL;
}
struct seen { cpu_set_t cpus[64]; };
static void seen_unit(void *ctx, int t, int i)
{
    struct seen *s = ctx;
    (void)i;
    spin_ns(1000000);
    sched_getaffinity(0, sizeof s->cpus[t], &s->cpus[t]);
}
static void pin_self(const cpu_set_t *m) { pthread_setaffinity_np(pthread_self(), sizeof *m, m); }
struct pinned { cpu_set_t one; _Atomic int did[64]; };
static void pin_unit(void *ctx, int t, int i)
{
    struct pinned *w = ctx;
    (void)i;
    pin_self(&w->one);
    atomic_store(&w->did[t], 1);
    spin_ns(1000000);
}
/* every worker of p gets to run on all CPUs within `sec` */
static int all_free(ntp_pool_t *p, struct seen *s, int width, int ncpu, int sec)
{
    time_t end = time(NULL) + sec;
    int all;
    for (int t = 0; t < width; t++) CPU_ZERO(&s->cpus[t]);
    do {
        ntp_parallel_for(p, 8 * width, seen_unit, s);
        all = 1;
        for (int t = 0; t < width; t++) all &= CPU_COUNT(&s->cpus[t]) == ncpu;
    } while (!all && time(NULL) < end);
    return all;
}
static int test_l3_release(int ncpu, int nfake)
{
    int width = ncpu / nfake, fail = 0;
    FILE *f = fopen("/proc/thread-self/schedstat", "r");
    if (width < 2 || width > 64 || !f) {
        printf("note: no schedstat or too few CPUs; L3 release check skipped\n");
        if (f) fclose(f);
        return 0;
    }
    fclose(f);
    struct seen *s = calloc(1, sizeof *s);

    /* a second pool frees the first, and frees this thread when it moves over */
    ntp_pool_t *p = ntp_pool_create(width), *q = ntp_pool_create(width);
    cpu_set_t all_cpus, now;
    static struct pinned w;
    sched_getaffinity(0, sizeof all_cpus, &all_cpus);
    for (int c = 0; !CPU_COUNT(&w.one); c++)
        if (CPU_ISSET(c, &all_cpus)) CPU_SET(c, &w.one);
    ntp_pool_home_bind(p);
    pin_self(&w.one);
    ntp_pool_home_bind(q);
    sched_getaffinity(0, sizeof now, &now);
    if (!CPU_EQUAL(&now, &w.one)) { fprintf(stderr, "L3: undid a caller's own pinning\n"); fail = 1; }
    pin_self(&all_cpus);
    ntp_pool_home_bind(p);
    int at_p = my_cpus();
    ntp_pool_home_bind(q);
    if (at_p >= ncpu || my_cpus() != ncpu) {
        fprintf(stderr, "L3: home bind gave %d CPUs, then %d of %d\n", at_p, my_cpus(), ncpu);
        fail = 1;
    }
    if (!all_free(p, s, width, ncpu, 20)) { fprintf(stderr, "L3: pool stayed bound beside a second one\n"); fail = 1; }
    ntp_pool_destroy(q);
    ntp_pool_destroy(p);

    /* workers someone pinned stay pinned when the pool lets go */
    p = ntp_pool_create(width);
    ntp_parallel_for(p, 8 * width, pin_unit, &w);
    q = ntp_pool_create(width);
    for (int t = 0; t < width; t++) CPU_ZERO(&s->cpus[t]);
    ntp_parallel_for(p, 8 * width, seen_unit, s);
    for (int t = 0; t < width; t++)
        if (atomic_load(&w.did[t]) && CPU_COUNT(&s->cpus[t]) && !CPU_EQUAL(&s->cpus[t], &w.one)) {
            fprintf(stderr, "L3: undid a worker's own pinning\n");
            fail = 1;
            break;
        }
    ntp_pool_destroy(q);
    ntp_pool_destroy(p);

    /* workers that can't open schedstat don't stay bound */
    struct rlimit nofile, none;
    p = ntp_pool_create(width);
    getrlimit(RLIMIT_NOFILE, &nofile);
    none = nofile;
    none.rlim_cur = 0;
    setrlimit(RLIMIT_NOFILE, &none);
    int blind_free = all_free(p, s, width, ncpu, 20);
    setrlimit(RLIMIT_NOFILE, &nofile);
    if (!blind_free) { fprintf(stderr, "L3: pool stayed bound without schedstat\n"); fail = 1; }
    ntp_pool_destroy(p);

    p = ntp_pool_create(width);
    ntp_parallel_for(p, 8 * width, seen_unit, s);
    cpu_set_t home;
    CPU_ZERO(&home);
    for (int t = 0; t < width; t++)
        if (CPU_COUNT(&s->cpus[t]) < ncpu) home = s->cpus[t];
    if (!CPU_COUNT(&home)) {
        fprintf(stderr, "L3: lone narrow pool did not bind\n");
        fail = 1;
    } else {
        pthread_t th[128];
        int n = 0;
        fail |= pair_run(p, "bound pool", 1, 1, 0, 0);
        while (n < 2 * width && pthread_create(&th[n], NULL, load_main, &home) == 0) n++;
        fail |= pair_run(p, "pool that lets its domain go", 1, 3, 0, 1);
        int all = all_free(p, s, width, ncpu, 20);
        atomic_store(&load_stop, 1);
        while (n) pthread_join(th[--n], NULL);
        if (!all) { fprintf(stderr, "L3: pool stayed bound on loaded CPUs\n"); fail = 1; }
    }
    ntp_pool_destroy(p);
    free(s);
    return fail;
}
#endif

/* A helped job finishes on its submitter while every worker is held (a hang
 * fails), and beside free workers each unit still runs once. */
struct help { _Atomic int ran[32], self; int nthreads; };
static void help_unit(void *ctx, int t, int i)
{
    struct help *h = ctx;
    atomic_fetch_add(&h->ran[i], 1);
    if (t == h->nthreads) atomic_fetch_add(&h->self, 1);
}
static int test_help(int nthreads)
{
    ntp_pool_t *p = ntp_pool_create(nthreads);
    ntp_bg_t *b = ntp_bg_create();
    int fail = 0;
    for (int k = 0; k < 2000; k++) {
        struct hold h = { .p = p, .n = nthreads };
        struct help u = { .nthreads = nthreads };
        int held = k < 5, n = 1 + k % 32;
        if (held) {
            ntp_bg_submit(b, hold_all, &h);
            while (atomic_load(&h.in) < h.n) {}
        }
        ntp_help_hint();
        ntp_parallel_for(p, n, help_unit, &u);
        atomic_store(&h.free0, 1); atomic_store(&h.go, 1);
        if (held) ntp_bg_sync(b);
        for (int i = 0; i < 32; i++) fail |= atomic_load(&u.ran[i]) != (i < n);
        fail |= held && atomic_load(&u.self) != n;
    }
    if (fail) fprintf(stderr, "help: a unit ran twice, never, or not on the submitter\n");
    ntp_bg_destroy(b);
    ntp_pool_destroy(p);
    return fail;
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
#if defined(__linux__)
        fail |= test_l3_release(ncpu, atoi(fake));
#endif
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
    fail |= test_lead();
    fail |= test_kick(2) | test_kick(8);
    fail |= test_help(2) | test_help(8);
    fail |= test_pairs(2) | test_pairs(3) | test_pairs(8);
    fail |= test_park(2) | test_park(3) | test_park(8);
    fail |= test_rescan();
    fail |= test_below();
    if (ncpu >= 2)
        fail |= test_home_live(ncpu < most ? ncpu : most);

    printf(fail ? "test_threadpool: FAIL\n" : "test_threadpool: OK\n");
    return fail ? 1 : skipped ? 77 : 0;      /* 77: meson skip */
}
