/*
 * transform_avx512.c - AVX-512 kernels for the scan, 8x8 forward and 8x8 quant families
 * Copyright (c) 2026, the yah264 authors
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Built by default (-Davx512=false leaves it out). Every kernel returns
 * exactly what its C reference and its AVX2 twin return.
 *
 * C11 intrinsics only. There is no assembly in this tree, and
 * hygiene_check refuses any inline form under this directory.
 */
#include "dsp/arch.h"
#include "dsp/x86/transform_x86.h"

#include <immintrin.h>

/* Scan position 16q+k at even word 2k of row q; the odd words are masked to
 * zero, which is the zero-extension to int32. */
static const _Alignas(64) uint16_t zz8_idx[4][32] = {
    {  0,  0,  1,  0,  8,  0, 16,  0,  9,  0,  2,  0,  3,  0, 10,  0,
      17,  0, 24,  0, 32,  0, 25,  0, 18,  0, 11,  0,  4,  0,  5,  0 },
    { 12,  0, 19,  0, 26,  0, 33,  0, 40,  0, 48,  0, 41,  0, 34,  0,
      27,  0, 20,  0, 13,  0,  6,  0,  7,  0, 14,  0, 21,  0, 28,  0 },
    { 35,  0, 42,  0, 49,  0, 56,  0, 57,  0, 50,  0, 43,  0, 36,  0,
      29,  0, 22,  0, 15,  0, 23,  0, 30,  0, 37,  0, 44,  0, 51,  0 },
    { 58,  0, 59,  0, 52,  0, 45,  0, 38,  0, 31,  0, 39,  0, 46,  0,
      53,  0, 60,  0, 61,  0, 54,  0, 47,  0, 55,  0, 62,  0, 63,  0 },
};

/* The whole block is two registers, so each sixteen-int32 output is one
 * two-source permute. A 16-bit abs leaves -32768 as 0x8000, which
 * zero-extends to 32768. */
void y264_zigzag_abs_8x8_avx512(int out[64], const dctcoef in[64])
{
    __m512i lo = _mm512_abs_epi16(_mm512_loadu_si512((const void *)in));
    __m512i hi = _mm512_abs_epi16(_mm512_loadu_si512((const void *)(in + 32)));
    for (int q = 0; q < 4; q++)
        _mm512_storeu_si512((void *)(out + 16 * q),
            _mm512_maskz_permutex2var_epi16(0x55555555u, lo,
                _mm512_load_si512((const void *)zz8_idx[q]), hi));
}

/* ---- the macroblock's four 8x8 forwards ------------------------------------
 *
 * One block per 128-bit lane, the upper pair in the low half. */
#define Y512_SRA1(x) _mm512_srai_epi16(x, 1)
#define Y512_SRA2(x) _mm512_srai_epi16(x, 2)

static inline void y512_trn8_s16(__m512i r[8])
{
    __m512i a0 = _mm512_unpacklo_epi16(r[0], r[1]), a1 = _mm512_unpackhi_epi16(r[0], r[1]);
    __m512i a2 = _mm512_unpacklo_epi16(r[2], r[3]), a3 = _mm512_unpackhi_epi16(r[2], r[3]);
    __m512i a4 = _mm512_unpacklo_epi16(r[4], r[5]), a5 = _mm512_unpackhi_epi16(r[4], r[5]);
    __m512i a6 = _mm512_unpacklo_epi16(r[6], r[7]), a7 = _mm512_unpackhi_epi16(r[6], r[7]);
    __m512i b0 = _mm512_unpacklo_epi32(a0, a2), b1 = _mm512_unpackhi_epi32(a0, a2);
    __m512i b2 = _mm512_unpacklo_epi32(a1, a3), b3 = _mm512_unpackhi_epi32(a1, a3);
    __m512i b4 = _mm512_unpacklo_epi32(a4, a6), b5 = _mm512_unpackhi_epi32(a4, a6);
    __m512i b6 = _mm512_unpacklo_epi32(a5, a7), b7 = _mm512_unpackhi_epi32(a5, a7);
    r[0] = _mm512_unpacklo_epi64(b0, b4); r[1] = _mm512_unpackhi_epi64(b0, b4);
    r[2] = _mm512_unpacklo_epi64(b1, b5); r[3] = _mm512_unpackhi_epi64(b1, b5);
    r[4] = _mm512_unpacklo_epi64(b2, b6); r[5] = _mm512_unpackhi_epi64(b2, b6);
    r[6] = _mm512_unpacklo_epi64(b3, b7); r[7] = _mm512_unpackhi_epi64(b3, b7);
}

#define Y512_FDCT8_PASS(r)                                                    \
    Y264_FDCT8_1D(__m512i, _mm512_add_epi16, _mm512_sub_epi16,                \
                  Y512_SRA1, Y512_SRA2,                                       \
                  r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7])

