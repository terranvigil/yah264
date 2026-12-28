/*
 * transform.c - H.264 integer transforms and quantization
 * Copyright (c) 2026, the yah264 authors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <string.h>
#include <stdlib.h>
#include "../common/env.h"
#include <pthread.h>

#include "transform.h"
#include "arch.h"
#include "../common/ledger.h"
#include "../common/cpu.h"

static void quant_4x4_raw(const dctcoef coef[16], dctcoef lev[16], int qp, int intra, const uint8_t *w);
/* CAVLC at Main/Baseline: level_prefix may not exceed 15 (9.2.2.1), which
 * bounds a coded level to 2063 in magnitude at suffix_length 0. A DC block
 * at a very low QP can quantise past that, so the encoder caps the levels
 * it produces (before reconstruction, so the decoder sees what we used).
 * The cap is the caller's (the encoder's, fixed at open) and passed in: a
 * process-wide one was shared by every encoder in the process, so a CAVLC
 * Main encoder beside a High one ran on whichever cap was set last.
 * 0 = no cap (CABAC or High profile). */
static inline void cap_levels(dctcoef *lev, int n, int lev_max)
{
    if (!lev_max) return;
    for (int i = 0; i < n; i++) {
        if (lev[i] > lev_max) lev[i] = (dctcoef)lev_max;
        else if (lev[i] < -lev_max) lev[i] = (dctcoef)-lev_max;
    }
}
void y264_quant_4x4(const dctcoef coef[16], dctcoef lev[16], int qp, int intra,
                    const uint8_t *w, int lev_max)
{
    quant_4x4_raw(coef, lev, qp, intra, w);
    cap_levels(lev, 16, lev_max);
}

#if Y264_HAVE_NEON || Y264_HAVE_NEON10
/* No local cache: y264_cpu_detect already caches under pthread_once, and a
 * second lazy static here just reintroduces the first-use race. */
static int dct_have_neon(void)  { return y264_asm_on(Y264_ASM_DCT); }
static int scan_have_neon(void) { return y264_asm_on(Y264_ASM_SCAN); }
static int qnt_have_neon(void)  { return y264_asm_on(Y264_ASM_QUANT); }

/* The forward quant's NEON entry points, each preferring its SVE twin on a
 * part with 256-bit vectors, where a 4x4 block is one register (the twins are
 * exact at any length; at 128 bits they buy nothing, so NEON keeps it). The
 * call sites ask qnt_have_neon() first, so the ablation class still gates
 * both. */
#if Y264_HAVE_SVE
static inline int qnt_sve(void) { return (y264_cpu_detect() & Y264_CPU_SVE256) != 0; }
#endif
static inline void quant4_fk(const dctcoef *coef, dctcoef *lev, int qp, int f,
                             const int32_t *mfr)
{
#if Y264_HAVE_SVE
    if (qnt_sve()) { y264_quant_4x4_f_sve(coef, lev, qp, f, mfr); return; }
#endif
    y264_quant_4x4_fneon(coef, lev, qp, f, mfr);
}
static inline void quant4_fk_n(const dctcoef *coef, dctcoef *lev, int n, int qp,
                               int f, const int32_t *mfr)
{
#if Y264_HAVE_SVE
    if (qnt_sve()) { y264_quant_4x4_f_n_sve(coef, lev, n, qp, f, mfr); return; }
#endif
    for (int k = 0; k < n; k++)
        y264_quant_4x4_fneon(coef + 16 * k, lev + 16 * k, qp, f, mfr);
}
static inline void quant8_fk_n(const dctcoef *coef, dctcoef *lev, int n, int qp,
                               int f, const int32_t *mfr)
{
#if Y264_HAVE_SVE
    if (qnt_sve()) { y264_quant_8x8_f_n_sve(coef, lev, n, qp, f, mfr); return; }
#endif
    for (int k = 0; k < n; k++)
        y264_quant_8x8_fneon(coef + 64 * k, lev + 64 * k, qp, f, mfr);
}
static inline int quant4_ac_fk(const dctcoef *coef, dctcoef *lev, int n, int qp,
                               int f, const int32_t *mfr, dctcoef *dc, int *nz)
{
#if Y264_HAVE_SVE
    if (qnt_sve()) return y264_quant_4x4_ac_f_sve(coef, lev, n, qp, f, mfr, dc, nz);
#endif
    return y264_quant_4x4_ac_fneon(coef, lev, n, qp, f, mfr, dc, nz);
}
#endif

#if Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
/* The x86 tiers select through y264_cpu_tier(), which demands a tier's WHOLE
 * feature set before admitting a kernel out of it: an AVX2 box takes the AVX2
 * form, an SSE4.2 one the SSE4.2 form, and a build capped at sse4 has no AVX2
 * arm to fall through. Every kernel behind this macro is bit-exact with the C
 * path below it, so the tier is a speed axis and never an output one. The
 * ablation class is asked first, as on NEON. */
#if Y264_HAVE_AVX2 || Y264_HAVE_AVX2_10
#define Y264_X86_DCT(cls, base, args) do {                                   \
    if (y264_asm_on(cls)) {                                                  \
        int tier_ = y264_cpu_tier();                                         \
        if (tier_ >= Y264_TIER_AVX2) { base##_avx2 args; return; }           \
        if (tier_ >= Y264_TIER_SSE4) { base##_sse4 args; return; }           \
    }                                                                        \
} while (0)
#else
#define Y264_X86_DCT(cls, base, args) do {                                   \
    if (y264_asm_on(cls) && y264_cpu_tier() >= Y264_TIER_SSE4) {             \
        base##_sse4 args;                                                    \
        return;                                                              \
    }                                                                        \
} while (0)
#endif
/* The batched quant entry points resolve the tier once per call and hand the
 * whole run of blocks to one kernel, as the NEON arm does. */
static inline int qnt_x86_tier(void)
{
    return y264_asm_on(Y264_ASM_QUANT) ? y264_cpu_tier() : Y264_TIER_C;
}
#endif /* Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10 */

/* H.264 default (JVT) scaling matrices, Table 7-3/7-4, in zig-zag scan order.
 * de-zig-zagged to raster in y264_cqm_jvt below. */
static const uint8_t JVT4_INTRA[16] = {
    6, 13, 13, 20, 20, 20, 28, 28, 28, 28, 32, 32, 32, 37, 37, 42
};
static const uint8_t JVT4_INTER[16] = {
    10, 14, 14, 20, 20, 20, 24, 24, 24, 24, 27, 27, 27, 30, 30, 34
};
static const uint8_t JVT8_INTRA[64] = {
     6, 10, 10, 13, 11, 13, 16, 16, 16, 16, 18, 18, 18, 18, 18, 23,
    23, 23, 23, 23, 23, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27,
    27, 27, 27, 27, 29, 29, 29, 29, 29, 29, 29, 31, 31, 31, 31, 33,
    33, 33, 36, 36, 36, 38, 38, 40, 40, 40, 42, 42, 42, 45, 45, 48
};
static const uint8_t JVT8_INTER[64] = {
     9, 13, 13, 15, 13, 15, 17, 17, 17, 17, 19, 19, 19, 19, 19, 21,
    21, 21, 21, 21, 21, 22, 22, 22, 22, 22, 22, 22, 24, 24, 24, 24,
    24, 24, 24, 24, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27, 28,
    28, 28, 30, 30, 30, 32, 32, 33, 33, 33, 35, 35, 35, 38, 38, 40
};
/* Coefficient zig-zag scan (frame), scan order -> raster index. One source of
 * truth: the scaling-list de-zig-zag below, the encoder's ZIGZAG/ZIGZAG8 and
 * the scan kernels all index these. */
const uint8_t y264_zigzag4[16] = { 0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15 };
const uint8_t y264_zigzag8[64] = {
     0,  1,  8, 16,  9,  2,  3, 10, 17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63
};
/* The field scans (Table 8-13 / Table 8-14), scan order -> raster index. Read
 * off the standard, not off any implementation; the recon-match gate against
 * two independent decoders is what says they are right. */
const uint8_t y264_fieldscan4[16] = { 0, 4, 1, 8, 12, 5, 9, 13, 2, 6, 10, 14, 3, 7, 11, 15 };
const uint8_t y264_fieldscan8[64] = {
     0,  8, 16,  1,  9, 24, 32, 17,
     2, 25, 40, 48, 56, 33, 10,  3,
    18, 41, 49, 57, 26, 11,  4, 19,
    34, 42, 50, 58, 27, 12,  5, 20,
    35, 43, 51, 59, 28, 13,  6, 21,
    36, 44, 52, 60, 29, 14, 22, 37,
    45, 53, 61, 30,  7, 15, 38, 46,
    54, 62, 23, 31, 39, 47, 55, 63
};
/* frame-scan position -> field-scan position (see transform.h). */
uint8_t y264_fldperm4[16];
uint8_t y264_fldperm4ac[15];
uint8_t y264_fldperm8[64];

static pthread_once_t fldperm_once = PTHREAD_ONCE_INIT;

static void fldperm_build_once(void)
{
    uint8_t inv4[16], inv8[64];
    for (int k = 0; k < 16; k++) inv4[y264_zigzag4[k]] = (uint8_t)k;
    for (int k = 0; k < 64; k++) inv8[y264_zigzag8[k]] = (uint8_t)k;
    for (int k = 0; k < 16; k++) y264_fldperm4[k] = inv4[y264_fieldscan4[k]];
    for (int k = 0; k < 15; k++) y264_fldperm4ac[k] = (uint8_t)(y264_fldperm4[k + 1] - 1);
    for (int k = 0; k < 64; k++) y264_fldperm8[k] = inv8[y264_fieldscan8[k]];
}

