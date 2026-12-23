/*
 * metrics_avx2.c - AVX2 kernels for the pixel family
 * Copyright (c) 2026, the yah264 authors
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Wave 1 of docs/simd.md, the wide half. Same kernels as the SSE4.2 file
 * and the same values out of them, bit for bit: the two tiers are an A/B axis
 * for speed and never for output, which is what the kit's identity leg exists
 * to hold them to.
 *
 * WHAT A SECOND LANE IS WORTH HERE, AND WHEN IT IS WORTH NOTHING.
 *
 * Every 256-bit operation this family needs -- the multiply-adds, the 32-bit
 * and byte shuffles, unpack, blend -- is TWO INDEPENDENT 128-BIT HALVES, so the
 * 128-bit sequences in metrics_x86.h lift to 256 bits unchanged and the upper
 * lane holds a second, independent block. The wide kernels differ from the
 * narrow ones only in what is PACKED into the register:
 *
 *   - a 16-wide block puts two rows in a register, half a block apart, so a
 *     16x16 SATD is two passes, and the texture terms and SA8D are one;
 *   - an 8x8 is sixteen bytes a register, so both lanes hold the same rows and
 *     take one half of the first horizontal stage each.
 *
 * Where a shape has no second half to offer -- a lone 4x4 SATD -- this file
 * calls the shared 128-bit helper rather than pretend.
 *
 * C11 intrinsics only. There is no assembly in this tree, and hygiene_check
 * refuses any inline form under this directory.
 */
#include "dsp/x86/metrics_x86.h"

#if Y264_HAVE_AVX2

/* ---- 256-bit plumbing ---------------------------------------------------- */

static inline __m256i y256_2x128(__m128i lo, __m128i hi)
{
    return _mm256_inserti128_si256(_mm256_castsi128_si256(lo), hi, 1);
}

static inline __m128i y256_fold(__m256i v)
{
    return _mm_add_epi32(_mm256_castsi256_si128(v),
                         _mm256_extracti128_si256(v, 1));
}

static inline int y256_hsum32(__m256i v)
{
    return y264_hsum_epi32(y256_fold(v));
}

static inline int y256_hsum_sad(__m256i v)
{
    return y264_hsum_sad(y256_fold(v));
}

/* Two rows of sixteen, or four rows of eight, as one register. */
static inline __m256i y256_rows2x16(const uint8_t *p, int stride)
{
    return y256_2x128(y264_ld128(p), y264_ld128(p + stride));
}

static inline __m256i y256_rows4x8(const uint8_t *p, int stride)
{
    return y256_2x128(_mm_unpacklo_epi64(y264_ld64(p),
                                         y264_ld64(p + stride)),
                      _mm_unpacklo_epi64(y264_ld64(p + 2 * stride),
                                         y264_ld64(p + 3 * stride)));
}

/* ---- SAD ----------------------------------------------------------------- */

#define Y264_SAD16_AVX2(h)                                                     \
int y264_sad_16x##h##_avx2(const pixel *a, int as, const pixel *b, int bs)     \
{                                                                              \
    __m256i acc = _mm256_setzero_si256();                                      \
    for (int y = 0; y < (h); y += 2)                                           \
        acc = _mm256_add_epi32(acc,                                            \
            _mm256_sad_epu8(y256_rows2x16(a + y * as, as),                     \
                            y256_rows2x16(b + y * bs, bs)));                   \
    return y256_hsum_sad(acc);                                                 \
}
Y264_SAD16_AVX2(16)
Y264_SAD16_AVX2(8)

#define Y264_SAD8_AVX2(h)                                                      \
int y264_sad_8x##h##_avx2(const pixel *a, int as, const pixel *b, int bs)      \
{                                                                              \
    __m256i acc = _mm256_setzero_si256();                                      \
    for (int y = 0; y < (h); y += 4)                                           \
        acc = _mm256_add_epi32(acc,                                            \
            _mm256_sad_epu8(y256_rows4x8(a + y * as, as),                      \
                            y256_rows4x8(b + y * bs, bs)));                    \
    return y256_hsum_sad(acc);                                                 \
}
Y264_SAD8_AVX2(16)
Y264_SAD8_AVX2(8)

