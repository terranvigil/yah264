/*
 * metrics_sse4.c - SSE4.2 kernels for the pixel family
 * Copyright (c) 2026, the yah264 authors
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Wave 1 of docs/simd.md: the SSE4.2 twin of every pixel-family kernel the
 * NEON twin covers. Each one is bit-exact with the portable reference in
 * src/dsp/metrics.c -- not close, exact -- which is what lets the tier be a
 * runtime axis (Y264_SIMD_FORCE) that cannot move a byte of output.
 *
 * The shared 128-bit building blocks are in metrics_x86.h, including the
 * identities the SATD family rests on. What is decided HERE is the shape each
 * metric is decomposed into:
 *
 *   - every SATD in this encoder is a sum of 4x4-tile SATDs, so one primitive
 *     over four 16-byte registers serves them all: four rows of sixteen, or
 *     eight rows of eight with rows i and i + 4 sharing register i.
 *   - SA8D and the 8x8 AC magnitude are the same 8x8 Walsh-Hadamard, built on
 *     the 4x4 one, so the texture kernel gets both of its terms from one pass.
 *
 * C11 intrinsics only. There is no assembly in this tree, and hygiene_check
 * refuses any inline form under this directory.
 */
#include "dsp/x86/metrics_x86.h"

#if Y264_HAVE_SSE4

/* ---- SAD ----------------------------------------------------------------- */

/* PSADBW is the whole kernel: eight absolute differences summed per half
 * register, per instruction. The 16-wide forms take one row at a time and the
 * 8-wide ones load eight bytes twice, because the declared window is the block
 * and checkasm maps a PROT_NONE page hard against it. */
#define Y264_SAD16(h)                                                          \
static inline int sad_16x##h(const uint8_t *a, int as, const uint8_t *b, int bs)\
{                                                                              \
    __m128i acc = _mm_setzero_si128();                                         \
    for (int y = 0; y < (h); y++)                                              \
        acc = _mm_add_epi32(acc, _mm_sad_epu8(y264_ld128(a + y * as),          \
                                              y264_ld128(b + y * bs)));        \
    return y264_hsum_sad(acc);                                                 \
}
Y264_SAD16(16)
Y264_SAD16(8)

#define Y264_SAD8(h)                                                           \
static inline int sad_8x##h(const uint8_t *a, int as, const uint8_t *b, int bs) \
{                                                                              \
    __m128i acc = _mm_setzero_si128();                                         \
    for (int y = 0; y < (h); y += 2) {                                         \
        __m128i va = _mm_unpacklo_epi64(y264_ld64(a + y * as),                 \
                                        y264_ld64(a + (y + 1) * as));          \
        __m128i vb = _mm_unpacklo_epi64(y264_ld64(b + y * bs),                 \
                                        y264_ld64(b + (y + 1) * bs));          \
        acc = _mm_add_epi32(acc, _mm_sad_epu8(va, vb));                        \
    }                                                                          \
    return y264_hsum_sad(acc);                                                 \
}
Y264_SAD8(16)
Y264_SAD8(8)

int y264_sad_16x16_sse4(const pixel *a, int as, const pixel *b, int bs)
{ return sad_16x16(a, as, b, bs); }
int y264_sad_16x8_sse4(const pixel *a, int as, const pixel *b, int bs)
{ return sad_16x8(a, as, b, bs); }
int y264_sad_8x16_sse4(const pixel *a, int as, const pixel *b, int bs)
{ return sad_8x16(a, as, b, bs); }
int y264_sad_8x8_sse4(const pixel *a, int as, const pixel *b, int bs)
{ return sad_8x8(a, as, b, bs); }

/* The batched form scores four candidates against one source. What it saves is
 * the source loads and the loop, not the PSADBWs: the candidates overlap by a
 * sample or a row and share nothing a register can reuse. */
