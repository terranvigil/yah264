// Copyright (c) 2026, the yah264 authors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// The public API, end to end: defaults -> open -> headers -> encode -> close,
// on a synthetic picture, plus the cases open must refuse. Nothing else in
// the unit tests reaches yah264_encoder_open; this is the smoke test a caller
// of the library would write first.

#if defined(__linux__)
#  include <pthread.h>
#  include <sched.h>
#endif
#include "../src/encoder/encoder.h"
#include <yah264.h>
#include "common/cpu.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Picture planes are void* now (item C3-10bit); the test names its own sample
 * type, the depth this build's library was compiled at. */
#if Y264_BIT_DEPTH > 8
typedef uint16_t sample_t;
#else
typedef uint8_t  sample_t;
#endif

static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static void fill(sample_t *p, int w, int h, int seed)
{
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            p[(size_t)y * w + x] = (sample_t)((x * 3 + y * 5 + seed * 7) & 0xff);
}

static int encode_n(yah264_param_t *prm, int nframes, long *bytes_out, int *nal_out)
{
    yah264_encoder_t *e = yah264_encoder_open(prm);
    if (!e) return -1;
    yah264_nal_t *nal = NULL; int cnt = 0;
    long bytes = 0; int nals = 0;
    if (yah264_encoder_headers(e, &nal, &cnt) < 0) { yah264_encoder_close(e); return -2; }
    for (int k = 0; k < cnt; k++) { bytes += nal[k].size; nals++; }
    int W = prm->width, H = prm->height;
    sample_t *y = malloc((size_t)W * H * sizeof(sample_t));
    sample_t *u = malloc((size_t)W * H / 4 * sizeof(sample_t) + 64);
    sample_t *v = malloc((size_t)W * H / 4 * sizeof(sample_t) + 64);
    for (int n = 0; n < nframes; n++) {
        fill(y, W, H, n); fill(u, W / 2, H / 2, n + 100); fill(v, W / 2, H / 2, n + 200);
        yah264_picture_t pic; memset(&pic, 0, sizeof pic);
        pic.csp = prm->csp; pic.width = W; pic.height = H; pic.pts = n;
        pic.plane[0] = y; pic.plane[1] = u; pic.plane[2] = v;
        pic.stride[0] = W; pic.stride[1] = W / 2; pic.stride[2] = W / 2;
        int r = yah264_encoder_encode(e, &nal, &cnt, &pic);
        if (r < 0) { free(y); free(u); free(v); yah264_encoder_close(e); return -3; }
        for (int k = 0; k < cnt; k++) { bytes += nal[k].size; nals++; }
    }
    /* flush */
    for (int guard = 0; guard < 64; guard++) {
        int r = yah264_encoder_encode(e, &nal, &cnt, NULL);
        if (r < 0) break;
        if (cnt == 0) break;
        for (int k = 0; k < cnt; k++) { bytes += nal[k].size; nals++; }
    }
    free(y); free(u); free(v);
    yah264_encoder_close(e);
    if (bytes_out) *bytes_out = bytes;
    if (nal_out) *nal_out = nals;
    return 0;
}

/* Section 2a: at subme 1 a picture nothing refers to has no finished
 * reconstruction, unless a callback asked for them all. */
static void count_recon(void *ctx, const yah264_picture_t *pic, int disp, int depth)
{
    (void)pic; (void)disp; (void)depth;
    ++*(int *)ctx;
}
static void check_get_recon(yah264_param_t prm, int subme, int with_cb)
{
    CHECK(yah264_param_apply_preset(&prm, "superfast") == 0);
    prm.subme = subme; prm.threads = 1; prm.bframes = 1; prm.badapt = 0;
    yah264_encoder_t *e = yah264_encoder_open(&prm);
    CHECK(e != NULL);
    if (!e) return;
    int called = 0, raw = 0, coded = 0;
    if (with_cb) yah264_encoder_set_recon_cb(e, count_recon, &called);
    static sample_t y[64 * 48], c[32 * 24];
    for (int n = 0; n < 40; n++) {
        yah264_picture_t pic, rec;
        yah264_nal_t *nal; int cnt;
        memset(&pic, 0, sizeof pic);
        pic.csp = prm.csp; pic.width = 64; pic.height = 48; pic.pts = n;
        pic.plane[0] = y; pic.plane[1] = pic.plane[2] = c;
        pic.stride[0] = 64; pic.stride[1] = pic.stride[2] = 32;
        fill(y, 64, 48, n); fill(c, 32, 24, n + 100);
        CHECK(yah264_encoder_encode(e, &nal, &cnt, n < 12 ? &pic : NULL) >= 0);
        if (!cnt) continue;
        coded += cnt;
        int unref = nal[cnt - 1].ref_idc == 0;
        raw += unref;
        CHECK((yah264_encoder_get_recon(e, &rec) == -1) == (unref && subme == 1 && !with_cb));
    }
    CHECK(coded == 12 && raw > 3 && called == (with_cb ? 12 : 0));
    yah264_encoder_close(e);
}

/* Section 8: two encoders in one process. A high-contrast picture of 16x16
 * blocks, so an intra DC at QP 0 quantises far past the CAVLC prefix-15
 * bound (2063) and the level cap changes the bytes. */
static void fill_blocks(sample_t *p, int w, int h, int seed)
{
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            p[(size_t)y * w + x] = (sample_t)((((x >> 4) + (y >> 4) + seed) & 1) ? 0xff : 0);
}

/* noise that pans and shears, so each search method finds different vectors */
static void fill_moving(sample_t *p, int w, int h, int n)
{
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            unsigned u = (unsigned)(x + n * (5 + y / 24)) >> 1, v = (unsigned)(y + 3 * n) >> 1;
            unsigned k = (u * 73856093u) ^ (v * 19349663u);
            p[(size_t)y * w + x] = (sample_t)(64 + ((k ^ (k >> 13)) & 0x7f));
        }
}

static void (*run_fill)(sample_t *p, int w, int h, int n) = fill_blocks;

struct run { yah264_encoder_t *e; unsigned char *buf; long len, cap; sample_t *y, *u, *v; int n; };