#define Y264_SADQUAD_16_AVX2(h)                                                  \
void y264_sad_quad_16x##h##_avx2(const pixel *src, int ss, const pixel *r0,      \
                               const pixel *r1, const pixel *r2,               \
                               const pixel *r3, int rs, int scores[4])         \
{                                                                              \
    __m256i a0 = _mm256_setzero_si256(), a1 = a0, a2 = a0, a3 = a0;            \
    for (int y = 0; y < (h); y += 2) {                                         \
        __m256i s = y256_rows2x16(src + y * ss, ss);                           \
        a0 = _mm256_add_epi32(a0, _mm256_sad_epu8(s, y256_rows2x16(r0 + y * rs, rs))); \
        a1 = _mm256_add_epi32(a1, _mm256_sad_epu8(s, y256_rows2x16(r1 + y * rs, rs))); \
        a2 = _mm256_add_epi32(a2, _mm256_sad_epu8(s, y256_rows2x16(r2 + y * rs, rs))); \
        a3 = _mm256_add_epi32(a3, _mm256_sad_epu8(s, y256_rows2x16(r3 + y * rs, rs))); \
    }                                                                          \
    scores[0] = y256_hsum_sad(a0); scores[1] = y256_hsum_sad(a1);              \
    scores[2] = y256_hsum_sad(a2); scores[3] = y256_hsum_sad(a3);              \
}
Y264_SADQUAD_16_AVX2(16)
Y264_SADQUAD_16_AVX2(8)

/* Four rows of an 8-wide candidate fill one register, so a 8x4 batch is one
 * iteration and an 8x16 is four. */
#define Y264_SADQUAD_8_AVX2(h)                                                   \
void y264_sad_quad_8x##h##_avx2(const pixel *src, int ss, const pixel *r0,       \
                              const pixel *r1, const pixel *r2,                \
                              const pixel *r3, int rs, int scores[4])          \
{                                                                              \
    __m256i a0 = _mm256_setzero_si256(), a1 = a0, a2 = a0, a3 = a0;            \
    for (int y = 0; y < (h); y += 4) {                                         \
        __m256i s = y256_rows4x8(src + y * ss, ss);                            \
        a0 = _mm256_add_epi32(a0, _mm256_sad_epu8(s, y256_rows4x8(r0 + y * rs, rs))); \
        a1 = _mm256_add_epi32(a1, _mm256_sad_epu8(s, y256_rows4x8(r1 + y * rs, rs))); \
        a2 = _mm256_add_epi32(a2, _mm256_sad_epu8(s, y256_rows4x8(r2 + y * rs, rs))); \
        a3 = _mm256_add_epi32(a3, _mm256_sad_epu8(s, y256_rows4x8(r3 + y * rs, rs))); \
    }                                                                          \
    scores[0] = y256_hsum_sad(a0); scores[1] = y256_hsum_sad(a1);              \
    scores[2] = y256_hsum_sad(a2); scores[3] = y256_hsum_sad(a3);              \
}
Y264_SADQUAD_8_AVX2(16)
Y264_SADQUAD_8_AVX2(8)
Y264_SADQUAD_8_AVX2(4)

/* ---- the SATD core, eight tile halves at a time -------------------------- */

/* the 128-bit helpers of metrics_x86.h, lane for lane */
static inline __m256i y256_pairmax(__m256i v)
{
    v = _mm256_abs_epi16(v);
    return _mm256_max_epi16(v, _mm256_srli_epi32(v, 16));
}

static inline void y256_vert4(const __m256i r[4], __m256i c[4])
{
    __m256i t0 = _mm256_add_epi16(r[0], r[1]), t1 = _mm256_sub_epi16(r[0], r[1]);
    __m256i t2 = _mm256_add_epi16(r[2], r[3]), t3 = _mm256_sub_epi16(r[2], r[3]);
    c[0] = _mm256_add_epi16(t0, t2);
    c[1] = _mm256_sub_epi16(t0, t2);
    c[2] = _mm256_add_epi16(t1, t3);
    c[3] = _mm256_sub_epi16(t1, t3);
}

static inline __m256i y256_satd_col4(const __m256i r[4])
{
    __m256i c[4];
    y256_vert4(r, c);
    return _mm256_add_epi16(_mm256_add_epi16(y256_pairmax(c[0]), y256_pairmax(c[1])),
                            _mm256_add_epi16(y256_pairmax(c[2]), y256_pairmax(c[3])));
}

static inline __m256i y256_satd_widen(__m256i w)
{
    return _mm256_madd_epi16(w, _mm256_set1_epi32(2));
}

/* the first horizontal stage of the residual, per w */
static inline __m256i y256_hdiff(__m256i s, __m256i r, __m256i w)
{
    return _mm256_sub_epi16(_mm256_maddubs_epi16(s, w), _mm256_maddubs_epi16(r, w));
}

/* four rows of 32 bytes */
static inline __m256i y256_satd_words(const __m256i s[4], const __m256i r[4])
{
    const __m256i pp = _mm256_set1_epi8(1), pm = _mm256_set1_epi16((short)0xff01);
    __m256i a[4], b[4];
    for (int i = 0; i < 4; i++) {
        a[i] = y256_hdiff(s[i], r[i], pp);
        b[i] = y256_hdiff(s[i], r[i], pm);
    }
    return _mm256_add_epi16(y256_satd_col4(a), y256_satd_col4(b));
}

