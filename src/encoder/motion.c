/*
 * motion.c - motion estimation: diamond integer search + subpel refinement
 * Copyright (c) 2026, the yah264 authors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "motion.h"
#include "../common/env.h"
#include "../common/iprof.h"
#include "yah264.h"            /* YAH264_ME_* -- the --me values we gate on */
#include "../dsp/interp.h"
#include "../dsp/metrics.h"
#include "../common/ledger.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>

/* All of ME's per-thread search state in ONE thread-local struct: on macOS
 * every distinct _Thread_local object costs a _tlv_get_addr walk per function
 * that touches it; one struct means one walk. Same TLS semantics per field. */
static _Thread_local struct me_tls {
    const y264_hpel_ref_t *hpel;     /* half-pel plane registry (see motion.h) */
    int hpel_n, hpel_stride;
    int hpel_thresh[2];              /* half-pel qpel-skip threshold, PER LIST */
    int me_list;                     /* which list the current search is on */
    int me_isb;                      /* oracle attribution: B-frame search */
    int me_ymax;                     /* staircase vertical qpel cap */
    int mv_xlim, mv_ylim;            /* level limits (qpel, |mv| < lim; 0 = none) */
    int stq;                         /* single-thread quality mode: the
 * integer early-out disengages,
 * keyed on width */
    int ref16_valid, ref16x, ref16y; /* this MB's 16x16 winner (Y264_SUB_FAR) */
    int noqpel;                      /* stop after half-pel (the B reference loop) */
    int qpo, qpox, qpoy;             /* quarter-pel only, from (qpox, qpoy) */
    int me_xmax, me_xmaxf;           /* --intra-refresh horizontal qpel caps:
 * whole-pel vectors, fractional vectors */
    int subme, method, subpel;       /* the encoder's own search settings */
} s_met = { NULL, 0, 0, { 0x7fffffff, 0x7fffffff }, 0, 0, INT_MAX, 0, 0, 0,
                0, 0, 0, 0, 0, 0, 0, INT_MAX, INT_MAX,
                10, YAH264_ME_AUTO, -1 };

void y264_me_set_effort(int subme, int method, int subpel)
{
    s_met.subme = subme > 0 ? subme : 10;
    s_met.method = method;
    s_met.subpel = subpel;
}

/* Whether the UMH wide grid is eligible this frame (before the per-search
 * small-block / cheap gates). Precedence: --me method > subme ladder
 * (>=8 = slow+). */
static int umh_allowed(void)
{
    int m = s_met.method;
    if (m == YAH264_ME_UMH) return 1;
    if (m == YAH264_ME_DIA || m == YAH264_ME_HEX) return 0;
    return s_met.subme >= 8;
}

/* --me esa / tesa: 1 = exhaustive, ranked by SAD; 2 = exhaustive, the best
 * SAD candidates re-ranked by SATD; 0 = a pattern search. */
static int esa_mode(void)
{
    int m = s_met.method;
    return m == YAH264_ME_ESA ? 1 : m == YAH264_ME_TESA ? 2 : 0;
}

/* Whether the hex-parity compensation features are active: the rich MV seed
 * set (rich_seeds / b_seeds), the behaviour-matched lowres MV field, the terminal
 * 8-point square refine, and round-to-nearest fpel seed alignment. On exactly
 * when hex is the primary search AND it needs to make up for a missing wide grid
 * -- i.e. --me hex or the auto medium+fast tiers; off for --me umh (has the
 * grid) and --me dia (deliberately bare/cheap). Consumed here and, via the same
 * predicate, in mbcode.c (seeds) and encoder.c (lowres field). */
int y264_me_hex_features(int subme, int m)
{
    if (m == YAH264_ME_UMH || m == YAH264_ME_DIA ||
        m == YAH264_ME_ESA || m == YAH264_ME_TESA) return 0;  /* no compensation */
    if (m == YAH264_ME_HEX) return 1;
    return (subme > 0 ? subme : 10) < 8;
}

/* Precomputed MV-component bit costs: bits(d) = 1 for d==0, else 1 + 2*bitlen(|d|)
 * (the same value the loop below produces). Indexed by |difference| in quarter-
 * pel units; anything beyond the table falls through to the loop. Filled once in
 * y264_me_warm_statics (before any worker thread runs ME). */
#define MVBITS_N 4096
static uint8_t s_mvbits[MVBITS_N];

static pthread_once_t s_mvbits_once = PTHREAD_ONCE_INIT;
static void mvbits_init(void)
{
    for (int d = 0; d < MVBITS_N; d++) {
        int t = d, bits = 1;
        while (t) { bits += 2; t >>= 1; }
        s_mvbits[d] = (uint8_t)bits;
    }
}

/* Lambda-premultiplied MV-component cost tables : per
 * distinct ME lambda, cost[d] = lambda * mv_bits(d) for |d| < MVBITS_N, signed-
 * indexed around the centre so a probe's rate is two loads and an add (no abs,
 * no multiply), offset by the predictor once per search. Identical integers to
 * lambda * (mv_bits(dx) + mv_bits(dy)): the table IS that product (lambda <=
 * ME_LAMBDA_MAX, bits <= 25 -> fits uint16), and out-of-table |d| falls
 * back to the multiply path. Primed from y264_mb_warm_statics for every value
 * lambda_me can produce; CAS-published so a concurrent prime is a benign
 * lose-and-free, and unprimed lambdas just keep the multiply (still exact).
 * The bound covers lambda_me at the top of the QP range of the depth this
 * file is compiled at: 91 at 8 bits (kept at 127) and 362 at 10, and
 * 362 * 25 still fits. */
#if Y264_BIT_DEPTH > 8
#define ME_LAMBDA_MAX 362
#else
#define ME_LAMBDA_MAX 127
#endif
static _Atomic(const uint16_t *) s_cmv_tab[ME_LAMBDA_MAX + 1];

void y264_me_prime_lambda(int lambda)
{
    if (lambda <= 0 || lambda > ME_LAMBDA_MAX)
        return;
    if (atomic_load_explicit(&s_cmv_tab[lambda], memory_order_acquire))
        return;
    pthread_once(&s_mvbits_once, mvbits_init);
    uint16_t *t = malloc((2 * MVBITS_N - 1) * sizeof *t);
    if (!t) return;
    for (int d = 0; d < MVBITS_N; d++) {
        t[MVBITS_N - 1 + d] = (uint16_t)(lambda * s_mvbits[d]);
        t[MVBITS_N - 1 - d] = t[MVBITS_N - 1 + d];
    }
    const uint16_t *expected = NULL;
    if (!atomic_compare_exchange_strong_explicit(&s_cmv_tab[lambda], &expected,
                                                 t, memory_order_release,
                                                 memory_order_acquire))
        free(t);
}

void y264_me_set_hpel(const y264_hpel_ref_t *refs, int n, int stride)
{
    s_met.hpel = refs;
    s_met.hpel_n = refs ? n : 0;
    s_met.hpel_stride = stride;
}

void y264_me_set_stq(int q) { s_met.stq = q; }

/* Half-pel plane operands per quarter-pel position: one table now, in interp.h,
 * shared with the y264_mc_luma_hp kernel that reads the planes. The zero-copy
 * probes below need only plane a, and only at even (half/integer) positions. */

/* The half-pel threshold (a subpel-refinement rule): after half-pel refinement,
 * skip quarter-pel refinement on any candidate whose SATD-scored cost*7/8 exceeds
 * the best cost seen so far in this MB's inter analysis -- only near-winners pay
 * for qpel. Without it every partition x ref is qpel-refined, several times the
 * SATD calls this needs. TLS, reset per MB by the analyze
 * entry (deterministic under the wavefront -- each MB is one worker, same search
 * order => same threshold evolution). Gated to subme<=7 (medium) so slower presets
 * keep exhaustive qpel. */
void y264_me_reset_hpel_thresh(void)
{
    s_met.hpel_thresh[0] = s_met.hpel_thresh[1] = 0x7fffffff;
    s_met.me_list = 0;
    s_met.ref16_valid = 0;
    s_met.noqpel = 0; s_met.qpo = 0;
}

/* the B list-0 reference loop runs its searches to half-pel only, and the
 * winning reference alone is then refined at quarter-pel from its half-pel
 * vector. */
void y264_me_set_noqpel(int on) { s_met.noqpel = on; }
void y264_me_set_qpel_only(int on, int mvx, int mvy)
{
    s_met.qpo = on; s_met.qpox = mvx; s_met.qpoy = mvy;
}
static int me_minw(void);
int y264_me_b_refq(int pw)
{
    return pw >= me_minw();
}

/* The 16x16 winner of the current macroblock's search, for the partition
 * searches' sub-pel tier (Y264_SUB_FAR). Cleared per macroblock. */
void y264_me_set_ref16(int valid, int mvx, int mvy)
{
    s_met.ref16_valid = valid; s_met.ref16x = mvx; s_met.ref16y = mvy;
}

/* Output-changing effort knobs, each gated to pictures at least
 * Y264_ME_MINW luma samples wide (default 1920; 0 = every size). Below
 * 1080p the three default knobs cost 0.4-1.5% on the CIF band (mobile,
 * tempete, foreman, coastguard, samsung): a small picture's motion lives
 * more in its quarter-pel detail. QPEL_SKIPQ has its own gate,
 * Y264_QPSQ_MINW, below. ME_AGREE and QPEL_SKIPQ are on by default (=0 is the escape); ME_HQ and SUB_FAR are
 * default-off arms:
 *   Y264_ME_HQ=K     integer refinement skipped when the best start already
 *                    costs <= K * lambda * area / 256 (a QP-scaled bound);
 *                    runs at every thread count
 *   Y264_ME_AGREE=1  when every spatial/temporal seed lands on the predictor
 *                    start, one hex step and one finish step only (default 1)
 *   Y264_SUB_FAR=D   a sub-16x16 partition whose integer winner is more than
 *                    D qpel (L1) from the 16x16 winner skips quarter-pel */
static int env_int(const char *name, int dflt)
{
    const char *e = y264_env(name);
    return e ? atoi(e) : dflt;
}
static int me_minw(void)  { static int v = -1; if (v < 0) v = env_int("Y264_ME_MINW", 1920); return v; }
static int me_hq(void)    { static int v = -1; if (v < 0) v = env_int("Y264_ME_HQ", 0); return v; }
static int me_agree(void) { static int v = -1; if (v < 0) v = env_int("Y264_ME_AGREE", 1); return v; }
static int sub_far(void)  { static int v = -1; if (v < 0) v = env_int("Y264_SUB_FAR", 0); return v; }
/* Y264_QPSQ_MINW: QPEL_SKIPQ's own width gate (default 0 = every size).
 * Alone it holds the CIF band (worst +0.43, median +0.06) where the
 * three-knob stack does not, and it is most of the stack's saving below
 * 1080p (2.4-2.6% instructions at 720p). */
static int qpsq_minw(void) { static int v = -1; if (v < 0) v = env_int("Y264_QPSQ_MINW", 0); return v; }
/* Y264_QPEL_SKIPQ=K (default 96): the quarter-pel skip only where the half-pel winner,
 * still the integer one, already costs <= K * lambda * area / 256 (SAD plus
 * rate): a residual the quantiser at this lambda mostly discards */
static int qpel_skipq(void){ static int v = -1; if (v < 0) v = env_int("Y264_QPEL_SKIPQ", 96); return v; }

/* Which reference list the next search belongs to. The half-pel threshold is
 * kept PER LIST, stamped into the B 16x16 analysis one list at a time. With ONE accumulator shared
 * by both, list 0 -- searched first -- sets the bar and list 1's quarter-pel
 * refinement is gated by a threshold list 0 earned. Measured on mobile: that
 * costs list 1 SEVEN TIMES what it costs list 0 (mean 16x16 SATD distortion
 * -7.3% for L1 with the gate off against -0.7% for L0), and it picks L1-alone
 * 20.9% of the time where the reference encoder's streams code it 38.8%. P frames only ever use list 0,
 * so they are unaffected either way. */
void y264_me_set_list(int l) { s_met.me_list = (l == 1); }

