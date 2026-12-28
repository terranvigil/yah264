/*
 * interp.c - motion compensation interpolation (ITU-T H.264 8.4.2.2)
 * Copyright (c) 2026, the yah264 authors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "../common/iprof.h"
#include "interp.h"
#include "arch.h"
#include "../common/ledger.h"
#include "../common/cpu.h"
#include <stddef.h>
#include <string.h>
#include <stdlib.h>

static inline int clampi(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline int clip1(int v)
{
    return v < 0 ? 0 : (v > PIXEL_MAX ? PIXEL_MAX : v);
}

/* Clamped reference-sample access (edge replication for out-of-bounds MVs).
 * RN is the unclamped form, valid only inside the plane's replicated border. */
#define RC(x, y) ref[clampi((y), 0, ph - 1) * rstride + clampi((x), 0, pw - 1)]
#define RN(x, y) ref[(ptrdiff_t)(y) * rstride + (x)]   /* y can sit above the plane, in the border */
#define R(x, y)  (nc ? RN(x, y) : RC(x, y))

/* 6-tap kernel (1,-5,20,20,-5,1) applied to six consecutive samples. */
static inline int tap6(int a, int b, int c, int d, int e, int f)
{
    return a - 5 * b + 20 * c + 20 * d - 5 * e + f;
}

/* Block-separable quarter-pel interpolation. The half-pel planes each cover the
 * output block plus a one-sample right/bottom margin (for the quarter positions
 * that average a sample one column/row away), and are computed once per call
 * rather than per output pixel. Maximum block is 16x16, so planes are 17x17.
 * This matches the per-sample process in H.264 8.4.2.2.1 exactly. */
#define MB 18

/* Portable reference implementation; also the checkasm baseline for the SIMD
 * kernels. Callers use y264_mc_luma, which dispatches to the best kernel the
 * detected CPU supports and falls back here at frame edges / other sizes.
 *
 * `nc` = the whole 6-tap window is inside the reference's replicated border, so
 * the per-sample coordinate clamp is a no-op and is compiled out -- the same
 * in-bounds argument the NEON kernels are gated on, and the clamp is what stops
 * the compiler vectorizing the interpolation loops on the C board. Only the
 * dispatcher sets it; y264_mc_luma_c stays the fully-clamped reference. */
static void mc_luma_body(pixel *dst, int dstride,
                         const pixel *ref, int rstride, int pw, int ph,
                         int bx, int by, int mvx, int mvy, int w, int h, int nc)
{
    int ix = bx + (mvx >> 2), iy = by + (mvy >> 2);
    int fx = mvx & 3, fy = mvy & 3;

    if (fx == 0 && fy == 0) {
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
                dst[y * dstride + x] = (pixel)R(ix + x, iy + y);
        return;
    }

    int mw = w + 1, mh = h + 1;                 /* plane extent incl. margin */
    int G[MB][MB], H[MB][MB], V[MB][MB], J[MB][MB];

    int needH = (fx != 0);
    int needV = (fy != 0);
    int needJ = (fx == 2 && fy != 0) || (fy == 2 && fx != 0);
    int needG = ((fx & 1) && fy == 0) || (fx == 0 && (fy & 1));

    if (needG)
        for (int y = 0; y < mh; y++)
            for (int x = 0; x < mw; x++)
                G[y][x] = R(ix + x, iy + y);

    if (needH)
        for (int y = 0; y < mh; y++)
            for (int x = 0; x < mw; x++)
                H[y][x] = clip1((tap6(R(ix+x-2, iy+y), R(ix+x-1, iy+y),
                                      R(ix+x, iy+y), R(ix+x+1, iy+y),
                                      R(ix+x+2, iy+y), R(ix+x+3, iy+y)) + 16) >> 5);

    if (needV)
        for (int y = 0; y < mh; y++)
            for (int x = 0; x < mw; x++)
                V[y][x] = clip1((tap6(R(ix+x, iy+y-2), R(ix+x, iy+y-1),
                                      R(ix+x, iy+y), R(ix+x, iy+y+1),
                                      R(ix+x, iy+y+2), R(ix+x, iy+y+3)) + 16) >> 5);

    if (needJ) {
        /* Horizontal 6-tap intermediates (unclipped), rows iy-2..iy+h+3. */
        int cc[MB + 5][MB];
        for (int y = -2; y < mh + 3; y++)
            for (int x = 0; x < mw; x++)
                cc[y + 2][x] = tap6(R(ix+x-2, iy+y), R(ix+x-1, iy+y),
                                    R(ix+x, iy+y), R(ix+x+1, iy+y),
                                    R(ix+x+2, iy+y), R(ix+x+3, iy+y));
        for (int y = 0; y < mh; y++)
            for (int x = 0; x < mw; x++)
                J[y][x] = clip1((tap6(cc[y][x], cc[y+1][x], cc[y+2][x],
                                      cc[y+3][x], cc[y+4][x], cc[y+5][x]) + 512) >> 10);
    }

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int v;
            switch (fy * 4 + fx) {
            case 0*4+1: v = (G[y][x] + H[y][x] + 1) >> 1; break;         /* a */
            case 0*4+2: v = H[y][x]; break;                             /* b */
            case 0*4+3: v = (G[y][x+1] + H[y][x] + 1) >> 1; break;       /* c */
            case 1*4+0: v = (G[y][x] + V[y][x] + 1) >> 1; break;         /* d */
            case 2*4+0: v = V[y][x]; break;                             /* h */
            case 3*4+0: v = (G[y+1][x] + V[y][x] + 1) >> 1; break;       /* n */
            case 1*4+1: v = (H[y][x] + V[y][x] + 1) >> 1; break;         /* e */
            case 1*4+2: v = (H[y][x] + J[y][x] + 1) >> 1; break;         /* f */
            case 1*4+3: v = (H[y][x] + V[y][x+1] + 1) >> 1; break;       /* g */
            case 2*4+1: v = (V[y][x] + J[y][x] + 1) >> 1; break;         /* i */
            case 2*4+2: v = J[y][x]; break;                             /* j */
            case 2*4+3: v = (J[y][x] + V[y][x+1] + 1) >> 1; break;       /* k */
            case 3*4+1: v = (V[y][x] + H[y+1][x] + 1) >> 1; break;       /* p */
            case 3*4+2: v = (J[y][x] + H[y+1][x] + 1) >> 1; break;       /* q */
            case 3*4+3: v = (V[y][x+1] + H[y+1][x] + 1) >> 1; break;     /* r */
            default:    v = R(ix + x, iy + y); break;
            }
            dst[y * dstride + x] = (pixel)v;
        }
    }
}