#define Y264_SADQUAD_16(h)                                                       \
void y264_sad_quad_16x##h##_sse4(const pixel *src, int ss, const pixel *r0,      \
                               const pixel *r1, const pixel *r2,               \
                               const pixel *r3, int rs, int scores[4])         \
{                                                                              \
    __m128i a0 = _mm_setzero_si128(), a1 = a0, a2 = a0, a3 = a0;               \
    for (int y = 0; y < (h); y++) {                                            \
        __m128i s = y264_ld128(src + y * ss);                                  \
        a0 = _mm_add_epi32(a0, _mm_sad_epu8(s, y264_ld128(r0 + y * rs)));      \
        a1 = _mm_add_epi32(a1, _mm_sad_epu8(s, y264_ld128(r1 + y * rs)));      \
        a2 = _mm_add_epi32(a2, _mm_sad_epu8(s, y264_ld128(r2 + y * rs)));      \
        a3 = _mm_add_epi32(a3, _mm_sad_epu8(s, y264_ld128(r3 + y * rs)));      \
    }                                                                          \
    scores[0] = y264_hsum_sad(a0); scores[1] = y264_hsum_sad(a1);              \
    scores[2] = y264_hsum_sad(a2); scores[3] = y264_hsum_sad(a3);              \
}
Y264_SADQUAD_16(16)
Y264_SADQUAD_16(8)

/* Two rows of an 8-wide candidate fill one register, so the 8-wide batch runs
 * the same four PSADBWs over half as many iterations. */
#define Y264_SADQUAD_8(h)                                                        \
void y264_sad_quad_8x##h##_sse4(const pixel *src, int ss, const pixel *r0,       \
                              const pixel *r1, const pixel *r2,                \
                              const pixel *r3, int rs, int scores[4])          \
{                                                                              \
    __m128i a0 = _mm_setzero_si128(), a1 = a0, a2 = a0, a3 = a0;               \
    for (int y = 0; y < (h); y += 2) {                                         \
        __m128i s  = _mm_unpacklo_epi64(y264_ld64(src + y * ss),               \
                                        y264_ld64(src + (y + 1) * ss));        \
        __m128i v0 = _mm_unpacklo_epi64(y264_ld64(r0 + y * rs),                \
                                        y264_ld64(r0 + (y + 1) * rs));         \
        __m128i v1 = _mm_unpacklo_epi64(y264_ld64(r1 + y * rs),                \
                                        y264_ld64(r1 + (y + 1) * rs));         \
        __m128i v2 = _mm_unpacklo_epi64(y264_ld64(r2 + y * rs),                \
                                        y264_ld64(r2 + (y + 1) * rs));         \
        __m128i v3 = _mm_unpacklo_epi64(y264_ld64(r3 + y * rs),                \
                                        y264_ld64(r3 + (y + 1) * rs));         \
        a0 = _mm_add_epi32(a0, _mm_sad_epu8(s, v0));                           \
        a1 = _mm_add_epi32(a1, _mm_sad_epu8(s, v1));                           \
        a2 = _mm_add_epi32(a2, _mm_sad_epu8(s, v2));                           \
        a3 = _mm_add_epi32(a3, _mm_sad_epu8(s, v3));                           \
    }                                                                          \
    scores[0] = y264_hsum_sad(a0); scores[1] = y264_hsum_sad(a1);              \
    scores[2] = y264_hsum_sad(a2); scores[3] = y264_hsum_sad(a3);              \
}
Y264_SADQUAD_8(16)
Y264_SADQUAD_8(8)
Y264_SADQUAD_8(4)

/* ---- SATD ---------------------------------------------------------------- */

/* two rows of eight */
static inline __m128i rows8(const uint8_t *p, const uint8_t *q)
{
    return _mm_castpd_si128(_mm_loadh_pd(_mm_castsi128_pd(y264_ld64(p)),
                                         (const double *)(const void *)q));
}

static inline __m128i satd_16x4(const uint8_t *a, int as,
                                const uint8_t *b, int bs)
{
    __m128i s[4], r[4];
    for (int i = 0; i < 4; i++) {
        s[i] = y264_ld128(a + i * as);
        r[i] = y264_ld128(b + i * bs);
    }
    return y264_satd_words(s, r);
}

static inline __m128i satd_8x8(const uint8_t *a, int as,
                               const uint8_t *b, int bs)
{
    __m128i s[4], r[4];
    for (int i = 0; i < 4; i++) {
        s[i] = rows8(a + i * as, a + (i + 4) * as);
        r[i] = rows8(b + i * bs, b + (i + 4) * bs);
    }
    return y264_satd_words(s, r);
}

