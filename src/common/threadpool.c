/*
 * Copyright (c) 2026, the yah264 authors
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Persistent worker pool + deterministic MB-row wavefront. See threadpool.h.
 *
 * Multi-frame: ONE worker set serves a small table of concurrent JOBS
 * (wavefronts or parallel-fors). Each job keeps its own in-job wavefront
 * dependency state (`progress`) plus an optional external per-row claim gate
 * (`row_ready`, e.g. the staircase's published-anchor-rows watermark). An idle
 * worker claims the next READY row from the OLDEST job that has one, after the
 * affinity and L3 preferences in pick_fresh -- a row
 * is ready when its external gate is open and the row above is a few cells
 * ahead (start_lead) -- so frames drain oldest-first and a gate-blocked frame never
 * holds a worker that another frame could use. A claimed row keeps its thread
 * index to the end: the analyze run functions keep row-carried state under it
 * (the CABAC est_ctx advances across a row in a private engine copy). It stays
 * on its worker too, except after ntp_park_hint, when a stalled one may park.
 *
 * Within a job, rows are claimed in increasing order and processed
 * left-to-right; before cell (r,c) the worker waits until row r-1 has
 * completed c+2 cells, tracked in the job's atomic `progress` array with the
 * per-row wake-slot + seq_cst-fence discipline that prevents a lost wakeup
 * (see run_row_from). Worker identity never reaches the bitstream -- the
 * determinism invariant.
 */
#include "common/threadpool.h"
#include "env.h"
#include "cpu.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <limits.h>
#include <time.h>
#if defined(__linux__)
#include <fcntl.h>
#include <sched.h>
#include <unistd.h>
#endif

/* --- Y264_NTP_PROF=1: per-worker wait accounting (zero cost when off: every
 * instrumented path is behind one `p->prof` int test; when on, the cost is two
 * clock_gettime calls per ROW / per idle sleep / per actual stall -- never per
 * cell). The point is ATTRIBUTION: at 18 threads the wall is wait-dominated,
 * and "idle" must be split by WHY nothing was claimable at sleep entry:
 * gate -- a live job's next row exists but its external row_ready gate is
 * closed (the staircase's published-anchor watermark),
 * ramp -- next row exists, gate open, but the row above hasn't produced the
 * top-right dependency yet (wavefront ramp / dependency slope),
 * tail -- live jobs exist but every row is claimed (wavefront tail: the
 * last rows are still running on other workers),
 * nojob -- the table is empty or all-done: the pool is starved by the
 * SERIAL phase between submissions.
 * Plus the mid-row in-place stall (the wake-slot wait inside a claimed row)
 * and, per job TAG (ntp_prof_tag at the submission site), busy time, rows,
 * stall time, submitter join time and job span. An atomic lazy static, since
 * two GOP workers' pools race a plain-int one; resolved at pool/bg create
 * (main thread) per the warm rule. */
static int ntp_prof_env(void)
{
    static _Atomic int v = -1;
    int x = atomic_load_explicit(&v, memory_order_relaxed);
    if (x < 0) {
        const char *e = y264_env("Y264_NTP_PROF");
        x = e ? atoi(e) : 0;             /* 2 = also histogram every cell */
        if (x < 0) x = 0;
        atomic_store_explicit(&v, x, memory_order_relaxed);
    }
    return x;
}

static uint64_t prof_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

enum { NPW_GATE, NPW_RAMP, NPW_TAIL, NPW_NOJOB, NPW_NCLASS };

/* --- mid-row sub-attribution -------------------------------------------
 * "midrow" as a single number covers three different problems, and the fix for
 * each is different: an ENTRY stall (the row was claimed while the row above
 * was barely ahead, so it blocks on its first cells -- a claim-order question)
 * vs a CATCH-UP stall later in the row (the producer fell behind -- a
 * dependency-slope question) vs the WAKE ROUND-TRIP itself (the sleeper's
 * condvar latency AFTER the dependency was already satisfied -- the only part
 * a faster wait primitive can recover). The split is per stall event, with
 * duration histograms, the resolution path (spun / raced / slept) and
 * -- on the sleep path -- the producer's signal timestamp, which decomposes a
 * slept stall into dep-wait (before the signal) + wake latency (after it). */
enum { NSS_ENTRY, NSS_MID, NSS_NSITE };

#define NTP_HB 16                 /* log2 histogram, bucket 0 = [0, 250 ns) */
static inline int hbucket(uint64_t ns)
{
    int b = 0;
    for (uint64_t v = ns / 250; v && b < NTP_HB - 1; v >>= 1)
        b++;
    return b;
}
static inline double hb_upper_us(int b)
{
    return b >= NTP_HB - 1 ? 1e9 : 0.25 * (double)(1u << b);
}
/* cells the row above was short by, bucketed 1,2,3,4,5-8,9-16,17-32,>32 */
static inline int defbucket(int d)
{
    if (d < 1) d = 1;
    return d <= 4 ? d - 1 : d <= 8 ? 4 : d <= 16 ? 5 : d <= 32 ? 6 : 7;
}
/* cells the row above was AHEAD at claim, bucketed 2,3,4,5-8,...,>64 */
static inline int leadbucket(int l)
{
    if (l < 2) return 0;
    return l <= 4 ? l - 2 : l <= 8 ? 3 : l <= 16 ? 4 : l <= 32 ? 5 : l <= 64 ? 6 : 7;
}

struct ntp_sitestat {
    uint64_t spin_ns, sleep_ns, dep_ns, wake_ns;
    long     spin_hit, raced, slept, wake_n;
    long     hspin[NTP_HB], hsleep[NTP_HB], hwake[NTP_HB];
    long     deficit[8];
};

/* Written only by the owning worker (read at destroy, after join). Padded so
 * two workers' counters never share a line. */
struct ntp_wprof {
    uint64_t busy_ns, midrow_ns, spin_ns;
    uint64_t idle_ns[NPW_NCLASS];
    long     midrow_cnt, idle_cnt[NPW_NCLASS];
    long     rows, claims;
    uint64_t lock_ns, pick_ns, init_ns;  /* mutex acquire; claim scan; init */
    long     init_n;
    long     hcell[NTP_HB];         /* prof >= 2: per-cell duration histogram */
    struct ntp_sitestat site[NSS_NSITE];
    long     lead[8];
    long     hclaims, hxdom;        /* home-domain job claims; those made outside it */
    long     xdom, xrows;           /* claims of rows r > 0 whose row above went to
                                     * another L3 domain, and of all rows r > 0 */
    char     pad[64];
};

#define NTP_PROF_TAGS 24
struct ntp_tagstat {                 /* counters are atomics: workers add from
 * outside the mutex at row completion */
    const char      *name;
    _Atomic uint64_t busy_ns, midrow_ns, join_ns, span_ns;
    _Atomic long     jobs, rows;
};

/* One-shot label for the next job registered by this thread. */
static _Thread_local const char *ntp_tls_tag;
void ntp_prof_tag(const char *tag) { ntp_tls_tag = tag; }

/* One-shot latency-critical mark for the next job (see threadpool.h). */
static _Thread_local int ntp_tls_prio;
void ntp_prio_hint(void) { ntp_tls_prio = 1; }

static _Thread_local int ntp_tls_home;
void ntp_home_hint(void) { ntp_tls_prio = 1; ntp_tls_home = 1; }

static _Thread_local void (*ntp_tls_tail)(void *);
static _Thread_local void *ntp_tls_tail_ctx;
void ntp_tail_hint(void (*fn)(void *), void *ctx) { ntp_tls_tail = fn; ntp_tls_tail_ctx = ctx; }

static _Thread_local int ntp_tls_park;
void ntp_park_hint(void) { ntp_tls_park = 1; }

static _Thread_local int ntp_tls_help;
void ntp_help_hint(void) { ntp_tls_help = 1; }

static void hints_clear(void)
{
    ntp_tls_prio = ntp_tls_home = ntp_tls_park = 0;
    ntp_tls_tail = NULL;
}

/* ntp_bg wait accounting (global across all bg threads; printed with the pool
 * dump, labeled process-wide). */
static _Atomic uint64_t st_bg_wait_ns;
static _Atomic long     st_bg_syncs;

/* --- Spin-then-sleep -------------------------------------------------------
 * At 18 threads the wait budget measures mid-row stalls averaging ~47 us
 * against ~9 us analyze cells, and row-start (ramp) waits in the same shape:
 * the condvar wake ROUND-TRIP (~30 us on this machine), not the dependency,
 * is the binding cost of every short wait -- and on small-cell grids
 * (lookahead fme, deblock chunks) it degenerates the wavefront to
 * serial-plus-overhead. So a stalled row polls its progress atomic (no lock,
 * no wake needed), and a joining submitter polls the job's `done`, briefly,
 * before committing to the condvar.
 * The budget is ~the wake round-trip: spinning longer than a sleep+wake
 * costs can never pay. Scheduling-only: claim rules, wake protocol and the
 * lost-wakeup proof are untouched (a fruitless spin falls into the same
 * register+fence+re-scan+sleep path).
 * Bits cannot change: worker identity and timing never reach the bitstream
 * (the pool's determinism invariant, gated as always).
 *
 * An idle worker does not spin. A ROW's spin is on the critical path -- the
 * cell it is waiting for is the next thing this worker runs -- and so is a
 * JOIN's. An idle spin is speculative: it burns a core polling for work that
 * may never arrive, and when the grid is narrower than the pool it never
 * does. Across twelve shapes a zero idle spin never cost wall -- four shapes
 * came out ahead -- while CPU dropped 13-28% on CIF and 3-5% on 720p/1080p,
 * and aggregate throughput under real oversubscription gained 7.1% at four
 * concurrent encodes. The row and join spins earn their budget (zeroing
 * either costs 13-15% of wall and RAISES CPU as absorbed stalls turn back
 * into condvar traffic). */
#define NTP_SPIN_NS 25000
#define NTP_PARK_SPIN_NS 2000   /* the same while other work is ready: the row parks then */
#define NTP_RESUME_LEAD 8       /* columns a parked row waits for, or start_need if more */

#if defined(__aarch64__)
# define NTP_PAUSE() __asm__ __volatile__("isb" ::: "memory")
#elif defined(__x86_64__) || defined(__i386__)
# define NTP_PAUSE() __asm__ __volatile__("pause" ::: "memory")
#else
# define NTP_PAUSE() ((void)0)
#endif

/* Spin until the condition holds or the budget expires; sets _sat = 1 when
 * satisfied. Clock checked every 32 pauses (~1 us) to bound the burn. */
#define NTP_SPIN_WAIT(budget, satisfied_expr)                                  \
    do {                                                                       \
        uint64_t _t0 = 0; int _it = 0, _b = (budget);                          \
        for (;;) {                                                             \
            if (satisfied_expr) { _sat = 1; break; }                           \
            NTP_PAUSE();                                                       \
            if ((++_it & 31) == 0) {                                           \
                uint64_t _n = prof_now();                                      \
                if (!_t0) _t0 = _n;                                            \
                else if (_n - _t0 > (uint64_t)_b) break;                       \
            }                                                                  \
        }                                                                      \
    } while (0)

/* Wavefront wake slots: a power of two >= any sane thread count, so consecutive
 * in-flight rows never collide. A collision would only cost a spurious wakeup,
 * not correctness. Concurrent jobs are offset by 16 slots each so two frames'
 * equal-numbered rows rarely share one (a collision is likewise benign).
 * The 16-slot stride means job indices themselves alias every SLOTS/16 jobs:
 * 4 at 64 slots, 8 at 128. Aliasing-free at NTP_MAX_JOBS would want 512, which
 * buys nothing but memory -- the cost of a hit is one spurious wake. */
#define NTP_CV_SLOTS 128
#define NTP_CV_OF(job_idx, row) ((((job_idx) << 4) + (row)) & (NTP_CV_SLOTS - 1))

/* Concurrent jobs the pool can hold. Registration blocks when full (jobs always
 * complete, so this bounds memory, not correctness). Live worst case:
 * staircase anchor + its reference B + both leaves (the deep B staircase has
 * a whole mini-GOP in flight at once) + their deblocks + a lookahead-fme
 * leg BATCH (up to 2*bframes small wavefronts riding alongside). At 8 the
 * table measured 707 ms of registration stall on a 2 s single-GOP 720p
 * encode with the B staircase engaged. A second concurrent chain adds
 * roughly its whole burst-side set, ~5-6 jobs, so the table is sized for it
 * here rather than at the point where a full table turns into a hang. */
#define NTP_MAX_JOBS 24

/* Longest start lead (start_lead). */
#define NTP_LEAD_MAX 16

/* Per-submitting-thread scratch lanes (see ntp_pool_slot). One lane per thread
 * that carves per-frame scratch, and lanes are claimed for the pool's lifetime.
 * The count is three fixed threads (encoder main, lookahead, fpipe bg) plus ONE
 * PER BURST SLOT (runner) plus, PER CHAIN, the driver, bemit and one per B
 * frame -- the last group is what the per-chain decomposition multiplies:
 *
 * 3 B frames, 3 bursts: 3 + 3 + 15 = 21
 * 7 B frames, 2 bursts: 3 + 2 + 18 = 23
 *
 * That ceiling is not what a run claims in practice: a thread takes a lane only
 * when it actually carves scratch, and while the chains are serialized only
 * one chain's three threads ever do. So the table is sized for the arithmetic,
 * not for a measurement: that rises to meet it the moment chains run
 * concurrently.
 *
 * Running out returns NULL and drops a caller onto its serial path SILENTLY --
 * a scheduling cliff, not a wrong bitstream -- so this leads the decomposition
 * rather than following it. A lane is an owner id plus eight grow-only
 * pointers; the headroom costs nothing worth counting. */
#define NTP_LANES 32

/* one cache line per row: every cell stores its own, and the row below reads it */
struct ntp_prog { _Atomic int n; char pad[60]; };