/* row y of the upper pair of blocks and of the lower pair, widened */
static inline __m512i y512_rows16x2(const pixel *p, int stride)
{
    return _mm512_cvtepu8_epi16(_mm256_inserti128_si256(
        _mm256_castsi128_si256(_mm_loadu_si128((const __m128i *)(const void *)p)),
        _mm_loadu_si128((const __m128i *)(const void *)(p + 8 * stride)), 1));
}

void y264_sub_dct8_blocks_avx512(dctcoef (*coef)[64], int nbw, int nbh,
                                 const pixel *src, int ss,
                                 const pixel *pred, int ps)
{
    if (nbw != 2 || nbh != 2) {
        y264_sub_dct8_blocks_avx2(coef, nbw, nbh, src, ss, pred, ps);
        return;
    }
    __m512i r[8];
    for (int i = 0; i < 8; i++)
        r[i] = _mm512_sub_epi16(y512_rows16x2(src + i * ss, ss),
                                y512_rows16x2(pred + i * ps, ps));
    y512_trn8_s16(r);
    Y512_FDCT8_PASS(r);
    y512_trn8_s16(r);
    Y512_FDCT8_PASS(r);
    /* lanes back to blocks, four rows of a block per store */
    for (int h = 0; h < 2; h++) {
        const __m512i *q = r + 4 * h;
        __m512i a = _mm512_shuffle_i64x2(q[0], q[1], 0x44), b = _mm512_shuffle_i64x2(q[2], q[3], 0x44);
        __m512i c = _mm512_shuffle_i64x2(q[0], q[1], 0xee), d = _mm512_shuffle_i64x2(q[2], q[3], 0xee);
        _mm512_storeu_si512((void *)(coef[0] + 32 * h), _mm512_shuffle_i64x2(a, b, 0x88));
        _mm512_storeu_si512((void *)(coef[1] + 32 * h), _mm512_shuffle_i64x2(a, b, 0xdd));
        _mm512_storeu_si512((void *)(coef[2] + 32 * h), _mm512_shuffle_i64x2(c, d, 0x88));
        _mm512_storeu_si512((void *)(coef[3] + 32 * h), _mm512_shuffle_i64x2(c, d, 0xdd));
    }
}

/* ---- the 8x8 quant --------------------------------------------------------- */

static inline __m512i y512_mf16(const int32_t *row)
{
    return _mm512_inserti64x4(_mm512_castsi256_si512(
        _mm512_cvtepi32_epi16(_mm512_loadu_si512((const void *)row))),
        _mm512_cvtepi32_epi16(_mm512_loadu_si512((const void *)(row + 16))), 1);
}

/* Y264_QUANT16 with the carry and the sign held as masks */
static inline __m512i y512_quant16(__m512i c, __m512i mf, __m512i flo,
                                   __m512i fhi, __m128i sh)
{
    __m512i a = _mm512_abs_epi16(c), ones = _mm512_set1_epi16(-1);
    __m512i lo = _mm512_mullo_epi16(a, mf);
    __m512i t = _mm512_add_epi16(_mm512_mulhi_epu16(a, mf), fhi);
    __mmask32 carry = _mm512_cmplt_epu16_mask(_mm512_add_epi16(lo, flo), lo);
    t = _mm512_srl_epi16(_mm512_mask_sub_epi16(t, carry, t, ones), sh);
    return _mm512_mask_sub_epi16(t, _mm512_movepi16_mask(c), _mm512_setzero_si512(), t);
}

void y264_quant_8x8_f_n_avx512(const dctcoef *coef, dctcoef *lev, int n, int qp,
                               int f, const int32_t mfrow[64])
{
    int qbits = 16 + qp / 6;
    if (!y264_quant16_ok(f, qbits)) {
        y264_quant_8x8_f_n_avx2(coef, lev, n, qp, f, mfrow);
        return;
    }
    __m512i flo = _mm512_set1_epi16(Y264_QUANT16_FLO(f)), fhi = _mm512_set1_epi16((short)(f >> 16));
    __m128i sh = _mm_cvtsi32_si128(qbits - 16);
    __m512i m0 = y512_mf16(mfrow), m1 = y512_mf16(mfrow + 32);
    for (int k = 0; k < n; k++, coef += 64, lev += 64) {
        __m512i c0 = _mm512_loadu_si512((const void *)coef);
        __m512i c1 = _mm512_loadu_si512((const void *)(coef + 32));
        _mm512_storeu_si512((void *)lev, y512_quant16(c0, m0, flo, fhi, sh));
        _mm512_storeu_si512((void *)(lev + 32), y512_quant16(c1, m1, flo, fhi, sh));
    }
}