static inline __m128i satd_16x8(const uint8_t *a, int as,
                                const uint8_t *b, int bs)
{
    return y264_satd_widen(_mm_add_epi16(satd_16x4(a, as, b, bs),
                                         satd_16x4(a + 4 * as, as, b + 4 * bs, bs)));
}

int y264_satd_4x4_sse4(const pixel *a, int as, const pixel *b, int bs)
{
    return y264_satd_4x4_x86(a, as, b, bs);
}

int y264_satd_8x8_sse4(const pixel *a, int as, const pixel *b, int bs)
{
    return y264_hsum_epi32(y264_satd_widen(satd_8x8(a, as, b, bs)));
}

int y264_satd_16x16_sse4(const pixel *a, int as, const pixel *b, int bs)
{
    return y264_hsum_epi32(_mm_add_epi32(
        satd_16x8(a, as, b, bs), satd_16x8(a + 8 * as, as, b + 8 * bs, bs)));
}

void y264_satd_quad_8x8_sse4(const pixel *src, int ss, const pixel *r0,
                           const pixel *r1, const pixel *r2, const pixel *r3,
                           int rs, int scores[4])
{
    /* the source's first stage is shared by the four candidates */
    const pixel *const r[4] = { r0, r1, r2, r3 };
    const __m128i pp = _mm_set1_epi8(1), pm = _mm_set1_epi16((short)0xff01);
    __m128i sa[4], sb[4], w[4];
    for (int i = 0; i < 4; i++) {
        __m128i s = rows8(src + i * ss, src + (i + 4) * ss);
        sa[i] = _mm_maddubs_epi16(s, pp);
        sb[i] = _mm_maddubs_epi16(s, pm);
    }
    for (int k = 0; k < 4; k++) {
        __m128i a[4], b[4];
        for (int i = 0; i < 4; i++) {
            __m128i v = rows8(r[k] + i * rs, r[k] + (i + 4) * rs);
            a[i] = _mm_sub_epi16(sa[i], _mm_maddubs_epi16(v, pp));
            b[i] = _mm_sub_epi16(sb[i], _mm_maddubs_epi16(v, pm));
        }
        w[k] = y264_satd_widen(_mm_add_epi16(y264_satd_col4(a), y264_satd_col4(b)));
    }
    _mm_storeu_si128((__m128i *)(void *)scores,
                     _mm_hadd_epi32(_mm_hadd_epi32(w[0], w[1]),
                                    _mm_hadd_epi32(w[2], w[3])));
}

/* ---- SA8D and the psy texture terms --------------------------------------- */

/* the two 8x8 blocks of a 16x8: left in the low two dwords */
static inline __m128i sa8d_16x8(const uint8_t *a, int as,
                                const uint8_t *b, int bs)
{
    __m128i x[8], y[8], acc = _mm_setzero_si128();
    for (int i = 0; i < 8; i++)
        y264_hstage1(y264_ld128(a + i * as), y264_ld128(b + i * bs), &x[i], &y[i]);
    for (int h = 0; h < 2; h++) {
        const __m128i *q = h ? y : x;
        __m128i ca[4], cb[4];
        y264_vert4(q, ca);
        y264_vert4(q + 4, cb);
        for (int i = 0; i < 4; i++) {
            ca[i] = y264_pairbfly(ca[i]);
            cb[i] = y264_pairbfly(cb[i]);
        }
        acc = _mm_add_epi32(acc, y264_had8_join(ca, cb));
    }
    return acc;
}

int y264_sa8d_16x16_sse4(const pixel *a, int as, const pixel *b, int bs)
{
    /* Each quadrant carries the C reference's own rounding. */
    __m128i q = _mm_hadd_epi32(sa8d_16x8(a, as, b, bs),
                               sa8d_16x8(a + 8 * as, as, b + 8 * bs, bs));
    return y264_hsum_epi32(_mm_srai_epi32(_mm_add_epi32(q, _mm_set1_epi32(2)), 2));
}