/* An 8x8 is sixteen bytes a register, so both lanes hold the same ones and
 * take the pair sums in the low lane and the differences in the high. */
static inline __m256i y256_pp_pm(void)
{
    return _mm256_setr_epi8(1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                            1, -1, 1, -1, 1, -1, 1, -1, 1, -1, 1, -1, 1, -1, 1, -1);
}

static inline __m256i y256_rows8_twice(const uint8_t *p, const uint8_t *q)
{
    return _mm256_blend_epi32(_mm256_broadcastq_epi64(y264_ld64(p)),
                              _mm256_broadcastq_epi64(y264_ld64(q)), 0xcc);
}

static inline __m256i satd_8x8(const uint8_t *a, int as,
                               const uint8_t *b, int bs)
{
    __m256i d[4];
    for (int i = 0; i < 4; i++)
        d[i] = y256_hdiff(y256_rows8_twice(a + i * as, a + (i + 4) * as),
                          y256_rows8_twice(b + i * bs, b + (i + 4) * bs), y256_pp_pm());
    return y256_satd_col4(d);
}

/* rows y..y+3 of a 16-wide block, with rows y+k..y+k+3 in the high lane */
static inline __attribute__((always_inline)) __m256i satd_16x4x2(const uint8_t *a, int as,
                                  const uint8_t *b, int bs, int k)
{
    __m256i s[4], r[4];
    for (int i = 0; i < 4; i++) {
        s[i] = y256_2x128(y264_ld128(a + i * as), y264_ld128(a + (i + k) * as));
        r[i] = y256_2x128(y264_ld128(b + i * bs), y264_ld128(b + (i + k) * bs));
    }
    return y256_satd_words(s, r);
}

int y264_satd_4x4_avx2(const pixel *a, int as, const pixel *b, int bs)
{
    /* Nothing to put in the second lane: one 4x4 is one tile. */
    return y264_satd_4x4_x86(a, as, b, bs);
}

int y264_satd_8x8_avx2(const pixel *a, int as, const pixel *b, int bs)
{
    return y256_hsum32(y256_satd_widen(satd_8x8(a, as, b, bs)));
}

int y264_satd_16x16_avx2(const pixel *a, int as, const pixel *b, int bs)
{
    return y256_hsum32(y256_satd_widen(_mm256_add_epi16(
        satd_16x4x2(a, as, b, bs, 8),
        satd_16x4x2(a + 4 * as, as, b + 4 * bs, bs, 8))));
}

void y264_satd_quad_8x8_avx2(const pixel *src, int ss, const pixel *r0,
                           const pixel *r1, const pixel *r2, const pixel *r3,
                           int rs, int scores[4])
{
    /* the source's first stage is shared by the four candidates */
    const pixel *const r[4] = { r0, r1, r2, r3 };
    const __m256i w = y256_pp_pm();
    __m256i s[4], t[4];
    for (int i = 0; i < 4; i++)
        s[i] = _mm256_maddubs_epi16(y256_rows8_twice(src + i * ss, src + (i + 4) * ss), w);
    for (int k = 0; k < 4; k++) {
        __m256i d[4];
        for (int i = 0; i < 4; i++)
            d[i] = _mm256_sub_epi16(s[i], _mm256_maddubs_epi16(
                y256_rows8_twice(r[k] + i * rs, r[k] + (i + 4) * rs), w));
        t[k] = y256_satd_widen(y256_satd_col4(d));
    }
    _mm_storeu_si128((__m128i *)(void *)scores, y256_fold(_mm256_hadd_epi32(
        _mm256_hadd_epi32(t[0], t[1]), _mm256_hadd_epi32(t[2], t[3]))));
}

/* ---- the psy texture terms -----------------------------------------------
 *
 * The AVX-512 kernel's one pass at half width. Register A_i holds rows i and
 * i + 8, B_i rows i + 4 and i + 12, so after the 4x4 stages a quadrant's top
 * and bottom bands sit in the same lane of A and B, and the 8x8 vertical
 * stage is A +- B with no lane crossing. Word sums stay within the AVX-512
 * form's bounds: eight magnitudes, or four pair-maxes, before each widen. */

/* (x + y, x - y) in each word pair, low word first. */
static inline __m256i y256_pairbfly(__m256i v)
{
    const __m256i swap = _mm256_setr_epi8(2, 3, 0, 1, 6, 7, 4, 5, 10, 11, 8, 9,
                                          14, 15, 12, 13, 2, 3, 0, 1, 6, 7, 4, 5,
                                          10, 11, 8, 9, 14, 15, 12, 13);
    return _mm256_add_epi16(_mm256_shuffle_epi8(v, swap),
                            _mm256_sign_epi16(v, _mm256_set1_epi32((int)0xffff0001)));
}

