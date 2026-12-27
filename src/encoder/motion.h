/*
 * motion.h - motion estimation
 * Copyright (c) 2026, the yah264 authors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef YAH264_ME_H
#define YAH264_ME_H

#include <stdint.h>
#include <string.h>
#include "../common/bitdepth.h"

/* Search for the best quarter-pel motion vector for a `w`x`h` luma block at
 * source position (bx,by), against reference plane `ref` (pw x ph). `pmvx/pmvy`
 * is the predicted MV, used as a search start and to bias the cost toward
 * cheap-to-code vectors. `seeds` is `nseeds` extra {x,y} quarter-pel candidates
 * (e.g. spatial-neighbour MVs) probed as additional search starts; pass NULL/0
 * for none. Writes the winning MV to the mvx and mvy outputs and returns its
 * SAD-based cost. */
int y264_me_search(const pixel *src, int sstride,
                   const pixel *ref, int rstride, int pw, int ph,
                   int bx, int by, int w, int h,
                   int pmvx, int pmvy, int lambda,
                   const int *seeds, int nseeds,
                   int *mvx, int *mvy);

/* y264_me_search, also handing back the SATD of the returned vector's
 * prediction (the search's final score without its mv cost): the same value
 * a caller would get from building that prediction and taking its SATD. */
int y264_me_search_satd(const pixel *src, int sstride,
                        const pixel *ref, int rstride, int pw, int ph,
                        int bx, int by, int w, int h,
                        int pmvx, int pmvy, int lambda,
                        const int *seeds, int nseeds,
                        int *mvx, int *mvy, int *satd);

/* Census-only pure full-pel SAD of a `w`x`h` block at qpel MV (mvx,mvy) against
 * `ref`, edge-clamped exactly as the search's own integer probe. No mv-rate
 * term. For the Y264_MEREUSE_TRACE instrument (mbcode.c); output-neutral. */
long y264_me_fpel_sad(const pixel *src, int ss, const pixel *ref, int rs,
                      int pw, int ph, int bx, int by, int w, int h,
                      int mvx, int mvy);

/* The encoder's search settings, for this thread: subme, the --me method
 * (YAH264_ME_*) and the subpel pattern (-1 = auto). */
void y264_me_set_effort(int subme, int method, int subpel);

/* Whether the hex-parity compensation features (rich MV seeds, behaviour-matched
 * lowres MV field, terminal square refine, round-to-nearest fpel align) are
 * active for the current method/subme/env. Single source of truth shared by the
 * search (motion.c), the seed assembly (mbcode.c) and the lowres field
 * (encoder.c) so they switch together. */
int y264_me_hex_features(int subme, int method);

/* Reset the half-pel qpel-skip threshold. Call once at the start of
 * each MB's inter analysis (the threshold accumulates the best candidate cost
 * across that MB's partition x ref searches). TLS; deterministic under the
 * wavefront. */
void y264_me_reset_hpel_thresh(void);
void y264_me_set_ref16(int valid, int mvx, int mvy);
void y264_me_set_noqpel(int on);
void y264_me_set_qpel_only(int on, int mvx, int mvy);
int y264_me_b_refq(int pw);  /* B reference loop to half-pel, under the Y264_ME_MINW gate */
void y264_me_set_isb(int b);   /* oracle attribution: current MB is in a B frame */
void y264_me_set_stq(int q);      /* single-thread quality: the integer early-out disengages */
void y264_me_set_list(int l);  /* reference list of the next search (the half-pel threshold is per list) */