struct ntp_job {
    int   used;                 /* slot holds a live (or awaiting-wait) job */
    _Atomic int done;           /* all rows complete; waiter may release.
 * Atomic so job_wait can SPIN on it outside
 * the mutex (set under it, as always). */
    unsigned seq;               /* registration order; lowest = oldest */
    int   kind;                 /* 0 = wavefront, 1 = parallel-for */
    int   nrows, ncols;
    int   start_need;           /* kind 0: cells the row above has when a row starts */
    void (*thread_init)(void *, int);
    void (*cell_fn)(void *, int, int, int);
    void (*for_fn)(void *, int, int);
    void *ctx;
    /* External row gate (NULL = ungated). Called under the pool mutex: must be
 * cheap, non-blocking, MONOTONIC (once true for a row, stays true) and must
 * not touch the pool. */
    int  (*row_ready)(void *, int);
    void  *gate_ctx;
    int    prio;                /* latency-critical (ntp_prio_hint) */
    int    home;                /* L3 domain preferred for every unit (ntp_home_hint), -1 = none */
    void (*tail)(void *);       /* runs after each claim's rows (ntp_tail_hint) */
    void  *tail_ctx;
    int    hinted, pair, parks; /* ntp_park_hint; the rows are claimed in pairs, or may park */
    int      tag_idx;           /* prof: tag-table slot, -1 = untagged */
    uint64_t t_reg;             /* prof: registration timestamp */
    _Atomic int next_row;       /* next unclaimed row (kind 0; kind!=0 claims
 * through claimw below) */
    /* kind!=0 claim word: (seq32 << 32) | next_row, CAS-claimed with or
 * without the pool mutex (the worker fast path). The seq half
 * makes a stale CAS on a re-registered slot FAIL instead of stealing the
 * new job's rows -- slot reuse requires done, done requires every claimed
 * unit complete, so the only reachable hazard is the claim word itself,
 * and the seq tag closes it. */
    _Atomic uint64_t claimw;
    _Atomic int rows_done;      /* completed rows; == lowest incomplete row
 * for kind 0 (a row's last cell needs the row
 * above fully done, so kind-0 rows COMPLETE in
 * increasing order); a plain counter for
 * parallel-fors, advanced lock-free */
    pthread_cond_t done_cv;     /* the registering thread waits here */
    struct ntp_prog *progress;  /* progress[r].n = cells done in row r (kind 0) */
    _Atomic uint8_t *counted;   /* per-row completion mark (kind 0, marked by an
 * atomic exchange, under the pool mutex on the
 * locked path and lock-free on the row fast path)
 * -- was: written
 * under the pool mutex) -- a row counted twice
 * is a rows_done overcount, which the
 * incarnation traps catch downstream */
    _Atomic signed char *cdom;  /* L3 domain that claimed each row */
    _Atomic int *pneed;         /* cells the row above needs before a parked row goes on, 0 = not parked */
    int    progress_cap;
};

struct ntp_lane {
    _Atomic int used;
    pthread_t   owner;
    void       *sslot[8];
    size_t      scap[8];
};

/* A started row of a job that parks. Any worker can take up a parked one, so context
 * nthreads + k belongs to row slot k and not to a worker. */
struct ntp_row {
    int             used;       /* 0 = free, 1 = running, 2 = parked */
    unsigned        seq;        /* the job its context is set up for */
    struct ntp_job *j;
    int             r, c;
};

/* Worker-local, no locking. */
struct ntp_wctx {
    int      dom;               /* L3 domain, -1 without domains */
    int      fd;                /* own schedstat, -1 = not open */
    int      freed;             /* back on the whole mask */
    uint64_t t_chk, run, wait;  /* the last sample */
    int      row;               /* the ntp_row it ran last */
    unsigned cur_seq;           /* job seq of the last unit run (thread-local
 * state -- ME hpel -- currently installed) */
};

struct ntp_pool {
    int              nthreads;
    pthread_t       *threads;
    struct ntp_row  *row;                     /* [2 * nthreads], NULL with Y264_NTP_PARK=0 */
    int              nrow;                    /* rows not free */
    _Atomic int      nparked;
    _Atomic int      nwave;                   /* live hinted jobs */

    pthread_mutex_t  mtx;
    pthread_cond_t   slot_cv;                 /* submitters wait for a job slot */
    /* Idle workers sleep on their OWN condvar, registered in a LIFO stack; every
 * wake names its target explicitly (pop one / drain all at
 * shutdown) and removes it from the stack BEFORE
 * signalling, so `!in_stack[me]` is the wait predicate and no wake is ever
 * broadcast to workers that cannot use it (the thundering-herd scar). */
    pthread_cond_t  *worker_cv;               /* [nthreads] */
    int             *idle_stack;              /* [nthreads] worker ids */
    int             *in_stack;                /* [nthreads] membership flag */
    int              nidle_stack;
    /* One condvar per in-flight ROW (slot-hashed), not one for the whole pool.
 * Only row r ever waits on row r-1's progress, and exactly one worker owns
 * row r, so the producer knows precisely which single thread to wake. The
 * old single prog_cv had to BROADCAST, so every completed cell woke every
 * blocked worker to re-check and go back to sleep -- a thundering herd that
 * cost 8.2 ms per launch at 18 threads on an empty 45x80 grid (pure
 * overhead: no cell work at all). Rows in flight per job are consecutive
 * and at most nthreads, so with 64 slots and a 16-slot per-job offset no
 * two live rows share one in practice. */
    pthread_cond_t   prog_cv[NTP_CV_SLOTS];
    _Atomic int      wslot[NTP_CV_SLOTS];     /* waiters parked on each slot */
    /* prof only: when the producer broadcasts a slot it stamps the moment, so a
 * woken sleeper can split its stall into dep-wait + wake round-trip. */
    _Atomic uint64_t wsig[NTP_CV_SLOTS];
    _Atomic int      idlers;                  /* workers registered as idle */

    /* L3 domains (ndom > 1 only with several in the mask, see l3_setup).
     * Scheduling only: they decide which worker runs a row, never what it reads. */
    int              ndom, l3_bind, l3_counted;
    _Atomic int      l3_steer, l3_home;
    int              l3_watch;                /* narrow and bound, see l3_watch */
    _Atomic int      l3_freed;                /* gave its domains up */
    double           l3_peak;                 /* highest wait share of a window */
    struct { uint64_t run, wait; int n, bad; } l3_win[Y264_L3_MAXDOM];   /* bad = in a row */
#if defined(__linux__)
    cpu_set_t        mask;                    /* the creating thread's */
    unsigned         id;                      /* never reused, unlike the address */
#endif
    int              home_dom;                /* the last worker's domain */
    signed char     *wdom;                    /* [nthreads] */
    signed char      cpu_dom[Y264_L3_MAXCPU];

    int              lead;                    /* Y264_NTP_LEAD, 0 = start_lead's rule */
    int              pair;                    /* Y264_NTP_PAIR, -1 = when CPUs are shared */
    int              shared;                  /* the last verdict of cpus_shared */
    int              overlap;                 /* ntp_pool_overlap */
    long             parks;                   /* rows parked so far (pool mutex) */
    int              side_lead;               /* ntp_pool_side_lead */
    _Atomic uint64_t ran_ns, off_ns;          /* sampled row time; its off-CPU part */
    int              shutdown;
    unsigned         seq_next;                /* job registration counter */
    struct ntp_job   job[NTP_MAX_JOBS];

    /* Persistent per-lane wavefront scratch (see ntp_pool_slot): each thread
 * that submits work to this pool gets its own bank of 8 grow-only slots,
 * so two concurrent frames' run functions never carve the same buffer. */
    struct ntp_lane  lane[NTP_LANES];

    /* Y264_NTP_PROF (all zero-cost when prof == 0) */
    int               prof;
    uint64_t          t_create;
    struct ntp_wprof *wprof;                  /* [nthreads] */
    struct ntp_tagstat tag[NTP_PROF_TAGS];
    int               ntags;
    int               live_jobs;              /* registered, not yet done */
    uint64_t          empty_ns, t_empty0;     /* time with zero live jobs */
    _Atomic uint64_t  empty_pub, empty_since; /* the same clock, lock-free read */
    uint64_t          slot_wait_ns;           /* job_register table-full waits */
    long              njobs;
    long              wakes_one, wakes_all, kicks;
    _Atomic uint64_t  help_ns, help_rows;     /* units run by their submitters */
};

/* --- idle-stack wake primitives (pool mutex held for all of them) --- */

/* Remove worker `id` from the idle stack if present; returns 1 if it was. */
static int stack_remove(struct ntp_pool *p, int id)
{
    if (!p->in_stack[id])
        return 0;
    for (int i = p->nidle_stack - 1; i >= 0; i--)
        if (p->idle_stack[i] == id) {
            p->idle_stack[i] = p->idle_stack[--p->nidle_stack];
            break;
        }
    p->in_stack[id] = 0;
    return 1;
}

/* Wake one idle worker (LIFO -- warmest cache first). */
static void wake_one(struct ntp_pool *p)
{
    if (p->nidle_stack == 0)
        return;
    int id = p->idle_stack[--p->nidle_stack];
    p->in_stack[id] = 0;
    if (p->prof) p->wakes_one++;
    pthread_cond_signal(&p->worker_cv[id]);
}

/* Wake an idle worker of L3 domain d, else any. */
static void wake_dom(struct ntp_pool *p, int d)
{
    if (atomic_load_explicit(&p->l3_steer, memory_order_relaxed) && d >= 0)
        for (int i = p->nidle_stack - 1; i >= 0; i--) {
            int id = p->idle_stack[i];
            if (p->wdom[id] != d)
                continue;
            p->idle_stack[i] = p->idle_stack[p->nidle_stack - 1];
            p->idle_stack[p->nidle_stack - 1] = id;
            break;
        }
    wake_one(p);
}

/* The L3 domain that should claim job j's row r: the job's home, else the
 * one that claimed the row above, whose freshly written cells row r reads.
 * -1 = any. */
static inline int row_dom(const struct ntp_pool *p, struct ntp_job *j, int r)
{
    if (p->ndom < 2)
        return -1;
    if (j->home >= 0)
        return j->home;
    if (j->kind != 0 || r <= 0)
        return -1;
    return atomic_load_explicit(&j->cdom[r - 1], memory_order_relaxed);
}

static inline int dom_ok(const struct ntp_pool *p, struct ntp_job *j, int r, int dom)
{
    int d = row_dom(p, j, r);
    return d < 0 || d == dom;
}

/* Wake every idle worker (shutdown only). */
static void wake_all(struct ntp_pool *p)
{
    if (p->prof && p->nidle_stack > 0) p->wakes_all++;
    while (p->nidle_stack > 0)
        wake_one(p);
}

/* How far ahead the row above must be before a row starts. Its first cell
 * needs 2 (or ncols); waiting for more keeps the row from stalling on every
 * cell behind a slightly slower row above. The whole pool's rows, one lead
 * apart, still span at most half the grid, so the wait never idles a worker
 * that the wavefront could feed. side = not a frame's rows (ntp_pool_side_lead). */
static int start_lead(const struct ntp_pool *p, int ncols, int side)
{
    int n = p->lead ? p->lead : ncols / (2 * p->nthreads);
    if (!p->lead && n > NTP_LEAD_MAX) n = NTP_LEAD_MAX;
    if (!p->lead && side && n < p->side_lead)       /* past half, rows run one by one */
        n = p->side_lead < ncols / 2 ? p->side_lead : ncols / 2;
    if (n < 2) n = 2;
    return n < ncols ? n : ncols;
}

/* Rows a claim at row r takes. */
static inline int claim_span(struct ntp_job *j, int r)
{
    return j->pair && r + 1 < j->nrows &&
           (!j->row_ready || j->row_ready(j->gate_ctx, r + 1)) ? 2 : 1;
}

/* Are other threads taking this pool's CPUs? Workers sample how much of their
 * row time they were runnable but off the CPU. (pool mutex held) */
#define NTP_SHARE_WINDOW_NS 100000000u
#define NTP_SHARED_PCT 10
static int cpus_shared(struct ntp_pool *p)
{
    uint64_t ran = atomic_load_explicit(&p->ran_ns, memory_order_relaxed);
    uint64_t off = atomic_load_explicit(&p->off_ns, memory_order_relaxed);
    if (ran >= NTP_SHARE_WINDOW_NS) {
        p->shared = off * 100 > ran * NTP_SHARED_PCT;
        atomic_fetch_sub_explicit(&p->ran_ns, ran / 2, memory_order_relaxed);
        atomic_fetch_sub_explicit(&p->off_ns, off / 2, memory_order_relaxed);
    }
    return p->shared;
}

/* Claim one parallel-for row. Safe with OR without the pool mutex: the CAS
 * carries the job's seq in the high half, so a claim racing a slot reuse
 * fails on the seq tag rather than bumping the new job's counter. -1 = no
 * row (exhausted, or the slot moved on). nrows is the caller's copy of the
 * row count for incarnation seq32: an unlocked claimer must not read the
 * slot's field, which a re-register rewrites before it moves claimw to the
 * new seq, so a stale claimer could pair its old seq with the new count and
 * claim a row past the end of the job it finished. */
static int job_claim_pfor(struct ntp_job *j, unsigned seq32, int nrows)
{
    for (;;) {
        uint64_t w = atomic_load_explicit(&j->claimw, memory_order_acquire);
        if ((unsigned)(w >> 32) != seq32)
            return -1;
        uint32_t r = (uint32_t)w;
        if (r >= (uint32_t)nrows)
            return -1;
        if (atomic_compare_exchange_weak_explicit(&j->claimw, &w, w + 1,
                memory_order_acq_rel, memory_order_relaxed))
            return (int)r;
    }
}

/* INCARNATION TRAP: a NULL j->cell_fn call from the kind-0 path means a job
 * slot changed identity under a running worker, which every hold invariant
 * individually forbids. Every claim stamps the incarnation (seq); run
 * entry and every cell verify it
 * and abort with the full state, so the violated invariant names itself
 * instead of leaving a corpse. Integer compares against already-hot fields:
 * cheap enough to keep armed permanently. */
