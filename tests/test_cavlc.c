/*
 * test_cavlc.c - structural and round-trip validation of CAVLC residual coding
 * Copyright (c) 2026, the yah264 authors
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Two independent checks:
 * 1. Every VLC table is a valid prefix code with no duplicate codewords. This
 * catches most transcription errors (wrong length, collision) with no
 * external oracle.
 * 2. Random coefficient blocks are encoded and then decoded by an independent
 * in-test decoder, verifying the encoder's level/total_zeros/run_before
 * logic and that the whole thing is self-consistent.
 */
#include "encoder/cavlc.h"
#include "encoder/mbcode.h"
#include "encoder/nzmask.h"
#include "common/bitstream.h"
#include "dsp/transform.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

static int fails = 0;
#define CHECK(cond, ...) do { \
    if (!(cond)) { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } \
} while (0)

typedef struct { int len, code, a, b; } cw_t;   /* codeword + two labels */

static int is_prefix(cw_t x, cw_t y)
{
    if (x.len == 0 || y.len == 0 || x.len > y.len) return 0;
    return (y.code >> (y.len - x.len)) == x.code;
}

static void check_prefix_free(cw_t *cw, int n, const char *name)
{
    for (int i = 0; i < n; i++)
        for (int j = 0; j < n; j++)
            if (i != j && is_prefix(cw[i], cw[j]))
                CHECK(0, "%s: codeword (%d,%d) [%d,%d] is a prefix of (%d,%d) [%d,%d]",
                      name, cw[i].a, cw[i].b, cw[i].len, cw[i].code,
                      cw[j].a, cw[j].b, cw[j].len, cw[j].code);
}

static void test_tables_prefix_free(void)
{
    /* coeff_token: each column independently prefix-free. */
    for (int col = 0; col < 4; col++) {
        cw_t cw[68]; int n = 0;
        for (int tc = 0; tc < 17; tc++)
            for (int t1 = 0; t1 < 4; t1++) {
                int len, code;
                y264_cavlc_coeff_token(col, tc, t1, &len, &code);
                if (len) cw[n++] = (cw_t){ len, code, tc, t1 };
            }
        char nm[32]; snprintf(nm, sizeof(nm), "coeff_token[col %d]", col);
        check_prefix_free(cw, n, nm);
    }
    /* total_zeros 4x4: prefix-free per TotalCoeff. */
    for (int tc = 1; tc <= 15; tc++) {
        cw_t cw[16]; int n = 0;
        for (int tz = 0; tz < 16; tz++) {
            int len, code;
            y264_cavlc_total_zeros(16, tc, tz, &len, &code);
            if (len) cw[n++] = (cw_t){ len, code, tc, tz };
        }
        char nm[32]; snprintf(nm, sizeof(nm), "total_zeros4[tc %d]", tc);
        check_prefix_free(cw, n, nm);
    }
    /* total_zeros chroma DC: prefix-free per TotalCoeff. */
    for (int tc = 1; tc <= 3; tc++) {
        cw_t cw[4]; int n = 0;
        for (int tz = 0; tz < 4; tz++) {
            int len, code;
            y264_cavlc_total_zeros(4, tc, tz, &len, &code);
            if (len) cw[n++] = (cw_t){ len, code, tc, tz };
        }
        char nm[32]; snprintf(nm, sizeof(nm), "total_zerosC[tc %d]", tc);
        check_prefix_free(cw, n, nm);
    }
    /* run_before: prefix-free per zerosLeft context. */
    for (int zl = 1; zl <= 7; zl++) {
        cw_t cw[15]; int n = 0;
        for (int run = 0; run < 15; run++) {
            int len, code;
            y264_cavlc_run_before(zl, run, &len, &code);
            if (len) cw[n++] = (cw_t){ len, code, zl, run };
        }
        char nm[32]; snprintf(nm, sizeof(nm), "run_before[zl %d]", zl);
        check_prefix_free(cw, n, nm);
    }
}

/* --- independent decoder for round-trip --- */

typedef struct { const uint8_t *p; int bit; int end_bits; int pos; } rdr_t;