/* 2 max(|x|, |y|) over dword pairs within each qword, both places. */
static inline __m256i y256_dwpairmax(__m256i v)
{
    v = _mm256_abs_epi16(v);
    return _mm256_max_epi16(v, _mm256_shuffle_epi32(v, 0xb1));
}

/* Per dword tile DC: its distance from the nearest multiple of 16, minus
 * itself (the C reference's flat-DC correction). */
static inline __m256i tex_flatcorr(__m256i dc)
{
    __m256i flat = _mm256_and_si256(_mm256_add_epi32(dc, _mm256_set1_epi32(8)),
                                    _mm256_set1_epi32(~15));
    return _mm256_sub_epi32(_mm256_abs_epi32(_mm256_sub_epi32(dc, flat)), dc);
}

void y264_texture_ac48_16x16_avx2(const pixel *p, int stride, long out[2])
{
    const __m256i one = _mm256_set1_epi16(1);
    __m256i sa[4], sb[4], dc;
    __m256i a4 = _mm256_setzero_si256(), a8 = _mm256_setzero_si256();
    for (int i = 0; i < 4; i++) {
        sa[i] = y256_2x128(y264_ld128(p + i * stride), y264_ld128(p + (i + 8) * stride));
        sb[i] = y256_2x128(y264_ld128(p + (i + 4) * stride),
                           y264_ld128(p + (i + 12) * stride));
    }
    for (int h = 0; h < 2; h++) {
        const __m256i w = h ? _mm256_set1_epi16((short)0xff01) : _mm256_set1_epi8(1);
        __m256i ca[4], cb[4], m = _mm256_setzero_si256();
        for (int i = 0; i < 4; i++) {
            ca[i] = _mm256_maddubs_epi16(sa[i], w);
            cb[i] = _mm256_maddubs_epi16(sb[i], w);
        }
        y256_vert4(ca, ca);
        y256_vert4(cb, cb);
        if (!h) {
            __m256i da = _mm256_madd_epi16(ca[0], one), db = _mm256_madd_epi16(cb[0], one);
            dc = _mm256_add_epi32(da, db);
            a4 = _mm256_add_epi32(tex_flatcorr(da), tex_flatcorr(db));
        }
        for (int i = 0; i < 4; i++) {
            ca[i] = y256_pairbfly(ca[i]);
            cb[i] = y256_pairbfly(cb[i]);
            m = _mm256_add_epi16(m, _mm256_add_epi16(_mm256_abs_epi16(ca[i]),
                                                     _mm256_abs_epi16(cb[i])));
        }
        a4 = _mm256_add_epi32(a4, _mm256_madd_epi16(m, one));
        {
            __m256i u = _mm256_setzero_si256(), v = _mm256_setzero_si256();
            for (int i = 0; i < 4; i++) {
                u = _mm256_add_epi16(u, y256_dwpairmax(_mm256_add_epi16(ca[i], cb[i])));
                v = _mm256_add_epi16(v, y256_dwpairmax(_mm256_sub_epi16(ca[i], cb[i])));
            }
            a8 = _mm256_add_epi32(a8, _mm256_add_epi32(_mm256_madd_epi16(u, one),
                                                       _mm256_madd_epi16(v, one)));
        }
    }
    out[0] = (long)y256_hsum32(a4);
    out[1] = (long)y256_hsum32(_mm256_sub_epi32(a8, dc));
}

/* ---- SA8D ----------------------------------------------------------------
 *
 * The texture pass's 8x8 transform on a residual. A lane is the top or bottom
 * half, and a quadrant is two dwords of it. */
int y264_sa8d_16x16_avx2(const pixel *a, int as, const pixel *b, int bs)
{
    const __m256i one = _mm256_set1_epi16(1);
    __m256i s[8], r[8], acc = _mm256_setzero_si256();
    for (int i = 0; i < 8; i++) {
        s[i] = y256_2x128(y264_ld128(a + i * as), y264_ld128(a + (i + 8) * as));
        r[i] = y256_2x128(y264_ld128(b + i * bs), y264_ld128(b + (i + 8) * bs));
    }
    for (int h = 0; h < 2; h++) {
        const __m256i w = h ? _mm256_set1_epi16((short)0xff01) : _mm256_set1_epi8(1);
        __m256i d[8], ca[4], cb[4], u = _mm256_setzero_si256(), v = u;
        for (int i = 0; i < 8; i++)
            d[i] = y256_hdiff(s[i], r[i], w);
        y256_vert4(d, ca);
        y256_vert4(d + 4, cb);
        for (int i = 0; i < 4; i++) {
            __m256i x = y256_pairbfly(ca[i]), y = y256_pairbfly(cb[i]);
            u = _mm256_add_epi16(u, y256_dwpairmax(_mm256_add_epi16(x, y)));
            v = _mm256_add_epi16(v, y256_dwpairmax(_mm256_sub_epi16(x, y)));
        }
        acc = _mm256_add_epi32(acc, _mm256_add_epi32(_mm256_madd_epi16(u, one),
                                                     _mm256_madd_epi16(v, one)));
    }
    {
        /* Each quadrant carries the C reference's own rounding. */
        __m128i q = _mm_hadd_epi32(_mm256_castsi256_si128(acc),
                                   _mm256_extracti128_si256(acc, 1));
        return y264_hsum_epi32(_mm_srai_epi32(_mm_add_epi32(q, _mm_set1_epi32(2)), 2));
    }
}