static void ntp_trap(struct ntp_pool *p, struct ntp_job *j, const char *site,
                     int idx, unsigned want_seq, int r, int c)
{
    fprintf(stderr,
        "NTP INCARNATION TRAP @ %s: worker=%d job=%d want_seq=%u\n"
        "  j: used=%d done=%d seq=%u kind=%d nrows=%d ncols=%d\n"
        "  rows_done=%d claimw=0x%llx next_row=%d cell_fn=%p for_fn=%p r=%d c=%d\n",
        site, idx, (int)(j - p->job), want_seq,
        j->used, (int)j->done, j->seq, j->kind, j->nrows, j->ncols,
        (int)atomic_load_explicit(&j->rows_done, memory_order_relaxed),
        (unsigned long long)atomic_load_explicit(&j->claimw, memory_order_relaxed),
        atomic_load_explicit(&j->next_row, memory_order_relaxed), (void *)j->cell_fn, (void *)j->for_fn, r, c);
    abort();
}
#define NTP_CHECK(p, j, want, site, idx, r, c) do {                         \
        if ((j)->seq != (want) || !(j)->used ||                             \
            ((j)->kind == 0 ? !(j)->cell_fn : !(j)->for_fn))                \
            ntp_trap((p), (j), (site), (idx), (want), (r), (c));            \
    } while (0)

/* kind!=0's unclaimed-row count lives in claimw; kind 0 keeps next_row. */
static inline int job_rows_claimed(const struct ntp_job *j)
{
    return j->kind != 0
         ? (int)(uint32_t)atomic_load_explicit(
               (_Atomic uint64_t *)&j->claimw, memory_order_relaxed)
         : atomic_load_explicit(&j->next_row, memory_order_relaxed);
}

/* Is job j's next unclaimed row ready to start right now? (pool mutex held) */
static int job_next_ready(const struct ntp_pool *p, struct ntp_job *j)
{
    if (!j->used || j->done || job_rows_claimed(j) >= j->nrows)
        return 0;
    if (j->kind == 1)
        return 1;                             /* parallel-for: always ready */
    int r = atomic_load_explicit(&j->next_row, memory_order_relaxed);
    if (j->parks && p->nrow == 2 * p->nthreads)
        return 0;
    if (j->row_ready && !j->row_ready(j->gate_ctx, r))
        return 0;
    if (r == 0)
        return 1;
    return atomic_load_explicit(&j->progress[r - 1].n, memory_order_acquire)
           >= j->start_need;
}

/* prof: WHY is nothing claimable right now? Scanned at idle-sleep entry under
 * the pool mutex (same context and cost class as job_next_ready). Priority
 * gate > ramp > tail: when several live jobs block for different reasons the
 * most actionable one is reported. */
static int idle_class(struct ntp_pool *p)
{
    int gate = 0, ramp = 0, tail = 0;
    for (int i = 0; i < NTP_MAX_JOBS; i++) {
        struct ntp_job *j = &p->job[i];
        if (!j->used || j->done)
            continue;
        if (job_rows_claimed(j) >= j->nrows) {
            tail = 1;                    /* rows all claimed, still running */
        } else if (j->kind == 0) {
            int r = atomic_load_explicit(&j->next_row, memory_order_relaxed);
            if (j->row_ready && !j->row_ready(j->gate_ctx, r))
                gate = 1;
            else if (r > 0 &&
                     atomic_load_explicit(&j->progress[r - 1].n,
                                          memory_order_acquire) < j->start_need)
                ramp = 1;
        }
    }
    return gate ? NPW_GATE : ramp ? NPW_RAMP : tail ? NPW_TAIL : NPW_NOJOB;
}

/* Pool-empty time accumulated so far, including the interval in progress.
 * Called under p->mtx, which is where both live_jobs and t_empty0 are written. */
static uint64_t empty_acc(const struct ntp_pool *p, uint64_t now)
{
    return p->empty_ns + (p->live_jobs == 0 ? now - p->t_empty0 : 0);
}

/* A claimable fresh row for this worker. Job choice: the job
 * the worker LAST ran wins when it has a ready row (AFFINITY -- keeps a
 * worker's consecutive rows on one frame: warm caches, no per-row
 * init/attach churn; without it a two-frame pool ping-pongs workers between
 * frames on every row), else the OLDEST ready job (drain order). With L3
 * steering, a row of another job whose row above ran in this worker's
 * domain goes before a cross-domain row of its own job. A job homed in
 * another domain comes last: its home workers take it, this one only when
 * nothing else is ready, its own job before the oldest. w may be NULL (a
 * peek with no affinity).
 * (pool mutex held; does not claim -- doubles as a peek.) */
static struct ntp_job *pick_fresh(struct ntp_pool *p, const struct ntp_wctx *w)
{
    struct ntp_job *best = NULL, *aff = NULL, *hi = NULL, *near = NULL, *far = NULL;
    unsigned aseq = w ? w->cur_seq : 0;         /* seq counter starts at 1 */
    int steer = w && atomic_load_explicit(&p->l3_steer, memory_order_relaxed), aff_ok = 0;
    for (int i = 0; i < NTP_MAX_JOBS; i++) {
        struct ntp_job *j = &p->job[i];
        if (!job_next_ready(p, j))
            continue;
        if (w && j->home >= 0 && j->home != w->dom) {
            if (!far || j->seq == aseq || (far->seq != aseq && j->seq < far->seq))
                far = j;
            continue;
        }
        int d = steer ? row_dom(p, j, atomic_load_explicit(&j->next_row,
                                                           memory_order_relaxed)) : -1;
        if (steer && d == w->dom && (!near || j->seq < near->seq))
            near = j;
        if (aseq && j->seq == aseq) {
            aff = j;
            aff_ok = d < 0 || d == w->dom;
        }
        if (j->prio && (!hi || j->seq < hi->seq))
            hi = j;
        if (!best || j->seq < best->seq)
            best = j;
    }
    /* Oldest ready LATENCY-CRITICAL job first (a blocked submitter is
 * waiting on it, and it is short by contract; without this both the
 * oldest-first drain order AND affinity let a long analyze wavefront
 * starve the small lookahead grids -- the budget's 0.7x lookahead_lr),
 * then affinity (warm caches, no init churn), then oldest (drain
 * order). The switch-back cost is one thread_init (~a frame-struct
 * copy), paid once per excursion, microseconds against the milliseconds
 * the blocked submitter recovers. */
    return hi ? hi : (aff && aff_ok) ? aff : near ? near : aff ? aff : best ? best : far;
}

/* The oldest parked row that can go on, one of this domain first. (pool mutex held) */
static struct ntp_row *pick_parked(struct ntp_pool *p, int dom)
{
    struct ntp_row *best = NULL;
    int bd = 0;
    if (atomic_load_explicit(&p->nparked, memory_order_relaxed) == 0)
        return NULL;
    for (int i = 0; i < 2 * p->nthreads; i++) {
        struct ntp_row *w = &p->row[i];
        if (w->used != 2 || atomic_load_explicit(&w->j->progress[w->r - 1].n, memory_order_acquire) <
                            atomic_load_explicit(&w->j->pneed[w->r], memory_order_relaxed))
            continue;
        int d = dom < 0 || dom_ok(p, w->j, w->r, dom);
        if (!best || d > bd || (d == bd && (w->j->seq < best->j->seq || (w->j == best->j && w->r < best->r))))
            best = w, bd = d;
    }
    return best;
}

/* Record the claiming domain of row r; prof counts the cross-domain claims. */
static void note_claim_dom(struct ntp_pool *p, struct ntp_job *j, int idx, int r)
{
    if (p->ndom < 2)
        return;
    atomic_store_explicit(&j->cdom[r], p->wdom[idx], memory_order_relaxed);
    if (r == 0 || !p->prof)
        return;
    p->wprof[idx].xrows++;
    if (atomic_load_explicit(&j->cdom[r - 1], memory_order_relaxed) != p->wdom[idx])
        p->wprof[idx].xdom++;
}

/* prof: count a claim of a homed job, and whether it ran outside the home */
static inline void note_home(struct ntp_pool *p, int home, int idx, int dom)
{
    if (p->prof && home >= 0) {
        p->wprof[idx].hclaims++;
        p->wprof[idx].hxdom += home != dom;
    }
}

static inline void run_cell(struct ntp_pool *p, struct ntp_job *j, int idx, int ctx, int r, int c)
{
    if (p->prof < 2) {
        j->cell_fn(j->ctx, ctx, r, c);
    } else {                        /* deep mode: is a stalled dependency a
 * slow CELL or an off-CPU producer? */
        uint64_t t0 = prof_now();
        j->cell_fn(j->ctx, ctx, r, c);
        p->wprof[idx].hcell[hbucket(prof_now() - t0)]++;
    }
}

/* Row r has `done` cells now: store that and wake whoever it lets run. */
static inline void row_publish(struct ntp_pool *p, struct ntp_job *j, int idx, int r, int done)
{
    atomic_store_explicit(&j->progress[r].n, done, memory_order_release);
    /* Wake ONLY the row below, the single row that can be gated on this
 * progress -- and only pay the mutex when it is actually blocked (the
 * common case, once the wavefront is flowing, is a pure atomic store and
 * no lock). The seq_cst fence orders this store before the waiter-count
 * load, pairing with the waiter's fence so we never miss a waiter that
 * just registered (see the wait section above). */
    atomic_thread_fence(memory_order_seq_cst);
    int wake = NTP_CV_OF((int)(j - p->job), r + 1);
    if (atomic_load_explicit(&p->wslot[wake], memory_order_relaxed) > 0) {
        pthread_mutex_lock(&p->mtx);
        if (p->prof)                  /* prof: stamp for the sleeper's split */
            atomic_store_explicit(&p->wsig[wake], prof_now(),
                                  memory_order_relaxed);
        pthread_cond_broadcast(&p->prog_cv[wake]);
        pthread_mutex_unlock(&p->mtx);
    }
    /* Idle-worker wake (only when someone is sleeping, i.e. the pool is
 * starved -- a saturated single-job run never pays this): the count hit
 * the start need, so row r+1 became CLAIMABLE -> wake ONE. Fence pairing
 * as above: an idler registers, fences, then re-scans before
 * sleeping, so either we see it here or its re-scan sees our progress
 * store. */
    if (atomic_load_explicit(&p->idlers, memory_order_relaxed) > 0 &&
        (done == j->start_need || (j->parks && r + 1 < j->nrows &&
          atomic_load_explicit(&j->pneed[r + 1], memory_order_relaxed) == done))) {
        pthread_mutex_lock(&p->mtx);
        wake_dom(p, p->ndom > 1 ? p->wdom[idx] : -1);
        pthread_mutex_unlock(&p->mtx);
    }
}

static int work_ready(struct ntp_pool *p)
{
    pthread_mutex_lock(&p->mtx);
    int any = pick_parked(p, -1) || pick_fresh(p, NULL);
    pthread_mutex_unlock(&p->mtx);
    return any;
}

/* Leave a row at cell c until the row above is well ahead again. */
static void park_row(struct ntp_pool *p, struct ntp_row *row, int c)
{
    struct ntp_job *j = row->j;
    int need = c + (j->start_need > NTP_RESUME_LEAD ? j->start_need : NTP_RESUME_LEAD);
    pthread_mutex_lock(&p->mtx);
    row->c = c;
    row->used = 2;
    p->parks++;
    atomic_store_explicit(&j->pneed[row->r], need < j->ncols ? need : j->ncols, memory_order_relaxed);
    atomic_fetch_add_explicit(&p->nparked, 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_seq_cst);      /* pairs with row_publish's */
    pthread_mutex_unlock(&p->mtx);
}

/* Run row r of job j to the end, and with n == 2 row r + 1 one cell behind
 * it under thread index idx + nthreads. A stall on the row above spins, then
 * parks the row (returns 0) or sleeps on its wake slot. A row that may park
 * sleeps only in the last wavefront, and only while no row is parked. */