static int hpel_thresh_on(void)
{
    return s_met.subme <= 7;
}

/* --- Y264_ME_ETSTAT: what an integer-search EARLY-OUT would cost and save.
 *
 * The question this exists to answer: at the
 * high-QP end our motion search costs about the same on macroblocks that end
 * SKIP as on ones that end INTER (6.6 vs 7.1 us/MB). We run the same search on a macroblock the
 * predictor already nails as on one that needs finding. So: bucketed by how good
 * the best SEED already was (SAD-and-rate per pixel), how much integer work runs
 * after it, and what that work actually moves.
 *
 * Bucket unit is one cost-per-pixel, so bucket b covers [b, b+1) and the
 * top bucket is the catch-all. Per bucket: searches, integer probes spent AFTER
 * the seeds, how often the post-seed stages moved the MV at all, and the mean
 * integer-pel distance they moved it.
 *
 * MV DISTANCE, NOT SATD GAIN, is the column to read. The note at the hex loop
 * records the same lesson: integer-SATD-gain VOLUME does not predict BD,
 * because the load-bearing finds are the rare distant ones. A bucket that moves
 * the MV nowhere is a bucket an early-out can have; a bucket with a small mean
 * gain but occasional multi-pel moves is not. Both columns are printed so the
 * cheap answer cannot be read without the expensive one beside it. --- */
#define ETB 32                                  /* cost/pixel buckets, 1 each */
static struct me_et_stats {
    long n[ETB];                                /* searches whose seed lands here */
    long probes[ETB];                           /* integer probes after the seeds */
    long moved[ETB];                            /* post-seed stages changed the MV */
    long dist[ETB];                             /* summed |mv - seed| in integer pels */
    long far[ETB];                              /* of those, moves > 2 integer pels */
    double gain[ETB];                           /* summed (seed_bcost - int_bcost) */
} g_et;
static int me_et_stat_on(void)
{
    static int v = -1;
    if (v < 0) { const char *e = y264_env("Y264_ME_ETSTAT"); v = e ? atoi(e) : 0; }
    return v;
}

/* integer-search early-out. When the best SEED already costs <= K per pixel,
 * the block is predicted well enough that the hexagon, the wide grid and the
 * terminal diamond are unlikely to move it, so return the seed as the integer
 * result. SUBPEL STILL RUNS -- this deletes the integer refinement only, which
 * is the stage the ETSTAT histogram prices; half-pel and quarter-pel are
 * cheaper and carry more of the quality.
 *
 * This is a search-level early-out, NOT a skip decision: the macroblock still
 * runs its whole tournament and can still come out inter. That distinction is
 * why it is worth trying at all -- committing to skip before ME is a
 * measured-refused route (docs/b-frames.md), and this does not
 * do it.
 *
 * K = 48 sub-16x16 plus a K = 4 16x16 exit reads the best board dVMAF of any
 * swept arm (-0.51, bus IMPROVED) for 2-3% of t12 wall; CRF band cost median
 * +0.12% (foreman +1.12 / bus +0.71 the exposed rows). */
#define ME_ET_K 48

/* Which block shapes the early-out is allowed on: sub-16x16 only. The sweep
 * over all shapes and 16x16 only is recorded below and in the refused index.
 *
 * The split is not arbitrary. The UMH note above records that the wide grid is
 * "valuable for 16x16 (no tight seed) but redundant for 8x8-and-smaller shapes,
 * whose predictor is the already-refined parent MV", and the note at the hex
 * loop records that the load-bearing integer finds are the rare DISTANT ones.
 * Both point the
 * same way: a partition whose seed is its parent's refined MV has little left to
 * find, while a 16x16 starting from a median predictor does. */

/* the 16x16 search's own, much lower threshold: the sub-16x16 exits are the
 * quality-safe half -- their seed is the refined parent MV -- while a 16x16
 * exit is only safe when the seed is a near-perfect match. */
#define ME_ET_K16 4
/* DIAG: force the non-hpel fallback everywhere. An accessor rather than a
 * static inside y264_me_mc_luma_s so y264_me_warm_statics can resolve it: it
 * was read inline on wavefront workers of concurrent GOP encoders, and its
 * first touch was a TSan report on piped GOP-parallel encodes. */
static int diag_nohpel(void)
{
    static int v = -1;
    if (v < 0) { const char *e = y264_env("Y264_DIAG_NOHPEL"); v = e ? atoi(e) : 0; }
    return v;
}

/* Public plane-read luma MC. Byte-identical to y264_mc_luma: reads this
 * reference's registered half-pel planes (y264_me_set_hpel) when the window is
 * inside their bordered allocation -- a strided copy or a 2-tap average through
 * y264_mc_luma_hp -- else interpolates on the fly. Lets every per-candidate and
 * final MC skip the 6-tap convolution.
 *
 * `dstride` is the caller's: the RD candidates write a stride-16 pred block, the
 * P_Skip candidate writes straight into the reconstruction at its own stride. */
void y264_me_mc_luma_s(pixel *dst, int dstride, const pixel *ref, int rs,
                       int pw, int ph, int bx, int by, int mvx, int mvy,
                       int w, int h)
{
    const pixel *hp_h = NULL, *hp_v = NULL, *hp_c = NULL;
    if (s_met.hpel && rs == s_met.hpel_stride) {
        for (int i = 0; i < s_met.hpel_n; i++)
            if (s_met.hpel[i].ref == ref) {
                hp_h = s_met.hpel[i].h; hp_v = s_met.hpel[i].v; hp_c = s_met.hpel[i].c;
                break;
            }
    }
    int ix = bx + (mvx >> 2), iy = by + (mvy >> 2);
    const int B = Y264_LUMA_BORDER;
    if (diag_nohpel()) hp_h = NULL;
    if (hp_h && ix >= -B && iy >= -B &&
        ix + w + 1 <= pw + B && iy + h + 1 <= ph + B) {
        y264_mc_luma_hp_i(dst, dstride, ref, hp_h, hp_v, hp_c, rs,
                          ix, iy, mvx & 3, mvy & 3, w, h);
    }
    else
        y264_mc_luma(dst, dstride, ref, rs, pw, ph, bx, by, mvx, mvy, w, h);
}

int y264_me_satd_bi(const pixel *src, int ss, const pixel *ref0, const pixel *ref1, int rs,
                    int pw, int ph, int bx, int by, const int mv0[2], const int mv1[2])
{
    const int B = Y264_LUMA_BORDER;
    const pixel *p[2] = { NULL, NULL };
    if ((mv0[0] | mv0[1] | mv1[0] | mv1[1]) & 1 || !s_met.hpel || rs != s_met.hpel_stride)
        return -1;
    for (int l = 0; l < 2; l++) {
        const pixel *ref = l ? ref1 : ref0;
        const int *mv = l ? mv1 : mv0;
        const int ix = bx + (mv[0] >> 2), iy = by + (mv[1] >> 2);
        if (ix < -B || iy < -B || ix + 17 > pw + B || iy + 17 > ph + B) return -1;
        for (int i = 0; i < s_met.hpel_n && !p[l]; i++)
            if (s_met.hpel[i].ref == ref) {
                const pixel *const pl[4] = { ref, s_met.hpel[i].h, s_met.hpel[i].v, s_met.hpel[i].c };
                p[l] = pl[y264_qpel_plane_a[(mv[1] & 3) * 4 + (mv[0] & 3)]] + (ptrdiff_t)iy * rs + ix;
            }
        if (!p[l]) return -1;
    }
    return y264_dsp.satd_avg[Y264_PU_16x16](src, ss, p[0], p[1], rs);
}

void y264_me_mc_luma(pixel *pred, const pixel *ref, int rs, int pw, int ph,
                     int bx, int by, int mvx, int mvy, int w, int h)
{
    y264_me_mc_luma_s(pred, 16, ref, rs, pw, ph, bx, by, mvx, mvy, w, h);
}

static int sad(const pixel *a, int as, const pixel *b, int bs, int w, int h)
{
    int s = 0;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++)
            s += abs((int)a[y * as + x] - (int)b[y * bs + x]);
    }
    return s;
}

static inline int clampi(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

/* SAD for an integer-pel MV, read straight from the reference (no interpolation).
 * Fast path (dispatched kernels) when the block is in-bounds; clamped per-pixel at
 * the edges. F3: the reference carries a B-px replicated
 * border, so reading it IS the clamp -- widen the fast path to the border bounds
 * (ix>=-B .. ix+w<=pw+B) and only clamp beyond it. Byte-identical: border pixel ==
 * nearest edge == clampi. */
/* Approximate bit cost of coding a component difference (unary-ish, cheap).
 * Table lookup for the common small range; identical value to the loop. */
static int mv_bits(int d)
{
    d = d < 0 ? -d : d;
    if (d < MVBITS_N) return s_mvbits[d];
    int bits = 1;
    while (d) { bits += 2; d >>= 1; }
    return bits;
}

/* Per-search integer-probe context: everything constant across the ~420 probes
 * of one y264_me_search call -- block position, dims, the SAD kernel resolved
 * ONCE from (w,h), the predictor/lambda rate state, and the two safe MV
 * rectangles (integer fast window, subpel plane window) computed once so the
 * per-probe bounds test is four compares on the candidate MV itself. Byte-identical to a
 * per-arg / per-probe-recompute path. */
typedef struct {
    const pixel *src; int ss;
    const pixel *ref; int rs;
    int pw, ph, bx, by, w, h;
    y264_sad_fn sad_fn;              /* NULL -> generic sad (unsupported shape) */
    y264_sad_quad_fn sadquad_fn;         /* NULL -> per-candidate probes */
    y264_sad_trio_fn sadtrio_fn;         /* NULL -> the remainder goes single */
    y264_sad_pair_fn sadpair_fn;
    int pmvx, pmvy, lambda;          /* rate state, constant per search */
    const uint16_t *cmv;             /* premultiplied cost table, centred on d=0
 * (index by SIGNED d); NULL = multiply path */
    int ixlo, ixhi, iylo, iyhi;      /* integer-probe fast window (qpel, on mv) */
    const pixel *hp[4];              /* {ref, H, V, C}; hp[1]==NULL = no planes */
    int sxlo, sxhi, sylo, syhi;      /* subpel plane-read window (qpel, on mv);
 * empty (1..0) when no planes registered */
    int f1;                          /* f1_zerocopy, hoisted */
    y264_satd_fn satd_fn;            /* this shape's SATD in one call, or NULL */
    /* the fused quarter-pel SATD for this shape; NULL under 8x8 */
    int (*satd_avg)(const pixel *, int, const pixel *, const pixel *, int);
} me_ctx;

/* MV rate via the premultiplied table (two loads + add) when |d| is in range,
 * else the exact multiply fallback -- identical integers either way. */
static inline int mv_cost_ctx(const me_ctx *c, int mvx, int mvy)
{
    int dx = mvx - c->pmvx, dy = mvy - c->pmvy;
    if (c->cmv &&
        (unsigned)(dx + (MVBITS_N - 1)) <= 2u * (MVBITS_N - 1) &&
        (unsigned)(dy + (MVBITS_N - 1)) <= 2u * (MVBITS_N - 1))
        return c->cmv[dx] + c->cmv[dy];
    return c->lambda * (mv_bits(dx) + mv_bits(dy));
}

static int resolve_pu(int w, int h)
{
    int pu = -1;
    if (w == 16)     pu = h == 16 ? Y264_PU_16x16 : (h == 8 ? Y264_PU_16x8 : -1);
    else if (w == 8) pu = h == 16 ? Y264_PU_8x16 : (h == 8 ? Y264_PU_8x8
                         : (h == 4 ? Y264_PU_8x4 : -1));
    else if (w == 4) pu = h == 8 ? Y264_PU_4x8 : (h == 4 ? Y264_PU_4x4 : -1);
    return pu;
}

static int sad_int(const me_ctx *c, int mvx, int mvy)
{
    /* Window test == the per-probe in-bounds test, precomputed on the MV
 * domain (ix >= -B <=> mvx >= 4*(-B-bx) under the flooring shift, etc). */
    if (mvx >= c->ixlo && mvx <= c->ixhi && mvy >= c->iylo && mvy <= c->iyhi) {
        const pixel *r = c->ref + (c->by + (mvy >> 2)) * c->rs + c->bx + (mvx >> 2);
        if (c->sad_fn) return c->sad_fn(c->src, c->ss, r, c->rs);
        return sad(c->src, c->ss, r, c->rs, c->w, c->h);
    }
    int ix = c->bx + (mvx >> 2), iy = c->by + (mvy >> 2);
    int s = 0;
    for (int y = 0; y < c->h; y++)
        for (int x = 0; x < c->w; x++) {
            int rx = clampi(ix + x, 0, c->pw - 1), ry = clampi(iy + y, 0, c->ph - 1);
            s += abs((int)c->src[y * c->ss + x] - (int)c->ref[ry * c->rs + rx]);
        }
    return s;
}

/* Census-only pure fpel SAD at a qpel MV, edge-clamped exactly as sad_int's
 * slow path (byte-identical to the fast path). No mv-rate term. */
long y264_me_fpel_sad(const pixel *src, int ss, const pixel *ref, int rs,
                      int pw, int ph, int bx, int by, int w, int h,
                      int mvx, int mvy)
{
    int ix = bx + (mvx >> 2), iy = by + (mvy >> 2);
    long s = 0;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int rx = clampi(ix + x, 0, pw - 1), ry = clampi(iy + y, 0, ph - 1);
            s += abs((int)src[y * ss + x] - (int)ref[ry * rs + rx]);
        }
    return s;
}