/* The tables are constants derived from other constants, so every builder
 * writes the same bytes -- but "same value" is not "no race", and this one is
 * reachable concurrently. The warm runs at ENCODER OPEN, and the CLI opens one
 * encoder per GOP from several workers at once, so at --keyint 1 a dozen opens
 * can be inside this function together. TSan reported fifteen writes here on a
 * field clip at --keyint 1 --threads 4. pthread_once is what the trellis prep
 * rows a few lines up already use for exactly this. */
static void fldperm_build(void)
{
    pthread_once(&fldperm_once, fldperm_build_once);
}

#define CQM_SCAN4 y264_zigzag4
#define CQM_SCAN8 y264_zigzag8

void y264_cqm_jvt(y264_cqm_t *m)
{
    for (int k = 0; k < 16; k++)
        for (int c = 0; c < 3; c++) {
            m->w4[c][CQM_SCAN4[k]] = JVT4_INTRA[k];
            m->w4[3 + c][CQM_SCAN4[k]] = JVT4_INTER[k];
        }
    for (int k = 0; k < 64; k++) {
        m->w8[0][CQM_SCAN8[k]] = JVT8_INTRA[k];
        m->w8[1][CQM_SCAN8[k]] = JVT8_INTER[k];
    }
    y264_cqm_mark_flat(m);
}

int y264_cqm_mark_flat(y264_cqm_t *m)
{
    int all = 1;
    for (int i = 0; i < 6; i++) {
        int fl = 1;
        for (int k = 0; k < 16; k++) fl &= m->w4[i][k] == 16;
        m->flat4[i] = (uint8_t)fl;
        all &= fl;
    }
    for (int i = 0; i < 2; i++) {
        int fl = 1;
        for (int k = 0; k < 64; k++) fl &= m->w8[i][k] == 16;
        m->flat8[i] = (uint8_t)fl;
        all &= fl;
    }
    return all;
}

/* Forward quant multipliers MF[qp%6][category], categories:
 * 0: positions (0,0),(0,2),(2,0),(2,2)
 * 1: positions (1,1),(1,3),(3,1),(3,3)
 * 2: all other positions
 */
static const int MF[6][3] = {
    { 13107, 5243, 8066 },
    { 11916, 4660, 7490 },
    { 10082, 4194, 6554 },
    {  9362, 3647, 5825 },
    {  8192, 3355, 5243 },
    {  7282, 2893, 4559 },
};

/* Inverse-scale normAdjust V[qp%6][category], same categories as MF. */
static const int V[6][3] = {
    { 10, 16, 13 },
    { 11, 18, 14 },
    { 13, 20, 16 },
    { 14, 23, 18 },
    { 16, 25, 20 },
    { 18, 29, 23 },
};

/* Category of raster position idx for the tables above -- a pure function of idx,
 * precomputed so the hot per-coefficient quant/dequant loops
 * index a table instead of re-deriving the branch chain. Generated from the
 * even/odd-parity logic; verified byte-identical. */
static const uint8_t CAT4[16] = {0,2,0,2,2,1,2,1,0,2,0,2,2,1,2,1};
static inline int cat_of(int idx) { return CAT4[idx]; }

/* Forward-quant multiplier for raster position idx at qp (flat scaling), for the
 * encoder's stricter round-to-nearest skip probe. */
int y264_mf4_at(int idx, int qp) { return MF[qp % 6][cat_of(idx)]; }

/* Trellis-RDOQ inverse-quant multiplier : the direct inverse
 * of the forward quant, in fdct-coefficient units, so
 * unquant_abs = (mf * level + 128) >> 8
 * reconstructs the pre-quant coefficient magnitude for a per-coefficient
 * (transform-domain) distortion. w = per-position CQM weight (NULL = flat). */
long y264_unquant4_mf(int idx, int qp, const uint8_t *w)
{
    int mf = MF[qp % 6][cat_of(idx)];
    if (w) mf = (mf * 16 + (w[idx] >> 1)) / w[idx];
    return (long)((1LL << (qp / 6 + 23)) / mf);
}

/* Squared inverse basis norm per raster position (transform-domain distortion
 * weight): pixel SSD == sum_pos coef_err^2 / basis_norm2[pos]. As an integer
 * score in (pixel^2 * 256 * 25) units this is coef_err^2 * y264_dct4_w2(idx).
 * cat0 (even,even) norm2 16 -> 400; cat1 (odd,odd) 100 -> 64; cat2 40 -> 160. */
int y264_dct4_w2(int idx)
{
    static const int W2X[3] = { 400, 64, 160 };
    return W2X[cat_of(idx)];
}

/* Portable reference (checkasm baseline). The NEON kernel is exact for
 * |input| <= 255 (pixel diffs or reconstructed pixels -- every call site). */
void y264_fdct4x4_c(const dctcoef diff[16], dctcoef coef[16])
{
    int tmp[16];
    for (int i = 0; i < 4; i++) {
        const dctcoef *d = diff + i * 4;
        int z0 = d[0] + d[3];
        int z3 = d[0] - d[3];
        int z1 = d[1] + d[2];
        int z2 = d[1] - d[2];
        tmp[i * 4 + 0] = z0 + z1;
        tmp[i * 4 + 1] = 2 * z3 + z2;
        tmp[i * 4 + 2] = z0 - z1;
        tmp[i * 4 + 3] = z3 - 2 * z2;
    }
    for (int j = 0; j < 4; j++) {
        int z0 = tmp[0 * 4 + j] + tmp[3 * 4 + j];
        int z3 = tmp[0 * 4 + j] - tmp[3 * 4 + j];
        int z1 = tmp[1 * 4 + j] + tmp[2 * 4 + j];
        int z2 = tmp[1 * 4 + j] - tmp[2 * 4 + j];
        coef[0 * 4 + j] = (dctcoef)(z0 + z1);
        coef[1 * 4 + j] = (dctcoef)(2 * z3 + z2);
        coef[2 * 4 + j] = (dctcoef)(z0 - z1);
        coef[3 * 4 + j] = (dctcoef)(z3 - 2 * z2);
    }
}

void y264_idct4x4_c(const dctcoef coef[16], dctcoef res[16])
{
    int tmp[16];
    for (int i = 0; i < 4; i++) {
        const dctcoef *c = coef + i * 4;
        int i0 = c[0] + c[2];
        int i1 = c[0] - c[2];
        int i2 = (c[1] >> 1) - c[3];
        int i3 = c[1] + (c[3] >> 1);
        tmp[i * 4 + 0] = i0 + i3;
        tmp[i * 4 + 1] = i1 + i2;
        tmp[i * 4 + 2] = i1 - i2;
        tmp[i * 4 + 3] = i0 - i3;
    }
    for (int j = 0; j < 4; j++) {
        int i0 = tmp[0 * 4 + j] + tmp[2 * 4 + j];
        int i1 = tmp[0 * 4 + j] - tmp[2 * 4 + j];
        int i2 = (tmp[1 * 4 + j] >> 1) - tmp[3 * 4 + j];
        int i3 = tmp[1 * 4 + j] + (tmp[3 * 4 + j] >> 1);
        res[0 * 4 + j] = (dctcoef)((i0 + i3 + 32) >> 6);
        res[1 * 4 + j] = (dctcoef)((i1 + i2 + 32) >> 6);
        res[2 * 4 + j] = (dctcoef)((i1 - i2 + 32) >> 6);
        res[3 * 4 + j] = (dctcoef)((i0 - i3 + 32) >> 6);
    }
}

void y264_fdct4x4(const dctcoef diff[16], dctcoef coef[16])
{
    NLED(dct4_blk, 1);
#if Y264_HAVE_NEON || Y264_HAVE_NEON10
    if (dct_have_neon()) { y264_fdct4x4_neon(diff, coef); return; }
#endif
#if Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
    Y264_X86_DCT(Y264_ASM_DCT, y264_fdct4x4, (diff, coef));
#endif
    y264_fdct4x4_c(diff, coef);
}

void y264_idct4x4(const dctcoef coef[16], dctcoef res[16])
{
    NLED(idct4_blk, 1);
#if Y264_HAVE_NEON || Y264_HAVE_NEON10
    if (dct_have_neon()) { y264_idct4x4_neon(coef, res); return; }
#endif
#if Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
    Y264_X86_DCT(Y264_ASM_DCT, y264_idct4x4, (coef, res));
#endif
    y264_idct4x4_c(coef, res);
}

/* ---- Fused pixel-domain 4x4/8x8 transforms --------------------------------
 * References: exactly the unfused sequence the call sites used to run (same
 * int16 diff intermediate, same int16 truncation of the idct output, same
 * clip), so a fused call site is byte-identical to the old code on every
 * input. clip1p mirrors the encoder's clip8. */
static inline int clip1p(int v) { return v < 0 ? 0 : (v > PIXEL_MAX ? PIXEL_MAX : v); }

void y264_sub4x4_dct_c(dctcoef coef[16], const pixel *src, int ss,
                       const pixel *pred, int ps)
{
    dctcoef diff[16];
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 4; x++)
            diff[y * 4 + x] = (dctcoef)(src[y * ss + x] - pred[y * ps + x]);
    y264_fdct4x4_c(diff, coef);
}