/* Staircase list-1 vertical MV cap, in quarter-pel, RELATIVE to
 * the searched block's macroblock: a B row r clamped to this can only read
 * anchor luma rows <= 16(r+LAG) - 5 (block bottom 16 + max MV + 6-tap margin
 * 3), which the row gate guarantees are consumable (final rows >= 16(r+LAG)+13
 * when it releases).
 *
 * Y264_STAIR_LAG below is the FLOOR, not the value in force: stair_lag_for
 * (encoder.c) sets the runtime value at open from frame height and pool width,
 * the standard device for bounding an inter-thread MV range. stair_lag_field raises
 * it for a mini-GOP that moves far, flush_buffered_p when nothing is in flight. Each
 * picture in flight keeps its own copy (frame_work.lag, stair_burst.lag,
 * stair_gate.lag); cur_lag only feeds it at launch. It is never allowed below
 * this floor. The soundness argument for ANY lag >= this floor is a closed
 * form, not a re-measurement: the row-gate's producer-side publish bound
 * (16(r+LAG)+13 luma / +10 hpel / 8(r+LAG)+6 chroma, stair_trail_rows) and
 * this macro's reader-side touch bound both scale by exactly 16 per unit of
 * LAG, so the slack between them (19/16/10 rows) is a LAG-independent
 * constant -- raising the runtime value can never erode it. Lowering the
 * FLOOR itself is the thing that needs new arithmetic, which is exactly what
 * this constant still guards.
 *
 * The #ifndef is a HEADROOM PROBE hook only (-DY264_STAIR_LAG=k in a scratch
 * build dir): the margin above leaves 2 rows of rec / 1 of hpel slack at LAG 4,
 * so any k < 4 reads unwritten rows and its OUTPUT IS UNSOUND. It exists to
 * price a shorter chain, which measured 1.01x on CIF. Never ship k != 4 without
 * re-deriving the margin arithmetic (that includes never lowering the runtime
 * floor below it). */
#ifndef Y264_STAIR_LAG
#define Y264_STAIR_LAG      4
#endif
#define STAIR_MARGIN_PX     24  /* px of the lag a vector can't use: block height, filter taps, slack */
#define Y264_STAIR_MVY_MAX  (4 * (16 * Y264_STAIR_LAG - STAIR_MARGIN_PX))   /* +40 px, qpel;
 * the FLOOR value */

/* Set/clear the vertical qpel MV cap for the NEXT y264_me_search calls on this
 * thread (INT_MAX = uncapped, the default; capped probes are skipped, capped
 * starts clamped). Thread-local, like the other per-search state. */
void y264_me_set_ymax(int ymax_qpel);
/* Level MV limits in qpel (|mv| < lim), 0 = none; set per worker with the hpel planes. */
void y264_me_set_mvlim(int xlim_qpel, int ylim_qpel);
/* Set/clear the largest horizontal qpel MV the NEXT y264_me_search calls on
 * this thread may return: xmax for a whole-pel vector, xmaxf for a fractional
 * one, whose interpolation reads further (INT_MAX, INT_MAX = uncapped, the
 * default). --intra-refresh sets them per block and reference so a refreshed
 * macroblock never reads, through its vector or the interpolation around it,
 * the area the sweep has not reached. They may be negative, and the zero
 * start moves left of xmax then. xmax is a multiple of 4, like the vertical
 * cap. */
void y264_me_set_xmax(int xmax_qpel, int xmaxf_qpel);

/* SATD of src against the plain average of two 16x16 predictions, read off the
 * half-pel planes; -1 when a vector isn't on one. */
int y264_me_satd_bi(const pixel *src, int ss, const pixel *ref0, const pixel *ref1, int rs,
                    int pw, int ph, int bx, int by, const int mv0[2], const int mv1[2]);

/* Dump the ME early-out statistics (Y264_ME_ETSTAT) to stderr; no-op when
 * unset. Call once at encoder close, on the main thread. */
void y264_me_stats_dump(void);

/* One reference's precomputed half-pel planes (see y264_mc_build_hpel). `ref` is
 * the integer reference plane pointer ME is called with; h/v/c share its stride
 * and interior origin. */
typedef struct {
    const pixel *ref;
    const pixel *h, *v, *c;
} y264_hpel_ref_t;

/* Register the half-pel planes for the references ME will search this slice.
 * Thread-local: call once per slice (on the encoding thread) before the ME
 * calls. When a search's reference matches a registered entry (and the block is
 * in bounds), sub-pel probes read the planes instead of interpolating. Pass n=0
 * to disable (ME falls back to on-the-fly interpolation, bit-identical). */
void y264_me_set_hpel(const y264_hpel_ref_t *refs, int n, int stride);

/* Resolve the motion search's env-gated lazy statics on the calling thread (see
 * y264_mb_warm_statics). Idempotent. */
void y264_me_warm_statics(void);

/* Build the premultiplied MV-cost table for one ME lambda (idempotent,
 * CAS-published, safe from any thread). y264_mb_warm_statics primes every value
 * lambda_me can produce; an unprimed lambda keeps the exact multiply path. */
void y264_me_prime_lambda(int lambda);

/* Plane-read luma MC, byte-identical to y264_mc_luma, reading the registered
 * half-pel planes (y264_me_set_hpel) when in bounds and interpolating otherwise.
 * Used by the inter-prediction RD candidates and by the P_Skip candidate, so
 * neither re-runs the 6-tap filter. `_s` takes the destination stride; the plain
 * form is the stride-16 pred block the RD candidates use. */