static int run_row(struct ntp_pool *p, struct ntp_job *j, int idx, int r, int n,
                   struct ntp_row *row, uint64_t *slept)
{
    int ctx = row ? p->nthreads + (int)(row - p->row) : idx;
    int ncols = j->ncols;
    int ji = (int)(j - p->job);
    unsigned seq0 = j->seq;                 /* incarnation at entry (trap) */
    NTP_CHECK(p, j, seq0, "row-entry", idx, r, 0);
    struct ntp_wprof *wp = p->prof ? &p->wprof[idx] : NULL;
    uint64_t t_row = wp ? prof_now() : 0, stall_ns = 0;
    int nstall = 0;             /* prof: stalls so far in this row */
    int above = 0;              /* the last progress seen of the row above */
    for (int c = row ? row->c : 0; c < ncols; c++) {
        NTP_CHECK(p, j, seq0, "cell", idx, r, c);
        if (r > 0) {
            /* need the top-right neighbour (r-1, c+1) done, i.e. progress[r-1] >=
 * c+2 -- but clamp to ncols: on the last column c+1 is out of bounds,
 * so the requirement is just "row r-1 fully done" (progress == ncols),
 * never the unreachable ncols+1. */
            int need = (c + 2 < ncols) ? c + 2 : ncols;
            if (above < need)
                above = atomic_load_explicit(&j->progress[r - 1].n, memory_order_acquire);
            if (above < need) {
                int slot = NTP_CV_OF(ji, r);
                uint64_t t_st = wp ? prof_now() : 0;
                struct ntp_sitestat *ss = wp ? &wp->site[nstall ? NSS_MID
                                                                : NSS_ENTRY] : NULL;
                nstall++;
                if (ss)
                    ss->deficit[defbucket(need -
                        atomic_load_explicit(&j->progress[r - 1].n,
                                             memory_order_relaxed))]++;
                /* never sleep while a row is parked: it may be above, with no worker left for it */
                int leave = row && (atomic_load_explicit(&p->nwave, memory_order_relaxed) > 1 ||
                                    atomic_load_explicit(&p->nparked, memory_order_relaxed) > 0);
                {                           /* poll the dependency before sleeping */
                    int _sat = 0;
                    NTP_SPIN_WAIT(leave ? NTP_PARK_SPIN_NS : NTP_SPIN_NS,
                        atomic_load_explicit(&j->progress[r - 1].n,
                                             memory_order_acquire) >= need);
                    if (!_sat && leave && !work_ready(p))
                        NTP_SPIN_WAIT(NTP_SPIN_NS, atomic_load_explicit(&j->progress[r - 1].n,
                                                                        memory_order_acquire) >= need);
                    if (_sat) {
                        if (wp) {
                            uint64_t d = prof_now() - t_st;
                            stall_ns += d;
                            ss->spin_ns += d; ss->spin_hit++;
                            ss->hspin[hbucket(d)]++;
                        }
                        goto satisfied;
                    }
                    /* spin burn stays inside the midrow stall accounting */
                }
                if (leave) {
                    int tag = j->tag_idx;       /* the job may end once the row is parked */
                    park_row(p, row, c);
                    if (wp) {
                        uint64_t spun = prof_now() - t_st, busy = t_st - t_row - stall_ns;
                        wp->busy_ns += busy;
                        wp->midrow_ns += stall_ns + spun;
                        ss->spin_ns += spun;
                        if (tag >= 0) {
                            atomic_fetch_add_explicit(&p->tag[tag].busy_ns, busy, memory_order_relaxed);
                            atomic_fetch_add_explicit(&p->tag[tag].midrow_ns, stall_ns + spun, memory_order_relaxed);
                        }
                    }
                    return 0;
                }
                pthread_mutex_lock(&p->mtx);
                if (atomic_load_explicit(&j->progress[r - 1].n,
                                         memory_order_acquire) >= need) {
                    pthread_mutex_unlock(&p->mtx);   /* raced: satisfied already */
                    if (wp) {
                        uint64_t d = prof_now() - t_st;
                        stall_ns += d;
                        ss->spin_ns += d; ss->raced++;
                        ss->hspin[hbucket(d)]++;
                    }
                    goto satisfied;
                }
                /* Register as a waiter (once) BEFORE the re-check, and fence, so the
 * producer -- which stores progress then loads the slot's waiter
 * count WITHOUT the lock -- can never read 0 while we are about to
 * sleep on an already-satisfied condition. The seq_cst fence here
 * pairs with the producer's fence (below) to give the StoreLoad
 * ordering between our {wslot++, load progress} and its {store
 * progress, load wslot}: either it sees our wslot++ (and wakes us) or
 * we see its progress store (and don't wait). Doing the increment
 * INSIDE the loop after the check with only relaxed ordering gives a
 * rare lost wakeup that hangs the whole encode (one worker stuck here
 * => the job never completes => the join never returns). */
                uint64_t t_sl = prof_now();
                atomic_fetch_add_explicit(&p->wslot[slot], 1, memory_order_relaxed);
                atomic_thread_fence(memory_order_seq_cst);
                while (atomic_load_explicit(&j->progress[r - 1].n,
                                            memory_order_acquire) < need)
                    pthread_cond_wait(&p->prog_cv[slot], &p->mtx);
                atomic_fetch_sub_explicit(&p->wslot[slot], 1, memory_order_relaxed);
                *slept += prof_now() - t_sl;
                /* read the producer's signal stamp while still under the mutex
 * it stamped it under */
                uint64_t t_sig = wp ? atomic_load_explicit(&p->wsig[slot],
                                                   memory_order_relaxed) : 0;
                pthread_mutex_unlock(&p->mtx);
                if (wp) {
                    uint64_t now = prof_now(), d = now - t_st;
                    stall_ns += d;
                    wp->midrow_cnt++;
                    ss->sleep_ns += d; ss->slept++;
                    ss->hsleep[hbucket(d)]++;
                    if (t_sig > t_st && t_sig <= now) {   /* our waker's stamp */
                        ss->dep_ns  += t_sig - t_st;
                        ss->wake_ns += now - t_sig;
                        ss->wake_n++;
                        ss->hwake[hbucket(now - t_sig)]++;
                    }
                }
            }
        }
satisfied:
        run_cell(p, j, idx, ctx, r, c);
        if (n == 1) {
            row_publish(p, j, idx, r, c + 1);
        } else if (c > 0) {
            run_cell(p, j, idx, idx + p->nthreads, r + 1, c - 1);
            row_publish(p, j, idx, r + 1, c);
        }
    }
    if (n == 2) {
        atomic_store_explicit(&j->progress[r].n, ncols, memory_order_relaxed);
        run_cell(p, j, idx, idx + p->nthreads, r + 1, ncols - 1);
        row_publish(p, j, idx, r + 1, ncols);
    }
    if (wp) {
        uint64_t now = prof_now();
        wp->busy_ns += now - t_row - stall_ns;
        wp->midrow_ns += stall_ns;
        wp->rows += n;
        if (j->tag_idx >= 0) {
            atomic_fetch_add_explicit(&p->tag[j->tag_idx].busy_ns,
                                      now - t_row - stall_ns, memory_order_relaxed);
            atomic_fetch_add_explicit(&p->tag[j->tag_idx].midrow_ns, stall_ns,
                                      memory_order_relaxed);
            atomic_fetch_add_explicit(&p->tag[j->tag_idx].rows, n,
                                      memory_order_relaxed);
        }
    }
    return 1;
}

/* 0 = no thread clock */
static uint64_t thread_cpu_now(void)
{
#ifdef CLOCK_THREAD_CPUTIME_ID
    struct timespec ts;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0)
        return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
#endif
    return 0;
}

/* Run a claim: its rows, sampled for cpus_shared, then the job's tail. The
 * claim is still uncounted, so the job and its contexts are alive. 0 = parked. */
static int run_claim(struct ntp_pool *p, struct ntp_job *j, int idx, int r, int n, struct ntp_row *row)
{
    int sample = j->hinted && (-r & 3) < n;     /* covers a fourth row */
    uint64_t slept = 0, t0 = sample ? prof_now() : 0, c0 = sample ? thread_cpu_now() : 0;
    int whole = run_row(p, j, idx, r, n, row, &slept);
    if (sample) {
        uint64_t c1 = thread_cpu_now(), ran = prof_now() - t0 - slept;
        atomic_fetch_add_explicit(&p->ran_ns, ran, memory_order_relaxed);
        if (c0 && c1 && ran > c1 - c0)      /* without a clock: not shared */
            atomic_fetch_add_explicit(&p->off_ns, ran - (c1 - c0), memory_order_relaxed);
    }
    if (whole && j->tail)
        j->tail(j->tail_ctx);
    return whole;
}

/* Name the calling thread so a profile attributes by role (E4: unnamed
 * threads made the per-thread counter split useless). Best effort, no
 * error path: a name is a diagnostic, never a dependency. */
static void y264_thread_name(const char *name)
{
#if defined(__APPLE__)
    pthread_setname_np(name);
#elif defined(__linux__)
    pthread_setname_np(pthread_self(), name);
#else
    (void)name;
#endif
}

#if defined(__linux__)
static cpu_set_t dom_mask(const struct ntp_pool *p, int d)
{
    cpu_set_t m;
    CPU_ZERO(&m);
    for (int c = 0; c < Y264_L3_MAXCPU && c < CPU_SETSIZE; c++)
        if (p->cpu_dom[c] == d) CPU_SET(c, &m);
    return m;
}

/* back on the creating thread's mask, unless someone replaced `set` since */
static void unbind(const struct ntp_pool *p, const cpu_set_t *set)
{
    cpu_set_t m;
    if (sched_getaffinity(0, sizeof m, &m) == 0 && CPU_EQUAL(&m, set))
        pthread_setaffinity_np(pthread_self(), sizeof p->mask, &p->mask);
}

/* ns the calling thread has run and has waited for a CPU; returns 0 if unreadable */
static int sched_wait(int fd, uint64_t *run, uint64_t *wait)
{
    char b[96];
    ssize_t n = fd < 0 ? -1 : pread(fd, b, sizeof b - 1, 0);
    if (n <= 0)
        return 0;
    b[n] = 0;
    unsigned long long r, w, n_run;
    if (sscanf(b, "%llu %llu %llu", &r, &w, &n_run) != 3 || !n_run)
        return 0;                           /* 0 0 0: the kernel keeps no count */
    *run = r; *wait = w;
    return 1;
}

static int sched_wait_open(void)
{
    return open("/proc/thread-self/schedstat", O_RDONLY | O_CLOEXEC);
}
#endif

/* A narrow pool can't see what other processes picked, but its workers then
 * wait for a CPU. Two windows in a row over the limit free the pool for good,
 * and so does a second pool in this process. */
#define L3_CHK_NS   20000000u
#define L3_WAIT_MAX 0.30                     /* waiting share of runnable time */

static _Atomic int l3_live;                  /* live pools counted by l3_setup */

#if defined(__linux__)
static void l3_free(struct ntp_pool *p)
{
    atomic_store_explicit(&p->l3_steer, 0, memory_order_relaxed);
    atomic_store_explicit(&p->l3_home, 0, memory_order_relaxed);
    atomic_store_explicit(&p->l3_freed, 1, memory_order_relaxed);
}
#endif

static void l3_watch(struct ntp_pool *p, struct ntp_wctx *w)
{
#if defined(__linux__)
    if (!p->l3_watch || w->freed)
        return;
    if (atomic_load_explicit(&l3_live, memory_order_relaxed) > 1)
        l3_free(p);
    if (atomic_load_explicit(&p->l3_freed, memory_order_relaxed)) {
        cpu_set_t m = dom_mask(p, w->dom);
        unbind(p, &m);
        w->freed = 1;
        return;
    }
    uint64_t now = prof_now(), run, wait;
    if (now - w->t_chk < L3_CHK_NS)
        return;
    int first = !w->t_chk;
    if (first)
        w->fd = sched_wait_open();
    w->t_chk = now;
    if (!sched_wait(w->fd, &run, &wait)) {
        l3_free(p);                          /* never bound unwatched */
        return;
    }
    uint64_t dr = run - w->run, dw = wait - w->wait;
    w->run = run; w->wait = wait;
    if (first)
        return;
    pthread_mutex_lock(&p->mtx);
    uint64_t sr = p->l3_win[w->dom].run += dr, sw = p->l3_win[w->dom].wait += dw;
    if (sr + sw >= (uint64_t)p->l3_win[w->dom].n * L3_CHK_NS) {
        double share = (double)sw / (double)(sr + sw);
        if (share > p->l3_peak) p->l3_peak = share;
        p->l3_win[w->dom].run = p->l3_win[w->dom].wait = 0;
        p->l3_win[w->dom].bad = share > L3_WAIT_MAX ? p->l3_win[w->dom].bad + 1 : 0;
        if (p->l3_win[w->dom].bad >= 2)
            l3_free(p);
    }
    pthread_mutex_unlock(&p->mtx);
#else
    (void)p; (void)w;
#endif
}

/* prof: charge one parallel-for unit to its job's tag */
static void tag_unit(struct ntp_pool *p, const struct ntp_job *j, uint64_t dt)
{
    if (j->tag_idx < 0) return;
    atomic_fetch_add_explicit(&p->tag[j->tag_idx].busy_ns, dt, memory_order_relaxed);
    atomic_fetch_add_explicit(&p->tag[j->tag_idx].rows, 1, memory_order_relaxed);
}

/* Every unit has run: release the submitter (pool mutex held). */
static void job_finish(struct ntp_pool *p, struct ntp_job *j)
{
    j->done = 1;
    if (j->hinted) atomic_fetch_sub_explicit(&p->nwave, 1, memory_order_relaxed);
    if (p->prof) {
        uint64_t now = prof_now();
        if (j->tag_idx >= 0) {
            atomic_fetch_add_explicit(&p->tag[j->tag_idx].span_ns,
                                      now - j->t_reg, memory_order_relaxed);
            atomic_fetch_add_explicit(&p->tag[j->tag_idx].jobs, 1,
                                      memory_order_relaxed);
        }
        if (--p->live_jobs == 0) {
            p->t_empty0 = now;
            atomic_store_explicit(&p->empty_since, now, memory_order_release);
        }
    }
    pthread_cond_broadcast(&j->done_cv);
}