void y264_add4x4_idct_c(pixel *dst, int ds, const pixel *pred, int ps,
                        const dctcoef coef[16])
{
    dctcoef res[16];
    y264_idct4x4_c(coef, res);
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 4; x++)
            dst[y * ds + x] = (pixel)clip1p(pred[y * ps + x] + res[y * 4 + x]);
}

void y264_sub8x8_dct8_c(dctcoef coef[64], const pixel *src, int ss,
                        const pixel *pred, int ps)
{
    dctcoef diff[64];
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 8; x++)
            diff[y * 8 + x] = (dctcoef)(src[y * ss + x] - pred[y * ps + x]);
    y264_fdct8x8_c(diff, coef);
}

void y264_add8x8_idct8_c(pixel *dst, int ds, const pixel *pred, int ps,
                         const dctcoef coef[64])
{
    dctcoef res[64];
    y264_idct8x8_c(coef, res);
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 8; x++)
            dst[y * ds + x] = (pixel)clip1p(pred[y * ps + x] + res[y * 8 + x]);
}

void y264_sub4x4_dct(dctcoef coef[16], const pixel *src, int ss,
                     const pixel *pred, int ps)
{
    NLED(dct4_blk, 1);
#if Y264_HAVE_NEON || Y264_HAVE_NEON10
    if (dct_have_neon()) { y264_sub4x4_dct_neon(coef, src, ss, pred, ps); return; }
#endif
#if Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
    Y264_X86_DCT(Y264_ASM_DCT, y264_sub4x4_dct, (coef, src, ss, pred, ps));
#endif
    y264_sub4x4_dct_c(coef, src, ss, pred, ps);
}

/* A strip of up to four 4x4 blocks side by side: the vertical pass runs
 * across the whole strip with one lane per column, which the compiler
 * vectorises, and stores its output transposed so the horizontal pass reads
 * a column's four rows contiguously. The two passes are exact integer
 * butterflies with no rounding, so taking them in the other order gives the
 * same coefficients as the per-block form below (checked on every block
 * shape the encoder uses, random and extreme residuals). */
static void sub_dct4_strip_c(dctcoef (*coef)[16], int nbw, const pixel *s, int ss,
                             const pixel *p, int ps)
{
    dctcoef vt[16][4];
    for (int x = 0; x < nbw * 4; x++) {
        int d0 = s[x] - p[x], d1 = s[ss + x] - p[ps + x];
        int d2 = s[2 * ss + x] - p[2 * ps + x], d3 = s[3 * ss + x] - p[3 * ps + x];
        int z0 = d0 + d3, z3 = d0 - d3, z1 = d1 + d2, z2 = d1 - d2;
        vt[x][0] = (dctcoef)(z0 + z1);
        vt[x][1] = (dctcoef)(2 * z3 + z2);
        vt[x][2] = (dctcoef)(z0 - z1);
        vt[x][3] = (dctcoef)(z3 - 2 * z2);
    }
    for (int bx = 0; bx < nbw; bx++) {
        dctcoef *c = coef[bx];
        const dctcoef (*v)[4] = vt + bx * 4;
        for (int r = 0; r < 4; r++) {
            int z0 = v[0][r] + v[3][r], z3 = v[0][r] - v[3][r];
            int z1 = v[1][r] + v[2][r], z2 = v[1][r] - v[2][r];
            c[r * 4 + 0] = (dctcoef)(z0 + z1);
            c[r * 4 + 1] = (dctcoef)(2 * z3 + z2);
            c[r * 4 + 2] = (dctcoef)(z0 - z1);
            c[r * 4 + 3] = (dctcoef)(z3 - 2 * z2);
        }
    }
}

void y264_sub_dct4_blocks_c(dctcoef (*coef)[16], int nbw, int nbh,
                            const pixel *src, int ss, const pixel *pred, int ps)
{
    if (nbw >= 2 && nbw <= 4) {
        for (int by = 0; by < nbh; by++)
            sub_dct4_strip_c(coef + by * nbw, nbw, src + (by * 4) * ss, ss,
                             pred + (by * 4) * ps, ps);
        return;
    }
    for (int by = 0; by < nbh; by++)
        for (int bx = 0; bx < nbw; bx++)
            y264_sub4x4_dct_c(coef[by * nbw + bx], src + (by * 4) * ss + bx * 4, ss,
                              pred + (by * 4) * ps + bx * 4, ps);
}

void y264_sub_dct4_blocks(dctcoef (*coef)[16], int nbw, int nbh,
                          const pixel *src, int ss, const pixel *pred, int ps)
{
    NLED(dct4_blk, nbw * nbh);
#if Y264_HAVE_NEON || Y264_HAVE_NEON10
    if (dct_have_neon()) {
        y264_sub_dct4_blocks_neon(coef, nbw, nbh, src, ss, pred, ps);
        return;
    }
#endif
#if Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
    Y264_X86_DCT(Y264_ASM_DCT, y264_sub_dct4_blocks,
                 (coef, nbw, nbh, src, ss, pred, ps));
#endif
    y264_sub_dct4_blocks_c(coef, nbw, nbh, src, ss, pred, ps);
}

void y264_add4x4_idct(pixel *dst, int ds, const pixel *pred, int ps,
                      const dctcoef coef[16])
{
    NLED(idct4_blk, 1);
#if Y264_HAVE_NEON || Y264_HAVE_NEON10
    if (dct_have_neon()) { y264_add4x4_idct_neon(dst, ds, pred, ps, coef); return; }
#endif
#if Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
    Y264_X86_DCT(Y264_ASM_DCT, y264_add4x4_idct, (dst, ds, pred, ps, coef));
#endif
    y264_add4x4_idct_c(dst, ds, pred, ps, coef);
}

void y264_sub8x8_dct8(dctcoef coef[64], const pixel *src, int ss,
                      const pixel *pred, int ps)
{
    NLED(dct8_blk, 1);
#if Y264_HAVE_NEON || Y264_HAVE_NEON10
    if (dct_have_neon()) { y264_sub8x8_dct8_neon(coef, src, ss, pred, ps); return; }
#endif
#if Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
    Y264_X86_DCT(Y264_ASM_DCT, y264_sub8x8_dct8, (coef, src, ss, pred, ps));
#endif
    y264_sub8x8_dct8_c(coef, src, ss, pred, ps);
}

void y264_sub_dct8_blocks_c(dctcoef (*coef)[64], int nbw, int nbh,
                            const pixel *src, int ss, const pixel *pred, int ps)
{
    for (int by = 0; by < nbh; by++)
        for (int bx = 0; bx < nbw; bx++)
            y264_sub8x8_dct8_c(coef[by * nbw + bx], src + (by * 8) * ss + bx * 8, ss,
                               pred + (by * 8) * ps + bx * 8, ps);
}

void y264_sub_dct8_blocks(dctcoef (*coef)[64], int nbw, int nbh,
                          const pixel *src, int ss, const pixel *pred, int ps)
{
    NLED(dct8_blk, nbw * nbh);
#if Y264_HAVE_NEON || Y264_HAVE_NEON10
    if (dct_have_neon()) {
        for (int by = 0; by < nbh; by++)
            for (int bx = 0; bx < nbw; bx++)
                y264_sub8x8_dct8_neon(coef[by * nbw + bx],
                                      src + (by * 8) * ss + bx * 8, ss,
                                      pred + (by * 8) * ps + bx * 8, ps);
        return;
    }
#endif
#if Y264_HAVE_AVX512
    if (y264_asm_on(Y264_ASM_DCT) && y264_cpu_tier() >= Y264_TIER_AVX512) {
        y264_sub_dct8_blocks_avx512(coef, nbw, nbh, src, ss, pred, ps);
        return;
    }
#endif
#if Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
    Y264_X86_DCT(Y264_ASM_DCT, y264_sub_dct8_blocks,
                 (coef, nbw, nbh, src, ss, pred, ps));
#endif
    y264_sub_dct8_blocks_c(coef, nbw, nbh, src, ss, pred, ps);
}

void y264_add8x8_idct8(pixel *dst, int ds, const pixel *pred, int ps,
                       const dctcoef coef[64])
{
    NLED(idct8_blk, 1);
#if Y264_HAVE_NEON || Y264_HAVE_NEON10
    if (dct_have_neon()) { y264_add8x8_idct8_neon(dst, ds, pred, ps, coef); return; }
#endif
#if Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
    Y264_X86_DCT(Y264_ASM_DCT, y264_add8x8_idct8, (dst, ds, pred, ps, coef));
#endif
    y264_add8x8_idct8_c(dst, ds, pred, ps, coef);
}

/* 8x8 forward transform, one dimension (ITU-T H.264, the integer 8x8 DCT that
 * pairs with the normative inverse below). Operates on 8 ints in place. */
static void fdct8_1d(const int *s, int *d)
{
    int a0 = s[0] + s[7], a1 = s[1] + s[6], a2 = s[2] + s[5], a3 = s[3] + s[4];
    int a4 = s[0] - s[7], a5 = s[1] - s[6], a6 = s[2] - s[5], a7 = s[3] - s[4];

    int b0 = a0 + a3, b1 = a1 + a2, b2 = a0 - a3, b3 = a1 - a2;
    int b4 = a5 + a6 + ((a4 >> 1) + a4);
    int b5 = a4 - a7 - ((a6 >> 1) + a6);
    int b6 = a4 + a7 - ((a5 >> 1) + a5);
    int b7 = a5 - a6 + ((a7 >> 1) + a7);

    d[0] = b0 + b1;
    d[2] = b2 + (b3 >> 1);
    d[4] = b0 - b1;
    d[6] = (b2 >> 1) - b3;
    d[1] = b4 + (b7 >> 2);
    d[3] = b5 + (b6 >> 2);
    d[5] = b6 - (b5 >> 2);
    d[7] = (b4 >> 2) - b7;
}