/* Integer-pel candidate cost: direct reference SAD (no interpolation). */
static int probe_int(const me_ctx *c, int mvx, int mvy)
{
    NLED(probe_int, 1);
    return sad_int(c, mvx, mvy) + mv_cost_ctx(c, mvx, mvy);
}

/* SADs of n direct-read candidate blocks: fours through sad_quad, then the
 * remainder of three or two through sad_trio / sad_pair where the tier has them,
 * then singles. Every score equals the single SAD of that block, so the
 * grouping cannot change a cost. */
static void sad_ptrs(const me_ctx *c, int n, const pixel *const *r, int *s)
{
    int i = 0;
    if (c->sadquad_fn)
        for (; i + 4 <= n; i += 4)
            c->sadquad_fn(c->src, c->ss, r[i], r[i + 1], r[i + 2], r[i + 3], c->rs, s + i);
    if (n - i == 3 && c->sadtrio_fn) {
        c->sadtrio_fn(c->src, c->ss, r[i], r[i + 1], r[i + 2], c->rs, s + i);
        return;
    }
    if (n - i >= 2 && c->sadpair_fn) {
        c->sadpair_fn(c->src, c->ss, r[i], r[i + 1], c->rs, s + i);
        i += 2;
    }
    for (; i < n; i++)
        s[i] = c->sad_fn ? c->sad_fn(c->src, c->ss, r[i], c->rs)
                         : sad(c->src, c->ss, r[i], c->rs, c->w, c->h);
}

/* Batched integer probes: cost[i] == probe_int(c, mv[i]) exactly -- a probe's
 * SAD never depends on the running best, so scoring 4 (or n) candidates
 * before the caller's ordered strict-< comparisons cannot change a decision
 * or a tie-break. Groups of 4 whose candidates all sit in the borderless
 * fast window go through the sad_quad kernel (one source load feeds four
 * accumulator chains); everything else falls back per-candidate. */
/* `inw` = caller proved every candidate is inside the fast window (ring
 * bounding box vs the window, one test per ring) -> skip the per-candidate
 * window tests and read the reference directly. inw=0 is the general path;
 * both produce the identical costs (the window test only picks the identical
 * fast/edge implementation of the same SAD). */
/* forced inline: each call site passes a fixed pattern size, and the call
 * itself cost more than the candidate bookkeeping it wrapped */
static inline __attribute__((always_inline)) void probe_int_list(const me_ctx *c, int n, const int (*mv)[2], int *cost,
                           int inw)
{
    const pixel *r[16];
    int s[16];
    if (n > 16) {                   /* no caller passes more; keep it total */
        for (int i = 0; i < n; i++) cost[i] = probe_int(c, mv[i][0], mv[i][1]);
        return;
    }
    if (inw) {
        /* the common ring shapes, with no staging arrays: the hexagon's 6 and
         * 3, the diamond's 4, and the 2/1 remainders */
#define RP(k) (c->ref + (c->by + (mv[k][1] >> 2)) * c->rs + c->bx + (mv[k][0] >> 2))
        int i = 0;
        NLED(probe_int, n);
        if (c->sadquad_fn)
            for (; i + 4 <= n; i += 4)
                c->sadquad_fn(c->src, c->ss, RP(i), RP(i + 1), RP(i + 2), RP(i + 3), c->rs, s + i);
        if (n - i == 3 && c->sadtrio_fn) {
            c->sadtrio_fn(c->src, c->ss, RP(i), RP(i + 1), RP(i + 2), c->rs, s + i);
            i += 3;
        } else if (n - i >= 2 && c->sadpair_fn) {
            c->sadpair_fn(c->src, c->ss, RP(i), RP(i + 1), c->rs, s + i);
            i += 2;
        }
        for (; i < n; i++)
            s[i] = c->sad_fn ? c->sad_fn(c->src, c->ss, RP(i), c->rs)
                             : sad(c->src, c->ss, RP(i), c->rs, c->w, c->h);
#undef RP
        for (i = 0; i < n; i++)
            cost[i] = s[i] + mv_cost_ctx(c, mv[i][0], mv[i][1]);
        return;
    }
    /* the leading run of in-window candidates goes through the batch; the
     * first one outside (edge-clamped read) and everything after it probe
     * singly, as before */
    int m = 0;
    for (; m < n; m++) {
        int mx = mv[m][0], my = mv[m][1];
        if (!inw && !(mx >= c->ixlo && mx <= c->ixhi &&
                      my >= c->iylo && my <= c->iyhi))
            break;
        r[m] = c->ref + (c->by + (my >> 2)) * c->rs + c->bx + (mx >> 2);
    }
    NLED(probe_int, m);
    sad_ptrs(c, m, r, s);
    for (int i = 0; i < m; i++)
        cost[i] = s[i] + mv_cost_ctx(c, mv[i][0], mv[i][1]);
    for (int i = m; i < n; i++)
        cost[i] = probe_int(c, mv[i][0], mv[i][1]);
}

/* Ring bounding-box vs fast-window test: centre +- radius (qpel) entirely
 * inside the window means every ring candidate passes the per-probe test. */
static inline int ring_in_window(const me_ctx *c, int cx, int cy, int rad)
{
    return cx - rad >= c->ixlo && cx + rad <= c->ixhi &&
           cy - rad >= c->iylo && cy + rad <= c->iyhi;
}

/* SATD (Hadamard) over a w x h block, summed in 4x4 units. Tracks the actual
 * transform-coded cost better than SAD, so it makes better subpel decisions. */
static int satd_blk(const pixel *a, int as, const pixel *b, int bs, int w, int h)
{
    if (w == 16 && h == 16)
        return y264_dsp.satd16x16(a, as, b, bs);
    int s = 0, y = 0;
    for (; y + 8 <= h; y += 8) {
        int x = 0;
        for (; x + 8 <= w; x += 8)
            s += y264_dsp.satd8x8(a + y*as + x, as, b + y*bs + x, bs);
        for (; x < w; x += 4)
            for (int yy = 0; yy < 8; yy += 4)
                s += y264_dsp.satd4x4(a + (y+yy)*as + x, as, b + (y+yy)*bs + x, bs);
    }
    for (; y < h; y += 4)
        for (int x = 0; x < w; x += 4)
            s += y264_dsp.satd4x4(a + y*as + x, as, b + y*bs + x, bs);
    return s;
}

/* SAD over a w x h block via the dispatched (NEON) kernels, scalar fallback for
 * odd shapes. Used for half-pel scoring (SAD at half-pel, SATD only for
 * quarter-pel -- a satd4x4 is ~2-3x a SAD, and hpel decisions don't need it). */
static int sad_blk(const pixel *a, int as, const pixel *b, int bs, int w, int h)
{
    int pu = -1;
    if (w == 16)     pu = h == 16 ? Y264_PU_16x16 : (h == 8 ? Y264_PU_16x8 : -1);
    else if (w == 8) pu = h == 16 ? Y264_PU_8x16 : (h == 8 ? Y264_PU_8x8
                        : (h == 4 ? Y264_PU_8x4 : -1));
    else if (w == 4) pu = h == 8 ? Y264_PU_4x8 : (h == 4 ? Y264_PU_4x4 : -1);
    if (pu >= 0) return y264_dsp.sad[pu](a, as, b, bs);
    return sad(a, as, b, bs, w, h);
}

/* Sub-pel candidate cost: build the predicted block, then a distortion metric
 * (metric != 0 => SATD, else SAD) plus the MV rate. When the reference's half-pel
 * planes are registered (hpel_h != NULL) and the read window is inside the
 * bordered allocation, read from the planes (a strided copy or 2-tap average);
 * otherwise interpolate on the fly. Both paths are bit-identical. */
static inline __attribute__((always_inline)) int probe_sub_m(const me_ctx *c, int mvx, int mvy, int metric)
{
    pixel pred[16 * 16];
    NLED(probe_sub, 1);
    int fx = mvx & 3, fy = mvy & 3;
    /* Plane window (precomputed, empty when no planes registered) == the old
 * per-probe hpel_h + in-bounds test. */
    int inb = mvx >= c->sxlo && mvx <= c->sxhi &&
              mvy >= c->sylo && mvy <= c->syhi;
    /* F1: a pure half/integer position (fx,fy both
 * even) is a strided COPY of one plane -- SAD/SATD it straight off the plane
 * pointer instead, no pred[] build. y264_mc_luma_hp's copy branch (qi&5==0)
 * writes exactly these pixels, so the metric is byte-identical. Quarter-pel
 * (fx|fy odd) still needs the 2-tap average build. */
    if (inb && c->f1 && !(fx & 1) && !(fy & 1)) {
        const pixel *s = c->hp[y264_qpel_plane_a[fy * 4 + fx]]
                       + (ptrdiff_t)(c->by + (mvy >> 2)) * c->rs + c->bx + (mvx >> 2);
        NLED(getref_ptr, 1);
        int d = metric ? (c->satd_fn ? c->satd_fn(c->src, c->ss, s, c->rs)
                                     : satd_blk(c->src, c->ss, s, c->rs, c->w, c->h))
                       : sad_blk(c->src, c->ss, s, c->rs, c->w, c->h);
        return d + mv_cost_ctx(c, mvx, mvy);
    }
    if (inb) {
        /* a quarter position is the rounded average of two planes; SATD it
         * straight off them when the shape tiles into 8x8 (the same samples
         * the builder below would store) */
        if (metric && c->satd_avg && ((fx | fy) & 1)) {
            int qi = fy * 4 + fx;
            ptrdiff_t o = (ptrdiff_t)(c->by + (mvy >> 2)) * c->rs + c->bx + (mvx >> 2);
            const pixel *p1 = c->hp[y264_qpel_plane_a[qi]] + o + (fy == 3 ? c->rs : 0);
            const pixel *p2 = c->hp[y264_qpel_plane_b[qi]] + o + (fx == 3 ? 1 : 0);
            return c->satd_avg(c->src, c->ss, p1, p2, c->rs) + mv_cost_ctx(c, mvx, mvy);
        }
        y264_mc_luma_hp_i(pred, 16, c->hp[0], c->hp[1], c->hp[2], c->hp[3],
                          c->rs, c->bx + (mvx >> 2), c->by + (mvy >> 2),
                          fx, fy, c->w, c->h);
    } else {
        y264_mc_luma(pred, 16, c->ref, c->rs, c->pw, c->ph, c->bx, c->by,
                     mvx, mvy, c->w, c->h);
    }
    int d = metric ? (c->satd_fn ? c->satd_fn(c->src, c->ss, pred, 16)
                                 : satd_blk(c->src, c->ss, pred, 16, c->w, c->h))
                   : sad_blk(c->src, c->ss, pred, 16, c->w, c->h);
    return d + mv_cost_ctx(c, mvx, mvy);
}