static void *worker_main(void *arg)
{
    struct ntp_pool *p = ((void **)arg)[0];
    int idx = (int)(intptr_t)((void **)arg)[1];
    free(arg);
    { char nm[24]; snprintf(nm, sizeof nm, "y264-w%d", idx); y264_thread_name(nm); }
#if defined(__linux__)
    if (p->l3_bind) {
        cpu_set_t m = dom_mask(p, p->wdom[idx]);
        pthread_setaffinity_np(pthread_self(), sizeof m, &m);   /* best effort */
    }
#endif
    struct ntp_wctx w = { .fd = -1 };
    w.dom = p->ndom > 1 ? p->wdom[idx] : -1;
    w.row = idx;

    pthread_mutex_lock(&p->mtx);
    for (;;) {
        struct ntp_job *j = NULL;
        int r, n = 1;
        /* Iterations that reach the run below never slept (every idle path
 * `continue`s), so this measures the pure claim-scan hold. */
        uint64_t t_it = p->prof ? prof_now() : 0;
        struct ntp_row *row = pick_parked(p, w.dom);
        j = pick_fresh(p, &w);
        if (row && !(j && j->prio)) {
            row->used = 1;
            j = row->j; r = row->r;
            w.row = (int)(row - p->row);
            atomic_store_explicit(&j->pneed[r], 0, memory_order_relaxed);
            atomic_fetch_sub_explicit(&p->nparked, 1, memory_order_relaxed);
            goto claimed;
        }
        row = NULL;
        if (!j) {
            if (p->shutdown)
                break;
            /* Register as an idler (idlers counter + own slot on the idle
 * stack) BEFORE the final re-scan; the fence pairs with the
 * producers': either they see idlers > 0 and name us (or some
 * idler) as a wake target, or the re-scan sees their progress/
 * publish. Registration, re-scan and the wait all happen under
 * the pool mutex, and every waker removes its target from the
 * stack under it too: no lost-wakeup window. */
            atomic_fetch_add_explicit(&p->idlers, 1, memory_order_relaxed);
            p->idle_stack[p->nidle_stack++] = idx;
            p->in_stack[idx] = 1;
            atomic_thread_fence(memory_order_seq_cst);
            if (!(j = pick_fresh(p, &w)) && !pick_parked(p, -1)) {
                int cls = 0;
                uint64_t t_idle = 0, e0 = 0;
                if (p->prof) {
                    cls = idle_class(p); t_idle = prof_now();
                    e0 = empty_acc(p, t_idle);
                }
                while (p->in_stack[idx] && !p->shutdown)
                    pthread_cond_wait(&p->worker_cv[idx], &p->mtx);
                if (p->prof) {
                    /* The class is what was blocking at ENTRY; a sleep that
 * outlives the last live job spends its remainder with
 * the pool empty, and billing all of it to `tail`
 * inflated that bucket by the whole serial term (the
 * 08-15 audit read 31% of tail against 2% of nojob on a
 * cell whose pool-empty was 28% of the wall). The
 * pool's own empty clock splits the interval exactly. */
                    uint64_t now = prof_now(), d = now - t_idle;
                    uint64_t emp = empty_acc(p, now) - e0;
                    if (emp > d) emp = d;
                    p->wprof[idx].idle_ns[cls] += d - emp;
                    p->wprof[idx].idle_cnt[cls]++;
                    if (emp) {
                        p->wprof[idx].idle_ns[NPW_NOJOB] += emp;
                        if (cls != NPW_NOJOB) p->wprof[idx].idle_cnt[NPW_NOJOB]++;
                    }
                }
                atomic_fetch_sub_explicit(&p->idlers, 1, memory_order_relaxed);
                continue;
            }
            stack_remove(p, idx);          /* found work: withdraw */
            atomic_fetch_sub_explicit(&p->idlers, 1, memory_order_relaxed);
            if (!j)
                continue;
        }
        if (j->kind != 0) {
            r = job_claim_pfor(j, j->seq, j->nrows);
            if (r < 0)
                continue;   /* lost the row to a lock-free claimer: rescan */
        } else {
            /* E3 made next_row a shared CAS counter: a row-fast claimer can
 * advance it between pick_fresh's readiness check and this claim,
 * so re-validate and claim atomically; on any change, rescan (the
 * same "lost the row to a lock-free claimer" rule as kind!=0). */
            int r0 = atomic_load_explicit(&j->next_row, memory_order_relaxed);
            if (!job_next_ready(p, j))
                continue;
            n = claim_span(j, r0);
            if (!atomic_compare_exchange_strong_explicit(&j->next_row, &r0, r0 + n,
                                                         memory_order_acq_rel, memory_order_relaxed))
                continue;
            r = r0;
        }
        if (p->prof) {
            p->wprof[idx].claims++;
            if (j->kind == 0 && r > 0)   /* how much lead did we claim with? */
                p->wprof[idx].lead[leadbucket(
                    atomic_load_explicit(&j->progress[r - 1].n,
                                         memory_order_relaxed))]++;
        }
        if (j->parks) {
            for (int i = 0; p->row[w.row].used; i++) w.row = i;
            row = &p->row[w.row];
            row->used = 1; row->j = j; row->r = r; row->c = 0;
            p->nrow++;
        }
claimed:
        for (int k = 0; j->kind == 0 && k < n; k++)
            note_claim_dom(p, j, idx, r + k);
        note_home(p, j->home, idx, w.dom);
        /* Cascade: if claimable work remains beyond the unit we just took and
 * another worker is idle, wake one -- keeps the invariant "runnable
 * work + idle worker => a wakeup is in flight" through multi-row
 * events (job registration, a kick opening several rows). */
        if (atomic_load_explicit(&p->idlers, memory_order_relaxed) > 0) {
            struct ntp_row *k = pick_parked(p, -1);
            struct ntp_job *n = k ? NULL : pick_fresh(p, NULL);
            if (k)
                wake_dom(p, row_dom(p, k->j, k->r));
            else if (n)
                wake_dom(p, row_dom(p, n, atomic_load_explicit(&n->next_row,
                                                               memory_order_relaxed)));
        }
        if (p->prof) p->wprof[idx].pick_ns += prof_now() - t_it;
        pthread_mutex_unlock(&p->mtx);

        l3_watch(p, &w);
        unsigned run_seq = j->seq;          /* incarnation at dispatch (trap) */
        NTP_CHECK(p, j, run_seq, "dispatch", idx, r, 0);
        /* THE PHANTOM-COUNT BUG: branching the bottom accounting on j->kind
 * read AFTER the run lets an EXHAUSTED parallel-for worker whose job
 * completed and was re-registered as a kind-0 wavefront before it took
 * the lock read kind==0 and INCREMENT THE NEW JOB'S rows_done. One
 * phantom row => done fires with workers still mid-cell => the la_lr
 * psum race, NULL cell_fn calls, double-count traps, and 2-in-40
 * wide-ref3 crashes. Branch on the CLAIMED incarnation's kind, and
 * seq-guard the parallel-for done-check so a reused slot is never
 * touched. */
        int was_pfor = (j->kind != 0);
        if (j->kind == 0) {
            /* Row after a job switch: (re)run thread_init -- safe, all
 * row-carried state re-seeds at the row start. */
            if (w.cur_seq != j->seq || (row && row->seq != j->seq)) {
                uint64_t t0 = p->prof ? prof_now() : 0;
                /* a row taken up keeps its context: the worker's own sets up only this thread */
                int k = row && row->seq != j->seq ? p->nthreads + w.row : idx;
                if (j->thread_init) j->thread_init(j->ctx, k);
                if (k != idx) row->seq = j->seq;
                if (j->thread_init && j->pair) j->thread_init(j->ctx, idx + p->nthreads);
                w.cur_seq = j->seq;
                if (p->prof) {
                    p->wprof[idx].init_ns += prof_now() - t0;
                    p->wprof[idx].init_n++;
                }
            }
            int whole = run_claim(p, j, idx, r, n, row);
            /* Row fast path: after a wavefront row completes, claim the SAME job's next
 * row lock-free when it is already runnable (its row above is far enough
 * along and the external row gate passes), no worker is idle (so no cascade
 * wake is owed) and no latency-critical job is ready (which the locked picker
 * would have preferred). Row completion is marked with the same atomic
 * exchange the locked path uses; the job's LAST row and every other case take
 * the locked path unchanged, so claim ORDER (next_row is a monotonic CAS
 * counter either way) and the done broadcast are untouched -- only which
 * worker runs a row can differ, which the wavefront is deterministic under by
 * design. Measured target: 1.0-1.8% of t12 CPU in pool-mutex acquires
 * (foreman 9.2k units, sunflower 44.7k). md5-identical with and without it at
 * --threads 3 on sunflower_1080p and bbb_2160p, where the fast path took
 * 16.1k of 33.7k row claims. The pool does not exist at --threads 1, so one thread cannot move.
 *
 * ORDER MATTERS: claim the next row BEFORE
 * counting this one's completion. While row r is uncounted the job
 * cannot reach rows_done == nrows, so its slot cannot be torn down
 * or re-registered under us; once r2 is claimed and unfinished, the
 * same holds. Counting first opened a window where another worker's
 * completion of the last row let the submitter free the job while
 * this loop still read it (a 1-in-12 segfault at 18 threads). Other
 * jobs are consulted by plain flags only, never through their
 * arrays. */
            while (whole && j->seq == run_seq &&
                   atomic_load_explicit(&p->idlers, memory_order_relaxed) == 0 &&
                   atomic_load_explicit(&p->nparked, memory_order_relaxed) == 0) {
                int prio_live = 0;
                for (int i = 0; i < NTP_MAX_JOBS; i++) {
                    const struct ntp_job *o = &p->job[i];
                    /* unlocked peek at another slot: the relaxed atomics
 * (and the matching stores in job_register_ex /
 * job_wait) make it a race-free read of a value
 * that may be one registration stale, which the
 * locked picker corrects on the next claim */
                    if (o != j && __atomic_load_n(&o->used, __ATOMIC_RELAXED) &&
                        __atomic_load_n(&o->prio, __ATOMIC_RELAXED) &&
                        !atomic_load_explicit(&o->done, memory_order_relaxed)) {
                        int home = __atomic_load_n(&o->home, __ATOMIC_RELAXED);
                        if (home < 0 || home == w.dom) { prio_live = 1; break; }
                    }
                }
                if (prio_live) break;                 /* the locked picker prefers it */
                int r2 = atomic_load_explicit(&j->next_row, memory_order_relaxed);
                if (r2 >= j->nrows) break;
                if (j->row_ready && !j->row_ready(j->gate_ctx, r2)) break;
                if (atomic_load_explicit(&j->progress[r2 - 1].n, memory_order_acquire) < j->start_need) break;
                if (atomic_load_explicit(&p->l3_steer, memory_order_relaxed) &&
                    !dom_ok(p, j, r2, w.dom)) break;   /* the picker may find a nearer row */
                int n2 = claim_span(j, r2);
                if (!atomic_compare_exchange_strong_explicit(&j->next_row, &r2, r2 + n2,
                                                             memory_order_acq_rel, memory_order_relaxed))
                    break;                            /* lost the claim: locked path */
                /* r2 is ours and unfinished: the job stays alive. Now count r. */
                for (int k = 0; k < n; k++)
                    if (j->counted && atomic_exchange_explicit(&j->counted[r + k], 1, memory_order_relaxed)) {
                        fprintf(stderr, "NTP DOUBLE COUNT (fast): worker=%d job=%d seq=%u row=%d\n",
                                idx, (int)(j - p->job), run_seq, r + k);
                        abort();
                    }
                atomic_fetch_add_explicit(&j->rows_done, n, memory_order_acq_rel);   /* never the last: r2 is open */
                n = n2;
                if (p->prof) p->wprof[idx].claims++;
                for (int k = 0; k < n; k++)
                    note_claim_dom(p, j, idx, r2 + k);
                note_home(p, j->home, idx, w.dom);
                r = r2;
                NTP_CHECK(p, j, run_seq, "dispatch-fast", idx, r, 0);
                if (row) row->r = r, row->c = 0;
                whole = run_claim(p, j, idx, r, n, row);
            }
            if (!whole) {
                pthread_mutex_lock(&p->mtx);
                continue;
            }
        } else {
            /* Parallel-for units: run, then complete AND claim the next unit
 * of the SAME job lock-free. The locked shape takes the pool mutex
 * once per unit for completion accounting plus once for the next
 * claim scan -- 35k acquisitions per encode, with the acquire
 * measured at 8us under t18 contention. The fast loop touches the
 * mutex only to signal the job's completion or when the job runs
 * out. */
            unsigned s32 = j->seq;      /* stable: we hold an incomplete unit */
            /* Cache the job's immutable-for-this-incarnation fields ONCE: a
 * seq-verified claim licenses them for the whole loop, and going
 * back to the struct each iteration turns a slot-reuse window into
 * an indirect call through NULL (crash reports name the for_fn call
 * site with fn == 0). With locals, even a reused slot cannot null
 * the pointer under us; the seq-tagged CAS remains the
 * claim-correctness gate. */
            void (*ffn)(void *, int, int) = j->for_fn;
            void *fctx = j->ctx;
            int fnrows = j->nrows, fhome = j->home;
            for (;;) {
                if (!p->prof) {
                    ffn(fctx, idx, r);
                } else {
                    uint64_t t0 = prof_now();
                    ffn(fctx, idx, r);
                    uint64_t dt = prof_now() - t0;
                    p->wprof[idx].busy_ns += dt;
                    p->wprof[idx].rows++;
                    tag_unit(p, j, dt);
                }
                int fin = atomic_fetch_add_explicit(&j->rows_done, 1,
                                                    memory_order_acq_rel) + 1;
                if (fin >= fnrows)
                    break;              /* we completed the job: locked path */
                if (fhome >= 0 && fhome != w.dom)
                    break;              /* the picker may find work nearer home */
                int r2 = job_claim_pfor(j, s32, fnrows);
                if (r2 < 0)
                    break;              /* exhausted: locked path */
                note_home(p, fhome, idx, w.dom);
                r = r2;
            }
        }

        if (!p->prof) {
            pthread_mutex_lock(&p->mtx);
        } else {
            uint64_t t0 = prof_now();
            pthread_mutex_lock(&p->mtx);
            p->wprof[idx].lock_ns += prof_now() - t0;
        }
        if (row) {
            row->used = 0;
            p->nrow--;
        }
        /* Double-count trap: rows_done reaching nrows with workers still
 * mid-cell means some row completed twice. Mark each kind-0 row's
 * completion under the mutex and abort loudly on a duplicate, naming
 * the row. */
        for (int k = 0; !was_pfor && k < n; k++) {
            if (j->counted && atomic_exchange_explicit(&j->counted[r + k], 1, memory_order_relaxed)) {
                fprintf(stderr, "NTP DOUBLE COUNT: worker=%d job=%d seq=%u row=%d"
                        " (progress=%d/%d rows_done=%d/%d)" "\n",
                        idx, (int)(j - p->job), run_seq, r + k,
                        (int)atomic_load_explicit(&j->progress[r + k].n,
                                                  memory_order_relaxed),
                        j->ncols,
                        (int)atomic_load_explicit(&j->rows_done,
                                                  memory_order_relaxed),
                        j->nrows);
                abort();
            }
        }
        if (was_pfor
            /* ACQUIRE, not relaxed: an EXHAUSTED worker can observe the last
 * completer's count and become the done-setter -- its load must
 * synchronize with that completer's release-add, or the waiter
 * wakes before the final unit's data is visible. The seq guard is
 * the phantom-count fix's second half: a reused slot (seq moved)
 * is not ours to touch at all. */
            ? (j->seq == run_seq
               && atomic_load_explicit(&j->rows_done, memory_order_acquire)
                  == j->nrows
               && !j->done)
            : (atomic_fetch_add_explicit(&j->rows_done, n,
                                    memory_order_relaxed) + n == j->nrows)) {
            job_finish(p, j);
        }
    }
    pthread_mutex_unlock(&p->mtx);
#if defined(__linux__)
    if (w.fd >= 0) close(w.fd);
#endif
    return NULL;
}