/* 8x8 inverse transform, one dimension (normative, 8.5.13.2). */
static void idct8_1d(const int *m, int *r)
{
    int a0 = m[0] + m[4];
    int a4 = m[0] - m[4];
    int a2 = (m[2] >> 1) - m[6];
    int a6 = m[2] + (m[6] >> 1);
    int a1 = -m[3] + m[5] - m[7] - (m[7] >> 1);
    int a3 =  m[1] + m[7] - m[3] - (m[3] >> 1);
    int a5 = -m[1] + m[7] + m[5] + (m[5] >> 1);
    int a7 =  m[3] + m[5] + m[1] + (m[1] >> 1);

    int b0 = a0 + a6, b6 = a0 - a6, b2 = a4 + a2, b4 = a4 - a2;
    int b1 = a1 + (a7 >> 2), b7 = a7 - (a1 >> 2);
    int b3 = a3 + (a5 >> 2), b5 = (a3 >> 2) - a5;

    r[0] = b0 + b7;
    r[7] = b0 - b7;
    r[1] = b2 + b5;
    r[6] = b2 - b5;
    r[2] = b4 + b3;
    r[5] = b4 - b3;
    r[3] = b6 + b1;
    r[4] = b6 - b1;
}

void y264_fdct8x8_c(const dctcoef diff[64], dctcoef coef[64])
{
    int tmp[64];
    for (int i = 0; i < 8; i++) {
        int in[8], out[8];
        for (int j = 0; j < 8; j++) in[j] = diff[i * 8 + j];
        fdct8_1d(in, out);
        for (int j = 0; j < 8; j++) tmp[i * 8 + j] = out[j];
    }
    for (int j = 0; j < 8; j++) {
        int in[8], out[8];
        for (int i = 0; i < 8; i++) in[i] = tmp[i * 8 + j];
        fdct8_1d(in, out);
        for (int i = 0; i < 8; i++) coef[i * 8 + j] = (dctcoef)out[i];
    }
}

void y264_idct8x8_c(const dctcoef coef[64], dctcoef res[64])
{
    int tmp[64];
    for (int i = 0; i < 8; i++) {
        int in[8], out[8];
        for (int j = 0; j < 8; j++) in[j] = coef[i * 8 + j];
        idct8_1d(in, out);
        for (int j = 0; j < 8; j++) tmp[i * 8 + j] = out[j];
    }
    for (int j = 0; j < 8; j++) {
        int in[8], out[8];
        for (int i = 0; i < 8; i++) in[i] = tmp[i * 8 + j];
        idct8_1d(in, out);
        for (int i = 0; i < 8; i++)
            res[i * 8 + j] = (dctcoef)((out[i] + 32) >> 6);
    }
}

void y264_fdct8x8(const dctcoef diff[64], dctcoef coef[64])
{
    NLED(dct8_blk, 1);
#if Y264_HAVE_NEON || Y264_HAVE_NEON10
    if (dct_have_neon()) { y264_fdct8x8_neon(diff, coef); return; }
#endif
#if Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
    Y264_X86_DCT(Y264_ASM_DCT, y264_fdct8x8, (diff, coef));
#endif
    y264_fdct8x8_c(diff, coef);
}

void y264_idct8x8(const dctcoef coef[64], dctcoef res[64])
{
    NLED(idct8_blk, 1);
#if Y264_HAVE_NEON || Y264_HAVE_NEON10
    if (dct_have_neon()) { y264_idct8x8_neon(coef, res); return; }
#endif
#if Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
    Y264_X86_DCT(Y264_ASM_DCT, y264_idct8x8, (coef, res));
#endif
    y264_idct8x8_c(coef, res);
}

/* 8x8 forward-quant multipliers and inverse normAdjust, indexed by qp%6 and the
 * six position categories A..F (8.5.9). Category of a raster position: */
static const int M8[6][6] = {
    { 13107, 12222, 16777, 11428, 20972, 15481 },
    { 11916, 11058, 14980, 10826, 19174, 14290 },
    { 10082,  9675, 12710,  8943, 15978, 11985 },
    {  9362,  8931, 11984,  8228, 14913, 11259 },
    {  8192,  7740, 10486,  7346, 13159,  9777 },
    {  7282,  6830,  9118,  6428, 11570,  8640 },
};
static const int V8[6][6] = {
    { 20, 19, 25, 18, 32, 24 },
    { 22, 21, 28, 19, 35, 26 },
    { 26, 24, 33, 23, 42, 31 },
    { 28, 26, 35, 25, 45, 33 },
    { 32, 30, 40, 28, 51, 38 },
    { 36, 34, 46, 32, 58, 43 },
};

/* 8x8 position->category, precomputed from the A..F region logic (see cat_of);
 * verified byte-identical. Table lookup replaces the branch chain in the hot
 * 8x8 quant/dequant loops. */
static const uint8_t CAT8[64] = {
    0,1,2,1,0,1,2,1,
    1,3,5,3,1,3,5,3,
    2,5,4,5,2,5,4,5,
    1,3,5,3,1,3,5,3,
    0,1,2,1,0,1,2,1,
    1,3,5,3,1,3,5,3,
    2,5,4,5,2,5,4,5,
    1,3,5,3,1,3,5,3
};
static inline int cat8_of(int idx) { return CAT8[idx]; }

/* 8x8 counterparts (see y264_unquant4_mf / y264_dct4_w2). The 8x8 forward quant
 * uses qbits = 16 + qp/6 (one more than 4x4), so the inverse gains a bit; the
 * distortion weights are the 8x8 transform's inverse-squared basis norms (8-bit
 * fixed point) rescaled to the same (pixel^2 * 256 * 25) score units, empirically ratio-1.0 against the
 * exact 8x8 dequant+idct SSD. */
long y264_unquant8_mf(int idx, int qp, const uint8_t *w)
{
    int mf = M8[qp % 6][cat8_of(idx)];
    if (w) mf = (mf * 16 + (w[idx] >> 1)) / w[idx];
    return (long)((1LL << (qp / 6 + 24)) / mf);
}

int y264_dct8_w2(int idx)
{
    /* Inverse-squared basis weights of the spec's 8x8 transform, 8-bit fixed
     * point, by category A..F: 256 * 64 / (|r_i|^2 |r_j|^2), to within one
     * unit, with the row norms |r|^2 = 8 (rows 0, 4), 578/64 (odd rows) and
     * 5 (rows 2, 6). Scaled by 25/64 into score units. */
    static const int W8FIX[6] = { 256, 227, 410, 201, 656, 363 };
    return (W8FIX[cat8_of(idx)] * 25 + 32) / 64;
}

/* Per-QP rows of the trellis prep values, flat CQM. The rdoq prep loops called
 * y264_unquant*_mf / y264_dct*_w2 per coefficient -- an extern call plus a
 * 64-bit divide each -- for values that depend only on (qp, raster position).
 * Rows hold the identical values (built BY those functions), so a prep loop is
 * two indexed loads. Scaling-matrix streams keep the per-call path (w folds
 * into the divide). Warmed at open (y264_transform_warm_statics); the acquire
 * load + pthread_once fallback keeps any pre-warm caller race-free. */
#define UROW_QPS (52 + Y264_QP_BD_OFFSET)
static int  mf4_rows[UROW_QPS][16];
static int  mf8_rows[6][64];            /* flat-CQM 8x8 mf, by qp%6 */
static int  dq4_rows[6][16];            /* flat-CQM 4x4 dequant scale, by qp%6 */
static int  dq8_rows[6][64];            /* flat-CQM 8x8 dequant scale, by qp%6 */
static long u4_rows[UROW_QPS][16];
static long u8_rows[UROW_QPS][64];
static int  w24_row[16];
static int  w28_row[64];
/* The same four rows permuted into zig-zag scan order. The RDOQ trellis reads
 * every one of its per-position operands in scan order, and this permutation
 * is a compile-time constant, so the scan-order rows are built once at open
 * and the trellis prep reads them straight instead of gathering through
 * ZIGZAG per coefficient. */