static int rbit(rdr_t *r)
{
    int b = (r->p[r->pos >> 3] >> (7 - (r->pos & 7))) & 1;
    r->pos++;
    return b;
}

/* Match the next bits against a codeword list; returns index or -1. */
static int dec_vlc(rdr_t *r, const cw_t *cw, int n)
{
    int len = 0, code = 0;
    while (len < 24) {
        code = (code << 1) | rbit(r);
        len++;
        for (int i = 0; i < n; i++)
            if (cw[i].len == len && cw[i].code == code)
                return i;
    }
    return -1;
}

static int dec_level(rdr_t *r, int suffix_length)
{
    int level_prefix = 0;
    while (rbit(r) == 0) level_prefix++;
    int size;
    if (level_prefix == 14 && suffix_length == 0) size = 4;
    else if (level_prefix >= 15) size = level_prefix - 3;
    else size = suffix_length;
    int suffix = 0;
    for (int i = 0; i < size; i++) suffix = (suffix << 1) | rbit(r);
    int lc = (level_prefix < 15 ? level_prefix : 15) << suffix_length;
    lc += suffix;
    if (level_prefix >= 15 && suffix_length == 0) lc += 15;
    if (level_prefix >= 16) lc += (1 << (level_prefix - 3)) - 4096;
    return lc;   /* caller converts to signed level */
}