void y264_mc_luma_c(pixel *dst, int dstride,
                    const pixel *ref, int rstride, int pw, int ph,
                    int bx, int by, int mvx, int mvy, int w, int h)
{
    mc_luma_body(dst, dstride, ref, rstride, pw, ph, bx, by, mvx, mvy, w, h, 0);
}

/* Does the interpolation window of this block fit inside the plane's border?
 * Widest read is columns [ix-2, ix+w+3] and rows [iy-2, iy+h+3] (the +1 margin
 * plane plus the 6-tap reach). */
static inline int mc_luma_inborder(int ix, int iy, int pw, int ph, int w, int h,
                                   int border)
{
    const int B = border;
    return ix - 2 >= -B && iy - 2 >= -B
        && ix + w + 3 <= pw - 1 + B && iy + h + 3 <= ph - 1 + B;
}
#undef MB


#if Y264_HAVE_NEON || Y264_HAVE_NEON10 || Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
/* Clamped source tile, so an out-of-window block can still run the kernel.
 *
 * The kernel path's guard is `ix >= 2 - Y264_LUMA_BORDER`: past that the six-tap
 * would read outside the plane's replicated border and the block fell all the
 * way to the fully-clamped scalar interpolator. On the board's WORST clip that
 * is not a corner case -- bus_cif at its solved CRF takes the scalar path on
 * **55.6% of luma MC calls** (14723 of 26755, every one of them the ix guard),
 * and `y264_mc_luma_c` is 1.33% of that clip's wall while the NEON kernel is
 * 0.06%. park_joy 11.3% and stefan 9.1% are the same shape; foreman and
 * samsung, which have little global motion, are under 1%.
 *
 * The fix is to hand the kernel a window it CAN read: gather the samples the
 * scalar path would have clamped to, once, into a small tile, then filter it
 * normally. Byte-identical by construction -- same clamped samples, same
 * six-tap -- and it turns ~36 clamped reads per output pixel into 2.75.
 *
 * The kernel reads rows iy-2..iy+h+3 and columns ix-2..ix+18, so the tile is
 * (h+6) rows of MCL_TS samples with the block placed at (2,2). MCL_TS is 32
 * so that the kernel's sixteen-sample loads cannot run off the end. */
#define MCL_TS 32
static inline void mcl_fill(pixel *t, pixel v, int n)
{
#if Y264_BIT_DEPTH == 8
    memset(t, v, (size_t)n);
#else
    for (int i = 0; i < n; i++) t[i] = v;
#endif
}
static void mc_luma_tile(pixel *tile, const pixel *ref, int rstride,
                         int pw, int ph, int ix, int iy, int h)
{
    int x0 = ix - 2, rows = h + 6;
    int lft = x0 < 0 ? (-x0 > MCL_TS ? MCL_TS : -x0) : 0;   /* cols clamped to 0 */
    int rgt = pw - x0;                                      /* first col past pw-1 */
    if (rgt < lft) rgt = lft;
    if (rgt > MCL_TS) rgt = MCL_TS;
    for (int j = 0; j < rows; j++) {
        int sy = iy - 2 + j;
        sy = sy < 0 ? 0 : (sy > ph - 1 ? ph - 1 : sy);
        const pixel *row = ref + (size_t)sy * rstride;
        pixel *t = tile + (size_t)j * MCL_TS;
        if (lft)         mcl_fill(t, row[0], lft);
        if (rgt > lft)   memcpy(t + lft, row + x0 + lft, (size_t)(rgt - lft) * sizeof(pixel));
        if (rgt < MCL_TS) mcl_fill(t + rgt, row[pw - 1], MCL_TS - rgt);
    }
}

/* One body per tier, and the body written once.
 *
 * The window tests, the copy-out a narrower block needs and the clamped tile
 * gather are the same argument on every architecture; only the two kernel
 * names change. A macro rather than a pair of function pointers, because this
 * runs once per prediction block -- tens of millions of times per HD frame --
 * and an indirect call the compiler cannot see through is not free at that
 * count. The kernels compute 16-wide or 8-wide rows; a narrower block computes
 * into a temp and copies out, because even at ~2x the arithmetic that beats
 * the clamped scalar path by an order of magnitude. */
#define Y264_MC_LUMA_TIER(K16, K8) do {                                       \
    int ix_ = bx + (mvx >> 2), iy_ = by + (mvy >> 2);                         \
    /* Reference planes carry edge-replicated borders (allocated by the       \
     * encoder per interp.h), so the in-bounds window extends past the frame:     \
     * reading the borders equals the spec's coordinate clamping. */          \
    if (ix_ >= 2 - border && iy_ >= 2 - border && iy_ + h + 4 <= ph + border) {\
        if (w > 8 && ix_ + 19 <= pw + border) {                               \
            if (w == 16) {                                                    \
                K16(dst, dstride, ref, rstride, ix_, iy_,                     \
                    mvx & 3, mvy & 3, h);                                     \
            } else {                                                          \
                pixel tmp_[16 * 16];                                          \
                K16(tmp_, 16, ref, rstride, ix_, iy_, mvx & 3, mvy & 3, h);   \
                for (int y_ = 0; y_ < h; y_++)                                \
                    memcpy(dst + y_ * dstride, tmp_ + y_ * 16,                \
                           (size_t)w * sizeof(pixel));                        \
            }                                                                 \
            return;                                                           \
        }                                                                     \
        if (w <= 8 && ix_ + 14 <= pw + border) {   /* 16B loads from ix-2 */  \
            if (w == 8) {                                                     \
                K8(dst, dstride, ref, rstride, ix_, iy_, mvx & 3, mvy & 3, h);\
            } else {                                                          \
                pixel tmp_[8 * 16];                                           \
                K8(tmp_, 8, ref, rstride, ix_, iy_, mvx & 3, mvy & 3, h);     \
                for (int y_ = 0; y_ < h; y_++)                                \
                    memcpy(dst + y_ * dstride, tmp_ + y_ * 8,                 \
                           (size_t)w * sizeof(pixel));                        \
            }                                                                 \
            return;                                                           \
        }                                                                     \
    }                                                                         \
    /* Outside the window the kernel can read directly: gather the clamped    \
     * samples into a tile and run it on that (see mc_luma_tile). */          \
    {                                                                         \
        pixel tile_[MCL_TS * 22];                                             \
        mc_luma_tile(tile_, ref, rstride, pw, ph, ix_, iy_, h);               \
        if (w == 16) {                                                        \
            K16(dst, dstride, tile_, MCL_TS, 2, 2, mvx & 3, mvy & 3, h);      \
        } else {                                                              \
            pixel tmp_[16 * 16];                                              \
            K16(tmp_, 16, tile_, MCL_TS, 2, 2, mvx & 3, mvy & 3, h);          \
            for (int y_ = 0; y_ < h; y_++)                                    \
                memcpy(dst + y_ * dstride, tmp_ + y_ * 16,                    \
                       (size_t)w * sizeof(pixel));                            \
        }                                                                     \
    }                                                                         \
    return;                                                                   \
} while (0)
#endif