static long u4z_rows[UROW_QPS][16];
static long u8z_rows[UROW_QPS][64];
static int  w24z_row[16];
static int  w28z_row[64];
static pthread_once_t urows_once = PTHREAD_ONCE_INIT;
static int urows_ready;
static void urows_build(void)
{
    for (int qp = 0; qp < UROW_QPS; qp++) {
        for (int i = 0; i < 16; i++) mf4_rows[qp][i] = y264_mf4_at(i, qp);
        for (int i = 0; i < 16; i++) u4_rows[qp][i] = y264_unquant4_mf(i, qp, NULL);
        for (int i = 0; i < 64; i++) u8_rows[qp][i] = y264_unquant8_mf(i, qp, NULL);
    }
    for (int m = 0; m < 6; m++) {
        for (int i = 0; i < 64; i++) mf8_rows[m][i] = M8[m][cat8_of(i)];
        for (int i = 0; i < 16; i++) dq4_rows[m][i] = 16 * V[m][cat_of(i)];
        for (int i = 0; i < 64; i++) dq8_rows[m][i] = 16 * V8[m][cat8_of(i)];
    }
    for (int i = 0; i < 16; i++) w24_row[i] = y264_dct4_w2(i);
    for (int i = 0; i < 64; i++) w28_row[i] = y264_dct8_w2(i);
    for (int qp = 0; qp < UROW_QPS; qp++) {
        for (int k = 0; k < 16; k++) u4z_rows[qp][k] = u4_rows[qp][y264_zigzag4[k]];
        for (int k = 0; k < 64; k++) u8z_rows[qp][k] = u8_rows[qp][y264_zigzag8[k]];
    }
    for (int k = 0; k < 16; k++) w24z_row[k] = w24_row[y264_zigzag4[k]];
    for (int k = 0; k < 64; k++) w28z_row[k] = w28_row[y264_zigzag8[k]];
    __atomic_store_n(&urows_ready, 1, __ATOMIC_RELEASE);
}
static inline void urows_ensure(void)
{
    if (!__atomic_load_n(&urows_ready, __ATOMIC_ACQUIRE))
        pthread_once(&urows_once, urows_build);
}
const int *y264_mf4_row(int qp)
{
    urows_ensure();
    return mf4_rows[qp < 0 ? 0 : (qp >= UROW_QPS ? UROW_QPS - 1 : qp)];
}
const long *y264_unquant4_row(int qp)
{
    urows_ensure();
    return u4_rows[qp < 0 ? 0 : (qp >= UROW_QPS ? UROW_QPS - 1 : qp)];
}
const long *y264_unquant8_row(int qp)
{
    urows_ensure();
    return u8_rows[qp < 0 ? 0 : (qp >= UROW_QPS ? UROW_QPS - 1 : qp)];
}
const int *y264_dct4_w2_row(void) { urows_ensure(); return w24_row; }
const int *y264_dct8_w2_row(void) { urows_ensure(); return w28_row; }
const long *y264_unquant4_row_zz(int qp)
{
    urows_ensure();
    return u4z_rows[qp < 0 ? 0 : (qp >= UROW_QPS ? UROW_QPS - 1 : qp)];
}
const long *y264_unquant8_row_zz(int qp)
{
    urows_ensure();
    return u8z_rows[qp < 0 ? 0 : (qp >= UROW_QPS ? UROW_QPS - 1 : qp)];
}
const int *y264_dct4_w2_row_zz(void) { urows_ensure(); return w24z_row; }
const int *y264_dct8_w2_row_zz(void) { urows_ensure(); return w28z_row; }
static inline const int *mf8_row(int m) { urows_ensure(); return mf8_rows[m]; }
static inline const int *dq4_row(int m) { urows_ensure(); return dq4_rows[m]; }
static inline const int *dq8_row(int m) { urows_ensure(); return dq8_rows[m]; }
static inline const int *mf4_row_i(int qp) { return y264_mf4_row(qp); }

/* Flat-CQM forward quant, the C path for both block sizes. The multiplier is a
 * function of (qp%6, raster position) only, so it comes from a per-QP row: the
 * old form's M[m][cat_of(idx)] double indirection was what stopped the loop
 * vectorizing (the numbers are identical -- the rows are built from the same
 * expression). The scaling-matrix streams keep their per-coefficient divide. */
static void quant4_flat(const dctcoef coef[16], dctcoef lev[16],
                        const int *mfr, int f, int qbits)
{
    for (int idx = 0; idx < 16; idx++) {
        int c = coef[idx];
        int a = (c < 0) ? -c : c;
        int q = (int)(((int64_t)a * mfr[idx] + f) >> qbits);
        lev[idx] = (dctcoef)((c < 0) ? -q : q);
    }
}

static void quant8_flat(const dctcoef coef[64], dctcoef lev[64],
                        const int *mfr, int f, int qbits)
{
    for (int idx = 0; idx < 64; idx++) {
        int c = coef[idx];
        int a = (c < 0) ? -c : c;
        int q = (int)(((int64_t)a * mfr[idx] + f) >> qbits);
        lev[idx] = (dctcoef)((c < 0) ? -q : q);
    }
}

/* Experimental deadzone override, in 1/64-of-step units (rounding bias =
 * dz/64; the JM default this encoder ships is intra 64/3 = 21.33, inter
 * 64/6 = 10.67). -1 = unset: the
 * exact legacy expression (byte-identical, NEON fast path allowed). */
static int dz64_of(int intra)
{
    static int vi = -2, vp = -2;
    if (vi == -2) {
        const char *e = y264_env("Y264_DZ_INTRA"); int a = e ? atoi(e) : -1;
        e = y264_env("Y264_DZ_INTER");             vp = e ? atoi(e) : -1;
        vi = a;
    }
    return intra ? vi : vp;
}

int y264_quant_inter_bias(int qbits)
{
    int dz = dz64_of(0);
    return dz >= 0 ? (int)(((int64_t)dz << qbits) >> 6) : (1 << qbits) / 6;
}

/* The 4x4 luma DC levels of an Intra16x16 (and 4:4:4 chroma-as-luma)
 * macroblock. The DC Hadamard above is unnormalised (a flat block's DC sum
 * comes out 16 times the block DC), and the decoder's DC scaling expects
 * levels from HALF that sum, so the quantiser takes one more bit of shift
 * than a 4x4 AC coefficient does -- the same step the 4:2:2 chroma DC below
 * takes for its 2x4 transform. Until 2026-09-27 the shift was one bit short:
 * every Intra16x16 DC level came out twice its size, the macroblock
 * reconstructed to a DC error of the whole residual, and the mode decision,
 * pricing that distortion honestly, almost never chose Intra16x16. */

void y264_transform_warm_statics(void)
{
    (void)dz64_of(0); (void)dz64_of(1);
    urows_ensure();             /* trellis prep rows: built before threads spawn */
    fldperm_build();            /* and the field-scan remaps, for the same reason */
}

/* Forward 8x8 quant with an explicit rounding bias f64 (1/64-of-step units).
 * f64 = 32 is round-to-nearest, the seed the 8x8 trellis starts from. */
void y264_quant_8x8_f64(const dctcoef coef[64], dctcoef lev[64], int qp, int f64,
                        const uint8_t *w)
{
    NLED(q8_blk, 1);
    int qbits = 16 + qp / 6;
    int m = qp % 6;
    int f = (int)(((int64_t)f64 << qbits) >> 6);
#if Y264_HAVE_NEON || Y264_HAVE_NEON10
    if (!w && qnt_have_neon()) { quant8_fk_n(coef, lev, 1, qp, f, mf8_row(m)); return; }
#endif
#if Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
#if Y264_HAVE_AVX512
    if (!w && qnt_x86_tier() >= Y264_TIER_AVX512) {
        y264_quant_8x8_f_n_avx512(coef, lev, 1, qp, f, mf8_row(m));
        return;
    }
#endif
    if (!w) Y264_X86_DCT(Y264_ASM_QUANT, y264_quant_8x8_f, (coef, lev, qp, f, mf8_row(m)));
#endif
    if (!w) { quant8_flat(coef, lev, mf8_row(m), f, qbits); return; }
    for (int idx = 0; idx < 64; idx++) {
        /* A scaling matrix divides the dequant step by 16/w, so the forward
 * multiplier is scaled by 16/w (rounded). w == 16 reproduces mf. */
        int mf = (M8[m][cat8_of(idx)] * 16 + (w[idx] >> 1)) / w[idx];
        int c = coef[idx];
        int a = (c < 0) ? -c : c;
        int q = (int)(((int64_t)a * mf + f) >> qbits);
        lev[idx] = (dctcoef)((c < 0) ? -q : q);
    }
}

void y264_quant_8x8(const dctcoef coef[64], dctcoef lev[64], int qp, int intra,
                    const uint8_t *w)
{
    NLED(q8_blk, 1);
    int dz = dz64_of(intra);
    if (dz >= 0) { y264_quant_8x8_f64(coef, lev, qp, dz, w); return; }
    int qbits = 16 + qp / 6;
    int m = qp % 6;
    int f = (1 << qbits) / (intra ? 3 : 6);
#if Y264_HAVE_NEON || Y264_HAVE_NEON10
    if (!w && qnt_have_neon()) { quant8_fk_n(coef, lev, 1, qp, f, mf8_row(m)); return; }
#endif
#if Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
#if Y264_HAVE_AVX512
    if (!w && qnt_x86_tier() >= Y264_TIER_AVX512) {
        y264_quant_8x8_f_n_avx512(coef, lev, 1, qp, f, mf8_row(m));
        return;
    }
#endif
    if (!w) Y264_X86_DCT(Y264_ASM_QUANT, y264_quant_8x8_f, (coef, lev, qp, f, mf8_row(m)));
#endif
    if (!w) { quant8_flat(coef, lev, mf8_row(m), f, qbits); return; }
    for (int idx = 0; idx < 64; idx++) {
        /* A scaling matrix divides the dequant step by 16/w, so the forward
 * multiplier is scaled by 16/w (rounded). w == 16 reproduces mf. */
        int mf = (M8[m][cat8_of(idx)] * 16 + (w[idx] >> 1)) / w[idx];
        int c = coef[idx];
        int a = (c < 0) ? -c : c;
        int q = (int)(((int64_t)a * mf + f) >> qbits);
        lev[idx] = (dctcoef)((c < 0) ? -q : q);
    }
}