static void run_take(struct run *r, const yah264_nal_t *nal, int cnt)
{
    for (int k = 0; k < cnt; k++) {
        if (r->len + (long)nal[k].size > r->cap) {
            r->cap = 2 * (r->len + nal[k].size);
            r->buf = realloc(r->buf, (size_t)r->cap);
        }
        memcpy(r->buf + r->len, nal[k].payload, (size_t)nal[k].size);
        r->len += nal[k].size;
    }
}

static int run_open(struct run *r, const yah264_param_t *prm)
{
    memset(r, 0, sizeof *r);
    r->e = yah264_encoder_open(prm);
    if (!r->e) return -1;
    int W = prm->width, H = prm->height;
    r->y = malloc((size_t)W * H * sizeof(sample_t));
    r->u = malloc((size_t)W * H / 4 * sizeof(sample_t) + 64);
    r->v = malloc((size_t)W * H / 4 * sizeof(sample_t) + 64);
    yah264_nal_t *nal = NULL; int cnt = 0;
    if (yah264_encoder_headers(r->e, &nal, &cnt) < 0) return -2;
    run_take(r, nal, cnt);
    return 0;
}

static int run_frame(struct run *r, const yah264_param_t *prm)
{
    int W = prm->width, H = prm->height, n = r->n++;
    run_fill(r->y, W, H, n); run_fill(r->u, W / 2, H / 2, n + 1); run_fill(r->v, W / 2, H / 2, n);
    yah264_picture_t pic; memset(&pic, 0, sizeof pic);
    pic.csp = prm->csp; pic.width = W; pic.height = H; pic.pts = n;
    pic.plane[0] = r->y; pic.plane[1] = r->u; pic.plane[2] = r->v;
    pic.stride[0] = W; pic.stride[1] = W / 2; pic.stride[2] = W / 2;
    yah264_nal_t *nal = NULL; int cnt = 0;
    if (yah264_encoder_encode(r->e, &nal, &cnt, &pic) < 0) return -1;
    run_take(r, nal, cnt);
    return 0;
}

static void run_close(struct run *r)
{
    yah264_nal_t *nal = NULL; int cnt = 0;
    for (int guard = 0; guard < 64; guard++) {
        if (yah264_encoder_encode(r->e, &nal, &cnt, NULL) < 0 || cnt == 0) break;
        run_take(r, nal, cnt);
    }
    yah264_encoder_close(r->e); r->e = NULL;
    free(r->y); free(r->u); free(r->v);
}

/* Per random access point in an Annex-B stream -- an IDR picture, or one
 * whose SEI carries a recovery point (payload 6) -- whether the SEI ahead of
 * it holds payload types 137 (mastering display) and 144 (light level).
 * Returns the count of those pictures; *with_both how many carried both,
 * *bp_first how many IDRs had a buffering period (payload 0) as their first
 * SEI, *aud_first how many access units opened with a delimiter. */
struct rap_census { int raps, both, idr, bp_first, aud_first, aus; };
static struct rap_census rap_display_sei(const unsigned char *b, long len)
{
    struct rap_census c = { 0, 0, 0, 0, 0, 0 };
    int m137 = 0, m144 = 0, m6 = 0, first_sei = -1, aud = 0, opened = 0;
    for (long i = 0; i + 3 < len; i++) {
        if (b[i] || b[i + 1] || b[i + 2] != 1) continue;
        int t = b[i + 3] & 0x1f;
        if (t == 9 && !opened) { aud = 1; opened = 1; }
        else if (t == 7 || t == 8) opened = 1;
        else if (t == 6 && i + 4 < len) {
            int pt = b[i + 4];                /* first payload type; one per NAL here */
            if (first_sei < 0) first_sei = pt;
            m137 |= pt == 137; m144 |= pt == 144; m6 |= pt == 6;
            opened = 1;
        } else if (t == 1 || t == 5) {
            if (i + 4 < len && (b[i + 4] & 0x80)) {   /* first_mb_in_slice 0 */
                c.aus++;
                c.aud_first += aud;
                if (t == 5 || m6) {
                    c.raps++;
                    c.both += m137 && m144;
                }
                if (t == 5) { c.idr++; c.bp_first += first_sei == 0; }
            }
            m137 = m144 = m6 = 0; first_sei = -1; aud = 0; opened = 0;
        }
        i += 3;
    }
    return c;
}

static void fill_flat(sample_t *p, int w, int h, int n)
{
    (void)n;
    for (int i = 0; i < w * h; i++) p[i] = 100;
}

static void fill_noise(sample_t *p, int w, int h, int n)
{
    unsigned k = (unsigned)n * 2654435761u + 1;
    for (int i = 0; i < w * h; i++) {
        k ^= k << 13; k ^= k >> 17; k ^= k << 5;
        p[i] = (sample_t)(k & ((1u << yah264_bit_depth()) - 1));
    }
}

/* count the slices of a stream */
static int count_slices(const unsigned char *b, long len)
{
    int n = 0;
    for (long i = 0; i + 3 < len; i++)
        if (!b[i] && !b[i + 1] && b[i + 2] == 1)
            n += (b[i + 3] & 0x1f) == 1 || (b[i + 3] & 0x1f) == 5;
    return n;
}

#define LC_FRAMES 4

/* One encoder alone: the reference its output must match beside another. */
static struct run lc_alone(const yah264_param_t *prm)
{
    struct run r;
    if (run_open(&r, prm) == 0)
        for (int n = 0; n < LC_FRAMES; n++) run_frame(&r, prm);
    if (r.e) run_close(&r);
    return r;
}

/* Two encoders open at once, `a` opened first, frames interleaved. */
static void lc_pair(const yah264_param_t *a, const yah264_param_t *b, struct run *ra, struct run *rb)
{
    CHECK(run_open(ra, a) == 0);
    CHECK(run_open(rb, b) == 0);
    for (int n = 0; n < LC_FRAMES; n++) {
        CHECK(run_frame(ra, a) == 0);
        CHECK(run_frame(rb, b) == 0);
    }
    run_close(ra); run_close(rb);
}

