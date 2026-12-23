/*
 * metrics_x86.h - the 128-bit building blocks the pixel kernels share
 * Copyright (c) 2026, the yah264 authors
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Every helper here is `static inline` and 128-bit, so the SSE4.2 file gets
 * SSE encodings and the AVX2 file gets VEX encodings of the same source. The
 * AVX2 file includes this header for exactly that: the narrow shapes (a 4x4
 * SATD, an 8-wide tail) have nothing for a 256-bit register to do, and a tail
 * written twice is a tail that can disagree with itself.
 *
 * THREE IDENTITIES CARRY MOST OF THIS FILE.
 *
 * The first is that a Hadamard butterfly's last stage never has to be
 * materialised when only |coefficients| are wanted:
 * |x + y| + |x - y| = 2 max(|x|, |y|).
 *
 * The second is that the first horizontal stage can run on bytes. PMADDUBSW
 * against (1, 1) and (1, -1) gives the sum and the difference of each
 * neighbour pair, and the source's minus the reference's is the residual's,
 * so the residual is never formed on its own and nothing is widened by a
 * shuffle.
 *
 * The third is that the 2-D transform is separable, so the pass across rows
 * (plain adds between registers) and the pass along a row can run in either
 * order, and the sum of absolute coefficients does not care which -- the two
 * orders differ by a transpose. That is why no kernel here transposes.
 *
 * LANE DISCIPLINE. A word pair never leaves its 4x4 tile, so a register holds
 * four independent tiles' partial rows, and the 256-bit twins hold eight with
 * the identical sequence.
 *
 * WINDOWS. checkasm maps each kernel's declared w x h window against a
 * PROT_NONE page at both tails, so a load is sized to the block and never to
 * the register: an 8-wide block is loaded eight bytes at a time and a 4-wide
 * one four. Planes in this encoder are plain malloc with no alignment
 * guarantee (docs/simd.md section 3), so every load here is
 * an unaligned one.
 */
#ifndef YAH264_DSP_X86_PIXEL_X86_H
#define YAH264_DSP_X86_PIXEL_X86_H

#include <immintrin.h>
#include <string.h>

#include "dsp/arch.h"

/* ---- loads sized to the block, never to the register --------------------- */

static inline __m128i y264_ld32(const uint8_t *p)
{
    int32_t v;
    memcpy(&v, p, 4);
    return _mm_cvtsi32_si128(v);
}

static inline __m128i y264_ld64(const uint8_t *p)
{
    return _mm_loadl_epi64((const __m128i *)(const void *)p);
}

static inline __m128i y264_ld128(const uint8_t *p)
{
    return _mm_loadu_si128((const __m128i *)(const void *)p);
}

/* ---- reductions ---------------------------------------------------------- */

static inline int y264_hsum_epi32(__m128i v)
{
    v = _mm_add_epi32(v, _mm_shuffle_epi32(v, 0x4e));
    v = _mm_add_epi32(v, _mm_shuffle_epi32(v, 0xb1));
    return _mm_cvtsi128_si32(v);
}

/* PSADBW leaves its two sums in lanes 0 and 2. */
static inline int y264_hsum_sad(__m128i v)
{
    return _mm_cvtsi128_si32(v) + _mm_extract_epi32(v, 2);
}

/* ---- the SATD core ------------------------------------------------------- */

/* (d0 + d1, d2 + d3, ...) in *a and (d0 - d1, d2 - d3, ...) in *b, straight
 * from the source and reference bytes: d is s - r */
static inline void y264_hstage1(__m128i s, __m128i r, __m128i *a, __m128i *b)
{
    const __m128i pp = _mm_set1_epi8(1);
    const __m128i pm = _mm_set1_epi16((short)0xff01);   /* bytes (1, -1) */
    *a = _mm_sub_epi16(_mm_maddubs_epi16(s, pp), _mm_maddubs_epi16(r, pp));
    *b = _mm_sub_epi16(_mm_maddubs_epi16(s, pm), _mm_maddubs_epi16(r, pm));
}