/* Out of line, so the dispatcher below needs no frame. */
static __attribute__((noinline)) void dequant_8x8_slow(const dctcoef lev[64], dctcoef coef[64],
                                                       int qp, const uint8_t *w)
{
    int m = qp % 6;
    int shift = qp / 6;
#if Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
    if (!w) Y264_X86_DCT(Y264_ASM_QUANT, y264_dequant_8x8, (lev, coef, qp, dq8_row(m)));
#endif
    const int *V8m = V8[m];
    if (qp >= 36) {                 /* qp>=36 <=> shift>=6, so shift-6 >= 0 */
        int mul = 1 << (shift - 6);
        for (int idx = 0; idx < 64; idx++) {
            int ls = (w ? w[idx] : 16) * V8m[cat8_of(idx)];
            coef[idx] = (dctcoef)((lev[idx] * ls) * mul);
        }
    } else {
        int rnd = 1 << (5 - shift), sh = 6 - shift;
        for (int idx = 0; idx < 64; idx++) {
            int ls = (w ? w[idx] : 16) * V8m[cat8_of(idx)];
            coef[idx] = (dctcoef)((lev[idx] * ls + rnd) >> sh);
        }
    }
}

void y264_dequant_8x8(const dctcoef lev[64], dctcoef coef[64], int qp,
                      const uint8_t *w)
{
    NLED(dq8_blk, 1);
#if Y264_HAVE_NEON || Y264_HAVE_NEON10
    if (!w && qnt_have_neon()) { y264_dequant_8x8_neon(lev, coef, qp, dq8_row(qp % 6)); return; }
#endif
#if Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
    /* cached state only: detecting the CPU and building the rows is the slow path's job */
    if (!w && atomic_load_explicit(&y264_cpu_ready_, memory_order_acquire)
        && __atomic_load_n(&urows_ready, __ATOMIC_ACQUIRE)
        && !(y264_asm_off_ & Y264_ASM_QUANT)) {
        int tier = y264_cpu_tier_of(y264_cpu_cached_);
#if Y264_HAVE_AVX2 || Y264_HAVE_AVX2_10
        if (tier >= Y264_TIER_AVX2) { y264_dequant_8x8_avx2(lev, coef, qp, dq8_rows[qp % 6]); return; }
#endif
        if (tier >= Y264_TIER_SSE4) { y264_dequant_8x8_sse4(lev, coef, qp, dq8_rows[qp % 6]); return; }
    }
#endif
    dequant_8x8_slow(lev, coef, qp, w);
}

void y264_hadamard4x4(const dctcoef in[16], dctcoef out[16])
{
    NLED(dcxf_blk, 1);
    int tmp[16];
    for (int i = 0; i < 4; i++) {
        const dctcoef *d = in + i * 4;
        int a0 = d[0] + d[2];
        int a1 = d[1] + d[3];
        int a2 = d[0] - d[2];
        int a3 = d[1] - d[3];
        tmp[i * 4 + 0] = a0 + a1;
        tmp[i * 4 + 1] = a2 + a3;
        tmp[i * 4 + 2] = a2 - a3;
        tmp[i * 4 + 3] = a0 - a1;
    }
    for (int j = 0; j < 4; j++) {
        int a0 = tmp[0 * 4 + j] + tmp[2 * 4 + j];
        int a1 = tmp[1 * 4 + j] + tmp[3 * 4 + j];
        int a2 = tmp[0 * 4 + j] - tmp[2 * 4 + j];
        int a3 = tmp[1 * 4 + j] - tmp[3 * 4 + j];
        out[0 * 4 + j] = (dctcoef)(a0 + a1);
        out[1 * 4 + j] = (dctcoef)(a2 + a3);
        out[2 * 4 + j] = (dctcoef)(a2 - a3);
        out[3 * 4 + j] = (dctcoef)(a0 - a1);
    }
}

/* ---- zig-zag scan kernels (see transform.h) ---------------------------- */

/* 4x4 stays C on aarch64 on purpose: a TBL form of this measured 0.87x --
 * clang already vectorizes sixteen gathers as well as one permute plus the
 * widening pair. The x86 tiers have a kernel (two shuffles; see
 * y264_zz4_groups), dispatched below. */
void y264_zigzag_abs_4x4_c(int out[16], const dctcoef in[16])
{
    for (int k = 0; k < 16; k++) {
        int v = in[y264_zigzag4[k]];
        out[k] = v < 0 ? -v : v;
    }
}

void y264_zigzag_abs_4x4(int out[16], const dctcoef in[16])
{
#if Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
    Y264_X86_DCT(Y264_ASM_SCAN, y264_zigzag_abs_4x4, (out, in));
#endif
    y264_zigzag_abs_4x4_c(out, in);
}

void y264_zigzag_abs_8x8_c(int out[64], const dctcoef in[64])
{
    for (int k = 0; k < 64; k++) {
        int v = in[y264_zigzag8[k]];
        out[k] = v < 0 ? -v : v;
    }
}

/* raster index -> frame-scan position, the inverse of y264_zigzag8 */
static const uint8_t zigzag8_pos[64] = {
     0,  1,  5,  6, 14, 15, 27, 28,  2,  4,  7, 13, 16, 26, 29, 42,
     3,  8, 12, 17, 25, 30, 41, 43,  9, 11, 18, 24, 31, 40, 44, 53,
    10, 19, 23, 32, 39, 45, 52, 54, 20, 22, 33, 38, 46, 51, 55, 60,
    21, 34, 37, 47, 50, 56, 59, 61, 35, 36, 48, 49, 57, 58, 62, 63
};

void y264_scan_mask_8x8_c(const dctcoef lev[64], uint64_t *omsk, int *obig)
{
    uint64_t msk = 0;
    int big = 0;
    for (int k = 0; k < 64; k++) big |= lev[k] > 1 || lev[k] < -1;
    for (int r = 0; r < 64; r += 8) {
        uint64_t w[sizeof(dctcoef)], any = 0;   /* one row, eight coefficients */
        memcpy(w, lev + r, sizeof w);
        for (size_t i = 0; i < sizeof(dctcoef); i++) any |= w[i];
        if (!any) continue;
        for (int k = r; k < r + 8; k++)
            msk |= (uint64_t)(lev[k] != 0) << zigzag8_pos[k];
    }
    *omsk = msk;
    *obig = big;
}

void y264_zigzag_scan_4x4_c(dctcoef out[16], const dctcoef in[16],
                            uint32_t *omsk, int *obig)
{
    uint32_t msk = 0;
    int big = 0;
    for (int k = 0; k < 16; k++) {
        dctcoef v = in[y264_zigzag4[k]];
        out[k] = v;
        msk |= (uint32_t)(v != 0) << k;
        big |= (unsigned)(v + 1) > 2u;
    }
    *omsk = msk;
    *obig = big;
}

void y264_zigzag_abs_8x8(int out[64], const dctcoef in[64])
{
#if Y264_HAVE_NEON || Y264_HAVE_NEON10
    if (scan_have_neon()) { y264_zigzag_abs_8x8_neon(out, in); return; }
#endif
#if Y264_HAVE_AVX512
    if (y264_asm_on(Y264_ASM_SCAN)) {
        int tier = y264_cpu_tier();
        if (tier >= Y264_TIER_AVX512) { y264_zigzag_abs_8x8_avx512(out, in); return; }
        if (tier >= Y264_TIER_AVX2) { y264_zigzag_abs_8x8_avx2(out, in); return; }
        if (tier >= Y264_TIER_SSE4) { y264_zigzag_abs_8x8_sse4(out, in); return; }
    }
#elif Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
    Y264_X86_DCT(Y264_ASM_SCAN, y264_zigzag_abs_8x8, (out, in));
#endif
    y264_zigzag_abs_8x8_c(out, in);
}

void y264_scan_mask_8x8(const dctcoef lev[64], uint64_t *omsk, int *obig)
{
#if Y264_HAVE_NEON || Y264_HAVE_NEON10
    if (scan_have_neon()) { y264_scan_mask_8x8_neon(lev, omsk, obig); return; }
#endif
#if Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
    Y264_X86_DCT(Y264_ASM_SCAN, y264_scan_mask_8x8, (lev, omsk, obig));
#endif
    y264_scan_mask_8x8_c(lev, omsk, obig);
}

void y264_zigzag_scan_4x4(dctcoef out[16], const dctcoef in[16],
                          uint32_t *omsk, int *obig)
{
#if Y264_HAVE_NEON || Y264_HAVE_NEON10
    if (scan_have_neon()) { y264_zigzag_scan_4x4_neon(out, in, omsk, obig); return; }
#endif
#if Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
    Y264_X86_DCT(Y264_ASM_SCAN, y264_zigzag_scan_4x4, (out, in, omsk, obig));
#endif
    y264_zigzag_scan_4x4_c(out, in, omsk, obig);
}

void y264_hadamard2x2(const dctcoef in[4], dctcoef out[4])
{
    NLED(dcxf_blk, 1);
    int a = in[0] + in[1];
    int b = in[2] + in[3];
    int c = in[0] - in[1];
    int d = in[2] - in[3];
    out[0] = (dctcoef)(a + b);
    out[1] = (dctcoef)(c + d);
    out[2] = (dctcoef)(a - b);
    out[3] = (dctcoef)(c - d);
}

/* 4:2:2 chroma DC transform (8.5.11.1): 2-point horizontal across the 2 columns,
 * then 4-point vertical down the 4 rows. Input/output are raster [row*2+col],
 * row 0..3, col 0..1. Self-inverse up to x8. */
void y264_chroma422_dc(const dctcoef in[8], dctcoef out[8])
{
    int t[4][2];
    for (int r = 0; r < 4; r++) {
        int a = in[r * 2 + 0], b = in[r * 2 + 1];
        t[r][0] = a + b;
        t[r][1] = a - b;
    }
    for (int j = 0; j < 2; j++) {
        int z0 = t[0][j] + t[2][j];
        int z1 = t[0][j] - t[2][j];
        int z2 = t[1][j] - t[3][j];
        int z3 = t[1][j] + t[3][j];
        out[0 * 2 + j] = (dctcoef)(z0 + z3);
        out[1 * 2 + j] = (dctcoef)(z1 + z2);
        out[2 * 2 + j] = (dctcoef)(z1 - z2);
        out[3 * 2 + j] = (dctcoef)(z0 - z3);
    }
}