/* SATD-scored sub-pel probe (back-compat wrapper). */
static int probe_sub(const me_ctx *c, int mvx, int mvy)
{
    return probe_sub_m(c, mvx, mvy, 1);
}

/* Batched SAD-scored half-pel probes. Eligible only when every candidate is a
 * pure half/integer position (fx, fy even) inside the bordered plane window --
 * then each probe is probe_sub_m's F1 zero-copy branch, a strided read of one
 * plane, and the 4 SADs batch exactly like the integer probes (same kernel
 * family, same mv_cost). Returns 1 with cost[] filled, 0 = caller probes
 * singly (any interpolated/out-of-window candidate disables the whole group,
 * keeping the code one branch per group). */
static int probe_hpel_x4(const me_ctx *c, int n, const int (*mv)[2], int *cost)
{
    if (!c->sadquad_fn || !c->hp[1] || !c->f1)
        return 0;
    const pixel *r[8];
    if (n > 8) return 0;
    for (int k = 0; k < n; k++) {
        int mx = mv[k][0], my = mv[k][1];
        int fx = mx & 3, fy = my & 3;
        if ((fx & 1) || (fy & 1) || mx < c->sxlo || mx > c->sxhi ||
            my < c->sylo || my > c->syhi)
            return 0;
        r[k] = c->hp[y264_qpel_plane_a[fy * 4 + fx]]
             + (ptrdiff_t)(c->by + (my >> 2)) * c->rs + c->bx + (mx >> 2);
    }
    int s[8];
    NLED(probe_sub, n); NLED(getref_ptr, n);
    sad_ptrs(c, n, r, s);
    for (int k = 0; k < n; k++)
        cost[k] = s[k] + mv_cost_ctx(c, mv[k][0], mv[k][1]);
    return 1;
}

/* Skipping the UMH wide grid for 8x8-and-smaller shapes is ~6-7% faster
 * single-thread and BD-neutral-to-better on VMAF-NEG across the motion corpus
 * (stefan -0.75%, foreman -0.15%, bus +0.21%, mobile -0.18%, coastguard
 * -0.06%). */

/* Legacy hex-only predicate for the oracle diagnostic below: true when the wide
 * grid is off, so the oracle can re-run it as a reference. (The shipping gates
 * use umh_allowed / y264_me_hex_features above.) */
static int no_umh(void)
{
    return !umh_allowed();
}

/* ORACLE-SEED DIAGNOSTIC (Y264_HEX_ORACLE, only meaningful with --me hex):
 * after hex converges, run the UMH cross+grid as an oracle, and if it finds a
 * better integer MV, re-run the hex loop seeded from it. Downstream (square
 * refine, subpel, mode/RD) stays the hex-only path. If this closes the bus gap,
 * hex's deficiency is SEARCH REACH/SEED; if not, it is downstream of the
 * integer search. Experiment-only; never on in any shipping config. */
static int hex_oracle(void)
{
    static int v = -1;
    if (v < 0) { const char *e = y264_env("Y264_HEX_ORACLE"); v = e ? atoi(e) : 0; }
    return v;
}

/* Frame-type flag for the oracle attribution (1=all, 2=P-searches only,
 * 3=B-searches only). Stamped per MB by the analysis entry points. */
void y264_me_set_isb(int b) { s_met.me_isb = b; }

/* Staircase vertical qpel cap (see motion.h). INT_MAX = uncapped: every guard below
 * compares `my > s_met.me_ymax`, which can never fire then, so the default path is
 * byte-identical. TLS, set/cleared around a B slice's list-1 searches. */
void y264_me_set_ymax(int ymax_qpel) { s_met.me_ymax = ymax_qpel; }
void y264_me_set_mvlim(int xlim_qpel, int ylim_qpel) { s_met.mv_xlim = xlim_qpel; s_met.mv_ylim = ylim_qpel; }
/* --intra-refresh caps (see motion.h): INT_MAX = uncapped, so every guard they
 * join below is dead and the default path is unchanged. */
void y264_me_set_xmax(int xmax_qpel, int xmaxf_qpel)
{
    s_met.me_xmax = xmax_qpel;
    s_met.me_xmaxf = xmaxf_qpel;
}

/* UMH search radius (integer pels). Default 16 = the reference encoder's --merange default. Reducing it with
 * good seeds in place is a cheaper wide search (A/B via Y264_UMH_RANGE). */
static int umh_range(void)
{
    static int v = -1;
    if (v < 0) { const char *e = y264_env("Y264_UMH_RANGE"); v = e ? atoi(e) : 16; }
    return v > 0 ? v : 16;
}

/* Subpel refinement pattern (see the subpel loop in y264_me_search):
 * 0 = 8-neighbour square (default), 1 = 4-point diamond, 2 = capped diamond. */
static int subpel_mode(void)
{
    /* the preset-set value (--subpel), else 0 (square) */
    int s = s_met.subpel;
    return s >= 0 ? s : 0;
}

/* Score half-pel refinement in SAD instead of SATD (SAD for hpel,
 * SATD only for qpel -- ~2-3x cheaper per hpel probe). On by default at the
 * medium tier (subme <= 8); subme >= 9 keeps SATD so the max-quality default is
 * byte-identical. */
static int hpel_sad(void)
{
    return s_met.subme <= 8;
}

static int me_search_core(const pixel *src, int ss,
                          const pixel *ref, int rs, int pw, int ph,
                          int bx, int by, int w, int h,
                          int pmvx, int pmvy, int lambda,
                          const int *seeds, int nseeds,
                          int *out_mvx, int *out_mvy, int *out_satd);

int y264_me_search(const pixel *src, int ss,
                   const pixel *ref, int rs, int pw, int ph,
                   int bx, int by, int w, int h,
                   int pmvx, int pmvy, int lambda,
                   const int *seeds, int nseeds,
                   int *out_mvx, int *out_mvy)
{
    return me_search_core(src, ss, ref, rs, pw, ph, bx, by, w, h, pmvx, pmvy, lambda,
                          seeds, nseeds, out_mvx, out_mvy, NULL);
}

int y264_me_search_satd(const pixel *src, int ss,
                        const pixel *ref, int rs, int pw, int ph,
                        int bx, int by, int w, int h,
                        int pmvx, int pmvy, int lambda,
                        const int *seeds, int nseeds,
                        int *out_mvx, int *out_mvy, int *out_satd)
{
    return me_search_core(src, ss, ref, rs, pw, ph, bx, by, w, h, pmvx, pmvy, lambda,
                          seeds, nseeds, out_mvx, out_mvy, out_satd);
}

/* --- the 16x16 search of subme 1 ---
 *
 * The aligned starts by SAD, a one-pel diamond, one half-pel diamond by SAD
 * and, in P only, one quarter-pel diamond by SATD. Every probe stays where the
 * planes and the rate table can be read without a check, so a block outside
 * that area takes me_search_core. */
#define QUICK_DIA_MOVES 8

static int me_quick_on(int w, int h, int lambda)
{
    int m = s_met.method;
    return s_met.subme == 1 &&
           (m == YAH264_ME_AUTO || m == YAH264_ME_HEX) && subpel_mode() == 2 &&
           w == 16 && h == 16 && !s_met.qpo && s_met.me_xmax == INT_MAX &&
           lambda > 0 && lambda <= ME_LAMBDA_MAX;
}

/* The [lo, hi] of one component: a diamond around any point of it reads inside
 * the border, the level's range and the rate table. 0 when nothing is left. */
static int quick_range(int pos, int size, int lim, int pmv, int *lo, int *hi)
{
    const int B = Y264_LUMA_BORDER, reach = MVBITS_N - 8;
    *lo = 4 * (-B - pos);
    *hi = 4 * (size + B - 17 - pos);
    if (lim > 0 && *lo < -lim) *lo = -lim;
    if (lim > 0 && *hi > lim - 4) *hi = lim - 4;
    if (*lo < pmv - reach) *lo = (pmv - reach + 3) & ~3;
    if (*hi > pmv + reach) *hi = (pmv + reach) & ~3;
    *lo += 4;
    *hi -= 4;
    return *lo <= *hi;
}

/* -1 when the search can't run here */
static int me_quick16(const pixel *src, int ss, int rs, const pixel *const hp[4],
                      int pw, int ph, int bx, int by, int pmvx, int pmvy, const uint16_t *cmv,
                      const int *seeds, int nseeds, int *out_mvx, int *out_mvy, int *out_satd)
{
    int xlo, xhi, ylo, yhi;
    if (!quick_range(bx, pw, s_met.mv_xlim, pmvx, &xlo, &xhi) ||
        !quick_range(by, ph, s_met.mv_ylim, pmvy, &ylo, &yhi))
        return -1;
    if (s_met.me_ymax != INT_MAX && yhi > (s_met.me_ymax & ~3) - 4)
        yhi = (s_met.me_ymax & ~3) - 4;
    if (yhi < ylo) return -1;

    const y264_sad_quad_fn sad4 = y264_dsp.sad_quad[Y264_PU_16x16];
    const uint16_t *tx = cmv - pmvx, *ty = cmv - pmvy;      /* rate by vector */
    const pixel *pl[4];
    for (int k = 0; k < 4; k++) pl[k] = hp[k] + (ptrdiff_t)by * rs + bx;
#define AT(k, mx, my) (pl[k] + (ptrdiff_t)((my) >> 2) * rs + ((mx) >> 2))

    /* distinct whole-pel starts: the predictor, zero, the seeds */
    int mv[10][2], n = 0;
    for (int k = -2; k < nseeds && n < 10; k++) {
        int x = k == -2 ? pmvx : k < 0 ? 0 : seeds[2 * k];
        int y = k == -2 ? pmvy : k < 0 ? 0 : seeds[2 * k + 1];
        x = clampi(((x + 2) >> 2) * 4, xlo, xhi);
        y = clampi(((y + 2) >> 2) * 4, ylo, yhi);
        int d = 0;
        while (d < n && (mv[d][0] != x || mv[d][1] != y)) d++;
        if (d == n) { mv[n][0] = x; mv[n][1] = y; n++; }
    }
    int sc[12], x = 0, y = 0, best = INT_MAX;
    for (int k = 0; k < n; k += 4) {
        const pixel *r[4];
        for (int j = 0; j < 4; j++) r[j] = AT(0, mv[k + j < n ? k + j : k][0], mv[k + j < n ? k + j : k][1]);
        if (n - k == 1) sc[k] = y264_dsp.sad[Y264_PU_16x16](src, ss, r[0], rs);
        else            sad4(src, ss, r[0], r[1], r[2], r[3], rs, sc + k);
    }
    for (int k = 0; k < n; k++) {
        int c = sc[k] + tx[mv[k][0]] + ty[mv[k][1]];
        if (c < best) { best = c; x = mv[k][0]; y = mv[k][1]; }
    }

    static const int8_t dx[4] = { 1, -1, 0, 0 }, dy[4] = { 0, 0, 1, -1 };
#define DIA_TAKE(step) do { \
        int cx_ = x, cy_ = y; \
        for (int k = 0; k < 4; k++) { \
            int mx_ = cx_ + dx[k] * (step), my_ = cy_ + dy[k] * (step); \
            int c_ = sc[k] + tx[mx_] + ty[my_]; \
            if (c_ < best) { best = c_; x = mx_; y = my_; } \
        } } while (0)
    for (int moves = 0; moves < QUICK_DIA_MOVES; moves++) {
        const int ox = x, oy = y;
        const pixel *c = AT(0, x, y);
        sad4(src, ss, c + 1, c - 1, c + rs, c - rs, rs, sc);
        DIA_TAKE(4);
        if ((x == ox && y == oy) || x < xlo || x > xhi || y < ylo || y > yhi) break;
    }
    const int inside = x >= xlo && x <= xhi && y >= ylo && y <= yhi;
    if (inside) {
        const pixel *h = AT(1, x, y), *v = AT(2, x, y);
        sad4(src, ss, h, h - 1, v, v - rs, rs, sc);
        DIA_TAKE(2);
    }