/* Runtime-dispatched luma MC. Auto-selects the best kernel for the detected CPU
 * and falls back to the portable path otherwise. */
/* --- half-pel plane fetch (see interp.h) --- */
void y264_pred_copy_c(pixel *dst, int dstride, const pixel *s, int sstride,
                      int w, int h)
{
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            dst[y * dstride + x] = s[y * sstride + x];
}

void y264_pred_avg2_c(pixel *dst, int dstride, const pixel *s1, const pixel *s2,
                      int sstride, int w, int h)
{
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            dst[y * dstride + x] =
                (pixel)((s1[y * sstride + x] + s2[y * sstride + x] + 1) >> 1);
}

void y264_pred_copy(pixel *dst, int dstride, const pixel *s, int sstride,
                    int w, int h)
{
#if Y264_HAVE_NEON || Y264_HAVE_NEON10
    if (y264_asm_on(Y264_ASM_MC) && (w == 4 || w == 8 || w == 16)) {
        y264_pred_copy_neon(dst, dstride, s, sstride, w, h);
        return;
    }
#endif
#if Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
    if (y264_asm_on(Y264_ASM_MC) && (w == 4 || w == 8 || w == 16)) {
        int tier = y264_cpu_tier();
#if Y264_HAVE_AVX2 || Y264_HAVE_AVX2_10
        if (tier >= Y264_TIER_AVX2) {
            y264_pred_copy_avx2(dst, dstride, s, sstride, w, h);
            return;
        }
#endif
        if (tier >= Y264_TIER_SSE4) {
            y264_pred_copy_sse4(dst, dstride, s, sstride, w, h);
            return;
        }
    }
#endif
    y264_pred_copy_c(dst, dstride, s, sstride, w, h);
}

void y264_pred_avg2(pixel *dst, int dstride, const pixel *s1, const pixel *s2,
                    int sstride, int w, int h)
{
#if Y264_HAVE_NEON || Y264_HAVE_NEON10
    if (y264_asm_on(Y264_ASM_MC) && (w == 4 || w == 8 || w == 16)) {
        y264_pred_avg2_neon(dst, dstride, s1, s2, sstride, w, h);
        return;
    }
#endif
#if Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
    if (y264_asm_on(Y264_ASM_MC) && (w == 4 || w == 8 || w == 16)) {
        int tier = y264_cpu_tier();
#if Y264_HAVE_AVX2 || Y264_HAVE_AVX2_10
        if (tier >= Y264_TIER_AVX2) {
            y264_pred_avg2_avx2(dst, dstride, s1, s2, sstride, w, h);
            return;
        }
#endif
        if (tier >= Y264_TIER_SSE4) {
            y264_pred_avg2_sse4(dst, dstride, s1, s2, sstride, w, h);
            return;
        }
    }
#endif
    y264_pred_avg2_c(dst, dstride, s1, s2, sstride, w, h);
}

const uint8_t y264_qpel_plane_a[16] = { 0,1,1,1, 0,1,1,1, 2,3,3,3, 0,1,1,1 };
const uint8_t y264_qpel_plane_b[16] = { 0,0,0,0, 2,2,3,2, 2,2,3,2, 2,2,3,2 };

/* The linkable form of the inline in interp.h -- same body, one definition. The
 * encoder calls the inline; checkasm needs a symbol. */
void y264_mc_luma_hp(pixel *dst, int dstride,
                     const pixel *G, const pixel *H, const pixel *V,
                     const pixel *C, int rs,
                     int ix, int iy, int fx, int fy, int w, int h)
{
    y264_mc_luma_hp_i(dst, dstride, G, H, V, C, rs, ix, iy, fx, fy, w, h);
}

/* The implicit bi-prediction weights the encoder uses satisfy w0 + w1 == 64
 * with both in [-64, 128]. Inside that domain, at 8 bits, the weighted sum
 * lies in [-16320, 32672] and fits int16, so the row loops below keep 16-bit
 * lanes (twice the lanes of the int form when vectorised); the flat pair is
 * exactly the rounding average. Anything else takes the int form. */
static inline int avg_wt_i16_ok(int w0, int w1)
{
    return w0 + w1 == 64 && w0 >= -64 && w0 <= 128;
}
#if Y264_BIT_DEPTH <= 8
static inline void avg_wt_row(pixel *dst, const pixel *a, const pixel *b, int n,
                              int w0, int w1)
{
    if (w0 == 32 && w1 == 32) {
        for (int i = 0; i < n; i++)
            dst[i] = (pixel)((a[i] + b[i] + 1) >> 1);
        return;
    }
    const int16_t k0 = (int16_t)w0, k1 = (int16_t)w1;
    for (int i = 0; i < n; i++) {
        int16_t v = (int16_t)((int16_t)(a[i] * k0 + b[i] * k1 + 32) >> 6);
        dst[i] = (pixel)(v < 0 ? 0 : (v > 255 ? 255 : v));
    }
}
#endif