/* Y264_L3_SCHED: bit 0 binds workers to their L3 domain, bit 1 steers rows
 * by domain, bit 2 (with bit 1) homes the ntp_home_hint jobs in the last
 * worker's domain, bit 3 lets a pool narrower than the mask do so too, until
 * its CPUs turn out contended (l3_watch). Worker i takes the domain of the
 * i-th kept CPU in domain order, scaled to the pool. */
static void l3_setup(struct ntp_pool *p)
{
    static _Atomic int mode = -1;
    int m = atomic_load_explicit(&mode, memory_order_relaxed);
    if (m < 0) {
        const char *e = y264_env("Y264_L3_SCHED");
        m = e ? atoi(e) & 15 : 15;
        atomic_store_explicit(&mode, m, memory_order_relaxed);
    }
    p->ndom = 1;
#if defined(__linux__)
    static _Atomic unsigned ids;
    p->id = atomic_fetch_add(&ids, 1) + 1;
    if (sched_getaffinity(0, sizeof p->mask, &p->mask) != 0)
        return;
#endif
    if (!(m & 7) || p->nthreads < 2)
        return;
    p->l3_counted = 1;
    int alone = atomic_fetch_add(&l3_live, 1) == 0 && (m & 8);
#if defined(__linux__)
    uint64_t run, wait;
    int fd = sched_wait_open();
    alone = alone && sched_wait(fd, &run, &wait);
    if (fd >= 0) close(fd);
#endif
    int nd = y264_l3_domains(p->cpu_dom, p->nthreads, alone);
    if (nd < 2)
        return;
    int cnt[Y264_L3_MAXDOM] = {0}, ncpu = 0;
    for (int c = 0; c < Y264_L3_MAXCPU; c++)
        if (p->cpu_dom[c] >= 0) { cnt[p->cpu_dom[c]]++; ncpu++; }
    if (!(p->wdom = malloc((size_t)p->nthreads)))
        return;
    for (int i = 0, d = 0, cum = cnt[0]; i < p->nthreads; i++) {
        while ((long)i * ncpu >= (long)cum * p->nthreads && d < nd - 1)
            cum += cnt[++d];
        p->wdom[i] = (signed char)d;
        p->l3_win[d].n++;
    }
    p->ndom = nd;
#if defined(__linux__)
    p->l3_watch = p->nthreads < CPU_COUNT(&p->mask);
#endif
    p->l3_bind = m & 1;
    int steer = (m >> 1) & 1;
    atomic_init(&p->l3_steer, steer);
    atomic_init(&p->l3_home, steer && (m >> 2) & 1);
    p->home_dom = p->wdom[p->nthreads - 1];
}

void ntp_pool_home_bind(ntp_pool_t *p)
{
#if defined(__linux__)
    static _Thread_local unsigned bound;     /* id of the pool this thread is bound for, or 0 */
    static _Thread_local cpu_set_t set;
    if (!p)
        return;
    int want = atomic_load_explicit(&p->l3_home, memory_order_relaxed);
    if (bound == (want ? p->id : 0))
        return;
    if (want) {
        set = dom_mask(p, p->home_dom);
        pthread_setaffinity_np(pthread_self(), sizeof set, &set);   /* best effort */
    } else {
        unbind(p, &set);
    }
    bound = want ? p->id : 0;
#else
    (void)p;
#endif
}

ntp_pool_t *ntp_pool_create(int nthreads)
{
    if (nthreads < 1)
        return NULL;
    (void)ntp_prof_env();                    /* resolve env statics up front */
    struct ntp_pool *p = calloc(1, sizeof *p);
    if (!p)
        return NULL;
    p->prof = ntp_prof_env();
    if (p->prof) {
        p->wprof = calloc((size_t)nthreads, sizeof *p->wprof);
        if (!p->wprof)
            p->prof = 0;                     /* profiling is best-effort */
        p->t_create = p->t_empty0 = prof_now();
    }
    p->nthreads = nthreads;
    const char *lead = y264_env("Y264_NTP_LEAD");
    p->lead = lead ? atoi(lead) : 0;
    const char *pair = y264_env("Y264_NTP_PAIR");
    p->pair = pair ? atoi(pair) : -1;
    const char *park = y264_env("Y264_NTP_PARK");
    if (!park || atoi(park))
        p->row = calloc((size_t)nthreads * 2, sizeof *p->row);     /* without it stalled rows sleep */
    p->threads = calloc((size_t)nthreads, sizeof *p->threads);
    p->worker_cv = calloc((size_t)nthreads, sizeof *p->worker_cv);
    p->idle_stack = calloc((size_t)nthreads, sizeof *p->idle_stack);
    p->in_stack = calloc((size_t)nthreads, sizeof *p->in_stack);
    if (!p->threads || !p->worker_cv || !p->idle_stack || !p->in_stack) {
        free(p->threads); free(p->worker_cv); free(p->idle_stack);
        free(p->in_stack); free(p->row); free(p);
        return NULL;
    }
    l3_setup(p);
    pthread_mutex_init(&p->mtx, NULL);
    for (int i = 0; i < nthreads; i++) pthread_cond_init(&p->worker_cv[i], NULL);
    pthread_cond_init(&p->slot_cv, NULL);
    for (int i = 0; i < NTP_CV_SLOTS; i++) pthread_cond_init(&p->prog_cv[i], NULL);
    for (int i = 0; i < NTP_MAX_JOBS; i++) pthread_cond_init(&p->job[i].done_cv, NULL);

    for (int i = 0; i < nthreads; i++) {
        void **a = malloc(2 * sizeof(void *));
        if (a) { a[0] = p; a[1] = (void *)(intptr_t)i; }
        if (!a || pthread_create(&p->threads[i], NULL, worker_main, a) != 0) {
            free(a);
            /* tear down the workers already started */
            pthread_mutex_lock(&p->mtx);
            p->shutdown = 1;
            wake_all(p);
            pthread_mutex_unlock(&p->mtx);
            for (int k = 0; k < i; k++) pthread_join(p->threads[k], NULL);
            pthread_mutex_destroy(&p->mtx);
            for (int k = 0; k < nthreads; k++) pthread_cond_destroy(&p->worker_cv[k]);
            pthread_cond_destroy(&p->slot_cv);
            for (int k = 0; k < NTP_CV_SLOTS; k++) pthread_cond_destroy(&p->prog_cv[k]);
            for (int k = 0; k < NTP_MAX_JOBS; k++) pthread_cond_destroy(&p->job[k].done_cv);
            free(p->threads); free(p->worker_cv); free(p->idle_stack);
            free(p->in_stack); free(p->row); free(p->wprof); free(p->wdom);
            if (p->l3_counted) atomic_fetch_sub(&l3_live, 1);
            free(p);
            return NULL;
        }
    }
    return p;
}

/* Grow-only scratch slot `i` of the CALLING THREAD's lane, returning it. Each
 * thread that submits work to the pool (encoder main thread, stair runner,
 * fpipe bg) gets its own bank on first use, so concurrent frames never carve
 * the same buffer; within a thread the memory persists across frames,
 * replacing the per-frame malloc/free churn in the wavefront run functions.
 * Contents are undefined (the caller overwrites). Returns NULL when the lanes
 * are exhausted (more than NTP_LANES submitting threads) -- callers fall back
 * to their serial path. */
void *ntp_pool_slot(ntp_pool_t *p, int i, size_t bytes)
{
    if (!p || i < 0 || i >= 8)
        return NULL;
    pthread_t self = pthread_self();
    struct ntp_lane *ln = NULL;
    for (int k = 0; k < NTP_LANES; k++)
        if (atomic_load_explicit(&p->lane[k].used, memory_order_acquire) &&
            pthread_equal(p->lane[k].owner, self)) { ln = &p->lane[k]; break; }
    if (!ln) {
        pthread_mutex_lock(&p->mtx);
        for (int k = 0; k < NTP_LANES; k++) {
            if (!atomic_load_explicit(&p->lane[k].used, memory_order_relaxed)) {
                p->lane[k].owner = self;
                atomic_store_explicit(&p->lane[k].used, 1, memory_order_release);
                ln = &p->lane[k];
                break;
            }
        }
        pthread_mutex_unlock(&p->mtx);
        if (!ln)
            return NULL;
    }
    if (bytes > ln->scap[i]) {
        void *n = realloc(ln->sslot[i], bytes);
        if (!n)
            return NULL;
        ln->sslot[i] = n;
        ln->scap[i] = bytes;
    }
    return ln->sslot[i];
}

/* Bucket upper bound (us) containing the p-th percentile of a log2 histogram. */
static double hist_pct(const long *h, double p)
{
    long n = 0;
    for (int b = 0; b < NTP_HB; b++) n += h[b];
    if (!n) return 0;
    long target = (long)(p * (double)n), acc = 0;
    for (int b = 0; b < NTP_HB; b++) {
        acc += h[b];
        if (acc >= target) return hb_upper_us(b);
    }
    return hb_upper_us(NTP_HB - 1);
}

/* prof report: per-worker busy vs waits by site, tag table, pool-empty time.
 * Called after every worker joined, so the per-worker structs are quiescent. */