static void roundtrip_one(const dctcoef *coeff, int maxc, int nC)
{
    uint8_t buf[512];
    y264_bs_t bs;
    y264_bs_init(&bs, buf, sizeof(buf));
    int tc_enc = y264_cavlc_residual(&bs, coeff, maxc, nC, 0);
    /* mark stream end so the reader can't run past it */
    int end = (int)y264_bs_pos_bits(&bs);

    /* the writer-free pricing path must agree exactly, including strided
 * (interleaved 8x8 sub-block) access, which the RD callers use */
    CHECK(y264_cavlc_residual_len(coeff, maxc, nC, 1, 0) == end,
          "residual_len %d != written %d (maxc=%d nC=%d)",
          y264_cavlc_residual_len(coeff, maxc, nC, 1, 0), end, maxc, nC);
    {
        dctcoef spread[16 * 4];
        for (int i = 0; i < 16 * 4; i++) spread[i] = (dctcoef)(i * 7 + 1);
        for (int i = 0; i < maxc; i++) spread[i * 4 + 2] = coeff[i];
        CHECK(y264_cavlc_residual_len(spread + 2, maxc, nC, 4, 0) == end,
              "strided residual_len mismatch (maxc=%d nC=%d)", maxc, nC);
    }

    y264_bs_flush(&bs);

    rdr_t r = { buf, 0, end, 0 };

    /* decode coeff_token */
    int total_coeff, t1;
    if (nC >= 8) {
        int code = 0;
        for (int i = 0; i < 6; i++) code = (code << 1) | rbit(&r);
        if (code == 3) { total_coeff = 0; t1 = 0; }
        else { total_coeff = (code >> 2) + 1; t1 = code & 3; }
    } else {
        int col = (nC == -1) ? 3 : (nC < 2) ? 0 : (nC < 4) ? 1 : 2;
        cw_t cw[68]; int n = 0;
        for (int tc = 0; tc < 17; tc++)
            for (int tt = 0; tt < 4; tt++) {
                int len, code;
                y264_cavlc_coeff_token(col, tc, tt, &len, &code);
                if (len) cw[n++] = (cw_t){ len, code, tc, tt };
            }
        int mi = dec_vlc(&r, cw, n);
        CHECK(mi >= 0, "coeff_token decode failed (nC=%d)", nC);
        if (mi < 0) return;
        total_coeff = cw[mi].a; t1 = cw[mi].b;
    }

    dctcoef out[16] = {0};
    CHECK(total_coeff == tc_enc, "TotalCoeff enc %d dec %d", tc_enc, total_coeff);
    if (total_coeff == 0) {
        for (int i = 0; i < maxc; i++)
            CHECK(coeff[i] == 0, "expected all-zero block");
        return;
    }

    int levels[16], li = 0;
    int signs[3];
    for (int k = 0; k < t1; k++) signs[k] = rbit(&r) ? -1 : 1;

    int suffix_length = (total_coeff > 10 && t1 < 3) ? 1 : 0;
    for (int k = t1; k < total_coeff; k++) {
        int lc = dec_level(&r, suffix_length);
        if (k == t1 && t1 < 3) lc += 2;
        int level = (lc & 1) ? -((lc + 1) >> 1) : ((lc + 2) >> 1);
        levels[li++] = level;
        if (suffix_length == 0) suffix_length = 1;
        int a = level < 0 ? -level : level;
        if (a > (3 << (suffix_length - 1)) && suffix_length < 6) suffix_length++;
    }

    /* total_zeros */
    int total_zeros = 0;
    if (total_coeff < maxc) {
        cw_t cw[16]; int n = 0;
        for (int tz = 0; tz < 16; tz++) {
            int len, code;
            y264_cavlc_total_zeros(maxc, total_coeff, tz, &len, &code);
            if (len) cw[n++] = (cw_t){ len, code, tz, 0 };
        }
        int mi = dec_vlc(&r, cw, n);
        CHECK(mi >= 0, "total_zeros decode failed");
        if (mi < 0) return;
        total_zeros = cw[mi].a;
    }

    /* run_before */
    int runs[16] = {0};
    int zeros_left = total_zeros;
    for (int k = 0; k < total_coeff - 1 && zeros_left > 0; k++) {
        cw_t cw[15]; int n = 0;
        for (int run = 0; run < 15; run++) {
            int len, code;
            y264_cavlc_run_before(zeros_left, run, &len, &code);
            if (len) cw[n++] = (cw_t){ len, code, run, 0 };
        }
        int mi = dec_vlc(&r, cw, n);
        CHECK(mi >= 0, "run_before decode failed");
        if (mi < 0) return;
        runs[k] = cw[mi].a;
        zeros_left -= runs[k];
    }
    runs[total_coeff - 1] += zeros_left;   /* remaining zeros go before lowest coeff */

    /* rebuild scan array from high frequency down */
    int pos = total_zeros + total_coeff - 1;   /* last_nz index */
    int coeff_vals[16];
    for (int k = 0; k < t1; k++) coeff_vals[k] = signs[k];
    for (int k = t1; k < total_coeff; k++) coeff_vals[k] = levels[k - t1];
    for (int k = 0; k < total_coeff; k++) {
        out[pos] = (dctcoef)coeff_vals[k];
        pos -= (runs[k] + 1);
    }

    for (int i = 0; i < maxc; i++)
        CHECK(out[i] == coeff[i], "coeff[%d] enc %d dec %d (nC=%d,maxc=%d)",
              i, coeff[i], out[i], nC, maxc);
}

static uint64_t rng = 0xf00dcafebabeULL;
static int rr(int lo, int hi)
{
    rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
    return lo + (int)((rng >> 33) % (uint64_t)(hi - lo + 1));
}

static void test_roundtrip(void)
{
    struct { int maxc, nC; } ctx[] = {
        {16, 0}, {16, 2}, {16, 5}, {16, 9}, {15, 0}, {15, 3},
        {15, 6}, {4, -1}, {16, 8}, {16, 20},
    };
    for (size_t c = 0; c < sizeof(ctx) / sizeof(ctx[0]); c++) {
        for (int trial = 0; trial < 4000; trial++) {
            dctcoef coeff[16] = {0};
            int density = rr(0, 3);       /* vary sparsity */
            for (int i = 0; i < ctx[c].maxc; i++) {
                if (rr(0, 3) <= density) {
                    int mag = (rr(0, 9) == 0) ? rr(2, 40) : rr(1, 2);
                    coeff[i] = (dctcoef)(rr(0, 1) ? mag : -mag);
                }
            }
            roundtrip_one(coeff, ctx[c].maxc, ctx[c].nC);
            if (fails > 20) return;       /* stop spamming on systemic break */
        }
    }
}