void y264_pixel_avg_wt_c(pixel *dst, const pixel *a, const pixel *b, int n,
                         int w0, int w1)
{
#if Y264_BIT_DEPTH <= 8
    if (avg_wt_i16_ok(w0, w1)) { avg_wt_row(dst, a, b, n, w0, w1); return; }
#endif
    for (int i = 0; i < n; i++)
        dst[i] = (pixel)clip1((a[i] * w0 + b[i] * w1 + 32) >> 6);
}

void y264_pixel_avg_wt_2d_c(pixel *dst, int ds, const pixel *a, int as,
                            const pixel *b, int bs, int w, int h, int w0, int w1)
{
#if Y264_BIT_DEPTH <= 8
    if (avg_wt_i16_ok(w0, w1)) {
        for (int y = 0; y < h; y++)
            avg_wt_row(dst + y * ds, a + y * as, b + y * bs, w, w0, w1);
        return;
    }
#endif
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            dst[y * ds + x] = (pixel)clip1((a[y * as + x] * w0 + b[y * bs + x] * w1 + 32) >> 6);
}

void y264_pixel_avg_wt_2d(pixel *dst, int ds, const pixel *a, int as,
                          const pixel *b, int bs, int w, int h, int w0, int w1)
{
#if Y264_HAVE_NEON || Y264_HAVE_NEON10
    if (y264_asm_on(Y264_ASM_MC)) {
        y264_pixel_avg_wt_2d_neon(dst, ds, a, as, b, bs, w, h, w0, w1);
        return;
    }
#endif
#if Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
    /* the 8-bit kernels keep 16-bit lanes, exact only inside the implicit
     * weight domain, and both depths keep that contract; else the int form */
    if (y264_asm_on(Y264_ASM_MC) && avg_wt_i16_ok(w0, w1)) {
        int tier = y264_cpu_tier();
#if Y264_HAVE_AVX2 || Y264_HAVE_AVX2_10
        if (tier >= Y264_TIER_AVX2) {
            y264_pixel_avg_wt_2d_avx2(dst, ds, a, as, b, bs, w, h, w0, w1);
            return;
        }
#endif
        if (tier >= Y264_TIER_SSE4) {
            y264_pixel_avg_wt_2d_sse4(dst, ds, a, as, b, bs, w, h, w0, w1);
            return;
        }
    }
#endif
    y264_pixel_avg_wt_2d_c(dst, ds, a, as, b, bs, w, h, w0, w1);
}

void y264_pixel_avg_wt(pixel *dst, const pixel *a, const pixel *b, int n,
                       int w0, int w1)
{
#if Y264_HAVE_NEON || Y264_HAVE_NEON10
    if (y264_asm_on(Y264_ASM_MC)) {
        y264_pixel_avg_wt_neon(dst, a, b, n, w0, w1);
        return;
    }
#endif
#if Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
    if (y264_asm_on(Y264_ASM_MC)) {
        int tier = y264_cpu_tier();
#if Y264_HAVE_AVX2 || Y264_HAVE_AVX2_10
        if (tier >= Y264_TIER_AVX2) {
            y264_pixel_avg_wt_avx2(dst, a, b, n, w0, w1);
            return;
        }
#endif
        if (tier >= Y264_TIER_SSE4) {
            y264_pixel_avg_wt_sse4(dst, a, b, n, w0, w1);
            return;
        }
    }
#endif
    y264_pixel_avg_wt_c(dst, a, b, n, w0, w1);
}

/* Border-aware form. The fast windows below read edge-replicated border
 * around the plane; `border` is how much this PLANE actually carries. Luma
 * planes carry Y264_LUMA_BORDER (the y264_mc_luma wrapper), but the 4:4:4
 * chroma planes MC'd through this six-tap path are allocated and extended
 * with Y264_CHROMA_BORDER only -- assuming the luma constant there read up
 * to 160 bytes past the allocation and fed heap garbage into the skip
 * prediction (the 4:4:4 nondeterminism, ASan-caught 08-29). Coordinates
 * outside the declared border take the clamped tile/scalar path, which is
 * exact for any border. */
void y264_mc_luma_b(pixel *dst, int dstride,
                    const pixel *ref, int rstride, int pw, int ph,
                    int bx, int by, int mvx, int mvy, int w, int h, int border)
{
    NLED(mc_luma_call, 1); NLED(mc_luma_pix, (uint64_t)w*h);
#if Y264_HAVE_NEON || Y264_HAVE_NEON10
    /* y264_cpu_detect is warmed on the main thread at encoder open and returns
 * a cached value, so reading it here is race-free under the wavefront. A
 * per-function lazy static (the old pattern) was written concurrently by
 * workers -- a benign but TSan-flagged init race. */
    if (y264_asm_on(Y264_ASM_MC) && w <= 16 && h <= 16)
        Y264_MC_LUMA_TIER(y264_mc_luma_neon16, y264_mc_luma_neon8);
#endif
#if Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
    /* The x86 tiers select through y264_cpu_tier(), which demands a tier's
 * WHOLE feature set before admitting a kernel out of it. Both tiers are
 * bit-exact with the portable body below and with each other. */
    if (y264_asm_on(Y264_ASM_MC) && w <= 16 && h <= 16) {
        int tier = y264_cpu_tier();
#if Y264_HAVE_AVX2 || Y264_HAVE_AVX2_10
        if (tier >= Y264_TIER_AVX2)
            Y264_MC_LUMA_TIER(y264_mc_luma16_avx2, y264_mc_luma8_avx2);
#endif
        if (tier >= Y264_TIER_SSE4)
            Y264_MC_LUMA_TIER(y264_mc_luma16_sse4, y264_mc_luma8_sse4);
    }
#endif
    if (mc_luma_inborder(bx + (mvx >> 2), by + (mvy >> 2), pw, ph, w, h, border)) {
        mc_luma_body(dst, dstride, ref, rstride, pw, ph, bx, by, mvx, mvy, w, h, 1);
        return;
    }
    y264_mc_luma_c(dst, dstride, ref, rstride, pw, ph, bx, by, mvx, mvy, w, h);
}

void y264_mc_luma(pixel *dst, int dstride,
                  const pixel *ref, int rstride, int pw, int ph,
                  int bx, int by, int mvx, int mvy, int w, int h)
{
    y264_mc_luma_b(dst, dstride, ref, rstride, pw, ph,
                   bx, by, mvx, mvy, w, h, Y264_LUMA_BORDER);
}