/* Per dword tile DC: its distance from the nearest multiple of 16, minus
 * itself (the C reference's flat-DC correction). */
static inline __m128i tex_flatcorr(__m128i dc)
{
    __m128i flat = _mm_and_si128(_mm_add_epi32(dc, _mm_set1_epi32(8)),
                                 _mm_set1_epi32(~15));
    return _mm_sub_epi32(_mm_abs_epi32(_mm_sub_epi32(dc, flat)), dc);
}

/* The AVX2 kernel's pass over eight rows at a time; the 8x8 term's DCs are the
 * tile DCs summed. */
void y264_texture_ac48_16x16_sse4(const pixel *p, int stride, long out[2])
{
    const __m128i one = _mm_set1_epi16(1);
    __m128i a4 = _mm_setzero_si128(), a8 = a4;
    for (int y = 0; y < 16; y += 8, p += 8 * stride)
        for (int h = 0; h < 2; h++) {
            const __m128i w = h ? _mm_set1_epi16((short)0xff01) : _mm_set1_epi8(1);
            __m128i r[8], ca[4], cb[4], m = _mm_setzero_si128();
            for (int i = 0; i < 8; i++)
                r[i] = _mm_maddubs_epi16(y264_ld128(p + i * stride), w);
            y264_vert4(r, ca);
            y264_vert4(r + 4, cb);
            if (!h) {
                __m128i da = _mm_madd_epi16(ca[0], one), db = _mm_madd_epi16(cb[0], one);
                a4 = _mm_add_epi32(a4, _mm_add_epi32(tex_flatcorr(da), tex_flatcorr(db)));
                a8 = _mm_sub_epi32(a8, _mm_add_epi32(da, db));
            }
            for (int i = 0; i < 4; i++) {
                ca[i] = y264_pairbfly(ca[i]);
                cb[i] = y264_pairbfly(cb[i]);
                m = _mm_add_epi16(m, _mm_add_epi16(_mm_abs_epi16(ca[i]),
                                                   _mm_abs_epi16(cb[i])));
            }
            a4 = _mm_add_epi32(a4, _mm_madd_epi16(m, one));
            a8 = _mm_add_epi32(a8, y264_had8_join(ca, cb));
        }
    out[0] = (long)y264_hsum_epi32(a4);
    out[1] = (long)y264_hsum_epi32(a8);
}

/* ---- variance ------------------------------------------------------------ */

void y264_var_16x16_sse4(const pixel *p, int stride, uint32_t out[2])
{
    const __m128i z = _mm_setzero_si128();
    __m128i s1 = z, s2 = z;
    for (int y = 0; y < 16; y++) {
        __m128i v = y264_ld128(p + y * stride);
        __m128i lo = _mm_unpacklo_epi8(v, z), hi = _mm_unpackhi_epi8(v, z);
        s1 = _mm_add_epi32(s1, _mm_sad_epu8(v, z));
        s2 = _mm_add_epi32(s2, _mm_add_epi32(_mm_madd_epi16(lo, lo),
                                             _mm_madd_epi16(hi, hi)));
    }
    out[0] = (uint32_t)y264_hsum_sad(s1);
    out[1] = (uint32_t)y264_hsum_epi32(s2);
}

/* ---- the fused intra costs ----------------------------------------------- */

void y264_intra4_mode_search_sse4(const pixel *src, int ss, const pixel *rec, int rs,
                           int ht, int hl, int htl, int htr, int costs[9])
{
    __m128i tab[4];
    __m128i s01 = y264_rows2x4(src, ss), s23 = y264_rows2x4(src + 2 * ss, ss);

    y264_i4_edge_tab(tab, rec, rs, ht, hl, htl, htr);
    for (int m = 0; m < 9; m++) {
        __m128i pr = y264_tbl64(tab, y264_ld128(y264_i4_search_idx[m]));
        __m128i d01 = _mm_sub_epi16(_mm_cvtepu8_epi16(pr), s01);
        __m128i d23 = _mm_sub_epi16(_mm_cvtepu8_epi16(_mm_srli_si128(pr, 8)),
                                    s23);
        costs[m] = y264_hsum_epi32(y264_satd_tile4(d01, d23));
    }
}