#undef DIA_TAKE

    int sd = y264_dsp.satd16x16(src, ss, AT(y264_qpel_plane_a[(y & 3) * 4 + (x & 3)], x, y), rs);
    int rate = tx[x] + ty[y];
    /* the cheap-residual rule of me_search_core's quarter-pel level */
    int settled = !((x | y) & 2) && (long)best <= (long)qpel_skipq() * tx[pmvx];
    if (inside && !s_met.noqpel && !s_met.me_isb && !settled) {
        const int cx = x, cy = y;
        for (int k = 0; k < 4; k++) {
            int mx = cx + dx[k], my = cy + dy[k], qi = (my & 3) * 4 + (mx & 3);
            const pixel *a = AT(y264_qpel_plane_a[qi], mx, my) + ((my & 3) == 3 ? rs : 0);
            const pixel *b = AT(y264_qpel_plane_b[qi], mx, my) + ((mx & 3) == 3 ? 1 : 0);
            int d = y264_dsp.satd_avg[Y264_PU_16x16](src, ss, a, b, rs), r = tx[mx] + ty[my];
            if (d + r < sd + rate) { sd = d; rate = r; x = mx; y = my; }
        }
    }
#undef AT
    *out_mvx = x;
    *out_mvy = y;
    if (out_satd) *out_satd = sd;
    return sd + rate;
}

static int me_search_core(const pixel *src, int ss,
                          const pixel *ref, int rs, int pw, int ph,
                          int bx, int by, int w, int h,
                          int pmvx, int pmvy, int lambda,
                          const int *seeds, int nseeds,
                          int *out_mvx, int *out_mvy, int *out_satd)
{
    IP_SCOPE(IP_ME);

    /* Resolve this reference's precomputed half-pel planes (once per search). */
    const pixel *hp_h = NULL, *hp_v = NULL, *hp_c = NULL;
    if (s_met.hpel && rs == s_met.hpel_stride) {
        for (int i = 0; i < s_met.hpel_n; i++)
            if (s_met.hpel[i].ref == ref) {
                hp_h = s_met.hpel[i].h; hp_v = s_met.hpel[i].v; hp_c = s_met.hpel[i].c;
                break;
            }
    }
    if (hp_h && me_quick_on(w, h, lambda)) {
        const uint16_t *lt = atomic_load_explicit(&s_cmv_tab[lambda], memory_order_acquire);
        const pixel *const hp[4] = { ref, hp_h, hp_v, hp_c };
        int c = lt ? me_quick16(src, ss, rs, hp, pw, ph, bx, by, pmvx, pmvy, lt + (MVBITS_N - 1),
                                seeds, nseeds, out_mvx, out_mvy, out_satd) : -1;
        if (c >= 0) return c;
    }

    /* Fullpel-align a qpel MV before probing it as an integer start. The default
 * (UMH) path truncates toward -inf (& ~3); the hex-parity path rounds to
 * nearest (FPEL = (mv+2)>>2). Truncation places a negative-MV seed up to 1px
 * too far out -- systematic on radial/zoom motion (bus), where half the MVs
 * are negative -- so hex can land in the wrong basin. Round on the
 * hex-only path; keep truncation on the default path (byte-identity). */
    int align_round = y264_me_hex_features(s_met.subme, s_met.method);
#define FPEL_ALIGN(mv) (align_round ? (((mv) + 2) >> 2) * 4 : ((mv) & ~3))   /* *4: mv<0 (UB on <<) */

    /* Hoist the constant search state: shape dispatch, rate state, and the two
 * safe MV rectangles, all resolved once per search instead of per probe. */
    int pu = resolve_pu(w, h);
    me_ctx mc = { src, ss, ref, rs, pw, ph, bx, by, w, h,
                  pu >= 0 ? y264_dsp.sad[pu] : NULL,
                  pu >= 0 ? y264_dsp.sad_quad[pu] : NULL,
                  pu >= 0 ? y264_dsp.sad_trio[pu] : NULL,
                  pu >= 0 ? y264_dsp.sad_pair[pu] : NULL,
                  pmvx, pmvy, lambda, NULL,
                  0, 0, 0, 0, { ref, hp_h, hp_v, hp_c }, 0, 0, 0, 0,
                  1,
                  pu == Y264_PU_16x16 ? y264_dsp.satd16x16
                  : pu == Y264_PU_8x8 ? y264_dsp.satd8x8
                  : pu >= 0 ? y264_dsp.satd_pu[pu] : NULL,
                  pu >= 0 ? y264_dsp.satd_avg[pu] : NULL };
    {
        const uint16_t *lt = (lambda > 0 && lambda <= ME_LAMBDA_MAX)
            ? atomic_load_explicit(&s_cmv_tab[lambda], memory_order_acquire)
            : NULL;
        mc.cmv = lt ? lt + (MVBITS_N - 1) : NULL;
        /* Integer fast window: mv (qpel) range where the direct-read SAD is
 * legal. == sad_int's old per-probe test (B only with the F3 border). */
        const int Bi = Y264_LUMA_BORDER;
        mc.ixlo = 4 * (-Bi - bx);          mc.iylo = 4 * (-Bi - by);
        mc.ixhi = 4 * (pw + Bi - w - bx) + 3;
        mc.iyhi = 4 * (ph + Bi - h - by) + 3;
        /* Level limits (Table A-1: vertical MaxVmvR by level, horizontal
 * +-2048 samples always), so no searched vector can leave the range
 * the signalled level allows. At the default levels they never bind
 * on real content; a forced low level makes them the search's edge. */
        if (s_met.mv_xlim > 0) {
            if (mc.ixlo < -s_met.mv_xlim) mc.ixlo = -s_met.mv_xlim;
            if (mc.ixhi > s_met.mv_xlim - 1) mc.ixhi = s_met.mv_xlim - 1;
        }
        if (s_met.mv_ylim > 0) {
            if (mc.iylo < -s_met.mv_ylim) mc.iylo = -s_met.mv_ylim;
            if (mc.iyhi > s_met.mv_ylim - 1) mc.iyhi = s_met.mv_ylim - 1;
        }
        /* Subpel plane window: the +1-widened read (2-tap average) must stay
 * inside the bordered planes; empty when no planes are registered. */
        const int Bs = Y264_LUMA_BORDER;
        if (hp_h) {
            mc.sxlo = 4 * (-Bs - bx);          mc.sylo = 4 * (-Bs - by);
            mc.sxhi = 4 * (pw + Bs - w - 1 - bx) + 3;
            mc.syhi = 4 * (ph + Bs - h - 1 - by) + 3;
            if (s_met.mv_xlim > 0) {
                if (mc.sxlo < -s_met.mv_xlim) mc.sxlo = -s_met.mv_xlim;
                if (mc.sxhi > s_met.mv_xlim - 1) mc.sxhi = s_met.mv_xlim - 1;
            }
            if (s_met.mv_ylim > 0) {
                if (mc.sylo < -s_met.mv_ylim) mc.sylo = -s_met.mv_ylim;
                if (mc.syhi > s_met.mv_ylim - 1) mc.syhi = s_met.mv_ylim - 1;
            }
        } else {
            mc.sxlo = 1; mc.sxhi = 0; mc.sylo = 1; mc.syhi = 0;
        }
    }

    /* Staircase vertical cap: start candidates are CLAMPED to it, pattern
 * probes above it are SKIPPED, so bmy <= ymax is an invariant and the
 * returned MV never reads past the anchor's published rows. ymax is a
 * multiple of 4 (see motion.h), so clamping keeps fpel alignment. INT_MAX
 * (default) makes every guard dead -> byte-identical. */
    /* The level's MV range on top of the staircase cap: probes outside
 * [-ylim, ylim) vertically or [-xlim, xlim) horizontally are skipped by
 * the same guards (0 = no level limit). xlim/ylim are multiples of 4, so
 * an integer probe inside is aligned and the aligned start clamp holds. */
    const int ylim = s_met.mv_ylim > 0 ? s_met.mv_ylim : 0;
    const int xlim = s_met.mv_xlim > 0 ? s_met.mv_xlim : 0;
    const int ymax = ylim && ylim - 1 < s_met.me_ymax ? ylim - 1 : s_met.me_ymax;
    const int ymin = ylim ? -ylim : INT_MIN / 2;
    const int xmin = xlim ? -xlim : INT_MIN / 2,
              xmax = s_met.me_xmax < (xlim ? xlim - 1 : INT_MAX / 2) ? s_met.me_xmax
                                                                    : (xlim ? xlim - 1 : INT_MAX / 2);
    /* a fractional vector's interpolation reaches further right than a
     * whole-pel one, so under --intra-refresh it has a lower cap of its own */
    const int xmaxf = s_met.me_xmaxf < xmax ? s_met.me_xmaxf : xmax;
#define MV_OUT(mx_, my_) ((my_) > ymax || (my_) < ymin || (mx_) < xmin || \
                          (mx_) > (((mx_) & 3) ? xmaxf : xmax))

    /* Start from the two strongest guesses: zero and the predicted MV.
 *
 * Start-point dedup: an aligned start equal to one already probed returns
 * the identical cost, which cannot pass the strict-< (first-wins)
 * acceptance -- bcost has been <= that cost since its first probe -- so
 * skipping the exact duplicate changes neither the argmin nor any
 * tie-break. Duplicates are common: the zero/median/neighbour/temporal/
 * lowres seeds frequently coincide after fpel alignment. */
    int bmx = 0, bmy = 0;
    int bcost = 0;
    if (s_met.qpo) {                /* refine a given vector */
        bmx = s_met.qpox; bmy = s_met.qpoy;
        goto qpel_only;
    }
    int psx = FPEL_ALIGN(pmvx), psy = FPEL_ALIGN(pmvy);
    if (psy > ymax) psy = ymax & ~3;
    if (psy < ymin) psy = ymin;
    if (psx < xmin) psx = xmin; else if (psx > xmax) psx = xmax & ~3;
    /* The zero start, unless the --intra-refresh cap excludes it: then the
 * nearest aligned vector the cap allows. xmax >= 0 everywhere else. */
    const int zsx = xmax < 0 ? (xmax & ~3) : 0;
    int spt[10][2] = { { zsx, 0 } }, nspt = 1;    /* probed starts; 2+nseeds <= 10 */
    /* The starts are collected first and scored as one batch: a probe's cost
 * never depends on the running best, and the comparisons below run in the
 * original order with the original strict <, so the argmin and every
 * tie-break are unchanged. */
    int smv[16][2], scost[16], nsm = 0;
    smv[nsm][0] = zsx; smv[nsm][1] = 0; nsm++;
    bmx = zsx;
    if (psx != zsx || psy) {
        smv[nsm][0] = psx; smv[nsm][1] = psy; nsm++;
        spt[nspt][0] = psx; spt[nspt][1] = psy; nspt++;
    }

    /* Extra seeds (spatial-neighbour MVs): the median predictor can be skewed
 * when the true motion matches one neighbour, so probe each as an integer
 * start too. Rate is still centred on pmv. */
    for (int s = 0; s < nseeds; s++) {
        int sx = FPEL_ALIGN(seeds[2 * s]), sy = FPEL_ALIGN(seeds[2 * s + 1]);
        if (sy > ymax) sy = ymax & ~3;
        if (sy < ymin) sy = ymin;
        if (sx < xmin) sx = xmin; else if (sx > xmax) sx = xmax & ~3;
        int dup = 0;
        for (int k = 0; k < nspt; k++)
            if (spt[k][0] == sx && spt[k][1] == sy) { dup = 1; break; }
        if (dup) continue;
        if (nspt < 10) { spt[nspt][0] = sx; spt[nspt][1] = sy; nspt++; }
        if (nsm < 16) { smv[nsm][0] = sx; smv[nsm][1] = sy; nsm++; }
    }
    probe_int_list(&mc, nsm, (const int (*)[2])smv, scost, 0);
    bcost = scost[0];
    for (int k = 1; k < nsm; k++)
        if (scost[k] < bcost) { bcost = scost[k]; bmx = smv[k][0]; bmy = smv[k][1]; }