/* 4:2:2 chroma DC inverse scaling (8.5.11.2). qP is the chroma qP; qP_DC = qP+3.
 * Net normalization is >>6 (the 4-point vertical adds a bit of gain over the
 * 4:2:0 2x2 case), split into a rounded-right-shift / left-shift pair. */
void y264_dequant_dc_chroma422(const dctcoef f[8], dctcoef out[8], int qp, int w0)
{
    NLED(dq4_blk, 1);
    int qp_dc = qp + 3;
    int m = qp_dc % 6;
    int shift = qp_dc / 6;
    int ls = w0 * V[m][0];
    for (int k = 0; k < 8; k++) {
        int d;
        if (qp_dc >= 36)
            d = (f[k] * ls) * (1 << (shift - 6));
        else
            d = (f[k] * ls + (1 << (5 - shift))) >> (6 - shift);
        out[k] = (dctcoef)d;
    }
}

/* Forward quant for 4:2:2 chroma DC. Non-normative (only the inverse above is
 * gated by recon-match); mirrors the 4:2:0 chroma-DC quant with qP_DC = qP+3 and
 * one extra shift for the larger (x8) transform gain. */
void y264_quant_dc_chroma422(const dctcoef f[8], dctcoef lev[8], int qp, int intra,
                             int w0, int lev_max)
{
    NLED(qdc_blk, 1);
    int qp_dc = qp + 3;
    int qbits = 15 + qp_dc / 6;
    int m = qp_dc % 6;
    int mf = (MF[m][0] * 16 + (w0 >> 1)) / w0;
    int fdz = (1 << qbits) / (intra ? 3 : 6);
    for (int k = 0; k < 8; k++) {
        int c = f[k];
        int a = (c < 0) ? -c : c;
        int q = (int)(((int64_t)a * mf + 4 * fdz) >> (qbits + 2));
        lev[k] = (dctcoef)((c < 0) ? -q : q);
    }
    cap_levels(lev, 8, lev_max);
}

int y264_chroma_qp(int qp_luma, int chroma_qp_index_offset)
{
    static const int map[22] = {
        29, 30, 31, 32, 32, 33, 34, 34, 35, 35, 36,
        36, 37, 37, 37, 38, 38, 38, 39, 39, 39, 39
    };
    int qpi = qp_luma + chroma_qp_index_offset;
    /* Clip3(-QpBdOffsetC, 51, qPi). QpBdOffsetC = 6*(BD-8) = 0 at 8-bit. */
    if (qpi < -Y264_QP_BD_OFFSET) qpi = -Y264_QP_BD_OFFSET;
    if (qpi > 51) qpi = 51;
    return (qpi < 30) ? qpi : map[qpi - 30];
}

/* Forward 4x4 quant with an explicit rounding bias f64 (1/64-of-step units).
 * f64 = 32 is round-to-nearest, the seed the 4x4 trellis starts from. */
void y264_quant_4x4_f64(const dctcoef coef[16], dctcoef lev[16], int qp, int f64,
                        const uint8_t *w)
{
    NLED(q4_blk, 1);
    int qbits = 15 + qp / 6;
    int m = qp % 6;
    int f = (int)(((int64_t)f64 << qbits) >> 6);
#if Y264_HAVE_NEON || Y264_HAVE_NEON10
    if (!w && qnt_have_neon()) { quant4_fk(coef, lev, qp, f, mf4_row_i(qp)); return; }
#endif
#if Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
    if (!w) Y264_X86_DCT(Y264_ASM_QUANT, y264_quant_4x4_f, (coef, lev, qp, f, mf4_row_i(qp)));
#endif
    if (!w) { quant4_flat(coef, lev, mf4_row_i(qp), f, qbits); return; }
    for (int idx = 0; idx < 16; idx++) {
        int mf = (MF[m][cat_of(idx)] * 16 + (w[idx] >> 1)) / w[idx];
        int c = coef[idx];
        int a = (c < 0) ? -c : c;
        int q = (int)(((int64_t)a * mf + f) >> qbits);
        lev[idx] = (dctcoef)((c < 0) ? -q : q);
    }
}

static void quant_4x4_raw(const dctcoef coef[16], dctcoef lev[16], int qp, int intra,
                    const uint8_t *w)
{
    NLED(q4_blk, 1);
    int dz = dz64_of(intra);
    if (dz >= 0) { y264_quant_4x4_f64(coef, lev, qp, dz, w); return; }
#if Y264_HAVE_NEON || Y264_HAVE_NEON10
    if (!w && qnt_have_neon()) {
        quant4_fk(coef, lev, qp, (1 << (15 + qp / 6)) / (intra ? 3 : 6), mf4_row_i(qp));
        return;
    }
#endif
#if Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
    if (!w) Y264_X86_DCT(Y264_ASM_QUANT, y264_quant_4x4, (coef, lev, qp, intra, mf4_row_i(qp)));
#endif
    int qbits = 15 + qp / 6;
    int m = qp % 6;
    int f = (1 << qbits) / (intra ? 3 : 6);
    if (!w) { quant4_flat(coef, lev, mf4_row_i(qp), f, qbits); return; }
    for (int idx = 0; idx < 16; idx++) {
        int mf = (MF[m][cat_of(idx)] * 16 + (w[idx] >> 1)) / w[idx];
        int c = coef[idx];
        int a = (c < 0) ? -c : c;
        int q = (int)(((int64_t)a * mf + f) >> qbits);
        lev[idx] = (dctcoef)((c < 0) ? -q : q);
    }
}

/* n consecutive 8x8 blocks, likewise; block k is exactly
 * y264_quant_8x8(coef + 64k, lev + 64k, ...). */
void y264_quant_8x8_n(const dctcoef *coef, dctcoef *lev, int n, int qp, int intra,
                      const uint8_t *w)
{
#if Y264_HAVE_NEON || Y264_HAVE_NEON10
    if (!w && dz64_of(intra) < 0 && qnt_have_neon()) {
        int qbits = 16 + qp / 6;
        int f = (1 << qbits) / (intra ? 3 : 6);
        const int *mfr = mf8_row(qp % 6);
        quant8_fk_n(coef, lev, n, qp, f, mfr);
        return;
    }
#endif
#if Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
    if (!w && dz64_of(intra) < 0) {
        int tier = qnt_x86_tier();
        if (tier >= Y264_TIER_SSE4) {
            int qbits = 16 + qp / 6;
            int f = (1 << qbits) / (intra ? 3 : 6);
            const int *mfr = mf8_row(qp % 6);
#if Y264_HAVE_AVX512
            if (tier >= Y264_TIER_AVX512) {
                y264_quant_8x8_f_n_avx512(coef, lev, n, qp, f, mfr);
                return;
            }
#endif
#if Y264_HAVE_AVX2 || Y264_HAVE_AVX2_10
            if (tier >= Y264_TIER_AVX2) {
                y264_quant_8x8_f_n_avx2(coef, lev, n, qp, f, mfr);
                return;
            }
#endif
            y264_quant_8x8_f_n_sse4(coef, lev, n, qp, f, mfr);
            return;
        }
    }
#endif
    for (int k = 0; k < n; k++)
        y264_quant_8x8(coef + 64 * k, lev + 64 * k, qp, intra, w);
}

/* n consecutive 4x4 blocks, the dispatch resolved once for all of them.
 * Block k is exactly y264_quant_4x4(coef + 16k, lev + 16k, ...). */
void y264_quant_4x4_n(const dctcoef *coef, dctcoef *lev, int n, int qp, int intra,
                      const uint8_t *w, int lev_max)
{
#if Y264_HAVE_NEON || Y264_HAVE_NEON10
    if (!w && !lev_max && dz64_of(intra) < 0 && qnt_have_neon()) {
        int qbits = 15 + qp / 6;
        int f = (1 << qbits) / (intra ? 3 : 6);
        const int *mfr = mf4_row_i(qp);
        quant4_fk_n(coef, lev, n, qp, f, mfr);
        return;
    }
#endif
#if Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
    if (!w && !lev_max && dz64_of(intra) < 0) {
        int tier = qnt_x86_tier();
        if (tier >= Y264_TIER_SSE4) {
            int qbits = 15 + qp / 6;
            int f = (1 << qbits) / (intra ? 3 : 6);
            const int *mfr = mf4_row_i(qp);
#if Y264_HAVE_AVX2 || Y264_HAVE_AVX2_10
            if (tier >= Y264_TIER_AVX2) {
                y264_quant_4x4_f_n_avx2(coef, lev, n, qp, f, mfr);
                return;
            }
#endif
            y264_quant_4x4_f_n_sse4(coef, lev, n, qp, f, mfr);
            return;
        }
    }
#endif
    for (int k = 0; k < n; k++)
        y264_quant_4x4(coef + 16 * k, lev + 16 * k, qp, intra, w, lev_max);
}

/* The same for the explicit-bias quantiser (y264_quant_4x4_f64), flat
 * matrices: the trellis seed, batched. */