/* ---- variance ------------------------------------------------------------ */

void y264_var_16x16_avx2(const pixel *p, int stride, uint32_t out[2])
{
    const __m256i z = _mm256_setzero_si256();
    __m256i s1 = z, s2 = z;
    for (int y = 0; y < 16; y += 2) {
        __m256i v = y256_rows2x16(p + y * stride, stride);
        __m256i lo = _mm256_unpacklo_epi8(v, z), hi = _mm256_unpackhi_epi8(v, z);
        s1 = _mm256_add_epi32(s1, _mm256_sad_epu8(v, z));
        s2 = _mm256_add_epi32(s2, _mm256_add_epi32(_mm256_madd_epi16(lo, lo),
                                                   _mm256_madd_epi16(hi, hi)));
    }
    out[0] = (uint32_t)y256_hsum_sad(s1);
    out[1] = (uint32_t)y256_hsum32(s2);
}

/* ---- the fused intra costs ----------------------------------------------- */

/* Two 4x4 tiles, one per lane: y264_satd_tile4 at twice the width. */
static inline void satd_tile4_pair(__m256i d01, __m256i d23, int *lo, int *hi)
{
    __m256i w01 = _mm256_shuffle_epi32(d01, 0x4e);
    __m256i w23 = _mm256_shuffle_epi32(d23, 0x4e);
    __m256i t01 = _mm256_unpacklo_epi64(_mm256_add_epi16(d01, w01),
                                        _mm256_sub_epi16(d01, w01));
    __m256i t23 = _mm256_unpacklo_epi64(_mm256_add_epi16(d23, w23),
                                        _mm256_sub_epi16(d23, w23));
    __m256i x = _mm256_add_epi16(t01, t23), y = _mm256_sub_epi16(t01, t23);
    __m256i s = _mm256_madd_epi16(_mm256_add_epi16(y256_dwpairmax(y256_pairbfly(x)),
                                                   y256_dwpairmax(y256_pairbfly(y))),
                                  _mm256_set1_epi16(1));
    *lo = y264_hsum_epi32(_mm256_castsi256_si128(s));
    *hi = y264_hsum_epi32(_mm256_extracti128_si256(s, 1));
}

void y264_intra4_mode_search_avx2(const pixel *src, int ss, const pixel *rec, int rs,
                           int ht, int hl, int htl, int htr, int costs[9])
{
    __m128i tab[4], pr[9];
    __m128i s01 = y264_rows2x4(src, ss), s23 = y264_rows2x4(src + 2 * ss, ss);
    __m256i ss01 = y256_2x128(s01, s01), ss23 = y256_2x128(s23, s23);

    y264_i4_edge_tab(tab, rec, rs, ht, hl, htl, htr);
    for (int m = 0; m < 9; m++)
        pr[m] = y264_tbl64(tab, y264_ld128(y264_i4_search_idx[m]));

    /* The modes go through in pairs, one per lane, against the same source in
     * both. The ninth has no partner and takes the narrow form. */
    for (int m = 0; m < 8; m += 2) {
        __m256i p01 = y256_2x128(_mm_cvtepu8_epi16(pr[m]),
                                 _mm_cvtepu8_epi16(pr[m + 1]));
        __m256i p23 = y256_2x128(_mm_cvtepu8_epi16(_mm_srli_si128(pr[m], 8)),
                                 _mm_cvtepu8_epi16(_mm_srli_si128(pr[m + 1], 8)));
        satd_tile4_pair(_mm256_sub_epi16(p01, ss01),
                        _mm256_sub_epi16(p23, ss23), &costs[m], &costs[m + 1]);
    }
    costs[8] = y264_hsum_epi32(y264_satd_tile4(
        _mm_sub_epi16(_mm_cvtepu8_epi16(pr[8]), s01),
        _mm_sub_epi16(_mm_cvtepu8_epi16(_mm_srli_si128(pr[8], 8)), s23)));
}

/* The SSE4.2 twin explains the shared transform. Register i holds rows y + i
 * and y + i + 8. */