#undef FPEL_ALIGN


    /* Integer-pel search: a hexagon pattern covers more ground per
 * step than a 4-point diamond and escapes the local minima it stalls in;
 * quarter-pel units, so one integer pel is 4. */
    static const int hx[6] = { -8, -4,  4,  8,  4, -4 };
    static const int hy[6] = {  0, -8, -8,  0,  8,  8 };
    /* Early-out accounting (Y264_ME_ETSTAT): the seed result is the state an
 * early-out would return, so everything from here to the end of the integer
 * stage is the work it would delete. */
    const int etst = me_et_stat_on();
    const int et_seed = bcost, et_sx = bmx, et_sy = bmy;
    long etp = 0;
    /* the seed is already good enough per pixel -- skip the integer
 * refinement (hex, wide grid, terminal diamond) and go straight to subpel. */
    const int et_k = s_met.stq ? 0 : ME_ET_K;
    /* the early-out runs on sub-16x16 shapes only: a partition seeded from its
     * refined parent MV has little left to find */
    const int et_small = (w < 16 && h < 16);
    const int et_ok = et_small;
    /* effective K for THIS shape: 16x16 takes its own threshold */
    int et_keff = et_ok ? et_k : 0;
    if (et_k && !et_small) et_keff = ME_ET_K16;
    /* the effort arms' size gate: pw is the padded luma width, a multiple of
     * 16 at or above the picture's */
    const int eff_on = pw >= me_minw();
    /* Y264_ME_HQ: the same early-out with a QP-scaled bound. lambda grows
     * with the quantiser step, so the residual a start may carry and still
     * end the integer stage grows with what the quantiser will discard. */
    const int hq = eff_on ? me_hq() : 0;
    /* K is per pixel on the 8-bit scale; a SAD grows 2x per extra bit */
    const int et_hit = (et_keff
                     && (long)bcost <= ((long)et_keff * w * h << (Y264_BIT_DEPTH - 8)))
                     || (hq && (long)bcost <= ((long)hq * lambda * w * h >> 8));
    /* Y264_ME_AGREE: every seed coincided with the predictor start (all
     * deduplicated away), so the neighbourhood agrees on this vector: one
     * hex step and one finish step. */
    const int agree = eff_on && me_agree() && nseeds >= 2 && nsm <= 2;
    /* --me esa / tesa: every whole-pel vector within --merange of the best
     * start (zero, the predictor or a seed), scored by SAD plus mv cost. A
     * window on the predictor alone read +1.3% on bus and +0.8% on stefan
     * against umh, whose grid follows the best start; on the best start
     * those read -0.4% and -0.2%. Raster order, with the strict
     * < the pattern searches use, so the first-visited of equal costs wins.
     * It replaces the hex, UMH and finish stages below (each would only
     * revisit the window or step past its edge). tesa then re-ranks the
     * ESA_KEEP best SAD candidates by SATD plus mv cost and takes the best of
     * those; bcost goes back to that vector's SAD cost, because the half-pel
     * stage may take it as the SAD it entered with. Full SATD at every
     * position would cost ~(2R+1)^2 transforms per search for a ranking that
     * the SAD order already gets nearly right. */
#define ESA_KEEP 16
    const int esa = esa_mode();
    if (esa) {
        const int R = umh_range();
        const int ecx = bmx, ecy = bmy;     /* the window's centre: the best start */
        int keep_mv[ESA_KEEP][2], keep_c[ESA_KEEP], nkeep = 0;
        int kw = 0;             /* the dearest kept entry, the one to replace */
        if (esa == 2) {         /* the starts are candidates too */
            for (int k = 0; k < nsm && k < ESA_KEEP; k++) {
                keep_mv[nkeep][0] = smv[k][0]; keep_mv[nkeep][1] = smv[k][1];
                keep_c[nkeep++] = scost[k];
            }
            for (int j = 1; j < nkeep; j++)
                if (keep_c[j] >= keep_c[kw]) kw = j;
        }
        for (int dy = -R; dy <= R; dy++) {
            int my = ecy + 4 * dy;
            if (my > ymax || my < ymin) continue;
            for (int dx0 = -R; dx0 <= R; dx0 += 16) {
                int mv[16][2], cost[16], nc = 0;
                for (int dx = dx0; dx <= R && dx < dx0 + 16; dx++) {
                    int mx = ecx + 4 * dx;
                    if (MV_OUT(mx, my)) continue;
                    mv[nc][0] = mx; mv[nc][1] = my; nc++;
                }
                if (!nc) continue;
                probe_int_list(&mc, nc, (const int (*)[2])mv, cost, 0);
                if (etst) etp += nc;
                for (int k = 0; k < nc; k++) {
                    if (cost[k] < bcost) { bcost = cost[k]; bmx = mv[k][0]; bmy = mv[k][1]; }
                    if (esa != 2) continue;
                    /* the ESA_KEEP cheapest so far; a tie keeps the earlier one */
                    if (nkeep < ESA_KEEP) {
                        keep_mv[nkeep][0] = mv[k][0]; keep_mv[nkeep][1] = mv[k][1];
                        keep_c[nkeep++] = cost[k];
                        if (nkeep == ESA_KEEP)
                            for (int j = 1; j < ESA_KEEP; j++)
                                if (keep_c[j] >= keep_c[kw]) kw = j;
                    } else if (cost[k] < keep_c[kw]) {
                        keep_mv[kw][0] = mv[k][0]; keep_mv[kw][1] = mv[k][1];
                        keep_c[kw] = cost[k];
                        for (int j = 0; j < ESA_KEEP; j++)
                            if (keep_c[j] >= keep_c[kw]) kw = j;
                    }
                }
            }
        }
        if (esa == 2 && nkeep > 1) {
            /* rank in SAD order (stable on ties) so equal SATD costs resolve
             * to the cheaper SAD, then take the best SATD cost */
            for (int a = 1; a < nkeep; a++)
                for (int b = a; b > 0 && keep_c[b] < keep_c[b - 1]; b--) {
                    int t0 = keep_c[b], t1 = keep_mv[b][0], t2 = keep_mv[b][1];
                    keep_c[b] = keep_c[b - 1]; keep_mv[b][0] = keep_mv[b - 1][0];
                    keep_mv[b][1] = keep_mv[b - 1][1];
                    keep_c[b - 1] = t0; keep_mv[b - 1][0] = t1; keep_mv[b - 1][1] = t2;
                }
            int bs = -1, bi = 0;
            for (int a = 0; a < nkeep; a++) {
                int c = probe_sub_m(&mc, keep_mv[a][0], keep_mv[a][1], 1);
                if (bs < 0 || c < bs) { bs = c; bi = a; }
            }
            bmx = keep_mv[bi][0]; bmy = keep_mv[bi][1]; bcost = keep_c[bi];
        }
    }