/* The field scans are permutations, and `field` is the only thing that makes a
 * field picture's residual bytes differ from a frame picture's. So: coding a
 * block with field = 1 must produce exactly the bytes that coding the block
 * ALREADY re-ordered by hand produces with field = 0. That pins both the remap
 * and the fact that nothing else in the writer moved, without needing a
 * decoder. Also asserts the remaps really are permutations, since a table typo
 * that duplicated a position would otherwise quietly drop a coefficient. */
static void test_field_reorder(void)
{
    y264_transform_warm_statics();
    for (int k = 0; k < 16; k++) {
        CHECK(y264_fieldscan4[k] < 16, "fieldscan4[%d] out of range", k);
        CHECK(y264_fldperm4[k] < 16, "fldperm4[%d] out of range", k);
    }
    {
        int seen4[16] = {0}, seen8[64] = {0}, seenp[16] = {0}, seenpa[15] = {0};
        for (int k = 0; k < 16; k++) { seen4[y264_fieldscan4[k]]++; seenp[y264_fldperm4[k]]++; }
        for (int k = 0; k < 64; k++) seen8[y264_fieldscan8[k]]++;
        for (int k = 0; k < 15; k++) { CHECK(y264_fldperm4ac[k] < 15, "fldperm4ac range"); seenpa[y264_fldperm4ac[k]]++; }
        for (int k = 0; k < 16; k++) {
            CHECK(seen4[k] == 1, "fieldscan4 is not a permutation at %d", k);
            CHECK(seenp[k] == 1, "fldperm4 is not a permutation at %d", k);
        }
        for (int k = 0; k < 15; k++) CHECK(seenpa[k] == 1, "fldperm4ac is not a permutation at %d", k);
        for (int k = 0; k < 64; k++) CHECK(seen8[k] == 1, "fieldscan8 is not a permutation at %d", k);
    }
    for (int trial = 0; trial < 2000; trial++) {
        int maxc = (trial & 1) ? 15 : 16;
        dctcoef coeff[16] = {0}, hand[16] = {0};
        for (int i = 0; i < maxc; i++)
            if (rr(0, 2) == 0) { int m = rr(1, 9); coeff[i] = (dctcoef)(rr(0, 1) ? m : -m); }
        const uint8_t *pm = maxc == 16 ? y264_fldperm4 : y264_fldperm4ac;
        for (int i = 0; i < maxc; i++) hand[i] = coeff[pm[i]];
        uint8_t ba[512], bb[512];
        y264_bs_t a, b;
        y264_bs_init(&a, ba, sizeof ba);
        y264_bs_init(&b, bb, sizeof bb);
        int ta = y264_cavlc_residual(&a, coeff, maxc, 0, 1);
        int tb = y264_cavlc_residual(&b, hand, maxc, 0, 0);
        size_t na = y264_bs_pos_bits(&a), nb = y264_bs_pos_bits(&b);
        y264_bs_flush(&a); y264_bs_flush(&b);
        CHECK(ta == tb && na == nb && !memcmp(ba, bb, (na + 7) / 8),
              "field re-order changed the coding (maxc=%d)", maxc);
        CHECK(y264_cavlc_residual_len(coeff, maxc, 0, 1, 1) == (int)na,
              "field residual_len disagrees with the writer (maxc=%d)", maxc);
    }
}

/* The in-place 8x8 pricer must equal the four strided sub-block lengths of
 * the gathered block, given the gathered block's nonzero mask. */
static void test_len_8x8(void)
{
    y264_transform_warm_statics();
    for (int trial = 0; trial < 4000; trial++) {
        dctcoef lev[64] = {0}, scan8[64];
        int density = rr(0, 5), span = rr(1, 64);
        for (int i = 0; i < span; i++)
            if (rr(0, 7) <= density) {
                int m = (rr(0, 9) == 0) ? rr(2, 300) : rr(1, 2);
                lev[i] = (dctcoef)(rr(0, 1) ? m : -m);
            }
        uint64_t msk = 0;
        for (int k = 0; k < 64; k++) {
            scan8[k] = lev[y264_zigzag8[k]];
            msk |= (uint64_t)(scan8[k] != 0) << k;
        }
        int want = 0;
        for (int j = 0; j < 4; j++) want += y264_cavlc_residual_len(scan8 + j, 16, 0, 4, 0);
        int got = y264_cavlc_residual_len_8x8(lev, y264_zigzag8, msk);
        CHECK(got == want, "8x8 in-place length %d != strided %d", got, want);
        if (fails > 20) return;
    }
}