void y264_mc_chroma_c(pixel *dst, int dstride,
                      const pixel *ref, int rstride, int pw, int ph,
                      int cbx, int cby, int mvx, int mvy, int w, int h,
                      int sub_w, int sub_h)
{
    /* Per-axis MV interpretation (8.4.1.4 / 8.4.2.2.2): half-res axis is
 * eighth-pel; full-res axis is quarter-pel scaled into eighth-pel space. */
    int ix, iy, fx, fy;
    if (sub_w == 2) { ix = cbx + (mvx >> 3); fx = mvx & 7; }
    else            { ix = cbx + (mvx >> 2); fx = (mvx & 3) << 1; }
    if (sub_h == 2) { iy = cby + (mvy >> 3); fy = mvy & 7; }
    else            { iy = cby + (mvy >> 2); fy = (mvy & 3) << 1; }
    /* F3c (like F3): the chroma plane carries a replicated border, so an in-bounds
 * block reads it directly -- border pixel == nearest edge == clampi -- with no
 * per-pixel clamp (4 clamped reads/pixel in the tail path). Byte-identical. */
    const int CB = Y264_CHROMA_BORDER;
    if (ix >= -CB && iy >= -CB && ix + w <= pw - 1 + CB && iy + h <= ph - 1 + CB) {
#if Y264_BIT_DEPTH <= 10
        /* the weighted sum is at most 64 * PIXEL_MAX + 32 < 2^16 at 8 and 10
         * bits, so 16-bit modular arithmetic yields it exactly and the
         * vectorised loop keeps 16-bit lanes */
        const pixel *r = ref + iy * rstride + ix;
        const uint16_t cA = (uint16_t)((8 - fx) * (8 - fy)), cB = (uint16_t)(fx * (8 - fy));
        const uint16_t cC = (uint16_t)((8 - fx) * fy),       cD = (uint16_t)(fx * fy);
        for (int y = 0; y < h; y++, dst += dstride, r += rstride) {
            const pixel *r1 = r + rstride;
            for (int x = 0; x < w; x++) {
                uint16_t v = (uint16_t)(cA * r[x] + cB * r[x + 1] + cC * r1[x] + cD * r1[x + 1] + 32);
                dst[x] = (pixel)(v >> 6);
            }
        }
#else
        const pixel *r = ref + iy * rstride + ix;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                int A = r[y*rstride + x],     B = r[y*rstride + x + 1];
                int C = r[(y+1)*rstride + x], D = r[(y+1)*rstride + x + 1];
                int v = ((8 - fx) * (8 - fy) * A + fx * (8 - fy) * B +
                         (8 - fx) * fy * C + fx * fy * D + 32) >> 6;
                dst[y * dstride + x] = (pixel)v;
            }
#endif
        return;
    }
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int X = ix + x, Y = iy + y;
            int A = RC(X, Y), B = RC(X + 1, Y);
            int C = RC(X, Y + 1), D = RC(X + 1, Y + 1);
            int v = ((8 - fx) * (8 - fy) * A + fx * (8 - fy) * B +
                     (8 - fx) * fy * C + fx * fy * D + 32) >> 6;
            dst[y * dstride + x] = (pixel)v;
        }
    }
}

/* the unclipped horizontal 6-tap of an 8-bit row fits 16 bits */
#if Y264_BIT_DEPTH > 8
typedef int32_t hp_mid_t;
#else
typedef int16_t hp_mid_t;
#endif

static void hpel_h_row(pixel *restrict d, const hp_mid_t *restrict s, int n)
{
    for (int x = 0; x < n; x++) {
        hp_mid_t v = (hp_mid_t)((s[x] + 16) >> 5);
        d[x] = (pixel)(v < 0 ? 0 : (v > PIXEL_MAX ? PIXEL_MAX : v));
    }
}

static void hpel_v_row(pixel *restrict d, const pixel *restrict r0, const pixel *restrict r1,
                       const pixel *restrict r2, const pixel *restrict r3,
                       const pixel *restrict r4, const pixel *restrict r5, int n)
{
    for (int x = 0; x < n; x++) {
        hp_mid_t v = (hp_mid_t)((hp_mid_t)(tap6(r0[x], r1[x], r2[x], r3[x], r4[x], r5[x]) + 16) >> 5);
        d[x] = (pixel)(v < 0 ? 0 : (v > PIXEL_MAX ? PIXEL_MAX : v));
    }
}

static void hpel_c_row(pixel *restrict d, const hp_mid_t *restrict s0, const hp_mid_t *restrict s1,
                       const hp_mid_t *restrict s2, const hp_mid_t *restrict s3,
                       const hp_mid_t *restrict s4, const hp_mid_t *restrict s5, int n)
{
    for (int x = 0; x < n; x++) {
        hp_mid_t e = (hp_mid_t)(s0[x] + s5[x]), f = (hp_mid_t)(s1[x] + s4[x]), g = (hp_mid_t)(s2[x] + s3[x]);
        d[x] = (pixel)clip1((e - 5 * f + 20 * g + 512) >> 10);
    }
}

/* Build H/V/C half-pel planes for one reference, bit-exact with the on-the-fly
 * y264_mc_luma_c 6-tap process (same clamp-to-frame reads, same rounding). The
 * horizontal-half plane and the centre plane share the unclipped horizontal
 * 6-tap intermediates, computed once into `scratch`; the centre plane then
 * runs the vertical 6-tap over those intermediates (matching mc_luma_c's cc[]
 * path), and the vertical-half plane runs the vertical 6-tap over the integer
 * samples directly. */