/* max(|x|, |y|) of each word pair in its low word; the high word is junk */
static inline __m128i y264_pairmax(__m128i v)
{
    v = _mm_abs_epi16(v);
    return _mm_max_epi16(v, _mm_srli_epi32(v, 16));
}

/* the four vertical frequencies of four rows */
static inline void y264_vert4(const __m128i r[4], __m128i c[4])
{
    __m128i t0 = _mm_add_epi16(r[0], r[1]), t1 = _mm_sub_epi16(r[0], r[1]);
    __m128i t2 = _mm_add_epi16(r[2], r[3]), t3 = _mm_sub_epi16(r[2], r[3]);
    c[0] = _mm_add_epi16(t0, t2);
    c[1] = _mm_sub_epi16(t0, t2);
    c[2] = _mm_add_epi16(t1, t3);
    c[3] = _mm_sub_epi16(t1, t3);
}

static inline __m128i y264_satd_col4(const __m128i r[4])
{
    __m128i c[4];
    y264_vert4(r, c);
    return _mm_add_epi16(_mm_add_epi16(y264_pairmax(c[0]), y264_pairmax(c[1])),
                         _mm_add_epi16(y264_pairmax(c[2]), y264_pairmax(c[3])));
}

/* Halved magnitude sums of the 4x4 tiles in four 16-byte rows, one per dword
 * in its low word. At most 8160 a tile (its coefficients' root sum of squares
 * is at most 16 * 255), so two calls' results still add in 16 bits. */
static inline __m128i y264_satd_words(const __m128i s[4], const __m128i r[4])
{
    __m128i a[4], b[4];
    for (int i = 0; i < 4; i++)
        y264_hstage1(s[i], r[i], &a[i], &b[i]);
    return _mm_add_epi16(y264_satd_col4(a), y264_satd_col4(b));
}

/* those sums, un-halved, in 32 bits */
static inline __m128i y264_satd_widen(__m128i w)
{
    return _mm_madd_epi16(w, _mm_set1_epi32(2));
}

/* (x + y, x - y) in each word pair, low word first. */
static inline __m128i y264_pairbfly(__m128i v)
{
    const __m128i swap = _mm_setr_epi8(2, 3, 0, 1, 6, 7, 4, 5,
                                       10, 11, 8, 9, 14, 15, 12, 13);
    return _mm_add_epi16(_mm_shuffle_epi8(v, swap),
                         _mm_sign_epi16(v, _mm_set1_epi32((int)0xffff0001)));
}

/* max(|x|, |y|) over dword pairs within each qword, both places. */
static inline __m128i y264_dwpairmax(__m128i v)
{
    v = _mm_abs_epi16(v);
    return _mm_max_epi16(v, _mm_shuffle_epi32(v, 0xb1));
}

/* One 4x4 tile from its residual held as two rows per register.
 *
 * The vertical butterfly has to cross the halves of a register here rather
 * than between registers, which `_mm_shuffle_epi32` by 0x4e does: adding a
 * register to its own half-swap leaves row0+row1 in the low half, subtracting
 * leaves row0-row1 there, and one `unpacklo_epi64` picks both out. */
static inline __m128i y264_satd_tile4(__m128i d01, __m128i d23)
{
    __m128i w01 = _mm_shuffle_epi32(d01, 0x4e);
    __m128i w23 = _mm_shuffle_epi32(d23, 0x4e);
    __m128i t01 = _mm_unpacklo_epi64(_mm_add_epi16(d01, w01),
                                     _mm_sub_epi16(d01, w01));
    __m128i t23 = _mm_unpacklo_epi64(_mm_add_epi16(d23, w23),
                                     _mm_sub_epi16(d23, w23));
    __m128i x = _mm_add_epi16(t01, t23), y = _mm_sub_epi16(t01, t23);
    return _mm_madd_epi16(_mm_add_epi16(y264_dwpairmax(y264_pairbfly(x)),
                                        y264_dwpairmax(y264_pairbfly(y))),
                          _mm_set1_epi16(1));
}

/* Two rows of four samples, zero-extended into one register. */
static inline __m128i y264_rows2x4(const uint8_t *p, int stride)
{
    return _mm_cvtepu8_epi16(_mm_unpacklo_epi32(y264_ld32(p),
                                                y264_ld32(p + stride)));
}