/* The transform is linear, so the source is transformed once and each
 * prediction is taken off in the transform domain, where a broadcast has few
 * coefficients: V only the zero vertical frequency, H only the zero horizontal
 * one, DC only their crossing. The other coefficients are shared. */
void y264_intra16_satd_trio_sse4(const pixel *src, int ss, const pixel *top,
                                   const pixel *left, int dc, int costs[3])
{
    const __m128i pp = _mm_set1_epi8(1), pm = _mm_set1_epi16((short)0xff01);
    const __m128i vt = y264_ld128(top), vd = _mm_set1_epi16((short)(8 * dc));
    const __m128i ta = _mm_slli_epi16(_mm_maddubs_epi16(vt, pp), 2);
    const __m128i tb = _mm_slli_epi16(_mm_maddubs_epi16(vt, pm), 2);
    __m128i av = _mm_setzero_si128(), ah = av, ad = av;

    for (int y = 0; y < 16; y += 4) {
        __m128i a[4], b[4], l[4], ma, mb, b0, v, h, d;
        /* twice each left sample, everywhere */
        __m128i lw = _mm_cvtepu8_epi16(y264_ld32(left + y));
        lw = _mm_add_epi16(lw, lw);
        for (int i = 0; i < 4; i++) {
            __m128i s = y264_ld128(src + (y + i) * ss);
            a[i] = _mm_maddubs_epi16(s, pp);
            b[i] = _mm_maddubs_epi16(s, pm);
            l[i] = _mm_shuffle_epi8(lw, _mm_set1_epi16((short)(0x0100 + 0x0202 * i)));
        }
        y264_vert4(a, a);
        y264_vert4(b, b);
        y264_vert4(l, l);
        ma = _mm_add_epi16(_mm_add_epi16(y264_pairmax(a[1]), y264_pairmax(a[2])),
                           y264_pairmax(a[3]));
        mb = _mm_add_epi16(_mm_add_epi16(y264_pairmax(b[1]), y264_pairmax(b[2])),
                           y264_pairmax(b[3]));
        b0 = y264_pairmax(b[0]);
        v = _mm_add_epi16(_mm_add_epi16(ma, mb),
                          _mm_add_epi16(y264_pairmax(_mm_sub_epi16(a[0], ta)),
                                        y264_pairmax(_mm_sub_epi16(b[0], tb))));
        d = _mm_add_epi16(_mm_add_epi16(ma, mb),
                          _mm_add_epi16(y264_pairmax(_mm_sub_epi16(a[0], vd)), b0));
        h = _mm_add_epi16(mb, b0);
        for (int i = 0; i < 4; i++)
            h = _mm_add_epi16(h, y264_pairmax(_mm_sub_epi16(a[i], l[i])));
        av = _mm_add_epi32(av, y264_satd_widen(v));
        ah = _mm_add_epi32(ah, y264_satd_widen(h));
        ad = _mm_add_epi32(ad, y264_satd_widen(d));
    }
    costs[0] = y264_hsum_epi32(av);
    costs[1] = y264_hsum_epi32(ah);
    costs[2] = y264_hsum_epi32(ad);
}

/* ---- SSD ------------------------------------------------------------------
 *
 * PMADDWD squares and pair-sums in one instruction, so a row of sixteen costs
 * two of them. The widest total a 16x16 can reach is 16*16*255^2, inside an
 * int32 accumulator with two bits to spare. */
int y264_ssd_16xh_sse4(const uint8_t *a, int as, const uint8_t *b, int bs, int h)
{
    const __m128i z = _mm_setzero_si128();
    __m128i acc = z;
    for (int y = 0; y < h; y++) {
        __m128i va = y264_ld128(a + y * as), vb = y264_ld128(b + y * bs);
        __m128i dl = _mm_sub_epi16(_mm_unpacklo_epi8(va, z),
                                   _mm_unpacklo_epi8(vb, z));
        __m128i dh = _mm_sub_epi16(_mm_unpackhi_epi8(va, z),
                                   _mm_unpackhi_epi8(vb, z));
        acc = _mm_add_epi32(acc, _mm_add_epi32(_mm_madd_epi16(dl, dl),
                                               _mm_madd_epi16(dh, dh)));
    }
    return y264_hsum_epi32(acc);
}