void y264_intra16_satd_trio_avx2(const pixel *src, int ss, const pixel *top,
                                   const pixel *left, int dc, int costs[3])
{
    const __m256i pp = _mm256_set1_epi8(1), pm = _mm256_set1_epi16((short)0xff01);
    const __m256i vt = _mm256_broadcastsi128_si256(y264_ld128(top));
    const __m256i ta = _mm256_slli_epi16(_mm256_maddubs_epi16(vt, pp), 2);
    const __m256i tb = _mm256_slli_epi16(_mm256_maddubs_epi16(vt, pm), 2);
    const __m256i vd = _mm256_set1_epi16((short)(8 * dc));
    const __m256i lw = _mm256_slli_epi16(_mm256_cvtepu8_epi16(y264_ld128(left)), 1);
    __m256i av = _mm256_setzero_si256(), ah = av, ad = av;

    for (int y = 0; y < 8; y += 4) {
        __m256i a[4], b[4], l[4], ma, mb, b0;
        for (int i = 0; i < 4; i++) {
            __m256i s = y256_2x128(y264_ld128(src + (y + i) * ss),
                                   y264_ld128(src + (y + i + 8) * ss));
            a[i] = _mm256_maddubs_epi16(s, pp);
            b[i] = _mm256_maddubs_epi16(s, pm);
            /* twice each left sample, across its row */
            l[i] = _mm256_shuffle_epi8(lw, _mm256_set1_epi16((short)(0x0100 + 0x0202 * (y + i))));
        }
        y256_vert4(a, a);
        y256_vert4(b, b);
        y256_vert4(l, l);
        ma = _mm256_add_epi16(_mm256_add_epi16(y256_pairmax(a[1]), y256_pairmax(a[2])),
                              y256_pairmax(a[3]));
        mb = _mm256_add_epi16(_mm256_add_epi16(y256_pairmax(b[1]), y256_pairmax(b[2])),
                              y256_pairmax(b[3]));
        b0 = y256_pairmax(b[0]);
        ma = _mm256_add_epi16(ma, mb);
        av = _mm256_add_epi16(av, _mm256_add_epi16(ma, _mm256_add_epi16(
            y256_pairmax(_mm256_sub_epi16(a[0], ta)), y256_pairmax(_mm256_sub_epi16(b[0], tb)))));
        ad = _mm256_add_epi16(ad, _mm256_add_epi16(ma, _mm256_add_epi16(
            y256_pairmax(_mm256_sub_epi16(a[0], vd)), b0)));
        ah = _mm256_add_epi16(ah, _mm256_add_epi16(mb, b0));
        for (int i = 0; i < 4; i++)
            ah = _mm256_add_epi16(ah, y256_pairmax(_mm256_sub_epi16(a[i], l[i])));
    }
    costs[0] = y256_hsum32(y256_satd_widen(av));
    costs[1] = y256_hsum32(y256_satd_widen(ah));
    costs[2] = y256_hsum32(y256_satd_widen(ad));
}

/* ---- SSD ----------------------------------------------------------------- */

int y264_ssd_16xh_avx2(const uint8_t *a, int as, const uint8_t *b, int bs, int h)
{
    __m256i acc = _mm256_setzero_si256();
    for (int y = 0; y < h; y++) {
        __m256i d = _mm256_sub_epi16(
            _mm256_cvtepu8_epi16(y264_ld128(a + y * as)),
            _mm256_cvtepu8_epi16(y264_ld128(b + y * bs)));
        acc = _mm256_add_epi32(acc, _mm256_madd_epi16(d, d));
    }
    return y256_hsum32(acc);
}

int y264_ssd_8xh_avx2(const uint8_t *a, int as, const uint8_t *b, int bs, int h)
{
    __m256i acc = _mm256_setzero_si256();
    int y = 0;
    for (; y + 2 <= h; y += 2) {
        __m256i va = y256_2x128(_mm_cvtepu8_epi16(y264_ld64(a + y * as)),
                                _mm_cvtepu8_epi16(y264_ld64(a + (y + 1) * as)));
        __m256i vb = y256_2x128(_mm_cvtepu8_epi16(y264_ld64(b + y * bs)),
                                _mm_cvtepu8_epi16(y264_ld64(b + (y + 1) * bs)));
        __m256i d = _mm256_sub_epi16(va, vb);
        acc = _mm256_add_epi32(acc, _mm256_madd_epi16(d, d));
    }
    {
        int s = y256_hsum32(acc);
        /* The caller's heights are all even today; the odd tail is here so a
         * future one does not silently drop a row. */
        for (; y < h; y++) {
            __m128i d = _mm_sub_epi16(_mm_cvtepu8_epi16(y264_ld64(a + y * as)),
                                      _mm_cvtepu8_epi16(y264_ld64(b + y * bs)));
            s += y264_hsum_epi32(_mm_madd_epi16(d, d));
        }
        return s;
    }
}