static inline int y264_satd_4x4_x86(const uint8_t *a, int as,
                                    const uint8_t *b, int bs)
{
    __m128i d01 = _mm_sub_epi16(y264_rows2x4(a, as), y264_rows2x4(b, bs));
    __m128i d23 = _mm_sub_epi16(y264_rows2x4(a + 2 * as, as),
                                y264_rows2x4(b + 2 * bs, bs));
    return y264_hsum_epi32(y264_satd_tile4(d01, d23));
}

/* ---- the 8x8 Walsh-Hadamard, built on the 4x4 one ------------------------
 *
 * After y264_vert4 each word pair holds a 4x4 tile's partial row. The
 * in-pair butterfly finishes the 4x4 transforms, and one more butterfly each
 * way makes the 8x8: vertically between rows r and r + 4, horizontally between
 * the two dwords of a qword, where the pair-max form ends it. */

/* Coefficient magnitudes of the two 8x8 blocks whose 4x4 transforms are ca
 * (rows 0-3) and cb (rows 4-7), one horizontal half of them, as dwords: the
 * left block's in the low two. A word of u or v sums four maxima, 23080 at
 * most, and u + v would sum eight, 32640 at most (an 8x8's coefficients have
 * 64 * 255 as their root sum of squares): both fit a signed word. */
static inline __m128i y264_had8_join(const __m128i ca[4], const __m128i cb[4])
{
    const __m128i one = _mm_set1_epi16(1);
    __m128i u = _mm_setzero_si128(), v = u;
    for (int i = 0; i < 4; i++) {
        u = _mm_add_epi16(u, y264_dwpairmax(_mm_add_epi16(ca[i], cb[i])));
        v = _mm_add_epi16(v, y264_dwpairmax(_mm_sub_epi16(ca[i], cb[i])));
    }
    return _mm_add_epi32(_mm_madd_epi16(u, one), _mm_madd_epi16(v, one));
}

/* ---- the fused Intra4x4 edge table ---------------------------------------
 *
 * Every directional Intra4x4 sample is one of three filters of the flattened
 * edge array E = { l3, l3, l2, l1, l0, tl, t0..t7, t7, t7, ... }: the 121
 * filter F, the pairwise average H, or the raw sample. Which one, at which
 * index, is a pure function of (mode, x, y), so one 64-entry byte lookup over
 * { F, H, E, dc } builds a whole prediction and the two positional special
 * cases fall out of the array's padding rather than a branch -- the duplicated
 * l3 at E[0] gives HU its (l2 + 3*l3 + 2) >> 2 corner, and the replicated t7
 * tail gives DDL its own. The index rows were derived from the standard's
 * per-mode formulas; checkasm checks the result against the portable builder
 * for every mode under every availability combination, which is what makes
 * that derivation an assertion rather than a claim. */
static const uint8_t y264_i4_search_idx[9][16] = {
    { 38, 39, 40, 41, 38, 39, 40, 41, 38, 39, 40, 41, 38, 39, 40, 41 }, /* V  */
    { 36, 36, 36, 36, 35, 35, 35, 35, 34, 34, 34, 34, 33, 33, 33, 33 }, /* H  */
    { 48, 48, 48, 48, 48, 48, 48, 48, 48, 48, 48, 48, 48, 48, 48, 48 }, /* DC */
    {  6,  7,  8,  9,  7,  8,  9, 10,  8,  9, 10, 11,  9, 10, 11, 12 }, /* DDL*/
    {  4,  5,  6,  7,  3,  4,  5,  6,  2,  3,  4,  5,  1,  2,  3,  4 }, /* DDR*/
    { 21, 22, 23, 24,  4,  5,  6,  7,  3, 21, 22, 23,  2,  4,  5,  6 }, /* VR */
    { 20,  4,  5,  6, 19,  3, 20,  4, 18,  2, 19,  3, 17,  1, 18,  2 }, /* HD */
    { 22, 23, 24, 25,  6,  7,  8,  9, 23, 24, 25, 26,  7,  8,  9, 10 }, /* VL */
    { 19,  2, 18,  1, 18,  1, 17,  0, 17,  0, 33, 33, 33, 33, 33, 33 }, /* HU */
};