void y264_mc_build_hpel_rows(pixel *Hp, pixel *Vp, pixel *Cp, int stride,
                             const pixel *ref, int rstride, int pw, int ph, int border,
                             int32_t *scratch, int sstride, int ry0, int ry1)
{
    IP_SCOPE_B(IP_HPEL);
    NLED(hpel_call, 1);
    const int x0 = -border, x1 = pw + border;   /* output columns [x0, x1) */
    int y0 = -border, y1 = ph + border;         /* full output rows [y0, y1) */
    /* Row BAND [ry0, ry1) of the output, so the build can be split across
 * workers. Each band redoes the 5 horizontal rows of overlap its vertical
 * filter needs (~12% extra horizontal work at 18 bands), which keeps the
 * bands independent -- every output row is a pure function of the source, so
 * a banded build is bit-identical to the whole-frame one. */
    if (ry0 > y0) y0 = ry0;
    if (ry1 < y1) y1 = ry1;
    if (y1 <= y0) return;
    /* scratch holds the unclipped horizontal 6-tap of the last six rows, a
     * ring that stays in cache; the caller sizes it for y1 - y0 + 5 rows */
    const int sy0 = y0 - 2;
    hp_mid_t *const sbase = (hp_mid_t *)scratch - x0;
#define HPROW(y) (sbase + (ptrdiff_t)(((y) - sy0) % 6) * sstride)

    /* Interior columns (x-2 >= 0 and x+3 <= pw-1) need no clamp; only the border
 * columns do. Splitting out the interior avoids 6 clamps/pixel over the bulk
 * of the frame. Byte-identical (clamp is a no-op where coords are in range). */
    int xin0 = 2, xin1 = pw - 3;                    /* interior = [xin0, xin1) */
    if (xin0 < x0) xin0 = x0;
    if (xin1 > x1) xin1 = x1;
    if (xin1 < xin0) xin1 = xin0;                   /* tiny frame: no interior */
#if Y264_HAVE_NEON || Y264_HAVE_NEON10 || Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
    /* the band's tier, asked once per band; the span test is the row
     * kernels' contract (eight columns to step back onto). the rows are
     * 10-bit only: with the encoder's 32-sample border every 8-bit band fits
     * the band build below, and a 10-bit one-row band doesn't (a pooled
     * build at certain heights and 38+ threads, 2160p at 58, can end on one) */
    int hpel_tier = (y264_asm_on(Y264_ASM_HPEL) && xin1 - xin0 >= 8)
                  ? y264_cpu_tier() : Y264_TIER_C;
#endif
#if Y264_HAVE_NEON || Y264_HAVE_NEON10
    /* The whole band, borders included, in one pass when the scratch can hold
     * its two six-row rings (it holds y1 - y0 + 5 >= 6 int32 rows). */
    if (hpel_tier == Y264_TIER_NEON && x1 - x0 >= 16 &&
        (size_t)6 * (size_t)(x1 - x0 + 32) * sizeof(pixel) + (size_t)12 * (size_t)(x1 - x0)
            <= (size_t)sstride * sizeof(int32_t) * (size_t)(y1 - y0 + 5)) {
        y264_hpel_build_band_neon(Hp, Vp, Cp, stride, ref, rstride, pw, ph, border,
                                  (uint8_t *)(void *)scratch, y0, y1);
        return;
    }
#endif
#if Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
    /* The same band form at the x86 tiers, under the same two conditions. */
    if (hpel_tier >= Y264_TIER_SSE4 && x1 - x0 >= 16 &&
        (size_t)6 * (size_t)(x1 - x0 + 32) * sizeof(pixel) + (size_t)12 * (size_t)(x1 - x0)
            <= (size_t)sstride * sizeof(int32_t) * (size_t)(y1 - y0 + 5)) {
#if Y264_HAVE_AVX2 || Y264_HAVE_AVX2_10
        if (hpel_tier >= Y264_TIER_AVX2)
            y264_hpel_build_band_avx2(Hp, Vp, Cp, stride, ref, rstride, pw, ph,
                                      border, (uint8_t *)(void *)scratch, y0, y1);
        else
#endif
            y264_hpel_build_band_sse4(Hp, Vp, Cp, stride, ref, rstride, pw, ph,
                                      border, (uint8_t *)(void *)scratch, y0, y1);
        return;
    }
#endif
    for (int sy = sy0; sy < y1 + 3; sy++) {
        int cy = sy < 0 ? 0 : (sy >= ph ? ph - 1 : sy);   /* clamp row to frame */
        const pixel *row = ref + (size_t)cy * rstride;
        hp_mid_t *srow = HPROW(sy);
        int x;
        /* Left of column -3 every tap clamps to column 0, and right of pw+2
 * every tap clamps to pw-1, so those columns are copies of columns -3 and
 * pw+2: compute the few columns whose taps straddle the edge and replicate
 * the rest (bit-identical to the per-column clamped form). */
        x = x0;
        if (x0 < -3 && xin0 >= -3) {
            hp_mid_t v = (hp_mid_t)(32 * row[0]);
            for (; x < -3; x++) srow[x] = v;
        }
        /* every tap clamps both ways: at x = -3 and -2 the right-hand taps
         * are still left of column 0, and a tiny frame puts them past pw-1 */
#define HPX(v) ((v) < 0 ? 0 : (v) >= pw ? pw - 1 : (v))
        for (; x < xin0; x++)                            /* left border */
            srow[x] = (hp_mid_t)tap6(row[HPX(x-2)], row[HPX(x-1)], row[HPX(x)],
                           row[HPX(x+1)], row[HPX(x+2)], row[HPX(x+3)]);
#if Y264_HAVE_NEON10
        if (hpel_tier == Y264_TIER_NEON) {
            y264_hpel_hrow_neon(srow, row, xin0, xin1);
            x = xin1;
        } else
#endif
#if Y264_HAVE_AVX2_10
        if (hpel_tier >= Y264_TIER_AVX2) {
            y264_hpel_hrow_avx2(srow, row, xin0, xin1);
            x = xin1;
        } else
#endif
#if Y264_HAVE_SSE4_10
        if (hpel_tier >= Y264_TIER_SSE4) {
            y264_hpel_hrow_sse4(srow, row, xin0, xin1);
            x = xin1;
        } else
#endif
        for (x = xin0; x < xin1; x++)                    /* interior: no clamp */
            srow[x] = (hp_mid_t)tap6(row[x-2], row[x-1], row[x], row[x+1], row[x+2], row[x+3]);
        int xr = x1;
        if (x1 > pw + 2 && xin1 <= pw + 2) xr = pw + 2;
        for (x = xin1; x < xr; x++)                      /* right border */
            srow[x] = (hp_mid_t)tap6(row[HPX(x-2)], row[HPX(x-1)], row[HPX(x)],
                           row[HPX(x+1)], row[HPX(x+2)], row[HPX(x+3)]);
#undef HPX
        if (xr < x1) {
            hp_mid_t v = (hp_mid_t)(32 * row[pw - 1]);
            for (x = xr; x < x1; x++) srow[x] = v;
        }

        const int y = sy - 3;
        if (y < y0) continue;
        pixel *Hr = Hp + (ptrdiff_t)y * stride;
        pixel *Vr = Vp + (ptrdiff_t)y * stride;
        pixel *Cr = Cp + (ptrdiff_t)y * stride;
        const hp_mid_t *s0 = HPROW(y - 2), *s1 = HPROW(y - 1), *s2 = HPROW(y);
        const hp_mid_t *s3 = HPROW(y + 1), *s4 = HPROW(y + 2), *s5 = HPROW(y + 3);
        /* rows for the vertical (integer) filter, clamped to the frame */
        int ym2 = y - 2, ym1 = y - 1, y0c = y, yp1 = y + 1, yp2 = y + 2, yp3 = y + 3;
        ym2 = ym2 < 0 ? 0 : (ym2 >= ph ? ph - 1 : ym2);
        ym1 = ym1 < 0 ? 0 : (ym1 >= ph ? ph - 1 : ym1);
        y0c = y0c < 0 ? 0 : (y0c >= ph ? ph - 1 : y0c);
        yp1 = yp1 < 0 ? 0 : (yp1 >= ph ? ph - 1 : yp1);
        yp2 = yp2 < 0 ? 0 : (yp2 >= ph ? ph - 1 : yp2);
        yp3 = yp3 < 0 ? 0 : (yp3 >= ph ? ph - 1 : yp3);
        const pixel *r0 = ref + (size_t)ym2 * rstride, *r1 = ref + (size_t)ym1 * rstride;
        const pixel *r2 = ref + (size_t)y0c * rstride, *r3 = ref + (size_t)yp1 * rstride;
        const pixel *r4 = ref + (size_t)yp2 * rstride, *r5 = ref + (size_t)yp3 * rstride;
        /* [0, pw) needs no x-clamp, so it runs as its own loop -- the per-pixel
 * clamp in the general body is what stops the compiler vectorizing the
 * bulk of the row on the C path (and it is a no-op there anyway). The
 * NEON kernel covers exactly the same span when it is available;
 * whichever runs, only the true borders take the clamped body. */
        int seg_hi[2], seg_lo[2];
        int nseg = 0;
        int v0 = x0 > 0 ? x0 : 0, v1 = x1 < pw ? x1 : pw;
        int mid = 0;
#if Y264_HAVE_NEON10
        if (hpel_tier == Y264_TIER_NEON && v1 - v0 >= 8) {
            y264_hpel_outrow_neon(Hr, Vr, Cr, s0, s1, s2, s3, s4, s5,
                                  r0, r1, r2, r3, r4, r5, v0, v1);
            mid = 1;
        }
#endif
#if Y264_HAVE_SSE4_10
        if (hpel_tier >= Y264_TIER_SSE4 && v1 - v0 >= 8) {
#if Y264_HAVE_AVX2_10
            if (hpel_tier >= Y264_TIER_AVX2)
                y264_hpel_outrow_avx2(Hr, Vr, Cr, s0, s1, s2, s3, s4, s5,
                                      r0, r1, r2, r3, r4, r5, v0, v1);
            else
#endif
                y264_hpel_outrow_sse4(Hr, Vr, Cr, s0, s1, s2, s3, s4, s5,
                                      r0, r1, r2, r3, r4, r5, v0, v1);
            mid = 1;
        }
#endif
        if (!mid && v0 < v1) {
            int n = v1 - v0;
            hpel_h_row(Hr + v0, s2 + v0, n);
            hpel_v_row(Vr + v0, r0 + v0, r1 + v0, r2 + v0, r3 + v0, r4 + v0, r5 + v0, n);
            hpel_c_row(Cr + v0, s0 + v0, s1 + v0, s2 + v0, s3 + v0, s4 + v0, s5 + v0, n);
            mid = 1;
        }
        if (mid) {
            if (x0 < v0) { seg_lo[nseg] = x0; seg_hi[nseg] = v0; nseg++; }
            if (v1 < x1) { seg_lo[nseg] = v1; seg_hi[nseg] = x1; nseg++; }
        } else {
            seg_lo[nseg] = x0; seg_hi[nseg] = x1; nseg++;
        }
        for (int seg = 0; seg < nseg; seg++) {
            /* the same replication on the output side: left of -3 and right
             * of pw+2 all three planes repeat those columns */
            int lo = seg_lo[seg], hi = seg_hi[seg];
            int clo = lo, chi = hi;
            if (hi <= 0 && lo < -3) clo = -3;           /* left segment */
            if (lo >= pw && hi > pw + 3) chi = pw + 3;  /* right segment */
            for (int x = clo; x < chi; x++) {
                Hr[x] = (pixel)clip1((s2[x] + 16) >> 5);
                Cr[x] = (pixel)clip1((tap6(s0[x], s1[x], s2[x], s3[x], s4[x], s5[x]) + 512) >> 10);
                int cx = x < 0 ? 0 : (x >= pw ? pw - 1 : x);
                Vr[x] = (pixel)clip1((tap6(r0[cx], r1[cx], r2[cx], r3[cx], r4[cx], r5[cx]) + 16) >> 5);
            }
            for (int x = lo; x < clo; x++) { Hr[x] = Hr[clo]; Cr[x] = Cr[clo]; Vr[x] = Vr[clo]; }
            for (int x = chi; x < hi; x++) { Hr[x] = Hr[chi - 1]; Cr[x] = Cr[chi - 1]; Vr[x] = Vr[chi - 1]; }
        }
    }
#undef HPROW
}