#undef ESA_KEEP
    int improved = !et_hit && !esa, iters = 0;
    int hexdir = -1;              /* arrival direction: index of the accepted move */
    const int hexfast = mc.cmv && mc.sad_fn && mc.sadquad_fn && mc.sadtrio_fn && mc.sadpair_fn;
    ptrdiff_t hoff[6];            /* the hex vertices as pointer offsets */
    for (int i = 0; i < 6; i++) hoff[i] = (ptrdiff_t)(hy[i] >> 2) * mc.rs + (hx[i] >> 2);
    while (improved && iters++ < (agree ? 1 : 32)) {
        improved = 0;
        int cx = bmx, cy = bmy;
        /* Score the whole ring first (batched x4 where in-bounds), then run
 * the ordered strict-< comparisons -- identical decisions, since a
 * probe's cost never depends on the running best.
 *
 * Direction-tracked dedup : after a move along
 * hx[d], only vertices {d-1, d, d+1} are NEW positions; the other
 * three are ring points of an earlier iteration (hx[d]+hx[d+/-2] ==
 * hx[d+/-1], hx[d]+hx[d+3] == 0 -> the old centre), i.e. positions
 * whose cost was already evaluated. Any evaluated position has cost
 * >= bcost (bcost is the running min under strict-< acceptance), so
 * skipping the exact re-probe can change neither the argmin nor a
 * tie-break. Probe volume shrinks by re-probes only. */
        /* the vertices to visit, in ascending index order as the full ring
         * would visit them: all six first, then {d-1, d, d+1} mod 6 */
        static const int8_t hex_new[7][6] = {
            { 0, 1, 2, 3, 4, 5 },
            { 0, 1, 5, -1 }, { 0, 1, 2, -1 }, { 1, 2, 3, -1 },
            { 2, 3, 4, -1 }, { 3, 4, 5, -1 }, { 0, 4, 5, -1 },
        };
        const int8_t *hv = hex_new[hexdir + 1];
        int nv = hexdir < 0 ? 6 : 3;
        /* The common case without the per-candidate bookkeeping: the whole
         * ring inside the direct-read window, inside the MV limits and inside
         * the rate table, so every vertex is a plain plane read at a fixed
         * pointer offset from the centre and its rate is two table loads --
         * the values probe_int_list would compute for the same candidates. */
        if (hexfast && ring_in_window(&mc, cx, cy, 8) &&
            cy + 8 <= ymax && cy - 8 >= ymin && cx - 8 >= xmin && cx + 8 <= xmax &&
            (unsigned)(cx - mc.pmvx - 8 + (MVBITS_N - 1)) <= 2u * (MVBITS_N - 1) - 16 &&
            (unsigned)(cy - mc.pmvy - 8 + (MVBITS_N - 1)) <= 2u * (MVBITS_N - 1) - 16) {
            const pixel *cp = mc.ref + (mc.by + (cy >> 2)) * mc.rs + mc.bx + (cx >> 2);
            const uint16_t *tx = mc.cmv + (cx - mc.pmvx), *ty = mc.cmv + (cy - mc.pmvy);
            int sc[6];
            NLED(probe_int, nv);
            if (nv == 6) {
                mc.sadquad_fn(mc.src, mc.ss, cp + hoff[0], cp + hoff[1], cp + hoff[2],
                            cp + hoff[3], mc.rs, sc);
                mc.sadpair_fn(mc.src, mc.ss, cp + hoff[4], cp + hoff[5], mc.rs, sc + 4);
            } else {
                mc.sadtrio_fn(mc.src, mc.ss, cp + hoff[hv[0]], cp + hoff[hv[1]],
                            cp + hoff[hv[2]], mc.rs, sc);
            }
            if (etst) etp += nv;
            for (int k = 0; k < nv; k++) {
                int i = hv[k];
                int c = sc[k] + tx[hx[i]] + ty[hy[i]];
                if (c < bcost) {
                    bcost = c; bmx = cx + hx[i]; bmy = cy + hy[i]; improved = 1;
                    hexdir = i;
                }
            }
            continue;
        }
        int mv[6][2], idx[6], cost[6], nc = 0;
        for (int k = 0; k < nv; k++) {
            int i = hv[k];
            int mx = cx + hx[i], my = cy + hy[i];
            if (MV_OUT(mx, my)) continue;
            mv[nc][0] = mx; mv[nc][1] = my; idx[nc] = i; nc++;
        }
        probe_int_list(&mc, nc, (const int (*)[2])mv, cost,
                       ring_in_window(&mc, cx, cy, 8));
        if (etst) etp += nc;
        for (int i = 0; i < nc; i++)
            if (cost[i] < bcost) {
                bcost = cost[i]; bmx = mv[i][0]; bmy = mv[i][1]; improved = 1;
                hexdir = idx[i];
            }
    }
    /* NOTE: a behaviour-matched 8-point square refine here does NOT replace
 * UMH. Built and BD-tested (with --me hex), it captures 95%
 * of UMH's near-hex SATD-gain (umh_improved 44%->3.3%) yet dropping UMH
 * still costs +15.9% BD on bus, +8.2% stefan (VMAF-NEG). Integer-SATD-gain
 * VOLUME (mostly tiny 1px near-hex moves) does NOT predict BD; UMH's few
 * RARE distant finds are the load-bearing part on motion. The wide scan is
 * not replaceable by cheap local refinement. */
    /* Capture the post-hex state (the gate would decide here). */
    int hex_bmx = bmx, hex_bmy = bmy;
    /* UMH: uneven cross + multi-hexagon grid, bounded by the search range, to
 * escape the wider local minima the local hex stalls in on high-motion
 * content. The cross is searched fully in x but half in y (camera
 * motion is mostly horizontal); the grid is the hex pattern at each ring
 * radius, carried to the full range so erratic (diagonal, non-camera)
 * motion beyond radius 8 is still reached -- measured -0.2..-0.4% BD-PSNR on
 * the motion clips (stefan/foreman/bus/coastguard) for ~6% more ME work.
 * Integer pels in quarter-pel units (1 pel = 4). */
    const int ME_RANGE = umh_range();
    /* The UMH wide grid escapes local minima the local hex stalls in -- valuable
 * for 16x16 (no tight seed) but redundant for 8x8-and-smaller shapes, whose
 * predictor is the already-refined parent MV. Skipping UMH for small blocks
 * removes the bulk of the per-MB ME fan-out. */
    int umh = umh_allowed() && !et_hit && !esa;
    if (umh && w < 16 && h < 16) umh = 0;
    /* Oracle diagnostic: same eligibility the real UMH would have had. */
    int orc_mode = hex_oracle();
    int umh_orc = no_umh() && orc_mode && !et_hit && !esa
                  && !(w < 16 && h < 16)
                  && !(orc_mode == 2 && s_met.me_isb) && !(orc_mode == 3 && !s_met.me_isb);
    if (umh || umh_orc) {
        int cx = bmx, cy = bmy;
        int mv[8][2], cost[8], nc;
        /* Cross arms in the original probe order (+i, -i, +i+1, -i+1, ...),
 * batched two radii at a time; the center is fixed for the whole
 * cross, so pre-scoring cannot change any ordered comparison. */
        for (int i = 1; i <= ME_RANGE; i += 2) {
            nc = 0;
            for (int j = i; j <= ME_RANGE && j < i + 2; j++) {
                /* the --intra-refresh cap is the one bound these arms can
                 * cross; the level's horizontal range is far beyond them */
                if (!MV_OUT(cx + 4 * j, cy)) { mv[nc][0] = cx + 4 * j; mv[nc][1] = cy; nc++; }
                if (!MV_OUT(cx - 4 * j, cy)) { mv[nc][0] = cx - 4 * j; mv[nc][1] = cy; nc++; }
            }
            probe_int_list(&mc, nc, (const int (*)[2])mv, cost, 0);
            if (etst) etp += nc;
            for (int k = 0; k < nc; k++)
                if (cost[k] < bcost) { bcost = cost[k]; bmx = mv[k][0]; bmy = mv[k][1]; }
        }
        for (int i = 1; i <= ME_RANGE / 2; i += 2) {
            nc = 0;
            for (int j = i; j <= ME_RANGE / 2 && j < i + 2; j++) {
                if (!MV_OUT(cx, cy + 4 * j)) { mv[nc][0] = cx; mv[nc][1] = cy + 4 * j; nc++; }
                mv[nc][0] = cx; mv[nc][1] = cy - 4 * j; nc++;
            }
            probe_int_list(&mc, nc, (const int (*)[2])mv, cost, 0);
            if (etst) etp += nc;
            for (int k = 0; k < nc; k++)
                if (cost[k] < bcost) { bcost = cost[k]; bmx = mv[k][0]; bmy = mv[k][1]; }
        }
        cx = bmx; cy = bmy;
        for (int r = 1; r <= ME_RANGE; r++) {
            nc = 0;
            for (int i = 0; i < 6; i++) {
                int mx = cx + hx[i] * r, my = cy + hy[i] * r;
                if (MV_OUT(mx, my)) continue;
                mv[nc][0] = mx; mv[nc][1] = my; nc++;
            }
            probe_int_list(&mc, nc, (const int (*)[2])mv, cost, 0);
            if (etst) etp += nc;
            for (int k = 0; k < nc; k++)
                if (cost[k] < bcost) { bcost = cost[k]; bmx = mv[k][0]; bmy = mv[k][1]; }
        }
    }
    /* Oracle diagnostic: if the grid found a better basin, RE-RUN the hex loop
 * from it (hex "given the right seed"), then continue as pure hex-only. */
    if (umh_orc && (bmx != hex_bmx || bmy != hex_bmy)) {
        improved = 1; iters = 0;
        while (improved && iters++ < 32) {
            improved = 0;
            int cx = bmx, cy = bmy;
            for (int i = 0; i < 6; i++) {
                int mx = cx + hx[i], my = cy + hy[i];
                if (MV_OUT(mx, my)) continue;
                int c = probe_int(&mc, mx, my);
                if (c < bcost) { bcost = c; bmx = mx; bmy = my; improved = 1; }
            }
        }
    }
    /* Small-diamond finish: refine to the nearest integer-pel minimum. */
    static const int dx[4] = { 4, -4, 0, 0 };
    static const int dy[4] = { 0, 0, 4, -4 };
    /* Hex-only (--me hex) adds a terminal 8-point SQUARE to the
 * refine: the axis diamond misses the 4 diagonal corners, so a MV whose true
 * minimum sits diagonally off the hex vertex is left coarse. Add the corners
 * on the no-UMH path only, so the default (UMH) finish stays byte-identical
 * (the UMH grid already covers the diagonals). */
    static const int sqx[4] = { 4, 4, -4, -4 };
    static const int sqy[4] = { 4, -4, 4, -4 };
    int sq_refine = y264_me_hex_features(s_met.subme, s_met.method);
    improved = !et_hit && !esa; iters = 0;
    /* Dedup vs the previous iteration's ring: with the square on, every 4-grid
 * position within Chebyshev 4 of the previous centre was evaluated there
 * (or inherited evaluated by induction); diamond-only, the axis neighbours
 * + centre were. Evaluated positions have cost >= bcost (running min,
 * strict-< acceptance), so skipping the exact re-probe changes nothing.
 * ymax-skipped positions are skipped again by the same guard first. */
    int pfx = 0, pfy = 0, have_prev = 0;
    ptrdiff_t foff[8];            /* the square's points as pointer offsets */
    {
        static const int8_t ox[8] = { 1, -1, 0, 0, 1, 1, -1, -1 };
        static const int8_t oy[8] = { 0, 0, 1, -1, 1, -1, 1, -1 };
        for (int i = 0; i < 8; i++) foff[i] = (ptrdiff_t)oy[i] * mc.rs + ox[i];
    }
#define FIN_PROBED(mx, my) (have_prev && (sq_refine \
        ? (abs((mx) - pfx) <= 4 && abs((my) - pfy) <= 4) \
        : (abs((mx) - pfx) + abs((my) - pfy) <= 4)))
    while (improved && iters++ < (agree ? 1 : 8)) {
        improved = 0;
        int cx = bmx, cy = bmy;
        /* the axis points then, with the square on, the corners, scored as
         * one batch and compared in that order: both sets are taken around
         * the same centre and deduplicated against the same previous one,
         * so this is the two-pass loop's sequence of comparisons */
        /* the in-window square without per-candidate bookkeeping (see the
         * hex loop): the points not within one step of the previous centre,
         * in the same axis-then-corner order, read at fixed offsets */
        if (sq_refine && hexfast && ring_in_window(&mc, cx, cy, 4) &&
            cy + 4 <= ymax && cy - 4 >= ymin && cx - 4 >= xmin && cx + 4 <= xmax &&
            (unsigned)(cx - mc.pmvx - 4 + (MVBITS_N - 1)) <= 2u * (MVBITS_N - 1) - 8 &&
            (unsigned)(cy - mc.pmvy - 4 + (MVBITS_N - 1)) <= 2u * (MVBITS_N - 1) - 8) {
            static const int8_t fqx[8] = { 4, -4, 0, 0, 4, 4, -4, -4 };
            static const int8_t fqy[8] = { 0, 0, 4, -4, 4, -4, 4, -4 };
            static const int8_t fqn[9][9] = {
                { 5, 0, 2, 4, 5, 6 }, { 3, 2, 4, 6 }, { 5, 1, 2, 4, 6, 7 },
                { 3, 0, 4, 5 }, { 8, 0, 1, 2, 3, 4, 5, 6, 7 }, { 3, 1, 6, 7 },
                { 5, 0, 3, 4, 5, 7 }, { 3, 3, 5, 7 }, { 5, 1, 3, 5, 6, 7 },
            };
            int pi = have_prev ? ((pfy > cy) - (pfy < cy) + 1) * 3 + (pfx > cx) - (pfx < cx) + 1 : 4;
            const int8_t *nl = fqn[pi];
            int n = nl[0];
            const pixel *cp = mc.ref + (mc.by + (cy >> 2)) * mc.rs + mc.bx + (cx >> 2);
            const pixel *r[8];
            for (int t = 0; t < n; t++) r[t] = cp + foff[nl[1 + t]];
            int sc[8], t = 0;
            NLED(probe_int, n);
            for (; t + 4 <= n; t += 4)
                mc.sadquad_fn(mc.src, mc.ss, r[t], r[t + 1], r[t + 2], r[t + 3], mc.rs, sc + t);
            if (n - t == 3) mc.sadtrio_fn(mc.src, mc.ss, r[t], r[t + 1], r[t + 2], mc.rs, sc + t);
            else if (n - t == 2) mc.sadpair_fn(mc.src, mc.ss, r[t], r[t + 1], mc.rs, sc + t);
            else if (n - t == 1) sc[t] = mc.sad_fn(mc.src, mc.ss, r[t], mc.rs);
            if (etst) etp += n;
            const uint16_t *tx = mc.cmv + (cx - mc.pmvx), *ty = mc.cmv + (cy - mc.pmvy);
            for (t = 0; t < n; t++) {
                int k = nl[1 + t];
                int c = sc[t] + tx[fqx[k]] + ty[fqy[k]];
                if (c < bcost) { bcost = c; bmx = cx + fqx[k]; bmy = cy + fqy[k]; improved = 1; }
            }
            pfx = cx; pfy = cy; have_prev = 1;
            continue;
        }
        int mv[8][2], cost[8], nc = 0;
        for (int i = 0; i < 4; i++) {
            int mx = cx + dx[i], my = cy + dy[i];
            if (MV_OUT(mx, my)) continue;
            if (FIN_PROBED(mx, my)) continue;
            mv[nc][0] = mx; mv[nc][1] = my; nc++;
        }
        if (sq_refine)
            for (int i = 0; i < 4; i++) {
                int mx = cx + sqx[i], my = cy + sqy[i];
                if (MV_OUT(mx, my)) continue;
                if (FIN_PROBED(mx, my)) continue;
                mv[nc][0] = mx; mv[nc][1] = my; nc++;
            }
        probe_int_list(&mc, nc, (const int (*)[2])mv, cost,
                       ring_in_window(&mc, cx, cy, 4));
        if (etst) etp += nc;
        for (int i = 0; i < nc; i++)
            if (cost[i] < bcost) {
                bcost = cost[i]; bmx = mv[i][0]; bmy = mv[i][1]; improved = 1;
            }
        pfx = cx; pfy = cy; have_prev = 1;
    }
#undef FIN_PROBED

    /* Early-out accounting: bucket this search by how good its best SEED was,
 * per pixel, and record what the integer stages after it bought. */
    if (etst) {
        int area = w * h;
        /* per pixel on the 8-bit scale, the one K is set on */
        int b = area ? (int)((long)et_seed / ((long)area << (Y264_BIT_DEPTH - 8))) : ETB - 1;
        if (b < 0) b = 0;
        if (b >= ETB) b = ETB - 1;
        int d = (abs(bmx - et_sx) + abs(bmy - et_sy)) >> 2;   /* qpel -> integer */
        g_et.n[b]++;
        g_et.probes[b] += etp;
        g_et.gain[b] += (double)(et_seed - bcost);
        if (bmx != et_sx || bmy != et_sy) g_et.moved[b]++;
        g_et.dist[b] += d;
        if (d > 2) g_et.far[b]++;
    }

    /* Half-pel then quarter-pel refinement around the integer best. The subpel
 * stage scores in SATD (probe_sub); re-evaluate the integer optimum in
 * SATD first so candidates compare on the same metric.
 *
 * Pattern is selectable (--subpel) for the speed/quality trade:
 * 0 = 8-neighbour square iterated to convergence (default, max quality);
 * 1 = 4-point diamond iterated to convergence (half the probes/iter, still
 * follows a moving minimum -- the diagonal is reached over two axis
 * steps unless the surface has a strict diagonal valley);
 * 2 = 4-point diamond capped at 2 iterations/level.
 * The 8-neighbour corners rarely beat the axis neighbours, so the diamond is
 * a near-neutral efficiency win; the cap is the speed trade. */