/* A 64-entry byte table lives in four registers; PSHUFB indexes sixteen at a
 * time, so the selection between them is two blends on bits 4 and 5 of the
 * index. */
static inline __m128i y264_tbl64(const __m128i t[4], __m128i idx)
{
    const __m128i b16 = _mm_set1_epi8(16), b32 = _mm_set1_epi8(32);
    __m128i lo = _mm_and_si128(idx, _mm_set1_epi8(15));
    __m128i s16 = _mm_cmpeq_epi8(_mm_and_si128(idx, b16), b16);
    __m128i s32 = _mm_cmpeq_epi8(_mm_and_si128(idx, b32), b32);
    __m128i a = _mm_blendv_epi8(_mm_shuffle_epi8(t[0], lo),
                                _mm_shuffle_epi8(t[1], lo), s16);
    __m128i b = _mm_blendv_epi8(_mm_shuffle_epi8(t[2], lo),
                                _mm_shuffle_epi8(t[3], lo), s16);
    return _mm_blendv_epi8(a, b, s32);
}

/* The truncating average x86 has no instruction for: PAVGB rounds up, and
 * (a + b) >> 1 is that result minus the carry the rounding added. */
static inline __m128i y264_avg_trunc(__m128i a, __m128i b)
{
    return _mm_sub_epi8(_mm_avg_epu8(a, b),
                        _mm_and_si128(_mm_xor_si128(a, b), _mm_set1_epi8(1)));
}

/* The edge array and the three filters of it, shared by both tiers. Returns
 * the four table registers the index rows above are written against. */
static inline void y264_i4_edge_tab(__m128i t[4], const uint8_t *rec, int rs,
                                    int ht, int hl, int htl, int htr)
{
    int l[4] = { 0, 0, 0, 0 }, tl = 0, st = 0, sl = 0, dc;
    __m128i t8 = _mm_setzero_si128(), lo, e0, e1, e2;

    if (ht) {
        for (int i = 0; i < 4; i++)
            st += rec[-rs + i];
        t8 = htr ? y264_ld64(rec - rs) : y264_ld32(rec - rs);
    }
    if (hl)
        for (int i = 0; i < 4; i++)
            sl += l[i] = rec[i * rs - 1];
    if (htl)
        tl = rec[-rs - 1];

    if (ht && hl)   dc = (st + sl + 4) >> 3;
    else if (ht)    dc = (st + 2) >> 2;
    else if (hl)    dc = (sl + 2) >> 2;
    else            dc = 1 << (Y264_BIT_DEPTH - 1);

    /* E and its two shifts, in registers: from a byte array each load would
     * stall on the stores */
    t8 = _mm_shuffle_epi8(t8, htr
        ? _mm_setr_epi8(0, 1, 2, 3, 4, 5, 6, 7, 7, 7, 7, 7, 7, 7, 7, 7)
        : _mm_setr_epi8(0, 1, 2, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3));
    lo = _mm_cvtsi64_si128((int64_t)l[3] | (int64_t)l[3] << 8 | (int64_t)l[2] << 16 |
                           (int64_t)l[1] << 24 | (int64_t)l[0] << 32 | (int64_t)tl << 40);
    e0 = _mm_or_si128(lo, _mm_slli_si128(t8, 6));
    e1 = _mm_or_si128(_mm_srli_si128(lo, 1), _mm_slli_si128(t8, 5));
    e2 = _mm_or_si128(_mm_srli_si128(lo, 2), _mm_slli_si128(t8, 4));
    /* (a + 2b + c + 2) >> 2 == (((a + c) >> 1) + b + 1) >> 1 */
    t[0] = _mm_avg_epu8(y264_avg_trunc(e0, e2), e1);
    t[1] = _mm_avg_epu8(e0, e1);
    t[2] = e0;
    t[3] = _mm_set1_epi8((char)dc);
}

#endif /* YAH264_DSP_X86_PIXEL_X86_H */