/* The row-mask helpers (vector forms on x86-64 and aarch64) against the loop,
 * every length the coders use, with the block placed at the end of a buffer
 * so a read past p[n-1] would land outside the coefficients. */
static void test_nzmask(void)
{
    for (int trial = 0; trial < 20000; trial++) {
        dctcoef buf[32];
        int n = (int[]){ 4, 8, 15, 16, 9, 12 }[trial % 6];
        dctcoef *p = buf + 32 - n;
        for (int i = 0; i < 32; i++) buf[i] = 7;
        int density = rr(0, 4);
        for (int i = 0; i < n; i++)
            p[i] = rr(0, 4) < density ? (dctcoef)(rr(0, 1) ? rr(1, 2000) : -rr(1, 2000)) : 0;
        uint32_t want = 0;
        for (int i = 0; i < n; i++) want |= (uint32_t)(p[i] != 0) << i;
        CHECK(y264_nzmask_n(p, n) == want, "nzmask_n n=%d %x != %x", n, y264_nzmask_n(p, n), want);
        if (n >= 8)
            CHECK(y264_nzmask8(p) == (want & 0xff), "nzmask8 %x != %x", y264_nzmask8(p), want & 0xff);
        if (n >= 8) {
            dctcoef was[32];
            memcpy(was, buf, sizeof was);
            was[32 - n] = 0;
            y264_clear_dc(p);
            CHECK(!memcmp(was, buf, sizeof was), "clear_dc n=%d", n);
        }
        if (fails > 20) return;
    }
}

/* mb_qp_delta between every pair of coded QPs: the written se(v) stays in
 * [-(26 + QpBdOffsetY/2), 25 + QpBdOffsetY/2] (7.4.5) and the decoder's modulo
 * rebuild lands on the coded QP, however far the QP jumped */
static void test_qp_delta(void)
{
    static y264_frame_t f;
    const int o = Y264_QP_BD_OFFSET;
    for (int prev = 0; prev <= 51; prev++)
        for (int cur = 0; cur <= 51; cur++) {
            uint8_t buf[16];
            y264_bs_t bs;
            y264_bs_init(&bs, buf, sizeof(buf));
            f.prev_qp = prev;
            y264_mb_qpd_cavlc(&bs, &f, cur);
            y264_bs_flush(&bs);
            rdr_t r = { buf, 0, 0, 0 };
            int lz = 0;
            while (!rbit(&r)) lz++;
            int k = (1 << lz) - 1;
            for (int i = lz - 1; i >= 0; i--) k += rbit(&r) << i;
            int d = k & 1 ? (k + 1) / 2 : -(k / 2);
            int qp = (prev + d + 52 + 2 * o) % (52 + o) - o;
            CHECK(d >= -(26 + o / 2) && d <= 25 + o / 2,
                  "mb_qp_delta %d out of range (%d -> %d)", d, prev, cur);
            CHECK(qp == cur, "mb_qp_delta %d rebuilds QP %d, coded %d", d, qp, cur);
            CHECK(f.prev_qp == cur && f.last_qp_delta == d,
                  "qp chain %d/%d after %d -> %d", f.prev_qp, f.last_qp_delta, prev, cur);
            if (fails > 20) return;
        }
}

int main(void)
{
    test_nzmask();
    test_tables_prefix_free();
    test_roundtrip();
    test_field_reorder();
    test_len_8x8();
    test_qp_delta();
    if (fails) {
        printf("test_cavlc: %d failure(s)\n", fails);
        return 1;
    }
    printf("test_cavlc: all passed\n");
    return 0;
}