int y264_ssd_8xh_sse4(const uint8_t *a, int as, const uint8_t *b, int bs, int h)
{
    __m128i acc = _mm_setzero_si128();
    for (int y = 0; y < h; y++) {
        __m128i d = _mm_sub_epi16(_mm_cvtepu8_epi16(y264_ld64(a + y * as)),
                                  _mm_cvtepu8_epi16(y264_ld64(b + y * bs)));
        acc = _mm_add_epi32(acc, _mm_madd_epi16(d, d));
    }
    return y264_hsum_epi32(acc);
}

/* ---- per-4x4 SSD and signed-sum maps -------------------------------------
 *
 * The residual statistics the skip screen reads: for each 4x4 block of a
 * 16x16 (or of an 8x8), the sum of squared differences and the signed sum of
 * a - b. One row of the block row is two registers of eight int16
 * differences. PMADDWD of a register with itself leaves the squares summed by
 * column pair, so four rows accumulate into pair sums and one horizontal add
 * folds the pairs into the four blocks. The signed sums ride in int16 lanes
 * (four rows of +-255) and widen through the same two steps.
 *
 * Range: a block's SSD is at most 16 * 255^2 and a pair lane holds half of
 * it, both far inside int32. Loads are 16 bytes per row for the 16-wide form
 * and 8 for the 8-wide one, which is the declared window. */
void y264_ssdsum4x4_16_sse4(const uint8_t *a, int as, const uint8_t *b, int bs,
                            uint32_t e[16], int32_t sum[16])
{
    const __m128i z = _mm_setzero_si128(), one = _mm_set1_epi16(1);
    for (int r = 0; r < 4; r++) {
        __m128i el = z, eh = z, sl = z, sh = z;
        for (int y = 0; y < 4; y++) {
            __m128i va = y264_ld128(a + (4 * r + y) * as);
            __m128i vb = y264_ld128(b + (4 * r + y) * bs);
            __m128i dl = _mm_sub_epi16(_mm_unpacklo_epi8(va, z),
                                       _mm_unpacklo_epi8(vb, z));
            __m128i dh = _mm_sub_epi16(_mm_unpackhi_epi8(va, z),
                                       _mm_unpackhi_epi8(vb, z));
            el = _mm_add_epi32(el, _mm_madd_epi16(dl, dl));
            eh = _mm_add_epi32(eh, _mm_madd_epi16(dh, dh));
            sl = _mm_add_epi16(sl, dl);
            sh = _mm_add_epi16(sh, dh);
        }
        _mm_storeu_si128((__m128i *)(void *)(e + 4 * r), _mm_hadd_epi32(el, eh));
        _mm_storeu_si128((__m128i *)(void *)(sum + 4 * r),
                         _mm_hadd_epi32(_mm_madd_epi16(sl, one),
                                        _mm_madd_epi16(sh, one)));
    }
}

void y264_ssdsum4x4_8_sse4(const uint8_t *a, int as, const uint8_t *b, int bs,
                           uint32_t e[4], int32_t sum[4])
{
    const __m128i z = _mm_setzero_si128(), one = _mm_set1_epi16(1);
    __m128i e0 = z, e1 = z, s0 = z, s1 = z;
    for (int y = 0; y < 4; y++) {
        __m128i d0 = _mm_sub_epi16(_mm_cvtepu8_epi16(y264_ld64(a + y * as)),
                                   _mm_cvtepu8_epi16(y264_ld64(b + y * bs)));
        __m128i d1 = _mm_sub_epi16(
            _mm_cvtepu8_epi16(y264_ld64(a + (4 + y) * as)),
            _mm_cvtepu8_epi16(y264_ld64(b + (4 + y) * bs)));
        e0 = _mm_add_epi32(e0, _mm_madd_epi16(d0, d0));
        e1 = _mm_add_epi32(e1, _mm_madd_epi16(d1, d1));
        s0 = _mm_add_epi16(s0, d0);
        s1 = _mm_add_epi16(s1, d1);
    }
    _mm_storeu_si128((__m128i *)(void *)e, _mm_hadd_epi32(e0, e1));
    _mm_storeu_si128((__m128i *)(void *)sum,
                     _mm_hadd_epi32(_mm_madd_epi16(s0, one),
                                    _mm_madd_epi16(s1, one)));
}