static int same_bytes(const struct run *x, const struct run *y)
{
    return x->len > 0 && x->len == y->len && !memcmp(x->buf, y->buf, (size_t)x->len);
}

#if defined(__linux__)
static void *pinned_auto(void *out)
{
    cpu_set_t one;
    CPU_ZERO(&one);
    CPU_SET(sched_getcpu(), &one);
    CHECK(pthread_setaffinity_np(pthread_self(), sizeof one, &one) == 0);
    *(int *)out = yah264_threads_auto();
    return NULL;
}

/* a pinned thread resolving auto first must not cap later, unpinned callers */
static void check_affinity_per_thread(void)
{
    cpu_set_t mask;
    if (sched_getaffinity(0, sizeof mask, &mask) != 0 || CPU_COUNT(&mask) < 2)
        return;
    pthread_t t;
    int pinned = 0;
    CHECK(pthread_create(&t, NULL, pinned_auto, &pinned) == 0);
    pthread_join(t, NULL);
    CHECK(pinned == 1);
    int machine = y264_machine_threads_uncached();
    if (machine < 2) {
        printf("note: the CPU quota or count caps auto at %d; affinity cache check skipped\n", machine);
        return;
    }
    CHECK(yah264_threads_auto() > 1);
}
#endif

int main(void)
{
#if defined(__linux__)
    check_affinity_per_thread();        /* first, before anything resolves the cache */
#endif
    unsetenv("Y264_LA_BUF");            /* an A/B session's lead override would skew the delay check */
    yah264_param_t p;
    memset(&p, 0, sizeof p);
    yah264_param_default(&p);
    CHECK(p.keyint >= 1);
    CHECK(p.threads >= 0);

    /* cgroup CPU quota parse: 0 = unlimited */
    CHECK(y264_cgroup2_cpus("max 100000\n") == 0);
    CHECK(y264_cgroup2_cpus("200000 100000\n") == 2);
    CHECK(y264_cgroup2_cpus("150000 100000") == 2);
    CHECK(y264_cgroup2_cpus("50000 100000") == 1);
    CHECK(y264_cgroup2_cpus("9223372036854775807 100000") == 65536);
    CHECK(y264_cgroup2_cpus("garbage") == 0);
    CHECK(y264_cgroup2_cpus("") == 0);
    CHECK(y264_cgroup1_cpus("-1\n", "100000\n") == 0);
    CHECK(y264_cgroup1_cpus("200000\n", "100000\n") == 2);
    CHECK(y264_cgroup1_cpus("x", "100000") == 0);
    CHECK(y264_machine_threads() >= 1);

    /* 1. defaults, a small 4:2:0 picture, a few frames, single thread */
    p.width = 64; p.height = 48; p.csp = YAH264_CSP_I420;
    p.timebase.fps_num = 25; p.timebase.fps_den = 1;
    p.threads = 1;
    long bytes = 0; int nals = 0;
    CHECK(encode_n(&p, 6, &bytes, &nals) == 0);
    CHECK(bytes > 0 && nals >= 6);

    /* 2. the same at an automatic thread budget, with the preset applier */
    CHECK(yah264_param_apply_preset(&p, "veryfast") == 0);
    p.threads = 0;
    CHECK(encode_n(&p, 6, &bytes, &nals) == 0);
    CHECK(bytes > 0);

    for (int k = 0; k < 4; k++) check_get_recon(p, 1 + (k & 1), k >> 1);

    /* 2b. size defaults: subme 1 to 7 from a longer side of 1920, never over
     * a value the caller chose, never above medium or at constant QP */
    {
        static const struct { const char *preset; int w, h, sized; } S[] = {
            {"superfast", 1920, 1080, 1}, {"veryfast", 1080, 1920, 1}, {"fast", 1920, 1080, 1},
            {"medium", 1920, 1080, 1}, {"fast", 1280, 720, 0}, {"slow", 1920, 1080, 0},
        };
        for (size_t i = 0; i < sizeof S / sizeof S[0]; i++) {
            yah264_param_t s;
            yah264_param_default(&s);
            CHECK(yah264_param_apply_preset(&s, S[i].preset) == 0);
            s.width = S[i].w; s.height = S[i].h; s.rc.method = YAH264_RC_CRF;
            yah264_param_t sized = s, kept = s, cqp = s;
            yah264_param_size_defaults(&sized);
            CHECK((yah264_partitions_resolved(&sized) & YAH264_PART_P8X8) == (S[i].sized ? 0 : YAH264_PART_P8X8));
            CHECK(sized.b_preme_skip == (S[i].sized ? 2 : 0));
            kept.partitions = YAH264_PART_P8X8;
            kept.explicit_set = YAH264_SET_B_PREME_SKIP;
            yah264_param_size_defaults(&kept);
            CHECK(kept.partitions == YAH264_PART_P8X8 && kept.b_preme_skip == 0);
            cqp.rc.method = YAH264_RC_CQP;
            yah264_param_size_defaults(&cqp);
            CHECK(cqp.partitions == YAH264_PART_AUTO && cqp.b_preme_skip == 0);
        }
        /* from 3840 also lr_settle 0 -> 2, and medium's ref 3 -> 2: a ref of
         * 3 at a faster preset is the caller's */
        static const struct { const char *preset; int w, h, asked, ref, settle; } U[] = {
            {"medium", 3840, 2160, 0, 2, 2}, {"fast", 3840, 2160, 0, 2, 2},
            {"faster", 3840, 2160, 0, 2, 1}, {"superfast", 2160, 3840, 0, 1, 1},
            {"slow", 3840, 2160, 0, 5, 0},   {"medium", 1920, 1080, 0, 3, 0},
            {"fast", 3840, 2160, 3, 3, 2},   {"ultrafast", 3840, 2160, 3, 3, 1},
        };
        for (size_t i = 0; i < sizeof U / sizeof U[0]; i++) {
            yah264_param_t s;
            yah264_param_default(&s);
            CHECK(yah264_param_apply_preset(&s, U[i].preset) == 0);
            if (U[i].asked) s.ref = U[i].asked;
            s.width = U[i].w; s.height = U[i].h; s.rc.method = YAH264_RC_CRF;
            yah264_param_size_defaults(&s);
            CHECK(s.ref == U[i].ref && s.lr_settle == U[i].settle);
        }
    }

    /* 2c. the auto lead: bframes+1, or the least that runs a short window's
     * thread ahead */
    {
        static const struct { int bframes, lookahead, lead; } L[] = {
            {3, 40, 4}, {3, 6, 4}, {3, 5, 1}, {3, 1, 1}, {0, 3, 1}, {0, 1, 2}, {3, 0, 0},
        };
        for (size_t i = 0; i < sizeof L / sizeof L[0]; i++) {
            yah264_param_t s;
            yah264_param_default(&s);
            s.width = 1280; s.height = 720; s.threads = 8;
            s.bframes = L[i].bframes; s.rc.lookahead = L[i].lookahead;
            CHECK(yah264_lookahead_delay(&s) == L[i].lead);
        }
    }

    /* 2d. below veryfast a one-frame window and no mb-tree, from veryfast down
     * no RDOQ, and the next preset puts each back */
    {
        static const struct { const char *preset; int no_mbtree, lookahead, lead, trellis; } L[] = {
            {"ultrafast", 1, 1, 2, 0}, {"superfast", 1, 1, 1, 0}, {"veryfast", 0, 10, 4, 0},
            {"faster", 0, 20, 4, 1},
        };
        yah264_param_t s;
        yah264_param_default(&s);
        s.width = 1280; s.height = 720; s.threads = 8;
        for (size_t i = 0; i < sizeof L / sizeof L[0]; i++) {
            CHECK(yah264_param_apply_preset(&s, L[i].preset) == 0);
            CHECK(s.no_mbtree == L[i].no_mbtree && s.rc.lookahead == L[i].lookahead && s.trellis == L[i].trellis);
            CHECK(yah264_lookahead_delay(&s) == L[i].lead);
        }
    }

    /* 3. an unknown preset is refused, the params untouched */
    yah264_param_t q = p;
    CHECK(yah264_param_apply_preset(&q, "no-such-preset") != 0);

    /* 4. open must refuse an empty picture; a zero timebase is accepted and
 * treated as 25 fps by the rate control (documented fallback) */
    q = p; q.width = 0;
    CHECK(yah264_encoder_open(&q) == NULL);
    q = p; q.timebase.fps_num = 0; q.timebase.fps_den = 0;
    {
        yah264_encoder_t *e = yah264_encoder_open(&q);
        CHECK(e != NULL);
        yah264_encoder_close(e);
    }

    /* 4b. the ABI-3 size field. Open refuses a struct that is not this
 * library's, in both directions: a caller can be built against an older
 * header (a smaller struct) or a newer one, and either used to open and
 * then encode from fields read at the wrong offsets. The refusal prints to
 * stderr, so this test is noisy on purpose. */
    q = p; q.size = (int)sizeof(q) - 4;
    CHECK(yah264_encoder_open(&q) == NULL);
    q = p; q.size = (int)sizeof(q) + 4;
    CHECK(yah264_encoder_open(&q) == NULL);
    q = p; q.size = 0;                  /* zeroed, param_default never called */
    CHECK(yah264_encoder_open(&q) == NULL);
    CHECK(p.size == (int)sizeof(p));    /* param_default wrote it */

    /* 4b'. pass 2 with no stats file has no plan to code from: refused */
    q = p; q.rc.method = YAH264_RC_2PASS; q.rc.bitrate = 300; q.rc.pass = 2;
    q.rc.stats = "test_api.no-such.stats";
    remove(q.rc.stats);
    CHECK(yah264_encoder_open(&q) == NULL);
    /* any pass with no stats path at all */
    q.rc.stats = NULL;
    for (int pass = 0; pass <= 3; pass++) {
        q.rc.pass = pass;
        CHECK(yah264_encoder_open(&q) == NULL);
    }

    /* 4c. custom quant matrices: a zero weight has no meaning in a scaling
 * list and is refused at open; a full set of real weights opens and codes */
    q = p; q.cqm = YAH264_CQM_CUSTOM;
    memset(q.cqm_4x4, 16, sizeof q.cqm_4x4);
    memset(q.cqm_8x8, 16, sizeof q.cqm_8x8);
    q.cqm_8x8[1][63] = 0;
    CHECK(yah264_encoder_open(&q) == NULL);
    q.cqm_8x8[1][63] = 40;
    q.cqm_4x4[4][5] = 7;
    q.threads = 1;
    CHECK(encode_n(&q, 3, &bytes, &nals) == 0);
    CHECK(bytes > 0);
    q.cqm = 3;                          /* not a cqm value */
    CHECK(yah264_encoder_open(&q) == NULL);

    /* 5. a NULL picture flush on a fresh encoder is not an error */
    {
        yah264_encoder_t *e = yah264_encoder_open(&p);
        CHECK(e != NULL);
        if (e) {
            yah264_nal_t *nal = NULL; int cnt = 0;
            CHECK(yah264_encoder_encode(e, &nal, &cnt, NULL) >= 0);
            yah264_encoder_close(e);
        }
    }

    /* 6. close on NULL is a no-op */
    yah264_encoder_close(NULL);

    /* 7. zones and frame stats (docs/engine-interface.md): overlapping zones
 * are refused; a forced-IDR zone yields an IDR record at that frame; every
 * coded frame has one stats record with a sane QP. */
    {
        yah264_zone_t bad[2] = { { 0, 10, 0, 0.0 }, { 5, 20, 0, 0.0 } };
        yah264_zone_t z[2] = { { 4, 7, YAH264_ZONE_IDR, 0.0 }, { 8, 11, 0, 6.0 } };
        yah264_param_t r = p; r.threads = 1; r.bframes = 0; r.keyint = 250;
        yah264_encoder_t *e = yah264_encoder_open(&r);
        CHECK(e != NULL);
        if (e) {
            CHECK(yah264_encoder_set_zones(e, bad, 2) < 0);
            CHECK(yah264_encoder_set_zones(e, z, 2) == 0);
            int W = r.width, H = r.height;
            sample_t *y = malloc((size_t)W * H * sizeof(sample_t)), *u = malloc((size_t)W * H / 4 * sizeof(sample_t) + 64), *v = malloc((size_t)W * H / 4 * sizeof(sample_t) + 64);
            yah264_nal_t *nal = NULL; int cnt = 0, got = 0, idr_at4 = 0, qp_lo = 0, qp_hi = 0, nlo = 0, nhi = 0;
            yah264_frame_stats_t st[64];
            yah264_encoder_headers(e, &nal, &cnt);
            /* most frames are coded during the flush with a lookahead, so the
 * records are inspected wherever they arrive */
#define TAKE_STATS() do { int m_ = yah264_encoder_frame_stats(e, st, 64); \
                for (int i = 0; i < m_; i++) { \
                    got++; \
                    if (st[i].disp == 4 && st[i].is_idr) idr_at4 = 1; \
                    if (st[i].disp >= 1 && st[i].disp <= 3 && st[i].type == 1) { qp_lo += st[i].qp; nlo++; } \
                    if (st[i].disp >= 9 && st[i].disp <= 11 && st[i].type == 1) { qp_hi += st[i].qp; nhi++; } \
                    CHECK(st[i].qp >= 0 && st[i].qp <= 51); \
                } } while (0)
            for (int n = 0; n < 12; n++) {
                fill(y, W, H, n); fill(u, W / 2, H / 2, n + 100); fill(v, W / 2, H / 2, n + 200);
                yah264_picture_t pic; memset(&pic, 0, sizeof pic);
                pic.csp = r.csp; pic.width = W; pic.height = H; pic.pts = n;
                pic.plane[0] = y; pic.plane[1] = u; pic.plane[2] = v;
                pic.stride[0] = W; pic.stride[1] = W / 2; pic.stride[2] = W / 2;
                CHECK(yah264_encoder_encode(e, &nal, &cnt, &pic) >= 0);
                TAKE_STATS();
            }
            for (int guard = 0; guard < 64; guard++) {
                int rr = yah264_encoder_encode(e, &nal, &cnt, NULL);
                if (rr < 0 || cnt == 0) break;
                TAKE_STATS();
            }
#undef TAKE_STATS
            CHECK(got == 12);
            CHECK(idr_at4);
            CHECK(nlo > 0 && nhi > 0 && qp_hi * nlo > qp_lo * nhi);   /* the +6 zone raised the P QP */
            free(y); free(u); free(v);
            yah264_encoder_close(e);
        }
    }

    /* 7c. capped CRF's wider reference window keeps 1080p at level 4, with open
     * GOPs and field pairs too */
    for (int k = 0; k < 3; k++) {
        yah264_param_t c; yah264_nal_t *nal = NULL; int cnt = 0;
        yah264_param_default(&c); yah264_param_apply_preset(&c, "superfast");
        c.width = 1920; c.height = 1080; c.csp = YAH264_CSP_I420; c.threads = 4;
        c.timebase.fps_num = 25; c.timebase.fps_den = 1; c.bframes = 3;
        c.rc.method = YAH264_RC_CRF; c.rc.rf = 23; c.rc.vbv_maxrate = 8000; c.rc.vbv_bufsize = 16000;
        c.open_gop = k == 1; c.interlaced = k == 2;
        yah264_encoder_t *e = yah264_encoder_open(&c);
        CHECK(e && yah264_encoder_headers(e, &nal, &cnt) == 0);
        const uint8_t *sps = nal[0].payload;            /* start code, NAL header, profile, flags, level */
        while (*sps != 1) sps++;
        CHECK(sps[4] == 40);
        yah264_encoder_close(e);
    }

    /* 8. per-encoder profile state. The CAVLC level cap (below High) and its
 * writer check were process-wide, so a CAVLC encoder beside a CABAC one
 * quantised with whichever cap the last open set. Each encoder's output
 * beside the other, in both opening orders, must equal its output alone. */
    {
        yah264_param_t lv = p;
        lv.width = 128; lv.height = 96; lv.threads = 1; lv.bframes = 0;
        lv.keyint = 250; lv.rc.method = YAH264_RC_CQP; lv.rc.qp = 0;
        yah264_param_t hi = lv;
        lv.cabac = 0;                   /* CAVLC below High: capped at 2063 */
        hi.cabac = 1;                   /* CABAC: no cap */
        struct run lv1 = lc_alone(&lv), hi1 = lc_alone(&hi);
        CHECK(lv1.len > 0 && hi1.len > 0);
        struct run ra, rb;
        lc_pair(&lv, &hi, &ra, &rb);
        CHECK(same_bytes(&ra, &lv1));
        CHECK(same_bytes(&rb, &hi1));
        free(ra.buf); free(rb.buf);
        lc_pair(&hi, &lv, &ra, &rb);
        CHECK(same_bytes(&ra, &hi1));
        CHECK(same_bytes(&rb, &lv1));
        free(ra.buf); free(rb.buf);
        free(lv1.buf); free(hi1.buf);
    }

    /* 8b. presets with different motion searches, open at once */
    {
        yah264_param_t fast, slow;
        yah264_param_default(&fast);
        fast.width = 192; fast.height = 160; fast.csp = YAH264_CSP_I420; fast.threads = 1;
        fast.timebase.fps_num = 25; fast.timebase.fps_den = 1;
        fast.rc.method = YAH264_RC_CRF; fast.rc.rf = 24;
        slow = fast;
        CHECK(yah264_param_apply_preset(&fast, "superfast") == 0);
        CHECK(yah264_param_apply_preset(&slow, "slower") == 0);
        run_fill = fill_moving;
        struct run f1 = lc_alone(&fast), s1 = lc_alone(&slow), ra, rb;
        lc_pair(&fast, &slow, &ra, &rb);
        CHECK(same_bytes(&ra, &f1));
        CHECK(same_bytes(&rb, &s1));
        free(ra.buf); free(rb.buf);
        lc_pair(&slow, &fast, &ra, &rb);
        CHECK(same_bytes(&ra, &s1));
        CHECK(same_bytes(&rb, &f1));
        free(ra.buf); free(rb.buf); free(f1.buf); free(s1.buf);
        run_fill = fill_blocks;
    }

    /* 9. the rate-control state export is versioned by its size field: no
 * byte past the caller's size is written or read, and a size outside
 * [YAH264_RC_STATE_MIN_SIZE, sizeof] is refused untouched. */
    {
        yah264_param_t ab = p;
        ab.width = 128; ab.height = 96; ab.threads = 1; ab.keyint = 250;
        ab.rc.method = YAH264_RC_ABR; ab.rc.bitrate = 300;
        ab.rc.vbv_maxrate = 450; ab.rc.vbv_bufsize = 450;
        struct run r;
        CHECK(run_open(&r, &ab) == 0);
        for (int n = 0; n < 6; n++) CHECK(run_frame(&r, &ab) == 0);
        yah264_nal_t *nal = NULL; int cnt = 0;
        for (int guard = 0; guard < 64; guard++) {
            if (yah264_encoder_encode(r.e, &nal, &cnt, NULL) < 0 || cnt == 0) break;
            run_take(&r, nal, cnt);
        }

        yah264_rc_state_t s;
        memset(&s, 0xab, sizeof s); s.size = 0;
        CHECK(yah264_encoder_rc_state(r.e, &s) < 0);
        CHECK(((unsigned char *)&s)[sizeof s - 1] == 0xab);
        s.size = (int)sizeof s + 1;
        CHECK(yah264_encoder_rc_state(r.e, &s) < 0);

        memset(&s, 0xab, sizeof s); s.size = (int)YAH264_RC_STATE_MIN_SIZE;
        CHECK(yah264_encoder_rc_state(r.e, &s) == 0);
        CHECK(s.valid == 1 && s.size == (int)YAH264_RC_STATE_MIN_SIZE);
        CHECK(((unsigned char *)&s)[YAH264_RC_STATE_MIN_SIZE] == 0xab);
        yah264_rc_state_t old_caller = s;

        yah264_rc_state_t full;
        full.size = (int)sizeof full;
        CHECK(yah264_encoder_rc_state(r.e, &full) == 0);
        CHECK(full.valid == 1 && full.vbv_have == 1 && full.vbv_fill >= 0);
        CHECK(full.rf_rec_owed > 0 && full.rf_rec_work > 0);
        run_close(&r); free(r.buf);

        yah264_encoder_t *e2 = yah264_encoder_open(&ab);
        CHECK(e2 != NULL);
        if (e2) {
            yah264_rc_state_t bad = full; bad.size = 4;
            CHECK(yah264_encoder_rc_import(e2, &bad, 0) < 0);
            CHECK(yah264_encoder_rc_import(e2, &old_caller, 0) == 0);
            yah264_encoder_close(e2);
        }
        e2 = yah264_encoder_open(&ab);
        CHECK(e2 != NULL);
        if (e2) {
            CHECK(yah264_encoder_rc_import(e2, &full, 0) == 0);
            yah264_encoder_close(e2);
        }
    }

    /* The stream contract the header documents for the software encoder: SPS
     * and PPS come only from yah264_encoder_headers, never from encode, and a
     * NULL-picture flush ends with 0 bytes and no NAL units, with every frame
     * coded by then, even with a nonzero lookahead delay. */
    {
        yah264_param_t q;
        yah264_param_default(&q);
        q.width = 64; q.height = 48; q.csp = YAH264_CSP_I420;
        q.timebase.fps_num = 25; q.timebase.fps_den = 1;
        q.threads = 1;
        q.sync_lookahead = 3;           /* a nonzero lead, the case a binding misread */
        int delay = yah264_lookahead_delay(&q);
        CHECK(delay > 0);
        yah264_encoder_t *e = yah264_encoder_open(&q);
        CHECK(e != NULL);
        if (e) {
            yah264_nal_t *nal = NULL; int cnt = 0, sps = 0, pps = 0, inband = 0, slices = 0;
            CHECK(yah264_encoder_headers(e, &nal, &cnt) == 0);
            for (int k = 0; k < cnt; k++) {
                sps += nal[k].type == YAH264_NAL_SPS;
                pps += nal[k].type == YAH264_NAL_PPS;
            }
            CHECK(sps == 1 && pps == 1);
            sample_t *y = malloc(64 * 48 * sizeof(sample_t));
            sample_t *u = malloc(32 * 24 * sizeof(sample_t));
            sample_t *v = malloc(32 * 24 * sizeof(sample_t));
            const int nframes = 12;
            for (int n = 0; n < nframes; n++) {
                fill(y, 64, 48, n); fill(u, 32, 24, n + 1); fill(v, 32, 24, n + 2);
                yah264_picture_t pic; memset(&pic, 0, sizeof pic);
                pic.csp = q.csp; pic.width = 64; pic.height = 48; pic.pts = n;
                pic.plane[0] = y; pic.plane[1] = u; pic.plane[2] = v;
                pic.stride[0] = 64; pic.stride[1] = 32; pic.stride[2] = 32;
                CHECK(yah264_encoder_encode(e, &nal, &cnt, &pic) >= 0);
                for (int k = 0; k < cnt; k++) {
                    inband += nal[k].type == YAH264_NAL_SPS || nal[k].type == YAH264_NAL_PPS;
                    slices += nal[k].type == 1 || nal[k].type == 5;
                }
            }
            int ended = 0;
            for (int guard = 0; guard < 4 * nframes + 64; guard++) {
                int r = yah264_encoder_encode(e, &nal, &cnt, NULL);
                CHECK(r >= 0);
                if (r == 0 && cnt == 0) { ended = 1; break; }
                for (int k = 0; k < cnt; k++) {
                    inband += nal[k].type == YAH264_NAL_SPS || nal[k].type == YAH264_NAL_PPS;
                    slices += nal[k].type == 1 || nal[k].type == 5;
                }
            }
            CHECK(ended);
            CHECK(inband == 0);
            CHECK(slices == nframes);
            free(y); free(u); free(v);
            yah264_encoder_close(e);
        }
    }

    /* 10. the HDR10 SEI holds only until the next random access point, so
 * every IDR and every recovery-point picture carries it in-band, the first
 * IDR included: a caller that keeps the headers as a configuration record
 * must not lose it. Keyint 4 over 12 frames gives three keys. Without HDR
 * parameters no picture carries it. With --nal-hrd and an AUD the delimiter
 * still opens every access unit and the buffering period stays the IDR's
 * first SEI; threaded encodes follow the same rule. */
    {
        yah264_param_t hd = p;
        hd.width = 128; hd.height = 96; hd.threads = 1; hd.bframes = 0; hd.keyint = 4;
        hd.rc.method = YAH264_RC_CQP; hd.rc.qp = 30;
        enum { PLAIN, HDR, HDR_OPEN, HDR_IR, HDR_HRD, HDR_T4, NCASE };
        for (int cs = 0; cs < NCASE; cs++) {
            yah264_param_t q = hd;
            if (cs != PLAIN) {
                static const unsigned prim[6] = { 13250, 34500, 7500, 3000, 34000, 16000 };
                q.cll_max = 1000; q.cll_avg = 400; q.mastering_set = 1;
                memcpy(q.mastering_prim, prim, sizeof prim);
                q.mastering_wp[0] = 15635; q.mastering_wp[1] = 16450;
                q.mastering_max = 10000000; q.mastering_min = 1;
            }
            if (cs == HDR_OPEN) { q.open_gop = 1; q.bframes = 2; }
            if (cs == HDR_IR) { q.intra_refresh = 1; q.keyint = 6; }
            if (cs == HDR_HRD) {
                q.aud = 1; q.nal_hrd = YAH264_NAL_HRD_VBR;
                q.rc.method = YAH264_RC_ABR; q.rc.bitrate = 400;
                q.rc.vbv_maxrate = 400; q.rc.vbv_bufsize = 800;
            }
            if (cs == HDR_T4) { q.threads = 4; q.bframes = 3; }
            struct run r;
            CHECK(run_open(&r, &q) == 0);
            /* the headers alone carry none of it */
            struct rap_census h = rap_display_sei(r.buf, r.len);
            CHECK(h.raps == 0);
            for (int n = 0; n < 12; n++) CHECK(run_frame(&r, &q) == 0);
            run_close(&r);
            struct rap_census c = rap_display_sei(r.buf, r.len);
            if (cs == HDR_IR) {
                CHECK(c.raps >= 2);           /* the IDR and the sweeps' recovery points */
            } else {
                CHECK(c.raps == 3);
            }
            if (cs == HDR_OPEN) CHECK(c.idr == 1);
            CHECK(c.both == (cs == PLAIN ? 0 : c.raps));
            if (cs == HDR_HRD) {
                CHECK(c.bp_first == c.idr);
                CHECK(c.aud_first == c.aus && c.aus == 12);
            }
            free(r.buf);
        }
    }

    /* 11. CRF under a VBV: the occupancy it exports is the one the stream
 * leaves, emulation-prevention bytes included. Strokes on black code to
 * runs of zero bytes, and the buffer never refills to the top, where a
 * drift would clear. */
    {
        yah264_param_t c;
        yah264_param_default(&c);
        CHECK(yah264_param_apply_preset(&c, "medium") == 0);
        c.csp = YAH264_CSP_I420; c.width = 320; c.height = 192; c.threads = 1; c.keyint = 250;
        c.cabac = 1;
        c.timebase.fps_num = 25; c.timebase.fps_den = 1;
        c.rc.method = YAH264_RC_CRF; c.rc.rf = 14;
        c.rc.vbv_maxrate = 300; c.rc.vbv_bufsize = 2000; c.rc.vbv_init = 0.5;
        struct run r;
        CHECK(run_open(&r, &c) == 0);
        const int nframes = 60;
        yah264_nal_t *nal = NULL; int cnt = 0;
        for (int k = 0; k < 160 * 96; k++) r.u[k] = r.v[k] = 128;
        for (int n = 0; n < nframes; n++) {
            for (int y = 0; y < c.height; y++) {
                uint32_t row = (uint32_t)(y + 2 * n);
                for (int x = 0; x < c.width; x++) {
                    uint32_t h = (row * 4099 + (uint32_t)x) * 2654435761u;
                    h = (h ^ h >> 15) * 2246822519u;
                    h ^= h >> 13;
                    r.y[(size_t)y * c.width + x] = row % 16 < 8 && h % 4 == 0 ? 235 : 16;
                }
            }
            yah264_picture_t pic; memset(&pic, 0, sizeof pic);
            pic.csp = c.csp; pic.width = c.width; pic.height = c.height; pic.pts = n;
            pic.plane[0] = r.y; pic.plane[1] = r.u; pic.plane[2] = r.v;
            pic.stride[0] = c.width; pic.stride[1] = pic.stride[2] = c.width / 2;
            CHECK(yah264_encoder_encode(r.e, &nal, &cnt, &pic) >= 0);
            run_take(&r, nal, cnt);
        }
        for (int guard = 0; guard < 64; guard++) {
            if (yah264_encoder_encode(r.e, &nal, &cnt, NULL) < 0 || cnt == 0) break;
            run_take(&r, nal, cnt);
        }
        yah264_rc_state_t s;
        s.size = (int)sizeof s;
        CHECK(yah264_encoder_rc_state(r.e, &s) == 0 && s.vbv_have == 1);
        double left = 1000e3 - 8.0 * (double)r.len + nframes * 300e3 / 25.0;
        int emu = 0;
        for (long i = 2; i < r.len; i++)
            emu += r.buf[i] == 3 && !r.buf[i - 1] && !r.buf[i - 2];
        CHECK(emu > 10);
        CHECK(left > 0 && left < 1900e3);
        CHECK(s.vbv_fill > left - 1 && s.vbv_fill < left + 1);
        run_close(&r); free(r.buf);
    }

    /* 12. keyint 0 means every frame a key, under a capped CRF too */
    {
        yah264_param_t c = p;
        c.threads = 1; c.keyint = 0;
        c.rc.method = YAH264_RC_CRF; c.rc.rf = 21;
        c.rc.vbv_maxrate = 200; c.rc.vbv_bufsize = 400;
        CHECK(encode_n(&c, 6, &bytes, &nals) == 0);
        CHECK(bytes > 0);
    }

    /* 13. a forced IDR is coded with the scene-cut detector or the lookahead off */
    for (int k = 0; k < 8; k++) {
        yah264_param_t c = p;
        c.threads = k & 1 ? 3 : 1; c.bframes = 3; c.ref = 1;
        c.scenecut = k & 2 ? YAH264_SCENECUT_OFF : 0;
        c.rc.lookahead = k & 4 ? 0 : 9;
        c.rc.method = YAH264_RC_CRF; c.rc.rf = 28;
        yah264_frame_force_t f[2] = { { 6, YAH264_FORCE_IDR, -1 }, { 13, YAH264_FORCE_IDR, 30 } };
        struct run r;
        CHECK(run_open(&r, &c) == 0 && yah264_encoder_set_frame_forces(r.e, f, 2) == 0);
        run_fill = fill_moving;
        int idr[24] = { 0 }, coded = 0, cnt = 1;
        for (int i = 0; i < 24 || cnt > 0; i++) {
            yah264_frame_stats_t st[32];
            yah264_nal_t *nal;
            if (i < 24) CHECK(run_frame(&r, &c) == 0);
            else if (yah264_encoder_encode(r.e, &nal, &cnt, NULL) < 0) break;
            int n = yah264_encoder_frame_stats(r.e, st, 32);
            for (int m = 0; m < n; m++, coded++)
                if (st[m].disp >= 0 && st[m].disp < 24) idr[st[m].disp] = st[m].is_idr;
        }
        CHECK(coded == 24);
        CHECK(idr[0] && idr[6] && idr[13]);
        run_fill = fill_blocks;
        run_close(&r); free(r.buf);
    }

    /* 13a. a refused forced type leaves a pass-1 plan that pass 2 won't take */
    {
        yah264_param_t c = p;
        c.threads = 1; c.bframes = 3; c.keyint = 20;
        c.rc.method = YAH264_RC_2PASS; c.rc.pass = 1; c.rc.bitrate = 300;
        c.rc.stats = "test_api.refused.stats";
        yah264_frame_force_t f = { 20, YAH264_FORCE_B, -1 };
        struct run r;
        CHECK(run_open(&r, &c) == 0 && yah264_encoder_set_frame_forces(r.e, &f, 1) == 0);
        int cnt = 1, rc = 0;
        for (int i = 0; i < 60 && run_frame(&r, &c) == 0; i++) {}
        yah264_nal_t *nal;
        while (cnt > 0 && (rc = yah264_encoder_encode(r.e, &nal, &cnt, NULL)) >= 0) {}
        CHECK(rc < 0);
        run_close(&r); free(r.buf);
        c.rc.pass = 2;
        yah264_encoder_t *e2 = yah264_encoder_open(&c);
        CHECK(e2 == NULL);
        if (e2) yah264_encoder_close(e2);
        remove(c.rc.stats);
    }

    /* 14. a call that returns a run of large pictures, or several runs of
     * pictures with a delimiter and an SEI each */
    for (int k = 0; k < 4; k++) {
        yah264_param_t c = p;
        if (k < 2) {                        /* the finest quantizer: weights of 1 */
            yah264_param_apply_preset(&c, "ultrafast");
            c.cqm = YAH264_CQM_CUSTOM;
            memset(c.cqm_4x4, 1, sizeof c.cqm_4x4);
            memset(c.cqm_8x8, 1, sizeof c.cqm_8x8);
        }
        c.threads = k & 1 ? 8 : 1; c.bframes = 7; c.badapt = 0;
        c.scenecut = YAH264_SCENECUT_OFF;
        c.keyint = 32;
        c.rc.method = YAH264_RC_CQP; c.rc.qp = k < 2 ? 2 : 30;
        c.aud = c.pic_struct = k >> 1;
        struct run r;
        CHECK(run_open(&r, &c) == 0);
        run_fill = fill_noise;
        for (int i = 0; i < 40; i++) CHECK(run_frame(&r, &c) == 0);
        run_fill = fill_blocks;
        run_close(&r);
        CHECK(count_slices(r.buf, r.len) == 40);
        free(r.buf);
    }

    /* 15. a picture that can't be coded fails its call and every later one,
     * and a picture of the wrong size only its own */
    for (int k = 0; k < 12; k++) {
        yah264_param_t c = p;
        yah264_param_apply_preset(&c, k % 3 ? "medium" : "ultrafast");
        c.threads = k & 1 ? 8 : 1; c.bframes = k < 6 ? 5 : 0; c.badapt = 0;
        c.rc.lookahead = k % 3 == 2 ? 0 : 10;
        if (k % 3 == 2) c.b_pyramid = 0;
        c.scenecut = YAH264_SCENECUT_OFF;
        c.rc.method = YAH264_RC_CQP; c.rc.qp = 10;
        struct run r;
        CHECK(run_open(&r, &c) == 0);
        r.e->rbsp_cap = 700;                /* a flat picture fits, noise doesn't */
        run_fill = fill_flat;
        CHECK(run_frame(&r, &c) == 0);
        yah264_param_t small = c;
        small.width -= 16;
        CHECK(run_frame(&r, &small) < 0);
        CHECK(run_frame(&r, &c) == 0);
        run_fill = fill_noise;
        int failed = 0;
        for (int i = 0; i < 60; i++) {
            int bad = run_frame(&r, &c) < 0;
            CHECK(bad || !failed);
            failed |= bad;
        }
        CHECK(failed);
        run_fill = fill_blocks;
        yah264_nal_t *nal; int cnt;
        CHECK(yah264_encoder_encode(r.e, &nal, &cnt, NULL) < 0);
        run_close(&r); free(r.buf);
    }

    if (fails) { fprintf(stderr, "test_api: %d failure(s)\n", fails); return 1; }
    printf("test_api: ok\n");
    return 0;
}