void y264_me_mc_luma_s(pixel *dst, int dstride, const pixel *ref, int rs,
                       int pw, int ph, int bx, int by, int mvx, int mvy,
                       int w, int h);
void y264_me_mc_luma(pixel *pred, const pixel *ref, int rs, int pw, int ph,
                     int bx, int by, int mvx, int mvy, int w, int h);

/* 1 + the index of the first smallest cost under `best`, or 0. No branch reads
 * a cost. n <= 15 */
static inline int first_below(const int *cost, int n, int best)
{
    int64_t m = (int64_t)best * 16;
    for (int i = 0; i < n; i++) {
        int64_t k = (int64_t)cost[i] * 16 + i + 1;
        m = k < m ? k : m;
    }
    return (int)(m & 15);
}

/* The 8x8 block of one on-the-fly phase at integer position (x,y), into a
 * stride-8 scratch block: the same bilinear the plane builder writes. The
 * builder's edge replication never enters -- every caller keeps the vector
 * inside [0, lw-8] x [0, lh-8] in quarter-pel, so a fractional read stops one
 * column and one row short of the last. */
static inline void lr_qp_block8(pixel *restrict out, const pixel *restrict ref, int rs,
                                int x, int y, int fx, int fy)
{
    /* the row is widened into a small array first: read straight off the
     * source the compiler kept the eight taps scalar */
#if Y264_BIT_DEPTH > 8
    typedef uint32_t qacc_t;
#else
    typedef uint16_t qacc_t;                  /* 16 * 255 + 8 fits */
#endif
    qacc_t w00 = (qacc_t)((4 - fx) * (4 - fy)), w10 = (qacc_t)(fx * (4 - fy));
    qacc_t w01 = (qacc_t)((4 - fx) * fy),       w11 = (qacc_t)(fx * fy);
    const pixel *r0 = ref + y * rs + x;
    /* a whole-pel axis may end at the plane's edge: don't read past it */
    int right = fx != 0, below = fy ? rs : 0;
#if Y264_BIT_DEPTH == 8 && (defined(__clang__) || __GNUC__ >= 9)   /* gcc 8 has no __builtin_convertvector */
    /* 8-bit input in explicit 16-bit lanes: the sum is at most 16 * 255 + 8,
 * so the arithmetic is exact, and the plain loop below was widened to 32-bit
 * lanes by the vectoriser (twice the multiplies for the same bytes). */
    {
        typedef uint8_t  u8x8  __attribute__((vector_size(8)));
        typedef uint16_t u16x8 __attribute__((vector_size(16)));
        for (int r = 0; r < 8; r++, r0 += rs, out += 8) {
            const pixel *r1 = r0 + below;
            u8x8 a0, a1, b0, b1;
            memcpy(&a0, r0, 8); memcpy(&a1, r0 + right, 8);
            memcpy(&b0, r1, 8); memcpy(&b1, r1 + right, 8);
            u16x8 t = w00 * __builtin_convertvector(a0, u16x8)
                    + w10 * __builtin_convertvector(a1, u16x8)
                    + w01 * __builtin_convertvector(b0, u16x8)
                    + w11 * __builtin_convertvector(b1, u16x8) + 8;
            u8x8 o = __builtin_convertvector(t >> 4, u8x8);
            memcpy(out, &o, 8);
        }
        return;
    }
#endif
    for (int r = 0; r < 8; r++, r0 += rs, out += 8) {
        const pixel *r1 = r0 + below;
        qacc_t a[9], b[9];
        for (int c = 0; c < 8; c++) { a[c] = r0[c]; b[c] = r1[c]; }
        a[8] = r0[7 + right]; b[8] = r1[7 + right];
        /* Truncating the sum to qacc_t BEFORE the shift is what lets the
 * vectoriser keep 8-bit input in 16-bit lanes (the sum is at most
 * 16 * 255 + 8, so the truncation is exact); with the shift applied to the
 * promoted int it widened every product to 32 bits. */
        for (int c = 0; c < 8; c++) {
            qacc_t t = (qacc_t)(w00 * a[c] + w10 * a[c + 1]
                              + w01 * b[c] + w11 * b[c + 1] + 8);
            out[c] = (pixel)(t >> 4);
        }
    }
}

#endif /* YAH264_ME_H */
