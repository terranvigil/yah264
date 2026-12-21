/*
 * transform_avx512.c - AVX-512 kernels for the scan family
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