void y264_mc_build_hpel(pixel *Hp, pixel *Vp, pixel *Cp, int stride,
                        const pixel *ref, int rstride, int pw, int ph, int border,
                        int32_t *scratch, int sstride)
{
    IP_SCOPE_B(IP_HPEL);
    y264_mc_build_hpel_rows(Hp, Vp, Cp, stride, ref, rstride, pw, ph, border,
                            scratch, sstride, -border, ph + border);
}

/* --- lowres half-pel plane row (see interp.h) --- */
void y264_lr_hp_row_c(pixel *restrict oh, pixel *restrict ov, pixel *restrict oc, const pixel *r0,
                      const pixel *r1, const pixel *r2, int n)
{
#define LRA(a, b) (((a) + (b) + 1) >> 1)
    for (int x = 0; x < n; x++) {
        int x0 = 2 * x, x1 = x0 + 1, x2 = x0 + 2;
        oh[x] = (pixel)LRA(LRA(r0[x1], r1[x1]), LRA(r0[x2], r1[x2]));
        ov[x] = (pixel)LRA(LRA(r1[x0], r2[x0]), LRA(r1[x1], r2[x1]));
        oc[x] = (pixel)LRA(LRA(r1[x1], r2[x1]), LRA(r1[x2], r2[x2]));
    }
#undef LRA
}