/* ---- SAD, three and two candidates ---------------------------------------
 *
 * The batch the hexagon's three-point steps and the remainders of a four-wide
 * batch take. Same shape as the four-candidate form above, with the same
 * reason to exist: one pass of source loads and one loop for all candidates.
 * Every score equals the single SAD of that candidate. */
#define Y264_SADMULTIN_16(h)                                                       \
void y264_sad_trio_16x##h##_sse4(const pixel *src, int ss, const pixel *r0,      \
                               const pixel *r1, const pixel *r2, int rs,       \
                               int scores[3])                                  \
{                                                                              \
    __m128i a0 = _mm_setzero_si128(), a1 = a0, a2 = a0;                        \
    for (int y = 0; y < (h); y++) {                                            \
        __m128i s = y264_ld128(src + y * ss);                                  \
        a0 = _mm_add_epi32(a0, _mm_sad_epu8(s, y264_ld128(r0 + y * rs)));      \
        a1 = _mm_add_epi32(a1, _mm_sad_epu8(s, y264_ld128(r1 + y * rs)));      \
        a2 = _mm_add_epi32(a2, _mm_sad_epu8(s, y264_ld128(r2 + y * rs)));      \
    }                                                                          \
    scores[0] = y264_hsum_sad(a0); scores[1] = y264_hsum_sad(a1);              \
    scores[2] = y264_hsum_sad(a2);                                             \
}                                                                              \
void y264_sad_pair_16x##h##_sse4(const pixel *src, int ss, const pixel *r0,      \
                               const pixel *r1, int rs, int scores[2])         \
{                                                                              \
    __m128i a0 = _mm_setzero_si128(), a1 = a0;                                 \
    for (int y = 0; y < (h); y++) {                                            \
        __m128i s = y264_ld128(src + y * ss);                                  \
        a0 = _mm_add_epi32(a0, _mm_sad_epu8(s, y264_ld128(r0 + y * rs)));      \
        a1 = _mm_add_epi32(a1, _mm_sad_epu8(s, y264_ld128(r1 + y * rs)));      \
    }                                                                          \
    scores[0] = y264_hsum_sad(a0); scores[1] = y264_hsum_sad(a1);              \
}
Y264_SADMULTIN_16(16)
Y264_SADMULTIN_16(8)

/* Two rows of eight per register, as in the four-candidate form. */
static inline __m128i rows2x8(const uint8_t *p, int stride)
{
    return _mm_unpacklo_epi64(y264_ld64(p), y264_ld64(p + stride));
}

#define Y264_SADMULTIN_8(h)                                                        \
void y264_sad_trio_8x##h##_sse4(const pixel *src, int ss, const pixel *r0,       \
                              const pixel *r1, const pixel *r2, int rs,        \
                              int scores[3])                                   \
{                                                                              \
    __m128i a0 = _mm_setzero_si128(), a1 = a0, a2 = a0;                        \
    for (int y = 0; y < (h); y += 2) {                                         \
        __m128i s = rows2x8(src + y * ss, ss);                                 \
        a0 = _mm_add_epi32(a0, _mm_sad_epu8(s, rows2x8(r0 + y * rs, rs)));     \
        a1 = _mm_add_epi32(a1, _mm_sad_epu8(s, rows2x8(r1 + y * rs, rs)));     \
        a2 = _mm_add_epi32(a2, _mm_sad_epu8(s, rows2x8(r2 + y * rs, rs)));     \
    }                                                                          \
    scores[0] = y264_hsum_sad(a0); scores[1] = y264_hsum_sad(a1);              \
    scores[2] = y264_hsum_sad(a2);                                             \
}                                                                              \
void y264_sad_pair_8x##h##_sse4(const pixel *src, int ss, const pixel *r0,       \
                              const pixel *r1, int rs, int scores[2])          \
{                                                                              \
    __m128i a0 = _mm_setzero_si128(), a1 = a0;                                 \
    for (int y = 0; y < (h); y += 2) {                                         \
        __m128i s = rows2x8(src + y * ss, ss);                                 \
        a0 = _mm_add_epi32(a0, _mm_sad_epu8(s, rows2x8(r0 + y * rs, rs)));     \
        a1 = _mm_add_epi32(a1, _mm_sad_epu8(s, rows2x8(r1 + y * rs, rs)));     \
    }                                                                          \
    scores[0] = y264_hsum_sad(a0); scores[1] = y264_hsum_sad(a1);              \
}
Y264_SADMULTIN_8(16)
Y264_SADMULTIN_8(8)
Y264_SADMULTIN_8(4)