static void ntp_prof_dump(struct ntp_pool *p, uint64_t t_end)
{
    double MS = 1e-6;
    double life = (double)(t_end - p->t_create) * MS;
    uint64_t empty = p->empty_ns +
                     (p->live_jobs == 0 ? t_end - p->t_empty0 : 0);
    fprintf(stderr, "\n=== Y264_NTP_PROF (%d workers, lifetime %.1f ms, "
            "%ld jobs) ===\n", p->nthreads, life, p->njobs);
    fprintf(stderr, "  pool-empty (no live jobs; serial phases): %.1f ms "
            "(%.1f%% of lifetime)\n", (double)empty * MS,
            100.0 * (double)empty * MS / (life > 0 ? life : 1));
    fprintf(stderr, "  %3s %9s %9s(%7s) %8s %9s(%6s) %9s(%6s) %9s(%6s) %9s(%6s) %7s %7s\n",
            "wkr", "busy-ms", "midrow", "n", "spin", "gate", "n", "ramp", "n",
            "tail", "n", "nojob", "n", "claims", "rows");
    struct ntp_wprof tot = {0};
    for (int i = 0; i < p->nthreads; i++) {
        struct ntp_wprof *w = &p->wprof[i];
        fprintf(stderr, "  %3d %9.1f %9.1f(%7ld) %8.1f %9.1f(%6ld) %9.1f(%6ld) "
                "%9.1f(%6ld) %9.1f(%6ld) %7ld %7ld\n", i,
                (double)w->busy_ns * MS, (double)w->midrow_ns * MS, w->midrow_cnt,
                (double)w->spin_ns * MS,
                (double)w->idle_ns[NPW_GATE] * MS, w->idle_cnt[NPW_GATE],
                (double)w->idle_ns[NPW_RAMP] * MS, w->idle_cnt[NPW_RAMP],
                (double)w->idle_ns[NPW_TAIL] * MS, w->idle_cnt[NPW_TAIL],
                (double)w->idle_ns[NPW_NOJOB] * MS, w->idle_cnt[NPW_NOJOB],
                w->claims, w->rows);
        tot.busy_ns += w->busy_ns;
        tot.midrow_ns += w->midrow_ns;
        tot.midrow_cnt += w->midrow_cnt;
        tot.spin_ns += w->spin_ns;
        tot.rows += w->rows;
        tot.claims += w->claims;
        for (int k = 0; k < NPW_NCLASS; k++) {
            tot.idle_ns[k] += w->idle_ns[k];
            tot.idle_cnt[k] += w->idle_cnt[k];
        }
    }
    if (p->ndom > 1) {
        long x = 0, n = 0;
        long hx = 0, hn = 0;
        for (int i = 0; i < p->nthreads; i++) {
            x += p->wprof[i].xdom; n += p->wprof[i].xrows;
            hx += p->wprof[i].hxdom; hn += p->wprof[i].hclaims;
        }
        fprintf(stderr, "  L3 domains %d (bind %d, steer %d, home %d): %ld of %ld row claims "
                "follow a row claimed in another domain; %ld of %ld home-job claims "
                "outside the home\n", p->ndom, p->l3_bind, atomic_load(&p->l3_steer),
                atomic_load(&p->l3_home), x, n, hx, hn);
        if (p->l3_watch)
            fprintf(stderr, "  L3 narrow bind: %s, peak CPU wait %.0f%%\n",
                    atomic_load(&p->l3_freed) ? "given up" : "held", 100 * p->l3_peak);
    }
    double cap = life * p->nthreads;
    fprintf(stderr, "  SUM %9.1f %9.1f(%7ld) %8.1f %9.1f(%6ld) %9.1f(%6ld) %9.1f(%6ld) "
            "%9.1f(%6ld) %7ld %7ld\n", (double)tot.busy_ns * MS,
            (double)tot.midrow_ns * MS, tot.midrow_cnt,
            (double)tot.spin_ns * MS,
            (double)tot.idle_ns[NPW_GATE] * MS, tot.idle_cnt[NPW_GATE],
            (double)tot.idle_ns[NPW_RAMP] * MS, tot.idle_cnt[NPW_RAMP],
            (double)tot.idle_ns[NPW_TAIL] * MS, tot.idle_cnt[NPW_TAIL],
            (double)tot.idle_ns[NPW_NOJOB] * MS, tot.idle_cnt[NPW_NOJOB],
            tot.claims, tot.rows);
    fprintf(stderr, "  submitters ran %llu rows themselves, %.1f ms (in the tags below, not above)\n",
            (unsigned long long)atomic_load(&p->help_rows), (double)atomic_load(&p->help_ns) * MS);
    fprintf(stderr, "  %% of %d x lifetime: busy %.1f%%  midrow %.1f%%  "
            "idle-spin %.1f%%  gate %.1f%%  ramp %.1f%%  tail %.1f%%  nojob %.1f%%  "
            "(unaccounted %.1f%%)\n", p->nthreads,
            100.0 * (double)tot.busy_ns * MS / cap,
            100.0 * (double)tot.midrow_ns * MS / cap,
            100.0 * (double)tot.spin_ns * MS / cap,
            100.0 * (double)tot.idle_ns[NPW_GATE] * MS / cap,
            100.0 * (double)tot.idle_ns[NPW_RAMP] * MS / cap,
            100.0 * (double)tot.idle_ns[NPW_TAIL] * MS / cap,
            100.0 * (double)tot.idle_ns[NPW_NOJOB] * MS / cap,
            100.0 * (cap - (double)(tot.busy_ns + tot.midrow_ns + tot.spin_ns +
                                    tot.idle_ns[0] + tot.idle_ns[1] +
                                    tot.idle_ns[2] + tot.idle_ns[3]) * MS) / cap);
    /* mid-row sub-attribution: entry vs catch-up, and how each resolved */
    {
        struct ntp_sitestat s[NSS_NSITE];
        memset(s, 0, sizeof s);
        long lead[8] = {0};
        for (int i = 0; i < p->nthreads; i++) {
            for (int k = 0; k < NSS_NSITE; k++) {
                struct ntp_sitestat *d = &s[k], *o = &p->wprof[i].site[k];
                d->spin_ns += o->spin_ns; d->sleep_ns += o->sleep_ns;
                d->dep_ns += o->dep_ns;
                d->wake_ns += o->wake_ns;
                d->spin_hit += o->spin_hit; d->raced += o->raced;
                d->slept += o->slept;
                d->wake_n += o->wake_n;
                for (int b = 0; b < NTP_HB; b++) {
                    d->hspin[b] += o->hspin[b];
                    d->hsleep[b] += o->hsleep[b];
                    d->hwake[b] += o->hwake[b];
                }
                for (int b = 0; b < 8; b++) d->deficit[b] += o->deficit[b];
            }
            for (int b = 0; b < 8; b++) lead[b] += p->wprof[i].lead[b];
        }
        fprintf(stderr, "  --- midrow sub-attribution (entry = first stall after a"
                " row claim, mid = catch-up) ---\n");
        fprintf(stderr, "  %-5s %9s %8s %7s %7s %8s %8s   %s\n", "site",
                "events", "spin-hit", "spin-ms", "slp-ms", "dep-ms", "wake-ms",
                "p50/p90/p99 us: spin | sleep | wake-latency");
        for (int k = 0; k < NSS_NSITE; k++) {
            struct ntp_sitestat *d = &s[k];
            long n = d->spin_hit + d->raced + d->slept;
            fprintf(stderr, "  %-5s %9ld %7.1f%% %7.1f %7.1f %8.1f %8.1f   "
                    "%.2f/%.2f/%.2f | %.1f/%.1f/%.1f | %.1f/%.1f/%.1f\n",
                    k == NSS_ENTRY ? "entry" : "mid", n,
                    n ? 100.0 * (double)d->spin_hit / (double)n : 0.0,
                    (double)d->spin_ns * MS, (double)d->sleep_ns * MS,
                    (double)d->dep_ns * MS, (double)d->wake_ns * MS,
                    hist_pct(d->hspin, 0.5), hist_pct(d->hspin, 0.9),
                    hist_pct(d->hspin, 0.99),
                    hist_pct(d->hsleep, 0.5), hist_pct(d->hsleep, 0.9),
                    hist_pct(d->hsleep, 0.99),
                    hist_pct(d->hwake, 0.5), hist_pct(d->hwake, 0.9),
                    hist_pct(d->hwake, 0.99));
            fprintf(stderr, "        raced=%ld slept=%ld (wake-stamped %ld) "
                    " deficit cells 1:%ld 2:%ld 3:%ld 4:%ld 5-8:%ld "
                    "9-16:%ld 17-32:%ld >32:%ld\n", d->raced, d->slept,
                    d->wake_n, d->deficit[0], d->deficit[1],
                    d->deficit[2], d->deficit[3], d->deficit[4], d->deficit[5],
                    d->deficit[6], d->deficit[7]);
        }
        uint64_t lk = 0, pk = 0, ik = 0; long in = 0;
        for (int i = 0; i < p->nthreads; i++) {
            lk += p->wprof[i].lock_ns;
            pk += p->wprof[i].pick_ns;
            ik += p->wprof[i].init_ns;
            in += p->wprof[i].init_n;
        }
        fprintf(stderr, "  per-unit pool-mutex: acquire %.1f ms (%.1f%% of cap)"
                "  claim scan %.1f ms (%.1f%%)  over %ld units\n",
                (double)lk * MS, 100.0 * (double)lk * MS / cap,
                (double)pk * MS, 100.0 * (double)pk * MS / cap, tot.rows);
        fprintf(stderr, "  job-switch thread_init: %.1f ms (%.1f%% of cap)"
                " over %ld switches\n", (double)ik * MS,
                100.0 * (double)ik * MS / cap, in);
        if (p->prof >= 2) {
            long hc[NTP_HB] = {0}, n = 0;
            for (int i = 0; i < p->nthreads; i++)
                for (int b = 0; b < NTP_HB; b++) { hc[b] += p->wprof[i].hcell[b]; }
            for (int b = 0; b < NTP_HB; b++) n += hc[b];
            fprintf(stderr, "  cell duration over %ld cells: p50 %.1f p90 %.1f "
                    "p99 %.1f p99.9 %.1f us\n", n, hist_pct(hc, 0.5),
                    hist_pct(hc, 0.9), hist_pct(hc, 0.99), hist_pct(hc, 0.999));
        }
        fprintf(stderr, "  lead at claim (cells row r-1 was ahead) 2:%ld 3:%ld "
                "4:%ld 5-8:%ld 9-16:%ld 17-32:%ld 33-64:%ld >64:%ld\n",
                lead[0], lead[1], lead[2], lead[3], lead[4], lead[5], lead[6],
                lead[7]);
    }
    if (p->ntags) {
        fprintf(stderr, "  %-16s %6s %9s %10s %10s %10s %10s\n", "tag", "jobs",
                "rows", "busy-ms", "midrow-ms", "join-ms", "span-ms");
        for (int t = 0; t < p->ntags; t++) {
            struct ntp_tagstat *ts = &p->tag[t];
            fprintf(stderr, "  %-16s %6ld %9ld %10.1f %10.1f %10.1f %10.1f\n",
                    ts->name, atomic_load(&ts->jobs), atomic_load(&ts->rows),
                    (double)atomic_load(&ts->busy_ns) * MS,
                    (double)atomic_load(&ts->midrow_ns) * MS,
                    (double)atomic_load(&ts->join_ns) * MS,
                    (double)atomic_load(&ts->span_ns) * MS);
        }
    }
    fprintf(stderr, "  wakes: one=%ld all-events=%ld kicks=%ld  "
            "slot-wait %.1f ms\n", p->wakes_one, p->wakes_all,
            p->kicks, (double)p->slot_wait_ns * MS);
    fprintf(stderr, "  bg (process-wide): syncs=%ld wait %.1f ms\n",
            atomic_load(&st_bg_syncs),
            (double)atomic_load(&st_bg_wait_ns) * MS);
}

void ntp_pool_destroy(ntp_pool_t *p)
{
    if (!p)
        return;
    uint64_t t_end = p->prof ? prof_now() : 0;  /* pre-shutdown: exclude teardown */
    pthread_mutex_lock(&p->mtx);
    p->shutdown = 1;
    wake_all(p);
    pthread_mutex_unlock(&p->mtx);
    for (int i = 0; i < p->nthreads; i++)
        pthread_join(p->threads[i], NULL);
    if (p->prof)
        ntp_prof_dump(p, t_end);
    free(p->wprof);
    pthread_mutex_destroy(&p->mtx);
    for (int i = 0; i < p->nthreads; i++) pthread_cond_destroy(&p->worker_cv[i]);
    pthread_cond_destroy(&p->slot_cv);
    for (int i = 0; i < NTP_CV_SLOTS; i++) pthread_cond_destroy(&p->prog_cv[i]);
    for (int i = 0; i < NTP_MAX_JOBS; i++) {
        pthread_cond_destroy(&p->job[i].done_cv);
        free(p->job[i].progress);
        free(p->job[i].counted);
        free(p->job[i].cdom);
        free(p->job[i].pneed);
    }
    for (int k = 0; k < NTP_LANES; k++)
        for (int i = 0; i < 8; i++)
            free(p->lane[k].sslot[i]);
    free(p->threads);
    free(p->worker_cv);
    free(p->idle_stack);
    free(p->in_stack);
    free(p->row);
    free(p->wdom);
    if (p->l3_counted) atomic_fetch_sub(&l3_live, 1);
    free(p);
}

void ntp_pool_overlap(ntp_pool_t *p)
{
    p->overlap = 1;
}

long ntp_pool_parks(ntp_pool_t *p)
{
    pthread_mutex_lock(&p->mtx);
    long n = p->parks;
    pthread_mutex_unlock(&p->mtx);
    return n;
}

void ntp_pool_side_lead(ntp_pool_t *p, int cells)
{
    p->side_lead = cells;
}

int ntp_pool_side_lead_get(const ntp_pool_t *p)
{
    return p->side_lead;
}

int ntp_pool_nthreads(const ntp_pool_t *p)
{
    return p ? p->nthreads : 0;
}

/* Pool-empty milliseconds so far, including an interval in progress. Read
 * without the mutex (two relaxed atomics written at the live_jobs 0-crossings),
 * so a caller sampling it either side of a driver stage can charge that stage
 * for the idleness it caused. Profiling only: it reads 0 unless Y264_NTP_PROF
 * is on, because live_jobs is only tracked there. */
double ntp_pool_empty_ms(const ntp_pool_t *p)
{
    if (!p)
        return 0.0;
    uint64_t since = atomic_load_explicit(&p->empty_since, memory_order_acquire);
    uint64_t tot = atomic_load_explicit(&p->empty_pub, memory_order_relaxed);
    if (since) {
        uint64_t now = prof_now();
        if (now > since) tot += now - since;
    }
    return (double)tot / 1e6;
}

/* External-progress kick: re-evaluate every gated claim. Called by a producer
 * after it opened a row_ready gate (the staircase, once a consumable anchor
 * row is published). Wakes one worker, and only when a row is ready: its claim
 * wakes the next while work remains, and a row still short of start_need is
 * woken by the row above reaching it. */
void ntp_pool_kick(ntp_pool_t *p)
{
    if (!p)
        return;
    pthread_mutex_lock(&p->mtx);
    if (p->prof) p->kicks++;
    struct ntp_job *j = p->nidle_stack ? pick_fresh(p, NULL) : NULL;
    if (j)
        wake_dom(p, row_dom(p, j, atomic_load_explicit(&j->next_row, memory_order_relaxed)));
    pthread_mutex_unlock(&p->mtx);
}

/* Register a job and return its slot. Blocks while the table is full unless
 * `nonblock` -- then it returns NULL with *full = 1 and registers nothing. A
 * CALLER THAT HOLDS UNJOINED JOBS MUST PASS nonblock: a job's slot is released
 * in job_wait, so a submitter that blocks for a slot while holding jobs it has
 * not waited on can never be unblocked by its own work (the batch-registration
 * deadlock -- see ntp_wavefront_batch). With nothing held, blocking is safe:
 * every job in the table belongs to some other thread that will join it.
 * Pool mutex taken inside. */