void y264_lr_hp_row(pixel *oh, pixel *ov, pixel *oc, const pixel *r0,
                    const pixel *r1, const pixel *r2, int n)
{
#if Y264_HAVE_NEON
    if (y264_asm_on(Y264_ASM_MC) && n >= 8) {
        y264_lr_hp_row_neon(oh, ov, oc, r0, r1, r2, n);
        return;
    }
#endif
#if Y264_HAVE_SSE4
    /* both kernels step back to end on the span, so they need eight columns */
    if (y264_asm_on(Y264_ASM_MC) && n >= 8) {
        int tier = y264_cpu_tier();
#if Y264_HAVE_AVX2
        if (tier >= Y264_TIER_AVX2) {
            y264_lr_hp_row_avx2(oh, ov, oc, r0, r1, r2, n);
            return;
        }
#endif
        if (tier >= Y264_TIER_SSE4) {
            y264_lr_hp_row_sse4(oh, ov, oc, r0, r1, r2, n);
            return;
        }
    }
#endif
    y264_lr_hp_row_c(oh, ov, oc, r0, r1, r2, n);
}

void y264_mc_chroma(pixel *dst, int dstride,
                    const pixel *ref, int rstride, int pw, int ph,
                    int cbx, int cby, int mvx, int mvy, int w, int h,
                    int sub_w, int sub_h)
{
    NLED(mc_chroma_call, 1); NLED(mc_chroma_pix, (uint64_t)w*h);
#if Y264_HAVE_NEON || Y264_HAVE_NEON10
    /* y264_cpu_detect is warmed on the main thread at encoder open and returns
 * a cached value, so reading it here is race-free under the wavefront. A
 * per-function lazy static (the old pattern) was written concurrently by
 * workers -- a benign but TSan-flagged init race. */
    int have_neon = y264_asm_on(Y264_ASM_MC);
    /* w8 and w4, both at even heights. Round 2 left w4 on the C after a
 * one-row-per-vector port tied it; the shipped w4 kernel packs two output
 * rows per vector instead, which is what makes a 4-wide row worth
 * vectorising at all. Width 2 stays C -- it does not occur at all in the
 * default configuration (0 of 2.75M calls at the samsung point). */
    if (have_neon && (w == 8 || w == 4) && !(h & 1) && h >= 2) {
        /* Per-axis MV interpretation, exactly as y264_mc_chroma_c. */
        int ix, iy, fx, fy;
        if (sub_w == 2) { ix = cbx + (mvx >> 3); fx = mvx & 7; }
        else            { ix = cbx + (mvx >> 2); fx = (mvx & 3) << 1; }
        if (sub_h == 2) { iy = cby + (mvy >> 3); fy = mvy & 7; }
        else            { iy = cby + (mvy >> 2); fy = (mvy & 3) << 1; }
        if (ix >= -Y264_CHROMA_BORDER && iy >= -Y264_CHROMA_BORDER &&
            ix + w + 1 <= pw + Y264_CHROMA_BORDER &&
            iy + h + 1 <= ph + Y264_CHROMA_BORDER) {
            if (w == 4)
                y264_mc_chroma_neon_w4h(dst, dstride, ref, rstride, ix, iy, fx, fy, h);
            else if (h == 8)
                y264_mc_chroma_neon8(dst, dstride, ref, rstride, ix, iy, fx, fy);
            else
                y264_mc_chroma_neon_w8h(dst, dstride, ref, rstride, ix, iy, fx, fy, h);
            return;
        }
    }
#endif
#if Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
    /* The same two shapes at the x86 tiers, and the same two kernels: the
 * 8-wide form serves every even height, so there is no third symbol here
 * where NEON has one for the 8x8 block. */
    if (y264_asm_on(Y264_ASM_MC) && (w == 8 || w == 4) && !(h & 1) && h >= 2) {
        int ix, iy, fx, fy;
        if (sub_w == 2) { ix = cbx + (mvx >> 3); fx = mvx & 7; }
        else            { ix = cbx + (mvx >> 2); fx = (mvx & 3) << 1; }
        if (sub_h == 2) { iy = cby + (mvy >> 3); fy = mvy & 7; }
        else            { iy = cby + (mvy >> 2); fy = (mvy & 3) << 1; }
        if (ix >= -Y264_CHROMA_BORDER && iy >= -Y264_CHROMA_BORDER &&
            ix + w + 1 <= pw + Y264_CHROMA_BORDER &&
            iy + h + 1 <= ph + Y264_CHROMA_BORDER) {
            int tier = y264_cpu_tier();
#if Y264_HAVE_AVX2 || Y264_HAVE_AVX2_10
            if (tier >= Y264_TIER_AVX2) {
                if (w == 4)
                    y264_mc_chroma_w4h_avx2(dst, dstride, ref, rstride, ix, iy, fx, fy, h);
                else
                    y264_mc_chroma_w8h_avx2(dst, dstride, ref, rstride, ix, iy, fx, fy, h);
                return;
            }
#endif
            if (tier >= Y264_TIER_SSE4) {
                if (w == 4)
                    y264_mc_chroma_w4h_sse4(dst, dstride, ref, rstride, ix, iy, fx, fy, h);
                else
                    y264_mc_chroma_w8h_sse4(dst, dstride, ref, rstride, ix, iy, fx, fy, h);
                return;
            }
        }
    }
#endif
    y264_mc_chroma_c(dst, dstride, ref, rstride, pw, ph, cbx, cby, mvx, mvy, w, h, sub_w, sub_h);
}

#undef R