qpel_only:
    IP_BEG(IP_SUBPEL);
    int sp = subpel_mode();
    if (sp == 0 && !hpel_sad()) {
        /* Default max-quality path (verbatim original): 8-neighbour square,
 * iterated to convergence, SATD at both levels. Byte-identical. */
        bcost = probe_sub(&mc, bmx, bmy);
        for (int step = 2; step >= 1; step--) {
            int moved = 1, sit = 0;
            /* Per-level square dedup, same proof as the integer finish: every
 * step-grid position within Chebyshev `step` of the previous
 * centre was evaluated last iteration (or inherited evaluated),
 * and evaluated costs are >= bcost -- exact re-probe removal. */
            int psx2 = 0, psy2 = 0, havep = 0;
            while (moved && sit++ < 8) {
                moved = 0;
                int cbx = bmx, cby = bmy;
                for (int j = -1; j <= 1; j++)
                    for (int i = -1; i <= 1; i++) {
                        if (!i && !j) continue;
                        int mx = cbx + i * step, my = cby + j * step;
                        if (MV_OUT(mx, my)) continue;
                        if (havep && abs(mx - psx2) <= step && abs(my - psy2) <= step)
                            continue;
                        int c = probe_sub(&mc, mx, my);
                        if (c < bcost) { bcost = c; bmx = mx; bmy = my; moved = 1; }
                    }
                psx2 = cbx; psy2 = cby; havep = 1;
            }
        }
    } else {
        /* Variants: hpel in SAD (the medium tier), 4-point diamond
 * (--subpel 1) or capped diamond (2). Each level re-scores the best
 * in its own metric before comparing. */
        int maxit = sp == 2 ? 2 : 8;
        int hp_metric = hpel_sad() ? 0 : 1;
        static const int diaX[4] = { 1, -1, 0, 0 };
        static const int diaY[4] = { 0, 0, 1, -1 };
        const int int_bmx = bmx, int_bmy = bmy;
        /* Y264_SUB_FAR: a partition whose integer winner sits far from the
         * macroblock's 16x16 winner is unlikely to win the partition choice
         * on its sub-pel detail */
        const int far = eff_on && sub_far() && (w < 16 || h < 16) && s_met.ref16_valid
                     && abs(bmx - s_met.ref16x) + abs(bmy - s_met.ref16y) > sub_far();
        /* where a whole diamond reads the planes and the rate table directly */
        const int dfast = sp != 0 && hp_metric == 0 && mc.cmv && mc.satd_avg && mc.satd_fn &&
                          mc.sadquad_fn && mc.sadtrio_fn;
        const int dx0 = mc.sxlo > xmin ? mc.sxlo : xmin, dx1 = mc.sxhi < xmaxf ? mc.sxhi : xmaxf;
        const int dy0 = mc.sylo > ymin ? mc.sylo : ymin, dy1 = mc.syhi < ymax ? mc.syhi : ymax;
        for (int step = s_met.qpo ? 1 : 2; step >= 1; step--) {
            int metric = step == 2 ? hp_metric : 1;   /* qpel always SATD */
            if (step == 1 && !s_met.qpo && (s_met.noqpel || far ||
                              (pw >= qpsq_minw() && qpel_skipq() && bmx == int_bmx && bmy == int_bmy &&
                               (long)bcost <= ((long)qpel_skipq() * lambda * w * h >> 8)))) {
                /* quarter-pel skipped: the returned cost must still be the
                 * SATD-domain cost of the vector, as the level would leave it */
                bcost = probe_sub_m(&mc, bmx, bmy, 1);
                break;
            }
            /* entering a SAD-scored half-pel level from the integer stage,
             * bcost already is the integer best's SAD plus its mv cost:
             * the integer probe reads the same plane with the same kernel */
            if (metric || step != 2)
                bcost = probe_sub_m(&mc, bmx, bmy, metric);
            /* The half-pel threshold: entering the qpel
 * level, bcost is the hpel-best re-scored in SATD -- exactly what
 * the threshold gates on. Skip qpel for candidates already 8/7 worse than the
 * MB's best hpel; otherwise lower the bar. The returned bcost stays
 * SATD-comparable either way (the re-score above already ran). */
            if (step == 1 && hpel_thresh_on()) {
                int *ht = &s_met.hpel_thresh[s_met.me_list];
                if ((((long)bcost * 7) >> 3) > *ht) break;
                if (bcost < *ht) *ht = bcost;
            }
            int moved = 1, sit = 0;
            /* Per-level dedup vs the previous centre's ring (square: Chebyshev
 * <= step; diamond: L1 <= step on the step grid == the axis
 * neighbours + centre). Same exact-re-probe proof as the integer
 * loops; metric is constant within a level, so evaluated costs
 * stay comparable and >= bcost. */
            int pdx = 0, pdy = 0, havep = 0;
            while (moved && sit++ < maxit) {
                moved = 0;
                int cbx = bmx, cby = bmy;
                if (dfast && cbx - step >= dx0 && cbx + step <= dx1 &&
                    cby - step >= dy0 && cby + step <= dy1 &&
                    abs(cbx - mc.pmvx) < MVBITS_N - 2 && abs(cby - mc.pmvy) < MVBITS_N - 2) {
                    /* the point the last step came from */
                    int from = !havep ? -1 : pdx != cbx ? pdx < cbx : 2 + (pdy < cby);
                    const uint16_t *tx = mc.cmv + (cbx - mc.pmvx), *ty = mc.cmv + (cby - mc.pmvy);
                    const pixel *p1[4];
                    int sc[4], id[4], n = 0;
                    for (int k = 0; k < 4; k++) {
                        if (k == from) continue;
                        int mx = cbx + diaX[k] * step, my = cby + diaY[k] * step;
                        int fx = mx & 3, fy = my & 3, qi = fy * 4 + fx;
                        ptrdiff_t o = (ptrdiff_t)(by + (my >> 2)) * rs + bx + (mx >> 2);
                        p1[n] = mc.hp[y264_qpel_plane_a[qi]] + o + (fy == 3 ? rs : 0);
                        if ((fx | fy) & 1)
                            sc[n] = mc.satd_avg(src, ss, p1[n],
                                                mc.hp[y264_qpel_plane_b[qi]] + o + (fx == 3), rs);
                        else if (metric)
                            sc[n] = mc.satd_fn(src, ss, p1[n], rs);
                        id[n++] = k;
                    }
                    NLED(probe_sub, n);
                    if (!metric) {
                        if (n == 4) mc.sadquad_fn(src, ss, p1[0], p1[1], p1[2], p1[3], rs, sc);
                        else        mc.sadtrio_fn(src, ss, p1[0], p1[1], p1[2], rs, sc);
                    }
                    for (int t = 0; t < n; t++) {
                        int ox = diaX[id[t]] * step, oy = diaY[id[t]] * step;
                        int c = sc[t] + tx[ox] + ty[oy];
                        if (c < bcost) { bcost = c; bmx = cbx + ox; bmy = cby + oy; moved = 1; }
                    }
                    pdx = cbx; pdy = cby; havep = 1;
                    continue;
                }
                /* Gather the pattern's candidates, score them all (batched
 * x4 on the SAD-scored half-pel level when every candidate is
 * a pure plane read), then run the ordered comparisons --
 * decisions identical to the one-by-one loop. */
                int mvs[8][2], costs[8], nc = 0;
                if (sp == 0) {
                    for (int j = -1; j <= 1; j++)
                        for (int i = -1; i <= 1; i++) {
                            if (!i && !j) continue;
                            int mx = cbx + i * step, my = cby + j * step;
                            if (MV_OUT(mx, my)) continue;
                            if (havep && abs(mx - pdx) <= step && abs(my - pdy) <= step)
                                continue;
                            mvs[nc][0] = mx; mvs[nc][1] = my; nc++;
                        }
                } else {
                    for (int k = 0; k < 4; k++) {
                        int mx = cbx + diaX[k] * step, my = cby + diaY[k] * step;
                        if (MV_OUT(mx, my)) continue;
                        if (havep && abs(mx - pdx) + abs(my - pdy) <= step)
                            continue;
                        mvs[nc][0] = mx; mvs[nc][1] = my; nc++;
                    }
                }
                if (metric != 0 ||
                    !probe_hpel_x4(&mc, nc, (const int (*)[2])mvs, costs))
                    for (int k = 0; k < nc; k++)
                        costs[k] = probe_sub_m(&mc, mvs[k][0], mvs[k][1], metric);
                for (int k = 0; k < nc; k++)
                    if (costs[k] < bcost) {
                        bcost = costs[k]; bmx = mvs[k][0]; bmy = mvs[k][1]; moved = 1;
                    }
                pdx = cbx; pdy = cby; havep = 1;
            }
        }
    }

    IP_END();
    *out_mvx = bmx;
    *out_mvy = bmy;
    /* Both subpel forms finish on the quarter-pel level, which re-scores its
     * centre in SATD and accepts only SATD-scored probes, so bcost is the
     * SATD of the returned vector's prediction plus its mv cost. */
    if (out_satd) *out_satd = bcost - mv_cost_ctx(&mc, bmx, bmy);
    return bcost;
}

static void me_et_stats_dump(void)
{
    long tn = 0, tp = 0;
    for (int b = 0; b < ETB; b++) { tn += g_et.n[b]; tp += g_et.probes[b]; }
    if (!tn) return;
    fprintf(stderr, "\n=== Y264_ME_ETSTAT: integer-search work after the seeds ===\n");
    fprintf(stderr, "searches=%ld  post-seed integer probes=%ld (%.1f/search)\n",
            tn, tp, (double)tp / tn);
    fprintf(stderr, "  READ THE MV COLUMNS, NOT THE GAIN. The R5 note at the hex loop\n"
                    "  records that integer-SATD-gain volume does not predict BD.\n");
    fprintf(stderr, "seed cost/px | searches   cum%%  | probes  cum%% of all | moved  mean-px  >2px\n");
    long cn = 0, cp = 0;
    for (int b = 0; b < ETB; b++) {
        if (!g_et.n[b]) continue;
        cn += g_et.n[b]; cp += g_et.probes[b];
        fprintf(stderr, "%5d-%-5d  | %8ld %5.1f%% | %7ld %6.1f%%      | %4.1f%% %7.2f %5.1f%%\n",
                b, b + 1, g_et.n[b], 100.0 * cn / tn,
                g_et.probes[b], tp ? 100.0 * cp / tp : 0.0,
                100.0 * g_et.moved[b] / g_et.n[b],
                (double)g_et.dist[b] / g_et.n[b],
                100.0 * g_et.far[b] / g_et.n[b]);
    }
    fprintf(stderr, "=== end ME early-out stats ===\n\n");
}

void y264_me_stats_dump(void)
{
    me_et_stats_dump();
}

/* Resolve every env-gated lazy static in the motion search ONCE, on the calling
 * (main) thread, before any worker runs -- same contract as
 * y264_mb_warm_statics, which calls this. Afterwards the search threads only
 * READ them, so there is no first-use race across GOP workers / the wavefront. */
void y264_me_warm_statics(void)
{
    pthread_once(&s_mvbits_once, mvbits_init);
    (void)me_et_stat_on();
    (void)qpel_skipq(); (void)me_minw(); (void)me_hq(); (void)me_agree(); (void)sub_far(); (void)qpsq_minw();

    (void)hex_oracle(); (void)umh_range();
    (void)diag_nohpel();
}