int y264_quant_4x4_acf_n(const dctcoef *coef, dctcoef *lev, int n, int qp, int f64,
                         dctcoef *dc, int *nz)
{
#if Y264_HAVE_NEON || Y264_HAVE_NEON10
    if (qnt_have_neon()) {
        int qbits = 15 + qp / 6;
        int f = (int)(((int64_t)f64 << qbits) >> 6);
        return quant4_ac_fk(coef, lev, n, qp, f, mf4_row_i(qp), dc, nz);
    }
#endif
#if Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
    {
        int tier = qnt_x86_tier();
        if (tier >= Y264_TIER_SSE4) {
            int qbits = 15 + qp / 6;
            int f = (int)(((int64_t)f64 << qbits) >> 6);
#if Y264_HAVE_AVX2 || Y264_HAVE_AVX2_10
            if (tier >= Y264_TIER_AVX2)
                return y264_quant_4x4_ac_f_avx2(coef, lev, n, qp, f, mf4_row_i(qp),
                                                dc, nz);
#endif
            return y264_quant_4x4_ac_f_sse4(coef, lev, n, qp, f, mf4_row_i(qp),
                                            dc, nz);
        }
    }
#endif
    int any = 0;
    for (int k = 0; k < n; k++) {
        y264_quant_4x4_f64(coef + 16 * k, lev + 16 * k, qp, f64, NULL);
        dc[k] = coef[16 * k];
        lev[16 * k] = 0;
        int c = 0;
        for (int i = 1; i < 16; i++) c += lev[16 * k + i] != 0;
        nz[k] = c;
        any |= c;
    }
    return any;
}

int y264_quant_4x4_ac_n(const dctcoef *coef, dctcoef *lev, int n, int qp,
                        const uint8_t *w, int lev_max, dctcoef *dc, int *nz)
{
#if Y264_HAVE_NEON || Y264_HAVE_NEON10
    if (!w && !lev_max && dz64_of(0) < 0 && qnt_have_neon()) {
        int qbits = 15 + qp / 6;
        return quant4_ac_fk(coef, lev, n, qp, (1 << qbits) / 6, mf4_row_i(qp),
                            dc, nz);
    }
#endif
#if Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
    if (!w && !lev_max && dz64_of(0) < 0) {
        int tier = qnt_x86_tier();
        if (tier >= Y264_TIER_SSE4) {
            int qbits = 15 + qp / 6;
            int f = (1 << qbits) / 6;
#if Y264_HAVE_AVX2 || Y264_HAVE_AVX2_10
            if (tier >= Y264_TIER_AVX2)
                return y264_quant_4x4_ac_f_avx2(coef, lev, n, qp, f, mf4_row_i(qp),
                                                dc, nz);
#endif
            return y264_quant_4x4_ac_f_sse4(coef, lev, n, qp, f, mf4_row_i(qp),
                                            dc, nz);
        }
    }
#endif
    y264_quant_4x4_n(coef, lev, n, qp, 0, w, lev_max);
    int any = 0;
    for (int k = 0; k < n; k++) {
        dc[k] = coef[16 * k];
        lev[16 * k] = 0;
        int c = 0;
        for (int i = 1; i < 16; i++) c += lev[16 * k + i] != 0;
        nz[k] = c;
        any |= c;
    }
    return any;
}

void y264_dequant_4x4(const dctcoef lev[16], dctcoef coef[16], int qp,
                      const uint8_t *w)
{
    NLED(dq4_blk, 1);
#if Y264_HAVE_NEON || Y264_HAVE_NEON10
    if (!w && qnt_have_neon()) { y264_dequant_4x4_neon(lev, coef, qp, dq4_row(qp % 6)); return; }
#endif
#if Y264_HAVE_SSE4 || Y264_HAVE_SSE4_10
    if (!w) Y264_X86_DCT(Y264_ASM_QUANT, y264_dequant_4x4, (lev, coef, qp, dq4_row(qp % 6)));
#endif
    int m = qp % 6;
    int shift = qp / 6;
    const int *Vm = V[m];
    /* Hoist the loop-invariant shift branch into two tight loops, one per
 * case. Multiply by (1<<..) rather than left-shift: the
 * operand can be negative, and a signed left shift of a negative value is
 * undefined behaviour in C. Byte-identical to the per-element form. */
    if (shift >= 4) {
        int mul = 1 << (shift - 4);
        for (int idx = 0; idx < 16; idx++) {
            int ls = (w ? w[idx] : 16) * Vm[cat_of(idx)];
            coef[idx] = (dctcoef)((lev[idx] * ls) * mul);
        }
    } else {
        int rnd = 1 << (3 - shift), sh = 4 - shift;
        for (int idx = 0; idx < 16; idx++) {
            int ls = (w ? w[idx] : 16) * Vm[cat_of(idx)];
            coef[idx] = (dctcoef)((lev[idx] * ls + rnd) >> sh);
        }
    }
}

void y264_quant_dc_luma(const dctcoef had[16], dctcoef lev[16], int qp, int intra,
                        int w0, int lev_max)
{
    NLED(qdc_blk, 1);
    int qbits = 15 + qp / 6;
    int m = qp % 6;
    int mf = (MF[m][0] * 16 + (w0 >> 1)) / w0;
    int f = (1 << qbits) / (intra ? 3 : 6);
    for (int idx = 0; idx < 16; idx++) {
        int c = had[idx];
        int a = (c < 0) ? -c : c;
        int q = (int)(((int64_t)a * mf + 4 * (int64_t)f) >> (qbits + 2));
        lev[idx] = (dctcoef)((c < 0) ? -q : q);
    }
    cap_levels(lev, 16, lev_max);
}

void y264_dequant_dc_luma(const dctcoef lev[16], dctcoef out[16], int qp, int w0)
{
    NLED(dq4_blk, 1);
    int m = qp % 6;
    int shift = qp / 6;
    int ls = w0 * V[m][0];
    for (int idx = 0; idx < 16; idx++) {
        int l = lev[idx];
        int d;
        if (qp >= 36)
            d = (l * ls) * (1 << (shift - 6));
        else
            d = (l * ls + (1 << (5 - shift))) >> (6 - shift);
        out[idx] = (dctcoef)d;
    }
}

void y264_quant_dc_chroma(const dctcoef had[4], dctcoef lev[4], int qp, int intra,
                          int w0, int lev_max)
{
    NLED(qdc_blk, 1);
    int qbits = 15 + qp / 6;
    int m = qp % 6;
    int mf = (MF[m][0] * 16 + (w0 >> 1)) / w0;
    int f = (1 << qbits) / (intra ? 3 : 6);
    for (int idx = 0; idx < 4; idx++) {
        int c = had[idx];
        int a = (c < 0) ? -c : c;
        int q = (int)(((int64_t)a * mf + 2 * f) >> (qbits + 1));
        lev[idx] = (dctcoef)((c < 0) ? -q : q);
    }
    cap_levels(lev, 4, lev_max);
}

/* 4:2:0 chroma DC round trip in one call: the 2x2 Hadamard, the DC quant,
 * then the decoder's inverse (Hadamard and scale) for the reconstruction.
 * Bit-exact with hadamard2x2 + quant_dc_chroma + hadamard2x2 +
 * dequant_dc_chroma; an all-zero level set skips the inverse (it is zero). */
int y264_chroma_dc420_rt(const dctcoef dc[4], dctcoef lev[4], dctcoef rdc[4], int qp,
                         int intra, int w0, int lev_max)
{
    int qbits = 15 + qp / 6;
    int m = qp % 6;
    int mf = w0 == 16 ? MF[m][0] : (MF[m][0] * 16 + (w0 >> 1)) / w0;
    int f2 = 2 * ((1 << qbits) / (intra == 2 ? 2 : intra ? 3 : 6));
    int a = dc[0] + dc[1], b = dc[2] + dc[3];
    int c = dc[0] - dc[1], d = dc[2] - dc[3];
    int h[4] = { a + b, c + d, a - b, c - d };
    int any = 0;
    for (int i = 0; i < 4; i++) {
        int x = h[i], neg = -(x < 0);
        int q = (int)(((int64_t)((x ^ neg) - neg) * mf + f2) >> (qbits + 1));
        if (lev_max && q > lev_max) q = lev_max;
        q = (q ^ neg) - neg;
        lev[i] = (dctcoef)q;
        any |= q;
    }
    if (!any) {
        rdc[0] = rdc[1] = rdc[2] = rdc[3] = 0;
        return 0;
    }
    int ls = w0 * V[m][0] * (1 << (qp / 6));
    a = lev[0] + lev[1]; b = lev[2] + lev[3];
    c = lev[0] - lev[1]; d = lev[2] - lev[3];
    /* the spec's >> 5 is arithmetic; the product is formed as a multiply */
    rdc[0] = (dctcoef)(((dctcoef)(a + b) * ls) >> 5);
    rdc[1] = (dctcoef)(((dctcoef)(c + d) * ls) >> 5);
    rdc[2] = (dctcoef)(((dctcoef)(a - b) * ls) >> 5);
    rdc[3] = (dctcoef)(((dctcoef)(c - d) * ls) >> 5);
    return 1;
}

void y264_dequant_dc_chroma(const dctcoef lev[4], dctcoef out[4], int qp, int w0)
{
    NLED(dq4_blk, 1);
    int m = qp % 6;
    int shift = qp / 6;
    int ls = w0 * V[m][0];
    for (int idx = 0; idx < 4; idx++) {
        /* `<< shift` on a possibly-negative product is UB; multiply instead.
 * The final >>5 is a spec-defined arithmetic shift and stays. */
        int d = ((lev[idx] * ls) * (1 << shift)) >> 5;
        out[idx] = (dctcoef)d;
    }
}