/* ---- SATD by partition shape --------------------------------------------- */

int y264_satd_16x8_sse4(const pixel *a, int as, const pixel *b, int bs)
{
    return y264_hsum_epi32(satd_16x8(a, as, b, bs));
}

int y264_satd_8x16_sse4(const pixel *a, int as, const pixel *b, int bs)
{
    return y264_hsum_epi32(y264_satd_widen(_mm_add_epi16(
        satd_8x8(a, as, b, bs), satd_8x8(a + 8 * as, as, b + 8 * bs, bs))));
}

/* ---- SATD against the rounded average of two blocks ----------------------
 *
 * A quarter-pel sample is (p + q + 1) >> 1 of its two nearest half-pel or
 * whole samples, and PAVGB is that expression exactly, so the candidate is
 * formed in the register and never stored. p and q share one stride. */
static inline __m128i satd_avg_16x4(const uint8_t *src, int ss, const uint8_t *p,
                                    const uint8_t *q, int ps)
{
    __m128i s[4], r[4];
    for (int i = 0; i < 4; i++) {
        s[i] = y264_ld128(src + i * ss);
        r[i] = _mm_avg_epu8(y264_ld128(p + i * ps), y264_ld128(q + i * ps));
    }
    return y264_satd_words(s, r);
}

static inline __m128i satd_avg_8x8(const uint8_t *src, int ss, const uint8_t *p,
                                   const uint8_t *q, int ps)
{
    __m128i s[4], r[4];
    for (int i = 0; i < 4; i++) {
        s[i] = rows8(src + i * ss, src + (i + 4) * ss);
        r[i] = _mm_avg_epu8(rows8(p + i * ps, p + (i + 4) * ps),
                            rows8(q + i * ps, q + (i + 4) * ps));
    }
    return y264_satd_words(s, r);
}

static inline __m128i satd_avg_16x8(const uint8_t *src, int ss, const uint8_t *p,
                                    const uint8_t *q, int ps)
{
    return y264_satd_widen(_mm_add_epi16(
        satd_avg_16x4(src, ss, p, q, ps),
        satd_avg_16x4(src + 4 * ss, ss, p + 4 * ps, q + 4 * ps, ps)));
}

int y264_satd_avg_16x16_sse4(const pixel *src, int ss, const pixel *p,
                             const pixel *q, int ps)
{
    return y264_hsum_epi32(_mm_add_epi32(
        satd_avg_16x8(src, ss, p, q, ps),
        satd_avg_16x8(src + 8 * ss, ss, p + 8 * ps, q + 8 * ps, ps)));
}

int y264_satd_avg_16x8_sse4(const pixel *src, int ss, const pixel *p,
                            const pixel *q, int ps)
{
    return y264_hsum_epi32(satd_avg_16x8(src, ss, p, q, ps));
}

int y264_satd_avg_8x16_sse4(const pixel *src, int ss, const pixel *p,
                            const pixel *q, int ps)
{
    return y264_hsum_epi32(y264_satd_widen(_mm_add_epi16(
        satd_avg_8x8(src, ss, p, q, ps),
        satd_avg_8x8(src + 8 * ss, ss, p + 8 * ps, q + 8 * ps, ps))));
}

int y264_satd_avg_8x8_sse4(const pixel *src, int ss, const pixel *p,
                           const pixel *q, int ps)
{
    return y264_hsum_epi32(y264_satd_widen(satd_avg_8x8(src, ss, p, q, ps)));
}

#endif /* Y264_HAVE_SSE4 */