/* ---- per-4x4 SSD and signed-sum maps -------------------------------------
 *
 * The SSE4.2 twin explains the arithmetic. What the wide register changes is
 * the packing: a 16-wide row is one register of sixteen differences, so its
 * pair sums already sit two blocks per lane. One horizontal add of the
 * squares against the widened signed sums leaves (e, e, s, s) in each lane,
 * and a single 64-bit permute puts the four SSDs in the low half and the four
 * sums in the high half, ready to store. */
void y264_ssdsum4x4_16_avx2(const uint8_t *a, int as, const uint8_t *b, int bs,
                            uint32_t e[16], int32_t sum[16])
{
    const __m256i one = _mm256_set1_epi16(1);
    for (int r = 0; r < 4; r++) {
        __m256i ea = _mm256_setzero_si256(), sa = ea;
        for (int y = 0; y < 4; y++) {
            __m256i d = _mm256_sub_epi16(
                _mm256_cvtepu8_epi16(y264_ld128(a + (4 * r + y) * as)),
                _mm256_cvtepu8_epi16(y264_ld128(b + (4 * r + y) * bs)));
            ea = _mm256_add_epi32(ea, _mm256_madd_epi16(d, d));
            sa = _mm256_add_epi16(sa, d);
        }
        {
            __m256i v = _mm256_permute4x64_epi64(
                _mm256_hadd_epi32(ea, _mm256_madd_epi16(sa, one)), 0xd8);
            _mm_storeu_si128((__m128i *)(void *)(e + 4 * r),
                             _mm256_castsi256_si128(v));
            _mm_storeu_si128((__m128i *)(void *)(sum + 4 * r),
                             _mm256_extracti128_si256(v, 1));
        }
    }
}

/* An 8x8 is two block rows of two blocks: rows 0-3 in the low lane and rows
 * 4-7 in the high one, then the same horizontal add and permute. */
void y264_ssdsum4x4_8_avx2(const uint8_t *a, int as, const uint8_t *b, int bs,
                           uint32_t e[4], int32_t sum[4])
{
    __m256i ea = _mm256_setzero_si256(), sa = ea;
    for (int y = 0; y < 4; y++) {
        __m256i va = y256_2x128(_mm_cvtepu8_epi16(y264_ld64(a + y * as)),
                                _mm_cvtepu8_epi16(y264_ld64(a + (4 + y) * as)));
        __m256i vb = y256_2x128(_mm_cvtepu8_epi16(y264_ld64(b + y * bs)),
                                _mm_cvtepu8_epi16(y264_ld64(b + (4 + y) * bs)));
        __m256i d = _mm256_sub_epi16(va, vb);
        ea = _mm256_add_epi32(ea, _mm256_madd_epi16(d, d));
        sa = _mm256_add_epi16(sa, d);
    }
    {
        __m256i v = _mm256_permute4x64_epi64(
            _mm256_hadd_epi32(ea, _mm256_madd_epi16(sa, _mm256_set1_epi16(1))),
            0xd8);
        _mm_storeu_si128((__m128i *)(void *)e, _mm256_castsi256_si128(v));
        _mm_storeu_si128((__m128i *)(void *)sum, _mm256_extracti128_si256(v, 1));
    }
}

/* ---- SAD, three and two candidates ---------------------------------------
 *
 * The four-candidate forms above with fewer accumulators: two rows of sixteen
 * or four rows of eight per register, one pass of source loads for every
 * candidate. Every score equals the single SAD of that candidate. */