static struct ntp_job *job_register_ex(struct ntp_pool *p, int kind,
                                    int nrows, int ncols,
                                    void (*thread_init)(void *, int),
                                    void (*cell_fn)(void *, int, int, int),
                                    void (*for_fn)(void *, int, int), void *ctx,
                                    int (*row_ready)(void *, int), void *gate_ctx,
                                    int nonblock, int *full)
{
    const char *tag = ntp_tls_tag;
    ntp_tls_tag = NULL;                      /* one-shot */
    if (full) *full = 0;
    pthread_mutex_lock(&p->mtx);
    struct ntp_job *j = NULL;
    for (;;) {
        for (int i = 0; i < NTP_MAX_JOBS; i++)
            if (!p->job[i].used) { j = &p->job[i]; break; }
        if (j)
            break;
        if (nonblock) {
            if (full) *full = 1;
            hints_clear();                   /* one-shot, consumed either way */
            pthread_mutex_unlock(&p->mtx);
            return NULL;
        }
        if (!p->prof) {
            pthread_cond_wait(&p->slot_cv, &p->mtx);
        } else {
            uint64_t t0 = prof_now();
            pthread_cond_wait(&p->slot_cv, &p->mtx);
            p->slot_wait_ns += prof_now() - t0;
        }
    }
    if (kind == 0) {
        if (nrows > j->progress_cap) {
            struct ntp_prog *np = realloc(j->progress, (size_t)nrows * sizeof *np);
            _Atomic uint8_t *ct = realloc(j->counted, (size_t)nrows);
            _Atomic signed char *cd = realloc(j->cdom, (size_t)nrows);
            _Atomic int *pn = realloc(j->pneed, (size_t)nrows * sizeof *pn);
            if (pn) j->pneed = pn;
            if (np) j->progress = np;
            if (ct) j->counted = ct;
            if (cd) j->cdom = cd;
            if (!np || !ct || !cd || !pn) { /* leave old buffers; caller must retry serial */
                hints_clear();
                pthread_mutex_unlock(&p->mtx);
                return NULL;
            }
            j->progress_cap = nrows;
        }
        for (int r = 0; r < nrows; r++) {
            atomic_store_explicit(&j->progress[r].n, 0, memory_order_relaxed);
            j->counted[r] = 0;
            j->cdom[r] = -1;
            atomic_store_explicit(&j->pneed[r], 0, memory_order_relaxed);
        }
    }
    __atomic_store_n(&j->prio, ntp_tls_prio, __ATOMIC_RELAXED);   /* E3 peeks unlocked */
    int homed = ntp_tls_home && atomic_load_explicit(&p->l3_home, memory_order_relaxed);
    __atomic_store_n(&j->home, homed ? p->home_dom : -1, __ATOMIC_RELAXED);
    j->hinted = kind == 0 && ntp_tls_park;
    j->pair = j->hinted && (p->pair < 0 ? cpus_shared(p) : p->pair);
    j->parks = j->hinted && !j->pair && p->overlap && p->row;
    if (j->hinted) atomic_fetch_add_explicit(&p->nwave, 1, memory_order_relaxed);
    j->tail = ntp_tls_tail;
    j->tail_ctx = ntp_tls_tail_ctx;
    hints_clear();
    j->tag_idx = -1;
    if (p->prof) {
        uint64_t now = prof_now();
        j->t_reg = now;
        if (p->live_jobs++ == 0) {
            p->empty_ns += now - p->t_empty0;
            atomic_store_explicit(&p->empty_pub, p->empty_ns, memory_order_relaxed);
            atomic_store_explicit(&p->empty_since, 0, memory_order_release);
        }
        p->njobs++;
        if (tag) {
            int t;
            for (t = 0; t < p->ntags; t++)
                if (strcmp(p->tag[t].name, tag) == 0)
                    break;
            if (t == p->ntags && t < NTP_PROF_TAGS)
                p->tag[p->ntags++].name = tag;
            if (t < p->ntags)
                j->tag_idx = t;
        }
    }
    __atomic_store_n(&j->used, 1, __ATOMIC_RELAXED);    /* E3 peeks unlocked */
    j->done = 0;
    j->seq = ++p->seq_next;
    j->kind = kind;
    j->nrows = nrows;
    j->ncols = ncols;
    j->start_need = start_lead(p, ncols, !j->hinted);
    j->thread_init = thread_init;
    j->cell_fn = cell_fn;
    j->for_fn = for_fn;
    j->ctx = ctx;
    j->row_ready = row_ready;
    j->gate_ctx = gate_ctx;
    atomic_store_explicit(&j->next_row, 0, memory_order_relaxed);
    atomic_store_explicit(&j->claimw,
                          (uint64_t)(uint32_t)j->seq << 32,
                          memory_order_release);
    atomic_store_explicit(&j->rows_done, 0, memory_order_relaxed);
    /* Row 0 (and for a parallel-for, every index) is claimable now.
 * Wake ONE worker, not all: only row 0 is claimable on a kind-0 job
 * anyway, and for parallel-fors the claim-time cascade (runnable work +
 * idler => wake in flight) fans out one wake per claim. wake_all at every
 * registration is the largest single wake source -- it DOUBLES the wakes
 * from t8 to t12 in width_prof. */
    wake_dom(p, j->home);
    pthread_mutex_unlock(&p->mtx);
    return j;
}

static struct ntp_job *job_register(struct ntp_pool *p, int kind,
                                    int nrows, int ncols,
                                    void (*thread_init)(void *, int),
                                    void (*cell_fn)(void *, int, int, int),
                                    void (*for_fn)(void *, int, int), void *ctx,
                                    int (*row_ready)(void *, int), void *gate_ctx)
{
    return job_register_ex(p, kind, nrows, ncols, thread_init,
                           cell_fn, for_fn, ctx, row_ready, gate_ctx, 0, NULL);
}

/* Block until the job completes, then release its slot. The submitter (often
 * the API thread -- the encode's critical path) spins briefly on the atomic
 * `done` before committing to the condvar: a short job's join then costs no
 * wake round-trip. `done` is still SET under the mutex; the spin only reads. */
static void job_wait(struct ntp_pool *p, struct ntp_job *j)
{
    uint64_t t0 = p->prof ? prof_now() : 0;
    if (!atomic_load_explicit(&j->done, memory_order_acquire)) {
        int _sat = 0;
        NTP_SPIN_WAIT(NTP_SPIN_NS, atomic_load_explicit(&j->done, memory_order_acquire));
        (void)_sat;
    }
    pthread_mutex_lock(&p->mtx);
    while (!atomic_load_explicit(&j->done, memory_order_relaxed))
        pthread_cond_wait(&j->done_cv, &p->mtx);
    if (p->prof && j->tag_idx >= 0)
        atomic_fetch_add_explicit(&p->tag[j->tag_idx].join_ns,
                                  prof_now() - t0, memory_order_relaxed);
    __atomic_store_n(&j->used, 0, __ATOMIC_RELAXED);    /* E3 peeks unlocked */
    pthread_cond_signal(&p->slot_cv);
    pthread_mutex_unlock(&p->mtx);
}

void ntp_wavefront_gated(ntp_pool_t *p, int nrows, int ncols,
                         void (*thread_init)(void *, int),
                         void (*cell_fn)(void *, int, int, int), void *ctx,
                         int (*row_ready)(void *, int), void *gate_ctx)
{
    if (nrows <= 0 || ncols <= 0)
        return;
    struct ntp_job *j = job_register(p, 0, nrows, ncols, thread_init,
                                     cell_fn, NULL, ctx,
                                     row_ready, gate_ctx);
    if (!j) {
        /* Progress-array OOM. The caller cannot retry (this returns void and
 * every analyze caller treats a return as a frame done), so run the
 * job here in raster order, honouring the row gate by waiting on it:
 * the same fallback ntp_wavefront_batch already takes. Found by the
 * 2026-09-04 review: before this, an OOM here committed a frame from
 * uninitialised macroblock decisions. */
        if (thread_init) thread_init(ctx, 0);
        for (int r = 0; r < nrows; r++) {
            while (row_ready && !row_ready(gate_ctx, r))
                sched_yield();
            for (int c = 0; c < ncols; c++)
                cell_fn(ctx, 0, r, c);
        }
        return;
    }
    job_wait(p, j);
}

void ntp_wavefront(ntp_pool_t *p, int nrows, int ncols,
                   void (*thread_init)(void *, int),
                   void (*cell_fn)(void *, int, int, int), void *ctx)
{
    ntp_wavefront_gated(p, nrows, ncols, thread_init, cell_fn, ctx,
                        NULL, NULL);
}

/* Independent wavefronts as concurrent jobs (see threadpool.h). Registration
 * can block on a full table; that is safe (jobs complete without their
 * submitter) and just serializes the overflow. The one-shot prof tag applies
 * to every job of the batch. */
void ntp_wavefront_batch(ntp_pool_t *p, int n, const ntp_wf_spec_t *spec)
{
    const char *tag = ntp_tls_tag;
    int prio = ntp_tls_prio, home = ntp_tls_home;
    while (n > 0) {
        int m = n < 16 ? n : 16;
        struct ntp_job *jobs[16];
        int held = 0, i;
        /* Register as many of the chunk as the table has room for, then wait on
 * THOSE and come back for the rest. Once we hold a job, registration
 * must not block: our own slots are released in job_wait below, so
 * blocking here would deadlock against ourselves (2*bframes legs vs a
 * table of NTP_MAX_JOBS -- the bframes-7 hang). With nothing held,
 * blocking is safe: the table's jobs belong to other threads. */
        for (i = 0; i < m; i++) {
            if (spec[i].nrows <= 0 || spec[i].ncols <= 0) {
                jobs[i] = NULL;
                continue;
            }
            ntp_tls_tag = tag;
            ntp_tls_prio = prio;
            ntp_tls_home = home;
            int table_full = 0;
            jobs[i] = job_register_ex(p, 0, spec[i].nrows, spec[i].ncols,
                                      spec[i].thread_init, spec[i].cell_fn,
                                      NULL, spec[i].ctx, NULL, NULL,
                                      held > 0, &table_full);
            if (!jobs[i] && table_full)
                break;                  /* drain what we hold, then retry from i */
            if (!jobs[i]) {             /* progress OOM: run this one serially
 * (raster order satisfies the deps) */
                if (spec[i].thread_init)
                    spec[i].thread_init(spec[i].ctx, 0);
                for (int r = 0; r < spec[i].nrows; r++)
                    for (int c = 0; c < spec[i].ncols; c++)
                        spec[i].cell_fn(spec[i].ctx, 0, r, c);
            } else {
                held++;
            }
        }
        for (int k = 0; k < i; k++)
            if (jobs[k])
                job_wait(p, jobs[k]);
        spec += i;                      /* i = specs consumed this pass (>= 1) */
        n -= i;
    }
    ntp_tls_tag = NULL;
    hints_clear();
}

void ntp_parallel_for(ntp_pool_t *p, int n,
                      void (*for_fn)(void *, int, int), void *ctx)
{
    if (n <= 0)
        return;
    int help = ntp_tls_help;
    ntp_tls_help = 0;
    struct ntp_job *j = job_register(p, 1, n, 1, NULL, NULL, for_fn, ctx,
                                     NULL, NULL);
    if (!j) {                            /* progress OOM: run it here */
        for (int i = 0; i < n; i++)
            for_fn(ctx, 0, i);
        return;
    }
    if (help) {
        int r, last = 0;
        while ((r = job_claim_pfor(j, j->seq, n)) >= 0) {
            uint64_t t0 = p->prof ? prof_now() : 0;
            for_fn(ctx, p->nthreads, r);
            if (p->prof) {
                uint64_t dt = prof_now() - t0;
                atomic_fetch_add_explicit(&p->help_ns, dt, memory_order_relaxed);
                atomic_fetch_add_explicit(&p->help_rows, 1, memory_order_relaxed);
                tag_unit(p, j, dt);
            }
            last = atomic_fetch_add_explicit(&j->rows_done, 1, memory_order_acq_rel) + 1 == n;
        }
        if (last) {
            pthread_mutex_lock(&p->mtx);
            if (!j->done) job_finish(p, j);
            pthread_mutex_unlock(&p->mtx);
        }
    }
    job_wait(p, j);
}

/* ------------------------------------------------------------------ */
/* Single background worker (one outstanding task, submit/sync). */
/* ------------------------------------------------------------------ */
struct ntp_bg {
    pthread_t       thread;
    char            name[16];       /* profile name, set before the thread starts */
    pthread_mutex_t mtx;
    pthread_cond_t  cv;
    void          (*fn)(void *);
    void           *arg;
    _Atomic int     have_task;      /* a task is queued or running; atomic so
 * ntp_bg_sync can spin outside the mutex */
    int             shutdown;
};
static void *ntp_bg_main(void *arg)
{
    struct ntp_bg *b = arg;
    y264_thread_name(b->name);
    for (;;) {
        pthread_mutex_lock(&b->mtx);
        while (!b->shutdown && !b->have_task)
            pthread_cond_wait(&b->cv, &b->mtx);
        if (b->shutdown && !b->have_task) { pthread_mutex_unlock(&b->mtx); return NULL; }
        void (*fn)(void *) = b->fn; void *a = b->arg;
        pthread_mutex_unlock(&b->mtx);
        fn(a);
        pthread_mutex_lock(&b->mtx);
        b->have_task = 0;
        pthread_cond_broadcast(&b->cv);     /* wake ntp_bg_sync */
        pthread_mutex_unlock(&b->mtx);
    }
}
ntp_bg_t *ntp_bg_create_named(const char *name)
{
    (void)ntp_prof_env();               /* warm the env static (main thread) */
    struct ntp_bg *b = calloc(1, sizeof *b);
    if (!b) return NULL;
    snprintf(b->name, sizeof b->name, "%s", name && *name ? name : "y264-bg");
    pthread_mutex_init(&b->mtx, NULL);
    pthread_cond_init(&b->cv, NULL);
    if (pthread_create(&b->thread, NULL, ntp_bg_main, b) != 0) {
        pthread_mutex_destroy(&b->mtx); pthread_cond_destroy(&b->cv); free(b); return NULL;
    }
    return b;
}

ntp_bg_t *ntp_bg_create(void) { return ntp_bg_create_named("y264-bg"); }
void ntp_bg_submit(ntp_bg_t *b, void (*fn)(void *), void *arg)
{
    pthread_mutex_lock(&b->mtx);
    b->fn = fn; b->arg = arg; b->have_task = 1;
    pthread_cond_broadcast(&b->cv);
    pthread_mutex_unlock(&b->mtx);
}
void ntp_bg_sync(ntp_bg_t *b)
{
    if (atomic_load_explicit(&b->have_task, memory_order_acquire)) {
        int _sat = 0;
        NTP_SPIN_WAIT(NTP_SPIN_NS, !atomic_load_explicit(&b->have_task,
                                                memory_order_acquire));
        (void)_sat;
    }
    pthread_mutex_lock(&b->mtx);
    if (!ntp_prof_env()) {
        while (atomic_load_explicit(&b->have_task, memory_order_relaxed))
            pthread_cond_wait(&b->cv, &b->mtx);
    } else if (atomic_load_explicit(&b->have_task, memory_order_relaxed)) {
        uint64_t t0 = prof_now();
        while (atomic_load_explicit(&b->have_task, memory_order_relaxed))
            pthread_cond_wait(&b->cv, &b->mtx);
        atomic_fetch_add_explicit(&st_bg_wait_ns, prof_now() - t0,
                                  memory_order_relaxed);
        atomic_fetch_add_explicit(&st_bg_syncs, 1, memory_order_relaxed);
    }
    pthread_mutex_unlock(&b->mtx);
}
void ntp_bg_destroy(ntp_bg_t *b)
{
    if (!b) return;
    pthread_mutex_lock(&b->mtx);
    b->shutdown = 1;
    pthread_cond_broadcast(&b->cv);
    pthread_mutex_unlock(&b->mtx);
    pthread_join(b->thread, NULL);
    pthread_mutex_destroy(&b->mtx);
    pthread_cond_destroy(&b->cv);
    free(b);
}