#define Y264_SADMULTIN_AVX2(w, h, step, ROWS)                                      \
void y264_sad_trio_##w##x##h##_avx2(const pixel *src, int ss, const pixel *r0,   \
                                  const pixel *r1, const pixel *r2, int rs,    \
                                  int scores[3])                               \
{                                                                              \
    __m256i a0 = _mm256_setzero_si256(), a1 = a0, a2 = a0;                     \
    for (int y = 0; y < (h); y += (step)) {                                    \
        __m256i s = ROWS(src + y * ss, ss);                                    \
        a0 = _mm256_add_epi32(a0, _mm256_sad_epu8(s, ROWS(r0 + y * rs, rs)));  \
        a1 = _mm256_add_epi32(a1, _mm256_sad_epu8(s, ROWS(r1 + y * rs, rs)));  \
        a2 = _mm256_add_epi32(a2, _mm256_sad_epu8(s, ROWS(r2 + y * rs, rs)));  \
    }                                                                          \
    scores[0] = y256_hsum_sad(a0); scores[1] = y256_hsum_sad(a1);              \
    scores[2] = y256_hsum_sad(a2);                                             \
}                                                                              \
void y264_sad_pair_##w##x##h##_avx2(const pixel *src, int ss, const pixel *r0,   \
                                  const pixel *r1, int rs, int scores[2])      \
{                                                                              \
    __m256i a0 = _mm256_setzero_si256(), a1 = a0;                              \
    for (int y = 0; y < (h); y += (step)) {                                    \
        __m256i s = ROWS(src + y * ss, ss);                                    \
        a0 = _mm256_add_epi32(a0, _mm256_sad_epu8(s, ROWS(r0 + y * rs, rs)));  \
        a1 = _mm256_add_epi32(a1, _mm256_sad_epu8(s, ROWS(r1 + y * rs, rs)));  \
    }                                                                          \
    scores[0] = y256_hsum_sad(a0); scores[1] = y256_hsum_sad(a1);              \
}
Y264_SADMULTIN_AVX2(16, 16, 2, y256_rows2x16)
Y264_SADMULTIN_AVX2(16, 8, 2, y256_rows2x16)
Y264_SADMULTIN_AVX2(8, 16, 4, y256_rows4x8)
Y264_SADMULTIN_AVX2(8, 8, 4, y256_rows4x8)
Y264_SADMULTIN_AVX2(8, 4, 4, y256_rows4x8)

/* ---- SATD by partition shape --------------------------------------------- */

int y264_satd_16x8_avx2(const pixel *a, int as, const pixel *b, int bs)
{
    return y256_hsum32(y256_satd_widen(satd_16x4x2(a, as, b, bs, 4)));
}

int y264_satd_8x16_avx2(const pixel *a, int as, const pixel *b, int bs)
{
    return y256_hsum32(y256_satd_widen(_mm256_add_epi16(
        satd_8x8(a, as, b, bs), satd_8x8(a + 8 * as, as, b + 8 * bs, bs))));
}

/* ---- SATD against the rounded average of two blocks ----------------------
 *
 * PAVGB is (p + q + 1) >> 1 exactly, so the quarter-pel candidate is formed
 * in the register and never stored. The packing is the plain SATD's. p and q
 * share one stride. */
static inline __attribute__((always_inline)) __m256i satd_avg_16x4x2(const uint8_t *src, int ss,
                                      const uint8_t *p, const uint8_t *q,
                                      int ps, int k)
{
    __m256i s[4], r[4];
    for (int i = 0; i < 4; i++) {
        s[i] = y256_2x128(y264_ld128(src + i * ss), y264_ld128(src + (i + k) * ss));
        r[i] = y256_2x128(_mm_avg_epu8(y264_ld128(p + i * ps), y264_ld128(q + i * ps)),
                          _mm_avg_epu8(y264_ld128(p + (i + k) * ps),
                                       y264_ld128(q + (i + k) * ps)));
    }
    return y256_satd_words(s, r);
}

static inline __m256i satd_avg_8x8(const uint8_t *src, int ss, const uint8_t *p,
                                   const uint8_t *q, int ps)
{
    __m256i d[4];
    for (int i = 0; i < 4; i++)
        d[i] = y256_hdiff(y256_rows8_twice(src + i * ss, src + (i + 4) * ss),
                          _mm256_avg_epu8(y256_rows8_twice(p + i * ps, p + (i + 4) * ps),
                                          y256_rows8_twice(q + i * ps, q + (i + 4) * ps)),
                          y256_pp_pm());
    return y256_satd_col4(d);
}

int y264_satd_avg_16x16_avx2(const pixel *src, int ss, const pixel *p,
                             const pixel *q, int ps)
{
    return y256_hsum32(y256_satd_widen(_mm256_add_epi16(
        satd_avg_16x4x2(src, ss, p, q, ps, 8),
        satd_avg_16x4x2(src + 4 * ss, ss, p + 4 * ps, q + 4 * ps, ps, 8))));
}

int y264_satd_avg_16x8_avx2(const pixel *src, int ss, const pixel *p,
                            const pixel *q, int ps)
{
    return y256_hsum32(y256_satd_widen(satd_avg_16x4x2(src, ss, p, q, ps, 4)));
}

int y264_satd_avg_8x16_avx2(const pixel *src, int ss, const pixel *p,
                            const pixel *q, int ps)
{
    return y256_hsum32(y256_satd_widen(_mm256_add_epi16(
        satd_avg_8x8(src, ss, p, q, ps),
        satd_avg_8x8(src + 8 * ss, ss, p + 8 * ps, q + 8 * ps, ps))));
}

int y264_satd_avg_8x8_avx2(const pixel *src, int ss, const pixel *p,
                           const pixel *q, int ps)
{
    return y256_hsum32(y256_satd_widen(satd_avg_8x8(src, ss, p, q, ps)));
}

#endif /* Y264_HAVE_AVX2 */
